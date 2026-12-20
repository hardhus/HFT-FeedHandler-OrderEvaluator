// hft::Book: see hft/book.hpp.
#include "hft/book.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>

#include "gen/event_desc.h"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/itch.hpp"
#include "hft/order_table.hpp"

namespace hft {

using book::Count;
using book::Event;
using book::Reason;

namespace {

// a <= b as 64-bit sequence numbers: (a - b) as a signed 64-bit number is <= 0.
bool serial_le(uint64_t a, uint64_t b) { return static_cast<int64_t>(a - b) <= 0; }

// The side's sort key: ascending, best last (bids by price, asks by falling price).
uint32_t key(book::Side side, uint32_t price) { return side == book::Side::kBid ? price : ~price; }

bool valid_price(uint32_t price) { return price > 0 && price <= book::kPriceMax; }

constexpr std::string_view kOrderTypes = "AFECXDU";

}  // namespace

Result<Book> Book::create(const BookOptions& options) {
  constexpr uint32_t kLevelsAddr = 1;
  if (options.levels == 0 || options.levels > book::kMaxLevels) {
    return std::unexpected(
        Error{.code = Error::Code::kBadCapacity,
              .addr = kLevelsAddr,
              .value = static_cast<uint32_t>(std::min<std::size_t>(options.levels, UINT32_MAX))});
  }
  auto table = OrderTable::create(options.orders);
  if (!table) return std::unexpected(table.error());        // addr 0: the orders
  Words slot(new (std::nothrow) uint32_t[book::kLocates]);  // NOLINT(*-avoid-c-arrays)
  if (!slot) {
    return std::unexpected(Error{.code = Error::Code::kNoMemory, .addr = kLevelsAddr, .value = 1});
  }
  std::fill_n(slot.get(), book::kLocates, kNoSlot);
  uint32_t n = 0;
  for (const uint16_t loc : options.locates) {
    if (slot[loc] == kNoSlot) slot[loc] = n++;
  }
  const std::size_t sides = std::size_t{2} * n;  // none booked: empty arrays, never read
  // Value-initialized: every page written now rather than on the hot path.
  Levels pool(new (std::nothrow) Level[sides * options.levels]());  // NOLINT(*-avoid-c-arrays)
  Words used(new (std::nothrow) uint32_t[sides]());                 // NOLINT(*-avoid-c-arrays)
  if (!pool || !used) {
    constexpr std::size_t kMiB = std::size_t{1} << 20;
    return std::unexpected(
        Error{.code = Error::Code::kNoMemory,
              .addr = kLevelsAddr,
              .value = static_cast<uint32_t>(sides * options.levels * sizeof(Level) / kMiB)});
  }
  return Book(std::move(pool), std::move(used), std::move(slot), n, options.levels,
              std::move(*table));
}

void Book::clear() {
  table_.clear();
  for (std::size_t i = 0; i < book::kLocates; ++i) {
    if (slot_[i] != kNoSlot) {
      used_[std::size_t{2} * slot_[i]] = 0;
      used_[(std::size_t{2} * slot_[i]) + 1] = 0;
    }
  }
}

void Book::reset() {
  clear();
  unreliable_.reset();
  partial_ = true;
  day_seq_.reset();
  error_.reset();
}

Book::SideRef Book::side_of(uint16_t locate, Side side) const {
  const std::size_t i = (std::size_t{2} * slot_[locate]) + static_cast<std::size_t>(side);
  return {.first = pool_.get() + (i * level_cap_), .used = &used_[i]};
}

std::size_t Book::position(SideRef s, Side side, uint32_t price, bool& found) {
  const uint32_t k = key(side, price);
  Level* const end = s.first + *s.used;
  // From the top first (most entries touch one of the best levels, audit/23 §2.12), then a binary
  // search of the rest.
  Level* it = end;
  for (std::size_t n = 0; it != s.first && key(side, it[-1].price) >= k; ++n, --it) {
    if (n == 16) {
      it = std::lower_bound(s.first, it, k, [side](const Level& lv, uint32_t want) {
        return key(side, lv.price) < want;
      });
      break;
    }
  }
  found = it != end && it->price == price;
  return static_cast<std::size_t>(it - s.first);
}

std::optional<book::Level> Book::best(uint16_t locate, Side side) const {
  if (!booked(locate)) return std::nullopt;
  const SideRef s = side_of(locate, side);
  if (*s.used == 0) return std::nullopt;
  return s.first[*s.used - 1];
}

std::span<const book::Level> Book::levels(uint16_t locate, Side side) const {
  if (!booked(locate)) return {};
  const SideRef s = side_of(locate, side);
  return {s.first, *s.used};
}

book::Summary Book::summary() const {
  book::Summary out{
      .orders = table_.size(), .counts = counts_, .unreliable = unreliable_, .partial = partial_};
  for (std::size_t loc = 0; loc < book::kLocates; ++loc) {
    if (slot_[loc] == kNoSlot) continue;
    for (const Side side : {Side::kBid, Side::kAsk}) {
      for (const Level& lv : levels(static_cast<uint16_t>(loc), side)) {
        out.digest += book::level_hash(static_cast<uint16_t>(loc), side, lv);
        ++out.levels;
      }
    }
  }
  return out;
}

Error Book::capacity(uint64_t seq, uint32_t at, uint16_t locate) {
  bump(Count::kCapacity);
  mark(Reason::kCapacity, seq);
  return Error{.code = Error::Code::kBookCapacity, .addr = at, .value = locate};
}

// ---- entries ------------------------------------------------------------------------------------

Result<std::span<const Event>> Book::on_entry(const Entry& entry) {
  if (error_) return std::unexpected(*error_);
  const uint64_t seq = entry.as<desc::EosEntry>().seq;
  // First the flag: whatever the kind, entries were lost before this one.
  if (entry.overflow_before()) mark(Reason::kOverflow, seq);
  switch (entry.kind()) {
    case desc::Kind::GAP: {
      const auto g = entry.as<desc::GapEntry>();
      if (!(day_seq_ && serial_le(g.first_seq, *day_seq_))) mark(Reason::kGap, g.seq);
      return {};
    }
    case desc::Kind::ITCH:
    case desc::Kind::ITCH_RAW:
      break;
    default:
      return {};
  }
  const auto msg = itch::decode(entry);
  if (!msg) {
    error_ = msg.error();
    return std::unexpected(*error_);
  }
  n_touched_ = 0;
  top_before_.reset();
  const uint32_t at = entry.ring_idx();
  const Result<void> r = std::visit([&](const auto& m) { return on(m, at); }, *msg);
  if (!r) return std::unexpected(r.error());
  return changes();
}

Result<void> Book::on(const itch::Other& m, uint32_t /*at*/) {
  if (m.cls == itch::Class::kMalformed && kOrderTypes.contains(static_cast<char>(m.header.type))) {
    mark(Reason::kMalformed, m.header.seq);
  }
  return {};
}

Result<void> Book::on(const itch::SystemEvent& m, uint32_t /*at*/) {
  if (m.event_code == itch::SystemEvent::kStartOfMessages) {
    clear();
    unreliable_.reset();
    partial_ = false;
    day_seq_ = m.header.seq;
  }
  return {};
}

bool Book::other_locate(const itch::Header& h) {
  if (booked(h.locate)) return false;
  bump(Count::kOtherLocate);
  return true;
}

Result<void> Book::on(const itch::OrderExecuted& m, uint32_t /*at*/) {
  if (!other_locate(m.header)) reduce(m.header, m.order_ref, m.executed_shares);
  return {};
}

Result<void> Book::on(const itch::OrderExecutedWithPrice& m, uint32_t /*at*/) {
  if (!other_locate(m.header)) reduce(m.header, m.order_ref, m.executed_shares);
  return {};
}

Result<void> Book::on(const itch::OrderCancel& m, uint32_t /*at*/) {
  if (!other_locate(m.header)) reduce(m.header, m.order_ref, m.cancelled_shares);
  return {};
}

Result<void> Book::on(const itch::OrderDelete& m, uint32_t /*at*/) {
  if (!other_locate(m.header)) reduce(m.header, m.order_ref, std::nullopt);
  return {};
}

Result<void> Book::on(const itch::AddOrder& m, uint32_t at) {
  if (other_locate(m.header)) return {};
  const uint64_t seq = m.header.seq;
  if (m.order_ref == 0 || table_.find(m.order_ref) != nullptr || (m.side != 'B' && m.side != 'S') ||
      m.shares == 0 || !valid_price(m.price)) {
    integrity(seq);
    return {};
  }
  const Side side = m.side == 'B' ? Side::kBid : Side::kAsk;
  bool found = false;
  const SideRef s = side_of(m.header.locate, side);
  position(s, side, m.price, found);
  if (table_.size() >= table_.max_orders() || (!found && *s.used >= level_cap_)) {
    return std::unexpected(capacity(seq, at, m.header.locate));
  }
  add_to_level(m.header.locate, side, m.price, m.shares);
  table_.insert(m.order_ref, {.shares = m.shares,
                              .price = m.price,
                              .locate = m.header.locate,
                              .side = static_cast<uint8_t>(side)});
  return {};
}

void Book::reduce(const itch::Header& h, uint64_t ref, std::optional<uint64_t> shares) {
  const OrderTable::Order* o = table_.find(ref);
  if (o == nullptr) {
    bump(Count::kUnknownRef);
    return;
  }
  if (o->locate != h.locate) {
    integrity(h.seq);
    return;
  }
  if (!shares) {  // D
    take(ref, *o, o->shares);
    return;
  }
  if (*shares == 0) {
    integrity(h.seq);
    return;
  }
  if (*shares > o->shares) {
    integrity(h.seq);
    take(ref, *o, o->shares);
    return;
  }
  take(ref, *o, *shares);
}

Result<void> Book::on(const itch::OrderReplace& m, uint32_t at) {
  if (other_locate(m.header)) return {};
  const uint64_t seq = m.header.seq;
  const OrderTable::Order* found_old = table_.find(m.orig_ref);
  if (found_old == nullptr) {
    bump(Count::kUnknownRef);
    return {};
  }
  const OrderTable::Order o = *found_old;
  if (o.locate != m.header.locate) {
    integrity(seq);
    return {};
  }
  if (m.new_ref == 0 || table_.find(m.new_ref) != nullptr || m.shares == 0 ||
      !valid_price(m.price)) {
    integrity(seq);
    take(m.orig_ref, o, o.shares);
    return {};
  }
  const Side side{o.side};
  const SideRef s = side_of(o.locate, side);
  bool old_found = false;
  const std::size_t old_at = position(s, side, o.price, old_found);
  // The old order alone at its level: removing it frees the level. A new level is needed only at a
  // price with no level now (the old price has one, the old order's own).
  const bool freed = s.first[old_at].orders == 1;
  bool found = false;
  position(s, side, m.price, found);
  if (!found && !freed && *s.used >= level_cap_) {
    return std::unexpected(capacity(seq, at, o.locate));
  }
  take(m.orig_ref, o, o.shares);
  add_to_level(o.locate, side, m.price, m.shares);
  table_.insert(m.new_ref,
                {.shares = m.shares, .price = m.price, .locate = o.locate, .side = o.side});
  return {};
}

// ---- book changes -------------------------------------------------------------------------------

Book::Place Book::note(uint16_t locate, Side side, uint32_t price) {
  if (!top_before_) {
    top_before_ = best(locate, side);
    top_locate_ = locate;
    top_side_ = side;
  }
  bool found = false;
  const SideRef s = side_of(locate, side);
  const std::size_t i = position(s, side, price, found);
  for (std::size_t t = 0; t < n_touched_; ++t) {
    // One side per entry: the price names the level.
    if (touched_[t].price == price) return {.at = i, .found = found};
  }
  touched_[n_touched_++] = Touched{.locate = locate,
                                   .side = side,
                                   .price = price,
                                   .before = found ? std::optional(s.first[i]) : std::nullopt};
  return {.at = i, .found = found};
}

void Book::add_to_level(uint16_t locate, Side side, uint32_t price, uint64_t shares) {
  const auto [i, found] = note(locate, side, price);
  const SideRef s = side_of(locate, side);
  if (!found) {
    std::copy_backward(s.first + i, s.first + *s.used, s.first + *s.used + 1);
    s.first[i] = Level{.price = price};
    ++*s.used;
  }
  s.first[i].shares += shares;
  ++s.first[i].orders;
}

void Book::take(uint64_t ref, OrderTable::Order o, uint64_t shares) {
  const Side side{o.side};
  const std::size_t i = note(o.locate, side, o.price).at;
  const SideRef s = side_of(o.locate, side);
  const bool close = shares == o.shares;
  s.first[i].shares -= shares;
  if (close) {
    --s.first[i].orders;
    table_.erase(ref);
  } else {
    table_.find(ref)->shares -= shares;
  }
  if (s.first[i].orders == 0) {
    std::copy(s.first + i + 1, s.first + *s.used, s.first + i);
    --*s.used;
  }
}

std::span<const Event> Book::changes() {
  std::size_t n = 0;
  for (std::size_t t = 0; t < n_touched_; ++t) {
    const Touched& tc = touched_[t];
    bool found = false;
    const SideRef s = side_of(tc.locate, tc.side);
    const std::size_t i = position(s, tc.side, tc.price, found);
    const std::optional<Level> after = found ? std::optional(s.first[i]) : std::nullopt;
    if (after != tc.before) {
      events_[n++] = Event{.kind = Event::Kind::kLevel,
                           .locate = tc.locate,
                           .side = tc.side,
                           .level = after.value_or(Level{.price = tc.price})};
    }
  }
  if (top_before_) {
    const std::optional<Level> after = best(top_locate_, top_side_);
    if (after != *top_before_) {
      events_[n++] = Event{.kind = Event::Kind::kTop,
                           .locate = top_locate_,
                           .side = top_side_,
                           .level = after.value_or(Level{})};
    }
  }
  return {events_.data(), n};
}

}  // namespace hft

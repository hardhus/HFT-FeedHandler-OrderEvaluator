// The parts that read the ring and the market's messages, on random input (audit/26 S4): the
// decoder, Book and TradingState on entries the core writes and on ones it cannot, EventRing on
// broken bytes. No golden here (tests/replay has it): what must hold whatever comes in. Books that
// are consistent and wrong pass.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "fuzz.hpp"
#include "gen/event_desc.h"
#include "hft/book.hpp"
#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/itch.hpp"
#include "trading_state.hpp"

namespace hft {
namespace {

using fuzz::Rng;

constexpr std::array<uint16_t, 2> kBooked{5, 6};

// A book small enough to fill up or deep enough for the binary search, and its market.
struct Shape {
  std::size_t levels;
  std::size_t orders;
  uint64_t refs;
  uint64_t prices;
  bool wide;  // 64-bit shares, which ITCH does not have: the sums wrap
  bool calm;  // wrong entries and losses are rare: the day opens and the book grows
};

Shape shape(Rng& r) {
  const bool wide = r.one_in(8);
  const bool calm = r.one_in(2);
  if (r.one_in(3))
    return {.levels = 40, .orders = 200, .refs = 300, .prices = 45, .wide = wide, .calm = calm};
  return {.levels = 3 + r.below(4),
          .orders = 10 + r.below(20),
          .refs = 40,
          .prices = 8,
          .wide = wide,
          .calm = calm};
}

// Mostly the messages the core writes, in any order, with each field sometimes wrong.
class Market {
 public:
  Market(Rng& r, const Shape& s)
      : r_(&r), s_(s), seq_(r.one_in(3) ? ~r.below(50) : r.below(1000)) {}

  Entry next() {
    ++seq_;
    const uint64_t what = r_->below(100);
    if (what >= 95 && !wrong(1)) return message();
    if (what < 80) return message();
    if (what < 95) return s_.levels > 16 && r_->one_in(2) ? message() : raw();
    if (what < 98) {
      desc::GapEntry m{};
      m.kind = static_cast<uint8_t>(desc::Kind::GAP);
      m.seq = seq_;
      m.first_seq = seq_ - r_->below(20);
      return fuzz::entry(m);
    }
    return fuzz::noise(*r_);
  }

 private:
  // One time in n, and 30 times more rarely in a calm run.
  bool wrong(uint64_t n) { return r_->one_in(s_.calm ? 30 * n : n); }

  uint64_t shares() {
    if (!r_->one_in(30)) return 100 * (1 + r_->below(5));
    return s_.wide ? r_->bits() : r_->below(3);
  }

  Entry message() {
    desc::ItchEntry m{};
    m.kind = static_cast<uint8_t>(desc::Kind::ITCH);
    m.seq = seq_;
    m.itch_class = static_cast<uint8_t>(r_->one_in(12) ? 1 : 0);
    m.msg_type = r_->pick(m.itch_class == 1 ? "PQB" : "AAAFECXDUU");
    if (wrong(60)) m.itch_class = r_->byte() % 8;
    if (wrong(80)) m.msg_type = r_->byte();
    m.locate = r_->pick<uint16_t>({5, 5, 5, 6, 6, 7, 0, 65535});
    m.order_ref = r_->below(s_.refs);
    m.new_ref = r_->below(s_.refs);
    m.side = r_->one_in(50) ? r_->byte() : r_->pick("BS");
    m.shares = shares();
    m.price = static_cast<uint32_t>(1000 + r_->below(s_.prices));
    if (r_->one_in(50)) m.price = r_->pick<uint32_t>({0, book::kPriceMax, book::kPriceMax + 1});
    m.flags = wrong(300) ? r_->byte() : uint8_t{0};
    return fuzz::entry(m);
  }

  Entry raw() {
    desc::ItchRawEntry m{};
    m.kind = static_cast<uint8_t>(desc::Kind::ITCH_RAW);
    m.seq = seq_;
    const std::span<uint8_t> b(m.raw_lo);
    for (uint8_t& x : b) x = r_->one_in(2) ? r_->byte() : uint8_t{0};
    b[0] = wrong(20) ? r_->byte() : r_->pick(wrong(2) ? "YLINAFECXDU" : "SRRHHh");
    m.itch_class = static_cast<uint8_t>(
        std::string_view("AFECXDU").contains(static_cast<char>(b[0])) ? itch::Class::kMalformed
                                                                      : itch::Class::kAdmin);
    if (wrong(10)) m.itch_class = r_->byte() % 8;
    b[1] = 0;
    b[2] = r_->pick<uint8_t>({5, 5, 6, 7});
    switch (b[0]) {
      case 'S':
        m.len = 12;
        b[11] = r_->pick("OSQMEC");
        break;
      case 'R':
        m.len = 39;
        break;
      case 'H':
        m.len = 25;
        b[19] = r_->pick("TTHPQ");
        break;
      case 'h':
        m.len = 21;
        b[19] = 'Q';
        b[20] = r_->pick("HT");
        break;
      default:
        m.len = 30;
    }
    if (b[0] != 'S') std::ranges::copy(kStock, b.subspan(11).begin());
    if (wrong(30)) m.len = r_->byte();
    return fuzz::entry(m);
  }

 public:
  static constexpr itch::Stock kStock{'A', 'A', 'P', 'L', ' ', ' ', ' ', ' '};

 private:
  Rng* r_;
  Shape s_;
  uint64_t seq_;
};

// Whether an ITCH or ITCH_RAW entry keeps the entry format: a class with a type of its own, and an
// ADMIN S, R, H or h of its specification length (hft/itch.hpp).
bool well_formed(const Entry& e) {
  if (e.kind() == desc::Kind::ITCH) {
    const auto m = e.as<desc::ItchEntry>();
    if (m.itch_class > 1) return false;
    const std::string_view types = m.itch_class == 0 ? "AFECXDU" : "PQB";
    return types.contains(static_cast<char>(m.msg_type));
  }
  const auto m = e.as<desc::ItchRawEntry>();
  if (m.itch_class != 2) return m.itch_class >= 3 && m.itch_class <= 5;
  switch (m.raw_lo[0]) {
    case 'S':
      return m.len == 12;
    case 'R':
      return m.len == 39;
    case 'H':
      return m.len == 25;
    case 'h':
      return m.len == 21;
    default:
      return true;
  }
}

struct Reached {
  uint64_t events = 0, capacity = 0, broken = 0, open = 0;
  std::size_t deepest = 0;
};

// The book as its events tell it: a second one, made from nothing else.
class Shadow {
 public:
  void clear() { levels_.clear(); }
  void take(const Book& b, const book::Event& e) {
    if (e.kind == book::Event::Kind::kTop) {
      EXPECT_EQ(b.best(e.locate, e.side).value_or(book::Level{}), e.level);
      return;
    }
    const Key key{e.locate, e.side, e.level.price};
    if (e.level.orders == 0) {
      EXPECT_EQ(levels_.erase(key), 1U) << "a level that was not there is gone";
    } else {
      levels_[key] = e.level;
    }
  }
  // The same levels, sorted with the best last, every one with orders, as many as the table has.
  void compare(const Book& b, const Shape& s, Reached& reached) const {
    std::size_t orders = 0;
    std::size_t levels = 0;
    for (const uint16_t locate : kBooked) {
      for (const auto side : {book::Side::kBid, book::Side::kAsk}) {
        const auto all = b.levels(locate, side);
        reached.deepest = std::max(reached.deepest, all.size());
        ASSERT_LE(all.size(), s.levels);
        levels += all.size();
        for (std::size_t i = 0; i < all.size(); ++i) {
          const book::Level& lv = all[i];
          orders += lv.orders;
          ASSERT_GT(lv.orders, 0U);
          ASSERT_TRUE(lv.price > 0 && lv.price <= book::kPriceMax) << lv.price;
          if (!s.wide) {
            ASSERT_GE(lv.shares, lv.orders);
          }
          if (i > 0) {
            ASSERT_EQ(lv.price > all[i - 1].price, side == book::Side::kBid);
          }
          const auto it = levels_.find({locate, side, lv.price});
          ASSERT_TRUE(it != levels_.end() && it->second == lv)
              << "no event gave level " << lv.price;
        }
      }
    }
    ASSERT_EQ(orders, b.orders());
    ASSERT_EQ(levels, levels_.size());
  }

 private:
  using Key = std::tuple<uint16_t, book::Side, uint32_t>;
  std::map<Key, book::Level> levels_;
};

bool starts_a_day(const Result<itch::Message>& m) {
  if (!m) return false;
  const auto* const s = std::get_if<itch::SystemEvent>(&*m);
  return s != nullptr && s->event_code == itch::SystemEvent::kStartOfMessages;
}

void one_market(Rng& r, Reached& reached) {
  const Shape s = shape(r);
  auto made = Book::create({.locates = kBooked, .levels = s.levels, .orders = s.orders});
  ASSERT_TRUE(made.has_value());
  Book& b = *made;
  apps::TradingState state(kBooked[0], Market::kStock);
  Shadow shadow;
  Market market(r, s);
  for (int i = 0; i < 2000; ++i) {
    const Entry e = market.next();
    const bool itch_kind = e.kind() == desc::Kind::ITCH || e.kind() == desc::Kind::ITCH_RAW;
    const auto message = itch::decode(e);
    ASSERT_EQ(message.has_value(), itch_kind && well_formed(e));

    const apps::Closed before_state = state.closed();
    const bool reads = apps::TradingState::reads(e);
    const auto took = state.on_entry(e);
    if (!reads) {
      ASSERT_EQ(state.closed(), before_state);
    }
    if (!took) {
      ASSERT_FALSE(message.has_value());
      ASSERT_EQ(state.closed(), apps::Closed::kLoss);
    }
    reached.open += static_cast<uint64_t>(state.is_open());

    const std::size_t orders = b.orders();
    const auto events = b.on_entry(e);
    if (!events && events.error().code != Error::Code::kBookCapacity) {
      ++reached.broken;
      ASSERT_FALSE(message.has_value());
      ASSERT_EQ(b.orders(), orders);
      ASSERT_EQ(b.on_entry(fuzz::entry(desc::EosEntry{})).error(), events.error()) << "kept";
      b.reset();
      shadow.clear();
      continue;
    }
    ASSERT_TRUE(message.has_value() || !itch_kind) << "a broken entry was taken";
    if (starts_a_day(message)) {
      shadow.clear();
      ASSERT_TRUE(b.orders() == 0 && !b.partial() && !b.unreliable());
    }
    if (events) {
      for (const book::Event& ev : *events) shadow.take(b, ev);
      reached.events += events->size();
    } else {
      ++reached.capacity;
      ASSERT_EQ(b.orders(), orders);
      ASSERT_TRUE(b.unreliable().has_value());
    }
    ASSERT_NO_FATAL_FAILURE(shadow.compare(b, s, reached));
  }
}

TEST(Fuzz, TheBookStaysWholeAndItsEventsTellIt) {
  Reached reached;
  fuzz::runs(15, [&](Rng& r) { one_market(r, reached); });
  if (!fuzz::own_runs()) return;
  EXPECT_GT(reached.events, 5000U);
  EXPECT_GT(reached.capacity, 100U);
  EXPECT_GT(reached.broken, 100U);
  EXPECT_GT(reached.open, 100U);
  EXPECT_GT(reached.deepest, 16U) << "Book::position()'s binary search";
}

// ---- the ring ----------------------------------------------------------------------------------

constexpr unsigned kLog2 = 4;
constexpr std::size_t kSlots = std::size_t{1} << kLog2;

// A ring's memory, and the CONS_IDX writes.
class RingMemory final : public Device {
 public:
  void csr_write32(uint32_t addr, uint32_t value) override {
    EXPECT_EQ(addr, csr::kConsIdx.addr());
    cons_.push_back(value);
  }
  uint32_t csr_read32(uint32_t /*addr*/) override { return 0; }
  std::span<std::byte> event_ring_memory() override { return bytes_; }
  [[nodiscard]] uint64_t ring_iova() const override { return 0; }

  std::span<std::byte, desc::kEntryBytes> slot(uint64_t k) {
    return std::span(bytes_).subspan((k % kSlots) * desc::kEntryBytes).first<desc::kEntryBytes>();
  }
  [[nodiscard]] const std::vector<uint32_t>& cons() const { return cons_; }

 private:
  std::vector<uint32_t> cons_;
  alignas(desc::kEntryBytes) std::array<std::byte, kSlots * desc::kEntryBytes> bytes_{};
};

// Entry k as the core writes it.
fuzz::Bytes good_bytes(Rng& r, uint64_t k) {
  desc::EosEntry e{};
  e.kind = static_cast<uint8_t>(1 + r.below(6));
  e.flags = static_cast<uint8_t>(r.one_in(8) ? 1 : 0);
  e.ring_idx = static_cast<uint32_t>(k);
  const bool phase = ((k >> kLog2) & 1U) == 0;
  e.ctrl0 = e.ctrl1 =
      static_cast<uint8_t>(desc::kVersion | (phase ? desc::kCtrlPhase : uint8_t{0}));
  return std::bit_cast<fuzz::Bytes>(e);
}

// The same, one time in `broken` with something changed in it.
fuzz::Bytes ring_bytes(Rng& r, uint64_t k, uint64_t broken) {
  auto b = good_bytes(r, k);
  if (!r.one_in(broken)) return b;
  constexpr std::array<std::size_t, 5> kChecked{
      offsetof(desc::EosEntry, ctrl0), offsetof(desc::EosEntry, ctrl1),
      offsetof(desc::EosEntry, ring_idx), offsetof(desc::EosEntry, kind),
      offsetof(desc::EosEntry, ring_idx) + 3};
  const std::size_t at = r.one_in(4) ? r.below(b.size()) : kChecked.at(r.below(kChecked.size()));
  b.at(at) ^= std::byte{static_cast<uint8_t>(1U << r.below(8))};
  if (r.one_in(4)) {  // both ctrl bytes alike: the version, not the mismatch
    b.at(kChecked[0]) ^= std::byte{2};
    b.at(kChecked[1]) ^= std::byte{2};
  }
  return b;
}

struct RingReached {
  uint64_t taken = 0, waited = 0;
  std::map<Error::Code, uint64_t> errors;
};

// What poll() must say of these bytes as entry k, by the core README's "Ring protocol".
std::optional<Result<bool>> verdict(const fuzz::Bytes& b, uint64_t k) {
  const auto e = std::bit_cast<desc::EosEntry>(b);
  const uint8_t phase = ((k >> kLog2) & 1U) == 0 ? desc::kCtrlPhase : uint8_t{0};
  if ((e.ctrl0 & desc::kCtrlPhase) != phase || (e.ctrl1 & desc::kCtrlPhase) != phase) return false;
  const bool good = e.ctrl0 == (desc::kVersion | phase) && e.ctrl1 == e.ctrl0 &&
                    e.ring_idx == static_cast<uint32_t>(k) && e.kind >= 1 && e.kind <= 6;
  if (good) return true;
  return std::nullopt;  // an error
}

void one_ring(Rng& r, RingReached& reached) {
  RingMemory dev;
  const bool garbage = r.one_in(10);
  if (garbage) std::ranges::generate(dev.event_ring_memory(), [&] { return std::byte{r.byte()}; });
  const auto start = r.pick<uint64_t>({0, 0, (uint64_t{1} << 32U) - 20, 7});
  const auto every = static_cast<uint32_t>(r.below(kSlots + 1));
  auto ring = EventRing::create(dev, kLog2, {.update_every = every, .start = start});
  ASSERT_TRUE(ring.has_value());
  uint64_t written = garbage ? start + kSlots : start;
  for (int i = 0; i < 300; ++i) {
    const uint64_t k = ring->index();
    if (!garbage && written - k < kSlots && r.one_in(2)) {
      std::ranges::copy(ring_bytes(r, written, 60), dev.slot(written).begin());
      ++written;
    }
    fuzz::Bytes slot{};
    std::ranges::copy(dev.slot(k), slot.begin());
    Entry out = fuzz::noise(r);
    const Entry untouched = out;
    const bool ready = ring->next_ready();
    const auto got = ring->poll(out);
    const auto want = verdict(slot, k);
    if (!want) {
      ASSERT_TRUE(!got && ready);
      ASSERT_EQ(got.error().addr, static_cast<uint32_t>(k));
      std::ranges::copy(good_bytes(r, k), dev.slot(k).begin());
      ASSERT_EQ(ring->poll(out).error(), got.error()) << "kept";
      ASSERT_EQ(ring->index(), k);
      ++reached.errors[got.error().code];
      break;
    }
    ASSERT_EQ(got, *want);
    ASSERT_EQ(ready, **want);
    ASSERT_EQ(ring->index(), k + (**want ? 1 : 0));
    ASSERT_TRUE(std::ranges::equal(out.bytes(),
                                   **want ? std::span(std::as_const(slot)) : untouched.bytes()));
    ++(**want ? reached.taken : reached.waited);
    if (!**want && (garbage || written > k)) break;  // it waits for ever
  }
  // CONS_IDX: every update_every entries, never past one not read.
  const uint32_t step = ring->update_every();
  for (std::size_t i = 0; i < dev.cons().size(); ++i) {
    ASSERT_EQ(dev.cons()[i], static_cast<uint32_t>(start + ((i + 1) * step)));
  }
  ASSERT_EQ(dev.cons().size(), (ring->index() - start) / step);
}

TEST(Fuzz, TheRingTakesWholeEntriesAndStopsAtABrokenOne) {
  RingReached reached;
  fuzz::runs(600, [&](Rng& r) { one_ring(r, reached); });
  if (!fuzz::own_runs()) return;
  EXPECT_GT(reached.taken, 10'000U);
  EXPECT_GT(reached.waited, 1000U);
  for (const auto code : {Error::Code::kRingCtrlMismatch, Error::Code::kRingVersion,
                          Error::Code::kRingIdx, Error::Code::kRingKind}) {
    EXPECT_GE(reached.errors[code], 5U) << to_string(Error{.code = code, .addr = 0, .value = 0});
  }
}

}  // namespace
}  // namespace hft

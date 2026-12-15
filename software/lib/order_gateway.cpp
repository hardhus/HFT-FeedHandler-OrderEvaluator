// hft::OrderGateway: see hft/order_gateway.hpp.
#include "hft/order_gateway.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>

#include "gen/event_desc.h"
#include "hft/config.hpp"
#include "hft/counters.hpp"
#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"

namespace hft {

namespace {

constexpr std::size_t kPrefixMin = 2;
constexpr std::size_t kPrefixMax = kClOrdIdBytes - kOrderIdDigits;

bool alnum(char c) {
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

constexpr uint32_t kNotOurs = 0xFFFF'FFFF;

// The fields an order entry has (ORDER_SENT and RISK_REJECT keep them at the same offsets).
template <class E>
HostOrder fields(const E& e) {
  HostOrder o{.side = e.side, .qty = e.qty, .price = e.price, .locate = e.locate, .tif = e.tif};
  for (std::size_t i = 0; i < kStockBytes; ++i) o.stock.at(i) = static_cast<uint8_t>(e.stock[i]);
  return o;
}

std::optional<uint8_t> digit(char c) {
  if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
  if (c >= 'A' && c <= 'Z') return static_cast<uint8_t>(c - 'A' + 10);
  return std::nullopt;
}

Error bad_prefix(uint32_t value) {
  return Error{
      .code = Error::Code::kBadConfig, .addr = decltype(csr::kMboxClordid)::kBase, .value = value};
}

}  // namespace

Result<OrderGateway> OrderGateway::create(Device& dev, const OrderGatewayOptions& options) {
  const std::string_view p = options.prefix;
  if (p.size() < kPrefixMin || p.size() > kPrefixMax || p.starts_with("HW")) {
    return std::unexpected(bad_prefix(0));
  }
  ClOrdId blank{};
  blank.fill(' ');
  for (std::size_t i = 0; i < p.size(); ++i) {
    if (!alnum(p[i])) return std::unexpected(bad_prefix(static_cast<uint8_t>(p[i])));
    blank.at(i) = static_cast<uint8_t>(p[i]);
  }
  return OrderGateway(dev, blank, p.size(), std::max(options.settle_tries, 1U));
}

ClOrdId OrderGateway::clordid(OrderId id) const {
  static constexpr std::array<uint8_t, 36> kDigits{
      '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H',
      'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z'};
  ClOrdId c = blank_;
  for (std::size_t i = kOrderIdDigits; i-- > 0;) {
    c.at(prefix_len_ + i) = kDigits.at(id % 36);
    id /= 36;
  }
  return c;
}

Result<OrderId> OrderGateway::send(const HostOrder& order) {
  Slot& slot = slots_.at(next_ % kPendingSlots);
  if (slot.used) {
    return std::unexpected(Error{.code = Error::Code::kOrderTableFull,
                                 .addr = csr::kMboxSend.addr(),
                                 .value = static_cast<uint32_t>(slot.id)});
  }
  Device& dev = *dev_;
  if (credit_ == 0) {
    credit_ = csr::MboxSpace::get(csr::read(dev, csr::kMboxSpace));
    if (credit_ == 0) {
      return std::unexpected(
          Error{.code = Error::Code::kMailboxFull, .addr = csr::kMboxSpace.addr(), .value = 0});
    }
  }
  const ClOrdId id = clordid(next_);
  const std::span<const uint8_t> stock(order.stock);
  const std::span<const uint8_t> cid(id);
  csr::write(dev, csr::kMboxSide, order.side);
  csr::write(dev, csr::kMboxQty, order.qty);
  csr::write(dev, csr::kMboxPrice, order.price);
  csr::write(dev, csr::kMboxLocate, order.locate);
  csr::write(dev, csr::kMboxStock0, csr::wire_word(stock.subspan(0, 4)));
  csr::write(dev, csr::kMboxStock1, csr::wire_word(stock.subspan(4, 4)));
  csr::write(dev, csr::kMboxTif, order.tif);
  const std::array<uint32_t, decltype(csr::kMboxClordid)::kSize> words{
      csr::wire_word(cid.subspan(0, 4)), csr::wire_word(cid.subspan(4, 4)),
      csr::wire_word(cid.subspan(8, 4))};
  csr::write(dev, csr::kMboxClordid, words);
  csr::write(dev, csr::kMboxClordidTail, csr::wire_word(cid.subspan(12, 2)));
  csr::write(dev, csr::kMboxSend, csr::MboxSend::put(1));
  --credit_;
  slot = Slot{.used = true, .id = next_, .order = order};
  ++pending_;
  return next_++;
}

Result<std::span<const OrderEvent>> OrderGateway::fail(Error::Code code, uint32_t addr,
                                                       uint32_t value) {
  error_ = Error{.code = code, .addr = addr, .value = value};
  return std::unexpected(*error_);
}

OrderGateway::Slot* OrderGateway::find(ClOrdIdView clordid, uint32_t& named) {
  named = kNotOurs;
  for (std::size_t i = 0; i < prefix_len_; ++i)
    if (static_cast<uint8_t>(clordid[i]) != blank_.at(i)) return nullptr;
  OrderId id = 0;
  for (std::size_t i = prefix_len_; i < prefix_len_ + kOrderIdDigits; ++i) {
    const auto d = digit(clordid[i]);
    if (!d) return nullptr;
    id = (id * 36) + *d;
  }
  for (std::size_t i = prefix_len_ + kOrderIdDigits; i < kClOrdIdBytes; ++i)
    if (clordid[i] != ' ') return nullptr;
  named = static_cast<uint32_t>(id);
  Slot& slot = slots_.at(id % kPendingSlots);
  return slot.used && slot.id == id ? &slot : nullptr;
}

void OrderGateway::resolve(Slot& slot) {
  slot.used = false;  // send() writes the whole slot again
  --pending_;
  while (oldest_ < next_) {
    const Slot& s = slots_.at(oldest_ % kPendingSlots);
    if (s.used && s.id == oldest_) break;
    ++oldest_;
  }
}

OrderGateway::Slot* OrderGateway::pending_slot(OrderId id) {
  Slot& s = slots_.at(id % kPendingSlots);
  return s.used && s.id == id ? &s : nullptr;
}

Result<std::size_t> OrderGateway::lose_before(OrderId k, uint32_t at) {
  for (OrderId j = oldest_; j < k; ++j) {
    const Slot* s = pending_slot(j);
    if (s != nullptr && !s->flagged) {
      return std::unexpected(
          fail(Error::Code::kLostUnflagged, at, static_cast<uint32_t>(j)).error());
    }
  }
  std::size_t n = 0;
  for (OrderId j = oldest_; j < k; ++j) {
    Slot* s = pending_slot(j);
    if (s == nullptr) continue;
    events_.at(n++) = OrderEvent{.fate = OrderFate::kLost,
                                 .source = OrderSource::kHost,
                                 .id = j,
                                 .lost_by = LostBy::kLaterSend,
                                 .order = s->order};
    resolve(*s);
  }
  return n;
}

Result<std::span<const OrderEvent>> OrderGateway::place(OrderEvent ev, uint8_t source,
                                                        ClOrdIdView clordid, uint32_t at) {
  if (source != static_cast<uint8_t>(OrderSource::kRule) &&
      source != static_cast<uint8_t>(OrderSource::kHost)) {
    return fail(Error::Code::kUnknownOrder, at, source);
  }
  ev.source = OrderSource{source};
  std::size_t n = 0;
  if (ev.source == OrderSource::kHost) {
    ev.rule = 0;
    uint32_t named = 0;
    Slot* slot = find(clordid, named);
    if (slot == nullptr) return fail(Error::Code::kUnknownOrder, at, named);
    ev.id = slot->id;
    if (ev.fate == OrderFate::kSent) {
      // B18: every host order sent before this one and still pending lost its reject.
      const auto lost = lose_before(slot->id, at);
      if (!lost) return std::unexpected(lost.error());
      n = *lost;
    }
    resolve(*slot);
  }
  if (ev.fate == OrderFate::kSent) {
    ++spent_;
    max_user_ref_ = std::max(max_user_ref_, ev.user_ref);
  } else if (ev.reason == RiskReason::kKill || ev.reason == RiskReason::kTxOff) {
    ++spent_;  // a cancel spent one; B17
  }
  events_.at(n++) = ev;
  return std::span<const OrderEvent>(events_.data(), n);
}

Result<std::span<const OrderEvent>> OrderGateway::on_entry(const Entry& entry) {
  if (error_) return std::unexpected(*error_);
  // First the flag: a lost reject's flag may be on this entry, whatever its kind.
  if (entry.overflow_before()) {
    for (OrderId j = oldest_; j < next_; ++j) {
      if (Slot* s = pending_slot(j); s != nullptr) s->flagged = true;
    }
  }
  const uint32_t at = entry.ring_idx();
  switch (entry.kind()) {
    case desc::Kind::ORDER_SENT: {
      const auto e = entry.as<desc::OrderSentEntry>();
      return place(OrderEvent{.fate = OrderFate::kSent,
                              .rule = e.rule,
                              .user_ref = e.user_ref,
                              .ts = e.tx_ts,
                              .cfg_epoch = entry.cfg_epoch(),
                              .order = fields(e)},
                   e.source, e.clordid, at);
    }
    case desc::Kind::RISK_REJECT: {
      const auto e = entry.as<desc::RiskRejectEntry>();
      return place(OrderEvent{.fate = OrderFate::kRejected,
                              .rule = e.rule,
                              .reason = RiskReason{e.reason},
                              .ts = e.reject_ts,
                              .cfg_epoch = entry.cfg_epoch(),
                              .order = fields(e)},
                   e.source, e.clordid, at);
    }
    default:
      return {};
  }
}

namespace {

Error timeout(uint32_t addr, uint64_t value) {
  return Error{.code = Error::Code::kTimeout, .addr = addr, .value = static_cast<uint32_t>(value)};
}

}  // namespace

// risk_check's queue empty, cancels drained (B12): TX_USERREF_NEXT with the core's own value.
Result<void> OrderGateway::probe_empty(Driver& driver) const {
  for (unsigned i = 0; i < settle_tries_; ++i) {
    const auto r = driver.probe_userref();
    if (r) return {};
    if (r.error().code != Error::Code::kUserrefIgnored) return r;
  }
  return std::unexpected(timeout(csr::kTxStatus.addr(), csr::read(*dev_, csr::kTxStatus)));
}

// Every order entry committed: RING_COMMIT_ENTRIES of a snapshot with RING_ORDER_QUEUED = 0.
Result<uint64_t> OrderGateway::committed(Driver& driver) const {
  for (unsigned i = 0;; ++i) {
    const auto s = driver.snapshot();
    if (!s) return std::unexpected(s.error());
    if (s->ring.order_queued == 0) return s->ring.commit_entries;
    if (i + 1 >= settle_tries_)
      return std::unexpected(timeout(csr::kRingOrderQueued.addr(), s->ring.order_queued));
  }
}

// Every committed entry in memory (B11).
Result<void> OrderGateway::written(Driver& driver, uint64_t committed) const {
  for (unsigned i = 0;; ++i) {
    const auto live = driver.live_counts();
    if (!live) return std::unexpected(live.error());
    if (live->ring_bresp_err != 0) {
      return std::unexpected(Error{.code = Error::Code::kRingWriteError,
                                   .addr = decltype(csr::kRingBrespErr)::kLo,
                                   .value = static_cast<uint32_t>(live->ring_bresp_err)});
    }
    if (live->ring_written >= committed) return {};
    if (i + 1 >= settle_tries_)
      return std::unexpected(timeout(decltype(csr::kRingWritten)::kLo, live->ring_written));
  }
}

Result<uint32_t> OrderGateway::reconcile_begin(Driver& driver) {
  if (error_) return std::unexpected(*error_);
  if (auto r = driver.set_kill(true); !r) return std::unexpected(r.error());
  if (auto r = probe_empty(driver); !r) return std::unexpected(r.error());
  const auto c = committed(driver);
  if (!c) return std::unexpected(c.error());
  if (auto r = written(driver, *c); !r) return std::unexpected(r.error());
  const uint32_t done = csr::read(*dev_, csr::kRingDoneIdx);
  reconcile_ = Reconcile{.done_idx = done, .below = next_};
  return done;
}

Result<std::span<const OrderEvent>> OrderGateway::reconcile_end(uint32_t consumed) {
  if (error_) return std::unexpected(*error_);
  const auto not_yet = [](uint32_t value) {
    return std::unexpected(
        Error{.code = Error::Code::kNotCaughtUp, .addr = csr::kRingDoneIdx.addr(), .value = value});
  };
  if (!reconcile_) return not_yet(kNotOurs);
  const Reconcile rec = *reconcile_;
  if (static_cast<int32_t>(consumed - rec.done_idx) < 0) return not_yet(rec.done_idx);
  const std::size_t n = close_pending(rec.below, OrderFate::kLost, LostBy::kReconcile);
  reconcile_.reset();
  return std::span<const OrderEvent>(events_.data(), n);
}

std::size_t OrderGateway::close_pending(OrderId below, OrderFate fate, LostBy lost_by) {
  std::size_t n = 0;
  for (OrderId j = oldest_; j < below; ++j) {
    Slot* s = pending_slot(j);
    if (s == nullptr) continue;
    events_.at(n++) = OrderEvent{
        .fate = fate, .source = OrderSource::kHost, .id = j, .lost_by = lost_by, .order = s->order};
    resolve(*s);
  }
  return n;
}

Result<std::span<const OrderEvent>> OrderGateway::after_reset(Driver& driver,
                                                              const EventRing& ring) {
  credit_ = 0;  // B8
  const auto refuse = [](Error::Code code, uint32_t addr, uint32_t value) {
    return std::unexpected(Error{.code = code, .addr = addr, .value = value});
  };
  if (error_) return std::unexpected(*error_);
  if (ring.error()) return std::unexpected(*ring.error());
  if (ring.next_ready()) {
    return refuse(Error::Code::kNotCaughtUp, csr::kConsIdx.addr(),
                  static_cast<uint32_t>(ring.index()));
  }
  const std::optional<OrderPathConfig>& order = driver.config().order;
  if (!order) return refuse(Error::Code::kNoOrderPath, csr::kTxUserrefNext.addr(), 0);
  const uint64_t next =
      std::max(uint64_t{max_user_ref_} + 1, uint64_t{order->userref_next}) + kResetUnseenSent;
  if (next > UINT32_MAX)
    return refuse(Error::Code::kUserrefExhausted, csr::kTxUserrefNext.addr(), max_user_ref_);
  driver.keep_fresh_userref(static_cast<uint32_t>(next));
  const std::size_t n = close_pending(next_, OrderFate::kUnresolved, LostBy::kNone);
  spent_ += n;  // B17: unknown counts as spent
  reconcile_.reset();
  return std::span<const OrderEvent>(events_.data(), n);
}

}  // namespace hft

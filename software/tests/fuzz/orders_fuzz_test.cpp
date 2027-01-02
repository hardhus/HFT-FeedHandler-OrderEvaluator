// The order side on random input (audit/26 S4): OrderGateway and the whole Loop, on entries the
// core writes and, rarely, on ones it cannot. No golden here (tests/replay has it): every order has
// one fate, no account passes its limit, and after a permanent error nothing trades any more.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "exposure.hpp"
#include "fuzz.hpp"
#include "gen/event_desc.h"
#include "hft/book.hpp"
#include "hft/config.hpp"
#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/itch.hpp"
#include "hft/order_gateway.hpp"
#include "imbalance.hpp"
#include "loop.hpp"
#include "run_state.hpp"
#include "threshold_taker.hpp"
#include "trading_state.hpp"

namespace hft {
namespace {

using fuzz::Rng;

constexpr unsigned kLog2 = 4;
constexpr std::size_t kSlots = std::size_t{1} << kLog2;

template <class T>
T must(Result<T> r) {
  if (!r) throw std::runtime_error(to_string(r.error()));
  return *std::move(r);
}

// A core that loads and takes orders; the kill switch and the arm commands it was given.
class Core final : public Device {
 public:
  void csr_write32(uint32_t addr, uint32_t value) override {
    if (addr == csr::kRiskCtrl.addr()) state_.killed = value == csr::RiskCtrlKill::put(1);
    if (addr == csr::kRuleArm.addr()) {
      ++state_.arms;
      state_.armed = true;
    }
    if (addr == csr::kRuleDisarm.addr()) state_.armed = false;
  }
  uint32_t csr_read32(uint32_t addr) override {
    if (addr == csr::kId.addr()) return kCoreId;
    if (addr == csr::kVersion.addr()) return 0x0005'0005;
    if (addr == csr::kTxStatus.addr()) return 1;  // cfg_valid
    if (addr == csr::kMboxSpace.addr()) return state_.space;
    return 0;
  }
  std::span<std::byte> event_ring_memory() override { return bytes_; }
  [[nodiscard]] uint64_t ring_iova() const override { return 0x1'0000'1000; }

  void put(uint64_t k, const fuzz::Bytes& entry) {
    const auto at = static_cast<std::ptrdiff_t>((k % kSlots) * desc::kEntryBytes);
    std::ranges::copy(entry, std::next(bytes_.begin(), at));
  }

  struct State {
    bool killed = false;
    bool armed = false;
    uint64_t arms = 0;    // given and not answered by an entry of the rule
    uint32_t space = 16;  // MBOX_SPACE
  };
  State& state() { return state_; }

 private:
  State state_;
  alignas(desc::kEntryBytes) std::array<std::byte, kSlots * desc::kEntryBytes> bytes_{};
};

// An order entry of the core: E is OrderSentEntry or RiskRejectEntry.
template <class E>
E order_entry(OrderSource source, const ClOrdId& id, uint32_t qty) {
  E e{};
  e.kind = static_cast<uint8_t>(std::is_same_v<E, desc::OrderSentEntry> ? desc::Kind::ORDER_SENT
                                                                        : desc::Kind::RISK_REJECT);
  e.source = std::to_underlying(source);
  e.side = 'B';
  e.qty = qty;
  std::ranges::transform(id, std::span(e.clordid).begin(),
                         [](uint8_t c) { return static_cast<char>(c); });
  return e;
}

// ---- the gateway -------------------------------------------------------------------------------

struct GatewayReached {
  uint64_t sent = 0, rejected = 0, lost = 0, full = 0, unknown = 0, unflagged = 0;
};

// What the test knows of an order it sent and has no fate of.
struct Mine {
  HostOrder order;
  bool flagged = false;
};
using Orders = std::map<OrderId, Mine>;

Entry gateway_entry(Rng& r, const OrderGateway& gw, const Orders& mine) {
  if (r.one_in(200)) {
    auto e = fuzz::noise(r).as<desc::OrderSentEntry>();
    e.kind = static_cast<uint8_t>(5 + r.below(2));
    return fuzz::entry(e);
  }
  const auto flags = static_cast<uint8_t>(r.one_in(6) ? desc::kFlag_overflow_before : 0);
  if (mine.empty() || r.one_in(5)) {
    desc::EosEntry e{};
    e.kind = static_cast<uint8_t>(1 + r.below(4));
    e.flags = flags;
    return fuzz::entry(e);
  }
  // Mostly the oldest; a later one tells that those before it lost their entries.
  const auto later = r.one_in(12) ? r.below(mine.size()) : 0;
  const OrderId id = std::next(mine.begin(), static_cast<std::ptrdiff_t>(later))->first;
  ClOrdId name = gw.clordid(id);
  if (r.one_in(150)) name.at(r.below(name.size())) = r.byte();
  const auto source = r.one_in(10) ? OrderSource::kRule : OrderSource::kHost;
  if (r.one_in(3)) {
    auto e = order_entry<desc::RiskRejectEntry>(source, name, 1);
    e.flags = flags;
    e.reason = static_cast<uint8_t>(r.one_in(20) ? r.byte() : 1 + r.below(10));
    return fuzz::entry(e);
  }
  auto e = order_entry<desc::OrderSentEntry>(source, name, 1);
  e.flags = flags;
  e.user_ref = static_cast<uint32_t>(r.bits());
  return fuzz::entry(e);
}

void check_refused(const Error& error, const Entry& e, const OrderGateway& gw, const Orders& mine,
                   GatewayReached& reached) {
  ASSERT_TRUE(e.kind() == desc::Kind::ORDER_SENT || e.kind() == desc::Kind::RISK_REJECT);
  ASSERT_EQ(error.addr, e.ring_idx());
  const auto fields = e.as<desc::OrderSentEntry>();  // the same places in both kinds
  if (error.code == Error::Code::kLostUnflagged) {
    ++reached.unflagged;
    ASSERT_TRUE(std::ranges::any_of(mine, [&](const auto& m) {
      return static_cast<uint32_t>(m.first) == error.value && !m.second.flagged;
    }));
    return;
  }
  ASSERT_EQ(error.code, Error::Code::kUnknownOrder);
  ++reached.unknown;
  if (fields.source != std::to_underlying(OrderSource::kHost)) {
    ASSERT_NE(fields.source, std::to_underlying(OrderSource::kRule));
    return;
  }
  for (const auto& [id, m] : mine) {
    ASSERT_FALSE(std::ranges::equal(
        gw.clordid(id),
        std::span(e.bytes()).subspan(offsetof(desc::OrderSentEntry, clordid), kClOrdIdBytes), {},
        {}, [](std::byte b) { return std::to_integer<uint8_t>(b); }))
        << "pending order " << id << " is unknown";
  }
}

// The fates of one entry: the Lost orders in send order, then the entry's own.
void check_fates(std::span<const OrderEvent> events, const Entry& e, const OrderGateway& gw,
                 Orders& mine, GatewayReached& reached) {
  const bool order = e.kind() == desc::Kind::ORDER_SENT || e.kind() == desc::Kind::RISK_REJECT;
  ASSERT_EQ(events.empty(), !order);
  for (std::size_t i = 0; i < events.size(); ++i) {
    const OrderEvent& ev = events[i];
    const bool own = i + 1 == events.size();
    if (own) {
      const bool sent = e.kind() == desc::Kind::ORDER_SENT;
      ASSERT_EQ(ev.fate, sent ? OrderFate::kSent : OrderFate::kRejected);
      ++(sent ? reached.sent : reached.rejected);
      if (ev.source == OrderSource::kRule) return;
      const ClOrdId name = gw.clordid(ev.id);
      ASSERT_TRUE(std::ranges::equal(name, std::to_array(e.as<desc::OrderSentEntry>().clordid), {},
                                     {}, [](char c) { return static_cast<uint8_t>(c); }));
    }
    const auto it = mine.find(ev.id);
    ASSERT_TRUE(it != mine.end()) << "a second fate for order " << ev.id;
    if (!own) {
      ASSERT_EQ(ev.fate, OrderFate::kLost);
      ASSERT_TRUE(it == mine.begin() && it->second.flagged && ev.id < events.back().id);
      ASSERT_EQ(ev.order, it->second.order);
      ++reached.lost;
    }
    mine.erase(it);
  }
}

void one_gateway(Rng& r, GatewayReached& reached) {
  Core dev;
  auto gw =
      must(OrderGateway::create(dev, {.prefix = r.pick<std::string_view>({"AB", "abc", "Z9xY"})}));
  Orders mine;
  const uint64_t hurry = 2 + r.below(3);  // above 2 the table fills
  for (int i = 0; i < 1000; ++i) {
    dev.state().space = static_cast<uint32_t>(r.below(17));
    if (!r.one_in(hurry)) {
      const HostOrder order{.side = r.byte(), .qty = static_cast<uint32_t>(r.bits()), .tif = '3'};
      const OrderId next = gw.next_id();
      if (const auto id = gw.send(order)) {
        ASSERT_EQ(*id, next);
        mine[*id] = {.order = order};
      } else {
        const bool full = id.error().code == Error::Code::kOrderTableFull;
        ASSERT_TRUE(full ? mine.contains(next - kPendingSlots)
                         : id.error().code == Error::Code::kMailboxFull);
        ASSERT_EQ(gw.next_id(), next);
        reached.full += static_cast<uint64_t>(full);
      }
    } else {
      const Entry e = gateway_entry(r, gw, mine);
      if (e.overflow_before()) {
        for (auto& [id, m] : mine) m.flagged = true;
      }
      const uint64_t spent = gw.budget_spent();
      const auto events = gw.on_entry(e);
      if (!events) {
        ASSERT_NO_FATAL_FAILURE(check_refused(events.error(), e, gw, mine, reached));
        ASSERT_EQ(gw.pending(), mine.size());
        ASSERT_EQ(gw.on_entry(fuzz::entry(desc::EosEntry{})).error(), events.error()) << "kept";
        return;
      }
      ASSERT_NO_FATAL_FAILURE(check_fates(*events, e, gw, mine, reached));
      ASSERT_LE(gw.budget_spent() - spent, 1U);
      if (e.kind() == desc::Kind::ORDER_SENT) {
        ASSERT_EQ(gw.budget_spent(), spent + 1);
      }
    }
    ASSERT_EQ(gw.pending(), mine.size());
  }
}

TEST(Fuzz, EveryOrderHasOneFate) {
  GatewayReached reached;
  fuzz::runs(150, [&](Rng& r) { one_gateway(r, reached); });
  if (!fuzz::own_runs()) return;
  EXPECT_GT(reached.sent, 1000U);
  EXPECT_GT(reached.rejected, 500U);
  EXPECT_GT(reached.lost, 100U);
  EXPECT_GT(reached.full, 100U);
  EXPECT_GT(reached.unknown, 20U);
  EXPECT_GT(reached.unflagged, 20U);
}

// ---- the loop ----------------------------------------------------------------------------------

constexpr uint16_t kLocate = 5;
constexpr std::array<uint16_t, 1> kLocates{kLocate};
constexpr itch::Stock kStock{'A', 'A', 'P', 'L', ' ', ' ', ' ', ' '};
constexpr uint32_t kTakerQty = 100;

Config config() {
  Config c;
  c.ring.size_log2 = kLog2;
  c.order.emplace().userref_next = 1;
  return c;
}

struct LoopReached {
  uint64_t entries = 0, host_orders = 0, rule_orders = 0, stops = 0;
  std::map<Error::Code, uint64_t> errors;
};

// A host at work, and the core that writes its ring.
class Host {
 public:
  Host(Rng& r, LoopReached& reached)
      : r_(&r),
        reached_(&reached),
        limit_(r.pick<uint64_t>({300, 5000})),
        driver_(dev_, config()),
        ring_(loaded()),
        gateway_(must(OrderGateway::create(dev_, {.prefix = "AB"}))),
        book_(must(Book::create({.locates = kLocates, .levels = 8, .orders = 40}))),
        symbols_{{{.state = apps::TradingState(kLocate, kStock),
                   .taker = must(apps::ThresholdTaker::create({.locate = kLocate,
                                                               .slot = 3,
                                                               .threshold = 1000,
                                                               .min_shares = 10,
                                                               .qty = kTakerQty,
                                                               .max_buy = limit_})),
                   .imbalance = must(apps::Imbalance::create({.locate = kLocate,
                                                              .stock = kStock,
                                                              .qty = 80,
                                                              .enter = 500,
                                                              .exit = 200,
                                                              .max_spread = 20,
                                                              .max_buy = limit_,
                                                              .inventory = limit_}))}}},
        loop_(must(apps::Loop::create(driver_, ring_, gateway_, book_, symbols_))) {}

  void run() {
    ASSERT_TRUE(loop_.start().has_value());
    for (int i = 0; i < 600; ++i) {
      if (r_->one_in(40)) {
        ASSERT_NO_FATAL_FAILURE(owner());
      }
      dev_.put(ring_.index(), next());
      const OrderId sent = gateway_.next_id();
      const uint64_t k = ring_.index();
      const bool trading = imbalance().state().running();
      const auto got = loop_.step();
      ASSERT_NO_FATAL_FAILURE(accounts());
      ASSERT_TRUE(!refused_ || !got) << "an entry no core writes was taken";
      if (!got) {
        ASSERT_NO_FATAL_FAILURE(stays_down(got.error()));
        return;
      }
      if (!*got) {  // a broken phase: the entry never comes
        ASSERT_EQ(ring_.index(), k);
        return;
      }
      ASSERT_EQ(ring_.index(), k + 1);
      ASSERT_EQ(loop_.error(), std::nullopt);
      ++reached_->entries;
      if (!trading) {
        ASSERT_EQ(gateway_.next_id(), sent) << "an order while paused";
      }
      reached_->host_orders += gateway_.next_id() - sent;
      ASSERT_EQ(gateway_.pending(), imbalance().pending() ? 1U : 0U);
      if (broken_) {
        // It may look like an order of the rule, or hide one: the host can only believe it.
        dev_.state().arms = taker().holds();
        dev_.state().armed = dev_.state().armed && dev_.state().arms > 0;
      }
      ASSERT_EQ(dev_.state().arms, taker().holds());
      if (!taker().state().running()) {
        ASSERT_FALSE(dev_.state().armed);
      }
    }
  }

 private:
  EventRing loaded() {
    if (const auto r = driver_.load(); !r) throw std::runtime_error(to_string(r.error()));
    return must(EventRing::create(dev_, kLog2));
  }
  [[nodiscard]] const apps::ThresholdTaker& taker() const { return there(symbols_.at(0).taker); }
  [[nodiscard]] const apps::Imbalance& imbalance() const { return there(symbols_.at(0).imbalance); }
  template <class T>
  static const T& there(const std::optional<T>& strategy) {
    if (!strategy) throw std::logic_error("both strategies");
    return *strategy;
  }

  // Held + spent never passes a limit, and what the rule holds is its open arm commands'.
  void accounts() const {
    for (const apps::Exposure* x : {&taker().exposure(), &imbalance().exposure(book::Side::kBid),
                                    &imbalance().exposure(book::Side::kAsk)}) {
      ASSERT_LE(x->held(), limit_);
      ASSERT_LE(x->spent(), limit_ - x->held());
    }
    ASSERT_EQ(taker().exposure().held(), taker().holds() * kTakerQty);
  }

  // After a permanent error: killed, disarmed, nobody runs, and nothing brings it back.
  void stays_down(const Error& error) {
    ++reached_->errors[error.code];
    const uint64_t k = ring_.index();
    const OrderId sent = gateway_.next_id();
    for (int i = 0; i < 3; ++i) {
      ASSERT_EQ(loop_.error(), error);
      ASSERT_TRUE(dev_.state().killed && driver_.killed() && !dev_.state().armed);
      ASSERT_FALSE(taker().state().running() || imbalance().state().running());
      ASSERT_EQ(loop_.resume().error(), error);
      dev_.put(k, next());
      ASSERT_EQ(loop_.step().error(), error);
      ASSERT_EQ(ring_.index(), k);
      ASSERT_EQ(gateway_.next_id(), sent);
    }
  }

  void owner() {
    if (r_->one_in(3)) {
      ++reached_->stops;
      ASSERT_TRUE(loop_.stop().has_value());
      ASSERT_TRUE(dev_.state().killed && !dev_.state().armed);
    } else if (r_->one_in(4)) {
      ASSERT_TRUE(loop_.confirm_open(0).has_value());
    } else {
      ASSERT_TRUE(loop_.resume().has_value());
      ASSERT_FALSE(dev_.state().killed);
    }
  }

  // The next entry, one time in 400 with a bit of it turned over, in its place in the ring.
  fuzz::Bytes next() {
    broken_ = refused_ = false;
    auto e = std::bit_cast<desc::EosEntry>(body());
    const uint64_t k = ring_.index();
    e.seq = ++seq_;
    e.ring_idx = static_cast<uint32_t>(k);
    if (r_->one_in(150)) e.flags = desc::kFlag_overflow_before;
    const bool phase = ((k >> kLog2) & 1U) == 0;
    e.ctrl0 = e.ctrl1 =
        static_cast<uint8_t>(desc::kVersion | (phase ? desc::kCtrlPhase : uint8_t{0}));
    auto b = std::bit_cast<fuzz::Bytes>(e);
    if (r_->one_in(400)) {
      broken_ = true;  // half of them where EventRing looks
      refused_ = false;
      const std::size_t at =
          r_->one_in(2) ? r_->below(b.size()) : offsetof(desc::EosEntry, ring_idx) + r_->below(5);
      b.at(at) ^= std::byte{static_cast<uint8_t>(1U << r_->below(8))};
    }
    return b;
  }

  fuzz::Bytes body() {
    if (r_->one_in(150)) day_ = 0;
    if (day_ < 4) return opening();
    if (gateway_.pending() > 0 && r_->one_in(4)) return host_answer();
    if (dev_.state().arms > 0 && r_->one_in(12)) return rule_answer();
    if (r_->one_in(400)) return wrong();
    if (r_->one_in(200)) {
      desc::GapEntry gap{};
      gap.kind = static_cast<uint8_t>(desc::Kind::GAP);
      gap.first_seq = seq_;
      return std::bit_cast<fuzz::Bytes>(gap);
    }
    return market();
  }

  // The day's start: S 'O', R, S 'Q', H 'T'.
  fuzz::Bytes opening() {
    desc::ItchRawEntry m{};
    m.kind = static_cast<uint8_t>(desc::Kind::ITCH_RAW);
    m.itch_class = std::to_underlying(itch::Class::kAdmin);
    const std::span<uint8_t> b(m.raw_lo);
    const std::size_t at = day_++;
    b[0] = static_cast<uint8_t>(std::string_view("SRSH").at(at));
    m.len = std::array<uint8_t, 4>{12, 39, 12, 25}.at(at);
    b[2] = kLocate;
    if (at == 0) refs_.clear();
    if (at % 2 == 0) {
      b[11] = at == 0 ? 'O' : 'Q';
    } else {
      std::ranges::copy(kStock, b.subspan(11).begin());
      b[19] = 'T';
    }
    return std::bit_cast<fuzz::Bytes>(m);
  }

  // Orders that come and go around one price: the top changes often, and leans both ways.
  fuzz::Bytes market() {
    desc::ItchEntry m{};
    m.kind = static_cast<uint8_t>(desc::Kind::ITCH);
    m.locate = kLocate;
    if (refs_.size() > 12 || (!refs_.empty() && r_->one_in(3))) {
      const auto at = static_cast<std::ptrdiff_t>(r_->below(refs_.size()));
      m.msg_type = 'D';
      m.order_ref = refs_[static_cast<std::size_t>(at)];
      refs_.erase(refs_.begin() + at);
      return std::bit_cast<fuzz::Bytes>(m);
    }
    m.msg_type = 'A';
    m.order_ref = ++last_ref_;
    refs_.push_back(last_ref_);
    m.side = r_->pick("BS");
    m.shares = 100 * (1 + r_->below(9));
    m.price = static_cast<uint32_t>(m.side == 'B' ? 1000 - r_->below(3) : 1001 + r_->below(3));
    return std::bit_cast<fuzz::Bytes>(m);
  }

  template <class E>
  fuzz::Bytes reject(E e) {
    // Mostly the reasons that do not stop a strategy for the day.
    e.reason = std::to_underlying(r_->one_in(60) ? RiskReason::kQty : RiskReason::kRate);
    return std::bit_cast<fuzz::Bytes>(e);
  }
  fuzz::Bytes host_answer() {
    const ClOrdId id = gateway_.clordid(gateway_.next_id() - 1);  // one at a time is pending
    if (r_->one_in(2))
      return reject(order_entry<desc::RiskRejectEntry>(OrderSource::kHost, id, 80));
    return std::bit_cast<fuzz::Bytes>(
        order_entry<desc::OrderSentEntry>(OrderSource::kHost, id, 80));
  }
  fuzz::Bytes rule_answer() {
    // The rule disarms itself when it fires; with more arm commands open it may be an earlier
    // one's.
    if (--dev_.state().arms == 0) dev_.state().armed = false;
    ++reached_->rule_orders;
    const auto qty = static_cast<uint32_t>(1 + r_->below(kTakerQty));
    if (r_->one_in(2)) {
      auto e = order_entry<desc::RiskRejectEntry>(OrderSource::kRule, {}, qty);
      e.rule = 3;
      return reject(e);
    }
    auto e = order_entry<desc::OrderSentEntry>(OrderSource::kRule, {}, qty);
    e.rule = 3;
    return std::bit_cast<fuzz::Bytes>(e);
  }

  // An entry no core writes: an order nobody sent, no or too many shares, a broken message, noise.
  fuzz::Bytes wrong() {
    broken_ = true;
    const uint64_t what = r_->below(4);
    refused_ = what < 3;
    switch (what) {
      case 0:
        return std::bit_cast<fuzz::Bytes>(order_entry<desc::OrderSentEntry>(
            OrderSource::kHost, gateway_.clordid(gateway_.next_id() + r_->below(100)), 80));
      case 1: {
        auto e = order_entry<desc::OrderSentEntry>(OrderSource::kRule, {},
                                                   r_->pick<uint32_t>({0, kTakerQty + 1}));
        e.rule = 3;
        return std::bit_cast<fuzz::Bytes>(e);
      }
      case 2: {
        desc::ItchEntry m{};
        m.kind = static_cast<uint8_t>(desc::Kind::ITCH);
        m.msg_type = 'S';
        return std::bit_cast<fuzz::Bytes>(m);
      }
      default: {
        auto e = fuzz::noise(*r_).as<desc::EosEntry>();
        e.kind = static_cast<uint8_t>(1 + r_->below(6));
        return std::bit_cast<fuzz::Bytes>(e);
      }
    }
  }

  Rng* r_;
  LoopReached* reached_;
  uint64_t limit_;  // of every account; the small one fills up
  Core dev_;
  Driver driver_;
  EventRing ring_;
  OrderGateway gateway_;
  Book book_;
  std::array<apps::Symbol, 1> symbols_;
  apps::Loop loop_;
  bool broken_ = false;   // the last entry is not one the core writes
  bool refused_ = false;  // and the host must see it
  uint64_t seq_ = 0;
  std::size_t day_ = 0;  // the entries of the day's start already given
  uint64_t last_ref_ = 0;
  std::vector<uint64_t> refs_;
};

TEST(Fuzz, TheLoopStopsForGoodAtAPermanentError) {
  LoopReached reached;
  fuzz::runs(150, [&](Rng& r) { std::make_unique<Host>(r, reached)->run(); });
  if (!fuzz::own_runs()) return;
  EXPECT_GT(reached.entries, 10'000U);
  EXPECT_GT(reached.host_orders, 300U);
  EXPECT_GT(reached.rule_orders, 300U);
  EXPECT_GT(reached.stops, 50U);
  for (const auto code : {Error::Code::kUnknownOrder, Error::Code::kStrategyOrder,
                          Error::Code::kItchEntry, Error::Code::kRingIdx}) {
    EXPECT_GE(reached.errors[code], 3U) << to_string(Error{.code = code, .addr = 0, .value = 0});
  }
}

}  // namespace
}  // namespace hft

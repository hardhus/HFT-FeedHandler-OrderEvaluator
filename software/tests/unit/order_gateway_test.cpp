// hft::OrderGateway's send path (audit/22 S3): the mailbox writes, MBOX_SPACE's sends, the ClOrdID
// and the pending slots, against a mock device.
#include "hft/order_gateway.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "gen/event_desc.h"
#include "hft/config.hpp"
#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/ring_region.hpp"
#include "mock_device.hpp"

namespace {

using hft::ClOrdId;
using hft::Error;
using hft::HostOrder;
using hft::OrderGateway;
using testing::_;
using testing::InSequence;
using testing::NiceMock;
using testing::Return;
namespace csr = hft::csr;

constexpr uint32_t kClordidBase = decltype(csr::kMboxClordid)::kBase;

OrderGateway gateway(hft::Device& dev, std::string_view prefix = "AB", unsigned settle_tries = 3) {
  auto g = OrderGateway::create(dev, {.prefix = prefix, .settle_tries = settle_tries});
  if (!g) throw std::runtime_error("create: " + hft::to_string(g.error()));
  return std::move(*g);
}

ClOrdId bytes(std::string_view s) {
  ClOrdId c{};
  for (std::size_t i = 0; i < c.size(); ++i) c.at(i) = static_cast<uint8_t>(s.at(i));
  return c;
}

HostOrder order() {
  return HostOrder{.side = 'S',
                   .qty = 250,
                   .price = 1'234'500,
                   .locate = 7,
                   .stock = {'A', 'A', 'P', 'L', ' ', ' ', ' ', ' '},
                   .tif = '3'};
}

TEST(OrderGateway, RefusesAPrefixTheClOrdIdCannotTake) {
  NiceMock<hft::MockDevice> dev;
  EXPECT_CALL(dev, csr_read32(_)).Times(0);
  EXPECT_CALL(dev, csr_write32(_, _)).Times(0);
  const auto refused = [&](std::string_view prefix, uint32_t value) {
    const auto g = OrderGateway::create(dev, {.prefix = prefix});
    ASSERT_FALSE(g.has_value()) << prefix;
    EXPECT_EQ(g.error(),
              (Error{.code = Error::Code::kBadConfig, .addr = kClordidBase, .value = value}))
        << prefix;
  };
  refused("", 0);
  refused("A", 0);
  refused("ABCDE", 0);  // 10 digits leave 4 bytes
  refused("HW", 0);     // the core's own orders
  refused("HW1", 0);
  refused("A-", '-');
  refused("AB ", ' ');
  for (const std::string_view ok : {"AB", "hw", "H1", "Zz09"})
    EXPECT_TRUE(OrderGateway::create(dev, {.prefix = ok}).has_value()) << ok;
}

TEST(OrderGateway, MakesTheClOrdIdFromThePrefixAndTheOrderId) {
  NiceMock<hft::MockDevice> dev;
  const OrderGateway g = gateway(dev);
  EXPECT_EQ(g.clordid(0), bytes("AB0000000000  "));
  EXPECT_EQ(g.clordid(37), bytes("AB0000000011  "));
  EXPECT_EQ(g.clordid(35), bytes("AB000000000Z  "));
  EXPECT_EQ(g.clordid(3'656'158'440'062'975), bytes("ABZZZZZZZZZZ  "));  // 36^10 - 1
  EXPECT_EQ(gateway(dev, "Q1x9").clordid(36), bytes("Q1x90000000010"));
}

// Field by field, MBOX_SEND last; stock and ClOrdID bytes in wire order, the first in [31:24].
TEST(OrderGateway, WritesTheOrderFieldByFieldThenSends) {
  NiceMock<hft::MockDevice> dev;
  ON_CALL(dev, csr_read32(csr::kMboxSpace.addr())).WillByDefault(Return(16));
  OrderGateway g = gateway(dev);
  {
    const InSequence seq;
    EXPECT_CALL(dev, csr_read32(csr::kMboxSpace.addr()));
    EXPECT_CALL(dev, csr_write32(csr::kMboxSide.addr(), 'S'));
    EXPECT_CALL(dev, csr_write32(csr::kMboxQty.addr(), 250));
    EXPECT_CALL(dev, csr_write32(csr::kMboxPrice.addr(), 1'234'500));
    EXPECT_CALL(dev, csr_write32(csr::kMboxLocate.addr(), 7));
    EXPECT_CALL(dev, csr_write32(csr::kMboxStock0.addr(), 0x4141'504C));  // "AAPL"
    EXPECT_CALL(dev, csr_write32(csr::kMboxStock1.addr(), 0x2020'2020));
    EXPECT_CALL(dev, csr_write32(csr::kMboxTif.addr(), '3'));
    EXPECT_CALL(dev, csr_write32(kClordidBase, 0x4142'3030));  // "AB00"
    EXPECT_CALL(dev, csr_write32(kClordidBase + 4, 0x3030'3030));
    EXPECT_CALL(dev, csr_write32(kClordidBase + 8, 0x3030'3030));
    EXPECT_CALL(dev, csr_write32(csr::kMboxClordidTail.addr(), 0x2020'0000));
    EXPECT_CALL(dev, csr_write32(csr::kMboxSend.addr(), 1));
  }
  EXPECT_EQ(g.send(order()), 0);
  EXPECT_EQ(g.next_id(), 1);
  EXPECT_EQ(g.pending(), 1);
}

TEST(OrderGateway, EachOrderCarriesItsOwnOrderId) {
  NiceMock<hft::MockDevice> dev;
  ON_CALL(dev, csr_read32(csr::kMboxSpace.addr())).WillByDefault(Return(16));
  OrderGateway g = gateway(dev);
  EXPECT_CALL(dev, csr_write32(_, _)).Times(testing::AnyNumber());  // the others
  {
    const InSequence seq;
    EXPECT_CALL(dev, csr_write32(kClordidBase + 8, 0x3030'3030));  // "0000"
    EXPECT_CALL(dev, csr_write32(kClordidBase + 8, 0x3030'3031));  // "0001"
    EXPECT_CALL(dev, csr_write32(kClordidBase + 8, 0x3030'3032));
  }
  for (hft::OrderId i = 0; i < 3; ++i) EXPECT_EQ(g.send(order()), i);
}

// MBOX_SPACE = k: the next k sends fit; it is read again only when they are used. With none free
// the send writes nothing and the OrderId is not used.
TEST(OrderGateway, ReadsMboxSpaceOnlyWhenTheSendsItAllowedAreUsed) {
  NiceMock<hft::MockDevice> dev;
  EXPECT_CALL(dev, csr_write32(_, _)).Times(testing::AnyNumber());  // the others
  EXPECT_CALL(dev, csr_read32(csr::kMboxSpace.addr()))
      .WillOnce(Return(3))
      .WillOnce(Return(0))
      .WillOnce(Return(0x22))  // 5 bits: 2
      .WillOnce(Return(0));
  EXPECT_CALL(dev, csr_write32(csr::kMboxSend.addr(), 1)).Times(5);
  OrderGateway g = gateway(dev);
  for (hft::OrderId i = 0; i < 3; ++i) EXPECT_EQ(g.send(order()), i);
  EXPECT_EQ(g.send(order()).error(),
            (Error{.code = Error::Code::kMailboxFull, .addr = csr::kMboxSpace.addr(), .value = 0}));
  EXPECT_EQ(g.next_id(), 3);
  EXPECT_EQ(g.pending(), 3);
  EXPECT_EQ(g.send(order()), 3);
  EXPECT_EQ(g.send(order()), 4);
  EXPECT_FALSE(g.send(order()).has_value());  // read again after the 2
}

TEST(OrderGateway, AMailboxFullSendWritesNothing) {
  NiceMock<hft::MockDevice> dev;
  EXPECT_CALL(dev, csr_read32(csr::kMboxSpace.addr())).WillOnce(Return(0));
  EXPECT_CALL(dev, csr_write32(_, _)).Times(0);
  OrderGateway g = gateway(dev);
  EXPECT_FALSE(g.send(order()).has_value());
}

// ---- Fates (audit/22 S4) ----

namespace desc = hft::desc;
using hft::OrderEvent;
using hft::OrderFate;
using hft::OrderSource;
using hft::RiskReason;

constexpr unsigned kRingLog2 = 6;

// A core in front of the gateway: MBOX_SPACE always 16, and a ring the test writes entries into
// as the core would, read back through EventRing.
class Core {
 public:
  Core()
      : region_(make_region()),
        ring_(make_ring(dev_, region_, regs_)),
        gw_(gateway(dev_)),
        driver_(dev_, order_path()) {}

  // Reads of addr give values in turn, the last one from then on; other registers read 0, but
  // STATS_SEQ, which changes at every read (each snapshot lands at once). Every access is logged.
  struct Regs {
    std::map<uint32_t, std::deque<uint32_t>> script;
    uint32_t stats_seq = 0;
    std::vector<std::tuple<char, uint32_t, uint32_t>> log;  // 'r' or 'w', addr, value
    uint32_t read(uint32_t addr) {
      uint32_t v = 0;
      if (addr == csr::kStatsSeq.addr()) {
        v = ++stats_seq;
      } else if (const auto it = script.find(addr); it != script.end() && !it->second.empty()) {
        v = it->second.front();
        if (it->second.size() > 1) it->second.pop_front();
      }
      log.emplace_back('r', addr, v);
      return v;
    }
  };
  void script(uint32_t addr, std::initializer_list<uint32_t> values) {
    regs_.script[addr] = std::deque<uint32_t>(values);
  }
  // The position in the log of the first access of a kind to addr (and value), or SIZE_MAX.
  std::size_t first(char kind, uint32_t addr, std::optional<uint32_t> value = {}) const {
    for (std::size_t i = 0; i < regs_.log.size(); ++i) {
      const auto& [k, a, v] = regs_.log[i];
      if (k == kind && a == addr && (!value || v == *value)) return i;
    }
    return SIZE_MAX;
  }
  std::vector<uint32_t> writes(uint32_t addr) const {
    std::vector<uint32_t> out;
    for (const auto& [k, a, v] : regs_.log)
      if (k == 'w' && a == addr) out.push_back(v);
    return out;
  }
  std::size_t count(char kind, uint32_t addr) const {
    return static_cast<std::size_t>(std::ranges::count_if(regs_.log, [&](const auto& a) {
      return std::get<0>(a) == kind && std::get<1>(a) == addr;
    }));
  }
  hft::Driver& driver() { return driver_; }
  hft::EventRing& ring() { return ring_; }
  // A Driver with no order path, on the same device.
  hft::Driver feed_only_driver() {
    hft::Config c = order_path();
    c.order.reset();
    return {dev_, c};
  }
  // Driver::load() as a core answers it; the ring starts again at entry 0.
  void load() {
    script(csr::kId.addr(), {hft::kCoreId});
    script(csr::kVersion.addr(), {0x0005'0005});
    script(csr::kTxStatus.addr(), {1});
    if (!driver_.load()) throw std::runtime_error("load");
    ring_.restart();
  }

  OrderGateway& gw() { return gw_; }
  hft::OrderId send() {
    const auto id = gw_.send(order());
    if (!id) throw std::runtime_error("send");
    return *id;
  }

  // Entry k of the run with the common fields set, through the ring.
  template <class E>
  hft::Result<std::span<const OrderEvent>> feed(const E& in, desc::Kind kind, uint8_t flags = 0) {
    write(in, kind, flags);
    hft::Entry entry;
    const auto got = ring_.poll(entry);
    if (!got || !*got) throw std::runtime_error("poll");
    last_idx_ = static_cast<uint32_t>(ring_.index() - 1);
    return gw_.on_entry(entry);
  }
  // The same entry into the ring's memory only, as entry index().
  template <class E>
  void write(const E& in, desc::Kind kind, uint8_t flags = 0) {
    E e = in;
    const uint64_t k = ring_.index();
    e.ring_idx = static_cast<uint32_t>(k);
    e.kind = static_cast<uint8_t>(kind);
    e.flags = flags;
    e.cfg_epoch = 9;
    const bool phase = ((k >> kRingLog2) & 1U) == 0;
    e.ctrl0 = e.ctrl1 =
        static_cast<uint8_t>(desc::kVersion | (phase ? desc::kCtrlPhase : uint8_t{0}));
    const auto img = std::bit_cast<std::array<std::byte, desc::kEntryBytes>>(e);
    const std::size_t at = (k & ((1U << kRingLog2) - 1)) * desc::kEntryBytes;
    std::ranges::copy(img, region_.bytes().subspan(at).begin());
  }

  // Entries as the core writes them; the ClOrdID of a host order is the gateway's.
  auto sent_host(hft::OrderId id, uint32_t user_ref, uint8_t flags = 0) {
    desc::OrderSentEntry e = sent_fields();
    e.user_ref = user_ref;
    e.source = 2;
    put_clordid(e.clordid, gw_.clordid(id));
    return feed(e, desc::Kind::ORDER_SENT, flags);
  }
  auto rejected_host(hft::OrderId id, uint8_t reason, uint8_t flags = 0) {
    desc::RiskRejectEntry e = reject_fields();
    e.reason = reason;
    e.source = 2;
    put_clordid(e.clordid, gw_.clordid(id));
    return feed(e, desc::Kind::RISK_REJECT, flags);
  }
  auto itch(uint8_t flags = 0) { return feed(desc::ItchEntry{}, desc::Kind::ITCH, flags); }
  auto sent_hw(uint32_t user_ref) {
    desc::OrderSentEntry e = sent_fields();
    e.user_ref = user_ref;
    e.source = 1;
    put_clordid(e.clordid, "HW000000000   ");
    return feed(e, desc::Kind::ORDER_SENT);
  }

  static desc::OrderSentEntry sent_fields() {
    desc::OrderSentEntry e{};
    e.side = 'S';
    e.tif = '3';
    e.locate = 7;
    e.qty = 250;
    e.price = 1'234'500;
    std::ranges::copy(std::string_view("AAPL    "), std::span(e.stock).begin());
    e.tx_ts = 0x1234'5678'9ABC;
    return e;
  }
  static desc::RiskRejectEntry reject_fields() {
    desc::RiskRejectEntry e{};
    e.side = 'S';
    e.tif = '3';
    e.locate = 7;
    e.qty = 250;
    e.price = 1'234'500;
    std::ranges::copy(std::string_view("AAPL    "), std::span(e.stock).begin());
    e.reject_ts = 0x55'0000;
    return e;
  }
  static void put_clordid(std::span<char, hft::kClOrdIdBytes> to, const ClOrdId& c) {
    for (std::size_t i = 0; i < c.size(); ++i) to[i] = static_cast<char>(c.at(i));
  }
  static void put_clordid(std::span<char, hft::kClOrdIdBytes> to, std::string_view s) {
    for (std::size_t i = 0; i < hft::kClOrdIdBytes; ++i) to[i] = s.at(i);
  }

  uint32_t last_idx() const { return last_idx_; }

 private:
  static hft::RingRegion make_region() {
    auto r = hft::RingRegion::create(kRingLog2);
    if (!r) throw std::runtime_error("ring region");
    return std::move(*r);
  }
  static hft::Config order_path() {
    hft::Config c;
    c.ring.size_log2 = kRingLog2;
    c.order.emplace().userref_next = 1;
    return c;
  }
  static hft::EventRing make_ring(NiceMock<hft::MockDevice>& dev, hft::RingRegion& region,
                                  Regs& regs) {
    regs.script[csr::kMboxSpace.addr()] = {16};
    ON_CALL(dev, csr_read32(_)).WillByDefault([&regs](uint32_t a) { return regs.read(a); });
    ON_CALL(dev, csr_write32(_, _)).WillByDefault([&regs](uint32_t a, uint32_t v) {
      regs.log.emplace_back('w', a, v);
    });
    ON_CALL(dev, event_ring_memory()).WillByDefault([&region] { return region.bytes(); });
    auto r = hft::EventRing::create(dev, kRingLog2);
    if (!r) throw std::runtime_error("ring");
    return std::move(*r);
  }

  NiceMock<hft::MockDevice> dev_;
  Regs regs_;
  hft::RingRegion region_;
  hft::EventRing ring_;
  OrderGateway gw_;
  hft::Driver driver_;
  uint32_t last_idx_ = 0;
};

std::vector<OrderEvent> events(const hft::Result<std::span<const OrderEvent>>& r) {
  if (!r) throw std::runtime_error("on_entry: " + hft::to_string(r.error()));
  return {r->begin(), r->end()};
}

Error entry_error(Error::Code code, uint32_t at, uint32_t value) {
  return Error{.code = code, .addr = at, .value = value};
}

// B2: host fates come in their own order, matched by ClOrdID; each frees its slot.
TEST(OrderGateway, MatchesEachHostFateByItsClOrdId) {
  Core c;
  for (hft::OrderId i = 0; i < 3; ++i) ASSERT_EQ(c.send(), i);

  const auto r1 = events(c.rejected_host(1, 4));  // LOCATE
  ASSERT_EQ(r1.size(), 1);
  EXPECT_EQ(r1[0].fate, OrderFate::kRejected);
  EXPECT_EQ(r1[0].source, OrderSource::kHost);
  EXPECT_EQ(r1[0].id, 1);
  EXPECT_EQ(r1[0].reason, RiskReason::kLocate);
  EXPECT_EQ(r1[0].ts, 0x55'0000);
  EXPECT_EQ(r1[0].cfg_epoch, 9);
  EXPECT_EQ(r1[0].order, order());
  EXPECT_EQ(c.gw().pending(), 2);

  const auto s0 = events(c.sent_host(0, 7));
  ASSERT_EQ(s0.size(), 1);
  EXPECT_EQ(s0[0].fate, OrderFate::kSent);
  EXPECT_EQ(s0[0].id, 0);
  EXPECT_EQ(s0[0].user_ref, 7);
  EXPECT_EQ(s0[0].ts, 0x1234'5678'9ABC);
  EXPECT_EQ(s0[0].cfg_epoch, 9);
  EXPECT_EQ(s0[0].order, order());

  const auto s2 = events(c.sent_host(2, 8));
  ASSERT_EQ(s2.size(), 1);
  EXPECT_EQ(s2[0].id, 2);
  EXPECT_EQ(c.gw().pending(), 0);
  EXPECT_EQ(c.gw().max_user_ref(), 8);
  EXPECT_EQ(c.gw().budget_spent(), 2);  // the two sent; a LOCATE reject spent nothing
  // The freed slots take new orders.
  for (hft::OrderId i = 3; i < 3 + hft::kPendingSlots; ++i) ASSERT_EQ(c.send(), i);
}

TEST(OrderGateway, GivesHardwareOrdersTheirRule) {
  Core c;
  ASSERT_EQ(c.send(), 0);
  desc::OrderSentEntry s = Core::sent_fields();
  s.source = 1;
  s.rule = 3;
  s.user_ref = 40;
  Core::put_clordid(s.clordid, "HW300000028   ");
  const auto e1 = events(c.feed(s, desc::Kind::ORDER_SENT));
  ASSERT_EQ(e1.size(), 1);  // no Lost: a hardware ORDER_SENT says nothing of host orders
  EXPECT_EQ(e1[0].fate, OrderFate::kSent);
  EXPECT_EQ(e1[0].source, OrderSource::kRule);
  EXPECT_EQ(e1[0].rule, 3);
  EXPECT_EQ(e1[0].user_ref, 40);

  desc::RiskRejectEntry r = Core::reject_fields();
  r.source = 1;
  r.rule = 5;
  r.reason = 8;  // RATE
  Core::put_clordid(r.clordid, "              ");
  const auto e2 = events(c.feed(r, desc::Kind::RISK_REJECT));
  ASSERT_EQ(e2.size(), 1);
  EXPECT_EQ(e2[0].fate, OrderFate::kRejected);
  EXPECT_EQ(e2[0].source, OrderSource::kRule);
  EXPECT_EQ(e2[0].rule, 5);
  EXPECT_EQ(e2[0].reason, RiskReason::kRate);
  EXPECT_EQ(c.gw().pending(), 1);
  EXPECT_EQ(c.gw().max_user_ref(), 40);
  EXPECT_EQ(c.gw().budget_spent(), 1);
  // The largest UserRefNum, not the last one.
  ASSERT_EQ(events(c.sent_host(0, 39)).size(), 1);
  EXPECT_EQ(c.gw().max_user_ref(), 40);
}

// B18: at host order k's ORDER_SENT, the host orders sent before it and still pending lost their
// rejects: Lost in send order, then k. The flag may be on an entry of any kind, or on k's own.
TEST(OrderGateway, ALaterHostSendMakesTheEarlierPendingOrdersLost) {
  Core c;
  for (hft::OrderId i = 0; i < 4; ++i) ASSERT_EQ(c.send(), i);
  EXPECT_TRUE(events(c.itch(desc::kFlag_overflow_before)).empty());
  ASSERT_EQ(events(c.rejected_host(1, 5)).size(), 1);
  const auto e = events(c.sent_host(3, 11));
  ASSERT_EQ(e.size(), 3);
  EXPECT_EQ(e[0].fate, OrderFate::kLost);
  EXPECT_EQ(e[0].id, 0);
  EXPECT_EQ(e[0].lost_by, hft::LostBy::kLaterSend);
  EXPECT_EQ(e[0].order, order());
  EXPECT_EQ(e[0].ts, 0);
  EXPECT_EQ(e[1].fate, OrderFate::kLost);
  EXPECT_EQ(e[1].id, 2);
  EXPECT_EQ(e[2].fate, OrderFate::kSent);
  EXPECT_EQ(e[2].id, 3);
  EXPECT_EQ(c.gw().pending(), 0);
  EXPECT_EQ(c.gw().budget_spent(), 1);  // Lost orders spent nothing

  Core own;
  for (hft::OrderId i = 0; i < 2; ++i) ASSERT_EQ(own.send(), i);
  const auto f = events(own.sent_host(1, 3, desc::kFlag_overflow_before));
  ASSERT_EQ(f.size(), 2);
  EXPECT_EQ(f[0].fate, OrderFate::kLost);
  EXPECT_EQ(f[1].fate, OrderFate::kSent);
}

// A reject or a cancel of k says nothing of the orders before it: they may wait for TX.
TEST(OrderGateway, ARejectOrCancelLeavesTheEarlierOrdersPending) {
  Core c;
  for (hft::OrderId i = 0; i < 2; ++i) ASSERT_EQ(c.send(), i);
  const auto e = events(c.rejected_host(1, 1, desc::kFlag_overflow_before));  // KILL
  ASSERT_EQ(e.size(), 1);
  EXPECT_EQ(e[0].id, 1);
  EXPECT_EQ(c.gw().pending(), 1);
  EXPECT_EQ(c.gw().budget_spent(), 1);                 // KILL and TX_OFF are counted as spent (B17)
  ASSERT_EQ(events(c.rejected_host(0, 2)).size(), 1);  // TX_OFF
  EXPECT_EQ(c.gw().budget_spent(), 2);
  EXPECT_EQ(c.gw().pending(), 0);
}

// ---- reconcile (audit/22 questions 4 and 8, B11, B12) ----

constexpr uint32_t kQueued = csr::kRingOrderQueued.addr();
constexpr uint32_t kCommitLo = decltype(csr::kRingCommitEntries)::kLo;
constexpr uint32_t kWrittenLo = decltype(csr::kRingWritten)::kLo;
constexpr uint32_t kBrespLo = decltype(csr::kRingBrespErr)::kLo;
constexpr uint32_t kDone = csr::kRingDoneIdx.addr();

// The good path, as the core answers it: the probe ignored once (a cancel still draining), one
// order entry still queued, the writes behind the commits once.
void settling(Core& c) {
  c.script(csr::kTxUserref.addr(), {77});
  c.script(csr::kTxStatus.addr(), {5, 1});  // userref_ignored, then taken
  c.script(kQueued, {3, 0});
  c.script(kCommitLo, {500});
  c.script(kWrittenLo, {498, 500});
  c.script(kDone, {1234});
}

// No overflow_before since the order was sent: the contract is broken, and the error stays. A
// flag that came before the order was sent is not its.
TEST(OrderGateway, ALostOrderWithoutAFlagIsAnError) {
  Core c;
  EXPECT_TRUE(events(c.itch(desc::kFlag_overflow_before)).empty());
  for (hft::OrderId i = 0; i < 2; ++i) ASSERT_EQ(c.send(), i);
  const auto r = c.sent_host(1, 3);
  const Error want = entry_error(Error::Code::kLostUnflagged, c.last_idx(), 0);
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), want);
  EXPECT_EQ(c.itch().error(), want);
  EXPECT_EQ(c.gw().pending(), 2);
  // reconcile too: it touches nothing.
  settling(c);
  EXPECT_EQ(c.gw().reconcile_begin(c.driver()).error(), want);
  EXPECT_FALSE(c.driver().killed());
  EXPECT_EQ(c.gw().reconcile_end(0).error(), want);
}

// The flag belongs to the order, not to its slot: order 64 takes the slot of order 0, which had
// one.
TEST(OrderGateway, AnOrderDoesNotInheritTheFlagOfItsSlot) {
  Core c;
  ASSERT_EQ(c.send(), 0);
  EXPECT_TRUE(events(c.itch(desc::kFlag_overflow_before)).empty());
  for (uint32_t i = 0; i < hft::kPendingSlots; ++i) {
    ASSERT_EQ(events(c.sent_host(i, i + 1)).size(), 1);
    ASSERT_EQ(c.send(), i + 1);
  }
  ASSERT_EQ(c.send(), hft::kPendingSlots + 1);
  const auto r = c.sent_host(hft::kPendingSlots + 1, hft::kPendingSlots + 1);
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), entry_error(Error::Code::kLostUnflagged, c.last_idx(), hft::kPendingSlots));
}

TEST(OrderGateway, AnEntryOfNoPendingOrderIsAnError) {
  const auto check = [](auto feed, uint32_t value) {
    Core c;
    for (hft::OrderId i = 0; i < 3; ++i) ASSERT_EQ(c.send(), i);
    ASSERT_EQ(events(c.sent_host(0, 1)).size(), 1);
    const auto r = feed(c);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), entry_error(Error::Code::kUnknownOrder, c.last_idx(), value));
  };
  check([](Core& c) { return c.sent_host(0, 2); }, 0);            // already Sent
  check([](Core& c) { return c.rejected_host(5, 3); }, 5);        // never sent
  check([](Core& c) { return c.rejected_host(64 + 1, 3); }, 65);  // its slot holds 1
  const auto with = [](std::string_view clordid) {
    return [clordid](Core& c) {
      desc::RiskRejectEntry e = Core::reject_fields();
      e.source = 2;
      e.reason = 3;
      Core::put_clordid(e.clordid, clordid);
      return c.feed(e, desc::Kind::RISK_REJECT);
    };
  };
  check(with("XY0000000001  "), 0xFFFF'FFFF);  // another prefix
  check(with("AB00000000a1  "), 0xFFFF'FFFF);  // not a base-36 digit
  check(with("AB0000000001 x"), 0xFFFF'FFFF);  // not space padded
  check(
      [](Core& c) {
        desc::OrderSentEntry e = Core::sent_fields();
        e.source = 3;
        return c.feed(e, desc::Kind::ORDER_SENT);
      },
      3);
}

// Feed, gap and end of session entries give no fate and leave the orders pending.
TEST(OrderGateway, OtherEntriesGiveNoFate) {
  Core c;
  ASSERT_EQ(c.send(), 0);
  EXPECT_TRUE(events(c.itch()).empty());
  EXPECT_TRUE(events(c.feed(desc::GapEntry{}, desc::Kind::GAP)).empty());
  EXPECT_TRUE(events(c.feed(desc::EosEntry{}, desc::Kind::EOS)).empty());
  EXPECT_TRUE(events(c.feed(desc::ItchRawEntry{}, desc::Kind::ITCH_RAW)).empty());
  EXPECT_EQ(c.gw().pending(), 1);
  EXPECT_EQ(c.gw().budget_spent(), 0);
}

TEST(OrderGateway, ReconcileBeginKillsProbesAndWaitsForTheRing) {
  Core c;
  settling(c);
  const auto done = c.gw().reconcile_begin(c.driver());
  ASSERT_TRUE(done.has_value()) << hft::to_string(done.error());
  EXPECT_EQ(*done, 1234);
  EXPECT_TRUE(c.driver().killed());
  // The kill first; the probe writes back the value read, after the kill, until it is taken.
  const std::size_t kill = c.first('w', csr::kRiskCtrl.addr(), 1);
  const std::size_t probe = c.first('r', csr::kTxUserref.addr());
  ASSERT_NE(kill, SIZE_MAX);
  EXPECT_LT(kill, probe);
  EXPECT_LT(probe, c.first('w', csr::kTxUserrefNext.addr()));
  EXPECT_EQ(c.writes(csr::kTxUserrefNext.addr()), (std::vector<uint32_t>{77, 77}));
  // Then a snapshot with nothing queued, then the writes, then RING_DONE_IDX.
  const std::size_t queued_0 = c.first('r', kQueued, 0);
  const std::size_t written = c.first('r', kWrittenLo, 500);
  EXPECT_LT(c.first('r', csr::kTxStatus.addr(), 1), queued_0);
  EXPECT_LT(queued_0, written);
  EXPECT_LT(written, c.first('r', kDone));
}

TEST(OrderGateway, ReconcileBeginStopsWhereTheCoreDoesNotSettle) {
  const auto begin_with = [](auto set) {
    Core c;
    settling(c);
    set(c);
    return c.gw().reconcile_begin(c.driver());
  };
  const auto err = [](Error::Code code, uint32_t addr, uint32_t value) {
    return Error{.code = code, .addr = addr, .value = value};
  };
  // No UserRefNum left: the core takes no TX_USERREF_NEXT, so the probe cannot run.
  {
    Core c;
    settling(c);
    c.script(csr::kTxUserref.addr(), {0});
    const auto r = c.gw().reconcile_begin(c.driver());
    EXPECT_EQ(r.error(), err(Error::Code::kBadConfig, csr::kTxUserrefNext.addr(), 0));
    EXPECT_TRUE(c.writes(csr::kTxUserrefNext.addr()).empty());
  }
  EXPECT_EQ(begin_with([](Core& c) { c.script(csr::kTxStatus.addr(), {5}); }).error(),
            err(Error::Code::kTimeout, csr::kTxStatus.addr(), 5));
  EXPECT_EQ(begin_with([](Core& c) { c.script(kQueued, {3}); }).error(),
            err(Error::Code::kTimeout, kQueued, 3));
  EXPECT_EQ(begin_with([](Core& c) { c.script(kWrittenLo, {498}); }).error(),
            err(Error::Code::kTimeout, kWrittenLo, 498));
  EXPECT_EQ(begin_with([](Core& c) { c.script(kBrespLo, {1}); }).error(),
            err(Error::Code::kRingWriteError, kBrespLo, 1));
}

// After the consumer reached the index: what is still pending of the orders sent before
// reconcile_begin() is Lost; an order sent since stays pending.
TEST(OrderGateway, ReconcileEndGivesWhatIsLeftAsLost) {
  Core c;
  settling(c);
  for (hft::OrderId i = 0; i < 3; ++i) ASSERT_EQ(c.send(), i);
  ASSERT_EQ(events(c.rejected_host(1, 1)).size(), 1);
  EXPECT_EQ(c.gw().reconcile_end(1234).error(),
            (Error{.code = Error::Code::kNotCaughtUp, .addr = kDone, .value = 0xFFFF'FFFF}));
  ASSERT_EQ(c.gw().reconcile_begin(c.driver()), 1234);
  ASSERT_EQ(c.send(), 3);
  EXPECT_EQ(c.gw().reconcile_end(1233).error(),
            (Error{.code = Error::Code::kNotCaughtUp, .addr = kDone, .value = 1234}));
  const auto e = events(c.gw().reconcile_end(1234));
  ASSERT_EQ(e.size(), 2);
  EXPECT_EQ(e[0].fate, OrderFate::kLost);
  EXPECT_EQ(e[0].id, 0);
  EXPECT_EQ(e[0].lost_by, hft::LostBy::kReconcile);
  EXPECT_EQ(e[0].order, order());
  EXPECT_EQ(e[1].id, 2);
  EXPECT_EQ(c.gw().pending(), 1);
  // One reconcile, one end.
  EXPECT_EQ(c.gw().reconcile_end(1234).error().code, Error::Code::kNotCaughtUp);
}

// The index wraps at 2^32: past it counts as reached.
TEST(OrderGateway, ReconcileEndComparesTheIndexAcrossTheWrap) {
  Core c;
  settling(c);
  c.script(kDone, {0xFFFF'FFFE});
  ASSERT_EQ(c.gw().reconcile_begin(c.driver()), 0xFFFF'FFFE);
  EXPECT_FALSE(c.gw().reconcile_end(0xFFFF'FFFD).has_value());
  EXPECT_TRUE(c.gw().reconcile_end(1).has_value());
}

// B13: a pending order keeps its slot; the send that would take it writes and reads nothing.
TEST(OrderGateway, ASendWhoseSlotIsHeldIsRefusedBeforeAnyAccess) {
  NiceMock<hft::MockDevice> dev;
  ON_CALL(dev, csr_read32(csr::kMboxSpace.addr())).WillByDefault(Return(16));
  OrderGateway g = gateway(dev);
  for (hft::OrderId i = 0; i < hft::kPendingSlots; ++i) ASSERT_EQ(g.send(order()), i);
  testing::Mock::VerifyAndClearExpectations(&dev);
  EXPECT_CALL(dev, csr_read32(_)).Times(0);
  EXPECT_CALL(dev, csr_write32(_, _)).Times(0);
  EXPECT_EQ(
      g.send(order()).error(),
      (Error{.code = Error::Code::kOrderTableFull, .addr = csr::kMboxSend.addr(), .value = 0}));
  EXPECT_EQ(g.next_id(), hft::kPendingSlots);
  EXPECT_EQ(g.pending(), hft::kPendingSlots);
}

// ---- after a reset (audit/22 S6) ----

constexpr uint32_t kUserrefNext = csr::kTxUserrefNext.addr();

// The last value the loads wrote to TX_USERREF_NEXT.
uint32_t loaded_userref(const Core& c) {
  const auto w = c.writes(kUserrefNext);
  if (w.empty()) throw std::runtime_error("no TX_USERREF_NEXT");
  return w.back();
}

// Every order still pending is Unresolved, in send order, and counted as spent (B17); the sends
// MBOX_SPACE allowed and a reconcile begun are forgotten (B8); the next load takes the fresh
// UserRefNum, here the kept one (the reconcile's probe kept 77) + M, and the path may open.
TEST(OrderGateway, AfterAResetThePendingOrdersAreUnresolved) {
  Core c;
  c.load();
  for (hft::OrderId i = 0; i < 4; ++i) ASSERT_EQ(c.send(), i);
  ASSERT_EQ(events(c.sent_hw(40)).size(), 1);
  ASSERT_EQ(events(c.rejected_host(1, 4)).size(), 1);  // LOCATE
  settling(c);
  ASSERT_EQ(c.gw().reconcile_begin(c.driver()), 1234);

  const auto e = events(c.gw().after_reset(c.driver(), c.ring()));
  ASSERT_EQ(e.size(), 3);
  const std::array<hft::OrderId, 3> ids{0, 2, 3};
  for (std::size_t i = 0; i < e.size(); ++i) {
    EXPECT_EQ(e[i].fate, OrderFate::kUnresolved);
    EXPECT_EQ(e[i].source, OrderSource::kHost);
    EXPECT_EQ(e[i].id, ids.at(i));
    EXPECT_EQ(e[i].lost_by, hft::LostBy::kNone);
    EXPECT_EQ(e[i].ts, 0);
    EXPECT_EQ(e[i].order, order());
  }
  EXPECT_EQ(c.gw().pending(), 0);
  EXPECT_EQ(c.gw().budget_spent(), 4);
  EXPECT_EQ(c.gw().reconcile_end(1234).error(),
            (Error{.code = Error::Code::kNotCaughtUp, .addr = kDone, .value = 0xFFFF'FFFF}));

  c.load();
  EXPECT_EQ(loaded_userref(c), 77 + hft::kResetUnseenSent);
  EXPECT_FALSE(c.driver().userref_stale());
  EXPECT_TRUE(c.driver().killed());
  EXPECT_TRUE(c.driver().set_kill(false).has_value());
  const std::size_t space = c.count('r', csr::kMboxSpace.addr());
  ASSERT_EQ(c.send(), 4);
  EXPECT_EQ(c.count('r', csr::kMboxSpace.addr()), space + 1);
}

// R4: after_reset()'s value is kept as userref_next and taken by the next load that completes,
// not by a failed one, and through a reset during the load; the load after that needs a fresh one
// again. Only after_reset() can give one (Driver::keep_fresh_userref() is private).
TEST(OrderGateway, AFreshUserRefNumIsTakenByTheNextLoadThatCompletes) {
  constexpr uint32_t kFresh = 1 + hft::kResetUnseenSent;
  Core c;
  c.load();
  ASSERT_TRUE(c.gw().after_reset(c.driver(), c.ring()).has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access): Core's Driver has an order path
  EXPECT_EQ(c.driver().config().order->userref_next, kFresh);
  c.script(csr::kId.addr(), {0});
  ASSERT_FALSE(c.driver().load().has_value());
  const std::size_t before = c.writes(kUserrefNext).size();
  c.script(csr::kResetSeen.addr(), {1, 0});
  c.load();
  EXPECT_EQ(c.writes(kUserrefNext).size(), before + 2);  // both tries of the load
  EXPECT_EQ(loaded_userref(c), kFresh);
  EXPECT_FALSE(c.driver().userref_stale());
  ASSERT_TRUE(c.driver().set_kill(false).has_value());

  c.load();  // another reset, no after_reset()
  EXPECT_TRUE(c.driver().userref_stale());
  EXPECT_EQ(c.driver().set_kill(false).error().code, Error::Code::kUserrefStale);
}

// max(the largest seen + 1, the kept userref_next) + M, both ways: the largest seen, not the last.
TEST(OrderGateway, AfterAResetTheNextUserRefNumIsAboveEveryOneSeenByM) {
  Core seen;
  seen.load();
  ASSERT_EQ(events(seen.sent_hw(1000)).size(), 1);
  ASSERT_EQ(events(seen.sent_hw(999)).size(), 1);
  ASSERT_TRUE(seen.gw().after_reset(seen.driver(), seen.ring()).has_value());
  seen.load();
  EXPECT_EQ(loaded_userref(seen), 1001 + hft::kResetUnseenSent);

  Core kept;  // the kept userref_next, 500, above the largest seen + 1
  kept.load();
  ASSERT_TRUE(kept.driver().set_userref_next(500).has_value());
  ASSERT_EQ(events(kept.sent_hw(10)).size(), 1);
  ASSERT_TRUE(kept.gw().after_reset(kept.driver(), kept.ring()).has_value());
  kept.load();
  EXPECT_EQ(loaded_userref(kept), 500 + hft::kResetUnseenSent);

  Core none;  // nothing seen: the kept userref_next, 1
  none.load();
  ASSERT_TRUE(none.gw().after_reset(none.driver(), none.ring()).has_value());
  none.load();
  EXPECT_EQ(loaded_userref(none), 1 + hft::kResetUnseenSent);
}

// B15: computed in 64 bits; above 2^32 - 1 it is an error, not a wrap. Nothing changes (the orders
// stay pending), no fresh value: the load leaves the path locked.
TEST(OrderGateway, AfterAResetRunsOutOfUserRefNumsWithAnError) {
  constexpr uint32_t kLast = UINT32_MAX - static_cast<uint32_t>(hft::kResetUnseenSent);
  Core fits;
  fits.load();
  ASSERT_EQ(events(fits.sent_hw(kLast - 1)).size(), 1);
  ASSERT_TRUE(fits.gw().after_reset(fits.driver(), fits.ring()).has_value());
  fits.load();
  EXPECT_EQ(loaded_userref(fits), UINT32_MAX);

  Core c;
  c.load();
  ASSERT_EQ(c.send(), 0);
  ASSERT_EQ(events(c.sent_hw(kLast)).size(), 1);
  const auto r = c.gw().after_reset(c.driver(), c.ring());
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(),
            (Error{.code = Error::Code::kUserrefExhausted, .addr = kUserrefNext, .value = kLast}));
  EXPECT_EQ(c.gw().pending(), 1);
  EXPECT_EQ(c.gw().budget_spent(), 1);
  c.load();
  EXPECT_TRUE(c.driver().userref_stale());
  EXPECT_EQ(c.driver().set_kill(false).error().code, Error::Code::kUserrefStale);
}

// R5 (B14): the ring must be read to its end, without an error, and the gateway must hold no
// error: else after_reset() fails and changes nothing but the sends MBOX_SPACE allowed (B8), and
// gives no fresh value.
TEST(OrderGateway, AfterAResetNeedsTheRingReadToItsEnd) {
  Core c;
  c.load();
  ASSERT_EQ(c.send(), 0);
  ASSERT_TRUE(events(c.itch()).empty());
  c.write(desc::ItchEntry{}, desc::Kind::ITCH);  // entry 1, not read
  const auto r = c.gw().after_reset(c.driver(), c.ring());
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(),
            (Error{.code = Error::Code::kNotCaughtUp, .addr = csr::kConsIdx.addr(), .value = 1}));
  EXPECT_EQ(c.gw().pending(), 1);
  const std::size_t space = c.count('r', csr::kMboxSpace.addr());
  ASSERT_EQ(c.send(), 1);
  EXPECT_EQ(c.count('r', csr::kMboxSpace.addr()), space + 1);
  c.load();
  EXPECT_TRUE(c.driver().userref_stale());

  // The same with the ring read to its end first: taken.
  Core read;
  read.load();
  ASSERT_EQ(read.send(), 0);
  read.write(desc::ItchEntry{}, desc::Kind::ITCH);
  ASSERT_FALSE(read.gw().after_reset(read.driver(), read.ring()).has_value());
  hft::Entry entry;
  ASSERT_EQ(read.ring().poll(entry), true);
  ASSERT_TRUE(read.gw().on_entry(entry).has_value());
  ASSERT_EQ(events(read.gw().after_reset(read.driver(), read.ring())).size(), 1);
  read.load();
  EXPECT_FALSE(read.driver().userref_stale());
}

TEST(OrderGateway, AfterAResetRefusesABrokenRingOrGateway) {
  Core ring;
  ring.load();
  ring.write(desc::EosEntry{}, static_cast<desc::Kind>(7));
  hft::Entry e;
  const auto polled = ring.ring().poll(e);
  ASSERT_FALSE(polled.has_value());
  EXPECT_EQ(ring.gw().after_reset(ring.driver(), ring.ring()).error(), polled.error());
  ring.load();
  EXPECT_TRUE(ring.driver().userref_stale());

  Core lost;  // the gateway's kept error (B18 without a flag)
  lost.load();
  for (hft::OrderId i = 0; i < 2; ++i) ASSERT_EQ(lost.send(), i);
  const auto broke = lost.sent_host(1, 3);
  ASSERT_FALSE(broke.has_value());
  EXPECT_EQ(lost.gw().after_reset(lost.driver(), lost.ring()).error(), broke.error());
  EXPECT_EQ(lost.gw().pending(), 2);
  lost.load();
  EXPECT_TRUE(lost.driver().userref_stale());

  Core none;  // a Driver with no order path
  none.load();
  hft::Driver feed = none.feed_only_driver();
  EXPECT_EQ(none.gw().after_reset(feed, none.ring()).error(),
            (Error{.code = Error::Code::kNoOrderPath, .addr = kUserrefNext, .value = 0}));
}

}  // namespace

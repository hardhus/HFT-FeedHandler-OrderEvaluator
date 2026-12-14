// hft::Driver's error paths and the rules a whole-sequence replay cannot show (audit/20 S4,
// decision 5): one register answers differently and the test checks what the driver does next. The
// device answers every other read as a core after reset would during a good load.
#include "hft/driver.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <ios>
#include <span>
#include <vector>

#include "gen/event_desc.h"
#include "hft/config.hpp"
#include "hft/csr.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/ring_region.hpp"
#include "mock_device.hpp"

namespace {

using hft::Config;
using hft::Driver;
using hft::Error;
using testing::_;
using testing::AnyNumber;
using testing::InSequence;
using testing::NiceMock;
using testing::Return;
namespace csr = hft::csr;

constexpr uint8_t kLog2 = 4;
constexpr std::byte kStale{0x81};

// A core that loads: every read answered as in a good load, every write taken.
class Core : public NiceMock<hft::MockDevice> {
 public:
  Core() : memory_(hft::kRingEntryBytes << kLog2, kStale) {
    ON_CALL(*this, csr_read32(_)).WillByDefault(Return(0));
    ON_CALL(*this, csr_read32(csr::kId.addr())).WillByDefault(Return(hft::kCoreId));
    ON_CALL(*this, csr_read32(csr::kVersion.addr())).WillByDefault(Return(0x0005'0005));
    ON_CALL(*this, csr_read32(csr::kTxStatus.addr())).WillByDefault(Return(1));  // cfg_valid
    ON_CALL(*this, event_ring_memory()).WillByDefault([this] { return std::span(memory_); });
    ON_CALL(*this, ring_iova()).WillByDefault(Return(0x1'0000'1000));
    // Any access a test does not name is taken (its expectations come later and take precedence).
    EXPECT_CALL(*this, csr_read32(_)).Times(AnyNumber());
    EXPECT_CALL(*this, csr_write32(_, _)).Times(AnyNumber());
  }
  std::vector<std::byte> memory_;
};

Config config(std::initializer_list<unsigned> rules = {0}) {
  Config c;
  c.ring.size_log2 = kLog2;
  hft::OrderPathConfig& o = c.order.emplace();
  o.userref_next = 1;
  for (const unsigned n : rules) o.rules.at(n) = hft::Rule{.locate = 5, .qty = 1};
  return c;
}

Config feed_only() {
  Config c = config();
  c.order.reset();
  return c;
}

testing::Matcher<hft::Result<void>> Fails(Error::Code code, uint32_t addr, uint32_t value) {
  return testing::Property(&hft::Result<void>::error,
                           Error{.code = code, .addr = addr, .value = value});
}

TEST(Driver, LoadsAndReleasesKillLast) {
  Core dev;
  EXPECT_CALL(dev, csr_write32(csr::kRiskCtrl.addr(), _)).Times(0);  // no other kill write
  {
    const InSequence seq;
    EXPECT_CALL(dev, csr_write32(csr::kTxCtrl.addr(), 1));
    EXPECT_CALL(dev, csr_write32(csr::kRiskCtrl.addr(), 0));
    EXPECT_CALL(dev, csr_read32(csr::kResetSeen.addr())).WillOnce(Return(0));
  }
  Driver d(dev, config());
  EXPECT_TRUE(d.load().has_value());
  EXPECT_EQ(d.cfg_epoch(), 1);
}

TEST(Driver, WithoutAnOrderPathKillStaysOn) {
  Core dev;
  EXPECT_CALL(dev, csr_write32(csr::kRiskCtrl.addr(), _)).Times(0);
  EXPECT_CALL(dev, csr_write32(csr::kTxCtrl.addr(), _)).Times(0);
  EXPECT_CALL(dev, csr_write32(csr::kRuleSel.addr(), _)).Times(0);
  EXPECT_CALL(dev, csr_write32(csr::kTxUserrefNext.addr(), _)).Times(0);
  Driver d(dev, feed_only());
  EXPECT_TRUE(d.load().has_value());
}

// Contract step 5: one FEED_COMMIT write, with resync if asked; it counts once in cfg_epoch.
TEST(Driver, AsksAResyncWithTheFeedCommitOnlyIfConfigured) {
  for (const bool resync : {false, true}) {
    Core dev;
    Config c = config();
    c.feed.resync = resync;
    EXPECT_CALL(dev, csr_write32(csr::kFeedCommit.addr(), _)).Times(0);
    EXPECT_CALL(dev, csr_write32(csr::kFeedCommit.addr(), resync ? 3 : 1));
    Driver d(dev, c);
    EXPECT_TRUE(d.load().has_value());
    EXPECT_EQ(d.cfg_epoch(), 1) << resync;
  }
}

// 0xFFFFFFFF is what a vanished PCIe device reads; nothing is written to it.
TEST(Driver, RefusesAnotherIdBeforeAnyWrite) {
  Core dev;
  ON_CALL(dev, csr_read32(csr::kId.addr())).WillByDefault(Return(0xFFFF'FFFF));
  EXPECT_CALL(dev, csr_write32(_, _)).Times(0);
  Driver d(dev, config());
  EXPECT_THAT(d.load(), Fails(Error::Code::kBadId, csr::kId.addr(), 0xFFFF'FFFF));
}

// Major 5 and minor 5 or later (a minor step only adds registers).
TEST(Driver, TakesALaterMinorOnly) {
  for (const uint32_t v : {0x0005'0006U, 0x0005'FFFFU}) {
    Core dev;
    ON_CALL(dev, csr_read32(csr::kVersion.addr())).WillByDefault(Return(v));
    Driver d(dev, config());
    EXPECT_TRUE(d.load().has_value()) << std::hex << v;
  }
  for (const uint32_t v : {0x0005'0004U, 0x0006'0005U, 0x0004'0005U, 0U}) {
    Core dev;
    ON_CALL(dev, csr_read32(csr::kVersion.addr())).WillByDefault(Return(v));
    EXPECT_CALL(dev, csr_write32(_, _)).Times(0);
    Driver d(dev, config());
    EXPECT_THAT(d.load(), Fails(Error::Code::kBadVersion, csr::kVersion.addr(), v))
        << std::hex << v;
  }
}

// Host rules 1 and 6: zero the memory only once RING_BUSY is 0, then CONS_IDX = 0, base, size and
// the enable, in this order.
TEST(Driver, SetsUpTheRingByTheHostRules) {
  Core dev;
  const InSequence seq;
  EXPECT_CALL(dev, csr_read32(csr::kRingBusy.addr()))
      .WillOnce([&dev](uint32_t) {
        EXPECT_EQ(dev.memory_.front(), kStale) << "zeroed while busy";
        return 1U;
      })
      .WillOnce(Return(0));
  EXPECT_CALL(dev, csr_write32(csr::kConsIdx.addr(), 0)).WillOnce([&dev](uint32_t, uint32_t) {
    EXPECT_TRUE(std::ranges::all_of(dev.memory_, [](std::byte b) { return b == std::byte{0}; }));
  });
  EXPECT_CALL(dev, csr_write32(csr::kRingBaseLo.addr(), 0x1000));
  EXPECT_CALL(dev, csr_write32(csr::kRingBaseHi.addr(), 1));
  EXPECT_CALL(dev, csr_write32(csr::kRingSizeLog2.addr(), kLog2));
  EXPECT_CALL(dev, csr_write32(csr::kRingCtrl.addr(), 1));
  EXPECT_CALL(dev, csr_read32(csr::kRingStatus.addr())).WillOnce(Return(0));
  Driver d(dev, config());
  EXPECT_TRUE(d.load().has_value());
}

TEST(Driver, GivesUpOnARingThatStaysBusy) {
  Core dev;
  EXPECT_CALL(dev, csr_read32(csr::kRingBusy.addr())).Times(3).WillRepeatedly(Return(1));
  EXPECT_CALL(dev, csr_write32(csr::kRingCtrl.addr(), _)).Times(0);
  Driver d(dev, config(), {.limits = {.poll_reads = 3}});
  EXPECT_THAT(d.load(), Fails(Error::Code::kTimeout, csr::kRingBusy.addr(), 1));
  EXPECT_EQ(dev.memory_.front(), kStale);
}

// Host rule 8: RING_STATUS's bits one by one; bresp_err is not a refused enable.
TEST(Driver, ChecksEnableErrAlone) {
  Core dev;
  ON_CALL(dev, csr_read32(csr::kRingStatus.addr())).WillByDefault(Return(1));  // bresp_err
  EXPECT_TRUE(Driver(dev, config()).load().has_value());
  Core refused;
  ON_CALL(refused, csr_read32(csr::kRingStatus.addr())).WillByDefault(Return(2));  // enable_err
  EXPECT_CALL(refused, csr_write32(csr::kFeedCommit.addr(), _)).Times(0);
  EXPECT_THAT(Driver(refused, config()).load(),
              Fails(Error::Code::kRingEnableRefused, csr::kRingStatus.addr(), 2));
}

TEST(Driver, WaitsForBothCommits) {
  for (const auto reg : {csr::kNetStatus.addr(), csr::kFeedStatus.addr()}) {
    Core dev;
    EXPECT_CALL(dev, csr_read32(reg)).WillOnce(Return(1)).WillOnce(Return(1)).WillOnce(Return(0));
    EXPECT_TRUE(Driver(dev, config()).load().has_value());
    Core stuck;
    EXPECT_CALL(stuck, csr_read32(reg)).Times(4).WillRepeatedly(Return(1));
    EXPECT_CALL(stuck, csr_write32(csr::kMaxQty.addr(), _)).Times(0);
    EXPECT_THAT(Driver(stuck, config(), {.limits = {.poll_reads = 4}}).load(),
                Fails(Error::Code::kTimeout, reg, 1));
  }
}

// Only the rules in the config are written and armed; RULE_STATUS is read for the committed
// rule's own bit (the others keep their reset error).
TEST(Driver, WritesAndArmsOnlyTheConfiguredRules) {
  Core dev;
  ON_CALL(dev, csr_read32(csr::kRuleStatus.addr())).WillByDefault(Return(0xDB));  // 2 and 5 clear
  EXPECT_CALL(dev, csr_write32(csr::kRuleSel.addr(), _)).Times(0);
  EXPECT_CALL(dev, csr_write32(csr::kRuleSel.addr(), 2));
  EXPECT_CALL(dev, csr_write32(csr::kRuleSel.addr(), 5));
  EXPECT_CALL(dev, csr_write32(csr::kRuleArm.addr(), 0b10'0100));
  EXPECT_TRUE(Driver(dev, config({2, 5})).load().has_value());

  Core none;
  EXPECT_CALL(none, csr_write32(csr::kRuleArm.addr(), _)).Times(0);
  EXPECT_CALL(none, csr_write32(csr::kRuleCommit.addr(), _)).Times(0);
  EXPECT_TRUE(Driver(none, config({})).load().has_value());
}

TEST(Driver, StopsAtARefusedRule) {
  Core dev;
  ON_CALL(dev, csr_read32(csr::kRuleStatus.addr())).WillByDefault(Return(0xFE));  // rule 3 set
  EXPECT_CALL(dev, csr_write32(csr::kRuleArm.addr(), _)).Times(0);
  EXPECT_CALL(dev, csr_write32(csr::kRiskCtrl.addr(), _)).Times(0);
  EXPECT_THAT(Driver(dev, config({0, 3, 6})).load(),
              Fails(Error::Code::kRuleRefused, csr::kRuleStatus.addr(), 3));
}

TEST(Driver, ChecksTxStatusAfterEachTxCommand) {
  struct Case {
    uint32_t after_commit;
    uint32_t after_userref;
    Error::Code code;
    uint32_t value;
  };
  for (const Case c : {Case{.after_commit = 0,
                            .after_userref = 0,
                            .code = Error::Code::kTxRefused,
                            .value = 0},  // never accepted
                       Case{.after_commit = 3,
                            .after_userref = 3,
                            .code = Error::Code::kTxRefused,
                            .value = 3},  // valid, last refused
                       Case{.after_commit = 1,
                            .after_userref = 5,
                            .code = Error::Code::kUserrefIgnored,
                            .value = 5}}) {  // userref_ignored
    Core dev;
    EXPECT_CALL(dev, csr_read32(csr::kTxStatus.addr()))
        .WillOnce(Return(c.after_commit))
        .WillRepeatedly(Return(c.after_userref));
    EXPECT_CALL(dev, csr_write32(csr::kTxCtrl.addr(), _)).Times(0);
    EXPECT_CALL(dev, csr_write32(csr::kRiskCtrl.addr(), _)).Times(0);
    EXPECT_THAT(Driver(dev, config()).load(), Fails(c.code, csr::kTxStatus.addr(), c.value));
  }
}

// RESET_SEEN = 1 after step 8: a reset hit the load, which starts again at step 1 (ring set up
// again, epoch count from 0 again).
TEST(Driver, StartsOverAfterAResetDuringTheLoad) {
  Core dev;
  EXPECT_CALL(dev, csr_read32(csr::kResetSeen.addr())).WillOnce(Return(1)).WillOnce(Return(0));
  EXPECT_CALL(dev, csr_read32(csr::kId.addr())).Times(2);
  EXPECT_CALL(dev, csr_write32(csr::kResetSeen.addr(), 0)).Times(2);
  EXPECT_CALL(dev, csr_write32(csr::kRingCtrl.addr(), 1)).Times(2);
  Driver d(dev, config());
  EXPECT_TRUE(d.load().has_value());
  EXPECT_EQ(d.cfg_epoch(), 1);
}

TEST(Driver, GivesUpAfterTheAllowedLoads) {
  Core dev;
  EXPECT_CALL(dev, csr_read32(csr::kResetSeen.addr())).Times(2).WillRepeatedly(Return(1));
  EXPECT_CALL(dev, csr_read32(csr::kId.addr())).Times(2);
  EXPECT_THAT(Driver(dev, config(), {.limits = {}, .load_attempts = 2}).load(),
              Fails(Error::Code::kResetDuringLoad, csr::kResetSeen.addr(), 1));
}

// loads() counts the loads that completed: not a failed one, and a load hit by a reset once.
TEST(Driver, CountsTheLoadsThatCompleted) {
  Core dev;
  Driver d(dev, config());
  EXPECT_EQ(d.loads(), 0U);
  ASSERT_TRUE(d.load().has_value());
  EXPECT_EQ(d.loads(), 1U);
  EXPECT_CALL(dev, csr_read32(csr::kId.addr())).WillOnce(Return(0)).RetiresOnSaturation();
  ASSERT_FALSE(d.load().has_value());
  EXPECT_EQ(d.loads(), 1U);
  EXPECT_CALL(dev, csr_read32(csr::kResetSeen.addr()))
      .WillOnce(Return(1))
      .WillOnce(Return(0))
      .RetiresOnSaturation();
  ASSERT_TRUE(d.load().has_value());
  EXPECT_EQ(d.loads(), 2U);
}

// audit/21 B3: a load zeroes the ring and enables it at entry 0 again. A consumer that keeps its
// index waits on zeroed slots without an error; restart() reads the new run from entry 0.
TEST(Driver, AConsumerReadsTheRingAgainFromEntry0OnlyAfterARestart) {
  Core dev;
  auto region = hft::RingRegion::create(kLog2);
  ASSERT_TRUE(region);
  ON_CALL(dev, event_ring_memory()).WillByDefault([&region] { return region->bytes(); });
  const auto entry = [&region](uint64_t k, uint64_t seq) {  // the core writes entry k
    hft::desc::EosEntry e{};
    e.seq = seq;
    e.ring_idx = static_cast<uint32_t>(k);
    e.kind = static_cast<uint8_t>(hft::desc::Kind::EOS);
    e.ctrl0 = e.ctrl1 = hft::desc::kVersion | hft::desc::kCtrlPhase;  // first pass
    const auto bytes = std::bit_cast<std::array<std::byte, hft::desc::kEntryBytes>>(e);
    std::ranges::copy(bytes, region->bytes().subspan(k * hft::desc::kEntryBytes).begin());
  };
  Driver d(dev, config());
  ASSERT_TRUE(d.load().has_value());
  auto ring = hft::EventRing::create(dev, kLog2);
  ASSERT_TRUE(ring);
  hft::Entry e;
  for (uint64_t k = 0; k < 3; ++k) {
    entry(k, 100 + k);
    ASSERT_EQ(ring->poll(e), true);
  }
  ASSERT_TRUE(d.load().has_value());  // after a reset
  EXPECT_EQ(d.loads(), 2U);
  entry(0, 200);
  for (int i = 0; i < 100; ++i) ASSERT_EQ(ring->poll(e), false) << "the old index waits on slot 3";
  ring->restart();
  ASSERT_EQ(ring->poll(e), true);
  EXPECT_EQ(e.as<hft::desc::EosEntry>().seq, 200U);
  EXPECT_EQ(e.ring_idx(), 0U);
}

// The snapshot protocol: no snapshot register is read before STATS_SEQ changed (here after two
// reads; a change by any amount counts, so 0xFFFFFFFF -> 0 too).
TEST(Driver, ReadsTheSnapshotOnlyAfterStatsSeqChanged) {
  Core dev;
  {
    const InSequence seq;
    EXPECT_CALL(dev, csr_read32(csr::kStatsSeq.addr())).WillOnce(Return(0xFFFF'FFFF));
    EXPECT_CALL(dev, csr_write32(csr::kStatsCtrl.addr(), 1));
    EXPECT_CALL(dev, csr_read32(csr::kStatsSeq.addr()))
        .WillOnce(Return(0xFFFF'FFFF))
        .WillOnce(Return(0xFFFF'FFFF))
        .WillOnce(Return(0));
    EXPECT_CALL(dev, csr_read32(csr::kTsSnapshot.kLo)).WillOnce(Return(7));
  }
  EXPECT_CALL(dev, csr_read32(csr::kTsSnapshot.kHi)).WillOnce(Return(1));
  const auto s = Driver(dev, feed_only()).snapshot();
  ASSERT_TRUE(s.has_value());
  EXPECT_EQ(s->seq, 0U);
  EXPECT_EQ(s->ts_snapshot, 0x1'0000'0007U);
}

TEST(Driver, GivesUpOnAStatsSeqThatNeverChanges) {
  Core dev;
  EXPECT_CALL(dev, csr_read32(csr::kStatsSeq.addr())).Times(4).WillRepeatedly(Return(9));
  EXPECT_CALL(dev, csr_write32(csr::kStatsCtrl.addr(), 1));
  EXPECT_CALL(dev, csr_read32(csr::kTsSnapshot.kLo)).Times(0);
  const auto s = Driver(dev, feed_only(), {.limits = {.poll_reads = 3}}).snapshot();
  ASSERT_FALSE(s.has_value());
  EXPECT_EQ(s.error(),
            (Error{.code = Error::Code::kTimeout, .addr = csr::kStatsSeq.addr(), .value = 9}));
}

// After a timeout the request may still land. The next call waits for it before its own request;
// if that one times out too, the call after it waits for that one. Once it landed, no waiting.
TEST(Driver, WaitsForATimedOutSnapshotRequestBeforeTheNext) {
  Core dev;
  const auto seq_reads = [&dev](std::initializer_list<uint32_t> values) {
    auto& e = EXPECT_CALL(dev, csr_read32(csr::kStatsSeq.addr()));
    for (const uint32_t v : values) e.WillOnce(Return(v));
  };
  {
    const InSequence in;
    seq_reads({5});  // call 1: times out (1 + 2 reads)
    EXPECT_CALL(dev, csr_write32(csr::kStatsCtrl.addr(), 1));
    seq_reads({5, 5});
    seq_reads({5, 5, 6});  // call 2: still 5, so it waits for the late one first: no request yet
    EXPECT_CALL(dev, csr_write32(csr::kStatsCtrl.addr(), 1));
    seq_reads({6, 6});  // its own times out
    seq_reads({6, 7});  // call 3: waits for that one
    EXPECT_CALL(dev, csr_write32(csr::kStatsCtrl.addr(), 1));
    seq_reads({8});
    EXPECT_CALL(dev, csr_read32(csr::kTsSnapshot.kLo));
    seq_reads({9});  // call 4: no late request
    EXPECT_CALL(dev, csr_write32(csr::kStatsCtrl.addr(), 1));
    seq_reads({10});
    EXPECT_CALL(dev, csr_read32(csr::kTsSnapshot.kLo));
  }
  Driver d(dev, feed_only(), {.limits = {.poll_reads = 2}});
  const Error timeout{.code = Error::Code::kTimeout, .addr = csr::kStatsSeq.addr(), .value = 5};
  EXPECT_EQ(d.snapshot().error(), timeout);
  EXPECT_EQ(d.snapshot().error(), (Error{timeout.code, timeout.addr, 6}));
  EXPECT_EQ(d.snapshot()->seq, 8U);
  EXPECT_EQ(d.snapshot()->seq, 10U);
}

// The late request landed before the next call: that call makes its own request at once.
TEST(Driver, DoesNotWaitForALateRequestThatLanded) {
  Core dev;
  {
    const InSequence in;
    EXPECT_CALL(dev, csr_read32(csr::kStatsSeq.addr())).WillOnce(Return(5));
    EXPECT_CALL(dev, csr_write32(csr::kStatsCtrl.addr(), 1));
    EXPECT_CALL(dev, csr_read32(csr::kStatsSeq.addr())).Times(2).WillRepeatedly(Return(5));
    EXPECT_CALL(dev, csr_read32(csr::kStatsSeq.addr())).WillOnce(Return(6));
    EXPECT_CALL(dev, csr_write32(csr::kStatsCtrl.addr(), 1));
    EXPECT_CALL(dev, csr_read32(csr::kStatsSeq.addr())).WillOnce(Return(7));
  }
  Driver d(dev, feed_only(), {.limits = {.poll_reads = 2}});
  EXPECT_FALSE(d.snapshot().has_value());
  EXPECT_EQ(d.snapshot()->seq, 7U);
}

// A load comes after a reset, which drops the request: it is not waited for.
TEST(Driver, ForgetsALateRequestAtALoad) {
  Core dev;
  ON_CALL(dev, csr_read32(csr::kStatsSeq.addr())).WillByDefault(Return(5));
  Driver d(dev, feed_only(), {.limits = {.poll_reads = 2}});
  EXPECT_FALSE(d.snapshot().has_value());
  ASSERT_TRUE(d.load().has_value());
  {
    const InSequence in;
    EXPECT_CALL(dev, csr_read32(csr::kStatsSeq.addr())).WillOnce(Return(5));
    EXPECT_CALL(dev, csr_write32(csr::kStatsCtrl.addr(), 1));
    EXPECT_CALL(dev, csr_read32(csr::kStatsSeq.addr())).WillOnce(Return(6));
  }
  EXPECT_EQ(d.snapshot()->seq, 6U);
}

// A torn live counter ends the read with its error; the counters after it are not read.
TEST(Driver, StopsAtATornLiveCounter) {
  Core dev;
  uint32_t hi = 0;
  EXPECT_CALL(dev, csr_read32(csr::kRingBrespErr.kHi)).WillRepeatedly([&hi] { return ++hi; });
  EXPECT_CALL(dev, csr_read32(csr::kMboxDrop.kHi)).Times(0);
  const auto c = Driver(dev, feed_only(), {.limits = {.counter_reads = 2}}).live_counts();
  ASSERT_FALSE(c.has_value());
  EXPECT_EQ(c.error(),
            (Error{.code = Error::Code::kTornCounter, .addr = csr::kRingBrespErr.kLo, .value = 4}));
}

// Checks before step 1: nothing reaches the device.
TEST(Driver, RefusesABadConfigOrRingMemoryBeforeAnyAccess) {
  {
    Core dev;
    ON_CALL(dev, ring_iova()).WillByDefault(Return(0x1'0000'1800));
    EXPECT_CALL(dev, csr_read32(_)).Times(0);
    EXPECT_CALL(dev, csr_write32(_, _)).Times(0);
    EXPECT_THAT(Driver(dev, config()).load(),
                Fails(Error::Code::kBadConfig, csr::kRingBaseLo.addr(), 0x1800));
  }
  {
    Core dev;
    dev.memory_.resize(dev.memory_.size() / 2);
    EXPECT_CALL(dev, csr_read32(_)).Times(0);
    EXPECT_CALL(dev, csr_write32(_, _)).Times(0);
    EXPECT_THAT(Driver(dev, config()).load(),
                Fails(Error::Code::kBadConfig, csr::kRingSizeLog2.addr(), kLog2));
  }
  {
    Core dev;
    Config c = config();
    c.order->userref_next = 0;  // NOLINT(bugprone-unchecked-optional-access): config() sets it
    EXPECT_CALL(dev, csr_read32(_)).Times(0);
    EXPECT_CALL(dev, csr_write32(_, _)).Times(0);
    EXPECT_THAT(Driver(dev, c).load(),
                Fails(Error::Code::kBadConfig, csr::kTxUserrefNext.addr(), 0));
  }
}

}  // namespace

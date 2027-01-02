// hft::apps::Loop around a second Driver::load(), which ReplayDevice cannot play (it has one ring
// run): only a load after Loop::after_reset() may open the order path again. The rest of the loop
// is tested in closed loop by tests/replay/loop_replay_test.cpp.
#include "loop.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>

#include "hft/book.hpp"
#include "hft/config.hpp"
#include "hft/csr.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/itch.hpp"
#include "hft/order_gateway.hpp"
#include "imbalance.hpp"
#include "log_record.hpp"
#include "mock_device.hpp"
#include "run_state.hpp"
#include "threshold_taker.hpp"
#include "trading_state.hpp"

namespace hft::apps {
namespace {

using testing::_;
using testing::AnyNumber;
using testing::NiceMock;
using testing::Return;

constexpr unsigned kLog2 = 4;
constexpr uint16_t kLocate = 5;
constexpr std::array<uint16_t, 1> kLocates{kLocate};
using Runs = std::array<Run, 2>;  // the taker, the imbalance strategy
constexpr itch::Stock kStock{'A', 'A', 'P', 'L', ' ', ' ', ' ', ' '};

template <class T>
T must(Result<T> r) {
  if (!r) throw std::runtime_error(to_string(r.error()));
  return *std::move(r);
}

Config config() {
  Config c;
  c.ring.size_log2 = kLog2;
  c.order.emplace().userref_next = 1;
  return c;
}

// A core that loads, with an empty ring.
class Core : public NiceMock<MockDevice> {
 public:
  Core() {
    ON_CALL(*this, csr_read32(_)).WillByDefault(Return(0));
    ON_CALL(*this, csr_read32(csr::kId.addr())).WillByDefault(Return(kCoreId));
    ON_CALL(*this, csr_read32(csr::kVersion.addr())).WillByDefault(Return(0x0005'0005));
    ON_CALL(*this, csr_read32(csr::kTxStatus.addr())).WillByDefault(Return(1));  // cfg_valid
    ON_CALL(*this, event_ring_memory()).WillByDefault([this] {
      return std::span<std::byte>(memory_);
    });
    ON_CALL(*this, ring_iova()).WillByDefault(Return(0x1'0000'1000));
    EXPECT_CALL(*this, csr_read32(_)).Times(AnyNumber());
    EXPECT_CALL(*this, csr_write32(_, _)).Times(AnyNumber());
  }

 private:
  alignas(kRingEntryBytes) std::array<std::byte, (kRingEntryBytes << kLog2)> memory_{};
};

class LoopReload : public testing::Test {
 public:
  LoopReload()
      : driver_(dev_, config()),
        ring_(loaded()),
        gateway_(must(OrderGateway::create(dev_, {.prefix = "AB"}))),
        book_(must(Book::create({.locates = kLocates, .levels = 4, .orders = 8}))),
        symbols_{{{.state = TradingState(kLocate, kStock),
                   .taker = must(ThresholdTaker::create({.locate = kLocate,
                                                         .slot = 3,
                                                         .threshold = 10'000,
                                                         .min_shares = 10,
                                                         .qty = 100,
                                                         .max_buy = 900})),
                   .imbalance = must(Imbalance::create({.locate = kLocate,
                                                        .stock = kStock,
                                                        .qty = 80,
                                                        .enter = 800,
                                                        .exit = 200,
                                                        .max_spread = 200,
                                                        .max_buy = 400,
                                                        .inventory = 300}))}}},
        loop_(must(Loop::create(driver_, ring_, gateway_, book_, symbols_))) {}

  EventRing loaded() {
    load();
    return must(EventRing::create(dev_, kLog2));
  }
  void load() {
    if (const auto r = driver_.load(); !r) throw std::runtime_error(to_string(r.error()));
  }
  Runs runs() const {
    const Symbol& s = symbols_.at(0);
    if (!s.taker || !s.imbalance) throw std::logic_error("both strategies");
    return {s.taker->state().run(), s.imbalance->state().run()};
  }

  Core dev_;
  Driver driver_;
  EventRing ring_;
  OrderGateway gateway_;
  Book book_;
  std::array<Symbol, 1> symbols_;
  Loop loop_;
};

constexpr Runs kRunning{Run::kRunning, Run::kRunning};
constexpr Runs kPaused{Run::kPaused, Run::kPaused};

// A taker whose rule the core refused must not trade: start() tells, and the log too.
TEST_F(LoopReload, StartTellsThatTheCoreRefusedARule) {
  const auto log = std::make_unique<LogQueue>();
  Loop logged = must(Loop::create(driver_, ring_, gateway_, book_, symbols_, log.get()));
  constexpr unsigned kSlot = 3;  // the taker's
  EXPECT_CALL(dev_, csr_read32(csr::kRuleStatus.addr()))
      .WillOnce(Return(csr::RuleStatusError::put(1U << kSlot)));
  const auto started = logged.start();
  const Error refused{
      .code = Error::Code::kRuleRefused, .addr = csr::kRuleStatus.addr(), .value = kSlot};
  ASSERT_FALSE(started.has_value());
  EXPECT_EQ(started.error(), refused);
  LogRecord r;
  ASSERT_TRUE(log->pop(r));
  EXPECT_EQ(r.kind, LogKind::kCommand);
  ASSERT_TRUE(log->pop(r));
  EXPECT_EQ(r.kind, LogKind::kFailed);
  EXPECT_EQ(r.command, LogCommand::kStart);
  EXPECT_EQ((Error{.code = r.code, .addr = r.addr, .value = r.value}), refused);
  EXPECT_FALSE(log->pop(r));
}

TEST_F(LoopReload, OpensThePathAgainAfterAReset) {
  ASSERT_TRUE(loop_.start().has_value());
  ASSERT_EQ(runs(), kRunning);
  ASSERT_TRUE(loop_.after_reset().has_value());
  EXPECT_EQ(runs(), kPaused);
  EXPECT_EQ(book_.unreliable(),
            (book::Unreliable{.reason = book::Reason::kRestart, .seq = std::nullopt}));
  load();
  ring_.restart();
  ASSERT_TRUE(driver_.killed());
  EXPECT_CALL(dev_, csr_write32(csr::kRiskCtrl.addr(), 0));
  ASSERT_TRUE(loop_.resume().has_value());
  EXPECT_EQ(runs(), kRunning);
  EXPECT_FALSE(driver_.killed());
}

// A load without after_reset(): the next UserRefNum may have been used, so nothing goes on.
TEST_F(LoopReload, StaysPausedWithAStaleUserRef) {
  ASSERT_TRUE(loop_.stop().has_value());
  load();
  EXPECT_CALL(dev_, csr_write32(csr::kRiskCtrl.addr(), 0)).Times(0);
  const auto r = loop_.resume();
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, Error::Code::kUserrefStale);
  EXPECT_EQ(runs(), kPaused);
  EXPECT_EQ(loop_.error(), std::nullopt) << "not permanent: after_reset() and a load settle it";
}

// Nothing opens the path again after the emergency kill; the strategies stay paused.
TEST_F(LoopReload, NothingGoesOnAfterAnEmergencyKill) {
  ASSERT_TRUE(loop_.start().has_value());
  driver_.emergency_kill();
  ASSERT_TRUE(loop_.stop().has_value());
  EXPECT_CALL(dev_, csr_write32(csr::kRiskCtrl.addr(), 0)).Times(0);
  for (const auto& r : {loop_.resume(), loop_.confirm_open(0)}) {
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().code, Error::Code::kEmergencyKilled);
  }
  EXPECT_EQ(runs(), kPaused);
  EXPECT_FALSE(symbols_.at(0).state.is_open());
  EXPECT_EQ(loop_.error(), std::nullopt);
  EXPECT_TRUE(loop_.step().has_value()) << "the ring is still read";
}

}  // namespace
}  // namespace hft::apps

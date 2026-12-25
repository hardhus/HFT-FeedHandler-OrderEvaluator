// The log records (audit/25 S4): the text of every kind, and the numbers that show where a full
// queue dropped records. What Loop writes, and when, is loop_replay_test.cpp's.
#include "log_record.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>

#include "hft/book.hpp"
#include "hft/error.hpp"
#include "hft/order_gateway.hpp"
#include "run_state.hpp"
#include "trading_state.hpp"

namespace hft::apps {
namespace {

TEST(LogRecord, TheTextOfEveryKind) {
  EXPECT_EQ(
      to_string({.taken = 12, .locate = 5, .kind = LogKind::kState, .closed = Closed::kHalted}),
      "[12] symbol 5: closed: halted");
  EXPECT_EQ(to_string({.locate = 5, .kind = LogKind::kState}), "[0] symbol 5: open");
  LogRecord fate{.id = 7,
                 .ts = 123456,
                 .taken = 3,
                 .qty = 80,
                 .price = 1'020'005,
                 .user_ref = 44,
                 .locate = 5,
                 .kind = LogKind::kFate,
                 .side = 'B'};
  EXPECT_EQ(to_string(fate),
            "[3] order 7: sent, buy 80 at 102.0005 locate 5, user_ref 44, ts 123456");
  fate.source = OrderSource::kRule;
  fate.rule = 3;
  fate.fate = OrderFate::kRejected;
  fate.reason = RiskReason::kRingFull;
  fate.side = 'S';
  EXPECT_EQ(to_string(fate),
            "[3] rule 3: rejected RING_FULL, sell 80 at 102.0005 locate 5, user_ref 44, ts 123456");
  fate.source = OrderSource::kHost;
  fate.fate = OrderFate::kLost;
  fate.reason = RiskReason::kNone;
  fate.lost_by = LostBy::kReconcile;
  EXPECT_EQ(to_string(fate),
            "[3] order 7: lost by the reconcile, sell 80 at 102.0005 locate 5, user_ref 44, "
            "ts 123456");
  EXPECT_EQ(to_string({.locate = 5,
                       .kind = LogKind::kRun,
                       .reason = RiskReason::kInvalid,
                       .strategy = LogStrategy::kImbalance,
                       .run = Run::kStopped}),
            "[0] imbalance 5: stopped by INVALID");
  EXPECT_EQ(to_string({.locate = 5, .kind = LogKind::kRun, .run = Run::kPaused}),
            "[0] taker 5: paused");
  EXPECT_EQ(to_string({.kind = LogKind::kBook,
                       .unreliable = static_cast<uint8_t>(book::Reason::kRestart),
                       .partial = true}),
            "[0] book: unreliable: restart, partial");
  EXPECT_EQ(to_string({.kind = LogKind::kBook}), "[0] book: reliable");
  EXPECT_EQ(to_string({.locate = 5, .kind = LogKind::kArm, .rule = 3}),
            "[0] rule 3: armed, locate 5");
  EXPECT_EQ(to_string({.locate = 5, .kind = LogKind::kDisarm, .rule = 3}),
            "[0] rule 3: disarmed, locate 5");
  const Error full{.code = Error::Code::kMailboxFull, .addr = 0x20, .value = 0};
  LogRecord order{
      .id = 9, .qty = 10, .price = 9'999, .locate = 6, .kind = LogKind::kOrder, .side = 'B'};
  EXPECT_EQ(to_string(order), "[0] order 9: to the mailbox, buy 10 at 0.9999 locate 6");
  order.kind = LogKind::kNoOrder;
  order.code = full.code;
  order.addr = full.addr;
  EXPECT_EQ(to_string(order), "[0] no order: buy 10 at 0.9999 locate 6, " + to_string(full));
  EXPECT_EQ(to_string({.value = 2, .kind = LogKind::kCommand, .command = LogCommand::kConfirmOpen}),
            "[0] command confirm_open, symbol 2");
  EXPECT_EQ(to_string({.kind = LogKind::kCommand, .command = LogCommand::kAfterReset}),
            "[0] command after_reset");
  EXPECT_EQ(to_string({.addr = 0x20,
                       .kind = LogKind::kFailed,
                       .command = LogCommand::kResume,
                       .code = Error::Code::kMailboxFull}),
            "[0] command resume failed: " + to_string(full));
  EXPECT_EQ(to_string({.addr = 0x20, .kind = LogKind::kError, .code = Error::Code::kMailboxFull}),
            "[0] PERMANENT ERROR, killed: " + to_string(full));
}

TEST(LogRecord, AValueWithoutANameIsShownAsOne) {
  EXPECT_EQ(to_string({.kind = LogKind::kState, .closed = static_cast<Closed>(200)}),
            "[0] symbol 0: ?");
}

TEST(LogQueue, TheNumbersShowWhatAFullQueueDropped) {
  const auto q = std::make_unique<LogQueue>();
  for (std::size_t i = 0; i < LogQueue::kSlots; ++i) q->push({});
  q->push({});  // dropped: 4096 and 4097
  q->push({});
  LogRecord r;
  ASSERT_TRUE(q->pop(r));
  EXPECT_EQ(r.n, 0U);
  q->push({});
  EXPECT_EQ(q->pushed(), LogQueue::kSlots + 3);
  uint64_t last = 0;
  while (q->pop(r)) {
    EXPECT_EQ(r.n, last == LogQueue::kSlots - 1 ? last + 3 : last + 1);
    last = r.n;
  }
  EXPECT_EQ(last, LogQueue::kSlots + 2);
}

}  // namespace
}  // namespace hft::apps

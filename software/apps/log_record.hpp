// The hot path's log (audit/25 S4, decision 4): what apps::Loop did, as fixed 64-byte records, from
// the hot path thread to the thread that writes the text (log_writer.hpp). Written: an order given
// to the gateway, an order's fate, a rule armed or disarmed, a symbol's, a strategy's or the book's
// state changing, the owner's commands, the permanent error. Nothing per ring entry.
//
// Order within one ring entry: the trading states, each order event with the strategies it stopped
// or paused, the book, then per symbol the arm command and the order. The golden is
// firmware/tb/model/host_loop.py.
//
// push() never waits: a record that finds the queue full is dropped. Every record carries its
// number, so the reader sees where records are missing and how many.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>

#include "hft/book.hpp"
#include "hft/error.hpp"
#include "hft/order_gateway.hpp"
#include "hft/spsc_queue.hpp"
#include "run_state.hpp"
#include "trading_state.hpp"

namespace hft::apps {

// The fields each kind has, besides n and taken.
enum class LogKind : uint8_t {
  kState,    // locate, closed: the symbol's new state
  kFate,     // fate, source, rule (kRule) or id (kHost), reason, lost_by, side, qty, price, locate,
             // user_ref, ts: the gateway's OrderEvent
  kRun,      // locate, strategy, run, reason (what stopped it): the strategy's new state
  kBook,     // unreliable (0: reliable), partial: the book's new marks
  kArm,      // locate, rule
  kDisarm,   // locate, rule
  kOrder,    // locate, side, qty, price, id: the imbalance strategy's order, in the mailbox
  kNoOrder,  // locate, side, qty, price, code, addr, value: the gateway did not take it
  kCommand,  // command, value (kConfirmOpen: the symbol)
  kFailed,   // command, code, addr, value: its error
  kError,    // code, addr, value: the permanent error; the core is killed
};

enum class LogStrategy : uint8_t { kTaker = 0, kImbalance = 1 };

// Loop's calls.
enum class LogCommand : uint8_t {
  kStart,
  kStop,
  kResume,
  kConfirmOpen,
  kReconcileBegin,
  kReconcileEnd,
  kAfterReset,
};

struct LogRecord {
  uint64_t n = 0;  // the record's number from 0, dropped ones included: LogQueue::push() sets it
  uint64_t id = 0;
  uint64_t ts = 0;
  uint32_t taken = 0;  // ring entries taken so far, the current one included (low 32 bits)
  uint32_t qty = 0;
  uint32_t price = 0;
  uint32_t user_ref = 0;
  uint32_t addr = 0;
  uint32_t value = 0;
  uint16_t locate = 0;
  LogKind kind = LogKind::kState;
  uint8_t side = 0;
  uint8_t rule = 0;
  OrderFate fate = OrderFate::kSent;
  OrderSource source = OrderSource::kHost;
  RiskReason reason = RiskReason::kNone;
  LostBy lost_by = LostBy::kNone;
  Closed closed = Closed::kOpen;
  LogStrategy strategy = LogStrategy::kTaker;
  Run run = Run::kRunning;
  LogCommand command = LogCommand::kStart;
  Error::Code code = Error::Code::kTimeout;
  uint8_t unreliable = 0;  // book::Reason, 0: none
  bool partial = false;
};
static_assert(sizeof(LogRecord) == 64 && std::is_trivially_copyable_v<LogRecord>);

// One line of text without its end; slow path.
std::string to_string(const LogRecord& r);

class LogQueue {
 public:
  static constexpr std::size_t kSlots = std::size_t{1} << 12;

  // The hot path thread only.
  void push(LogRecord r) {
    r.n = pushed_.load(std::memory_order_relaxed);
    (void)queue_.try_push(r);  // full: dropped, and the next record's number tells
    pushed_.store(r.n + 1, std::memory_order_release);
  }
  // The reader's thread only.
  [[nodiscard]] bool pop(LogRecord& r) { return queue_.try_pop(r); }
  // Records pushed so far, dropped ones included; any thread.
  [[nodiscard]] uint64_t pushed() const { return pushed_.load(std::memory_order_acquire); }

 private:
  SpscQueue<LogRecord, kSlots> queue_;
  alignas(kNoSharing) std::atomic<uint64_t> pushed_{0};
};
static_assert(alignof(LogQueue) == kNoSharing &&
                  sizeof(LogQueue) == sizeof(SpscQueue<LogRecord, LogQueue::kSlots>) + kNoSharing,
              "the queue's two sides, its slots and the count are on lines of their own");

}  // namespace hft::apps

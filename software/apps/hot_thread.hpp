// hft::apps::HotThread (audit/25 S5): the thread that reads the ring. From start() to finish() it
// is the only one that touches the Driver, the EventRing, the Loop and their parts; the management
// thread sends it commands through a queue and gets one reply to each. Every turn looks for an
// emergency kill and for one command, then takes one ring entry. It never sleeps: it needs a CPU
// of its own.
//
// What the management thread does itself, both allowed next to the hot thread (device.hpp):
//   - the health check: ask_if_reset() reads RESET_SEEN, a round trip to the card that has no place
//     on the hot path;
//   - emergency_kill(), for when the hot thread does not answer or turns() stands still: it goes to
//     the core past the hot thread. It is for good: the hot thread stops the strategies and reads
//     on, so the fate of the last orders is still seen, but nothing opens the order path again.
//
// Owner's order: Driver::load(), Loop::create() and start(), then this class, start(), and
// kResume or kConfirmOpen as needed. At the end finish(): kill = 1, what is in the ring is read,
// the thread ends; then LogWriter::finish(). After that the parts are the caller's again.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <thread>

#include "hft/counters.hpp"
#include "hft/device.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/spsc_queue.hpp"
#include "loop.hpp"

namespace hft::apps {

enum class HotCommand : uint8_t {
  kStop,         // Loop::stop(): the one command that is never refused
  kResume,       // Loop::resume(); refused (kNotCaughtUp) while a kReconcile is under way
  kConfirmOpen,  // Loop::confirm_open(value); kBadConfig (addr 0, value) for no such symbol
  kAddBudget,    // Driver::add_budget(value)
  kReconcile,    // Loop::reconcile_begin(), the ring read to its index, reconcile_end(): the reply
                 // comes then. Another kReconcile or a kAfterReset ends it first (kNotCaughtUp).
  kAfterReset,   // the ring read to its end, Loop::after_reset(), Driver::load(),
                 // EventRing::restart(). The budget and kResume are the operator's next commands.
  kSnapshot,     // Driver::snapshot(): the ring waits for some 90 register reads
};

// What the queue to the hot thread carries.
struct HotRequest {
  HotCommand command = HotCommand::kStop;
  uint32_t value = 0;
};

struct HotReply {
  HotCommand command = HotCommand::kStop;
  std::optional<Error> error;
  std::optional<Snapshot> snapshot;  // kSnapshot's
};

struct HotThreadOptions {
  std::optional<unsigned> cpu;  // the one CPU it runs on
  // mlockall(MCL_CURRENT): the whole process as it is at start() stays in memory. RLIMIT_MEMLOCK
  // must allow it.
  bool lock_memory = false;
};

class HotThread {
 public:
  static constexpr std::size_t kCommands = 16;  // under way at a time

  // All of them outlive this object; the ring and the loop are the driver's.
  HotThread(Device& dev, Driver& driver, EventRing& ring, Loop& loop, HotThreadOptions options = {})
      : dev_(&dev), driver_(&driver), ring_(&ring), loop_(&loop), options_(options) {}
  HotThread(const HotThread&) = delete;
  HotThread& operator=(const HotThread&) = delete;
  HotThread(HotThread&&) = delete;
  HotThread& operator=(HotThread&&) = delete;
  ~HotThread() { finish(); }

  // The management thread calls everything below.

  // Once. kThreadSetup if an option could not be had: then no part was touched.
  Result<void> start();
  // A second call does nothing. A command without a reply by now was not finished.
  void finish();

  // False: kCommands are under way, or a kAfterReset is and this is another. Pick the replies up.
  [[nodiscard]] bool send(HotCommand command, uint32_t value = 0);
  // The next reply, in the order the commands ended.
  [[nodiscard]] std::optional<HotReply> reply();
  // Reads RESET_SEEN and, after a reset, sends kAfterReset: true if it did. Not while one is under
  // way. A kAfterReset that failed may have cleared RESET_SEEN: send it again by hand, until then
  // the ring is not read and only kStop is taken.
  [[nodiscard]] bool ask_if_reset();

  void emergency_kill() { driver_->emergency_kill(); }

  // The loop's permanent error, once there is one: the core is killed, every command but kStop is
  // refused with it, and the process starts again.
  [[nodiscard]] std::optional<Error> error() const;
  // Turns so far: it stands still only if the hot thread does.
  [[nodiscard]] uint64_t turns() const { return hot_.turns.load(std::memory_order_relaxed); }

 private:
  enum class Go : uint8_t { kWait, kRun, kQuit };

  // The hot thread.
  void run(const std::stop_token& stop);
  void turn();
  void take_entry();
  void execute(const HotRequest& request);
  Result<void> run_command(const HotRequest& request);
  [[nodiscard]] Result<void> refused(HotCommand command) const;
  void end_reconcile(const Result<void>& result);
  Result<void> after_reset();
  Result<bool> step();         // Loop::step(), its error published
  Result<void> read_to_end();  // at most one ring of entries
  void answer(HotCommand command, const Result<void>& result);

  Device* dev_;
  Driver* driver_;
  EventRing* ring_;
  Loop* loop_;
  HotThreadOptions options_;

  // Each thread's data on cache lines of its own: a struct's size is a multiple of its alignment,
  // so nothing after it shares its last line either.
  struct alignas(kNoSharing) Hot {
    bool emergency_seen = false;
    std::optional<uint32_t> reconcile;  // the index the ring must be read to
    std::optional<Error> load_error;  // of the last load, if it failed: the ring is not to be read
    // Read by the management thread:
    std::atomic<uint64_t> turns{0};
    std::atomic<bool> failed{false};  // error is written
    std::optional<Error> error;
  };
  struct alignas(kNoSharing) Management {
    std::size_t under_way = 0;
    bool reset_under_way = false;
  };
  static_assert(alignof(Hot) == kNoSharing && alignof(Management) == kNoSharing &&
                alignof(SpscQueue<HotRequest, kCommands>) == kNoSharing);
  Hot hot_;
  Management management_;
  std::atomic<Go> go_{Go::kWait};
  SpscQueue<HotRequest, kCommands> commands_;
  SpscQueue<HotReply, kCommands> replies_;  // never full: at most kCommands are under way
  std::jthread thread_;                     // last: it uses the others
};

}  // namespace hft::apps

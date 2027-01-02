// hft::apps::HotThread (audit/25 S5): the commands of a management thread while the ring runs, the
// reset, the reconcile, the emergency kill past a stuck hot thread, pinning and the locked memory.
// What Loop does for each command is tests/replay/loop_replay_test.cpp's.
#include "hot_thread.hpp"

#include <gtest/gtest.h>
#include <sched.h>
#include <sys/mman.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#include "gen/event_desc.h"
#include "hft/counters.hpp"
#include "hft/csr.hpp"
#include "hft/error.hpp"
#include "hot_rig.hpp"
#include "run_state.hpp"
#include "trading_state.hpp"
#include "until.hpp"

namespace hft::apps {
namespace {

using hot::HotDevice;
using hot::kN;
using hot::Rig;

constexpr Error kEmergency{
    .code = Error::Code::kEmergencyKilled, .addr = csr::kRiskCtrl.addr(), .value = 0};

Error not_caught_up(uint32_t index) {
  return {.code = Error::Code::kNotCaughtUp, .addr = csr::kRingDoneIdx.addr(), .value = index};
}

template <class R>
Run taker_run(const R& rig) {
  const auto& taker = rig.symbols.at(0).taker;
  if (!taker) throw std::logic_error("the rig has a taker");
  return taker->state().run();
}

TEST(HotThread, TakesTheEntriesAndTheCommands) {
  const auto rig = std::make_unique<Rig<>>();
  ASSERT_TRUE(rig->hot.start().has_value());
  bool written = false;
  std::jthread core([&] { written = rig->dev.write(20'000); });
  for (int i = 0; i < 200; ++i) {
    EXPECT_EQ(rig->ask(HotCommand::kStop).error, std::nullopt);
    EXPECT_EQ(rig->dev.kill(), 1U);
    EXPECT_EQ(rig->ask(HotCommand::kResume).error, std::nullopt);
    EXPECT_EQ(rig->dev.kill(), 0U);
    EXPECT_EQ(rig->ask(HotCommand::kAddBudget, 3).error, std::nullopt);
  }
  EXPECT_EQ(rig->ask(HotCommand::kConfirmOpen, 0).error, std::nullopt);
  EXPECT_EQ(rig->ask(HotCommand::kConfirmOpen, 1).error,
            (Error{.code = Error::Code::kBadConfig, .addr = 0, .value = 1}));
  const HotReply s = rig->ask(HotCommand::kSnapshot);
  EXPECT_EQ(s.command, HotCommand::kSnapshot);
  EXPECT_EQ(s.error, std::nullopt);
  EXPECT_EQ(s.snapshot.value_or(Snapshot{}).seq, 1U);
  core.join();
  EXPECT_TRUE(written);
  rig->hot.finish();
  EXPECT_EQ(rig->ring.index(), 20'000U) << "finish() reads what is left";
  EXPECT_EQ(rig->dev.budget(), 600U);
  EXPECT_EQ(rig->dev.kill(), 1U);
  EXPECT_EQ(rig->hot.error(), std::nullopt);
  EXPECT_FALSE(rig->hot.reply().has_value()) << "one reply per command";
}

// A snapshot the core does not take in time: the error and no numbers, and the next one is good.
TEST(HotThread, ASnapshotThatFailsGivesItsErrorAndNoNumbers) {
  const auto rig = std::make_unique<Rig<>>();
  ASSERT_TRUE(rig->hot.start().has_value());
  rig->dev.hold_snapshots(true);
  const HotReply failed = rig->ask(HotCommand::kSnapshot);
  EXPECT_EQ(failed.command, HotCommand::kSnapshot);
  EXPECT_EQ(failed.error,
            (Error{.code = Error::Code::kTimeout, .addr = csr::kStatsSeq.addr(), .value = 0}));
  EXPECT_FALSE(failed.snapshot.has_value());
  rig->dev.hold_snapshots(false);
  const HotReply next = rig->ask(HotCommand::kSnapshot);
  EXPECT_EQ(next.error, std::nullopt);
  EXPECT_EQ(next.snapshot.value_or(Snapshot{}).seq, 2U) << "after the late one";
  EXPECT_EQ(rig->hot.error(), std::nullopt) << "not permanent";
}

TEST(HotThread, AnswersInOrderAndTakesNoMoreThanItCanAnswer) {
  const auto rig = std::make_unique<Rig<>>();
  for (uint32_t i = 0; i < HotThread::kCommands; ++i) {
    ASSERT_TRUE(rig->hot.send(i % 2 == 0 ? HotCommand::kStop : HotCommand::kAddBudget, i));
  }
  EXPECT_FALSE(rig->hot.send(HotCommand::kStop));
  ASSERT_TRUE(rig->hot.start().has_value());
  ASSERT_TRUE(until([&] { return rig->hot.turns() > 2 * HotThread::kCommands; }));
  EXPECT_FALSE(rig->hot.send(HotCommand::kStop)) << "the replies still take their places";
  for (uint32_t i = 0; i < HotThread::kCommands; ++i) {
    EXPECT_EQ(rig->answer().command, i % 2 == 0 ? HotCommand::kStop : HotCommand::kAddBudget);
  }
  EXPECT_TRUE(rig->hot.send(HotCommand::kStop));
}

// ---------------------------------------------------------------- the emergency kill

// A hot thread that stands still in the device while held.
class StuckDevice : public HotDevice {
 public:
  void poll_hook() override {
    (void)until([this] { return !held_.load(); });
  }
  void hold(bool on) { held_ = on; }

 private:
  std::atomic<bool> held_{false};
};

TEST(HotThread, AnEmergencyKillGoesPastAStuckHotThread) {
  const auto rig = std::make_unique<Rig<StuckDevice>>();
  ASSERT_TRUE(rig->hot.start().has_value());
  ASSERT_EQ(rig->ask(HotCommand::kResume).error, std::nullopt);
  ASSERT_EQ(rig->dev.kill(), 0U);
  rig->dev.hold(true);
  uint64_t turns = 0;
  ASSERT_TRUE(until([&] {
    turns = rig->hot.turns();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return rig->hot.turns() == turns;
  }));
  ASSERT_TRUE(rig->hot.send(HotCommand::kResume)) << "waiting when the kill comes";
  rig->hot.emergency_kill();
  EXPECT_EQ(rig->dev.kill(), 1U);
  EXPECT_EQ(rig->hot.turns(), turns) << "it is still stuck";

  rig->dev.hold(false);
  EXPECT_EQ(rig->answer().error, kEmergency);
  EXPECT_EQ(rig->ask(HotCommand::kConfirmOpen, 0).error, kEmergency);
  EXPECT_EQ(rig->ask(HotCommand::kStop).error, std::nullopt);
  // It reads on: the fate of the last orders comes through the ring.
  EXPECT_TRUE(rig->dev.write(2 * kN));
  // A reset does not help either.
  rig->dev.reset();
  ASSERT_TRUE(rig->hot.ask_if_reset());
  EXPECT_EQ(rig->answer().error, kEmergency);
  EXPECT_EQ(rig->ask(HotCommand::kResume).error, kEmergency);
  rig->hot.finish();
  EXPECT_EQ(rig->dev.kill(), 1U);
  EXPECT_EQ(rig->ring.index(), 2 * kN);
  EXPECT_EQ(taker_run(*rig), Run::kPaused);
  EXPECT_EQ(rig->hot.error(), std::nullopt);
}

// The hot thread stops the strategies by itself, no command needed.
TEST(HotThread, AnEmergencyKillPausesTheStrategies) {
  const auto rig = std::make_unique<Rig<>>();
  ASSERT_TRUE(rig->hot.start().has_value());
  ASSERT_EQ(rig->ask(HotCommand::kResume).error, std::nullopt);
  const uint32_t writes = rig->dev.kill_writes();
  rig->hot.emergency_kill();
  const uint64_t turns = rig->hot.turns();
  ASSERT_TRUE(until([&] { return rig->hot.turns() > turns + 20; }));
  EXPECT_EQ(rig->dev.kill_writes(), writes + 2) << "its own, and Loop::stop()'s, once";
  EXPECT_TRUE(rig->driver.emergency_killed());
  EXPECT_EQ(rig->ask(HotCommand::kResume).error, kEmergency);
  rig->hot.finish();
  EXPECT_EQ(taker_run(*rig), Run::kPaused);
}

// Against a stream of resumes, at any moment: the core ends killed.
TEST(HotThread, AnEmergencyKillWinsAgainstResumes) {
  for (int round = 0; round < 100; ++round) {
    const auto rig = std::make_unique<Rig<>>();
    ASSERT_TRUE(rig->hot.start().has_value());
    for (int i = 0; i < 8; ++i) {
      ASSERT_TRUE(rig->hot.send(i % 2 == 0 ? HotCommand::kResume : HotCommand::kStop));
    }
    for (int i = 0; i < round % 8; ++i) (void)rig->answer();
    rig->hot.emergency_kill();
    for (int i = round % 8; i < 8; ++i) (void)rig->answer();
    EXPECT_EQ(rig->dev.kill(), 1U) << round;
  }
}

// ---------------------------------------------------------------- the reset

TEST(HotThread, LoadsAgainAfterAReset) {
  const auto rig = std::make_unique<Rig<>>();
  ASSERT_TRUE(rig->hot.start().has_value());
  EXPECT_FALSE(rig->hot.ask_if_reset());
  ASSERT_TRUE(rig->dev.write(kN + 5));
  rig->dev.reset();
  ASSERT_TRUE(rig->hot.ask_if_reset());
  EXPECT_FALSE(rig->hot.ask_if_reset()) << "one at a time";
  EXPECT_FALSE(rig->hot.send(HotCommand::kAfterReset));
  EXPECT_EQ(rig->answer().error, std::nullopt);
  EXPECT_FALSE(rig->dev.reset_seen());
  EXPECT_FALSE(rig->hot.ask_if_reset());
  EXPECT_EQ(rig->dev.kill(), 1U);
  ASSERT_TRUE(rig->dev.write(7));  // the new ring, from entry 0
  EXPECT_EQ(rig->ask(HotCommand::kResume).error, std::nullopt);
  EXPECT_EQ(rig->dev.kill(), 0U);
  rig->dev.reset();
  EXPECT_TRUE(rig->hot.ask_if_reset()) << "the next reset";
  EXPECT_EQ(rig->answer().error, std::nullopt);
  EXPECT_EQ(rig->ask(HotCommand::kConfirmOpen, 0).error, std::nullopt);
  ASSERT_TRUE(rig->dev.write(3));
  rig->hot.finish();
  EXPECT_EQ(rig->symbols.at(0).state.closed(), Closed::kNotListed) << "not the reset's loss";
  EXPECT_EQ(rig->ring.index(), 3U);
  EXPECT_EQ(rig->driver.loads(), 3U);
}

TEST(HotThread, AFailedLoadIsTriedAgainAndNothingElseIsTaken) {
  const auto rig = std::make_unique<Rig<>>();
  ASSERT_TRUE(rig->hot.start().has_value());
  rig->dev.set_ring_status(csr::RingStatusEnableErr::put(1));
  rig->dev.reset();
  ASSERT_TRUE(rig->hot.ask_if_reset());
  const auto failed = rig->answer().error;
  EXPECT_EQ(failed, (Error{.code = Error::Code::kRingEnableRefused,
                           .addr = csr::kRingStatus.addr(),
                           .value = csr::RingStatusEnableErr::put(1)}));
  EXPECT_EQ(rig->ask(HotCommand::kResume).error, failed);
  EXPECT_EQ(rig->ask(HotCommand::kReconcile).error, failed);
  EXPECT_EQ(rig->ask(HotCommand::kStop).error, std::nullopt);
  EXPECT_EQ(rig->dev.kill(), 1U);
  // What the ring memory holds now is nobody's: not read, not by the next try either.
  ASSERT_TRUE(rig->dev.write(1, desc::Kind{7}));
  const uint64_t turns = rig->hot.turns();
  ASSERT_TRUE(until([&] { return rig->hot.turns() > turns + 20; }));
  EXPECT_EQ(rig->hot.error(), std::nullopt);
  rig->dev.reset();
  rig->dev.set_ring_status(0);
  EXPECT_EQ(rig->ask(HotCommand::kAfterReset).error, std::nullopt);
  EXPECT_EQ(rig->ask(HotCommand::kResume).error, std::nullopt) << "the fresh UserRefNum was kept";
  ASSERT_TRUE(rig->dev.write(4));
  rig->hot.finish();
  EXPECT_EQ(rig->ring.index(), 4U);
}

// ---------------------------------------------------------------- the reconcile

TEST(HotThread, AReconcileEndsWhenTheRingIsReadToItsIndex) {
  const auto rig = std::make_unique<Rig<>>();
  ASSERT_TRUE(rig->hot.start().has_value());
  ASSERT_EQ(rig->ask(HotCommand::kResume).error, std::nullopt);
  EXPECT_EQ(rig->ask(HotCommand::kReconcile).error, std::nullopt) << "nothing to read: at once";
  EXPECT_EQ(rig->dev.kill(), 1U);

  rig->dev.set_done_idx(6);
  ASSERT_TRUE(rig->hot.send(HotCommand::kReconcile));
  ASSERT_TRUE(rig->dev.write(5));
  EXPECT_EQ(rig->ask(HotCommand::kResume).error, not_caught_up(6)) << "its reply comes first";
  EXPECT_EQ(rig->dev.kill(), 1U);
  EXPECT_EQ(rig->ask(HotCommand::kStop).error, std::nullopt);
  ASSERT_TRUE(rig->dev.write(1));
  const HotReply done = rig->answer();
  EXPECT_EQ(done.command, HotCommand::kReconcile);
  EXPECT_EQ(done.error, std::nullopt);
  EXPECT_EQ(rig->ask(HotCommand::kResume).error, std::nullopt);
  EXPECT_EQ(rig->dev.kill(), 0U);
}

// Refused at its beginning: one answer, and nothing is under way after it.
TEST(HotThread, AReconcileThatCannotBeginIsNotUnderWay) {
  const auto rig = std::make_unique<Rig<>>();
  ASSERT_TRUE(rig->hot.start().has_value());
  rig->dev.set_bresp_err(2);
  const HotReply refused = rig->ask(HotCommand::kReconcile);
  EXPECT_EQ(refused.command, HotCommand::kReconcile);
  EXPECT_EQ(refused.error, (Error{.code = Error::Code::kRingWriteError,
                                  .addr = decltype(csr::kRingBrespErr)::kLo,
                                  .value = 2}));
  EXPECT_EQ(rig->dev.kill(), 1U);
  ASSERT_TRUE(rig->dev.write(3));
  EXPECT_EQ(rig->ask(HotCommand::kResume).error, std::nullopt) << "nothing to catch up with";
  rig->dev.set_bresp_err(0);
  EXPECT_EQ(rig->ask(HotCommand::kReconcile).error, std::nullopt);
  rig->hot.finish();
  EXPECT_FALSE(rig->hot.reply().has_value()) << "one reply per command";
}

TEST(HotThread, AnotherReconcileOrAResetEndsAReconcile) {
  const auto rig = std::make_unique<Rig<>>();
  ASSERT_TRUE(rig->hot.start().has_value());
  rig->dev.set_done_idx(9);
  for (int i = 0; i < 3; ++i) ASSERT_TRUE(rig->hot.send(HotCommand::kReconcile));
  EXPECT_EQ(rig->answer().error, not_caught_up(9));
  EXPECT_EQ(rig->answer().error, not_caught_up(9));
  ASSERT_TRUE(rig->dev.write(9));
  EXPECT_EQ(rig->answer().error, std::nullopt) << "the last one";

  rig->dev.set_done_idx(20);
  ASSERT_TRUE(rig->hot.send(HotCommand::kReconcile));
  rig->dev.reset();
  ASSERT_TRUE(rig->hot.ask_if_reset());
  const HotReply ended = rig->answer();
  EXPECT_EQ(ended.command, HotCommand::kReconcile);
  EXPECT_EQ(ended.error, not_caught_up(20));
  const HotReply loaded = rig->answer();
  EXPECT_EQ(loaded.command, HotCommand::kAfterReset);
  EXPECT_EQ(loaded.error, std::nullopt);
  EXPECT_EQ(rig->ask(HotCommand::kResume).error, std::nullopt);
}

// ---------------------------------------------------------------- the permanent error

TEST(HotThread, APermanentErrorKillsAndIsToldToEveryCommand) {
  const auto rig = std::make_unique<Rig<>>();
  ASSERT_TRUE(rig->hot.start().has_value());
  ASSERT_EQ(rig->ask(HotCommand::kResume).error, std::nullopt);
  rig->dev.set_done_idx(2);
  ASSERT_TRUE(rig->hot.send(HotCommand::kReconcile));
  ASSERT_TRUE(rig->dev.write(1, desc::Kind{7}));
  const Error error{.code = Error::Code::kRingKind, .addr = 0, .value = 7};
  EXPECT_EQ(rig->answer().error, error) << "the reconcile";
  EXPECT_EQ(rig->hot.error(), error);
  EXPECT_EQ(rig->dev.kill(), 1U);
  for (const HotCommand c :
       {HotCommand::kResume, HotCommand::kConfirmOpen, HotCommand::kAddBudget,
        HotCommand::kReconcile, HotCommand::kAfterReset, HotCommand::kSnapshot}) {
    EXPECT_EQ(rig->ask(c).error, error);
  }
  EXPECT_EQ(rig->ask(HotCommand::kStop).error, std::nullopt);
  EXPECT_EQ(rig->dev.budget(), 0U);
}

// ---------------------------------------------------------------- the thread itself

// Counts the turns on another CPU than the one it wants.
class CpuDevice : public HotDevice {
 public:
  void poll_hook() override {
    if (sched_getcpu() != wanted_.load()) elsewhere_.fetch_add(1);
  }
  void want(int cpu) { wanted_ = cpu; }
  [[nodiscard]] uint64_t elsewhere() const { return elsewhere_.load(); }

 private:
  std::atomic<int> wanted_{-1};
  std::atomic<uint64_t> elsewhere_{0};
};

TEST(HotThread, RunsOnItsCpu) {
  cpu_set_t allowed;
  ASSERT_EQ(sched_getaffinity(0, sizeof allowed, &allowed), 0);
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (!CPU_ISSET(cpu, &allowed)) continue;
    const auto rig =
        std::make_unique<Rig<CpuDevice>>(HotThreadOptions{.cpu = static_cast<unsigned>(cpu)});
    rig->dev.want(cpu);
    ASSERT_TRUE(rig->hot.start().has_value());
    ASSERT_TRUE(until([&] { return rig->hot.turns() > 1000; }));
    EXPECT_EQ(rig->dev.elsewhere(), 0U) << cpu;
  }
}

TEST(HotThread, WithoutItsCpuNothingIsTouched) {
  for (const unsigned cpu : {unsigned{CPU_SETSIZE} - 1, unsigned{CPU_SETSIZE}}) {
    const auto rig = std::make_unique<Rig<>>(HotThreadOptions{.cpu = cpu});
    const uint32_t kill = rig->dev.kill();
    EXPECT_EQ(rig->hot.start().error(),
              (Error{.code = Error::Code::kThreadSetup, .addr = 0, .value = EINVAL}));
    EXPECT_EQ(rig->hot.start().error(),
              (Error{.code = Error::Code::kThreadSetup, .addr = 2, .value = EALREADY}));
    EXPECT_EQ(rig->hot.turns(), 0U);
    rig->hot.finish();
    EXPECT_EQ(rig->dev.kill(), kill) << "finish() of a thread that never ran";
  }
}

#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)  // they ignore mlockall()
uint64_t locked_kib() {
  std::ifstream status("/proc/self/status");
  for (std::string word; status >> word;) {
    if (word != "VmLck:") continue;
    uint64_t kib = 0;
    status >> kib;
    return kib;
  }
  return 0;
}

// RLIMIT_MEMLOCK decides which of the two it is (the Pi 5's 8 MiB: an error).
TEST(HotThread, LocksTheMemoryOrSaysItCannot) {
  const auto rig = std::make_unique<Rig<>>(HotThreadOptions{.cpu = {}, .lock_memory = true});
  ASSERT_EQ(locked_kib(), 0U);
  const auto started = rig->hot.start();
  if (started) {
    EXPECT_GT(locked_kib(), 0U);
    EXPECT_EQ(munlockall(), 0);
  } else {
    EXPECT_EQ(started.error().code, Error::Code::kThreadSetup);
    EXPECT_EQ(started.error().addr, 1U);
    EXPECT_TRUE(started.error().value == ENOMEM || started.error().value == EPERM);
    EXPECT_EQ(rig->hot.turns(), 0U);
  }
}
#endif

}  // namespace
}  // namespace hft::apps

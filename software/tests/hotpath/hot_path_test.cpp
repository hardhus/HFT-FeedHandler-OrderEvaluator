// The hot path's rules (audit/17 section 4, audit/25 S3), checked on every closed-loop script of
// firmware/tb/common/loop_vectors.py, the permanent errors and the owner's commands included: the
// loop calls no allocator, makes no system call and takes no page fault.
//
// Each script is read into plain actions first and then played without any test code in between, so
// the whole run can be checked, the device's part of it too. That the loop does the right thing is
// loop_replay_test.cpp's; here the device still refuses any register access that is not the
// model's, and the run must reach the script's end.
//
// Each check has a test that it sees what it is for.
#include <gtest/gtest.h>
#include <linux/bpf_common.h>
#include <linux/filter.h>
#include <linux/prctl.h>
#include <linux/seccomp.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "alloc_count.hpp"
#include "hft/error.hpp"
#include "log_record.hpp"
#include "loop.hpp"
#include "loop_host.hpp"
#include "vectors.hpp"

namespace hft::apps {
namespace {

using hotpath::allocator_calls;
using replaying::Host;

enum class Verb : uint8_t {
  kStart,
  kStop,
  kResume,
  kBudget,
  kConfirm,
  kPoll,
  kFatal,
  kReconcileBegin,
  kReconcileEnd,
  kAfterReset
};

struct Action {
  Verb verb;
  uint64_t arg;
};

std::vector<Action> actions_of(const std::vector<vectors::Line>& lines) {
  static const std::map<std::string, Verb> kVerbs{{"start", Verb::kStart},
                                                  {"stop", Verb::kStop},
                                                  {"resume", Verb::kResume},
                                                  {"budget", Verb::kBudget},
                                                  {"confirm", Verb::kConfirm},
                                                  {"poll", Verb::kPoll},
                                                  {"fatal", Verb::kFatal},
                                                  {"reconcile_begin", Verb::kReconcileBegin},
                                                  {"reconcile_end", Verb::kReconcileEnd},
                                                  {"after_reset", Verb::kAfterReset}};
  std::vector<Action> actions;
  for (const auto& l : lines) {
    if (l.words.at(0) != "host") continue;
    const Verb verb = kVerbs.at(l.words.at(1));
    const bool number = verb == Verb::kBudget || verb == Verb::kConfirm || verb == Verb::kPoll;
    actions.push_back({.verb = verb, .arg = number ? vectors::parse_hex(l.words.at(2)) : 0});
  }
  return actions;
}

// A script ready to play.
class Playback {
 public:
  explicit Playback(const std::string& name)
      : host_(name, 16),
        loop_(replaying::must(host_.loop(log_.get()))),
        actions_(actions_of(host_.lines)) {}

  // The whole script; false if an action did not go as the script says.
  [[nodiscard]] bool play() {
    return std::ranges::all_of(actions_, [this](const Action& a) { return act(a); });
  }
  void verify_done() { host_.dev.verify_done(); }
  [[nodiscard]] bool dropped_records() const { return log_->pushed() > LogQueue::kSlots; }

 private:
  [[nodiscard]] bool act(const Action& a) {
    switch (a.verb) {
      case Verb::kStart:
        return loop_.start().has_value();
      case Verb::kStop:
        return loop_.stop().has_value();
      case Verb::kResume:
        return loop_.resume().has_value();
      case Verb::kBudget:
        return host_.driver.add_budget(static_cast<uint32_t>(a.arg)).has_value();
      case Verb::kConfirm:
        return loop_.confirm_open(a.arg).has_value();
      case Verb::kPoll:
        return poll(a.arg);
      case Verb::kFatal:  // the next entry gives the permanent error, then resume() refuses
        return !poll(1) && loop_.error().has_value() && !loop_.resume().has_value();
      case Verb::kReconcileBegin:
        return loop_.reconcile_begin().has_value();
      case Verb::kReconcileEnd:
        return loop_.reconcile_end().has_value();
      case Verb::kAfterReset:
        return loop_.after_reset().has_value();
    }
    return false;
  }

  [[nodiscard]] bool poll(uint64_t n) {
    for (uint64_t taken = 0, idle = 0; taken < n;) {
      host_.dev.poll_hook();
      const auto r = loop_.step();
      if (!r) return false;
      taken += uint64_t{*r};
      idle = *r ? 0 : idle + 1;
      if (idle == 100) return false;
    }
    return true;
  }

  // Room for kRoom records only and nobody reads it: the longer scripts find it full, so a dropped
  // record is checked too.
  static constexpr std::size_t kRoom = 100;
  static std::unique_ptr<LogQueue> nearly_full() {
    auto log = std::make_unique<LogQueue>();
    for (std::size_t i = kRoom; i < LogQueue::kSlots; ++i) log->push({});
    return log;
  }

  std::unique_ptr<LogQueue> log_ = nearly_full();
  Host host_;
  Loop loop_;
  std::vector<Action> actions_;
};

// Every script the generator wrote.
std::vector<std::string> scripts() {
  std::vector<std::string> names;
  for (const auto& f : std::filesystem::directory_iterator(HFT_LOOP_VECTORS)) {
    if (f.path().extension() == ".vec") names.push_back(f.path().stem().string());
  }
  std::ranges::sort(names);
  return names;
}

// ---------------------------------------------------------------- allocations

TEST(HotPath, CallsNoAllocator) {
  const auto names = scripts();
  ASSERT_GE(names.size(), 15U);
  std::size_t dropped = 0;  // scripts that filled the log queue
  for (const auto& name : names) {
    Playback run(name);
    const uint64_t before = allocator_calls();
    const bool played = run.play();
    const uint64_t calls = allocator_calls() - before;
    ASSERT_TRUE(played) << name;
    run.verify_done();
    EXPECT_EQ(calls, 0U) << name;
    dropped += std::size_t{run.dropped_records()};
  }
  EXPECT_GT(dropped, 0U);
  EXPECT_LT(dropped, names.size());
}

TEST(HotPathChecks, EveryAllocatorCallCounts) {
  const auto calls = [](const auto& f) {
    const uint64_t before = allocator_calls();
    f();
    return allocator_calls() - before;
  };
  // Through a volatile pointer, or the compiler drops the pair.
  EXPECT_EQ(calls([] {
              const int* volatile p = new int(1);  // NOLINT(cppcoreguidelines-owning-memory)
              delete p;                            // NOLINT(cppcoreguidelines-owning-memory)
            }),
            2U);
  EXPECT_EQ(calls([] { const std::vector<int> v(1000); }), 2U);
  EXPECT_EQ(calls([] {}), 0U);
}

// -------------------------------------------------------------- system calls

// From here on every system call of this thread but exit_group kills the process.
bool forbid_system_calls() {
  std::array<sock_filter, 4> filter{{
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_exit_group, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
  }};
  const sock_fprog program{.len = filter.size(), .filter = filter.data()};
  // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): prctl's own signature
  return prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 &&
         prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0;
  // NOLINTEND(cppcoreguidelines-pro-type-vararg)
}

constexpr int kPlayed = 0;
constexpr int kNotPlayed = 1;
constexpr int kNoFilter = 2;

// In a child process: the script under the filter. _exit() makes no other system call.
[[noreturn]] void play_without_system_calls(const std::string& name) {
  Playback run(name);
  if (!forbid_system_calls()) _exit(kNoFilter);
  _exit(run.play() ? kPlayed : kNotPlayed);
}

TEST(HotPathDeathTest, MakesNoSystemCall) {
  for (const auto& name : scripts()) {
    EXPECT_EXIT(play_without_system_calls(name), testing::ExitedWithCode(kPlayed), "") << name;
  }
}

TEST(HotPathChecksDeathTest, ASystemCallKills) {
  EXPECT_EXIT(
      {
        if (!forbid_system_calls()) _exit(kNoFilter);
        getppid();
        _exit(kPlayed);
      },
      testing::KilledBySignal(SIGSYS),  // NOLINT(misc-include-cleaner): <csignal> has it
      "");
}

// -------------------------------------------------------------- page faults

struct Usage {
  int64_t faults;
  int64_t waits;  // the thread gave the CPU up by itself
};

Usage usage() {
  // NOLINTBEGIN(misc-include-cleaner,cppcoreguidelines-pro-type-union-access): glibc declares it so
  rusage u{};
  if (getrusage(RUSAGE_THREAD, &u) != 0) throw std::runtime_error("getrusage");
  return {.faults = u.ru_minflt + u.ru_majflt, .waits = u.ru_nvcsw};
  // NOLINTEND(misc-include-cleaner,cppcoreguidelines-pro-type-union-access)
}

// The least faults and waits of a few runs, each with new parts: what the hot path causes itself
// comes back every time, what the kernel does to the process at some moment does not. The first run
// is left out: it brings the program's own pages in.
Usage least_usage(const std::string& name) {
  Usage least{.faults = INT64_MAX, .waits = INT64_MAX};
  for (int i = 0; i < 6 && (least.faults != 0 || least.waits != 0); ++i) {
    Playback run(name);
    const Usage before = usage();
    const bool played = run.play();
    const Usage after = usage();
    if (!played) throw std::runtime_error(name + " was not played");
    if (i == 0) continue;
    least.faults = std::min(least.faults, after.faults - before.faults);
    least.waits = std::min(least.waits, after.waits - before.waits);
  }
  return least;
}

TEST(HotPath, TakesNoPageFaultAndNeverWaits) {
  for (const auto& name : scripts()) {
    const Usage least = least_usage(name);
    EXPECT_EQ(least.faults, 0) << name;
    EXPECT_EQ(least.waits, 0) << name;
  }
}

TEST(HotPathChecks, AFirstTouchAndAWaitCount) {
  const auto size = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
  void* const p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(p, MAP_FAILED);
  const Usage before = usage();
  *static_cast<volatile char*>(p) = 1;
  usleep(1000);
  const Usage after = usage();
  EXPECT_GE(after.faults - before.faults, 1);
  EXPECT_GE(after.waits - before.waits, 1);
  munmap(p, size);
}

}  // namespace
}  // namespace hft::apps

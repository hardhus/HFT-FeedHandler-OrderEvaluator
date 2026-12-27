// The hot path's rules in apps::HotThread itself (audit/25 S5): from its first turn on, through
// entries and every command, a reset's load included, the hot thread calls no allocator and makes
// no system call. The loop's own part is hot_path_test.cpp's.
#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <memory>

#include "alloc_count.hpp"
#include "hot_rig.hpp"
#include "hot_thread.hpp"
#include "no_system_calls.hpp"
#include "until.hpp"

namespace hft::apps {
namespace {

// Looks from inside the hot thread, once per turn.
class WatchedDevice : public hot::HotDevice {
 public:
  void poll_hook() override {
    if (first_) {
      first_ = false;
      if (forbid_ && !hotpath::forbid_system_calls()) _exit(kNoFilter);
      before_ = hotpath::allocator_calls();
    }
    calls_.store(hotpath::allocator_calls() - before_);
  }
  static constexpr int kNoFilter = 2;
  void forbid_system_calls() { forbid_ = true; }  // before HotThread::start()
  [[nodiscard]] uint64_t calls() const { return calls_.load(); }

 private:
  std::atomic<uint64_t> calls_{0};
  bool forbid_ = false;
  bool first_ = true;
  uint64_t before_ = 0;
};
using Rig = hot::Rig<WatchedDevice>;

// Entries and every command; false if a command failed.
bool work(Rig& rig) {
  if (!rig.hot.start()) return false;
  for (int round = 0; round < 3; ++round) {
    for (const HotCommand c :
         {HotCommand::kResume, HotCommand::kConfirmOpen, HotCommand::kStop, HotCommand::kAddBudget,
          HotCommand::kSnapshot, HotCommand::kReconcile}) {
      if (!rig.dev.write(100) || rig.ask(c).error) return false;
    }
    rig.dev.reset();
    if (!rig.hot.ask_if_reset() || rig.answer().error) return false;
  }
  rig.hot.emergency_kill();
  const uint64_t turns = rig.hot.turns();
  return rig.dev.write(100) && until([&] { return rig.hot.turns() > turns + 2; });
}

TEST(HotThreadPath, CallsNoAllocator) {
  const auto rig = std::make_unique<Rig>();
  ASSERT_TRUE(work(*rig));
  EXPECT_EQ(rig->dev.calls(), 0U);
}

// In a child process, which ends while the hot thread still runs: a thread's end is a system call.
[[noreturn]] void work_without_system_calls() {
  const auto rig = std::make_unique<Rig>();
  rig->dev.forbid_system_calls();
  _exit(work(*rig) ? 0 : 1);
}

TEST(HotThreadPathDeathTest, MakesNoSystemCall) {
  EXPECT_EXIT(work_without_system_calls(), testing::ExitedWithCode(0), "");
}

}  // namespace
}  // namespace hft::apps

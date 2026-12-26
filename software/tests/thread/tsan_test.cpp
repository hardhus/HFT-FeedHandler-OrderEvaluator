// The ThreadSanitizer build's own test (audit/25 S1): a race must stop the program. The racing
// access is a fixed-size memcpy, as in EventRing::poll(): GCC expands it inline without telling
// ThreadSanitizer, unless the build has -fno-builtin (audit/25 finding B7) and no _FORTIFY_SOURCE,
// which Ubuntu's GCC turns on by itself. In a build that gets this wrong the test fails: a clean
// run of the others would prove nothing about such copies there.
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace {

struct Shared {
  std::array<std::byte, 128> data{};
  std::atomic<bool> ready{false};
};

[[gnu::noinline]] void copy(std::byte* to, const std::byte* from) { std::memcpy(to, from, 128); }

// One thread writes and says so; the other copies after it was told. Only `order` decides whether
// that is a race, so the report does not depend on the timing.
void hand_over(std::memory_order store, std::memory_order load) {
  Shared s;
  std::array<std::byte, 128> to{};
  std::jthread writer([&] {
    s.data[5] = std::byte{1};
    s.ready.store(true, store);
  });
  while (!s.ready.load(load)) std::this_thread::yield();
  copy(to.data(), s.data.data());
  writer.join();
  std::exit(to[5] == std::byte{1} ? 0 : 1);
}

TEST(TsanDeathTest, StopsOnARaceWithAMemcpy) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(hand_over(std::memory_order_relaxed, std::memory_order_relaxed),
              testing::ExitedWithCode(66), "ThreadSanitizer: data race");
}

TEST(TsanDeathTest, AcceptsReleaseAndAcquire) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(hand_over(std::memory_order_release, std::memory_order_acquire),
              testing::ExitedWithCode(0), "");
}

}  // namespace

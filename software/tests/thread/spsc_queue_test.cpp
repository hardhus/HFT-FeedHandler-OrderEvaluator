// hft::SpscQueue between two threads (audit/25 S1): every value arrives once, in order and whole.
// The values are 64 bytes, as a log record is, and each word depends on the value's number, so a
// slot read before it was written, or written before it was read, shows as a wrong word even
// without ThreadSanitizer (the Pi 5 has none; `just cpp-tsan` runs these tests with it elsewhere).
#include "hft/spsc_queue.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stop_token>
#include <thread>

#include "until.hpp"

namespace hft {
namespace {

using Value = std::array<uint64_t, 8>;

Value value(uint64_t n) {
  Value v{};
  for (std::size_t i = 0; i < v.size(); ++i) v[i] = (n * 8) + i;
  return v;
}

constexpr uint64_t kValues = 200'000;

// The producer waits when the queue is full, so nothing is lost. The consumer takes every value
// even after a wrong one: the producer must be able to finish.
template <std::size_t kCapacity>
void pass_all() {
  const auto q = std::make_unique<SpscQueue<Value, kCapacity>>();
  std::jthread producer([&q](const std::stop_token& stop) {
    for (uint64_t n = 0; n < kValues; ++n) {
      while (!q->try_push(value(n))) {
        if (stop.stop_requested()) return;  // the consumer gave up
        std::this_thread::yield();
      }
    }
  });
  uint64_t wrong = 0;
  Value got{};
  for (uint64_t n = 0; n < kValues; ++n) {
    ASSERT_TRUE(until([&] { return q->try_pop(got); })) << "value " << n << " never came";
    if (got != value(n)) ++wrong;
  }
  producer.join();
  EXPECT_EQ(wrong, 0U);
  EXPECT_FALSE(q->try_pop(got));
}

TEST(SpscQueueThreads, OneSlot) { pass_all<1>(); }           // full and empty all the time
TEST(SpscQueueThreads, FewSlots) { pass_all<4>(); }          // passes its end often
TEST(SpscQueueThreads, ManySlots) { pass_all<1U << 12>(); }  // the two sides far apart

// The producer never waits, as the hot path: what it could not push is counted, the rest arrives
// in order, and the two add up.
TEST(SpscQueueThreads, RefusedValuesAreTheOnlyOnesMissing) {
  const auto q = std::make_unique<SpscQueue<Value, 16>>();
  std::atomic<bool> done{false};
  uint64_t refused = 0;
  std::jthread producer([&] {
    for (uint64_t n = 0; n < kValues; ++n) {
      if (!q->try_push(value(n))) ++refused;
    }
    done.store(true, std::memory_order_release);
  });
  uint64_t taken = 0;
  uint64_t wrong = 0;
  uint64_t next = 0;  // the smallest number the next value may have
  Value got{};
  for (;;) {
    const bool last = done.load(std::memory_order_acquire);  // read before the queue is found empty
    if (!q->try_pop(got)) {
      if (last) break;
      std::this_thread::yield();
      continue;
    }
    ++taken;
    const uint64_t n = got[0] / 8;
    if (n < next || got != value(n)) ++wrong;
    next = n + 1;
  }
  producer.join();
  EXPECT_EQ(wrong, 0U);
  EXPECT_EQ(taken + refused, kValues);
}

}  // namespace
}  // namespace hft

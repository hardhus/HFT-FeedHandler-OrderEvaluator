// hft::SpscQueue on one thread (audit/25 S1): the order, exactly the capacity, refusals that change
// nothing, and the slots reused at every fill level. tests/thread/ has the two threads.
#include "hft/spsc_queue.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>

namespace hft {
namespace {

TEST(SpscQueue, TakesExactlyItsCapacityInOrder) {
  SpscQueue<uint32_t, 8> q;
  for (uint32_t i = 0; i < 8; ++i) ASSERT_TRUE(q.try_push(i)) << i;
  EXPECT_FALSE(q.try_push(99));
  uint32_t got = 0;
  for (uint32_t i = 0; i < 8; ++i) {
    ASSERT_TRUE(q.try_pop(got)) << i;
    EXPECT_EQ(got, i);
  }
  got = 77;
  EXPECT_FALSE(q.try_pop(got));
  EXPECT_EQ(got, 77U);  // an empty queue leaves the value alone
}

TEST(SpscQueue, OneFreedSlotTakesOneValue) {
  SpscQueue<uint32_t, 4> q;
  for (uint32_t i = 0; i < 4; ++i) ASSERT_TRUE(q.try_push(i));
  uint32_t got = 0;
  ASSERT_TRUE(q.try_pop(got));
  EXPECT_TRUE(q.try_push(4));
  EXPECT_FALSE(q.try_push(5));
  for (uint32_t i = 1; i < 5; ++i) {
    ASSERT_TRUE(q.try_pop(got));
    EXPECT_EQ(got, i);
  }
  EXPECT_FALSE(q.try_pop(got));
}

// Every fill level at every slot: `level` values wait while the indices pass the end many times.
template <std::size_t kCapacity>
void every_level() {
  for (std::size_t level = 0; level < kCapacity; ++level) {
    SpscQueue<uint64_t, kCapacity> q;
    uint64_t in = 0;
    uint64_t out = 0;
    while (in < level) ASSERT_TRUE(q.try_push(in++));
    for (std::size_t i = 0; i < 5 * kCapacity; ++i) {
      ASSERT_TRUE(q.try_push(in++));
      uint64_t got = 0;
      ASSERT_TRUE(q.try_pop(got));
      ASSERT_EQ(got, out++) << "level " << level;
    }
  }
}

TEST(SpscQueue, KeepsTheOrderAtEveryFillLevel) {
  every_level<1>();
  every_level<2>();
  every_level<16>();
}

}  // namespace
}  // namespace hft

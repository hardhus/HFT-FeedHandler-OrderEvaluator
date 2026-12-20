// hft::apps::Exposure (audit/24 §2.5): the model's test_exposure by hand, and every change that
// cannot be right refused with nothing changed.
#include "exposure.hpp"

#include <gtest/gtest.h>

#include <cstdint>

namespace hft::apps {
namespace {

void expect_state(const Exposure& e, uint64_t held, uint64_t spent, uint64_t room) {
  EXPECT_EQ(e.held(), held);
  EXPECT_EQ(e.spent(), spent);
  EXPECT_EQ(e.room(), room);
}

TEST(Exposure, HoldThenSpendOrRelease) {
  Exposure e(100);
  EXPECT_TRUE(e.hold(60));
  EXPECT_TRUE(e.hold(40));
  expect_state(e, 100, 0, 0);
  EXPECT_TRUE(e.spend(60, 25));
  expect_state(e, 40, 25, 35);
  EXPECT_TRUE(e.release(40));
  expect_state(e, 0, 25, 75);
}

TEST(Exposure, RefusesWhatCannotBeRight) {
  Exposure e(100);
  ASSERT_TRUE(e.hold(30));
  ASSERT_TRUE(e.spend(30, 30));
  ASSERT_TRUE(e.hold(20));
  EXPECT_FALSE(e.hold(51));
  EXPECT_FALSE(e.hold(UINT64_MAX));
  EXPECT_FALSE(e.hold(0));
  EXPECT_FALSE(e.release(21));
  EXPECT_FALSE(e.spend(21, 0));
  EXPECT_FALSE(e.spend(10, 11));
  expect_state(e, 20, 30, 50);
  EXPECT_TRUE(e.hold(50));  // all of the room
  expect_state(e, 70, 30, 0);
  EXPECT_FALSE(Exposure(0).hold(1));
}

}  // namespace
}  // namespace hft::apps

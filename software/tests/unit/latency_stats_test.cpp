// bench/latency_stats.hpp (audit/25 S7): the numbers the latency program reports.
#include "latency_stats.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <numeric>
#include <random>
#include <vector>

namespace hft::bench {
namespace {

using Five = std::array<uint64_t, 5>;

TEST(LatencyStats, PercentilesAreNearestRanks) {
  std::vector<uint64_t> v(100'000);
  std::ranges::iota(v, uint64_t{1});
  std::ranges::shuffle(v, std::mt19937_64{1});  // NOLINT(bugprone-random-generator-seed)
  const Percentiles p = percentiles(v);
  EXPECT_EQ(p.at, (Five{50'000, 90'000, 99'000, 99'900, 99'990}));
  EXPECT_EQ(p.max, 100'000);
  EXPECT_EQ(p.count, 100'000);
}

TEST(LatencyStats, FewSamplesRoundUpToOne) {
  // Rank 0.5 * 3 = 1.5 is the second; the high ones are the last, never past it.
  EXPECT_EQ(percentiles({30, 10, 20}).at, (Five{20, 30, 30, 30, 30}));
  EXPECT_EQ(percentiles({7}).at, (Five{7, 7, 7, 7, 7}));
  EXPECT_EQ(percentiles({}).count, 0);
  EXPECT_EQ(percentiles({}).max, 0);
}

TEST(LatencyStats, EntriesAreDueAtTheRate) {
  const Schedule s{.rate = 3'000'000, .burst = 1};
  EXPECT_EQ(s.due(0), 0);
  EXPECT_EQ(s.due(1), 333);
  EXPECT_EQ(s.due(3), 1000);  // no rounding error adds up
  EXPECT_EQ(s.due(3'000'000'000), 1'000'000'000'000);
}

TEST(LatencyStats, ABurstIsDueAtOnce) {
  const Schedule s{.rate = 1'000'000, .burst = 64};
  EXPECT_EQ(s.due(63), 0);
  EXPECT_EQ(s.due(64), 64'000);
  EXPECT_EQ(s.due(127), 64'000);
  EXPECT_EQ(s.due(128), 128'000);
}

TEST(LatencyStats, TheBacklogCountsWhatWasDueAndNotTaken) {
  const Schedule s{.rate = 1'000'000, .burst = 1};  // one per 1000 ns
  // Each done before the next is due.
  EXPECT_EQ(max_backlog(std::array<uint64_t, 4>{500, 1500, 2500, 3500}, s), 0);
  // The second one took until 4000: entries 2, 3 and 4 were due by then.
  EXPECT_EQ(max_backlog(std::array<uint64_t, 6>{500, 4000, 4100, 4200, 4300, 5500}, s), 3);
  // Nothing is due after the last entry.
  EXPECT_EQ(max_backlog(std::array<uint64_t, 2>{500, 900'000}, s), 0);
  // A burst waits behind its first entry.
  EXPECT_EQ(max_backlog(std::array<uint64_t, 4>{100, 200, 300, 400}, {.rate = 1, .burst = 4}), 3);
}

}  // namespace
}  // namespace hft::bench

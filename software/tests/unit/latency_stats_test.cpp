// bench/latency_stats.hpp (audit/25 S7): the numbers the latency program reports.
#include "latency_stats.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <numeric>
#include <random>
#include <string>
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

TEST(LatencyStats, APauseIsALongGapBetweenTwoReads) {
  Pauses p{.threshold = 100, .last = 1000};
  for (const uint64_t t : {1100, 1201, 1202, 1500, 1600, 1750}) p.at(t);
  EXPECT_EQ(p.count, 3);  // 1100 is exactly at the threshold
  EXPECT_EQ(p.longest, 298);
}

// One entry every 1000 ns, written 100 ns after it is due, each step() 300 ns, right away.
struct Timeline {
  std::vector<uint64_t> written, done, service;
  explicit Timeline(uint64_t n) {
    for (uint64_t k = 0; k < n; ++k) {
      written.push_back((k * 1000) + 100);
      service.push_back(300);
      done.push_back((k * 1000) + 400);
    }
  }
  [[nodiscard]] std::vector<uint64_t> free() const {
    return undisturbed(written, done, service, {.rate = 1'000'000, .burst = 1}, 2000);
  }
};

TEST(LatencyStats, WithoutAPauseEveryEntryIsUndisturbed) {
  EXPECT_EQ(Timeline(5).free(), (std::vector<uint64_t>(5, 400)));
}

TEST(LatencyStats, AReadersPauseTouchesWhatPiledUpBehindIt) {
  Timeline t(7);
  // Inside the step() of entry 1, until 3700: 2 and 3 have come by then, 4 after they are done.
  t.done[1] = 3700, t.service[1] = 2600;
  t.done[2] = 3850, t.service[2] = 150;
  t.done[3] = 4000, t.service[3] = 150;
  EXPECT_EQ(t.free(), (std::vector<uint64_t>(4, 400)));
  // The same pause between two step()s: entry 1 waits in the ring.
  t.service[1] = 300;
  EXPECT_EQ(t.free(), (std::vector<uint64_t>(4, 400)));
  // Up to the threshold it is no pause: nothing is dropped.
  EXPECT_EQ(undisturbed(t.written, t.done, t.service, {.rate = 1'000'000, .burst = 1}, 2300).size(),
            7);
}

TEST(LatencyStats, AWritersPauseTouchesWhatItBringsLate) {
  Timeline t(7);
  // The writer stops until 4050 at entry 1, then writes 1 to 4 at once; the reader follows.
  for (uint64_t k = 1; k <= 4; ++k) {
    t.written[k] = 4000 + (k * 50);
    t.done[k] = 4100 + (k * 300);
  }
  // Entry 5 (written at 5100) comes when 4 (done at 5300) is not over yet; 6 finds the ring empty.
  t.done[5] = 5600;
  EXPECT_EQ(t.free(), (std::vector<uint64_t>{400, 400}));
}

TEST(LatencyStats, ABurstIsNoPauseOfTheWriter) {
  // 64 at once, 100 ns each to write: the last is 6400 ns late, and no write took long.
  std::vector<uint64_t> written;
  std::vector<uint64_t> done;
  std::vector<uint64_t> service(64, 90);
  for (uint64_t k = 1; k <= 64; ++k) {
    written.push_back(k * 100);
    done.push_back((k * 100) + 95);
  }
  EXPECT_EQ(undisturbed(written, done, service, {.rate = 1'000'000, .burst = 64}, 2000).size(), 64);
  // Nor of a slower reader: the last waits 12 us, for the others' steps only.
  for (uint64_t k = 1; k <= 64; ++k) {
    service[k - 1] = 300;
    done[k - 1] = 100 + (k * 300);
  }
  EXPECT_EQ(undisturbed(written, done, service, {.rate = 1'000'000, .burst = 64}, 2000).size(), 64);
}

TEST(LatencyStats, InterruptsOfOneCpu) {
  const std::string text =
      "           CPU0       CPU1       CPU3       \n"
      " 13:       1000       2000       3000    GICv2  26 Level     arch_timer\n"
      "105:          7          0          0 rp1_irq_chip   6 Level     eth0\n"
      "IPI0:         1          2          3       Rescheduling interrupts\n"
      "Err:          9\n";
  using All = std::vector<Interrupt>;
  EXPECT_EQ(interrupts_of(text, 3), (All{{"arch_timer", 3000}, {"Rescheduling interrupts", 3}}));
  EXPECT_EQ(interrupts_of(text, 0),
            (All{{"arch_timer", 1000}, {"eth0", 7}, {"Rescheduling interrupts", 1}}));
  EXPECT_EQ(interrupts_of(text, 2), All{});  // offline: no column
}

TEST(LatencyStats, InterruptsBetweenTwoReadings) {
  EXPECT_EQ(since({{"timer", 10}, {"same", 4}}, {{"new", 1}, {"timer", 15}, {"same", 4}}),
            (std::vector<Interrupt>{{"timer", 5}, {"new", 1}}));
}

}  // namespace
}  // namespace hft::bench

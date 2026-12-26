// The arithmetic of the latency program (latency.cpp, audit/25 S7), apart so that tests/unit checks
// it: when each entry is due, the percentiles, and how far the reader fell behind.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace hft::bench {

// Entries come in bursts of `burst` at once, `rate` a second on average. The latency counts from
// the time an entry was due, not from when it was written: a reader or a writer that stops for a
// while makes every entry due meanwhile late, and all of them count ("coordinated omission",
// audit/25 B11).
struct Schedule {
  uint64_t rate = 1;   // entries a second, 1 or more
  uint64_t burst = 1;  // 1 or more

  // Nanoseconds from the start to entry k; exact for k < 2^34.
  [[nodiscard]] uint64_t due(uint64_t k) const { return k / burst * burst * kSecond / rate; }

  static constexpr uint64_t kSecond = 1'000'000'000;
};

struct Percentiles {
  // Per 100 000: p50, p90, p99, p99.9, p99.99.
  static constexpr std::array<uint64_t, 5> kRanks{50'000, 90'000, 99'000, 99'900, 99'990};
  std::array<uint64_t, kRanks.size()> at{};
  uint64_t max = 0;
  std::size_t count = 0;
};

// Nearest rank: the smallest sample that at least that share of the samples do not exceed. Always a
// sample, never a value between two.
inline Percentiles percentiles(std::vector<uint64_t> samples) {
  Percentiles p{.at = {}, .max = 0, .count = samples.size()};
  if (samples.empty()) return p;
  std::ranges::sort(samples);
  for (std::size_t i = 0; i < p.at.size(); ++i) {
    const uint64_t rank = ((Percentiles::kRanks.at(i) * samples.size()) + 99'999) / 100'000;
    p.at.at(i) = samples[rank - 1];
  }
  p.max = samples.back();
  return p;
}

// The most entries that were due and not yet taken, over the times an entry was done: done[k] is
// entry k's, in nanoseconds from the start and in order. The entry itself is not counted.
inline uint64_t max_backlog(std::span<const uint64_t> done, const Schedule& schedule) {
  uint64_t most = 0;
  std::size_t due = 0;  // entries due by done[k]
  for (std::size_t k = 0; k < done.size(); ++k) {
    while (due < done.size() && schedule.due(due) <= done[k]) ++due;
    if (due > k + 1) most = std::max<uint64_t>(most, due - k - 1);
  }
  return most;
}

}  // namespace hft::bench

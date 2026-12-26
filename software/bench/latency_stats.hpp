// The arithmetic of the latency program (latency.cpp, audit/25 S7), apart so that tests/unit checks
// it: when each entry is due, the percentiles, and how far the reader fell behind.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <sstream>
#include <string>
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

// The times a thread that reads the clock all the time did not get to: two reads more than
// `threshold` ns apart.
struct Pauses {
  uint64_t threshold = 0;
  uint64_t count = 0;
  uint64_t longest = 0;
  uint64_t last = 0;  // the clock at the last read; set it before the first

  void at(uint64_t t) {
    const uint64_t gap = t - last;
    last = t;
    if (gap <= threshold) return;
    ++count;
    longest = std::max(longest, gap);
  }
};

// The latencies of the entries that no pause over `pause` ns touched, neither the writer's nor the
// reader's: what is left is this code's own. An entry is touched if a side stopped at it, or if it
// came while that side was still working off what had piled up. All times from the start:
// written[k] is when entry k was in the ring, done[k] when its step() was over, service[k] how long
// that step() took.
inline std::vector<uint64_t> undisturbed(std::span<const uint64_t> written,
                                         std::span<const uint64_t> done,
                                         std::span<const uint64_t> service,
                                         const Schedule& schedule, uint64_t pause) {
  std::vector<uint64_t> latencies;
  latencies.reserve(done.size());
  const auto over = [pause](uint64_t from, uint64_t to) { return to > from && to - from > pause; };
  bool writer_behind = false;
  bool reader_behind = false;
  uint64_t last_written = 0;
  uint64_t last_done = 0;
  for (std::size_t k = 0; k < done.size(); ++k) {
    const uint64_t due = schedule.due(k);
    if (last_written <= due) writer_behind = false;
    if (over(std::max(due, last_written), written[k])) writer_behind = true;
    if (last_done <= written[k]) reader_behind = false;  // the ring was empty
    if (service[k] > pause || over(std::max(written[k], last_done), done[k] - service[k])) {
      reader_behind = true;
    }
    // What a late writer brings at once piles up in front of the reader.
    if (writer_behind) reader_behind = true;
    if (!reader_behind) latencies.push_back(done[k] - due);
    last_written = written[k];
    last_done = done[k];
  }
  return latencies;
}

struct Interrupt {
  std::string name;
  uint64_t count = 0;
  bool operator==(const Interrupt&) const = default;
};

// One CPU's column of /proc/interrupts, the rows that are not 0: a device's by its last word, the
// others (the timer on x86, the calls between CPUs) by their text.
inline std::vector<Interrupt> interrupts_of(const std::string& proc_interrupts, unsigned cpu) {
  std::vector<Interrupt> found;
  std::istringstream lines(proc_interrupts);
  std::string line;
  std::string word;
  std::getline(lines, line);
  std::size_t columns = 0;
  std::size_t column = 0;  // from 1; 0: no such CPU
  for (std::istringstream header(line); header >> word;) {
    ++columns;
    if (word == "CPU" + std::to_string(cpu)) column = columns;
  }
  if (column == 0) return found;
  while (std::getline(lines, line)) {
    std::istringstream row(line);
    std::string key;
    row >> key;
    uint64_t count = 0;
    std::size_t i = 0;
    for (uint64_t v = 0; i < columns && row >> v; ++i) {
      if (i + 1 == column) count = v;
    }
    if (i < columns || count == 0) continue;  // a row for all CPUs together (ERR)
    std::string all;
    while (row >> word) all += (all.empty() ? "" : " ") + word;
    const bool device = key.find_first_not_of("0123456789:") == std::string::npos;
    found.push_back({.name = device ? word : all, .count = count});
  }
  return found;
}

// What came between two readings, the most first.
inline std::vector<Interrupt> since(const std::vector<Interrupt>& before,
                                    std::vector<Interrupt> after) {
  for (const Interrupt& b : before) {
    const auto it = std::ranges::find(after, b.name, &Interrupt::name);
    if (it != after.end()) it->count -= std::min(it->count, b.count);
  }
  std::erase_if(after, [](const Interrupt& i) { return i.count == 0; });
  std::ranges::sort(after, std::ranges::greater{}, &Interrupt::count);
  return after;
}

}  // namespace hft::bench

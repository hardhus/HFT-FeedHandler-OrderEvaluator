// What the robustness tests share (audit/26 S4): the random numbers, the runs and the entries.
//
// A test is a number of runs, each from its own seed: HFT_FUZZ_SEED (1 if not set), the next one,
// and so on, as many as the test asks for. A failure names its seed. From the environment:
// HFT_FUZZ_RUNS gives another number of runs, HFT_FUZZ_SECONDS runs until that time is over.
#pragma once

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include "gen/event_desc.h"
#include "hft/event_ring.hpp"

namespace hft::fuzz {

class Rng {
 public:
  explicit Rng(uint64_t seed) : bits_(seed) {}

  uint64_t bits() { return bits_(); }
  uint64_t below(uint64_t n) { return bits_() % n; }
  bool one_in(uint64_t n) { return below(n) == 0; }
  template <class T>
  T pick(std::initializer_list<T> from) {
    return *std::next(from.begin(), static_cast<std::ptrdiff_t>(below(from.size())));
  }
  uint8_t pick(std::string_view from) { return static_cast<uint8_t>(from.at(below(from.size()))); }
  uint8_t byte() { return static_cast<uint8_t>(bits_()); }

 private:
  std::mt19937_64 bits_;
};

using Bytes = std::array<std::byte, desc::kEntryBytes>;

template <RingEntryType T>
Entry entry(const T& fields) {
  return Entry::from_bytes(std::bit_cast<Bytes>(fields));
}

inline Entry noise(Rng& r) {
  Bytes b{};
  for (std::byte& x : b) x = std::byte{r.byte()};
  return Entry::from_bytes(b);
}

inline std::optional<uint64_t> setting(const char* name) {
  const char* const text = std::getenv(name);  // NOLINT(concurrency-mt-unsafe): one thread
  if (text == nullptr || *text == '\0') return std::nullopt;
  const std::string_view digits(text);
  uint64_t value = 0;
  const auto [end, error] = std::from_chars(text, std::to_address(digits.end()), value);
  if (error != std::errc{} || end != std::to_address(digits.end())) {
    throw std::invalid_argument(std::format("{}={}: not a number", name, text));
  }
  return value;
}

// one(rng) for each run, until one of them fails.
template <class F>
void runs(uint64_t count, F one) {
  using Clock = std::chrono::steady_clock;
  const uint64_t first = setting("HFT_FUZZ_SEED").value_or(1);
  const auto seconds = setting("HFT_FUZZ_SECONDS");
  const auto end = Clock::now() + std::chrono::seconds(seconds.value_or(0));
  const uint64_t n = setting("HFT_FUZZ_RUNS").value_or(count);
  uint64_t done = 0;
  while (seconds ? Clock::now() < end : done < n) {
    const uint64_t seed = first + done;
    SCOPED_TRACE(std::format("this run alone: HFT_FUZZ_SEED={} HFT_FUZZ_RUNS=1", seed));
    Rng rng(seed);
    one(rng);
    if (testing::Test::HasFailure()) return;
    ++done;
  }
  testing::Test::RecordProperty("runs", std::to_string(done));
}

// The counts a test must reach hold for its own runs, not for one seed or a short time.
inline bool own_runs() {
  return !setting("HFT_FUZZ_SEED") && !setting("HFT_FUZZ_RUNS") && !setting("HFT_FUZZ_SECONDS");
}

}  // namespace hft::fuzz

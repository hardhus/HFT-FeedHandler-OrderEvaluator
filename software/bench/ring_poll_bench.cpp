// hft::EventRing::poll() (audit/21 S5, decision 7): the consumer's cost per entry, without a
// producer. Every entry is written once before the loop; restart() at the end of each pass reads
// the same entries again (the first pass's phase), so nothing is rewritten in the timed loop. The
// memory is warm: on a board the core's writes come over PCIe and the first read of an entry can
// miss the cache, so these numbers are the consumer's floor. The ring sizes show where the ring
// leaves the caches. `just bench` runs them; the numbers are not a gate (audit/17 section 5).
#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <span>
#include <utility>

#include "gen/event_desc.h"
#include "hft/device.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/ring_region.hpp"

namespace {

// The ring in a RingRegion (4 KiB aligned, as on a board); CSR writes only counted. No GoogleMock:
// the numbers are the library's, not the mock's. poll() reaches it through a Device* from
// another translation unit, so the CONS_IDX write stays a virtual call, as in the application.
class BenchDevice final : public hft::Device {
 public:
  explicit BenchDevice(hft::RingRegion region) : region_(std::move(region)) {}
  void csr_write32(uint32_t /*addr*/, uint32_t /*value*/) override { ++writes_; }
  uint32_t csr_read32(uint32_t /*addr*/) override { return 0; }
  std::span<std::byte> event_ring_memory() override { return region_.bytes(); }
  [[nodiscard]] uint64_t ring_iova() const override { return 0; }
  [[nodiscard]] uint64_t writes() const { return writes_; }

 private:
  hft::RingRegion region_;
  uint64_t writes_ = 0;
};

// Every slot holds the first pass's entry: entry k = slot k, ring_idx k, both ctrl bytes
// version | phase 1.
void write_first_pass(std::span<std::byte> memory, unsigned log2) {
  const uint64_t n = uint64_t{1} << log2;
  for (uint64_t k = 0; k < n; ++k) {
    hft::desc::EosEntry e{};
    e.seq = k;
    e.ring_idx = static_cast<uint32_t>(k);
    e.kind = static_cast<uint8_t>(hft::desc::Kind::EOS);
    e.ctrl0 = e.ctrl1 = hft::desc::kVersion | hft::desc::kCtrlPhase;
    const auto bytes = std::bit_cast<std::array<std::byte, hft::desc::kEntryBytes>>(e);
    std::ranges::copy(bytes, memory.subspan(k * hft::desc::kEntryBytes).begin());
  }
}

// One poll() that takes a ready entry: the two acquire loads, the 128-byte copy, the checks, the
// counts and, every update_every entries, the CONS_IDX write. Arguments: log2 of the ring size,
// update_every (0: N/4, the default; 1: a CONS_IDX write for every entry).
void BM_PollReady(benchmark::State& state) {
  const auto log2 = static_cast<unsigned>(state.range(0));
  auto region = hft::RingRegion::create(log2);
  if (!region) {
    state.SkipWithError(hft::to_string(region.error()));
    return;
  }
  write_first_pass(region->bytes(), log2);
  BenchDevice dev(std::move(*region));
  auto ring = hft::EventRing::create(
      dev, log2, {.update_every = static_cast<uint32_t>(state.range(1)), .start = 0});
  if (!ring) {
    state.SkipWithError(hft::to_string(ring.error()));
    return;
  }
  const uint64_t n = uint64_t{1} << log2;
  hft::Entry e;
  for (const auto _ : state) {
    const hft::Result<bool> r = ring->poll(e);
    if (!r || !*r) {
      state.SkipWithError("poll() did not take a ready entry");
      break;
    }
    benchmark::DoNotOptimize(e);
    if (ring->index() == n) ring->restart();
  }
  state.SetItemsProcessed(state.iterations());
  state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(hft::desc::kEntryBytes));
  state.counters["cons_idx_writes"] =
      benchmark::Counter(static_cast<double>(dev.writes()), benchmark::Counter::kAvgIterations);
}

// One poll() at a slot the core has not written: the busy-poll loop's idle step (two acquire
// loads, no copy, no write).
void BM_PollEmpty(benchmark::State& state) {
  const auto log2 = static_cast<unsigned>(state.range(0));
  auto region = hft::RingRegion::create(log2);
  if (!region) {
    state.SkipWithError(hft::to_string(region.error()));
    return;
  }
  BenchDevice dev(std::move(*region));
  auto ring = hft::EventRing::create(dev, log2);
  if (!ring) {
    state.SkipWithError(hft::to_string(ring.error()));
    return;
  }
  hft::Entry e;
  for (const auto _ : state) {
    hft::Result<bool> r = ring->poll(e);
    if (!r || *r) {
      state.SkipWithError("poll() took an entry from a zeroed ring");
      break;
    }
    benchmark::DoNotOptimize(r);
  }
}

}  // namespace

// The benchmarks are registered here, not by BENCHMARK() at static initialization, where an
// exception (an allocation) could not be caught. main's signature is fixed: argv cannot be
// declared const.
int main(int argc, char** argv) {  // NOLINT(misc-const-correctness)
  try {
    benchmark::RegisterBenchmark("BM_PollReady", BM_PollReady)
        ->ArgsProduct({{6, 12, 16}, {0, 1}})
        ->ArgNames({"log2", "update_every"});
    benchmark::RegisterBenchmark("BM_PollEmpty", BM_PollEmpty)->Arg(12)->ArgName("log2");
    benchmark::Initialize(&argc, argv);
    if (benchmark::ReportUnrecognizedArguments(argc, argv)) return 1;
    benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();
    return 0;
  } catch (const std::exception& e) {
    std::fputs("hft_bench: ", stderr);
    std::fputs(e.what(), stderr);
    std::fputs("\n", stderr);
  } catch (...) {
    std::fputs("hft_bench: unknown exception\n", stderr);
  }
  return 1;
}

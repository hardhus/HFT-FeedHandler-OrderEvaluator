// hft_bench's main (`just bench`).
#include <benchmark/benchmark.h>

#include <cstdio>
#include <exception>

#include "benchmarks.hpp"

// The benchmarks are registered here, not by BENCHMARK() at static initialization, where an
// exception (an allocation) could not be caught. main's signature is fixed: argv cannot be
// declared const.
int main(int argc, char** argv) {  // NOLINT(misc-const-correctness)
  try {
    hft::bench::register_ring_poll();
    hft::bench::register_order_gateway();
    hft::bench::register_book();
    hft::bench::register_loop();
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

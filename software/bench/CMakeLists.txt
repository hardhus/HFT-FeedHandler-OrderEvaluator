# Benchmarks (Google Benchmark, audit/21 S5; the order gateway audit/22 S8; the book audit/23 S8; the
# strategies' loop audit/24 S9). Every build compiles them, so they do not rot; only `just bench` runs them (Release,
# its own build directory; decisions 7 and 15). Not a ctest: the numbers are not a gate (audit/17 section 5).
add_executable(hft_bench main.cpp ring_poll_bench.cpp order_gateway_bench.cpp book_bench.cpp loop_bench.cpp
  bench_device.hpp benchmarks.hpp book_stream.hpp loop_fixture.hpp)
target_link_libraries(hft_bench PRIVATE hft hft_apps benchmark::benchmark)
target_compile_options(hft_bench PRIVATE ${HFT_WARNINGS})

# The latency program (audit/25 S7; `just cpp-latency`). Its numbers are no gate either, but its own checks are: a
# short run is a ctest. It cannot find the ring full on a slow machine: CONS_IDX is at 16 384 or more after the warm-up,
# so 56 320 measured entries fit without the reader taking any.
add_executable(hft_latency latency.cpp book_stream.hpp latency_device.hpp latency_stats.hpp loop_fixture.hpp)
target_link_libraries(hft_latency PRIVATE hft hft_apps)
target_compile_options(hft_latency PRIVATE ${HFT_WARNINGS})
add_test(NAME bench.latency COMMAND hft_latency --entries 50000 --platform-ms 10)
# GitHub's arm64 runners take 512 to 538 s for it with the sanitizers (x64 7 s, the Pi 5's whole run 101 s): a limit of
# its own there, which ctest takes before --timeout. Every other build keeps CTEST_LIMIT (justfile).
if(HFT_SANITIZE)
  set_tests_properties(bench.latency PROPERTIES TIMEOUT 1800)
endif()

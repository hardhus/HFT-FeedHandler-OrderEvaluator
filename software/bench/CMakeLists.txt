# Benchmarks (Google Benchmark, audit/21 S5; the order gateway audit/22 S8; the book audit/23 S8; the
# strategies' loop audit/24 S9). Every build compiles them, so they do not rot; only `just bench` runs them (Release,
# its own build directory; decisions 7 and 15). Not a ctest: the numbers are not a gate (audit/17 section 5).
add_executable(hft_bench main.cpp ring_poll_bench.cpp order_gateway_bench.cpp book_bench.cpp loop_bench.cpp
  bench_device.hpp benchmarks.hpp book_stream.hpp)
target_link_libraries(hft_bench PRIVATE hft hft_apps benchmark::benchmark)
target_compile_options(hft_bench PRIVATE ${HFT_WARNINGS})

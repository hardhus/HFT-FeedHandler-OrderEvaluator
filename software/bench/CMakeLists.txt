# Benchmarks (Google Benchmark, audit/21 S5). Every build compiles them, so they do not rot; only `just bench` runs
# them (Release, its own build directory; decisions 7 and 15). Not a ctest: the numbers are not a gate (audit/17
# section 5).
add_executable(hft_bench ring_poll_bench.cpp)
target_link_libraries(hft_bench PRIVATE hft benchmark::benchmark)
target_compile_options(hft_bench PRIVATE ${HFT_WARNINGS})

# The co-simulation smoke test (audit/15 §2.7 P11): the vectors firmware/tb/common/cosim_vectors.py writes, run
# through SimDevice with two seeds.
set(HFT_VECTORS "${CMAKE_BINARY_DIR}/../smoke.vec" CACHE FILEPATH "co-simulation vector file")

add_executable(hft_smoke smoke_test.cpp)
target_link_libraries(hft_smoke PRIVATE hft hft_apps hft_sim hft_vectors)
target_compile_options(hft_smoke PRIVATE ${HFT_WARNINGS})

add_test(NAME cosim_smoke COMMAND hft_smoke ${HFT_VECTORS})
add_test(NAME cosim_smoke_seed2 COMMAND hft_smoke ${HFT_VECTORS} 2)

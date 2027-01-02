# The co-simulation test (audit/15 §2.7 P11; audit/26 S5): the two scenarios firmware/tb/common/cosim_vectors.py
# writes, each run through SimDevice with two seeds.
set(HFT_VECTORS "${CMAKE_BINARY_DIR}/.." CACHE PATH "the co-simulation vector files")

add_executable(hft_smoke smoke_test.cpp)
target_link_libraries(hft_smoke PRIVATE hft hft_apps hft_sim hft_vectors)
target_compile_options(hft_smoke PRIVATE ${HFT_WARNINGS})

foreach(scenario smoke lost)
  add_test(NAME cosim_${scenario} COMMAND hft_smoke ${HFT_VECTORS}/${scenario}.vec)
  add_test(NAME cosim_${scenario}_seed2 COMMAND hft_smoke ${HFT_VECTORS}/${scenario}.vec 2)
endforeach()

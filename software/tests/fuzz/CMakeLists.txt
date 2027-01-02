# Robustness tests (audit/26 S4): random input, also what the core cannot write. A fixed number of runs from fixed
# seeds in ctest; `just cpp-fuzz` plays the same program for a while from new ones.
include(GoogleTest)

add_executable(hft_fuzz_tests parts_fuzz_test.cpp orders_fuzz_test.cpp fuzz.hpp)
target_link_libraries(hft_fuzz_tests PRIVATE hft hft_apps GTest::gtest_main)
target_compile_options(hft_fuzz_tests PRIVATE ${HFT_WARNINGS})
gtest_discover_tests(hft_fuzz_tests DISCOVERY_MODE PRE_TEST)

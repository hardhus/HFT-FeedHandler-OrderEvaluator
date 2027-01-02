# Unit tests: GoogleTest, no simulator (audit/17 section 5, level 1).
include(GoogleTest)

add_executable(hft_unit_tests vectors_test.cpp replay_device_test.cpp csr_test.cpp config_test.cpp
                              book_test.cpp driver_test.cpp error_test.cpp event_ring_test.cpp itch_test.cpp order_gateway_test.cpp
                              order_table_test.cpp pages_test.cpp ring_region_test.cpp exposure_test.cpp imbalance_test.cpp
                              latency_stats_test.cpp log_record_test.cpp loop_test.cpp spsc_queue_test.cpp threshold_taker_test.cpp trading_state_test.cpp)
target_link_libraries(hft_unit_tests PRIVATE hft hft_apps hft_mock hft_vectors hft_replay GTest::gtest_main)
# The latency program's arithmetic (bench/latency_stats.hpp).
target_include_directories(hft_unit_tests PRIVATE "${PROJECT_SOURCE_DIR}/bench")
target_compile_options(hft_unit_tests PRIVATE ${HFT_WARNINGS})
# Written by firmware/tb/common/cfg_vectors.py (selftest test_cfg_vectors.py keeps it current).
target_compile_definitions(hft_unit_tests PRIVATE HFT_CFG_SAMPLE="${CMAKE_CURRENT_SOURCE_DIR}/cfg_sample.vec")
# Written by firmware/tb/common/itch_vectors.py (selftest test_itch_vectors.py keeps it current).
target_compile_definitions(hft_unit_tests PRIVATE HFT_ITCH_SAMPLE="${CMAKE_CURRENT_SOURCE_DIR}/itch_sample.vec")
# Written by firmware/tb/common/state_vectors.py (selftest test_state_vectors.py keeps it current).
target_compile_definitions(hft_unit_tests PRIVATE HFT_STATE_SAMPLE="${CMAKE_CURRENT_SOURCE_DIR}/state_sample.vec")
# Written by firmware/tb/common/taker_vectors.py (selftest test_taker_vectors.py keeps it current).
target_compile_definitions(hft_unit_tests PRIVATE HFT_TAKER_SAMPLE="${CMAKE_CURRENT_SOURCE_DIR}/taker_sample.vec")
# Written by firmware/tb/common/imbalance_vectors.py (selftest test_imbalance_vectors.py keeps it current).
target_compile_definitions(hft_unit_tests PRIVATE
                           HFT_IMBALANCE_SAMPLE="${CMAKE_CURRENT_SOURCE_DIR}/imbalance_sample.vec")
# One ctest entry per test, found when ctest runs (not at build time).
gtest_discover_tests(hft_unit_tests DISCOVERY_MODE PRE_TEST)

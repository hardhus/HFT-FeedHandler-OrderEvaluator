# The hot path's rules on the loop's replay scripts (audit/25 S3). Its own program: alloc_count.cpp replaces malloc.
include(GoogleTest)

add_executable(hft_hotpath_tests hot_path_test.cpp hot_thread_path_test.cpp alloc_count.cpp alloc_count.hpp no_system_calls.hpp)
target_include_directories(hft_hotpath_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/replay ${PROJECT_SOURCE_DIR}/tests/thread)
target_link_libraries(hft_hotpath_tests PRIVATE hft hft_apps hft_replay hft_vectors GTest::gtest_main)
target_compile_definitions(hft_hotpath_tests PRIVATE HFT_LOOP_VECTORS="${HFT_LOOP_VECTORS}")
target_compile_options(hft_hotpath_tests PRIVATE ${HFT_WARNINGS})
gtest_discover_tests(hft_hotpath_tests DISCOVERY_MODE PRE_TEST)

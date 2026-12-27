# Tests with two or more threads (audit/25 S1). `just cpp`, `cpp-san` and `cosim` run them as they are (on the Pi 5 on
# arm64's weaker memory order); `just cpp-tsan` runs them with ThreadSanitizer, and only then tsan_test.cpp, where a
# race must stop the program (always built, so lint checks it).
include(GoogleTest)

add_executable(hft_thread_tests emergency_kill_test.cpp event_ring_test.cpp hot_rig.hpp hot_thread_test.cpp log_writer_test.cpp spsc_queue_test.cpp until.hpp)
target_link_libraries(hft_thread_tests PRIVATE hft hft_apps GTest::gtest_main)
target_compile_options(hft_thread_tests PRIVATE ${HFT_WARNINGS})
gtest_discover_tests(hft_thread_tests DISCOVERY_MODE PRE_TEST)

add_executable(hft_tsan_tests tsan_test.cpp)
target_link_libraries(hft_tsan_tests PRIVATE GTest::gtest_main)
target_compile_options(hft_tsan_tests PRIVATE ${HFT_WARNINGS})
if(HFT_TSAN)
  gtest_discover_tests(hft_tsan_tests DISCOVERY_MODE PRE_TEST)
endif()

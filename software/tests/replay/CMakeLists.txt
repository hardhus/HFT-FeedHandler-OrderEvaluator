# Replay tests (audit/17 section 5, level 2): scenarios firmware/tb/common/replay_vectors.py and driver_vectors.py
# write, played by ReplayDevice, no simulator. A missing vector file fails the test (it is not skipped).
include(GoogleTest)

set(HFT_REPLAY_VECTORS "${CMAKE_BINARY_DIR}/../replay.vec" CACHE FILEPATH "ReplayDevice vector file")
set(HFT_DRIVER_VECTORS "${CMAKE_BINARY_DIR}/../driver" CACHE PATH "the driver's ReplayDevice scripts")

add_executable(hft_replay_tests replay_vectors_test.cpp driver_replay_test.cpp)
target_link_libraries(hft_replay_tests PRIVATE hft hft_replay hft_vectors GTest::gtest_main)
target_compile_definitions(hft_replay_tests PRIVATE HFT_REPLAY_VECTORS="${HFT_REPLAY_VECTORS}"
                                                    HFT_DRIVER_VECTORS="${HFT_DRIVER_VECTORS}")
target_compile_options(hft_replay_tests PRIVATE ${HFT_WARNINGS})
gtest_discover_tests(hft_replay_tests DISCOVERY_MODE PRE_TEST)

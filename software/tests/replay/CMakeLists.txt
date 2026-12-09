# Replay tests (audit/17 section 5, level 2): scenarios firmware/tb/common/replay_vectors.py writes, played by
# ReplayDevice, no simulator. A missing vector file fails the test (it is not skipped).
include(GoogleTest)

set(HFT_REPLAY_VECTORS "${CMAKE_BINARY_DIR}/../replay.vec" CACHE FILEPATH "ReplayDevice vector file")

add_executable(hft_replay_tests replay_vectors_test.cpp)
target_link_libraries(hft_replay_tests PRIVATE hft_replay GTest::gtest_main)
target_compile_definitions(hft_replay_tests PRIVATE HFT_REPLAY_VECTORS="${HFT_REPLAY_VECTORS}")
target_compile_options(hft_replay_tests PRIVATE ${HFT_WARNINGS})
gtest_discover_tests(hft_replay_tests DISCOVERY_MODE PRE_TEST)

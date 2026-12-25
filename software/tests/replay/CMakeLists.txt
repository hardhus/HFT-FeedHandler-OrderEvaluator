# Replay tests (audit/17 section 5, level 2): scenarios firmware/tb/common/replay_vectors.py, driver_vectors.py,
# ring_vectors.py, order_vectors.py, book_vectors.py and loop_vectors.py write, played by ReplayDevice, no
# simulator. A missing vector file fails the test (it is not skipped).
include(GoogleTest)

set(HFT_REPLAY_VECTORS "${CMAKE_BINARY_DIR}/../replay.vec" CACHE FILEPATH "ReplayDevice vector file")
set(HFT_DRIVER_VECTORS "${CMAKE_BINARY_DIR}/../driver" CACHE PATH "the driver's ReplayDevice scripts")
set(HFT_RING_VECTORS "${CMAKE_BINARY_DIR}/../ring.vec" CACHE FILEPATH "the event ring consumer's ReplayDevice script")
set(HFT_ORDER_VECTORS "${CMAKE_BINARY_DIR}/../order.vec" CACHE FILEPATH "the order gateway's ReplayDevice script")
set(HFT_BOOK_VECTORS "${CMAKE_BINARY_DIR}/../book.vec" CACHE FILEPATH "the order book's ReplayDevice script")
set(HFT_LOOP_VECTORS "${CMAKE_BINARY_DIR}/../loop" CACHE PATH "the strategies' loop's ReplayDevice scripts")

add_executable(hft_replay_tests replay_vectors_test.cpp driver_replay_test.cpp event_ring_replay_test.cpp
                                 order_replay_test.cpp book_replay_test.cpp loop_replay_test.cpp loop_host.hpp)
target_link_libraries(hft_replay_tests PRIVATE hft hft_apps hft_replay hft_vectors GTest::gtest_main)
target_compile_definitions(hft_replay_tests PRIVATE HFT_REPLAY_VECTORS="${HFT_REPLAY_VECTORS}"
                                                    HFT_DRIVER_VECTORS="${HFT_DRIVER_VECTORS}"
                                                    HFT_RING_VECTORS="${HFT_RING_VECTORS}"
                                                    HFT_ORDER_VECTORS="${HFT_ORDER_VECTORS}"
                                                    HFT_BOOK_VECTORS="${HFT_BOOK_VECTORS}"
                                                    HFT_LOOP_VECTORS="${HFT_LOOP_VECTORS}")
target_compile_options(hft_replay_tests PRIVATE ${HFT_WARNINGS})
gtest_discover_tests(hft_replay_tests DISCOVERY_MODE PRE_TEST)

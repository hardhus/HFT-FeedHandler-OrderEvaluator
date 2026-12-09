# ReplayDevice (audit/19 S4): the scenario reader and the device that plays it, no simulator.
add_library(hft_replay STATIC replay_script.cpp replay_script.hpp replay_device.cpp replay_device.hpp)
target_include_directories(hft_replay PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(hft_replay PUBLIC hft_headers hft_vectors)
target_compile_options(hft_replay PRIVATE ${HFT_WARNINGS})

# MockDevice (audit/20): hft::Device as a GoogleMock mock; header only.
add_library(hft_mock INTERFACE)
target_include_directories(hft_mock INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(hft_mock INTERFACE hft_headers GTest::gmock)
target_sources(hft_mock INTERFACE mock_device.hpp)

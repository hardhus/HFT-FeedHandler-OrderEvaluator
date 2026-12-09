# The shared vector file reader of the test devices (audit/19 S3, B4).
add_library(hft_vectors STATIC vectors.cpp vectors.hpp)
target_include_directories(hft_vectors PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(hft_vectors PRIVATE ${HFT_WARNINGS})

# The shared vector file reader of the test devices (audit/19 S3, B4) and its `cfg` reader (audit/20 S3).
add_library(hft_vectors STATIC vectors.cpp vectors.hpp config_reader.cpp config_reader.hpp)
target_include_directories(hft_vectors PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(hft_vectors PUBLIC hft_headers)
target_compile_options(hft_vectors PRIVATE ${HFT_WARNINGS})

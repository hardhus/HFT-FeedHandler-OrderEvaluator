# The shared vector file reader of the test devices (audit/19 S3, B4), its `cfg` reader (audit/20 S3) and the order
# gateway's lines (audit/22 S7) the order book's (audit/23 S5-S7) and the strategies' (audit/24 S6, S7), both header-only.
add_library(hft_vectors STATIC vectors.cpp vectors.hpp config_reader.cpp config_reader.hpp order_lines.cpp
  order_lines.hpp book_lines.hpp loop_lines.hpp)
target_include_directories(hft_vectors PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(hft_vectors PUBLIC hft_headers)
target_compile_options(hft_vectors PRIVATE ${HFT_WARNINGS})

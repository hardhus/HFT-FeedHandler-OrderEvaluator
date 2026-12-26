# libhft (audit/17 section 2, audit/20): the host library. Its interfaces are in include/hft/; errors return as
# hft::Error, never as exceptions (audit/17 section 4).
add_library(hft STATIC book.cpp config.cpp csr.cpp driver.cpp error.cpp event_ring.cpp order_gateway.cpp order_table.cpp
            pages.cpp ring_region.cpp)
target_link_libraries(hft PUBLIC hft_headers)
target_compile_options(hft PRIVATE ${HFT_WARNINGS})

# The rule is checked by the compiler, but not by building the library with -fno-exceptions: the test devices throw
# on a mismatch, through the library's frames, and a frame built without exceptions has no cleanups (its locals'
# destructors would not run). The library is built normally (GCC's table-based unwinding costs nothing until a
# throw), and each of its sources is compiled once more with -fno-exceptions here, so a throw, try or catch in it
# fails this test.
get_target_property(hft_sources hft SOURCES)
foreach(src IN LISTS hft_sources)
  add_test(NAME "lib.no_exceptions.${src}"
           COMMAND "${CMAKE_CXX_COMPILER}" -std=c++23 -fno-exceptions -fsyntax-only ${HFT_WARNINGS}
                   "-I${PROJECT_SOURCE_DIR}/include" "${src}"
           WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
endforeach()

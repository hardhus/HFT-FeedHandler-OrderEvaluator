# C++ host side (audit/17 §2, audit/19 S1). One project; each directory lists its own sources:
#   include/          published interfaces (hft/) and generated headers (gen/), as the hft_headers target
#   lib/              libhft (target hft): the host library, no exceptions (audit/20)
#   apps/             the strategies and their parts (target hft_apps), by libhft's rules (audit/24)
#   devices/mock/     MockDevice: hft::Device as a GoogleMock mock, for the library's tests
#   devices/vectors/  the vector file reader the test devices share
#   devices/replay/   ReplayDevice: a scenario from the Python models played into the ring, no simulator
#   devices/sim/      SimDevice: HFT_Core under Verilator (HFT_COSIM only)
#   tests/unit/       unit tests (GoogleTest)
#   tests/replay/     tests on scenarios from firmware/tb/common/replay_vectors.py (ReplayDevice)
#   tests/real/       hft_book_real: the book on real Nasdaq data (`just itch-real` runs it; not a ctest)
#   tests/features/   include/hft/features.hpp stops the build for each missing feature
#   tests/san/        the sanitizer build stops each kind of bug (HFT_SANITIZE only as a test)
#   tests/hotpath/    the loop's hot path allocates nothing, makes no system call, takes no page fault (no sanitizer)
#   tests/thread/     tests with several threads, and that ThreadSanitizer stops a race (HFT_TSAN only as a test)
#   tests/cosim/      the co-simulation smoke test (HFT_COSIM only)
#   bench/            benchmarks (Google Benchmark)
# `just cpp` builds and runs the unit, replay and features tests, `just cpp-san` the same with HFT_SANITIZE=ON (and
# tests/san), `just cosim` adds HFT_COSIM=ON, `just cpp-tsan` builds and runs tests/thread with HFT_TSAN=ON; each generates its vectors first. Each of them builds the benchmarks
# without running them; `just bench` builds them in Release and runs them.
cmake_minimum_required(VERSION 3.20)
project(hft_software LANGUAGES CXX)

# C++23 with GCC 14 or newer (audit/17 K5, K6); include/hft/features.hpp checks every feature the code uses.
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(HFT_COSIM "Build the Verilator co-simulation (SimDevice and its smoke test)" OFF)
option(HFT_SANITIZE "Build everything with ASan, UBSan and libstdc++'s assertions (just cpp-san)" OFF)
option(HFT_TSAN "Build everything with ThreadSanitizer (just cpp-tsan)" OFF)
option(HFT_COVERAGE "Count the lines, branches and conditions the tests reach, with gcov (just cpp-coverage)" OFF)
if(HFT_SANITIZE AND HFT_TSAN)
  message(FATAL_ERROR "HFT_SANITIZE and HFT_TSAN cannot be combined: one program takes ASan or TSan")
endif()

# The ThreadSanitizer build (audit/25 S1): every target, GoogleTest included. -fno-builtin: GCC expands a memcpy of a
# fixed size inline and ThreadSanitizer does not see that access; as a call it does (tests/thread/tsan_test.cpp).
# -U_FORTIFY_SOURCE: Ubuntu's GCC defines it by itself, and its memcpy is a builtin that -fno-builtin does not reach.
if(HFT_TSAN)
  add_compile_options(-fsanitize=thread -fno-builtin -U_FORTIFY_SOURCE -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
endif()

# The sanitizer build (audit/19 S6): every target, GoogleTest included, so ASan sees all allocations. Any UBSan
# report stops the test (no recovery). _GLIBCXX_ASSERTIONS checks operator[] and the like, which .clang-tidy leaves
# unchecked in the code.
if(HFT_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
  add_compile_definitions(_GLIBCXX_ASSERTIONS)
endif()

# Warnings for this project's own sources. Generated (Verilator) and third-party code does not get them, so they are
# set per target or per source file, never globally.
set(HFT_WARNINGS -Wall -Wextra -Werror)

add_library(hft_headers INTERFACE)
target_include_directories(hft_headers INTERFACE include)

enable_testing()

# GoogleTest with GoogleMock from the source tree `just setup` unpacks (software/deps.env), built here; no network.
set(HFT_GOOGLETEST_DIR "${PROJECT_SOURCE_DIR}/../.tools/googletest" CACHE PATH "GoogleTest source tree")
if(NOT EXISTS "${HFT_GOOGLETEST_DIR}/CMakeLists.txt")
  message(FATAL_ERROR "GoogleTest not found in ${HFT_GOOGLETEST_DIR} (run: just setup)")
endif()
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
add_subdirectory(${HFT_GOOGLETEST_DIR} ${CMAKE_BINARY_DIR}/googletest EXCLUDE_FROM_ALL)

# Google Benchmark the same way (audit/21 decisions 7 and 15): the library only, no tests, nothing installed. Its own
# -Werror is off too: third-party code gets none of this project's warnings (HFT_WARNINGS below).
set(HFT_BENCHMARK_DIR "${PROJECT_SOURCE_DIR}/../.tools/benchmark" CACHE PATH "Google Benchmark source tree")
if(NOT EXISTS "${HFT_BENCHMARK_DIR}/CMakeLists.txt")
  message(FATAL_ERROR "Google Benchmark not found in ${HFT_BENCHMARK_DIR} (run: just setup)")
endif()
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BENCHMARK_INSTALL_DOCS OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "" FORCE)
add_subdirectory(${HFT_BENCHMARK_DIR} ${CMAKE_BINARY_DIR}/benchmark EXCLUDE_FROM_ALL)

# The coverage build (audit/26 S1): this project's sources only. The counters are atomic: several tests have threads.
if(HFT_COVERAGE)
  add_compile_options(--coverage -fcondition-coverage -fprofile-update=atomic)
  add_link_options(--coverage)
endif()

add_subdirectory(lib)
add_subdirectory(apps)
add_subdirectory(devices/mock)
add_subdirectory(devices/vectors)
add_subdirectory(devices/replay)
add_subdirectory(tests/unit)
add_subdirectory(tests/replay)
add_subdirectory(tests/real)
add_subdirectory(tests/features)
add_subdirectory(tests/san)
add_subdirectory(tests/thread)
add_subdirectory(tests/fuzz)
# Sanitizers allocate and make system calls of their own.
if(NOT HFT_SANITIZE AND NOT HFT_TSAN)
  add_subdirectory(tests/hotpath)
endif()
add_subdirectory(bench)

if(HFT_COSIM)
  add_subdirectory(devices/sim)
  add_subdirectory(tests/cosim)
endif()

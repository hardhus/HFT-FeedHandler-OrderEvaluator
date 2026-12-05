# C++ host side (audit/17 §2, audit/19 S1). One project; each directory lists its own sources:
#   include/      published interfaces (hft/) and generated headers (gen/), as the hft_headers target
#   devices/sim/  SimDevice: HFT_Core under Verilator (HFT_COSIM only)
#   tests/cosim/  the co-simulation smoke test (HFT_COSIM only)
# `just cosim` configures with HFT_COSIM=ON, generates the vectors, builds and runs ctest.
cmake_minimum_required(VERSION 3.20)
project(hft_software LANGUAGES CXX)

# C++23 with GCC 14 or newer (audit/17 K5, K6); include/hft/features.hpp checks every feature the code uses.
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(HFT_COSIM "Build the Verilator co-simulation (SimDevice and its smoke test)" OFF)

# Warnings for this project's own sources. Generated (Verilator) and third-party code does not get them, so they are
# set per target or per source file, never globally.
set(HFT_WARNINGS -Wall -Wextra -Werror)

add_library(hft_headers INTERFACE)
target_include_directories(hft_headers INTERFACE include)

enable_testing()

if(HFT_COSIM)
  add_subdirectory(devices/sim)
  add_subdirectory(tests/cosim)
endif()

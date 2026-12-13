# One features.hpp test (CMakeLists.txt here), run as `cmake -P`: compiles SOURCE with COMPILER, the stub
# <version> in STUB and the headers in INCLUDE, -std=c++23 and ARGS (comma-separated, may override -std).
# EXPECT empty: the compile must pass without a message. Otherwise it must fail with EXPECT in its output, and
# with that #error alone unless ONLY is OFF.
string(REPLACE "," ";" args "${ARGS}")
execute_process(
  COMMAND "${COMPILER}" -std=c++23 -fsyntax-only "-I${STUB}" "-I${INCLUDE}" ${args} "${SOURCE}"
  RESULT_VARIABLE rc
  OUTPUT_VARIABLE out
  ERROR_VARIABLE out)
string(REPLACE "," " " shown "${ARGS}")
if(EXPECT STREQUAL "")
  if(NOT rc EQUAL 0 OR NOT out STREQUAL "")
    message(FATAL_ERROR "features.hpp with ${shown}: expected a clean compile, got exit ${rc}:\n${out}")
  endif()
  return()
endif()
if(rc EQUAL 0)
  message(FATAL_ERROR "features.hpp with ${shown}: compiled, expected the #error \"${EXPECT}\"")
endif()
string(FIND "${out}" "${EXPECT}" at)
if(at EQUAL -1)
  message(FATAL_ERROR "features.hpp with ${shown}: no \"${EXPECT}\" in the output:\n${out}")
endif()
string(REGEX MATCHALL "error: #error" errors "${out}")
list(LENGTH errors n)
if(ONLY AND NOT n EQUAL 1)
  message(FATAL_ERROR "features.hpp with ${shown}: ${n} #errors, expected only \"${EXPECT}\":\n${out}")
endif()

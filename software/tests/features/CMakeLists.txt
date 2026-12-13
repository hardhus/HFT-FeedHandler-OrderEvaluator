# include/hft/features.hpp's checks (audit/19 S8): the header compiled with each feature taken away, one below what
# the code needs and at exactly that: library features through the stub <version> in stub/, the language and the
# compiler with -std, -D and -U (check_features.cmake runs one case). Every check must stop the build with its own
# #error, and the threshold itself must pass.

# The header with the real <version>: it compiles as a target too, so the lint compile database has this file.
add_library(hft_features_check OBJECT features_check.cpp)
target_link_libraries(hft_features_check PRIVATE hft_headers)
target_compile_options(hft_features_check PRIVATE ${HFT_WARNINGS})

# hft_features_case(NAME EXPECT ONLY ARGS): ARGS comma-separated; EXPECT empty for a case that must compile.
function(hft_features_case name expect only args)
  add_test(NAME "features.${name}"
           COMMAND "${CMAKE_COMMAND}" "-DCOMPILER=${CMAKE_CXX_COMPILER}" -DSOURCE=features_check.cpp -DSTUB=stub
                   "-DINCLUDE=${PROJECT_SOURCE_DIR}/include" "-DARGS=${args}" "-DEXPECT=${expect}" "-DONLY=${only}"
                   -P check_features.cmake
           WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
endfunction()

hft_features_case(stub "" ON "")
hft_features_case(cplusplus_20 "C++23 is required" OFF "-std=c++20")
hft_features_case(gcc_13 "GCC 14 or newer is required" ON "-U__GNUC__,-D__GNUC__=13")
hft_features_case(gcc_14 "" ON "-U__GNUC__,-D__GNUC__=14")

# [[assume]] through __has_cpp_attribute itself (-w: GCC warns that a built-in macro is redefined).
set(error "__has_cpp_attribute(assume) >= 202207")
hft_features_case(has_cpp_attribute_missing "__has_cpp_attribute is missing" ON "-w,-U__has_cpp_attribute")
hft_features_case(assume_missing "${error}" ON "-w,-D__has_cpp_attribute(x)=0")
hft_features_case(assume_below "${error}" ON "-w,-D__has_cpp_attribute(x)=202206")
hft_features_case(assume_at "" ON "-w,-D__has_cpp_attribute(x)=202207")

# Library features: name and the value features.hpp asks for.
foreach(feature expected:202211 byteswap:202110 unreachable:202202 to_underlying:202102 print:202207
                atomic_ref:201806)
  string(REPLACE ":" ";" pair "${feature}")
  list(GET pair 0 name)
  list(GET pair 1 need)
  math(EXPR below "${need} - 1")
  set(error "__cpp_lib_${name} >= ${need}")
  hft_features_case(${name}_missing "${error}" ON "-DHFT_SET_${name}=0")
  hft_features_case(${name}_below "${error}" ON "-DHFT_SET_${name}=${below}L")
  hft_features_case(${name}_at "" ON "-DHFT_SET_${name}=${need}L")
endforeach()

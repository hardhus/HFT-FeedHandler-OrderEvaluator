# The sanitizer build's own test (audit/19 S8): ASan, UBSan and _GLIBCXX_ASSERTIONS each stop their kind of bug.
# Always built (so lint checks it); a ctest entry only with HFT_SANITIZE, where the bugs must stop the program.
include(GoogleTest)

add_executable(hft_sanitizer_tests sanitizer_test.cpp)
target_link_libraries(hft_sanitizer_tests PRIVATE GTest::gtest_main)
target_compile_options(hft_sanitizer_tests PRIVATE ${HFT_WARNINGS})
if(HFT_SANITIZE)
  gtest_discover_tests(hft_sanitizer_tests DISCOVERY_MODE PRE_TEST)
endif()

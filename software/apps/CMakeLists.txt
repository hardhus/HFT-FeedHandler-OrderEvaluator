# The strategies (audit/24): a library of their parts, as libhft is (no exceptions, nothing allocated); no main.
add_library(hft_apps STATIC hot_thread.cpp imbalance.cpp log_record.cpp log_writer.cpp loop.cpp threshold_taker.cpp trading_state.cpp exposure.hpp hot_thread.hpp imbalance.hpp log_record.hpp
            log_writer.hpp loop.hpp
            order_rules.hpp run_state.hpp threshold_taker.hpp trading_state.hpp)
target_include_directories(hft_apps PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(hft_apps PUBLIC hft)
target_compile_options(hft_apps PRIVATE ${HFT_WARNINGS})

# Each source once more with -fno-exceptions, as lib/CMakeLists.txt does and for its reason.
get_target_property(hft_apps_sources hft_apps SOURCES)
list(FILTER hft_apps_sources INCLUDE REGEX "\\.cpp$")
foreach(src IN LISTS hft_apps_sources)
  add_test(NAME "apps.no_exceptions.${src}"
           COMMAND "${CMAKE_CXX_COMPILER}" -std=c++23 -fno-exceptions -fsyntax-only ${HFT_WARNINGS}
                   "-I${PROJECT_SOURCE_DIR}/include" "${src}"
           WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
endforeach()

# Real-data programs (audit/23 S6). Always built, so `just lint` checks them and they do not rot; not ctests:
# their data exists only under `just itch-real`, which builds hft_book_real in Release and runs it from
# firmware/tb/real/test_book_real.py.
add_executable(hft_book_real book_real.cpp ../replay/book_script.hpp)
target_include_directories(hft_book_real PRIVATE ${CMAKE_SOURCE_DIR}/tests/replay)
target_link_libraries(hft_book_real PRIVATE hft hft_replay hft_vectors)
target_compile_options(hft_book_real PRIVATE ${HFT_WARNINGS})

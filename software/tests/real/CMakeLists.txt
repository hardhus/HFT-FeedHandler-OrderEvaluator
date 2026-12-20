# Real-data programs (audit/23 S6, audit/24 S7). Always built, so `just lint` checks them and they do not rot; not
# ctests: their data exists only under `just itch-real`, which builds them in Release and runs them from
# firmware/tb/real/test_book_real.py and test_loop_real.py.
add_executable(hft_book_real book_real.cpp)
target_link_libraries(hft_book_real PRIVATE hft hft_replay hft_vectors)
target_compile_options(hft_book_real PRIVATE ${HFT_WARNINGS})
add_executable(hft_loop_real loop_real.cpp)
target_link_libraries(hft_loop_real PRIVATE hft hft_apps hft_replay hft_vectors)
target_compile_options(hft_loop_real PRIVATE ${HFT_WARNINGS})

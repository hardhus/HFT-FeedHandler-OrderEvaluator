// Each benchmark file registers its own benchmarks; main.cpp calls them.
#pragma once

namespace hft::bench {

void register_ring_poll();      // ring_poll_bench.cpp (audit/21 S5)
void register_order_gateway();  // order_gateway_bench.cpp (audit/22 S8)
void register_book();           // book_bench.cpp (audit/23 S8)
void register_loop();           // loop_bench.cpp (audit/24 S9)

}  // namespace hft::bench

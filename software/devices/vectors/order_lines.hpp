// The order gateway's lines of a vector file (firmware/tb/common/order_vectors.py's format, also in
// cosim_vectors.py): a host order's fields and an expected event (audit/22 S5, S7). Test-side code:
// errors are vectors::Error exceptions.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "hft/order_gateway.hpp"

namespace hft::vectors {

// The ring index of reconcile_end()'s events, which no entry gave.
inline constexpr uint32_t kAtReconcile = 0xFFFF'FFFF;

// <side> <qty> <price> <locate> <stock> <tif> from word i on (the stock: 8 bytes in hex).
HostOrder order_at(const std::vector<std::string>& words, std::size_t i);

// An event and the ring index of the entry that gave it, as one line: a mismatch prints both.
std::string event_line(uint32_t at, const OrderEvent& e);

// expect_order <at> <fate> <source> <rule> <id> <user_ref> <reason> <lost_by> <ts> <cfg_epoch>
// <side> <qty> <price> <locate> <stock> <tif>, as event_line() writes it.
std::string expected_event(const std::vector<std::string>& words);

}  // namespace hft::vectors

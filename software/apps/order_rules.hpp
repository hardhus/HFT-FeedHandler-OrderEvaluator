// What OUCH 5.0 and the core's risk stage take in an order, for the strategies' configurations
// (docs/protocol/order_msg.md; the model's values are in firmware/tb/model/order.py).
#pragma once

#include <cstdint>

namespace hft::apps {

inline constexpr uint32_t kPriceLimitMax = 0x7735939C;  // $199,999.9900, the largest limit price
inline constexpr uint32_t kQtyLimit = 1'000'000;        // an order's shares are 1 to one below this
inline constexpr uint8_t kTifIoc = '3';

}  // namespace hft::apps

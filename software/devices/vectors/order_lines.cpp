// The order gateway's vector lines: see order_lines.hpp.
#include "order_lines.hpp"

#include <cstddef>
#include <cstdint>
#include <ios>
#include <sstream>
#include <string>
#include <vector>

#include "hft/order_gateway.hpp"
#include "vectors.hpp"

namespace hft::vectors {

namespace {

uint64_t hex(const std::vector<std::string>& w, std::size_t i) { return parse_hex(w.at(i)); }

}  // namespace

HostOrder order_at(const std::vector<std::string>& w, std::size_t i) {
  HostOrder o{.side = static_cast<uint8_t>(hex(w, i)),
              .qty = static_cast<uint32_t>(hex(w, i + 1)),
              .price = static_cast<uint32_t>(hex(w, i + 2)),
              .locate = static_cast<uint16_t>(hex(w, i + 3)),
              .tif = static_cast<uint8_t>(hex(w, i + 5))};
  const auto stock = parse_bytes(w.at(i + 4));
  if (stock.size() != o.stock.size()) throw Error("a stock is 8 bytes");
  for (std::size_t k = 0; k < stock.size(); ++k) o.stock.at(k) = stock[k];
  return o;
}

std::string event_line(uint32_t at, const OrderEvent& e) {
  std::ostringstream s;
  s << std::hex << "at " << at << " fate " << static_cast<int>(e.fate) << " source "
    << static_cast<int>(e.source) << " rule " << static_cast<int>(e.rule) << " id " << e.id
    << " user_ref " << e.user_ref << " reason " << static_cast<int>(e.reason) << " lost_by "
    << static_cast<int>(e.lost_by) << " ts " << e.ts << " epoch " << static_cast<int>(e.cfg_epoch)
    << " side " << static_cast<int>(e.order.side) << " qty " << e.order.qty << " price "
    << e.order.price << " locate " << e.order.locate << " tif " << static_cast<int>(e.order.tif)
    << " stock";
  for (const uint8_t b : e.order.stock) s << ' ' << static_cast<int>(b);
  return s.str();
}

std::string expected_event(const std::vector<std::string>& w) {
  const OrderEvent e{.fate = static_cast<OrderFate>(hex(w, 2)),
                     .source = static_cast<OrderSource>(hex(w, 3)),
                     .rule = static_cast<uint8_t>(hex(w, 4)),
                     .id = hex(w, 5),
                     .user_ref = static_cast<uint32_t>(hex(w, 6)),
                     .reason = static_cast<RiskReason>(hex(w, 7)),
                     .lost_by = static_cast<LostBy>(hex(w, 8)),
                     .ts = hex(w, 9),
                     .cfg_epoch = static_cast<uint8_t>(hex(w, 10)),
                     .order = order_at(w, 11)};
  return event_line(static_cast<uint32_t>(hex(w, 1)), e);
}

}  // namespace hft::vectors

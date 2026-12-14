// hft::OrderGateway: see hft/order_gateway.hpp.
#include "hft/order_gateway.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/error.hpp"

namespace hft {

namespace {

constexpr std::size_t kPrefixMin = 2;
constexpr std::size_t kPrefixMax = kClOrdIdBytes - kOrderIdDigits;

bool alnum(char c) {
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

Error bad_prefix(uint32_t value) {
  return Error{
      .code = Error::Code::kBadConfig, .addr = decltype(csr::kMboxClordid)::kBase, .value = value};
}

}  // namespace

Result<OrderGateway> OrderGateway::create(Device& dev, const OrderGatewayOptions& options) {
  const std::string_view p = options.prefix;
  if (p.size() < kPrefixMin || p.size() > kPrefixMax || p.starts_with("HW")) {
    return std::unexpected(bad_prefix(0));
  }
  ClOrdId blank{};
  blank.fill(' ');
  for (std::size_t i = 0; i < p.size(); ++i) {
    if (!alnum(p[i])) return std::unexpected(bad_prefix(static_cast<uint8_t>(p[i])));
    blank.at(i) = static_cast<uint8_t>(p[i]);
  }
  return OrderGateway(dev, blank, p.size());
}

ClOrdId OrderGateway::clordid(OrderId id) const {
  static constexpr std::array<uint8_t, 36> kDigits{
      '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H',
      'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z'};
  ClOrdId c = blank_;
  for (std::size_t i = kOrderIdDigits; i-- > 0;) {
    c.at(prefix_len_ + i) = kDigits.at(id % 36);
    id /= 36;
  }
  return c;
}

Result<OrderId> OrderGateway::send(const HostOrder& order) {
  Slot& slot = slots_.at(next_ % kPendingSlots);
  if (slot.used) {
    return std::unexpected(Error{.code = Error::Code::kOrderTableFull,
                                 .addr = csr::kMboxSend.addr(),
                                 .value = static_cast<uint32_t>(slot.id)});
  }
  Device& dev = *dev_;
  if (credit_ == 0) {
    credit_ = csr::MboxSpace::get(csr::read(dev, csr::kMboxSpace));
    if (credit_ == 0) {
      return std::unexpected(
          Error{.code = Error::Code::kMailboxFull, .addr = csr::kMboxSpace.addr(), .value = 0});
    }
  }
  const ClOrdId id = clordid(next_);
  const std::span<const uint8_t> stock(order.stock);
  const std::span<const uint8_t> cid(id);
  csr::write(dev, csr::kMboxSide, order.side);
  csr::write(dev, csr::kMboxQty, order.qty);
  csr::write(dev, csr::kMboxPrice, order.price);
  csr::write(dev, csr::kMboxLocate, order.locate);
  csr::write(dev, csr::kMboxStock0, csr::wire_word(stock.subspan(0, 4)));
  csr::write(dev, csr::kMboxStock1, csr::wire_word(stock.subspan(4, 4)));
  csr::write(dev, csr::kMboxTif, order.tif);
  const std::array<uint32_t, decltype(csr::kMboxClordid)::kSize> words{
      csr::wire_word(cid.subspan(0, 4)), csr::wire_word(cid.subspan(4, 4)),
      csr::wire_word(cid.subspan(8, 4))};
  csr::write(dev, csr::kMboxClordid, words);
  csr::write(dev, csr::kMboxClordidTail, csr::wire_word(cid.subspan(12, 2)));
  csr::write(dev, csr::kMboxSend, csr::MboxSend::put(1));
  --credit_;
  slot = Slot{.used = true, .id = next_, .order = order};
  ++pending_;
  return next_++;
}

}  // namespace hft

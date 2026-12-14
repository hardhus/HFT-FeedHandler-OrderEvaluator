// hft::OrderGateway (audit/22, layer 5 of audit/17 section 2): the host's orders through the
// mailbox (core README "Order path", host rules), on the hot path.
//
// send() writes one order field by field, MBOX_SIDE .. MBOX_CLORDID_TAIL, then MBOX_SEND (posted).
// MBOX_SPACE is a live read: it says how many sends from now on all fit, so the gateway reads it
// only when the sends it allowed are used up, and with none free returns kMailboxFull instead of
// writing (a send into a full FIFO is dropped: MBOX_STATUS.dropped, MBOX_DROP). The core checks the
// order's fields (INVALID and the other risk reasons); the gateway does not check them again.
//
// Each order gets an OrderId, the count of orders sent before it, and a ClOrdID made of it: the
// prefix, the OrderId as 10 base-36 digits (0-9, A-Z), spaces to 14 bytes. The core gives every
// accepted order a ring entry with its ClOrdID, a rejected one usually too (audit/22 B2, B3), so a
// pending order keeps a slot (OrderId mod kPendingSlots) until its fate is known: a send whose slot
// is still held returns kOrderTableFull, before anything is written (B13).
//
// Hot path: no allocation, no exception; the virtual calls are the register accesses.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "hft/device.hpp"
#include "hft/error.hpp"

namespace hft {

inline constexpr std::size_t kClOrdIdBytes = 14;
inline constexpr std::size_t kStockBytes = 8;
inline constexpr std::size_t kOrderIdDigits = 10;  // base 36: 36^10 > 3.6 * 10^15 orders
inline constexpr std::size_t kPendingSlots = 64;   // a power of 2, above the 16 + 8 in flight

using OrderId = uint64_t;
using ClOrdId = std::array<uint8_t, kClOrdIdBytes>;

// One host order: the mailbox fields, as docs/protocol/order_msg.md gives them.
struct HostOrder {
  uint8_t side = 0;
  uint32_t qty = 0;
  uint32_t price = 0;
  uint16_t locate = 0;
  std::array<uint8_t, kStockBytes> stock{};  // in wire order, space padded
  uint8_t tif = 0;
  friend bool operator==(const HostOrder&, const HostOrder&) = default;
};

struct OrderGatewayOptions {
  // 2 to 4 bytes of [0-9A-Za-z], not starting with "HW" (the core's own orders); kept unique per
  // trading day by whoever runs the gateway (the exchange does not check ClOrdIDs).
  std::string_view prefix;
};

class OrderGateway {
 public:
  // kBadConfig at MBOX_CLORDID with the first bad byte (0 for a bad length or "HW"). The device
  // outlives the gateway.
  static Result<OrderGateway> create(Device& dev, const OrderGatewayOptions& options);

  // One gateway per mailbox: two would share MBOX_SPACE's sends.
  OrderGateway(const OrderGateway&) = delete;
  OrderGateway& operator=(const OrderGateway&) = delete;
  OrderGateway(OrderGateway&&) noexcept = default;
  OrderGateway& operator=(OrderGateway&&) noexcept = default;
  ~OrderGateway() = default;

  // The order's id, or kOrderTableFull (addr MBOX_SEND, value the low 32 bits of the OrderId
  // holding the slot) or kMailboxFull (addr MBOX_SPACE, value 0), with nothing written.
  Result<OrderId> send(const HostOrder& order);

  // After every Driver::load(): MBOX_SPACE reads 0 while the core is in reset, so the sends it
  // allowed before are forgotten and it is read again.
  void restart() { credit_ = 0; }

  [[nodiscard]] ClOrdId clordid(OrderId id) const;
  [[nodiscard]] OrderId next_id() const { return next_; }
  [[nodiscard]] std::size_t pending() const { return pending_; }  // orders whose fate is not known

 private:
  struct Slot {
    bool used = false;
    OrderId id = 0;
    HostOrder order;
  };

  OrderGateway(Device& dev, const ClOrdId& blank, std::size_t prefix_len)
      : dev_(&dev), blank_(blank), prefix_len_(prefix_len) {}

  Device* dev_;
  ClOrdId blank_;  // the prefix, then spaces
  std::size_t prefix_len_;
  uint32_t credit_ = 0;  // sends MBOX_SPACE allowed and not used yet
  OrderId next_ = 0;
  std::size_t pending_ = 0;
  std::array<Slot, kPendingSlots> slots_{};
};

}  // namespace hft

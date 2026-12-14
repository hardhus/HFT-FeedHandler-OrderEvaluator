// hft::OrderGateway's send path (audit/22 S3): the mailbox writes, MBOX_SPACE's sends, the ClOrdID
// and the pending slots, against a mock device.
#include "hft/order_gateway.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/error.hpp"
#include "mock_device.hpp"

namespace {

using hft::ClOrdId;
using hft::Error;
using hft::HostOrder;
using hft::OrderGateway;
using testing::_;
using testing::InSequence;
using testing::NiceMock;
using testing::Return;
namespace csr = hft::csr;

constexpr uint32_t kClordidBase = decltype(csr::kMboxClordid)::kBase;

OrderGateway gateway(hft::Device& dev, std::string_view prefix = "AB") {
  auto g = OrderGateway::create(dev, {.prefix = prefix});
  if (!g) throw std::runtime_error("create: " + hft::to_string(g.error()));
  return std::move(*g);
}

ClOrdId bytes(std::string_view s) {
  ClOrdId c{};
  for (std::size_t i = 0; i < c.size(); ++i) c.at(i) = static_cast<uint8_t>(s.at(i));
  return c;
}

HostOrder order() {
  return HostOrder{.side = 'S',
                   .qty = 250,
                   .price = 1'234'500,
                   .locate = 7,
                   .stock = {'A', 'A', 'P', 'L', ' ', ' ', ' ', ' '},
                   .tif = '3'};
}

TEST(OrderGateway, RefusesAPrefixTheClOrdIdCannotTake) {
  NiceMock<hft::MockDevice> dev;
  EXPECT_CALL(dev, csr_read32(_)).Times(0);
  EXPECT_CALL(dev, csr_write32(_, _)).Times(0);
  const auto refused = [&](std::string_view prefix, uint32_t value) {
    const auto g = OrderGateway::create(dev, {.prefix = prefix});
    ASSERT_FALSE(g.has_value()) << prefix;
    EXPECT_EQ(g.error(),
              (Error{.code = Error::Code::kBadConfig, .addr = kClordidBase, .value = value}))
        << prefix;
  };
  refused("", 0);
  refused("A", 0);
  refused("ABCDE", 0);  // 10 digits leave 4 bytes
  refused("HW", 0);     // the core's own orders
  refused("HW1", 0);
  refused("A-", '-');
  refused("AB ", ' ');
  for (const std::string_view ok : {"AB", "hw", "H1", "Zz09"})
    EXPECT_TRUE(OrderGateway::create(dev, {.prefix = ok}).has_value()) << ok;
}

TEST(OrderGateway, MakesTheClOrdIdFromThePrefixAndTheOrderId) {
  NiceMock<hft::MockDevice> dev;
  const OrderGateway g = gateway(dev);
  EXPECT_EQ(g.clordid(0), bytes("AB0000000000  "));
  EXPECT_EQ(g.clordid(37), bytes("AB0000000011  "));
  EXPECT_EQ(g.clordid(35), bytes("AB000000000Z  "));
  EXPECT_EQ(g.clordid(3'656'158'440'062'975), bytes("ABZZZZZZZZZZ  "));  // 36^10 - 1
  EXPECT_EQ(gateway(dev, "Q1x9").clordid(36), bytes("Q1x90000000010"));
}

// Field by field, MBOX_SEND last; stock and ClOrdID bytes in wire order, the first in [31:24].
TEST(OrderGateway, WritesTheOrderFieldByFieldThenSends) {
  NiceMock<hft::MockDevice> dev;
  ON_CALL(dev, csr_read32(csr::kMboxSpace.addr())).WillByDefault(Return(16));
  OrderGateway g = gateway(dev);
  {
    const InSequence seq;
    EXPECT_CALL(dev, csr_read32(csr::kMboxSpace.addr()));
    EXPECT_CALL(dev, csr_write32(csr::kMboxSide.addr(), 'S'));
    EXPECT_CALL(dev, csr_write32(csr::kMboxQty.addr(), 250));
    EXPECT_CALL(dev, csr_write32(csr::kMboxPrice.addr(), 1'234'500));
    EXPECT_CALL(dev, csr_write32(csr::kMboxLocate.addr(), 7));
    EXPECT_CALL(dev, csr_write32(csr::kMboxStock0.addr(), 0x4141'504C));  // "AAPL"
    EXPECT_CALL(dev, csr_write32(csr::kMboxStock1.addr(), 0x2020'2020));
    EXPECT_CALL(dev, csr_write32(csr::kMboxTif.addr(), '3'));
    EXPECT_CALL(dev, csr_write32(kClordidBase, 0x4142'3030));  // "AB00"
    EXPECT_CALL(dev, csr_write32(kClordidBase + 4, 0x3030'3030));
    EXPECT_CALL(dev, csr_write32(kClordidBase + 8, 0x3030'3030));
    EXPECT_CALL(dev, csr_write32(csr::kMboxClordidTail.addr(), 0x2020'0000));
    EXPECT_CALL(dev, csr_write32(csr::kMboxSend.addr(), 1));
  }
  EXPECT_EQ(g.send(order()), 0);
  EXPECT_EQ(g.next_id(), 1);
  EXPECT_EQ(g.pending(), 1);
}

TEST(OrderGateway, EachOrderCarriesItsOwnOrderId) {
  NiceMock<hft::MockDevice> dev;
  ON_CALL(dev, csr_read32(csr::kMboxSpace.addr())).WillByDefault(Return(16));
  OrderGateway g = gateway(dev);
  EXPECT_CALL(dev, csr_write32(_, _)).Times(testing::AnyNumber());  // the others
  {
    const InSequence seq;
    EXPECT_CALL(dev, csr_write32(kClordidBase + 8, 0x3030'3030));  // "0000"
    EXPECT_CALL(dev, csr_write32(kClordidBase + 8, 0x3030'3031));  // "0001"
    EXPECT_CALL(dev, csr_write32(kClordidBase + 8, 0x3030'3032));
  }
  for (hft::OrderId i = 0; i < 3; ++i) EXPECT_EQ(g.send(order()), i);
}

// MBOX_SPACE = k: the next k sends fit; it is read again only when they are used. With none free
// the send writes nothing and the OrderId is not used.
TEST(OrderGateway, ReadsMboxSpaceOnlyWhenTheSendsItAllowedAreUsed) {
  NiceMock<hft::MockDevice> dev;
  EXPECT_CALL(dev, csr_write32(_, _)).Times(testing::AnyNumber());  // the others
  EXPECT_CALL(dev, csr_read32(csr::kMboxSpace.addr()))
      .WillOnce(Return(3))
      .WillOnce(Return(0))
      .WillOnce(Return(0x22))  // 5 bits: 2
      .WillOnce(Return(0));
  EXPECT_CALL(dev, csr_write32(csr::kMboxSend.addr(), 1)).Times(5);
  OrderGateway g = gateway(dev);
  for (hft::OrderId i = 0; i < 3; ++i) EXPECT_EQ(g.send(order()), i);
  EXPECT_EQ(g.send(order()).error(),
            (Error{.code = Error::Code::kMailboxFull, .addr = csr::kMboxSpace.addr(), .value = 0}));
  EXPECT_EQ(g.next_id(), 3);
  EXPECT_EQ(g.pending(), 3);
  EXPECT_EQ(g.send(order()), 3);
  EXPECT_EQ(g.send(order()), 4);
  EXPECT_FALSE(g.send(order()).has_value());  // read again after the 2
}

TEST(OrderGateway, AMailboxFullSendWritesNothing) {
  NiceMock<hft::MockDevice> dev;
  EXPECT_CALL(dev, csr_read32(csr::kMboxSpace.addr())).WillOnce(Return(0));
  EXPECT_CALL(dev, csr_write32(_, _)).Times(0);
  OrderGateway g = gateway(dev);
  EXPECT_FALSE(g.send(order()).has_value());
}

// B8: after a load the sends MBOX_SPACE allowed before are forgotten.
TEST(OrderGateway, ReadsMboxSpaceAgainAfterARestart) {
  NiceMock<hft::MockDevice> dev;
  EXPECT_CALL(dev, csr_read32(csr::kMboxSpace.addr())).Times(2).WillRepeatedly(Return(16));
  OrderGateway g = gateway(dev);
  EXPECT_TRUE(g.send(order()).has_value());
  EXPECT_TRUE(g.send(order()).has_value());
  g.restart();
  EXPECT_TRUE(g.send(order()).has_value());
}

// B13: a pending order keeps its slot; the send that would take it writes and reads nothing.
TEST(OrderGateway, ASendWhoseSlotIsHeldIsRefusedBeforeAnyAccess) {
  NiceMock<hft::MockDevice> dev;
  ON_CALL(dev, csr_read32(csr::kMboxSpace.addr())).WillByDefault(Return(16));
  OrderGateway g = gateway(dev);
  for (hft::OrderId i = 0; i < hft::kPendingSlots; ++i) ASSERT_EQ(g.send(order()), i);
  testing::Mock::VerifyAndClearExpectations(&dev);
  EXPECT_CALL(dev, csr_read32(_)).Times(0);
  EXPECT_CALL(dev, csr_write32(_, _)).Times(0);
  EXPECT_EQ(
      g.send(order()).error(),
      (Error{.code = Error::Code::kOrderTableFull, .addr = csr::kMboxSend.addr(), .value = 0}));
  EXPECT_EQ(g.next_id(), hft::kPendingSlots);
  EXPECT_EQ(g.pending(), hft::kPendingSlots);
}

}  // namespace

// hft::csr (audit/20 S1): register access kinds, polling and 64-bit counters, on MockDevice.
#include "hft/csr.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>

#include "gen/hft_csr.h"
#include "hft/device.hpp"
#include "hft/error.hpp"
#include "mock_device.hpp"

namespace {

using hft::Error;
using hft::MockDevice;
using testing::InSequence;
using testing::Return;
using testing::StrictMock;

namespace csr = hft::csr;

// The access kinds are enforced at compile time; each line below would not compile if it were not
// negated, and the positive lines show that the checks are not refusing everything.
template <class R>
concept CanWrite = requires(hft::Device& d, R r) { csr::write(d, r, 0U); };
template <class R>
concept CanRead = requires(hft::Device& d, R r) { csr::read(d, r); };
static_assert(!CanWrite<decltype(csr::kNetStatus)>);  // read-only
static_assert(!CanRead<decltype(csr::kNetCommit)>);   // write-only
static_assert(CanRead<decltype(csr::kNetStatus)> && CanWrite<decltype(csr::kNetCommit)>);
static_assert(CanRead<decltype(csr::kResetSeen)> && CanWrite<decltype(csr::kResetSeen)>);

constexpr uint32_t kWrittenLo = offsetof(hft_csr_t, RING.RING_WRITTEN.LO);
constexpr uint32_t kWrittenHi = offsetof(hft_csr_t, RING.RING_WRITTEN.HI);

TEST(Csr, WritesAndReadsTheRegistersAddress) {
  StrictMock<MockDevice> dev;
  EXPECT_CALL(dev, csr_write32(0x010C, 1));
  EXPECT_CALL(dev, csr_read32(0x0110)).WillOnce(Return(7));
  csr::write(dev, csr::kNetCommit, 1);
  EXPECT_EQ(csr::read(dev, csr::kNetStatus), 7U);
}

TEST(Csr, FieldTakesItsBits) {
  using Busy = csr::NetCommitBusy;
  EXPECT_EQ(Busy::get(0xFFFF'FFFEU), 0U);
  EXPECT_EQ(Busy::get(1U), 1U);
  EXPECT_EQ(Busy::put(1U), 1U);
  EXPECT_EQ(Busy::put(2U), 0U);  // outside the field
}

TEST(CsrPoll, ReturnsTheFirstMatchingValue) {
  StrictMock<MockDevice> dev;
  EXPECT_CALL(dev, csr_read32(csr::kNetStatus.kAddr))
      .WillOnce(Return(1))
      .WillOnce(Return(1))
      .WillOnce(Return(0x10));
  const auto v = csr::poll(dev, csr::kNetStatus, 1, 0, csr::Limits{});
  ASSERT_TRUE(v.has_value());
  EXPECT_EQ(*v, 0x10U);
}

TEST(CsrPoll, TimesOutAfterExactlyTheLimit) {
  StrictMock<MockDevice> dev;
  EXPECT_CALL(dev, csr_read32(csr::kNetStatus.kAddr)).Times(5).WillRepeatedly(Return(3));
  const auto v = csr::poll(dev, csr::kNetStatus, 1, 0, csr::Limits{.poll_reads = 5});
  ASSERT_FALSE(v.has_value());
  EXPECT_EQ(v.error(),
            (Error{.code = Error::Code::kTimeout, .addr = csr::kNetStatus.kAddr, .value = 3}));
}

TEST(CsrPoll, ReadsAtLeastOnce) {
  StrictMock<MockDevice> dev;
  EXPECT_CALL(dev, csr_read32(csr::kNetStatus.kAddr)).WillOnce(Return(0));
  EXPECT_TRUE(csr::poll(dev, csr::kNetStatus, 1, 0, csr::Limits{.poll_reads = 0}).has_value());
}

TEST(CsrCounter, SnapshotCounterReadsLoThenHiOnce) {
  StrictMock<MockDevice> dev;
  const InSequence seq;
  EXPECT_CALL(dev, csr_read32(0x0010)).WillOnce(Return(0x8000'0001));
  EXPECT_CALL(dev, csr_read32(0x0014)).WillOnce(Return(0x2));
  EXPECT_EQ(csr::read(dev, csr::kTsSnapshot), 0x2'8000'0001ULL);
}

TEST(CsrCounter, LiveCounterReadsHiLoHi) {
  StrictMock<MockDevice> dev;
  const InSequence seq;
  EXPECT_CALL(dev, csr_read32(kWrittenHi)).WillOnce(Return(5));
  EXPECT_CALL(dev, csr_read32(kWrittenLo)).WillOnce(Return(0xFFFF'FFF0));
  EXPECT_CALL(dev, csr_read32(kWrittenHi)).WillOnce(Return(5));
  const auto v = csr::read(dev, csr::kRingWritten, csr::Limits{});
  ASSERT_TRUE(v.has_value());
  EXPECT_EQ(*v, 0x5'FFFF'FFF0ULL);
}

// LO wrapped between the two HI reads: the pair (HI 5, LO 2) would be 2^32 too small, so the
// round is read again.
TEST(CsrCounter, LiveCounterRereadsWhenItCarries) {
  StrictMock<MockDevice> dev;
  const InSequence seq;
  EXPECT_CALL(dev, csr_read32(kWrittenHi)).WillOnce(Return(5));
  EXPECT_CALL(dev, csr_read32(kWrittenLo)).WillOnce(Return(2));
  EXPECT_CALL(dev, csr_read32(kWrittenHi)).WillOnce(Return(6));
  EXPECT_CALL(dev, csr_read32(kWrittenHi)).WillOnce(Return(6));
  EXPECT_CALL(dev, csr_read32(kWrittenLo)).WillOnce(Return(3));
  EXPECT_CALL(dev, csr_read32(kWrittenHi)).WillOnce(Return(6));
  const auto v = csr::read(dev, csr::kRingWritten, csr::Limits{});
  ASSERT_TRUE(v.has_value());
  EXPECT_EQ(*v, 0x6'0000'0003ULL);
}

TEST(CsrCounter, LiveCounterGivesUpAfterTheLimit) {
  StrictMock<MockDevice> dev;
  uint32_t hi = 0;
  EXPECT_CALL(dev, csr_read32(kWrittenHi)).Times(6).WillRepeatedly([&hi](uint32_t) {
    return hi++;
  });
  EXPECT_CALL(dev, csr_read32(kWrittenLo)).Times(3).WillRepeatedly(Return(0));
  const auto v = csr::read(dev, csr::kRingWritten, csr::Limits{.counter_reads = 3});
  ASSERT_FALSE(v.has_value());
  EXPECT_EQ(v.error(), (Error{.code = Error::Code::kTornCounter, .addr = kWrittenLo, .value = 5}));
}

TEST(CsrError, ToStringNamesTheRegister) {
  const Error e{.code = Error::Code::kTimeout, .addr = 0x0110, .value = 1};
  EXPECT_THAT(hft::to_string(e), testing::HasSubstr("0x0110"));
  EXPECT_THAT(hft::to_string(e), testing::HasSubstr("timeout"));
}

}  // namespace

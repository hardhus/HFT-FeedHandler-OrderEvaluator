// hft::EventRing (audit/21 S2): the mechanics with hand-written entries in a RingRegion behind a
// MockDevice: both lines' phase, the wrap, each check and its error kept, CONS_IDX's sequence, the
// 2^32 boundary of ring_idx and CONS_IDX, the counts and Entry's accessors. The entries' contents
// against the Python ring model are in the replay tests (S3).
#include "hft/event_ring.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <utility>

#include "gen/event_desc.h"
#include "hft/config.hpp"
#include "hft/csr.hpp"
#include "hft/error.hpp"
#include "hft/ring_region.hpp"
#include "mock_device.hpp"

namespace hft {
namespace {

using testing::AnyNumber;
using testing::InSequence;
using testing::NiceMock;
using testing::Return;
using testing::StrictMock;

using Image = std::array<std::byte, desc::kEntryBytes>;

constexpr unsigned kLog2 = 4;
constexpr uint32_t kN = 1U << kLog2;  // 16 entries
constexpr uint32_t kRun = 3 * kN;     // three passes
constexpr std::size_t kCtrl0 = offsetof(desc::EosEntry, ctrl0);
constexpr std::size_t kCtrl1 = offsetof(desc::EosEntry, ctrl1);
constexpr std::size_t kLine = desc::kLineBytes;

// Entry k as the core writes it: kind, flags, ring_idx and both ctrl bytes (version | phase).
Image image(uint64_t k, unsigned log2, desc::Kind kind, uint8_t flags = 0) {
  desc::EosEntry e{};
  e.seq = 0x1000 + k;
  e.ring_idx = static_cast<uint32_t>(k);
  e.kind = static_cast<uint8_t>(kind);
  e.flags = flags;
  const bool phase = ((k >> log2) & 1U) == 0;
  e.ctrl0 = e.ctrl1 =
      static_cast<uint8_t>(desc::kVersion | (phase ? desc::kCtrlPhase : uint8_t{0}));
  return std::bit_cast<Image>(e);
}

// A ring of 2^log2 entries in a RingRegion behind a mock device.
template <class Dev>
class Ring {
 public:
  explicit Ring(unsigned log2 = kLog2) : log2_(log2) {
    auto r = RingRegion::create(log2);
    EXPECT_TRUE(r);
    if (r) region_ = std::move(*r);
    ON_CALL(dev_, event_ring_memory()).WillByDefault([this] { return region_.bytes(); });
    EXPECT_CALL(dev_, event_ring_memory()).Times(AnyNumber());
  }

  std::span<std::byte> memory() { return region_.bytes(); }
  std::span<std::byte> slot(uint64_t k) {
    return memory().subspan((k & ((uint64_t{1} << log2_) - 1)) * desc::kEntryBytes,
                            desc::kEntryBytes);
  }
  // Line 0, line 1 or (-1) both of an image into entry k's slot.
  void write_image(uint64_t k, const Image& img, int line = -1) {
    const std::span<std::byte> s = slot(k);
    for (int l = 0; l < 2; ++l) {
      if (line == -1 || line == l) {
        const auto at = static_cast<std::size_t>(l) * kLine;
        std::memcpy(s.data() + at, img.data() + at, kLine);
      }
    }
  }
  void write(uint64_t k, desc::Kind kind = desc::Kind::EOS, int line = -1, uint8_t flags = 0) {
    write_image(k, image(k, log2_, kind, flags), line);
  }

  Dev& dev() { return dev_; }

 private:
  Dev dev_;
  unsigned log2_;
  RingRegion region_;
};

using Quiet = Ring<NiceMock<MockDevice>>;

EventRing make(MockDevice& dev, EventRingOptions o = {}) {
  auto r = EventRing::create(dev, kLog2, o);
  EXPECT_TRUE(r) << to_string(r.error());
  return std::move(*r);
}

Error bad(uint32_t addr, uint32_t value) {
  return Error{.code = Error::Code::kBadConfig, .addr = addr, .value = value};
}

// The error of a result that must hold one.
template <class T>
Error error_of(const Result<T>& r) {
  EXPECT_FALSE(r.has_value());
  return r.has_value() ? Error{} : r.error();
}

// The device's memory as a given span.
class Over : public NiceMock<MockDevice> {
 public:
  explicit Over(std::span<std::byte> m) {
    ON_CALL(*this, event_ring_memory()).WillByDefault(Return(m));
  }
};

TEST(EventRingCreate, RefusesASizeOutsideTheRegistersRange) {
  Quiet ring;
  Over small(ring.memory().first(desc::kEntryBytes << (kRingLog2Min - 1)));  // exactly 2^3 entries
  EXPECT_EQ(error_of(EventRing::create(small, kRingLog2Min - 1)),
            bad(csr::kRingSizeLog2.addr(), kRingLog2Min - 1));
  // Exactly 2^21 entries, never touched: reserved only.
  const std::size_t bytes = desc::kEntryBytes << (kRingLog2Max + 1);
  void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  ASSERT_NE(p, MAP_FAILED);
  Over large(std::span(static_cast<std::byte*>(p), bytes));
  EXPECT_EQ(error_of(EventRing::create(large, kRingLog2Max + 1)),
            bad(csr::kRingSizeLog2.addr(), kRingLog2Max + 1));
  munmap(p, bytes);
}

TEST(EventRingCreate, RefusesMemoryOfAnotherSize) {
  Quiet ring;
  EXPECT_EQ(error_of(EventRing::create(ring.dev(), kLog2 + 1)),
            bad(csr::kRingSizeLog2.addr(), kLog2 + 1));
  Quiet larger(kLog2 + 1);
  EXPECT_EQ(error_of(EventRing::create(larger.dev(), kLog2)),
            bad(csr::kRingSizeLog2.addr(), kLog2));
}

TEST(EventRingCreate, RefusesMemoryNotOn128ByteBoundaries) {
  Quiet ring(kLog2 + 1);
  for (const std::size_t shift : {std::size_t{64}, std::size_t{1}}) {
    Over dev(ring.memory().subspan(shift, std::size_t{kN} * desc::kEntryBytes));
    const auto low =
        static_cast<uint32_t>(std::bit_cast<std::uintptr_t>(ring.memory().data() + shift));
    EXPECT_EQ(error_of(EventRing::create(dev, kLog2)), bad(csr::kRingBaseLo.addr(), low)) << shift;
  }
}

TEST(EventRingCreate, TakesUpdateEveryFrom1ToNAndDefaultsToAQuarter) {
  Quiet ring;
  EXPECT_EQ(make(ring.dev()).update_every(), kN / 4);
  EXPECT_EQ(make(ring.dev(), {.update_every = 1}).update_every(), 1U);
  EXPECT_EQ(make(ring.dev(), {.update_every = kN}).update_every(), kN);
  EXPECT_EQ(error_of(EventRing::create(ring.dev(), kLog2, {.update_every = kN + 1})),
            bad(csr::kConsIdx.addr(), kN + 1));
}

// next_ready() (audit/22 R5) says what poll() is about to do, without taking the entry.
TEST(EventRing, TakesAnEntryOnlyWhenBothLinesShowThePhase) {
  for (const int first : {0, 1}) {
    Quiet ring;
    EventRing r = make(ring.dev());
    Entry e;
    EXPECT_FALSE(r.next_ready());
    EXPECT_EQ(r.poll(e), false);  // zeroed memory: phase 0, the first pass wants 1
    ring.write(0, desc::Kind::GAP, first);
    EXPECT_FALSE(r.next_ready()) << "line " << first << " alone";
    EXPECT_EQ(r.poll(e), false) << "line " << first << " alone";
    EXPECT_EQ(e.kind(), desc::Kind{0}) << "out untouched";
    ring.write(0, desc::Kind::GAP, 1 - first);
    EXPECT_TRUE(r.next_ready());
    EXPECT_TRUE(r.next_ready());  // still there: not taken
    EXPECT_EQ(r.index(), 0U);
    EXPECT_EQ(r.poll(e), true);
    EXPECT_EQ(e.kind(), desc::Kind::GAP);
    EXPECT_EQ(r.index(), 1U);
    EXPECT_FALSE(r.next_ready());
    EXPECT_EQ(r.poll(e), false);
  }
}

// On the second pass the slot still holds the first pass's entry, phase 1: only the phase tells it
// from a new one, in either line.
TEST(EventRing, FlipsThePhaseAtTheWrapAndWaitsOnTheLastPassesLines) {
  Quiet ring;
  EventRing r = make(ring.dev());
  Entry e;
  for (uint64_t k = 0; k < kRun; ++k) {
    if (k >= kN) {
      EXPECT_FALSE(r.next_ready()) << k << ": the last pass's entry";
      EXPECT_EQ(r.poll(e), false) << k << ": the last pass's entry";
      ring.write(k, desc::Kind::EOS, static_cast<int>(k % 2));
      EXPECT_FALSE(r.next_ready()) << k << ": one line of the new entry";
      EXPECT_EQ(r.poll(e), false) << k << ": one line of the new entry";
    }
    ring.write(k);
    EXPECT_TRUE(r.next_ready()) << k;
    ASSERT_EQ(r.poll(e), true) << k;
    EXPECT_EQ(e.ring_idx(), k);
  }
}

TEST(EventRing, RefusesDifferingCtrlBytesAndKeepsTheError) {
  Quiet ring;
  EventRing r = make(ring.dev());
  Entry e;
  ring.write(0);
  ASSERT_EQ(r.poll(e), true);
  Image img = image(1, kLog2, desc::Kind::EOS);
  img[kCtrl1] = std::byte{desc::kCtrlPhase | 2};  // phase right, version 2 in line 1 only
  ring.write_image(1, img);
  const Error want{.code = Error::Code::kRingCtrlMismatch, .addr = 1, .value = 0x8182};
  EXPECT_FALSE(r.error().has_value());
  EXPECT_EQ(error_of(r.poll(e)), want);
  EXPECT_EQ(r.error(), want);
  ring.write(1);  // a good entry now: the ring is not trusted any more
  EXPECT_EQ(error_of(r.poll(e)), want);
  EXPECT_EQ(r.index(), 1U);
  EXPECT_EQ(r.stats().entries, 1U);
}

TEST(EventRing, RefusesAnotherVersion) {
  Quiet ring;
  EventRing r = make(ring.dev());
  Entry e;
  Image img = image(0, kLog2, desc::Kind::EOS);
  img[kCtrl0] = img[kCtrl1] = std::byte{desc::kCtrlPhase | 2};
  ring.write_image(0, img);
  EXPECT_EQ(error_of(r.poll(e)),
            (Error{.code = Error::Code::kRingVersion, .addr = 0, .value = 0x82}));
}

TEST(EventRing, RefusesARingIdxThatIsNotTheIndex) {
  Quiet ring;
  EventRing r = make(ring.dev());
  Entry e;
  ring.write(0);
  ASSERT_EQ(r.poll(e), true);
  Image img = image(1, kLog2, desc::Kind::EOS);
  img[offsetof(desc::EosEntry, ring_idx)] = std::byte{2};
  ring.write_image(1, img);
  EXPECT_EQ(error_of(r.poll(e)), (Error{.code = Error::Code::kRingIdx, .addr = 1, .value = 2}));
}

TEST(EventRing, RefusesAKindOutside1To6) {
  for (const uint8_t kind : {uint8_t{0}, uint8_t{7}}) {
    Quiet ring;
    EventRing r = make(ring.dev());
    Entry e;
    ring.write(0, desc::Kind{kind});
    EXPECT_EQ(error_of(r.poll(e)),
              (Error{.code = Error::Code::kRingKind, .addr = 0, .value = kind}));
  }
  for (const uint8_t kind : {uint8_t{1}, uint8_t{6}}) {
    Quiet ring;
    EventRing r = make(ring.dev());
    Entry e;
    ring.write(0, desc::Kind{kind});
    EXPECT_EQ(r.poll(e), true) << int{kind};
  }
}

// CONS_IDX after every update_every entries, the index after the last one taken; nothing on a poll
// that takes nothing.
TEST(EventRing, WritesConsIdxAfterEveryUpdateEveryEntries) {
  for (const uint32_t every : {1U, 4U, 5U, kN}) {
    Ring<StrictMock<MockDevice>> ring;
    EventRing r = make(ring.dev(), {.update_every = every});
    {
      InSequence seq;
      for (uint32_t k = every; k <= kRun; k += every) {
        EXPECT_CALL(ring.dev(), csr_write32(csr::kConsIdx.addr(), k));
      }
    }
    Entry e;
    for (uint64_t k = 0; k < kRun; ++k) {
      ASSERT_EQ(r.poll(e), false);
      ring.write(k);
      ASSERT_EQ(r.poll(e), true) << every << " " << k;
    }
  }
}

// ring_idx and CONS_IDX are the low 32 bits of a 64-bit index: past 2^32 they say 0, 1, ... The
// slots hold the previous pass's entries, as in a ring that has run that far.
TEST(EventRing, CrossesTwoToThe32) {
  constexpr uint64_t kStart = (uint64_t{1} << 32) - 8;
  Ring<StrictMock<MockDevice>> ring;
  for (uint64_t k = kStart - kN; k < kStart; ++k) ring.write(k);
  EventRing r = make(ring.dev(), {.update_every = 4, .start = kStart});
  {
    InSequence seq;
    for (const uint32_t at : {0xFFFF'FFFCU, 0U, 4U, 8U}) {
      EXPECT_CALL(ring.dev(), csr_write32(csr::kConsIdx.addr(), at));
    }
  }
  Entry e;
  for (uint64_t k = kStart; k < kStart + kN; ++k) {
    ASSERT_EQ(r.poll(e), false) << k;
    ring.write(k);
    ASSERT_EQ(r.poll(e), true) << k;
    EXPECT_EQ(e.ring_idx(), static_cast<uint32_t>(k));
  }
  EXPECT_EQ(r.index(), kStart + kN);
}

TEST(EventRing, CountsEntriesByKindAndTheOverflowFlag) {
  Quiet ring;
  EventRing r = make(ring.dev());
  Entry e;
  const std::array kinds = {
      desc::Kind::ITCH,        desc::Kind::ITCH,        desc::Kind::ITCH_RAW,
      desc::Kind::GAP,         desc::Kind::EOS,         desc::Kind::ORDER_SENT,
      desc::Kind::RISK_REJECT, desc::Kind::RISK_REJECT, desc::Kind::RISK_REJECT};
  for (uint64_t k = 0; k < kinds.size(); ++k) {
    const bool flag = k == 2 || k == 5;
    ring.write(k, kinds.at(k), -1, flag ? desc::kFlag_overflow_before : 0);
    ASSERT_EQ(r.poll(e), true);
    EXPECT_EQ(e.overflow_before(), flag);
  }
  const RingStats& s = r.stats();
  EXPECT_EQ(s.entries, kinds.size());
  EXPECT_EQ(s.overflow_before, 2U);
  EXPECT_EQ(s.count(desc::Kind::ITCH), 2U);
  EXPECT_EQ(s.count(desc::Kind::ITCH_RAW), 1U);
  EXPECT_EQ(s.count(desc::Kind::GAP), 1U);
  EXPECT_EQ(s.count(desc::Kind::EOS), 1U);
  EXPECT_EQ(s.count(desc::Kind::ORDER_SENT), 1U);
  EXPECT_EQ(s.count(desc::Kind::RISK_REJECT), 3U);
}

// After a load the ring starts again at entry 0 in zeroed memory (decision 14): restart() takes it
// from there, with nothing pending for CONS_IDX, no error kept and the counts of the new run only.
TEST(EventRing, RestartStartsAgainAtEntry0AndForgetsTheRun) {
  constexpr uint64_t kFrom = uint64_t{2} * kN;  // a ring two passes on
  Ring<StrictMock<MockDevice>> ring;
  EventRing r = make(ring.dev(), {.update_every = 4, .start = kFrom});
  {
    InSequence seq;
    EXPECT_CALL(ring.dev(), csr_write32(csr::kConsIdx.addr(), kFrom + 4));
    EXPECT_CALL(ring.dev(), csr_write32(csr::kConsIdx.addr(), 4U));  // 4 after the restart, not 2
  }
  Entry e;
  for (uint64_t k = kFrom; k < kFrom + 6; ++k) {
    ring.write(k, desc::Kind::ITCH, -1, desc::kFlag_overflow_before);
    ASSERT_EQ(r.poll(e), true);
  }
  Image bad = image(kFrom + 6, kLog2, desc::Kind::EOS);
  bad[kCtrl1] = std::byte{desc::kCtrlPhase | 2};
  ring.write_image(kFrom + 6, bad);
  ASSERT_FALSE(r.poll(e).has_value());

  std::ranges::fill(ring.memory(), std::byte{0});  // the load
  r.restart();
  EXPECT_FALSE(r.error().has_value());
  EXPECT_EQ(r.index(), 0U);
  EXPECT_EQ(r.stats().entries, 0U);
  EXPECT_EQ(r.stats().overflow_before, 0U);
  EXPECT_EQ(r.stats().count(desc::Kind::ITCH), 0U);
  EXPECT_EQ(r.poll(e), false);
  for (uint64_t k = 0; k < 4; ++k) {
    ring.write(k, desc::Kind::GAP);
    ASSERT_EQ(r.poll(e), true) << k;
    EXPECT_EQ(e.ring_idx(), k);
  }
  EXPECT_EQ(r.stats().entries, 4U);
  EXPECT_EQ(r.stats().count(desc::Kind::GAP), 4U);
  EXPECT_EQ(r.stats().count(desc::Kind::ITCH), 0U);
  EXPECT_EQ(r.stats().overflow_before, 0U);
}

TEST(EventRingEntry, ReadsTheCommonFieldsAndCastsToItsKind) {
  Quiet ring;
  EventRing r = make(ring.dev());
  desc::GapEntry g{};
  g.seq = 0x0102'0304'0506'0708;
  g.first_seq = 0x1111'2222'3333'4444;
  g.gap = 77;
  g.kind = static_cast<uint8_t>(desc::Kind::GAP);
  g.flags = desc::kFlag_overflow_before;
  g.cfg_epoch = 0xA5;
  g.ctrl0 = g.ctrl1 = desc::kVersion | desc::kCtrlPhase;
  ring.write_image(0, std::bit_cast<Image>(g));
  Entry e;
  ASSERT_EQ(r.poll(e), true);
  EXPECT_EQ(e.kind(), desc::Kind::GAP);
  EXPECT_EQ(e.flags(), desc::kFlag_overflow_before);
  EXPECT_TRUE(e.overflow_before());
  EXPECT_EQ(e.cfg_epoch(), 0xA5);
  EXPECT_EQ(e.ring_idx(), 0U);
  const auto back = e.as<desc::GapEntry>();
  EXPECT_EQ(back.seq, g.seq);
  EXPECT_EQ(back.first_seq, g.first_seq);
  EXPECT_EQ(back.gap, g.gap);
  EXPECT_EQ(std::bit_cast<Image>(back), std::bit_cast<Image>(g));
  EXPECT_TRUE(std::ranges::equal(e.bytes(), std::bit_cast<Image>(g)));
}

// as<T>() takes the six entry structs only (decision 12).
template <class T>
concept Castable = requires(const Entry& e) { e.template as<T>(); };
static_assert(Castable<desc::ItchEntry> && Castable<desc::ItchRawEntry> &&
              Castable<desc::GapEntry> && Castable<desc::EosEntry> &&
              Castable<desc::OrderSentEntry> && Castable<desc::RiskRejectEntry>);
static_assert(!Castable<Image>, "as<T>() takes only entry structs");

TEST(EventRingError, NamesTheEntryNotARegister) {
  const std::string s = to_string(Error{.code = Error::Code::kRingIdx, .addr = 7, .value = 9});
  EXPECT_THAT(s, testing::HasSubstr("ring_idx"));
  EXPECT_THAT(s, testing::HasSubstr("entry 7"));
  EXPECT_THAT(s, testing::HasSubstr("read 0x9"));
  EXPECT_THAT(s, testing::Not(testing::HasSubstr("register")));
  for (const auto c :
       {Error::Code::kRingCtrlMismatch, Error::Code::kRingVersion, Error::Code::kRingKind}) {
    EXPECT_THAT(to_string(Error{.code = c, .addr = 3, .value = 1}), testing::HasSubstr("entry 3"));
  }
}

}  // namespace
}  // namespace hft

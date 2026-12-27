// hft::EventRing while another thread writes the ring (audit/25 S2, the open point D4 of audit/21):
// the writer stands in for the core's DMA. It writes an entry's two 64-byte lines in either order,
// each line's ctrl byte last with a release store, and reuses a slot only after CONS_IDX passed it.
// Every byte of an entry except the two ctrl bytes depends on its index, so a copy taken before
// both lines were in, or after the slot was given back, shows as a wrong entry; ThreadSanitizer
// (`just cpp-tsan`) reports the race itself. On a board PCIe takes the release stores' place: what
// EventRing assumes of it is in hft/event_ring.hpp.
#include "hft/event_ring.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ostream>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

#include "gen/event_desc.h"
#include "hft/config.hpp"
#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/error.hpp"
#include "hft/ring_region.hpp"
#include "until.hpp"

namespace hft {
namespace {

using Image = std::array<std::byte, desc::kEntryBytes>;

constexpr std::size_t kLine = desc::kLineBytes;
constexpr std::size_t kCtrl0 = offsetof(desc::EosEntry, ctrl0);
constexpr std::size_t kCtrl1 = offsetof(desc::EosEntry, ctrl1);
constexpr unsigned kLog2 = kRingLog2Min;
constexpr uint64_t kN = uint64_t{1} << kLog2;
constexpr uint64_t kEntries = 200'000;

// Entry k as the core stamps it, the other bytes filled from k.
Image image(uint64_t k) {
  Image img{};
  for (std::size_t i = 0; i < img.size(); ++i) img[i] = static_cast<std::byte>((k * 31) + i);
  const auto idx = static_cast<uint32_t>(k);
  std::memcpy(img.data() + offsetof(desc::EosEntry, ring_idx), &idx, sizeof idx);
  img[offsetof(desc::EosEntry, kind)] = static_cast<std::byte>((k % 6) + 1);
  const bool phase = ((k >> kLog2) & 1U) == 0;
  img[kCtrl0] = img[kCtrl1] =
      static_cast<std::byte>(desc::kVersion | (phase ? desc::kCtrlPhase : uint8_t{0}));
  return img;
}

// The ring memory, and CONS_IDX as the only thing the two threads share besides it.
class RingDevice final : public Device {
 public:
  RingDevice(RingRegion region, uint64_t start)
      : region_(std::move(region)), cons_(static_cast<uint32_t>(start)) {}
  void csr_write32(uint32_t addr, uint32_t value) override {
    if (addr == csr::kConsIdx.addr()) cons_.store(value, std::memory_order_release);
  }
  uint32_t csr_read32(uint32_t /*addr*/) override { return 0; }
  std::span<std::byte> event_ring_memory() override { return region_.bytes(); }
  [[nodiscard]] uint64_t ring_iova() const override { return 0; }

  // The writer thread. Entry k's slot is free once fewer than N entries before it are unread.
  [[nodiscard]] bool room(uint64_t k) const {
    return static_cast<uint32_t>(k) - cons_.load(std::memory_order_acquire) < kN;
  }
  void write_line(uint64_t k, const Image& img, std::size_t line) {
    std::byte* const to = region_.bytes().data() + ((k % kN) * desc::kEntryBytes) + (line * kLine);
    const std::byte* const from = img.data() + (line * kLine);
    std::memcpy(to, from, kLine - 1);  // the ctrl byte is a line's last
    std::atomic_ref<std::byte>(to[kLine - 1]).store(from[kLine - 1], std::memory_order_release);
  }

 private:
  static_assert(kCtrl0 == kLine - 1 && kCtrl1 == (2 * kLine) - 1);

  RingRegion region_;
  std::atomic<uint32_t> cons_;
};

struct Case {
  const char* name;
  uint32_t update_every;
  uint64_t start;
  bool pause;  // the writer lets the reader run between an entry's two lines

  friend void PrintTo(const Case& c, std::ostream* os) { *os << c.name; }
};

class EventRingThreads : public testing::TestWithParam<Case> {};

TEST_P(EventRingThreads, TakesEveryEntryWhole) {
  const Case& c = GetParam();
  auto region = RingRegion::create(kLog2);
  ASSERT_TRUE(region) << to_string(region.error());
  // The slots as the pass before `start` left them: ctrl bytes with the other phase.
  if (c.start != 0) {
    for (uint64_t k = c.start - kN; k < c.start; ++k) {
      std::ranges::copy(image(k), region->bytes().begin() +
                                      static_cast<std::ptrdiff_t>((k % kN) * desc::kEntryBytes));
    }
  }
  RingDevice dev(std::move(*region), c.start);
  auto ring = EventRing::create(dev, kLog2, {.update_every = c.update_every, .start = c.start});
  ASSERT_TRUE(ring) << to_string(ring.error());

  const uint64_t end = c.start + kEntries;
  std::jthread writer([&](const std::stop_token& stop) {
    for (uint64_t k = c.start; k < end; ++k) {
      const Image img = image(k);
      while (!dev.room(k)) {
        if (stop.stop_requested()) return;  // the reader gave up
        std::this_thread::yield();
      }
      const std::size_t first = (k / 3) % 2;  // both orders, in every slot
      dev.write_line(k, img, first);
      if (c.pause) std::this_thread::yield();
      dev.write_line(k, img, 1 - first);
    }
  });

  Entry entry;
  uint64_t wrong = 0;
  for (uint64_t k = c.start; k < end; ++k) {
    Result<bool> got = false;
    ASSERT_TRUE(until([&] {
      got = ring->poll(entry);
      return !got || *got;
    })) << "entry "
        << k << " never came";
    ASSERT_TRUE(got) << "entry " << k << ": " << to_string(got.error());
    if (!std::ranges::equal(entry.bytes(), image(k))) ++wrong;
  }
  writer.join();
  EXPECT_EQ(wrong, 0U);
  const auto more = ring->poll(entry);
  ASSERT_TRUE(more) << to_string(more.error());
  EXPECT_FALSE(*more);
  EXPECT_EQ(ring->index(), end);
}

// CONS_IDX after every entry (the slots given back one by one), after a quarter of the ring (the
// default) and after the whole ring (the writer waits for a full pass); and indices across 2^32.
INSTANTIATE_TEST_SUITE_P(
    Intervals, EventRingThreads,
    testing::Values(Case{"Every1", 1, 0, false}, Case{"Quarter", 0, 0, false},
                    Case{"WholeRing", kN, 0, false}, Case{"TornEntries", 1, 0, true},
                    Case{"Past32Bits", 1, (uint64_t{1} << 32U) - (kN * 4), false}),
    [](const auto& info) { return std::string(info.param.name); });

}  // namespace
}  // namespace hft

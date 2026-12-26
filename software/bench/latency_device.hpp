// The latency program's device (audit/25 S7): a second thread writes the ring's entries in the
// place of the core's DMA, and never past CONS_IDX. Other register writes go nowhere; every read
// answers the same value.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>

#include "gen/event_desc.h"
#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/event_ring.hpp"
#include "hft/ring_region.hpp"
#include "hft/spsc_queue.hpp"
#include "loop_fixture.hpp"

namespace hft::bench {

class LatencyDevice final : public Device {
 public:
  LatencyDevice(RingRegion region, unsigned log2, uint32_t read_value)
      : region_(std::move(region)), log2_(log2), read_value_(read_value) {}

  // ---- the reader's thread ----
  void csr_write32(uint32_t addr, uint32_t value) override {
    if (addr == csr::kConsIdx.addr()) cons_.store(value, std::memory_order_release);
  }
  uint32_t csr_read32(uint32_t /*addr*/) override { return read_value_; }
  std::span<std::byte> event_ring_memory() override { return region_.bytes(); }
  [[nodiscard]] uint64_t ring_iova() const override { return 0; }

  // ---- the writer's thread ----
  // Whether the ring has a free slot; the core would drop the entry without one.
  [[nodiscard]] bool room() const {
    return next_ - cons_.load(std::memory_order_acquire) < uint32_t{1} << log2_;
  }
  void write(const Entry& entry) {
    constexpr std::size_t kCtrl0 = offsetof(desc::EosEntry, ctrl0);
    constexpr std::size_t kCtrl1 = offsetof(desc::EosEntry, ctrl1);
    const desc::EosEntry e = stamped(entry, next_, log2_);
    std::byte* const to =
        region_.bytes().data() + (std::size_t{next_ & ((1U << log2_) - 1)} * desc::kEntryBytes);
    // Each line's control byte last, so the reader sees the line whole.
    const auto* const from = reinterpret_cast<const std::byte*>(&e);
    std::memcpy(to, from, kCtrl0);
    std::memcpy(to + kCtrl0 + 1, from + kCtrl0 + 1, kCtrl1 - kCtrl0 - 1);
    std::atomic_ref<std::byte>(to[kCtrl0]).store(from[kCtrl0], std::memory_order_release);
    std::atomic_ref<std::byte>(to[kCtrl1]).store(from[kCtrl1], std::memory_order_release);
    ++next_;
  }

  // ---- while no thread uses it ----
  void clear() {
    std::memset(region_.bytes().data(), 0, region_.bytes().size());
    next_ = 0;
    cons_.store(0);
  }

  // Any thread: the CONS_IDX last written.
  [[nodiscard]] uint32_t consumed() const { return cons_.load(std::memory_order_acquire); }

 private:
  RingRegion region_;
  unsigned log2_;
  uint32_t read_value_;
  alignas(kNoSharing) std::atomic<uint32_t> cons_{0};  // the reader's
  alignas(kNoSharing) uint32_t next_ = 0;              // the writer's
};

}  // namespace hft::bench

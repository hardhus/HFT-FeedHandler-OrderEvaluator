// The benchmarks' device (audit/21 S5, audit/22 S8): the ring in a RingRegion (4 KiB aligned, as on
// a board); CSR accesses only counted, every read answers the same value. No GoogleMock: the
// numbers are the library's, not the mock's. The library reaches it through a Device* from another
// translation unit, so the register accesses stay virtual calls, as in the application.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

#include "hft/device.hpp"
#include "hft/ring_region.hpp"

namespace hft::bench {

class BenchDevice final : public Device {
 public:
  explicit BenchDevice(RingRegion region, uint32_t read_value = 0)
      : region_(std::move(region)), read_value_(read_value) {}
  void csr_write32(uint32_t /*addr*/, uint32_t /*value*/) override { ++writes_; }
  uint32_t csr_read32(uint32_t /*addr*/) override {
    ++reads_;
    return read_value_;
  }
  std::span<std::byte> event_ring_memory() override { return region_.bytes(); }
  [[nodiscard]] uint64_t ring_iova() const override { return 0; }
  [[nodiscard]] uint64_t writes() const { return writes_; }
  [[nodiscard]] uint64_t reads() const { return reads_; }

 private:
  RingRegion region_;
  uint32_t read_value_;
  uint64_t writes_ = 0;
  uint64_t reads_ = 0;
};

}  // namespace hft::bench

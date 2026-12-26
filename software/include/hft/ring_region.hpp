// hft::RingRegion (audit/21 S1, decision 1): host memory for the event ring, 2^size_log2 entries of
// 128 bytes. Anonymous mmap: zeroed, aligned to the page (4 KiB or more; host rule 1 asks 4 KiB),
// and every page faulted in at creation (MAP_POPULATE), so the ring's first pass takes no page
// fault. The test devices (ReplayDevice, SimDevice) and the benchmarks hold their ring here, so
// entries sit on cache lines as they will on a board. Normal pages: the ring is read in
// order, so huge ones are not expected to help it (audit/25 B2); the book's tables have them
// (hft/pages.hpp).
#pragma once

#include <cstddef>
#include <span>

#include "hft/error.hpp"

namespace hft {

class RingRegion {
 public:
  // kBadConfig (RING_SIZE_LOG2, size_log2) outside kRingLog2Min..kRingLog2Max; kRingMemory (errno)
  // if the mapping fails.
  static Result<RingRegion> create(unsigned size_log2);

  RingRegion() = default;  // empty, as a moved-from region
  RingRegion(RingRegion&& other) noexcept;
  RingRegion& operator=(RingRegion&& other) noexcept;
  RingRegion(const RingRegion&) = delete;
  RingRegion& operator=(const RingRegion&) = delete;
  ~RingRegion();

  [[nodiscard]] std::span<std::byte> bytes() { return {data_, size_}; }

 private:
  RingRegion(std::byte* data, std::size_t size) : data_(data), size_(size) {}
  void unmap();

  std::byte* data_ = nullptr;
  std::size_t size_ = 0;  // the ring's bytes; mmap and munmap take whole pages
};

}  // namespace hft

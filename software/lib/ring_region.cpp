// hft::RingRegion: see hft/ring_region.hpp.
#include "hft/ring_region.hpp"

#include <sys/mman.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <utility>

#include "gen/event_desc.h"
#include "hft/config.hpp"
#include "hft/csr.hpp"
#include "hft/error.hpp"

namespace hft {

Result<RingRegion> RingRegion::create(unsigned size_log2) {
  if (size_log2 < kRingLog2Min || size_log2 > kRingLog2Max) {
    return std::unexpected(Error{
        .code = Error::Code::kBadConfig, .addr = csr::kRingSizeLog2.addr(), .value = size_log2});
  }
  const std::size_t size = desc::kEntryBytes << size_log2;
  void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE,
                 -1, 0);
  if (p == MAP_FAILED) {
    return std::unexpected(
        Error{.code = Error::Code::kRingMemory, .addr = 0, .value = static_cast<uint32_t>(errno)});
  }
  return RingRegion(static_cast<std::byte*>(p), size);
}

RingRegion::RingRegion(RingRegion&& other) noexcept
    : data_(std::exchange(other.data_, nullptr)), size_(std::exchange(other.size_, 0)) {}

RingRegion& RingRegion::operator=(RingRegion&& other) noexcept {
  if (this != &other) {
    unmap();
    data_ = std::exchange(other.data_, nullptr);
    size_ = std::exchange(other.size_, 0);
  }
  return *this;
}

RingRegion::~RingRegion() { unmap(); }

void RingRegion::unmap() {
  if (data_ != nullptr) munmap(data_, size_);
  data_ = nullptr;
  size_ = 0;
}

}  // namespace hft

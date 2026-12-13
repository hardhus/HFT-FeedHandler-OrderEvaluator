// hft::csr: see hft/csr.hpp.
#include "hft/csr.hpp"

#include <cstdint>
#include <expected>

#include "hft/device.hpp"
#include "hft/error.hpp"

namespace hft::csr::detail {

Result<uint32_t> poll(Device& dev, uint32_t addr, uint32_t mask, uint32_t want, unsigned reads) {
  uint32_t value = 0;
  for (unsigned i = 0; i < reads || i == 0; ++i) {
    value = dev.csr_read32(addr);
    if ((value & mask) == want) return value;
  }
  return std::unexpected(Error{.code = Error::Code::kTimeout, .addr = addr, .value = value});
}

Result<uint64_t> read_live(Device& dev, uint32_t lo, uint32_t hi, unsigned rounds) {
  uint32_t last = 0;
  for (unsigned i = 0; i < rounds || i == 0; ++i) {
    const uint32_t first = dev.csr_read32(hi);
    const uint64_t low = dev.csr_read32(lo);
    last = dev.csr_read32(hi);
    if (last == first) return uint64_t{last} << 32 | low;
  }
  return std::unexpected(Error{.code = Error::Code::kTornCounter, .addr = lo, .value = last});
}

}  // namespace hft::csr::detail

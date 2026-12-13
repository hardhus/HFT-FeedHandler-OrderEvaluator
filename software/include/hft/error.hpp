// hft::Error: what the host library returns instead of throwing (audit/17 section 4, audit/20
// decision 3). A small value: no allocation, copied freely, so it can travel in a std::expected on
// any path. to_string is for the slow path and tests only.
#pragma once

#include <cstdint>
#include <expected>
#include <string>

#include "hft/features.hpp"

namespace hft {

struct Error {
  enum class Code : uint8_t {
    kTimeout,      // a register never read the value waited for (addr, the last value read)
    kTornCounter,  // a live 64-bit counter's two HI reads kept differing (addr of LO, the last HI)
    kBadConfig,    // a Config value the register cannot take (addr of the register, the value)
  };

  Code code;
  uint32_t addr;   // the register's byte address in the map
  uint32_t value;  // the value read that ended the operation

  friend bool operator==(const Error&, const Error&) = default;
};

template <class T>
using Result = std::expected<T, Error>;

std::string to_string(const Error& e);

}  // namespace hft

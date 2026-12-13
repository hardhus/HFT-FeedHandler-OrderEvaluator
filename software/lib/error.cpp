// hft::Error: see hft/error.hpp.
#include "hft/error.hpp"

#include <format>
#include <string>
#include <utility>

namespace hft {

std::string to_string(const Error& e) {
  const char* what = "?";
  switch (e.code) {
    case Error::Code::kTimeout:
      what = "timeout waiting for a register";
      break;
    case Error::Code::kTornCounter:
      what = "live counter kept changing between its HI reads";
      break;
    case Error::Code::kBadConfig:
      what = "configuration value the register cannot take";
      break;
    case Error::Code::kBadId:
      what = "not the HFT core (ID)";
      break;
    case Error::Code::kBadVersion:
      what = "core version not supported";
      break;
    case Error::Code::kRingEnableRefused:
      what = "ring enable refused";
      break;
    case Error::Code::kRuleRefused:
      what = "rule refused (static error)";
      break;
    case Error::Code::kTxRefused:
      what = "TX configuration refused";
      break;
    case Error::Code::kUserrefIgnored:
      what = "next UserRefNum ignored";
      break;
    case Error::Code::kResetDuringLoad:
      what = "the core was reset during every load";
      break;
  }
  return std::format("{} (register 0x{:04x}, read 0x{:08x}, code {})", what, e.addr, e.value,
                     std::to_underlying(e.code));
}

}  // namespace hft

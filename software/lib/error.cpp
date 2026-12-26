// hft::Error: see hft/error.hpp.
#include "hft/error.hpp"

#include <cstdint>
#include <format>
#include <string>
#include <system_error>
#include <utility>

namespace hft {

namespace {

std::string ring_entry(const char* what, const Error& e) {
  return std::format("{} (entry {}, read 0x{:x}, code {})", what, e.addr, e.value,
                     std::to_underlying(e.code));
}

// kBadCapacity's and kNoMemory's addr: which of the book's capacities.
const char* capacity_of(uint32_t addr) {
  switch (addr) {
    case 0:
      return "orders";
    case 1:
      return "levels";
    default:
      return "?";
  }
}

}  // namespace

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
    case Error::Code::kNoOrderPath:
      what = "order path command without an order path";
      break;
    case Error::Code::kPathOpen:
      what = "TX configuration change while the order path is open";
      break;
    case Error::Code::kMailboxFull:
      what = "mailbox full";
      break;
    case Error::Code::kOrderTableFull:
      what = "order slot still held by a pending order";
      break;
    case Error::Code::kRingWriteError:
      what = "ring entry write failed (BRESP)";
      break;
    case Error::Code::kNotCaughtUp:
      what = "the consumer has not read the ring to the index it must reach";
      break;
    case Error::Code::kUserrefStale:
      what = "order path not opened: no fresh UserRefNum since the reset";
      break;
    case Error::Code::kEmergencyKilled:
      what = "stopped by the emergency kill; start the process again";
      break;
    case Error::Code::kUserrefExhausted:
      what = "no safe UserRefNum left after the reset";
      break;
    case Error::Code::kRingMemory:
      return std::format("ring memory could not be mapped (errno {}: {}, code {})", e.value,
                         std::generic_category().message(static_cast<int>(e.value)),
                         std::to_underlying(e.code));
    case Error::Code::kRingCtrlMismatch:
      return ring_entry("ring entry's two ctrl bytes differ", e);
    case Error::Code::kRingVersion:
      return ring_entry("ring entry of an unknown format version", e);
    case Error::Code::kRingIdx:
      return ring_entry("ring entry's ring_idx is not its index", e);
    case Error::Code::kRingKind:
      return ring_entry("ring entry of an unknown kind", e);
    case Error::Code::kUnknownOrder:
      return ring_entry("order entry of no pending order", e);
    case Error::Code::kLostUnflagged:
      return ring_entry("order lost without an overflow_before", e);
    case Error::Code::kItchEntry:
      return ring_entry("ITCH entry whose kind, class and type do not go together", e);
    case Error::Code::kBadCapacity:
      return std::format("capacity {} out of range ({}, code {})", e.value, capacity_of(e.addr),
                         std::to_underlying(e.code));
    case Error::Code::kNoMemory:
      return std::format("{} MiB could not be allocated ({}, code {})", e.value,
                         capacity_of(e.addr), std::to_underlying(e.code));
    case Error::Code::kNoHugePages:
      return std::format("no huge pages (errno {}: {}; {}, code {})", e.value,
                         std::generic_category().message(static_cast<int>(e.value)),
                         capacity_of(e.addr), std::to_underlying(e.code));
    case Error::Code::kBookCapacity:
      return std::format("add did not fit the book (entry {}, locate {}, code {})", e.addr, e.value,
                         std::to_underlying(e.code));
    case Error::Code::kStrategyConfig:
      return std::format("strategy configuration out of range (field {}, value {}, code {})",
                         e.addr, e.value, std::to_underlying(e.code));
    case Error::Code::kStrategyOrder:
      return std::format("order its strategy could not have sent (rule {}, {} shares, code {})",
                         e.addr, e.value, std::to_underlying(e.code));
    case Error::Code::kThreadSetup:
      return std::format(
          "the hot thread could not be set up (step {}, errno {}: {}, code {})", e.addr, e.value,
          std::generic_category().message(static_cast<int>(e.value)), std::to_underlying(e.code));
    case Error::Code::kRuleArmed:
      return std::format("reconciled while the rule may be armed (rule {}, code {})", e.addr,
                         std::to_underlying(e.code));
  }
  return std::format("{} (register 0x{:04x}, read 0x{:08x}, code {})", what, e.addr, e.value,
                     std::to_underlying(e.code));
}

}  // namespace hft

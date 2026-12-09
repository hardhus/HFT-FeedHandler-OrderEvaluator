// A ReplayDevice scenario as a list of steps (audit/19 S4). The text reader (read_script) is one
// loader of it; the device plays the steps and never sees the file, so another loader (a binary one
// for large data, audit/18 C4) can be added without touching the device. The format is documented
// in firmware/tb/common/replay_vectors.py, which writes it. Test-side code: errors are exceptions
// naming the line (audit/19 B3).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <istream>
#include <variant>
#include <vector>

#include "gen/event_desc.h"
#include "vectors.hpp"

namespace hft::replay {

inline constexpr std::size_t kEntryBytes = desc::kEntryBytes;
using Entry = std::array<std::byte, kEntryBytes>;

// The host's next CSR write (CONS_IDX excepted: it is free).
struct CsrWrite {
  uint32_t addr;
  uint32_t value;
};

// The host's next CSR read and its answer.
struct CsrRead {
  uint32_t addr;
  uint32_t value;
};

// The next ring entry, unstamped. torn: kNone writes it whole; otherwise the line named is written
// first and the other one on the next poll (PCIe does not order the two lines of one burst in host
// memory).
struct RingWrite {
  enum class Torn : uint8_t { kNone, kLine0First, kLine1First };
  Entry entry;
  Torn torn;
};

struct Step {
  std::size_t line;  // in the source, for errors
  std::variant<CsrWrite, CsrRead, RingWrite> action;
};

struct Script {
  uint64_t ring_iova = 0;
  std::size_t ring_bytes = 0;
  std::vector<Step> steps;
  // The stamped entries in ring order, for the tests; the device does not use them.
  std::vector<Entry> expect_ring;
};

// A RING_CTRL write that sets enable (a write of 0 is a disable).
bool is_ring_enable(uint32_t addr, uint32_t value);

// Reads the text format. The memory line is checked here (host rule 1 of the ring contract): 4 KiB
// aligned, a power of two of entries in 2^4..2^20. A ring entry must come unstamped (ring_idx and
// both ctrl bytes 0). One ring run per script: at most one enable write, and ring entries only
// after it (no disable and re-enable).
Script read_script(std::istream& in);

}  // namespace hft::replay

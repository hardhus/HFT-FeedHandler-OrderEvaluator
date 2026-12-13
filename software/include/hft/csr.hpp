// hft::csr: typed access to the register map (audit/17 section 2 layer 2, audit/20 decision 2).
// Addresses come from the generated header's structs (offsetof) and fields from its masks, so the
// map has one source, firmware/rdl/hft_csr.rdl. What is written here by hand is only which
// registers the library uses and their access: a read-only register cannot be written and a
// write-only one cannot be read (they do not compile). test_csr_map.py checks every access against
// the RDL and every counter's kind (live or snapshot) against the generated header.
//
// A register is added with its first user.
#pragma once

#include <cstddef>
#include <cstdint>

#include "gen/hft_csr.h"
#include "hft/device.hpp"
#include "hft/error.hpp"

namespace hft::csr {

enum class Access : uint8_t { kRead, kWrite, kReadWrite };

template <uint32_t Addr, Access A>
struct Reg {
  static constexpr uint32_t kAddr = Addr;
  static constexpr Access kAccess = A;
  [[nodiscard]] constexpr uint32_t addr() const { return Addr; }
};

template <class R>
concept Readable = R::kAccess != Access::kWrite;
template <class R>
concept Writable = R::kAccess != Access::kRead;

// A field of a register, from the generated mask (_bm) and bit position (_bp).
template <uint32_t Mask, unsigned Pos>
struct Field {
  static constexpr uint32_t kMask = Mask;
  static constexpr uint32_t kMax = Mask >> Pos;  // the largest value it holds
  static constexpr uint32_t get(uint32_t reg) { return (reg & Mask) >> Pos; }
  static constexpr uint32_t put(uint32_t value) { return (value << Pos) & Mask; }
  static constexpr bool fits(uint64_t value) { return value <= kMax; }
};

// A 64-bit counter in a LO/HI pair. A snapshot counter changes only when a snapshot lands, so its
// two halves are read once each; a live one counts while it is read: HI, LO, HI, again if the two
// HI differ (core README Host rules 5, RISC-V's rdcycleh loop).
template <uint32_t Lo>
struct Counter64 {
  static constexpr uint32_t kLo = Lo;
  static constexpr uint32_t kHi = Lo + 4;
};
template <uint32_t Lo>
struct LiveCounter64 {
  static constexpr uint32_t kLo = Lo;
  static constexpr uint32_t kHi = Lo + 4;
};

constexpr uint32_t at(std::size_t offset) { return static_cast<uint32_t>(offset); }

// GLOBAL
inline constexpr Reg<at(offsetof(hft_csr_t, GLOBAL.ID)), Access::kRead> kId{};
inline constexpr Reg<at(offsetof(hft_csr_t, GLOBAL.VERSION)), Access::kRead> kVersion{};
inline constexpr Reg<at(offsetof(hft_csr_t, GLOBAL.RESET_SEEN)), Access::kReadWrite> kResetSeen{};
inline constexpr Counter64<at(offsetof(hft_csr_t, GLOBAL.TS_SNAPSHOT))> kTsSnapshot{};

// NET
inline constexpr Reg<at(offsetof(hft_csr_t, NET.NET_COMMIT)), Access::kWrite> kNetCommit{};
inline constexpr Reg<at(offsetof(hft_csr_t, NET.NET_STATUS)), Access::kRead> kNetStatus{};
using NetCommitBusy =
    Field<HFT_CSR__NET__NET_STATUS__COMMIT_BUSY_bm, HFT_CSR__NET__NET_STATUS__COMMIT_BUSY_bp>;
inline constexpr Reg<at(offsetof(hft_csr_t, NET.LOCAL_MAC_HI)), Access::kReadWrite> kLocalMacHi{};
using LocalMacHi = Field<HFT_CSR__NET__LOCAL_MAC_HI__MAC_bm, HFT_CSR__NET__LOCAL_MAC_HI__MAC_bp>;

// ITCH
inline constexpr Reg<at(offsetof(hft_csr_t, ITCH.ITCH_CTRL)), Access::kReadWrite> kItchCtrl{};
using ItchClassEn =
    Field<HFT_CSR__ITCH__ITCH_CTRL__CLASS_EN_bm, HFT_CSR__ITCH__ITCH_CTRL__CLASS_EN_bp>;
using ItchClassFilter =
    Field<HFT_CSR__ITCH__ITCH_CTRL__CLASS_FILTER_bm, HFT_CSR__ITCH__ITCH_CTRL__CLASS_FILTER_bp>;

// RING
inline constexpr Reg<at(offsetof(hft_csr_t, RING.RING_SIZE_LOG2)), Access::kReadWrite>
    kRingSizeLog2{};
inline constexpr LiveCounter64<at(offsetof(hft_csr_t, RING.RING_WRITTEN))> kRingWritten{};
inline constexpr LiveCounter64<at(offsetof(hft_csr_t, RING.RING_BRESP_ERR))> kRingBrespErr{};

// STRATEGY
inline constexpr Reg<at(offsetof(hft_csr_t, STRATEGY.RULE_CTRL)), Access::kReadWrite> kRuleCtrl{};
using RuleMsgMask =
    Field<HFT_CSR__STRATEGY__RULE_CTRL__MSG_MASK_bm, HFT_CSR__STRATEGY__RULE_CTRL__MSG_MASK_bp>;
using RuleSideMatch =
    Field<HFT_CSR__STRATEGY__RULE_CTRL__SIDE_MATCH_bm, HFT_CSR__STRATEGY__RULE_CTRL__SIDE_MATCH_bp>;
using RuleActionSide = Field<HFT_CSR__STRATEGY__RULE_CTRL__ACTION_SIDE_bm,
                             HFT_CSR__STRATEGY__RULE_CTRL__ACTION_SIDE_bp>;
using RuleSelIdx = Field<HFT_CSR__STRATEGY__RULE_SEL__IDX_bm, HFT_CSR__STRATEGY__RULE_SEL__IDX_bp>;

// TX
inline constexpr Reg<at(offsetof(hft_csr_t, TX.TX_USERREF_NEXT)), Access::kWrite> kTxUserrefNext{};
inline constexpr LiveCounter64<at(offsetof(hft_csr_t, TX.MBOX_DROP))> kMboxDrop{};

// How long the library waits: reads, not time (a simulated device advances with each read, a real
// one with the clock; audit/20 decision 7). Both are at least 1.
struct Limits {
  unsigned poll_reads = 100'000;  // reads of a register waited for
  unsigned counter_reads = 4;     // HI, LO, HI rounds of a live counter
};

template <Writable R>
void write(Device& dev, R /*reg*/, uint32_t value) {
  dev.csr_write32(R::kAddr, value);
}

template <Readable R>
uint32_t read(Device& dev, R /*reg*/) {
  return dev.csr_read32(R::kAddr);
}

namespace detail {
Result<uint32_t> poll(Device& dev, uint32_t addr, uint32_t mask, uint32_t want, unsigned reads);
Result<uint64_t> read_live(Device& dev, uint32_t lo, uint32_t hi, unsigned rounds);
}  // namespace detail

// Reads `reg` until (value & mask) == want and returns that value; kTimeout after
// limits.poll_reads reads.
template <Readable R>
Result<uint32_t> poll(Device& dev, R /*reg*/, uint32_t mask, uint32_t want, const Limits& limits) {
  return detail::poll(dev, R::kAddr, mask, want, limits.poll_reads);
}

template <uint32_t Lo>
uint64_t read(Device& dev, Counter64<Lo> /*counter*/) {
  const uint64_t lo = dev.csr_read32(Counter64<Lo>::kLo);
  const uint64_t hi = dev.csr_read32(Counter64<Lo>::kHi);
  return hi << 32 | lo;
}

// kTornCounter after limits.counter_reads rounds whose two HI differ.
template <uint32_t Lo>
Result<uint64_t> read(Device& dev, LiveCounter64<Lo> /*counter*/, const Limits& limits) {
  return detail::read_live(dev, LiveCounter64<Lo>::kLo, LiveCounter64<Lo>::kHi,
                           limits.counter_reads);
}

}  // namespace hft::csr

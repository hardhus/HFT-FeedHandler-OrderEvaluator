// hft::replay::read_script: see replay_script.hpp.
#include "replay_script.hpp"

#include <algorithm>
#include <bit>
#include <string>

#include "gen/hft_csr.h"

namespace hft::replay {

namespace {

using vectors::Error;

constexpr uint32_t kRingCtrl = offsetof(hft_csr_t, RING.RING_CTRL);
constexpr uint64_t kRingAlign = 4096;
constexpr std::size_t kMinEntries = std::size_t{1} << 4;  // RING_SIZE_LOG2 4..20
constexpr std::size_t kMaxEntries = std::size_t{1} << 20;

void want_args(const vectors::Line& l, std::size_t n) {
  if (l.words.size() != n + 1) {
    throw Error(l.words[0] + " takes " + std::to_string(n) + " argument" + (n == 1 ? "" : "s"));
  }
}

uint32_t u32(const std::string& word) {
  const uint64_t v = vectors::parse_hex(word);
  if (v > UINT32_MAX) throw Error("'" + word + "' wider than 32 bits");
  return static_cast<uint32_t>(v);
}

Entry entry(const std::string& word) {
  const auto bytes = vectors::parse_bytes(word);
  if (bytes.size() != kEntryBytes) {
    throw Error("an entry is " + std::to_string(kEntryBytes) + " bytes, not " +
                std::to_string(bytes.size()));
  }
  Entry e;
  std::ranges::transform(bytes, e.begin(), [](uint8_t b) { return std::byte{b}; });
  return e;
}

// ReplayDevice stamps ring_idx and the ctrl bytes; a value there means a stamped entry was given by
// mistake.
void check_unstamped(const Entry& e) {
  const auto idx = offsetof(hft::desc::EosEntry, ring_idx);
  const bool idx_zero = std::all_of(e.begin() + idx, e.begin() + idx + sizeof(uint32_t),
                                    [](std::byte b) { return b == std::byte{0}; });
  if (!idx_zero || e[offsetof(hft::desc::EosEntry, ctrl0)] != std::byte{0} ||
      e[offsetof(hft::desc::EosEntry, ctrl1)] != std::byte{0}) {
    throw Error("a ring entry must be unstamped (ring_idx and ctrl bytes 0)");
  }
}

RingWrite ring_write(const vectors::Line& l) {
  if (l.words.size() != 2 && l.words.size() != 4) throw Error("ring takes <entry> [torn <0|1>]");
  RingWrite w{entry(l.words[1]), RingWrite::Torn::kNone};
  if (l.words.size() == 4) {
    if (l.words[2] != "torn" || (l.words[3] != "0" && l.words[3] != "1")) {
      throw Error("ring takes <entry> [torn <0|1>]");
    }
    w.torn = l.words[3] == "0" ? RingWrite::Torn::kLine0First : RingWrite::Torn::kLine1First;
  }
  check_unstamped(w.entry);
  return w;
}

void memory(const vectors::Line& l, Script& s) {
  want_args(l, 2);
  s.ring_iova = vectors::parse_hex(l.words[1]);
  const uint64_t bytes = vectors::parse_hex(l.words[2]);
  if (s.ring_iova % kRingAlign) throw Error("the ring is not 4 KiB aligned");
  const uint64_t n = bytes / kEntryBytes;
  if (bytes % kEntryBytes || !std::has_single_bit(n) || n < kMinEntries || n > kMaxEntries) {
    throw Error("the ring must be 2^4 to 2^20 entries of 128 bytes");
  }
  s.ring_bytes = static_cast<std::size_t>(bytes);
}

}  // namespace

bool is_ring_enable(uint32_t addr, uint32_t value) {
  return addr == kRingCtrl && (value & HFT_CSR__RING__RING_CTRL__ENABLE_bm);
}

Script read_script(std::istream& in) {
  const auto lines = vectors::read_lines(in);
  Script s;
  bool ended = false, enabled = false;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    const auto& l = lines[i];
    const std::string& c = l.words[0];
    try {
      if (ended) throw Error("a line after end");
      if (i == 0 && c != "memory") throw Error("the first line must be memory");
      if (c == "memory") {
        if (i != 0) throw Error("memory only as the first line");
        memory(l, s);
      } else if (c == "csr_w") {
        want_args(l, 2);
        const CsrWrite w{u32(l.words[1]), u32(l.words[2])};
        if (is_ring_enable(w.addr, w.value)) {
          if (enabled) throw Error("a second ring enable (one ring run per script)");
          enabled = true;
        }
        s.steps.push_back({l.number, w});
      } else if (c == "csr_r") {
        want_args(l, 2);
        s.steps.push_back({l.number, CsrRead{u32(l.words[1]), u32(l.words[2])}});
      } else if (c == "ring") {
        if (!enabled) throw Error("a ring entry before the RING_CTRL enable");
        s.steps.push_back({l.number, ring_write(l)});
      } else if (c == "expect_ring") {
        want_args(l, 1);
        s.expect_ring.push_back(entry(l.words[1]));
      } else if (c == "end") {
        want_args(l, 0);
        ended = true;
      } else {
        throw Error("unknown command");
      }
    } catch (const Error& e) {
      throw Error("line " + std::to_string(l.number) + " (" + c + "): " + e.what());
    }
  }
  if (!ended) throw Error("no end line");
  return s;
}

}  // namespace hft::replay

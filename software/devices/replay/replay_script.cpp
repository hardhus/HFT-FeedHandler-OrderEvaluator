// hft::replay::read_script: see replay_script.hpp.
#include "replay_script.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <istream>
#include <string>
#include <system_error>
#include <utility>

#include "gen/event_desc.h"
#include "gen/hft_csr.h"
#include "vectors.hpp"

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

RingWrite ring_write(const vectors::Line& l) {
  if (l.words.size() != 2 && l.words.size() != 4) throw Error("ring takes <entry> [torn <0|1>]");
  RingWrite w{.entry = entry(l.words[1]), .torn = RingWrite::Torn::kNone};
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
  if (s.ring_iova % kRingAlign != 0) throw Error("the ring is not 4 KiB aligned");
  const uint64_t n = bytes / kEntryBytes;
  if (bytes % kEntryBytes != 0 || !std::has_single_bit(n) || n < kMinEntries || n > kMaxEntries) {
    throw Error("the ring must be 2^4 to 2^20 entries of 128 bytes");
  }
  s.ring_bytes = static_cast<std::size_t>(bytes);
}

// The reader's state across lines: the script so far, and the rules that span lines.
class Reader {
 public:
  explicit Reader(std::filesystem::path base) : base_(std::move(base)) {}

  // One line; `first`: it is the file's first non-empty line.
  void take(const vectors::Line& l, bool first) {
    const std::string& c = l.words[0];
    if (ended_) throw Error("a line after end");
    if (first != (c == "memory")) {
      throw Error(first ? "the first line must be memory" : "memory only as the first line");
    }
    if (script_.ring_file && (c == "csr_w" || c == "csr_r" || c == "ring" || c == "ring_file")) {
      throw Error("after ring_file (its entries come after every step)");
    }
    if (c == "memory") {
      memory(l, script_);
    } else if (c == "ring_file") {
      ring_file(l);
    } else if (c == "csr_w") {
      csr_w(l);
    } else if (c == "csr_r") {
      want_args(l, 2);
      script_.steps.push_back(
          {.line = l.number, .action = CsrRead{.addr = u32(l.words[1]), .value = u32(l.words[2])}});
    } else if (c == "ring") {
      if (!enabled_) throw Error("a ring entry before the RING_CTRL enable");
      script_.steps.push_back({.line = l.number, .action = ring_write(l)});
    } else if (c == "expect_ring") {
      want_args(l, 1);
      script_.expect_ring.push_back(entry(l.words[1]));
    } else if (c == "cfg" || c == "host" || c == "expect_order" || c == "expect_gateway" ||
               c == "book" || c == "reset" || c == "restart" || c == "expect_event" ||
               c == "expect_error" || c == "expect_summary" || c == "loop" || c == "symbol" ||
               c == "taker" || c == "imbalance" || c == "expect_state" || c == "expect_taker" ||
               c == "expect_imbalance" || c == "expect_send" || c == "expect_loop" ||
               c == "expect_log") {
      // The driver's configuration (vectors::read_config), the host's actions and the order
      // gateway's events (order_vectors.py), the book's options and what it gives
      // (book_vectors.py), the strategies and their state (loop_vectors.py,
      // loop_real.py): the tests read them;
      // nothing for the device.
    } else if (c == "end") {
      want_args(l, 0);
      ended_ = true;
    } else {
      throw Error("unknown command");
    }
  }

  Script finish() {
    if (!ended_) throw Error("no end line");
    return std::move(script_);
  }

 private:
  void csr_w(const vectors::Line& l) {
    want_args(l, 2);
    const CsrWrite w{.addr = u32(l.words[1]), .value = u32(l.words[2])};
    if (is_ring_enable(w.addr, w.value)) {
      if (enabled_) throw Error("a second ring enable (one ring run per script)");
      enabled_ = true;
    }
    script_.steps.push_back({.line = l.number, .action = w});
  }

  void ring_file(const vectors::Line& l) {
    want_args(l, 2);
    if (!enabled_) throw Error("ring_file before the RING_CTRL enable");
    RingFile f{
        .path = base_ / l.words[1], .count = vectors::parse_hex(l.words[2]), .line = l.number};
    if (f.count == 0) throw Error("ring_file of 0 entries");
    std::error_code ec;
    const uintmax_t size = std::filesystem::file_size(f.path, ec);
    if (ec) throw Error("ring_file " + f.path.string() + ": " + ec.message());
    if (size / kEntryBytes != f.count || size % kEntryBytes != 0) {
      throw Error("ring_file " + f.path.string() + " is " + std::to_string(size) + " bytes, not " +
                  std::to_string(f.count) + " entries of " + std::to_string(kEntryBytes));
    }
    script_.ring_file = std::move(f);
  }

  std::filesystem::path base_;
  Script script_;
  bool ended_ = false;
  bool enabled_ = false;
};

}  // namespace

bool is_ring_enable(uint32_t addr, uint32_t value) {
  return addr == kRingCtrl && (value & HFT_CSR__RING__RING_CTRL__ENABLE_bm) != 0;
}

void check_unstamped(const Entry& e) {
  const auto idx = offsetof(hft::desc::EosEntry, ring_idx);
  const bool idx_zero = std::all_of(e.begin() + idx, e.begin() + idx + sizeof(uint32_t),
                                    [](std::byte b) { return b == std::byte{0}; });
  if (!idx_zero || e[offsetof(hft::desc::EosEntry, ctrl0)] != std::byte{0} ||
      e[offsetof(hft::desc::EosEntry, ctrl1)] != std::byte{0}) {
    throw Error("a ring entry must be unstamped (ring_idx and ctrl bytes 0)");
  }
}

Script read_script(std::istream& in, const std::filesystem::path& base) {
  const auto lines = vectors::read_lines(in);
  Reader r(base);
  for (std::size_t i = 0; i < lines.size(); ++i) {
    try {
      r.take(lines[i], i == 0);
    } catch (const Error& e) {
      throw Error("line " + std::to_string(lines[i].number) + " (" + lines[i].words[0] +
                  "): " + e.what());
    }
  }
  return r.finish();
}

}  // namespace hft::replay

// What the order book's two replay programs share (audit/23 S5, S6): the synthetic scenario's test
// (book_replay_test.cpp, firmware/tb/common/book_vectors.py) and the real-data run
// (tests/real/book_real.cpp, firmware/tb/common/book_real.py). The lines are the Python writers';
// the formats are documented in book_vectors.py. Test-side code: errors are exceptions.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <variant>
#include <vector>

#include "hft/book.hpp"
#include "hft/csr.hpp"
#include "replay_device.hpp"
#include "replay_script.hpp"
#include "vectors.hpp"

namespace hft::book_script {

// The `book <levels> <orders> <locate> ...` line: Book::create's options.
struct Options {
  std::vector<uint16_t> locates;
  std::size_t levels = 0;
  std::size_t orders = 0;
};

inline Options options(const std::vector<std::string>& w) {
  if (w.size() < 4) throw replay::Error("book takes <levels> <orders> <locate> ...");
  Options o{.locates = {},
            .levels = static_cast<std::size_t>(vectors::parse_hex(w[1])),
            .orders = static_cast<std::size_t>(vectors::parse_hex(w[2]))};
  for (std::size_t i = 3; i < w.size(); ++i) {
    o.locates.push_back(static_cast<uint16_t>(vectors::parse_hex(w[i])));
  }
  return o;
}

// The tops digest (audit/23 §2.21; the model's Book.tops()): level_hash of the best level of each
// booked side, summed mod 2^64, an empty side 0. The summary's digest cannot see the levels' order.
inline uint64_t tops(const Book& b, const std::vector<uint16_t>& locates) {
  uint64_t out = 0;
  for (const uint16_t loc : locates) {
    for (const book::Side side : {book::Side::kBid, book::Side::kAsk}) {
      if (const auto best = b.best(loc, side)) out += book::level_hash(loc, side, *best);
    }
  }
  return out;
}

// Book::summary() and the tops digest after the entry at idx, as an expect_summary line.
inline std::string summary_line(uint32_t idx, const Book& b, const std::vector<uint16_t>& locates) {
  const book::Summary s = b.summary();
  std::string mark = "- -";
  if (s.unreliable) {
    mark = std::format("{} {}", static_cast<int>(s.unreliable->reason),
                       s.unreliable->seq ? std::format("{:x}", *s.unreliable->seq) : "-");
  }
  return std::format("expect_summary {:x} {:016x} {:016x} {:x} {:x} {:x} {:x} {:x} {:x} {} {}", idx,
                     s.digest, tops(b, locates), s.orders, s.levels, s.counts[0], s.counts[1],
                     s.counts[2], s.counts[3], mark, s.partial ? 1 : 0);
}

// The host's ring bring-up: the script's CSR steps up to its first ring entry (the steps' end
// when the entries come from a ring_file).
inline void open_ring(ReplayDevice& dev, const replay::Script& script) {
  std::ranges::fill(dev.event_ring_memory(), std::byte{0});  // host rule 1, before the enable
  csr::write(dev, csr::kConsIdx, 0);
  for (const auto& step : script.steps) {
    if (std::holds_alternative<replay::RingWrite>(step.action)) break;
    if (const auto* w = std::get_if<replay::CsrWrite>(&step.action)) {
      dev.csr_write32(w->addr, w->value);
    } else if (const auto* r = std::get_if<replay::CsrRead>(&step.action)) {
      if (const uint32_t got = dev.csr_read32(r->addr); got != r->value) {
        throw replay::Error(std::format("csr_r {:#x} (line {}) gave {:#x}, not {:#x}", r->addr,
                                        step.line, got, r->value));
      }
    }
  }
}

}  // namespace hft::book_script

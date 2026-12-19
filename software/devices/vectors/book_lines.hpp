// The order book's lines of a vector file (firmware/tb/common/book_vectors.py's format, also in
// book_real.py and cosim_vectors.py; audit/23 S5-S7): Book::create's options, an event and a
// summary as the tests print them, so a mismatch shows both lines. Header-only: hft_vectors does
// not link libhft, the programs that use it do. Test-side code: errors are vectors::Error
// exceptions.
#pragma once

#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <vector>

#include "hft/book.hpp"
#include "vectors.hpp"

namespace hft::vectors {

// The `book <levels> <orders> <locate> ...` line: Book::create's options.
struct BookOptions {
  std::vector<uint16_t> locates;
  std::size_t levels = 0;
  std::size_t orders = 0;
};

inline BookOptions book_options(const std::vector<std::string>& w) {
  if (w.size() < 4) throw Error("book takes <levels> <orders> <locate> ...");
  BookOptions o{.locates = {},
                .levels = static_cast<std::size_t>(parse_hex(w[1])),
                .orders = static_cast<std::size_t>(parse_hex(w[2]))};
  for (std::size_t i = 3; i < w.size(); ++i) {
    o.locates.push_back(static_cast<uint16_t>(parse_hex(w[i])));
  }
  return o;
}

// expect_event <idx> <L|T> <locate> <side> <price> <shares> <orders>: an event of the entry at idx.
inline std::string book_event_line(uint32_t idx, const book::Event& e) {
  return std::format("expect_event {:x} {} {:x} {} {:x} {:x} {:x}", idx,
                     e.kind == book::Event::Kind::kLevel ? 'L' : 'T', e.locate,
                     static_cast<int>(e.side), e.level.price, e.level.shares, e.level.orders);
}

// The tops digest (audit/23 §2.21; the model's Book.tops()): level_hash of the best level of each
// booked side, summed mod 2^64, an empty side 0. The summary's digest cannot see the levels' order.
inline uint64_t book_tops(const Book& b, const std::vector<uint16_t>& locates) {
  uint64_t out = 0;
  for (const uint16_t loc : locates) {
    for (const book::Side side : {book::Side::kBid, book::Side::kAsk}) {
      if (const auto best = b.best(loc, side)) out += book::level_hash(loc, side, *best);
    }
  }
  return out;
}

// Book::summary() and the tops digest after the entry at idx, as an expect_summary line.
inline std::string book_summary_line(uint32_t idx, const Book& b,
                                     const std::vector<uint16_t>& locates) {
  const book::Summary s = b.summary();
  std::string mark = "- -";
  if (s.unreliable) {
    mark = std::format("{} {}", static_cast<int>(s.unreliable->reason),
                       s.unreliable->seq ? std::format("{:x}", *s.unreliable->seq) : "-");
  }
  return std::format("expect_summary {:x} {:016x} {:016x} {:x} {:x} {:x} {:x} {:x} {:x} {} {}", idx,
                     s.digest, book_tops(b, locates), s.orders, s.levels, s.counts[0], s.counts[1],
                     s.counts[2], s.counts[3], mark, s.partial ? 1 : 0);
}

}  // namespace hft::vectors

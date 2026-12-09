// The vector file format the test devices read (firmware/tb/common/cosim_vectors.py writes it): one
// command per line, fields separated by spaces, numbers in hex without 0x, '#' starts a comment.
// This is the shared reader; each device interprets the commands itself. Test-side code: errors are
// exceptions (audit/17 section 4, audit/19 B3), each one naming the source line.
#pragma once

#include <cstddef>
#include <cstdint>
#include <istream>
#include <stdexcept>
#include <string>
#include <vector>

namespace hft::vectors {

struct Error : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// One non-empty line: its number in the file (from 1) and its words.
struct Line {
  std::size_t number;
  std::vector<std::string> words;
};

// The non-empty lines of a vector file, comments removed.
std::vector<Line> read_lines(std::istream& in);

// A whole word in hex, 1 to 16 digits, no prefix: anything else is an error (no partial parse).
uint64_t parse_hex(const std::string& word);

// An even number of hex digits as bytes, in order.
std::vector<uint8_t> parse_bytes(const std::string& word);

// A masked field of an expected entry: <name>@<offset>:<size>, offset and size in decimal bytes,
// size 1 to 8.
struct Mask {
  std::string name;
  std::size_t offset;
  std::size_t size;
};
Mask parse_mask(const std::string& word);

}  // namespace hft::vectors

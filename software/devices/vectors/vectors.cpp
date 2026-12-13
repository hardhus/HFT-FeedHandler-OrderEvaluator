// hft::vectors: see vectors.hpp.
#include "vectors.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <istream>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace hft::vectors {

namespace {

// The whole of `s` as one unsigned number in `base`, or an error naming `what`.
uint64_t whole_number(const std::string& s, int base, const char* what) {
  uint64_t v = 0;
  const char* end = s.data() + s.size();
  const auto [ptr, ec] = std::from_chars(s.data(), end, v, base);
  if (s.empty() || ec != std::errc{} || ptr != end) {
    throw Error(std::string("bad ") + what + " '" + s + "'");
  }
  return v;
}

}  // namespace

std::vector<Line> read_lines(std::istream& in) {
  std::vector<Line> out;
  std::string text;
  for (std::size_t number = 1; std::getline(in, text); ++number) {
    if (const auto hash = text.find('#'); hash != std::string::npos) text.resize(hash);
    std::istringstream s(text);
    std::vector<std::string> words;
    for (std::string w; s >> w;) words.push_back(std::move(w));
    if (!words.empty()) out.push_back(Line{.number = number, .words = std::move(words)});
  }
  return out;
}

uint64_t parse_hex(const std::string& word) {
  // from_chars into an unsigned type takes no sign, space or "0x" prefix (whole_number rejects
  // those); the length check keeps out more than 16 digits, even leading zeros that would not
  // overflow.
  if (word.size() > 16) throw Error("hex number '" + word + "' wider than 64 bits");
  return whole_number(word, 16, "hex number");
}

std::vector<uint8_t> parse_bytes(const std::string& word) {
  if (word.size() % 2 != 0) throw Error("odd number of hex digits in '" + word + "'");
  std::vector<uint8_t> out(word.size() / 2);
  for (std::size_t i = 0; i < out.size(); ++i) {
    out[i] = static_cast<uint8_t>(parse_hex(word.substr(2 * i, 2)));
  }
  return out;
}

Mask parse_mask(const std::string& word) {
  const auto at = word.find('@');
  const auto colon = word.find(':', at == std::string::npos ? 0 : at);
  if (at == std::string::npos || at == 0 || colon == std::string::npos) {
    throw Error("bad mask '" + word + "' (want <name>@<offset>:<size>)");
  }
  const std::string ofs = word.substr(at + 1, colon - at - 1);
  const std::string size = word.substr(colon + 1);
  for (const std::string* p : {&ofs, &size}) {
    for (const char c : *p) {
      if (c < '0' || c > '9') throw Error("bad mask '" + word + "' (offset and size are decimal)");
    }
  }
  Mask m{.name = word.substr(0, at),
         .offset = whole_number(ofs, 10, "mask offset"),
         .size = whole_number(size, 10, "mask size")};
  if (m.size < 1 || m.size > 8) throw Error("bad mask '" + word + "' (size 1 to 8 bytes)");
  return m;
}

}  // namespace hft::vectors

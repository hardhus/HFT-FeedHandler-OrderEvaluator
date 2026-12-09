// hft::vectors: the shared vector file reader (audit/19 S3). The reader must reject what it cannot
// read whole; the smoke test's earlier reader took "12zz" as 0x12 and named the wrong line on an
// error.
#include "vectors.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

namespace hft::vectors {
namespace {

TEST(ReadLines, KeepsFileLineNumbersAcrossBlankAndCommentLines) {
  std::istringstream in(
      "# header\n"
      "memory 0 4000\n"
      "\n"
      "   \t \n"
      "csr_w 10 1  # trailing comment\n"
      "#csr_w 20 2\n"
      "end");
  const auto lines = read_lines(in);
  ASSERT_EQ(lines.size(), 3U);
  EXPECT_EQ(lines[0].number, 2U);
  EXPECT_EQ(lines[0].words, (std::vector<std::string>{"memory", "0", "4000"}));
  EXPECT_EQ(lines[1].number, 5U);  // the earlier reader reported this line as 2
  EXPECT_EQ(lines[1].words, (std::vector<std::string>{"csr_w", "10", "1"}));
  EXPECT_EQ(lines[2].number, 7U);
  EXPECT_EQ(lines[2].words, (std::vector<std::string>{"end"}));
}

TEST(ReadLines, EmptyInputHasNoLines) {
  std::istringstream in("# only a comment\n\n");
  EXPECT_TRUE(read_lines(in).empty());
}

TEST(ParseHex, ReadsWholeWords) {
  EXPECT_EQ(parse_hex("0"), 0U);
  EXPECT_EQ(parse_hex("ff"), 0xFFU);
  EXPECT_EQ(parse_hex("FF"), 0xFFU);
  EXPECT_EQ(parse_hex("0800"), 0x800U);
  EXPECT_EQ(parse_hex("ffffffffffffffff"), 0xFFFF'FFFF'FFFF'FFFFULL);
  EXPECT_EQ(parse_hex("0000000000000000"), 0U);
}

TEST(ParseHex, RejectsAnythingElse) {
  for (const char* bad : {"", "12zz", "zz", "0x10", "+1", "-1", " 1", "1 ", "1.0", "g"}) {
    EXPECT_THROW(parse_hex(bad), Error) << "'" << bad << "'";
  }
  EXPECT_THROW(parse_hex("10000000000000000"), Error);  // 17 digits
  EXPECT_THROW(parse_hex("00000000000000000"), Error);  // 17 digits, even if zero
}

TEST(ParseBytes, ReadsPairsInOrder) {
  EXPECT_EQ(parse_bytes(""), std::vector<uint8_t>{});
  EXPECT_EQ(parse_bytes("00ff10A5"), (std::vector<uint8_t>{0x00, 0xFF, 0x10, 0xA5}));
}

TEST(ParseBytes, RejectsOddLengthAndNonHex) {
  EXPECT_THROW(parse_bytes("abc"), Error);
  EXPECT_THROW(parse_bytes("1z"), Error);  // the earlier reader took this as 0x01
  EXPECT_THROW(parse_bytes("z1"), Error);
  EXPECT_THROW(parse_bytes("00 1"), Error);
}

TEST(ParseMask, ReadsNameOffsetAndSize) {
  const Mask m = parse_mask("sof_ts@24:8");
  EXPECT_EQ(m.name, "sof_ts");
  EXPECT_EQ(m.offset, 24U);
  EXPECT_EQ(m.size, 8U);
  EXPECT_EQ(parse_mask("a@0:1").offset, 0U);
}

TEST(ParseMask, RejectsMalformedMasks) {
  for (const char* bad : {"ts", "ts@24", "ts:8", "@24:8", "ts@:8", "ts@24:", "ts@x:8", "ts@24:8x",
                          "ts@24:0", "ts@24:9", "ts@-1:8", "ts@24:+8", "ts@0x18:8"}) {
    EXPECT_THROW(parse_mask(bad), Error) << "'" << bad << "'";
  }
}

}  // namespace
}  // namespace hft::vectors

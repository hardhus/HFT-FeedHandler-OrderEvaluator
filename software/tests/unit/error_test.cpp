// hft::to_string(Error): every code has a text of its own, with the numbers the error carries.
#include "hft/error.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cerrno>
#include <cstdint>
#include <format>
#include <map>
#include <string>
#include <utility>

namespace hft {
namespace {

using Code = Error::Code;
using testing::HasSubstr;
using testing::Not;

constexpr auto kLast = std::to_underlying(Code::kThreadSetup);  // the enum's last one

TEST(ErrorText, EveryCodeHasItsOwn) {
  std::map<std::string, unsigned> seen;
  for (unsigned c = 0; c <= kLast; ++c) {
    // addr 1: a name for every capacity; the code's number tells two codes apart, so it goes.
    std::string s = to_string({.code = Code{static_cast<uint8_t>(c)}, .addr = 1, .value = 2});
    const std::string number = std::format("code {}", c);
    EXPECT_THAT(s, HasSubstr(number));
    EXPECT_THAT(s, Not(HasSubstr("?")));
    s.erase(s.find(number), number.size());
    const auto [it, added] = seen.emplace(s, c);
    EXPECT_TRUE(added) << "codes " << it->second << " and " << c << ": " << s;
  }
  EXPECT_THAT(to_string({.code = Code{kLast + 1}, .addr = 0, .value = 0}), HasSubstr("?"))
      << "a code after kThreadSetup: move kLast";
}

TEST(ErrorText, ARegistersErrorGivesItsAddressAndValue) {
  EXPECT_EQ(to_string({.code = Code::kTimeout, .addr = 0x110, .value = 0xAB}),
            "timeout waiting for a register (register 0x0110, read 0x000000ab, code 0)");
}

// The errors that are not a register's: their numbers are where they belong.
TEST(ErrorText, TheOthersNameWhatTheirNumbersAre) {
  const auto text = [](Code code, uint32_t addr, uint32_t value) {
    return to_string({.code = code, .addr = addr, .value = value});
  };
  for (const Code c : {Code::kRingCtrlMismatch, Code::kRingVersion, Code::kRingIdx, Code::kRingKind,
                       Code::kUnknownOrder, Code::kLostUnflagged, Code::kItchEntry}) {
    EXPECT_THAT(text(c, 7, 0x1F), HasSubstr("(entry 7, read 0x1f, "));
  }
  EXPECT_THAT(text(Code::kBadCapacity, 0, 9), HasSubstr("capacity 9 out of range (orders, "));
  EXPECT_THAT(text(Code::kBadCapacity, 1, 9), HasSubstr("capacity 9 out of range (levels, "));
  EXPECT_THAT(text(Code::kBadCapacity, 2, 9), HasSubstr("(?, ")) << "no such capacity";
  EXPECT_THAT(text(Code::kNoMemory, 1, 64), HasSubstr("64 MiB could not be allocated (levels, "));
  EXPECT_THAT(text(Code::kBookCapacity, 7, 5), HasSubstr("(entry 7, locate 5, "));
  EXPECT_THAT(text(Code::kStrategyConfig, 7, 5), HasSubstr("(field 7, value 5, "));
  EXPECT_THAT(text(Code::kStrategyOrder, 7, 5), HasSubstr("(rule 7, 5 shares, "));
  EXPECT_THAT(text(Code::kRuleArmed, 7, 0), HasSubstr("(rule 7, "));
  // errno with its message, whatever the C library calls it.
  const std::string number = std::format("errno {}: ", ENOMEM);
  EXPECT_THAT(text(Code::kRingMemory, 0, ENOMEM), HasSubstr("(" + number));
  EXPECT_THAT(text(Code::kNoHugePages, 0, ENOMEM), HasSubstr("(" + number));
  EXPECT_THAT(text(Code::kNoHugePages, 0, ENOMEM), HasSubstr("; orders, "));
  EXPECT_THAT(text(Code::kThreadSetup, 1, ENOMEM), HasSubstr("(step 1, " + number));
}

}  // namespace
}  // namespace hft

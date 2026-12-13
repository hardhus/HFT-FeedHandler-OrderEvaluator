// hft::Config (audit/20 S3): the `cfg` reader against the Python writer's sample, the reader's
// refusals, and validate().
#include "hft/config.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <fstream>
#include <optional>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>

#include "config_reader.hpp"
#include "hft/csr.hpp"
#include "hft/error.hpp"
#include "vectors.hpp"

namespace {

using hft::Config;
using hft::Error;
namespace csr = hft::csr;
namespace vectors = hft::vectors;

Config read(const std::string& text) {
  std::istringstream in(text);
  return vectors::read_config(vectors::read_lines(in));
}

// The sample (firmware/tb/common/cfg_vectors.py sample(), every field a different value); the
// expected values below are that function's, written out.
TEST(ConfigReader, ReadsThePythonWritersSample) {
  std::ifstream in(HFT_CFG_SAMPLE);
  ASSERT_TRUE(in) << HFT_CFG_SAMPLE;
  const Config c = vectors::read_config(vectors::read_lines(in));

  EXPECT_TRUE(c.net.rx_en);
  EXPECT_FALSE(c.net.accept_bcast);
  EXPECT_EQ(c.net.mac, 0x0211'2233'4455U);
  for (unsigned i = 0; i < hft::kFilters; ++i) {
    EXPECT_EQ(c.net.filters.at(i), (hft::NetFilter{.ip = 0x0A00'0001 + i,
                                                   .port = static_cast<uint16_t>(0x1000 + i),
                                                   .en = (i & 1U) != 0}))
        << i;
  }
  hft::LocateBitmap symbols;
  for (const uint16_t loc : {0, 5, 70, 0xFFFF}) symbols.set(loc);
  EXPECT_EQ(c.symbols, symbols);
  EXPECT_EQ(c.ring.size_log2, 6);
  const std::array<uint8_t, hft::kSessionBytes> session{'S', 'E', 'S', 'S', 'I',
                                                        'O', 'N', '_', 'A', 'B'};
  EXPECT_EQ(c.feed, (hft::FeedConfig{.enable = true,
                                     .session_check = false,
                                     .resync_learn = true,
                                     .filter_mask = 0xA5,
                                     .session = session,
                                     .resync_seq = 0x0102'0304'0506'0708,
                                     .class_en = 0x2B,
                                     .class_filter = 0x14,
                                     .resync = true}));

  if (!c.order) {
    FAIL() << "no order path";
  }
  const hft::OrderPathConfig& o = *c.order;
  EXPECT_EQ(o.risk, (hft::RiskLimits{.max_qty = 0x0F'423F,
                                     .max_notional = 0x8000'0000'0000'0001,
                                     .refill = 3,
                                     .period = 0x10,
                                     .burst = 0x400}));
  hft::LocateBitmap allow;
  for (const uint16_t loc : {5, 31, 32, 0xFFFF}) allow.set(loc);
  EXPECT_EQ(o.locate_allow, allow);
  EXPECT_EQ(o.budget_add, 0x3E8U);
  for (unsigned n = 0; n < hft::kRules; ++n) {
    EXPECT_EQ(o.rules.at(n).has_value(), n == 0 || n == 6) << n;
  }
  EXPECT_EQ(o.rules[0], (hft::Rule{.enable = true,
                                   .msg_mask = 5,
                                   .locate = 70,
                                   .side_match = 2,
                                   .price_ge = true,
                                   .threshold = 0x1111'1111,
                                   .min_shares = 0x2222,
                                   .action_side = 1,
                                   .qty_min = false,
                                   .qty = 0x3333,
                                   .price_mode = true,
                                   .offset = 0xFFFF'FFF6,
                                   .tif = 0x30}));
  EXPECT_EQ(o.rules[6], (hft::Rule{.enable = false,
                                   .msg_mask = 2,
                                   .locate = 0xFFFF,
                                   .side_match = 1,
                                   .price_ge = false,
                                   .threshold = 7,
                                   .min_shares = 0,
                                   .action_side = 2,
                                   .qty_min = true,
                                   .qty = 1,
                                   .price_mode = false,
                                   .offset = 3,
                                   .tif = 0x33}));
  std::array<uint8_t, hft::kTemplateBytes> tmpl{};
  for (unsigned i = 0; i < tmpl.size(); ++i) tmpl.at(i) = static_cast<uint8_t>(i + 1);
  EXPECT_EQ(o.tx,
            (hft::TxConfig{
                .tmpl = tmpl, .display = 'Y', .capacity = 'P', .ise = 'N', .cross_type = 'C'}));
  EXPECT_EQ(o.userref_next, 0x1234'5678U);
  EXPECT_TRUE(hft::validate(c).has_value());
}

// The smallest configuration the reader takes: no order path, no symbol.
std::string minimal() {
  std::string s = "cfg net rx_en=1 accept_bcast=0 mac=1\n";
  for (int i = 0; i < 8; ++i) s += "cfg filter " + std::to_string(i) + " ip=0 port=0 en=0\n";
  return s +
         "cfg ring size_log2=4\n"
         "cfg feed enable=0 session_check=0 resync_learn=0 filter_mask=0 "
         "session=00000000000000000000 resync_seq=0 class_en=0 class_filter=0 resync=0\n";
}

std::string order_path() {
  return "cfg risk max_qty=1 max_notional=1 refill=1 period=1 burst=1\n"
         "cfg budget add=0\n"
         "cfg tx template=" +
         std::string(2 * hft::kTemplateBytes, '0') +
         " display=0 capacity=0 ise=0 cross_type=0\n"
         "cfg userref next=1\n";
}

TEST(ConfigReader, TakesTheMinimalConfigurationWithoutAnOrderPath) {
  const Config c = read(minimal() + "csr_w 10 1\n");  // a line of another command is skipped
  EXPECT_FALSE(c.order.has_value());
  EXPECT_EQ(c.symbols, hft::LocateBitmap{});
  EXPECT_TRUE(read(minimal() + order_path()).order.has_value());
}

struct Refusal {
  const char* name;
  std::string text;
  const char* message;
};

void PrintTo(const Refusal& r, std::ostream* os) { *os << r.name; }

class ConfigReaderRefuses : public testing::TestWithParam<Refusal> {};

TEST_P(ConfigReaderRefuses, WithItsReason) {
  try {
    read(GetParam().text);
    FAIL() << "read";
  } catch (const vectors::Error& e) {
    EXPECT_THAT(e.what(), testing::HasSubstr(GetParam().message));
  }
}

std::string replace(std::string s, const std::string& from, const std::string& to) {
  const auto at = s.find(from);
  if (at == std::string::npos) throw std::logic_error("no '" + from + "' in the text");
  return s.replace(at, from.size(), to);
}

INSTANTIATE_TEST_SUITE_P(
    Cases, ConfigReaderRefuses,
    testing::Values(
        Refusal{"UnknownKey", replace(minimal(), "mac=1", "mac=1 vlan=0"), "unknown key 'vlan'"},
        Refusal{"MissingKey", replace(minimal(), " mac=1", ""), "missing key 'mac'"},
        Refusal{"KeyTwice", replace(minimal(), "mac=1", "mac=1 mac=2"), "key 'mac' twice"},
        Refusal{"NotKeyValue", replace(minimal(), "mac=1", "mac"), "'mac' is not <key>=<value>"},
        Refusal{"BlockTwice", minimal() + "cfg ring size_log2=5\n", "line 12 (cfg ring): twice"},
        Refusal{"FilterTwice", minimal() + "cfg filter 3 ip=0 port=0 en=0\n",
                "(cfg filter): twice"},
        Refusal{"FilterIndex", minimal() + "cfg filter 8 ip=0 port=0 en=0\n", "not below 8"},
        Refusal{"FilterMissing", replace(minimal(), "cfg filter 7 ip=0 port=0 en=0\n", ""),
                "every filter"},
        Refusal{"NoFeed", minimal().substr(0, minimal().find("cfg feed")),
                "a net, a ring and a feed"},
        Refusal{"UnknownBlock", minimal() + "cfg vlan id=1\n", "unknown block 'vlan'"},
        Refusal{"NoBlock", minimal() + "cfg\n", "no block"},
        Refusal{"BoolNotBit", replace(minimal(), "rx_en=1", "rx_en=2"), "rx_en is 0 or 1"},
        Refusal{"WiderThanType",
                replace(minimal(), "port=0 en=0\ncfg filter 1", "port=10000 en=0\ncfg filter 1"),
                "port wider than 16 bits"},
        Refusal{"SessionLength", replace(minimal(), "session=00000000000000000000", "session=0000"),
                "session is 10 bytes"},
        Refusal{"SymbolTwice", minimal() + "cfg symbol 5\ncfg symbol 5\n", "locate 5 twice"},
        Refusal{"SymbolWide", minimal() + "cfg symbol 10000\n", "locate wider than 16 bits"},
        Refusal{"SymbolArgs", minimal() + "cfg symbol\n", "takes one locate"},
        Refusal{"OrderPathPart", minimal() + "cfg budget add=1\n", "the order path needs"},
        Refusal{"OrderPathNoUserref", replace(minimal() + order_path(), "cfg userref next=1\n", ""),
                "the order path needs"},
        Refusal{"RuleIndex", minimal() + order_path() + "cfg rule 8\n", "not below 8"},
        Refusal{"RuleTwice",
                minimal() + order_path() +
                    "cfg rule 2 enable=0 msg_mask=0 locate=0 side_match=0 price_ge=0 threshold=0 "
                    "min_shares=0 action_side=0 qty_min=0 qty=0 price_mode=0 offset=0 tif=0\n"
                    "cfg rule 2 enable=0 msg_mask=0 locate=0 side_match=0 price_ge=0 threshold=0 "
                    "min_shares=0 action_side=0 qty_min=0 qty=0 price_mode=0 offset=0 tif=0\n",
                "rule 2 twice"}),
    [](const testing::TestParamInfo<Refusal>& i) { return std::string(i.param.name); });

// validate(): the first value no register can take, with the register's address.
hft::OrderPathConfig& order(Config& c) {
  if (!c.order) throw std::logic_error("no order path");
  return *c.order;
}

hft::Rule& rule7(Config& c) {
  std::optional<hft::Rule>& r = order(c).rules[7];
  if (!r) throw std::logic_error("no rule 7");
  return *r;
}

// With rule 7 at the largest values its fields take.
Config valid() {
  Config c = read(minimal() + order_path());
  order(c).rules[7] = hft::Rule{.msg_mask = 7, .side_match = 3, .action_side = 3};
  return c;
}

testing::Matcher<hft::Result<void>> Refused(uint32_t addr, uint32_t value) {
  return testing::Property(&hft::Result<void>::error,
                           Error{.code = Error::Code::kBadConfig, .addr = addr, .value = value});
}

TEST(ConfigValidate, TakesEveryLargestValue) {
  Config c = valid();
  c.net.mac = 0xFFFF'FFFF'FFFFU;
  c.feed.class_en = 0x3F;
  c.feed.class_filter = 0x3F;
  EXPECT_TRUE(hft::validate(c).has_value());
  c.ring.size_log2 = 20;
  EXPECT_TRUE(hft::validate(c).has_value());
}

TEST(ConfigValidate, RefusesEachValueTooWide) {
  Config c = valid();
  c.net.mac = 1ULL << 48U;
  EXPECT_THAT(hft::validate(c), Refused(csr::kLocalMacHi.addr(), 0x1'0000));
  c = valid();
  c.feed.class_en = 0x40;
  EXPECT_THAT(hft::validate(c), Refused(csr::kItchCtrl.addr(), 0x40));
  c = valid();
  c.feed.class_filter = 0x41;
  EXPECT_THAT(hft::validate(c), Refused(csr::kItchCtrl.addr(), 0x41));
  c = valid();
  rule7(c).msg_mask = 8;
  EXPECT_THAT(hft::validate(c), Refused(csr::kRuleCtrl.addr(), 8));
  c = valid();
  rule7(c).side_match = 4;
  EXPECT_THAT(hft::validate(c), Refused(csr::kRuleCtrl.addr(), 4));
  c = valid();
  rule7(c).action_side = 5;
  EXPECT_THAT(hft::validate(c), Refused(csr::kRuleCtrl.addr(), 5));
}

TEST(ConfigValidate, RefusesARingSizeOutsideItsRange) {
  Config c = valid();
  c.ring.size_log2 = 3;
  EXPECT_THAT(hft::validate(c), Refused(csr::kRingSizeLog2.kAddr, 3));
  c.ring.size_log2 = 21;
  EXPECT_THAT(hft::validate(c), Refused(csr::kRingSizeLog2.kAddr, 21));
}

// The core never applies TX_USERREF_NEXT = 0 (core README Host rules 5); without an order path
// it is not written, so it is not checked.
TEST(ConfigValidate, RefusesUserrefZeroOnlyWithAnOrderPath) {
  Config c = valid();
  order(c).userref_next = 0;
  EXPECT_THAT(hft::validate(c), Refused(csr::kTxUserrefNext.addr(), 0));
  c.order.reset();
  EXPECT_TRUE(hft::validate(c).has_value());
}

}  // namespace

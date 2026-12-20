// hft::itch (audit/23 S2): decode() on the entries of itch_sample.vec, which
// firmware/tb/common/itch_vectors.py writes from the hand-written messages of the Python ITCH tests
// (every TotalView-ITCH 5.0 type) through the ring model. Each line names the C++ message type and
// every one of its fields; the test lists the decoded value's fields and compares the two sets, so
// a field that is missing, extra or wrong fails. Then the entries the core never writes
// (kItchEntry), and the raw byte split (N1).
#include "hft/itch.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <fstream>
#include <map>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "gen/event_desc.h"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "vectors.hpp"

namespace hft::itch {
namespace {

using Fields = std::map<std::string, std::string>;

std::string hex(uint64_t v) { return std::format("{:x}", v); }
std::string hex(char c) { return std::format("{:02x}", static_cast<uint8_t>(c)); }
template <std::size_t N>
std::string hex(const std::array<char, N>& a) {
  std::string s;
  for (const char c : a) s += hex(c);
  return s;
}

// Each field once; a second one with the same name is a test bug.
struct Lister {
  Fields out;
  template <class T>
  void operator()(const char* name, const T& v) {
    std::string text;
    if constexpr (std::is_same_v<T, char> || std::is_same_v<T, Stock> ||
                  std::is_same_v<T, std::array<char, 4>> || std::is_same_v<T, std::array<char, 2>>)
      text = hex(v);
    else
      text = hex(static_cast<uint64_t>(v));
    if (!out.emplace(name, text).second) ADD_FAILURE() << "field " << name << " listed twice";
  }
  void header(const Header& h) {
    (*this)("seq", h.seq);
    (*this)("type", h.type);
    (*this)("locate", h.locate);
    (*this)("tracking", h.tracking);
    (*this)("timestamp", h.timestamp);
  }
};

const char* name_of(const Message& m) {
  static constexpr std::array kNames{"AddOrder",        "OrderExecuted",  "OrderExecutedWithPrice",
                                     "OrderCancel",     "OrderDelete",    "OrderReplace",
                                     "Trade",           "CrossTrade",     "BrokenTrade",
                                     "SystemEvent",     "StockDirectory", "TradingAction",
                                     "OperationalHalt", "Other"};
  static_assert(kNames.size() == std::variant_size_v<Message>);
  return kNames.at(m.index());
}

Fields fields_of(const Message& m) {
  Lister f;
  std::visit(
      [&f](const auto& v) {
        using T = std::decay_t<decltype(v)>;
        f.header(v.header);
        if constexpr (std::is_same_v<T, AddOrder>) {
          f("order_ref", v.order_ref), f("side", v.side), f("shares", v.shares),
              f("stock", v.stock);
          f("price", v.price), f("attribution", v.attribution);
        } else if constexpr (std::is_same_v<T, OrderExecuted>) {
          f("order_ref", v.order_ref), f("executed_shares", v.executed_shares), f("match", v.match);
        } else if constexpr (std::is_same_v<T, OrderExecutedWithPrice>) {
          f("order_ref", v.order_ref), f("executed_shares", v.executed_shares), f("match", v.match);
          f("printable", v.printable), f("exec_price", v.exec_price);
        } else if constexpr (std::is_same_v<T, OrderCancel>) {
          f("order_ref", v.order_ref), f("cancelled_shares", v.cancelled_shares);
        } else if constexpr (std::is_same_v<T, OrderDelete>) {
          f("order_ref", v.order_ref);
        } else if constexpr (std::is_same_v<T, OrderReplace>) {
          f("orig_ref", v.orig_ref), f("new_ref", v.new_ref), f("shares", v.shares),
              f("price", v.price);
        } else if constexpr (std::is_same_v<T, Trade>) {
          f("order_ref", v.order_ref), f("side", v.side), f("shares", v.shares),
              f("stock", v.stock);
          f("price", v.price), f("match", v.match);
        } else if constexpr (std::is_same_v<T, CrossTrade>) {
          f("shares", v.shares), f("stock", v.stock), f("cross_price", v.cross_price),
              f("match", v.match);
          f("cross_type", v.cross_type);
        } else if constexpr (std::is_same_v<T, BrokenTrade>) {
          f("match", v.match);
        } else if constexpr (std::is_same_v<T, SystemEvent>) {
          f("event_code", v.event_code);
        } else if constexpr (std::is_same_v<T, StockDirectory>) {
          f("stock", v.stock), f("market_category", v.market_category),
              f("financial_status", v.financial_status);
          f("round_lot_size", v.round_lot_size), f("round_lots_only", v.round_lots_only);
          f("issue_classification", v.issue_classification), f("issue_subtype", v.issue_subtype);
          f("authenticity", v.authenticity), f("short_sale_threshold", v.short_sale_threshold);
          f("ipo_flag", v.ipo_flag), f("luld_tier", v.luld_tier), f("etp_flag", v.etp_flag);
          f("etp_leverage", v.etp_leverage), f("inverse", v.inverse);
        } else if constexpr (std::is_same_v<T, TradingAction>) {
          f("stock", v.stock), f("trading_state", v.trading_state), f("reserved", v.reserved);
          f("reason", v.reason);
        } else if constexpr (std::is_same_v<T, OperationalHalt>) {
          f("stock", v.stock), f("market_code", v.market_code), f("halt_action", v.halt_action);
        } else {
          static_assert(std::is_same_v<T, Other>);
          f("cls", std::to_underlying(v.cls)), f("len", v.len);
          std::string bytes;
          for (std::size_t i = 0; i < v.len && i < v.bytes.size(); ++i)
            bytes += std::format("{:02x}", v.bytes[i]);
          f.out.emplace("bytes", bytes);
        }
      },
      m);
  return f.out;
}

Entry entry_of(const std::string& word) {
  const std::vector<uint8_t> b = vectors::parse_bytes(word);
  if (b.size() != desc::kEntryBytes) throw vectors::Error("an entry is 128 bytes");
  return Entry::from_bytes(
      std::as_bytes(std::span<const uint8_t, desc::kEntryBytes>(b.data(), desc::kEntryBytes)));
}

std::vector<vectors::Line> sample(const char* command) {
  std::ifstream in(HFT_ITCH_SAMPLE);
  if (!in) throw vectors::Error("no " HFT_ITCH_SAMPLE);
  std::vector<vectors::Line> out;
  for (auto& l : vectors::read_lines(in))
    if (l.words.at(0) == command) out.push_back(std::move(l));
  return out;
}

TEST(Itch, EveryMessageOfTheSample) {
  const auto lines = sample("itch");
  ASSERT_EQ(lines.size(), 31U);  // the 23 types, 2 more hand-written messages and 6 more Other
  std::map<std::string, int> seen;
  for (const auto& l : lines) {
    SCOPED_TRACE(std::format("line {}", l.number));
    Fields want;
    for (std::size_t i = 3; i < l.words.size(); ++i) {
      const auto& w = l.words[i];
      const auto eq = w.find('=');
      ASSERT_NE(eq, std::string::npos) << w;
      want.emplace(w.substr(0, eq), w.substr(eq + 1));
    }
    const auto got = decode(entry_of(l.words.at(1)));
    ASSERT_TRUE(got.has_value()) << to_string(got.error());
    EXPECT_EQ(name_of(*got), l.words.at(2));
    EXPECT_EQ(fields_of(*got), want);
    ++seen[name_of(*got)];
  }
  EXPECT_EQ(seen.size(), std::variant_size_v<Message>);  // every alternative at least once
}

TEST(Itch, EntriesTheCoreNeverWrites) {
  const auto lines = sample("itch_error");
  ASSERT_EQ(lines.size(), 14U);
  for (const auto& l : lines) {
    SCOPED_TRACE(std::format("line {}", l.number));
    const Entry e = entry_of(l.words.at(1));
    const auto got = decode(e);
    ASSERT_FALSE(got.has_value());
    EXPECT_EQ(got.error(), (Error{Error::Code::kItchEntry, e.ring_idx(),
                                  static_cast<uint32_t>(vectors::parse_hex(l.words.at(2)))}));
  }
}

// N1: message byte i of a raw entry is raw_lo[i] below 38 and raw_hi[i - 38] from 38 on.
TEST(Itch, RawBytesJoinBothParts) {
  desc::ItchRawEntry e{};
  for (std::size_t i = 0; i < sizeof e.raw_lo; ++i) e.raw_lo[i] = static_cast<uint8_t>(i);
  for (std::size_t i = 0; i < sizeof e.raw_hi; ++i)
    e.raw_hi[i] = static_cast<uint8_t>(sizeof e.raw_lo + i);
  e.ctrl0 = 0xEE;  // between the parts: never a message byte
  const RawBytes b = raw_bytes(e);
  for (std::size_t i = 0; i < kRawBytes; ++i) EXPECT_EQ(b[i], i) << i;
}

}  // namespace
}  // namespace hft::itch

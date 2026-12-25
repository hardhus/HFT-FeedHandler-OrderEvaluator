// hft::apps::TradingState (audit/24 §2.6): the entries and calls of state_sample.vec, which
// firmware/tb/common/state_vectors.py writes with the state the Python model gives after each one.
// Then an entry the core never writes, which the model has no word for.
#include "trading_state.hpp"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <format>
#include <fstream>
#include <span>
#include <string>
#include <vector>

#include "gen/event_desc.h"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/itch.hpp"
#include "vectors.hpp"

namespace hft::apps {
namespace {

Entry entry_of(const std::string& word) {
  const std::vector<uint8_t> b = vectors::parse_bytes(word);
  if (b.size() != desc::kEntryBytes) throw vectors::Error("an entry is 128 bytes");
  return Entry::from_bytes(
      std::as_bytes(std::span<const uint8_t, desc::kEntryBytes>(b.data(), desc::kEntryBytes)));
}

itch::Stock stock_of(const std::string& word) {
  const std::vector<uint8_t> b = vectors::parse_bytes(word);
  itch::Stock s{};
  if (b.size() != s.size()) throw vectors::Error("a stock is 8 bytes");
  for (std::size_t i = 0; i < s.size(); ++i) s[i] = static_cast<char>(b[i]);
  return s;
}

TEST(TradingState, TheModelsScenario) {
  std::ifstream in(HFT_STATE_SAMPLE);
  ASSERT_TRUE(in) << HFT_STATE_SAMPLE;
  TradingState state(0, {});       // until the first `new`
  TradingState only_read = state;  // gets only the entries reads() names, as Loop gives them
  std::size_t left_out = 0;
  std::size_t steps = 0;
  for (const auto& l : vectors::read_lines(in)) {
    SCOPED_TRACE(std::format("line {}", l.number));
    const std::string& command = l.words.at(0);
    if (command == "new") {
      state = TradingState(static_cast<uint16_t>(vectors::parse_hex(l.words.at(1))),
                           stock_of(l.words.at(2)));
      only_read = state;
    } else if (command == "entry") {
      const Entry entry = entry_of(l.words.at(2));
      const auto r = state.on_entry(entry);
      ASSERT_TRUE(r.has_value()) << to_string(r.error());
      if (TradingState::reads(entry)) {
        ASSERT_TRUE(only_read.on_entry(entry).has_value());
      } else {
        ++left_out;
      }
    } else if (command == "restart") {
      state.restart();
      only_read.restart();
    } else if (command == "confirm") {
      state.confirm_open();
      only_read.confirm_open();
    } else {
      FAIL() << command;
    }
    if (command == "new") {
      EXPECT_EQ(state.closed(), Closed::kNotListed);
      continue;
    }
    const auto want = static_cast<Closed>(vectors::parse_hex(l.words.at(1)));
    EXPECT_EQ(state.closed(), want);
    EXPECT_EQ(only_read.closed(), want);
    EXPECT_EQ(state.is_open(), want == Closed::kOpen);
    ++steps;
  }
  EXPECT_GT(steps, 50U);
  EXPECT_GT(left_out, 0U);
}

TEST(TradingState, ABrokenEntryIsALossAndNotKept) {
  desc::ItchRawEntry raw{};
  raw.kind = static_cast<uint8_t>(desc::Kind::ITCH_RAW);
  raw.itch_class = static_cast<uint8_t>(itch::Class::kAdmin);
  raw.ring_idx = 0x0A0B0C0D;
  raw.len = 20;  // an h is 21 bytes
  raw.raw_lo[0] = 'h';
  const auto entry_from = [](const desc::ItchRawEntry& e) {
    return Entry::from_bytes(std::bit_cast<std::array<std::byte, desc::kEntryBytes>>(e));
  };
  TradingState state(7, itch::Stock{'T', 'E', 'S', 'T', ' ', ' ', ' ', ' '});
  const auto r = state.on_entry(entry_from(raw));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), (Error{Error::Code::kItchEntry, 0x0A0B0C0D, 0x020268}));
  EXPECT_EQ(state.closed(), Closed::kLoss);
  raw.len = 21;
  EXPECT_TRUE(state.on_entry(entry_from(raw)).has_value());
}

}  // namespace
}  // namespace hft::apps

// hft::apps::ThresholdTaker (audit/24 §2.7): the calls of taker_sample.vec, which
// firmware/tb/common/taker_vectors.py writes with the Python model's answers and state. Then
// create()'s bounds.
#include "threshold_taker.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "hft/config.hpp"
#include "hft/error.hpp"
#include "hft/order_gateway.hpp"
#include "order_rules.hpp"
#include "run_state.hpp"
#include "vectors.hpp"

namespace hft::apps {
namespace {

using Command = ThresholdTaker::Command;

constexpr ThresholdTakerConfig kConfig{
    .locate = 7, .slot = 3, .threshold = 10'000, .min_shares = 10, .qty = 100, .max_buy = 300};

ThresholdTaker taker(const ThresholdTakerConfig& config = kConfig) {
  auto t = ThresholdTaker::create(config);
  if (!t) throw vectors::Error(to_string(t.error()));
  return *std::move(t);
}

// The words of a line as numbers, the command left out.
std::vector<uint64_t> numbers(const vectors::Line& l) {
  std::vector<uint64_t> out;
  for (std::size_t i = 1; i < l.words.size(); ++i) out.push_back(vectors::parse_hex(l.words[i]));
  return out;
}

ThresholdTakerConfig config_of(const std::vector<uint64_t>& n) {
  return {.locate = static_cast<uint16_t>(n.at(0)),
          .slot = static_cast<uint8_t>(n.at(1)),
          .threshold = static_cast<uint32_t>(n.at(2)),
          .min_shares = static_cast<uint32_t>(n.at(3)),
          .qty = static_cast<uint32_t>(n.at(4)),
          .max_buy = n.at(5)};
}

std::vector<uint64_t> fields_of(const Rule& r) {
  return {uint64_t{r.enable},
          r.msg_mask,
          r.locate,
          r.side_match,
          uint64_t{r.price_ge},
          r.threshold,
          r.min_shares,
          r.action_side,
          uint64_t{r.qty_min},
          r.qty,
          uint64_t{r.price_mode},
          r.offset,
          r.tif};
}

OrderEvent event_of(const std::vector<uint64_t>& n) {
  OrderEvent e{.fate = static_cast<OrderFate>(n.at(0)),
               .source = static_cast<OrderSource>(n.at(1)),
               .rule = static_cast<uint8_t>(n.at(2)),
               .reason = static_cast<RiskReason>(n.at(3)),
               .order = {}};
  e.order.qty = static_cast<uint32_t>(n.at(4));
  return e;
}

uint64_t number_of(std::optional<Command> c) {
  if (!c) return 0;
  return *c == Command::kArm ? 1 : 2;
}

// The call of one line; the answer it must give, if it gives one, is the word before the state.
std::optional<uint64_t> call(ThresholdTaker& t, const std::string& command,
                             const std::vector<uint64_t>& n, uint8_t slot) {
  if (command == "update") return number_of(t.update(n.at(0) != 0));
  if (command == "order") {
    const OrderEvent e = event_of(n);
    const auto r = t.on_order(e);
    if (r) return 1;
    EXPECT_EQ(r.error(),
              (Error{.code = Error::Code::kStrategyOrder, .addr = slot, .value = e.order.qty}));
    return 0;
  }
  if (command == "reconciled") {
    const auto r = t.reconciled();
    if (r) return 1;
    EXPECT_EQ(r.error(), (Error{.code = Error::Code::kRuleArmed, .addr = slot, .value = 0}));
    return 0;
  }
  if (command == "pause") {
    t.pause();
  } else if (command == "resume") {
    t.resume();
  } else if (command == "reset") {
    t.after_reset();
  } else {
    throw vectors::Error("unknown command " + command);
  }
  return std::nullopt;
}

TEST(ThresholdTaker, TheModelsCalls) {
  std::ifstream in(HFT_TAKER_SAMPLE);
  ASSERT_TRUE(in) << HFT_TAKER_SAMPLE;
  constexpr std::size_t kState = 5;
  ThresholdTaker t = taker();
  uint8_t slot = 0;
  std::size_t calls = 0;
  for (const auto& l : vectors::read_lines(in)) {
    SCOPED_TRACE(std::format("line {}", l.number));
    const std::string& command = l.words.at(0);
    const std::vector<uint64_t> n = numbers(l);
    if (command == "new") {
      t = taker(config_of(n));
      slot = static_cast<uint8_t>(n.at(1));
      EXPECT_EQ(t.mask(), 1U << slot);
      continue;
    }
    if (command == "rule") {
      EXPECT_EQ(fields_of(t.rule()), n);
      continue;
    }
    ASSERT_GE(n.size(), kState);
    const auto answer = call(t, command, n, slot);
    if (answer) {
      EXPECT_EQ(*answer, n.at(n.size() - kState - 1));
    }
    const std::vector<uint64_t> got{std::to_underlying(t.state().run()),
                                    std::to_underlying(t.state().stopped_by()), t.holds(),
                                    t.exposure().held(), t.exposure().spent()};
    ASSERT_EQ(got, std::vector<uint64_t>(n.end() - kState, n.end()));
    ++calls;
  }
  EXPECT_GT(calls, 1000U);
}

TEST(ThresholdTaker, CreateChecksEachField) {
  const auto error_of = [](auto change) {
    ThresholdTakerConfig c = kConfig;
    change(c);
    const auto t = ThresholdTaker::create(c);
    return t ? std::nullopt : std::optional<Error>(t.error());
  };
  const auto bad = [](uint32_t field, uint32_t value) {
    return std::optional<Error>(
        Error{.code = Error::Code::kStrategyConfig, .addr = field, .value = value});
  };
  using C = ThresholdTakerConfig;
  EXPECT_EQ(error_of([](C& c) { c.locate = 0; }), bad(0, 0));
  EXPECT_EQ(error_of([](C& c) { c.slot = 8; }), bad(1, 8));
  EXPECT_EQ(error_of([](C& c) { c.threshold = 0; }), bad(2, 0));
  EXPECT_EQ(error_of([](C& c) { c.threshold = kPriceLimitMax + 1; }), bad(2, 0x7735939D));
  EXPECT_EQ(error_of([](C& c) { c.qty = 0; }), bad(4, 0));
  EXPECT_EQ(error_of([](C& c) { c.qty = kQtyLimit; }), bad(4, 1'000'000));
}

TEST(ThresholdTaker, ErrorsSayWhatTheyAre) {
  const std::string config =
      to_string(Error{.code = Error::Code::kStrategyConfig, .addr = 4, .value = 1'000'000});
  EXPECT_THAT(config, testing::HasSubstr("field 4, value 1000000"));
  const std::string order =
      to_string(Error{.code = Error::Code::kStrategyOrder, .addr = 3, .value = 101});
  EXPECT_THAT(order, testing::HasSubstr("rule 3, 101 shares"));
  const std::string armed =
      to_string(Error{.code = Error::Code::kRuleArmed, .addr = 3, .value = 0});
  EXPECT_THAT(armed, testing::HasSubstr("rule 3"));
  for (const auto& s : {config, order, armed}) {
    EXPECT_THAT(s, testing::Not(testing::HasSubstr("register")));
  }
}

}  // namespace
}  // namespace hft::apps

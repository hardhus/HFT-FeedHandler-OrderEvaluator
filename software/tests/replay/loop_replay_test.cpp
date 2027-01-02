// hft::apps::Loop on ReplayDevice (audit/24 S6): the closed-loop scripts
// firmware/tb/common/loop_vectors.py writes, in which the core's models react to the host model's
// arm commands and orders. The device takes exactly the model's register accesses, in order; after
// every action the log's records, the trading states and the strategies are compared with the
// model's. Each script is played with the ring entries coming one by one and many at a time: the
// host's accesses must not depend on it.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <format>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "hft/book.hpp"
#include "hft/config.hpp"
#include "hft/csr.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/itch.hpp"
#include "hft/order_gateway.hpp"
#include "imbalance.hpp"
#include "log_record.hpp"
#include "loop.hpp"
#include "loop_host.hpp"
#include "loop_lines.hpp"
#include "replay_device.hpp"
#include "trading_state.hpp"
#include "vectors.hpp"

namespace hft::apps {
namespace {

using replaying::code_of;
using replaying::Host;
using replaying::must;
using replaying::Words;
using vectors::Numbers;
using vectors::numbers;
using vectors::state_of;

class Player {
 public:
  Player(const std::string& name, unsigned pace)
      : host_(name, pace), loop_(must(host_.loop(log_.get()))), twin_(host_.make_book()) {}

  // The actions played.
  void run(std::size_t& actions) {
    for (const auto& l : host_.lines) {
      SCOPED_TRACE("line " + std::to_string(l.number));
      if (l.words.at(0) == "host") {
        ASSERT_NO_FATAL_FAILURE(no_more_records());
        ASSERT_NO_FATAL_FAILURE(act(l.words));
        ++actions;
      } else if (l.words.at(0).starts_with("expect_")) {
        ASSERT_NO_FATAL_FAILURE(expect(l.words));
      }
    }
    host_.dev.verify_done();
    ASSERT_NO_FATAL_FAILURE(no_more_records());
  }

 private:
  static void ok(const Result<void>& r) { ASSERT_TRUE(r.has_value()) << to_string(r.error()); }

  void act(const Words& w) {
    const std::string& verb = w.at(1);
    polled_ = verb == "poll";
    if (verb == "start") {
      ok(loop_.start());
    } else if (verb == "stop") {
      ok(loop_.stop());
    } else if (verb == "resume") {
      ok(loop_.resume());
    } else if (verb == "budget") {
      ok(host_.driver.add_budget(static_cast<uint32_t>(vectors::parse_hex(w.at(2)))));
    } else if (verb == "confirm") {
      ok(loop_.confirm_open(vectors::parse_hex(w.at(2))));
    } else if (verb == "poll") {
      poll(vectors::parse_hex(w.at(2)));
    } else if (verb == "fatal") {
      fatal({.code = code_of(w.at(2)),
             .addr = static_cast<uint32_t>(vectors::parse_hex(w.at(3))),
             .value = static_cast<uint32_t>(vectors::parse_hex(w.at(4)))});
    } else if (verb == "reconcile_begin") {
      const auto r = loop_.reconcile_begin();
      ASSERT_TRUE(r.has_value()) << to_string(r.error());
      EXPECT_EQ(*r, vectors::parse_hex(w.at(2)));
    } else if (verb == "reconcile_end") {
      ok(loop_.reconcile_end());
    } else if (verb == "after_reset") {
      ok(loop_.after_reset());
    } else {
      FAIL() << "unknown host action " << verb;
    }
  }

  // n entries, not one more: the next ones belong to a later action.
  void poll(uint64_t n) {
    for (uint64_t taken = 0, idle = 0; taken < n;) {
      host_.dev.poll_hook();
      const auto r = loop_.step();
      ASSERT_TRUE(r.has_value()) << to_string(r.error());
      if (*r) {
        std::ranges::copy(loop_.orders(), std::back_inserter(told_));
        ASSERT_NO_FATAL_FAILURE(compare_book_events());
      }
      taken += uint64_t{*r};
      idle = *r ? 0 : idle + 1;
      ASSERT_LT(idle, 100U) << "the device stopped after " << taken << " of " << n;
    }
  }

  // step() tells its owner the entry it took and the book's events of it: a second book given the
  // same entries has the same ones.
  void compare_book_events() {
    const auto want = twin_.on_entry(loop_.entry());
    if (!want) {
      ASSERT_EQ(want.error().code, Error::Code::kBookCapacity) << to_string(want.error());
      ASSERT_TRUE(loop_.book_events().empty()) << "events of an entry that did not fit";
      return;
    }
    ASSERT_TRUE(std::ranges::equal(loop_.book_events(), *want))
        << loop_.book_events().size() << " events, the book gives " << want->size();
  }

  // The next entry gives this error, which step() and resume() then keep giving without a register
  // access (the script has none left).
  void fatal(const Error& want) {
    Result<bool> r = false;
    for (int polls = 0; r.has_value() && polls < 100; ++polls) {
      host_.dev.poll_hook();
      r = loop_.step();
      ASSERT_FALSE(r.has_value() && *r) << "the entry was taken";
    }
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), want);
    EXPECT_EQ(loop_.error(), want);
    EXPECT_TRUE(host_.driver.killed());
    const auto again = loop_.step();
    ASSERT_FALSE(again.has_value());
    EXPECT_EQ(again.error(), want);
    const auto resumed = loop_.resume();
    ASSERT_FALSE(resumed.has_value());
    EXPECT_EQ(resumed.error(), want);
  }

  void no_more_records() {
    ASSERT_TRUE(told_.empty()) << "an event of the gateway without its record";
    LogRecord r;
    ASSERT_FALSE(log_->pop(r)) << "a record the model does not have: " << vectors::log_words(r);
  }

  void expect_record(const Words& w) {
    LogRecord r;
    ASSERT_TRUE(log_->pop(r)) << "no record";
    std::string want = w.at(1);
    for (std::size_t i = 2; i < w.size(); ++i) want += " " + w.at(i);
    ASSERT_EQ(vectors::log_words(r), want) << to_string(r);
    EXPECT_EQ(r.n, records_++);
    // Only step() tells its events: a reconcile's, a reset's and a fatal entry's are in the log
    // alone.
    if (r.kind != LogKind::kFate || !polled_) return;
    ASSERT_FALSE(told_.empty()) << "a record of an event step() did not tell: " << to_string(r);
    // The whole event as step() gave it, the fields the model does not have too.
    const OrderEvent e = told_.front();
    told_.pop_front();
    EXPECT_EQ(std::tie(r.fate, r.source, r.rule, r.id, r.user_ref, r.reason, r.lost_by, r.ts),
              std::tie(e.fate, e.source, e.rule, e.id, e.user_ref, e.reason, e.lost_by, e.ts));
    EXPECT_EQ(std::tie(r.side, r.qty, r.price, r.locate),
              std::tie(e.order.side, e.order.qty, e.order.price, e.order.locate));
  }

  void expect(const Words& w) {
    if (w.at(0) == "expect_log") {
      expect_record(w);
      return;
    }
    const Symbol& s = host_.symbols.at(vectors::parse_hex(w.at(1)));
    const Numbers want = numbers(w, 2);
    if (w.at(0) == "expect_state") {
      EXPECT_EQ(std::to_underlying(s.state.closed()), want.at(0));
    } else if (w.at(0) == "expect_taker") {
      ASSERT_TRUE(s.taker.has_value());
      ASSERT_EQ(state_of(*s.taker), want);  // NOLINT(bugprone-unchecked-optional-access): checked
    } else if (w.at(0) == "expect_imbalance") {
      ASSERT_TRUE(s.imbalance.has_value());
      ASSERT_EQ(state_of(*s.imbalance),  // NOLINT(bugprone-unchecked-optional-access): checked
                want);
    } else {
      FAIL() << w.at(0);
    }
  }

  std::unique_ptr<LogQueue> log_ = std::make_unique<LogQueue>();
  uint64_t records_ = 0;
  std::deque<OrderEvent> told_;  // by step(), not compared with their records yet
  bool polled_ = false;          // the last action was a poll
  Host host_;
  Loop loop_;
  Book twin_;  // takes the entries loop_ took
};

// The script and the most ring entries the device writes per poll.
// The name is a string_view: GCC 14.2 on arm64 crashes on testing::Combine with a std::string.
class LoopReplay : public testing::TestWithParam<std::tuple<std::string_view, unsigned>> {};

TEST_P(LoopReplay, GivesTheModelsRegisterAccessesAndState) {
  const auto& [name, pace] = GetParam();
  Player p(std::string(name), pace);
  std::size_t actions = 0;
  ASSERT_NO_FATAL_FAILURE(p.run(actions));
  EXPECT_GT(actions, 2U);
}

// test_loop_vectors.py checks that these are the generator's scripts.
INSTANTIATE_TEST_SUITE_P(
    Scripts, LoopReplay,
    testing::Combine(testing::Values("day", "reset", "random_0", "random_1", "random_2", "random_3",
                                     "random_4", "random_5", "random_6", "random_7", "random_8",
                                     "random_9", "random_10", "random_11", "fatal_ring",
                                     "fatal_state", "fatal_gateway", "fatal_taker", "fatal_book"),
                     testing::Values(1U, 16U)),
    [](const auto& test) {
      return std::format("{}_pace_{}", std::get<0>(test.param), std::get<1>(test.param));
    });

// create() refuses strategies that do not fit their symbol, the book or each other.
TEST(Loop, CreateChecksTheStrategies) {
  Host h("fatal_ring", 1);
  ASSERT_TRUE(h.loop().has_value());
  const auto error_of = [&h](std::vector<Symbol> symbols) -> std::optional<Error> {
    const auto r = Loop::create(h.driver, h.ring, h.gateway, h.book, symbols);
    if (r) return std::nullopt;
    return r.error();
  };
  const auto bad = [](uint32_t field, uint32_t value) {
    return std::optional<Error>(
        Error{.code = Error::Code::kStrategyConfig, .addr = field, .value = value});
  };
  const uint16_t loc = h.symbols.at(0).state.locate();
  const uint16_t loc2 = h.symbols.at(1).state.locate();
  const itch::Stock stock = h.symbols.at(0).state.stock();
  const auto taker = h.symbols.at(0).taker;
  const auto imbalance = h.symbols.at(0).imbalance;
  const auto symbol = [](uint16_t locate, const itch::Stock& s, const auto& t, const auto& i) {
    return Symbol{.state = TradingState(locate, s), .taker = t, .imbalance = i};
  };
  EXPECT_EQ(error_of({symbol(loc, stock, taker, imbalance)}), std::nullopt);
  EXPECT_EQ(error_of({symbol(loc2, stock, taker, std::nullopt)}), bad(0, loc));
  EXPECT_EQ(error_of({symbol(loc2, stock, std::nullopt, imbalance)}), bad(0, loc));
  EXPECT_EQ(error_of({symbol(loc, itch::Stock{'X'}, std::nullopt, imbalance)}), bad(1, loc));
  EXPECT_EQ(
      error_of({symbol(loc, stock, taker, std::nullopt), symbol(loc, stock, taker, std::nullopt)}),
      bad(1, 3));

  constexpr uint16_t kNotBooked = 77;
  auto other = must(Imbalance::create({.locate = kNotBooked,
                                       .stock = stock,
                                       .qty = 1,
                                       .enter = 2,
                                       .exit = 1,
                                       .max_spread = 1,
                                       .max_buy = 0,
                                       .inventory = 0}));
  EXPECT_EQ(error_of({symbol(kNotBooked, stock, std::nullopt, std::optional(other))}),
            bad(0, kNotBooked));
}

TEST(Loop, CreateNeedsAnOrderPath) {
  Host h("fatal_ring", 1);
  Config config = h.driver.config();
  config.order.reset();
  Driver driver(h.dev, config);
  const auto r = Loop::create(driver, h.ring, h.gateway, h.book, h.symbols);
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(),
            (Error{.code = Error::Code::kNoOrderPath, .addr = csr::kRiskCtrl.addr(), .value = 0}));
}

}  // namespace
}  // namespace hft::apps

// The strategies' lines of a vector file (firmware/tb/common/loop_vectors.py's format, also in
// loop_real.py; audit/24 S6, S7): the symbols and their strategies, and a strategy's state as the
// tests compare it. Header-only: hft_vectors does not link hft_apps, the programs that use it do.
// Test-side code: errors are vectors::Error exceptions.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "exposure.hpp"
#include "hft/book.hpp"
#include "hft/error.hpp"
#include "hft/itch.hpp"
#include "imbalance.hpp"
#include "log_record.hpp"
#include "loop.hpp"
#include "threshold_taker.hpp"
#include "trading_state.hpp"
#include "vectors.hpp"

namespace hft::vectors {

using Numbers = std::vector<uint64_t>;

// The words from i on, as hex numbers.
inline Numbers numbers(const std::vector<std::string>& words, std::size_t i) {
  Numbers out;
  for (; i < words.size(); ++i) out.push_back(parse_hex(words[i]));
  return out;
}

template <class T>
T created(Result<T> r) {
  if (!r) throw Error("a strategy's line: " + to_string(r.error()));
  return *std::move(r);
}

// The `symbol <locate> <stock>` lines, each with the `taker` and `imbalance` lines after it.
inline std::vector<apps::Symbol> symbols_of(const std::vector<Line>& lines) {
  std::vector<apps::Symbol> out;
  for (const auto& l : lines) {
    const std::string& command = l.words.at(0);
    if (command == "symbol") {
      const auto bytes = parse_bytes(l.words.at(2));
      itch::Stock stock{};
      if (bytes.size() != stock.size()) throw Error("a stock is 8 bytes");
      std::ranges::copy(bytes, stock.begin());
      const auto locate = static_cast<uint16_t>(parse_hex(l.words.at(1)));
      out.push_back({.state = apps::TradingState(locate, stock),
                     .taker = std::nullopt,
                     .imbalance = std::nullopt});
    } else if (command == "taker" || command == "imbalance") {
      if (out.empty()) throw Error(command + " before any symbol");
      const Numbers n = numbers(l.words, 1);
      apps::Symbol& s = out.back();
      if (command == "taker") {
        s.taker =
            created(apps::ThresholdTaker::create({.locate = s.state.locate(),
                                                  .slot = static_cast<uint8_t>(n.at(0)),
                                                  .threshold = static_cast<uint32_t>(n.at(1)),
                                                  .min_shares = static_cast<uint32_t>(n.at(2)),
                                                  .qty = static_cast<uint32_t>(n.at(3)),
                                                  .max_buy = n.at(4)}));
      } else {
        s.imbalance = created(apps::Imbalance::create({.locate = s.state.locate(),
                                                       .stock = s.state.stock(),
                                                       .qty = static_cast<uint32_t>(n.at(0)),
                                                       .enter = static_cast<uint32_t>(n.at(1)),
                                                       .exit = static_cast<uint32_t>(n.at(2)),
                                                       .max_spread = static_cast<uint32_t>(n.at(3)),
                                                       .max_buy = n.at(4),
                                                       .inventory = n.at(5)}));
      }
    }
  }
  return out;
}

// expect_taker's fields: run, stopped_by, holds, held, spent.
inline Numbers state_of(const apps::ThresholdTaker& t) {
  return {std::to_underlying(t.state().run()), std::to_underlying(t.state().stopped_by()),
          t.holds(), t.exposure().held(), t.exposure().spent()};
}

// expect_imbalance's fields: run, stopped_by, ready to buy, to sell, held and spent of the buys,
// of the sells, pending, drops (pending order, no room, gateway).
inline Numbers state_of(const apps::Imbalance& s) {
  const apps::Exposure& buys = s.exposure(book::Side::kBid);
  const apps::Exposure& sells = s.exposure(book::Side::kAsk);
  return {std::to_underlying(s.state().run()),
          std::to_underlying(s.state().stopped_by()),
          uint64_t{s.ready(book::Side::kBid)},
          uint64_t{s.ready(book::Side::kAsk)},
          buys.held(),
          buys.spent(),
          sells.held(),
          sells.spent(),
          uint64_t{s.pending()},
          s.drops(apps::Imbalance::Drop::kPending),
          s.drops(apps::Imbalance::Drop::kNoRoom),
          s.drops(apps::Imbalance::Drop::kGateway)};
}

// The errors the scripts name (host fatal, expect_log).
inline const std::map<std::string, hft::Error::Code>& error_codes() {
  static const std::map<std::string, hft::Error::Code> kCodes{
      {"kRingKind", hft::Error::Code::kRingKind},
      {"kItchEntry", hft::Error::Code::kItchEntry},
      {"kUnknownOrder", hft::Error::Code::kUnknownOrder},
      {"kStrategyOrder", hft::Error::Code::kStrategyOrder},
      {"kMailboxFull", hft::Error::Code::kMailboxFull}};
  return kCodes;
}
inline std::string code_name(hft::Error::Code code) {
  for (const auto& [name, c] : error_codes()) {
    if (c == code) return name;
  }
  return "?";
}

// expect_log's words after the command (loop_vectors.py's log()). Only the fields the model has:
// the others are the OrderEvent's own, which log_test.cpp checks.
inline std::string log_words(const apps::LogRecord& r) {
  using apps::LogKind;
  static constexpr std::array<const char*, 7> kCommands{
      "start", "stop", "resume", "confirm_open", "reconcile_begin", "reconcile_end", "after_reset"};
  const std::string error = std::format("{} {:x} {:x}", code_name(r.code), r.addr, r.value);
  const std::string order =
      std::format("{:x} {:x} {:x} {:x}", r.locate, uint32_t{r.side}, r.qty, r.price);
  const char* const command = kCommands.at(std::to_underlying(r.command));
  const auto text = [&] -> std::string {
    switch (r.kind) {
      case LogKind::kState:
        return std::format("state {:x} {:x}", r.locate, std::to_underlying(r.closed));
      case LogKind::kFate:
        return std::format("fate {:x} {:x} {:x} {:x} {:x} {:x}", std::to_underlying(r.fate),
                           std::to_underlying(r.source), r.rule, r.id, std::to_underlying(r.reason),
                           r.qty);
      case LogKind::kRun:
        return std::format("run {:x} {:x} {:x} {:x}", r.locate, std::to_underlying(r.strategy),
                           std::to_underlying(r.run), std::to_underlying(r.reason));
      case LogKind::kBook:
        return std::format("book {:x} {:x}", r.unreliable, uint32_t{r.partial});
      case LogKind::kArm:
        return std::format("arm {:x} {:x}", r.locate, r.rule);
      case LogKind::kDisarm:
        return std::format("disarm {:x} {:x}", r.locate, r.rule);
      case LogKind::kOrder:
        return std::format("order {} {:x}", order, r.id);
      case LogKind::kNoOrder:
        return std::format("noorder {} {}", order, error);
      case LogKind::kCommand:
        return std::format("command {} {:x}", command, r.value);
      case LogKind::kFailed:
        return std::format("failed {} {}", command, error);
      case LogKind::kError:
        return "error " + error;
    }
    throw Error("no such log record kind");
  };
  return std::format("{:x} {}", r.taken, text());
}

// expect_loop <idx>, then per symbol its state's Closed and its imbalance strategy's fields
// (loop_real.py's summary_line).
inline std::string loop_summary_line(uint32_t idx, const std::vector<apps::Symbol>& symbols) {
  std::string out = std::format("expect_loop {:x}", idx);
  for (const apps::Symbol& s : symbols) {
    if (!s.imbalance) throw Error("a summary needs every symbol's imbalance strategy");
    out += std::format(" {:x}", std::to_underlying(s.state.closed()));
    for (const uint64_t v : state_of(*s.imbalance)) out += std::format(" {:x}", v);
  }
  return out;
}

}  // namespace hft::vectors

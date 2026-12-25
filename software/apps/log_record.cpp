// The text of a log record: see log_record.hpp.
#include "log_record.hpp"

#include <array>
#include <cstddef>
#include <format>
#include <string>
#include <string_view>

#include "hft/error.hpp"
#include "hft/order_gateway.hpp"

namespace hft::apps {

namespace {

template <class T, std::size_t kN>
std::string_view name(const std::array<std::string_view, kN>& names, T value) {
  const auto i = static_cast<std::size_t>(value);
  return i < kN ? names[i] : std::string_view("?");
}

using Names = std::string_view;
constexpr std::array<Names, 7> kClosed{
    "open",          "closed: loss",   "closed: not listed",      "closed: wrong symbol",
    "closed: hours", "closed: halted", "closed: operational halt"};
constexpr std::array<Names, 4> kFates{"sent", "rejected", "lost", "unresolved"};
constexpr std::array<Names, 11> kReasons{"",       "KILL",    "TX_OFF",   "INVALID",
                                         "LOCATE", "QTY",     "NOTIONAL", "BUDGET",
                                         "RATE",   "TX_BUSY", "RING_FULL"};
constexpr std::array<Names, 3> kLostBy{"", " by a later send", " by the reconcile"};
constexpr std::array<Names, 2> kStrategies{"taker", "imbalance"};
constexpr std::array<Names, 3> kRuns{"running", "paused", "stopped"};
constexpr std::array<Names, 7> kBook{"reliable",
                                     "unreliable: gap",
                                     "unreliable: overflow",
                                     "unreliable: malformed",
                                     "unreliable: integrity",
                                     "unreliable: capacity",
                                     "unreliable: restart"};
constexpr std::array<Names, 7> kCommands{
    "start", "stop", "resume", "confirm_open", "reconcile_begin", "reconcile_end", "after_reset"};

std::string order(const LogRecord& r) {
  return std::format("{} {} at {}.{:04} locate {}", r.side == 'B' ? "buy" : "sell", r.qty,
                     r.price / 10'000, r.price % 10'000, r.locate);
}

std::string error(const LogRecord& r) {
  return to_string(Error{.code = r.code, .addr = r.addr, .value = r.value});
}

std::string body(const LogRecord& r) {
  switch (r.kind) {
    case LogKind::kState:
      return std::format("symbol {}: {}", r.locate, name(kClosed, r.closed));
    case LogKind::kFate: {
      const std::string who = r.source == OrderSource::kRule ? std::format("rule {}", r.rule)
                                                             : std::format("order {}", r.id);
      const std::string_view why = name(kReasons, r.reason);
      return std::format("{}: {}{}{}{}, {}, user_ref {}, ts {}", who, name(kFates, r.fate),
                         why.empty() ? "" : " ", why, name(kLostBy, r.lost_by), order(r),
                         r.user_ref, r.ts);
    }
    case LogKind::kRun: {
      const std::string_view why = name(kReasons, r.reason);
      return std::format("{} {}: {}{}{}", name(kStrategies, r.strategy), r.locate,
                         name(kRuns, r.run), why.empty() ? "" : " by ", why);
    }
    case LogKind::kBook:
      return std::format("book: {}{}", name(kBook, r.unreliable), r.partial ? ", partial" : "");
    case LogKind::kArm:
      return std::format("rule {}: armed, locate {}", r.rule, r.locate);
    case LogKind::kDisarm:
      return std::format("rule {}: disarmed, locate {}", r.rule, r.locate);
    case LogKind::kOrder:
      return std::format("order {}: to the mailbox, {}", r.id, order(r));
    case LogKind::kNoOrder:
      return std::format("no order: {}, {}", order(r), error(r));
    case LogKind::kCommand:
      return r.command == LogCommand::kConfirmOpen
                 ? std::format("command confirm_open, symbol {}", r.value)
                 : std::format("command {}", name(kCommands, r.command));
    case LogKind::kFailed:
      return std::format("command {} failed: {}", name(kCommands, r.command), error(r));
    case LogKind::kError:
      return std::format("PERMANENT ERROR, killed: {}", error(r));
  }
  return "?";
}

}  // namespace

std::string to_string(const LogRecord& r) { return std::format("[{}] {}", r.taken, body(r)); }

}  // namespace hft::apps

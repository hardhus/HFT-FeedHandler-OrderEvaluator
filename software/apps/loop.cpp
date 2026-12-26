// hft::apps::Loop: see loop.hpp.
#include "loop.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <type_traits>
#include <utility>

#include "hft/book.hpp"
#include "hft/csr.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/order_gateway.hpp"
#include "imbalance.hpp"
#include "log_record.hpp"
#include "run_state.hpp"
#include "threshold_taker.hpp"
#include "trading_state.hpp"

namespace hft::apps {

namespace {

std::unexpected<Error> bad(uint32_t field, uint32_t value) {
  return std::unexpected(
      Error{.code = Error::Code::kStrategyConfig, .addr = field, .value = value});
}

bool top_changed(std::span<const book::Event> events, uint16_t locate) {
  return std::ranges::any_of(events, [locate](const book::Event& e) {
    return e.kind == book::Event::Kind::kTop && e.locate == locate;
  });
}

}  // namespace

Result<Loop> Loop::create(Driver& driver, EventRing& ring, OrderGateway& gateway, Book& book,
                          std::span<Symbol> symbols, LogQueue* log) {
  if (!driver.config().order) {
    return std::unexpected(
        Error{.code = Error::Code::kNoOrderPath, .addr = csr::kRiskCtrl.addr(), .value = 0});
  }
  uint8_t slots = 0;
  for (const Symbol& s : symbols) {
    const uint16_t locate = s.state.locate();
    if (s.taker) {
      const ThresholdTakerConfig& c = s.taker->config();
      if (c.locate != locate) return bad(0, c.locate);
      if ((slots & s.taker->mask()) != 0) return bad(1, c.slot);
      slots |= s.taker->mask();
    }
    if (s.imbalance) {
      const ImbalanceConfig& c = s.imbalance->config();
      if (c.locate != locate || !book.booked(c.locate)) return bad(0, c.locate);
      if (c.stock != s.state.stock()) return bad(1, c.locate);
    }
  }
  return Loop(driver, ring, gateway, book, symbols, log);
}

// ---- the log ----

void Loop::write(LogRecord record) {
  if (log_ == nullptr) return;
  record.taken = static_cast<uint32_t>(ring_->index());
  log_->push(record);
}

void Loop::write_command(LogCommand command, uint32_t value) {
  write({.value = value, .kind = LogKind::kCommand, .command = command});
}

template <class T>
Result<T> Loop::done(LogCommand command, Result<T> result) {
  if (!result) {
    const Error& e = result.error();
    write({.addr = e.addr,
           .value = e.value,
           .kind = LogKind::kFailed,
           .command = command,
           .code = e.code});
  }
  return result;
}

void Loop::write_fate(const OrderEvent& e) {
  if (log_ == nullptr) return;
  write({.id = e.id,
         .ts = e.ts,
         .qty = e.order.qty,
         .price = e.order.price,
         .user_ref = e.user_ref,
         .locate = e.order.locate,
         .kind = LogKind::kFate,
         .side = e.order.side,
         .rule = e.rule,
         .fate = e.fate,
         .source = e.source,
         .reason = e.reason,
         .lost_by = e.lost_by});
}

void Loop::write_order(uint16_t locate, const HostOrder& order, const Result<OrderId>& id) {
  if (log_ == nullptr) return;
  LogRecord r{.qty = order.qty,
              .price = order.price,
              .locate = locate,
              .kind = LogKind::kOrder,
              .side = order.side};
  if (id) {
    r.id = *id;
  } else {
    r.kind = LogKind::kNoOrder;
    r.code = id.error().code;
    r.addr = id.error().addr;
    r.value = id.error().value;
  }
  write(r);
}

Loop::Marks Loop::marks() const {
  const auto& u = book_->unreliable();
  return {.unreliable = u ? std::to_underlying(u->reason) : uint8_t{0},
          .partial = book_->partial()};
}

void Loop::write_marks() {
  if (log_ == nullptr) return;
  const Marks now = marks();
  if (now == marks_) return;
  marks_ = now;
  write({.kind = LogKind::kBook, .unreliable = now.unreliable, .partial = now.partial});
}

template <class F>
auto Loop::watch(Symbol& s, F change) {
  if (log_ == nullptr) return change(s);
  const Closed closed = s.state.closed();
  const Run taker = s.taker ? s.taker->state().run() : Run::kRunning;
  const Run imbalance = s.imbalance ? s.imbalance->state().run() : Run::kRunning;
  const auto written = [&] {
    const uint16_t locate = s.state.locate();
    if (s.state.closed() != closed) {
      write({.locate = locate, .kind = LogKind::kState, .closed = s.state.closed()});
    }
    const auto run = [&](LogStrategy strategy, const RunState& now, Run before) {
      if (now.run() == before) return;
      write({.locate = locate,
             .kind = LogKind::kRun,
             .reason = now.stopped_by(),
             .strategy = strategy,
             .run = now.run()});
    };
    if (s.taker) run(LogStrategy::kTaker, s.taker->state(), taker);
    if (s.imbalance) run(LogStrategy::kImbalance, s.imbalance->state(), imbalance);
  };
  if constexpr (std::is_void_v<decltype(change(s))>) {
    change(s);
    written();
  } else {
    auto result = change(s);
    written();
    return result;
  }
}

std::unexpected<Error> Loop::fail(const Error& error) {
  error_ = error;
  write({.addr = error.addr, .value = error.value, .kind = LogKind::kError, .code = error.code});
  [[maybe_unused]] const auto stopped = halt();  // the first error is the one to tell
  return std::unexpected(error);
}

Result<void> Loop::start() {
  write_command(LogCommand::kStart);
  for (const Symbol& s : symbols_) {
    if (!s.taker) continue;
    if (auto r = driver_->commit_rule(s.taker->config().slot, s.taker->rule()); !r)
      return done(LogCommand::kStart, std::move(r));
  }
  return {};
}

Result<bool> Loop::step() {
  if (error_) return std::unexpected(*error_);
  const auto got = ring_->poll(entry_);
  if (!got) return fail(got.error());
  if (!*got) return false;
  if (const auto r = take(entry_); !r) return fail(r.error());
  return true;
}

Result<void> Loop::take(const Entry& entry) {
  orders_ = {};
  book_events_ = {};
  if (TradingState::reads(entry)) {
    for (Symbol& s : symbols_) {
      auto r = watch(s, [&entry](Symbol& x) { return x.state.on_entry(entry); });
      if (!r) return r;
    }
  }
  const auto orders = gateway_->on_entry(entry);
  if (!orders) return std::unexpected(orders.error());
  orders_ = *orders;
  if (auto r = give(*orders); !r) return r;
  const auto changes = book_->on_entry(entry);
  if (!changes && changes.error().code != Error::Code::kBookCapacity) {
    return std::unexpected(changes.error());
  }
  if (changes) book_events_ = *changes;
  write_marks();
  for (Symbol& s : symbols_) {
    if (auto r = update(s); !r) return r;
    if (!s.imbalance || !changes || !top_changed(*changes, s.state.locate())) continue;
    if (const auto order = s.imbalance->on_top(*book_, s.state.is_open())) {
      const Result<OrderId> id = gateway_->send(*order);
      s.imbalance->on_sent(id);
      write_order(s.state.locate(), *order, id);
    }
  }
  return {};
}

Result<void> Loop::give(std::span<const OrderEvent> events) {
  for (const OrderEvent& e : events) {
    write_fate(e);
    for (Symbol& s : symbols_) {
      auto r = watch(s, [&e](Symbol& x) -> Result<void> {
        if (x.imbalance) x.imbalance->on_order(e);
        if (x.taker) return x.taker->on_order(e);
        return {};
      });
      if (!r) return r;
    }
  }
  return {};
}

Result<void> Loop::update(Symbol& symbol) {
  if (!symbol.taker) return {};
  const auto command = symbol.taker->update(symbol.state.is_open());
  if (!command) return {};
  const uint8_t mask = symbol.taker->mask();
  const bool arm = *command == ThresholdTaker::Command::kArm;
  if (auto r = arm ? driver_->arm_rules(mask) : driver_->disarm_rules(mask); !r) return r;
  if (log_ == nullptr)
    return {};  // before the record is made: this is on the way to the next order
  write({.locate = symbol.state.locate(),
         .kind = arm ? LogKind::kArm : LogKind::kDisarm,
         .rule = symbol.taker->config().slot});
  return {};
}

Result<void> Loop::update_all() {
  for (Symbol& s : symbols_) {
    if (auto r = update(s); !r) return r;
  }
  return {};
}

Result<void> Loop::pause_all() {
  for (Symbol& s : symbols_) {
    watch(s, [](Symbol& x) {
      if (x.taker) x.taker->pause();
      if (x.imbalance) x.imbalance->pause();
    });
  }
  return update_all();
}

Result<void> Loop::stop() {
  write_command(LogCommand::kStop);
  return done(LogCommand::kStop, halt());
}

Result<void> Loop::halt() {
  const auto killed = driver_->set_kill(true);
  const auto paused = pause_all();
  return killed ? paused : killed;
}

Result<void> Loop::resume() {
  write_command(LogCommand::kResume);
  if (error_) return done(LogCommand::kResume, Result<void>(std::unexpected(*error_)));
  if (auto r = driver_->set_kill(false); !r) return done(LogCommand::kResume, std::move(r));
  for (Symbol& s : symbols_) {
    watch(s, [](Symbol& x) {
      if (x.taker) x.taker->resume();
      if (x.imbalance) x.imbalance->resume();
    });
  }
  return done(LogCommand::kResume, update_all());
}

Result<void> Loop::confirm_open(std::size_t symbol) {
  write_command(LogCommand::kConfirmOpen, static_cast<uint32_t>(symbol));
  if (driver_->emergency_killed()) {
    return done(
        LogCommand::kConfirmOpen,
        Result<void>(std::unexpected(Error{
            .code = Error::Code::kEmergencyKilled, .addr = csr::kRiskCtrl.addr(), .value = 0})));
  }
  watch(symbols_[symbol], [](Symbol& x) { x.state.confirm_open(); });
  return done(LogCommand::kConfirmOpen, update_all());
}

Result<uint32_t> Loop::reconcile_begin() {
  write_command(LogCommand::kReconcileBegin);
  if (auto r = pause_all(); !r)
    return done(LogCommand::kReconcileBegin, Result<uint32_t>(std::unexpected(r.error())));
  return done(LogCommand::kReconcileBegin, gateway_->reconcile_begin(*driver_));
}

Result<void> Loop::reconcile_end() {
  write_command(LogCommand::kReconcileEnd);
  return done(LogCommand::kReconcileEnd, settle());
}

Result<void> Loop::settle() {
  const auto lost = gateway_->reconcile_end(static_cast<uint32_t>(ring_->index()));
  if (!lost) return std::unexpected(lost.error());
  if (auto r = give(*lost); !r) return r;
  for (Symbol& s : symbols_) {
    if (!s.taker) continue;
    if (auto r = s.taker->reconciled(); !r) return r;
  }
  return {};
}

Result<void> Loop::after_reset() {
  write_command(LogCommand::kAfterReset);
  const auto unresolved = gateway_->after_reset(*driver_, *ring_);
  if (!unresolved)
    return done(LogCommand::kAfterReset, Result<void>(std::unexpected(unresolved.error())));
  if (auto r = give(*unresolved); !r) return done(LogCommand::kAfterReset, std::move(r));
  for (Symbol& s : symbols_) {
    watch(s, [](Symbol& x) {
      if (x.taker) x.taker->after_reset();
      if (x.imbalance) x.imbalance->pause();
      x.state.restart();
    });
  }
  book_->restart();
  write_marks();
  return {};
}

}  // namespace hft::apps

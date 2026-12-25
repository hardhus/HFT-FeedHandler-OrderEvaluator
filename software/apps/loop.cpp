// hft::apps::Loop: see loop.hpp.
#include "loop.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

#include "hft/book.hpp"
#include "hft/csr.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/order_gateway.hpp"
#include "imbalance.hpp"
#include "threshold_taker.hpp"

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
                          std::span<Symbol> symbols) {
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
  return Loop(driver, ring, gateway, book, symbols);
}

std::unexpected<Error> Loop::fail(const Error& error) {
  error_ = error;
  [[maybe_unused]] const auto stopped = stop();  // the first error is the one to tell
  return std::unexpected(error);
}

Result<void> Loop::start() {
  for (const Symbol& s : symbols_) {
    if (!s.taker) continue;
    if (auto r = driver_->commit_rule(s.taker->config().slot, s.taker->rule()); !r) return r;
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
      if (auto r = s.state.on_entry(entry); !r) return r;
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
  for (Symbol& s : symbols_) {
    if (auto r = update(s); !r) return r;
    if (!s.imbalance || !changes || !top_changed(*changes, s.state.locate())) continue;
    if (const auto order = s.imbalance->on_top(*book_, s.state.is_open())) {
      s.imbalance->on_sent(gateway_->send(*order));
    }
  }
  return {};
}

Result<void> Loop::give(std::span<const OrderEvent> events) {
  for (const OrderEvent& e : events) {
    for (Symbol& s : symbols_) {
      if (s.imbalance) s.imbalance->on_order(e);
      if (!s.taker) continue;
      if (auto r = s.taker->on_order(e); !r) return r;
    }
  }
  return {};
}

Result<void> Loop::update(Symbol& symbol) {
  if (!symbol.taker) return {};
  const auto command = symbol.taker->update(symbol.state.is_open());
  if (!command) return {};
  const uint8_t mask = symbol.taker->mask();
  return *command == ThresholdTaker::Command::kArm ? driver_->arm_rules(mask)
                                                   : driver_->disarm_rules(mask);
}

Result<void> Loop::update_all() {
  for (Symbol& s : symbols_) {
    if (auto r = update(s); !r) return r;
  }
  return {};
}

Result<void> Loop::pause_all() {
  for (Symbol& s : symbols_) {
    if (s.taker) s.taker->pause();
    if (s.imbalance) s.imbalance->pause();
  }
  return update_all();
}

Result<void> Loop::stop() {
  const auto killed = driver_->set_kill(true);
  const auto paused = pause_all();
  return killed ? paused : killed;
}

Result<void> Loop::resume() {
  if (error_) return std::unexpected(*error_);
  if (auto r = driver_->set_kill(false); !r) return r;
  for (Symbol& s : symbols_) {
    if (s.taker) s.taker->resume();
    if (s.imbalance) s.imbalance->resume();
  }
  return update_all();
}

Result<void> Loop::confirm_open(std::size_t symbol) {
  symbols_[symbol].state.confirm_open();
  return update_all();
}

Result<uint32_t> Loop::reconcile_begin() {
  if (auto r = pause_all(); !r) return std::unexpected(r.error());
  return gateway_->reconcile_begin(*driver_);
}

Result<void> Loop::reconcile_end() {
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
  const auto unresolved = gateway_->after_reset(*driver_, *ring_);
  if (!unresolved) return std::unexpected(unresolved.error());
  if (auto r = give(*unresolved); !r) return r;
  for (Symbol& s : symbols_) {
    if (s.taker) s.taker->after_reset();
    if (s.imbalance) s.imbalance->pause();
    s.state.restart();
  }
  book_->restart();
  return {};
}

}  // namespace hft::apps

// hft::apps::Loop (audit/24 §2.8): what the host does with each ring entry. It takes the entry from
// the EventRing and gives it, in this order, to the trading state of every symbol, the order
// gateway (its events to every strategy), the book, and then per symbol to the threshold taker and,
// when the entry changed the best level of the symbol's locate, to the imbalance strategy. Their
// commands go to the Driver and their orders to the gateway at once. The golden is
// firmware/tb/model/host_loop.py.
//
// A permanent error (the ring's, the gateway's, a broken ITCH entry, an order no strategy could
// have sent, a refused register command) sets the kill switch, pauses every strategy and is
// returned by every later step() and resume(): the host cannot tell any more what it holds.
// kBookCapacity is not one: the book marks itself unreliable, so the strategies on it stay silent,
// and the threshold taker, which does not use the book, goes on.
//
// The owner: Driver::load(), create(), start(), then Device::poll_hook() and step() in a loop. It
// looks at RESET_SEEN itself (slow path). After a reset: step() until it gives false,
// after_reset(), Driver::load(), EventRing::restart(), add_budget(), resume(); the trading states
// and the book stay marked as after any loss. Sequence numbers that go back without a Start of
// Messages need Book::reset() and new TradingStates (their own headers say why).
//
// With a LogQueue every order, change of state, command and the permanent error goes to it as a
// record (log_record.hpp).
//
// The parts outlive the loop, and only the loop gives them entries. One thread calls all of this:
// hot_thread.hpp has that thread. Hot path (step()): no
// allocation, no exception; the virtual calls are the register accesses.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>

#include "hft/book.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/order_gateway.hpp"
#include "imbalance.hpp"
#include "log_record.hpp"
#include "threshold_taker.hpp"
#include "trading_state.hpp"

namespace hft::apps {

// One locate and the strategies that trade it.
struct Symbol {
  TradingState state;
  std::optional<ThresholdTaker> taker;
  std::optional<Imbalance> imbalance;
};

class Loop {
 public:
  // kNoOrderPath without an order path in the Config. kStrategyConfig (addr: the field's place in
  // the strategy's config, value: its value, for the stock the locate) for a strategy whose locate
  // or stock is not its symbol's, an imbalance strategy whose locate is not booked, or a taker
  // whose slot another one has.
  static Result<Loop> create(Driver& driver, EventRing& ring, OrderGateway& gateway, Book& book,
                             std::span<Symbol> symbols, LogQueue* log = nullptr);

  // Once, after the first load: every taker's rule to its slot, disarmed (N5).
  Result<void> start();

  // The next ring entry: true when one was taken, false when none is in memory yet.
  Result<bool> step();

  // kill = 1, then every strategy paused and the rules disarmed.
  Result<void> stop();
  // kill = 0, then every strategy that is not stopped goes on. The Driver's errors (kUserrefStale)
  // leave them paused.
  Result<void> resume();
  // The operator's word that this symbol is open (TradingState::confirm_open()); refused
  // (kEmergencyKilled) after Driver::emergency_kill().
  Result<void> confirm_open(std::size_t symbol);

  // Settles every order whose fate the ring did not tell (OrderGateway::reconcile_begin()): pauses
  // every strategy and leaves the core killed. The index step() must reach before reconcile_end(),
  // which then frees what the takers still held; resume() goes on.
  Result<uint32_t> reconcile_begin();
  Result<void> reconcile_end();

  // After a reset, with the ring read to its end, before Driver::load(): the orders whose fate the
  // reset erased count as filled; every strategy is paused and the next UserRefNum set
  // (OrderGateway::after_reset(), whose errors change nothing here).
  Result<void> after_reset();

  [[nodiscard]] std::size_t symbols() const { return symbols_.size(); }
  [[nodiscard]] const std::optional<Error>& error() const { return error_; }  // the permanent one

  // What the last step() that took an entry saw, for an owner that logs or checks it: the entry,
  // the gateway's events of it and the book's (none on a capacity error). Valid until the next
  // step(); after an error, whatever the step reached.
  [[nodiscard]] const Entry& entry() const { return entry_; }
  [[nodiscard]] std::span<const OrderEvent> orders() const { return orders_; }
  [[nodiscard]] std::span<const book::Event> book_events() const { return book_events_; }

 private:
  Loop(Driver& driver, EventRing& ring, OrderGateway& gateway, Book& book,
       std::span<Symbol> symbols, LogQueue* log)
      : driver_(&driver),
        ring_(&ring),
        gateway_(&gateway),
        book_(&book),
        symbols_(symbols),
        log_(log),
        marks_(marks()) {}

  // The book's marks, as a kBook record has them.
  struct Marks {
    uint8_t unreliable;
    bool partial;
    friend bool operator==(const Marks&, const Marks&) = default;
  };

  std::unexpected<Error> fail(const Error& error);
  Result<void> halt();  // stop() without its record
  Result<void> take(const Entry& entry);
  Result<void> give(std::span<const OrderEvent> events);
  Result<void> settle();                // reconcile_end() without its records
  Result<void> update(Symbol& symbol);  // the taker's command, if any
  Result<void> update_all();
  Result<void> pause_all();

  // The log. Without a queue none of them does anything.
  void write(LogRecord record);
  void write_command(LogCommand command, uint32_t value = 0);
  // Passes the result of a command on, its error written.
  template <class T>
  Result<T> done(LogCommand command, Result<T> result);
  void write_fate(const OrderEvent& event);
  void write_order(uint16_t locate, const HostOrder& order, const Result<OrderId>& id);
  void write_marks();
  // Calls change(symbol), then writes what it changed: the trading state, then the strategies.
  template <class F>
  auto watch(Symbol& symbol, F change);
  [[nodiscard]] Marks marks() const;

  Driver* driver_;
  EventRing* ring_;
  OrderGateway* gateway_;
  Book* book_;
  std::span<Symbol> symbols_;
  LogQueue* log_;
  Marks marks_;  // as last written
  std::optional<Error> error_;
  Entry entry_;
  std::span<const OrderEvent> orders_;
  std::span<const book::Event> book_events_;
};

}  // namespace hft::apps

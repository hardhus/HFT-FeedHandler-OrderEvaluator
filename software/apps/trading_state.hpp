// hft::apps::TradingState (audit/24 §2.6, N3, N4, N7, S2-c, S2-d): whether one symbol may be
// traded now, from the ring's entries. The golden is TradingState in
// firmware/tb/model/host_strategy.py, written from TotalView-ITCH 5.0; this follows it rule for
// rule.
//
// Open only when all of this holds; closed() gives the first that does not:
// - nothing was lost since the day's Start of Messages (S 'O') or confirm_open(). An entry with
//   overflow_before, a GAP entry, a ring restart or a MALFORMED S, R, H or h of any locate may hide
//   a halt or the close. A GAP whose packet held the day's S 'O' does not count: what it misses is
//   from the day before (the book's S4-c rule, hft/book.hpp).
// - the day's Stock Directory (R) gave the locate the symbol: locates are assigned anew every day.
//   One R that names another symbol keeps it closed for the day.
// - the market hours are on: S 'Q' came, and no 'M', 'E' or 'C' after it.
// - the last Stock Trading Action (H) is 'T'; none yet counts as halted (specification 1.2.2).
// - no Operational Halt (h) of Nasdaq is on; it and H never lift each other (1.2.8).
//
// on_entry() takes every ring entry, of every kind, in ring order; those reads() is false for
// change nothing and may be left out. Nothing is allocated or thrown. Sequence numbers that go back
// without an S 'O' need a new TradingState, as the book needs a reset().
#pragma once

#include <cstdint>
#include <optional>

#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/itch.hpp"

namespace hft::apps {

// Why the symbol may not be traded (the model's Closed).
enum class Closed : uint8_t {
  kOpen = 0,
  kLoss = 1,
  kNotListed = 2,  // no R of the locate yet
  kWrongSymbol = 3,
  kHours = 4,
  kHalted = 5,
  kOpHalted = 6,
};

class TradingState {
 public:
  TradingState(uint16_t locate, const itch::Stock& stock) : locate_(locate), stock_(stock) {}

  // Whether on_entry() may change a state: the loss flag, a GAP entry, an S, R, H or h. The same
  // answer for every symbol, so an owner of many asks once per entry and gives on_entry() only
  // these.
  [[nodiscard]] static bool reads(const Entry& entry);

  // itch::decode's kItchEntry (the core broke the entry format) for an S, R, H or h; it also counts
  // as a loss. Not kept: the next entry is taken.
  Result<void> on_entry(const Entry& entry);

  // With EventRing::restart(): entries may have been lost.
  void restart() { day_.lost = true; }

  // The operator's word, from another source, that the market and the symbol are open (S2-d): it
  // clears the loss and both halts and turns the hours on. It does not replace the day's R.
  void confirm_open();

  [[nodiscard]] Closed closed() const;
  [[nodiscard]] uint16_t locate() const { return locate_; }
  [[nodiscard]] const itch::Stock& stock() const { return stock_; }
  [[nodiscard]] bool is_open() const { return closed() == Closed::kOpen; }

 private:
  // What the day's Stock Directory said of the locate.
  enum class Listing : uint8_t { kNone, kMatch, kOther };
  struct Day {
    bool lost = false;
    Listing listing = Listing::kNone;
    bool hours = false;
    bool trading = false;
    bool op_halted = false;
  };

  void on(const itch::SystemEvent& m);
  void on(const itch::StockDirectory& m);
  void on(const itch::TradingAction& m);
  void on(const itch::OperationalHalt& m);
  void on(const itch::Other& m);
  template <class M>
  void on(const M& /*m*/) {}  // never in the raw entries on_entry() decodes

  uint16_t locate_;
  itch::Stock stock_;
  Day day_;
  std::optional<uint64_t> day_seq_;  // the seq of the day's S 'O'
};

}  // namespace hft::apps

// What the loop's benchmark (loop_bench.cpp) and the latency program (latency.cpp) share: the
// host's parts on a device that is no board, a trading day of the streams in book_stream.hpp, and
// the check that the strategies did what the stream asks for.
//
// 64 locates are booked; the first ones are traded, each with an imbalance strategy, the first also
// with a threshold taker.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "book_stream.hpp"
#include "gen/event_desc.h"
#include "hft/book.hpp"
#include "hft/config.hpp"
#include "hft/device.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/itch.hpp"
#include "hft/order_gateway.hpp"
#include "imbalance.hpp"
#include "log_record.hpp"
#include "loop.hpp"
#include "threshold_taker.hpp"
#include "trading_state.hpp"

namespace hft::bench {

using book::Side;

inline constexpr std::string_view kPrefix = "BN";
inline constexpr uint8_t kSlot = 3;
inline constexpr uint32_t kQty = 100;
inline constexpr uint64_t kLimit = uint64_t{1} << 40;   // shares: never reached
inline constexpr std::string_view kStock = "BENCH   ";  // of every locate
inline constexpr uint16_t kTraded = 1;                  // the locate of the orders

// What a run must have sent.
struct Expected {
  uint64_t host = 0;  // orders of the imbalance strategy of kTraded
  uint64_t rule = 0;  // orders of the taker's rule
};

struct BookSize {
  std::size_t levels = 4096;
  std::size_t orders = std::size_t{1} << 17;
};

// The host's parts. It must not move: they keep references to each other.
struct Day {
  Day(Device& dev, unsigned log2) : device(&dev), driver(dev, config(log2)) {}

  static Config config(unsigned log2) {
    Config c;
    c.ring.size_log2 = log2;
    c.order.emplace().userref_next = 1;
    return c;
  }

  Device* device;
  Driver driver;
  std::unique_ptr<EventRing> ring;
  std::unique_ptr<Book> book;
  std::unique_ptr<OrderGateway> gateway;
  std::vector<apps::Symbol> symbols;
  uint32_t enter = 800;  // the imbalance strategies' threshold; 1000: they never send an order
  std::unique_ptr<apps::Loop> loop;
  apps::LogQueue* log = nullptr;  // the loop's, from the next new_day() on
  Expected expected;
  std::string error;
};

inline bool failed(Day& d, const Error& error) {
  d.error = to_string(error);
  return false;
}

template <class T>
inline bool keep(Day& d, std::unique_ptr<T>& to, Result<T>&& from) {
  if (!from) return failed(d, from.error());
  to = std::make_unique<T>(*std::move(from));
  return true;
}

inline itch::Stock stock() {
  itch::Stock s{};
  std::ranges::copy(kStock, s.begin());
  return s;
}

inline bool make_symbols(Day& d, std::size_t n) {
  d.symbols.clear();
  for (std::size_t i = 0; i < n; ++i) {
    const auto locate = static_cast<uint16_t>(i + 1);
    const auto imbalance = apps::Imbalance::create({.locate = locate,
                                                    .stock = stock(),
                                                    .qty = kQty,
                                                    .enter = d.enter,
                                                    .exit = 200,
                                                    .max_spread = 200,
                                                    .max_buy = kLimit,
                                                    .inventory = kLimit});
    if (!imbalance) return failed(d, imbalance.error());
    apps::Symbol s{.state = apps::TradingState(locate, stock()),
                   .taker = std::nullopt,
                   .imbalance = *imbalance};
    if (locate == kTraded) {
      const auto taker = apps::ThresholdTaker::create({.locate = locate,
                                                       .slot = kSlot,
                                                       .threshold = kTop,
                                                       .min_shares = 1,
                                                       .qty = kQty,
                                                       .max_buy = kLimit});
      if (!taker) return failed(d, taker.error());
      s.taker = *taker;
    }
    d.symbols.push_back(s);
  }
  return true;
}

// Every part but the loop, which new_day() makes.
inline bool make_parts(Day& d, unsigned log2, const BookSize& size, std::size_t symbols) {
  std::vector<uint16_t> locates(kLocates);
  std::ranges::iota(locates, uint16_t{1});
  return keep(d, d.ring, EventRing::create(*d.device, log2)) &&
         keep(d, d.book,
              Book::create({.locates = locates, .levels = size.levels, .orders = size.orders})) &&
         keep(d, d.gateway, OrderGateway::create(*d.device, {.prefix = kPrefix})) &&
         make_symbols(d, symbols);
}

// A new day at the ring's first entry.
inline bool new_day(Day& d) {
  const std::size_t n = d.symbols.size();
  d.loop = nullptr;
  Book& book = *d.book;
  book.reset();
  d.ring->restart();
  if (!keep(d, d.gateway, OrderGateway::create(*d.device, {.prefix = kPrefix})) ||
      !make_symbols(d, n) ||
      !keep(d, d.loop, apps::Loop::create(d.driver, *d.ring, *d.gateway, book, d.symbols, d.log))) {
    return false;
  }
  if (const auto r = d.loop->start(); !r) return failed(d, r.error());
  return true;
}

// Empty when the strategies did what the stream asks for.
inline std::string_view wrong(const Day& d) {
  const book::Summary s = d.book->summary();
  const auto count = [&s](book::Count c) { return s.counts.at(static_cast<std::size_t>(c)); };
  if (count(book::Count::kUnknownRef) != 0 || count(book::Count::kIntegrity) != 0 || s.unreliable) {
    return "the stream gave an unknown reference or a mark";
  }
  for (const apps::Symbol& symbol : d.symbols) {
    if (!symbol.state.is_open()) return "a symbol is not open";
    if (!symbol.imbalance) return "a symbol has no strategy";
    const apps::Imbalance& i = *symbol.imbalance;
    const uint64_t orders = symbol.state.locate() == kTraded ? d.expected.host : 0;
    if (!i.state().running() || i.pending() || i.exposure(Side::kBid).spent() != orders * kQty ||
        i.exposure(Side::kAsk).spent() != 0 ||
        std::ranges::any_of(
            std::array{apps::Imbalance::Drop::kPending, apps::Imbalance::Drop::kNoRoom,
                       apps::Imbalance::Drop::kGateway},
            [&i](apps::Imbalance::Drop why) { return i.drops(why) != 0; })) {
      return "the imbalance strategy did not send the stream's orders";
    }
    if (symbol.taker && (symbol.taker->exposure().spent() != d.expected.rule * kQty ||
                         symbol.taker->holds() != 1)) {
      return "the taker did not arm its rule once per order";
    }
  }
  return {};
}

// The entry as entry k of a ring, both control bytes set. The common fields lie at the same place
// in every kind.
inline desc::EosEntry stamped(const Entry& entry, uint32_t k, unsigned log2) {
  auto e = entry.as<desc::EosEntry>();
  e.ring_idx = k;
  const bool phase = ((k >> log2) & 1U) == 0;
  e.ctrl0 = e.ctrl1 = static_cast<uint8_t>(desc::kVersion | (phase ? desc::kCtrlPhase : 0U));
  return e;
}

// The day's warm-up: every order is on the book before the market opens.
inline Gen warm_up(std::size_t symbols, std::size_t live = kLive) {
  Gen g(*kProfiles[0].dist, live);
  g.open();
  for (std::size_t i = 0; i < symbols; ++i) {
    const auto locate = static_cast<uint16_t>(i + 1);
    g.admin('R', locate, kStock, itch::detail::kLenR);
    g.admin('H', locate, std::string(kStock) + "T", itch::detail::kLenH);
  }
  while (g.live().size() < live) g.add_random();
  g.system('Q');
  return g;
}

}  // namespace hft::bench

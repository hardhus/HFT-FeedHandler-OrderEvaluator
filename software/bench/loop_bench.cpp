// hft::apps::Loop (audit/24 S9): step() per ring entry, the host's whole chain: poll(), the trading
// states, the order gateway, the book, the strategies and their register writes. The entries are
// made here (book_stream.hpp) and lie in the ring before the time starts; the device only counts
// the writes (bench_device.hpp says what a board adds). So these numbers are the software's floor,
// not a tick-to-trade latency.
//
// 64 locates are booked; the first `symbols` of them are traded, each with an imbalance strategy,
// the first also with a threshold taker. Every iteration starts a new day: the book reset, a new
// gateway and new strategies, then the warm-up (the day's R and H, 400 live orders per locate, the
// taker's first arm) outside the time. The market opens last, so the warm-up sends nothing.
//
// BM_LoopMix: the 2019 mix, no order: the prices keep the two best levels about even. The first
// argument is `symbols`, since every entry visits every symbol.
// BM_LoopAddDelete: a small Add at the best bid and its Delete, no order.
// BM_LoopOrder: a large Add at the best bid, on which the imbalance strategy sends an order; the
// order's ORDER_SENT; the large order's Delete, which makes the strategy ready again.
// BM_LoopRearm: the ORDER_SENT of the taker's rule, on which the taker arms the rule again.
//
// Each benchmark's own check, after every iteration: the strategies sent exactly the orders the
// stream asks for, and at the end the symbols are open, nothing is under way, and the book has no
// mark. `just bench` runs them; the numbers are not a gate (audit/17 section 5).
#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "bench_device.hpp"
#include "benchmarks.hpp"
#include "book_stream.hpp"
#include "gen/event_desc.h"
#include "hft/book.hpp"
#include "hft/config.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/itch.hpp"
#include "hft/order_gateway.hpp"
#include "hft/ring_region.hpp"
#include "imbalance.hpp"
#include "loop.hpp"
#include "threshold_taker.hpp"
#include "trading_state.hpp"

namespace {

namespace apps = hft::apps;
namespace desc = hft::desc;
using Clock = std::chrono::steady_clock;
using hft::bench::BenchDevice;
using hft::bench::Gen;
using hft::bench::kLive;
using hft::bench::kLocates;
using hft::bench::kProfiles;
using hft::bench::kTop;
using hft::book::Side;

constexpr unsigned kLog2 = 16;  // 65 536 entries, 8 MiB: the warm-up and the run
constexpr std::size_t kRun = std::size_t{1} << 15;  // entries timed per iteration, about
constexpr std::size_t kLevels = 4096;
constexpr std::size_t kOrders = std::size_t{1} << 17;
constexpr uint32_t kMboxSpace = 16;  // the mailbox always has room
constexpr std::string_view kPrefix = "BN";
constexpr uint8_t kSlot = 3;
constexpr uint32_t kQty = 100;
constexpr uint64_t kLimit = uint64_t{1} << 40;   // shares: never reached
constexpr uint64_t kLargeOrder = 2'000'000;      // far above a level's shares
constexpr std::string_view kStock = "BENCH   ";  // of every locate
constexpr uint16_t kTraded = 1;                  // the locate of the orders

// What a run must have sent.
struct Expected {
  uint64_t host = 0;  // orders of the imbalance strategy of kTraded
  uint64_t rule = 0;  // orders of the taker's rule
};

// On the heap, so it never moves: the parts keep references to each other.
struct Fixture {
  explicit Fixture(hft::RingRegion region)
      : dev(std::move(region), kMboxSpace), driver(dev, config()) {}

  static hft::Config config() {
    hft::Config c;
    c.ring.size_log2 = kLog2;
    c.order.emplace().userref_next = 1;
    return c;
  }

  BenchDevice dev;
  hft::Driver driver;
  std::unique_ptr<hft::EventRing> ring;
  std::unique_ptr<hft::Book> book;
  std::unique_ptr<hft::OrderGateway> gateway;
  std::vector<apps::Symbol> symbols;
  std::unique_ptr<apps::Loop> loop;
  std::size_t warm = 0, run = 0;  // entries
  Expected expected;
  std::string error;
};

bool failed(Fixture& f, const hft::Error& error) {
  f.error = hft::to_string(error);
  return false;
}

template <class T>
bool keep(Fixture& f, std::unique_ptr<T>& to, hft::Result<T>&& from) {
  if (!from) return failed(f, from.error());
  to = std::make_unique<T>(*std::move(from));
  return true;
}

hft::itch::Stock stock() {
  hft::itch::Stock s{};
  std::ranges::copy(kStock, s.begin());
  return s;
}

bool make_symbols(Fixture& f, std::size_t n) {
  f.symbols.clear();
  for (std::size_t i = 0; i < n; ++i) {
    const auto locate = static_cast<uint16_t>(i + 1);
    const auto imbalance = apps::Imbalance::create({.locate = locate,
                                                    .stock = stock(),
                                                    .qty = kQty,
                                                    .enter = 800,
                                                    .exit = 200,
                                                    .max_spread = 200,
                                                    .max_buy = kLimit,
                                                    .inventory = kLimit});
    if (!imbalance) return failed(f, imbalance.error());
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
      if (!taker) return failed(f, taker.error());
      s.taker = *taker;
    }
    f.symbols.push_back(s);
  }
  return true;
}

// A new day at the ring's first entry, played to the end of the warm-up.
bool new_day(Fixture& f) {
  const std::size_t n = f.symbols.size();
  f.loop = nullptr;
  hft::Book& book = *f.book;
  book.reset();
  f.ring->restart();
  if (!keep(f, f.gateway, hft::OrderGateway::create(f.dev, {.prefix = kPrefix})) ||
      !make_symbols(f, n) ||
      !keep(f, f.loop, apps::Loop::create(f.driver, *f.ring, *f.gateway, book, f.symbols))) {
    return false;
  }
  if (const auto r = f.loop->start(); !r) return failed(f, r.error());
  return true;
}

bool steps(apps::Loop& loop, std::size_t n) {
  for (std::size_t i = 0; i < n; ++i) {
    const auto r = loop.step();
    if (!r || !*r) return false;
  }
  return true;
}

// Empty when the strategies did what the stream asks for.
std::string_view wrong(const Fixture& f) {
  const hft::book::Summary s = f.book->summary();
  const auto count = [&s](hft::book::Count c) { return s.counts.at(static_cast<std::size_t>(c)); };
  if (count(hft::book::Count::kUnknownRef) != 0 || count(hft::book::Count::kIntegrity) != 0 ||
      s.unreliable) {
    return "the stream gave an unknown reference or a mark";
  }
  for (const apps::Symbol& symbol : f.symbols) {
    if (!symbol.state.is_open()) return "a symbol is not open";
    if (!symbol.imbalance) return "a symbol has no strategy";
    const apps::Imbalance& i = *symbol.imbalance;
    const uint64_t orders = symbol.state.locate() == kTraded ? f.expected.host : 0;
    if (!i.state().running() || i.pending() || i.exposure(Side::kBid).spent() != orders * kQty ||
        i.exposure(Side::kAsk).spent() != 0 ||
        std::ranges::any_of(
            std::array{apps::Imbalance::Drop::kPending, apps::Imbalance::Drop::kNoRoom,
                       apps::Imbalance::Drop::kGateway},
            [&i](apps::Imbalance::Drop why) { return i.drops(why) != 0; })) {
      return "the imbalance strategy did not send the stream's orders";
    }
    if (symbol.taker && (symbol.taker->exposure().spent() != f.expected.rule * kQty ||
                         symbol.taker->holds() != 1)) {
      return "the taker did not arm its rule once per order";
    }
  }
  return {};
}

void play(benchmark::State& state, Fixture& f, std::size_t entries_per_cycle) {
  double seconds = 0;
  uint64_t writes = 0;
  for (const auto _ : state) {
    if (!new_day(f) || !steps(*f.loop, f.warm)) {
      state.SkipWithError(f.error.empty() ? "a warm-up entry failed" : f.error);
      return;
    }
    const uint64_t before = f.dev.writes();
    const auto t0 = Clock::now();
    const bool ok = steps(*f.loop, f.run);
    const std::chrono::duration<double> t = Clock::now() - t0;
    state.SetIterationTime(t.count());
    seconds += t.count();
    writes += f.dev.writes() - before;
    if (const std::string_view w = ok ? wrong(f) : "an entry failed"; !w.empty()) {
      state.SkipWithError(std::string(w));
      return;
    }
  }
  const auto entries = static_cast<double>(state.iterations()) * static_cast<double>(f.run);
  const double cycles = entries / static_cast<double>(entries_per_cycle);
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(f.run));
  state.counters["ns_per_entry"] = seconds * 1e9 / entries;
  state.counters["ns_per_cycle"] = seconds * 1e9 / cycles;
  state.counters["csr_writes"] = static_cast<double>(writes) / cycles;
}

// The entries into the ring's memory from slot 0, as the core writes the first pass.
bool write_ring(Fixture& f, std::span<const hft::Entry> entries) {
  const std::span<std::byte> memory = f.dev.event_ring_memory();
  if (entries.size() * desc::kEntryBytes > memory.size()) return false;
  for (std::size_t k = 0; k < entries.size(); ++k) {
    // The common fields lie at the same place in every kind.
    auto e = entries[k].as<desc::EosEntry>();
    e.ring_idx = static_cast<uint32_t>(k);
    e.ctrl0 = e.ctrl1 = desc::kVersion | desc::kCtrlPhase;
    const auto img = std::bit_cast<std::array<std::byte, desc::kEntryBytes>>(e);
    std::ranges::copy(img, memory.subspan(k * desc::kEntryBytes).begin());
  }
  return true;
}

// The day's warm-up: every order is on the book before the market opens.
Gen warm_up(std::size_t symbols) {
  Gen g(*kProfiles[0].dist);
  g.open();
  for (std::size_t i = 0; i < symbols; ++i) {
    const auto locate = static_cast<uint16_t>(i + 1);
    g.admin('R', locate, kStock, hft::itch::detail::kLenR);
    g.admin('H', locate, std::string(kStock) + "T", hft::itch::detail::kLenH);
  }
  while (g.live().size() < kLive) g.add_random();
  g.system('Q');
  return g;
}

desc::OrderSentEntry order_sent(hft::OrderSource source, uint32_t user_ref) {
  desc::OrderSentEntry e{};
  e.kind = static_cast<uint8_t>(desc::Kind::ORDER_SENT);
  e.source = static_cast<uint8_t>(source);
  e.user_ref = user_ref;
  e.side = 'B';
  e.qty = kQty;
  e.price = kTop + 1;
  e.locate = kTraded;
  e.tif = '3';
  std::ranges::copy(kStock, std::span(e.stock).begin());
  return e;
}

// The fixture with the warm-up and what `stream` makes in the ring, or nullptr and the benchmark
// skipped. stream(gen, gateway) returns the orders it asks for.
template <class Stream>
std::unique_ptr<Fixture> fixture(benchmark::State& state, std::size_t symbols, Stream stream) {
  auto region = hft::RingRegion::create(kLog2);
  if (!region) {
    state.SkipWithError(hft::to_string(region.error()));
    return nullptr;
  }
  auto f = std::make_unique<Fixture>(std::move(*region));
  std::vector<uint16_t> locates(kLocates);
  std::ranges::iota(locates, uint16_t{1});
  if (!keep(*f, f->ring, hft::EventRing::create(f->dev, kLog2)) ||
      !keep(*f, f->book,
            hft::Book::create({.locates = locates, .levels = kLevels, .orders = kOrders})) ||
      !keep(*f, f->gateway, hft::OrderGateway::create(f->dev, {.prefix = kPrefix})) ||
      !make_symbols(*f, symbols)) {
    state.SkipWithError(f->error);
    return nullptr;
  }
  Gen g = warm_up(symbols);
  f->warm = g.made();
  f->expected = stream(g, *f->gateway);
  f->run = g.made() - f->warm;
  if (!write_ring(*f, g.take())) {
    state.SkipWithError("the ring is too small for the stream");
    return nullptr;
  }
  return f;
}

void BM_LoopMix(benchmark::State& state) {
  const auto f = fixture(state, static_cast<std::size_t>(state.range(0)),
                         [](Gen& g, const hft::OrderGateway& /*gateway*/) {
                           const std::size_t end = g.made() + kRun;
                           while (g.made() < end) g.step(kProfiles[0].mix);
                           return Expected{};
                         });
  if (f) play(state, *f, 1);
}

constexpr std::size_t kSymbols = 6;  // as many as the real-data test trades (audit/24 S7)

void BM_LoopAddDelete(benchmark::State& state) {
  const auto f = fixture(state, kSymbols, [](Gen& g, const hft::OrderGateway& /*gateway*/) {
    for (std::size_t i = 0; i < kRun / 2; ++i) g.del(g.add(kTraded, 'B', kTop, kQty));
    return Expected{};
  });
  if (f) play(state, *f, 2);
}

void BM_LoopOrder(benchmark::State& state) {
  const auto f = fixture(state, kSymbols, [](Gen& g, const hft::OrderGateway& gateway) {
    Expected want;
    for (; want.host < kRun / 3; ++want.host) {
      const std::size_t large = g.add(kTraded, 'B', kTop, kLargeOrder);
      auto sent = order_sent(hft::OrderSource::kHost, static_cast<uint32_t>(want.host + 1));
      std::ranges::transform(gateway.clordid(want.host), std::span(sent.clordid).begin(),
                             [](uint8_t b) { return static_cast<char>(b); });
      g.push(sent);
      g.del(large);
    }
    return want;
  });
  if (f) play(state, *f, 3);
}

void BM_LoopRearm(benchmark::State& state) {
  const auto f = fixture(state, kSymbols, [](Gen& g, const hft::OrderGateway& /*gateway*/) {
    Expected want;
    for (; want.rule < kRun; ++want.rule) {
      auto sent = order_sent(hft::OrderSource::kRule, static_cast<uint32_t>(want.rule + 1));
      sent.rule = kSlot;
      g.push(sent);
    }
    return want;
  });
  if (f) play(state, *f, 1);
}

}  // namespace

void hft::bench::register_loop() {
  benchmark::RegisterBenchmark("BM_LoopMix", BM_LoopMix)
      ->ArgName("symbols")
      ->Arg(1)
      ->Arg(kSymbols)
      ->Arg(kLocates)
      ->UseManualTime();
  benchmark::RegisterBenchmark("BM_LoopAddDelete", BM_LoopAddDelete)->UseManualTime();
  benchmark::RegisterBenchmark("BM_LoopOrder", BM_LoopOrder)->UseManualTime();
  benchmark::RegisterBenchmark("BM_LoopRearm", BM_LoopRearm)->UseManualTime();
}

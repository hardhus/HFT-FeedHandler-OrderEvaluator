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
// BM_LoopMixLog, BM_LoopOrderLog: the same with the loop's log on (audit/25 S7).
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
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "bench_device.hpp"
#include "benchmarks.hpp"
#include "book_stream.hpp"
#include "gen/event_desc.h"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/order_gateway.hpp"
#include "hft/ring_region.hpp"
#include "log_record.hpp"
#include "loop.hpp"
#include "loop_fixture.hpp"

namespace {

namespace apps = hft::apps;
namespace desc = hft::desc;
using Clock = std::chrono::steady_clock;
using namespace hft::bench;  // NOLINT(google-build-using-namespace): one benchmark program

constexpr unsigned kLog2 = 16;  // 65 536 entries, 8 MiB: the warm-up and the run
constexpr std::size_t kRun = std::size_t{1} << 15;  // entries timed per iteration, about
constexpr uint32_t kMboxSpace = 16;                 // the mailbox always has room
constexpr uint64_t kLargeOrder = 2'000'000;         // far above a level's shares

// On the heap, so it never moves: the parts keep references to each other.
struct Fixture {
  explicit Fixture(hft::RingRegion region) : dev(std::move(region), kMboxSpace), day(dev, kLog2) {}

  BenchDevice dev;
  Day day;
  std::size_t warm = 0, run = 0;  // entries
};

bool steps(apps::Loop& loop, std::size_t n) {
  for (std::size_t i = 0; i < n; ++i) {
    const auto r = loop.step();
    if (!r || !*r) return false;
  }
  return true;
}

// Takes the loop's records as they come, without making text of them: what the queue costs the
// loop. A record may still find it full when this thread gets no CPU; log_dropped counts those.
class Drain {
 public:
  explicit Drain(apps::LogQueue& queue)
      : thread_([this, &queue](const std::stop_token& stop) {
          apps::LogRecord r;
          for (bool last = false; !last;) {
            last = stop.stop_requested();
            while (queue.pop(r)) ++taken_;
          }
        }) {}
  uint64_t finish() {
    thread_.request_stop();
    thread_.join();
    return taken_;
  }

 private:
  uint64_t taken_ = 0;
  std::jthread thread_;  // last: it uses the other
};

void play(benchmark::State& state, Fixture& f, std::size_t entries_per_cycle) {
  double seconds = 0;
  uint64_t writes = 0;
  for (const auto _ : state) {
    if (!new_day(f.day) || !steps(*f.day.loop, f.warm)) {
      state.SkipWithError(f.day.error.empty() ? "a warm-up entry failed" : f.day.error);
      return;
    }
    const uint64_t before = f.dev.writes();
    const auto t0 = Clock::now();
    const bool ok = steps(*f.day.loop, f.run);
    const std::chrono::duration<double> t = Clock::now() - t0;
    state.SetIterationTime(t.count());
    seconds += t.count();
    writes += f.dev.writes() - before;
    if (const std::string_view w = ok ? wrong(f.day) : "an entry failed"; !w.empty()) {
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

// play() with the loop's log on.
void play_logged(benchmark::State& state, Fixture& f, std::size_t entries_per_cycle) {
  const auto queue = std::make_unique<apps::LogQueue>();
  f.day.log = queue.get();
  Drain drain(*queue);
  play(state, f, entries_per_cycle);
  const uint64_t taken = drain.finish();
  f.day.log = nullptr;
  state.counters["log_records"] = static_cast<double>(queue->pushed());
  state.counters["log_dropped"] = static_cast<double>(queue->pushed() - taken);
}

// The entries into the ring's memory from slot 0, as the core writes the first pass.
bool write_ring(Fixture& f, std::span<const hft::Entry> entries) {
  const std::span<std::byte> memory = f.dev.event_ring_memory();
  if (entries.size() * desc::kEntryBytes > memory.size()) return false;
  for (std::size_t k = 0; k < entries.size(); ++k) {
    const auto img = std::bit_cast<std::array<std::byte, desc::kEntryBytes>>(
        stamped(entries[k], static_cast<uint32_t>(k), kLog2));
    std::ranges::copy(img, memory.subspan(k * desc::kEntryBytes).begin());
  }
  return true;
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
  if (!make_parts(f->day, kLog2, {}, symbols)) {
    state.SkipWithError(f->day.error);
    return nullptr;
  }
  Gen g = warm_up(symbols);
  f->warm = g.made();
  f->day.expected = stream(g, *f->day.gateway);
  f->run = g.made() - f->warm;
  if (!write_ring(*f, g.take())) {
    state.SkipWithError("the ring is too small for the stream");
    return nullptr;
  }
  return f;
}

std::unique_ptr<Fixture> mix(benchmark::State& state) {
  return fixture(state, static_cast<std::size_t>(state.range(0)),
                 [](Gen& g, const hft::OrderGateway& /*gateway*/) {
                   const std::size_t end = g.made() + kRun;
                   while (g.made() < end) g.step(kProfiles[0].mix);
                   return Expected{};
                 });
}
void BM_LoopMix(benchmark::State& state) {
  if (const auto f = mix(state)) play(state, *f, 1);
}
void BM_LoopMixLog(benchmark::State& state) {
  if (const auto f = mix(state)) play_logged(state, *f, 1);
}

constexpr std::size_t kSymbols = 6;  // as many as the real-data test trades (audit/24 S7)

void BM_LoopAddDelete(benchmark::State& state) {
  const auto f = fixture(state, kSymbols, [](Gen& g, const hft::OrderGateway& /*gateway*/) {
    for (std::size_t i = 0; i < kRun / 2; ++i) g.del(g.add(kTraded, 'B', kTop, kQty));
    return Expected{};
  });
  if (f) play(state, *f, 2);
}

std::unique_ptr<Fixture> orders(benchmark::State& state) {
  return fixture(state, kSymbols, [](Gen& g, const hft::OrderGateway& gateway) {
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
}
void BM_LoopOrder(benchmark::State& state) {
  if (const auto f = orders(state)) play(state, *f, 3);
}
void BM_LoopOrderLog(benchmark::State& state) {
  if (const auto f = orders(state)) play_logged(state, *f, 3);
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
  benchmark::RegisterBenchmark("BM_LoopMixLog", BM_LoopMixLog)
      ->ArgName("symbols")
      ->Arg(1)
      ->UseManualTime();
  benchmark::RegisterBenchmark("BM_LoopAddDelete", BM_LoopAddDelete)->UseManualTime();
  benchmark::RegisterBenchmark("BM_LoopOrder", BM_LoopOrder)->UseManualTime();
  benchmark::RegisterBenchmark("BM_LoopOrderLog", BM_LoopOrderLog)->UseManualTime();
  benchmark::RegisterBenchmark("BM_LoopRearm", BM_LoopRearm)->UseManualTime();
}

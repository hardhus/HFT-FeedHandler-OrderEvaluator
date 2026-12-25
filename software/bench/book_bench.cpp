// hft::Book (audit/23 S8): on_entry() per message, the library's own cost, on entries made here
// (no data file, so it runs on every machine). The real-data figure comes from hft_book_real under
// `just itch-real`, where the tables do not fit the caches.
//
// The streams (book_stream.hpp) follow two measured ranges. Every iteration resets the book and
// plays the warm-up (64 locates, 400 live orders each) outside the time; only the measured stream
// is timed. A benchmark's own check: no entry fails, and the book saw no unknown reference and no
// integrity mark (the stream is what the generator meant).
//
// BM_BookMix: the mix. BM_Book<Type>: one message type on the warmed book (an Add and its Delete,
// an Add and its full Execute, a partial Execute, a Replace to the same or another price).
// BM_BookDepth: one locate with a given number of levels per side, a partial Execute (the search
// alone) or an Add and Delete of a new level (search and shift) at the top or at the bottom.
// BM_Search: the level search alone, std::lower_bound against a linear scan from the top and a
// bounded scan with lower_bound behind it, over S0's distances (§2.24 S8-c).
// `just bench` runs them; the numbers are not a gate (audit/17 section 5).
#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "benchmarks.hpp"
#include "book_stream.hpp"
#include "hft/book.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using hft::bench::Gen;
using hft::bench::kDist2019;
using hft::bench::kLive;
using hft::bench::kLocates;
using hft::bench::kProfiles;
using hft::bench::kTop;
using hft::bench::Profile;
using hft::book::Level;

constexpr std::size_t kLevels = 4096;
constexpr std::size_t kOrders = std::size_t{1} << 17;
constexpr std::size_t kRun = std::size_t{1} << 16;  // entries timed per iteration

struct Fixture {
  std::optional<hft::Book> book;
  std::vector<hft::Entry> warm, run;
};

// The book (the locates 1..locates), or nullopt and the benchmark skipped.
std::unique_ptr<Fixture> fixture(benchmark::State& state, uint16_t locates) {
  std::vector<uint16_t> list(locates);
  for (uint16_t i = 0; i < locates; ++i) list[i] = static_cast<uint16_t>(i + 1);
  auto b = hft::Book::create({.locates = list, .levels = kLevels, .orders = kOrders});
  if (!b) {
    state.SkipWithError(hft::to_string(b.error()));
    return nullptr;
  }
  auto f = std::make_unique<Fixture>();
  f->book.emplace(std::move(*b));
  return f;
}

bool feed(hft::Book& b, std::span<const hft::Entry> entries, std::size_t& events) {
  for (const hft::Entry& e : entries) {
    const auto r = b.on_entry(e);
    if (!r) return false;
    events += r->size();
  }
  return true;
}

// Each iteration: reset, the warm-up untimed, the run timed; then the check and the counters.
void play(benchmark::State& state, Fixture& f) {
  hft::Book& b = *f.book;  // NOLINT(bugprone-unchecked-optional-access): fixture() set it
  double seconds = 0;
  std::size_t events = 0;
  std::size_t warm_events = 0;
  for (const auto _ : state) {
    b.reset();
    if (!feed(b, f.warm, warm_events)) {
      state.SkipWithError("a warm-up entry failed");
      return;
    }
    const auto t0 = Clock::now();
    const bool ok = feed(b, f.run, events);
    const std::chrono::duration<double> t = Clock::now() - t0;
    state.SetIterationTime(t.count());
    seconds += t.count();
    if (!ok) {
      state.SkipWithError("an entry failed");
      return;
    }
  }
  const hft::book::Summary s = b.summary();
  const auto count = [&s](hft::book::Count c) { return s.counts.at(static_cast<std::size_t>(c)); };
  if (count(hft::book::Count::kUnknownRef) != 0 || count(hft::book::Count::kIntegrity) != 0 ||
      s.unreliable) {
    state.SkipWithError("the stream gave an unknown reference or a mark");
    return;
  }
  const auto n = static_cast<double>(state.iterations()) * static_cast<double>(f.run.size());
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(f.run.size()));
  state.counters["ns_per_entry"] = seconds * 1e9 / n;
  state.counters["events_per_entry"] = static_cast<double>(events) / n;
}

// The warm-up of the 64 locates: S 'O', then kLive adds.
Gen warmed(const Profile& p, Fixture& f) {
  Gen g(*p.dist);
  g.open();
  while (g.live().size() < kLive) g.add_random();
  f.warm = g.take();
  return g;
}

void BM_BookMix(benchmark::State& state, std::size_t profile) {
  const auto f = fixture(state, kLocates);
  if (!f) return;
  const Profile& p = kProfiles.at(profile);
  Gen g = warmed(p, *f);
  while (g.made() < kRun) g.step(p.mix);
  f->run = g.take();
  play(state, *f);
}

enum class Op : uint8_t { kAddDelete, kAddExecFull, kExecPartial, kReplaceSame, kReplaceOther };

void BM_BookType(benchmark::State& state, Op op) {
  const auto f = fixture(state, kLocates);
  if (!f) return;
  Gen g = warmed(kProfiles[0], *f);
  while (g.made() < kRun) {
    switch (op) {
      case Op::kAddDelete:
        g.del(g.add_random());
        break;
      case Op::kAddExecFull: {
        const std::size_t i = g.add_random();
        g.reduce('E', i, g.live()[i].shares);
        break;
      }
      case Op::kExecPartial:
        g.reduce('E', g.below(g.live().size()), 1);  // 100 shares or more each: never the last
        break;
      case Op::kReplaceSame:
      case Op::kReplaceOther:
        g.replace(g.below(g.live().size()), op == Op::kReplaceSame);
        break;
    }
  }
  f->run = g.take();
  play(state, *f);
}

// range(0) levels per side on one locate, one order each (a million shares), 2 ticks apart;
// range(1) levels before the one measured; range(2): 0 a partial Execute there, 1 an Add of a new
// level just behind those and its Delete.
void BM_BookDepth(benchmark::State& state) {
  const auto f = fixture(state, 1);
  if (!f) return;
  const auto depth = static_cast<uint32_t>(state.range(0));
  const auto at = static_cast<uint32_t>(state.range(1));
  Gen g(kDist2019);
  g.open();
  for (uint32_t k = 0; k < depth; ++k) {
    g.add(1, 'B', kTop - (2 * k), 1'000'000);
    g.add(1, 'S', kTop + 1 + (2 * k), 1'000'000);
  }
  f->warm = g.take();
  const std::size_t level_order = 2 * std::size_t{at};  // the bid of level `at`
  while (g.made() < kRun / 4) {
    if (state.range(2) == 0) {
      g.reduce('E', level_order, 1);
    } else {
      g.del(g.add(1, 'B', kTop - (2 * at) + 1, 100));
    }
  }
  f->run = g.take();
  play(state, *f);
}

// ---- the level search alone (S8-c) ------------------------------------------------------------

using Search = std::size_t (*)(std::span<const Level>, uint32_t);

// The first level whose price is not below `price` (bids: the best one last), as Book::position.
std::size_t binary(std::span<const Level> lv, uint32_t price) {
  return static_cast<std::size_t>(
      std::ranges::lower_bound(lv, price, {}, [](const Level& l) { return l.price; }) - lv.begin());
}
std::size_t linear(std::span<const Level> lv, uint32_t price) {
  std::size_t i = lv.size();
  while (i > 0 && lv[i - 1].price >= price) --i;
  return i;
}
template <std::size_t N>
std::size_t hybrid(std::span<const Level> lv, uint32_t price) {
  std::size_t i = lv.size();
  for (std::size_t k = 0; k < N && i > 0; ++k) {
    if (lv[i - 1].price < price) return i;
    --i;
  }
  return binary(lv.first(i), price);
}
constexpr std::array<Search, 3> kSearches{binary, linear, hybrid<16>};

// range(0): the search; range(1): levels; range(2): the profile of the distances.
void BM_Search(benchmark::State& state) {
  const Search search = kSearches.at(static_cast<std::size_t>(state.range(0)));
  const auto n = static_cast<std::size_t>(state.range(1));
  std::vector<Level> lv(n);
  for (std::size_t k = 0; k < n; ++k) lv[k].price = static_cast<uint32_t>(2 * (k + 1));
  Gen g(*kProfiles.at(static_cast<std::size_t>(state.range(2))).dist);
  std::vector<uint32_t> prices(4096);
  for (uint32_t& p : prices) {
    const std::size_t d = std::min<std::size_t>(g.distance(), n - 1);
    p = lv[n - 1 - d].price;
  }
  for (const uint32_t p : prices) {
    if (search(lv, p) != binary(lv, p) || linear(lv, p) != binary(lv, p)) {
      state.SkipWithError("the searches disagree");
      return;
    }
  }
  std::size_t k = 0;
  for (const auto _ : state) {
    benchmark::DoNotOptimize(search(lv, prices[k]));
    k = (k + 1) & (prices.size() - 1);
  }
  state.SetItemsProcessed(state.iterations());
}

}  // namespace

void hft::bench::register_book() {
  benchmark::RegisterBenchmark("BM_BookMix/2019", BM_BookMix, 0)->UseManualTime();
  benchmark::RegisterBenchmark("BM_BookMix/2025", BM_BookMix, 1)->UseManualTime();
  constexpr std::array<std::pair<const char*, Op>, 5> kOps{{
      {"BM_BookAddDelete", Op::kAddDelete},
      {"BM_BookAddExecFull", Op::kAddExecFull},
      {"BM_BookExecPartial", Op::kExecPartial},
      {"BM_BookReplaceSamePrice", Op::kReplaceSame},
      {"BM_BookReplaceOtherPrice", Op::kReplaceOther},
  }};
  for (const auto& [name, op] : kOps) {
    benchmark::RegisterBenchmark(name, BM_BookType, op)->UseManualTime();
  }
  auto* depth = benchmark::RegisterBenchmark("BM_BookDepth", BM_BookDepth)
                    ->ArgNames({"levels", "before", "add"})
                    ->UseManualTime();
  for (const int64_t levels : {4, 64, 1024}) {
    for (const int64_t add : {0, 1}) {
      depth->Args({levels, 0, add});
      depth->Args({levels, levels - 1, add});
    }
  }
  auto* search =
      benchmark::RegisterBenchmark("BM_Search", BM_Search)->ArgNames({"algo", "levels", "profile"});
  for (int64_t algo = 0; algo < 3; ++algo) {
    for (const int64_t levels : {4, 16, 64, 256, 1024, 4096}) {
      for (const int64_t profile : {0, 1}) search->Args({algo, levels, profile});
    }
  }
}

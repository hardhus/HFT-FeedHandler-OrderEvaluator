// hft::Book (audit/23 S8): on_entry() per message, the library's own cost, on entries made here
// (no data file, so it runs on every machine). The real-data figure comes from hft_book_real under
// `just itch-real`, where the tables do not fit the caches.
//
// The streams follow two measured ranges (audit/23 S8): the mix of book messages (A and F, D, U, X,
// E; C is about 0) of 2019-12-30 (a trading session) and 2025-12-08 (before the open), and S0's
// distance of a new level from the top (§2.12): each price lies that many ticks from a fixed top,
// so a level has at most that many levels before it. Every iteration resets the book and plays the
// warm-up (64 locates, 400 live orders each) outside the time; only the measured stream is timed.
// A benchmark's own check: no entry fails, and the book saw no unknown reference and no integrity
// mark (the stream is what the generator meant).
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
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <utility>
#include <vector>

#include "benchmarks.hpp"
#include "gen/event_desc.h"
#include "hft/book.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"

namespace {

namespace desc = hft::desc;
using Clock = std::chrono::steady_clock;
using hft::book::Level;

constexpr uint8_t kOrderClass = 0;
constexpr uint8_t kAdminClass = 2;
constexpr uint16_t kLocates = 64;
constexpr std::size_t kLiveEach = 400;  // live orders per locate after the warm-up
constexpr std::size_t kLive = kLocates * kLiveEach;
constexpr std::size_t kLevels = 4096;
constexpr std::size_t kOrders = std::size_t{1} << 17;
constexpr std::size_t kRun = std::size_t{1} << 16;  // entries timed per iteration
constexpr uint32_t kTop = 1'000'000;                // the best bid's price; asks from kTop + 1
constexpr uint64_t kSeed = 0x5EED'B00C;

// Per mille of the book messages.
struct Mix {
  int add, del, replace, cancel, exec;
};
constexpr Mix kMix2019{.add = 518, .del = 332, .replace = 81, .cancel = 60, .exec = 10};
constexpr Mix kMix2025{.add = 467, .del = 438, .replace = 39, .cancel = 44, .exec = 13};

// S0's distance of a new level from the top, per 10 000 (§2.12): [lo, hi] levels before it.
struct Bucket {
  uint32_t lo, hi, weight;
};
using Distances = std::array<Bucket, 7>;
constexpr Distances kDist2019{{{.lo = 0, .hi = 0, .weight = 3580},
                               {.lo = 1, .hi = 3, .weight = 2540},
                               {.lo = 4, .hi = 15, .weight = 1980},
                               {.lo = 16, .hi = 63, .weight = 1150},
                               {.lo = 64, .hi = 255, .weight = 510},
                               {.lo = 256, .hi = 1023, .weight = 190},
                               {.lo = 1024, .hi = 4095, .weight = 50}}};
constexpr Distances kDist2025{{{.lo = 0, .hi = 0, .weight = 5550},
                               {.lo = 1, .hi = 3, .weight = 3370},
                               {.lo = 4, .hi = 15, .weight = 880},
                               {.lo = 16, .hi = 63, .weight = 120},
                               {.lo = 64, .hi = 255, .weight = 50},
                               {.lo = 256, .hi = 1023, .weight = 30},
                               {.lo = 1024, .hi = 4095, .weight = 4}}};

struct Profile {
  Mix mix;
  const Distances* dist;
};
constexpr std::array<Profile, 2> kProfiles{
    {{.mix = kMix2019, .dist = &kDist2019}, {.mix = kMix2025, .dist = &kDist2025}}};

template <class T>
hft::Entry entry_of(const T& e) {
  return hft::Entry::from_bytes(std::bit_cast<std::array<std::byte, desc::kEntryBytes>>(e));
}

struct Live {
  uint64_t ref;
  uint16_t locate;
  char side;
  uint32_t price;
  uint64_t shares;
};

// Makes entries and keeps the live orders they leave, so every reference it uses is live.
class Gen {
 public:
  explicit Gen(const Distances& dist) : dist_(&dist) {}

  [[nodiscard]] std::size_t made() const { return out_.size(); }
  [[nodiscard]] const std::vector<Live>& live() const { return live_; }
  // The entries made since the last call.
  std::vector<hft::Entry> take() { return std::exchange(out_, {}); }

  uint64_t below(uint64_t n) { return rng_() % n; }

  uint32_t distance() {
    uint32_t total = 0;
    for (const Bucket& b : *dist_) total += b.weight;
    auto w = static_cast<uint32_t>(below(total));
    for (const Bucket& b : *dist_) {
      if (w < b.weight) return b.lo + static_cast<uint32_t>(below(b.hi - b.lo + 1));
      w -= b.weight;
    }
    return 0;
  }

  static uint32_t price_at(char side, uint32_t distance) {
    return side == 'B' ? kTop - distance : kTop + 1 + distance;
  }

  void open() {
    desc::ItchRawEntry e{};
    e.seq = seq_++;
    e.kind = static_cast<uint8_t>(desc::Kind::ITCH_RAW);
    e.itch_class = kAdminClass;
    e.len = 12;
    std::span(e.raw_lo)[0] = 'S';
    std::span(e.raw_lo)[11] = 'O';
    push(e);
  }

  // A new order; its index in live_.
  std::size_t add(uint16_t locate, char side, uint32_t price, uint64_t shares) {
    live_.push_back(
        {.ref = next_ref_++, .locate = locate, .side = side, .price = price, .shares = shares});
    msg('A', live_.back(), {.shares = shares, .price = price, .side = side});
    return live_.size() - 1;
  }
  std::size_t add_random() {
    const auto locate = static_cast<uint16_t>(1 + below(kLocates));
    const char side = below(2) == 0 ? 'B' : 'S';
    return add(locate, side, price_at(side, distance()), 100 + below(900));
  }

  void del(std::size_t i) {
    msg('D', live_[i], {});
    gone(i);
  }
  // E or X of n shares; the order goes when none are left.
  void reduce(char type, std::size_t i, uint64_t n) {
    msg(type, live_[i], {.shares = n});
    live_[i].shares -= n;
    if (live_[i].shares == 0) gone(i);
  }
  void replace(std::size_t i, bool same_price) {
    Live& o = live_[i];
    const uint32_t price = same_price ? o.price : price_at(o.side, distance());
    const uint64_t shares = 100 + below(900);
    msg('U', o, {.shares = shares, .price = price, .new_ref = next_ref_});
    o = {.ref = next_ref_++, .locate = o.locate, .side = o.side, .price = price, .shares = shares};
  }

  // One message of the mix, the live count kept near kLive.
  void step(const Mix& m) {
    int r = static_cast<int>(below(1000));
    if (live_.size() < kLive * 9 / 10) r = 0;                    // an add
    if (live_.size() > kLive * 11 / 10 && r < m.add) r = m.add;  // a delete
    if (r < m.add || live_.empty()) {
      add_random();
      return;
    }
    const std::size_t i = below(live_.size());
    if (r < m.add + m.del) {
      del(i);
    } else if (r < m.add + m.del + m.replace) {
      replace(i, false);
    } else if (r < m.add + m.del + m.replace + m.cancel) {
      reduce('X', i, std::max<uint64_t>(1, live_[i].shares / 2));
    } else {
      reduce('E', i, std::min<uint64_t>(100, live_[i].shares));
    }
  }

 private:
  struct Fields {
    uint64_t shares = 0;
    uint32_t price = 0;
    char side = 0;
    uint64_t new_ref = 0;
  };

  void msg(char type, const Live& o, const Fields& f) {
    desc::ItchEntry e{};
    e.seq = seq_++;
    e.kind = static_cast<uint8_t>(desc::Kind::ITCH);
    e.itch_class = kOrderClass;
    e.msg_type = static_cast<uint8_t>(type);
    e.locate = o.locate;
    e.side = static_cast<uint8_t>(f.side);
    e.price = f.price;
    e.order_ref = o.ref;
    e.new_ref = f.new_ref;
    e.shares = f.shares;
    push(e);
  }
  template <class T>
  void push(T e) {
    e.ring_idx = static_cast<uint32_t>(out_.size());
    out_.push_back(entry_of(e));
  }
  void gone(std::size_t i) {
    live_[i] = live_.back();
    live_.pop_back();
  }

  const Distances* dist_;
  std::vector<hft::Entry> out_;
  std::vector<Live> live_;
  // NOLINTNEXTLINE(bugprone-random-generator-seed): reproducible on purpose
  std::mt19937_64 rng_{kSeed};
  uint64_t seq_ = 1;
  uint64_t next_ref_ = 1;
};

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

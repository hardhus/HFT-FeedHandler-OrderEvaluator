// hft::OrderGateway (audit/22 S8): send() and on_entry(), the library's own cost. send() is 12
// register writes to a device that only counts them, and a MBOX_SPACE read every 16 sends (the
// device answers 16: the mailbox always has room). On a board each write is a posted PCIe write
// and the read a round trip of about a microsecond, so these numbers are the gateway's floor, not
// an order's latency. The pending table holds 64 orders, so each iteration is a batch of 64: the
// half being measured is timed by hand, the other half (on_entry() for send(), send() for
// on_entry()) is outside the time. The entries are read from a ring before the loop: ORDER_SENT
// for OrderIds 0..4095, the ClOrdID the gateway's; after 4096 orders a new gateway starts at
// OrderId 0 again, outside the time. `just bench` runs them; the numbers are not a gate (audit/17
// section 5).
#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "bench_device.hpp"
#include "benchmarks.hpp"
#include "gen/event_desc.h"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/order_gateway.hpp"
#include "hft/ring_region.hpp"

namespace {

namespace desc = hft::desc;
using hft::bench::BenchDevice;
using Clock = std::chrono::steady_clock;

constexpr unsigned kLog2 = 12;  // 4096 entries, 512 KiB
constexpr uint64_t kOrders = uint64_t{1} << kLog2;
constexpr std::size_t kBatch = hft::kPendingSlots;
constexpr uint32_t kMboxSpace = 16;
constexpr std::string_view kPrefix = "BN";

hft::HostOrder order() {
  hft::HostOrder o{.side = 'B', .qty = 100, .price = 2'000'000, .locate = 7, .tif = '0'};
  std::ranges::copy(std::string_view("AAPL    "), o.stock.begin());
  return o;
}

// The gateway, its device and the entries it is given. On the heap, so it never moves: the gateway
// keeps a reference to the device.
struct Fixture {
  explicit Fixture(hft::RingRegion region) : dev(std::move(region), kMboxSpace) {}

  BenchDevice dev;
  std::unique_ptr<hft::OrderGateway> gw;
  std::vector<hft::Entry> entries;
  std::string error;
};

// entry k into slot k of the ring's memory, both ctrl bytes in the first pass's phase.
template <class E>
void write_entry(std::span<std::byte> memory, uint64_t k, const E& in, desc::Kind kind) {
  E e = in;
  e.ring_idx = static_cast<uint32_t>(k);
  e.kind = static_cast<uint8_t>(kind);
  e.ctrl0 = e.ctrl1 = desc::kVersion | desc::kCtrlPhase;
  const auto img = std::bit_cast<std::array<std::byte, desc::kEntryBytes>>(e);
  std::ranges::copy(img, memory.subspan(k * desc::kEntryBytes).begin());
}

bool new_gateway(Fixture& f) {
  auto gw = hft::OrderGateway::create(f.dev, {.prefix = kPrefix});
  if (!gw) {
    f.error = hft::to_string(gw.error());
    return false;
  }
  f.gw = std::make_unique<hft::OrderGateway>(std::move(*gw));
  return true;
}

// The ORDER_SENT entries of OrderIds 0..4095 (kind ORDER_SENT) or 4096 ITCH entries, polled once
// from a ring, so each is an Entry as the application gets it.
bool make_fixture(Fixture& f, desc::Kind kind) {
  if (!new_gateway(f)) return false;
  const hft::HostOrder o = order();
  for (uint64_t k = 0; k < kOrders; ++k) {
    if (kind == desc::Kind::ORDER_SENT) {
      desc::OrderSentEntry e{};
      e.source = 2;
      e.user_ref = static_cast<uint32_t>(k + 1);
      e.side = o.side;
      e.qty = o.qty;
      e.price = o.price;
      e.locate = o.locate;
      e.tif = o.tif;
      std::ranges::transform(o.stock, std::span(e.stock).begin(),
                             [](uint8_t b) { return static_cast<char>(b); });
      const hft::ClOrdId c = f.gw->clordid(k);
      std::ranges::transform(c, std::span(e.clordid).begin(),
                             [](uint8_t b) { return static_cast<char>(b); });
      write_entry(f.dev.event_ring_memory(), k, e, kind);
    } else {
      write_entry(f.dev.event_ring_memory(), k, desc::ItchEntry{}, kind);
    }
  }
  auto ring = hft::EventRing::create(f.dev, kLog2);
  if (!ring) {
    f.error = hft::to_string(ring.error());
    return false;
  }
  f.entries.resize(kOrders);
  for (hft::Entry& e : f.entries) {
    const auto r = ring->poll(e);
    if (!r || !*r) {
      f.error = "poll() did not take a written entry";
      return false;
    }
  }
  return true;
}

// The fixture, or nullptr (and the benchmark skipped) when it could not be made.
std::unique_ptr<Fixture> fixture(benchmark::State& state, desc::Kind kind) {
  auto region = hft::RingRegion::create(kLog2);
  if (!region) {
    state.SkipWithError(hft::to_string(region.error()));
    return nullptr;
  }
  auto f = std::make_unique<Fixture>(std::move(*region));
  if (!make_fixture(*f, kind)) {
    state.SkipWithError(f->error);
    return nullptr;
  }
  return f;
}

// 64 sends of OrderIds at, at + 1, ...: true when each gave its OrderId.
bool send_batch(hft::OrderGateway& gw, uint64_t at) {
  const hft::HostOrder o = order();
  for (std::size_t i = 0; i < kBatch; ++i) {
    const auto id = gw.send(o);
    if (!id || *id != at + i) return false;
  }
  return true;
}

// Their ORDER_SENT entries: true when each gave one Sent event of its OrderId.
bool sent_batch(Fixture& f, uint64_t at) {
  for (std::size_t i = 0; i < kBatch; ++i) {
    auto ev = f.gw->on_entry(f.entries[at + i]);
    if (!ev || ev->size() != 1 || (*ev)[0].fate != hft::OrderFate::kSent || (*ev)[0].id != at + i)
      return false;
    benchmark::DoNotOptimize(ev);
  }
  return true;
}

// The next batch's first OrderId: 0 again with a new gateway after 4096 orders.
bool next_batch(Fixture& f, uint64_t& at) {
  at += kBatch;
  if (at < kOrders) return true;
  at = 0;
  return new_gateway(f);
}

void per_order(benchmark::State& state, const Fixture& f, double seconds) {
  const auto orders = static_cast<double>(state.iterations()) * kBatch;
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(kBatch));
  state.counters["ns_per_order"] = seconds * 1e9 / orders;
  state.counters["csr_writes"] = static_cast<double>(f.dev.writes()) / orders;
  state.counters["csr_reads"] = static_cast<double>(f.dev.reads()) / orders;
}

// send(): the slot check, the ClOrdID (10 base-36 digits), 12 writes (11 fields, MBOX_SEND), the
// slot taken.
void BM_Send(benchmark::State& state) {
  const auto f = fixture(state, desc::Kind::ORDER_SENT);
  if (!f) return;
  uint64_t at = 0;
  double seconds = 0;
  for (const auto _ : state) {
    const auto t0 = Clock::now();
    const bool sent = send_batch(*f->gw, at);
    const std::chrono::duration<double> t = Clock::now() - t0;
    state.SetIterationTime(t.count());
    seconds += t.count();
    if (!sent || !sent_batch(*f, at) || !next_batch(*f, at)) {
      state.SkipWithError(f->error.empty() ? "a send or its entry went wrong" : f->error);
      break;
    }
  }
  per_order(state, *f, seconds);
}

// on_entry() of a host order's ORDER_SENT: the ClOrdID parsed back to its OrderId, the slot found
// and freed, the Sent event.
void BM_OnEntrySent(benchmark::State& state) {
  const auto f = fixture(state, desc::Kind::ORDER_SENT);
  if (!f) return;
  uint64_t at = 0;
  double seconds = 0;
  for (const auto _ : state) {
    if (!send_batch(*f->gw, at)) {
      state.SkipWithError("a send went wrong");
      break;
    }
    const auto t0 = Clock::now();
    const bool done = sent_batch(*f, at);
    const std::chrono::duration<double> t = Clock::now() - t0;
    state.SetIterationTime(t.count());
    seconds += t.count();
    if (!done || !next_batch(*f, at)) {
      state.SkipWithError(f->error.empty() ? "an entry gave the wrong event" : f->error);
      break;
    }
  }
  per_order(state, *f, seconds);
}

// on_entry() of a feed entry (ITCH), what every entry that is not an order costs once the gateway
// takes every entry: the overflow_before check and the kind.
void BM_OnEntryFeed(benchmark::State& state) {
  const auto f = fixture(state, desc::Kind::ITCH);
  if (!f) return;
  std::size_t k = 0;
  for (const auto _ : state) {
    auto ev = f->gw->on_entry(f->entries[k]);
    if (!ev || !ev->empty()) {
      state.SkipWithError("a feed entry gave an event");
      break;
    }
    benchmark::DoNotOptimize(ev);
    k = (k + 1) & (kOrders - 1);
  }
  state.SetItemsProcessed(state.iterations());
}

}  // namespace

void hft::bench::register_order_gateway() {
  benchmark::RegisterBenchmark("BM_Send", BM_Send)->UseManualTime();
  benchmark::RegisterBenchmark("BM_OnEntrySent", BM_OnEntrySent)->UseManualTime();
  benchmark::RegisterBenchmark("BM_OnEntryFeed", BM_OnEntryFeed);
}

// Co-simulation smoke test (audit/15 §2.7, S6): runs a vector file from
// firmware/tb/common/cosim_vectors.py through hft::SimDevice and checks every expected value. The
// expectations come from the Python models (decision 6); this file only executes and compares.
// hft::Driver loads the file's configuration and takes the snapshots (audit/20 S6); the ring memory
// starts with stale bytes, so a load that does not zero it fails. hft::EventRing reads the ring
// (audit/21 S6), with CONS_IDX every kUpdateEvery entries, so the real RTL gets the consumer's
// CONS_IDX writes. At the end the consumer's count must equal RING_WRITTEN, the last snapshot's
// RING_COMMIT_ENTRIES and, in CONS_IDX, the last index it reported.
//
// The host orders go through hft::OrderGateway (audit/22 S7), which takes every entry read; its
// events must be the file's (their ts, the entry's masked timestamp, is checked there and zeroed
// here), and at the end their counts must match the last snapshot's (audit/22 B10).
//
// hft::Book takes every entry in the same loop, after the gateway, as a strategy's consumer does
// (audit/23 S7): its events and its summary after the last entry must be the file's.
//
// From the `host loop` line on (audit/24 S8) hft::apps::Loop takes the entries instead, over the
// same driver, ring, gateway and book, with the file's symbol and strategies; its arm commands and
// mailbox orders go to the RTL. The entry, the gateway's and the book's events of each step are
// checked as before (Loop::entry(), orders(), book_events()), and the symbol's state and
// strategies at their expect_* lines.
//
// Masked fields (timestamps) are checked for order instead: each one non-decreasing in ring order
// and between TS_SNAPSHOT of the first and the last snapshot. Every other byte must be equal. After
// the drain the test runs on and checks that no further entry or frame appears.
//
// The lost scenario (audit/26 S5) uses the same lines and, through the Driver and the gateway, the
// kill switch, tx_en and reconcile.
//
// Usage: hft_smoke <vector file> [seed]
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <format>
#include <fstream>
#include <ios>
#include <map>
#include <optional>
#include <print>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "book_lines.hpp"
#include "config_reader.hpp"
#include "hft/book.hpp"
#include "hft/config.hpp"
#include "hft/counters.hpp"
#include "hft/csr.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/order_gateway.hpp"
#include "loop.hpp"
#include "loop_lines.hpp"
#include "order_lines.hpp"
#include "sim_device.hpp"
#include "vectors.hpp"

namespace {

using Bytes = std::vector<uint8_t>;
using hft::vectors::Mask;
using hft::vectors::parse_bytes;
using hft::vectors::parse_hex;
using hft::vectors::parse_mask;

// Not a divisor of the scenario's 16 entries: the ring's default, N/4 = 16, would leave the same
// last CONS_IDX as 1, 2, 4 or 8. With 3 it is 15.
constexpr uint32_t kUpdateEvery = 3;
constexpr uint64_t kDrainCycles = 2'000'000;  // host cycles
constexpr uint64_t kQuietCycles = 4'000;      // net cycles after the drain with nothing new allowed
constexpr int kPollReads = 1'000;
constexpr std::byte kStale{0x81};  // phase 1, version 1: a first-pass entry to a reader

struct Failure : std::runtime_error {
  using std::runtime_error::runtime_error;
};

uint64_t num(const std::string& s) { return parse_hex(s); }

std::string to_hex(const Bytes& b) {
  static const char* d = "0123456789abcdef";
  std::string s;
  for (const uint8_t x : b) {
    s += d[x / 16];
    s += d[x % 16];
  }
  return s;
}

uint64_t le(const Bytes& b, std::size_t ofs, std::size_t n) {
  uint64_t v = 0;
  for (std::size_t i = 0; i < n; ++i) v |= uint64_t{b.at(ofs + i)} << (8 * i);
  return v;
}

class Runner {
 public:
  explicit Runner(hft::SimDevice& dev) : dev_(&dev) {}

  void csr_r(uint32_t a, uint32_t want, uint32_t mask) {
    const uint32_t got = dev_->csr_read32(a);
    if ((got & mask) != want)
      fail("CSR " + hexs(a) + " read " + hexs(got) + ", want " + hexs(want) + " mask " +
           hexs(mask));
  }

  void poll(uint32_t a, uint32_t want, uint32_t mask) {
    for (int i = 0; i < kPollReads; ++i) {
      if ((dev_->csr_read32(a) & mask) == want) return;
    }
    fail("CSR " + hexs(a) + " never read " + hexs(want) + " under mask " + hexs(mask));
  }

  void load(const hft::Config& config, uint64_t epoch) {
    if (driver_) fail("a second load");
    driver_.emplace(*dev_, config);
    if (const auto r = driver_->load(); !r) fail("load: " + hft::to_string(r.error()));
    if (driver_->cfg_epoch() != epoch)
      fail("cfg_epoch " + std::to_string(driver_->cfg_epoch()) + ", want " + std::to_string(epoch));
    auto ring =
        hft::EventRing::create(*dev_, config.ring.size_log2, {.update_every = kUpdateEvery});
    if (!ring) fail("EventRing: " + hft::to_string(ring.error()));
    ring_.emplace(std::move(*ring));
  }

  // The driver's snapshot; its TS_SNAPSHOT is kept for the timestamp check.
  void snapshot() {
    if (!driver_) fail("a snapshot before the load");
    const auto s = driver_->snapshot();
    if (!s) fail("snapshot: " + hft::to_string(s.error()));
    ts_.push_back(s->ts_snapshot);
    last_ = *s;
  }

  // Reads entries as the host does until `entries` are in memory and `frames` were sent.
  void drain(std::size_t entries, std::size_t frames) {
    for (uint64_t i = 0; i < kDrainCycles; ++i) {
      while (got_.size() < entries && poll_entry()) {
      }
      if (got_.size() >= entries && dev_->tx_frames().size() >= frames) break;
      dev_->poll_hook();
    }
    if (got_.size() < entries || dev_->tx_frames().size() < frames) {
      fail("drain: " + std::to_string(got_.size()) + " entries and " +
           std::to_string(dev_->tx_frames().size()) + " frames, want " + std::to_string(entries) +
           " and " + std::to_string(frames));
    }
    dev_->run_net_cycles(kQuietCycles);
    if (poll_entry()) fail("an entry after the expected ones: " + to_hex(got_.back()));
    if (dev_->tx_frames().size() != frames) fail("a frame after the expected ones");
  }

  void expect_ring(const Bytes& want, const std::vector<Mask>& masks) {
    if (ring_k_ >= got_.size()) fail("expect_ring " + std::to_string(ring_k_) + ": not read");
    Bytes got = got_[ring_k_];
    for (const Mask& m : masks) {
      if (m.offset + m.size > got.size()) fail("mask " + m.name + " outside the entry");
      masked_[m.name].push_back(le(got, m.offset, m.size));
      for (std::size_t i = 0; i < m.size; ++i) got[m.offset + i] = 0;
    }
    if (got != want) {
      fail("ring entry " + std::to_string(ring_k_) + " (masked fields zeroed)\n got  " +
           to_hex(got) + "\n want " + to_hex(want));
    }
    ++ring_k_;
  }

  void host(const std::vector<std::string>& w) {
    if (!driver_) fail("a host order before the load");
    const std::string& verb = w.at(1);
    if (verb == "open") {
      if (gw_) fail("a second gateway");
      const Bytes p = parse_bytes(w.at(2));
      const std::string prefix(p.begin(), p.end());
      auto g = hft::OrderGateway::create(*dev_, {.prefix = prefix});
      if (!g) fail("OrderGateway: " + hft::to_string(g.error()));
      gw_.emplace(std::move(*g));
    } else if (verb == "loop") {
      start_loop();
    } else if (verb == "send") {
      if (!gw_) fail("a send before host open");
      const auto r = gw_->send(hft::vectors::order_at(w, 2));
      if (!r) fail("send: " + hft::to_string(r.error()));
      if (*r != num(w.at(8))) fail("send gave OrderId " + std::to_string(*r));
    } else if (verb == "kill" || verb == "tx_en") {
      control(w);
    } else if (verb == "reconcile_begin" || verb == "reconcile_end") {
      reconcile(w);
    } else {
      fail("unknown host action " + verb);
    }
  }

  void start_loop() {
    if (loop_ || !driver_ || !gw_ || !book_ || !ring_) fail("host loop needs one ring, gateway and book");
    symbols_ = hft::vectors::symbols_of(strategy_lines_);
    auto l = hft::apps::Loop::create(*driver_, *ring_, *gw_, *book_, symbols_);
    if (!l) fail("Loop: " + hft::to_string(l.error()));
    loop_.emplace(*l);
    if (const auto r = loop_->start(); !r) fail("Loop::start: " + hft::to_string(r.error()));
  }

  // The kill switch and tx_en.
  void control(const std::vector<std::string>& w) {
    if (!driver_) fail(w.at(1) + " before the load");
    const bool on = num(w.at(2)) != 0;
    const auto r = w.at(1) == "kill" ? driver_->set_kill(on) : driver_->set_tx_en(on);
    if (!r) fail(w.at(1) + ": " + hft::to_string(r.error()));
  }

  // OrderGateway's reconcile against the core: every entry was read before it.
  void reconcile(const std::vector<std::string>& w) {
    if (!gw_ || !driver_ || !ring_) fail("a reconcile before host open");
    if (w.at(1) == "reconcile_begin") {
      const auto r = gw_->reconcile_begin(*driver_);
      if (!r) fail("reconcile_begin: " + hft::to_string(r.error()));
      if (*r != num(w.at(2))) fail("reconcile_begin gave index " + std::to_string(*r));
      return;
    }
    const auto events = gw_->reconcile_end(static_cast<uint32_t>(ring_->index()));
    if (!events) fail("reconcile_end: " + hft::to_string(events.error()));
    record_orders(hft::vectors::kAtReconcile, *events);
  }

  // The gateway's and the book's lines (host, expect_order, expect_gateway, book, expect_event,
  // expect_summary); false for any other command.
  bool consumer_line(const std::vector<std::string>& w) {
    if (w[0] == "book") {
      if (book_) fail("a second book");
      book_want_.options = hft::vectors::book_options(w);
      const auto& o = book_want_.options;
      auto b = hft::Book::create({.locates = o.locates, .levels = o.levels, .orders = o.orders});
      if (!b) fail("Book: " + hft::to_string(b.error()));
      book_.emplace(std::move(*b));
    } else if (w[0] == "expect_event" || w[0] == "expect_summary") {
      std::string joined = w[0];
      for (std::size_t i = 1; i < w.size(); ++i) joined += " " + w[i];
      book_want_.lines.push_back(std::move(joined));
    } else if (w[0] == "host") {
      host(w);
    } else if (w[0] == "expect_order") {
      want_events_.push_back(hft::vectors::expected_event(w));
    } else if (w[0] == "expect_gateway") {
      gateway_want_ = {num(w.at(1)), num(w.at(2)), num(w.at(3))};
    } else if (w[0] == "symbol" || w[0] == "taker" || w[0] == "imbalance") {
      if (loop_) fail("a strategy's line after host loop");
      strategy_lines_.push_back({.number = 0, .words = w});
    } else if (w[0] == "expect_state" || w[0] == "expect_taker" || w[0] == "expect_imbalance") {
      expect_strategy(w);
    } else {
      return false;
    }
    return true;
  }

  // The symbol's state or one of its strategies, against the file's.
  void expect_strategy(const std::vector<std::string>& w) {
    if (!loop_) fail(w[0] + " before host loop");
    const hft::apps::Symbol& s = symbols_.at(num(w.at(1)));
    const hft::vectors::Numbers want = hft::vectors::numbers(w, 2);
    hft::vectors::Numbers got;
    if (w[0] == "expect_state") {
      got = {std::to_underlying(s.state.closed())};
    } else if (w[0] == "expect_taker" && s.taker) {
      got = hft::vectors::state_of(*s.taker);
    } else if (w[0] == "expect_imbalance" && s.imbalance) {
      got = hft::vectors::state_of(*s.imbalance);
    } else {
      fail(w[0] + ": the symbol has no such strategy");
    }
    if (got != want) {
      std::string g;
      for (const uint64_t x : got) g += std::format(" {:x}", x);
      fail(w[0] + ": got" + g);
    }
  }

  void expect_tx(const Bytes& want) {
    const auto& frames = dev_->tx_frames();
    if (tx_k_ >= frames.size()) fail("expect_tx " + std::to_string(tx_k_) + ": not sent");
    if (frames[tx_k_] != want) {
      fail("TX frame " + std::to_string(tx_k_) + "\n got  " + to_hex(frames[tx_k_]) + "\n want " +
           to_hex(want));
    }
    ++tx_k_;
  }

  void end() {
    if (ring_k_ != got_.size())
      fail(std::to_string(got_.size() - ring_k_) + " entries read and not expected");
    if (tx_k_ != dev_->tx_frames().size()) fail("frames sent and not expected");
    if (ts_.size() < 2) fail("the timestamp check needs two snapshots");
    check_counts();
    check_gateway();
    check_book();
    const uint64_t lo = ts_.front();
    const uint64_t hi = ts_.back();
    for (const auto& [name, values] : masked_) {
      for (std::size_t i = 0; i < values.size(); ++i) {
        if (values[i] < lo || values[i] > hi) {
          fail(name + " " + std::to_string(values[i]) + " outside TS_SNAPSHOT " +
               std::to_string(lo) + ".." + std::to_string(hi));
        }
        if (i > 0 && values[i] < values[i - 1]) fail(name + " goes back in ring order");
      }
    }
  }

  static std::string hexs(uint64_t v) {
    std::ostringstream s;
    s << "0x" << std::hex << v;
    return s.str();
  }

 private:
  [[noreturn]] static void fail(const std::string& msg) { throw Failure(msg); }

  // The next entry, through EventRing, to the gateway and then the book, as one consumer loop; a
  // broken check fails the test.
  bool poll_entry() {
    hft::Entry e;
    if (loop_) {
      hft::apps::Loop& loop = *loop_;
      const hft::Result<bool> r = loop.step();
      if (!r) fail("Loop: " + hft::to_string(r.error()));
      if (!*r) return false;
      e = loop.entry();
      record_orders(e.ring_idx(), loop.orders());
      record_book(e, loop.book_events());
    } else {
      if (!ring_) fail("a ring entry before the load");
      const hft::Result<bool> r = ring_->poll(e);
      if (!r) fail("EventRing: " + hft::to_string(r.error()));
      if (!*r) return false;
      if (gw_) to_gateway(*gw_, e);
      if (book_) to_book(*book_, e);
    }
    Bytes b(e.bytes().size());
    std::ranges::transform(e.bytes(), b.begin(),
                           [](std::byte x) { return std::to_integer<uint8_t>(x); });
    got_.push_back(std::move(b));
    return true;
  }

  // The consumer's count against the core's: RING_WRITTEN (live), the last snapshot's
  // RING_COMMIT_ENTRIES, and CONS_IDX = the last multiple of kUpdateEvery reported. No drop in the
  // last snapshot, so no entry carries overflow_before.
  void check_counts() {
    if (!ring_ || !driver_) fail("the counts before the load");
    const uint64_t n = ring_->index();
    if (ring_->stats().entries != n || got_.size() != n)
      fail("EventRing counted " + std::to_string(ring_->stats().entries) + " entries at index " +
           std::to_string(n) + ", " + std::to_string(got_.size()) + " read");
    const auto live = driver_->live_counts();
    if (!live) fail("live counts: " + hft::to_string(live.error()));
    if (live->ring_written != n)
      fail("RING_WRITTEN " + std::to_string(live->ring_written) + ", read " + std::to_string(n));
    if (last_.ring.commit_entries != n)
      fail("RING_COMMIT_ENTRIES " + std::to_string(last_.ring.commit_entries) + ", read " +
           std::to_string(n));
    const uint32_t cons = hft::csr::read(*dev_, hft::csr::kConsIdx);
    if (cons != n - (n % kUpdateEvery))
      fail("CONS_IDX " + std::to_string(cons) + " after " + std::to_string(n) + " entries");
    const bool dropped = last_.ring.drop_pkts != 0 || last_.ring.drop_orders != 0;
    if (!dropped && ring_->stats().overflow_before != 0)
      fail("overflow_before on " + std::to_string(ring_->stats().overflow_before) +
           " entries without a drop");
  }

  // The gateway's events against the file's, its own counts, and B10 against the last snapshot
  // (taken at a quiet moment: after the drain).
  void check_gateway() {
    if (!gw_) fail("no host open line");
    if (!gateway_want_) fail("no expect_gateway line");
    for (std::size_t i = 0; i < std::max(got_events_.size(), want_events_.size()); ++i) {
      const std::string got = i < got_events_.size() ? got_events_[i] : "(none)";
      const std::string want = i < want_events_.size() ? want_events_[i] : "(none)";
      if (got != want) fail(std::format("order event {}\n got  {}\n want {}", i, got, want));
    }
    const auto& g = *gateway_want_;
    if (gw_->budget_spent() != g[0] || gw_->max_user_ref() != g[1] || gw_->pending() != g[2]) {
      fail(std::format("gateway: budget_spent {} max_user_ref {} pending {}", gw_->budget_spent(),
                       gw_->max_user_ref(), gw_->pending()));
    }
    const hft::Snapshot::Risk& r = last_.risk;
    const uint64_t rejects = r.reject_kill + r.reject_tx_off + r.reject_invalid + r.reject_locate +
                             r.reject_qty + r.reject_notional + r.reject_budget + r.reject_rate +
                             r.reject_tx_busy + r.reject_ring_full;
    if (counts_[0] != r.orders_sent_host || counts_[1] != r.orders_sent_hw ||
        counts_[2] + last_.ring.drop_orders != rejects || counts_[3] != last_.ring.drop_orders ||
        last_.ring.order_queued != 0) {
      fail(std::format(
          "B10: the gateway's Sent (host, hardware), Rejected, Lost {} {} {} {}; the snapshot's "
          "ORDERS_SENT_HOST, ORDERS_SENT_HW, rejects, RING_DROP_ORDERS {} {} {} {}, queued {}",
          counts_[0], counts_[1], counts_[2], counts_[3], r.orders_sent_host, r.orders_sent_hw,
          rejects, last_.ring.drop_orders, last_.ring.order_queued));
    }
  }

  void to_gateway(hft::OrderGateway& gw, const hft::Entry& e) {
    const auto events = gw.on_entry(e);
    if (!events) fail("on_entry: " + hft::to_string(events.error()));
    record_orders(e.ring_idx(), *events);
  }

  void record_orders(uint32_t at, std::span<const hft::OrderEvent> events) {
    for (hft::OrderEvent ev : events) {
      ev.ts = 0;  // the entry's masked timestamp
      got_events_.push_back(hft::vectors::event_line(at, ev));
      if (ev.fate == hft::OrderFate::kSent)
        ++counts_.at(ev.source == hft::OrderSource::kHost ? 0 : 1);
      if (ev.fate == hft::OrderFate::kRejected) ++counts_.at(2);
      if (ev.fate == hft::OrderFate::kLost) ++counts_.at(3);
    }
  }

  void to_book(hft::Book& book, const hft::Entry& e) {
    const auto events = book.on_entry(e);
    if (!events) fail("Book: " + hft::to_string(events.error()));
    record_book(e, *events);
  }

  void record_book(const hft::Entry& e, std::span<const hft::book::Event> events) {
    for (const hft::book::Event& ev : events) {
      got_book_.push_back(hft::vectors::book_event_line(e.ring_idx(), ev));
    }
  }

  // The book's events, then its summary after the last entry read, against the file's.
  void check_book() {
    if (!book_) fail("no book line");
    if (got_.empty()) fail("the book's summary needs an entry");
    std::vector<std::string> got = got_book_;
    got.push_back(hft::vectors::book_summary_line(static_cast<uint32_t>(got_.size() - 1), *book_,
                                                  book_want_.options.locates));
    const auto& want = book_want_.lines;
    for (std::size_t i = 0; i < std::max(got.size(), want.size()); ++i) {
      const std::string g = i < got.size() ? got[i] : "(none)";
      const std::string x = i < want.size() ? want[i] : "(none)";
      if (g != x) fail(std::format("book line {}\n got  {}\n want {}", i, g, x));
    }
  }

  hft::SimDevice* dev_;  // not owned
  std::optional<hft::Driver> driver_;
  std::optional<hft::EventRing> ring_;
  std::optional<hft::OrderGateway> gw_;
  std::optional<hft::Book> book_;
  std::vector<hft::vectors::Line> strategy_lines_;  // symbol, taker, imbalance
  std::vector<hft::apps::Symbol> symbols_;          // outlives loop_ (declared before it)
  std::optional<hft::apps::Loop> loop_;
  struct BookWant {
    hft::vectors::BookOptions options;
    std::vector<std::string> lines;  // expect_event and expect_summary, in order
  } book_want_;
  std::vector<std::string> got_book_;
  std::vector<std::string> got_events_, want_events_;
  std::optional<std::array<uint64_t, 3>> gateway_want_;  // budget_spent, max_user_ref, pending
  std::array<uint64_t, 4> counts_{};                     // Sent host, Sent hardware, Rejected, Lost
  hft::Snapshot last_;
  std::vector<Bytes> got_;
  std::size_t ring_k_ = 0, tx_k_ = 0;
  std::vector<uint64_t> ts_;
  std::map<std::string, std::vector<uint64_t>> masked_;
};

std::vector<hft::vectors::Line> read_file(const char* path) {
  std::ifstream in(path);
  if (!in) throw Failure(std::string("cannot open ") + path);
  return hft::vectors::read_lines(in);
}

// One line of the file; true at its end line.
bool step(Runner& r, hft::SimDevice& dev, const hft::Config& config,
          const std::vector<std::string>& w) {
  const std::string& c = w[0];
  if (r.consumer_line(w) || c == "cfg") return false;  // cfg: read whole before the run
  if (c == "csr_r") {
    r.csr_r(static_cast<uint32_t>(num(w.at(1))), static_cast<uint32_t>(num(w.at(2))),
            static_cast<uint32_t>(num(w.at(3))));
  } else if (c == "poll") {
    r.poll(static_cast<uint32_t>(num(w.at(1))), static_cast<uint32_t>(num(w.at(2))),
           static_cast<uint32_t>(num(w.at(3))));
  } else if (c == "load") {
    r.load(config, num(w.at(1)));
  } else if (c == "tx_ready") {
    dev.set_tx_ready_percent(static_cast<int>(num(w.at(1))));
  } else if (c == "rx") {
    const Bytes f = parse_bytes(w.at(1));
    dev.rx_frame(f, w.size() > 2 && w[2] == "bad_fcs");
  } else if (c == "idle") {
    dev.run_net_cycles(num(w.at(1)));
  } else if (c == "snapshot") {
    r.snapshot();
  } else if (c == "drain") {
    r.drain(num(w.at(1)), num(w.at(2)));
  } else if (c == "expect_ring") {
    std::vector<Mask> masks;
    for (std::size_t k = 2; k < w.size(); ++k) masks.push_back(parse_mask(w[k]));
    r.expect_ring(parse_bytes(w.at(1)), masks);
  } else if (c == "expect_tx") {
    r.expect_tx(parse_bytes(w.at(1)));
  } else if (c == "end") {
    r.end();
    return true;
  } else {
    throw Failure("unknown command " + c);
  }
  return false;
}

int run(const char* path, uint32_t seed) {
  const auto lines = read_file(path);
  if (lines.empty() || lines[0].words[0] != "memory" || lines[0].words.size() != 3) {
    throw Failure("the first line must be memory");
  }
  hft::SimConfig cfg;
  cfg.ring_iova = num(lines[0].words[1]);
  cfg.ring_bytes = num(lines[0].words[2]);
  cfg.seed = seed;
  hft::SimDevice dev(cfg);
  std::ranges::fill(dev.event_ring_memory(), kStale);
  const hft::Config config = hft::vectors::read_config(lines);
  Runner r(dev);
  bool ended = false;
  for (std::size_t i = 1; i < lines.size() && !ended; ++i) {
    try {
      ended = step(r, dev, config, lines[i].words);
    } catch (const std::exception& e) {
      std::println(stderr, "{}: line {} ({}): {}", path, lines[i].number, lines[i].words[0],
                   e.what());
      return 1;
    }
  }
  if (!ended) {
    std::println(stderr, "{}: no end line", path);
    return 1;
  }
  std::println("cosim smoke: PASS ({} lines, {} net cycles, {} TX frames)", lines.size(),
               dev.net_cycles(), dev.tx_frames().size());
  return 0;
}

}  // namespace

// main's signature is fixed: argv cannot be declared const.
// Nothing escapes it: the handlers write with fputs, which does not throw.
int main(int argc, char** argv) {  // NOLINT(misc-const-correctness)
  try {
    if (argc < 2) {
      std::println(stderr, "usage: {} <vector file> [seed]", argv[0]);
      return 2;
    }
    return run(argv[1], argc > 2 ? static_cast<uint32_t>(std::stoul(argv[2])) : 1U);
  } catch (const std::exception& e) {
    std::fputs("cosim smoke: ", stderr);
    std::fputs(e.what(), stderr);
    std::fputs("\n", stderr);
  } catch (...) {
    std::fputs("cosim smoke: unknown exception\n", stderr);
  }
  return 1;
}

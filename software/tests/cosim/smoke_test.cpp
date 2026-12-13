// Co-simulation smoke test (audit/15 §2.7, S6): runs a vector file from
// firmware/tb/common/cosim_vectors.py through hft::SimDevice and checks every expected value. The
// expectations come from the Python models (decision 6); this file only executes and compares.
// hft::Driver loads the file's configuration and takes the snapshots (audit/20 S6); the ring memory
// starts with stale bytes, so a load that does not zero it fails. Ring entries are read as host
// software reads them (both ctrl bytes with the expected phase).
//
// Masked fields (timestamps) are checked for order instead: each one non-decreasing in ring order
// and between TS_SNAPSHOT of the first and the last snapshot. Every other byte must be equal. After
// the drain the test runs on and checks that no further entry or frame appears.
//
// Usage: hft_smoke <vector file> [seed]
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <fstream>
#include <ios>
#include <map>
#include <optional>
#include <print>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "config_reader.hpp"
#include "gen/event_desc.h"
#include "hft/config.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "sim_device.hpp"
#include "vectors.hpp"

namespace {

using Bytes = std::vector<uint8_t>;
using hft::vectors::Mask;
using hft::vectors::parse_bytes;
using hft::vectors::parse_hex;
using hft::vectors::parse_mask;

constexpr std::size_t kEntry = 128;
constexpr std::array<std::size_t, 2> kCtrl = {offsetof(hft::desc::EosEntry, ctrl0),
                                              offsetof(hft::desc::EosEntry, ctrl1)};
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
  explicit Runner(hft::SimDevice& dev) : dev_(&dev) {
    const auto mem = dev_->event_ring_memory();
    slots_ = mem.size() / kEntry;
  }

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
  }

  // The driver's snapshot; its TS_SNAPSHOT is kept for the timestamp check.
  void snapshot() {
    if (!driver_) fail("a snapshot before the load");
    const auto s = driver_->snapshot();
    if (!s) fail("snapshot: " + hft::to_string(s.error()));
    ts_.push_back(s->ts_snapshot);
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

  // The next entry if both ctrl bytes show the expected phase (the NVMe pattern, host rule 2).
  bool poll_entry() {
    const auto mem = dev_->event_ring_memory();
    const std::size_t idx = got_.size();
    const std::size_t base = (idx % slots_) * kEntry;
    const bool phase = (idx / slots_) % 2 == 0;  // 1 on the first pass
    for (const std::size_t c : kCtrl) {
      if (((mem[base + c] & std::byte{hft::desc::kCtrlPhase}) != std::byte{0}) != phase)
        return false;
    }
    Bytes e(kEntry);
    for (std::size_t i = 0; i < kEntry; ++i) e[i] = static_cast<uint8_t>(mem[base + i]);
    if (le(e, 16, 4) != (idx & 0xFFFF'FFFF))
      fail("entry " + std::to_string(idx) + ": ring_idx " + std::to_string(le(e, 16, 4)));
    got_.push_back(std::move(e));
    return true;
  }

  hft::SimDevice* dev_;  // not owned
  std::optional<hft::Driver> driver_;
  std::size_t slots_ = 0;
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
  for (std::size_t i = 1; i < lines.size(); ++i) {
    const auto& w = lines[i].words;
    const std::string& c = w[0];
    try {
      if (c == "csr_w") {
        dev.csr_write32(static_cast<uint32_t>(num(w.at(1))), static_cast<uint32_t>(num(w.at(2))));
      } else if (c == "csr_r") {
        r.csr_r(static_cast<uint32_t>(num(w.at(1))), static_cast<uint32_t>(num(w.at(2))),
                static_cast<uint32_t>(num(w.at(3))));
      } else if (c == "poll") {
        r.poll(static_cast<uint32_t>(num(w.at(1))), static_cast<uint32_t>(num(w.at(2))),
               static_cast<uint32_t>(num(w.at(3))));
      } else if (c == "cfg") {
        // read whole before the run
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
        ended = true;
        break;
      } else {
        throw Failure("unknown command " + c);
      }
    } catch (const std::exception& e) {
      std::println(stderr, "{}: line {} ({}): {}", path, lines[i].number, c, e.what());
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

// A core and the host's parts for the tests of apps::HotThread (audit/25 S5): HotDevice may be used
// by the hot thread and the test's thread at once, as device.hpp allows. Its ring entries are EOS
// ones, which every part takes and none acts on.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>

#include "gen/event_desc.h"
#include "hft/book.hpp"
#include "hft/config.hpp"
#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/itch.hpp"
#include "hft/order_gateway.hpp"
#include "hft/ring_region.hpp"
#include "hot_thread.hpp"
#include "imbalance.hpp"
#include "loop.hpp"
#include "threshold_taker.hpp"
#include "trading_state.hpp"
#include "until.hpp"

namespace hft::apps::hot {

inline constexpr unsigned kLog2 = kRingLog2Min;
inline constexpr uint32_t kN = uint32_t{1} << kLog2;

template <class T>
T must(Result<T> r) {
  if (!r) throw std::runtime_error(to_string(r.error()));
  return *std::move(r);
}

class HotDevice : public Device {
 public:
  void csr_write32(uint32_t addr, uint32_t value) override {
    // An exchange: a write that comes after another thread's has seen it, as at the core.
    if (addr == csr::kRiskCtrl.addr()) {
      kill_.exchange(value, std::memory_order_acq_rel);
      kill_writes_.fetch_add(1);
    }
    if (addr == csr::kResetSeen.addr()) reset_seen_.store(value, std::memory_order_release);
    if (addr == csr::kConsIdx.addr()) cons_.store(value, std::memory_order_release);
    if (addr == csr::kStatsCtrl.addr()) ++stats_asked_;
    if (addr == csr::kBudgetAdd.addr()) budget_.fetch_add(value);
  }
  uint32_t csr_read32(uint32_t addr) override {
    if (addr == csr::kRiskCtrl.addr()) return kill_.load(std::memory_order_acquire);
    if (addr == csr::kResetSeen.addr()) return reset_seen_.load(std::memory_order_acquire);
    if (addr == csr::kId.addr()) return kCoreId;
    if (addr == csr::kVersion.addr()) return kVersionMajor << 16U | kVersionMinor;
    if (addr == csr::kRingStatus.addr()) return ring_status_.load();
    if (addr == csr::kRingDoneIdx.addr()) return done_idx_.load();
    if (addr == csr::kStatsSeq.addr()) {
      if (!stats_held_.load()) stats_seq_ = stats_asked_;
      return stats_seq_;
    }
    if (addr == decltype(csr::kRingBrespErr)::kLo) return bresp_err_.load();
    if (addr == csr::kTxStatus.addr()) return 1;  // cfg_valid
    if (addr == csr::kTxUserref.addr()) return 7;
    return 0;
  }
  std::span<std::byte> event_ring_memory() override { return region_.bytes(); }
  [[nodiscard]] uint64_t ring_iova() const override { return 0x1000; }

  // ---- the test's thread ----
  [[nodiscard]] uint32_t kill() const { return kill_.load(); }
  [[nodiscard]] uint32_t kill_writes() const { return kill_writes_.load(); }
  [[nodiscard]] uint32_t budget() const { return budget_.load(); }
  [[nodiscard]] uint32_t written() const { return next_; }
  [[nodiscard]] bool reset_seen() const { return reset_seen_.load() != 0; }

  void set_ring_status(uint32_t value) { ring_status_ = value; }
  void set_done_idx(uint32_t value) { done_idx_ = value; }
  void set_bresp_err(uint32_t value) { bresp_err_ = value; }
  // While held, no snapshot is taken; those asked for are when it is released.
  void hold_snapshots(bool on) { stats_held_ = on; }

  // n more entries, each once the ring has room; false if it never does.
  [[nodiscard]] bool write(uint32_t n, desc::Kind kind = desc::Kind::EOS) {
    for (; n > 0; --n) {
      if (!until([this] { return next_ - cons_.load(std::memory_order_acquire) < kN; }))
        return false;
      write_one(kind);
    }
    return true;
  }
  // The core after a reset: killed, and its next ring starts at entry 0 (after a load).
  void reset() {
    next_ = 0;
    kill_.store(1);
    reset_seen_.store(1, std::memory_order_release);
  }

 private:
  void write_one(desc::Kind kind) {
    constexpr std::size_t kCtrl0 = offsetof(desc::EosEntry, ctrl0);
    constexpr std::size_t kCtrl1 = offsetof(desc::EosEntry, ctrl1);
    std::array<std::byte, desc::kEntryBytes> image{};
    std::memcpy(image.data() + offsetof(desc::EosEntry, ring_idx), &next_, sizeof next_);
    image[offsetof(desc::EosEntry, kind)] = static_cast<std::byte>(kind);
    const bool phase = ((next_ >> kLog2) & 1U) == 0;
    const auto ctrl = static_cast<std::byte>(desc::kVersion | (phase ? desc::kCtrlPhase : 0U));
    std::byte* const to = region_.bytes().data() + (std::size_t{next_ % kN} * desc::kEntryBytes);
    std::memcpy(to, image.data(), kCtrl0);
    std::memcpy(to + kCtrl0 + 1, image.data() + kCtrl0 + 1, kCtrl1 - kCtrl0 - 1);
    std::atomic_ref<std::byte>(to[kCtrl0]).store(ctrl, std::memory_order_release);
    std::atomic_ref<std::byte>(to[kCtrl1]).store(ctrl, std::memory_order_release);
    ++next_;
  }

  RingRegion region_ = must(RingRegion::create(kLog2));
  std::atomic<uint32_t> kill_{1};
  std::atomic<uint32_t> kill_writes_{0};
  std::atomic<uint32_t> reset_seen_{0};
  std::atomic<uint32_t> cons_{0};
  std::atomic<uint32_t> budget_{0};
  std::atomic<uint32_t> ring_status_{0};
  std::atomic<uint32_t> done_idx_{0};
  std::atomic<uint32_t> bresp_err_{0};
  std::atomic<bool> stats_held_{false};
  uint32_t stats_asked_ = 0;  // the hot thread's, as the next one
  uint32_t stats_seq_ = 0;
  uint32_t next_ = 0;  // the test's: the producer index
};

inline Config config() {
  Config c;
  c.ring.size_log2 = kLog2;
  c.order.emplace().userref_next = 1;
  return c;
}

// The parts, loaded and started, and the thread (not started), on a HotDevice or a class of it.
template <class Dev = HotDevice>
class Rig {
 public:
  explicit Rig(HotThreadOptions options = {})
      : driver(dev, config()),
        ring(loaded()),
        gateway(must(OrderGateway::create(dev, {.prefix = "AB"}))),
        book(must(Book::create({.locates = kLocates, .levels = 4, .orders = 8}))),
        symbols{{{.state = TradingState(kLocate, kStock),
                  .taker = must(ThresholdTaker::create({.locate = kLocate,
                                                        .slot = 3,
                                                        .threshold = 10'000,
                                                        .min_shares = 10,
                                                        .qty = 100,
                                                        .max_buy = 900})),
                  .imbalance = must(Imbalance::create({.locate = kLocate,
                                                       .stock = kStock,
                                                       .qty = 80,
                                                       .enter = 800,
                                                       .exit = 200,
                                                       .max_spread = 200,
                                                       .max_buy = 400,
                                                       .inventory = 300}))}}},
        loop(must(Loop::create(driver, ring, gateway, book, symbols))),
        hot(dev, driver, ring, loop, options) {
    if (const auto r = loop.start(); !r) throw std::runtime_error(to_string(r.error()));
  }

  // One command and its reply; nothing else may be under way.
  HotReply ask(HotCommand command, uint32_t value = 0) {
    if (!hot.send(command, value)) throw std::runtime_error("the command was not taken");
    return answer();
  }
  HotReply answer() {
    HotReply answer;
    const bool came = until([&] {
      const auto r = hot.reply();
      if (r) answer = *r;
      return r.has_value();
    });
    if (!came) throw std::runtime_error("no reply");
    return answer;
  }

  Dev dev;
  Driver driver;
  EventRing ring;
  OrderGateway gateway;
  Book book;
  std::array<Symbol, 1> symbols;
  Loop loop;
  HotThread hot;

 private:
  static constexpr uint16_t kLocate = 5;
  static constexpr std::array<uint16_t, 1> kLocates{kLocate};
  static constexpr itch::Stock kStock{'A', 'A', 'P', 'L', ' ', ' ', ' ', ' '};

  EventRing loaded() {
    if (const auto r = driver.load(); !r) throw std::runtime_error(to_string(r.error()));
    return must(EventRing::create(dev, kLog2));
  }
};

}  // namespace hft::apps::hot

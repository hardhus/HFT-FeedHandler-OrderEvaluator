// Driver::emergency_kill() against the owner's kill = 0 (audit/25 decision 3): two threads, let go
// together again and again. However the two meet, the core ends killed. The device orders the
// writes of both threads as a register of the core does; the moments in between, one by one, are
// driver_test.cpp's.
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <barrier>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <thread>

#include "hft/config.hpp"
#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"

namespace hft {
namespace {

constexpr unsigned kLog2 = 4;

// A core that loads; only RISK_CTRL is a register two threads write.
class KillDevice final : public Device {
 public:
  void csr_write32(uint32_t addr, uint32_t value) override {
    // An exchange: a write that comes after another thread's has seen it, as at the core.
    if (addr == csr::kRiskCtrl.addr()) kill_.exchange(value, std::memory_order_acq_rel);
  }
  uint32_t csr_read32(uint32_t addr) override {
    if (addr == csr::kRiskCtrl.addr()) return kill_.load(std::memory_order_acquire);
    if (addr == csr::kId.addr()) return kCoreId;
    if (addr == csr::kVersion.addr()) return kVersionMajor << 16U | kVersionMinor;
    if (addr == csr::kTxStatus.addr()) return 1;  // cfg_valid
    return 0;
  }
  std::span<std::byte> event_ring_memory() override { return memory_; }
  [[nodiscard]] uint64_t ring_iova() const override { return 0x1000; }

  [[nodiscard]] uint32_t kill() const { return kill_.load(); }

 private:
  alignas(kRingEntryBytes) std::array<std::byte, (kRingEntryBytes << kLog2)> memory_{};
  std::atomic<uint32_t> kill_{1};
};

struct Core {
  Core() : driver(dev, config()) {}
  static Config config() {
    Config c;
    c.ring.size_log2 = kLog2;
    c.order.emplace().userref_next = 1;
    return c;
  }
  KillDevice dev;
  Driver driver;
};

// `open` and an emergency kill at the same time, on a new core each time. The kill comes
// up to `spread` steps of a counter late, so it meets every part of `open`.
template <class Prepare, class Open>
void race(int rounds, int spread, Prepare prepare, Open open) {
  std::unique_ptr<Core> core;
  std::barrier sync(2);
  const std::jthread owner([&] {
    for (int i = 0; i < rounds; ++i) {
      sync.arrive_and_wait();
      const Result<void> r = open(core->driver);
      EXPECT_TRUE(r || r.error().code == Error::Code::kEmergencyKilled);
      sync.arrive_and_wait();
    }
  });
  for (int i = 0; i < rounds; ++i) {
    core = std::make_unique<Core>();
    prepare(core->driver);
    sync.arrive_and_wait();
    for (std::atomic<int> spin = i * 7919 % spread; spin > 0; --spin) {
    }
    core->driver.emergency_kill();
    sync.arrive_and_wait();
    EXPECT_EQ(core->dev.kill(), 1U) << "round " << i;
  }
}

TEST(EmergencyKill, WinsAgainstARelease) {
  race(
      20'000, 64,
      [](Driver& d) {
        ASSERT_TRUE(d.load().has_value());
        ASSERT_TRUE(d.set_kill(true).has_value());
      },
      [](Driver& d) { return d.set_kill(false); });
}

TEST(EmergencyKill, WinsAgainstTheFirstLoad) {
  race(5'000, 8'000, [](Driver&) {}, [](Driver& d) { return d.load(); });
}

}  // namespace
}  // namespace hft

// hft::Driver (audit/20 S4, decision 1): loads a Config into the core by the software contract
// after reset (core README), register by register, in its order:
//   1. ID and VERSION, RESET_SEEN = 0;  2. NET and NET_COMMIT;  3. all SYMBOL words;
//   4. the ring: RING_BUSY = 0, the memory zeroed, CONS_IDX = 0, base, size, enable, enable_err;
//   5. FEED with ITCH_CTRL and FEED_COMMIT;  6. both commit_busy = 0;
//   7. with an order path, kill still 1: RISK and RISK_COMMIT, all LOCATE_ALLOW words, BUDGET_ADD,
//      each rule (RULE_SEL, shadow, RULE_COMMIT, its RULE_STATUS bit) and one RULE_ARM, the TX
//      template, TX_OUCH and TX_COMMIT (TX_STATUS), TX_USERREF_NEXT (TX_STATUS), tx_en = 1;
//   8. kill = 0 last.
// Then RESET_SEEN once more: 1 means a reset hit the load, which starts again at step 1.
//
// The driver keeps the Config and never reads the configuration back. Without an order path step 7
// and 8 are skipped and the kill switch stays on. No interrupt: IRQ_RING_IDX is not written. A
// resync is not part of the load: after a reset the feed is out of sync and learns from the first
// packet.
#pragma once

#include <cstddef>
#include <cstdint>

#include "hft/config.hpp"
#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/error.hpp"

namespace hft {

inline constexpr uint32_t kCoreId = 0x4846'5431;  // "HFT1"
// VERSION is major.minor; a minor step only adds registers. 5.5 has every register used here.
inline constexpr uint32_t kVersionMajor = 5;
inline constexpr uint32_t kVersionMinor = 5;
inline constexpr std::size_t kRingEntryBytes = 128;
inline constexpr uint64_t kRingAlign = 4096;

struct DriverOptions {
  csr::Limits limits;
  unsigned load_attempts = 3;  // loads that may each be hit by a reset; at least 1
};

class Driver {
 public:
  // The device outlives the driver.
  Driver(Device& dev, const Config& config, DriverOptions options = {});

  // validate(config), the ring memory against the config (4 KiB aligned, 128 << size_log2 bytes),
  // then the contract's steps. Nothing is written when a check before step 1 fails.
  Result<void> load();

  [[nodiscard]] const Config& config() const { return config_; }

  // The count of FEED commits since the ring was set up, as the core stamps it in each entry's
  // cfg_epoch (8 bits, wraps): 1 after a load.
  [[nodiscard]] uint8_t cfg_epoch() const { return epoch_; }

 private:
  Result<void> check_ring_memory();
  Result<void> load_once();
  void load_net();
  Result<void> load_ring();
  void load_feed();
  Result<void> load_order(const OrderPathConfig& order);
  Result<void> load_rules(const OrderPathConfig& order);
  Result<void> load_tx(const OrderPathConfig& order);

  Device* dev_;
  Config config_;
  DriverOptions options_;
  uint8_t epoch_ = 0;
};

}  // namespace hft

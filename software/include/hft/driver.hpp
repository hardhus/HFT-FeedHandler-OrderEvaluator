// hft::Driver (audit/20 S4, decision 1): loads a Config into the core by the software contract
// after reset (core README), register by register, in its order:
//   1. ID and VERSION, RESET_SEEN = 0;  2. NET and NET_COMMIT;  3. all SYMBOL words;
//   4. the ring: RING_BUSY = 0, the memory zeroed, CONS_IDX = 0, base, size, enable, enable_err;
//   5. FEED with ITCH_CTRL and FEED_COMMIT, with resync if FeedConfig::resync;
//   6. both commit_busy = 0;
//   7. with an order path, kill still 1: RISK and RISK_COMMIT, all LOCATE_ALLOW words, BUDGET_ADD,
//      each rule (RULE_SEL, shadow, RULE_COMMIT, its RULE_STATUS bit) and one RULE_ARM, the TX
//      template, TX_OUCH and TX_COMMIT (TX_STATUS), TX_USERREF_NEXT (TX_STATUS), tx_en = 1;
//   8. kill = 0 last.
// Then RESET_SEEN once more: 1 means a reset hit the load, which starts again at step 1.
//
// The driver keeps the Config and never reads the configuration back. Without an order path step 7
// and 8 are skipped and the kill switch stays on. No interrupt: IRQ_RING_IDX is not written.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "hft/config.hpp"
#include "hft/counters.hpp"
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
  // then the contract's steps. Nothing is written when a check before step 1 fails. It is the load
  // after a reset: it forgets a snapshot request that timed out (the reset dropped it).
  Result<void> load();

  [[nodiscard]] const Config& config() const { return config_; }

  // The count of FEED commits since the ring was set up, as the core stamps it in each entry's
  // cfg_epoch (8 bits, wraps): 1 after a load.
  [[nodiscard]] uint8_t cfg_epoch() const { return epoch_; }

  // The loads that completed. Each one zeroed the ring memory and enabled the ring again at entry
  // 0: restart every EventRing on it after a load (audit/21 decision 3). After a failed load the
  // ring's state is unknown; load again before reading it.
  [[nodiscard]] uint64_t loads() const { return loads_; }

  // The STATS snapshot protocol (core README "Counters and snapshot"; one software owner): read
  // STATS_SEQ, write STATS_CTRL.snapshot, read STATS_SEQ until it changes (kTimeout after
  // limits.poll_reads reads, with the value it kept), then every snapshot register in address
  // order, each 64-bit counter LO then HI. After a timeout the request may still land (a stopped
  // net clock): the next call first waits for STATS_SEQ to leave the value it kept, then makes its
  // own request, so two requests are never in flight together.
  Result<Snapshot> snapshot();

  // RING_WRITTEN, RING_BRESP_ERR and MBOX_DROP, each HI, LO, HI (kTornCounter after
  // limits.counter_reads rounds).
  Result<LiveCounts> live_counts();

 private:
  Result<void> check_ring_memory();
  Result<void> load_once();
  void load_net();
  Result<void> load_ring();
  void load_feed();
  Result<void> load_order(const OrderPathConfig& order);
  Result<void> load_rules(const OrderPathConfig& order);
  Result<void> load_tx(const OrderPathConfig& order);
  Result<uint32_t> wait_stats_seq(uint32_t from);

  Device* dev_;
  Config config_;
  DriverOptions options_;
  uint8_t epoch_ = 0;
  uint64_t loads_ = 0;
  std::optional<uint32_t> late_seq_;  // STATS_SEQ a timed-out snapshot request left unchanged
};

}  // namespace hft

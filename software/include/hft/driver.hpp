// hft::Driver (audit/20 S4, decision 1): loads a Config into the core by the software contract
// after reset (core README), register by register, in its order:
//   1. ID and VERSION, RESET_SEEN = 0;  2. NET and NET_COMMIT;  3. all SYMBOL words;
//   4. the ring: RING_BUSY = 0, the memory zeroed, CONS_IDX = 0, base, size, enable, enable_err;
//   5. FEED with ITCH_CTRL and FEED_COMMIT, with resync if FeedConfig::resync;
//   6. both commit_busy = 0;
//   7. with an order path, kill still 1: RISK and RISK_COMMIT, all LOCATE_ALLOW words, BUDGET_ADD,
//      each rule (RULE_SEL, shadow, RULE_COMMIT, its RULE_STATUS bit) and one RULE_ARM, the TX
//      template, TX_OUCH and TX_COMMIT (TX_STATUS), TX_USERREF_NEXT (TX_STATUS), tx_en (1 unless
//      set_tx_en(false));
//   8. kill = 0 last (unless set_kill(true)).
// Then RESET_SEEN once more: 1 means a reset hit the load, which starts again at step 1.
//
// The driver keeps the Config and never reads the configuration back. Without an order path step 7
// and 8 are skipped and the kill switch stays on. No interrupt: IRQ_RING_IDX is not written.
//
// The order path commands (audit/22 S2) change the core while it runs and the kept Config with it,
// so a later load writes what the core had. Slow path: the core answers RISK, STRATEGY and TX
// commands only after every MBOX_SEND before them has been decided, and a kill written after one
// waits for it (core README "Kill switch latency"). kill and tx_en are levels the driver keeps: a
// load writes tx_en as kept and releases kill only if it was not set.
//
// A load after the first one that completed is a load after a reset (audit/22 R1; a second load
// is made only then): it leaves the order path closed. kill stays 1 (killed() is true after it),
// no RULE_ARM, no BUDGET_ADD and the kept budget_add 0, so no budget is given twice; opening the
// path again is the caller's call. Its UserRefNum is stale (R4: the reset may have erased
// ORDER_SENT entries, and the exchange ignores an order whose number is not above every earlier
// one) unless OrderGateway::after_reset() gave a fresh one since the last load: while stale,
// set_kill(false) fails with kUserrefStale and only set_userref_next() clears it.
//
// One thread owns the driver. The exceptions are emergency_kill() and emergency_killed(): another
// thread may stop the core with them while the owner is stuck or in any other call. There is no way
// back: from then on set_kill(false), and a load, fail with kEmergencyKilled; the process starts
// again. The owner may be releasing kill at that very moment, so after each kill = 0 it reads a
// register (the write has reached the core then) and looks at the flag once more, and writes
// kill = 1 itself if it is set. emergency_kill() sets the flag before its own kill = 1, so
// whichever of the two writes the core takes last, kill ends at 1 (device.hpp says what this asks
// of a device).
#pragma once

#include <atomic>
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

  // Order path commands. Each fails with kNoOrderPath (nothing written) without an order path in
  // the Config, and changes the kept Config only when the core took it.
  //
  // The health check's RESET_SEEN read (slow path): true when the core was reset since the last
  // load. Then: read the ring to its end, OrderGateway::after_reset(), load(), restart the ring.
  [[nodiscard]] bool reset_seen();

  // RISK_CTRL.kill and TX_CTRL.tx_en: direct levels. A kill rise or a tx_en fall cancels the
  // orders queued for TX; kill also disarms every rule. set_kill(false) fails with kUserrefStale
  // (nothing written) while the UserRefNum is stale.
  Result<void> set_kill(bool on);
  Result<void> set_tx_en(bool on);
  // Any thread (see above).
  void emergency_kill();
  [[nodiscard]] bool emergency_killed() const {
    return emergency_killed_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool killed() const { return killed_; }
  [[nodiscard]] bool tx_enabled() const { return tx_en_; }
  // The limits and RISK_COMMIT (it also refills the token bucket).
  Result<void> commit_limits(const RiskLimits& limits);
  // BUDGET_ADD. The kept budget_add is the total added, saturating at 2^32 - 1 as the core's
  // budget does; what is left is that minus what the accepted orders spent.
  Result<void> add_budget(uint32_t n);
  // Rule n: RULE_SEL, the shadow and RULE_COMMIT, which disarms it (kBadConfig for a field that
  // does not fit or n >= kRules). A rule RULE_STATUS shows refused never fires: kRuleRefused, and
  // the kept slot is emptied (a load leaves an empty slot in its reset state, which never fires).
  Result<void> commit_rule(unsigned n, const Rule& rule);
  // RULE_ARM and RULE_DISARM. Arming is not kept: a load arms every rule in the Config.
  Result<void> arm_rules(uint8_t mask);
  Result<void> disarm_rules(uint8_t mask);
  // The one LOCATE_ALLOW word that holds locate.
  Result<void> set_locate_allowed(uint16_t locate, bool allowed);
  // The template, TX_OUCH and TX_COMMIT. Only while the path is closed (kill = 1 or tx_en = 0):
  // else kPathOpen and nothing written. kTxRefused when TX_STATUS shows it was not taken (the
  // core keeps its previous TX configuration, and so does the kept Config).
  Result<void> commit_tx(const TxConfig& tx);
  // TX_USERREF_NEXT (kBadConfig for 0). The core takes it only while kill = 1 and no order is
  // queued: else kUserrefIgnored. Taken, it clears the stale UserRefNum.
  Result<void> set_userref_next(uint32_t value);
  // OrderGateway::reconcile_begin()'s probe (audit/22 question 8): TX_USERREF read and written
  // back to TX_USERREF_NEXT, with set_userref_next()'s errors (kBadConfig for a TX_USERREF of 0).
  // It keeps a stale UserRefNum stale: the value it writes is the core's own.
  Result<void> probe_userref();
  [[nodiscard]] bool userref_stale() const { return userref_stale_; }

 private:
  // Only OrderGateway::after_reset() may say a UserRefNum is fresh (R4): it computes it from what
  // the ring showed. A public setter would let any call open the path with a number too small.
  friend class OrderGateway;
  // The fresh next UserRefNum for the next load, kept as userref_next; that load, once it
  // completes, takes it and is not stale. With an order path (after_reset() checks).
  void keep_fresh_userref(uint32_t value);

  // kill = 1 and kEmergencyKilled if emergency_kill() was called; after a kill = 0 and a read.
  Result<void> settle_kill();
  Result<void> check_ring_memory();
  Result<void> load_once(bool reload);
  void load_net();
  Result<void> load_ring();
  void load_feed();
  Result<void> load_order(const OrderPathConfig& order, bool reload);
  Result<void> load_rules(const OrderPathConfig& order, bool reload);
  Result<void> load_tx(const OrderPathConfig& order);
  Result<void> write_rule(unsigned n, const Rule& rule);
  Result<void> write_tx(const TxConfig& tx);
  Result<void> write_userref_next(uint32_t value);
  Result<uint32_t> wait_stats_seq(uint32_t from);

  Device* dev_;
  Config config_;
  DriverOptions options_;
  uint8_t epoch_ = 0;
  uint64_t loads_ = 0;
  bool killed_ = false;  // the levels a load leaves (with an order path)
  bool tx_en_ = true;
  bool fresh_userref_ = false;  // keep_fresh_userref() since the last load that completed
  bool userref_stale_ = false;
  std::atomic<bool> emergency_killed_{false};
  std::optional<uint32_t> late_seq_;  // STATS_SEQ a timed-out snapshot request left unchanged
};

}  // namespace hft

// hft::Driver: see hft/driver.hpp.
#include "hft/driver.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <utility>

#include "hft/config.hpp"
#include "hft/counters.hpp"
#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/error.hpp"

namespace hft {

namespace {

Result<void> fail(Error::Code code, uint32_t addr, uint32_t value) {
  return std::unexpected(Error{.code = code, .addr = addr, .value = value});
}

uint32_t lo32(uint64_t v) { return static_cast<uint32_t>(v); }
uint32_t hi32(uint64_t v) { return static_cast<uint32_t>(v >> 32U); }

template <std::size_t... I>
void write_filters(Device& dev, const NetConfig& net, std::index_sequence<I...> /*filters*/) {
  (
      [&] {
        const NetFilter& f = net.filters[I];
        csr::write(dev, csr::kFilterIp<I>, f.ip);
        csr::write(dev, csr::kFilterPortEn<I>,
                   csr::FilterPort::put(f.port) | csr::FilterEn::put(f.en ? 1 : 0));
      }(),
      ...);
}

// The limits and RISK_COMMIT.
void write_limits(Device& dev, const RiskLimits& risk) {
  csr::write(dev, csr::kMaxQty, risk.max_qty);
  csr::write(dev, csr::kMaxNotionalLo, lo32(risk.max_notional));
  csr::write(dev, csr::kMaxNotionalHi, hi32(risk.max_notional));
  csr::write(dev, csr::kRateRefill, risk.refill);
  csr::write(dev, csr::kRatePeriod, risk.period);
  csr::write(dev, csr::kRateBurst, risk.burst);
  csr::write(dev, csr::kRiskCommit, csr::RiskCommit::put(1));
}

}  // namespace

Driver::Driver(Device& dev, const Config& config, DriverOptions options)
    : dev_(&dev), config_(config), options_(options) {}

Result<void> Driver::load() {
  if (auto r = validate(config_); !r) return r;
  if (emergency_killed()) return fail(Error::Code::kEmergencyKilled, csr::kRiskCtrl.addr(), 0);
  if (auto r = check_ring_memory(); !r) return r;
  late_seq_.reset();  // a reset drops every request in flight
  const bool reload = loads_ > 0;
  const unsigned attempts = std::max(options_.load_attempts, 1U);
  for (unsigned i = 0; i < attempts; ++i) {
    if (auto r = load_once(reload); !r) return r;
    const bool reset = csr::ResetSeen::get(csr::read(*dev_, csr::kResetSeen)) != 0;
    if (auto r = settle_kill(); !r) return r;  // that read came after load_once()'s kill = 0
    if (!reset) {
      ++loads_;
      // Taken only by a load that completed: a reset after it needs a fresh one again (R4).
      if (reload && config_.order) userref_stale_ = !fresh_userref_;
      fresh_userref_ = false;
      return {};
    }
  }
  return fail(Error::Code::kResetDuringLoad, csr::kResetSeen.addr(), 1);
}

Result<void> Driver::check_ring_memory() {
  const uint64_t iova = dev_->ring_iova();
  if (iova % kRingAlign != 0)
    return fail(Error::Code::kBadConfig, csr::kRingBaseLo.addr(), lo32(iova));
  const std::size_t bytes = dev_->event_ring_memory().size();
  if (bytes != kRingEntryBytes << config_.ring.size_log2) {
    return fail(Error::Code::kBadConfig, csr::kRingSizeLog2.addr(), config_.ring.size_log2);
  }
  return {};
}

Result<void> Driver::load_once(bool reload) {
  Device& dev = *dev_;
  // 1
  if (const uint32_t id = csr::read(dev, csr::kId); id != kCoreId) {
    return fail(Error::Code::kBadId, csr::kId.addr(), id);
  }
  const uint32_t version = csr::read(dev, csr::kVersion);
  if (version >> 16U != kVersionMajor || (version & 0xFFFFU) < kVersionMinor) {
    return fail(Error::Code::kBadVersion, csr::kVersion.addr(), version);
  }
  csr::write(dev, csr::kResetSeen, 0);
  // 2, 3
  load_net();
  csr::write(dev, csr::kSymbol, config_.symbols.words());
  // 4
  if (auto r = load_ring(); !r) return r;
  // 5, 6
  load_feed();
  if (auto r = csr::poll(dev, csr::kNetStatus, csr::NetCommitBusy::kMask, 0, options_.limits); !r) {
    return std::unexpected(r.error());
  }
  if (auto r = csr::poll(dev, csr::kFeedStatus, csr::FeedCommitBusy::kMask, 0, options_.limits);
      !r) {
    return std::unexpected(r.error());
  }
  if (!config_.order) return {};
  // 7, 8; after a reset the path stays closed (R1)
  if (reload) {
    killed_ = true;
    config_.order->budget_add = 0;
  }
  if (auto r = load_order(*config_.order, reload); !r) return r;
  // Not even for a moment after an emergency kill; load() looks again.
  if (!killed_ && !emergency_killed()) csr::write(dev, csr::kRiskCtrl, csr::RiskCtrlKill::put(0));
  return {};
}

void Driver::load_net() {
  Device& dev = *dev_;
  const NetConfig& net = config_.net;
  csr::write(dev, csr::kNetCtrl,
             csr::NetCtrlRxEn::put(net.rx_en ? 1 : 0) |
                 csr::NetCtrlAcceptBcast::put(net.accept_bcast ? 1 : 0));
  csr::write(dev, csr::kLocalMacLo, lo32(net.mac));
  csr::write(dev, csr::kLocalMacHi, csr::LocalMacHi::put(hi32(net.mac)));
  write_filters(dev, net, std::make_index_sequence<csr::kFilterCount>{});
  csr::write(dev, csr::kNetCommit, 1);
}

// Host rules 1, 6 and 8 of the event ring.
Result<void> Driver::load_ring() {
  Device& dev = *dev_;
  if (auto r = csr::poll(dev, csr::kRingBusy, csr::RingBusy::kMask, 0, options_.limits); !r) {
    return std::unexpected(r.error());
  }
  std::ranges::fill(dev.event_ring_memory(), std::byte{0});
  epoch_ = 0;
  const uint64_t iova = dev.ring_iova();
  csr::write(dev, csr::kConsIdx, 0);
  csr::write(dev, csr::kRingBaseLo, lo32(iova) & csr::RingBaseLo::kMask);
  csr::write(dev, csr::kRingBaseHi, hi32(iova));
  csr::write(dev, csr::kRingSizeLog2, config_.ring.size_log2);
  csr::write(dev, csr::kRingCtrl, csr::RingCtrlEnable::put(1));
  if (const uint32_t status = csr::read(dev, csr::kRingStatus);
      csr::RingStatusEnableErr::get(status) != 0) {
    return fail(Error::Code::kRingEnableRefused, csr::kRingStatus.addr(), status);
  }
  return {};
}

void Driver::load_feed() {
  Device& dev = *dev_;
  const FeedConfig& feed = config_.feed;
  const std::span<const uint8_t> session(feed.session);
  csr::write(dev, csr::kFeedCtrl,
             csr::FeedCtrlEnable::put(feed.enable ? 1 : 0) |
                 csr::FeedCtrlSessionCheck::put(feed.session_check ? 1 : 0) |
                 csr::FeedCtrlResyncLearn::put(feed.resync_learn ? 1 : 0) |
                 csr::FeedCtrlFilterMask::put(feed.filter_mask));
  csr::write(dev, csr::kSession0, csr::wire_word(session.subspan(0, 4)));
  csr::write(dev, csr::kSession1, csr::wire_word(session.subspan(4, 4)));
  csr::write(dev, csr::kSession2, csr::wire_word(session.subspan(8, 2)));
  csr::write(dev, csr::kResyncSeqLo, lo32(feed.resync_seq));
  csr::write(dev, csr::kResyncSeqHi, hi32(feed.resync_seq));
  csr::write(dev, csr::kItchCtrl,
             csr::ItchClassEn::put(feed.class_en) | csr::ItchClassFilter::put(feed.class_filter));
  csr::write(dev, csr::kFeedCommit,
             csr::FeedCommitCommit::put(1) | csr::FeedCommitResync::put(feed.resync ? 1 : 0));
  ++epoch_;  // one FEED_COMMIT write with commit set: one count (core README FEED, host rule 7)
}

Result<void> Driver::load_order(const OrderPathConfig& order, bool reload) {
  Device& dev = *dev_;
  write_limits(dev, order.risk);
  csr::write(dev, csr::kLocateAllow, order.locate_allow.words());
  if (!reload) csr::write(dev, csr::kBudgetAdd, order.budget_add);
  if (auto r = load_rules(order, reload); !r) return r;
  return load_tx(order);
}

// Only the rules in the config are written; the others keep their reset state (disarmed, error).
// After a reset none is armed.
Result<void> Driver::load_rules(const OrderPathConfig& order, bool reload) {
  uint32_t armed = 0;
  for (uint32_t n = 0; n < order.rules.size(); ++n) {
    const std::optional<Rule>& slot = order.rules[n];
    if (!slot) continue;
    if (auto r = write_rule(n, *slot); !r) return r;
    armed |= 1U << n;
  }
  if (armed != 0 && !reload) csr::write(*dev_, csr::kRuleArm, csr::RuleArmMask::put(armed));
  return {};
}

// RULE_SEL, the shadow, RULE_COMMIT and the rule's RULE_STATUS bit.
Result<void> Driver::write_rule(unsigned n, const Rule& r) {
  Device& dev = *dev_;
  csr::write(dev, csr::kRuleSel, csr::RuleSelIdx::put(n));
  csr::write(dev, csr::kRuleCtrl,
             csr::RuleEnable::put(r.enable ? 1 : 0) | csr::RuleMsgMask::put(r.msg_mask) |
                 csr::RuleSideMatch::put(r.side_match) | csr::RulePriceGe::put(r.price_ge ? 1 : 0) |
                 csr::RuleActionSide::put(r.action_side) | csr::RuleQtyMin::put(r.qty_min ? 1 : 0) |
                 csr::RulePriceMode::put(r.price_mode ? 1 : 0) | csr::RuleTif::put(r.tif));
  csr::write(dev, csr::kRuleLocate, r.locate);
  csr::write(dev, csr::kRuleThreshold, r.threshold);
  csr::write(dev, csr::kRuleMinShares, r.min_shares);
  csr::write(dev, csr::kRuleQty, r.qty);
  csr::write(dev, csr::kRuleOffset, r.offset);
  csr::write(dev, csr::kRuleCommit, csr::RuleCommit::put(1));
  if ((csr::RuleStatusError::get(csr::read(dev, csr::kRuleStatus)) >> n & 1U) != 0) {
    return fail(Error::Code::kRuleRefused, csr::kRuleStatus.addr(), n);
  }
  return {};
}

Result<void> Driver::load_tx(const OrderPathConfig& order) {
  if (auto r = write_tx(order.tx); !r) return r;
  if (auto r = write_userref_next(order.userref_next); !r) return r;
  csr::write(*dev_, csr::kTxCtrl, csr::TxCtrlTxEn::put(tx_en_ ? 1 : 0));
  return {};
}

// The template, TX_OUCH, TX_COMMIT and TX_STATUS.
Result<void> Driver::write_tx(const TxConfig& tx) {
  Device& dev = *dev_;
  const std::span<const uint8_t> tmpl(tx.tmpl);
  std::array<uint32_t, decltype(csr::kTxTemplate)::kSize> words{};
  for (std::size_t i = 0; i < words.size(); ++i) words[i] = csr::wire_word(tmpl.subspan(4 * i, 4));
  csr::write(dev, csr::kTxTemplate, words);
  csr::write(dev, csr::kTxTemplateTail, csr::wire_word(tmpl.subspan(4 * words.size())));
  csr::write(dev, csr::kTxOuch,
             csr::TxOuchDisplay::put(tx.display) | csr::TxOuchCapacity::put(tx.capacity) |
                 csr::TxOuchIse::put(tx.ise) | csr::TxOuchCrossType::put(tx.cross_type));
  csr::write(dev, csr::kTxCommit, csr::TxCommit::put(1));
  if (const uint32_t status = csr::read(dev, csr::kTxStatus);
      csr::TxCfgValid::get(status) == 0 || csr::TxCfgRefused::get(status) != 0) {
    return fail(Error::Code::kTxRefused, csr::kTxStatus.addr(), status);
  }
  return {};
}

Result<void> Driver::write_userref_next(uint32_t value) {
  Device& dev = *dev_;
  csr::write(dev, csr::kTxUserrefNext, value);
  if (const uint32_t status = csr::read(dev, csr::kTxStatus);
      csr::TxUserrefIgnored::get(status) != 0) {
    return fail(Error::Code::kUserrefIgnored, csr::kTxStatus.addr(), status);
  }
  return {};
}

bool Driver::reset_seen() { return csr::ResetSeen::get(csr::read(*dev_, csr::kResetSeen)) != 0; }

Result<void> Driver::set_kill(bool on) {
  if (!config_.order) return fail(Error::Code::kNoOrderPath, csr::kRiskCtrl.addr(), 0);
  if (!on && emergency_killed())
    return fail(Error::Code::kEmergencyKilled, csr::kRiskCtrl.addr(), 0);
  if (!on && userref_stale_) return fail(Error::Code::kUserrefStale, csr::kRiskCtrl.addr(), 0);
  csr::write(*dev_, csr::kRiskCtrl, csr::RiskCtrlKill::put(on ? 1 : 0));
  killed_ = on;
  if (on) return {};
  (void)csr::read(*dev_, csr::kRiskCtrl);  // the write has reached the core
  return settle_kill();
}

void Driver::emergency_kill() {
  emergency_killed_.store(true, std::memory_order_release);
  csr::write(*dev_, csr::kRiskCtrl, csr::RiskCtrlKill::put(1));
}

Result<void> Driver::settle_kill() {
  if (!emergency_killed()) return {};
  csr::write(*dev_, csr::kRiskCtrl, csr::RiskCtrlKill::put(1));
  killed_ = true;
  return fail(Error::Code::kEmergencyKilled, csr::kRiskCtrl.addr(), 0);
}

Result<void> Driver::set_tx_en(bool on) {
  if (!config_.order) return fail(Error::Code::kNoOrderPath, csr::kTxCtrl.addr(), 0);
  csr::write(*dev_, csr::kTxCtrl, csr::TxCtrlTxEn::put(on ? 1 : 0));
  tx_en_ = on;
  return {};
}

Result<void> Driver::commit_limits(const RiskLimits& limits) {
  if (!config_.order) return fail(Error::Code::kNoOrderPath, csr::kRiskCommit.addr(), 0);
  write_limits(*dev_, limits);
  config_.order->risk = limits;
  return {};
}

Result<void> Driver::add_budget(uint32_t n) {
  if (!config_.order) return fail(Error::Code::kNoOrderPath, csr::kBudgetAdd.addr(), 0);
  csr::write(*dev_, csr::kBudgetAdd, n);
  uint32_t& total = config_.order->budget_add;
  total = n > UINT32_MAX - total ? UINT32_MAX : total + n;
  return {};
}

Result<void> Driver::commit_rule(unsigned n, const Rule& rule) {
  if (!config_.order) return fail(Error::Code::kNoOrderPath, csr::kRuleCommit.addr(), 0);
  if (n >= kRules) return fail(Error::Code::kBadConfig, csr::kRuleSel.addr(), n);
  if (auto r = validate(rule); !r) return r;
  std::optional<Rule>& slot = config_.order->rules.at(n);
  if (auto r = write_rule(n, rule); !r) {
    slot.reset();
    return r;
  }
  slot = rule;
  return {};
}

Result<void> Driver::arm_rules(uint8_t mask) {
  if (!config_.order) return fail(Error::Code::kNoOrderPath, csr::kRuleArm.addr(), 0);
  csr::write(*dev_, csr::kRuleArm, csr::RuleArmMask::put(mask));
  return {};
}

Result<void> Driver::disarm_rules(uint8_t mask) {
  if (!config_.order) return fail(Error::Code::kNoOrderPath, csr::kRuleDisarm.addr(), 0);
  csr::write(*dev_, csr::kRuleDisarm, csr::RuleDisarmMask::put(mask));
  return {};
}

Result<void> Driver::set_locate_allowed(uint16_t locate, bool allowed) {
  if (!config_.order) return fail(Error::Code::kNoOrderPath, decltype(csr::kLocateAllow)::kBase, 0);
  LocateBitmap& bitmap = config_.order->locate_allow;
  if (allowed) {
    bitmap.set(locate);
  } else {
    bitmap.clear(locate);
  }
  csr::write_locate_word(*dev_, csr::kLocateAllow, locate, bitmap.words()[locate >> 5U]);
  return {};
}

Result<void> Driver::commit_tx(const TxConfig& tx) {
  if (!config_.order) return fail(Error::Code::kNoOrderPath, csr::kTxCommit.addr(), 0);
  if (!killed_ && tx_en_) return fail(Error::Code::kPathOpen, csr::kTxCommit.addr(), 0);
  if (auto r = write_tx(tx); !r) return r;
  config_.order->tx = tx;
  return {};
}

Result<void> Driver::set_userref_next(uint32_t value) {
  if (!config_.order) return fail(Error::Code::kNoOrderPath, csr::kTxUserrefNext.addr(), 0);
  if (value == 0) return fail(Error::Code::kBadConfig, csr::kTxUserrefNext.addr(), 0);
  if (auto r = write_userref_next(value); !r) return r;
  config_.order->userref_next = value;
  userref_stale_ = false;
  return {};
}

Result<void> Driver::probe_userref() {
  if (!config_.order) return fail(Error::Code::kNoOrderPath, csr::kTxUserrefNext.addr(), 0);
  const uint32_t value = csr::read(*dev_, csr::kTxUserref);
  if (value == 0) return fail(Error::Code::kBadConfig, csr::kTxUserrefNext.addr(), 0);
  if (auto r = write_userref_next(value); !r) return r;
  config_.order->userref_next = value;
  return {};
}

void Driver::keep_fresh_userref(uint32_t value) {
  if (!config_.order) return;  // after_reset() refused it already
  config_.order->userref_next = value;
  fresh_userref_ = true;
}

Result<uint32_t> Driver::wait_stats_seq(uint32_t from) {
  Device& dev = *dev_;
  uint32_t seq = from;
  for (unsigned i = 0; seq == from && (i < options_.limits.poll_reads || i == 0); ++i)
    seq = csr::read(dev, csr::kStatsSeq);
  if (seq == from)
    return std::unexpected(
        Error{.code = Error::Code::kTimeout, .addr = csr::kStatsSeq.addr(), .value = seq});
  return seq;
}

Result<Snapshot> Driver::snapshot() {
  Device& dev = *dev_;
  uint32_t before = csr::read(dev, csr::kStatsSeq);
  // A request that timed out and has not landed yet: wait for it, so that no other request is in
  // flight when this one is made (it would land before this one's snapshot is taken, or while this
  // one's registers are read). Still not landed: the same timeout, and it is still waited for.
  if (late_seq_ == before) {
    const auto landed = wait_stats_seq(before);
    if (!landed) return std::unexpected(landed.error());
    before = *landed;
  }
  csr::write(dev, csr::kStatsCtrl, csr::StatsCtrlSnapshot::put(1));
  const auto seq = wait_stats_seq(before);
  late_seq_ = seq ? std::nullopt : std::optional<uint32_t>(before);
  if (!seq) return std::unexpected(seq.error());

  Snapshot s;
  s.seq = *seq;
  s.ts_snapshot = csr::read(dev, csr::kTsSnapshot);
  s.feed.expected_seq = csr::read(dev, csr::kExpectedSeq);
  const uint32_t state = csr::read(dev, csr::kFeedState);
  s.feed.synced = csr::FeedStateSynced::get(state) != 0;
  s.feed.eos = csr::FeedStateEos::get(state) != 0;
  s.feed.mold_ok = csr::read(dev, csr::kMoldOk);
  s.feed.mold_heartbeat = csr::read(dev, csr::kMoldHeartbeat);
  s.feed.mold_eos = csr::read(dev, csr::kMoldEos);
  s.feed.mold_dup = csr::read(dev, csr::kMoldDup);
  s.feed.mold_disabled = csr::read(dev, csr::kMoldDisabled);
  s.feed.mold_other_feed = csr::read(dev, csr::kMoldOtherFeed);
  s.feed.mold_abort = csr::read(dev, csr::kMoldAbort);
  s.feed.mold_runt = csr::read(dev, csr::kMoldRunt);
  s.feed.mold_session = csr::read(dev, csr::kMoldSession);
  s.feed.mold_unsupported = csr::read(dev, csr::kMoldUnsupported);
  s.feed.mold_malformed = csr::read(dev, csr::kMoldMalformed);
  s.feed.mold_msgs = csr::read(dev, csr::kMoldMsgs);
  s.feed.mold_dup_msgs = csr::read(dev, csr::kMoldDupMsgs);
  s.feed.mold_oversize_msgs = csr::read(dev, csr::kMoldOversizeMsgs);
  s.feed.mold_gap_events = csr::read(dev, csr::kMoldGapEvents);
  s.feed.mold_gap_msgs = csr::read(dev, csr::kMoldGapMsgs);
  s.stats.rx_pkts = csr::read(dev, csr::kRxPkts);
  s.stats.rx_bytes = csr::read(dev, csr::kRxBytes);
  s.stats.drop_disabled = csr::read(dev, csr::kDropDisabled);
  s.stats.drop_fcs = csr::read(dev, csr::kDropFcs);
  s.stats.drop_mac = csr::read(dev, csr::kDropMac);
  s.stats.drop_ethertype = csr::read(dev, csr::kDropEthertype);
  s.stats.drop_ip_hdr = csr::read(dev, csr::kDropIpHdr);
  s.stats.drop_frag = csr::read(dev, csr::kDropFrag);
  s.stats.drop_proto = csr::read(dev, csr::kDropProto);
  s.stats.drop_filter = csr::read(dev, csr::kDropFilter);
  s.stats.drop_len = csr::read(dev, csr::kDropLen);
  s.itch.order = csr::read(dev, csr::kItchOrder);
  s.itch.trade = csr::read(dev, csr::kItchTrade);
  s.itch.admin = csr::read(dev, csr::kItchAdmin);
  s.itch.auction = csr::read(dev, csr::kItchAuction);
  s.itch.unknown = csr::read(dev, csr::kItchUnknown);
  s.itch.malformed = csr::read(dev, csr::kItchMalformed);
  s.itch.out = csr::read(dev, csr::kItchOut);
  s.itch.filtered = csr::read(dev, csr::kItchFiltered);
  s.itch.masked = csr::read(dev, csr::kItchMasked);
  s.ring.commit_entries = csr::read(dev, csr::kRingCommitEntries);
  s.ring.drop_pkts = csr::read(dev, csr::kRingDropPkts);
  s.ring.drop_entries = csr::read(dev, csr::kRingDropEntries);
  s.ring.drop_orders = csr::read(dev, csr::kRingDropOrders);
  s.ring.order_queued =
      static_cast<uint8_t>(csr::RingOrderQueuedCount::get(csr::read(dev, csr::kRingOrderQueued)));
  s.risk.budget = csr::read(dev, csr::kBudget);
  s.risk.orders_sent_hw = csr::read(dev, csr::kOrdersSentHw);
  s.risk.orders_sent_host = csr::read(dev, csr::kOrdersSentHost);
  s.risk.reject_kill = csr::read(dev, csr::kRiskRejectKill);
  s.risk.reject_tx_off = csr::read(dev, csr::kRiskRejectTxOff);
  s.risk.reject_invalid = csr::read(dev, csr::kRiskRejectInvalid);
  s.risk.reject_locate = csr::read(dev, csr::kRiskRejectLocate);
  s.risk.reject_qty = csr::read(dev, csr::kRiskRejectQty);
  s.risk.reject_notional = csr::read(dev, csr::kRiskRejectNotional);
  s.risk.reject_budget = csr::read(dev, csr::kRiskRejectBudget);
  s.risk.reject_rate = csr::read(dev, csr::kRiskRejectRate);
  s.risk.reject_tx_busy = csr::read(dev, csr::kRiskRejectTxBusy);
  s.risk.reject_ring_full = csr::read(dev, csr::kRiskRejectRingFull);
  s.strategy.rule_armed =
      static_cast<uint8_t>(csr::RuleArmedBits::get(csr::read(dev, csr::kRuleArmed)));
  s.strategy.rule_fired[0] = csr::read(dev, csr::kRuleFired0);
  s.strategy.rule_fired[1] = csr::read(dev, csr::kRuleFired1);
  s.strategy.rule_fired[2] = csr::read(dev, csr::kRuleFired2);
  s.strategy.rule_fired[3] = csr::read(dev, csr::kRuleFired3);
  s.strategy.rule_fired[4] = csr::read(dev, csr::kRuleFired4);
  s.strategy.rule_fired[5] = csr::read(dev, csr::kRuleFired5);
  s.strategy.rule_fired[6] = csr::read(dev, csr::kRuleFired6);
  s.strategy.rule_fired[7] = csr::read(dev, csr::kRuleFired7);
  return s;
}

Result<LiveCounts> Driver::live_counts() {
  Device& dev = *dev_;
  const auto written = csr::read(dev, csr::kRingWritten, options_.limits);
  if (!written) return std::unexpected(written.error());
  const auto bresp_err = csr::read(dev, csr::kRingBrespErr, options_.limits);
  if (!bresp_err) return std::unexpected(bresp_err.error());
  const auto mbox_drop = csr::read(dev, csr::kMboxDrop, options_.limits);
  if (!mbox_drop) return std::unexpected(mbox_drop.error());
  return LiveCounts{
      .ring_written = *written, .ring_bresp_err = *bresp_err, .mbox_drop = *mbox_drop};
}

}  // namespace hft

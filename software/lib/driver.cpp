// hft::Driver: see hft/driver.hpp.
#include "hft/driver.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <utility>

#include "hft/config.hpp"
#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/error.hpp"

namespace hft {

namespace {

Result<void> fail(Error::Code code, uint32_t addr, uint32_t value) {
  return std::unexpected(Error{.code = code, .addr = addr, .value = value});
}

// Up to four bytes in wire order as a register value: the first byte in [31:24].
uint32_t wire_word(std::span<const uint8_t> bytes) {
  uint32_t v = 0;
  for (std::size_t i = 0; i < 4; ++i) v = v << 8U | (i < bytes.size() ? bytes[i] : 0U);
  return v;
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

}  // namespace

Driver::Driver(Device& dev, const Config& config, DriverOptions options)
    : dev_(&dev), config_(config), options_(options) {}

Result<void> Driver::load() {
  if (auto r = validate(config_); !r) return r;
  if (auto r = check_ring_memory(); !r) return r;
  const unsigned attempts = std::max(options_.load_attempts, 1U);
  for (unsigned i = 0; i < attempts; ++i) {
    if (auto r = load_once(); !r) return r;
    if (csr::ResetSeen::get(csr::read(*dev_, csr::kResetSeen)) == 0) return {};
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

Result<void> Driver::load_once() {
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
  // 7, 8
  if (auto r = load_order(*config_.order); !r) return r;
  csr::write(dev, csr::kRiskCtrl, csr::RiskCtrlKill::put(0));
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
  csr::write(dev, csr::kSession0, wire_word(session.subspan(0, 4)));
  csr::write(dev, csr::kSession1, wire_word(session.subspan(4, 4)));
  csr::write(dev, csr::kSession2, wire_word(session.subspan(8, 2)));
  csr::write(dev, csr::kResyncSeqLo, lo32(feed.resync_seq));
  csr::write(dev, csr::kResyncSeqHi, hi32(feed.resync_seq));
  csr::write(dev, csr::kItchCtrl,
             csr::ItchClassEn::put(feed.class_en) | csr::ItchClassFilter::put(feed.class_filter));
  csr::write(dev, csr::kFeedCommit,
             csr::FeedCommitCommit::put(1) | csr::FeedCommitResync::put(feed.resync ? 1 : 0));
  ++epoch_;  // one FEED_COMMIT write with commit set: one count (core README FEED, host rule 7)
}

Result<void> Driver::load_order(const OrderPathConfig& order) {
  Device& dev = *dev_;
  const RiskLimits& risk = order.risk;
  csr::write(dev, csr::kMaxQty, risk.max_qty);
  csr::write(dev, csr::kMaxNotionalLo, lo32(risk.max_notional));
  csr::write(dev, csr::kMaxNotionalHi, hi32(risk.max_notional));
  csr::write(dev, csr::kRateRefill, risk.refill);
  csr::write(dev, csr::kRatePeriod, risk.period);
  csr::write(dev, csr::kRateBurst, risk.burst);
  csr::write(dev, csr::kRiskCommit, csr::RiskCommit::put(1));
  csr::write(dev, csr::kLocateAllow, order.locate_allow.words());
  csr::write(dev, csr::kBudgetAdd, order.budget_add);
  if (auto r = load_rules(order); !r) return r;
  return load_tx(order);
}

// Only the rules in the config are written; the others keep their reset state (disarmed, error).
Result<void> Driver::load_rules(const OrderPathConfig& order) {
  Device& dev = *dev_;
  uint32_t armed = 0;
  for (uint32_t n = 0; n < order.rules.size(); ++n) {
    const std::optional<Rule>& slot = order.rules[n];
    if (!slot) continue;
    const Rule& r = *slot;
    csr::write(dev, csr::kRuleSel, csr::RuleSelIdx::put(n));
    csr::write(
        dev, csr::kRuleCtrl,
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
    armed |= 1U << n;
  }
  if (armed != 0) csr::write(dev, csr::kRuleArm, csr::RuleArmMask::put(armed));
  return {};
}

Result<void> Driver::load_tx(const OrderPathConfig& order) {
  Device& dev = *dev_;
  const TxConfig& tx = order.tx;
  const std::span<const uint8_t> tmpl(tx.tmpl);
  std::array<uint32_t, decltype(csr::kTxTemplate)::kSize> words{};
  for (std::size_t i = 0; i < words.size(); ++i) words[i] = wire_word(tmpl.subspan(4 * i, 4));
  csr::write(dev, csr::kTxTemplate, words);
  csr::write(dev, csr::kTxTemplateTail, wire_word(tmpl.subspan(4 * words.size())));
  csr::write(dev, csr::kTxOuch,
             csr::TxOuchDisplay::put(tx.display) | csr::TxOuchCapacity::put(tx.capacity) |
                 csr::TxOuchIse::put(tx.ise) | csr::TxOuchCrossType::put(tx.cross_type));
  csr::write(dev, csr::kTxCommit, csr::TxCommit::put(1));
  if (const uint32_t status = csr::read(dev, csr::kTxStatus);
      csr::TxCfgValid::get(status) == 0 || csr::TxCfgRefused::get(status) != 0) {
    return fail(Error::Code::kTxRefused, csr::kTxStatus.addr(), status);
  }
  csr::write(dev, csr::kTxUserrefNext, order.userref_next);
  if (const uint32_t status = csr::read(dev, csr::kTxStatus);
      csr::TxUserrefIgnored::get(status) != 0) {
    return fail(Error::Code::kUserrefIgnored, csr::kTxStatus.addr(), status);
  }
  csr::write(dev, csr::kTxCtrl, csr::TxCtrlTxEn::put(1));
  return {};
}

}  // namespace hft

// hft::Config: see hft/config.hpp.
#include "hft/config.hpp"

#include <cstdint>
#include <expected>

#include "hft/csr.hpp"
#include "hft/error.hpp"

namespace hft {

namespace {

Result<void> bad(uint32_t addr, uint64_t value) {
  return std::unexpected(
      Error{.code = Error::Code::kBadConfig, .addr = addr, .value = static_cast<uint32_t>(value)});
}

}  // namespace

Result<void> validate(const Rule& rule) {
  if (!csr::RuleMsgMask::fits(rule.msg_mask)) return bad(csr::kRuleCtrl.addr(), rule.msg_mask);
  if (!csr::RuleSideMatch::fits(rule.side_match)) {
    return bad(csr::kRuleCtrl.addr(), rule.side_match);
  }
  if (!csr::RuleActionSide::fits(rule.action_side)) {
    return bad(csr::kRuleCtrl.addr(), rule.action_side);
  }
  return {};
}

Result<void> validate(const Config& config) {
  if (!csr::LocalMacHi::fits(config.net.mac >> 32U)) {
    return bad(csr::kLocalMacHi.addr(), config.net.mac >> 32U);
  }
  if (config.ring.size_log2 < kRingLog2Min || config.ring.size_log2 > kRingLog2Max) {
    return bad(csr::kRingSizeLog2.addr(), config.ring.size_log2);
  }
  if (!csr::ItchClassEn::fits(config.feed.class_en)) {
    return bad(csr::kItchCtrl.addr(), config.feed.class_en);
  }
  if (!csr::ItchClassFilter::fits(config.feed.class_filter)) {
    return bad(csr::kItchCtrl.addr(), config.feed.class_filter);
  }
  if (!config.order) return {};
  for (const auto& rule : config.order->rules) {
    if (!rule) continue;
    if (auto r = validate(*rule); !r) return r;
  }
  if (config.order->userref_next == 0) return bad(csr::kTxUserrefNext.addr(), 0);
  return {};
}

}  // namespace hft

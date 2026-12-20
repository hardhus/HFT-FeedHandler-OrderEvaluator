// hft::apps::ThresholdTaker: see threshold_taker.hpp.
#include "threshold_taker.hpp"

#include <cstdint>
#include <expected>
#include <optional>

#include "hft/config.hpp"
#include "hft/error.hpp"
#include "hft/order_gateway.hpp"
#include "order_rules.hpp"

namespace hft::apps {

namespace {

std::unexpected<Error> bad(uint32_t field, uint32_t value) {
  return std::unexpected(
      Error{.code = Error::Code::kStrategyConfig, .addr = field, .value = value});
}

}  // namespace

Result<ThresholdTaker> ThresholdTaker::create(const ThresholdTakerConfig& config) {
  if (config.locate == 0) return bad(0, config.locate);
  if (config.slot >= kRules) return bad(1, config.slot);
  if (config.threshold == 0 || config.threshold > kPriceLimitMax) return bad(2, config.threshold);
  if (config.qty == 0 || config.qty >= kQtyLimit) return bad(4, config.qty);
  return ThresholdTaker(config);
}

Rule ThresholdTaker::rule() const {
  return Rule{.enable = true,
              .msg_mask = 0b011,  // A, F
              .locate = config_.locate,
              .side_match = 0b10,  // S
              .price_ge = false,
              .threshold = config_.threshold,
              .min_shares = config_.min_shares,
              .action_side = 0,  // buy
              .qty_min = true,
              .qty = config_.qty,
              .price_mode = false,  // the message's price
              .offset = 0,
              .tif = kTifIoc};
}

std::optional<ThresholdTaker::Command> ThresholdTaker::update(bool is_open) {
  if (state_.running() && is_open) {
    if (armed_ || !exposure_.hold(config_.qty)) return std::nullopt;
    ++holds_;
    armed_ = live_ = true;
    return Command::kArm;
  }
  armed_ = false;
  if (!live_) return std::nullopt;
  live_ = false;
  return Command::kDisarm;
}

Result<void> ThresholdTaker::on_order(const OrderEvent& event) {
  if (event.source != OrderSource::kRule || event.rule != config_.slot) return {};
  const bool sent = event.fate == OrderFate::kSent;
  const uint32_t used = sent ? event.order.qty : 0;
  // With no arm command open nothing is held, so spend() refuses it.
  if ((sent && used == 0) || !exposure_.spend(config_.qty, used)) {
    return std::unexpected(
        Error{.code = Error::Code::kStrategyOrder, .addr = config_.slot, .value = event.order.qty});
  }
  --holds_;
  armed_ = false;
  if (holds_ == 0) live_ = false;  // every arm command is used up
  if (!sent) state_.rejected(event.reason);
  return {};
}

Result<void> ThresholdTaker::reconciled() {
  if (state_.running() || live_) {
    return std::unexpected(
        Error{.code = Error::Code::kRuleArmed, .addr = config_.slot, .value = 0});
  }
  (void)exposure_.release(exposure_.held());  // every hold is the rule's
  holds_ = 0;
  return {};
}

void ThresholdTaker::after_reset() {
  (void)exposure_.spend(exposure_.held(), exposure_.held());
  holds_ = 0;
  armed_ = live_ = false;
  state_.pause();
}

}  // namespace hft::apps

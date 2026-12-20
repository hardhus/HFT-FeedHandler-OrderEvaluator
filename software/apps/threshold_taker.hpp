// hft::apps::ThresholdTaker (audit/24 §2.7, N5, S2-a, S2-e): one rule of the core buys sell orders
// (A, F) at or below a fixed threshold, at their price, IOC, min(their shares, qty). The core sends
// the order; this decides when the rule is armed. The golden is ThresholdTaker in
// firmware/tb/model/host_strategy.py; this follows it rule for rule.
//
// The rule disarms itself when it fires. It never sends more orders than the arm commands it got,
// but one that fired before a disarm still sends, so every arm command holds qty of the limit for
// itself and every order entry of the rule settles one hold. The rule is armed while the strategy
// runs and the symbol is open, if qty fits the room; closing or pausing disarms it. A hold whose
// entry never comes (the rule had not fired, or its reject was lost) stays until reconciled().
//
// The owner, for each ring entry and each change of its own: on_order() with the gateway's events,
// then update(), and the command it gives to the Driver (arm_rules or disarm_rules with mask())
// before the next call. rule() goes to Driver::commit_rule() after the load, never into the
// Config: a first load arms the rules it finds there (N5).
//
// The limit counts from create(): one per trading day. Nothing is allocated or thrown.
#pragma once

#include <cstdint>
#include <optional>

#include "exposure.hpp"
#include "hft/config.hpp"
#include "hft/error.hpp"
#include "hft/order_gateway.hpp"
#include "run_state.hpp"

namespace hft::apps {

struct ThresholdTakerConfig {
  uint16_t locate = 0;
  uint8_t slot = 0;        // the rule
  uint32_t threshold = 0;  // Price(4): buys at or below it
  uint32_t min_shares = 0;
  uint32_t qty = 0;      // the most shares of one order
  uint64_t max_buy = 0;  // shares
};

class ThresholdTaker {
 public:
  // To the rule's slot.
  enum class Command : uint8_t { kArm, kDisarm };

  // kStrategyConfig (addr: the field's place in the config from 0, value: its value) for locate 0,
  // a slot the core does not have, a threshold outside 1..kPriceLimitMax or a qty outside
  // 1..kQtyLimit - 1.
  static Result<ThresholdTaker> create(const ThresholdTakerConfig& config);

  [[nodiscard]] Rule rule() const;
  [[nodiscard]] uint8_t mask() const { return static_cast<uint8_t>(1U << config_.slot); }

  // The command the rule needs now, if any.
  [[nodiscard]] std::optional<Command> update(bool is_open);

  // An event of the gateway; other orders' are ignored. kStrategyOrder (addr: the rule, value: the
  // shares), with nothing changed, for an order the rule could not have sent: more orders than arm
  // commands, or a quantity outside 1..qty.
  Result<void> on_order(const OrderEvent& event);

  // pause() whenever the owner closes the order path (a kill disarms the rule in the core by
  // itself, without a word here); resume() when it is open again. update() after both.
  void pause() { state_.pause(); }
  void resume() { state_.resume(); }

  // After OrderGateway::reconcile_end() succeeded: killed and every order entry read, so no order
  // is under way and what is still held is free. kRuleArmed (addr: the rule), with nothing changed,
  // while running or before update() gave the disarm.
  Result<void> reconciled();

  // After a reset, with the ring read to its end: the rule is disarmed, and what is held may have
  // been sent and its entry erased: it counts as spent. Paused until resume().
  void after_reset();

  [[nodiscard]] const ThresholdTakerConfig& config() const { return config_; }
  [[nodiscard]] const RunState& state() const { return state_; }
  [[nodiscard]] const Exposure& exposure() const { return exposure_; }
  [[nodiscard]] uint64_t holds() const { return holds_; }

 private:
  explicit ThresholdTaker(const ThresholdTakerConfig& config)
      : config_(config), exposure_(config.max_buy) {}

  ThresholdTakerConfig config_;
  RunState state_;
  Exposure exposure_;
  uint64_t holds_ = 0;  // arm commands whose order entry has not come, each holding qty
  bool armed_ = false;  // armed, and no entry of the rule since
  bool live_ = false;   // the core may still have the rule armed
};

}  // namespace hft::apps

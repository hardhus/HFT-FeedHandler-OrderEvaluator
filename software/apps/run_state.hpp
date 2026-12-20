// hft::apps::RunState (audit/24 S2-e): whether a strategy sends, from its rejects and its owner.
// INVALID, LOCATE, QTY and NOTIONAL are configuration errors: stopped for good, the first one's
// reason kept. KILL, TX_OFF and BUDGET pause until resume(). RATE, TX_BUSY and RING_FULL go on. The
// golden is RunState in firmware/tb/model/host_strategy.py.
#pragma once

#include <cstdint>

#include "hft/order_gateway.hpp"

namespace hft::apps {

enum class Run : uint8_t { kRunning = 0, kPaused = 1, kStopped = 2 };

class RunState {
 public:
  [[nodiscard]] Run run() const { return run_; }
  [[nodiscard]] bool running() const { return run_ == Run::kRunning; }
  [[nodiscard]] RiskReason stopped_by() const { return stopped_by_; }  // kNone: not stopped

  void rejected(RiskReason reason) {
    switch (reason) {
      case RiskReason::kInvalid:
      case RiskReason::kLocate:
      case RiskReason::kQty:
      case RiskReason::kNotional:
        if (run_ == Run::kStopped) return;
        run_ = Run::kStopped;
        stopped_by_ = reason;
        return;
      case RiskReason::kKill:
      case RiskReason::kTxOff:
      case RiskReason::kBudget:
        pause();
        return;
      case RiskReason::kNone:
      case RiskReason::kRate:
      case RiskReason::kTxBusy:
      case RiskReason::kRingFull:
        return;
    }
  }
  void pause() {
    if (run_ == Run::kRunning) run_ = Run::kPaused;
  }
  void resume() {
    if (run_ == Run::kPaused) run_ = Run::kRunning;
  }

 private:
  Run run_ = Run::kRunning;
  RiskReason stopped_by_ = RiskReason::kNone;
};

}  // namespace hft::apps

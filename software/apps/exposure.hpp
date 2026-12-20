// hft::apps::Exposure (audit/24 §2.5): the shares one strategy may still trade on one side. The
// exchange's answers do not reach the host, so an order that left counts as filled whole, and buys
// and sells never net. Shares are held before their order can exist, then spent or released when
// its fate is known: held + spent never passes the limit. The golden is Exposure in
// firmware/tb/model/host_strategy.py.
//
// Each change returns false, and changes nothing, when it cannot be right (more than there is room
// for, or than is held): the caller's account is broken then.
#pragma once

#include <cstdint>

namespace hft::apps {

class Exposure {
 public:
  explicit Exposure(uint64_t limit) : limit_(limit) {}

  [[nodiscard]] uint64_t room() const { return limit_ - held_ - spent_; }
  [[nodiscard]] uint64_t held() const { return held_; }
  [[nodiscard]] uint64_t spent() const { return spent_; }

  // Before the order is sent, or its rule armed.
  [[nodiscard]] bool hold(uint64_t shares) {
    if (shares == 0 || shares > room()) return false;
    held_ += shares;
    return true;
  }
  // The order did not leave.
  [[nodiscard]] bool release(uint64_t shares) { return spend(shares, 0); }
  // The order that held `held` left with `used` of it; the rest is free again.
  [[nodiscard]] bool spend(uint64_t held, uint64_t used) {
    if (held > held_ || used > held) return false;
    held_ -= held;
    spent_ += used;
    return true;
  }

 private:
  uint64_t limit_;
  uint64_t held_ = 0;
  uint64_t spent_ = 0;
};

}  // namespace hft::apps

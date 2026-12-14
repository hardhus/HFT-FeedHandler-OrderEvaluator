// hft::Config: what the driver loads into the core after a reset (core README "Software contract
// after reset", audit/20 decisions 1 and 4). The driver keeps it and loads it again after every
// reset; nothing in it is read back from the device.
//
// Field names follow the register fields; the ring's base address and memory come from the Device,
// not from here. validate() rejects, before anything goes to the device, a value its register
// cannot take (it would be cut to the field's width without a word).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>

#include "gen/hft_csr.h"
#include "hft/csr.hpp"
#include "hft/error.hpp"

namespace hft {

inline constexpr std::size_t kFilters = std::extent_v<decltype(hft_csr__NET_t::FILTER)>;
inline constexpr std::size_t kRules = csr::RuleSelIdx::kMax + 1;
inline constexpr std::size_t kBitmapWords = std::extent_v<decltype(hft_csr__SYMBOL_t::mem)>;
static_assert(kBitmapWords == std::extent_v<decltype(hft_csr__LOCATE_ALLOW_t::mem)>);
inline constexpr std::size_t kSessionBytes = 10;  // MoldUDP64 session (SESSION_0..2)
inline constexpr std::size_t kTemplateBytes =
    (4 * std::extent_v<decltype(hft_csr__TX_t::TX_TEMPLATE)>)+2;  // + TAIL
inline constexpr unsigned kRingLog2Min = 4;  // RING_SIZE_LOG2's range (core README Event ring)
inline constexpr unsigned kRingLog2Max = 20;

// A bit per 16-bit stock locate: SYMBOL (the locates the feed outputs) and LOCATE_ALLOW (the
// locates an order may name). Bit locate % 32 of word locate / 32.
class LocateBitmap {
 public:
  void set(uint16_t locate) { words_.at(locate >> 5U) |= 1U << (locate & 31U); }
  void clear(uint16_t locate) { words_.at(locate >> 5U) &= ~(1U << (locate & 31U)); }
  [[nodiscard]] bool test(uint16_t locate) const {
    return (words_.at(locate >> 5U) >> (locate & 31U) & 1U) != 0;
  }
  [[nodiscard]] const std::array<uint32_t, kBitmapWords>& words() const { return words_; }
  friend bool operator==(const LocateBitmap&, const LocateBitmap&) = default;

 private:
  std::array<uint32_t, kBitmapWords> words_{};
};

struct NetFilter {  // FILTER[i]
  uint32_t ip = 0;
  uint16_t port = 0;
  bool en = false;
  friend bool operator==(const NetFilter&, const NetFilter&) = default;
};

struct NetConfig {  // NET_CTRL, LOCAL_MAC_*, FILTER[]
  bool rx_en = false;
  bool accept_bcast = false;
  uint64_t mac = 0;  // 48 bits, the first byte on the wire in [47:40]
  std::array<NetFilter, kFilters> filters{};
  friend bool operator==(const NetConfig&, const NetConfig&) = default;
};

struct FeedConfig {  // FEED_CTRL, SESSION_*, RESYNC_SEQ_*, and ITCH_CTRL (FEED_COMMIT carries it)
  bool enable = false;
  bool session_check = false;
  bool resync_learn = false;
  uint8_t filter_mask = 0;
  std::array<uint8_t, kSessionBytes> session{};  // in wire order
  uint64_t resync_seq = 0;
  uint8_t class_en = 0;  // ITCH_CTRL, 6 bits each
  uint8_t class_filter = 0;
  // FEED_COMMIT.resync with the load's commit (contract step 5, "with a resync if needed"): with
  // resync_learn 0 the feed starts in sync at resync_seq, so the first packet after a reset shows a
  // gap or a duplicate against it. Without it the feed starts out of sync and takes the first
  // packet as it comes. Like the budget and the next UserRefNum, the expected sequence number is
  // running state: whoever tracks the feed keeps resync_seq current (audit/20 decision 10).
  bool resync = false;
  friend bool operator==(const FeedConfig&, const FeedConfig&) = default;
};

struct RingConfig {
  uint8_t size_log2 = 0;  // 2^size_log2 entries, kRingLog2Min..kRingLog2Max
  friend bool operator==(const RingConfig&, const RingConfig&) = default;
};

struct RiskLimits {  // MAX_QTY, MAX_NOTIONAL_*, RATE_*
  uint32_t max_qty = 0;
  uint64_t max_notional = 0;
  uint32_t refill = 0;
  uint32_t period = 0;
  uint32_t burst = 0;
  friend bool operator==(const RiskLimits&, const RiskLimits&) = default;
};

struct Rule {  // RULE_CTRL .. RULE_OFFSET of one rule
  bool enable = false;
  uint8_t msg_mask = 0;  // 3 bits
  uint16_t locate = 0;
  uint8_t side_match = 0;  // 2 bits
  bool price_ge = false;
  uint32_t threshold = 0;
  uint32_t min_shares = 0;
  uint8_t action_side = 0;  // 2 bits
  bool qty_min = false;
  uint32_t qty = 0;
  bool price_mode = false;  // RULE_CTRL.price_threshold_mode
  uint32_t offset = 0;
  uint8_t tif = 0;
  friend bool operator==(const Rule&, const Rule&) = default;
};

struct TxConfig {                              // TX_TEMPLATE[], TX_TEMPLATE_TAIL, TX_OUCH
  std::array<uint8_t, kTemplateBytes> tmpl{};  // in wire order
  uint8_t display = 0;
  uint8_t capacity = 0;
  uint8_t ise = 0;
  uint8_t cross_type = 0;
  friend bool operator==(const TxConfig&, const TxConfig&) = default;
};

// The order path (contract step 7). budget_add and userref_next are running state, not
// configuration: a reset clears the budget and the exchange wants every UserRefNum above the last
// one, so whoever tracks the orders keeps these two current (audit/20 decision 4).
struct OrderPathConfig {
  RiskLimits risk;
  LocateBitmap locate_allow;
  uint32_t budget_add = 0;                        // BUDGET_ADD after a reset
  std::array<std::optional<Rule>, kRules> rules;  // an empty slot is not written (stays disarmed)
  TxConfig tx;
  uint32_t userref_next = 0;  // TX_USERREF_NEXT; the core never applies 0
  friend bool operator==(const OrderPathConfig&, const OrderPathConfig&) = default;
};

struct Config {
  NetConfig net;
  LocateBitmap symbols;
  RingConfig ring;
  FeedConfig feed;
  std::optional<OrderPathConfig> order;  // none: step 7 is skipped and the kill switch stays on
  friend bool operator==(const Config&, const Config&) = default;
};

// kBadConfig with the register the value would go to, for the first value no register can take.
Result<void> validate(const Config& config);
Result<void> validate(const Rule& rule);  // RULE_CTRL's fields

}  // namespace hft

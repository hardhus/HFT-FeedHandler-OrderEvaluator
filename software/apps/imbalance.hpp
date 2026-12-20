// hft::apps::Imbalance (audit/24 §2.4, N1, N2, S2-b, S2-e): takes the best level of one locate with
// an IOC host order when the shares of the two best levels lean far to one side (the queue
// imbalance of Gould and Bonart). An example of a strategy on the book: no claim of profit. The
// golden is Imbalance in firmware/tb/model/host_strategy.py; this follows it rule for rule.
//
// on_top(), at a change of the best level of the locate, with b and a the shares of the best bid
// and ask:
// - nothing while not running, the symbol is closed, or the book is unreliable or partial;
// - no signal, and nothing remembered changes, when a side is empty, bid >= ask, or the spread is
//   above max_spread;
// - |b - a| * 1000 < exit * (b + a) makes both directions ready again;
// - (b - a) * 1000 >= enter * (b + a) is a buy signal at the best ask, the mirror a sell signal at
//   the best bid; not at a price above kPriceLimitMax;
// - a signal counts only if its direction is ready; it uses that direction up and makes the other
//   one ready whether or not an order leaves: one crossing, at most one try. Dropped, and counted,
//   while an order is pending, with no room left, or when the gateway takes none, in this order;
// - the order takes min(qty, the level's shares, the room).
//
// The owner, for each ring entry: on_order() with the gateway's events, then, if the entry changed
// the top, on_top(); an order it gives goes to OrderGateway::send() and the answer to on_sent()
// before anything else. At most one order is pending. The limits count from create(): one per
// trading day. Nothing is allocated or thrown.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "exposure.hpp"
#include "hft/book.hpp"
#include "hft/error.hpp"
#include "hft/itch.hpp"
#include "hft/order_gateway.hpp"
#include "run_state.hpp"

namespace hft::apps {

struct ImbalanceConfig {
  uint16_t locate = 0;
  itch::Stock stock{};
  uint32_t qty = 0;         // the most shares of one order
  uint32_t enter = 0;       // thousandths of |b - a| / (b + a)
  uint32_t exit = 0;        // thousandths, below enter
  uint32_t max_spread = 0;  // Price(4)
  uint64_t max_buy = 0;     // shares
  // Shares held at the start, the most it may sell: the core marks every sale as a long one.
  uint64_t inventory = 0;
};

class Imbalance {
 public:
  // Why a signal gave no order.
  enum class Drop : uint8_t { kPending = 0, kNoRoom = 1, kGateway = 2 };
  static constexpr std::size_t kDrops = 3;

  // kStrategyConfig (addr: the field's place in the config from 0, value: its value) for locate 0,
  // a qty outside 1..kQtyLimit - 1, enter above 1000, exit not below enter, or max_spread 0.
  static Result<Imbalance> create(const ImbalanceConfig& config);

  // The order to send now, if any.
  [[nodiscard]] std::optional<HostOrder> on_top(const Book& book, bool is_open);
  // OrderGateway::send()'s answer to the order on_top() gave. An error (the mailbox or the table is
  // full) drops the signal.
  void on_sent(const Result<OrderId>& id);
  // An event of the gateway; other orders' are ignored.
  void on_order(const OrderEvent& event);

  // pause() whenever the owner closes the order path, resume() when it is open again.
  void pause() { state_.pause(); }
  void resume() { state_.resume(); }

  [[nodiscard]] const ImbalanceConfig& config() const { return config_; }
  [[nodiscard]] const RunState& state() const { return state_; }
  // By the side of the order: kBid what it bought, kAsk what it sold.
  [[nodiscard]] const Exposure& exposure(book::Side side) const { return exposure_[at(side)]; }
  [[nodiscard]] bool ready(book::Side side) const { return ready_[at(side)]; }
  [[nodiscard]] bool pending() const { return pending_.has_value(); }
  [[nodiscard]] uint64_t drops(Drop why) const { return drops_[static_cast<std::size_t>(why)]; }

 private:
  struct Pending {
    book::Side way;
    uint32_t qty;
    std::optional<OrderId> id;  // none until on_sent()
  };

  explicit Imbalance(const ImbalanceConfig& config)
      : config_(config), exposure_{Exposure(config.max_buy), Exposure(config.inventory)} {}

  static std::size_t at(book::Side side) { return static_cast<std::size_t>(side); }
  void drop(Drop why) { ++drops_[static_cast<std::size_t>(why)]; }
  // The direction of a signal now, ready or not; makes both ready below the exit.
  std::optional<book::Side> signal(const book::Level& bid, const book::Level& ask);

  ImbalanceConfig config_;
  RunState state_;
  std::array<Exposure, 2> exposure_;
  std::array<bool, 2> ready_{true, true};
  std::optional<Pending> pending_;
  std::array<uint64_t, kDrops> drops_{};
};

}  // namespace hft::apps

// hft::apps::Imbalance: see imbalance.hpp.
#include "imbalance.hpp"

#include <algorithm>
#include <cstdint>
#include <expected>
#include <optional>

#include "exposure.hpp"
#include "hft/book.hpp"
#include "hft/error.hpp"
#include "hft/order_gateway.hpp"
#include "order_rules.hpp"

namespace hft::apps {

using book::Level;
using book::Side;

namespace {

constexpr uint32_t kThousand = 1000;

std::unexpected<Error> bad(uint32_t field, uint32_t value) {
  return std::unexpected(
      Error{.code = Error::Code::kStrategyConfig, .addr = field, .value = value});
}

}  // namespace

Result<Imbalance> Imbalance::create(const ImbalanceConfig& config) {
  if (config.locate == 0) return bad(0, config.locate);
  if (config.qty == 0 || config.qty >= kQtyLimit) return bad(2, config.qty);
  if (config.enter > kThousand) return bad(3, config.enter);
  if (config.exit >= config.enter) return bad(4, config.exit);
  if (config.max_spread == 0) return bad(5, config.max_spread);
  return Imbalance(config);
}

std::optional<Side> Imbalance::signal(const Level& bid, const Level& ask) {
  // 128 bits (N1): a level's shares times 1000 can pass 2^63.
  const __int128 b = bid.shares;
  const __int128 a = ask.shares;
  const __int128 lean = (b - a) * kThousand;
  const __int128 total = b + a;
  if ((lean < 0 ? -lean : lean) < config_.exit * total) ready_ = {true, true};
  if (lean >= config_.enter * total && ask.price <= kPriceLimitMax) return Side::kBid;
  if (-lean >= config_.enter * total && bid.price <= kPriceLimitMax) return Side::kAsk;
  return std::nullopt;
}

std::optional<HostOrder> Imbalance::on_top(const Book& book, bool is_open) {
  if (!state_.running() || !is_open || book.unreliable() || book.partial()) return std::nullopt;
  const auto bid = book.best(config_.locate, Side::kBid);
  const auto ask = book.best(config_.locate, Side::kAsk);
  if (!bid || !ask || bid->price >= ask->price || ask->price - bid->price > config_.max_spread) {
    return std::nullopt;
  }
  const auto way = signal(*bid, *ask);
  if (!way || !ready_[at(*way)]) return std::nullopt;
  const bool buy = *way == Side::kBid;
  ready_ = {!buy, buy};
  if (pending_) {
    drop(Drop::kPending);
    return std::nullopt;
  }
  const Level& level = buy ? *ask : *bid;
  Exposure& exposure = exposure_[at(*way)];
  const auto qty =
      static_cast<uint32_t>(std::min({uint64_t{config_.qty}, level.shares, exposure.room()}));
  if (!exposure.hold(qty)) {  // qty 0: no room
    drop(Drop::kNoRoom);
    return std::nullopt;
  }
  pending_ = Pending{.way = *way, .qty = qty, .id = std::nullopt};
  HostOrder order{.side = static_cast<uint8_t>(buy ? 'B' : 'S'),
                  .qty = qty,
                  .price = level.price,
                  .locate = config_.locate,
                  .stock = {},
                  .tif = kTifIoc};
  std::ranges::copy(config_.stock, order.stock.begin());
  return order;
}

void Imbalance::on_sent(const Result<OrderId>& id) {
  if (!pending_ || pending_->id) return;  // no order waits for its answer
  if (id) {
    pending_->id = *id;
    return;
  }
  (void)exposure_[at(pending_->way)].release(pending_->qty);
  pending_.reset();
  drop(Drop::kGateway);
}

void Imbalance::on_order(const OrderEvent& event) {
  if (event.source != OrderSource::kHost || !pending_ || pending_->id != event.id) return;
  const bool gone = event.fate == OrderFate::kSent || event.fate == OrderFate::kUnresolved;
  (void)exposure_[at(pending_->way)].spend(pending_->qty, gone ? pending_->qty : 0);
  pending_.reset();
  if (event.fate == OrderFate::kRejected) state_.rejected(event.reason);
}

}  // namespace hft::apps

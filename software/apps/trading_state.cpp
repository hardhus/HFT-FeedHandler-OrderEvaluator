// hft::apps::TradingState: see trading_state.hpp.
#include "trading_state.hpp"

#include <cstdint>
#include <expected>
#include <string_view>
#include <variant>

#include "gen/event_desc.h"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/itch.hpp"

namespace hft::apps {

namespace {

constexpr std::string_view kStateTypes = "SRHh";

// a <= b as 64-bit sequence numbers: (a - b) as a signed 64-bit number is <= 0.
bool serial_le(uint64_t a, uint64_t b) { return static_cast<int64_t>(a - b) <= 0; }

}  // namespace

bool TradingState::reads(const Entry& entry) {
  if (entry.overflow_before() || entry.kind() == desc::Kind::GAP) return true;
  return entry.kind() == desc::Kind::ITCH_RAW &&
         kStateTypes.contains(static_cast<char>(entry.as<desc::ItchRawEntry>().raw_lo[0]));
}

Result<void> TradingState::on_entry(const Entry& entry) {
  if (entry.overflow_before()) day_.lost = true;
  if (entry.kind() == desc::Kind::GAP) {
    const uint64_t first_seq = entry.as<desc::GapEntry>().first_seq;
    if (!(day_seq_ && serial_le(first_seq, *day_seq_))) day_.lost = true;
    return {};
  }
  if (entry.kind() != desc::Kind::ITCH_RAW) return {};
  const uint8_t type = entry.as<desc::ItchRawEntry>().raw_lo[0];
  if (!kStateTypes.contains(static_cast<char>(type))) return {};
  const auto message = itch::decode(entry);
  if (!message) {
    day_.lost = true;
    return std::unexpected(message.error());
  }
  std::visit([this](const auto& m) { on(m); }, *message);
  return {};
}

void TradingState::on(const itch::SystemEvent& m) {
  switch (m.event_code) {
    case itch::SystemEvent::kStartOfMessages:
      day_ = {};
      day_seq_ = m.header.seq;
      break;
    case 'Q':
      day_.hours = true;
      break;
    case 'M':
    case 'E':
    case 'C':
      day_.hours = false;
      break;
    default:  // 'S', the system hours' start
      break;
  }
}

void TradingState::on(const itch::StockDirectory& m) {
  if (m.header.locate != locate_) return;
  if (m.stock != stock_) {
    day_.listing = Listing::kOther;
  } else if (day_.listing == Listing::kNone) {
    day_.listing = Listing::kMatch;
  }
}

void TradingState::on(const itch::TradingAction& m) {
  if (m.header.locate == locate_) day_.trading = m.trading_state == 'T';
}

void TradingState::on(const itch::OperationalHalt& m) {
  if (m.header.locate == locate_ && m.market_code == 'Q') day_.op_halted = m.halt_action != 'T';
}

void TradingState::on(const itch::Other& m) {
  if (m.cls == itch::Class::kMalformed) day_.lost = true;
}

void TradingState::confirm_open() {
  day_.lost = false;
  day_.hours = true;
  day_.trading = true;
  day_.op_halted = false;
}

Closed TradingState::closed() const {
  if (day_.lost) return Closed::kLoss;
  if (day_.listing == Listing::kNone) return Closed::kNotListed;
  if (day_.listing == Listing::kOther) return Closed::kWrongSymbol;
  if (!day_.hours) return Closed::kHours;
  if (!day_.trading) return Closed::kHalted;
  return day_.op_halted ? Closed::kOpHalted : Closed::kOpen;
}

}  // namespace hft::apps

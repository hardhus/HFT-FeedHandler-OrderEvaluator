// hft::itch (audit/23 S2, Soru 1, N1; layer 6 of audit/17 section 2): the ITCH messages of the
// ring's ITCH and ITCH_RAW entries as typed values, one per Nasdaq TotalView-ITCH 5.0 message.
//
// ITCH entries (ORDER and TRADE classes: A F E C X D U P Q B) carry the message's fields already
// decoded and normalized by the core (core README "Normalized fields"); decode() puts them under
// their specification names. ITCH_RAW entries carry the message's bytes, big-endian: S (System
// Event), R (Stock Directory), H (Stock Trading Action) and h (Operational Halt) are decoded here
// (std::byteswap); every other raw message (ADMIN Y L V W K J, AUCTION I N O, UNKNOWN and
// MALFORMED) comes as Other: its class, length and first 64 bytes. A raw entry splits the message
// in two (bytes 0..37 in raw_lo, 38..63 in raw_hi, around ctrl0): raw_bytes() joins them, and every
// raw field is read from that copy, so a field across the split (R's byte 38, Inverse Indicator)
// needs no special case.
//
// Field values are passed as they are: the core checks only the length (core README "Classes and
// the pass rule"); what a value means is its user's business (the book checks what it uses,
// audit/23 M1). Alpha fields are in wire order. Hot path: no allocation, no exception.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <span>
#include <utility>
#include <variant>

#include "gen/event_desc.h"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"

namespace hft::itch {

// itch_class_e (hft_pkg.sv), the entry's itch_class.
enum class Class : uint8_t {
  kOrder = 0,
  kTrade = 1,
  kAdmin = 2,
  kAuction = 3,
  kUnknown = 4,
  kMalformed = 5,
};

using Stock = std::array<char, 8>;
inline constexpr std::size_t kRawBytes =
    sizeof(desc::ItchRawEntry::raw_lo) + sizeof(desc::ItchRawEntry::raw_hi);
using RawBytes =
    std::array<uint8_t, kRawBytes>;  // message bytes 0..63; 0 from the message's length on

// Every message: the entry's sequence number and the ITCH header (type, Stock Locate, Tracking
// Number, Timestamp in ns since midnight).
struct Header {
  uint64_t seq = 0;
  uint8_t type = 0;
  uint16_t locate = 0;
  uint16_t tracking = 0;
  uint64_t timestamp = 0;
  friend bool operator==(const Header&, const Header&) = default;
};

struct AddOrder {  // A, and F with attribution (all spaces or zero in A)
  Header header;
  uint64_t order_ref = 0;
  char side = 0;
  uint64_t shares = 0;
  Stock stock{};
  uint32_t price = 0;
  std::array<char, 4> attribution{};
  friend bool operator==(const AddOrder&, const AddOrder&) = default;
};

struct OrderExecuted {  // E
  Header header;
  uint64_t order_ref = 0;
  uint64_t executed_shares = 0;
  uint64_t match = 0;
  friend bool operator==(const OrderExecuted&, const OrderExecuted&) = default;
};

struct OrderExecutedWithPrice {  // C
  Header header;
  uint64_t order_ref = 0;
  uint64_t executed_shares = 0;
  uint64_t match = 0;
  char printable = 0;
  uint32_t exec_price = 0;
  friend bool operator==(const OrderExecutedWithPrice&, const OrderExecutedWithPrice&) = default;
};

struct OrderCancel {  // X
  Header header;
  uint64_t order_ref = 0;
  uint64_t cancelled_shares = 0;
  friend bool operator==(const OrderCancel&, const OrderCancel&) = default;
};

struct OrderDelete {  // D
  Header header;
  uint64_t order_ref = 0;
  friend bool operator==(const OrderDelete&, const OrderDelete&) = default;
};

struct OrderReplace {  // U
  Header header;
  uint64_t orig_ref = 0;
  uint64_t new_ref = 0;
  uint64_t shares = 0;
  uint32_t price = 0;
  friend bool operator==(const OrderReplace&, const OrderReplace&) = default;
};

struct Trade {  // P
  Header header;
  uint64_t order_ref = 0;
  char side = 0;
  uint64_t shares = 0;
  Stock stock{};
  uint32_t price = 0;
  uint64_t match = 0;
  friend bool operator==(const Trade&, const Trade&) = default;
};

struct CrossTrade {  // Q
  Header header;
  uint64_t shares = 0;
  Stock stock{};
  uint32_t cross_price = 0;
  uint64_t match = 0;
  char cross_type = 0;
  friend bool operator==(const CrossTrade&, const CrossTrade&) = default;
};

struct BrokenTrade {  // B
  Header header;
  uint64_t match = 0;
  friend bool operator==(const BrokenTrade&, const BrokenTrade&) = default;
};

struct SystemEvent {  // S
  static constexpr uint8_t kStartOfMessages = 'O';
  Header header;
  char event_code = 0;
  friend bool operator==(const SystemEvent&, const SystemEvent&) = default;
};

struct StockDirectory {  // R
  Header header;
  Stock stock{};
  char market_category = 0;
  char financial_status = 0;
  uint32_t round_lot_size = 0;
  char round_lots_only = 0;
  char issue_classification = 0;
  std::array<char, 2> issue_subtype{};
  char authenticity = 0;
  char short_sale_threshold = 0;
  char ipo_flag = 0;
  char luld_tier = 0;
  char etp_flag = 0;
  uint32_t etp_leverage = 0;
  char inverse = 0;
  friend bool operator==(const StockDirectory&, const StockDirectory&) = default;
};

struct TradingAction {  // H
  Header header;
  Stock stock{};
  char trading_state = 0;
  char reserved = 0;
  std::array<char, 4> reason{};
  friend bool operator==(const TradingAction&, const TradingAction&) = default;
};

// A halt of one market center only (specification 1.2.8), apart from TradingAction's: neither lifts
// the other.
struct OperationalHalt {  // h
  Header header;
  Stock stock{};
  char market_code = 0;  // 'Q' Nasdaq, 'B' BX, 'X' PSX
  char halt_action = 0;  // 'H' halted, 'T' lifted
  friend bool operator==(const OperationalHalt&, const OperationalHalt&) = default;
};

// Any other raw message. The header is read from the bytes when the message holds one (11 bytes or
// more; otherwise all 0 but seq and type).
struct Other {
  Header header;
  Class cls = Class::kUnknown;
  uint8_t len = 0;
  RawBytes bytes{};
  friend bool operator==(const Other&, const Other&) = default;
};

using Message = std::variant<AddOrder, OrderExecuted, OrderExecutedWithPrice, OrderCancel,
                             OrderDelete, OrderReplace, Trade, CrossTrade, BrokenTrade, SystemEvent,
                             StockDirectory, TradingAction, OperationalHalt, Other>;

// The message bytes of a raw entry, joined (N1).
inline RawBytes raw_bytes(const desc::ItchRawEntry& e) {
  RawBytes out{};
  auto* const mid = std::ranges::copy(std::span(e.raw_lo), out.begin()).out;
  std::ranges::copy(std::span(e.raw_hi), mid);
  return out;
}

namespace detail {

// A big-endian unsigned field of `size` bytes (1..8) at `at` in b.
inline uint64_t be(const RawBytes& b, std::size_t at, std::size_t size) {
  uint64_t v = 0;
  std::memcpy(&v, b.data() + at, size);
  return std::byteswap(v) >> (64 - (8 * size));
}

template <std::size_t N>
std::array<char, N> alpha(const RawBytes& b, std::size_t at) {
  std::array<char, N> out{};
  std::memcpy(out.data(), b.data() + at, N);
  return out;
}

inline char ch(uint8_t b) { return static_cast<char>(b); }

inline Header raw_header(uint64_t seq, uint8_t len, const RawBytes& b) {
  constexpr std::size_t kHeaderBytes = 11;
  if (len < kHeaderBytes) return {.seq = seq, .type = b[0]};
  return {.seq = seq,
          .type = b[0],
          .locate = static_cast<uint16_t>(be(b, 1, 2)),
          .tracking = static_cast<uint16_t>(be(b, 3, 2)),
          .timestamp = be(b, 5, 6)};
}

inline Error entry_error(const Entry& e, uint8_t cls, uint8_t type) {
  const uint32_t kind = std::to_underlying(e.kind());
  return {.code = Error::Code::kItchEntry,
          .addr = e.ring_idx(),
          .value = kind << 16 | uint32_t{cls} << 8 | type};
}

inline Result<Message> decode_itch(const Entry& entry) {
  const auto e = entry.as<desc::ItchEntry>();
  const Header h{.seq = e.seq,
                 .type = e.msg_type,
                 .locate = e.locate,
                 .tracking = e.tracking,
                 .timestamp = desc::load_u48(e.itch_ts)};
  const bool order = e.itch_class == std::to_underlying(Class::kOrder);
  const bool trade = e.itch_class == std::to_underlying(Class::kTrade);
  switch (order ? e.msg_type : 0) {
    case 'A':
    case 'F':
      return AddOrder{.header = h,
                      .order_ref = e.order_ref,
                      .side = ch(e.side),
                      .shares = e.shares,
                      .stock = std::to_array(e.stock),
                      .price = e.price,
                      .attribution = std::to_array(e.attribution)};
    case 'E':
      return OrderExecuted{
          .header = h, .order_ref = e.order_ref, .executed_shares = e.shares, .match = e.match};
    case 'C':
      return OrderExecutedWithPrice{.header = h,
                                    .order_ref = e.order_ref,
                                    .executed_shares = e.shares,
                                    .match = e.match,
                                    .printable = ch(e.printable),
                                    .exec_price = e.price};
    case 'X':
      return OrderCancel{.header = h, .order_ref = e.order_ref, .cancelled_shares = e.shares};
    case 'D':
      return OrderDelete{.header = h, .order_ref = e.order_ref};
    case 'U':
      return OrderReplace{.header = h,
                          .orig_ref = e.order_ref,
                          .new_ref = e.new_ref,
                          .shares = e.shares,
                          .price = e.price};
    default:
      break;
  }
  switch (trade ? e.msg_type : 0) {
    case 'P':
      return Trade{.header = h,
                   .order_ref = e.order_ref,
                   .side = ch(e.side),
                   .shares = e.shares,
                   .stock = std::to_array(e.stock),
                   .price = e.price,
                   .match = e.match};
    case 'Q':
      return CrossTrade{.header = h,
                        .shares = e.shares,
                        .stock = std::to_array(e.stock),
                        .cross_price = e.price,
                        .match = e.match,
                        .cross_type = ch(e.cross_type)};
    case 'B':
      return BrokenTrade{.header = h, .match = e.match};
    default:
      break;
  }
  return std::unexpected(entry_error(entry, e.itch_class, e.msg_type));
}

// The specification lengths of the raw types decoded here.
inline constexpr uint8_t kLenS = 12;
inline constexpr uint8_t kLenR = 39;
inline constexpr uint8_t kLenH = 25;
inline constexpr uint8_t kLenOperationalHalt = 21;

inline Result<Message> decode_raw(const Entry& entry) {
  const auto e = entry.as<desc::ItchRawEntry>();
  const RawBytes b = raw_bytes(e);
  const Header h = raw_header(e.seq, e.len, b);
  if (e.itch_class < std::to_underlying(Class::kAdmin) ||
      e.itch_class > std::to_underlying(Class::kMalformed))
    return std::unexpected(entry_error(entry, e.itch_class, h.type));
  const auto cls = static_cast<Class>(e.itch_class);
  const Other other{.header = h, .cls = cls, .len = e.len, .bytes = b};
  if (cls != Class::kAdmin) return other;
  // An ADMIN message has its specification length (the class says so): a decoded type of another
  // length breaks the entry format.
  switch (h.type) {
    case 'S':
      if (e.len != kLenS) break;
      return SystemEvent{.header = h, .event_code = ch(b[11])};
    case 'R':
      if (e.len != kLenR) break;
      return StockDirectory{.header = h,
                            .stock = alpha<8>(b, 11),
                            .market_category = ch(b[19]),
                            .financial_status = ch(b[20]),
                            .round_lot_size = static_cast<uint32_t>(be(b, 21, 4)),
                            .round_lots_only = ch(b[25]),
                            .issue_classification = ch(b[26]),
                            .issue_subtype = alpha<2>(b, 27),
                            .authenticity = ch(b[29]),
                            .short_sale_threshold = ch(b[30]),
                            .ipo_flag = ch(b[31]),
                            .luld_tier = ch(b[32]),
                            .etp_flag = ch(b[33]),
                            .etp_leverage = static_cast<uint32_t>(be(b, 34, 4)),
                            .inverse = ch(b[38])};
    case 'H':
      if (e.len != kLenH) break;
      return TradingAction{.header = h,
                           .stock = alpha<8>(b, 11),
                           .trading_state = ch(b[19]),
                           .reserved = ch(b[20]),
                           .reason = alpha<4>(b, 21)};
    case 'h':
      if (e.len != kLenOperationalHalt) break;
      return OperationalHalt{.header = h,
                             .stock = alpha<8>(b, 11),
                             .market_code = ch(b[19]),
                             .halt_action = ch(b[20])};
    default:
      return other;
  }
  return std::unexpected(entry_error(entry, e.itch_class, h.type));
}

}  // namespace detail

// The message of an ITCH or ITCH_RAW entry. kItchEntry (addr = ring_idx, value = kind << 16 |
// itch_class << 8 | type) for another kind, or a class and type that do not go together (an ITCH
// entry of a type or class it cannot carry, a raw entry of class ORDER or TRADE, an S, R, H or h
// of another length): the core broke the entry format.
inline Result<Message> decode(const Entry& entry) {
  switch (entry.kind()) {
    case desc::Kind::ITCH:
      return detail::decode_itch(entry);
    case desc::Kind::ITCH_RAW:
      return detail::decode_raw(entry);
    default:
      return std::unexpected(detail::entry_error(entry, 0, 0));
  }
}

}  // namespace hft::itch

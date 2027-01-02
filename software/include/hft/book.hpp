// hft::Book (audit/23 S4; Soru 2, 4, 5, 8; §2.11, §2.13, §2.17): the order book of the booked
// locates, built from the ring's ITCH entries. The golden is firmware/tb/model/book.py, written
// from TotalView-ITCH 5.0; this follows it rule for rule.
//
// Structure (Soru 2, 3): per booked locate and side, a flat array of price levels sorted so that
// the best price is last (bids by rising price, asks by falling price; most changes are near the
// top, audit/23 §2.12), each level its price, total shares and number of orders; the order table
// (OrderTable) maps order_ref -> (shares left, price, locate, side). The booked locates and both
// capacities are fixed at create(), where all memory is taken and zeroed: nothing grows.
//
// on_entry() takes every ring entry, of every kind, in ring order:
// - overflow_before, on any kind, first: entries were lost before this one; the book is marked
//   unreliable (OVERFLOW, the entry's seq).
// - GAP: messages were lost (GAP, the first missing seq), unless the packet the entry follows held
//   the day's Start of Messages (S4-c): the core writes a GAP after its packet's messages, and the
//   missing ones come before the packet's first (first_seq), so when first_seq <= the day's S 'O'
//   seq (64-bit serial numbers) they all belong to the day before. The day's seq is kept until the
//   next S 'O' or reset(): sequence numbers that go back without either (a resync to an earlier
//   seq, a session change with no S 'O') need a reset().
// - ITCH, ITCH_RAW: the message (itch::decode). Not ORDER class: a MALFORMED order type (A F E C X
// D
//   U) marks the book (MALFORMED); an S with event code 'O' starts a new day: book and table
//   emptied, partial and unreliable cleared (N5, M5); anything else leaves the book alone (P, Q, B
//   never touch it: N2). ORDER class: a locate that is not booked is counted (kOtherLocate) before
//   the table is looked at (M4); then, as the model:
//   - integrity errors (S1-b, M1-M3), counted and marking the book (INTEGRITY): A/F with reference
//     0 or one in the table, side not 'B'/'S', shares 0, price outside 1..kPriceMax (nothing
//     added); E/C/X/D/U whose order is under another locate (nothing changes); E/C/X with shares 0
//     (nothing changes) or more than are left (the order closes); U with new reference 0 or one in
//     the table (looked up before the old order goes: new == old is caught), shares 0, price
//     outside 1..kPriceMax (the old order is removed, the new one not added).
//   - a reference not in the table (E/C/X/D, U's old one): counted (kUnknownRef), nothing changes
//     (Soru 4: legitimate with a symbol filter or a book started late).
//   - capacity (S1-f, M8): an add that finds the table full or needs a new level on a full side is
//     not applied: counted, the book marked (CAPACITY), and kBookCapacity returned (not kept: the
//     next entry is taken). A U is applied whole or not at all; it needs a new level only at a
//     price with no level once the old order is gone, and never grows the table.
//   - C takes the shares off the order's own level (its price is the execution price: N2).
// - EOS, ORDER_SENT, RISK_REJECT: nothing more.
// The events: the net change of each level the entry touched, in the order first touched (a level
// back to its old state gives none), then the top change of the touched side if its best level
// (price, shares, orders) changed or it emptied (M6). At most 3: a U touches two levels of one
// side.
//
// Unreliable (Soru 5, N6): the first reason and its seq are kept; only a new day or reset() clears
// it. The owner calls restart() with EventRing::restart(): entries may have been lost (RESTART).
// An ORDER message's shares are taken to be 32 bits, as in ITCH, though the field is 64 (audit/26
// §2.5): the sum of a level then always fits its 64 bits. Nothing checks it.
// Partial (S1-d): no S 'O' seen since create() or reset(); any locate may have missed adds.
// Errors: itch::decode's kItchEntry (the core broke the entry format) is kept and returned by every
// later call until reset() (S4-d), as EventRing's and OrderGateway's are.
//
// Hot path (on_entry, the queries): no allocation, no exception. summary() walks the book (slow).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/itch.hpp"
#include "hft/order_table.hpp"
#include "hft/pages.hpp"

namespace hft {

namespace book {

inline constexpr uint32_t kPriceMax = 2'000'000'000;  // 200,000.0000, the largest Price(4)
inline constexpr std::size_t kLocates = std::size_t{1} << 16;
inline constexpr std::size_t kMaxLevels = std::size_t{1} << 20;  // per side of one locate
inline constexpr std::size_t kMaxEvents = 3;

enum class Side : uint8_t { kBid = 0, kAsk = 1 };

// Why the book is unreliable (the first one is kept); the model's Reason.
enum class Reason : uint8_t {
  kGap = 1,
  kOverflow = 2,
  kMalformed = 3,
  kIntegrity = 4,
  kCapacity = 5,
  kRestart = 6,
};

// The counters (the model's Count); they survive reset() and a new day, as the core's do.
enum class Count : uint8_t { kUnknownRef = 0, kOtherLocate = 1, kIntegrity = 2, kCapacity = 3 };
inline constexpr std::size_t kCounts = 4;

struct Level {
  uint32_t price = 0;
  uint32_t orders = 0;
  uint64_t shares = 0;
  friend bool operator==(const Level&, const Level&) = default;
};
static_assert(sizeof(Level) == 16, "four levels in a cache line");

struct Event {
  enum class Kind : uint8_t {
    kLevel,  // the level after the entry; orders 0 (and shares 0): it is gone
    kTop,    // the side's best level after the entry; orders 0 (all 0): the side is empty
  };
  Kind kind = Kind::kLevel;
  uint16_t locate = 0;
  Side side = Side::kBid;
  Level level;
  friend bool operator==(const Event&, const Event&) = default;
};

struct Unreliable {
  Reason reason = Reason::kGap;
  std::optional<uint64_t> seq;  // none for kRestart
  friend bool operator==(const Unreliable&, const Unreliable&) = default;
};

// M7: a level's hash, mix(mix(mix(w0) ^ orders) ^ shares), w0 = locate << 40 | side << 32 | price,
// mix() one splitmix64 step. The book's digest is the sum of its levels' hashes mod 2^64.
constexpr uint64_t mix(uint64_t z) {
  z += 0x9E3779B97F4A7C15;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EB;
  return z ^ (z >> 31);
}
constexpr uint64_t level_hash(uint16_t locate, Side side, const Level& lv) {
  const uint64_t w0 =
      uint64_t{locate} << 40 | uint64_t{static_cast<uint8_t>(side)} << 32 | lv.price;
  return mix(mix(mix(w0) ^ lv.orders) ^ lv.shares);
}

struct Summary {
  uint64_t digest = 0;
  std::size_t orders = 0;
  std::size_t levels = 0;
  std::array<uint64_t, kCounts> counts{};
  std::optional<Unreliable> unreliable;
  bool partial = true;
  friend bool operator==(const Summary&, const Summary&) = default;
};

}  // namespace book

struct BookOptions {
  std::span<const uint16_t> locates;  // the booked locates; repeats are harmless
  std::size_t levels = 0;             // per side of one locate, 1..book::kMaxLevels
  std::size_t orders = 0;             // in the table, 1..OrderTable::kMaxOrders
  Pages pages = Pages::kNormal;       // of the orders and the levels (hft/pages.hpp)
};

class Book {
 public:
  using Level = book::Level;
  using Side = book::Side;

  // kBadCapacity (addr 1, value levels) for levels outside 1..kMaxLevels; OrderTable::create's
  // errors for orders (their addr is 0); kNoMemory (addr 1, value: the MiB asked) if the levels
  // cannot be allocated; kNoHugePages (addr 0 or 1) for Pages::kHuge.
  static Result<Book> create(const BookOptions& options);

  Book(Book&&) noexcept = default;
  Book& operator=(Book&&) noexcept = default;
  Book(const Book&) = delete;
  Book& operator=(const Book&) = delete;
  ~Book() = default;

  // The entry's events, valid until the next call. kBookCapacity (addr: the entry's ring_idx,
  // value: the locate) when an add did not fit, not kept; the kept error (kItchEntry, addr: the
  // entry's ring_idx).
  Result<std::span<const book::Event>> on_entry(const Entry& entry);

  // N6: with EventRing::restart(). Marks the book (RESTART, no seq).
  void restart() { mark(book::Reason::kRestart, std::nullopt); }
  // Empty book and table, marks, the day's seq and the kept error cleared; partial until the next
  // Start of Messages. The counters stay. Slow path.
  void reset();

  // Queries (C5). A locate that is not booked has no levels.
  [[nodiscard]] std::optional<Level> best(uint16_t locate, Side side) const;
  [[nodiscard]] std::span<const Level> levels(uint16_t locate, Side side) const;  // best last
  [[nodiscard]] bool booked(uint16_t locate) const { return slot_[locate] != kNoSlot; }
  // Booked locates, each holding 2 * levels levels of 16 bytes (the memory S6 measures).
  [[nodiscard]] std::size_t booked_count() const { return booked_; }
  // In huge pages: 0 with Pages::kNormal.
  [[nodiscard]] std::size_t huge_bytes() const {
    return table_.huge_bytes() + pool_.get_deleter().mapped;
  }

  [[nodiscard]] const std::optional<book::Unreliable>& unreliable() const { return unreliable_; }
  [[nodiscard]] bool partial() const { return partial_; }
  [[nodiscard]] uint64_t count(book::Count c) const { return counts_[static_cast<std::size_t>(c)]; }
  [[nodiscard]] std::size_t orders() const { return table_.size(); }
  // Slow path: walks every booked side (the digest, M7).
  [[nodiscard]] book::Summary summary() const;

 private:
  static constexpr uint32_t kNoSlot = UINT32_MAX;

  // A side's array: its first level and the count in use.
  struct SideRef {
    Level* first;
    uint32_t* used;
  };
  // Where a price is in its side's array, or would go; found: it is there.
  struct Place {
    std::size_t at;
    bool found;
  };
  // A level's state before the entry's first change to it.
  struct Touched {
    uint16_t locate;
    Side side;
    uint32_t price;
    std::optional<Level> before;
  };

  using Levels = PageArray<Level>;
  using Words = std::unique_ptr<uint32_t[]>;  // NOLINT(*-avoid-c-arrays): sized at create()

  Book(Levels pool, Words used, Words slot, std::size_t booked, std::size_t levels,
       OrderTable table)
      : pool_(std::move(pool)),
        used_(std::move(used)),
        slot_(std::move(slot)),
        booked_(booked),
        level_cap_(levels),
        table_(std::move(table)) {}

  void mark(book::Reason reason, std::optional<uint64_t> seq) {
    if (!unreliable_) unreliable_ = book::Unreliable{.reason = reason, .seq = seq};
  }
  void bump(book::Count c) { ++counts_[static_cast<std::size_t>(c)]; }
  void integrity(uint64_t seq) {
    bump(book::Count::kIntegrity);
    mark(book::Reason::kIntegrity, seq);
  }
  Error capacity(uint64_t seq, uint32_t at, uint16_t locate);
  void clear();

  [[nodiscard]] SideRef side_of(uint16_t locate, Side side) const;
  // Index of price in the side's array, or where it would go; found: it is there.
  static std::size_t position(SideRef s, Side side, uint32_t price, bool& found);

  // The message handlers, one per type the book looks at; an error only for capacity.
  Result<void> on(const itch::Other& m, uint32_t at);
  Result<void> on(const itch::SystemEvent& m, uint32_t at);
  Result<void> on(const itch::AddOrder& m, uint32_t at);
  Result<void> on(const itch::OrderExecuted& m, uint32_t at);
  Result<void> on(const itch::OrderExecutedWithPrice& m, uint32_t at);
  Result<void> on(const itch::OrderCancel& m, uint32_t at);
  Result<void> on(const itch::OrderDelete& m, uint32_t at);
  Result<void> on(const itch::OrderReplace& m, uint32_t at);
  template <class M>
  Result<void> on(const M& /*m*/, uint32_t /*at*/) {  // P, Q, B, R, H, h: not the book's
    return {};
  }
  // M4: an ORDER message of a locate that is not booked is counted and dropped; true: dropped.
  bool other_locate(const itch::Header& h);
  void reduce(const itch::Header& h, uint64_t ref, std::optional<uint64_t> shares);

  // Book changes, remembering the touched level and side first.
  Place note(uint16_t locate, Side side, uint32_t price);  // the price's place now
  void add_to_level(uint16_t locate, Side side, uint32_t price, uint64_t shares);
  // shares off the order (at most what is left); the order closes at 0.
  void take(uint64_t ref, OrderTable::Order o, uint64_t shares);
  std::span<const book::Event> changes();

  Levels pool_;  // 2 * level_cap_ per booked locate
  Words used_;   // levels in use, per side
  Words slot_;   // locate -> slot, kLocates
  std::size_t booked_ = 0;
  std::size_t level_cap_ = 0;
  OrderTable table_;
  std::array<uint64_t, book::kCounts> counts_{};
  std::optional<book::Unreliable> unreliable_;
  bool partial_ = true;
  std::optional<uint64_t> day_seq_;  // the seq of the day's Start of Messages (S4-c)
  std::optional<Error> error_;

  // The entry being taken.
  std::array<Touched, 2> touched_{};
  std::size_t n_touched_ = 0;
  std::optional<std::optional<Level>> top_before_;  // the touched side's best before (set: touched)
  uint16_t top_locate_ = 0;
  Side top_side_ = Side::kBid;
  std::array<book::Event, book::kMaxEvents> events_{};
};

}  // namespace hft

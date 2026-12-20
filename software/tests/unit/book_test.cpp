// hft::Book (audit/23 S4): hand-computed scenarios of every rule hft/book.hpp states, fed as ring
// entries. The level hash is checked against values of the Python model (firmware/tb/model/book.py,
// M7); the scenario replay against the model is S5's.
#include "hft/book.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "gen/event_desc.h"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"

namespace hft {
namespace {

using book::Count;
using book::Event;
using book::Level;
using book::Reason;
using book::Side;
using book::Unreliable;

constexpr uint16_t kLoc = 7;
constexpr uint16_t kLoc2 = 9;
constexpr uint16_t kOff = 99;  // not booked
constexpr uint8_t kOrderClass = 0;
constexpr uint8_t kTradeClass = 1;
constexpr uint8_t kAdminClass = 2;
constexpr uint8_t kMalformedClass = 5;
constexpr Side kB = Side::kBid;
constexpr Side kS = Side::kAsk;

template <class T>
Entry entry_of(const T& e) {
  const auto bytes = std::bit_cast<std::array<std::byte, desc::kEntryBytes>>(e);
  return Entry::from_bytes(bytes);
}

// The fields an order message's entry carries (normalized, as the core writes them).
struct Msg {
  char type = 'A';
  uint16_t locate = kLoc;
  uint64_t ref = 0;
  char side = 0;
  uint64_t shares = 0;
  uint32_t price = 0;
  uint64_t new_ref = 0;
  uint8_t cls = kOrderClass;
};

Entry itch_entry(uint64_t seq, uint32_t idx, const Msg& m, uint8_t flags = 0) {
  desc::ItchEntry e{};
  e.seq = seq;
  e.ring_idx = idx;
  e.kind = static_cast<uint8_t>(desc::Kind::ITCH);
  e.flags = flags;
  e.itch_class = m.cls;
  e.msg_type = static_cast<uint8_t>(m.type);
  e.locate = m.locate;
  e.side = static_cast<uint8_t>(m.side);
  e.price = m.price;
  e.order_ref = m.ref;
  e.new_ref = m.new_ref;
  e.shares = m.shares;
  return entry_of(e);
}

// A raw message: its first bytes (the rest 0) and its length.
Entry raw_entry(uint64_t seq, uint32_t idx, uint8_t cls, std::initializer_list<uint8_t> bytes,
                uint8_t len) {
  desc::ItchRawEntry e{};
  e.seq = seq;
  e.ring_idx = idx;
  e.kind = static_cast<uint8_t>(desc::Kind::ITCH_RAW);
  e.itch_class = cls;
  e.len = len;
  std::size_t i = 0;
  for (const uint8_t b : bytes) std::span(e.raw_lo)[i++] = b;
  return entry_of(e);
}

Entry system_entry(uint64_t seq, char code) {
  return raw_entry(seq, 0, kAdminClass,
                   {'S', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, static_cast<uint8_t>(code)}, 12);
}

Entry gap_entry(uint64_t seq, uint64_t first_seq, uint8_t flags = 0) {
  desc::GapEntry e{};
  e.seq = seq;
  e.kind = static_cast<uint8_t>(desc::Kind::GAP);
  e.flags = flags;
  e.first_seq = first_seq;
  e.gap = first_seq - seq;
  return entry_of(e);
}

Entry order_sent_entry(uint64_t seq, uint8_t flags) {
  desc::OrderSentEntry e{};
  e.seq = seq;
  e.kind = static_cast<uint8_t>(desc::Kind::ORDER_SENT);
  e.flags = flags;
  return entry_of(e);
}

Book make(std::initializer_list<uint16_t> locates, std::size_t levels, std::size_t orders) {
  const std::vector<uint16_t> l(locates);
  auto b = Book::create({.locates = l, .levels = levels, .orders = orders});
  if (!b) throw std::runtime_error(to_string(b.error()));
  return std::move(*b);
}

Event lc(Side side, uint32_t price, uint64_t shares, uint32_t orders, uint16_t locate = kLoc) {
  return {.kind = Event::Kind::kLevel,
          .locate = locate,
          .side = side,
          .level = {.price = price, .orders = orders, .shares = shares}};
}
Event tc(Side side, uint32_t price, uint64_t shares, uint32_t orders, uint16_t locate = kLoc) {
  return {.kind = Event::Kind::kTop,
          .locate = locate,
          .side = side,
          .level = {.price = price, .orders = orders, .shares = shares}};
}
Event empty_top(Side side, uint16_t locate = kLoc) {
  return {.kind = Event::Kind::kTop, .locate = locate, .side = side, .level = {}};
}

// A book of kLoc and kLoc2 after Start of Messages (seq 1), fed with seq and ring_idx from 2.
struct Feed {
  Book book;
  uint64_t seq = 1;
  explicit Feed(std::size_t levels = 4, std::size_t orders = 8, bool start = true)
      : book(make({kLoc, kLoc2}, levels, orders)) {
    if (start) {
      EXPECT_TRUE(book.on_entry(system_entry(1, 'O')).has_value());
    }
  }
  Result<std::vector<Event>> feed(const Entry& e) {
    auto r = book.on_entry(e);
    if (!r) return std::unexpected(r.error());
    return std::vector<Event>(r->begin(), r->end());
  }
  std::vector<Event> operator()(const Msg& m) {
    ++seq;
    auto r = feed(itch_entry(seq, static_cast<uint32_t>(seq), m));
    EXPECT_TRUE(r.has_value()) << to_string(r.error());
    return r.value_or(std::vector<Event>{});
  }
  [[nodiscard]] std::vector<Level> levels(Side side, uint16_t locate = kLoc) const {
    const auto s = book.levels(locate, side);
    return {s.begin(), s.end()};
  }
  [[nodiscard]] uint64_t count(Count c) const { return book.count(c); }
};

Msg add(uint64_t ref, char side, uint64_t shares, uint32_t price, uint16_t locate = kLoc) {
  return {
      .type = 'A', .locate = locate, .ref = ref, .side = side, .shares = shares, .price = price};
}
Msg exe(uint64_t ref, uint64_t shares, uint16_t locate = kLoc) {
  return {.type = 'E', .locate = locate, .ref = ref, .shares = shares};
}
Msg exe_price(uint64_t ref, uint64_t shares, uint32_t price) {
  return {.type = 'C', .ref = ref, .shares = shares, .price = price};
}
Msg cancel(uint64_t ref, uint64_t shares, uint16_t locate = kLoc) {
  return {.type = 'X', .locate = locate, .ref = ref, .shares = shares};
}
Msg del(uint64_t ref, uint16_t locate = kLoc) {
  return {.type = 'D', .locate = locate, .ref = ref};
}
Msg replace(uint64_t ref, uint64_t new_ref, uint64_t shares, uint32_t price,
            uint16_t locate = kLoc) {
  return {.type = 'U',
          .locate = locate,
          .ref = ref,
          .shares = shares,
          .price = price,
          .new_ref = new_ref};
}

Level lv(uint32_t price, uint64_t shares, uint32_t orders) {
  return {.price = price, .orders = orders, .shares = shares};
}

// ---- create, queries ----------------------------------------------------------------------------

TEST(Book, CreateChecksTheCapacities) {
  const std::vector<uint16_t> locs{kLoc};
  for (const std::size_t bad : {std::size_t{0}, book::kMaxLevels + 1}) {
    const auto b = Book::create({.locates = locs, .levels = bad, .orders = 8});
    ASSERT_FALSE(b.has_value());
    EXPECT_EQ(
        b.error(),
        (Error{.code = Error::Code::kBadCapacity, .addr = 1, .value = static_cast<uint32_t>(bad)}));
  }
  const auto b = Book::create({.locates = locs, .levels = 4, .orders = 0});
  ASSERT_FALSE(b.has_value());
  EXPECT_EQ(b.error(), (Error{.code = Error::Code::kBadCapacity, .addr = 0, .value = 0}));
  EXPECT_TRUE(Book::create({.locates = locs, .levels = book::kMaxLevels, .orders = 1}));
}

TEST(Book, BooksTheLocatesGivenRepeatsIncluded) {
  const Book b = make({kLoc, kLoc2, kLoc}, 4, 8);
  EXPECT_TRUE(b.booked(kLoc));
  EXPECT_TRUE(b.booked(kLoc2));
  EXPECT_FALSE(b.booked(kOff));
  EXPECT_FALSE(b.booked(0));
  EXPECT_EQ(b.booked_count(), 2U);  // a repeat takes no memory
  EXPECT_TRUE(b.partial());
  EXPECT_EQ(b.best(kOff, kB), std::nullopt);
  EXPECT_TRUE(b.levels(kOff, kS).empty());
  const Book none = make({}, 1, 1);
  EXPECT_FALSE(none.booked(0));
  EXPECT_EQ(none.booked_count(), 0U);
}

// ---- adds and the order of a side ---------------------------------------------------------------

TEST(Book, SidesKeepTheBestPriceLast) {
  Feed r;
  EXPECT_EQ(r(add(1, 'B', 100, 10'000)),
            (std::vector{lc(kB, 10'000, 100, 1), tc(kB, 10'000, 100, 1)}));
  EXPECT_EQ(r(add(2, 'B', 50, 30'000)),
            (std::vector{lc(kB, 30'000, 50, 1), tc(kB, 30'000, 50, 1)}));
  EXPECT_EQ(r(add(3, 'B', 70, 20'000)), (std::vector{lc(kB, 20'000, 70, 1)}));  // not the top
  EXPECT_EQ(r(add(4, 'B', 5, 30'000)), (std::vector{lc(kB, 30'000, 55, 2), tc(kB, 30'000, 55, 2)}));
  EXPECT_EQ(r.levels(kB), (std::vector{lv(10'000, 100, 1), lv(20'000, 70, 1), lv(30'000, 55, 2)}));
  r(add(5, 'S', 10, 50'000));
  r(add(6, 'S', 20, 40'000));
  r(add(7, 'S', 30, 60'000));
  EXPECT_EQ(r.levels(kS), (std::vector{lv(60'000, 30, 1), lv(50'000, 10, 1), lv(40'000, 20, 1)}));
  EXPECT_EQ(r.book.best(kLoc, kB), lv(30'000, 55, 2));
  EXPECT_EQ(r.book.best(kLoc, kS), lv(40'000, 20, 1));
  EXPECT_EQ(r.book.best(kLoc2, kS), std::nullopt);  // the other locate is apart
  EXPECT_EQ(r(add(8, 'S', 1, 30'000, kLoc2)),
            (std::vector{lc(kS, 30'000, 1, 1, kLoc2), tc(kS, 30'000, 1, 1, kLoc2)}));
  EXPECT_EQ(r.levels(kS).size(), 3U);
  EXPECT_EQ(r.book.orders(), 8U);
}

// More levels than the search scans from the top: each depth is found, and a new level goes in
// right behind it.
TEST(Book, EveryDepthOfALongSideIsFound) {
  constexpr uint32_t kDepth = 40;
  constexpr uint64_t kNewRef = 1000;
  for (const Side side : {kB, kS}) {
    SCOPED_TRACE(side == kB ? "bids" : "asks");
    const char c = side == kB ? 'B' : 'S';
    // half: 2 per level from the best one (0); odd: between two levels
    const auto price = [side](uint32_t half) {
      return side == kB ? 10'000 - (10 * half) : 10'000 + (10 * half);
    };
    Feed r(kDepth + 1, kDepth + 1);
    std::vector<Level> want;  // best last
    for (uint32_t d = kDepth; d-- > 0;) {
      r(add(d + 1, c, 100 + d, price(2 * d)));
      want.push_back(lv(price(2 * d), 100 + d, 1));
    }
    ASSERT_EQ(r.levels(side), want);
    for (uint32_t d = 0; d < kDepth; ++d) {
      SCOPED_TRACE(d);
      const std::size_t at = kDepth - 1 - d;
      const uint32_t behind = price((2 * d) + 1);
      EXPECT_EQ(r(add(kNewRef, c, 5, behind)), (std::vector{lc(side, behind, 5, 1)}));
      std::vector<Level> with = want;
      with.insert(with.begin() + static_cast<std::ptrdiff_t>(at), lv(behind, 5, 1));
      EXPECT_EQ(r.levels(side), with);
      EXPECT_EQ(r(del(kNewRef)), (std::vector{lc(side, behind, 0, 0)}));
      --want[at].shares;
      std::vector<Event> events{lc(side, want[at].price, want[at].shares, 1)};
      if (d == 0) events.push_back(tc(side, want[at].price, want[at].shares, 1));
      EXPECT_EQ(r(exe(d + 1, 1)), events);
      EXPECT_EQ(r.levels(side), want);
    }
  }
}

TEST(Book, FAddsAsA) {
  Feed r;
  Msg f = add(1, 'S', 9, 10'000);
  f.type = 'F';
  EXPECT_EQ(r(f), (std::vector{lc(kS, 10'000, 9, 1), tc(kS, 10'000, 9, 1)}));
}

// ---- E, C, X, D ---------------------------------------------------------------------------------

TEST(Book, ExecutionsAndCancelsTakeSharesOff) {
  Feed r;
  r(add(1, 'B', 100, 10'000));
  r(add(2, 'B', 40, 10'000));
  r(add(3, 'B', 10, 9'000));
  EXPECT_EQ(r(exe(1, 30)), (std::vector{lc(kB, 10'000, 110, 2), tc(kB, 10'000, 110, 2)}));
  EXPECT_EQ(r(cancel(1, 20)), (std::vector{lc(kB, 10'000, 90, 2), tc(kB, 10'000, 90, 2)}));
  // C at another price: the shares leave the order's own level (N2)
  EXPECT_EQ(r(exe_price(2, 40, 12'345)),
            (std::vector{lc(kB, 10'000, 50, 1), tc(kB, 10'000, 50, 1)}));
  EXPECT_EQ(r(exe(1, 50)), (std::vector{lc(kB, 10'000, 0, 0), tc(kB, 9'000, 10, 1)}));
  EXPECT_EQ(r(del(3)), (std::vector{lc(kB, 9'000, 0, 0), empty_top(kB)}));
  EXPECT_TRUE(r.levels(kB).empty());
  EXPECT_EQ(r.book.orders(), 0U);
  EXPECT_EQ(r.book.unreliable(), std::nullopt);  // all of what was left is not too many
  EXPECT_EQ(r.count(Count::kIntegrity), 0U);
  r(exe(1, 1));  // the closed orders are gone from the table
  r(del(2));
  EXPECT_EQ(r.count(Count::kUnknownRef), 2U);
}

TEST(Book, DeleteBelowTheTopLeavesTheTop) {
  Feed r;
  r(add(1, 'S', 5, 20'000));
  r(add(2, 'S', 7, 21'000));
  EXPECT_EQ(r(del(2)), (std::vector{lc(kS, 21'000, 0, 0)}));
  EXPECT_EQ(r(cancel(1, 2)), (std::vector{lc(kS, 20'000, 3, 1), tc(kS, 20'000, 3, 1)}));
}

// ---- U ------------------------------------------------------------------------------------------

TEST(Book, ReplaceMovesTheOrder) {
  Feed r;
  r(add(1, 'S', 10, 20'000));
  r(add(2, 'S', 5, 22'000));
  EXPECT_EQ(r(replace(1, 3, 8, 21'000)),
            (std::vector{lc(kS, 20'000, 0, 0), lc(kS, 21'000, 8, 1), tc(kS, 21'000, 8, 1)}));
  EXPECT_EQ(r(replace(3, 4, 6, 21'000)),  // the same price: one level, net
            (std::vector{lc(kS, 21'000, 6, 1), tc(kS, 21'000, 6, 1)}));
  EXPECT_EQ(r(replace(4, 5, 6, 22'000)),  // onto a level with an order
            (std::vector{lc(kS, 21'000, 0, 0), lc(kS, 22'000, 11, 2), tc(kS, 22'000, 11, 2)}));
  EXPECT_EQ(r.book.orders(), 2U);
  r(exe(4, 1));  // the old reference is gone, the new one is the order's
  EXPECT_EQ(r.count(Count::kUnknownRef), 1U);
  EXPECT_EQ(r(exe(5, 6)), (std::vector{lc(kS, 22'000, 5, 1), tc(kS, 22'000, 5, 1)}));
}

TEST(Book, LevelBackToItsStateGivesNoEvent) {
  Feed r;
  r(add(1, 'B', 10, 20'000));
  EXPECT_TRUE(r(replace(1, 2, 10, 20'000)).empty());
  EXPECT_EQ(r.levels(kB), (std::vector{lv(20'000, 10, 1)}));
  EXPECT_EQ(r(exe(2, 10)), (std::vector{lc(kB, 20'000, 0, 0), empty_top(kB)}));
}

// ---- references and locates ---------------------------------------------------------------------

TEST(Book, UnknownReferencesAreCountedOnly) {
  Feed r;
  r(add(1, 'B', 10, 20'000));
  for (const Msg& m : {exe(9, 1), exe_price(9, 1, 1), cancel(9, 1), del(9), replace(9, 10, 1, 1)})
    EXPECT_TRUE(r(m).empty());
  EXPECT_EQ(r.count(Count::kUnknownRef), 5U);
  EXPECT_EQ(r.book.unreliable(), std::nullopt);
  EXPECT_EQ(r.book.orders(), 1U);
}

// M4: a locate that is not booked is dropped before the table is looked at.
TEST(Book, OtherLocatesAreDroppedFirst) {
  Feed r;
  r(add(1, 'B', 10, 20'000));
  for (const Msg& m : {add(2, 'B', 1, 1, kOff), exe(1, 5, kOff), cancel(1, 5, kOff), del(1, kOff),
                       replace(1, 3, 1, 1, kOff), exe(7, 1, kOff)})
    EXPECT_TRUE(r(m).empty());
  EXPECT_EQ(r.count(Count::kOtherLocate), 6U);
  EXPECT_EQ(r.count(Count::kUnknownRef), 0U);
  EXPECT_EQ(r.levels(kB), (std::vector{lv(20'000, 10, 1)}));
}

// ---- integrity (S1-b, M1-M3) --------------------------------------------------------------------

TEST(Book, BadAddsChangeNothing) {
  Feed r;
  r(add(1, 'B', 10, 20'000));
  const uint64_t first = r.seq + 1;
  for (const Msg& m : {add(0, 'B', 1, 1), add(1, 'S', 1, 1), add(2, 'X', 1, 1), add(2, 0, 1, 1),
                       add(2, 'B', 0, 1), add(2, 'B', 1, 0), add(2, 'B', 1, book::kPriceMax + 1)})
    EXPECT_TRUE(r(m).empty());
  EXPECT_EQ(r.count(Count::kIntegrity), 7U);
  EXPECT_EQ(r.book.unreliable(), (Unreliable{.reason = Reason::kIntegrity, .seq = first}));
  EXPECT_EQ(r.book.orders(), 1U);
  EXPECT_EQ(r(add(2, 'S', 1, book::kPriceMax)),  // the largest price is good, the book goes on
            (std::vector{lc(kS, book::kPriceMax, 1, 1), tc(kS, book::kPriceMax, 1, 1)}));
  EXPECT_EQ(r(add(3, 'B', 1, 1)), (std::vector{lc(kB, 1, 1, 1)}));
}

TEST(Book, OrderUnderAnotherLocateChangesNothing) {
  Feed r;
  r(add(1, 'B', 10, 20'000));
  for (const Msg& m :
       {exe(1, 1, kLoc2), cancel(1, 1, kLoc2), del(1, kLoc2), replace(1, 2, 1, 1, kLoc2)})
    EXPECT_TRUE(r(m).empty());
  EXPECT_EQ(r.count(Count::kIntegrity), 4U);
  EXPECT_EQ(r.book.unreliable(), (Unreliable{.reason = Reason::kIntegrity, .seq = 3}));
  EXPECT_EQ(r.levels(kB), (std::vector{lv(20'000, 10, 1)}));
}

TEST(Book, BadSharesOfExecutionsAndCancels) {
  Feed r;
  r(add(1, 'B', 10, 20'000));
  r(add(2, 'B', 10, 20'000));
  EXPECT_TRUE(r(exe(1, 0)).empty());
  EXPECT_TRUE(r(exe_price(1, 0, 20'000)).empty());
  EXPECT_TRUE(r(cancel(1, 0)).empty());
  EXPECT_EQ(r.levels(kB), (std::vector{lv(20'000, 20, 2)}));
  EXPECT_EQ(r(exe(1, 11)), (std::vector{lc(kB, 20'000, 10, 1), tc(kB, 20'000, 10, 1)}));  // closes
  EXPECT_EQ(r(cancel(2, 99)), (std::vector{lc(kB, 20'000, 0, 0), empty_top(kB)}));
  EXPECT_EQ(r.count(Count::kIntegrity), 5U);
  EXPECT_EQ(r.book.orders(), 0U);
}

// U with a bad new order: the old one goes (it left the exchange), the new one is not added.
TEST(Book, BadReplaceRemovesTheOldOrder) {
  for (const Msg& m :
       {replace(1, 0, 5, 21'000), replace(1, 2, 5, 21'000), replace(1, 1, 5, 21'000),
        replace(1, 3, 0, 21'000), replace(1, 3, 5, 0), replace(1, 3, 5, book::kPriceMax + 1)}) {
    Feed r;
    r(add(1, 'B', 10, 20'000));
    r(add(2, 'B', 4, 19'000));
    EXPECT_EQ(r(m), (std::vector{lc(kB, 20'000, 0, 0), tc(kB, 19'000, 4, 1)})) << m.new_ref;
    EXPECT_EQ(r.count(Count::kIntegrity), 1U);
    EXPECT_EQ(r.book.orders(), 1U);
    EXPECT_EQ(r.book.unreliable(), (Unreliable{.reason = Reason::kIntegrity, .seq = 4}));
  }
}

// ---- capacity (S1-f, M8) ------------------------------------------------------------------------

TEST(Book, FullTableRefusesAnAdd) {
  Feed r(4, 2);
  r(add(1, 'B', 1, 100));
  r(add(2, 'B', 1, 100));
  const auto got = r.feed(itch_entry(4, 0x44, add(3, 'B', 1, 100)));
  ASSERT_FALSE(got.has_value());
  EXPECT_EQ(got.error(), (Error{.code = Error::Code::kBookCapacity, .addr = 0x44, .value = kLoc}));
  EXPECT_EQ(r.count(Count::kCapacity), 1U);
  EXPECT_EQ(r.book.unreliable(), (Unreliable{.reason = Reason::kCapacity, .seq = 4}));
  EXPECT_EQ(r.levels(kB), (std::vector{lv(100, 2, 2)}));
  r.seq = 4;
  EXPECT_FALSE(r(del(1)).empty());  // not kept: the book goes on
  EXPECT_FALSE(r(add(3, 'B', 1, 100)).empty());
}

TEST(Book, FullSideRefusesANewLevel) {
  Feed r(2, 8);
  r(add(1, 'S', 1, 100));
  r(add(2, 'S', 1, 200));
  const auto got = r.feed(itch_entry(9, 0x99, add(3, 'S', 1, 300, kLoc)));
  ASSERT_FALSE(got.has_value());
  EXPECT_EQ(got.error().code, Error::Code::kBookCapacity);
  EXPECT_EQ(r.book.orders(), 2U);
  r.seq = 9;
  EXPECT_EQ(r(add(3, 'S', 1, 200)), (std::vector{lc(kS, 200, 2, 2)}));  // an existing level fits
  EXPECT_FALSE(r(add(4, 'B', 1, 50)).empty());                          // the other side has room
  EXPECT_FALSE(r(add(5, 'S', 1, 300, kLoc2)).empty());                  // and the other locate
}

TEST(Book, ReplaceOnAFullSide) {
  Feed r(2, 8);
  r(add(1, 'S', 1, 100));
  r(add(2, 'S', 1, 200));
  r(add(3, 'S', 1, 200));
  // order 1 alone at its level: the U frees it, the new price fits
  EXPECT_EQ(r(replace(1, 4, 2, 300)),
            (std::vector{lc(kS, 100, 0, 0), lc(kS, 300, 2, 1), tc(kS, 200, 2, 2)}));
  // order 2 shares its level: a new price does not fit, the book keeps what it had
  const auto got = r.feed(itch_entry(20, 0x20, replace(2, 5, 1, 50)));
  ASSERT_FALSE(got.has_value());
  EXPECT_EQ(got.error(), (Error{.code = Error::Code::kBookCapacity, .addr = 0x20, .value = kLoc}));
  EXPECT_EQ(r.levels(kS), (std::vector{lv(300, 2, 1), lv(200, 2, 2)}));
  EXPECT_EQ(r.book.orders(), 3U);
  r.seq = 20;
  // an existing price, or its own, still fits
  EXPECT_EQ(r(replace(2, 6, 3, 300)),
            (std::vector{lc(kS, 200, 1, 1), lc(kS, 300, 5, 2), tc(kS, 200, 1, 1)}));
  EXPECT_EQ(r(replace(3, 7, 4, 200)), (std::vector{lc(kS, 200, 4, 1), tc(kS, 200, 4, 1)}));
  EXPECT_EQ(r.count(Count::kCapacity), 1U);
}

// ---- loss markers, the day ----------------------------------------------------------------------

TEST(Book, OverflowIsTakenFirstOnEveryKind) {
  Feed r;
  ASSERT_TRUE(r.feed(order_sent_entry(0x55, desc::kFlag_overflow_before)));
  EXPECT_EQ(r.book.unreliable(), (Unreliable{.reason = Reason::kOverflow, .seq = 0x55}));
  Feed r2;
  const auto got = r2.feed(itch_entry(2, 2, add(1, 'B', 1, 100), desc::kFlag_overflow_before));
  EXPECT_EQ(got.value().size(), 2U);  // the message is applied too
  EXPECT_EQ(r2.book.unreliable(), (Unreliable{.reason = Reason::kOverflow, .seq = 2}));
  Feed r3(4, 8, false);  // a flagged S 'O': the loss came before the day, which it starts clean
  desc::ItchRawEntry s{};
  s.seq = 11;
  s.kind = static_cast<uint8_t>(desc::Kind::ITCH_RAW);
  s.flags = desc::kFlag_overflow_before;
  s.itch_class = kAdminClass;
  s.len = 12;
  std::span(s.raw_lo)[0] = 'S';
  std::span(s.raw_lo)[11] = 'O';
  ASSERT_TRUE(r3.feed(entry_of(s)));
  EXPECT_EQ(r3.book.unreliable(), std::nullopt);
}

TEST(Book, FirstReasonIsKept) {
  Feed r;
  ASSERT_TRUE(r.feed(gap_entry(40, 45)));
  ASSERT_TRUE(r.feed(order_sent_entry(50, desc::kFlag_overflow_before)));
  r.book.restart();
  EXPECT_EQ(r.book.unreliable(), (Unreliable{.reason = Reason::kGap, .seq = 40}));
  EXPECT_FALSE(r(add(1, 'B', 1, 100)).empty());  // the book goes on
  Feed r2;
  r2.book.restart();
  EXPECT_EQ(r2.book.unreliable(), (Unreliable{.reason = Reason::kRestart, .seq = std::nullopt}));
}

// S4-c: the GAP follows its packet's messages; when the packet held the day's S 'O', what it
// misses came before the day.
TEST(Book, GapOfThePacketWithTheStartOfMessages) {
  struct Case {
    uint64_t day;
    uint64_t first;
    bool marked;
  };
  constexpr uint64_t kTop = ~uint64_t{0};
  constexpr uint64_t kDay = kTop - 1;
  constexpr uint64_t kHalf = uint64_t{1} << 63;
  for (const Case c : {
           Case{.day = 10, .first = 10, .marked = false},  // S 'O' first in the packet
           Case{.day = 10, .first = 9, .marked = false},   // or after another message
           Case{.day = 10, .first = 11, .marked = true},   // the next packet
           Case{.day = kDay, .first = kTop - 2, .marked = false},
           Case{.day = kDay, .first = kDay, .marked = false},
           Case{.day = kDay, .first = kTop, .marked = true},
           Case{.day = kDay, .first = 0, .marked = true},  // across the wrap
           Case{.day = kDay, .first = 1, .marked = true},
           Case{.day = kDay, .first = kHalf - 3, .marked = true},   // first - day: 2^63 - 1
           Case{.day = kDay, .first = kHalf - 2, .marked = false},  // -2^63
       }) {
    Feed r(4, 8, false);
    ASSERT_TRUE(r.feed(system_entry(c.day, 'O')));
    ASSERT_TRUE(r.feed(gap_entry(7, c.first)));
    const std::optional<Unreliable> want =
        c.marked ? std::optional(Unreliable{.reason = Reason::kGap, .seq = 7}) : std::nullopt;
    EXPECT_EQ(r.book.unreliable(), want) << c.day << " " << c.first;
  }
  Feed none(4, 8, false);  // no S 'O' seen: every gap marks
  ASSERT_TRUE(none.feed(gap_entry(1, 1)));
  EXPECT_EQ(none.book.unreliable(), (Unreliable{.reason = Reason::kGap, .seq = 1}));
}

TEST(Book, StartOfMessagesStartsANewDay) {
  Feed r(4, 8, false);
  EXPECT_TRUE(r.book.partial());
  r(add(1, 'B', 100, 10'000));
  r(add(2, 'S', 100, 11'000, kLoc2));
  ASSERT_TRUE(r.feed(gap_entry(1, 5)));
  for (const char code : {'S', 'Q', 'M', 'E', 'C'}) {
    ASSERT_TRUE(r.feed(system_entry(++r.seq, code)).value().empty());
  }
  EXPECT_TRUE(r.book.partial());
  EXPECT_EQ(r.book.orders(), 2U);
  r(exe(9, 1));
  ASSERT_TRUE(r.feed(system_entry(++r.seq, 'O')).value().empty());
  const auto s = r.book.summary();
  EXPECT_EQ(s, (book::Summary{.digest = 0,
                              .orders = 0,
                              .levels = 0,
                              .counts = {1, 0, 0, 0},
                              .unreliable = std::nullopt,
                              .partial = false}));
  EXPECT_TRUE(r(exe(1, 10)).empty());  // the table is empty too
  EXPECT_EQ(r.count(Count::kUnknownRef), 2U);
  EXPECT_EQ(r(add(1, 'S', 5, 10'000)), (std::vector{lc(kS, 10'000, 5, 1), tc(kS, 10'000, 5, 1)}));
}

TEST(Book, ResetEmptiesForgetsTheDayAndKeepsTheCounters) {
  Feed r;  // S 'O' at seq 1
  r(add(1, 'B', 1, 100));
  r(del(5));
  r.book.restart();
  r.book.reset();
  const auto s = r.book.summary();
  EXPECT_EQ(s, (book::Summary{.digest = 0,
                              .orders = 0,
                              .levels = 0,
                              .counts = {1, 0, 0, 0},
                              .unreliable = std::nullopt,
                              .partial = true}));
  EXPECT_TRUE(r.book.levels(kLoc, kB).empty());
  ASSERT_TRUE(r.feed(gap_entry(1, 1)));  // would not mark with the day kept
  EXPECT_EQ(r.book.unreliable(), (Unreliable{.reason = Reason::kGap, .seq = 1}));
}

// ---- other messages -----------------------------------------------------------------------------

TEST(Book, MalformedOrderTypesMarkTheBook) {
  for (const char t : std::string_view("AFECXDU")) {
    Feed r;
    ASSERT_TRUE(
        r.feed(raw_entry(30, 3, kMalformedClass, {static_cast<uint8_t>(t)}, 20)).value().empty());
    EXPECT_EQ(r.book.unreliable(), (Unreliable{.reason = Reason::kMalformed, .seq = 30})) << t;
  }
  for (const char t : std::string_view("RPSQ")) {
    Feed r;
    ASSERT_TRUE(
        r.feed(raw_entry(30, 3, kMalformedClass, {static_cast<uint8_t>(t)}, 20)).value().empty());
    EXPECT_EQ(r.book.unreliable(), std::nullopt) << t;
  }
}

// Only the MALFORMED class: a raw entry of another class with an order type byte is not one.
TEST(Book, OnlyMalformedMarks) {
  for (const uint8_t cls : {uint8_t{3}, uint8_t{4}}) {  // AUCTION, UNKNOWN
    Feed r;
    ASSERT_TRUE(r.feed(raw_entry(30, 3, cls, {'A'}, 20)).value().empty());
    EXPECT_EQ(r.book.unreliable(), std::nullopt) << int{cls};
  }
}

TEST(Book, TradesAndOtherKindsLeaveTheBookAlone) {
  Feed r;
  r(add(1, 'B', 10, 20'000));
  for (const char t : {'P', 'Q', 'B'}) {
    const Msg m{
        .type = t, .ref = 1, .side = 'B', .shares = 10, .price = 20'000, .cls = kTradeClass};
    EXPECT_TRUE(r(m).empty()) << t;
  }
  desc::EosEntry eos{};
  eos.kind = static_cast<uint8_t>(desc::Kind::EOS);
  EXPECT_TRUE(r.feed(entry_of(eos)).value().empty());
  EXPECT_TRUE(r.feed(order_sent_entry(0, 0)).value().empty());
  EXPECT_EQ(r.levels(kB), (std::vector{lv(20'000, 10, 1)}));
  EXPECT_EQ(r.book.unreliable(), std::nullopt);
  EXPECT_EQ(r.book.summary().counts, (std::array<uint64_t, book::kCounts>{}));
}

// S4-d: a broken entry is kept until reset().
TEST(Book, DecodeErrorIsKept) {
  Feed r;
  const Msg bad{.type = 'A', .ref = 1, .side = 'B', .shares = 1, .price = 1, .cls = kTradeClass};
  const auto got = r.feed(itch_entry(5, 0x77, bad));
  ASSERT_FALSE(got.has_value());
  EXPECT_EQ(got.error().code, Error::Code::kItchEntry);
  EXPECT_EQ(got.error().addr, 0x77U);
  const auto again = r.feed(itch_entry(6, 0x78, add(1, 'B', 1, 1)));
  ASSERT_FALSE(again.has_value());
  EXPECT_EQ(again.error(), got.error());
  EXPECT_EQ(r.book.orders(), 0U);
  r.book.reset();
  EXPECT_TRUE(r.feed(itch_entry(7, 0x79, add(1, 'B', 1, 1))).has_value());
}

// ---- summary (M7) -------------------------------------------------------------------------------

TEST(Book, LevelHashIsTheModels) {
  // the values tb/model/book.py gives (mix, level_hash)
  static_assert(book::mix(0) == 0xE220A8397B1DCDAF);
  EXPECT_EQ(book::level_hash(7, kB, lv(10'000, 300, 2)), 0x6D90CE2DCD3CA790U);
  EXPECT_EQ(book::level_hash(7, kS, lv(10'000, 300, 2)), 0x458EB8F4409EDFFBU);
  EXPECT_EQ(book::level_hash(0xFFFF, kS, lv(book::kPriceMax, ~uint64_t{0}, ~uint32_t{0})),
            0x62926F0513423136U);
}

TEST(Book, SummaryWalksEveryLevel) {
  Feed r;
  r(add(1, 'B', 100, 10'000));
  r(add(2, 'B', 200, 10'000));
  r(add(3, 'S', 7, 11'000, kLoc2));
  r(add(4, 'S', 9, 12'000, kLoc2));
  r(del(9));
  ASSERT_TRUE(r.feed(gap_entry(3, 6)));
  const uint64_t want = book::level_hash(kLoc, kB, lv(10'000, 300, 2)) +
                        book::level_hash(kLoc2, kS, lv(11'000, 7, 1)) +
                        book::level_hash(kLoc2, kS, lv(12'000, 9, 1));
  EXPECT_EQ(r.book.summary(),
            (book::Summary{.digest = want,
                           .orders = 4,
                           .levels = 3,
                           .counts = {1, 0, 0, 0},
                           .unreliable = Unreliable{.reason = Reason::kGap, .seq = 3},
                           .partial = false}));
}

TEST(Book, CapacityErrorText) {
  const std::string s =
      to_string(Error{.code = Error::Code::kBookCapacity, .addr = 0x44, .value = kLoc});
  EXPECT_THAT(s, testing::HasSubstr("entry 68, locate 7"));
  EXPECT_THAT(s, testing::Not(testing::HasSubstr("register")));
}

}  // namespace
}  // namespace hft

// hft::OrderTable (audit/23 S3, Soru 3, N3): capacities, the empty mark, the full table, probe
// chains that wrap from the last slot to the first, backward-shift deletion (an entry moves back
// only when the hole is on its probe path), clear, and a seeded run against std::map with the
// open-addressing invariant checked after every operation.
#include "hft/order_table.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <format>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "hft/error.hpp"

namespace hft {
namespace {

using Order = OrderTable::Order;
using Insert = OrderTable::Insert;

OrderTable table(std::size_t max_orders) {
  auto t = OrderTable::create(max_orders);
  if (!t) throw std::runtime_error(to_string(t.error()));
  return std::move(*t);
}

Order order(uint64_t n) {
  return {.shares = n * 10, .price = static_cast<uint32_t>(n + 1000), .locate = 7, .side = 'B'};
}

// The first n references (from 1) whose home slot is h.
std::vector<uint64_t> refs_at(const OrderTable& t, std::size_t h, std::size_t n) {
  std::vector<uint64_t> out;
  for (uint64_t r = 1; out.size() < n; ++r)
    if (t.home(r) == h) out.push_back(r);
  return out;
}

// Every entry sits at its home or after it with no empty slot in between (cyclically), and the
// count of occupied slots is size().
void check_invariant(const OrderTable& t) {
  const std::size_t n = t.slots();
  std::size_t used = 0;
  for (std::size_t p = 0; p < n; ++p) {
    const uint64_t r = t.ref_at(p);
    if (r == 0) continue;
    ++used;
    for (std::size_t q = t.home(r); q != p; q = (q + 1) % n)
      ASSERT_NE(t.ref_at(q), 0U) << std::format("ref {} at {}: slot {} empty on its path", r, p, q);
  }
  ASSERT_EQ(used, t.size());
}

TEST(OrderTable, CapacityIsCheckedAndSlotsAreAtLeastTwice) {
  for (const std::size_t bad : {std::size_t{0}, OrderTable::kMaxOrders + 1}) {
    const auto t = OrderTable::create(bad);
    ASSERT_FALSE(t.has_value());
    EXPECT_EQ(
        t.error(),
        (Error{.code = Error::Code::kBadCapacity, .addr = 0, .value = static_cast<uint32_t>(bad)}));
  }
  for (const auto& [max, slots] : std::vector<std::pair<std::size_t, std::size_t>>{
           {1, 2}, {2, 4}, {3, 8}, {4, 8}, {5, 16}, {1000, 2048}, {1024, 2048}}) {
    const OrderTable t = table(max);
    EXPECT_EQ(t.slots(), slots) << max;
    EXPECT_EQ(t.max_orders(), max);
    EXPECT_EQ(t.size(), 0U);
  }
}

// The bounds without allocating: kMaxOrders orders take 2^32 slots (96 GiB), one more is refused.
static_assert(OrderTable::slots_for(0) == 0);
static_assert(OrderTable::slots_for(1) == 2);
static_assert(OrderTable::slots_for(OrderTable::kMaxOrders) == std::size_t{1} << 32);
static_assert(OrderTable::slots_for(OrderTable::kMaxOrders + 1) == 0);
static_assert(OrderTable::slots_for(std::size_t{1} << 22) == std::size_t{1}
                                                                 << 23);  // audit/23 §2.11

// Keys are not assumed to be local (audit/23 §2.12: several interleaved increasing runs): runs
// with a stride of 1, of the slot count and of a larger power of two all spread over the slots.
// A home taken from the low bits of the product would put every multiple of the slot count in
// one slot.
TEST(OrderTable, RunsWithAnyStrideSpread) {
  const OrderTable t = table(32);  // 64 slots
  for (const uint64_t stride : {uint64_t{1}, uint64_t{64}, uint64_t{1} << 20}) {
    std::set<std::size_t> homes;
    for (uint64_t k = 1; k <= 32; ++k) homes.insert(t.home(1'000'000'000 + (k * stride)));
    EXPECT_GE(homes.size(), 24U) << "stride " << stride;
  }
}

TEST(OrderTable, InsertFindUpdateErase) {
  OrderTable t = table(4);
  EXPECT_EQ(t.insert(11, order(1)), Insert::kInserted);
  EXPECT_EQ(t.insert(22, order(2)), Insert::kInserted);
  ASSERT_NE(t.find(11), nullptr);
  EXPECT_EQ(*t.find(11), order(1));
  EXPECT_EQ(*t.find(22), order(2));
  EXPECT_EQ(t.find(33), nullptr);
  t.find(11)->shares = 5;  // the book updates in place
  EXPECT_EQ(t.find(11)->shares, 5U);
  EXPECT_TRUE(t.erase(11));
  EXPECT_EQ(t.find(11), nullptr);
  EXPECT_FALSE(t.erase(11));
  EXPECT_EQ(*t.find(22), order(2));
  EXPECT_EQ(t.size(), 1U);
}

TEST(OrderTable, ErrorTextsNameTheirValue) {
  const std::string cap =
      to_string(Error{.code = Error::Code::kBadCapacity, .addr = 0, .value = 4096});
  EXPECT_THAT(cap, testing::HasSubstr("capacity 4096 out of range (orders,"));
  const std::string mem = to_string(Error{.code = Error::Code::kNoMemory, .addr = 0, .value = 96});
  EXPECT_THAT(mem, testing::HasSubstr("96 MiB could not be allocated (orders,"));
  // addr names the capacity: 1 a side's levels (Book), anything else is not one
  const std::string lev =
      to_string(Error{.code = Error::Code::kBadCapacity, .addr = 1, .value = 0});
  EXPECT_THAT(lev, testing::HasSubstr("capacity 0 out of range (levels,"));
  const std::string lev_mem =
      to_string(Error{.code = Error::Code::kNoMemory, .addr = 1, .value = 5});
  EXPECT_THAT(lev_mem, testing::HasSubstr("5 MiB could not be allocated (levels,"));
  const std::string other =
      to_string(Error{.code = Error::Code::kBadCapacity, .addr = 2, .value = 0});
  EXPECT_THAT(other, testing::HasSubstr("(?,"));
  for (const auto& s : {cap, mem, lev, lev_mem, other}) {
    EXPECT_THAT(s, testing::Not(testing::HasSubstr("register")));
  }
}

TEST(OrderTable, ZeroIsNeverAKey) {
  OrderTable t = table(4);
  EXPECT_EQ(t.insert(0, order(1)), Insert::kZeroRef);
  EXPECT_EQ(t.size(), 0U);
  EXPECT_EQ(t.find(0), nullptr);
  EXPECT_FALSE(t.erase(0));
}

TEST(OrderTable, DuplicateChangesNothing) {
  OrderTable t = table(4);
  ASSERT_EQ(t.insert(5, order(1)), Insert::kInserted);
  EXPECT_EQ(t.insert(5, order(2)), Insert::kDuplicate);
  EXPECT_EQ(*t.find(5), order(1));
  EXPECT_EQ(t.size(), 1U);
}

TEST(OrderTable, FullAtMaxOrdersWithSlotsLeft) {
  OrderTable t = table(3);  // 8 slots
  for (uint64_t r = 1; r <= 3; ++r) ASSERT_EQ(t.insert(r, order(r)), Insert::kInserted);
  EXPECT_EQ(t.insert(4, order(4)), Insert::kFull);
  EXPECT_EQ(t.insert(2, order(9)), Insert::kDuplicate);  // a duplicate stays a duplicate
  EXPECT_EQ(t.find(4), nullptr);
  EXPECT_EQ(t.size(), 3U);
  ASSERT_TRUE(t.erase(1));
  EXPECT_EQ(t.insert(4, order(4)), Insert::kInserted);
}

TEST(OrderTable, EmptyTableHoldsNothing) {
  OrderTable t;
  EXPECT_EQ(t.slots(), 0U);
  EXPECT_EQ(t.insert(1, order(1)), Insert::kFull);
  EXPECT_EQ(t.find(1), nullptr);
  EXPECT_FALSE(t.erase(1));
}

// N3: a chain at the last slot wraps to slot 0; deleting its head shifts the rest back, across
// the wrap.
TEST(OrderTable, ChainWrapsAndShiftsBackAcrossTheEnd) {
  OrderTable t = table(8);  // 16 slots
  const std::size_t last = t.slots() - 1;
  const auto a = refs_at(t, last, 3);  // home 15: slots 15, 0, 1
  const auto z = refs_at(t, 0, 1);     // home 0: after them, slot 2
  for (const uint64_t r : a) ASSERT_EQ(t.insert(r, order(r)), Insert::kInserted);
  ASSERT_EQ(t.insert(z[0], order(z[0])), Insert::kInserted);
  EXPECT_EQ(t.ref_at(last), a[0]);
  EXPECT_EQ(t.ref_at(0), a[1]);
  EXPECT_EQ(t.ref_at(1), a[2]);
  EXPECT_EQ(t.ref_at(2), z[0]);
  ASSERT_TRUE(t.erase(a[0]));
  EXPECT_EQ(t.ref_at(last), a[1]);
  EXPECT_EQ(t.ref_at(0), a[2]);
  EXPECT_EQ(t.ref_at(1), z[0]);  // home 0, now one slot from it
  EXPECT_EQ(t.ref_at(2), 0U);
  for (const uint64_t r : {a[1], a[2], z[0]}) EXPECT_EQ(*t.find(r), order(r)) << r;
  check_invariant(t);
}

// An entry at its home is never moved into a hole before it; one after it in the run still is.
TEST(OrderTable, EntryAtItsHomeStays) {
  OrderTable t = table(8);
  const std::size_t last = t.slots() - 1;
  const auto x = refs_at(t, 1, 1);     // home 1, at slot 1
  const auto a = refs_at(t, last, 3);  // home 15: slots 15, 0, then 2 (1 is taken)
  ASSERT_EQ(t.insert(x[0], order(x[0])), Insert::kInserted);
  for (const uint64_t r : a) ASSERT_EQ(t.insert(r, order(r)), Insert::kInserted);
  ASSERT_EQ(t.ref_at(2), a[2]);
  ASSERT_TRUE(t.erase(a[1]));    // the hole at 0
  EXPECT_EQ(t.ref_at(0), a[2]);  // moved back over x
  EXPECT_EQ(t.ref_at(1), x[0]);  // stayed at its home
  EXPECT_EQ(t.ref_at(2), 0U);
  check_invariant(t);
}

// The hole is before the entry's home (no wrap): the entry stays.
TEST(OrderTable, EntryPastTheHoleStays) {
  OrderTable t = table(8);
  const auto a = refs_at(t, 4, 2);  // slots 4, 5
  const auto b = refs_at(t, 6, 1);  // slot 6
  const auto c = refs_at(t, 5, 1);  // home 5: slot 7
  for (const auto& v : {a, b, c})
    for (const uint64_t r : v) ASSERT_EQ(t.insert(r, order(r)), Insert::kInserted);
  ASSERT_EQ(t.ref_at(7), c[0]);
  ASSERT_TRUE(t.erase(a[1]));  // hole at 5: b (home 6) stays, c (home 5) moves into it
  EXPECT_EQ(t.ref_at(5), c[0]);
  EXPECT_EQ(t.ref_at(6), b[0]);
  EXPECT_EQ(t.ref_at(7), 0U);
  check_invariant(t);
}

TEST(OrderTable, ClearEmptiesEverySlot) {
  OrderTable t = table(8);
  for (uint64_t r = 1; r <= 8; ++r) ASSERT_EQ(t.insert(r, order(r)), Insert::kInserted);
  t.clear();
  EXPECT_EQ(t.size(), 0U);
  for (std::size_t p = 0; p < t.slots(); ++p) EXPECT_EQ(t.ref_at(p), 0U) << p;
  for (uint64_t r = 1; r <= 8; ++r) EXPECT_EQ(t.find(r), nullptr) << r;
  EXPECT_EQ(t.insert(3, order(3)), Insert::kInserted);
}

// Seeded random operations against std::map, on references that hash to three neighbouring homes
// around the wrap (long chains that cross the end) and a few elsewhere, the table up to full.
TEST(OrderTable, RandomOperationsMatchAMap) {
  OrderTable t = table(32);  // 64 slots
  const std::size_t last = t.slots() - 1;
  std::vector<uint64_t> pool;
  for (const std::size_t h : {last - 1, last, std::size_t{0}, std::size_t{20}}) {
    const auto r = refs_at(t, h, 12);
    pool.insert(pool.end(), r.begin(), r.end());
  }
  std::map<uint64_t, Order> want;
  std::mt19937_64 rng(20261216);  // NOLINT(bugprone-random-generator-seed): reproducible on purpose
  std::uniform_int_distribution<std::size_t> pick(0, pool.size() - 1);
  std::uniform_int_distribution<int> op(0, 2);
  for (int step = 0; step < 50000; ++step) {
    SCOPED_TRACE(std::format("step {}", step));
    const uint64_t r = pool[pick(rng)];
    switch (op(rng)) {
      case 0: {
        const Insert got = t.insert(r, order(r + step));
        Insert exp = Insert::kInserted;
        if (want.contains(r)) {
          exp = Insert::kDuplicate;
        } else if (want.size() >= t.max_orders()) {
          exp = Insert::kFull;
        }
        ASSERT_EQ(got, exp);
        if (got == Insert::kInserted) want[r] = order(r + step);
        break;
      }
      case 1:
        ASSERT_EQ(t.erase(r), want.erase(r) == 1);
        break;
      default: {
        const Order* o = t.find(r);
        ASSERT_EQ(o != nullptr, want.contains(r));
        if (o != nullptr) {
          ASSERT_EQ(*o, want.at(r));
        }
      }
    }
    ASSERT_EQ(t.size(), want.size());
    ASSERT_NO_FATAL_FAILURE(check_invariant(t));
  }
  for (const auto& [r, o] : want) ASSERT_EQ(*t.find(r), o) << r;
}

}  // namespace
}  // namespace hft

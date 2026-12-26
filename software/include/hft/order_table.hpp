// hft::OrderTable (audit/23 S3, Soru 3, N3): the book's order_ref -> order map. Open addressing
// with linear probing in a power-of-two array of slots, at least twice the most orders it holds
// (load at most 1/2); deletion shifts the following entries back (no tombstones, so a lookup never
// walks over dead slots); order_ref 0 marks an empty slot (ITCH never gives 0 to an order: the book
// counts one as an integrity error before it reaches here, audit/23 N3, M1).
//
// order_ref is day-unique and grows, but not in feed order (audit/23 §2.12: several interleaved
// increasing runs): the home slot is the top bits of a multiplicative hash (Fibonacci hashing),
// which spreads runs with any stride, so no locality of the keys is assumed.
//
// All memory is taken and zeroed at create() (every page touched), never again. Hot path: find,
// insert and erase allocate nothing and throw nothing; a pointer from find() stays valid until the
// next insert, erase or clear.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "hft/error.hpp"
#include "hft/pages.hpp"

namespace hft {

class OrderTable {
 public:
  // What the book keeps per order (audit/23 Soru 3): enough to reach its level.
  struct Order {
    uint64_t shares = 0;  // left
    uint32_t price = 0;
    uint16_t locate = 0;
    uint8_t side = 0;
    friend bool operator==(const Order&, const Order&) = default;
  };

  enum class Insert : uint8_t {
    kInserted,
    kDuplicate,  // the reference is in the table: nothing changes
    kFull,       // max_orders() orders are in: nothing changes
    kZeroRef,    // 0 is the empty mark, never a key
  };

  static constexpr std::size_t kMaxOrders = std::size_t{1} << 31;

  // The slots a table for max_orders orders takes (24 bytes each), 0 outside 1..kMaxOrders.
  static constexpr std::size_t slots_for(std::size_t max_orders) {
    if (max_orders == 0 || max_orders > kMaxOrders) return 0;
    return std::bit_ceil(2 * max_orders);
  }

  // A table for up to max_orders orders (1..kMaxOrders): kBadCapacity (addr 0, value max_orders)
  // outside; kNoMemory (addr 0, value: the MiB asked) if the slots cannot be allocated.
  // kNoHugePages: see hft/pages.hpp.
  static Result<OrderTable> create(std::size_t max_orders, Pages pages = Pages::kNormal);

  OrderTable() = default;  // no slots: holds nothing, every insert is kFull
  OrderTable(OrderTable&&) noexcept = default;
  OrderTable& operator=(OrderTable&&) noexcept = default;
  OrderTable(const OrderTable&) = delete;
  OrderTable& operator=(const OrderTable&) = delete;
  ~OrderTable() = default;

  // The order of ref, or nullptr (also for ref 0).
  [[nodiscard]] Order* find(uint64_t ref) { return find_in(*this, ref); }
  [[nodiscard]] const Order* find(uint64_t ref) const { return find_in(*this, ref); }

  Insert insert(uint64_t ref, const Order& order) {
    if (ref == 0) return Insert::kZeroRef;
    if (size_ >= max_orders_) return find(ref) != nullptr ? Insert::kDuplicate : Insert::kFull;
    for (std::size_t i = home(ref);; i = (i + 1) & mask_) {
      Slot& s = slots_[i];
      if (s.ref == ref) return Insert::kDuplicate;
      if (s.ref == 0) {
        s = {.ref = ref, .order = order};
        ++size_;
        return Insert::kInserted;
      }
    }
  }

  // Removes ref; false if it is not in the table.
  bool erase(uint64_t ref);

  // Empties the table (a new day): every slot written, slow path.
  void clear();

  [[nodiscard]] std::size_t size() const { return size_; }
  [[nodiscard]] std::size_t max_orders() const { return max_orders_; }
  [[nodiscard]] std::size_t slots() const { return mask_ == 0 ? 0 : mask_ + 1; }
  [[nodiscard]] std::size_t huge_bytes() const { return slots_.get_deleter().mapped; }

  // For tests and the benchmark: the slot a reference hashes to, and the reference in a slot (0:
  // empty).
  [[nodiscard]] std::size_t home(uint64_t ref) const {
    constexpr uint64_t kGolden = 0x9E3779B97F4A7C15;  // 2^64 / golden ratio, odd
    return static_cast<std::size_t>((ref * kGolden) >> shift_);
  }
  [[nodiscard]] uint64_t ref_at(std::size_t slot) const { return slots_[slot].ref; }

 private:
  struct Slot {
    uint64_t ref = 0;
    Order order;
  };
  static_assert(sizeof(Slot) == 24);
  using Slots = PageArray<Slot>;

  OrderTable(Slots slots, std::size_t n_slots, std::size_t max_orders)
      : slots_(std::move(slots)),
        mask_(n_slots - 1),
        shift_(64U - static_cast<unsigned>(std::countr_zero(n_slots))),
        max_orders_(max_orders) {}

  // find() for both constnesses.
  template <class Self>
  static auto find_in(Self& t, uint64_t ref) -> decltype(&t.slots_[0].order) {
    if (ref == 0 || t.mask_ == 0) return nullptr;
    for (std::size_t i = t.home(ref);; i = (i + 1) & t.mask_) {
      auto& s = t.slots_[i];
      if (s.ref == ref) return &s.order;
      if (s.ref == 0) return nullptr;
    }
  }

  Slots slots_;
  std::size_t mask_ = 0;
  unsigned shift_ = 63;
  std::size_t max_orders_ = 0;
  std::size_t size_ = 0;
};

}  // namespace hft

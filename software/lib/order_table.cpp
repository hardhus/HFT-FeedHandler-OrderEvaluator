// hft::OrderTable: see hft/order_table.hpp.
#include "hft/order_table.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <new>
#include <utility>

#include "hft/error.hpp"

namespace hft {

Result<OrderTable> OrderTable::create(std::size_t max_orders) {
  const std::size_t n = slots_for(max_orders);
  if (n == 0) {
    return std::unexpected(
        Error{.code = Error::Code::kBadCapacity,
              .addr = 0,
              .value = static_cast<uint32_t>(std::min<std::size_t>(max_orders, UINT32_MAX))});
  }
  // Value-initialized: every slot empty, every page written now rather than on the hot path.
  Slots slots(new (std::nothrow) Slot[n]());  // NOLINT(*-avoid-c-arrays): sized here
  if (!slots) {
    constexpr std::size_t kMiB = std::size_t{1} << 20;
    return std::unexpected(Error{.code = Error::Code::kNoMemory,
                                 .addr = 0,
                                 .value = static_cast<uint32_t>(n * sizeof(Slot) / kMiB)});
  }
  return OrderTable(std::move(slots), n, max_orders);
}

// Backward-shift deletion: after the hole at i, each entry of the run moves back into the hole
// when its home is not cyclically in (i, j], i.e. when the hole lies on its probe path; the run
// ends at the first empty slot.
bool OrderTable::erase(uint64_t ref) {
  if (ref == 0 || mask_ == 0) return false;
  std::size_t i = home(ref);
  while (slots_[i].ref != ref) {
    if (slots_[i].ref == 0) return false;
    i = (i + 1) & mask_;
  }
  for (std::size_t j = (i + 1) & mask_; slots_[j].ref != 0; j = (j + 1) & mask_) {
    const std::size_t k = home(slots_[j].ref);
    // k in (i, j] cyclically: the entry is at or past its home without crossing the hole.
    const bool stays = i <= j ? (i < k && k <= j) : (i < k || k <= j);
    if (!stays) {
      slots_[i] = slots_[j];
      i = j;
    }
  }
  slots_[i] = Slot{};
  --size_;
  return true;
}

void OrderTable::clear() {
  for (std::size_t i = 0; i < slots(); ++i) slots_[i] = Slot{};
  size_ = 0;
}

}  // namespace hft

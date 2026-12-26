// hft::PageArray (audit/25 S6): zeroed in both kinds of pages, and huge pages that are really there
// or an error. Which of the two it is depends on the kernel: the Pi 5's has none.
#include "hft/pages.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <utility>

#include "hft/book.hpp"
#include "hft/error.hpp"
#include "hft/order_table.hpp"

namespace hft {
namespace {

// The sizes in /proc/self/smaps (KiB) of the mapping that holds p.
struct Mapped {
  uint64_t rss = 0;
  uint64_t huge = 0;
};
Mapped mapping_of(const void* p) {
  const auto at = reinterpret_cast<uintptr_t>(p);  // NOLINT(*-reinterpret-cast): its value only
  std::ifstream in("/proc/self/smaps");
  Mapped m;
  bool here = false;
  for (std::string line; std::getline(in, line);) {
    std::istringstream words(line);
    uintptr_t from = 0;
    uintptr_t to = 0;
    char dash = 0;
    if (words >> std::hex >> from >> dash >> to && dash == '-') {
      here = from <= at && at < to;
      continue;
    }
    if (!here) continue;
    std::istringstream field(line);
    std::string name;
    uint64_t kib = 0;
    field >> name >> kib;
    if (name == "Rss:") m.rss = kib;
    if (name == "AnonHugePages:") m.huge = kib;
  }
  return m;
}

bool kernel_has_huge_pages() {
  return std::ifstream("/sys/kernel/mm/transparent_hugepage/hpage_pmd_size").good();
}

TEST(Pages, NormalPagesAreZeroedAndIn) {
  constexpr std::size_t kN = std::size_t{3} << 20;
  const auto a = make_page_array<uint64_t>(kN, Pages::kNormal, 0);
  ASSERT_TRUE(a.has_value());
  EXPECT_TRUE(std::all_of(a->get(), a->get() + kN, [](uint64_t v) { return v == 0; }));
  EXPECT_GE(mapping_of(a->get()).rss, kN * 8 / 1024);
}

TEST(Pages, HugePagesAreAllThereOrAnError) {
  for (const std::size_t n : {std::size_t{1}, (std::size_t{5} << 17) + 1}) {  // 8 B, 5 MiB + 8 B
    auto a = make_page_array<uint64_t>(n, Pages::kHuge, 1);
    if (!a) {
      EXPECT_EQ(a.error().code, Error::Code::kNoHugePages);
      EXPECT_EQ(a.error().addr, 1U);
      EXPECT_NE(a.error().value, 0U);
      continue;
    }
    EXPECT_TRUE(kernel_has_huge_pages());
    EXPECT_TRUE(std::all_of(a->get(), a->get() + n, [](uint64_t v) { return v == 0; }));
    const Mapped m = mapping_of(a->get());
    EXPECT_GE(m.huge, n * 8 / 1024);
    EXPECT_EQ(m.huge, m.rss) << "no normal page among them";
    (*a)[n - 1] = 7;
    const auto moved = *std::move(a);
    EXPECT_EQ(moved[n - 1], 7U);
  }
}

// More than any address space holds: refused before anything is written.
TEST(Pages, HugeMemoryThatDoesNotFitIsNoMemory) {
  if (!kernel_has_huge_pages()) GTEST_SKIP() << "no huge pages here";
  const auto a = make_page_array<uint64_t>(std::size_t{1} << 57, Pages::kHuge, 0);
  ASSERT_FALSE(a.has_value());
  EXPECT_EQ(a.error().code, Error::Code::kNoMemory);
}

TEST(Pages, TheBookAsksForThemForItsOrdersAndItsLevels) {
  const std::array<uint16_t, 1> locates{5};
  const auto book =
      Book::create({.locates = locates, .levels = 4, .orders = 8, .pages = Pages::kHuge});
  const auto table = OrderTable::create(8, Pages::kHuge);
  EXPECT_EQ(book.has_value(), table.has_value());
  if (!book) {
    EXPECT_EQ(book.error().code, Error::Code::kNoHugePages);
    return;
  }
  EXPECT_EQ(book->huge_bytes(), 2 * table->huge_bytes()) << "a huge page each";
  EXPECT_GT(table->huge_bytes(), 0U);
  const auto normal = Book::create({.locates = locates, .levels = 4, .orders = 8});
  ASSERT_TRUE(normal.has_value());
  EXPECT_EQ(normal->huge_bytes(), 0U);
}

}  // namespace
}  // namespace hft

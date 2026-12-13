// hft::RingRegion (audit/21 S1): size, page alignment, zeroes, every page faulted in at creation,
// the mapping given back by the destructor and by a move assignment, and both errors. mincore tells
// whether a page is in memory (a MAP_POPULATE region is, before any access) and fails with ENOMEM
// on an address no longer mapped.
#include "hft/ring_region.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "hft/config.hpp"
#include "hft/csr.hpp"
#include "hft/error.hpp"

namespace hft {
namespace {

std::size_t page() { return static_cast<std::size_t>(sysconf(_SC_PAGESIZE)); }

std::size_t mapped(std::span<std::byte> b) { return (b.size() + page() - 1) / page() * page(); }

// mincore's result for the region's pages: -1 with errno if it is not mapped.
int resident(std::span<std::byte> b, std::vector<unsigned char>& vec) {
  vec.assign(mapped(b) / page(), 0);
  return mincore(b.data(), mapped(b), vec.data());
}

class RingRegionSizes : public testing::TestWithParam<unsigned> {};

TEST_P(RingRegionSizes, IsZeroedPageAlignedAndInMemoryBeforeAnyAccess) {
  const unsigned log2 = GetParam();
  auto r = RingRegion::create(log2);
  ASSERT_TRUE(r) << to_string(r.error());
  const std::span<std::byte> b = r->bytes();
  ASSERT_EQ(b.size(), std::size_t{128} << log2);
  EXPECT_EQ(std::bit_cast<std::uintptr_t>(b.data()) % 4096, 0U);
  std::vector<unsigned char> vec;  // before the zero check, which would fault the pages in
  ASSERT_EQ(resident(b, vec), 0);
  EXPECT_TRUE(std::ranges::all_of(vec, [](unsigned char v) { return (v & 1U) != 0; }));
  EXPECT_TRUE(std::ranges::all_of(b, [](std::byte x) { return x == std::byte{0}; }));
}

INSTANTIATE_TEST_SUITE_P(Bounds, RingRegionSizes, testing::Values(kRingLog2Min, 10U, kRingLog2Max));

TEST(RingRegion, RefusesASizeOutsideTheRingsRange) {
  for (const unsigned log2 : {kRingLog2Min - 1, kRingLog2Max + 1}) {
    const auto r = RingRegion::create(log2);
    ASSERT_FALSE(r) << log2;
    EXPECT_EQ(r.error(), (Error{Error::Code::kBadConfig, csr::kRingSizeLog2.addr(), log2}));
  }
}

TEST(RingRegion, GivesItsMappingBackWhenDestroyedOrAssignedOver) {
  std::vector<unsigned char> vec;
  std::span<std::byte> gone;
  {
    auto r = RingRegion::create(kRingLog2Min);
    ASSERT_TRUE(r);
    gone = r->bytes();
  }
  errno = 0;
  EXPECT_EQ(resident(gone, vec), -1);
  EXPECT_EQ(errno, ENOMEM);

  auto a = RingRegion::create(kRingLog2Min);
  auto b = RingRegion::create(kRingLog2Min + 1);
  ASSERT_TRUE(a && b);
  const std::span<std::byte> old = a->bytes();
  const std::span<std::byte> kept = b->bytes();
  *a = std::move(*b);
  errno = 0;
  EXPECT_EQ(resident(old, vec), -1);
  EXPECT_EQ(errno, ENOMEM);
  EXPECT_EQ(a->bytes().data(), kept.data());
  EXPECT_EQ(a->bytes().size(), kept.size());
  EXPECT_TRUE(b->bytes().empty());
  EXPECT_EQ(b->bytes().data(), nullptr);  // so its destructor unmaps nothing
  EXPECT_EQ(resident(kept, vec), 0);

  RingRegion c(std::move(*a));
  EXPECT_TRUE(a->bytes().empty());
  EXPECT_EQ(a->bytes().data(), nullptr);
  EXPECT_EQ(c.bytes().data(), kept.data());
}

// The mapping refused: with the address space limit below what the process uses, every new mapping
// fails with ENOMEM. In a child process (a death test), so the limit stays there.
TEST(RingRegionDeathTest, ReturnsErrnoWhenTheMappingFails) {
  EXPECT_EXIT(
      {
        rlimit lim{};
        if (getrlimit(RLIMIT_AS, &lim) != 0) std::_Exit(3);
        lim.rlim_cur = 0;
        if (setrlimit(RLIMIT_AS, &lim) != 0) std::_Exit(4);
        const auto r = RingRegion::create(kRingLog2Min);
        std::_Exit(!r && r.error() == Error{Error::Code::kRingMemory, 0, ENOMEM} ? 0 : 2);
      },
      testing::ExitedWithCode(0), "");
}

TEST(RingRegion, NamesTheErrnoOfAFailedMapping) {
  const std::string s =
      to_string(Error{.code = Error::Code::kRingMemory, .addr = 0, .value = ENOMEM});
  EXPECT_THAT(s, testing::HasSubstr("ring memory could not be mapped"));
  EXPECT_THAT(s, testing::HasSubstr("errno " + std::to_string(ENOMEM)));
  EXPECT_THAT(s, testing::Not(testing::HasSubstr("register")));
}

}  // namespace
}  // namespace hft

// The sanitizer build's own test (audit/19 S6, S8): each tool HFT_SANITIZE turns on must stop a
// program on its kind of error, with its own message. Registered with ctest only in that build
// (CMakeLists.txt here); without the tools these bugs pass silently, which is what the test is
// there to catch.
//
// The index and the operand are volatile, so the compiler cannot see the bug at compile time and
// fold it away. Each message is matched exactly: the vector's [] past its end would also be a heap
// overflow to ASan, so a death alone would not show that _GLIBCXX_ASSERTIONS is on.
#include <gtest/gtest.h>

#include <climits>
#include <cstddef>
#include <vector>

namespace {

constexpr std::size_t kSize = 4;

TEST(SanitizerDeathTest, AsanStopsAHeapOverflow) {
  EXPECT_DEATH(
      {
        std::vector<int> v(kSize);
        int* data = v.data();  // no [] of the vector, so only ASan can see this
        const volatile std::size_t i = kSize;
        data[i] = 1;
      },
      "AddressSanitizer: heap-buffer-overflow");
}

TEST(SanitizerDeathTest, UbsanStopsASignedOverflow) {
  EXPECT_DEATH(
      {
        const volatile int x = INT_MAX;
        const volatile int y = x + 1;
        (void)y;
      },
      "runtime error: signed integer overflow");
}

TEST(SanitizerDeathTest, AssertionsStopAVectorIndexPastTheEnd) {
  EXPECT_DEATH(
      {
        std::vector<int> v(kSize);
        const volatile std::size_t i = kSize;
        v[i] = 1;
      },
      R"(__n < this->size\(\))");
}

}  // namespace

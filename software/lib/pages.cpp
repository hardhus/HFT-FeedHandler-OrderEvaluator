// hft::PageArray's huge pages: see hft/pages.hpp.
#include "hft/pages.hpp"

#include <sys/mman.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <fstream>

#include "hft/error.hpp"

namespace hft::detail {

namespace {

// The size of a transparent huge page, 0 if the kernel has none.
std::size_t huge_page_bytes() {
  std::ifstream in("/sys/kernel/mm/transparent_hugepage/hpage_pmd_size");
  std::size_t bytes = 0;
  in >> bytes;
  return in ? bytes : 0;
}

}  // namespace

Result<Mapping> map_huge(std::size_t bytes, uint32_t addr) {
  const auto refused = [addr](int error) {
    return std::unexpected(Error{
        .code = Error::Code::kNoHugePages, .addr = addr, .value = static_cast<uint32_t>(error)});
  };
  const std::size_t huge = huge_page_bytes();
  if (huge == 0) return refused(EOPNOTSUPP);
  const std::size_t size = (bytes + huge - 1) / huge * huge;
  // One huge page more than asked, then the ends that make it unaligned are given back.
  void* const all =
      mmap(nullptr, size + huge, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (all == MAP_FAILED) {
    return std::unexpected(Error{.code = Error::Code::kNoMemory,
                                 .addr = addr,
                                 .value = static_cast<uint32_t>(bytes >> 20U)});
  }
  auto* const first = static_cast<std::byte*>(all);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): only its value is looked at
  const std::size_t head = (huge - (reinterpret_cast<uintptr_t>(first) % huge)) % huge;
  std::byte* const data = first + head;
  if (head != 0) munmap(first, head);
  munmap(data + size, huge - head);

  int error = madvise(data, size, MADV_HUGEPAGE) == 0 ? 0 : errno;
  if (error == 0) {
    std::memset(data, 0, size);  // most huge pages come with this
    error = EAGAIN;              // a page the kernel was busy with: it says to try again
    for (int i = 0; i < 3 && error == EAGAIN; ++i) {
      error = madvise(data, size, MADV_COLLAPSE) == 0 ? 0 : errno;
    }
  }
  if (error != 0) {
    munmap(data, size);
    return refused(error);
  }
  return Mapping{.data = data, .mapped = size};
}

void unmap_huge(void* data, std::size_t mapped) { munmap(data, mapped); }

}  // namespace hft::detail

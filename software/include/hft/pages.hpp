// The memory of the book's large tables (audit/25 S6): a zeroed array, every page of it written at
// creation, in the system's normal pages or in huge ones. An x86-64 CPU's TLB covers a table of
// hundreds of MiB far better in 2 MiB pages.
//
// Huge pages asked for and not had are an error, never normal pages without a word: the kernel is
// asked to put the whole array in huge pages (MADV_COLLAPSE, Linux 6.1), which succeeds only if
// every one of them is there. A kernel without transparent huge pages (the Pi 5's) always refuses;
// no system setting and no reserved pool is needed.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <new>
#include <type_traits>

#include "hft/error.hpp"

namespace hft {

enum class Pages : uint8_t { kNormal, kHuge };

namespace detail {

// kHuge: `bytes` rounded up to whole huge pages, zeroed; `mapped` is what unmap_huge() needs.
struct Mapping {
  void* data;
  std::size_t mapped;
};
Result<Mapping> map_huge(std::size_t bytes, uint32_t addr);
void unmap_huge(void* data, std::size_t mapped);

struct ArrayDeleter {
  std::size_t mapped = 0;  // 0: from operator new
  template <class T>
  void operator()(T* p) const {
    if (mapped == 0) {
      delete[] p;  // NOLINT(cppcoreguidelines-owning-memory): the unique_ptr's
    } else {
      unmap_huge(p, mapped);
    }
  }
};

}  // namespace detail

template <class T>
using PageArray = std::unique_ptr<T[], detail::ArrayDeleter>;  // NOLINT(*-avoid-c-arrays)

// n values of T, whose default value must be all zero bytes. kNoMemory (value: the MiB asked), or
// for kHuge kNoHugePages (value: errno); addr is passed on: which capacity it was.
template <class T>
Result<PageArray<T>> make_page_array(std::size_t n, Pages pages, uint32_t addr) {
  static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>);
  if (pages == Pages::kHuge && n != 0) {
    const auto m = detail::map_huge(n * sizeof(T), addr);
    if (!m) return std::unexpected(m.error());
    return PageArray<T>(::new (m->data) T[n](), detail::ArrayDeleter{m->mapped});
  }
  // Value-initialized: every page written now rather than on the hot path.
  PageArray<T> p(new (std::nothrow) T[n]());
  if (!p) {
    return std::unexpected(Error{.code = Error::Code::kNoMemory,
                                 .addr = addr,
                                 .value = static_cast<uint32_t>((n * sizeof(T)) >> 20U)});
  }
  return p;
}

}  // namespace hft

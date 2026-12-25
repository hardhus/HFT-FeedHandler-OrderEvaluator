// See alloc_count.hpp. glibc lets a program replace the whole malloc family by defining it, and
// keeps its own under the names below.
#include "alloc_count.hpp"

#include <malloc.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

// The names are glibc's; its headers' parameter names are reserved ones.
// NOLINTBEGIN(bugprone-reserved-identifier,readability-identifier-naming,readability-inconsistent-declaration-parameter-name)
extern "C" {
void* __libc_malloc(std::size_t size);
void* __libc_calloc(std::size_t n, std::size_t size);
void* __libc_realloc(void* p, std::size_t size);
void* __libc_memalign(std::size_t align, std::size_t size);
void __libc_free(void* p);
}

namespace {

// constinit: no initialization on first use, which could itself allocate.
uint64_t& calls() {
  constinit thread_local uint64_t n = 0;
  return n;
}

}  // namespace

namespace hft::hotpath {

uint64_t allocator_calls() { return calls(); }

}  // namespace hft::hotpath

extern "C" {

void* malloc(std::size_t size) noexcept {
  ++calls();
  return __libc_malloc(size);
}
void* calloc(std::size_t n, std::size_t size) noexcept {
  ++calls();
  return __libc_calloc(n, size);
}
void* realloc(void* p, std::size_t size) noexcept {
  ++calls();
  return __libc_realloc(p, size);
}
void* memalign(std::size_t align, std::size_t size) noexcept {
  ++calls();
  return __libc_memalign(align, size);
}
void* aligned_alloc(std::size_t align, std::size_t size) noexcept {
  ++calls();
  return __libc_memalign(align, size);
}
int posix_memalign(void** out, std::size_t align, std::size_t size) noexcept {
  ++calls();
  void* const p = __libc_memalign(align, size);
  if (p == nullptr) return ENOMEM;
  *out = p;
  return 0;
}
void free(void* p) noexcept {
  ++calls();
  __libc_free(p);
}
}
// NOLINTEND(bugprone-reserved-identifier,readability-identifier-naming,readability-inconsistent-declaration-parameter-name)

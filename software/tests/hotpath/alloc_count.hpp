// How often this thread has called malloc or one of its relatives, free included (audit/25 S3): the
// program's own definitions (alloc_count.cpp) replace glibc's and pass on to it, so operator new
// and the libraries' allocations count too.
#pragma once

#include <cstdint>

namespace hft::hotpath {

uint64_t allocator_calls();

}  // namespace hft::hotpath

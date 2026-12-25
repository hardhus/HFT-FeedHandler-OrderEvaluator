// hft::SpscQueue (audit/25 S1, decision 4): a bounded lock-free queue from one producer thread to
// one consumer thread. The hot path hands its log records to the log thread through it, and takes
// the management thread's commands from it. Neither call waits, allocates or makes a system call:
// a full queue refuses the value, an empty one gives none, and the caller decides what that means.
//
// Each side writes its own index (release) and reads the other's (acquire): a value is written
// before the index that shows it, and read before the index that frees its slot. Each side keeps
// the last value it saw of the other's index and reads the real one only when the queue looks full
// (or empty), so the two threads do not pull a shared cache line back and forth on every call
// (the design of rigtorp/SPSCQueue). No fences: ThreadSanitizer cannot follow them.
//
// The slots are in the object, so it is large; it can be neither copied nor moved.
#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace hft {

// The distance that keeps two threads' data apart: the cache line is 64 bytes on x86-64 and on the
// Pi 5's Cortex-A76, but x86 also fetches lines in pairs.
inline constexpr std::size_t kNoSharing = 128;

template <typename T, std::size_t kCapacity>
class SpscQueue {
  static_assert(std::is_trivially_copyable_v<T> && std::is_default_constructible_v<T>);
  static_assert(std::has_single_bit(kCapacity), "the capacity is a power of two");

 public:
  SpscQueue() = default;
  SpscQueue(const SpscQueue&) = delete;
  SpscQueue& operator=(const SpscQueue&) = delete;
  SpscQueue(SpscQueue&&) = delete;
  SpscQueue& operator=(SpscQueue&&) = delete;
  ~SpscQueue() = default;

  // The producer thread only. False if kCapacity values wait: the value is not taken.
  [[nodiscard]] bool try_push(const T& value) {
    const uint64_t tail = producer_.index.load(std::memory_order_relaxed);
    if (tail - producer_.other == kCapacity) {
      producer_.other = consumer_.index.load(std::memory_order_acquire);
      if (tail - producer_.other == kCapacity) return false;
    }
    slots_[tail % kCapacity] = value;
    producer_.index.store(tail + 1, std::memory_order_release);
    return true;
  }

  // The consumer thread only. False if the queue is empty: `value` stays as it was.
  [[nodiscard]] bool try_pop(T& value) {
    const uint64_t head = consumer_.index.load(std::memory_order_relaxed);
    if (head == consumer_.other) {
      consumer_.other = producer_.index.load(std::memory_order_acquire);
      if (head == consumer_.other) return false;
    }
    value = slots_[head % kCapacity];
    consumer_.index.store(head + 1, std::memory_order_release);
    return true;
  }

 private:
  // One side's data. 64-bit counts of the values pushed (popped) since the start: they never wrap.
  struct alignas(kNoSharing) Side {
    std::atomic<uint64_t> index{0};
    uint64_t other = 0;  // the other side's index when this side last read it
  };
  static_assert(sizeof(Side) == kNoSharing && std::atomic<uint64_t>::is_always_lock_free);

  Side producer_;
  Side consumer_;
  // T's own default values: clang-tidy looks past them at an enum without a 0.
  // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
  alignas(kNoSharing) std::array<T, kCapacity> slots_{};
};

}  // namespace hft

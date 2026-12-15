// hft::EventRing (audit/21 S2, layer 4 of audit/17 section 2): the busy-poll consumer of the event
// ring, by the core README's "Ring protocol" and "Host rules" 2 to 4.
//
// Entry k is in slot k mod N; the core stamps both ctrl bytes (63 and 127) with version | phase,
// phase = ~bit(k, log2 N): 1 on the first pass. poll() reads the two ctrl bytes with acquire loads
// (std::atomic_ref<std::byte>, decision 8) and takes the entry only when both show the expected
// phase, then copies its 128 bytes and checks them: equal ctrl bytes, version 1, ring_idx = the low
// 32 bits of k, a kind 1..6. Two lines, two checks: PCIe does not order the bytes of one write in
// host memory. The contract assumes each 64-byte line becomes visible whole (audit/21 B2: the NVMe
// phase-tag pattern; no specification states it, it cannot be checked without a board).
//
// After every update_every entries taken, poll() writes CONS_IDX = the low 32 bits of the next
// index (host rule 3): never past an entry not read, nothing written while idle.
//
// A broken check is the core's or the memory's fault, not a state to read on from: poll() keeps
// returning that error (decision 2). Hot path: no allocation, no exception, no virtual call except
// the CONS_IDX write; poll() does not call Device::poll_hook(), the polling loop does (decision
// 11). cfg_epoch is passed on unchecked: ring order does not keep it monotonic (audit/21 B5).
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "gen/event_desc.h"
#include "hft/device.hpp"
#include "hft/error.hpp"

namespace hft {

template <class T>
concept RingEntryType =
    std::same_as<T, desc::ItchEntry> || std::same_as<T, desc::ItchRawEntry> ||
    std::same_as<T, desc::GapEntry> || std::same_as<T, desc::EosEntry> ||
    std::same_as<T, desc::OrderSentEntry> || std::same_as<T, desc::RiskRejectEntry>;

// One entry, copied out of the ring.
class Entry {
 public:
  Entry() = default;
  // An entry of these bytes, unchecked: for tests and tools that hold entries outside a ring
  // (audit/23 S2); the ring makes its own.
  static Entry from_bytes(std::span<const std::byte, desc::kEntryBytes> bytes) {
    Entry e;
    std::ranges::copy(bytes, e.bytes_.begin());
    return e;
  }

  [[nodiscard]] desc::Kind kind() const { return desc::Kind{byte_at(kKindAt)}; }
  [[nodiscard]] uint8_t flags() const { return byte_at(kFlagsAt); }
  [[nodiscard]] bool overflow_before() const {
    return (flags() & desc::kFlag_overflow_before) != 0;
  }
  [[nodiscard]] uint8_t cfg_epoch() const { return byte_at(kEpochAt); }
  [[nodiscard]] uint32_t ring_idx() const { return as<desc::EosEntry>().ring_idx; }

  // The entry as its kind's struct. Not checked against kind(): the caller looks at kind() first
  // (decision 12).
  template <RingEntryType T>
  [[nodiscard]] T as() const {
    return std::bit_cast<T>(bytes_);
  }

  [[nodiscard]] std::span<const std::byte, desc::kEntryBytes> bytes() const { return bytes_; }

 private:
  friend class EventRing;
  // Common fields: the same offset in every kind.
  static constexpr std::size_t kKindAt = offsetof(desc::EosEntry, kind);
  static constexpr std::size_t kFlagsAt = offsetof(desc::EosEntry, flags);
  static constexpr std::size_t kEpochAt = offsetof(desc::EosEntry, cfg_epoch);

  [[nodiscard]] uint8_t byte_at(std::size_t i) const { return std::to_integer<uint8_t>(bytes_[i]); }

  alignas(desc::kEntryBytes) std::array<std::byte, desc::kEntryBytes> bytes_{};
};

// Counts of one ring run (decision 5); restart() zeroes them.
struct RingStats {
  uint64_t entries = 0;
  uint64_t overflow_before = 0;       // entries with the flag: one or more losses before each
  std::array<uint64_t, 6> by_kind{};  // by_kind[kind - 1]

  [[nodiscard]] uint64_t count(desc::Kind k) const {
    return by_kind.at(static_cast<std::size_t>(k) - 1);
  }
};

struct EventRingOptions {
  uint32_t update_every = 0;  // CONS_IDX after this many entries, 1..N; 0: N/4 (decision 4)
  uint64_t start =
      0;  // the first index; 0 after an enable, other values for tests only (decision 6)
};

class EventRing {
 public:
  // The ring of 2^size_log2 entries in dev.event_ring_memory(), which must be exactly
  // 128 << size_log2 bytes, 128-byte aligned (kBadConfig at RING_SIZE_LOG2 or RING_BASE_LO);
  // update_every outside 0..N is kBadConfig at CONS_IDX (decision 9). The device outlives the ring.
  static Result<EventRing> create(Device& dev, unsigned size_log2, EventRingOptions options = {});

  // One consumer per ring: a copy would read and acknowledge the same entries a second time.
  EventRing(const EventRing&) = delete;
  EventRing& operator=(const EventRing&) = delete;
  EventRing(EventRing&&) noexcept = default;
  EventRing& operator=(EventRing&&) noexcept = default;
  ~EventRing() = default;

  // true and the entry in out when the next one is in memory whole; false when it is not yet (out
  // untouched); the error of a broken check, then the same error on every later call (decision 2;
  // addr = the low 32 bits of the entry's index, value = what was read).
  Result<bool> poll(Entry& out);

  // After every Driver::load(), which zeroed the memory and enabled the ring at entry 0: index 0,
  // nothing pending for CONS_IDX, the error and the counts forgotten (decision 14). A consumer that
  // keeps its old index waits on zeroed slots forever, without an error (audit/21 B3).
  void restart() {
    idx_ = 0;
    pending_ = 0;
    error_.reset();
    stats_ = {};
  }

  [[nodiscard]] uint64_t index() const { return idx_; }  // the next entry
  [[nodiscard]] uint32_t update_every() const { return update_every_; }
  [[nodiscard]] const RingStats& stats() const { return stats_; }

  // Slow path (audit/22 R5): whether poll() would take the next entry now (both ctrl bytes in its
  // phase; a slot with one line written is not), without taking it; and the error poll() keeps.
  // OrderGateway::after_reset() asks both: the ring must be read to its end, with no error.
  [[nodiscard]] bool next_ready() const;
  [[nodiscard]] const std::optional<Error>& error() const { return error_; }

 private:
  static_assert(std::atomic_ref<std::byte>::is_always_lock_free);
  static_assert(std::atomic_ref<std::byte>::required_alignment == 1);

  EventRing(Device& dev, std::span<std::byte> memory, unsigned size_log2, uint32_t update_every,
            uint64_t start)
      : dev_(&dev),
        memory_(memory),
        size_log2_(size_log2),
        update_every_(update_every),
        idx_(start) {}
  Result<bool> fail(Error::Code code, uint32_t value);
  // Entry idx_'s slot, and the phase its ctrl bytes show once it is written.
  [[nodiscard]] std::byte* slot() const;
  [[nodiscard]] uint8_t phase() const;

  Device* dev_;
  std::span<std::byte> memory_;
  unsigned size_log2_;
  uint32_t update_every_;
  uint64_t idx_;
  uint32_t pending_ = 0;  // entries taken since the last CONS_IDX write (decision 10)
  std::optional<Error> error_;
  RingStats stats_;
};

}  // namespace hft

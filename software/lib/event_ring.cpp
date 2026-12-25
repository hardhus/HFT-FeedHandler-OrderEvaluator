// hft::EventRing: see hft/event_ring.hpp.
#include "hft/event_ring.hpp"

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <span>

#include "gen/event_desc.h"
#include "hft/config.hpp"
#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/error.hpp"

namespace hft {

namespace {

constexpr std::size_t kCtrl0 = offsetof(desc::EosEntry, ctrl0);
constexpr std::size_t kCtrl1 = offsetof(desc::EosEntry, ctrl1);
constexpr uint8_t kKindLast = static_cast<uint8_t>(desc::Kind::RISK_REJECT);

uint8_t load_acquire(std::byte& b) {
  return std::to_integer<uint8_t>(std::atomic_ref<std::byte>(b).load(std::memory_order_acquire));
}

Result<EventRing> refuse(uint32_t addr, uint32_t value) {
  return std::unexpected(Error{.code = Error::Code::kBadConfig, .addr = addr, .value = value});
}

}  // namespace

Result<EventRing> EventRing::create(Device& dev, unsigned size_log2, EventRingOptions options) {
  if (size_log2 < kRingLog2Min || size_log2 > kRingLog2Max)
    return refuse(csr::kRingSizeLog2.addr(), size_log2);
  const std::span<std::byte> memory = dev.event_ring_memory();
  if (memory.size() != desc::kEntryBytes << size_log2)
    return refuse(csr::kRingSizeLog2.addr(), size_log2);
  const auto at = std::bit_cast<std::uintptr_t>(memory.data());
  if (at % desc::kEntryBytes != 0)
    return refuse(csr::kRingBaseLo.addr(), static_cast<uint32_t>(at));
  const uint32_t n = 1U << size_log2;
  const uint32_t every = options.update_every == 0 ? n / 4 : options.update_every;
  if (every > n) return refuse(csr::kConsIdx.addr(), options.update_every);
  return EventRing(dev, memory, size_log2, every, options.start);
}

Result<bool> EventRing::fail(Error::Code code, uint32_t value) {
  error_ = Error{.code = code, .addr = static_cast<uint32_t>(idx_), .value = value};
  return std::unexpected(*error_);
}

std::byte* EventRing::slot() const {
  const std::size_t n = idx_ & ((uint64_t{1} << size_log2_) - 1);
  return memory_.data() + (n * desc::kEntryBytes);
}

uint8_t EventRing::phase() const { return ((idx_ >> size_log2_) & 1U) == 0 ? desc::kCtrlPhase : 0; }

bool EventRing::next_ready() const {
  std::byte* const entry = slot();
  const uint8_t want = phase();
  return (load_acquire(entry[kCtrl0]) & desc::kCtrlPhase) == want &&
         (load_acquire(entry[kCtrl1]) & desc::kCtrlPhase) == want;
}

Result<bool> EventRing::poll(Entry& out) {
  if (error_) return std::unexpected(*error_);
  std::byte* const entry = slot();
  const uint8_t want = phase();
  const uint8_t ctrl0 = load_acquire(entry[kCtrl0]);
  if ((ctrl0 & desc::kCtrlPhase) != want) return false;
  const uint8_t ctrl1 = load_acquire(entry[kCtrl1]);
  if ((ctrl1 & desc::kCtrlPhase) != want) return false;
  // Both lines are in, and the copy stays after the acquire loads
  // (tests/thread/event_ring_test.cpp): the core writes this slot again only after CONS_IDX has
  // passed it.
  std::memcpy(out.bytes_.data(), entry, desc::kEntryBytes);
  if (ctrl0 != ctrl1)
    return fail(Error::Code::kRingCtrlMismatch, (uint32_t{ctrl0} << 8U) | uint32_t{ctrl1});
  if ((ctrl0 & desc::kCtrlVersionMask) != desc::kVersion)
    return fail(Error::Code::kRingVersion, ctrl0);
  if (out.ring_idx() != static_cast<uint32_t>(idx_))
    return fail(Error::Code::kRingIdx, out.ring_idx());
  const uint8_t kind = out.byte_at(Entry::kKindAt);
  if (kind < 1 || kind > kKindLast) return fail(Error::Code::kRingKind, kind);

  ++idx_;
  ++stats_.entries;
  ++stats_.by_kind[kind - 1];
  if (out.overflow_before()) ++stats_.overflow_before;
  if (++pending_ == update_every_) {
    pending_ = 0;
    csr::write(*dev_, csr::kConsIdx, static_cast<uint32_t>(idx_));
  }
  return true;
}

}  // namespace hft

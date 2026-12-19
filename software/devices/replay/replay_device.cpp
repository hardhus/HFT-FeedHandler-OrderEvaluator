// hft::ReplayDevice: see replay_device.hpp.
#include "replay_device.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <format>
#include <ios>
#include <string>
#include <utility>
#include <variant>

#include "gen/event_desc.h"
#include "gen/hft_csr.h"
#include "hft/csr.hpp"
#include "hft/error.hpp"
#include "hft/ring_region.hpp"
#include "replay_script.hpp"

namespace hft {

namespace {

using replay::CsrRead;
using replay::CsrWrite;
using replay::Entry;
using replay::RingWrite;

constexpr std::size_t kBlock = 4096;  // ring_file entries per read (512 KiB)

constexpr uint32_t kConsIdx = offsetof(hft_csr_t, RING.CONS_IDX);
constexpr std::size_t kLine = desc::kLineBytes;
constexpr std::size_t kRingIdx = offsetof(desc::EosEntry, ring_idx);  // the same in every kind
constexpr std::array<std::size_t, 2> kCtrl = {offsetof(desc::EosEntry, ctrl0),
                                              offsetof(desc::EosEntry, ctrl1)};

std::string describe(const replay::Step& s) {
  std::string what = "ring";
  if (const auto* w = std::get_if<CsrWrite>(&s.action))
    what = std::format("csr_w {:#x} {:#x}", w->addr, w->value);
  if (const auto* r = std::get_if<CsrRead>(&s.action)) what = std::format("csr_r {:#x}", r->addr);
  return std::format("{} (line {})", what, s.line);
}

}  // namespace

ReplayDevice::ReplayDevice(replay::Script script, unsigned pace)
    : script_(std::move(script)),
      pace_(pace),
      log2_entries_(
          static_cast<std::size_t>(std::countr_zero(script_.ring_bytes / replay::kEntryBytes))) {
  if (pace_ < 1) throw replay::Error("pace must be at least 1");
  if ((replay::kEntryBytes << log2_entries_) != script_.ring_bytes) {
    throw replay::Error(
        std::format("ring memory of {} bytes is not 128 << size_log2", script_.ring_bytes));
  }
  auto region = RingRegion::create(static_cast<unsigned>(log2_entries_));
  if (!region) throw replay::Error("ring memory: " + to_string(region.error()));
  region_ = std::move(*region);
  memory_ = region_.bytes();
  std::ranges::fill(memory_, kStale);
  if (const auto& f = script_.ring_file) {
    file_.open(f->path, std::ios::binary);
    if (!file_)
      throw replay::Error(
          std::format("ring_file {} (line {}): cannot open", f->path.string(), f->line));
  }
}

void ReplayDevice::fail(const std::string& what) { throw replay::Error(what); }

const replay::Step* ReplayDevice::next() const {
  return cursor_ < script_.steps.size() ? &script_.steps[cursor_] : nullptr;
}

std::string ReplayDevice::rest() const {
  const auto& f = script_.ring_file;
  if (!f || file_taken_ == f->count) return "none (the end)";
  return std::format("ring_file entry {} of {} (line {})", file_taken_, f->count, f->line);
}

const Entry* ReplayDevice::file_entry() {
  const auto& f = script_.ring_file;
  if (!f || file_taken_ == f->count) return nullptr;
  if (block_pos_ == block_.size()) {
    const auto n = static_cast<std::size_t>(std::min<uint64_t>(kBlock, f->count - file_taken_));
    block_.resize(n);
    const auto bytes = static_cast<std::streamsize>(n * replay::kEntryBytes);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): istream reads chars
    file_.read(reinterpret_cast<char*>(block_.data()), bytes);
    if (file_.gcount() != bytes) {
      fail(std::format(
          "ring_file {} (line {}) ends before entry {} of {}", f->path.string(), f->line,
          file_taken_ + (static_cast<uint64_t>(file_.gcount()) / replay::kEntryBytes), f->count));
    }
    for (std::size_t i = 0; i < n; ++i) {
      try {
        replay::check_unstamped(block_[i]);
      } catch (const std::exception& e) {
        fail(std::format("ring_file {} (line {}) entry {}: {}", f->path.string(), f->line,
                         file_taken_ + i, e.what()));
      }
    }
    block_pos_ = 0;
  }
  return &block_[block_pos_];
}

bool ReplayDevice::full() const {
  // Unsigned, so modulo 2^32 as in the ring contract.
  return static_cast<uint32_t>(written_) - cons_ >= (uint32_t{1} << log2_entries_);
}

void ReplayDevice::csr_write32(uint32_t addr, uint32_t value) {
  if (addr == kConsIdx) {
    // 32-bit counts compared by difference (unsigned, so modulo 2^32): forward by at most the
    // entries not yet freed.
    const auto w = static_cast<uint32_t>(written_);
    if (value - cons_ > w - cons_) {
      fail(std::format("CONS_IDX {} moves back or past the {} entries written (was {})", value,
                       written_, cons_));
    }
    cons_ = value;
    return;
  }
  const replay::Step* s = next();
  const auto* want = s ? std::get_if<CsrWrite>(&s->action) : nullptr;
  if (!want || want->addr != addr || want->value != value) {
    fail(std::format("csr_w {:#x} {:#x}, but the next step is {}", addr, value,
                     s ? describe(*s) : rest()));
  }
  if (replay::is_ring_enable(addr, value)) {
    const auto it = std::ranges::find_if(memory_, [](std::byte b) { return b != std::byte{0}; });
    if (it != memory_.end()) {
      fail(std::format("RING_CTRL enable with the ring not zeroed: byte {} is {:#x} (line {})",
                       it - memory_.begin(), static_cast<unsigned>(*it), s->line));
    }
  }
  ++cursor_;
}

uint32_t ReplayDevice::csr_read32(uint32_t addr) {
  const replay::Step* s = next();
  const auto* want = s ? std::get_if<CsrRead>(&s->action) : nullptr;
  if (!want || want->addr != addr) {
    fail(std::format("csr_r {:#x}, but the next step is {}", addr, s ? describe(*s) : rest()));
  }
  ++cursor_;
  return want->value;
}

Entry ReplayDevice::stamped(const Entry& entry) const {
  Entry e = entry;
  const auto idx = static_cast<uint32_t>(written_);
  // Little-endian: event_desc.h checks the host.
  std::memcpy(e.data() + kRingIdx, &idx, sizeof idx);
  auto ctrl = std::byte{desc::kVersion};
  if (((written_ >> log2_entries_) & 1) == 0) ctrl |= std::byte{desc::kCtrlPhase};  // first pass
  for (const std::size_t c : kCtrl) e[c] = ctrl;
  return e;
}

void ReplayDevice::write_line(const Entry& entry, std::size_t line) {
  const auto slot = static_cast<std::size_t>(written_ & ((uint64_t{1} << log2_entries_) - 1));
  std::memcpy(memory_.data() + (slot * replay::kEntryBytes) + (line * kLine),
              entry.data() + (line * kLine), kLine);
}

void ReplayDevice::poll_hook() {
  for (unsigned n = 0; n < pace_;) {
    const replay::Step* s = next();
    if (!s) {  // the steps played: the ring_file's entries, whole
      const Entry* e = file_entry();
      if (!e || full()) return;
      pending_ = stamped(*e);
      write_line(pending_, 0);
      write_line(pending_, 1);
      ++written_;
      ++block_pos_;
      ++file_taken_;
      ++n;
      continue;
    }
    const auto* ring = std::get_if<RingWrite>(&s->action);
    if (!ring) return;  // a CSR step the host has to take first
    if (half_written_) {
      write_line(pending_, ring->torn == RingWrite::Torn::kLine0First ? 1 : 0);
      half_written_ = false;
    } else {
      if (full()) return;  // waits for CONS_IDX, as event_ring_writer does
      pending_ = stamped(ring->entry);
      if (ring->torn != RingWrite::Torn::kNone) {
        write_line(pending_, ring->torn == RingWrite::Torn::kLine0First ? 0 : 1);
        half_written_ = true;
        return;  // the other line on the next call, whatever the pace
      }
      write_line(pending_, 0);
      write_line(pending_, 1);
    }
    ++written_;
    ++cursor_;
    ++n;
  }
}

void ReplayDevice::verify_done() {
  if (const replay::Step* s = next()) {
    fail("the script was not played to its end: the next step is " + describe(*s) +
         (half_written_ ? ", half written" : ""));
  }
  const auto& f = script_.ring_file;
  if (!f) return;
  if (file_taken_ != f->count) fail("the script was not played to its end: the next is " + rest());
  if (file_.peek() != std::ifstream::traits_type::eof()) {
    fail(std::format("ring_file {} (line {}) holds more than its {} entries", f->path.string(),
                     f->line, f->count));
  }
}

void replay::open_ring(ReplayDevice& dev, const Script& script) {
  std::ranges::fill(dev.event_ring_memory(), std::byte{0});
  csr::write(dev, csr::kConsIdx, 0);
  for (const auto& step : script.steps) {
    if (std::holds_alternative<RingWrite>(step.action)) break;
    if (const auto* w = std::get_if<CsrWrite>(&step.action)) {
      dev.csr_write32(w->addr, w->value);
    } else if (const auto* r = std::get_if<CsrRead>(&step.action)) {
      if (const uint32_t got = dev.csr_read32(r->addr); got != r->value) {
        throw Error(std::format("csr_r {:#x} (line {}) gave {:#x}, not {:#x}", r->addr, step.line,
                                got, r->value));
      }
    }
  }
}

}  // namespace hft

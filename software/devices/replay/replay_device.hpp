// hft::ReplayDevice (audit/17 section 5 level 2, audit/19 S4): the FPGA as a script, with no
// simulator. It plays a Script (replay_script.hpp) step by step with one cursor:
//
// - Ring entries are written by poll_hook, at most `pace` entries per call, as event_ring_writer
//   writes them: entry k to slot k mod N, ring_idx = k and both ctrl bytes = version | phase,
//   phase = ~bit(k, log2 N). The device waits while the ring is full (k - CONS_IDX = N), as the
//   writer does. A torn entry shows one line on one call and the other on the next call; the call
//   that writes the first line writes nothing else.
// - CSR writes must be the script's next step, address and value; reads are answered with the
//   script's value. Only CONS_IDX is free: the host writes it at its own pace. It may not move
//   back or past the entries written whole (32-bit counts compared by difference, as in the ring
//   contract). This is stricter than host rule 3 ("never past PROD_IDX", which counts bursts
//   started): a torn entry does not count until its second line is in memory, so a host that
//   takes a half-written entry is caught.
// - A ring_file's entries follow the last step, read from the file in blocks as they are written
//   (never all in memory) and stamped the same way; each is checked unstamped as it is read.
// - Every mismatch throws hft::replay::Error at once, naming the script line. verify_done()
//   checks that the script was played to its end, the ring_file's last entry included and nothing
//   after it in the file; the destructor does not check (a destructor must not throw).
//
// The memory is a RingRegion (page aligned, as on a board). Host rule 1 (zero the ring before the
// enable): it starts filled with kStale, every byte a
// first-pass ctrl (version 1, phase 1), so a ring the host did not zero holds entries that look
// valid. The RING_CTRL enable write throws unless the whole memory is zero.
//
// One ring run only: there is no disable, re-enable or enable_err (the script reader allows one
// enable); those are the register model's paths, tested with MockDevice (C1) and SimDevice.
// Test-side code: exceptions (audit/19 B3).
#pragma once

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "gen/event_desc.h"
#include "hft/device.hpp"
#include "hft/ring_region.hpp"
#include "replay_script.hpp"

namespace hft {

namespace replay {
struct Error : std::runtime_error {
  using std::runtime_error::runtime_error;
};
}  // namespace replay

class ReplayDevice final : public Device {
 public:
  // The memory's first content, until the host zeroes it.
  static constexpr std::byte kStale{desc::kVersion | desc::kCtrlPhase};

  // pace: the most entries poll_hook writes per call, at least 1.
  explicit ReplayDevice(replay::Script script, unsigned pace = 1);

  void csr_write32(uint32_t addr, uint32_t value) override;
  uint32_t csr_read32(uint32_t addr) override;
  std::span<std::byte> event_ring_memory() override { return memory_; }
  [[nodiscard]] uint64_t ring_iova() const override { return script_.ring_iova; }
  void poll_hook() override;

  // Throws unless every step was played (no entry left half written).
  // Not const: it looks past the ring_file's last entry.
  void verify_done();

  // Entries in memory whole; the last CONS_IDX written.
  [[nodiscard]] uint64_t written() const { return written_; }
  [[nodiscard]] uint32_t cons_idx() const { return cons_; }

 private:
  [[noreturn]] static void fail(const std::string& what);
  [[nodiscard]] const replay::Step* next() const;
  // What the host sees next after the steps: the ring_file's next entry, or the end.
  [[nodiscard]] std::string rest() const;
  // The ring_file's next entry (nullptr after its last), read in blocks.
  const replay::Entry* file_entry();
  [[nodiscard]] bool full() const;
  void write_line(const replay::Entry& entry, std::size_t line);
  [[nodiscard]] replay::Entry stamped(const replay::Entry& entry) const;

  replay::Script script_;
  unsigned pace_;
  RingRegion region_;
  std::span<std::byte> memory_;  // region_'s bytes
  std::size_t log2_entries_;
  std::size_t cursor_ = 0;     // the next step
  uint64_t written_ = 0;       // entries in memory whole (the producer index of the next one)
  uint32_t cons_ = 0;          // CONS_IDX
  bool half_written_ = false;  // the cursor's torn entry has its first line in memory
  replay::Entry pending_{};    // that entry, stamped
  std::ifstream file_;         // the ring_file
  uint64_t file_taken_ = 0;    // its entries written
  std::vector<replay::Entry> block_;
  std::size_t block_pos_ = 0;  // the next entry in block_
};

namespace replay {
// The host's side of a script's start, for the tests that play one through EventRing: the ring
// memory zeroed and CONS_IDX 0 (host rule 1, before the enable), then the script's CSR steps up to
// its first ring entry (or their end, when the entries come from a ring_file). A read that does
// not give the script's value throws Error.
void open_ring(ReplayDevice& dev, const Script& script);
}  // namespace replay

}  // namespace hft

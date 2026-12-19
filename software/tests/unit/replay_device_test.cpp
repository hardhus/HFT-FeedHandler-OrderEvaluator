// hft::replay::read_script and hft::ReplayDevice on small hand scripts (audit/19 S4): the reader's
// rules, the device's CSR order, the zeroed ring at the enable, CONS_IDX, flow control, pace and
// torn entries, ring_file. Stamping against the Python ring model is in tests/replay/ (the
// generated scenario); here an entry's bytes are compared only with the device's own output.
#include "replay_device.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
#include <span>
#include <sstream>
#include <string>

#include "gen/event_desc.h"
#include "gen/hft_csr.h"
#include "replay_script.hpp"
#include "vectors.hpp"

namespace hft {
namespace {

using replay::Entry;
using replay::kEntryBytes;

constexpr uint32_t kConsIdx = offsetof(hft_csr_t, RING.CONS_IDX);
constexpr std::size_t kLine = desc::kLineBytes;
constexpr std::size_t kCtrl0 = offsetof(desc::EosEntry, ctrl0);
constexpr std::size_t kCtrl1 = offsetof(desc::EosEntry, ctrl1);
constexpr std::size_t kRingIdx = offsetof(desc::EosEntry, ring_idx);
constexpr uint32_t kRingCtrl = offsetof(hft_csr_t, RING.RING_CTRL);
// A ring of 16 entries, and the RING_CTRL enable that comes before any ring entry. Functions, not
// static strings: a static's constructor could throw where no test can catch it. std::string, not
// string_view: every use joins them with operator+, which string_view does not have.
// NOLINTBEGIN(modernize-use-string-view)
std::string memory_line() { return "memory 100000 800\n"; }
std::string enable_line() { return "csr_w 800 1\n"; }
// NOLINTEND(modernize-use-string-view)

// An unstamped entry: kind byte and a marker byte in each line, so lines are told apart.
std::string entry_hex(uint8_t marker) {
  std::string e(2 * kEntryBytes, '0');
  const auto put = [&](std::size_t ofs, uint8_t v) {
    static const char* d = "0123456789abcdef";
    e[2 * ofs] = d[v / 16];
    e[(2 * ofs) + 1] = d[v % 16];
  };
  put(20, 3);          // kind GAP
  put(0, marker);      // line 0
  put(kLine, marker);  // line 1
  return e;
}

replay::Script script(const std::string& body) {
  std::istringstream in(memory_line() + body + "end\n");
  return replay::read_script(in);
}

std::string error_of(const std::string& text) {
  std::istringstream in(text);
  try {
    replay::read_script(in);
  } catch (const vectors::Error& e) {
    return e.what();
  }
  return "no error";
}

std::span<const std::byte> slot(ReplayDevice& dev, std::size_t k) {
  return dev.event_ring_memory().subspan(k * kEntryBytes, kEntryBytes);
}

bool all_zero(std::span<const std::byte> s) {
  return std::ranges::all_of(s, [](std::byte b) { return b == std::byte{0}; });
}

// The host's ring bring-up (host rule 1): zero the memory, then the script's enable step.
void enable(ReplayDevice& dev) {
  std::ranges::fill(dev.event_ring_memory(), std::byte{0});
  dev.csr_write32(kRingCtrl, 1);
}

// ---- the reader

TEST(ReadScript, ChecksTheRingMemoryLine) {
  EXPECT_EQ(error_of("memory 100800 800\nend\n"), "line 1 (memory): the ring is not 4 KiB aligned");
  // 8 entries, 17, 0, 2^21, and a size that is not whole entries
  for (const char* bytes : {"400", "880", "0", "10000000", "840"}) {
    EXPECT_EQ(error_of(std::string("memory 0 ") + bytes + "\nend\n"),
              "line 1 (memory): the ring must be 2^4 to 2^20 entries of 128 bytes")
        << bytes;
  }
  EXPECT_EQ(script("").ring_bytes, 0x800U);
  std::istringstream largest("memory 0 8000000\nend\n");  // 2^20 entries
  EXPECT_EQ(replay::read_script(largest).ring_bytes, std::size_t{1} << 27);
}

TEST(ReadScript, RejectsMisplacedAndMissingLines) {
  EXPECT_EQ(error_of("csr_w 0 0\nend\n"), "line 1 (csr_w): the first line must be memory");
  EXPECT_EQ(error_of(memory_line() + "memory 0 800\nend\n"),
            "line 2 (memory): memory only as the first line");
  EXPECT_EQ(error_of(memory_line()), "no end line");
  EXPECT_EQ(error_of(memory_line() + "end\ncsr_w 0 0\n"), "line 3 (csr_w): a line after end");
  EXPECT_EQ(error_of(memory_line() + "\n# x\nfoo\nend\n"), "line 4 (foo): unknown command");
}

TEST(ReadScript, ReadsCsrSteps) {
  const auto s = script("csr_w 804 ffffffff\ncsr_r 818 7\n");
  ASSERT_EQ(s.steps.size(), 2U);
  const auto& w = std::get<replay::CsrWrite>(s.steps[0].action);
  EXPECT_EQ(w.addr, 0x804U);
  EXPECT_EQ(w.value, 0xFFFFFFFFU);
  EXPECT_EQ(s.steps[0].line, 2U);
  EXPECT_EQ(std::get<replay::CsrRead>(s.steps[1].action).value, 7U);
  EXPECT_EQ(error_of(memory_line() + "csr_w 804 100000000\nend\n"),
            "line 2 (csr_w): '100000000' wider than 32 bits");
  EXPECT_EQ(error_of(memory_line() + "csr_r 818\nend\n"),
            "line 2 (csr_r): csr_r takes 2 arguments");
}

TEST(ReadScript, ReadsRingStepsAndTheirTornLine) {
  const auto s =
      script(enable_line() + "ring " + entry_hex(1) + "\nring " + entry_hex(2) + " torn 0\nring " +
             entry_hex(3) + " torn 1\nexpect_ring " + entry_hex(4) + "\n");
  ASSERT_EQ(s.steps.size(), 4U);
  EXPECT_EQ(std::get<replay::RingWrite>(s.steps[1].action).torn, replay::RingWrite::Torn::kNone);
  EXPECT_EQ(std::get<replay::RingWrite>(s.steps[2].action).torn,
            replay::RingWrite::Torn::kLine0First);
  EXPECT_EQ(std::get<replay::RingWrite>(s.steps[3].action).torn,
            replay::RingWrite::Torn::kLine1First);
  EXPECT_EQ(std::get<replay::RingWrite>(s.steps[3].action).entry[0], std::byte{3});
  ASSERT_EQ(s.expect_ring.size(), 1U);  // tests only: not a step
  EXPECT_EQ(s.expect_ring[0][0], std::byte{4});
  for (const char* tail : {" torn 2", " torn", " tear 0", " torn 0 x"}) {
    EXPECT_EQ(error_of(memory_line() + enable_line() + "ring " + entry_hex(1) + tail + "\nend\n"),
              "line 3 (ring): ring takes <entry> [torn <0|1>]")
        << tail;
  }
  EXPECT_EQ(error_of(memory_line() + enable_line() + "ring 00\nend\n"),
            "line 3 (ring): an entry is 128 bytes, not 1");
}

TEST(ReadScript, RejectsAStampedRingEntry) {
  for (const std::size_t ofs : {kCtrl0, kCtrl1, kRingIdx, kRingIdx + 3}) {
    std::string e = entry_hex(1);
    e[(2 * ofs) + 1] = '1';
    std::string text = memory_line() + enable_line();
    text += "ring " + e + "\nend\n";
    EXPECT_EQ(error_of(text),
              "line 3 (ring): a ring entry must be unstamped (ring_idx and ctrl bytes 0)")
        << ofs;
  }
}

TEST(ReadScript, AllowsOneRingRunEnabledBeforeItsEntries) {
  const std::string ring = "ring " + entry_hex(1) + "\n";
  EXPECT_EQ(error_of(memory_line() + ring + "end\n"),
            "line 2 (ring): a ring entry before the RING_CTRL enable");
  EXPECT_EQ(error_of(memory_line() + "csr_w 800 0\n" + ring + "end\n"),
            "line 3 (ring): a ring entry before the RING_CTRL enable")
      << "a write of 0 is a disable";
  EXPECT_EQ(error_of(memory_line() + enable_line() + ring + "csr_w 800 0\ncsr_w 800 3\nend\n"),
            "line 5 (csr_w): a second ring enable (one ring run per script)")
      << "any value with the enable bit";
  // A disable at the end is a step.
  EXPECT_EQ(script(enable_line() + ring + "csr_w 800 0\n").steps.size(), 3U);
  EXPECT_EQ(script("csr_w 804 1\n").steps.size(), 1U);  // no ring: no enable needed
}

// ---- the device: CSR steps

TEST(ReplayDevice, TakesCsrStepsInOrderAndAnswersReads) {
  ReplayDevice dev(script("csr_w 804 1\ncsr_r 818 5\ncsr_w 800 1\n"));
  EXPECT_EQ(dev.ring_iova(), 0x100000U);
  EXPECT_EQ(dev.event_ring_memory().size(), 0x800U);
  EXPECT_THROW(dev.verify_done(), replay::Error);
  dev.csr_write32(0x804, 1);
  EXPECT_EQ(dev.csr_read32(0x818), 5U);
  enable(dev);
  dev.verify_done();
  try {
    dev.csr_write32(0x800, 1);
    FAIL() << "a write after the end";
  } catch (const replay::Error& e) {
    EXPECT_STREQ(e.what(), "csr_w 0x800 0x1, but the next step is none (the end)");
  }
  EXPECT_THROW(dev.csr_read32(0x818), replay::Error);
}

TEST(ReplayDevice, RejectsACsrWriteThatIsNotTheNextStep) {
  ReplayDevice dev(script("csr_w 804 1\ncsr_r 818 5\n"));
  try {
    dev.csr_write32(0x804, 2);
    FAIL() << "a wrong value";
  } catch (const replay::Error& e) {
    EXPECT_STREQ(e.what(), "csr_w 0x804 0x2, but the next step is csr_w 0x804 0x1 (line 2)");
  }
  EXPECT_THROW(dev.csr_write32(0x808, 1), replay::Error);  // wrong address
  EXPECT_THROW(dev.csr_read32(0x818), replay::Error);      // a read before the write
  dev.csr_write32(0x804, 1);
  EXPECT_THROW(dev.csr_write32(0x804, 1), replay::Error);  // a write where a read is next
  try {
    dev.csr_read32(0x81c);
    FAIL() << "a read of another address";
  } catch (const replay::Error& e) {
    EXPECT_STREQ(e.what(), "csr_r 0x81c, but the next step is csr_r 0x818 (line 3)");
  }
}

TEST(ReplayDevice, AHostAccessMayNotPassARingEntry) {
  ReplayDevice dev(script(enable_line() + "ring " + entry_hex(1) + "\ncsr_w 800 0\n"));
  enable(dev);
  try {
    dev.csr_write32(0x800, 0);
    FAIL() << "a write before the entry";
  } catch (const replay::Error& e) {
    EXPECT_STREQ(e.what(), "csr_w 0x800 0x0, but the next step is ring (line 3)");
  }
  dev.poll_hook();
  dev.csr_write32(0x800, 0);
  dev.verify_done();
}

TEST(ReplayDevice, RingEntriesWaitForTheHostsCsrStep) {
  ReplayDevice dev(script(enable_line() + "ring " + entry_hex(1) + "\n"), 4);
  dev.poll_hook();
  EXPECT_EQ(dev.written(), 0U);
  enable(dev);
  dev.poll_hook();
  EXPECT_EQ(dev.written(), 1U);
}

// ---- the device: host rule 1, the ring zeroed before the enable

TEST(ReplayDevice, StartsWithStaleEntriesThatLookValid) {
  ReplayDevice dev(script(""));
  EXPECT_EQ(ReplayDevice::kStale, std::byte{0x81});
  EXPECT_TRUE(std::ranges::all_of(dev.event_ring_memory(),
                                  [](std::byte b) { return b == ReplayDevice::kStale; }));
  const auto s = slot(dev, 0);
  EXPECT_EQ(s[kCtrl0] & std::byte{desc::kCtrlPhase}, std::byte{desc::kCtrlPhase})
      << "first-pass phase";
  EXPECT_EQ(s[kCtrl1] & std::byte{desc::kCtrlVersionMask}, std::byte{desc::kVersion});
}

TEST(ReplayDevice, TheEnableNeedsTheWholeRingZeroed) {
  ReplayDevice dev(script("csr_w 804 0\n" + enable_line() + "ring " + entry_hex(1) + "\n"));
  dev.csr_write32(0x804, 0);
  try {
    dev.csr_write32(kRingCtrl, 1);
    FAIL() << "an enable with the ring not zeroed";
  } catch (const replay::Error& e) {
    EXPECT_STREQ(e.what(), "RING_CTRL enable with the ring not zeroed: byte 0 is 0x81 (line 3)");
  }
  const auto mem = dev.event_ring_memory();
  std::ranges::fill(mem, std::byte{0});
  for (const std::size_t left :
       {mem.size() - 1, std::size_t{kCtrl1}, mem.size() / 2}) {  // one byte left
    mem[left] = ReplayDevice::kStale;
    EXPECT_THROW(dev.csr_write32(kRingCtrl, 1), replay::Error) << left;
    mem[left] = std::byte{0};
  }
  dev.csr_write32(kRingCtrl, 1);
  dev.poll_hook();
  EXPECT_EQ(dev.written(), 1U);
  dev.verify_done();
}

TEST(ReplayDevice, ADisableNeedsNoZeroedRing) {
  ReplayDevice dev(script("csr_w 800 0\n"));
  dev.csr_write32(kRingCtrl, 0);  // the memory still stale
  dev.verify_done();
}

// ---- the device: CONS_IDX and flow control

std::string entries(int n, const char* torn_of_last = nullptr) {
  std::string s;
  for (int i = 0; i < n; ++i) {
    s += "ring " + entry_hex(static_cast<uint8_t>(i + 1));
    if (torn_of_last && i == n - 1) s += std::string(" torn ") + torn_of_last;
    s += '\n';
  }
  return s;
}

TEST(ReplayDevice, ConsIdxIsFreeButMayNotMoveBackOrPastTheEntriesWritten) {
  ReplayDevice dev(script(enable_line() + entries(3)), 3);
  dev.csr_write32(kConsIdx, 0);  // the host's 0 before the enable
  enable(dev);
  try {
    dev.csr_write32(kConsIdx, 1);
    FAIL() << "CONS_IDX past the entries written";
  } catch (const replay::Error& e) {
    EXPECT_STREQ(e.what(), "CONS_IDX 1 moves back or past the 0 entries written (was 0)");
  }
  dev.poll_hook();
  ASSERT_EQ(dev.written(), 3U);
  dev.csr_write32(kConsIdx, 2);
  dev.csr_write32(kConsIdx, 2);                               // the same value again
  EXPECT_THROW(dev.csr_write32(kConsIdx, 1), replay::Error);  // back
  EXPECT_THROW(dev.csr_write32(kConsIdx, 4), replay::Error);  // past
  // Back by one, which is far ahead as an unsigned difference.
  EXPECT_THROW(dev.csr_write32(kConsIdx, 0xFFFF'FFFF), replay::Error);
  dev.csr_write32(kConsIdx, 3);
  EXPECT_EQ(dev.cons_idx(), 3U);
  dev.verify_done();  // CONS_IDX writes take no step
}

TEST(ReplayDevice, AFullRingWaitsForConsIdx) {
  ReplayDevice dev(script(enable_line() + entries(18)), 32);
  enable(dev);
  dev.poll_hook();
  EXPECT_EQ(dev.written(), 16U);  // N: full
  dev.poll_hook();
  EXPECT_EQ(dev.written(), 16U);
  const Entry first = [&] {
    Entry e;
    std::ranges::copy(slot(dev, 0), e.begin());
    return e;
  }();
  dev.csr_write32(kConsIdx, 1);
  dev.poll_hook();
  EXPECT_EQ(dev.written(), 17U);  // one slot freed, one entry
  EXPECT_FALSE(std::ranges::equal(slot(dev, 0), first)) << "entry 16 went to slot 0";
  dev.csr_write32(kConsIdx, 17);
  dev.poll_hook();
  EXPECT_EQ(dev.written(), 18U);
  dev.verify_done();
}

TEST(ReplayDevice, WritesAtMostPaceEntriesPerPoll) {
  ReplayDevice dev(script(enable_line() + entries(5)), 2);
  enable(dev);
  for (const uint64_t want : {2, 4, 5, 5}) {
    dev.poll_hook();
    EXPECT_EQ(dev.written(), want);
  }
  EXPECT_THROW(ReplayDevice(script(""), 0), replay::Error);
}

// ---- the device: torn entries

// Entry 0 torn: after the first poll only `first` line is in memory, the entry does not count;
// after the second the other line is there too, and the first line was not written again.
void check_torn(const char* torn, std::size_t first, unsigned pace) {
  ReplayDevice dev(script(enable_line() + entries(1, torn) + entries(1)), pace);
  enable(dev);
  dev.poll_hook();
  EXPECT_EQ(dev.written(), 0U) << "a torn entry counts only when whole";
  const auto s = slot(dev, 0);
  const std::size_t other = 1 - first;
  EXPECT_FALSE(all_zero(s.subspan(first * kLine, kLine)));
  EXPECT_TRUE(all_zero(s.subspan(other * kLine, kLine)))
      << "the other line waits for the next poll, pace " << pace;
  EXPECT_TRUE(all_zero(slot(dev, 1))) << "nothing after the torn entry in the same poll";
  EXPECT_THROW(dev.csr_write32(kConsIdx, 1), replay::Error) << "a host that took the half entry";
  EXPECT_THROW(dev.verify_done(), replay::Error);
  Entry half;
  std::ranges::copy(s, half.begin());
  dev.poll_hook();
  EXPECT_EQ(dev.written(), pace > 1 ? 2U : 1U);
  EXPECT_TRUE(std::ranges::equal(s.subspan(first * kLine, kLine),
                                 std::span(half).subspan(first * kLine, kLine)));
  EXPECT_FALSE(all_zero(s.subspan(other * kLine, kLine)));
  EXPECT_EQ(s[kCtrl0], s[kCtrl1]);
  dev.csr_write32(kConsIdx, 1);
}

TEST(ReplayDevice, ATornEntryShowsLine0First) {
  check_torn("0", 0, 1);
  check_torn("0", 0, 4);
}

TEST(ReplayDevice, ATornEntryShowsLine1First) {
  check_torn("1", 1, 1);
  check_torn("1", 1, 4);
}

// ---- ring_file (audit/23 S6)

// A file entry: kind GAP, its number in bytes 0-1 of line 0 and in line 1.
Entry file_entry(uint64_t i) {
  Entry e{};
  e[20] = std::byte{3};
  e[0] = e[kLine] = static_cast<std::byte>(i & 0xFF);
  e[1] = e[kLine + 1] = static_cast<std::byte>((i >> 8) & 0xFF);
  return e;
}

// A fresh directory for this test's files.
std::filesystem::path test_dir() {
  const auto* t = ::testing::UnitTest::GetInstance()->current_test_info();
  auto d = std::filesystem::temp_directory_path() /
           (std::string("hft_ring_file_") + t->test_suite_name() + "_" + t->name());
  std::filesystem::remove_all(d);
  std::filesystem::create_directories(d);
  return d;
}

// n file entries, plus `extra_bytes` zero bytes after them; entry `stamped` (if any) with ctrl0
// set.
void write_entries(const std::filesystem::path& p, uint64_t n, std::size_t extra_bytes = 0,
                   uint64_t stamped = UINT64_MAX) {
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  for (uint64_t i = 0; i < n; ++i) {
    Entry e = file_entry(i);
    if (i == stamped) e[kCtrl0] = std::byte{1};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): ostream writes chars
    out.write(reinterpret_cast<const char*>(e.data()), kEntryBytes);
  }
  out << std::string(extra_bytes, '\0');
}

replay::Script file_script(const std::string& body, const std::filesystem::path& base) {
  std::istringstream in(memory_line() + body + "end\n");
  return replay::read_script(in, base);
}

std::string file_error_of(const std::string& body, const std::filesystem::path& base) {
  try {
    file_script(body, base);
  } catch (const vectors::Error& e) {
    return e.what();
  }
  return "no error";
}

TEST(ReadScript, ReadsARingFileFromTheScriptsDirectory) {
  const auto d = test_dir();
  write_entries(d / "e.bin", 0x11);
  const auto s = file_script(enable_line() + "ring_file e.bin 11\n", d);
  ASSERT_TRUE(s.ring_file);
  const replay::RingFile f = s.ring_file.value_or(replay::RingFile{});
  EXPECT_EQ(f.path, d / "e.bin");
  EXPECT_EQ(f.count, 0x11U);
  EXPECT_EQ(f.line, 3U);
  EXPECT_EQ(s.steps.size(), 1U) << "the entries are not steps";
  // An absolute path stays as it is.
  const auto abs = file_script(enable_line() + "ring_file " + (d / "e.bin").string() + " 11\n",
                               std::filesystem::path("/nowhere"));
  EXPECT_EQ(abs.ring_file.value_or(replay::RingFile{}).path, d / "e.bin");
  EXPECT_FALSE(script("").ring_file);
}

TEST(ReadScript, RejectsABadOrMisplacedRingFile) {
  const auto d = test_dir();
  write_entries(d / "e.bin", 2);
  write_entries(d / "short.bin", 1, kEntryBytes - 1);
  const std::string f = "ring_file e.bin 2\n";
  const std::string size =
      "line 3 (ring_file): ring_file " + (d / "e.bin").string() + " is 256 bytes, not ";
  EXPECT_EQ(file_error_of(enable_line() + "ring_file e.bin 1\n", d), size + "1 entries of 128");
  EXPECT_EQ(file_error_of(enable_line() + "ring_file e.bin 3\n", d), size + "3 entries of 128");
  EXPECT_EQ(file_error_of(enable_line() + "ring_file short.bin 1\n", d),
            "line 3 (ring_file): ring_file " + (d / "short.bin").string() +
                " is 255 bytes, not 1 entries of 128");
  EXPECT_EQ(file_error_of(enable_line() + "ring_file e.bin 0\n", d),
            "line 3 (ring_file): ring_file of 0 entries");
  EXPECT_TRUE(
      file_error_of(enable_line() + "ring_file none.bin 1\n", d)
          .starts_with("line 3 (ring_file): ring_file " + (d / "none.bin").string() + ": "));
  EXPECT_EQ(file_error_of(enable_line() + "ring_file e.bin\n", d),
            "line 3 (ring_file): ring_file takes 2 arguments");
  EXPECT_EQ(file_error_of(f, d), "line 2 (ring_file): ring_file before the RING_CTRL enable");
  for (const std::string& after : {f, std::string("csr_w 804 0\n"), std::string("csr_r 818 0\n"),
                                   "ring " + entry_hex(1) + "\n"}) {
    const auto cmd = after.substr(0, after.find(' '));
    std::string body = enable_line();
    body += f;
    body += after;
    EXPECT_EQ(file_error_of(body, d),
              "line 4 (" + cmd + "): after ring_file (its entries come after every step)")
        << cmd;
  }
  // What the device skips may follow.
  EXPECT_TRUE(file_script(enable_line() + f + "expect_summary 0\n", d).ring_file);
}

// More than one read block (4096 entries) on a ring of 16: every entry stamped, in order, after the
// script's own ring entry; the host's next step named while file entries are left.
TEST(ReplayDevice, PlaysTheRingFileAfterTheStepsInBlocks) {
  const auto d = test_dir();
  constexpr uint64_t kN = 4096 + 5;
  write_entries(d / "e.bin", kN);
  ReplayDevice dev(file_script(enable_line() + "ring " + entry_hex(0xEE) + "\nring_file e.bin " +
                                   std::format("{:x}", kN) + "\n",
                               d),
                   16);
  enable(dev);
  uint64_t taken = 0;  // entries the host checked (CONS_IDX)
  while (taken < kN + 1) {
    dev.poll_hook();
    ASSERT_GT(dev.written(), taken) << "the device stopped at " << taken;
    for (; taken < dev.written(); ++taken) {
      const auto s = slot(dev, taken % 16);
      uint32_t idx = 0;
      std::memcpy(&idx, s.data() + kRingIdx, sizeof idx);
      ASSERT_EQ(idx, taken);
      const auto phase = ((taken >> 4) & 1) == 0 ? std::byte{desc::kCtrlPhase} : std::byte{0};
      ASSERT_EQ(s[kCtrl0], std::byte{desc::kVersion} | phase) << taken;
      ASSERT_EQ(s[kCtrl1], s[kCtrl0]);
      if (taken == 0) {
        ASSERT_EQ(s[0], std::byte{0xEE});
        continue;
      }
      const Entry want = file_entry(taken - 1);
      ASSERT_EQ(s[0], want[0]) << taken;
      ASSERT_EQ(s[1], want[1]) << taken;
      ASSERT_EQ(s[kLine], want[kLine]) << taken;
      ASSERT_EQ(s[kLine + 1], want[kLine + 1]) << taken;
    }
    if (taken == 2) {
      try {
        dev.verify_done();
        FAIL() << "file entries are left";
      } catch (const replay::Error& e) {
        EXPECT_STREQ(e.what(),
                     ("the script was not played to its end: the next is ring_file entry " +
                      std::format("{} of {} (line 4)", dev.written() - 1, kN))
                         .c_str());
      }
      EXPECT_THROW(dev.csr_write32(0x804, 0), replay::Error);
    }
    dev.csr_write32(kConsIdx, static_cast<uint32_t>(taken));
  }
  EXPECT_EQ(dev.written(), kN + 1);
  dev.poll_hook();
  EXPECT_EQ(dev.written(), kN + 1) << "nothing after the last entry";
  dev.verify_done();
}

TEST(ReplayDevice, RejectsAStampedEntryInTheRingFile) {
  const auto d = test_dir();
  write_entries(d / "e.bin", 20, 0, 18);
  ReplayDevice dev(file_script(enable_line() + "ring_file e.bin 14\n", d), 32);
  enable(dev);
  try {
    dev.poll_hook();
    FAIL() << "a stamped entry";
  } catch (const replay::Error& e) {
    EXPECT_STREQ(e.what(), ("ring_file " + (d / "e.bin").string() +
                            " (line 3) entry 18: a ring entry must be unstamped (ring_idx and "
                            "ctrl bytes 0)")
                               .c_str());
  }
}

// The size is checked when the script is read; a file that changes before it is played is caught
// too.
TEST(ReplayDevice, CatchesARingFileThatChangedAfterTheRead) {
  const auto d = test_dir();
  write_entries(d / "e.bin", 3);
  ReplayDevice shorter(file_script(enable_line() + "ring_file e.bin 3\n", d), 8);
  write_entries(d / "e.bin", 2);
  enable(shorter);
  try {
    shorter.poll_hook();
    FAIL() << "a file that ends early";
  } catch (const replay::Error& e) {
    EXPECT_STREQ(
        e.what(),
        ("ring_file " + (d / "e.bin").string() + " (line 3) ends before entry 2 of 3").c_str());
  }
  write_entries(d / "e.bin", 3);
  ReplayDevice longer(file_script(enable_line() + "ring_file e.bin 3\n", d), 8);
  write_entries(d / "e.bin", 4);
  enable(longer);
  longer.poll_hook();
  EXPECT_EQ(longer.written(), 3U);
  try {
    longer.verify_done();
    FAIL() << "a file with more entries";
  } catch (const replay::Error& e) {
    EXPECT_STREQ(e.what(),
                 ("ring_file " + (d / "e.bin").string() + " (line 3) holds more than its 3 entries")
                     .c_str());
  }
  std::filesystem::remove_all(d);
}

}  // namespace
}  // namespace hft

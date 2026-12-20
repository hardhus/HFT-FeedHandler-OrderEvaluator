// hft_loop_real (audit/24 S7, §2.20): hft::apps::Loop on a real Nasdaq range. The script
// firmware/tb/common/loop_real.py writes (the ring's CSR bring-up, the symbols and their imbalance
// strategies, a ring_file of the entries a core subscribed to six stocks gives with the ORDER_SENT
// entries of the model's orders mixed in, the model's orders and summaries) is played by
// ReplayDevice through a mailbox tap: a ring_file takes no CSR step after it (N8), so the tap
// answers MBOX_SPACE itself and takes the mailbox writes and the kill switch's (a permanent error
// of the loop sets it, so the loop's error is the one told); every other access goes to
// ReplayDevice, which has no step for it and fails. Every order must be the model's, sent while the
// loop takes the same entry, and every summary (each symbol's trading state and strategy) the
// model's; the run stops at the first difference and names it. Any error of the loop fails the run.
//
// Not a ctest: its data exists only under `just itch-real` (firmware/tb/real/test_loop_real.py
// runs it). Usage: hft_loop_real <script>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <print>
#include <span>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "hft/book.hpp"
#include "hft/config.hpp"
#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/order_gateway.hpp"
#include "loop.hpp"
#include "loop_lines.hpp"
#include "replay_device.hpp"
#include "replay_script.hpp"
#include "vectors.hpp"

namespace {

using hft::replay::Error;

constexpr unsigned kPace = 1U << 12;  // entries per poll_hook call: the device fills the ring
constexpr uint32_t kCredit = 16;      // what the tap answers for MBOX_SPACE

// The mailbox's registers in send()'s order (OrderGateway::send), then MBOX_SEND.
std::vector<uint32_t> mailbox_addrs() {
  std::vector<uint32_t> out{hft::csr::kMboxSide.addr(),   hft::csr::kMboxQty.addr(),
                            hft::csr::kMboxPrice.addr(),  hft::csr::kMboxLocate.addr(),
                            hft::csr::kMboxStock0.addr(), hft::csr::kMboxStock1.addr(),
                            hft::csr::kMboxTif.addr()};
  for (std::size_t i = 0; i < decltype(hft::csr::kMboxClordid)::kSize; ++i) {
    out.push_back(decltype(hft::csr::kMboxClordid)::kBase + static_cast<uint32_t>(4 * i));
  }
  out.push_back(hft::csr::kMboxClordidTail.addr());
  return out;
}

// What an expect_send line names, as the mailbox words it becomes.
std::string words_line(const std::vector<uint32_t>& words) {
  std::string out;
  for (const uint32_t w : words) out += std::format(" {:08x}", w);
  return out;
}

// ReplayDevice and the mailbox.
class MailboxTap : public hft::Device {
 public:
  explicit MailboxTap(hft::ReplayDevice& dev) : dev_(&dev), addrs_(mailbox_addrs()) {}

  void csr_write32(uint32_t addr, uint32_t value) override {
    if (addr == hft::csr::kMboxSend.addr()) {
      if (value != 1) throw Error(std::format("MBOX_SEND written {:x}", value));
      if (filled_.size() != addrs_.size()) {
        throw Error(
            std::format("MBOX_SEND after {} of {} mailbox writes", filled_.size(), addrs_.size()));
      }
      sent_.push_back(std::exchange(filled_, {}));
      return;
    }
    if (addr == hft::csr::kRiskCtrl.addr()) return;  // the kill a permanent error sets
    if (filled_.size() < addrs_.size() && addr == addrs_[filled_.size()]) {
      filled_.push_back(value);
      return;
    }
    dev_->csr_write32(addr, value);  // not in the script: it fails there
  }
  uint32_t csr_read32(uint32_t addr) override {
    if (addr == hft::csr::kMboxSpace.addr()) {
      ++space_reads_;
      return hft::csr::MboxSpace::put(kCredit);
    }
    return dev_->csr_read32(addr);
  }
  std::span<std::byte> event_ring_memory() override { return dev_->event_ring_memory(); }
  [[nodiscard]] uint64_t ring_iova() const override { return dev_->ring_iova(); }
  void poll_hook() override { dev_->poll_hook(); }

  // The orders sent since the last call, as mailbox words.
  std::vector<std::vector<uint32_t>> take() { return std::exchange(sent_, {}); }
  [[nodiscard]] bool half_written() const { return !filled_.empty(); }
  [[nodiscard]] uint64_t space_reads() const { return space_reads_; }

 private:
  hft::ReplayDevice* dev_;
  std::vector<uint32_t> addrs_;
  std::vector<uint32_t> filled_;
  std::vector<std::vector<uint32_t>> sent_;
  uint64_t space_reads_ = 0;
};

// An expect_send line as the mailbox words, with the entry it comes at.
struct Send {
  uint32_t entry = 0;
  std::vector<uint32_t> words;
  std::string line;
};

Send send_of(const hft::vectors::Line& l) {
  const auto& w = l.words;
  if (w.size() != 9) throw Error(std::format("line {}: expect_send takes 8 words", l.number));
  const auto stock = hft::vectors::parse_bytes(w[6]);
  const auto clordid = hft::vectors::parse_bytes(w[8]);
  if (stock.size() != 8 || clordid.size() != 14) {
    throw Error(std::format("line {}: a stock is 8 bytes, a ClOrdID 14", l.number));
  }
  const std::span<const uint8_t> s(stock);
  const std::span<const uint8_t> c(clordid);
  Send out{.entry = static_cast<uint32_t>(hft::vectors::parse_hex(w[1])), .words = {}, .line = {}};
  for (std::size_t i = 2; i <= 5; ++i) {  // side, qty, price, locate
    out.words.push_back(static_cast<uint32_t>(hft::vectors::parse_hex(w[i])));
  }
  out.words.push_back(hft::csr::wire_word(s.subspan(0, 4)));
  out.words.push_back(hft::csr::wire_word(s.subspan(4, 4)));
  out.words.push_back(static_cast<uint32_t>(hft::vectors::parse_hex(w[7])));
  for (std::size_t i = 0; i < 12; i += 4) out.words.push_back(hft::csr::wire_word(c.subspan(i, 4)));
  out.words.push_back(hft::csr::wire_word(c.subspan(12, 2)));
  for (const auto& word : w) out.line += (out.line.empty() ? "" : " ") + word;
  return out;
}

// What the script asks.
struct Plan {
  std::vector<hft::vectors::Line> lines;
  hft::replay::Script script;
  std::deque<Send> sends;
  std::map<uint32_t, std::string> want;  // entry index -> its expect_loop line
  uint64_t total = 0;                    // entries in the ring_file
  std::size_t levels = 0;
  std::size_t orders = 0;
  std::string prefix;
};

Plan read_plan(const std::filesystem::path& path) {
  const std::ifstream in(path);
  if (!in) throw Error("cannot open " + path.string());
  std::ostringstream text;
  text << in.rdbuf();
  Plan p;
  std::istringstream lines_in(text.str());
  p.lines = hft::vectors::read_lines(lines_in);
  for (const auto& l : p.lines) {
    const auto& w = l.words;
    if (w[0] == "loop") {
      p.levels = static_cast<std::size_t>(hft::vectors::parse_hex(w.at(1)));
      p.orders = static_cast<std::size_t>(hft::vectors::parse_hex(w.at(2)));
      const auto prefix = hft::vectors::parse_bytes(w.at(3));
      p.prefix.assign(prefix.begin(), prefix.end());
    } else if (w[0] == "expect_send") {
      p.sends.push_back(send_of(l));
    } else if (w[0] == "expect_loop") {
      std::string joined = w[0];
      for (std::size_t i = 1; i < w.size(); ++i) joined += " " + w[i];
      p.want.emplace(static_cast<uint32_t>(hft::vectors::parse_hex(w.at(1))), joined);
    }
  }
  std::istringstream script_in(text.str());
  p.script = hft::replay::read_script(script_in, path.parent_path());
  if (p.levels == 0) throw Error("no loop line");
  if (!p.script.ring_file) throw Error("no ring_file line");
  if (p.want.empty()) throw Error("no expect_loop line");
  p.total = p.script.ring_file->count;
  if (p.want.rbegin()->first != p.total - 1) throw Error("no summary after the last entry");
  return p;
}

hft::Config config(unsigned size_log2) {
  hft::Config c;
  c.ring.size_log2 = size_log2;
  c.order.emplace().userref_next = 1;  // never loaded: the tap takes no other access
  return c;
}

// The orders the loop sent while it took entry idx: the model's, in order.
void check_sends(MailboxTap& tap, Plan& p, uint32_t idx) {
  for (const auto& got : tap.take()) {
    if (p.sends.empty()) {
      throw Error(
          std::format("entry {}: an order the model did not send:{}", idx, words_line(got)));
    }
    const Send want = std::move(p.sends.front());
    p.sends.pop_front();
    if (want.entry != idx || want.words != got) {
      throw Error(std::format("entry {}: the order differs from the model's\n  got {}\n  want {}",
                              idx, words_line(got), want.line));
    }
  }
  if (!p.sends.empty() && p.sends.front().entry <= idx) {
    throw Error(
        std::format("entry {}: the model's order is not sent: {}", idx, p.sends.front().line));
  }
}

int run(const std::filesystem::path& path) {
  const auto t0 = std::chrono::steady_clock::now();
  Plan plan = read_plan(path);
  const std::size_t slots = plan.script.ring_bytes / hft::replay::kEntryBytes;
  const auto log2 = static_cast<unsigned>(std::countr_zero(slots));
  hft::ReplayDevice dev(plan.script, kPace);
  hft::replay::open_ring(dev, plan.script);
  MailboxTap tap(dev);
  hft::Driver driver(tap, config(log2));
  auto ring = hft::EventRing::create(tap, log2);
  if (!ring) throw Error("EventRing::create: " + to_string(ring.error()));
  auto gateway = hft::OrderGateway::create(tap, {.prefix = plan.prefix});
  if (!gateway) throw Error("OrderGateway::create: " + to_string(gateway.error()));
  std::vector<hft::apps::Symbol> symbols = hft::vectors::symbols_of(plan.lines);
  std::vector<uint16_t> locates;
  locates.reserve(symbols.size());
  for (const auto& s : symbols) locates.push_back(s.state.locate());
  auto book = hft::Book::create({.locates = locates, .levels = plan.levels, .orders = plan.orders});
  if (!book) throw Error("Book::create: " + to_string(book.error()));
  auto loop = hft::apps::Loop::create(driver, *ring, *gateway, *book, symbols);
  if (!loop) throw Error("Loop::create: " + to_string(loop.error()));
  if (auto r = loop->start(); !r) throw Error("Loop::start: " + to_string(r.error()));

  const std::size_t orders = plan.sends.size();
  uint64_t k = 0;
  while (k < plan.total) {
    tap.poll_hook();
    for (;;) {
      const auto r = loop->step();
      if (!r) throw Error(std::format("entry {}: {}", k, to_string(r.error())));
      if (!*r) break;
      const auto idx = static_cast<uint32_t>(k++);
      check_sends(tap, plan, idx);
      if (const auto it = plan.want.find(idx); it != plan.want.end()) {
        const std::string got = hft::vectors::loop_summary_line(idx, symbols);
        if (got != it->second) {
          throw Error(
              std::format("the summary after entry {} differs from the model's:\n  got  {}\n"
                          "  want {}",
                          idx, got, it->second));
        }
      }
    }
  }
  dev.verify_done();
  if (!plan.sends.empty() || tap.half_written()) throw Error("orders left at the end");

  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::println(
      "hft_loop_real {}: {} entries in {:.1f} s ({:.2f} M entries/s), {} orders and {} summaries "
      "equal, {} MBOX_SPACE reads",
      path.filename().string(), plan.total, s, static_cast<double>(plan.total) / s / 1e6, orders,
      plan.want.size(), tap.space_reads());
  return 0;
}

}  // namespace

// main's signature is fixed: argv cannot be declared const.
// Nothing escapes it: the handlers write with fputs, which does not throw.
int main(int argc, char** argv) {  // NOLINT(misc-const-correctness)
  try {
    if (argc != 2) {
      std::println(stderr, "usage: hft_loop_real <script>");
      return 2;
    }
    return run(argv[1]);
  } catch (const std::exception& ex) {
    std::fputs("hft_loop_real: ", stderr);
    std::fputs(ex.what(), stderr);
    std::fputs("\n", stderr);
  } catch (...) {
    std::fputs("hft_loop_real: unknown exception\n", stderr);
  }
  return 1;
}

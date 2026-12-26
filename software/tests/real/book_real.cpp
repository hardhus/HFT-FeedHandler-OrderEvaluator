// hft_book_real (audit/23 S6): hft::Book on a real Nasdaq range. The script
// firmware/tb/common/book_real.py writes (the ring's CSR bring-up, the book line, a ring_file of
// every message's ring entry and the Python book model's summaries) is played by ReplayDevice
// through hft::EventRing into the book, entry by entry. Every summary (the M7 digest, counts,
// counters, marks) must be the model's; the run stops at the first one that is not and names the
// range of entries it lies in. Any error from the book fails the run (the model saw none on the
// same data). The last lines give the run's figures, peak RSS among them (audit/23 §2.11), and
// the book's own cost (audit/23 S8-b): the entries are copied out of the ring in batches of 256
// (32 KiB, within L1) and only the on_entry() loop over a batch is timed; a batch ends early at an
// entry with a summary, which is checked outside the time. A batch over 1 ms (about 10 times the
// slowest real one) means the thread was descheduled; the figure without those batches is printed
// too, with their count, so a busy host does not hide a difference.
//
// Not a ctest: its data exists only under `just itch-real` (firmware/tb/real/test_book_real.py
// runs it). Usage: hft_book_real <script>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <print>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "book_lines.hpp"
#include "hft/book.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/pages.hpp"
#include "replay_device.hpp"
#include "replay_script.hpp"
#include "vectors.hpp"

namespace {

using hft::replay::Error;

constexpr unsigned kPace = 1U << 12;  // entries per poll_hook call: the device fills the ring
constexpr std::size_t kBatch = 256;   // entries per timed on_entry() loop

// The process's peak resident set (VmHWM in /proc/self/status), in MiB; 0 if not there.
uint64_t peak_rss_mib() {
  std::ifstream status("/proc/self/status");
  std::string key;
  uint64_t kib = 0;
  while (status >> key) {
    if (key == "VmHWM:") {
      status >> kib;
      break;
    }
  }
  return kib >> 10;
}

// What the script asks: the book's options, the ring steps and file, the summaries by entry.
struct Plan {
  hft::vectors::BookOptions book;
  hft::replay::Script script;
  std::map<uint32_t, std::string> want;  // entry index -> its expect_summary line
  uint64_t total = 0;                    // entries in the ring_file
};

Plan read_plan(const std::filesystem::path& path) {
  const std::ifstream in(path);
  if (!in) throw Error("cannot open " + path.string());
  std::ostringstream text;
  text << in.rdbuf();
  Plan p;
  std::istringstream lines_in(text.str());
  for (const auto& l : hft::vectors::read_lines(lines_in)) {
    const auto& w = l.words;
    if (w[0] == "book") p.book = hft::vectors::book_options(w);
    if (w[0] == "expect_summary") {
      std::string joined = w[0];
      for (std::size_t i = 1; i < w.size(); ++i) joined += " " + w[i];
      p.want.emplace(static_cast<uint32_t>(hft::vectors::parse_hex(w.at(1))), joined);
    }
  }
  std::istringstream script_in(text.str());
  p.script = hft::replay::read_script(script_in, path.parent_path());
  if (p.book.locates.empty()) throw Error("no book line");
  if (!p.script.ring_file) throw Error("no ring_file line");
  if (p.want.empty()) throw Error("no expect_summary line");
  p.total = p.script.ring_file->count;
  if (p.want.rbegin()->first != p.total - 1) throw Error("no summary after the last entry");
  return p;
}

// The summaries in entry order: each must be the model's; a failure names the entries since the
// last one that matched.
class Summaries {
 public:
  explicit Summaries(const Plan& p) : plan_(&p), next_(p.want.begin()) {}

  [[nodiscard]] bool due(uint32_t idx) const {
    return next_ != plan_->want.end() && next_->first == idx;
  }

  void after(uint32_t idx, const hft::Book& book) {
    if (next_ == plan_->want.end() || next_->first != idx) return;
    const std::string got = hft::vectors::book_summary_line(idx, book, plan_->book.locates);
    if (got != next_->second) {
      throw Error(std::format(
          "the summary after entry {} differs from the model's (entries {} to {}):\n  got  {}\n"
          "  want {}",
          idx, first_, idx, got, next_->second));
    }
    first_ = uint64_t{idx} + 1;
    ++next_;
  }

 private:
  const Plan* plan_;  // outlives this
  std::map<uint32_t, std::string>::const_iterator next_;
  uint64_t first_ = 0;  // the first entry after the last summary that matched
};

// The book's own time: on_entry() over each batch, two clock reads per batch.
class Timed {
 public:
  void feed(hft::Book& book, std::span<const hft::Entry> batch) {
    const auto t0 = std::chrono::steady_clock::now();
    for (const hft::Entry& e : batch) {
      if (const auto ev = book.on_entry(e); !ev) {
        throw Error(std::format("entry {}: {}", e.ring_idx(), to_string(ev.error())));
      }
    }
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    seconds_ += s;
    if (s > kDescheduled) {
      slow_seconds_ += s;
      slow_entries_ += batch.size();
      ++slow_;
    }
  }
  [[nodiscard]] std::string figures(uint64_t total) const {
    return std::format(
        "the book alone: {:.1f} ns per entry (on_entry() in batches of {}); {:.1f} ns without the "
        "{} batches over 1 ms",
        seconds_ * 1e9 / static_cast<double>(total), kBatch,
        (seconds_ - slow_seconds_) * 1e9 / static_cast<double>(total - slow_entries_), slow_);
  }

 private:
  static constexpr double kDescheduled = 1e-3;  // seconds
  double seconds_ = 0;
  double slow_seconds_ = 0;
  uint64_t slow_entries_ = 0;
  uint64_t slow_ = 0;
};

int run(const std::filesystem::path& path, hft::Pages pages) {
  const auto t0 = std::chrono::steady_clock::now();
  const Plan plan = read_plan(path);
  auto book = hft::Book::create({.locates = plan.book.locates,
                                 .levels = plan.book.levels,
                                 .orders = plan.book.orders,
                                 .pages = pages});
  if (!book) throw Error("Book::create: " + to_string(book.error()));
  const std::size_t slots = plan.script.ring_bytes / hft::replay::kEntryBytes;
  hft::ReplayDevice dev(plan.script, kPace);  // a copy: small, its entries are in the ring_file
  hft::replay::open_ring(dev, plan.script);
  auto ring = hft::EventRing::create(dev, static_cast<unsigned>(std::countr_zero(slots)));
  if (!ring) throw Error("EventRing::create: " + to_string(ring.error()));

  Summaries summaries(plan);
  Timed timed;
  std::vector<hft::Entry> batch(kBatch);
  std::size_t n = 0;
  uint64_t k = 0;
  while (k < plan.total) {
    dev.poll_hook();
    for (;;) {
      const auto r = ring->poll(batch[n]);
      if (!r) throw Error("EventRing::poll: " + to_string(r.error()));
      if (!*r) break;
      const uint32_t idx = batch[n].ring_idx();  // k: stamped by ReplayDevice, checked by EventRing
      ++n;
      ++k;
      if (n == kBatch || summaries.due(idx)) {
        timed.feed(*book, std::span(batch).first(n));
        n = 0;
        summaries.after(idx, *book);
      }
    }
  }
  dev.verify_done();  // every summary was reached: the last one is after the last entry

  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  const auto sum = book->summary();
  std::println("hft_book_real {}: {} entries in {:.1f} s ({:.2f} M entries/s), {} summaries equal",
               path.filename().string(), plan.total, s, static_cast<double>(plan.total) / s / 1e6,
               plan.want.size());
  std::println(
      "at the end {} orders, {} levels, digest {:016x}; {} locates, {} levels per side, "
      "{} orders; peak RSS {} MiB",
      sum.orders, sum.levels, sum.digest, plan.book.locates.size(), plan.book.levels,
      plan.book.orders, peak_rss_mib());
  std::println("{} MiB in huge pages", book->huge_bytes() >> 20U);
  std::println("{}", timed.figures(plan.total));
  return 0;
}

}  // namespace

// main's signature is fixed: argv cannot be declared const.
// Nothing escapes it: the handlers write with fputs, which does not throw.
int main(int argc, char** argv) {  // NOLINT(misc-const-correctness)
  try {
    if (argc != 2 && (argc != 3 || std::string_view(argv[2]) != "huge")) {
      std::println(stderr, "usage: hft_book_real <script> [huge]");
      return 2;
    }
    return run(argv[1], argc == 3 ? hft::Pages::kHuge : hft::Pages::kNormal);
  } catch (const std::exception& ex) {
    std::fputs("hft_book_real: ", stderr);
    std::fputs(ex.what(), stderr);
    std::fputs("\n", stderr);
  } catch (...) {
    std::fputs("hft_book_real: unknown exception\n", stderr);
  }
  return 1;
}

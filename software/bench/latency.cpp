// hft_latency (audit/25 S7): how long a ring entry waits until the host's whole chain is done with
// it, as a distribution. One thread writes the entries in the place of the core's DMA, another runs
// apps::Loop::step() on them; the stream is the 2019 mix of loop_bench.cpp, no orders.
//
// It is not a board's latency: no PCIe, and another CPU writes the ring. `just cpp-latency` runs
// it.
//
// What it measures, in this order:
//   platform    the reader's CPU doing nothing but reading the clock: the gaps it sees are the
//               system's, not this code's
//   capacity    the writer never waits for a time, only for room: entries a second, and what each
//               entry costs in cache misses; once with a book that fits a 512 KiB cache, once not
//   schedule    at 10, 50 and 80 % of the capacity, and at 50 % in bursts of 64: each entry's
//               latency from the time it was due to the end of its step(), and step() alone
//               ("undisturbed": without the entries a pause of either thread touched); and what
//               stopped the two threads: interrupts, other threads on their CPUs
//   hot thread  apps::HotThread instead of the bare loop: a turn without an entry, and its capacity
//
// The numbers are no gate. Exit 1 if a run's own check fails: an entry found the ring full (the
// core would have dropped it), the loop failed, or the strategies did not do what the stream asks.
#include <linux/perf_event.h>
#include <pthread.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "book_stream.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "hft/ring_region.hpp"
#include "hot_thread.hpp"
#include "latency_device.hpp"
#include "latency_stats.hpp"
#include "loop.hpp"
#include "loop_fixture.hpp"

namespace {

using namespace hft::bench;  // NOLINT(google-build-using-namespace): its own program
namespace apps = hft::apps;

constexpr unsigned kLog2 = 16;  // the ring: 65 536 entries
constexpr uint32_t kMboxSpace = 16;
constexpr uint64_t kGap = 1000;    // ns: a longer time between two clock reads is a gap
constexpr uint64_t kPause = 2000;  // ns: in a run, where a step() may take over 1 us itself

struct Options {
  std::size_t entries = 1'000'000;  // per run
  uint64_t platform_ms = 1000;
  uint64_t repeat = 1;  // of each schedule
  std::size_t symbols = 1;
  std::optional<unsigned> cpu;         // of the reader
  std::optional<unsigned> writer_cpu;  // of the writer
  bool lock_memory = false;
  std::string json;
};

uint64_t now() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
}

[[noreturn]] void fail(const std::string& what) { throw std::runtime_error(what); }

// The calling thread to one CPU.
void pin(std::optional<unsigned> cpu) {
  if (!cpu) return;
  cpu_set_t set;
  CPU_ZERO(&set);
  if (*cpu < CPU_SETSIZE) CPU_SET(*cpu, &set);
  if (const int error = pthread_setaffinity_np(pthread_self(), sizeof set, &set); error != 0) {
    fail(std::format("CPU {}: {}", *cpu, std::generic_category().message(error)));
  }
}

// Runs f on a thread of its own, passing its exception on.
template <class F>
class Task {
 public:
  explicit Task(F f)
      : thread_([this, f = std::move(f)] {
          try {
            f();
          } catch (...) {
            error_ = std::current_exception();
          }
        }) {}
  void join() {
    thread_.join();
    if (error_) std::rethrow_exception(error_);
  }

 private:
  std::exception_ptr error_;
  std::jthread thread_;  // last: it uses the other
};

// ---- the caches ----

// One hardware counter of the calling thread, user space only (what perf_event_paranoid 2 allows
// without a privilege). Not there on every machine: then it counts nothing.
class Counter {
 public:
  Counter(uint32_t type, uint64_t config) {
    perf_event_attr attr{};
    attr.size = sizeof attr;
    attr.type = type;
    attr.config = config;
    attr.disabled = 1;
    attr.exclude_kernel = 1;
    attr.exclude_hv = 1;
    attr.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the only way to make this call
    fd_ = static_cast<int>(syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0));
  }
  Counter(const Counter&) = delete;
  Counter& operator=(const Counter&) = delete;
  Counter(Counter&&) = delete;
  Counter& operator=(Counter&&) = delete;
  ~Counter() {
    if (fd_ >= 0) close(fd_);
  }

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  void start() const {
    if (fd_ >= 0) ioctl(fd_, PERF_EVENT_IOC_ENABLE, 0);
  }
  // Nothing if the counter was not there, or not on the hardware all the time.
  [[nodiscard]] std::optional<uint64_t> stop() const {
    if (fd_ < 0) return std::nullopt;
    ioctl(fd_, PERF_EVENT_IOC_DISABLE, 0);  // NOLINT(cppcoreguidelines-pro-type-vararg)
    std::array<uint64_t, 3> v{};            // the count, the time enabled, the time running
    if (read(fd_, v.data(), sizeof v) != sizeof v || v[1] == 0 || v[1] != v[2]) return std::nullopt;
    return v[0];
  }

 private:
  int fd_ = -1;
};

constexpr uint64_t cache_misses(uint64_t cache) {
  return cache | uint64_t{PERF_COUNT_HW_CACHE_OP_READ} << 8U |
         uint64_t{PERF_COUNT_HW_CACHE_RESULT_MISS} << 16U;
}

// The last level's. The kernel's generic "cache misses" is that on x86, but the L1D's refills on
// arm64 (drivers/perf/arm_pmuv3.c); the event that names the last level is not there on every x86.
Counter last_level_misses() {
#ifdef __aarch64__
  return {PERF_TYPE_HW_CACHE, cache_misses(PERF_COUNT_HW_CACHE_LL)};
#else
  return {PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_MISSES};
#endif
}

// ---- one run ----

struct Stream {
  std::vector<hft::Entry> entries;  // the warm-up, then the measured ones
  std::size_t warm = 0;
};

Stream make_stream(std::size_t symbols, std::size_t live, std::size_t entries) {
  Gen g = warm_up(symbols, live);
  Stream s;
  s.warm = g.made();
  while (g.made() < s.warm + entries) g.step(kProfiles[0].mix);
  s.entries = g.take();
  return s;
}

struct Rig {
  explicit Rig(const BookSize& size, std::size_t symbols)
      : dev(region(), kLog2, kMboxSpace), day(dev, kLog2) {
    day.enter = 1000;  // a long stream does lean to one side now and then
    if (!make_parts(day, kLog2, size, symbols)) fail(day.error);
  }
  static hft::RingRegion region() {
    auto r = hft::RingRegion::create(kLog2);
    if (!r) fail(hft::to_string(r.error()));
    return *std::move(r);
  }
  void restart() {
    dev.clear();
    if (!new_day(day)) fail(day.error);
  }

  LatencyDevice dev;
  Day day;
};

// What kept a thread from its work during a run.
struct Disturbance {
  Pauses pauses{.threshold = kPause};
  std::vector<Interrupt> interrupts;  // on its CPU, if it is pinned
  int64_t switched_out = 0;           // times another thread took the CPU
};

// Reads what the system counts, before and after the measured part. The calling thread's.
class Watch {
 public:
  explicit Watch(std::optional<unsigned> cpu) : cpu_(cpu), before_(read()), switched_(switched()) {}
  void into(Disturbance& d) const {
    d.switched_out = switched() - switched_;
    d.interrupts = since(before_, read());
  }

 private:
  [[nodiscard]] std::vector<Interrupt> read() const {
    if (!cpu_) return {};
    std::ifstream in("/proc/interrupts");
    return interrupts_of({std::istreambuf_iterator<char>(in), {}}, *cpu_);
  }
  static int64_t switched() {
    rusage usage{};  // NOLINT(misc-include-cleaner): <sys/resource.h> is its documented header
    getrusage(RUSAGE_THREAD, &usage);
    return usage.ru_nivcsw;  // NOLINT(cppcoreguidelines-pro-type-union-access): glibc's own
  }

  std::optional<unsigned> cpu_;
  std::vector<Interrupt> before_;
  int64_t switched_;
};

struct Run {
  std::vector<uint64_t> done;     // when each measured entry's step() was over, from the start
  std::vector<uint64_t> service;  // step() alone
  std::vector<uint64_t> written;  // when the writer had it in the ring
  uint64_t full = 0;              // entries that were due and found no room
  Disturbance reader, writer;
  std::optional<uint64_t> l1_misses, llc_misses;

  [[nodiscard]] double ns_per_entry() const {
    return static_cast<double>(done.back()) / static_cast<double>(done.size());
  }
};

// The two threads' common state.
struct Meeting {
  std::atomic<bool> warm{false};     // the reader has taken the warm-up
  std::atomic<uint64_t> start{0};    // the time of entry 0, once the writer has set it
  std::atomic<bool> give_up{false};  // the other thread failed
};

// Waits for pred() or for the other thread's failure.
template <class Pred>
void spin(const Meeting& m, Pred pred) {
  while (!pred()) {
    if (m.give_up.load(std::memory_order_relaxed)) fail("the other thread failed");
  }
}

void write_entries(LatencyDevice& dev, const Stream& s, const std::optional<Schedule>& schedule,
                   Meeting& m, Run& run, std::optional<unsigned> cpu) {
  const std::span entries(s.entries);
  for (const hft::Entry& e : entries.first(s.warm)) {
    spin(m, [&] { return dev.room(); });
    dev.write(e);
  }
  spin(m, [&] { return m.warm.load(std::memory_order_acquire); });
  const Watch watch(cpu);
  const uint64_t start = now() + 100'000;
  m.start.store(start, std::memory_order_release);
  spin(m, [&] { return now() >= start; });
  Pauses pauses = run.writer.pauses;  // its own copy: the two threads' counts share a cache line
  pauses.last = now();
  for (std::size_t k = 0; k < run.written.size(); ++k) {
    if (schedule) {
      const uint64_t due = start + schedule->due(k);
      spin(m, [&] {
        pauses.at(now());
        return pauses.last >= due;
      });
      if (!dev.room()) ++run.full;
    }
    spin(m, [&] { return dev.room(); });
    dev.write(entries[s.warm + k]);
    if (schedule) run.written[k] = now() - start;
  }
  watch.into(run.writer);
  run.writer.pauses = pauses;
}

void take(apps::Loop& loop, const Meeting& m) {
  spin(m, [&] {
    const auto r = loop.step();
    if (!r) fail(hft::to_string(r.error()));
    return *r;
  });
}

void read_entries(apps::Loop& loop, const Stream& s, Meeting& m, Run& run,
                  std::optional<unsigned> cpu) {
  const Counter l1(PERF_TYPE_HW_CACHE, cache_misses(PERF_COUNT_HW_CACHE_L1D));
  const Counter llc = last_level_misses();
  for (std::size_t i = 0; i < s.warm; ++i) take(loop, m);
  const Watch watch(cpu);
  m.warm.store(true, std::memory_order_release);
  uint64_t start = 0;
  spin(m, [&] { return (start = m.start.load(std::memory_order_acquire)) != 0; });
  l1.start();
  llc.start();
  Pauses pauses = run.reader.pauses;  // its own copy, as the writer's
  pauses.last = now();
  for (std::size_t k = 0; k < run.done.size();) {
    const uint64_t before = now();
    const auto r = loop.step();
    const uint64_t after = now();
    pauses.at(after);
    if (!r) fail(hft::to_string(r.error()));
    if (*r) {
      run.done[k] = after - start;
      run.service[k] = after - before;
      ++k;
    } else if (m.give_up.load(std::memory_order_relaxed)) {
      fail("the other thread failed");
    }
  }
  run.l1_misses = l1.stop();
  run.llc_misses = llc.stop();
  watch.into(run.reader);
  run.reader.pauses = pauses;
}

// f, and the other thread told if it failed.
template <class F>
auto guarded(Meeting& m, F f) {
  return [&m, f = std::move(f)] {
    try {
      f();
    } catch (...) {
      m.give_up.store(true);
      throw;
    }
  };
}

void check(const Rig& rig, uint64_t full) {
  if (full != 0) fail(std::format("{} entries found the ring full", full));
  if (const std::string_view w = wrong(rig.day); !w.empty()) fail(std::string(w));
}

Run play(Rig& rig, const Stream& s, const std::optional<Schedule>& schedule, const Options& o) {
  const std::size_t n = s.entries.size() - s.warm;
  Run run;
  run.done.resize(n);
  run.service.resize(n);
  run.written.resize(n);
  rig.restart();
  Meeting m;
  Task reader(guarded(m, [&] {
    pin(o.cpu);
    read_entries(*rig.day.loop, s, m, run, o.cpu);
  }));
  Task writer(guarded(m, [&] {
    pin(o.writer_cpu);
    write_entries(rig.dev, s, schedule, m, run, o.writer_cpu);
  }));
  // The reader's error first: the writer's may only say that the reader failed.
  std::exception_ptr error;
  for (const auto& join : {std::function<void()>([&] { reader.join(); }),
                           std::function<void()>([&] { writer.join(); })}) {
    try {
      join();
    } catch (const std::exception& e) {
      if (!error || std::string_view(e.what()) != "the other thread failed") {
        error = std::current_exception();
      }
    }
  }
  if (error) std::rethrow_exception(error);
  check(rig, run.full);
  return run;
}

// ---- the hot thread ----

struct Hot {
  double idle_turn = 0;  // ns
  double entry = 0;      // ns per entry at capacity
};

Hot play_hot(Rig& rig, const Stream& s, const Options& o) {
  rig.restart();
  Day& d = rig.day;
  apps::HotThread hot(rig.dev, d.driver, *d.ring, *d.loop, {.cpu = o.cpu});
  if (const auto r = hot.start(); !r) fail(hft::to_string(r.error()));
  const auto count_turns = [&hot](uint64_t ms) {
    const uint64_t turns = hot.turns();
    const uint64_t t0 = now();
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    const uint64_t t1 = now();
    return static_cast<double>(t1 - t0) / static_cast<double>(hot.turns() - turns);
  };
  Hot out;
  while (hot.turns() < 1000) std::this_thread::yield();
  out.idle_turn = count_turns(std::clamp<uint64_t>(o.platform_ms, 10, 500));

  // CONS_IDX moves every N/4 entries: the time between the first and the last move seen.
  constexpr uint32_t kEvery = (uint32_t{1} << kLog2) / 4;
  const auto total = static_cast<uint32_t>(s.entries.size());
  const uint32_t first = ((static_cast<uint32_t>(s.warm) / kEvery) + 1) * kEvery;
  const uint32_t last = total / kEvery * kEvery;
  if (last <= first) fail("too few entries for the hot thread's capacity");
  Meeting m;
  Task writer(guarded(m, [&] {
    pin(o.writer_cpu);
    for (const hft::Entry& e : s.entries) {
      spin(m, [&] { return rig.dev.room() || hot.error(); });
      if (hot.error()) fail(hft::to_string(*hot.error()));
      rig.dev.write(e);
    }
  }));
  const auto reached = [&](uint32_t index) {
    // Asleep in between: this thread may share the writer's CPU (measure()).
    while (rig.dev.consumed() < index && !hot.error()) {
      std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    return now();
  };
  const uint64_t t0 = reached(first);
  const uint64_t t1 = reached(last);
  writer.join();
  hot.finish();  // reads what is left
  if (d.ring->index() != total) fail("the hot thread did not read every entry");
  out.entry = static_cast<double>(t1 - t0) / static_cast<double>(last - first);
  return out;
}

// ---- the platform ----

struct Platform {
  double read = 0;  // ns between two clock reads, on average
  Pauses gaps{.threshold = kGap};
  double seconds = 0;
};

Platform platform(const Options& o) {
  Platform p;
  Task task([&] {
    pin(o.cpu);
    const uint64_t start = now();
    const uint64_t end = start + (o.platform_ms * 1'000'000);
    uint64_t reads = 0;
    p.gaps.last = start;
    while (p.gaps.last < end) {
      p.gaps.at(now());
      ++reads;
    }
    p.seconds = static_cast<double>(p.gaps.last - start) / 1e9;
    p.read = static_cast<double>(p.gaps.last - start) / static_cast<double>(reads);
  });
  task.join();
  return p;
}

// ---- the report: a table on stdout, and the same as JSON ----

void say(const std::string& text) {
  std::puts(text.c_str());
  std::fflush(stdout);
}

class Report {
 public:
  void value(const std::string& name, const std::string& json) {
    json_ += std::format("{}  \"{}\": {}", json_.empty() ? "" : ",\n", name, json);
  }
  void row(const std::string& name, const Percentiles& p) {
    say(std::format("{:<28} {:>9} {:>9} {:>9} {:>9} {:>9} {:>10}", name, p.at[0], p.at[1], p.at[2],
                    p.at[3], p.at[4], p.max));
    value(name, std::format(R"({{"p50": {}, "p90": {}, "p99": {}, "p99.9": {}, "p99.99": {}, )"
                            R"("max": {}, "count": {}}})",
                            p.at[0], p.at[1], p.at[2], p.at[3], p.at[4], p.max, p.count));
  }
  void save(const std::string& path) const {
    std::ofstream out(path);
    out << "{\n" << json_ << "\n}\n";
    out.close();
    if (!out) fail("cannot write " + path);
  }

 private:
  std::string json_;
};

std::string per_entry(const std::optional<uint64_t>& misses, std::size_t entries) {
  if (!misses) return "not measured";
  return std::format("{:.2f}", static_cast<double>(*misses) / static_cast<double>(entries));
}

double report_capacity(Report& out, const std::string& name, const Run& run) {
  const std::size_t n = run.done.size();
  const std::string l1 = per_entry(run.l1_misses, n);
  const std::string llc = per_entry(run.llc_misses, n);
  say(std::format("{:<28} {:.1f} ns per entry; misses per entry: L1D {}, last level {}", name,
                  run.ns_per_entry(), l1, llc));
  const auto json = [](const std::string& s) { return s == "not measured" ? "null" : s; };
  out.value(name, std::format(R"({{"ns_per_entry": {:.1f}, "l1d_misses": {}, "llc_misses": {}}})",
                              run.ns_per_entry(), json(l1), json(llc)));
  return run.ns_per_entry();
}

// The runs of one schedule together.
struct Pool {
  std::vector<uint64_t> latency, undisturbed, service, late;
  uint64_t backlog = 0;
  Disturbance reader, writer;

  explicit Pool(std::size_t entries) {
    for (auto* v : {&latency, &undisturbed, &service, &late}) v->reserve(entries);
  }

  void add(const Run& run, const Schedule& schedule) {
    backlog = std::max(backlog, max_backlog(run.done, schedule));
    for (std::size_t k = 0; k < run.done.size(); ++k) {
      latency.push_back(run.done[k] - schedule.due(k));
      late.push_back(run.written[k] - schedule.due(k));
    }
    service.insert(service.end(), run.service.begin(), run.service.end());
    const auto free = hft::bench::undisturbed(run.written, run.done, run.service, schedule, kPause);
    undisturbed.insert(undisturbed.end(), free.begin(), free.end());
    add(reader, run.reader);
    add(writer, run.writer);
  }

 private:
  static void add(Disturbance& sum, const Disturbance& d) {
    sum.pauses.count += d.pauses.count;
    sum.pauses.longest = std::max(sum.pauses.longest, d.pauses.longest);
    sum.switched_out += d.switched_out;
    for (const Interrupt& i : d.interrupts) {
      const auto it = std::ranges::find(sum.interrupts, i.name, &Interrupt::name);
      if (it == sum.interrupts.end()) {
        sum.interrupts.push_back(i);
      } else {
        it->count += i.count;
      }
    }
  }
};

void report_disturbance(Report& out, const std::string& name, const Disturbance& d, bool pinned) {
  std::string text;
  std::string json;
  for (const Interrupt& i : d.interrupts) {
    text += std::format("{}{} {}", text.empty() ? "" : ", ", i.count, i.name);
    json += std::format("{}\"{}\": {}", json.empty() ? "" : ", ", i.name, i.count);
  }
  if (!pinned) text = "not measured (not pinned)";
  say(
      std::format("{:<28} {} pauses over {} ns, the longest {} ns; another thread ran {} times; "
                  "interrupts: {}",
                  name, d.pauses.count, kPause, d.pauses.longest, d.switched_out,
                  text.empty() ? "none" : text));
  out.value(name, std::format(R"({{"pauses": {}, "longest": {}, "switched_out": {}, )"
                              R"("interrupts": {}}})",
                              d.pauses.count, d.pauses.longest, d.switched_out,
                              pinned ? "{" + json + "}" : "null"));
}

void report_schedule(Report& out, const std::string& name, Pool pool, const Options& o) {
  const double share = 100.0 * static_cast<double>(pool.undisturbed.size()) /
                       static_cast<double>(pool.latency.size());
  out.row(name + " latency", percentiles(std::move(pool.latency)));
  out.row(name + " undisturbed", percentiles(std::move(pool.undisturbed)));
  out.row(name + " step", percentiles(std::move(pool.service)));
  out.row(name + " writer late", percentiles(std::move(pool.late)));
  say(std::format("{:<28} {} entries at most; {:.2f} % of the entries undisturbed",
                  name + " backlog", pool.backlog, share));
  out.value(name + " backlog", std::to_string(pool.backlog));
  report_disturbance(out, name + " reader", pool.reader, o.cpu.has_value());
  report_disturbance(out, name + " writer", pool.writer, o.writer_cpu.has_value());
}

void measure(const Options& o) {
  if (o.lock_memory && mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
    fail(std::string("mlockall: ") + std::generic_category().message(errno));
  }
  // On isolated CPUs nothing moves a thread off the reader's: this one, idle during a run, goes to
  // the writer's. The threads started from here pin themselves.
  pin(o.writer_cpu);
  Report out;
  out.value("entries", std::to_string(o.entries));
  out.value("repeat", std::to_string(o.repeat));
  out.value("symbols", std::to_string(o.symbols));

  const Platform p = platform(o);
  say(std::format(
      "{:<28} {:.1f} ns per clock read; {:.0f} gaps over 1 us a second, the longest "
      "{} ns",
      "platform", p.read, static_cast<double>(p.gaps.count) / p.seconds, p.gaps.longest));
  out.value("platform",
            std::format(R"({{"clock_read": {:.1f}, "gaps_per_second": {:.0f}, "max": {}}})", p.read,
                        static_cast<double>(p.gaps.count) / p.seconds, p.gaps.longest));
  {
    // 25 live orders per locate: the order table is 192 KiB.
    constexpr std::size_t kSmallLive = kLive / 16;
    const Stream s = make_stream(o.symbols, kSmallLive, o.entries);
    Rig rig({.orders = std::size_t{1} << 12}, o.symbols);
    report_capacity(out, "capacity, small book", play(rig, s, std::nullopt, o));
  }
  const Stream s = make_stream(o.symbols, kLive, o.entries);
  Rig rig({}, o.symbols);
  const double ns = report_capacity(out, "capacity", play(rig, s, std::nullopt, o));

  say(std::format("{:<28} {:>9} {:>9} {:>9} {:>9} {:>9} {:>10}", "ns", "p50", "p90", "p99", "p99.9",
                  "p99.99", "max"));
  struct Load {
    uint64_t percent, burst;
  };
  for (const Load& l : {Load{.percent = 10, .burst = 1}, Load{.percent = 50, .burst = 1},
                        Load{.percent = 80, .burst = 1}, Load{.percent = 50, .burst = 64}}) {
    const Schedule schedule{
        .rate = std::max<uint64_t>(
            1, static_cast<uint64_t>(1e9 / ns * static_cast<double>(l.percent) / 100)),
        .burst = l.burst};
    const std::string name = std::format("{}%{}", l.percent, l.burst == 1 ? "" : " bursts");
    out.value(name + " rate", std::to_string(schedule.rate));
    Pool pool(o.entries * o.repeat);
    for (uint64_t i = 0; i < o.repeat; ++i) pool.add(play(rig, s, schedule, o), schedule);
    report_schedule(out, name, std::move(pool), o);
  }

  const Hot hot = play_hot(rig, s, o);
  say(std::format("{:<28} {:.1f} ns per turn without an entry, {:.1f} ns per entry at capacity",
                  "hot thread", hot.idle_turn, hot.entry));
  out.value("hot thread", std::format(R"({{"idle_turn": {:.1f}, "ns_per_entry": {:.1f}}})",
                                      hot.idle_turn, hot.entry));
  if (!o.json.empty()) out.save(o.json);
}

constexpr const char* kUsage =
    "hft_latency [--entries N] [--platform-ms N] [--repeat N] [--symbols N] [--cpu N] "
    "[--writer-cpu N] [--lock] "
    "[--json FILE]\n";

template <class T>
T number(std::string_view text, uint64_t least, uint64_t most) {
  uint64_t v = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), v);
  if (error != std::errc{} || end != text.data() + text.size() || v < least || v > most) {
    throw std::invalid_argument(std::format("{}: not a number from {} to {}", text, least, most));
  }
  return static_cast<T>(v);
}

Options parse(std::span<char* const> args) {
  Options o;
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view name = args[i];
    if (name == "--lock") {
      o.lock_memory = true;
      continue;
    }
    if (i + 1 == args.size()) throw std::invalid_argument(std::string(name));
    const std::string_view value = args[++i];
    if (name == "--entries") {
      o.entries = number<std::size_t>(value, 50'000, 10'000'000);
    } else if (name == "--platform-ms") {
      o.platform_ms = number<uint64_t>(value, 1, 60'000);
    } else if (name == "--repeat") {
      o.repeat = number<uint64_t>(value, 1, 100);
    } else if (name == "--symbols") {
      o.symbols = number<std::size_t>(value, 1, kLocates);
    } else if (name == "--cpu") {
      o.cpu = number<unsigned>(value, 0, CPU_SETSIZE - 1);
    } else if (name == "--writer-cpu") {
      o.writer_cpu = number<unsigned>(value, 0, CPU_SETSIZE - 1);
    } else if (name == "--json") {
      o.json = value;
    } else {
      throw std::invalid_argument(std::string(name));
    }
  }
  return o;
}

void complain(const char* what) {
  std::fputs("hft_latency: ", stderr);
  std::fputs(what, stderr);
  std::fputs("\n", stderr);
}

}  // namespace

int main(int argc, char** argv) {
  try {
    measure(parse(std::span<char* const>(argv, static_cast<std::size_t>(argc)).subspan(1)));
    return 0;
  } catch (const std::invalid_argument& e) {
    complain(e.what());
    std::fputs(kUsage, stderr);
    return 2;
  } catch (const std::exception& e) {
    complain(e.what());
  }
  return 1;
}

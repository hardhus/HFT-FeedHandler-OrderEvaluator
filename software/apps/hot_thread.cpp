// hft::apps::HotThread: see hot_thread.hpp.
#include "hot_thread.hpp"

#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <expected>
#include <optional>
#include <stop_token>
#include <thread>

#include "hft/csr.hpp"
#include "hft/device.hpp"
#include "hft/driver.hpp"
#include "hft/error.hpp"
#include "hft/event_ring.hpp"
#include "loop.hpp"

namespace hft::apps {

namespace {

Result<void> setup_error(uint32_t what, int error) {
  return std::unexpected(Error{
      .code = Error::Code::kThreadSetup, .addr = what, .value = static_cast<uint32_t>(error)});
}

Result<void> pin(std::jthread& thread, unsigned cpu) {
  if (cpu >= CPU_SETSIZE) return setup_error(0, EINVAL);
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  const int error = pthread_setaffinity_np(thread.native_handle(), sizeof set, &set);
  return error == 0 ? Result<void>{} : setup_error(0, error);
}

std::unexpected<Error> not_caught_up(uint32_t index) {
  return std::unexpected(
      Error{.code = Error::Code::kNotCaughtUp, .addr = csr::kRingDoneIdx.addr(), .value = index});
}

}  // namespace

// ---- the management thread ----

Result<void> HotThread::start() {
  if (go_.load(std::memory_order_relaxed) != Go::kWait) return setup_error(2, EALREADY);
  // It waits for go_ before it touches any part, so it is on its CPU by then.
  thread_ = std::jthread([this](const std::stop_token& stop) { run(stop); });
  Result<void> ready;
  if (options_.cpu) ready = pin(thread_, *options_.cpu);
  if (ready && options_.lock_memory && mlockall(MCL_CURRENT) != 0) ready = setup_error(1, errno);
  go_.store(ready ? Go::kRun : Go::kQuit, std::memory_order_release);
  go_.notify_one();
  if (!ready) thread_.join();
  return ready;
}

void HotThread::finish() {
  if (!thread_.joinable()) return;
  thread_.request_stop();
  thread_.join();
}

bool HotThread::send(HotCommand command, uint32_t value) {
  const bool reset = command == HotCommand::kAfterReset;
  if (management_.under_way == kCommands || (reset && management_.reset_under_way)) return false;
  if (!commands_.try_push({.command = command, .value = value})) return false;
  ++management_.under_way;
  management_.reset_under_way = management_.reset_under_way || reset;
  return true;
}

std::optional<HotReply> HotThread::reply() {
  HotReply r;
  if (!replies_.try_pop(r)) return std::nullopt;
  --management_.under_way;
  if (r.command == HotCommand::kAfterReset) management_.reset_under_way = false;
  return r;
}

bool HotThread::ask_if_reset() {
  if (management_.reset_under_way) return false;
  if (csr::ResetSeen::get(csr::read(*dev_, csr::kResetSeen)) == 0) return false;
  return send(HotCommand::kAfterReset);
}

std::optional<Error> HotThread::error() const {
  if (!hot_.failed.load(std::memory_order_acquire)) return std::nullopt;
  return hot_.error;
}

// ---- the hot thread ----

void HotThread::run(const std::stop_token& stop) {
  go_.wait(Go::kWait, std::memory_order_acquire);
  if (go_.load(std::memory_order_acquire) == Go::kQuit) return;
  while (!stop.stop_requested()) turn();
  [[maybe_unused]] const auto stopped = loop_->stop();
  // The fates of the last orders, for the log.
  if (!hot_.load_error && !loop_->error()) [[maybe_unused]]
    const auto read = read_to_end();
}

void HotThread::turn() {
  hot_.turns.store(hot_.turns.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  if (!hot_.emergency_seen && driver_->emergency_killed()) {
    hot_.emergency_seen = true;
    [[maybe_unused]] const auto stopped = loop_->stop();
  }
  if (HotRequest c; commands_.try_pop(c)) execute(c);
  dev_->poll_hook();
  if (!hot_.load_error && !loop_->error()) take_entry();
}

void HotThread::take_entry() {
  const auto taken = step();
  if (!hot_.reconcile) return;
  if (!taken) {
    end_reconcile(std::unexpected(taken.error()));
  } else if (static_cast<int32_t>(static_cast<uint32_t>(ring_->index()) - *hot_.reconcile) >= 0) {
    end_reconcile(loop_->reconcile_end());
  }
}

Result<bool> HotThread::step() {
  auto taken = loop_->step();
  if (!taken && !hot_.failed.load(std::memory_order_relaxed)) {
    hot_.error = taken.error();
    hot_.failed.store(true, std::memory_order_release);
  }
  return taken;
}

Result<void> HotThread::read_to_end() {
  for (uint64_t left = uint64_t{1} << driver_->config().ring.size_log2; left > 0; --left) {
    const auto taken = step();
    if (!taken) return std::unexpected(taken.error());
    if (!*taken) break;
  }
  return {};
}

Result<void> HotThread::refused(HotCommand command) const {
  if (command == HotCommand::kStop) return {};
  if (const auto& e = loop_->error()) return std::unexpected(*e);
  if (hot_.load_error && command != HotCommand::kAfterReset)
    return std::unexpected(*hot_.load_error);
  if (hot_.reconcile && command == HotCommand::kResume) return not_caught_up(*hot_.reconcile);
  return {};
}

void HotThread::execute(const HotRequest& request) {
  const HotCommand command = request.command;
  if (const auto r = refused(command); !r) {
    answer(command, r);
    return;
  }
  // These end a reconcile that is under way.
  if (hot_.reconcile && (command == HotCommand::kReconcile || command == HotCommand::kAfterReset)) {
    end_reconcile(not_caught_up(*hot_.reconcile));
  }
  if (command == HotCommand::kReconcile) {  // answered when the ring is read to its index
    const auto index = loop_->reconcile_begin();
    if (index) {
      hot_.reconcile = *index;
    } else {
      answer(command, std::unexpected(index.error()));
    }
  } else if (command == HotCommand::kSnapshot) {
    const auto s = driver_->snapshot();
    HotReply r{.command = command, .error = {}, .snapshot = {}};
    if (s) {
      r.snapshot = *s;
    } else {
      r.error = s.error();
    }
    (void)replies_.try_push(r);
  } else {
    answer(command, run_command(request));
  }
}

// The commands that end at once and give no more than an error.
Result<void> HotThread::run_command(const HotRequest& request) {
  switch (request.command) {
    case HotCommand::kStop:
      return loop_->stop();
    case HotCommand::kResume:
      return loop_->resume();
    case HotCommand::kConfirmOpen:
      if (request.value >= loop_->symbols()) {
        return std::unexpected(
            Error{.code = Error::Code::kBadConfig, .addr = 0, .value = request.value});
      }
      return loop_->confirm_open(request.value);
    case HotCommand::kAddBudget:
      return driver_->add_budget(request.value);
    case HotCommand::kAfterReset:
      return after_reset();
    case HotCommand::kReconcile:
    case HotCommand::kSnapshot:
      break;  // execute()'s
  }
  return {};
}

void HotThread::end_reconcile(const Result<void>& result) {
  hot_.reconcile.reset();
  answer(HotCommand::kReconcile, result);
}

Result<void> HotThread::after_reset() {
  // After a load that failed the ring was already read and the orders settled: only load again.
  if (!hot_.load_error) {
    if (auto r = read_to_end(); !r) return r;
    if (auto r = loop_->after_reset(); !r) return r;
  }
  if (auto r = driver_->load(); !r) {
    hot_.load_error = r.error();
    return r;
  }
  hot_.load_error.reset();
  ring_->restart();
  return {};
}

void HotThread::answer(HotCommand command, const Result<void>& result) {
  HotReply r{.command = command, .error = {}, .snapshot = {}};
  if (!result) r.error = result.error();
  (void)replies_.try_push(r);
}

}  // namespace hft::apps

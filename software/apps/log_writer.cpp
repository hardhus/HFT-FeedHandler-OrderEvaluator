// hft::apps::LogWriter: see log_writer.hpp.
#include "log_writer.hpp"

#include <chrono>
#include <cstdint>
#include <format>
#include <ostream>
#include <stop_token>
#include <string>
#include <thread>

#include "log_record.hpp"

namespace hft::apps {

namespace {

std::string now() {
  return std::format(
      "{:%FT%T}Z", std::chrono::floor<std::chrono::microseconds>(std::chrono::system_clock::now()));
}

}  // namespace

LogWriter::LogWriter(LogQueue& queue, std::ostream& out)
    : queue_(&queue), out_(&out), thread_([this](const std::stop_token& stop) { run(stop); }) {}

void LogWriter::finish() {
  if (!thread_.joinable()) return;
  thread_.request_stop();
  thread_.join();
}

void LogWriter::run(const std::stop_token& stop) {
  while (!stop.stop_requested()) {
    drain();
    std::this_thread::sleep_for(kPause);
  }
  drain();  // what came before the stop
  dropped_before(queue_->pushed());
  out_->flush();
}

void LogWriter::drain() {
  LogRecord r;
  bool any = false;
  while (queue_->pop(r)) {
    dropped_before(r.n);
    next_ = r.n + 1;
    *out_ << std::format("{} {}\n", now(), to_string(r));
    any = true;
  }
  if (any) out_->flush();
}

void LogWriter::dropped_before(uint64_t n) {
  if (n == next_) return;
  *out_ << std::format("{} {} records dropped here: the log queue was full\n", now(), n - next_);
  lost_ += n - next_;
  next_ = n;
}

}  // namespace hft::apps

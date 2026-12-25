// hft::apps::LogWriter (audit/25 S4): the thread that turns the hot path's records into text, one
// line each: the time the line was written (UTC), the ring entries taken, what happened. It looks
// at the queue every kPause and is never woken by the hot path, so a line's time is up to about
// that much late; the order events carry the core's own timestamps.
//
// Where records were dropped it writes how many. Stop the hot path thread first, then finish() (or
// the destructor): it writes everything still in the queue, and what was dropped at the end.
#pragma once

#include <chrono>
#include <cstdint>
#include <ostream>
#include <stop_token>
#include <thread>

#include "log_record.hpp"

namespace hft::apps {

class LogWriter {
 public:
  static constexpr std::chrono::milliseconds kPause{1};

  // The queue and the stream outlive the writer; nobody else reads the queue or writes the stream.
  LogWriter(LogQueue& queue, std::ostream& out);
  LogWriter(const LogWriter&) = delete;
  LogWriter& operator=(const LogWriter&) = delete;
  LogWriter(LogWriter&&) = delete;
  LogWriter& operator=(LogWriter&&) = delete;
  ~LogWriter() { finish(); }

  void finish();  // a second call does nothing

  // After finish(). lost: records that found the queue full.
  [[nodiscard]] uint64_t lost() const { return lost_; }

 private:
  void run(const std::stop_token& stop);
  void drain();
  void dropped_before(uint64_t n);  // records next_..n - 1 never came

  LogQueue* queue_;
  std::ostream* out_;
  uint64_t next_ = 0;  // the number the next record should have
  uint64_t lost_ = 0;
  std::jthread thread_;  // last: it uses the others
};

}  // namespace hft::apps

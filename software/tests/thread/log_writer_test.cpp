// hft::apps::LogWriter (audit/25 S4): every record is a line or is counted as dropped, in order,
// whatever the hot path's speed, and finish() leaves nothing behind.
#include "log_writer.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <regex>
#include <sstream>
#include <string>
#include <thread>

#include "log_record.hpp"

namespace hft::apps {
namespace {

struct Seen {
  uint64_t lines = 0;
  uint64_t dropped = 0;
  uint64_t wrong = 0;  // lines of another form, or not the next record
};

// The records are numbered in `taken`; a line of drops moves the number on.
Seen read(const std::string& text) {
  static const std::regex kLine(
      R"(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{6}Z (?:\[(\d+)\] symbol 5: open|(\d+) records dropped here: the log queue was full))");
  Seen seen;
  std::istringstream in(text);
  std::smatch m;
  for (std::string line; std::getline(in, line);) {
    if (!std::regex_match(line, m, kLine)) {
      ++seen.wrong;
    } else if (m[2].matched) {
      seen.dropped += std::stoull(m[2]);
    } else {
      if (std::stoull(m[1]) != seen.lines + seen.dropped) ++seen.wrong;
      ++seen.lines;
    }
  }
  return seen;
}

LogRecord record(uint64_t i) {
  return {.taken = static_cast<uint32_t>(i), .locate = 5, .kind = LogKind::kState};
}

TEST(LogWriter, EveryRecordIsALineOrCounted) {
  constexpr uint64_t kRecords = 20'000;
  const auto queue = std::make_unique<LogQueue>();
  std::ostringstream out;
  LogWriter writer(*queue, out);
  std::jthread hot([&queue] {
    for (uint64_t i = 0; i < kRecords; ++i) queue->push(record(i));
  });
  hot.join();
  writer.finish();
  const Seen seen = read(out.str());
  EXPECT_EQ(seen.wrong, 0U);
  EXPECT_EQ(seen.lines + seen.dropped, kRecords);
  EXPECT_EQ(seen.dropped, writer.lost());
  EXPECT_GE(seen.lines, LogQueue::kSlots);
}

TEST(LogWriter, WritesWhatWasDroppedAtTheEnd) {
  const auto queue = std::make_unique<LogQueue>();
  for (uint64_t i = 0; i < LogQueue::kSlots + 5; ++i) queue->push(record(i));
  std::ostringstream out;
  LogWriter writer(*queue, out);
  writer.finish();
  const Seen seen = read(out.str());
  EXPECT_EQ(seen.wrong, 0U);
  EXPECT_EQ(seen.lines, LogQueue::kSlots);
  EXPECT_EQ(seen.dropped, 5U);
  const std::string text = out.str();
  writer.finish();  // nothing more
  EXPECT_EQ(out.str(), text);
}

// The last records, a kill's among them, are written although nobody calls finish().
TEST(LogWriter, TheDestructorWritesTheRest) {
  const auto queue = std::make_unique<LogQueue>();
  std::ostringstream out;
  {
    const LogWriter writer(*queue, out);
    std::this_thread::sleep_for(3 * LogWriter::kPause);
    for (uint64_t i = 0; i < 100; ++i) queue->push(record(i));
  }
  const Seen seen = read(out.str());
  EXPECT_EQ(seen.lines, 100U);
  EXPECT_EQ(seen.wrong + seen.dropped, 0U);
}

}  // namespace
}  // namespace hft::apps

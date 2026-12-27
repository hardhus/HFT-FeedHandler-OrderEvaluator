// A wait with an end, for the tests with two threads: where the other thread's work never comes
// (a fault in what is tested), the test fails instead of running forever.
#pragma once

#include <chrono>
#include <thread>

namespace hft {

// Until pred() holds; false after ten seconds.
template <class Pred>
[[nodiscard]] bool until(Pred pred) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!pred()) {
    if (std::chrono::steady_clock::now() > end) return false;
    std::this_thread::yield();
  }
  return true;
}

}  // namespace hft

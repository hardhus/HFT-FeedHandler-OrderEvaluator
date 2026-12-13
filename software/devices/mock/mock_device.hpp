// hft::MockDevice (audit/17 section 5 level 1, audit/20): hft::Device as a GoogleMock mock, for the
// library's tests of single register answers: an error bit, a value never reached, a counter that
// carries between two reads. Whole register sequences are checked against the Python models with
// ReplayDevice instead (audit/20 decision 5), so a test here sets only the calls it is about.
#pragma once

#include <gmock/gmock.h>

#include <cstddef>
#include <cstdint>
#include <span>

#include "hft/device.hpp"

namespace hft {

class MockDevice : public Device {
 public:
  MOCK_METHOD(void, csr_write32, (uint32_t addr, uint32_t value), (override));
  MOCK_METHOD(uint32_t, csr_read32, (uint32_t addr), (override));
  MOCK_METHOD(std::span<std::byte>, event_ring_memory, (), (override));
  MOCK_METHOD(uint64_t, ring_iova, (), (const, override));
  MOCK_METHOD(void, poll_hook, (), (override));
};

}  // namespace hft

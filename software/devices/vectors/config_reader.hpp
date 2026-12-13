// The `cfg` lines of a vector file as an hft::Config (audit/20 decision 6). The format is in
// firmware/tb/common/cfg_vectors.py, which writes it from the Python tests' configuration objects.
// Test-side code: errors are vectors::Error naming the line.
//
// The reader is strict, so that a field the writer and the reader name differently shows: every
// key of a line once and no other, every block once (net, ring, feed, each filter), and the order
// path whole or not at all. A value is checked against its C++ type only; what the register can
// take is hft::validate's.
#pragma once

#include <vector>

#include "hft/config.hpp"
#include "vectors.hpp"

namespace hft::vectors {

// The configuration in the lines whose first word is cfg; the other lines are skipped.
Config read_config(const std::vector<Line>& lines);

}  // namespace hft::vectors

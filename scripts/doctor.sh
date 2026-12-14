#!/usr/bin/env bash
# Environment check: PASS/FAIL/INFO per line, exit 1 if a required tool is missing.
set -uo pipefail
cd "$(dirname "$0")/.."
source tools.env
source software/deps.env
fail=0
ok()   { printf '\e[32mPASS\e[0m %s\n' "$*"; }
bad()  { printf '\e[31mFAIL\e[0m %s\n' "$*"; fail=1; }
info() { printf '\e[34mINFO\e[0m %s\n' "$*"; }
ver_ge() { printf '%s\n%s\n' "$2" "$1" | sort -V -C; }   # ver_ge <have> <min>

info "arch: $(uname -m), os: $(. /etc/os-release; echo "$PRETTY_NAME")"
for t in git make g++ perl uv just; do
  if command -v "$t" >/dev/null; then ok "$t"; else bad "$t missing (run: ./scripts/bootstrap.sh)"; fi
done

for h in zlib.h lz4.h; do
  if [[ -f /usr/include/$h ]]; then ok "$h (FST tracing)"; else bad "$h missing (run: just setup)"; fi
done

if command -v verilator >/dev/null; then
  v=$(verilator --version | awk '{print $2}')
  if ver_ge "$v" "$VERILATOR_MIN"; then ok "verilator $v (>= $VERILATOR_MIN)"; else bad "verilator $v < $VERILATOR_MIN"; fi
  case "$(command -v verilator)" in
    "$PWD"/.tools/*) ok "verilator from pinned OSS CAD Suite ($(cat .tools/oss-cad-suite/.hft-version 2>/dev/null))" ;;
    *) info "verilator not from .tools/ ($(command -v verilator))" ;;
  esac
  # C++ co-simulation: find_package(verilator) reads this file from VERILATOR_ROOT.
  vroot=$(verilator --getenv VERILATOR_ROOT 2>/dev/null)
  if [[ -f "$vroot/verilator-config.cmake" ]]; then ok "verilator CMake package ($vroot)"; else bad "verilator-config.cmake missing under '$vroot'"; fi
else
  bad "verilator missing (run: just setup)"
fi

if command -v cmake >/dev/null; then
  cmv=$(cmake --version | awk 'NR == 1 {print $3}')
  if ver_ge "$cmv" "$CMAKE_MIN"; then ok "cmake $cmv (>= $CMAKE_MIN)"; else bad "cmake $cmv < $CMAKE_MIN"; fi
else
  bad "cmake missing (run: just setup)"
fi
# The C++ compiler CMake takes: $CXX, else g++ (CI sets CXX=g++-14: Ubuntu 24.04's g++ is 13).
cxx=${CXX:-g++}
if command -v "$cxx" >/dev/null; then
  # C++23 and every feature the host side uses (software/include/hft/features.hpp, audit/17 K7).
  if err=$(echo '#include "hft/features.hpp"' | "$cxx" -std=c++23 -Isoftware/include -fsyntax-only -x c++ - 2>&1); then
    ok "$cxx $("$cxx" -dumpfullversion) C++23 (hft/features.hpp)"
  else
    bad "$cxx $("$cxx" -dumpfullversion) lacks a C++23 feature the host side uses: $(grep -m1 -o 'error: .*' <<<"$err") (GCC 14 or newer: install g++-14, set CXX=g++-14)"
  fi
else
  bad "$cxx missing"
fi
# GoogleTest source tree for the C++ tests (software/deps.env), unpacked by `just setup`.
gtv=$(cat .tools/googletest/.hft-version 2>/dev/null)
if [[ "$gtv" == "$GOOGLETEST_VERSION" && -f .tools/googletest/CMakeLists.txt ]]; then
  ok "googletest $gtv (.tools/googletest)"
else
  bad "googletest ${gtv:-missing}, want $GOOGLETEST_VERSION (run: just setup)"
fi
# Google Benchmark source tree for the C++ benchmarks (software/deps.env), unpacked by `just setup`.
gbv=$(cat .tools/benchmark/.hft-version 2>/dev/null)
if [[ "$gbv" == "$BENCHMARK_VERSION" && -f .tools/benchmark/CMakeLists.txt ]]; then
  ok "benchmark $gbv (.tools/benchmark)"
else
  bad "benchmark ${gbv:-missing}, want $BENCHMARK_VERSION (run: just setup)"
fi

if [[ -f pyproject.toml ]]; then
  if cv=$(uv run --frozen python -c 'import cocotb; print(cocotb.__version__)' 2>/dev/null); then
    ok "cocotb $cv"
  else
    bad "cocotb not importable (run: just setup)"
  fi
  if rv=$(uv run --frozen python -c 'from importlib.metadata import version as v; print(v("peakrdl-regblock"))' 2>/dev/null); then
    ok "peakrdl-regblock $rv (just gen)"
  else
    bad "PeakRDL not importable (run: just setup)"
  fi
  if fv=$(uv run --frozen ruff --version 2>/dev/null); then
    ok "$fv (just lint)"
  else
    bad "ruff missing (run: just setup)"
  fi
else
  info "pyproject.toml not present yet; skipping Python checks"
fi

# Formal (audit/16 S5, just formal): sby with the yosys-slang front end.
if command -v sby >/dev/null && command -v yosys >/dev/null; then
  if yosys -q -m slang -p 'help read_slang' >/dev/null 2>&1; then
    ok "$(sby --version 2>&1 | head -1), yosys $(yosys -V | awk '{print $2}') with slang (just formal)"
  else
    bad "sby present but the yosys slang plugin does not load (just formal needs it)"
  fi
else
  bad "sby/yosys missing (just formal needs them; run: just setup)"
fi

if command -v gtkwave >/dev/null; then info "gtkwave available"; fi
if command -v surfer  >/dev/null; then info "surfer available"; fi
if command -v verible-verilog-lint >/dev/null && command -v verible-verilog-format >/dev/null; then
  vv=$(verible-verilog-lint --version | awk '/^Version/ {print $2}')
  if [[ "$vv" == "$VERIBLE_VERSION" ]]; then ok "verible $vv"; else bad "verible $vv != pinned $VERIBLE_VERSION (run: just setup)"; fi
else
  bad "verible missing (run: just setup)"
fi
exit $fail

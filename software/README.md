# Host side (C++)

The C++ software that runs the FPGA from the host. Today it holds the host library `libhft` (typed register access
and the driver: the load after reset, the snapshot and the counters), the device interface it runs on, three test
devices, the vector files they play and the tests. The ring consumer, the order path's runtime and the strategies
come in later phases (audit/18, C2 onwards).

C++23 with GCC 14 or newer, built with CMake. GoogleTest and GoogleMock are pinned in [`deps.env`](deps.env) and
built from the source tree `just setup` unpacks into `.tools/googletest` (no network at build time).

## Layout

| Path | Contents |
|------|----------|
| `include/hft/device.hpp` | `hft::Device`: the FPGA as the host sees it (32-bit CSR access, the event ring memory and its bus address, a poll hook). The simulator, the test devices and a board implement it |
| `include/hft/csr.hpp`, `lib/csr.cpp` | `hft::csr`: typed register access (see below) |
| `include/hft/config.hpp`, `lib/config.cpp` | `hft::Config`: what the driver loads (NET, SYMBOL, the ring, FEED, the optional order path) and `validate` |
| `include/hft/driver.hpp`, `lib/driver.cpp` | `hft::Driver`: the load after reset, `cfg_epoch`, the snapshot and the live counters |
| `include/hft/counters.hpp` | `hft::Snapshot` and `hft::LiveCounts` |
| `include/hft/error.hpp`, `lib/error.cpp` | `hft::Error` and `hft::Result<T>` (`std::expected`) |
| `include/hft/features.hpp` | Every C++23 feature the code uses, checked by its feature-test macro: a compiler or library without one stops with the feature's name. A new feature is added here before its first use |
| `include/gen/` | Generated, never edited: the CSR map (`hft_csr.h`, from `firmware/rdl/`) and the ring entry layout (`event_desc.h`); `just gen` writes them, `just gen-check` checks them |
| `lib/` | `libhft` (`hft`): the host library, without exceptions (a test compiles each file with `-fno-exceptions`) |
| `devices/vectors/` | The vector file reader the test devices share, and `read_config` for the `cfg` lines (`hft_vectors`) |
| `devices/mock/` | `hft::MockDevice`: `hft::Device` in GoogleMock, for the driver's error paths (`hft_mock`) |
| `devices/replay/` | `hft::ReplayDevice`: a scenario played into the ring, no simulator (`hft_replay`) |
| `devices/sim/` | `hft::SimDevice`: `HFT_Core` under Verilator (`hft_sim`; only with `HFT_COSIM=ON`) |
| `tests/unit/` | GoogleTest unit tests: the reader, ReplayDevice, the CSR layer, the configuration and the driver (on MockDevice) |
| `tests/replay/` | Tests on the scenarios `replay_vectors.py` and `driver_vectors.py` write, played by ReplayDevice |
| `tests/features/` | `features.hpp` compiled with each feature taken away, one below the version the code needs and at exactly it |
| `tests/san/` | The sanitizer build's own test: ASan, UBSan and libstdc++'s assertions each stop their kind of bug |
| `tests/cosim/` | The co-simulation smoke test on `SimDevice` (only with `HFT_COSIM=ON`) |

Every source file belongs to a CMake target; the selftest `test_every_cpp_file_is_built` checks it, so a file is
neither left unbuilt nor unlinted.

## The host library

Three layers, each on the one below:

- **`hft::Device`**: 32-bit CSR reads and writes, the ring memory, a poll hook. Nothing above it knows which device
  it runs on.
- **`hft::csr`**: every register the library uses, declared once with its address from the generated header
  (`offsetof` into `hft_csr_t`) and its access: a read-only register cannot be written and a write-only one
  cannot be read (neither compiles). Fields come from the generated masks. A 64-bit snapshot counter is read LO then
  HI; a live one HI, LO, HI, again while the two HI differ. A filter is reached by a constant index (one past the
  last does not compile); `SYMBOL`, `LOCATE_ALLOW` and the TX template are written whole from an array of their
  exact length. Waits count reads, not time (`csr::Limits`). The selftest `test_cpp_register_access_matches_the_rdl`
  checks every declaration against the RDL.
- **`hft::Driver`**: `load()` checks the configuration and the ring memory before any access, then runs the core's
  software contract after reset in its order (core README), starting over when `RESET_SEEN` shows a reset hit
  it; without an order path the kill switch stays on. It keeps `cfg_epoch` as the core stamps it.
  `snapshot()` runs the STATS protocol and returns every register of one snapshot; after a timeout it waits for
  the late request before the next one, so two are never in flight. `live_counts()` reads the three live counters.

Errors are values: `hft::Result<T>` is `std::expected<T, hft::Error>`, and an `Error` names its kind, the register
and the value read. The library throws nothing.

## Devices

Tests run against `hft::Device`, so the same host code can run on any of these:

- **ReplayDevice** (`devices/replay/`): the FPGA as a script. It answers the host's CSR accesses from the script
  (a write that is not the next one in the script is an error, `CONS_IDX` excepted: the host writes it at its own
  pace) and writes the script's ring entries into the ring memory as `event_ring_writer` does: slot, `ring_idx` and
  both ctrl bytes with the phase, waiting while the ring is full. It can tear an entry (one 64-byte line visible a
  poll before the other) and checks the host rules: the ring zeroed before the enable, `CONS_IDX` never past the
  entries written whole. No simulator.
- **SimDevice** (`devices/sim/`): `HFT_Core` verilated with its assertions, two clocks and bus models on its ports
  (AXI4-Lite master, AXI4 write slave into host memory, frame injector and capture), with the cocotb builds'
  Verilator flags.
- **MockDevice** (`devices/mock/`): `hft::Device` in GoogleMock. The driver's tests answer one register
  differently and check what the driver does next.
- A board behind PCIe comes in a later phase.

The test devices and the tests report errors with exceptions; the rule "no exceptions, `std::expected`" is for the
host library itself (audit/17 §4).

## Vector files

The C++ side has no golden model: every expected value comes from the Python models of `firmware/tb/model/`,
written into a text file the C++ test plays and compares.

- `firmware/tb/common/replay_vectors.py` writes ReplayDevice's scenario (`replay.vec`): the host's ring bring-up and
  four ITCH packets whose 21 entries wrap a 16-entry ring, two of them torn.
- `firmware/tb/common/driver_vectors.py` writes the driver's scenarios (`driver/*.vec`): a configuration and the
  whole register sequence of its load, the device's answers from the models; and one that reads the counters.
- `firmware/tb/common/cosim_vectors.py` writes the smoke test's scenario (`smoke.vec`): a configuration the driver
  loads into `HFT_Core`, packets through the whole core, a host order, and every expected ring entry, TX frame and
  counter.
- A configuration travels as `cfg` lines (`firmware/tb/common/cfg_vectors.py` writes them, `read_config` reads
  them); a sample with a different value in every field checks the two against each other.

Both formats share one syntax, read by `devices/vectors/`: one command per line, fields separated by spaces, numbers
in hex without `0x`, `#` starts a comment. Each generator's docstring lists its commands and their meaning; it is the
reference. The recipes write the files before each run, so they never go stale.

## Building and testing

| Recipe | What it does |
|--------|--------------|
| `just cpp` | Unit, replay, features and no-exceptions tests (Release, `$HFT_BUILD_DIR/cpp`); arguments go to ctest, e.g. `just cpp -R Driver` |
| `just cpp-san` | The same plus the sanitizer test, with ASan, UBSan (no recovery) and `_GLIBCXX_ASSERTIONS` on every target (Debug, `$HFT_BUILD_DIR/cpp-san`) |
| `just cosim` | `HFT_COSIM=ON`: every test above and the smoke test on two seeds; clang-tidy on the co-simulation files (`$HFT_BUILD_DIR/cosim`) |
| `just lint` | clang-format and clang-tidy on the other C++ files (with the RTL and Python gates) |
| `just fmt` | clang-format in place |

`just ci` runs `cpp-san` and `cosim`. From Windows the same recipes run inside WSL.

## Style and checks

- Google style, 2-space indent, 100 columns: [`.clang-format`](.clang-format). clang-format and clang-tidy are
  pinned in `uv.lock`, so every machine gives the same result.
- [`.clang-tidy`](.clang-tidy): bugprone, cppcoreguidelines, misc, modernize, performance and readability
  checks; every finding is an error. A check is turned off only with its reason in that file, and a
  `NOLINT` names its check and says why.
- `-Wall -Wextra -Werror` on this project's sources; Verilator's generated code and GoogleTest do not get them.

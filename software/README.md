# Host side (C++)

The C++ software that runs the FPGA from the host. Today it holds the host library `libhft` (typed register access,
the driver: the load after reset, the snapshot and the counters, and the event ring's consumer), the device
interface it runs on, three test devices, the vector files they play, the tests and the first benchmarks. The order
path's runtime and the strategies come in later phases (audit/18, C3 onwards).

C++23 with GCC 14 or newer, built with CMake. GoogleTest with GoogleMock and Google Benchmark are pinned in
[`deps.env`](deps.env) and built from the source trees `just setup` unpacks into `.tools/googletest` and
`.tools/benchmark` (no network at build time).

## Layout

| Path | Contents |
|------|----------|
| `include/hft/device.hpp` | `hft::Device`: the FPGA as the host sees it (32-bit CSR access, the event ring memory and its bus address, a poll hook). The simulator, the test devices and a board implement it |
| `include/hft/csr.hpp`, `lib/csr.cpp` | `hft::csr`: typed register access (see below) |
| `include/hft/config.hpp`, `lib/config.cpp` | `hft::Config`: what the driver loads (NET, SYMBOL, the ring, FEED, the optional order path) and `validate` |
| `include/hft/driver.hpp`, `lib/driver.cpp` | `hft::Driver`: the load after reset, `cfg_epoch`, the snapshot and the live counters |
| `include/hft/counters.hpp` | `hft::Snapshot` and `hft::LiveCounts` |
| `include/hft/event_ring.hpp`, `lib/event_ring.cpp` | `hft::EventRing`: the event ring's busy-poll consumer, `hft::Entry` and the run's counts |
| `include/hft/ring_region.hpp`, `lib/ring_region.cpp` | `hft::RingRegion`: page-aligned, zeroed, prefaulted memory for the ring |
| `include/hft/error.hpp`, `lib/error.cpp` | `hft::Error` and `hft::Result<T>` (`std::expected`) |
| `include/hft/features.hpp` | Every C++23 feature the code uses, checked by its feature-test macro: a compiler or library without one stops with the feature's name. A new feature is added here before its first use |
| `include/gen/` | Generated, never edited: the CSR map (`hft_csr.h`, from `firmware/rdl/`) and the ring entry layout (`event_desc.h`); `just gen` writes them, `just gen-check` checks them |
| `lib/` | `libhft` (`hft`): the host library, without exceptions (a test compiles each file with `-fno-exceptions`) |
| `devices/vectors/` | The vector file reader the test devices share, and `read_config` for the `cfg` lines (`hft_vectors`) |
| `devices/mock/` | `hft::MockDevice`: `hft::Device` in GoogleMock, for the driver's error paths (`hft_mock`) |
| `devices/replay/` | `hft::ReplayDevice`: a scenario played into the ring, no simulator (`hft_replay`) |
| `devices/sim/` | `hft::SimDevice`: `HFT_Core` under Verilator (`hft_sim`; only with `HFT_COSIM=ON`) |
| `tests/unit/` | GoogleTest unit tests: the reader, ReplayDevice, the CSR layer, the configuration and the driver (on MockDevice) |
| `tests/replay/` | Tests on the scenarios `replay_vectors.py`, `driver_vectors.py` and `ring_vectors.py` write, played by ReplayDevice |
| `tests/features/` | `features.hpp` compiled with each feature taken away, one below the version the code needs and at exactly it |
| `tests/san/` | The sanitizer build's own test: ASan, UBSan and libstdc++'s assertions each stop their kind of bug |
| `tests/cosim/` | The co-simulation smoke test on `SimDevice` (only with `HFT_COSIM=ON`) |
| `bench/` | Google Benchmark: `EventRing::poll()` (`just bench`) |

Every source file belongs to a CMake target; the selftest `test_every_cpp_file_is_built` checks it, so a file is
neither left unbuilt nor unlinted.

## The host library

Four layers, each on the one below:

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
  `loads()` counts the loads that completed.
- **`hft::EventRing`**: the consumer of the event ring the driver enabled (core README "Ring protocol" and "Host
  rules"). `poll()` waits for entry k in slot k mod N until both 64-byte lines show the pass's phase (two acquire
  loads of the ctrl bytes), copies its 128 bytes and checks them: equal ctrl bytes, version 1, `ring_idx` = the low
  32 bits of k, a kind 1 to 6. It returns `true` with the entry, `false` while the entry is not in memory whole, or
  the error of a broken check, which it then keeps returning: a broken entry is the core's or the memory's fault,
  not a state to read on from. Every `update_every` entries (N/4 by default) it writes `CONS_IDX`, never past an
  entry not read and never while idle. It counts the entries, those with `overflow_before` and each kind;
  `cfg_epoch` is passed on unchecked, because ring order does not keep it monotonic. The hot path allocates nothing,
  throws nothing and makes no virtual call but the `CONS_IDX` write; the polling loop calls `Device::poll_hook()`,
  not `poll()`.

**After every `Driver::load()`, call `restart()` on each `EventRing`.** A load zeroes the ring and enables it again
at entry 0; a consumer that keeps its old index waits on zeroed slots forever, without an error. `restart()` starts
again at entry 0 and forgets the error and the counts.

The two ctrl bytes are there because PCIe does not order the bytes of one write in host memory. The contract
assumes each 64-byte line becomes visible whole, as the NVMe phase-tag pattern does; no specification states it and
it cannot be checked without a board (audit/21 B2).

`hft::RingRegion` maps the ring memory: anonymous `mmap`, zeroed, page aligned (host rule 1 asks 4 KiB), every page
faulted in at creation. The test devices and the benchmarks hold their ring in one, so entries sit on cache lines as
they will on a board. Hugepages come with the hot path work (C6).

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
- `firmware/tb/common/ring_vectors.py` writes `EventRing`'s scenario (`ring.vec`): 72 entries, four passes of a
  16-entry ring, every kind, both `overflow_before` sources (a packet and an order lost), `cfg_epoch` going back in
  ring order, and seven torn entries in both directions, on the first pass and after the wraps. The replay test reads
  it at eight paces and `update_every` values and compares every entry byte for byte.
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
| `just bench` | The benchmarks in Release (`$HFT_BUILD_DIR/bench`), the results also in `results.json`; fails if a benchmark's own check failed. Arguments go to the benchmark, e.g. `just bench --benchmark_filter=PollEmpty` |
| `just lint` | clang-format and clang-tidy on the other C++ files (with the RTL and Python gates) |
| `just fmt` | clang-format in place |

`just ci` runs `cpp-san` and `cosim`. Every build compiles the benchmarks; only `just bench` runs them, and their
numbers are not a gate. From Windows the same recipes run inside WSL.

## Style and checks

- Google style, 2-space indent, 100 columns: [`.clang-format`](.clang-format). clang-format and clang-tidy are
  pinned in `uv.lock`, so every machine gives the same result.
- [`.clang-tidy`](.clang-tidy): bugprone, cppcoreguidelines, misc, modernize, performance and readability
  checks; every finding is an error. A check is turned off only with its reason in that file, and a
  `NOLINT` names its check and says why.
- `-Wall -Wextra -Werror` on this project's sources; Verilator's generated code, GoogleTest and Google Benchmark do
  not get them.

# Development guide

The project runs in simulation only; no FPGA board is required. Every command goes through
[`just`](https://just.systems). Run `just` with no arguments to list the recipes.

## Environments

| Where | Role | What runs there |
|-------|------|-----------------|
| Windows 11 | Editing, Vivado (optional) | `just <recipe>`: simulation recipes are forwarded to WSL; Vivado recipes run natively |
| WSL 2 (Debian 13) | Lint and simulation | Pinned OSS CAD Suite (Verilator), Verible, uv-managed Python (cocotb, pytest) |
| Raspberry Pi 5 (64-bit Pi OS) | Second Linux target (arm64); later the isolated-core host for C++ | Same flow as WSL |
| Any other x86_64/arm64 Debian or Ubuntu | Same flow as WSL | |

Pinned tool versions live in [`tools.env`](../tools.env), the C++ side's libraries (GoogleTest, Google Benchmark) in
[`software/deps.env`](../software/deps.env), and Python dependencies in `pyproject.toml` and `uv.lock`. The two
`.env` files are separate on purpose: `tools.env` enters every simulation build's hash (see below), and a C++ library
bump must not rebuild the RTL tests. Everything is installed inside the repo (`.tools/`, `.venv/`), and nothing is
installed system-wide except a few apt packages.

## Setup

### Linux, WSL or Raspberry Pi 5

```bash
git clone https://github.com/hardhus/HFT-FeedHandler-OrderEvaluator.git
cd HFT-FeedHandler-OrderEvaluator
./scripts/bootstrap.sh     # apt prerequisites (asks for sudo once), uv, just, pinned tools, Python env
just ci                    # doctor + gen-check + lint + formal + test + cpp-san + cosim + test-long + coverage
```

`bootstrap.sh` installs uv and just into `~/.local/bin` and then runs `just setup`. It is idempotent: a second run
downloads nothing. The OSS CAD Suite archive is about 700 MB. Unpacking it takes a few minutes, longer on `/mnt/d`
and on the Pi.

The Pi needs the **64-bit** OS (`uname -m` must print `aarch64`).

### Windows

Requirements: WSL 2 with a Debian distro, plus [just](https://just.systems) and Git on Windows.

```powershell
just setup      # runs ./scripts/bootstrap.sh inside WSL
just ci
```

Optional per-machine settings go in `.env.local` (git-ignored). Copy them from [`.env.example`](../.env.example):

| Variable | Meaning |
|----------|---------|
| `VIVADO` | Path to `vivado.bat` if it is not on `PATH` |
| `HFT_WSL_DISTRO` | WSL distro used by forwarded recipes (default `Debian`) |
| `HFT_BUILD_DIR` | Absolute build output directory (default `<repo>/build`) |

Forwarded recipes keep every argument as typed, from PowerShell or Nushell: `just test -k "a or b"` selects with
`a or b`. The recipes that take arguments hand them to WSL through an environment variable, not a command line
(`wsl_run` in the justfile); `just forward-check`, part of the Windows `just doctor`, sends quotes, `$`, `*`, a
trailing `\`, an empty argument and `;` through and compares.

## Daily flow

```bash
just lint                 # Verilator -Wall + Verible lint + format check, ruff on the Python (blocking)
just fmt                  # format every file under the lint gate in place (not generated SV files)
just gen                  # regenerate the CSR outputs (hft_csr.rdl) and the event descriptor outputs (event_desc.toml)
just gen-check            # fail if a generated file differs from a fresh `just gen` (part of `just ci`)
just test                 # the cocotb tests, in parallel, without the long ones
just test-long            # the long tests only (marker long): minutes each; `just ci` and GitHub run them
just cosim                # C++ co-simulation: HFT_Core under Verilator (CMake), two scenarios against Python vectors
just cpp                  # the C++ tests without a simulator (unit, replay, fuzz, features.hpp); args go to ctest
just cpp-san              # the same with ASan, UBSan and libstdc++'s assertions, plus the sanitizer test
just cpp-tsan             # the C++ tests with several threads, with ThreadSanitizer
just cpp-fuzz             # the C++ robustness tests on new random input, a minute each (`just cpp-fuzz 600` for longer)
just cpp-coverage         # what of the C++ library and the strategies those tests reach (lines, branches, conditions)
just cpp-latency          # the C++ loop's latency as a distribution; `just pi-latency` on isolated CPUs of a Pi 5
just test-one reset_sync  # tests matching a name (pytest -k)
just test-one net_model   # golden-model self-tests only (no simulator, seconds)
just waves reset_sync     # re-run with FST tracing and print the .fst paths
just itch-real            # real Nasdaq data: the models, the C++ book and the strategies (downloads into build/itch-real, ~10 min)
just itch-real-rtl        # real Nasdaq data through itch_decoder and the system test (see below)
just latency              # the latency tables of the last tc_latency_report runs (build/latency_report.md)
just coverage             # merge every run's coverage, map the audit/04 crosses (`just ci`: --strict)
just formal               # the formal proofs and their mutants (see below); `just formal deep` adds a long BMC
just stress               # the clock-ratio matrix and the full-length line-rate tests (not in `just ci`)
```

`just lint` covers:
- **Verilator `-Wall` + Verible:** every module in `common.f`, `core.f`, `csr.f` and `top.f` (each as its own
  top, with the lists it needs) and the OOC synthesis harnesses in `synth_ooc*.f`. Packages (`*_pkg.sv`) are not a
  top of their own: Verilator checks them through their users. One top need not use every `hft_pkg` constant, so
  that warning is waived for `hft_pkg`; the selftest `test_every_package_constant_has_a_user` checks that every
  constant has a user somewhere. `HFT_Core` is linted twice: at its default `RING_DATA_W` (512, what the system
  tests run) and at 128, so a width not passed down to the ring writer shows as a width mismatch;
- **Verilator only:** the generated files under `rtl/core/gen/` (they are never restyled by hand; their waivers in
  `firmware/lint/waivers.vlt` match file, rule and message);
- **Verible only (lint + format):** the XPM wrappers in `xilinx.f` (Verilator cannot compile XPM), the SVA checkers
  in `sva*.f` and the self-checking SV testbenches in `firmware/tb/sv/`;
- **ruff:** `ruff format --check` and `ruff check` on every Python file git tracks. The settings are in
  `pyproject.toml` (`[tool.ruff]`: 120 columns; an explicit rule set, ruff's classic default plus import sorting, so
  a ruff upgrade does not widen the gate). ruff is a dev dependency pinned in `uv.lock`, so `just setup` and CI
  install the same version everywhere, and `just doctor` reports it. `just fmt` formats and sorts the imports.
- **clang-format + clang-tidy:** every C++ file under `software/` except the generated headers (`just cpp-files`
  prints the list). The settings are `software/.clang-format` and `software/.clang-tidy` (each disabled check with
  its reason); both tools are pinned in `uv.lock`. clang-tidy needs a compile database: `just lint` configures
  `software/` without building it (`$HFT_BUILD_DIR/lint/cmake`). The co-simulation files need Verilator's build, so
  `just cosim` runs clang-tidy on them instead. `just fmt` runs clang-format in place.

The SV list comes from the filelists (`just sv-files` prints it), so a new file is linted as soon as it is listed.

Build outputs go to `build/` (the simulator builds to `$HFT_BUILD_DIR` if `.env.local` sets it; on WSL a path on
the WSL disk is much faster than `/mnt/d`, see `.env.example`):
- `build/sim/<top>_<hash>/` holds one cocotb build per configuration, with one `run_<hash>/` per runtime environment;
- `build/svtb/` holds SV-testbench builds;
- `build/cosim/` holds the co-simulation vectors (`smoke.vec`, `lost.vec`, `replay.vec`) and its CMake build;
- `build/cpp/` and `build/cpp-san/` hold the C++ test builds without the simulator, each with its `replay.vec`;
- `build/cpp-coverage/` holds the C++ tests' coverage build and its report;
- `build/test-results.xml` is the JUnit report.

### Builds, seeds and reproducing a failure

- **Builds are reused.** The build directory name hashes the toplevel, parameters, defines, flags, every source file
  and `tools.env`. Changing any of them gives a new directory; an unchanged configuration is not recompiled. Old
  directories pile up; `just clean` removes them.
  The hash covers every file of the filelists a build uses, so editing any file in `common.f` (or `sva.f`) rebuilds
  every test that uses that list. Expect a cold `just test` after such a change. Core assertions therefore live in
  their own list: a build with `core.f` also compiles `sva_core.f` (`SVA_FOR` in `runner.py`), and editing them
  rebuilds only the core tests.
  For reference (WSL, 2 workers, 173 tests after F2): a warm `just test` takes about 2.3 minutes. After F5
  (235 tests) a full `just ci` takes about 11.5 minutes on WSL and 12 minutes on the Raspberry Pi 5; the longest
  entries are the two `tc_rx_csr_random` runs (2000 frames with commits and snapshots, about 75 s each). The longest test
  is `tc_random_golden` (10⁴ frames, about 50 s); the cocotb harness runs about 6k cycles/s.
  After F3 (338 tests), with the builds reused, the test phase of `just ci` takes about 7 minutes on WSL. The longest
  entries are `tc_rx_csr_random` (about 70 s per run), `tc_feed_random` (2000 feed frames with resyncs and
  snapshots, about 55 s per run) and the `hft_csr_wrap` directed group (up to 46 s per profile); the MoldUDP64
  unit tests `tc_line_rate_b2b` and `tc_random_golden` (10⁴ packets) take about 35 s each. Right after a WSL
  restart (cold file cache) the same run took 4 minutes. A cold build of all F1 tests took 10 to 36 minutes on
  `/mnt/d`, mostly I/O wait; see Troubleshooting for a faster build directory.
  After F4 (464 tests) a full `just ci` takes about 15 minutes on WSL (test phase 14 minutes, builds reused). The
  longest entries are the `hft_csr_wrap` directed groups (80 to 130 s per profile), `tc_random_golden` of
  `eth_ip_udp_rx` (about 110 s), `tc_rx_csr_random`, `tc_feed_random` and `tc_itch_random` (2000 frames each, 75
  to 95 s per run); the ITCH unit test `tc_random_golden` (10⁵ messages) takes about 50 s. A change to
  `sva_core.f` or `core.f` rebuilds every core build: about 30 minutes for the whole suite on WSL.
  After F6 (643 tests and 2 `long` ones): on the Raspberry Pi 5 `just ci` runs the tests in 19.5 minutes and the
  long tests in 11.4; on GitHub the x64 job takes about 23 minutes. The two `test_ring_lossless_ordering` entries
  (10⁶ and 10⁵ entries, 800 and 350 s on WSL) are the `long` tests: `just test` leaves them out, `just test-long`
  and `just ci` run them. The longest daily entries are the `hft_csr_wrap` directed groups (60 to 100 s per
  profile), `tc_itch_random` with the ring (55 to 60 s per run), `tc_rx_csr_random` and the system directed group
  (about 55 s, with the 10⁴-message ring replay). Builds in the WSL home: a cold `rx_csr_top` build and a
  `tc_itch_random` run together took 150 s.
  After F7 (904 tests and 2 `long` ones): on GitHub the x64 `ci` job takes about 37 minutes and the arm64 one about
  25; the Raspberry Pi 5 ran `just ci` in about 13 minutes plus 12 for the long tests (at S8). The longest daily
  entries are the `hft_csr_wrap` directed groups (about 4.5 minutes per profile on a 2 GB WSL), the system order
  tests and the order blocks' `tc_random_golden` runs. `tc_real_order` (real Nasdaq windows through the order
  path, both sources) takes about 27 minutes on WSL with one worker; it runs in the `itch-real-rtl` workflow. On a
  WSL with 2 GB of RAM a single Verilator build of a core test takes 1 to 5 minutes, so mutation runs
  (`audit/f7-mutasyon/s10_mut.py`, 53 mutants) take several hours.
  After F8 (924 tests, 2 `long` ones and the 2 co-simulation tests): on GitHub the x64 `ci` job takes about 29
  minutes and the arm64 one about 26, `itch-real-rtl` 33 to 35. The Raspberry Pi 5 runs `just ci` in about 12
  minutes for the tests plus 12 for the long ones; a 2 GB WSL takes about 39 plus 22. The co-simulation's own
  `ctest` takes 3 seconds once built. The F8 mutation run (`audit/f8-mutasyon/s9_mut.py`, 62 mutants) took
  2.5 hours on WSL.
  After F9 (998 tests, 2 `long` ones, the 2 co-simulation tests, `just formal` and `just coverage --strict`): on
  GitHub the x64 `ci` job takes about 34 minutes and the arm64 one about 32. The Raspberry Pi 5 runs the tests in
  about 15 minutes plus 14 for the long ones; WSL, with the builds reused, takes 66 minutes in all (36 for the tests,
  20 for the long ones). `just formal` takes about 5 minutes on the Pi and 8 on WSL, the mutants most of it.
  `just stress` (24 runs) takes 36 minutes on WSL; `itch-real-rtl` 79, most of it `test_itch_decoder_real` (every
  message of a range, about 59 minutes per source; the two sources run side by side).
  The F9 mutation run (`audit/f9-mutasyon/s7_mut.py`, 14 mutants) takes about 33 minutes on WSL, 20 of them for
  `lat_packer`, whose stage rebuilds every core test it needs.
  After C0 (999 tests, 2 `long` ones, `just cpp-san` and `just cosim` with 58 and 57 C++ tests, about 3 seconds
  each once built): on GitHub the x64 `ci` job takes about 31 minutes and the arm64 one about 33. The Raspberry Pi 5
  runs the tests in about 15 minutes plus 14 for the long ones; WSL about 30 plus 15.
  After C1 (1003 tests, `just cpp-san` and `just cosim` with 128 and 127 C++ tests): the x64 `ci` job about 39
  minutes and the arm64 one about 25; the Pi 15 plus 14, WSL 34 plus 21. The C1 mutation gate
  (`audit/c1-mutasyon/s7_mut.py`, 28 mutants) takes about 25 minutes on WSL, 6 of them for its co-simulation mutant.
  After C2 (1010 tests, `just cpp-san` and `just cosim` with 163 and 162 C++ tests): the x64 `ci` job about 42
  minutes and the arm64 one about 38; the Pi 15 plus 14, WSL 30 plus 20. The C2 mutation gate
  (`audit/c2-mutasyon/s7_mut.py`, 33 mutants) takes about 30 minutes on WSL; build its co-simulation once first
  (`HFT_BUILD_DIR=$PWD/build/c2-mut just cosim`), so no mutant waits on a first Verilator build.
  After C3 (1023 tests, `just cpp-san` and `just cosim` with 203 and 202 C++ tests): the x64 `ci` job about 32
  minutes and the arm64 one about 29; the Pi 14 plus 14, WSL 33 plus 17. The C3 mutation gate
  (`audit/c3-mutasyon/s9_mut.py`, 40 mutants, under `build/c3-mut`) takes about 45 minutes on WSL, its first
  build and its co-simulation mutant (about 7) included.
  After C4 (1108 tests, `just cpp-san` and `just cosim` with 257 and 256 C++ tests): the x64 `ci` job about 41
  minutes and the arm64 one about 31; the Pi 15 plus 14, WSL 25 plus 15. The C4 mutation gate
  (`audit/c4-mutasyon/s9_mut.py`, 68 mutants, under `build/c4-mut`) takes about 30 minutes on WSL once its builds are
  warm. Run one gate at a time: two side by side ran an 8 GB machine out of memory.
  After C5 (1207 tests, `just cpp-san` and `just cosim` with 305 and 304 C++ tests): the x64 `ci` job 36 to 61
  minutes and the arm64 one about 50; the Pi 15 plus 14, WSL 25 to 26 plus 19 to 21. The C5 mutation gate is
  `audit/c5-mutasyon/s9_mut.py` (84 mutants, under `build/c5-mut`).
  After C6 (1239 tests, `just cpp-san` and `just cosim` with 362 and 370 C++ tests, `just cpp-tsan` with 28): the x64
  `ci` job 44 to 63 minutes and the arm64 one 56 to 66, about 30 of them in `cpp-san`; the Pi 15 plus 14, WSL 38 plus 15.
  The C6 mutation gate is one script per step, `audit/c6-mutasyon/s1.sh` to `s8.sh` (135 mutants).
- **Every run has a seed.** Each test prints a line such as
  `[hft] reset_sync seed=1302067203 build=reset_sync_33b5cad549 ... (rerun: HFT_SEED=1302067203)`.
  The seed drives cocotb's `random` and Verilator's randomized initial state (`--x-initial unique`): flops without a
  reset start with random values, so a missing reset shows up as a failure.
  To replay a failure exactly: `HFT_SEED=<seed> just test-one <name>`.
- **Failures carry their own diagnosis.** A failed cocotb run reports its seed, its environment, the log path
  (`build/sim/<build>/run_<env>/sim.log`, kept on disk) and the simulator's error lines, e.g. the failing SVA. This
  appears in the pytest summary and in `build/test-results.xml`. The report lists every failed cocotb test; the
  assertion and error details are capped at 12 lines (`HFT_LOG_LINES=<n>` to change it, or read `sim.log`).
- **No silent passes.** A cocotb run that passed still fails when:
  - it ran no test (a `testcase` filter that matches nothing);
  - a requested test did not run;
  - its log reports `Assertion failed` or `%Error` (`runner.run_problems`).
  
  `run_svtb` rejects a PASS line printed after such an error. Selftests check that:
  - every `tc_*` coroutine carries `@cocotb.test`;
  - every `LONG_TESTS` name exists;
  - every RTL and SVA file is in exactly one filelist.
  
  `just lint` fails on a missing filelist.
- **Assertions (SVA):** `firmware/filelists/sva.f` (protocol checkers in `firmware/tb/sva/` plus binds) is compiled
  into every cocotb build, and `sva_core.f` into every build that uses `core.f`. A failing assertion stops the
  simulation. The checkers themselves are tested in `tb/unit/test_sva_checkers.py`: an SV testbench drives each
  checker directly, stays quiet on legal traffic, and violates each property once. Inside a DUT test the cocotb
  checks often see a fault one edge before the assertion, and the next test's reset then disables it.
- **Parallel runs:** `just test` uses `pytest -n auto --dist loadgroup`.
  - The number of workers and of compile jobs comes from one budget: min(CPUs, available RAM / 600 MB).
    Under WSL the budget is capped at 2. Override it with `HFT_JOBS=<n>` (environment or `.env.local`).
  - A per-build file lock means a build is compiled once even if several workers need it.
  - If a test module passes some settings only as environment variables (for example the clock ratio), it lists them
    in `RUNTIME_PARAMS`, so all values share one build.
- **CDC jitter mode:** tests of clock-domain-crossing blocks also run with the `HFT_SIM_CDC_JITTER` define. In that
  mode, `sync_bit` captures bits that change close to a clock edge one cycle late, at random, which models
  metastability. Without it, a non-gray multi-bit crossing passes simulation; with it, the test fails.

### Test helpers (`firmware/tb/common/`)

| Module | Purpose |
|--------|---------|
| `runner.py` | `run_cocotb(toplevel, filelists, test_module, parameters, defines, extra_env, sva=True)` |
| `svtb.py` | `run_svtb(top, filelists, tb_files)`: self-checking SV testbench under Verilator `--binary --timing`. The TB must print one `HFT_TB_RESULT: PASS/FAIL` line |
| `clocks.py` | `start_clock(sig, period_ps, jitter_pct)`, plus clock-ratio profiles selected by `RATIO` (`same`, `net2host`, `host2net`, `jitter`) |
| `scoreboard.py` | In-order scoreboard (catches loss, duplication and reordering) |
| `coverage.py` | `Coverage(name, required_bins)`: `hit(bin)` (an unknown bin fails at once), `check(out_dir)` writes `coverage.json` and fails if a required bin is empty |
| `axil.py` | `AxilDriver`: AXI4-Lite manager for what cocotbext-axi does not do (W before AW, garbage after each handshake, random `bready`/`rready`, many requests in flight) |
| `csr_env.py` | `hft_csr_wrap` harness shared by its unit test and the system test: NET and FEED configurations and commits, the `cfg_*` atomicity monitors, resync requests (none lost, merged per transfer), the counter snapshot and its model (feed state included) |
| `itch_real.py` | Real Nasdaq data: `load()` the manifest, `fetch(src)` the range into `build/itch-real/` (SHA-256 checked, one download per source even with parallel workers), `messages(path)` and `packets(path)` (the MoldUDP64 packing every real-data test uses) |

### Generated CSR code (F5)

The register map has one source, [`firmware/rdl/hft_csr.rdl`](../firmware/rdl/hft_csr.rdl). `just gen` runs
PeakRDL through `scripts/gen_csr.sh` (the only place it is called; options in `firmware/rdl/peakrdl.toml`) and
writes `firmware/rtl/core/gen/`, `software/include/gen/hft_csr.h` and `firmware/rdl/hft_csr.md`. These files are
committed, so the Vivado flow on Windows needs no Python, and never edited by hand. `just gen-check` regenerates
into a temporary directory and fails on any difference: an RDL change without `just gen`, or a hand edit of a
generated file. The output is byte-identical on x86_64 and arm64.

To change the map: edit the RDL, `just gen`, update the hand-written address table in
`tb/selftest/test_csr_map.py` and `tb/selftest/csr_header_check.cpp` (they are independent of the RDL on purpose,
so an unintended shift fails), then `just fmt lint test`.

### Golden models (`firmware/tb/model/`) and coverage

- `csr.py` is the register model: it compiles the RDL with `systemrdl-compiler` (not the generated SV) and
  answers each access like the block should (read data, `OKAY`/`SLVERR`, `wstrb`, singlepulse fields).
- `net.py` is the reference for `eth_ip_udp_rx`, in pure Python. `expect(frame, tuser, cfg)` parses the frame with
  scapy and applies the receive rules in the documented priority order. It never uses the RTL's byte offsets, so
  the model and the DUT cannot share a byte-order mistake. Frame builders and `random_traffic()` produce the
  stimulus, each frame tagged with the outcome the generator meant.
- `tb/selftest/test_net_model.py` tests the model without a simulator (`just test-one net_model`):
  - hand-written hex frames whose checksums were summed by hand;
  - every pair of faults, for the priority order;
  - the reason codes against `hft_pkg.sv`;
  - that the generator's intent and the model agree on 2000 random frames.
- `mold.py` is the reference for `moldudp64_rx`, also pure Python. `expect(payload, abort, filter_idx, cfg, state)`
  applies the MoldUDP64 rules to the byte string, with no notion of beats or lanes. Packet builders, a hand-written
  ITCH 5.0 length table and `random_feed()` (round-robin categories, so coverage does not depend on the seed)
  produce the stimulus. `tb/selftest/test_mold_model.py` (`just test-one mold_model`) checks hand-written packets,
  every pair of faults for the priority, the status codes against `hft_pkg.sv`, the 2⁶⁴ wrap and the generator.
  The system test chains the two models: the F2 model's payload, abort and filter index go into `mold.expect`.
- `itch.py` is the reference for `itch_decoder`, also pure Python: the 23 TotalView-ITCH 5.0 types written out from
  the specification (a page number on every line), `encode`/`decode`, `classify` and `expect(msg, cfg, bitmap)`
  (class, outcome and the normalized event). `itch_stream()`/`random_itch()` produce real messages in 106
  round-robin categories; `mold.random_feed(..., msg_source=...)` packs them into MoldUDP64 packets.
  `tb/selftest/test_itch_model.py` (`just test-one itch_model`) checks hand-written hex messages for every type,
  the class, outcome and type codes against `hft_pkg.sv`, the length table against `mold.py` and the field layout.
  The system test chains all three models (F2 → F3 → F4).
- **Coverage is a gate.** `tc_random_golden` hits named bins (reasons, last-beat cases, MAC classes, filter
  entries, back-to-back pairs, gaps) and fails if a required bin stays empty. The MoldUDP64 and ITCH
  `tc_random_golden`, `tc_rx_csr_random`, `tc_feed_random` and `tc_itch_random` have their own gates. The counts are written to
  `coverage.json` in the test's run directory. Bins are not removed to make a test pass.

### Real Nasdaq data (`firmware/tb/data/itch_real.toml`)

The real-data tests (marker `real`) read the start of real trading days from Nasdaq's public TotalView-ITCH 5.0
samples. The files carry no license to redistribute them, so the data never enters the repository, a CI cache or an
artifact. The manifest names, per source, the URL, a byte range of the compressed file, the SHA-256 of that range,
the expected results (`expect`) and the windows of the system test (`system`). `fetch()` downloads the range with an
HTTP Range request and checks the hash; the file stays in `build/itch-real/` while its hash matches. A hash that does
not match after a fresh download means the file on the server changed, and the test fails.

- `just test` deselects the marker (`-m 'not real'` in `pyproject.toml`), so it never needs the network.
- `just itch-real` (`firmware/tb/real/`): the ITCH and Mold models on every message, with order-book consistency
  checks, and the C++ book: `book_real.py` runs the Python book model over the range and writes the ring entries and
  the model's summaries, then `hft_book_real` (built by the recipe in Release) plays them into `hft::Book` and
  compares. `loop_real.py` and `hft_loop_real` do the same for the strategies' loop on six stocks. About 10 minutes
  on WSL with the data downloaded; CI job `itch-real` on every push (5 to 8 minutes). The
  C++ side takes up to 1.7 GiB of memory, so it runs one source at a time. Its entry files (over 1 GiB a source) are
  deleted on success; after a failure they stay, and the message gives the command that runs the C++ side again.
- `just itch-real-rtl` (`tc_real_itch` of `test_itch_decoder` and `test_rx_csr`): `itch_decoder` on every message
  of each range at line rate, and the system test on the `system` windows (the whole range would take hours
  there). On the GitHub runners the four run in parallel: `itch_decoder` takes 25 (arm64) to 42 (x64) minutes per
  source and the system windows 4 to 9 minutes, so a whole run takes 26 to 43 minutes. On WSL the system windows
  take 6 to 7 minutes and `itch_decoder` runs at about 2400 messages per second (about 75 minutes per source). Run it once per phase: Actions > itch-real-rtl > Run workflow (a workflow
  of its own, so pushes do not cancel it).

Adding a source:
1. `python firmware/tb/common/itch_real.py URL LAST` downloads bytes 0..LAST of the file and prints the `range` and
   `sha256` lines. The range must start at 0 (the gzip header).
2. Add a `[[source]]` entry with those lines and `status = "active"`, then run `just itch-real`: the new source
   fails and prints its measured `[source.expect]`. Check the numbers, then paste them.
3. Choose the `system` windows (`[first packet, packets]`): the start of the day, then a window at an open.

Retiring a source (its URL is gone or its file changed): set `status = "retired"` and a `note` with the date and the
reason, and keep the entry with its hash and results as the record; a retired source is never downloaded and its
tests skip with the note. Then add a new source as above and update the table in the README.

AXI/AXI-Stream drivers come from [cocotbext-axi](https://github.com/alexforencich/cocotbext-axi). It works with
cocotb 2.1 but emits `DeprecationWarning`s.

Open waveforms with GTKWave or Surfer. Both ship with OSS CAD Suite and open through WSLg, for example
`.tools/oss-cad-suite/bin/surfer build/sim/.../dump.fst`. Any Windows viewer works too.

### C++ tests (`just cpp`, `just cpp-san`, `just cpp-tsan`)

The host side (`software/`, see [`software/README.md`](../software/README.md)) is one CMake project; its tests run
through ctest and need no simulator:
- **unit** (`tests/unit/`): the vector reader, `ReplayDevice`, the CSR layer, the configuration, the driver's
  error paths and order path commands on `MockDevice` (GoogleMock), `RingRegion` and `EventRing`'s mechanics on
  hand-written entries, `OrderGateway` (the mailbox writes, the fates, reconcile, the step after a reset) on
  GoogleMock with a real ring, `hft::itch` on hand-written messages, `OrderTable` and `Book` (every rule, 40 levels
  a side), the strategies, their parts and `Loop`, GoogleTest;
- **replay** (`tests/replay/`): the scenarios the Python side writes from its models, played by `ReplayDevice`:
  the ring (`replay_vectors.py`: wrap, torn entries, a full ring, the host's ring rules), the driver
  (`driver_vectors.py`: each configuration's whole load sequence, and the counters), `EventRing`
  (`ring_vectors.py`: four passes of every kind, read at eight paces, byte for byte), `OrderGateway`
  (`order_vectors.py`: orders, cancels, lost rejects and reconciles, by hand and at random, every fate and counter from
  the models), `Book` (`book_vectors.py`: every message type, integrity error, loss and full
  capacity by hand, and random streams of good and bad messages on shallow and deep books; every event from the model)
  and `Loop` (`loop_vectors.py`: closed-loop scripts, every register access and the strategies' state from the models);
- **robustness** (`tests/fuzz/`): random input, also what the core cannot write: broken ring bytes into `EventRing`; messages
  of every kind with wrong fields, and noise, into `hft::itch`, `Book` and `TradingState`; order entries that name
  no order into `OrderGateway`; all of these into a `Loop` with both strategies. There is no model behind them: they
  check what must always hold (the book agrees with itself and with its events, every order has one fate, no account
  passes its limit, an error is kept, and after one the loop stays killed). The replay tests check the values;
- **hot path** (`tests/hotpath/`): `Loop` and `HotThread` play the strategies' scripts, error paths and commands
  included, while `malloc` and its family are counted, a seccomp filter ends the process at a system call, and
  `getrusage` gives the page faults and waits. All must be 0. The first run, which faults the code in, is not counted.
  The sanitizer builds leave it out;
- **threads** (`tests/thread/`): `SpscQueue`, `EventRing` read while another thread writes it, the emergency kill,
  `HotThread` and `LogWriter`. Every wait in them ends after 10 seconds (`until.hpp`), so a lost entry fails the test;
- **no exceptions** (`lib.no_exceptions.*`): each `libhft` source compiled once more with `-fno-exceptions`;
- **features** (`tests/features/`): `include/hft/features.hpp` compiled with each feature removed, one below the
  version it needs and at exactly it, so every check is shown to stop the build.

`just cpp` writes the replay, driver, ring, order, book and loop vectors, builds in Release and runs them in seconds;
arguments go to ctest (`just cpp -R Replay`, `just cpp --output-on-failure`). `just cpp-san` builds every target,
GoogleTest included, in Debug with `-fsanitize=address,undefined -fno-sanitize-recover=all` and `-D_GLIBCXX_ASSERTIONS`, and adds the
sanitizer test (`tests/san/`): a heap overflow, a signed overflow and a vector index past the end must each stop
the program with its own tool's message. `just ci` runs `cpp-san` and `cpp-tsan`; `just cosim` runs the plain tests as well.

`just cpp-tsan` runs the tests with several threads under ThreadSanitizer. It starts them with `setarch -R`, because GCC
14's ThreadSanitizer often does not start with address randomization, and builds without `_FORTIFY_SOURCE`, which hides
`memcpy` from it on Ubuntu; its own test checks that a race is stopped. The Pi 5's kernel has 47-bit addresses, where it
cannot start: the recipe says `NOT RUN` and passes, and `just cpp` runs the same tests there without it.

The robustness tests play a fixed number of runs from fixed seeds there. `just cpp-fuzz` plays them with new seeds under the
sanitizers, 60 seconds each (`just cpp-fuzz SECONDS SEED`). A failure names its seed: `HFT_FUZZ_SEED=<seed> HFT_FUZZ_RUNS=1`
with `just cpp-san -R Fuzz` plays that run alone.

`just cpp-coverage` builds the library, the strategies and the tests in Debug with gcov's counters, runs the tests of
`just cpp` and reports with gcovr (pinned in `uv.lock`) the lines, branches and conditions (MC/DC) of `lib/`, `apps/` and
`include/hft/` they reach: `line.txt` and `branch.txt` list the lines that miss something, `condition.txt` has the
numbers only, and `html/index.html` shows all three in the sources. It is a report to read, not a gate, and not in
`just ci`. The co-simulation and the real data are not counted.

Every ctest call gives each test at most `CTEST_LIMIT` seconds (300, in the justfile), so a test that hangs fails.
`bench.latency` has 1800 in the sanitizer build: GitHub's arm64 runners take 9 to 10 minutes for it there.

Benchmarks (`software/bench/`, Google Benchmark) are built by every one of these builds and run only by `just
bench`: always Release, in `$HFT_BUILD_DIR/bench`, with the results also in `results.json`. The recipe fails when a
benchmark's own check failed (the program itself exits 0 then). Their numbers are not a gate; WSL's are noisy, and
the Pi warns that CPU frequency scaling is on. After C2, `EventRing::poll()` on warm memory (rings of 2^6, 2^12 and
2^16 entries, `CONS_IDX` every N/4 entries; with one every entry in brackets): on the Pi 5 about 23 ns for a ready
entry at every size (25), on WSL 13, 13 and 17 ns (14, 14, 18); an idle poll about 11 ns on both. On a board each
entry arrives by DMA and its first read can miss the cache, so these are the consumer's floor. After C3,
`OrderGateway::send()` (12 writes to a device that only counts them, a `MBOX_SPACE` read every 16 sends) and
`on_entry()` of a host order's `ORDER_SENT` are timed in batches of 64, the pending table's size: on the Pi 5 about
68 and 53 ns per order, on WSL about 59 and 68; `on_entry()` of an ITCH entry about 8 ns on the Pi and 9 to 10 on
WSL. On a board each write is a posted PCIe write and the `MBOX_SPACE` read a round trip of about a microsecond, so
these are the gateway's floor, not an order's latency.

After C4, `Book::on_entry()` (`BM_Book*`, synthetic streams on 64 locates with 400 live orders each, in the measured
mix of the two real ranges, 2019 then 2025): on the Pi 5 about 255 and 220 to 230 ns per message, on WSL about 190
and 150. By type, an Add and its Delete about 180 ns per message on the Pi and 130 on WSL, a Replace to another price
about 365 and 275; a new level at the far end of a 1024-level side, the worst shift measured, about 650 and 290. The
real ranges with every symbol booked do not fit the caches: the book alone took about 193 and 161 ns per message on a
quiet WSL (`hft_book_real` prints it). `BM_Search` compares the level searches; scanning 16 levels from the top, then
binary search, was the fastest at 4096 levels on both machines, and on the real data 5 to 12 % faster than binary
search alone.

After C5, `Loop::step()` (`BM_Loop*`: the poll, the trading states, the gateway, the book on 64 locates, the
strategies and their register writes; the lowest and highest of three runs, in ns):

| Benchmark | Pi 5 | WSL |
|---|---|---|
| A message of the 2019 mix, 1 symbol traded | 307–319 | 175–182 |
| The same, 6 symbols | 384–397 | 222–225 |
| The same, 64 symbols | 1274–1297 | 801–811 |
| An Add and its Delete | 626–635 | 366–371 |
| A signal, its mailbox order (12 writes), its `ORDER_SENT` and the Delete | 926–942 | 583–590 |
| A rule's `ORDER_SENT` and the command that arms it again | 212–213 | 145–148 |

The writes go to a device that only counts them, so these too are floors, not an order's latency.

After C6, `hft_latency` (`software/bench/latency.cpp`) measures the same loop as a distribution: `just cpp-latency` runs
it, and a short run is a ctest. It prints the platform's own pauses, the highest rate with its cache misses, the latency
at 10, 50 and 80 % of that rate and in bursts, and `HotThread`'s cost. It fails if an entry found the ring full, an
order left or the book was marked. WSL's tail is the virtual machine's (p99.9 above 2 ms at 10 % load), so only the Pi's
numbers are in the top README. There the highest rate is one entry per 412 ns, 356 through `HotThread`, whose loop has
no clock reads.

`just pi-latency` runs it on a Raspberry Pi 5 as the machine is, then on CPUs 2 and 3 isolated (a cgroup) at full clock:

| Mode | What it does |
|---|---|
| `plan` (the default) | Checks the machine and says what would be done; changes nothing, needs no `sudo` |
| `isolate` | Isolates the two CPUs for 10 seconds with nothing on them |
| `measure` | Both measurements; the output and the JSON files go to `$HFT_BUILD_DIR/pi-latency` |
| `restore` | Undoes what an interrupted run left |

Use them in this order the first time. Every change is in memory and CPUs 0 and 1 stay with the system. The work runs in
a systemd unit with a time limit, and systemd undoes the changes when it ends, also when the SSH connection is lost.

`just doctor` checks the compiler CMake will use (`$CXX`, else `g++`) against `features.hpp`. Ubuntu 24.04 ships
GCC 13: install `g++-14` and set `CC=gcc-14 CXX=g++-14` (CI does this). Debian 13 and the Pi's OS have GCC 14.

### C++ co-simulation (`just cosim`)

The host side's first code runs against the RTL: `HFT_Core` is verilated into a C++ library and driven through the
same `hft::Device` interface (`software/include/hft/device.hpp`) a board will implement.
- `hft::SimDevice` (`software/devices/sim/`) drives both clocks (net 6.4 ns, host 4.0 ns by default) and puts bus models on
  the core's ports: an AXI4-Lite master, an AXI4 write slave into host memory (the ring region; `awready`/`wready`
  with a settable probability), a frame injector on `s_axis_rx_*` and a frame capture on `m_axis_tx_*` (`tready`
  with a settable probability; the smoke test runs it at 64 %). The Verilator flags are the cocotb builds'
  (`-Wall --assert --x-assign unique --x-initial unique`) and the assertion filelists are compiled in, so an
  assertion fails the C++ run as it fails a cocotb test.
- The smoke test (`software/tests/cosim/smoke_test.cpp`) runs a vector file that
  `firmware/tb/common/cosim_vectors.py` writes from the Python models: a configuration `hft::Driver` loads (the
  software contract after reset, on a ring memory full of stale bytes), packets that fire a rule, a bad FCS, a duplicate, two host orders through `hft::OrderGateway` (one the risk model rejects for LOCATE,
  then one it accepts), and every expected ring entry, TX frame, order event and snapshot counter; the snapshots are the driver's, and `hft::EventRing` reads the ring with a
  `CONS_IDX` write every third entry, so the RTL gets them. At the end its count must equal `RING_WRITTEN` and
  `RING_COMMIT_ENTRIES`, and `CONS_IDX` must read back the last index it reported. Every entry also goes to the gateway, whose events,
  budget and UserRefNum must be the models' and whose Sent and Rejected counts must match the snapshot's
  `ORDERS_SENT_*` and `RISK_REJECT_*` counters. The same loop gives every entry to `hft::Book` too, whose events and last
  summary must be the book model's. The scenario's last part is hybrid: `hft::apps::Loop` runs both strategies on the
  same core, a rule fires, the host arms it again and it fires a second time, and a book signal sends a mailbox order;
  the strategies' state at the end must be the host model's. The C++ side only executes and
  compares; it has no golden model of its own. The timestamps the models cannot predict are listed as masked fields and checked for order and range instead.
- The same test runs a second file, `lost.vec`: the host stops reading until the ring, the packer's FIFO and the 16 ring
  credits are used up, so the core loses host orders' rejects, which the gateway must give as Lost, some at a later
  order's `ORDER_SENT` and some at its reconcile; a kill and a `tx_en` fall cancel orders queued behind a stalled frame.
  `tb/selftest/test_cosim_vectors.py` checks the generator of both.
- `just cosim` writes the vectors into `build/cosim/`, configures `software/` with `HFT_COSIM=ON` (Verilator's
  CMake package from the pinned OSS CAD Suite, C++23), builds and runs `ctest`: each scenario with two seeds
  (Verilator's random reset values and the `tready` pattern) and the tests of `just cpp`. Then clang-tidy checks the
  co-simulation files with this build's compile database. It is part of `just ci`, so it runs on x64, arm64 and the Pi.

### Formal proofs (`just formal`)

`firmware/formal/` holds a harness per block and its `.sby` file (SymbiYosys, yosys-slang front end, solver from the
pinned OSS CAD Suite). `just formal` proves, by k-induction:
- `axis_skid_buffer`: no beat lost, duplicated or reordered under any `tready` pattern, the output held while stalled,
  full rate (`s_axis_tready` low only with two beats held);
- `cdc_async_fifo` in both configurations the core uses (the mailbox: `COMMIT=0`, `WR_COUNT=1`; the ring:
  `COMMIT=1`): after a power-up reset, with `rst` pulsed at any time afterwards (during the reset handshake too), and
  from any power-up state to the settled one. Properties: no word lost or made up, a tracked word read in order and
  never after its rollback, read ≤ visible ≤ committed ≤ written, the `wr_count` bound, at most one bit of a crossing
  pointer changes per edge, and the reset phases.

Covers show the interesting states are reached. Each run also applies the 16 mutants of `firmware/formal/mutants.tsv`
and fails unless every one gives a counterexample (or no longer applies). `just formal deep` adds a black-box BMC of
the FIFO to depth 70 (sequence-numbered words, independent of the proof), not part of `just ci`. Limits: no
metastability model (the cocotb jitter tests have one; the gray rule is proven), small instances (`DEPTH_LOG2` 4,
`WIDTH` 4; larger ones in cocotb), the power-up reset as a fixed sequence of edges.

### Adding a module

1. Add `firmware/rtl/<area>/<name>.sv` (file name = module name) and list it in a filelist under `firmware/filelists/`.
2. Add `firmware/tb/unit/test_<name>.py` (or `tb/system/` for a top joining several blocks) with `tc_*` cocotb
   coroutines and a `test_<name>()` pytest entry point that calls `common.runner.run_cocotb`.
3. Run `just fmt lint test`.

See [`firmware/CODING_STYLE.md`](../firmware/CODING_STYLE.md) for the rules.

## Editor integration

Lint rules and formatting flags are stored in the repo, so editors and `just lint` agree:

- **Verible lint:** `.rules.verible_lint` at the repo root. `verible-verilog-ls` finds it when it runs with
  `--ruleset=all --rules_config_search`.
- **Verible format:** `firmware/lint/verible-format.flags`. Point the editor's formatter at it with
  `--flagfile=firmware/lint/verible-format.flags`, or use the same flags.
- **Verilator:** there is no language server. `just lint` is the reference.

## Vivado (optional, Windows)

Vivado is not needed for lint or tests. It is used for the synthesis gates and timing/utilization reports, and to
run the cross-simulator FIFO testbench. Simulation runs anywhere (also in GitHub Actions); the synthesis gates run
only on a machine with Vivado. The reference part of the core and CSR gates needs the Kintex UltraScale+ device files: add
them with the installer's "Add Design Tools or Devices" and check with `get_parts xcku5p-ffvb676-2-e` in the Tcl
console.

```powershell
just vivado-project                      # build/vivado/xc7a100tcsg324-1/hft.xpr: HFT_Core, no board part
just synth-ooc cdc_handshake host2net     # build/vivado/ooc/<top>_<profile>_<part>/{timing_summary,utilization,cdc}.rpt
just synth-ooc cdc_async_fifo_ooc net2host IMPL:xpm   # generics as NAME:VALUE
just synth-ooc-on xcku5p-ffvb676-2-e eth_ip_udp_rx_ooc net2host core.f synth_ooc_core.f   # another part
just synth-common                         # every common block, both clock directions, gated
just synth-core                           # eth_ip_udp_rx, moldudp64_rx, itch_decoder, order path at 156.25 MHz, event path: A7 and xcku5p
just synth-top                            # HFT_Core placed and routed: xcku5p 156.25/250 MHz, A7 156.25/125 MHz (RING_DATA_W 512; 128 info)
just synth-csr                            # hft_csr_wrap placed and routed: xcku5p 156.25/250 MHz, A7 156.25/125 MHz (about 15 min)
just xsim-test xpm 1                     # cdc_async_fifo equivalence TB in XSIM (portable | xpm, seed)
```

`just xsim-test` runs `firmware/tb/sv/tb_cdc_fifo_equiv.sv`. It is the same self-checking TB that `just test` runs
under Verilator (seeds 1–3). The TB uses its own random generator, so for the portable FIFO a given seed produces
identical results in both simulators. The XPM variant (`IMPL=xpm`) can only be simulated in Vivado. It is checked
against the same contract and stimulus; its FWFT capacity is one word larger.

`synth-ooc` (and therefore every `synth-*` gate) **fails** in any of these cases:
- negative register-to-register setup or hold slack (after routing when the `impl` flag is given);
- a port that the port-to-clock map does not clock (except the asynchronous `d` and `rst_in`): its crossings would
  be missing from `report_cdc`;
- with `impl`, a net that `route_design` left unrouted;
- a Critical `report_cdc` finding, or any warning ID other than CDC-6 (gray-coded multi-bit synchronizer) and CDC-15
  (enable-captured stable data);
- a crossing that `firmware/constraints/cdc.tcl` could not constrain;
- a `Synth 8-7186` message: a memory with a `ram_style` that synthesis did not infer as RAM (it becomes flops; F7's
  order queue did). The `HFT_SYNTH` line prints the count as `SYNTH_8_7186`.

`cdc.tcl` derives the CDC constraints from the netlist rather than from instance names:
- the first flop of each `ASYNC_REG` chain, plus bus skew per synchronizer;
- cells marked `(* hft_cdc_data = "TRUE" *)`;
- LUTRAM read across clocks (FIFO storage).

The clocks are not declared asynchronous (no `set_clock_groups -asynchronous`, no blanket false path): a crossing that
`cdc.tcl` does not constrain is timed as a normal path and fails the gate (F8 S2: the mailbox head read in
`risk_check`'s logic showed up this way). Keep it so; a clock group would hide such a crossing.

Clock profiles: `net2host` is 156.25 MHz → 250 MHz (`wr`/`src`/`clk` at 156.25), `host2net` is the reverse, and
`net2host125` has a 125 MHz host. The flag `impl` (as an extra argument) also runs `opt_design`, `place_design` and
`route_design` out of context: the gate then uses the routed timing, and the synthesis estimate is printed as
`SYNTH_WNS`. The estimate can be about 1 ns too optimistic (it missed a failing read path on the A7 in F5).
Each run keeps its own Vivado log, `build/vivado/synth_<top>_<profile>_<part>[_<generics>][_impl].log`. With `impl`,
the full timing, utilization and CDC reports of each stage (`*_synth.rpt`, `*_place.rpt`, `*_route.rpt`) and the
`synth.dcp` / `route.dcp` checkpoints are written as the stage ends, so a run that stops later (a tool crash in a long
implementation) still leaves everything it reached; `HFT_STAGE` lines in the log mark the stages. `phys_opt_design`
runs when the routed WNS is negative (its reports are `*_physopt.rpt`); the gate uses the result.
Cell counts and the LUTRAM rule of `cdc.tcl` cover both 7-series and UltraScale+ primitive names.

The project file is generated and never committed. Sources come from the same filelists that Verilator uses.

## Troubleshooting

| Symptom | Fix |
|---------|-----|
| `fatal: detected dubious ownership` in WSL | `git config --global --add safe.directory /mnt/d/<path-to-repo>` |
| `just: command not found` in WSL | Use a login shell (`bash -l`) or add `~/.local/bin` to `PATH` |
| `Permission denied` running a recipe script | `XDG_RUNTIME_DIR` is `noexec`; script recipes already use `[script("bash")]`. Keep it that way for new ones |
| A long background job in WSL dies when the last `wsl.exe` session closes | WSL stops the distro and its processes; `setsid`/`nohup` do not help. Keep a `wsl` session open for the job's whole run |
| `Wsl/Service/E_UNEXPECTED` during `just test` | The Windows host could not supply the memory the WSL VM asked for during parallel builds. Cap the VM in `%USERPROFILE%\.wslconfig` (`[wsl2]` `memory=3GB`, `swap=4GB`), run `wsl --shutdown`, and/or set `HFT_JOBS=1` |
| `.venv/bin/python` disappears, builds fail with missing `cocotb/share/...` files | Something on the Windows side touched the repo's `.venv` (it is shared through `/mnt/d`). On WSL set `UV_PROJECT_ENVIRONMENT=/home/<you>/.cache/hft-feedhandler/venv` in `.env.local` and run `just setup`; the venv then lives on ext4, out of Windows' reach |
| `SRE module mismatch` in a build log | A Verilator helper (`verilator_includer`) ran with another Python than the venv's stdlib on `PYTHONPATH`. The runner sets `PYTHON3` for make to the venv interpreter; keep that when changing the runner |
| Slow first build on `/mnt/d` | Exclude the repo's `build/` and `.tools/` folders from Windows Defender real-time scanning, or set `HFT_BUILD_DIR` in `.env.local` to a WSL path (see `.env.example`; run `just clean` from WSL then) |
| Lint does not flag a signal named `*unused*` | Verilator ignores names matching `--unused-regexp` (`*unused*`) on purpose |
| `Unsupported arch` | 32-bit Pi OS is not supported. Install the 64-bit image |
| Wrong `python` inside recipes | Do not source OSS CAD Suite's `environment` script; the justfile only adds its `bin/` to `PATH` |
| `just doctor`: `g++ ... lacks a C++23 feature the host side uses` | GCC is older than 14: install `g++-14` and set `CC=gcc-14 CXX=g++-14` (for example in `.env.local`) |
| Verilator too old or broken | `scripts/build-verilator.sh [tag]` builds a pinned Verilator into `.tools/verilator` |
| XSIM `compile.bat is not recognized` | The environment variable `NoDefaultCurrentDirectoryInExePath` is set; unset it for Vivado |

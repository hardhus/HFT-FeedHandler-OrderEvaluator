# HFT FeedHandler: single entry point. Run `just` to list recipes.
# Linux / WSL / Raspberry Pi 5 run recipes natively; on Windows the
# simulation recipes are forwarded to WSL (see HFT_WSL_DISTRO).

set dotenv-load := true
set dotenv-filename := ".env.local"
set windows-shell := ["powershell.exe", "-NoLogo", "-NoProfile", "-Command"]

root := justfile_directory()
distro := env("HFT_WSL_DISTRO", "Debian")
vivado := env("VIVADO", "vivado")
build := if env("HFT_BUILD_DIR", "") == "" { root / "build" } else { env("HFT_BUILD_DIR") }
fpga_part := "xc7a100tcsg324-1"
# Reference part of the F5 timing gate (audit 10 §2.13): Kintex UltraScale+, the class of a real
# 10G + PCIe Gen3 x8 card. Needs the Kintex UltraScale+ device files in the Vivado install.
ref_part := "xcku5p-ffvb676-2-e"
# Seconds a test may take under ctest, which has no limit of its own: a test that waits for something that never comes
# fails instead of holding the recipe forever. The longest takes 124 s (with the sanitizers on GitHub's arm64 runners),
# but for bench.latency there, which has its own limit (software/bench/CMakeLists.txt).
export CTEST_LIMIT := "300"

# Windows forwarders that take arguments (PowerShell script recipes with [positional-arguments]): Invoke-Wsl runs
# its arguments as one command in WSL, each one intact. A variadic {{ ARGS }} is joined into one string and loses its
# quotes, and `wsl -- ...` runs the joined line through the default shell first. So every argument is single-quoted
# for bash here and handed over in HFT_WSL_ARGS (WSLENV), never on a command line; `wsl --exec` skips the outer shell,
# and the bash command holds no double quote (Windows PowerShell 5.1 passes those to native programs unescaped).
# `just forward-check` (part of the Windows `just doctor`) sends the hard cases through it.
wsl_run := "$distro = '" + distro + "'; $root = '" + root + "'\n" + '''
function Invoke-Wsl {
  $env:HFT_WSL_ARGS = @($args | ForEach-Object { "'" + ($_ -replace "'", "'\''") + "'" }) -join ' '
  $env:WSLENV = if ($env:WSLENV) { "$($env:WSLENV):HFT_WSL_ARGS/u" } else { 'HFT_WSL_ARGS/u' }
  & wsl -d $distro --cd $root --exec bash -lc 'set -f; eval $HFT_WSL_ARGS'
}
'''

# Linux: prepend the pinned toolchain. Windows: PATH untouched.

export PATH := if os_family() == "windows" { env("PATH") } else { root / ".tools/verible/bin" + ":" + root / ".tools/oss-cad-suite/bin" + ":" + env("PATH") }
export HFT_BUILD_DIR := build

default:
    @just --list

# ---------- Linux (WSL / Pi) ----------

# Install apt prerequisites, pinned OSS CAD Suite + Verible and the Python env
[unix]
setup:
    bash scripts/setup-linux.sh

# Check that every required tool is present and recent enough
[unix]
doctor:
    bash scripts/doctor.sh

# SystemVerilog files under the lint gate, one per line: KIND PATH. KIND is
# rtl (Verilator top = file name, -F common.f), core (+ core.f), csr (+ core.f and csr.f),
# gen (as csr, but generated, in core.f or csr.f: Verilator only, no Verible style/format), top (+ core.f, csr.f
# and top.f),
# ooc (+ synth_ooc.f), ooc_core (+ core.f and synth_ooc_core.f), ooc_csr (+ core.f, csr.f and
# synth_ooc_csr.f), ooc_top (+ core.f, csr.f, top.f and synth_ooc_top.f) or style (Verible only: XPM wrappers that Verilator cannot compile, SVA
# checkers and self-checking SV testbenches).
[private]
[script("bash")]
[unix]
sv-files:
    set -euo pipefail
    # `|| true`: a filelist may hold only comments until its first file arrives.
    # A missing filelist is an error, not an empty list (its files would silently skip lint).
    files_of() {
      [ -f "firmware/filelists/$1" ] || { echo "sv-files: missing filelist $1" >&2; exit 1; }
      { grep -vE '^\s*(#|//)' "firmware/filelists/$1" || true; } | sed '/^\s*$/d; s|^|firmware/filelists/|'
    }
    files_of common.f | sed 's/^/rtl /'
    files_of core.f | sed -E 's|^(.*/gen/.*)$|gen \1|; t; s/^/core /'
    files_of csr.f | sed -E 's|^(.*/gen/.*)$|gen \1|; t; s/^/csr /'
    files_of top.f | sed 's/^/top /'
    files_of synth_ooc.f | sed 's/^/ooc /'
    files_of synth_ooc_core.f | sed 's/^/ooc_core /'
    files_of synth_ooc_csr.f | sed 's/^/ooc_csr /'
    files_of synth_ooc_top.f | sed 's/^/ooc_top /'
    { files_of xilinx.f; files_of sva.f; files_of sva_core.f; files_of sva_csr.f; ls firmware/tb/sv/*.sv; } | sed 's/^/style /'

# Lint gate (blocking): Verilator -Wall per module, Verible rules (.rules.verible_lint) and format check,
# ruff format check and ruff rules ([tool.ruff] in pyproject.toml) on the Python, clang-format check and
# clang-tidy (software/.clang-format, .clang-tidy) on the C++ except the co-simulation files (`just cosim`)
[script("bash")]
[unix]
lint:
    set -uo pipefail
    fail=0
    srcs=()
    list=$(just sv-files) || { echo "lint: just sv-files failed"; exit 1; }
    while read -r kind f; do
      [ "$kind" = gen ] || srcs+=("$f")   # generated files: Verilator only (never restyled by hand)
      [ "$kind" = style ] && continue
      case "$f" in *_pkg.sv) continue ;; esac   # packages are linted through their users (no module top)
      top=$(basename "$f" .sv)
      lists=(-F firmware/filelists/common.f)
      case "$kind" in
        core)     lists+=(-F firmware/filelists/core.f) ;;
        csr|gen)  lists+=(-F firmware/filelists/core.f -F firmware/filelists/csr.f) ;;
        top)      lists+=(-F firmware/filelists/core.f -F firmware/filelists/csr.f -F firmware/filelists/top.f) ;;
        ooc)      lists+=(-F firmware/filelists/synth_ooc.f) ;;
        ooc_core) lists+=(-F firmware/filelists/core.f -F firmware/filelists/synth_ooc_core.f) ;;
        ooc_csr)  lists+=(-F firmware/filelists/core.f -F firmware/filelists/csr.f -F firmware/filelists/synth_ooc_csr.f) ;;
        ooc_top)  lists+=(-F firmware/filelists/core.f -F firmware/filelists/csr.f -F firmware/filelists/top.f
                    -F firmware/filelists/synth_ooc_top.f) ;;
      esac
      echo "== verilator $top"
      verilator --lint-only -Wall --quiet --top-module "$top" firmware/lint/waivers.vlt "${lists[@]}" || fail=1
      if [ "$top" = HFT_Core ]; then   # the tests run RING_DATA_W 512 only: a width not passed down shows at 128
        echo "== verilator $top RING_DATA_W=128"
        verilator --lint-only -Wall --quiet --top-module "$top" -GRING_DATA_W=128 firmware/lint/waivers.vlt "${lists[@]}" || fail=1
      fi
    done <<<"$list"
    [ ${#srcs[@]} -gt 0 ] || { echo "lint: no files found"; exit 1; }
    echo "== verible-verilog-lint"
    verible-verilog-lint --ruleset=all --rules_config=.rules.verible_lint "${srcs[@]}" || fail=1
    echo "== verible-verilog-format --verify"
    for f in "${srcs[@]}"; do
      verible-verilog-format --flagfile=firmware/lint/verible-format.flags --verify "$f" || fail=1
    done
    echo "== ruff format --check"
    uv run --frozen ruff format --check . || fail=1
    echo "== ruff check"
    uv run --frozen ruff check . || fail=1
    mapfile -t cpp < <(just cpp-files)
    [ ${#cpp[@]} -gt 0 ] || { echo "lint: no C++ files found"; exit 1; }
    echo "== clang-format --dry-run"
    uv run --frozen clang-format --dry-run --Werror "${cpp[@]}" || fail=1
    # The co-simulation files need Verilator's build: `just cosim` checks them.
    echo "== clang-tidy"
    cmake -S software -B "$HFT_BUILD_DIR/lint/cmake" -DCMAKE_EXPORT_COMPILE_COMMANDS=ON > /dev/null || fail=1
    printf '%s\n' "${cpp[@]}" | grep -E '\.cpp$' | grep -vE '^software/(devices/sim|tests/cosim)/' |
      just cpp-tidy "$HFT_BUILD_DIR/lint/cmake" || fail=1
    echo "lint: ${#srcs[@]} file(s), $([ $fail = 0 ] && echo clean || echo FAILED)"
    exit $fail

# Run all cocotb tests in parallel (extra pytest args are passed through as given, e.g. -k "a or b")
[positional-arguments]
[unix]
test *ARGS:
    uv run pytest -n auto --dist loadgroup "$@"

# Run the long tests only (marker long): minutes each, part of `just ci`
[positional-arguments]
[unix]
test-long *ARGS:
    uv run pytest -n auto --dist loadgroup -m long --junitxml=build/long-results.xml "$@"

# The clock-ratio matrix (audit/16 S3, marker stress): the system tests at host 125, 156.25 (same) and 300 MHz,
# and the line-rate tests at full length in every profile. Not in `just ci`: once per phase, or the stress workflow.
[positional-arguments]
[unix]
stress *ARGS:
    uv run pytest -n auto --dist loadgroup -m stress --junitxml=build/stress-results.xml "$@"

# Run tests matching NAME (pytest -k)
[unix]
test-one NAME *ARGS:
    uv run pytest -k '{{ NAME }}' {{ ARGS }}

# Real-data model check (audit/12 S11): download the manifest's Nasdaq ranges into build/itch-real
# (firmware/tb/data/itch_real.toml, SHA-256 checked; the data never enters the repo) and check the
# ITCH and Mold models on them, the order book against its model (audit/23 S6: hft_book_real) and the strategies'
# loop against its model (audit/24 S7: hft_loop_real); both built here in Release under $HFT_BUILD_DIR/cpp-real,
# each plays every range; about 12 minutes
[positional-arguments]
[script("bash")]
[unix]
itch-real *ARGS:
    set -euo pipefail
    out="$HFT_BUILD_DIR/cpp-real"
    cmake -S software -B "$out/cmake" -DCMAKE_BUILD_TYPE=Release -DHFT_SANITIZE=OFF -DHFT_COSIM=OFF
    cmake --build "$out/cmake" -j "$(nproc)" --target hft_book_real hft_loop_real
    HFT_BOOK_REAL="$out/cmake/tests/real/hft_book_real" HFT_LOOP_REAL="$out/cmake/tests/real/hft_loop_real" \
      uv run pytest -n auto --dist loadgroup -m real --junitxml=build/itch-real-results.xml -o junit_logging=system-out \
      firmware/tb/real "$@"

# Real data through the RTL: itch_decoder on every message of each range (about 75 min per source)
# and the system test on its windows
[positional-arguments]
[unix]
itch-real-rtl *ARGS:
    uv run pytest -n auto --dist loadgroup -m real --junitxml=build/itch-real-rtl-results.xml firmware/tb/unit firmware/tb/system "$@"

# Latency report (audit/16 S1): merge the rows tc_latency_report wrote for each clock profile (`just test`) into
# build/latency_report.json and .md, and print the table
[unix]
latency:
    PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/latency.py "$HFT_BUILD_DIR"

# Coverage report (audit/16 S4): merge every run's coverage.json into build/coverage_report.json and .md, map the
# audit/04 §4 crosses, fail on a missing group or an empty bin. Old run directories stay: only a run after
# `just coverage-clean` is exact, so `just ci` cleans first and passes --strict (stale files and unknown groups fail).
[positional-arguments]
[unix]
coverage *ARGS:
    PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/coverage_report.py "$HFT_BUILD_DIR" "$@"

# Delete every run's coverage.json (the builds stay)
[unix]
coverage-clean:
    find "$HFT_BUILD_DIR/sim" -name coverage.json -path '*/run_*/*' -delete 2>/dev/null || true

# Formal proofs (audit/16 S5): sby + yosys-slang, firmware/formal/*.sby, then every mutant in
# firmware/formal/mutants.tsv must be caught; `just formal deep` adds the long black-box bmc runs.
# Logs and traces under build/formal/
[positional-arguments]
[unix]
formal *ARGS:
    ./scripts/formal.sh "$@"

# Re-run one test with FST tracing; prints the wave file paths.
[unix]
waves NAME:
    WAVES=1 uv run pytest -k '{{ NAME }}' -p no:xdist
    @find "$HFT_BUILD_DIR/sim" -name '*.fst' -newer pyproject.toml -print

# The C++ sources under the style gate: software/ (tracked and new files) without the generated headers.
[private]
[script("bash")]
[unix]
cpp-files:
    set -euo pipefail
    git ls-files --cached --others --exclude-standard -- 'software/*.cpp' 'software/*.hpp' 'software/*.h' |
      { grep -v '^software/include/gen/' || true; }

# clang-tidy (software/.clang-tidy, pinned in uv.lock) on the .cpp files read from stdin, in parallel, with
# the compile commands of the CMake build in DB; the headers are checked through them (HeaderFilterRegex).
[private]
[script("bash")]
[unix]
cpp-tidy DB:
    set -euo pipefail
    mapfile -t files
    [ ${#files[@]} -gt 0 ] || { echo "cpp-tidy: no files"; exit 1; }
    [ -f "{{ DB }}/compile_commands.json" ] || { echo "cpp-tidy: no {{ DB }}/compile_commands.json"; exit 1; }
    # --quiet still counts the warnings it suppressed ("N warnings generated."): only those lines are dropped.
    printf '%s\n' "${files[@]}" | xargs -P "$(nproc)" -n 1 uv run --frozen clang-tidy -p "{{ DB }}" --quiet \
      2> >(grep -vE '^[0-9]+ warnings? (and [0-9]+ errors? )?generated\.$' >&2) ||
      { echo "cpp-tidy: findings above"; exit 1; }
    echo "cpp-tidy: ${#files[@]} file(s) clean"

# Format every file under the style gate in place (same flags as the editor: firmware/lint/verible-format.flags).
# Generated files (kind gen) are left alone: only `just gen` writes them (just gen-check).
# The Python: ruff format and its import sorting (the I rule of just lint). The C++: clang-format
# (software/.clang-format, pinned in uv.lock).
[script("bash")]
[unix]
fmt:
    set -euo pipefail
    just sv-files | while read -r kind f; do
      [ "$kind" = gen ] && continue
      verible-verilog-format --flagfile=firmware/lint/verible-format.flags --inplace "$f"
    done
    uv run --frozen ruff check --select I --fix --quiet .
    uv run --frozen ruff format --quiet .
    mapfile -t cpp < <(just cpp-files)
    [ ${#cpp[@]} -gt 0 ] || { echo "fmt: no C++ files found"; exit 1; }
    uv run --frozen clang-format -i "${cpp[@]}"

# Regenerate the CSR block, C header and map doc from firmware/rdl/hft_csr.rdl (PeakRDL) and the
# event descriptor outputs from firmware/formats/event_desc.toml
[unix]
gen:
    bash scripts/gen_csr.sh
    uv run --frozen python scripts/gen_desc.py

# Fail if the committed generated files differ from a fresh `just gen` (edited RDL or schema
# without gen, or a hand-edited generated file)
[script("bash")]
[unix]
gen-check:
    set -euo pipefail
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    bash scripts/gen_csr.sh "$tmp"
    uv run --frozen python scripts/gen_desc.py "$tmp"
    desc=$(uv run --frozen python scripts/gen_desc.py --list)
    fail=0
    for d in firmware/rtl/core/gen software/include/gen firmware/rdl/hft_csr.md $desc; do
      diff -r "$tmp/$d" "$d" || fail=1
    done
    [ $fail = 0 ] && echo "gen-check: generated files are up to date" || { echo "gen-check: FAILED (run: just gen)"; exit 1; }

# Verilator C++ co-simulation (audit/15 §2.7): vectors from the Python models, HFT_Core with its assertions built by
# CMake (verilate()), the smoke test through ctest (two seeds), with the tests of `just cpp`. Output under
# $HFT_BUILD_DIR/cosim.
[script("bash")]
[unix]
cosim:
    set -euo pipefail
    out="$HFT_BUILD_DIR/cosim"
    PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/cosim_vectors.py "$out/smoke.vec"
    PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/replay_vectors.py "$out/replay.vec"
    PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/driver_vectors.py "$out/driver"
    PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/ring_vectors.py "$out/ring.vec"
    PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/order_vectors.py "$out/order"
    PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/book_vectors.py "$out/book"
    PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/loop_vectors.py "$out/loop"
    cmake -S software -B "$out/cmake" -DCMAKE_BUILD_TYPE=Release -DHFT_COSIM=ON -DHFT_VECTORS="$out/smoke.vec" \
      -DHFT_REPLAY_VECTORS="$out/replay.vec" -DHFT_DRIVER_VECTORS="$out/driver" -DHFT_RING_VECTORS="$out/ring.vec" -DHFT_ORDER_VECTORS="$out/order" -DHFT_BOOK_VECTORS="$out/book" -DHFT_LOOP_VECTORS="$out/loop" -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
    cmake --build "$out/cmake" -j "$(nproc)"
    ctest --timeout "$CTEST_LIMIT" --test-dir "$out/cmake" --output-on-failure
    # clang-tidy on the co-simulation files, which need the Verilator build (`just lint` checks the rest).
    just cpp-files | grep -E '^software/(devices/sim|tests/cosim)/.*\.cpp$' | just cpp-tidy "$out/cmake"

# The C++ tests without a simulator: unit, replay, fuzz, features.hpp (Release, $HFT_BUILD_DIR/cpp); arguments go to
# ctest (e.g. -R Replay)
[positional-arguments]
[unix]
cpp *ARGS:
    just cpp-tests cpp Release -DHFT_SANITIZE=OFF "$@"

# The same tests and the sanitizer test, with ASan, UBSan and libstdc++'s assertions (Debug, $HFT_BUILD_DIR/cpp-san);
# arguments go to ctest
[positional-arguments]
[unix]
cpp-san *ARGS:
    just cpp-tests cpp-san Debug -DHFT_SANITIZE=ON "$@"

# The tests with several threads (software/tests/thread) with ThreadSanitizer ($HFT_BUILD_DIR/cpp-tsan); arguments go
# to ctest. setarch -R turns address randomization off: with it on, GCC 14's ThreadSanitizer often does not start
# (audit/25 B6). It cannot start at all on a 47-bit arm64 kernel (the Pi 5's): the recipe says so and passes, and
# `just cpp` runs the same tests there without it.
[positional-arguments]
[script("bash")]
[unix]
cpp-tsan *ARGS:
    set -euo pipefail
    out="$HFT_BUILD_DIR/cpp-tsan"; mkdir -p "$out"
    echo 'int main() {}' | c++ -fsanitize=thread -x c++ - -o "$out/probe"
    if ! msg=$(setarch -R "$out/probe" 2>&1); then
      echo "$msg"
      grep -q 'unsupported VMA range' <<< "$msg" || { echo "cpp-tsan: ThreadSanitizer does not start"; exit 1; }
      echo "cpp-tsan: NOT RUN, ThreadSanitizer does not support this kernel's address size"; exit 0
    fi
    cmake -S software -B "$out/cmake" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DHFT_TSAN=ON
    cmake --build "$out/cmake" -j "$(nproc)" --target hft_thread_tests hft_tsan_tests
    setarch -R ctest --timeout "$CTEST_LIMIT" --test-dir "$out/cmake/tests/thread" --no-tests=error --output-on-failure "$@"

# The robustness tests (software/tests/fuzz) for SECONDS each, at the same time, on new random input: each run has its own
# seed, from SEED on (the clock's if not given). With the sanitizers, in cpp-san's build. A failure names its seed. Not
# in `just ci`: every C++ test recipe plays a fixed number of runs from fixed seeds
[script("bash")]
[unix]
cpp-fuzz SECONDS="60" SEED="":
    set -euo pipefail
    out="$HFT_BUILD_DIR/cpp-san"; seed="{{ SEED }}"; seed="${seed:-$(date +%s)000000}"
    cmake -S software -B "$out/cmake" -DCMAKE_BUILD_TYPE=Debug -DHFT_SANITIZE=ON
    cmake --build "$out/cmake" -j "$(nproc)" --target hft_fuzz_tests
    bin="$out/cmake/tests/fuzz/hft_fuzz_tests"; logs="$out/fuzz"; rm -rf "$logs"; mkdir -p "$logs"
    echo "cpp-fuzz: {{ SECONDS }} s a test from seed $seed"
    mapfile -t tests < <("$bin" --gtest_list_tests | sed -n 's/^  //p')
    [ ${#tests[@]} -gt 0 ] || { echo "cpp-fuzz: no tests"; exit 1; }
    pids=()
    for t in "${tests[@]}"; do
      HFT_FUZZ_SEED="$seed" HFT_FUZZ_SECONDS="{{ SECONDS }}" "$bin" --gtest_filter="Fuzz.$t" --gtest_output="json:$logs/$t.json" \
        > "$logs/$t.log" 2>&1 & pids+=($!)
    done
    fail=0
    for i in "${!tests[@]}"; do
      t=${tests[$i]}
      if wait "${pids[$i]}"; then
        runs=$(sed -n 's/.*"runs": "\([0-9]*\)".*/\1/p' "$logs/$t.json")
        [ "${runs:-0}" -gt 0 ] || { echo "cpp-fuzz: $t made no run"; fail=1; continue; }
        echo "$t: $runs runs"
      else
        echo "$t: FAILED ($logs/$t.log)"; cat "$logs/$t.log"; fail=1
      fi
    done
    exit $fail

# What of software/lib, apps and include/hft the tests of `just cpp` reach (audit/26 S1): lines, branches and conditions
# (MC/DC, GCC 14's -fcondition-coverage), counted by gcov, as gcovr reports them: line.txt and branch.txt give
# each file's numbers and the lines that miss something, condition.txt the numbers only, html/index.html shows all three
# in the sources. Branches the compiler makes for exceptions are left out; the copies of a template count as one. A
# report, not a gate, and not in `just ci`; the co-simulation and the real data are not counted
[script("bash")]
[unix]
cpp-coverage:
    set -euo pipefail
    out="$HFT_BUILD_DIR/cpp-coverage"; mkdir -p "$out/html"
    find "$out" -name '*.gcda' -delete  # an earlier run's counts
    just cpp-tests cpp-coverage Debug -DHFT_COVERAGE=ON -j 2
    uv run --frozen gcovr -j 4 -r software --object-directory "$out/cmake" "$out/cmake" \
      -f 'software/(lib|apps|include/hft)/' --exclude-throw-branches --json "$out/coverage.json"
    for metric in line branch condition; do  # with two metrics in one report gcovr leaves the lines out
      uv run --frozen gcovr -r software -a "$out/coverage.json" --merge-lines --txt-metric "$metric" --txt "$out/$metric.txt"
    done
    uv run --frozen gcovr -r software -a "$out/coverage.json" --merge-lines --html-details "$out/html/index.html" --txt-summary
    echo "cpp-coverage: $out/{line,branch,condition}.txt and html/index.html"

# Build NAME (under $HFT_BUILD_DIR) with build type TYPE and the CMake option TOOL, generate the replay vectors, run ctest
[private]
[positional-arguments]
[script("bash")]
[unix]
cpp-tests NAME TYPE TOOL *CTEST:
    set -euo pipefail
    out="$HFT_BUILD_DIR/$1"; type=$2; tool=$3; shift 3
    PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/replay_vectors.py "$out/replay.vec"
    PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/driver_vectors.py "$out/driver"
    PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/ring_vectors.py "$out/ring.vec"
    PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/order_vectors.py "$out/order"
    PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/book_vectors.py "$out/book"
    PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/loop_vectors.py "$out/loop"
    cmake -S software -B "$out/cmake" -DCMAKE_BUILD_TYPE="$type" "$tool" \
      -DHFT_REPLAY_VECTORS="$out/replay.vec" -DHFT_DRIVER_VECTORS="$out/driver" -DHFT_RING_VECTORS="$out/ring.vec" -DHFT_ORDER_VECTORS="$out/order" -DHFT_BOOK_VECTORS="$out/book" -DHFT_LOOP_VECTORS="$out/loop"
    cmake --build "$out/cmake" -j "$(nproc)"
    ctest --timeout "$CTEST_LIMIT" --test-dir "$out/cmake" --output-on-failure "$@"

# The benchmarks (software/bench), always built in Release under $HFT_BUILD_DIR/bench; the results also as JSON in
# $HFT_BUILD_DIR/bench/results.json, which also fails the recipe if a benchmark's own check failed. Arguments go to
# the benchmark (e.g. --benchmark_filter=PollEmpty). Not in `just ci`: every build there compiles them, none runs
# them (audit/21 decision 7).
[positional-arguments]
[script("bash")]
[unix]
bench *ARGS:
    set -euo pipefail
    out="$HFT_BUILD_DIR/bench"
    cmake -S software -B "$out/cmake" -DCMAKE_BUILD_TYPE=Release -DHFT_SANITIZE=OFF -DHFT_COSIM=OFF
    cmake --build "$out/cmake" -j "$(nproc)" --target hft_bench
    rm -f "$out/results.json"
    "$out/cmake/bench/hft_bench" --benchmark_out="$out/results.json" --benchmark_out_format=json "$@"
    # A benchmark whose own check failed (SkipWithError) prints a line, and the program still exits 0.
    if grep -q '"error_occurred": true' "$out/results.json"; then
      echo "bench: a benchmark failed its check (error_occurred in $out/results.json)"; exit 1
    fi

# The latency of the host's chain as a distribution (software/bench/latency.cpp), built in Release in the benchmarks'
# directory; the numbers also in $HFT_BUILD_DIR/bench/latency.json. Fails if a run's own check does. Arguments go to the
# program (e.g. --cpu 3 --writer-cpu 2). Not in `just ci`: a short run is a ctest there.
[positional-arguments]
[script("bash")]
[unix]
cpp-latency *ARGS: _hft-latency
    set -euo pipefail
    out="$HFT_BUILD_DIR/bench"
    "$out/cmake/bench/hft_latency" --json "$out/latency.json" "$@"

# Build it
[private]
[script("bash")]
[unix]
_hft-latency:
    set -euo pipefail
    out="$HFT_BUILD_DIR/bench"
    cmake -S software -B "$out/cmake" -DCMAKE_BUILD_TYPE=Release -DHFT_SANITIZE=OFF -DHFT_COSIM=OFF
    cmake --build "$out/cmake" -j "$(nproc)" --target hft_latency

# The same on two isolated CPUs of a Raspberry Pi 5 (scripts/pi-latency.sh says how it stays reachable). MODE plan only
# says what would be done; isolate tries the isolation for 10 seconds with nothing on it; measure runs the program as
# the machine is and then isolated (ARGS go to it); restore undoes what an interrupted run left. All but plan ask for
# sudo. The output and the JSON files are in $HFT_BUILD_DIR/pi-latency.
[positional-arguments]
[script("bash")]
[unix]
pi-latency MODE="plan" *ARGS:
    set -euo pipefail
    mode=$1; shift
    out="$HFT_BUILD_DIR/pi-latency"
    mkdir -p "$out"
    args=()
    if [ "$mode" = measure ]; then
      just _hft-latency
      args=("$HFT_BUILD_DIR/bench/cmake/bench/hft_latency" "$out")
    fi
    # tee -i: Ctrl-C is the script's to handle, and its last lines still reach the file
    bash scripts/pi-latency.sh "$mode" "${args[@]}" "$@" 2>&1 | tee -i "$out/$mode.log"

# doctor + gen-check + lint + formal + test + cpp-san + cpp-tsan + cosim + test-long + coverage (the old coverage files
# deleted first). `just cpp` is not in it: `just cosim` builds and runs the same tests.
[unix]
ci: doctor gen-check lint formal coverage-clean test cpp-san cpp-tsan cosim test-long (coverage "--strict")

# ---------- Windows: forward Linux recipes to WSL ----------

# Bootstrap WSL (uv, just, pinned tools, Python env)
[windows]
setup:
    wsl -d {{ distro }} --cd "{{ root }}" -- bash -lc "./scripts/bootstrap.sh"

# Check the forwarding and the WSL toolchain
[windows]
doctor: forward-check
    wsl -d {{ distro }} --cd "{{ root }}" -- bash -lc "just doctor"

# Check that Invoke-Wsl hands every argument to WSL intact: spaces, both quotes, $, *, a trailing \, empty, ;
[windows]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
forward-check:
    {{ wsl_run }}
    $want = @('-k', 'a and b', "it's", 'say "hi"', '$HOME', '*', 'back\', '', 'x;y')
    $got = @(Invoke-Wsl printf '<%s>\n' @want)
    $exp = @($want | ForEach-Object { "<$_>" })
    if ($LASTEXITCODE -ne 0 -or ($got -join "`n") -cne ($exp -join "`n")) {
      Write-Host "forward-check: FAILED`n want: $($exp -join ' ')`n got:  $($got -join ' ')"
      exit 1
    }
    Write-Host "forward-check: PASS ($($want.Count) arguments)"

# Lint in WSL (Verilator + Verible + format check, ruff)
[windows]
lint:
    wsl -d {{ distro }} --cd "{{ root }}" -- bash -lc "just lint"

# Run all cocotb tests in WSL
[windows]
[positional-arguments]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
test *ARGS:
    {{ wsl_run }}
    Invoke-Wsl just test @args; exit $LASTEXITCODE

# Run the long tests only in WSL
[windows]
[positional-arguments]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
test-long *ARGS:
    {{ wsl_run }}
    Invoke-Wsl just test-long @args; exit $LASTEXITCODE

# The clock-ratio matrix in WSL
[windows]
[positional-arguments]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
stress *ARGS:
    {{ wsl_run }}
    Invoke-Wsl just stress @args; exit $LASTEXITCODE

# Run tests matching NAME in WSL
[windows]
[positional-arguments]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
test-one NAME *ARGS:
    {{ wsl_run }}
    Invoke-Wsl just test-one @args; exit $LASTEXITCODE

# Real-data model check in WSL
[windows]
[positional-arguments]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
itch-real *ARGS:
    {{ wsl_run }}
    Invoke-Wsl just itch-real @args; exit $LASTEXITCODE

# Real data through the RTL in WSL
[windows]
[positional-arguments]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
itch-real-rtl *ARGS:
    {{ wsl_run }}
    Invoke-Wsl just itch-real-rtl @args; exit $LASTEXITCODE

# The latency report in WSL
[windows]
latency:
    wsl -d {{ distro }} --cd "{{ root }}" -- bash -lc "just latency"

# The coverage report in WSL
[windows]
[positional-arguments]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
coverage *ARGS:
    {{ wsl_run }}
    Invoke-Wsl just coverage @args; exit $LASTEXITCODE

# Delete the coverage files in WSL
[windows]
coverage-clean:
    wsl -d {{ distro }} --cd "{{ root }}" -- bash -lc "just coverage-clean"

# The formal proofs in WSL
[windows]
[positional-arguments]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
formal *ARGS:
    {{ wsl_run }}
    Invoke-Wsl just formal @args; exit $LASTEXITCODE

# Re-run one test with FST tracing in WSL
[windows]
[positional-arguments]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
waves NAME:
    {{ wsl_run }}
    Invoke-Wsl just waves @args; exit $LASTEXITCODE

# Format the RTL and the Python in WSL
[windows]
fmt:
    wsl -d {{ distro }} --cd "{{ root }}" -- bash -lc "just fmt"

# Regenerate the CSR and event descriptor outputs in WSL
[windows]
gen:
    wsl -d {{ distro }} --cd "{{ root }}" -- bash -lc "just gen"

# Check the committed generated files in WSL
[windows]
gen-check:
    wsl -d {{ distro }} --cd "{{ root }}" -- bash -lc "just gen-check"

# The C++ co-simulation in WSL
[windows]
cosim:
    wsl -d {{ distro }} --cd "{{ root }}" -- bash -lc "just cosim"

# The C++ tests without a simulator in WSL (arguments go to ctest)
[windows]
[positional-arguments]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
cpp *ARGS:
    {{ wsl_run }}
    Invoke-Wsl just cpp @args; exit $LASTEXITCODE

# The C++ tests with sanitizers in WSL (arguments go to ctest)
[windows]
[positional-arguments]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
cpp-san *ARGS:
    {{ wsl_run }}
    Invoke-Wsl just cpp-san @args; exit $LASTEXITCODE

# The robustness tests on new random input, in WSL
[windows]
cpp-fuzz SECONDS="60" SEED="":
    wsl -d {{ distro }} --cd "{{ root }}" -- bash -lc "just cpp-fuzz {{ SECONDS }} {{ SEED }}"

# The C++ tests' coverage report in WSL
[windows]
cpp-coverage:
    wsl -d {{ distro }} --cd "{{ root }}" -- bash -lc "just cpp-coverage"

# The tests with several threads with ThreadSanitizer, in WSL
[windows]
[positional-arguments]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
cpp-tsan *ARGS:
    {{ wsl_run }}
    Invoke-Wsl just cpp-tsan @args; exit $LASTEXITCODE

# The benchmarks in WSL (arguments go to the benchmark)
[windows]
[positional-arguments]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
bench *ARGS:
    {{ wsl_run }}
    Invoke-Wsl just bench @args; exit $LASTEXITCODE

# The latency program in WSL (arguments go to the program)
[windows]
[positional-arguments]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
cpp-latency *ARGS:
    {{ wsl_run }}
    Invoke-Wsl just cpp-latency @args; exit $LASTEXITCODE

# doctor + gen-check + lint + formal + test + cpp-san + cpp-tsan + cosim + test-long + coverage in WSL
[windows]
ci:
    wsl -d {{ distro }} --cd "{{ root }}" -- bash -lc "just ci"

# ---------- Vivado (Windows, or Linux with vivado on PATH) ----------

# Regenerate the board-less Vivado project under build/vivado/<PART>
[windows]
vivado-project PART=fpga_part:
    New-Item -ItemType Directory -Force build/vivado | Out-Null; Set-Location build/vivado; & "{{ vivado }}" -mode batch -nojournal -log create_project.log -source ../../firmware/scripts/vivado/create_project.tcl -tclargs {{ PART }}

# OOC synthesis + CDC constraints + timing/report_cdc gate. ARGS: extra filelists or NAME:VALUE generics
[windows]
synth-ooc TOP PROFILE="net2host" *ARGS:
    just synth-ooc-on {{ fpga_part }} {{ TOP }} {{ PROFILE }} {{ ARGS }}

# synth-ooc on a given part (e.g. the reference part: just synth-ooc-on xcku5p-ffvb676-2-e ...)
[windows]
synth-ooc-on PART TOP PROFILE="net2host" *ARGS:
    $t = -join (@('{{ ARGS }}'.Split(' ')) | Where-Object { $_ -match ':' -or $_ -eq 'impl' } | ForEach-Object { '_' + ($_ -replace ':', '') }); New-Item -ItemType Directory -Force build/vivado | Out-Null; Set-Location build/vivado; & "{{ vivado }}" -mode batch -nojournal -log "synth_{{ TOP }}_{{ PROFILE }}_{{ PART }}$t.log" -source ../../firmware/scripts/vivado/synth_ooc.tcl -tclargs {{ TOP }} {{ PART }} {{ PROFILE }} common.f xilinx.f synth_ooc.f {{ ARGS }}

# F5 gate: hft_csr_wrap placed and routed on ref_part (156.25/250 MHz) and the A7 (156.25/125 MHz)
[windows]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
synth-csr:
    $csr = @("core.f", "csr.f", "synth_ooc_csr.f")
    $runs = @(
      @("gate", "{{ ref_part }}", "hft_csr_wrap_ooc", "net2host", ($csr + "impl")),
      @("gate", "{{ fpga_part }}", "hft_csr_wrap_ooc", "net2host125", ($csr + "impl")),
      @("info", "{{ fpga_part }}", "hft_csr_wrap_ooc", "net2host", $csr),
      @("info", "{{ ref_part }}", "eth_ip_udp_rx_ooc", "net2host", @("core.f", "synth_ooc_core.f"))
    )
    $bad = 0
    foreach ($r in $runs) {
      $out = just synth-ooc-on $r[1] $r[2] $r[3] @($r[4]) 2>&1
      $rc = $LASTEXITCODE
      ($out | Select-String "^HFT_SYNTH").Line | ForEach-Object { "$($r[0]): $_" }
      if ($rc -ne 0 -and $r[0] -eq "gate") { $bad++ }
    }
    if ($bad) { Write-Host "synth-csr: $bad gate run(s) FAILED"; exit 1 }
    Write-Host "synth-csr: gates PASS"

# 250 MHz, information only: just synth-ooc eth_ip_udp_rx_ooc host2net core.f synth_ooc_core.f
# The event path (packer, FIFO, ring writer) runs with its host clock: ref_part 250 MHz, the A7 125 MHz.
# Core blocks at net_clk (156.25 MHz) and the event path, placed and routed on the A7 and ref_part, gated
[windows]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
synth-core:
    $runs = @()
    foreach ($top in "eth_ip_udp_rx_ooc", "moldudp64_rx_ooc", "itch_decoder_ooc", "order_path_ooc") {
      foreach ($part in "{{ fpga_part }}", "{{ ref_part }}") { $runs += ,@($part, $top, "net2host") }
    }
    $runs += ,@("{{ ref_part }}", "event_path_ooc", "net2host")
    $runs += ,@("{{ fpga_part }}", "event_path_ooc", "net2host125")
    $bad = 0
    foreach ($r in $runs) {
      $out = just synth-ooc-on $r[0] $r[1] $r[2] core.f synth_ooc_core.f impl 2>&1
      if ($LASTEXITCODE) { $bad++ }
      ($out | Select-String "^HFT_SYNTH").Line
    }
    if ($bad) { Write-Host "synth-core: $bad gate run(s) FAILED"; exit 1 }
    Write-Host "synth-core: gates PASS"

# RING_DATA_W = 512 is gated on ref_part (156.25/250 MHz) and the A7 (156.25/125 MHz); RING_DATA_W = 128 on the A7
# (the PCIe Gen2 x4 bridge width) is information only.
# F8 gate: the whole core (HFT_Core) placed and routed
[windows]
[script("powershell.exe", "-NoLogo", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File")]
[extension(".ps1")]
synth-top:
    $top = @("core.f", "csr.f", "top.f", "synth_ooc_top.f")
    $runs = @(
      @("gate", "{{ ref_part }}", "net2host", ($top + "impl")),
      @("gate", "{{ fpga_part }}", "net2host125", ($top + "impl")),
      @("info", "{{ fpga_part }}", "net2host125", ($top + "RING_DATA_W:128" + "impl"))
    )
    $bad = 0
    $sum = @()
    foreach ($r in $runs) {
      # Vivado's output streams live (a run takes up to an hour); the summary lines are repeated at the end.
      $out = [System.Collections.Generic.List[string]]::new()
      just synth-ooc-on $r[1] hft_core_ooc $r[2] @($r[3]) 2>&1 | ForEach-Object { $out.Add("$_"); "$_" }
      $rc = $LASTEXITCODE
      $sum += ($out | Select-String "^HFT_(SYNTH|SLACK|STAGE)").Line | ForEach-Object { "$($r[0]): $_" }
      if ($rc -ne 0) { $sum += "$($r[0]): exit code $rc ($($r[1]) $($r[2]) $($r[3] -join ' '))" }
      if ($rc -ne 0 -and $r[0] -eq "gate") { $bad++ }
    }
    "==== synth-top summary ===="
    $sum
    if ($bad) { Write-Host "synth-top: $bad gate run(s) FAILED"; exit 1 }
    Write-Host "synth-top: gates PASS"

# Gate every common block in both clock directions; prints one HFT_SYNTH line per run
[windows]
synth-common:
    $runs = @("reset_sync","sync_bit","axis_register","axis_skid_buffer","cdc_handshake","cdc_async_fifo_ooc","cdc_async_fifo_ooc IMPL:xpm"); $bad = 0; foreach ($r in $runs) { foreach ($p in "net2host","host2net") { $a = $r.Split(" "); $out = just synth-ooc $a[0] $p @($a | Select-Object -Skip 1) 2>&1; if ($LASTEXITCODE) { $bad++ }; ($out | Select-String "^HFT_SYNTH").Line } }; if ($bad) { Write-Host "synth-common: $bad run(s) FAILED"; exit 1 }; Write-Host "synth-common: all PASS"

# Cross-simulator FIFO check in XSIM: IMPL = portable | xpm (same TB and seed as `just test`)
[windows]
xsim-test IMPL="xpm" SEED="1":
    New-Item -ItemType Directory -Force build/vivado | Out-Null; Set-Location build/vivado; & "{{ vivado }}" -mode batch -nojournal -log xsim_{{ IMPL }}.log -source ../../firmware/scripts/vivado/xsim_run.tcl -tclargs {{ IMPL }} {{ SEED }}

# Cross-simulator FIFO check in XSIM: IMPL = portable | xpm (same TB and seed as `just test`)
[unix]
xsim-test IMPL="xpm" SEED="1":
    mkdir -p build/vivado && cd build/vivado && {{ vivado }} -mode batch -nojournal -log xsim_{{ IMPL }}.log -source ../../firmware/scripts/vivado/xsim_run.tcl -tclargs {{ IMPL }} {{ SEED }}

# Regenerate the board-less Vivado project under build/vivado/<PART>
[unix]
vivado-project PART=fpga_part:
    mkdir -p build/vivado && cd build/vivado && {{ vivado }} -mode batch -nojournal -log create_project.log -source ../../firmware/scripts/vivado/create_project.tcl -tclargs {{ PART }}

# OOC synthesis + CDC constraints + timing/report_cdc gate. ARGS: extra filelists or NAME:VALUE generics
[unix]
synth-ooc TOP PROFILE="net2host" *ARGS:
    just synth-ooc-on {{ fpga_part }} {{ TOP }} {{ PROFILE }} {{ ARGS }}

# synth-ooc on a given part (e.g. the reference part: just synth-ooc-on xcku5p-ffvb676-2-e ...)
[unix]
synth-ooc-on PART TOP PROFILE="net2host" *ARGS:
    t=$(for a in {{ ARGS }}; do case "$a" in *:*|impl) printf '_%s' "$(printf %s "$a" | tr -d :)";; esac; done); mkdir -p build/vivado && cd build/vivado && {{ vivado }} -mode batch -nojournal -log "synth_{{ TOP }}_{{ PROFILE }}_{{ PART }}$t.log" -source ../../firmware/scripts/vivado/synth_ooc.tcl -tclargs {{ TOP }} {{ PART }} {{ PROFILE }} common.f xilinx.f synth_ooc.f {{ ARGS }}

# F5 gate: hft_csr_wrap placed and routed on ref_part (156.25/250 MHz) and the A7 (156.25/125 MHz)
[script("bash")]
[unix]
synth-csr:
    bad=0
    run() {  # gate|info PART TOP PROFILE LISTS...
      local kind=$1; shift
      out=$(just synth-ooc-on "$@" 2>&1); rc=$?
      grep '^HFT_SYNTH' <<<"$out" | sed "s/^/$kind: /"
      [ $rc = 0 ] || [ "$kind" = info ] || bad=$((bad + 1))
    }
    run gate {{ ref_part }} hft_csr_wrap_ooc net2host core.f csr.f synth_ooc_csr.f impl
    run gate {{ fpga_part }} hft_csr_wrap_ooc net2host125 core.f csr.f synth_ooc_csr.f impl
    run info {{ fpga_part }} hft_csr_wrap_ooc net2host core.f csr.f synth_ooc_csr.f
    run info {{ ref_part }} eth_ip_udp_rx_ooc net2host core.f synth_ooc_core.f
    [ $bad = 0 ] && echo "synth-csr: gates PASS" || { echo "synth-csr: $bad gate run(s) FAILED"; exit 1; }

# 250 MHz, information only: just synth-ooc eth_ip_udp_rx_ooc host2net core.f synth_ooc_core.f
# The event path (packer, FIFO, ring writer) runs with its host clock: ref_part 250 MHz, the A7 125 MHz.
# Core blocks at net_clk (156.25 MHz) and the event path, placed and routed on the A7 and ref_part, gated
[script("bash")]
[unix]
synth-core:
    bad=0
    run() {  # PART TOP PROFILE
      out=$(just synth-ooc-on "$1" "$2" "$3" core.f synth_ooc_core.f impl 2>&1); rc=$?
      grep '^HFT_SYNTH' <<<"$out"
      [ $rc = 0 ] || bad=$((bad + 1))
    }
    for top in eth_ip_udp_rx_ooc moldudp64_rx_ooc itch_decoder_ooc order_path_ooc; do
      for part in {{ fpga_part }} {{ ref_part }}; do
        run "$part" "$top" net2host
      done
    done
    run {{ ref_part }} event_path_ooc net2host
    run {{ fpga_part }} event_path_ooc net2host125
    [ $bad = 0 ] && echo "synth-core: gates PASS" || { echo "synth-core: $bad gate run(s) FAILED"; exit 1; }

# RING_DATA_W = 512 is gated on ref_part (156.25/250 MHz) and the A7 (156.25/125 MHz); RING_DATA_W = 128 on the A7
# (the PCIe Gen2 x4 bridge width) is information only.
# F8 gate: the whole core (HFT_Core) placed and routed
[script("bash")]
[unix]
synth-top:
    bad=0
    sum=""
    tmp=$(mktemp)
    trap 'rm -f "$tmp"' EXIT
    run() {  # gate|info PART PROFILE ARGS...
      local kind=$1; shift
      # Vivado's output streams live (a run takes up to an hour); the summary lines are repeated at the end.
      just synth-ooc-on "$1" hft_core_ooc "${@:2}" core.f csr.f top.f synth_ooc_top.f impl 2>&1 | tee "$tmp"
      rc=${PIPESTATUS[0]}
      sum+="$(grep -E '^HFT_(SYNTH|SLACK|STAGE)' "$tmp" | sed "s/^/$kind: /")"$'\n'
      [ $rc = 0 ] || sum+="$kind: exit code $rc ($*)"$'\n'
      [ $rc = 0 ] || [ "$kind" = info ] || bad=$((bad + 1))
    }
    run gate {{ ref_part }} net2host
    run gate {{ fpga_part }} net2host125
    run info {{ fpga_part }} net2host125 RING_DATA_W:128
    echo "==== synth-top summary ===="
    printf '%s' "$sum"
    [ $bad = 0 ] && echo "synth-top: gates PASS" || { echo "synth-top: $bad gate run(s) FAILED"; exit 1; }

# Gate every common block in both clock directions; prints one HFT_SYNTH line per run
[script("bash")]
[unix]
synth-common:
    bad=0
    for r in reset_sync sync_bit axis_register axis_skid_buffer cdc_handshake cdc_async_fifo_ooc "cdc_async_fifo_ooc IMPL:xpm"; do
      for p in net2host host2net; do
        set -- $r
        out=$(just synth-ooc "$1" "$p" "${@:2}" 2>&1)
        rc=$?
        grep '^HFT_SYNTH' <<<"$out"
        [ $rc = 0 ] || bad=$((bad + 1))
      done
    done
    [ $bad = 0 ] && echo "synth-common: all PASS" || { echo "synth-common: $bad run(s) FAILED"; exit 1; }

# Remove build outputs (keeps .tools/ and .venv/)
clean:
    @echo "removing {{ build }}"
    {{ if os_family() == "windows" { "Remove-Item -Recurse -Force -ErrorAction SilentlyContinue '" + build + "'" } else { "rm -rf '" + build + "'" } }}

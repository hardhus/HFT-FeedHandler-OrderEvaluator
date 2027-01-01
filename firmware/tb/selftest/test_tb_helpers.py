"""Simulator-free self-tests of the shared test helpers."""

import ast
import json
import os
import random
import re
import subprocess
from pathlib import Path

import pytest
from common import coverage_report, line_rate, places
from common.clocks import MATRIX, PROFILES, profile
from common.coverage import REPORT, Coverage
from common.filelist import read_filelist
from common.junit import tidy_junit
from common.latency import LatencyLog, merge
from common.runner import (
    FILELISTS,
    REPO,
    WAIVERS,
    build_key,
    env_dir_name,
    failure_lines,
    run_problems,
    sim_filelists,
    sources_for,
)
from common.scoreboard import Scoreboard
from model import mold
from model.itch import Bitmap, ItchConfig, classify, itch_stream


def test_scoreboard_in_order():
    sb = Scoreboard("t")
    for x in (1, 2, 3):
        sb.push(x)
    for x in (1, 2, 3):
        sb.pop_check(x)
    sb.check_empty()


@pytest.mark.parametrize(
    "pushed, observed",
    [([1, 2], [2]), ([1], [1, 1]), ([1, 2], [1])],
    ids=["reorder", "duplicate", "loss"],
)
def test_scoreboard_detects_errors(pushed, observed):
    sb = Scoreboard("t")
    for x in pushed:
        sb.push(x)
    with pytest.raises(AssertionError):
        for x in observed:
            sb.pop_check(x)
        sb.check_empty()


def test_build_key_depends_on_config_and_sources(tmp_path):
    src = tmp_path / "a.sv"
    src.write_text("module a; endmodule\n")
    k1 = build_key("a", {"p": 1}, [src])
    assert k1 == build_key("a", {"p": 1}, [src])
    assert k1 != build_key("a", {"p": 2}, [src])
    src.write_text("module a; logic x; endmodule\n")
    assert k1 != build_key("a", {"p": 1}, [src])


def test_env_dir_name_is_order_independent():
    assert env_dir_name({"A": "1", "B": "2"}) == env_dir_name({"B": "2", "A": "1"})
    assert env_dir_name({"A": "1"}) != env_dir_name({"A": "2"})


def test_clock_profiles(monkeypatch):
    monkeypatch.setenv("RATIO", "net2host")
    assert profile() == PROFILES["net2host"]
    assert profile("same")[0] == profile("same")[1]


def test_clock_matrix():
    """audit/16 S3: cocotb's Clock (start_clock without jitter) raises on an odd period in ps; every matrix profile is
    net 156.25 MHz and unjittered."""
    for name, (a, b, _) in PROFILES.items():
        assert a % 2 == 0 and b % 2 == 0, name
    assert set(MATRIX) <= set(PROFILES)
    for name in MATRIX:
        assert PROFILES[name][0] == 6400 and PROFILES[name][2] == 0, name
    assert {PROFILES[n][1] for n in (*MATRIX, "net2host")} == {8000, 6400, 4000, 3334}  # audit/04 scenario 9


def test_tidy_junit(tmp_path):
    report = tmp_path / "r.xml"
    report.write_text(
        '<?xml version="1.0" encoding="utf-8"?><testsuites><testsuite name="pytest" tests="2">'
        '<testcase classname="m" name="t[b]@m::t[x=1]" time="1" />'
        '<testcase classname="m" name="t[a]@m::t[x=1]" time="2"><failure message="boom" /></testcase>'
        "</testsuite></testsuites>"
    )
    tidy_junit(report)
    text = report.read_text()
    lines = text.splitlines()
    assert len(lines) > 4, "report should be indented, one element per line"
    assert "@" not in text, "xdist group suffix should be removed"
    assert text.index('name="t[a]"') < text.index('name="t[b]"'), "cases should be sorted"
    assert '<failure message="boom"' in text, "failure details must be kept"


def test_sim_filelists_adds_sva_partners():
    assert sim_filelists(["common.f", "core.f"], sva=True) == ["common.f", "core.f", "sva.f", "sva_core.f"]
    assert sim_filelists(["common.f"], sva=True) == ["common.f", "sva.f"], "F1 builds must not see sva_core.f"
    assert sim_filelists(["common.f", "core.f"], sva=False) == ["common.f", "core.f"]
    assert sim_filelists(["common.f", "core.f", "csr.f"], sva=True) == [
        "common.f", "core.f", "csr.f", "sva.f", "sva_core.f", "sva_csr.f"
    ]  # fmt: skip


def test_waivers_only_in_builds_with_core_or_generated_rtl():
    """Builds with hft_pkg (core.f) or generated RTL (csr.f) get the Verilator waiver file, once;
    the common-block (F1) builds do not, so a new waiver does not rebuild them."""
    csr = sources_for(["common.f", "core.f", "csr.f"])
    assert csr[0] == WAIVERS and csr.count(WAIVERS) == 1
    assert sources_for(["common.f", "core.f"])[0] == WAIVERS
    assert WAIVERS not in sources_for(["common.f"])


def test_coverage_empty_required_bin_fails(tmp_path):
    cov = Coverage("g", ["a", "b"])
    cov.hit("a")
    with pytest.raises(AssertionError, match="'b'"):
        cov.check(tmp_path)
    assert json.loads((tmp_path / REPORT).read_text())["g"]["empty"] == ["b"], "report is written on failure too"


def test_coverage_unknown_bin_fails():
    cov = Coverage("g", ["a"])
    with pytest.raises(AssertionError, match="unknown bin"):
        cov.hit("A")


def test_coverage_report(tmp_path):
    first = Coverage("first", ["x"])
    first.hit("x")
    first.check(tmp_path)
    second = Coverage("second", ["y", "z"])
    for b in ("y", "y", "z"):
        second.hit(b)
    second.check(tmp_path)
    report = json.loads((tmp_path / REPORT).read_text())
    assert report == {
        "first": {"bins": {"x": 1}, "empty": []},
        "second": {"bins": {"y": 2, "z": 1}, "empty": []},
    }, "groups sharing a run directory keep separate entries"


def write_run(build: Path, name: str, groups: dict[str, dict[str, int]], age: int = 0) -> Path:
    """A run directory's coverage.json, `age` seconds old."""
    path = build / "sim" / name / "run_0" / REPORT
    path.parent.mkdir(parents=True)
    path.write_text(
        json.dumps({g: {"bins": b, "empty": [k for k, n in b.items() if not n]} for g, b in groups.items()})
    )
    t = path.stat().st_mtime - age
    os.utime(path, (t, t))
    return path


def full_runs(build: Path) -> None:
    """Every expected group with every bin hit (a group a cross maps to: with the cross's bins)."""
    for g in coverage_report.EXPECTED:
        bins = [b for parts in coverage_report.CROSSES.values() for g2, want in parts if g2 == g for b in want]
        bins = bins or ["a", "b"]
        write_run(build, g, {g: dict.fromkeys(bins, 1)})


def test_coverage_merge(tmp_path):
    """All groups, all bins: no failure; runs of one group add up; the crosses and the pending ones are reported."""
    full_runs(tmp_path)
    write_run(tmp_path, "order_tx_builder_2", {"order_tx_builder": {"a": 2, "b": 0}})
    fail, warn = coverage_report.report(tmp_path, strict=True)
    assert fail == [] and warn == []
    data = json.loads((tmp_path / "coverage_report.json").read_text())
    assert data["groups"]["order_tx_builder"] == {"a": 3, "b": 1} and data["files"]["order_tx_builder"] == 2
    md = (tmp_path / "coverage_report.md").read_text()
    assert "event_ring_writer_512: 8/8 bins hit" in md


def test_coverage_crosses():
    """audit/04 §4's five crosses are all mapped, each to bins of expected groups, with no bin twice in a group."""
    assert len(coverage_report.CROSSES) == 5
    for cross, parts in coverage_report.CROSSES.items():
        assert parts, cross
        for g, want in parts:
            assert g in coverage_report.EXPECTED and want and len(set(want)) == len(want), (cross, g)


def test_coverage_merge_holes_fail(tmp_path):
    """A missing group, a bin empty in every run, and a cross bin the group lacks all fail."""
    full_runs(tmp_path)
    (tmp_path / "sim" / "strategy_engine" / "run_0" / REPORT).unlink()
    write_run(tmp_path, "itch_2", {"itch_decoder": {"a": 0, "b": 0}})
    (tmp_path / "sim" / "itch_decoder" / "run_0" / REPORT).write_text(
        json.dumps({"itch_decoder": {"bins": {"a": 1, "b": 0}, "empty": ["b"]}})
    )
    write_run(tmp_path, "ring_2", {"event_ring_writer_64": dict.fromkeys(coverage_report.RING_STATES[1:], 1)}, age=-5)
    fail, _ = coverage_report.report(tmp_path)
    text = "\n".join(fail)
    assert "group strategy_engine missing" in text
    assert "group itch_decoder: 1 empty bin(s): ['b']" in text
    assert "group event_ring_writer_64 has no bin(s) ['empty_phase0']" in text


@pytest.mark.parametrize("group", coverage_report.EXPECTED)
def test_coverage_merge_missing_group_fails(tmp_path, group):
    """Every expected group missing alone fails, by name, and nothing else does (S7: a check that skipped the first
    group passed every other test)."""
    full_runs(tmp_path)
    (tmp_path / "sim" / group / "run_0" / REPORT).unlink()
    fail, warn = coverage_report.report(tmp_path, strict=True)
    assert fail == [f"group {group} missing (run just test and just test-long)"] and warn == []


def test_coverage_merge_stale(tmp_path):
    """A file older than its group's newest with another bin set is left out: it cannot fill a bin the current runs
    miss. A warning by default, a failure with --strict; a group nobody expects likewise."""
    full_runs(tmp_path)
    stale = write_run(tmp_path, "risk_old", {"order_tx_builder": {"a": 1, "b": 1, "gone": 1}}, age=3600)
    write_run(tmp_path, "extra", {"no_such_group": {"x": 1}})
    fail, warn = coverage_report.report(tmp_path)
    assert fail == [] and len(warn) == 2 and str(stale) in warn[1] + warn[0]
    data = json.loads((tmp_path / "coverage_report.json").read_text())
    assert data["groups"]["order_tx_builder"] == {"a": 1, "b": 1}
    fail, _ = coverage_report.report(tmp_path, strict=True)
    assert len(fail) == 2 and any("stale" in f for f in fail) and any("no_such_group" in f for f in fail)


def test_coverage_expected_groups():
    """EXPECTED names exactly the Coverage groups the tests declare (an added group must be listed, a removed one
    dropped)."""
    tb = REPO / "firmware" / "tb"
    names = set()
    for f in [*tb.glob("unit/test_*.py"), *tb.glob("system/test_*.py")]:
        for m in re.finditer(r'Coverage\(\s*f?"([^"]+)"', f.read_text(encoding="utf-8")):
            names.add(m.group(1))
    widths = {"event_ring_writer_{b.data_w}": ("event_ring_writer_512", "event_ring_writer_64")}
    names = {n for k in names for n in widths.get(k, (k,))}
    assert names == set(coverage_report.EXPECTED)


def test_latency_merge(tmp_path):
    """Each profile's file goes into the merged report; phases of one case share a table row as a range, a case
    without an order shows '-', and the note on what is not measured is there."""
    a = LatencyLog("net2host", 6400, 4000, 0)
    for k, ns in enumerate((82.8, 79.6)):
        a.add(f"1 msg, phase {k}", beats=13, msg_sof=16, ev_sof=18, tx_sof=26, tx_eof=13, entry_ns_eof=ns)
    a.add("no order", beats=13, msg_sof=16, ev_sof=18, entry_ns_eof=80.0)
    a.add("8 msgs", beats=46, msg_sof=16, ev_sof=18, tx_sof=59, tx_eof=13, order_ns_eof=147.6, order_queued=True)
    a.write(tmp_path)
    LatencyLog("host2net", 4000, 6400, 0).write(tmp_path)
    js, md = merge(tmp_path)
    assert sorted(json.loads(js.read_text())) == ["host2net", "net2host"]
    text = md.read_text()
    assert "| 1 msg | 13 | 16 | 18 | 26 | 13 | 79.6..82.8 | - |" in text
    assert "| no order | 13 | 16 | 18 | - | - | 80 | - |" in text
    assert "| 8 msgs | 46 | 16 | 18 | 59 | 13 | - | 147.6 (waited) |" in text
    assert "## host2net: net 250.00 MHz, host 156.25 MHz" in text and "Not measured here" in text


def test_latency_merge_without_rows_fails(tmp_path):
    with pytest.raises(SystemExit, match="no latency files"):
        merge(tmp_path)


def test_line_rate_floods():
    """The two overload floods: full packets of 6-byte (181) and 12-byte (103) messages within the UDP payload."""
    rng = random.Random(1)
    for flood, n, size in ((line_rate.flood_unknown, 181, 6), (line_rate.flood_small, 103, 12)):
        (msgs,) = flood(rng, 1)
        assert len(msgs) == n and {len(m) for m in msgs} == {size}
        assert line_rate.payload_of(msgs) <= line_rate.UDP_MAX < line_rate.payload_of(msgs) + size + 2
    assert all(m[0] not in b"SRHYLVWKJhAFECXDUPQBINO" for m in line_rate.flood_unknown(rng, 1)[0])


def test_line_rate_queue_model():
    """One packet alone: every entry is written before the commit, so the peak is its size. A flood the writer
    keeps up with stays at one packet; one above the capacity grows without bound."""
    rng = random.Random(2)
    one = line_rate.flood_small(rng, 1)
    assert line_rate.queue_peak(one, 6400, 4000) == 103
    assert line_rate.queue_peak(line_rate.flood_small(rng, 20), 6400, 4000) == 103  # capacity 0.8 > 0.548
    slow = [line_rate.queue_peak(line_rate.flood_small(rng, n), 4000, 6400) for n in (20, 40)]  # capacity 0.3125
    assert line_rate.FIFO_DEPTH < slow[0] < slow[1] - 20 * 103 * (1 - 0.3125 / 0.548) * 0.9, slow
    assert line_rate.capacity(6400, 3334) > 0.958 > line_rate.capacity(6400, 4000)  # the 6-byte flood's demand


def test_line_rate_verdict():
    depth, allow = line_rate.FIFO_DEPTH, line_rate.ALLOW
    assert not line_rate.verdict(depth - allow) and line_rate.verdict(depth + allow + 1)
    for peak in (depth - allow + 1, depth, depth + allow):
        with pytest.raises(AssertionError, match="no clear expectation"):
            line_rate.verdict(peak)


@pytest.mark.parametrize("ratio", PROFILES)
def test_line_rate_depth_edge(ratio):
    """Every profile has depth-edge floods (tc_line_rate_depth_edge): the low phase's peak lies in EDGE_LOW with more
    entries than the depth, the high phase's in EDGE_HIGH, and only a profile whose capacity meets the 6-byte demand
    has no high phase."""
    net_ps, host_ps, _ = PROFILES[ratio]
    low, high = line_rate.DEPTH_EDGE[ratio]
    assert (high is None) == (line_rate.capacity(net_ps, host_ps) >= line_rate.unknown_demand())
    for size, band in ((low, line_rate.EDGE_LOW), (high, line_rate.EDGE_HIGH)):
        if size is None:
            continue
        peak = line_rate.queue_peak(line_rate.flood_sized(random.Random(0), *size), net_ps, host_ps)
        assert band[0] <= peak <= band[1], (size, peak, band)
    assert low[0] * low[1] > line_rate.FIFO_DEPTH
    assert set(line_rate.DEPTH_EDGE) == set(PROFILES)


def test_line_rate_sustained_mix():
    """Both sizes in every profile's mix, and fewer small ones where the writer is slow."""
    shares = [line_rate.small_share(line_rate.capacity(6400, h)) for h in (3334, 4000, 6400, 8000)]
    assert shares == sorted(shares, reverse=True) and 0 < shares[-1] and shares[0] == 0.75
    packets = line_rate.sustained(random.Random(3), 50, line_rate.capacity(4000, 6400))
    sizes = {len(m) for msgs in packets for m in msgs}
    assert 12 in sizes and 50 in sizes and all(line_rate.payload_of(m) <= line_rate.UDP_MAX for m in packets)


def test_failure_lines_lists_every_failed_test(tmp_path, monkeypatch):
    """Regression: the report kept only the first 12 matching lines, so with many failing
    tests the list of failed tests was cut (seen in the F2 S3 mutation runs)."""
    log = tmp_path / "sim.log"
    body = []
    for i in range(20):
        body += [
            f"{i}.00ns WARNING  cocotb.regression  test_m.tc_{i} failed",
            "Traceback:",
            f"AssertionError: detail {i}",
        ]
    log.write_text("\n".join(body) + "\n")
    out = failure_lines(log, limit=3).splitlines()
    assert [line for line in out if "cocotb.regression" in line] == [line for line in body if "regression" in line]
    assert sum("AssertionError" in line for line in out) == 3, "details stay bounded"
    monkeypatch.setenv("HFT_LOG_LINES", "5")
    assert sum("AssertionError" in line for line in failure_lines(log).splitlines()) == 5


def _results_xml(tmp_path, names):
    cases = "".join(f'<testcase classname="m" name="{n}" time="0" />' for n in names)
    path = tmp_path / "results.xml"
    path.write_text(f'<?xml version="1.0"?><testsuites><testsuite name="m">{cases}</testsuite></testsuites>')
    return path


def test_run_problems_catches_silent_passes(tmp_path):
    """Regression (verification hardening): a cocotb run with a testcase filter that matches
    nothing ran zero tests and still passed."""
    log = tmp_path / "sim.log"
    log.write_text("INFO all good\n")
    assert run_problems(_results_xml(tmp_path, ["tc_a", "tc_b"]), log, ["tc_a"]) == []
    assert "no cocotb test ran" in run_problems(_results_xml(tmp_path, []), log, None)
    assert any("did not run" in p for p in run_problems(_results_xml(tmp_path, ["tc_a"]), log, ["tc_a", "tc_x"]))
    assert any("did not run" in p for p in run_problems(_results_xml(tmp_path, ["tc_a"]), log, "tc_typo"))
    log.write_text("[100] %Error: x.sv:3: Assertion failed in top.a_check\n")
    assert any("reports errors" in p for p in run_problems(_results_xml(tmp_path, ["tc_a"]), log, None))
    assert any("no readable" in p for p in run_problems(tmp_path / "missing.xml", log, None))


def _unit_modules():
    """cocotb test modules: unit tests and system tests."""
    tb = REPO / "firmware" / "tb"
    return sorted([*(tb / "unit").glob("test_*.py"), *(tb / "system").glob("test_*.py")])


def forwarder_problems(justfile: str) -> list[str]:
    """Windows recipes that run in WSL and take parameters, yet do not hand them over through Invoke-Wsl as a
    [positional-arguments] script recipe (the justfile's wsl_run), or interpolate one into a command line."""
    out, attrs, lines = [], [], justfile.splitlines()
    for i, line in enumerate(lines):
        if line.startswith("["):
            attrs.append(line)
            continue
        head = re.match(r"([a-z][\w-]*)((?: [^:=]+)?):(?!=)", line)
        if head and "[windows]" in attrs:
            name, params = head[1], head[2].split()
            body = []
            for b in lines[i + 1 :]:
                if not b.startswith("    "):
                    break
                body.append(b)
            text = "\n".join(body)
            names = [p.lstrip("*+").split("=")[0] for p in params]
            if params and ("wsl " in text or "{{ wsl_run }}" in text):  # it runs in WSL
                if any("{{ %s }}" % n in text for n in names):
                    out.append(f"{name}: a parameter interpolated into the command")
                if "[positional-arguments]" not in attrs or f"Invoke-Wsl just {name} @args" not in text:
                    out.append(f"{name}: forwards parameters without Invoke-Wsl and [positional-arguments]")
        attrs = []
    return out


def test_windows_forwarders_pass_arguments_intact():
    """Regression (audit/16 S9): `just test -k "a or b"` on Windows ran no test, the forwarders joined the arguments
    into one string. Every Windows recipe that forwards parameters to WSL uses Invoke-Wsl; the old form is caught;
    the Windows `just doctor` runs forward-check, which sends the hard cases through it."""
    text = (REPO / "justfile").read_text(encoding="utf-8")
    assert forwarder_problems(text) == []
    old = '[windows]\ntest *ARGS:\n    wsl -d {{ distro }} --cd "{{ root }}" -- bash -lc "just test {{ ARGS }}"\n'
    assert forwarder_problems(old) == ["test: a parameter interpolated into the command",
                                       "test: forwards parameters without Invoke-Wsl and [positional-arguments]"]  # fmt: skip
    assert re.search(r"^\[windows\]\ndoctor: forward-check$", text, re.M), "the Windows doctor runs forward-check"
    assert "Invoke-Wsl" in text.split("\nforward-check:\n")[1].split("\n\n")[0]


def test_every_tc_is_a_cocotb_test():
    """A tc_* coroutine without @cocotb.test is never run and nothing would say so."""
    bare = []
    for path in _unit_modules():
        for node in ast.walk(ast.parse(path.read_text(encoding="utf-8"))):
            if isinstance(node, ast.AsyncFunctionDef) and node.name.startswith("tc_"):
                decorators = [ast.unparse(d.func if isinstance(d, ast.Call) else d) for d in node.decorator_list]
                if "cocotb.test" not in decorators:
                    bare.append(f"{path.name}:{node.lineno} {node.name}")
    assert not bare, f"tc_* without @cocotb.test: {bare}"


def test_long_test_groups_name_real_tests():
    """Every name in a module's LONG_TESTS is a tc_* defined in that module (a typo would make
    its pytest entry run nothing; run_problems also catches it at run time)."""
    for path in _unit_modules():
        tree = ast.parse(path.read_text(encoding="utf-8"))
        defined = {n.name for n in ast.walk(tree) if isinstance(n, ast.AsyncFunctionDef)}
        for node in tree.body:
            if isinstance(node, ast.Assign) and any(getattr(t, "id", "") == "LONG_TESTS" for t in node.targets):
                names = ast.literal_eval(node.value)
                assert set(names) <= defined, f"{path.name}: LONG_TESTS names no test: {set(names) - defined}"


def test_every_rtl_and_sva_file_is_listed_once():
    """An RTL or SVA file outside every filelist is neither linted nor simulated."""
    fw = REPO / "firmware"
    listed: dict[Path, list[str]] = {}
    lists = ("common.f", "core.f", "csr.f", "top.f", "xilinx.f", "synth_ooc.f", "synth_ooc_core.f",
             "synth_ooc_csr.f", "synth_ooc_top.f", "sva.f", "sva_core.f", "sva_csr.f")  # fmt: skip
    for name in lists:
        for path in read_filelist(FILELISTS / name):
            listed.setdefault(path, []).append(name)
    files = [p.resolve() for area in ("common", "core", "platform") for p in (fw / "rtl" / area).rglob("*.sv")]
    files += [p.resolve() for d in ("sva", "system") for p in (fw / "tb" / d).glob("*.sv")]
    unlisted = [str(p.relative_to(REPO)) for p in files if p not in listed]
    twice = {str(p.relative_to(REPO)): lists for p, lists in listed.items() if len(lists) > 1}
    assert not unlisted, f"not in any filelist: {unlisted}"
    assert not twice, f"in more than one filelist: {twice}"
    missing = [str(p) for p in listed if not p.exists()]
    assert not missing, f"filelist entries that do not exist: {missing}"


CPP_SUFFIXES = {".cpp", ".hpp", ".h"}


def unbuilt_cpp_sources(files: list[Path], cmakes: dict[Path, str]) -> tuple[list[Path], list[Path]]:
    """C++ files under software/ that no CMakeLists.txt names, and names that point at no file. A file is named in
    the CMakeLists.txt of its own directory or of a parent (paths relative to that CMakeLists.txt). Headers under
    software/include/ are exempt: the hft_headers target publishes the whole directory."""
    named = set()
    for cmake, text in cmakes.items():
        text = re.sub(r"#[^\n]*", "", text)  # comments
        for token in re.findall(r"[\w./-]+\.(?:cpp|hpp|h)\b", text):
            named.add((cmake.parent / token).resolve())
    include = (REPO / "software" / "include").resolve()
    unlisted = [f for f in files if f.resolve() not in named and include not in f.resolve().parents]
    missing = sorted(p for p in named if not p.exists())
    return unlisted, missing


def test_every_cpp_file_is_built():
    """audit/19 S1: a C++ file outside every CMake target is neither compiled nor linted (the C++ side's
    counterpart of test_every_rtl_and_sva_file_is_listed_once)."""
    # Tracked and new (untracked, not ignored) files: a source added but not yet committed is checked too.
    cmd = ["git", "ls-files", "-z", "--cached", "--others", "--exclude-standard", "--", "software"]
    out = subprocess.run(cmd, cwd=REPO, capture_output=True, check=True)
    names = [n for n in out.stdout.decode().split("\0") if n]
    files = [REPO / n for n in names if Path(n).suffix in CPP_SUFFIXES]
    cmakes = {REPO / n: (REPO / n).read_text(encoding="utf-8") for n in names if Path(n).name == "CMakeLists.txt"}
    assert files and cmakes, "no C++ files or no CMakeLists.txt found under software/"
    unlisted, missing = unbuilt_cpp_sources(files, cmakes)
    assert not unlisted, f"in no CMake target: {[str(f.relative_to(REPO)) for f in unlisted]}"
    assert not missing, f"named in a CMakeLists.txt but missing: {[str(p.relative_to(REPO)) for p in missing]}"
    # The check itself: a source dropped from its CMakeLists.txt, one in a commented line, and a stale name.
    sim = REPO / "software" / "devices" / "sim"
    fake = {sim / "CMakeLists.txt": "add_library(x STATIC a.cpp)\n# add_library(y b.cpp)\nadd_test(c.cpp)\n"}
    a, b = sim / "a.cpp", sim / "b.cpp"
    unlisted, missing = unbuilt_cpp_sources([a, b, REPO / "software" / "include" / "hft" / "x.hpp"], fake)
    assert unlisted == [b] and [p.name for p in missing] == ["a.cpp", "c.cpp"], (unlisted, missing)


def strip_sv_comments(text: str) -> str:
    return re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", text, flags=re.S))


def unused_package_constants(pkg: Path, users: list[Path]) -> list[str]:
    """localparams of `pkg` that no file in `users` names (whole word, comments ignored)."""
    names = re.findall(r"\blocalparam\b[^=;]*?\b(\w+)\s*=", strip_sv_comments(pkg.read_text()))
    text = "\n".join(strip_sv_comments(u.read_text()) for u in users)
    return [n for n in names if not re.search(rf"\b{n}\b", text)]


def test_every_package_constant_has_a_user():
    """CODING_STYLE: every hft_pkg constant has a user. Verilator cannot check this per top (one
    top uses only some of them, so UNUSEDPARAM is waived for hft_pkg in waivers.vlt); this checks
    it across all hand-written RTL instead."""
    fw = REPO / "firmware" / "rtl"
    pkg = fw / "core" / "hft_pkg.sv"
    users = [p for area in ("common", "core", "platform") for p in (fw / area).rglob("*.sv") if p != pkg]
    assert unused_package_constants(pkg, users) == []


def test_unused_package_constant_is_reported(tmp_path):
    """The check bites: a constant named only in a comment or in its own package is unused."""
    pkg = tmp_path / "p_pkg.sv"
    pkg.write_text(
        "package p_pkg;\n  localparam int unsigned A = 1;  // used\n  localparam logic [7:0] B_X = 8'h2;\n"
        "  localparam int unsigned C = B_X + 1;\n  /* localparam int unsigned D = 4; */\nendpackage\n"
    )
    user = tmp_path / "m.sv"
    user.write_text("module m; // C\n  logic [A-1:0] x;  /* C */\nendmodule\n")
    assert unused_package_constants(pkg, [user]) == ["B_X", "C"]


TEXT_SUFFIXES = {".py", ".sv", ".svh", ".v", ".f", ".vlt", ".tcl", ".xdc", ".rdl", ".md", ".toml", ".cpp", ".h",
                 ".hpp", ".txt", ".yml", ".yaml", ".sh"}  # fmt: skip
# Text read with a Windows code page (cp1252/cp1254) and written back as UTF-8: a 2-byte character
# such as "§" becomes U+00C2/U+00C3 and one more character, a 3-byte one such as "—" starts with
# U+00E2 U+20AC; one layer more for each round trip.
MOJIBAKE = re.compile("[\u00c2\u00c3][\u0080-\u00bf\u0152-\u2122]|\u00e2\u20ac")


def mojibake_lines(text: str) -> list[int]:
    return [i + 1 for i, line in enumerate(text.splitlines()) if MOJIBAKE.search(line)]


def test_no_double_encoded_text():
    """Every tracked text file is UTF-8, encoded once. F3 S4: a script on Windows read a test
    with the default code page and wrote it back as UTF-8, and each "§" became a long run of
    such characters."""
    out = subprocess.run(["git", "ls-files", "-z"], cwd=REPO, capture_output=True, check=True).stdout
    bad = {}
    for name in out.decode().split("\0"):
        path = REPO / name
        if not name or (path.suffix not in TEXT_SUFFIXES and path.name != "justfile"):
            continue
        text = path.read_bytes().decode("utf-8")
        if lines := mojibake_lines(text):
            bad[name] = lines
    assert not bad, f"double-encoded UTF-8 (file: lines): {bad}"


def test_double_encoded_text_is_found():
    """The check bites on one and two round trips, and passes clean text (Turkish included)."""
    text = "11 §2.4 — é\n"
    assert mojibake_lines(text) == []
    assert mojibake_lines(text.encode("utf-8").decode("cp1254")) == [1]
    once = "11 §2.4\n".encode("utf-8").decode("cp1254")
    assert mojibake_lines(once) == [1]
    assert mojibake_lines(once.encode("utf-8").decode("cp1254")) == [1]
    assert mojibake_lines("é".encode("utf-8").decode("cp1252")) == [1]
    assert mojibake_lines("İki aşamalı, YENİ, çğüşö\n") == []


def test_place_sweep():
    """audit/16 S4: place_sweep() alone fills every bin of class x position x lane, for any seed; 108 bins (the
    first message's lane is fixed, so only mid and last cross with the lane)."""
    assert len(places.PLACE_BINS) == 6 * 2 + 6 * 2 * 8 == len(set(places.PLACE_BINS))
    for seed in range(5):
        rng = random.Random(seed)
        bitmap = Bitmap()
        bitmap.set(1)  # the generator needs subscribed and unsubscribed locates
        stream = itch_stream(rng, ItchConfig(0x3F, 0x3F), bitmap)
        seen = set()
        for msgs in places.place_sweep(rng, stream):
            payload = mold.pack(b"SESSION123", 1000, msgs)
            for k, m in enumerate(msgs):
                seen.add(places.place_bin(classify(m[0], len(m)), *places.msg_place(payload, 1000 + k)))
        assert seen == set(places.PLACE_BINS), set(places.PLACE_BINS) - seen


def test_msg_place():
    """Position from the header's count, lane of the first byte; the first message is in lane 6."""
    msgs = [b"\x00" * 6, b"\x00" * 9, b"\x00" * 6]
    payload = mold.pack(b"SESSION123", (1 << 64) - 1, msgs)  # the seq wraps inside the packet
    got = [places.msg_place(payload, (2**64 - 1 + k) % 2**64) for k in range(3)]
    assert got == [("first", 22 % 8), ("mid", 30 % 8), ("last", 41 % 8)]  # first bytes at 22, 30, 41
    assert places.msg_place(mold.pack(b"SESSION123", 5, msgs[:1]), 5) == ("only", 6)


def test_every_ctest_call_has_a_limit():
    # Without one a test that never ends holds `just cpp` and the CI job (a waiting thread did, audit/25 S9).
    text = (REPO / "justfile").read_text(encoding="utf-8")
    calls = [x.strip() for x in text.splitlines() if re.match(r"\s+(setarch -R )?ctest\s", x)]
    assert len(calls) == 3
    assert [x for x in calls if '--timeout "$CTEST_LIMIT"' not in x] == []
    limit = re.search(r'^export CTEST_LIMIT := "(\d+)"$', text, re.M)
    assert limit and 0 < int(limit[1]) <= 600
    # The one test with a limit of its own, in the sanitizer build only: it took 538 s on GitHub's arm64 runners, and
    # CTEST_LIMIT stopped it there.
    own = []
    for path in sorted((REPO / "software").rglob("CMakeLists.txt")):
        own += re.findall(r"^.*\bTIMEOUT\b.*$", path.read_text(encoding="utf-8"), re.M)
    assert own == ["  set_tests_properties(bench.latency PROPERTIES TIMEOUT 1800)"]
    bench = (REPO / "software/bench/CMakeLists.txt").read_text(encoding="utf-8")
    assert f"if(HFT_SANITIZE)\n{own[0]}\nendif()\n" in bench

"""Coverage report across tests (audit/04 §4, audit/16 S4, Karar 6): `just coverage`.

Every Coverage group writes its bins and hit counts to the run directory's coverage.json (common/coverage.py); each
test already fails when one of its own bins is empty. This merges the files under <build>/sim of `just test` and
`just test-long` and adds what one test cannot see:

- every group in EXPECTED is there (a test that stopped running, or was renamed, leaves a hole);
- every bin of the merged groups is hit, and every bin a cross of audit/04 §4 maps to (CROSSES) exists and is hit;
- run directories outlive the code: a file whose group has another bin set than the group's newest file is stale (a
  bin renamed or removed since). It is reported and left out; with --strict (`just ci`, which deletes the old files
  first) it fails, as does a group that is not in EXPECTED.

Writes <build>/coverage_report.json and .md, prints the summary, exits 1 on any failure.
"""

import argparse
import json
import sys
from dataclasses import dataclass, field
from pathlib import Path

from model.mold import ACCEPTED, MoldStatus
from model.net import RxReason
from model.risk import Reason

from common.coverage import REPORT as RUN_FILE
from common.places import PLACE_BINS

REPORT = "coverage_report"

EXPECTED = (
    "eth_ip_udp_rx.tc_random_golden",
    "event_packer",
    "event_ring_writer_512",
    "event_ring_writer_64",
    "hft_csr.tc_axil_random",
    "hft_csr_wrap.tc_irq_random",
    "itch_decoder",
    "moldudp64_rx.tc_random_golden",
    "order_tx_builder",
    "risk_check",
    "rx_csr.tc_feed_random",
    "rx_csr.tc_itch_random",
    "rx_csr.tc_rx_csr_random",
    "strategy_engine",
)

# Drop reason x back-to-back: each rejected frame (eth_ip_udp_rx) and each dropping MoldUDP64 status with an accepted
# frame or OK packet right before and right after it at IPG 0, so a drop leaves no state behind and takes none over.
B2B_REASON_BINS = [f"b2b_{a}_{b}" for r in RxReason if r != RxReason.OK for a, b in (("acc", r.name), (r.name, "acc"))]
MOLD_DROPS = [s for s in MoldStatus if s not in ACCEPTED]
B2B_STATUS_BINS = [f"b2b_{a}_{b}" for s in MOLD_DROPS for a, b in (("OK", s.name), (s.name, "OK"))]

# Backpressure x transaction type. AXI-Lite (hft_csr): BREADY or RREADY low while the response of each kind of
# access is valid. Ring AXI W (event_ring_writer): AWREADY low, WREADY low on a burst's first beat or a later one, and
# B answers so late that MAX_OUTSTANDING bursts wait for them while the next entry is ready (the writer ties BREADY
# high, so the memory holds it back only by answering late), each on a burst to an ordinary slot and to the last slot
# before the wrap. The writer does not look at the entry's kind (it writes the 1024-bit word): no entry kind cross.
AXIL_STALL_BINS = [f"b_stalled_{k}" for k in ("reg", "mem", "ro", "unmapped")]
AXIL_STALL_BINS += [f"r_stalled_{k}" for k in ("reg", "mem", "wo", "unmapped")]
RING_STALL_BINS = [f"{ch}_stall_{at}" for ch in ("aw", "w_first", "w_later", "b_late") for at in ("slot", "last")]

# Rule field limits x risk checks. risk_check: every reject reason for an order of each source (a rule's or the
# host's: INVALID and the rest apply to both), and max_qty from both sides (equal: accepted, one more: QTY).
# strategy_engine: the match limits from both sides, a fire at price == threshold (LE and GE) and at
# shares == min_shares, and a message one step beyond each that does not fire.
RISK_LIMIT_BINS = [f"reason_{r.name}_{src}" for r in Reason if r != Reason.NONE for src in ("hw", "host")]
RISK_LIMIT_BINS += ["qty_equal", "qty_one_over"]
RULE_LIMIT_BINS = ["price_equal_le", "price_equal_ge", "shares_equal_min"]
RULE_LIMIT_BINS += ["price_one_beyond_le", "price_one_beyond_ge", "shares_one_below_min"]

RING_STATES = [f"{s}_phase{p}" for s in ("empty", "half", "full", "wrap") for p in (0, 1)]

# audit/04 §4: each of its five crosses -> (group, bins).
CROSSES: dict[str, list[tuple[str, list[str]]]] = {
    "message class x alignment x position in packet": [("rx_csr.tc_itch_random", PLACE_BINS)],
    "drop reason x back-to-back packets": [
        ("eth_ip_udp_rx.tc_random_golden", B2B_REASON_BINS),
        ("moldudp64_rx.tc_random_golden", B2B_STATUS_BINS),
    ],
    "backpressure pattern x transaction type": [
        ("hft_csr.tc_axil_random", AXIL_STALL_BINS),
        ("event_ring_writer_512", RING_STALL_BINS),
        ("event_ring_writer_64", RING_STALL_BINS),
    ],
    "rule field limits x risk checks": [("risk_check", RISK_LIMIT_BINS), ("strategy_engine", RULE_LIMIT_BINS)],
    "ring state x phase": [("event_ring_writer_512", RING_STATES), ("event_ring_writer_64", RING_STATES)],
}


@dataclass
class Merged:
    groups: dict[str, dict[str, int]] = field(default_factory=dict)  # group -> bin -> hits
    files: dict[str, int] = field(default_factory=dict)  # group -> files merged
    stale: list[tuple[str, str]] = field(default_factory=list)  # (file, group)


def collect(build: Path) -> Merged:
    """Merge every run's coverage.json; per group, the newest file's bin set is the current one."""
    runs = sorted(Path(build).glob(f"sim/*/run_*/{RUN_FILE}"), key=lambda p: p.stat().st_mtime, reverse=True)
    m = Merged()
    for path in runs:  # newest first
        for group, entry in json.loads(path.read_text()).items():
            bins = entry["bins"]
            if group not in m.groups:
                m.groups[group] = dict.fromkeys(bins, 0)
                m.files[group] = 0
            if set(bins) != set(m.groups[group]):
                m.stale.append((str(path), group))
                continue
            for b, n in bins.items():
                m.groups[group][b] += n
            m.files[group] += 1
    return m


def problems(m: Merged, strict: bool) -> tuple[list[str], list[str]]:
    """(failures, warnings)."""
    fail, warn = [], []
    for g in EXPECTED:
        if g not in m.groups:
            fail.append(f"group {g} missing (run just test and just test-long)")
    for g, bins in sorted(m.groups.items()):
        if g not in EXPECTED:
            (fail if strict else warn).append(f"group {g} is not in EXPECTED")
        empty = [b for b, n in bins.items() if n == 0]
        if empty:
            fail.append(f"group {g}: {len(empty)} empty bin(s): {empty}")
    for cross, parts in CROSSES.items():
        for g, want in parts:
            if g not in m.groups:
                continue  # reported above
            unknown = [b for b in want if b not in m.groups[g]]
            if unknown:
                fail.append(f"cross '{cross}': group {g} has no bin(s) {unknown}")
    for path, g in m.stale:
        (fail if strict else warn).append(f"stale: {path} has another bin set for group {g} (left out)")
    return fail, warn


def render(m: Merged, fail: list[str], warn: list[str]) -> str:
    out = ["# Coverage report", "", "Merged from every run's coverage.json (`just test`, `just test-long`).", ""]
    out += ["## audit/04 §4 crosses", ""]
    for cross, parts in CROSSES.items():
        out.append(f"- **{cross}**:")
        for g, want in parts:
            hits = m.groups.get(g, {})
            got = sum(1 for b in want if hits.get(b, 0))
            out.append(f"  - {g}: {got}/{len(want)} bins hit")
    out += ["", "## Groups", ""]
    for g, bins in sorted(m.groups.items()):
        empty = [b for b, n in bins.items() if n == 0]
        out.append(f"- {g}: {len(bins) - len(empty)}/{len(bins)} bins hit, {sum(bins.values())} hits, "
                   f"{m.files[g]} run(s)" + (f"; empty: {', '.join(empty)}" if empty else ""))  # fmt: skip
    if warn or fail:
        out += ["", "## Problems", ""]
        out += [f"- FAIL: {p}" for p in fail] + [f"- warning: {p}" for p in warn]
    return "\n".join(out) + "\n"


def report(build: Path, strict: bool = False) -> tuple[list[str], list[str]]:
    """Merge, write both reports, return (failures, warnings)."""
    build = Path(build)
    m = collect(build)
    fail, warn = problems(m, strict)
    data = {"groups": m.groups, "files": m.files, "stale": m.stale, "fail": fail, "warn": warn,
            "crosses": {c: {g: want for g, want in parts} for c, parts in CROSSES.items()}}  # fmt: skip
    (build / f"{REPORT}.json").write_text(json.dumps(data, indent=2, sort_keys=True) + "\n")
    (build / f"{REPORT}.md").write_text(render(m, fail, warn))
    return fail, warn


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("build")
    ap.add_argument("--strict", action="store_true", help="stale files and unexpected groups fail (just ci)")
    args = ap.parse_args()
    fail, warn = report(Path(args.build), args.strict)
    print((Path(args.build) / f"{REPORT}.md").read_text())
    print(f"coverage: {'FAILED' if fail else 'PASS'} ({len(fail)} failure(s), {len(warn)} warning(s))")
    sys.exit(1 if fail else 0)

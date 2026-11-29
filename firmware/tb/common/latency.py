"""Latency report (audit/04 §3.5, audit/16 S1): what tc_latency_report measured, one file per clock profile.

The test writes <build>/latency/<profile>.json (one row per packet); `just latency` merges every profile into
<build>/latency_report.json and renders <build>/latency_report.md (one table per profile), then prints it. One file
per profile, so the profiles' runs (parallel pytest workers) never write the same file.

Units: net cycles from SOF count the cycle that carries the frame's first beat as cycle 1; from EOF they count
from the edge that takes its last beat, so from SOF = from EOF + the frame's beats. Times in ns run from the same
two points to the host edge that takes the AXI W beat with wlast.
"""

import json
import sys
import time
from pathlib import Path

DIR = "latency"
REPORT = "latency_report"

# The rows' cycle columns and the table's headings, in table order.
CYCLES = {"msg_sof": "SOF→msg", "ev_sof": "SOF→event", "tx_sof": "SOF→TX", "tx_eof": "EOF→TX"}
TIMES = {"entry_ns_eof": "EOF→entry wlast (ns)", "order_ns_eof": "EOF→ORDER_SENT wlast (ns)"}
LEGEND = (
    "msg and event: the packet's first message (in the 'A at byte k' cases the filler in front of the 'A'). TX: the "
    "first beat of the packet's order. entry: the packet's first ring entry, ORDER_SENT: its order's entry ('waited': "
    "in the writer behind the packet's entries). From SOF, the cycle with the first beat is cycle 1; from EOF, "
    "the count starts at the edge that takes the last beat."
)
NOT_MEASURED = (
    "Not measured here (platform and C++ side): the platform DMA and PCIe write latency, and the host's read of the "
    "entry. The TB memory takes every AW and W beat at once (AWREADY and WREADY high), as audit/02 §8 assumes."
)


class LatencyLog:
    """The rows of one profile's run."""

    def __init__(self, profile: str, net_ps: int, host_ps: int, jitter: int) -> None:
        self.data = {"profile": profile, "net_ps": net_ps, "host_ps": host_ps, "jitter": jitter, "rows": []}

    def add(self, case: str, **values: int | float | str | None) -> None:
        self.data["rows"].append({"case": case, **values})

    def write(self, build: Path) -> Path:
        path = Path(build) / DIR / f"{self.data['profile']}.json"
        path.parent.mkdir(parents=True, exist_ok=True)
        self.data["written"] = time.strftime("%Y-%m-%d %H:%M:%S")
        path.write_text(json.dumps(self.data, indent=2) + "\n")
        return path


def span(values: list) -> str:
    """'a' for one value, 'a..b' for several, '-' for none."""
    vals = sorted({v for v in values if v is not None})
    if not vals:
        return "-"
    fmt = (lambda v: f"{v:g}") if any(isinstance(v, float) for v in vals) else str
    return fmt(vals[0]) if len(vals) == 1 else f"{fmt(vals[0])}..{fmt(vals[-1])}"


def group(case: str) -> str:
    """Rows of one case with several phases share a table row."""
    return case.split(", phase")[0]


def render(profiles: dict[str, dict]) -> str:
    out = ["# Latency report", ""]
    for name in sorted(profiles):
        p = profiles[name]
        mhz = lambda ps: f"{1e6 / ps:.2f}"  # noqa: E731
        out += [f"## {name}: net {mhz(p['net_ps'])} MHz, host {mhz(p['host_ps'])} MHz"
                + (f", jitter ±{p['jitter']} %" if p["jitter"] else ""), "",
                f"Written {p.get('written', '?')}. Net cycles of {p['net_ps']} ps.", ""]  # fmt: skip
        heads = ["case", "beats", *CYCLES.values(), *TIMES.values()]
        out += ["| " + " | ".join(heads) + " |", "|" + "---|" * len(heads)]
        cases: dict[str, list[dict]] = {}
        for row in p["rows"]:
            cases.setdefault(group(row["case"]), []).append(row)
        for case, rows in cases.items():
            cells = [case, span([r["beats"] for r in rows])]
            cells += [span([r.get(k) for r in rows]) for k in (*CYCLES, *TIMES)]
            if any(r.get("order_queued") for r in rows):
                cells[-1] += " (waited)"
            out.append("| " + " | ".join(cells) + " |")
        out.append("")
    out += [LEGEND, "", NOT_MEASURED, ""]
    return "\n".join(out)


def merge(build: Path) -> tuple[Path, Path]:
    """Merge every profile's file into the JSON report and render the table; returns both paths."""
    build = Path(build)
    files = sorted((build / DIR).glob("*.json"))
    if not files:
        raise SystemExit(f"no latency files under {build / DIR} (run the system tests first: just test)")
    profiles = {f.stem: json.loads(f.read_text()) for f in files}
    js, md = build / f"{REPORT}.json", build / f"{REPORT}.md"
    js.write_text(json.dumps(profiles, indent=2) + "\n")
    md.write_text(render(profiles))
    return js, md


if __name__ == "__main__":
    js, md = merge(Path(sys.argv[1]))
    print(md.read_text())
    print(f"written: {js} and {md}")

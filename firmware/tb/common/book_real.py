"""The order book's real-data replay (audit/23 S6): one pass over a Nasdaq range of the manifest (itch_real.toml)
writes the ring entries of every message and the Python book model's summaries of them, for
software/tests/real/book_real.cpp (hft_book_real), which plays them through hft::EventRing into hft::Book and
compares. C++ holds no second golden.

Every message goes through itch.expect (no mask, no filter), in itch_real.packets()'s packing (the one every
real-data test uses): message n (from 1) is the entry with seq n, sof_ts its packet's number (from 1), epoch 1, no
flags, one entry per message and nothing else (the range has no loss and no MoldUDP64 end of session). The model
takes the same events (audit/23 S1-a) with every locate of the range's Stock Directory booked and the capacities
of LEVELS and ORDERS, and must find what a full feed from the day's start gives (the checks of S1's real-data test,
moved here, audit/23 S6-b): nothing unknown, nothing at another locate, no integrity or capacity error, never
unreliable, not partial; its own audit (levels and digest rebuilt from the order table) every AUDIT_EVERY messages
and at the end. Crossed and locked books are not errors (N4). A failed check is an AssertionError (exit code 1).

Out: <build>/itch-real/<name>.book.vec, the script (book_vectors.py's format: the ring bring-up, `book`,
`ring_file <name>.book.bin <count>`, an expect_summary after every SUMMARY_EVERY entries and after the last) and
<name>.book.bin, the entries (128 bytes each, unstamped). Both written to .tmp and renamed, so an interrupted run
leaves no half file under the real name.

A process of its own (firmware/tb/real/test_book_real.py starts it), so the model's memory (about 800 MiB on the
2019 range) is back with the system before hft_book_real (about 1.7 GiB on the 2025 range) runs (audit/23 S6-d).
The cyclic garbage collector is off during the pass: the model makes no reference cycles, and with millions of live
orders its passes cost about a third of the run (audit/23 S1).

Usage: python firmware/tb/common/book_real.py <source name>   (firmware/tb on PYTHONPATH; the range fetched)
"""

import gc
import resource
import sys
import time
from pathlib import Path

from model.book import Book, counts_dict
from model.csr import addr
from model.itch import Bitmap, ItchConfig, expect
from model.ring import message_entry

from common.book_vectors import summary_line
from common.itch_real import BUILD, load, messages, packets, path_of
from common.replay_vectors import RING_IOVA

LEVELS = 4096  # per side of one locate (audit/23 §2.11: the largest seen is 3694)
ORDERS = 1 << 22  # the largest seen is 1,636,266
AUDIT_EVERY = 1 << 20
SUMMARY_EVERY = 1 << 16  # entries (M7)
RING_LOG2 = 12  # 4096 entries: the run wraps the ring thousands of times
EPOCH = 1


def paths(name: str, build: Path = BUILD) -> tuple[Path, Path]:
    """The script and the entry file of source `name`."""
    d = build / "itch-real"
    return d / f"{name}.book.vec", d / f"{name}.book.bin"


def directory(path: Path) -> set[int]:
    """The locates of the range's Stock Directory messages (the book's configuration)."""
    return {int.from_bytes(m[1:3], "big") for m in messages(path) if m[0] == ord("R")}


def header(locates: set[int], entry_file: str, count: int) -> list[str]:
    lines = [f"memory {RING_IOVA:x} {128 << RING_LOG2:x}"]
    for reg, value in (("RING_BASE_LO", RING_IOVA & 0xFFFF_FFFF), ("RING_BASE_HI", RING_IOVA >> 32),
                       ("RING_SIZE_LOG2", RING_LOG2), ("RING_CTRL", 1)):  # fmt: skip
        lines.append(f"csr_w {addr(f'RING.{reg}'):x} {value:x}")
    lines.append(f"csr_r {addr('RING.RING_STATUS'):x} 0")  # no enable_err
    lines.append(f"book {LEVELS:x} {ORDERS:x} " + " ".join(f"{loc:x}" for loc in sorted(locates)))
    lines.append(f"ring_file {entry_file} {count:x}")
    return lines


def generate(name: str, build: Path = BUILD) -> str:
    """Writes source `name`'s script and entries; returns the run's figures."""
    src = load()[name]
    path = path_of(src, build)
    t0 = time.perf_counter()
    locates = directory(path)
    assert len(locates) == src.expect["directory"], (len(locates), src.expect["directory"])
    vec, bin_ = paths(name, build)
    vec.parent.mkdir(parents=True, exist_ok=True)
    tmp_vec, tmp_bin = vec.with_suffix(".vec.tmp"), bin_.with_suffix(".bin.tmp")
    book = Book(locates, LEVELS, ORDERS)
    cfg, bitmap = ItchConfig(), Bitmap()
    summaries: list[str] = []
    peak_orders = peak_levels = 0
    n = 0
    gc.disable()
    try:
        with tmp_bin.open("wb", buffering=1 << 20) as out:
            for pkt_no, msgs in enumerate(packets(path), 1):
                for msg in msgs:
                    n += 1
                    ev, _ = expect(msg, cfg, bitmap)
                    assert ev is not None, n
                    out.write(message_entry(n, pkt_no, EPOCH, 0, ev))
                    book.on_message(n, ev)
                    peak_orders = max(peak_orders, len(book.orders))
                    peak_levels = max(peak_levels, book.n_levels)
                    if n % AUDIT_EVERY == 0:
                        book.audit()
                    if n % SUMMARY_EVERY == 0:
                        summaries.append(summary_line(n - 1, book))
        book.audit()
    finally:
        gc.enable()
    s = book.summary()
    if n % SUMMARY_EVERY != 0:
        summaries.append(summary_line(n - 1, book))
    assert counts_dict(s.counts) == {}, counts_dict(s.counts)
    assert s.unreliable is None and not s.partial, (s.unreliable, s.partial)
    tmp_vec.write_text(
        f"# generated by firmware/tb/common/book_real.py from {name}; do not edit\n"
        + "\n".join([*header(locates, bin_.name, n), *summaries, "end"])
        + "\n",
        encoding="utf-8",
    )
    tmp_bin.replace(bin_)
    tmp_vec.replace(vec)
    return (
        f"{name}: {n} messages in {time.perf_counter() - t0:.0f} s; at the end {s.orders} orders, {s.levels} "
        f"levels, digest {s.digest:016x}; peaks {peak_orders} orders, {peak_levels} levels; {len(summaries)} "
        f"summaries, {bin_.stat().st_size >> 20} MiB of entries; peak RSS "
        f"{resource.getrusage(resource.RUSAGE_SELF).ru_maxrss >> 10} MiB"
    )


if __name__ == "__main__":
    print(generate(sys.argv[1]), flush=True)

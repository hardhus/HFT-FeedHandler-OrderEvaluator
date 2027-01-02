"""Vectors of ReplayDevice (audit/19 S4): a feed scenario's ring entries for the C++ tests, with no simulator. The
entries come from the chain and ring models (feed_chain.py, model/ring.py); ReplayDevice writes them into the ring
memory as event_ring_writer does, stamping ring_idx and both ctrl bytes itself. The stamped entries the tests compare
against are here too (expect_ring), so the C++ side holds no second golden.

Scenario: the host's ring bring-up (CONS_IDX is free, below), then four packets of the subscribed locate on a ring
of 16 entries: an admin message (ITCH_RAW) and Add Orders (ITCH), a gap in the sequence numbers (a GAP entry after
its packet's messages), and 21 entries in all, so the ring wraps. Two entries after the wrap are torn, one in each
direction: on the second pass the slot still holds the first pass's ctrl (version 1, phase 1), so only the phase
tells a half-written entry from a whole one.

Format: one command per line, fields separated by spaces, numbers in hex without 0x, '#' starts a comment.
  memory <iova> <bytes>          the ring memory: 4 KiB aligned, 2^4..2^20 entries of 128 bytes; it starts with
                                 stale bytes (0x81) and must be zero at the RING_CTRL enable (host rule 1)
  csr_w <addr> <data>            the host's next CSR write; CONS_IDX writes are free (any time, any number); one
                                 RING_CTRL enable at most, before the first ring entry
  csr_r <addr> <data>            the host's next CSR read, answered with data
  ring <entry> [torn <0|1>]      the next ring entry, unstamped; torn: the line made visible first (0: bytes 0-63,
                                 1: bytes 64-127), the other one on the next poll
  ring_file <path> <count>       after every step (no csr_w, csr_r or ring after it; at most one, after the enable):
                                 count unstamped entries read from a binary file of exactly count * 128 bytes, as
                                 the device writes them (never torn); path relative to the script's directory
                                 (common/book_real.py, audit/23 S6)
  expect_ring <entry>           the entries as the ring holds them (stamped), in ring order; tests only
  cfg ...                        the driver's configuration (common/cfg_vectors.py); the device skips it
  host ..., expect_order ..., expect_gateway ...
                                 the host's actions and the order gateway's events (common/order_vectors.py);
                                 the device skips them
  book ..., reset ..., restart ..., expect_event ..., expect_error ..., expect_summary ...
                                 the book's options and what it gives (common/book_vectors.py); the device skips
                                 them
  end
Usage: python firmware/tb/common/replay_vectors.py <out file>   (firmware/tb on PYTHONPATH)
"""

import sys
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path

from model.csr import addr
from model.itch import Bitmap, encode
from model.mold import FeedState
from model.ring import RingPacket, expect_entries, stamp

from common.feed_chain import add_order, chain_rx, feed_frame

LOC = 5  # the subscribed locate
RING_IOVA = 0x0000_0001_0000_0000  # above 4 GiB: RING_BASE_HI is used
RING_LOG2 = 4  # the smallest ring: 16 entries
TORN = {17: 0, 19: 1}  # entry index -> the line written first; both after the wrap


@dataclass
class Vectors:
    lines: list[str] = field(default_factory=list)
    bitmap: Bitmap = field(default_factory=Bitmap)
    state: FeedState = field(default_factory=FeedState)
    count: Counter[str] = field(default_factory=Counter)
    packets: list[RingPacket] = field(default_factory=list)

    def rx(self, seq: int, msgs: list[bytes]) -> None:
        self.state, pkt, _ = chain_rx(feed_frame(seq, msgs), seq, False, self.bitmap, self.state, self.count)
        assert pkt is not None, f"packet {seq} is not accepted"
        self.packets.append(pkt)


def scenario() -> Vectors:
    v = Vectors()
    v.bitmap.set(LOC)
    v.lines.append(f"memory {RING_IOVA:x} {128 << RING_LOG2:x}")
    for name, value in (("RING_BASE_LO", RING_IOVA & 0xFFFF_FFFF), ("RING_BASE_HI", RING_IOVA >> 32),
                        ("RING_SIZE_LOG2", RING_LOG2), ("RING_CTRL", 1)):  # fmt: skip
        v.lines.append(f"csr_w {addr(f'RING.{name}'):x} {value:x}")
    v.lines.append(f"csr_r {addr('RING.RING_STATUS'):x} 0")  # no enable_err

    v.rx(1, [encode("S", timestamp=3, event_code="O"), *(add_order(LOC, r) for r in range(1, 5))])
    v.rx(6, [add_order(LOC, r) for r in range(5, 10)])
    v.rx(20, [add_order(LOC, r) for r in range(10, 15)])  # 11..19 lost: a GAP of 9
    v.rx(25, [add_order(LOC, r) for r in range(15, 20)])

    exp = expect_entries(list(v.packets))
    assert len(exp.entries) == 21 > 1 << RING_LOG2
    for idx, entry in enumerate(exp.entries):
        v.lines.append(f"ring {entry.hex()}" + (f" torn {TORN[idx]}" if idx in TORN else ""))
    for idx, entry in enumerate(exp.entries):
        v.lines.append(f"expect_ring {stamp(entry, idx, RING_LOG2).hex()}")
    v.lines.append("end")
    return v


def write(path: Path) -> Vectors:
    v = scenario()
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("# generated by firmware/tb/common/replay_vectors.py; do not edit\n" + "\n".join(v.lines) + "\n",
                    encoding="utf-8")  # fmt: skip
    return v


if __name__ == "__main__":
    write(Path(sys.argv[1]))

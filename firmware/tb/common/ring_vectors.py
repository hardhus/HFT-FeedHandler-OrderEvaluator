"""Vectors of the event ring consumer's replay test (audit/21 S3): a ReplayDevice script whose entries come from the
chain and ring models (feed_chain.py, model/ring.py), in the format of replay_vectors.py, read by
software/tests/replay/event_ring_replay_test.cpp through hft::EventRing.

Scenario, on a ring of 16 entries, over four passes (so the phase flips three times):
- every entry kind: ITCH (Add Orders), ITCH_RAW (a system event), GAP (a sequence gap), EOS (the last packet),
  ORDER_SENT and RISK_REJECT (host and hardware orders, between packets);
- two losses before entries, so two overflow_before flags: a whole packet dropped at the commit FIFO (its flag on
  the next packet's first entry) and a decision's RISK_REJECT with no ring credit (its flag on the next entry);
- cfg_epoch 1, 2 and 3 (FEED commits between packets), and an ORDER_SENT of a host order decided at epoch 1 that
  leaves behind a packet of epoch 2: ring order does not keep cfg_epoch monotonic (audit/21 B5);
- torn entries in both directions (TORN), on the first pass and after each wrap.

The bring-up is the host's: RING_* and the enable (CONS_IDX writes are free), then the entries, then expect_ring
with every entry as the ring holds it (stamped). The C++ side counts kinds and flags from those expected bytes; no
second golden.
Usage: python firmware/tb/common/ring_vectors.py <out file>   (firmware/tb on PYTHONPATH)
"""

import sys
from dataclasses import replace
from pathlib import Path

from model import mold
from model.csr import addr
from model.itch import encode
from model.mold import MoldStatus
from model.net import pad_to, udp_frame
from model.order import OrderReq, Source
from model.ring import RingOrder, RingPacket, expect_entries, stamp
from model.risk import Reason

from common.feed_chain import FEED_IP, FEED_PORT, LOCAL_MAC, SESSION, add_order, chain_rx
from common.replay_vectors import LOC, RING_IOVA, RING_LOG2, Vectors

TORN = {0: 1, 5: 0, 17: 0, 18: 1, 33: 1, 50: 0, 63: 1}  # entry index -> the line written first
STOCK = b"AAPL    "


def host_order(n: int, epoch: int) -> OrderReq:
    return OrderReq(Source.HOST, ord("B"), 100 + n, 1_850_000 + n, LOC, STOCK, ord("0"),
                    clordid=f"C2REPLAY{n:06d}".encode(), epoch=epoch)  # fmt: skip


def hw_order(rule: int, pkt: RingPacket) -> OrderReq:
    seq, _ = pkt.msgs[-1]
    return OrderReq(Source.RULE, ord("S"), 50, 1_849_000, LOC, STOCK, ord("0"), rule=rule, seq=seq,
                    sof_ts=pkt.sof_ts, epoch=pkt.epoch)  # fmt: skip


class Feed(Vectors):
    """Packets through the chain models, each stamped with its SOF time and cfg_epoch."""

    seq: int = 1
    ts: int = 0x1000

    def packet(self, n: int, epoch: int, raw: bool = False, skip: int = 0, dropped: bool = False) -> RingPacket:
        self.seq += skip  # the missing sequence numbers: a GAP entry after the packet's messages
        msgs = [encode("S", timestamp=3, event_code="O")] if raw else []
        msgs += [add_order(LOC, self.seq + i) for i in range(n - len(msgs))]
        self.rx(self.seq, msgs)
        self.seq += len(msgs)
        self.ts += 0x100
        return replace(self.packets.pop(), sof_ts=self.ts, epoch=epoch, dropped=dropped)

    def end_of_session(self, epoch: int) -> RingPacket:
        frame = pad_to(udp_frame(mold.eos(SESSION, self.seq), dst_mac=LOCAL_MAC, dst_ip=FEED_IP, dport=FEED_PORT))
        self.state, pkt, _ = chain_rx(frame, self.seq, False, self.bitmap, self.state, self.count)
        assert pkt is not None and pkt.status == MoldStatus.EOS, "the end of session is not accepted"
        self.ts += 0x100
        return replace(pkt, sof_ts=self.ts, epoch=epoch)


def feed() -> Feed:
    f = Feed()
    f.bitmap.set(LOC)
    return f


def items(f: Feed) -> list[RingPacket | RingOrder]:
    out: list[RingPacket | RingOrder] = []
    first = f.packet(5, 1, raw=True)  # ITCH_RAW, then ITCH
    out += [first, RingOrder(host_order(1, 1), user_ref=0x101, ts=0x2001)]
    out += [f.packet(3, 1)]
    out += [f.packet(3, 1, dropped=True)]  # lost at the commit FIFO: the flag goes on the next entry
    late = RingOrder(host_order(2, 1), user_ref=0x102, ts=0x2002)  # decided at epoch 1
    p = f.packet(2, 2)  # FEED commit: epoch 2
    out += [p, late]  # the epoch-1 order behind an epoch-2 packet (B5)
    out += [RingOrder(hw_order(3, p), Reason.KILL, ts=0x2003)]
    out += [RingOrder(host_order(3, 2), Reason.RATE, ts=0x2004, dropped=True)]  # no ring credit: a flag
    out += [f.packet(2, 2, skip=6)]  # 6 missing: a GAP entry; carries the order loss's flag
    for i in range(10):
        p = f.packet(5, 3, raw=i % 3 == 0)
        out += [p]
        if i % 2 == 1:
            out += [RingOrder(hw_order(1 + i % 4, p), user_ref=0x200 + i, ts=0x3000 + i)]
    out += [f.end_of_session(3)]
    return out


def scenario() -> Vectors:
    f = feed()
    f.lines.append(f"memory {RING_IOVA:x} {128 << RING_LOG2:x}")
    for name, value in (("RING_BASE_LO", RING_IOVA & 0xFFFF_FFFF), ("RING_BASE_HI", RING_IOVA >> 32),
                        ("RING_SIZE_LOG2", RING_LOG2), ("RING_CTRL", 1)):  # fmt: skip
        f.lines.append(f"csr_w {addr(f'RING.{name}'):x} {value:x}")
    f.lines.append(f"csr_r {addr('RING.RING_STATUS'):x} 0")  # no enable_err

    exp = expect_entries(items(f))
    assert not exp.overflow_pending
    for idx, entry in enumerate(exp.entries):
        f.lines.append(f"ring {entry.hex()}" + (f" torn {TORN[idx]}" if idx in TORN else ""))
    for idx, entry in enumerate(exp.entries):
        f.lines.append(f"expect_ring {stamp(entry, idx, RING_LOG2).hex()}")
    f.lines.append("end")
    return f


def write(path: Path) -> Vectors:
    v = scenario()
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("# generated by firmware/tb/common/ring_vectors.py; do not edit\n" + "\n".join(v.lines) + "\n",
                    encoding="utf-8")  # fmt: skip
    return v


if __name__ == "__main__":
    write(Path(sys.argv[1]))

"""Where a message sits in its MoldUDP64 packet, for the cross message class x position x alignment of audit/04 §4
(audit/16 S4): tc_itch_random bins every message of an accepted packet and sends place_sweep() so that every bin
fills whatever the seed."""

import random

from model import mold
from model.itch import ItchClass, classify
from model.mold import HDR_LEN, SEQ_MOD

from common import line_rate


def msg_place(payload: bytes, seq: int) -> tuple[str, int]:
    """Where the message with sequence number seq sits in its MoldUDP64 packet (audit/04 §4, audit/16 S4): only,
    first, mid or last of the header's count, and the lane of its first byte (payload byte 0 in lane 0). The first
    message always starts in lane 6, after the 20-byte header and its length field."""
    base, count = int.from_bytes(payload[10:18], "big"), int.from_bytes(payload[18:20], "big")
    k = (seq - base) % SEQ_MOD
    off = HDR_LEN
    for _ in range(k):
        off += 2 + int.from_bytes(payload[off : off + 2], "big")
    pos = "only" if count == 1 else "first" if k == 0 else "last" if k == count - 1 else "mid"
    lane = (off + 2) % 8
    assert pos not in ("only", "first") or lane == FIRST_LANE, f"first message in lane {lane}"
    return pos, lane


def place_bin(cls: ItchClass, pos: str, lane: int) -> str:
    """The first message's lane is fixed: only mid and last messages cross with the lane."""
    return f"place_{pos}_{cls.name}" + (f"_lane{lane}" if pos in ("mid", "last") else "")


FIRST_LANE = (HDR_LEN + 2) % 8


def place_sweep(rng: random.Random, stream) -> list[list[bytes]]:
    """Packets that put every class in every place of PLACE_BINS, whatever the seed: one message of the class alone,
    then per class and lane k five messages: the class first, an unknown-type filler, the class in lane k, a filler,
    the class last in lane k. A filler's length (6..13) moves the next message to the lane wanted."""

    def of(cls: ItchClass) -> bytes:
        return next(m.msg for m in stream if classify(m.msg[0], len(m.msg)) == cls)

    def filler(off: int, lane: int) -> bytes:
        """off: the next length field's payload offset; the message after the filler starts in `lane`."""
        return line_rate.unknown_msg(rng, mold.MIN_LEN + (lane - off - 4 - mold.MIN_LEN) % 8)

    pkts = [[of(c)] for c in ItchClass]
    for c in ItchClass:
        for lane in range(8):
            msgs = [of(c)]
            for _ in range(2):
                msgs.append(filler(line_rate.payload_of(msgs), lane))
                msgs.append(of(c))
            pkts.append(msgs)
    return pkts


PLACE_BINS = [place_bin(c, pos, k) for c in ItchClass for pos in ("only", "first", "mid", "last") for k in
              ((FIRST_LANE,) if pos in ("only", "first") else range(8))]  # fmt: skip

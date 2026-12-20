"""`itch` lines of the vector format (audit/23 S2): ring entries of ITCH messages and what hft::itch::decode()
(software/include/hft/itch.hpp) must give for them. The messages and their values are the hand-written ones of
selftest/test_itch_model.py (HAND, written from the TotalView-ITCH 5.0 tables, independent of the models) and two
more written here the same way (EXTRA); the entries come from the ring model (itch.expect, ring.message_entry),
as the core writes them. The C++ side holds no second golden: software/tests/unit/itch_test.cpp reads
software/tests/unit/itch_sample.vec, which this writes.

  itch <entry> <message> <field>=<value> ...   decode(entry) is <message> (the C++ type) with exactly these fields
  itch_error <entry> <value>                   decode(entry) is kItchEntry with this value (addr: the ring_idx)
Numbers in hex without 0x; alpha fields and Other's bytes as hex pairs in wire order (Other: the message's bytes,
all of them: a message longer than 64 B never reaches the ring). Header fields: seq, type, locate, tracking,
timestamp. A's attribution is 0 (the core's normalized fields are 0 where they do not apply).

Usage: python firmware/tb/common/itch_vectors.py <out file>   writes the sample (firmware/tb on PYTHONPATH)
"""

import sys
from pathlib import Path

from model import desc_gen
from model.desc_gen import Kind
from model.itch import Bitmap, ItchClass, ItchConfig, expect
from model.mold import MIN_LEN
from model.ring import message_entry
from selftest.test_itch_model import HAND, hexbytes

SAMPLE_FILE = Path(__file__).resolve().parents[3] / "software" / "tests" / "unit" / "itch_sample.vec"
SEQ = 0x0102030405060700  # message i gets SEQ + i: distinct bytes, a wrong-width seq shows
SOF_TS, EPOCH = 0x1111, 3
MESSAGE = {
    "A": "AddOrder", "F": "AddOrder", "E": "OrderExecuted", "C": "OrderExecutedWithPrice", "X": "OrderCancel",
    "D": "OrderDelete", "U": "OrderReplace", "P": "Trade", "Q": "CrossTrade", "B": "BrokenTrade", "S": "SystemEvent",
    "R": "StockDirectory", "H": "TradingAction", "h": "OperationalHalt",
}  # fmt: skip
HEADER = ("locate", "tracking", "timestamp")
ZXZZT, ZXZZT_HEX = b"ZXZZT   ", "5a585a5a54202020"
# More hand-written messages, as in HAND (bytes and values by hand from the specification tables): every multi-byte
# field with distinct, nonzero bytes, so a field read one byte off or too narrow changes its value (HAND's R has
# round_lot_size 100 and etp_leverage 3, its timestamps fit in two bytes).
EXTRA: list[tuple[str, str, dict]] = [
    ("R", f"52 0102 0304 0a0b0c0d0e0f {ZXZZT_HEX} 47 44 01020304 59 41 4142 54 59 59 32 59 05060708 59",
     {"locate": 0x0102, "tracking": 0x0304, "timestamp": 0x0A0B0C0D0E0F, "stock": ZXZZT, "market_category": b"G",
      "financial_status": b"D", "round_lot_size": 0x01020304, "round_lots_only": b"Y", "issue_classification": b"A",
      "issue_subtype": b"AB", "authenticity": b"T", "short_sale_threshold": b"Y", "ipo_flag": b"Y",
      "luld_tier": b"2", "etp_flag": b"Y", "etp_leverage": 0x05060708, "inverse": b"Y"}),
    ("A", f"41 0a0b 0c0d 010203040506 1112131415161718 53 21222324 {ZXZZT_HEX} 31323334",
     {"locate": 0x0A0B, "tracking": 0x0C0D, "timestamp": 0x010203040506, "order_ref": 0x1112131415161718,
      "side": b"S", "shares": 0x21222324, "stock": ZXZZT, "price": 0x31323334}),
]  # fmt: skip


def value(v: int | bytes) -> str:
    return v.hex() if isinstance(v, bytes) else f"{v:x}"


def entry_of(seq: int, msg: bytes) -> bytes:
    ev, _ = expect(msg, ItchConfig(), Bitmap())
    assert ev is not None
    return message_entry(seq, SOF_TS, EPOCH, 0, ev)


def header_of(seq: int, msg: bytes) -> dict[str, int]:
    out = {"seq": seq, "type": msg[0] if msg else 0}
    if len(msg) >= 11:  # written here from the header layout, not taken from itch.header()
        out |= {"locate": int.from_bytes(msg[1:3], "big"), "tracking": int.from_bytes(msg[3:5], "big"),
                "timestamp": int.from_bytes(msg[5:11], "big")}  # fmt: skip
    else:
        out |= dict.fromkeys(HEADER, 0)
    return out


def other(seq: int, msg: bytes, cls: ItchClass) -> str:
    fields = header_of(seq, msg) | {"cls": int(cls), "len": len(msg), "bytes": msg}
    return line(entry_of(seq, msg), "Other", fields)


def line(entry: bytes, message: str, fields: dict[str, int | bytes]) -> str:
    return " ".join(["itch", entry.hex(), message, *(f"{k}={value(v)}" for k, v in fields.items())])


def sample() -> list[str]:
    out = []
    seq = SEQ
    for typ, text, values in [*((t, h, v) for t, (h, v) in HAND.items()), *EXTRA]:
        msg = hexbytes(text)
        seq += 1
        if typ not in MESSAGE:
            cls = ItchClass.AUCTION if typ in "INO" else ItchClass.ADMIN
            out.append(other(seq, msg, cls))
            continue
        fields: dict[str, int | bytes] = {"seq": seq, "type": msg[0]}
        fields |= {k: values[k] for k in HEADER}
        fields |= {k: v for k, v in values.items() if k not in HEADER}
        if typ == "A":
            fields["attribution"] = bytes(4)
        out.append(line(entry_of(seq, msg), MESSAGE[typ], fields))
    # Other: a MALFORMED order type and a MALFORMED S (one byte too long), UNKNOWN types of 64 bytes (raw_hi
    # full, distinct bytes), of 11 (just the header), 10 (one byte short of it) and MIN_LEN, the shortest
    longest = bytes([0x00]) + bytes(range(1, 64))
    header_only = bytes([0xFE]) + bytes(range(0x21, 0x2B))
    for msg, cls in ((hexbytes(HAND["A"][0]) + b"\x5a", ItchClass.MALFORMED),
                     (hexbytes(HAND["S"][0]) + b"\x5a", ItchClass.MALFORMED),
                     (longest, ItchClass.UNKNOWN), (header_only, ItchClass.UNKNOWN),
                     (header_only[:10], ItchClass.UNKNOWN),
                     (bytes([0xFF, *range(1, MIN_LEN)]), ItchClass.UNKNOWN)):  # fmt: skip
        seq += 1
        out.append(other(seq, msg, cls))
    # Entries the core never writes (kind, class and type that do not go together), each at its own ring_idx
    a, p = (entry_of(seq + 1, hexbytes(HAND[t][0])) for t in "AP")
    bad = [
        (with_byte(a, 23, ItchClass.ADMIN), Kind.ITCH, ItchClass.ADMIN, "A"),  # ITCH entry of an ADMIN class
        (with_byte(a, 23, ItchClass.TRADE), Kind.ITCH, ItchClass.TRADE, "A"),  # an ORDER type as TRADE
        (with_byte(p, 23, ItchClass.ORDER), Kind.ITCH, ItchClass.ORDER, "P"),  # a TRADE type as ORDER
        (with_byte(a, 24, ord("S")), Kind.ITCH, ItchClass.ORDER, "S"),  # a raw type in an ITCH entry
        (raw("S", ItchClass.ORDER, 12), Kind.ITCH_RAW, ItchClass.ORDER, "S"),  # a raw entry of class ORDER
        (raw("S", ItchClass.TRADE, 12), Kind.ITCH_RAW, ItchClass.TRADE, "S"),
        (raw("S", 6, 12), Kind.ITCH_RAW, 6, "S"),  # no such class
        (raw("S", ItchClass.ADMIN, 13), Kind.ITCH_RAW, ItchClass.ADMIN, "S"),  # a decoded type, the wrong length
        (raw("R", ItchClass.ADMIN, 38), Kind.ITCH_RAW, ItchClass.ADMIN, "R"),
        (raw("H", ItchClass.ADMIN, 26), Kind.ITCH_RAW, ItchClass.ADMIN, "H"),
        (raw("h", ItchClass.ADMIN, 20), Kind.ITCH_RAW, ItchClass.ADMIN, "h"),
        (raw("h", ItchClass.ADMIN, 22), Kind.ITCH_RAW, ItchClass.ADMIN, "h"),
        (desc_gen.encode(Kind.GAP, seq=seq, first_seq=seq + 2, gap=2), Kind.GAP, 0, ""),  # not a message
        (desc_gen.encode(Kind.EOS, seq=seq), Kind.EOS, 0, ""),
    ]
    for i, (entry, kind, cls, typ) in enumerate(bad):
        idx = 0x0A0B0C00 + i
        entry = entry[:16] + idx.to_bytes(4, "little") + entry[20:]
        want = int(kind) << 16 | int(cls) << 8 | (ord(typ) if typ else 0)
        out.append(f"itch_error {entry.hex()} {want:x}")
    return out


def with_byte(entry: bytes, at: int, v: int) -> bytes:
    return entry[:at] + bytes([v]) + entry[at + 1 :]


def raw(typ: str, cls: int, length: int) -> bytes:
    """A raw entry of HAND's message of type typ, with class and length as given."""
    msg = hexbytes(HAND[typ][0]).ljust(64, b"\0")
    return desc_gen.encode(Kind.ITCH_RAW, seq=7, itch_class=cls, len=length, raw_lo=msg[:38], raw_hi=msg[38:])


def sample_text() -> str:
    return "# generated by firmware/tb/common/itch_vectors.py; do not edit\n" + "\n".join(sample()) + "\n"


if __name__ == "__main__":
    Path(sys.argv[1]).write_text(sample_text(), encoding="utf-8")

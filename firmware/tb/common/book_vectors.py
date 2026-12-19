"""Vectors of the order book's replay test (audit/23 S5): a ReplayDevice script whose entries come from the chain and
ring models (feed_chain.py, model/ring.py), and the events and summaries the book model (model/book.py) gives for
them, read by software/tests/replay/book_replay_test.cpp through hft::EventRing and hft::Book. C++ plays the script
and compares; it holds no second golden.

The model takes what the ring holds, in ring order (audit/23 S1-a): an entry's overflow_before (on_overflow with the
entry's seq), a GAP entry (on_gap with its seq and first_seq), and the message of an ITCH or ITCH_RAW entry
(on_message with the itch.Event the chain gave it: the messages of the packets that were not dropped, in order; each
entry's seq is checked against it, so the model sees exactly the messages the ring carries).

Scenario: a book of two locates (a third one subscribed but not booked) with 3 levels per side and 10 orders, on a
ring of 16 entries, over days that each start with a System Event 'O' (the first one after two adds of a partial
book):
- rules: A and F on both sides of both locates, E, C (at another price), X and D partial and whole, U to another
  price, to its own price, onto an occupied level, a level back to its state (no event), unknown references for
  E, C, X, D and U, the locate that is not booked, P, Q and B, other System Event codes, crossed books;
- integrity (marking the day): A with reference 0, a reference in the table, side 'X', shares 0, price 0 and
  PRICE_MAX + 1 (PRICE_MAX is good); E, C, X, D and U under another locate; E, C and X with 0 shares and more than
  are left; U with new reference 0, one in the table, its own, shares 0, price 0;
- one loss per day after that: a MALFORMED Add Order (after a MALFORMED Stock Directory, which leaves the book
  alone); a packet dropped at the commit FIFO (overflow_before on the next entry); a gap; a gap whose packet holds
  the day's S 'O' (S4-c: the day stays clean); a decision's RISK_REJECT with no ring credit (the flag on the next
  entry, an order entry around it); a MALFORMED Order Replace;
- a resync to an earlier seq and a reset() (book, marks and day forgotten, partial again), then a gap from before
  the forgotten day's S 'O', which marks;
- capacity: the table full, a side full, U on a full side (the old level freed, or shared), each refused add an
  error (kBookCapacity) and the next entry taken;
- an end of session (EOS) last.

Format: replay_vectors.py's, and lines the device skips:
  book <levels> <orders> <locate> ...          Book::create's options
  reset <idx>                                  Book::reset() before the entry at ring index idx
  expect_event <idx> <L|T> <locate> <side> <price> <shares> <orders>
                                               an event of the entry at ring index idx, in order; side 0 bid,
                                               1 ask; T with orders 0: the side is empty
  expect_error <idx> capacity <locate>         on_entry gave kBookCapacity for this entry (value: the locate)
  expect_summary <idx> <digest> <tops> <orders> <levels> <unknown_ref> <other_locate> <integrity> <capacity>
                 <reason|-> <seq|-> <partial>  Book::summary() after the entry at idx, and the tops digest
                                               (model Book.tops(): the best level of every booked side)
Usage: python firmware/tb/common/book_vectors.py <out file>   (firmware/tb on PYTHONPATH)
"""

import sys
from collections import deque
from dataclasses import dataclass, field, replace
from pathlib import Path

from model import desc_gen, mold
from model.book import Book, Count, LevelChange, Reason, TopChange
from model.csr import addr
from model.desc_gen import FLAG_OVERFLOW_BEFORE, Kind
from model.itch import PRICE_MAX, Event, encode
from model.mold import SEQ_MOD
from model.ring import RingOrder, RingPacket, expect_entries, stamp
from model.risk import Reason as RiskReason

from common.replay_vectors import RING_IOVA, RING_LOG2, Vectors
from common.ring_vectors import host_order, hw_order

LOC, LOC2, OFF = 5, 6, 7  # booked, booked, subscribed and not booked
LEVELS, ORDERS = 3, 10
SUMMARY_EVERY = 32  # entries; also after each day's last entry and at the end
STOCK = "AAPL"


def add(ref: int, side: str, shares: int, price: int, locate: int = LOC, typ: str = "A") -> bytes:
    extra = {"attribution": "MPID"} if typ == "F" else {}
    return encode(typ, locate=locate, tracking=1, timestamp=34_200_000_000_000 + ref, order_ref=ref,
                  side=side, shares=shares, stock=STOCK.ljust(8), price=price, **extra)  # fmt: skip


def exe(ref: int, shares: int, locate: int = LOC) -> bytes:
    return encode("E", locate=locate, order_ref=ref, executed_shares=shares, match=ref)


def exe_price(ref: int, shares: int, price: int, locate: int = LOC) -> bytes:
    return encode("C", locate=locate, order_ref=ref, executed_shares=shares, match=ref, printable="Y",
                  exec_price=price)  # fmt: skip


def cancel(ref: int, shares: int, locate: int = LOC) -> bytes:
    return encode("X", locate=locate, order_ref=ref, cancelled_shares=shares)


def delete(ref: int, locate: int = LOC) -> bytes:
    return encode("D", locate=locate, order_ref=ref)


def replace_order(ref: int, new: int, shares: int, price: int, locate: int = LOC) -> bytes:
    return encode("U", locate=locate, orig_ref=ref, new_ref=new, shares=shares, price=price)


def system(code: str) -> bytes:
    return encode("S", timestamp=3, event_code=code)


def directory(locate: int = LOC) -> bytes:
    return encode("R", locate=locate, stock=STOCK.ljust(8))


def trades() -> list[bytes]:
    return [
        encode("P", locate=LOC, order_ref=0, side="B", shares=10, stock=STOCK.ljust(8), price=10_000, match=1),
        encode("Q", locate=LOC, shares=100, stock=STOCK.ljust(8), cross_price=10_000, match=2, cross_type="O"),
        encode("B", locate=LOC, match=1),
    ]


@dataclass
class Scenario(Vectors):
    items: list[RingPacket | RingOrder] = field(default_factory=list)
    seq: int = 1
    ts: int = 0x1000
    day_ends: list[int] = field(default_factory=list)  # index in items of each day's last item
    resets: list[int] = field(default_factory=list)  # index in items of the item each reset() comes before

    def pkt(self, msgs: list[bytes], skip: int = 0, dropped: bool = False) -> RingPacket:
        self.seq += skip  # the missing sequence numbers: a GAP entry after the packet's messages
        self.rx(self.seq, msgs)
        self.seq += len(msgs)
        self.ts += 0x100
        p = replace(self.packets.pop(), sof_ts=self.ts, dropped=dropped)
        self.items.append(p)
        return p

    def day(self, msgs: list[bytes], skip: int = 0) -> None:
        if self.items:
            self.day_ends.append(len(self.items) - 1)
        self.pkt([system("O"), *msgs], skip=skip)

    def resync_and_reset(self, seq: int) -> None:
        """The host's resync to seq (the chain's expected sequence number set, FeedConfig::resync) and Book::reset()
        before the next item; what follows until the next day() is a stretch of its own (a summary at its end)."""
        self.day_ends.append(len(self.items) - 1)
        self.state = mold.resync(self.state, False, seq)
        self.seq = seq
        self.resets.append(len(self.items))


def build() -> Scenario:
    s = Scenario()
    for loc in (LOC, LOC2, OFF):
        s.bitmap.set(loc)
    s.pkt([add(1, "B", 100, 10_000), add(2, "S", 50, 10_100)])  # before the first S 'O': a partial book

    # Day 1: the rules, then integrity errors.
    s.day([add(1, "B", 100, 10_000), add(2, "B", 200, 10_000), add(3, "B", 50, 9_900)])
    s.pkt([add(4, "S", 70, 10_100, typ="F"), add(5, "S", 30, 10_200), add(6, "B", 10, 20_000, LOC2)])
    s.pkt([add(7, "S", 5, 9_000, LOC2)])  # crossed on LOC2: allowed (N4)
    s.pkt([add(8, "B", 1, 10_000, OFF), exe(1, 1, OFF), delete(99, OFF)])  # not booked
    s.pkt([exe(1, 40), exe_price(2, 50, 10_050), cancel(3, 20), exe(4, 70)])  # 4 whole
    s.pkt([delete(5), replace_order(1, 9, 60, 10_100), replace_order(9, 10, 30, 10_100)])
    s.pkt([replace_order(10, 11, 30, 10_000), replace_order(2, 12, 150, 10_000)])  # onto an occupied level
    s.pkt([replace_order(12, 13, 150, 10_000)])  # its own price, 11 there too: one level, net
    s.pkt([add(14, "S", 20, 10_300), replace_order(14, 15, 20, 10_300)])  # a level back to its state
    s.pkt([exe(98, 1), exe_price(98, 1, 1), cancel(98, 1), delete(98), replace_order(98, 97, 1, 1)])
    s.pkt([*trades(), system("Q"), system("M")])
    s.pkt([add(0, "B", 1, 1), add(3, "S", 1, 1), add(20, "X", 1, 1), add(20, "B", 0, 1), add(20, "B", 1, 0),
           add(20, "B", 1, PRICE_MAX + 1), add(20, "S", 1, PRICE_MAX)])  # fmt: skip
    s.pkt([exe(3, 1, LOC2), exe_price(3, 1, 1, LOC2), cancel(3, 1, LOC2), delete(3, LOC2),
           replace_order(3, 21, 1, 1, LOC2)])  # fmt: skip
    s.pkt([exe(3, 0), exe_price(3, 0, 1), cancel(3, 0), add(22, "B", 5, 9_800), exe(22, 6)])
    s.pkt([add(23, "B", 5, 9_800), exe_price(23, 9, 9_800), add(24, "B", 5, 9_800), cancel(24, 6)])
    for bad in ((25, 0, 5, 9_800), (25, 11, 5, 9_800), (25, 25, 5, 9_800), (25, 26, 0, 9_800), (25, 26, 5, 0)):
        s.pkt([add(25, "B", 5, 9_700), replace_order(*bad)])

    # Day 2: a MALFORMED Stock Directory (not an order type: no mark), then a MALFORMED Add Order.
    s.day([add(1, "B", 10, 10_000)])
    s.pkt([directory() + b"\0", add(2, "B", 10, 10_000) + b"\0", add(3, "S", 10, 10_500)])

    # Day 3: a packet dropped at the commit FIFO.
    s.day([add(1, "B", 10, 10_000)])
    s.pkt([add(2, "B", 10, 9_000), delete(1)], dropped=True)
    s.pkt([exe(2, 1), add(3, "S", 10, 10_500)])  # 2 was never seen: unknown

    # Day 4: a gap.
    s.day([add(1, "B", 10, 10_000)])
    s.pkt([add(2, "S", 10, 10_500)], skip=3)

    # Day 5: a gap whose packet holds the day's S 'O' (S4-c): what it misses is the day before's.
    s.day([add(1, "B", 10, 10_000)], skip=4)
    s.pkt([add(2, "S", 10, 10_500)])

    # Day 6: a decision's RISK_REJECT with no ring credit; order entries around it.
    s.day([add(1, "B", 10, 10_000)])
    p = s.pkt([add(2, "B", 10, 10_000)])
    s.items.append(RingOrder(hw_order(1, p), user_ref=0x201, ts=0x3001))
    s.items.append(RingOrder(host_order(1, 1), RiskReason.RATE, ts=0x3002, dropped=True))
    s.pkt([add(3, "S", 10, 10_500)])

    # Day 7: a MALFORMED Order Replace.
    day = s.seq  # the day's S 'O'
    s.day([add(1, "B", 10, 10_000)])
    s.pkt([replace_order(1, 2, 10, 10_100) + b"\0", add(3, "S", 10, 10_500)])

    # A resync to before day 7's S 'O' and a reset(): the marks, the day and the book forgotten, partial until the
    # next S 'O'; a gap from before the old day's S 'O' marks (with that day kept, S4-c would leave it).
    s.resync_and_reset(day - 8)
    s.pkt([add(1, "B", 10, 10_000), add(2, "S", 10, 10_500)])
    s.pkt([add(3, "B", 10, 9_900)], skip=2)

    # Day 8: capacity.
    # 10_000: 3 6 9, 9_900: 1 4 7, 9_800: 2 5 8 (r % 3 = 0, 1, 2): the side is full
    s.day([add(r, "B", 1, 10_000 - 100 * (r % 3)) for r in range(1, 10)])
    s.pkt([add(10, "B", 1, 10_000), add(11, "B", 1, 10_000)])  # the 10th order; the 11th: the table is full
    s.pkt([delete(10), delete(9), add(12, "B", 1, 9_000)])  # room in the table, none on the side
    s.pkt([add(12, "B", 1, 9_900)])  # an existing level fits
    s.pkt([delete(3), replace_order(6, 13, 1, 9_000)])  # 6 alone at 10_000 on a full side: freed, fits
    s.pkt([replace_order(1, 14, 1, 8_000)])  # 9_900 shared, the side full: no room for 8_000
    s.pkt([replace_order(1, 15, 2, 9_000), add(16, "S", 1, 11_000)])  # an existing level; the other side
    s.items.append(end_of_session(s))
    return s


def end_of_session(s: Scenario) -> RingPacket:
    from common.ring_vectors import Feed

    f = Feed(bitmap=s.bitmap, state=s.state, count=s.count)
    f.seq, f.ts = s.seq, s.ts
    return f.end_of_session(1)


# ---- the model over the ring's entries ------------------------------------------------------------------------


def side_of(c: LevelChange | TopChange) -> int:
    return int(c.side)


def event_line(idx: int, c: LevelChange | TopChange) -> str:
    if isinstance(c, LevelChange):
        return f"expect_event {idx:x} L {c.locate:x} {side_of(c)} {c.price:x} {c.shares:x} {c.orders:x}"
    best = c.best
    price, shares, orders = (0, 0, 0) if best is None else (best.price, best.shares, best.orders)
    return f"expect_event {idx:x} T {c.locate:x} {side_of(c)} {price:x} {shares:x} {orders:x}"


def summary_line(idx: int, book: Book) -> str:
    s = book.summary()
    counts = " ".join(f"{s.counts[c]:x}" for c in Count)
    if s.unreliable is None:
        mark = "- -"
    else:
        reason, seq = s.unreliable
        mark = f"{int(reason)} {'-' if seq is None else f'{seq:x}'}"
    return (
        f"expect_summary {idx:x} {s.digest:016x} {book.tops():016x} {s.orders:x} {s.levels:x} {counts} {mark} "
        f"{int(s.partial)}"
    )


@dataclass
class Played:
    lines: list[str]
    reasons: list[tuple[Reason, int | None] | None]  # each day's mark at its end
    counts: tuple[int, ...]
    errors: int


def take(book: Book, idx: int, entry: bytes, msgs: deque[tuple[int, Event]]) -> list[str]:
    """One ring entry through the model (S1-a), msgs holding the messages the ring carries from it on; its lines
    (expect_error, expect_event). Order entries give none, unless they carry overflow_before."""
    f = desc_gen.decode(entry)
    if f["flags"] & FLAG_OVERFLOW_BEFORE:
        book.on_overflow(f["seq"])
    kind = Kind(f["kind"])
    lines = []
    if kind == Kind.GAP:
        book.on_gap(f["seq"], f["first_seq"])
    elif kind in (Kind.ITCH, Kind.ITCH_RAW):
        seq, ev = msgs.popleft()
        assert seq == f["seq"], (idx, seq, f["seq"])
        capacity = book.counts[Count.CAPACITY]
        changes = book.on_message(seq, ev)
        if book.counts[Count.CAPACITY] != capacity:
            lines.append(f"expect_error {idx:x} capacity {ev.locate:x}")
        lines += [event_line(idx, c) for c in changes]
    book.audit()
    return lines


def ring_messages(items: list[RingPacket | RingOrder]) -> deque[tuple[int, Event]]:
    """The messages the ring carries, in order: those of the packets that were not dropped."""
    return deque(m for it in items if isinstance(it, RingPacket) and not it.dropped for m in it.msgs)


def play(s: Scenario, entries: list[bytes]) -> Played:
    """The model over the ring's entries in order (S1-a); the expected lines."""
    book = Book({LOC, LOC2}, LEVELS, ORDERS)
    msgs = ring_messages(s.items)
    lines: list[str] = []
    errors = 0
    # the entry index where each day ends: its last item's last entry
    ends = {n - 1 for n in _ends(s)}
    resets = {len(expect_entries(s.items[:i]).entries) for i in s.resets}
    reasons: list[tuple[Reason, int | None] | None] = []
    for idx, entry in enumerate(entries):
        if idx in resets:
            book.reset()
            lines.append(f"reset {idx:x}")
        capacity = book.counts[Count.CAPACITY]
        lines += take(book, idx, entry, msgs)
        errors += book.counts[Count.CAPACITY] - capacity  # the model's own count, not the lines'
        last = idx == len(entries) - 1
        if idx in ends:
            reasons.append(book.unreliable)
        if idx % SUMMARY_EVERY == SUMMARY_EVERY - 1 or idx in ends or last:
            lines.append(summary_line(idx, book))
    assert not msgs, "messages the ring does not carry"
    return Played(lines, reasons, tuple(book.counts), errors)


def _ends(s: Scenario) -> list[int]:
    """The number of entries up to and including each day's last item, and the last day's."""
    out = []
    for end in [*s.day_ends, len(s.items) - 1]:
        out.append(len(expect_entries(s.items[: end + 1]).entries))
    return out


def scenario() -> tuple[Scenario, Played]:
    s = build()
    s.lines.append(f"memory {RING_IOVA:x} {128 << RING_LOG2:x}")
    for name, value in (("RING_BASE_LO", RING_IOVA & 0xFFFF_FFFF), ("RING_BASE_HI", RING_IOVA >> 32),
                        ("RING_SIZE_LOG2", RING_LOG2), ("RING_CTRL", 1)):  # fmt: skip
        s.lines.append(f"csr_w {addr(f'RING.{name}'):x} {value:x}")
    s.lines.append(f"csr_r {addr('RING.RING_STATUS'):x} 0")  # no enable_err
    s.lines.append(f"book {LEVELS:x} {ORDERS:x} {LOC:x} {LOC2:x}")
    exp = expect_entries(s.items)
    assert not exp.overflow_pending
    played = play(s, exp.entries)
    for entry in exp.entries:
        s.lines.append(f"ring {entry.hex()}")
    for idx, entry in enumerate(exp.entries):
        s.lines.append(f"expect_ring {stamp(entry, idx, RING_LOG2).hex()}")
    s.lines += played.lines
    s.lines.append("end")
    return s, played


def write(path: Path) -> Scenario:
    s, _ = scenario()
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("# generated by firmware/tb/common/book_vectors.py; do not edit\n" + "\n".join(s.lines) + "\n",
                    encoding="utf-8")  # fmt: skip
    return s


if __name__ == "__main__":
    assert SEQ_MOD == 1 << 64
    write(Path(sys.argv[1]))

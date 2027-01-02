"""Vectors of the order book's replay test (audit/23 S5, audit/26 S2): ReplayDevice scripts whose entries come from the
chain and ring models (feed_chain.py, model/ring.py), and the events and summaries the book model (model/book.py)
gives for them, read by software/tests/replay/book_replay_test.cpp through hft::EventRing and hft::Book. C++ plays the
script and compares; it holds no second golden.

The model takes what the ring holds, in ring order (audit/23 S1-a): an entry's overflow_before (on_overflow with the
entry's seq), a GAP entry (on_gap with its seq and first_seq), and the message of an ITCH or ITCH_RAW entry
(on_message with the itch.Event the chain gave it: the messages of the packets that were not dropped, in order; each
entry's seq is checked against it, so the model sees exactly the messages the ring carries).

Scripts: rules (by hand) and random_<n>.

rules: a book of two locates (a third one subscribed but not booked) with 3 levels per side and 10 orders, on a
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

random_<n>: an exchange with live orders, seen through a feed that loses packets (Market, STREAMS). Most messages are
good ones of its orders; the others break each rule of the book. Days of a few dozen to a few hundred messages start
with an S 'O' anywhere in a packet, some have no fault at all; between them resyncs with reset(), and ring restarts.
Shallow books run into both capacities, deep ones have more than 16 levels a side (Book::position()'s binary search).
case_of() names the rule each message meets in the model; test_book_vectors.py asks for every one of them.

Format: replay_vectors.py's, and lines the device skips:
  book <levels> <orders> <locate> ...          Book::create's options
  reset <idx>                                  Book::reset() before the entry at ring index idx
  restart <idx>                                Book::restart() before it (after a reset() of the same index)
  expect_event <idx> <L|T> <locate> <side> <price> <shares> <orders>
                                               an event of the entry at ring index idx, in order; side 0 bid,
                                               1 ask; T with orders 0: the side is empty
  expect_error <idx> capacity <locate>         on_entry gave kBookCapacity for this entry (value: the locate)
  expect_summary <idx> <digest> <tops> <orders> <levels> <unknown_ref> <other_locate> <integrity> <capacity>
                 <reason|-> <seq|-> <partial>  Book::summary() after the entry at idx, and the tops digest
                                               (model Book.tops(): the best level of every booked side)
Usage: python firmware/tb/common/book_vectors.py <out dir>   writes <out dir>/<script>.vec (firmware/tb on PYTHONPATH)
"""

import random
import sys
from collections import Counter, deque
from dataclasses import dataclass, field, replace
from pathlib import Path

from model import desc_gen, mold
from model.book import ORDER_TYPES, SIDES, Book, Count, LevelChange, Reason, Side, TopChange
from model.csr import addr
from model.desc_gen import FLAG_OVERFLOW_BEFORE, Kind
from model.itch import PRICE_MAX, Event, ItchClass, encode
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
    restarts: list[int] = field(default_factory=list)  # the same for each restart()
    booked: tuple[int, ...] = (LOC, LOC2)
    levels: int = LEVELS
    orders: int = ORDERS
    audit_all: bool = True  # the model checks itself after every entry; otherwise at the summaries

    def pkt(self, msgs: list[bytes], skip: int = 0, dropped: bool = False) -> RingPacket:
        self.seq = (self.seq + skip) % SEQ_MOD  # the missing ones: a GAP entry after the packet's messages
        self.rx(self.seq, msgs)
        self.seq = (self.seq + len(msgs)) % SEQ_MOD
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


# ---- random streams ------------------------------------------------------------------------------------------


@dataclass(frozen=True)
class Shape:
    """One random stream: the book's options and the market it sees."""

    levels: int
    orders: int
    prices: int  # per side and locate
    live: int  # the exchange's orders about which adds and removals balance
    bad: float  # the share of messages that break a rule, outside the days without a fault
    booked: tuple[int, ...] = (LOC, LOC2)
    first_seq: int = 1  # another one: the first day's S 'O' comes as the sequence numbers wrap


STREAMS = (
    Shape(levels=3, orders=10, prices=5, live=9, bad=0.10),
    Shape(levels=4, orders=40, prices=8, live=30, bad=0.05),
    Shape(levels=8, orders=16, prices=6, live=14, bad=0.05, booked=(0, 0xFFFF)),
    Shape(levels=8, orders=64, prices=7, live=40, bad=0.25, first_seq=SEQ_MOD - 300),
    Shape(levels=64, orders=600, prices=60, live=260, bad=0.02),
    Shape(levels=64, orders=600, prices=60, live=260, bad=0.0, booked=(LOC,)),
    Shape(levels=40, orders=600, prices=60, live=260, bad=0.05),
    Shape(levels=64, orders=200, prices=50, live=210, bad=0.02),
)
MESSAGES = 2000  # per stream
U32 = 0xFFFF_FFFF


@dataclass
class Live:
    """An order as the exchange has it."""

    locate: int
    side: str
    price: int
    shares: int


class Market:
    """The exchange: its live orders (the feed may have lost some of them), and the messages it sends. bad() gives
    messages no exchange sends; they change nothing here, so what follows also meets their effect on the book."""

    def __init__(self, rng: random.Random, shape: Shape) -> None:
        self.rng, self.shape = rng, shape
        self.live: dict[int, Live] = {}
        self.ref = 0
        self.base = {loc: rng.choice((1, 5_000, PRICE_MAX - 2 * shape.prices + 1)) for loc in (*shape.booked, OFF)}

    def new_ref(self) -> int:
        self.ref += 1
        return self.ref

    def price(self, locate: int, side: str) -> int:
        """Bids in the lower half, asks in the upper one; now and then crossed (N4)."""
        upper = (side == "S") != (self.rng.random() < 0.02)
        return self.base[locate] + self.rng.randrange(self.shape.prices) + upper * self.shape.prices

    def shares(self) -> int:
        return self.rng.choice((1, 100, 100, 200, self.rng.randint(1, 1000), U32))

    def part(self, o: Live) -> int:
        """Some of the order's shares, often all."""
        return o.shares if self.rng.random() < 0.5 else self.rng.randint(1, o.shares)

    def add(self) -> bytes:
        loc = self.rng.choice((*self.shape.booked, *self.shape.booked, OFF))
        side = self.rng.choice("BS")
        ref, o = self.new_ref(), Live(loc, side, self.price(loc, side), self.shares())
        self.live[ref] = o
        return add(ref, side, o.shares, o.price, loc, typ=self.rng.choice("AAF"))

    def good(self) -> bytes:
        rng = self.rng
        n = len(self.live)
        if not n or rng.random() < (0.75 if n < self.shape.live else 0.25):
            return self.add()
        ref = rng.choice(list(self.live))
        o = self.live[ref]
        kind = rng.choice("ECXDDU")
        if kind == "D":
            del self.live[ref]
            return delete(ref, o.locate)
        if kind == "U":
            new = self.new_ref()
            del self.live[ref]
            price = o.price if rng.random() < 0.3 else self.price(o.locate, o.side)
            shares = o.shares if rng.random() < 0.3 else self.shares()
            self.live[new] = replace(o, price=price, shares=shares)
            return replace_order(ref, new, shares, price, o.locate)
        n = self.part(o)
        o.shares -= n
        if o.shares == 0:
            del self.live[ref]
        if kind == "E":
            return exe(ref, n, o.locate)
        return cancel(ref, n, o.locate) if kind == "X" else exe_price(ref, n, self.price(o.locate, o.side), o.locate)

    def bad(self) -> bytes:
        rng = self.rng
        ref = rng.choice(list(self.live)) if self.live else 1
        o = self.live.get(ref) or Live(self.shape.booked[0], "B", self.base[self.shape.booked[0]], 1)
        loc, price = o.locate, self.price(o.locate, o.side)
        wrong_price = rng.choice((0, PRICE_MAX + 1, U32))
        match rng.randrange(8):
            case 0:  # an add
                return rng.choice((add(0, "B", 1, price, loc), add(ref, "S", 1, price, loc),
                                   add(self.new_ref(), "X", 1, price, loc), add(self.new_ref(), "B", 0, price, loc),
                                   add(self.new_ref(), "B", 1, wrong_price, loc)))  # fmt: skip
            case 1:  # under another locate
                other = rng.choice([x for x in (*self.shape.booked, OFF) if x != loc])
                return rng.choice((exe(ref, 1, other), exe_price(ref, 1, price, other), cancel(ref, 1, other),
                                   delete(ref, other), replace_order(ref, self.new_ref(), 1, price, other)))  # fmt: skip
            case 2:  # no shares
                return rng.choice((exe(ref, 0, loc), exe_price(ref, 0, price, loc), cancel(ref, 0, loc)))
            case 3 if o.shares < U32:  # more than are left
                n = rng.choice((o.shares + 1, U32))
                return rng.choice((exe(ref, n, loc), exe_price(ref, n, price, loc), cancel(ref, n, loc)))
            case 4:  # a replace
                known = rng.choice((ref, rng.choice(list(self.live) or [ref])))
                return replace_order(ref, *rng.choice(((0, 1, price), (known, 1, price), (self.new_ref(), 0, price),
                                                       (self.new_ref(), 1, wrong_price))), loc)  # fmt: skip
            case 5:  # an order no one has
                gone = self.new_ref()
                return rng.choice((exe(gone, 1, loc), exe_price(gone, 1, price, loc), cancel(gone, 1, loc),
                                   delete(gone, loc), replace_order(gone, self.new_ref(), 1, price, loc)))  # fmt: skip
            case _:
                return self.add() if rng.random() < 0.8 else self.malformed()

    def malformed(self) -> bytes:
        ref = self.new_ref()
        loc = self.shape.booked[0]
        return self.rng.choice((
            add(ref, "B", 1, 1, loc), add(ref, "B", 1, 1, loc, typ="F"), exe(ref, 1, loc), exe_price(ref, 1, 1, loc),
            cancel(ref, 1, loc), delete(ref, loc), replace_order(ref, ref + 1, 1, 1, loc), directory(loc), system("Q"),
        )) + b"\0"  # fmt: skip

    def other(self) -> bytes:
        return self.rng.choice((*trades(), directory(self.shape.booked[0]), *map(system, "SQMEC")))


def random_stream(n: int) -> Scenario:
    """A faultless day has neither bad messages nor losses; the others have at most a few faults, so that each kind
    is the first (the one the book keeps) on some day."""
    shape, rng = STREAMS[n], random.Random(n)
    s = Scenario(booked=shape.booked, levels=shape.levels, orders=shape.orders, seq=shape.first_seq, audit_all=False)
    s.state = mold.resync(s.state, False, shape.first_seq)
    for loc in (*shape.booked, OFF):
        s.bitmap.set(loc)
    market = Market(rng, shape)
    sent = 0

    def message(bad: float) -> bytes:
        x = rng.random()
        return market.bad() if x < bad else market.other() if x < bad + 0.02 else market.good()

    def batch(bad: float) -> list[bytes]:
        return [message(bad) for _ in range(rng.choice((1, 2, 5, 12)))]

    def stretch(size: int, faulty: bool) -> None:
        nonlocal sent
        bad, loss = (shape.bad, 0.03) if faulty else (0.0, 0.0)
        while size > 0:
            msgs = batch(bad)
            x = rng.random() if faulty else 1.0
            p = s.pkt(msgs, skip=rng.randint(1, 5) if x < loss else 0, dropped=loss <= x < 2 * loss)
            if x > 0.97:  # the core's orders in between; the reject may be lost (no ring credit)
                s.items.append(RingOrder(hw_order(1, p), user_ref=0x201, ts=s.ts))
                s.items.append(RingOrder(host_order(1, 1), RiskReason.RATE, ts=s.ts, dropped=faulty and x > 0.985))
            if faulty and rng.random() < 0.005:
                s.restarts.append(len(s.items))
            size -= len(msgs)
            sent += len(msgs)

    stretch(40, True)  # a partial book
    while sent < MESSAGES:
        if rng.random() < 0.15:
            s.resync_and_reset(max(1, s.seq - rng.randint(0, 300)))
            stretch(rng.randint(20, 80), rng.random() < 0.5)
        # A day: the exchange starts empty. What a gap of this packet misses was before its first message, so before
        # the S 'O' (S4-c), whatever comes before that in the packet.
        s.day_ends.append(len(s.items) - 1)
        before = batch(shape.bad)
        market.live.clear()
        skip = rng.choice((0, 0, 3))
        if s.seq > SEQ_MOD - 300:  # the packet's first message is the last before the wrap, the S 'O' after it
            skip = SEQ_MOD - 1 - s.seq
        s.pkt([*before, system("O"), *batch(0.0)], skip=skip)
        stretch(rng.choice((30, 100, 300)) * (1 + (shape.live > 200)), rng.random() < 0.7)
    s.items.append(end_of_session(s))
    return s


# ---- the model over the ring's entries ------------------------------------------------------------------------


def case_of(book: Book, ev: Event) -> str:
    """The rule of the book an ORDER message of a booked locate meets, by its type; the book as it is before it. For
    the tests: that the streams reach every one."""
    t = chr(ev.type)
    o = book.orders.get(ev.order_ref)
    price_ok = 0 < ev.price <= PRICE_MAX
    if t in "AF":
        if ev.order_ref == 0:
            return f"{t} reference 0"
        if o is not None:
            return f"{t} known reference"
        if ev.side not in SIDES:
            return f"{t} side"
        if ev.shares == 0 or not price_ok:
            return f"{t} no shares" if ev.shares == 0 else f"{t} price"
        if len(book.orders) >= book.order_cap:
            return f"{t} table full"
        return f"{t} {_place(book, ev.locate, Side(SIDES.index(ev.side)), ev.price)}"
    if o is None:
        return f"{t} unknown reference"
    if o.locate != ev.locate:
        return f"{t} another locate"
    if t == "D":
        return f"D {_place(book, o.locate, o.side, o.price)}"
    if t != "U":
        if ev.shares == 0:
            return f"{t} no shares"
        size = "more than left" if ev.shares > o.shares else "whole" if ev.shares == o.shares else "partial"
        return f"{t} {size}"
    if ev.new_ref == 0:
        return "U reference 0"
    if ev.new_ref in book.orders:
        return "U its own reference" if ev.new_ref == ev.order_ref else "U known reference"
    if ev.shares == 0 or not price_ok:
        return "U no shares" if ev.shares == 0 else "U price"
    if ev.price == o.price:
        return "U same price"
    alone = book.sides[(o.locate, o.side)].levels[o.price][1] == 1
    return f"U {'alone' if alone else 'shared'} {_place(book, o.locate, o.side, ev.price)}"


def _place(book: Book, locate: int, side: Side, price: int) -> str:
    """deep: more than 16 levels are at least as good (Book::position() searches from the top, then by halves)."""
    s = book.sides[(locate, side)]
    better = sum(p >= price if side == Side.BID else p <= price for p in s.levels)
    new = price not in s.levels
    full = new and len(s.levels) >= book.level_cap
    return ("deep " if better > 16 else "") + ("side full" if full else "new level" if new else "level")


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
    cases: Counter[str]  # case_of() of each message of the book


def take(book: Book, idx: int, entry: bytes, msgs: deque[tuple[int, Event]], audit: bool = True) -> list[str]:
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
    if audit:
        book.audit()
    return lines


def ring_messages(items: list[RingPacket | RingOrder]) -> deque[tuple[int, Event]]:
    """The messages the ring carries, in order: those of the packets that were not dropped."""
    return deque(m for it in items if isinstance(it, RingPacket) and not it.dropped for m in it.msgs)


def message_case(book: Book, msgs: deque[tuple[int, Event]], entry: bytes) -> str | None:
    """case_of() of the entry's message, or what it is to the book if it is no ORDER message of a booked locate."""
    kind = desc_gen.decode(entry)["kind"]
    if kind not in (Kind.ITCH, Kind.ITCH_RAW):
        return None
    _, ev = msgs[0]
    if ev.cls == ItchClass.ORDER:
        return case_of(book, ev) if ev.locate in book.locates else f"{chr(ev.type)} not booked"
    if ev.cls == ItchClass.MALFORMED:
        return f"malformed {chr(ev.type)}" if ev.type in ORDER_TYPES else "malformed, no order type"
    return "other"


def play(s: Scenario, entries: list[bytes]) -> Played:
    """The model over the ring's entries in order (S1-a); the expected lines."""
    book = Book(s.booked, s.levels, s.orders)
    msgs = ring_messages(s.items)
    lines: list[str] = []
    errors = 0
    cases: Counter[str] = Counter()
    after = _entries_after(s)
    # the entry index where each day ends: its last item's last entry
    ends = {after[i] - 1 for i in [*s.day_ends, len(s.items) - 1]}
    resets = {after[i - 1] if i else 0 for i in s.resets}
    restarts = {after[i - 1] if i else 0 for i in s.restarts}
    reasons: list[tuple[Reason, int | None] | None] = []
    for idx, entry in enumerate(entries):
        if idx in resets:
            book.reset()
            lines.append(f"reset {idx:x}")
        if idx in restarts:
            book.restart()
            lines.append(f"restart {idx:x}")
        capacity = book.counts[Count.CAPACITY]
        if (case := message_case(book, msgs, entry)) is not None:
            cases[case] += 1
        last = idx == len(entries) - 1
        summary = idx % SUMMARY_EVERY == SUMMARY_EVERY - 1 or idx in ends or last
        lines += take(book, idx, entry, msgs, audit=s.audit_all or summary)
        errors += book.counts[Count.CAPACITY] - capacity  # the model's own count, not the lines'
        if idx in ends:
            reasons.append(book.unreliable)
        if summary:
            lines.append(summary_line(idx, book))
    assert not msgs, "messages the ring does not carry"
    return Played(lines, reasons, tuple(book.counts), errors, cases)


def _entries_after(s: Scenario) -> list[int]:
    """The number of entries up to and including each item."""
    out, n, pending = [], 0, False
    for item in s.items:
        exp = expect_entries([item], pending)
        pending = exp.overflow_pending
        n += len(exp.entries)
        out.append(n)
    return out


def finish(s: Scenario) -> tuple[Scenario, Played]:
    """The script of a scenario's items: the ring, the entries and what the model gives."""
    s.lines.append(f"memory {RING_IOVA:x} {128 << RING_LOG2:x}")
    for name, value in (("RING_BASE_LO", RING_IOVA & 0xFFFF_FFFF), ("RING_BASE_HI", RING_IOVA >> 32),
                        ("RING_SIZE_LOG2", RING_LOG2), ("RING_CTRL", 1)):  # fmt: skip
        s.lines.append(f"csr_w {addr(f'RING.{name}'):x} {value:x}")
    s.lines.append(f"csr_r {addr('RING.RING_STATUS'):x} 0")  # no enable_err
    s.lines.append(f"book {s.levels:x} {s.orders:x} " + " ".join(f"{loc:x}" for loc in s.booked))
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


def scenario() -> tuple[Scenario, Played]:
    """The script by hand."""
    return finish(build())


def scripts() -> dict[str, tuple[Scenario, Played]]:
    return {"rules": scenario(), **{f"random_{n}": finish(random_stream(n)) for n in range(len(STREAMS))}}


def write(out: Path) -> None:
    out.mkdir(parents=True, exist_ok=True)
    for name, (s, _) in scripts().items():
        (out / f"{name}.vec").write_text(
            "# generated by firmware/tb/common/book_vectors.py; do not edit\n" + "\n".join(s.lines) + "\n",
            encoding="utf-8")  # fmt: skip


if __name__ == "__main__":
    write(Path(sys.argv[1]))

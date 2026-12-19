"""Golden model of the host order book (audit/23: Soru 2-6, §2.11 N2-N6, §2.13 S1-a..g, M1-M8). Pure Python.

Written from Nasdaq TotalView-ITCH 5.0 (the source of model/itch.py), not from the C++ code. Input: the
itch.Event of each ring message (itch.expect) with its sequence number, and the loss markers of the ring (a
GAP entry, an entry with overflow_before, a restart of the ring) as calls (S1-a).

Book: per booked locate and side, the price levels (price -> total shares, number of orders); the order
table maps order_ref -> (locate, side, price, shares left). The set of booked locates is fixed at
construction (S1-d), and so are the capacities (Soru 2, 3): levels per side of one locate, and orders in the
table. Nothing grows.

Per message, in this order:
- not ORDER class: a MALFORMED order type (A F E C X D U) marks the book unreliable (Soru 5); an S with event
  code 'O' (Start of Messages) starts a new day: the book and the table are emptied, the partial and
  unreliable marks cleared (N5, M5). Everything else (TRADE, other ADMIN, AUCTION, UNKNOWN, other MALFORMED)
  leaves the book alone (P, Q and B never touch it: N2).
- a locate that is not booked: counted as OTHER_LOCATE, before the table is looked at (S1-c, M4).
- integrity errors (S1-b, M1-M3): counted as INTEGRITY and the book is marked unreliable. They cannot happen
  in a whole, valid feed (the real ranges have none), so the book is already wrong when one does:
  - A/F: reference 0 or already in the table, side not 'B'/'S', shares 0, price outside 1..PRICE_MAX:
    nothing is added.
  - E/C/X/D/U whose order is in the table under another locate: nothing changes (M3).
  - E/C/X: shares 0 (nothing changes); more shares than are left: the order closes (M3).
  - U: new reference 0 or already in the table (looked up before the old order goes, so new == old is
    caught: M2), shares 0, price outside 1..PRICE_MAX: the old order is removed (it is gone at the exchange),
    the new one is not added.
- a reference that is not in the table (E/C/X/D, U's old one): counted as UNKNOWN_REF, nothing changes
  (Soru 4: legitimate with a symbol filter or a book started late; a U adds nothing either: N2).
- capacity (S1-f, M8): an add that finds the table full, or needs a new level on a full side, is not applied:
  counted as CAPACITY and the book is marked unreliable. A U is applied whole or not at all: it needs a new
  level only if its price has no level once the old order is gone (the old order's level is freed when it
  was the only order there; U keeps locate and side), and it never grows the table.
- C takes the shares off the order's own level (its price is the execution price: N2).

Unreliable (Soru 5, N6): the first reason and its sequence number are kept; only a new day (S 'O') or
reset() clears it. A GAP entry comes after its packet's messages (core README), and the messages it misses come
before the packet's first one: when the packet held the day's Start of Messages (first_seq <= its seq, in
64-bit serial arithmetic), every missing message belongs to the day before and the gap does not mark the book
(audit/23 S4-c). The day's seq is kept until the next S 'O' or reset(): sequence numbers that go back without
either (a resync to an earlier seq, a new session) need a reset(). Partial (S1-d): the book has not seen the day's Start of Messages since it was built or
reset; then any locate may have missed adds.

Output per message (S1-e, M6): the net change of each level the message touched, in the order first touched
(a level back to its old state gives none), then the top change of each touched side whose best level (price,
shares, orders) changed or emptied, in the order first touched.

Summary (M7): a 64-bit sum over all levels of level_hash(), kept up to date at every level change, so the C++
test can compute it by walking its book; with the counts of orders and levels, the counters and the marks.
"""

import bisect
from dataclasses import dataclass, field
from enum import IntEnum

from model.itch import PRICE_MAX, Event, ItchClass

M64 = (1 << 64) - 1
ORDER_TYPES = b"AFECXDU"
SIDES = b"BS"  # Side(i) is SIDES[i] on the wire
START_OF_MESSAGES = ord("O")
S_EVENT_CODE = 11  # byte of the System Event's event code


class Side(IntEnum):
    BID = 0
    ASK = 1


class Reason(IntEnum):
    """Why the book is unreliable (the first one is kept)."""

    GAP = 1  # a GAP entry: messages lost before the packet
    OVERFLOW = 2  # overflow_before: entries dropped when the ring was full
    MALFORMED = 3  # an order type of the wrong length
    INTEGRITY = 4  # S1-b, M1-M3
    CAPACITY = 5  # S1-f
    RESTART = 6  # the ring restarted after a hardware reset or reload (N6)


class Count(IntEnum):
    UNKNOWN_REF = 0
    OTHER_LOCATE = 1
    INTEGRITY = 2
    CAPACITY = 3


@dataclass(frozen=True)
class Level:
    price: int
    shares: int
    orders: int


@dataclass(frozen=True)
class LevelChange:
    """A level after the message; orders 0 (and shares 0): the level is gone."""

    locate: int
    side: Side
    price: int
    shares: int
    orders: int


@dataclass(frozen=True)
class TopChange:
    """The side's best level after the message; None: the side is empty."""

    locate: int
    side: Side
    best: Level | None


@dataclass(frozen=True)
class Summary:
    digest: int
    orders: int
    levels: int
    counts: tuple[int, ...]  # by Count
    unreliable: tuple[Reason, int | None] | None
    partial: bool


def mix(z: int) -> int:
    """One splitmix64 step."""
    z = (z + 0x9E3779B97F4A7C15) & M64
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & M64
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & M64
    return z ^ (z >> 31)


def level_hash(locate: int, side: Side, price: int, shares: int, orders: int) -> int:
    """M7: the three words through chained splitmix64 steps, mix(mix(mix(w0) ^ w1) ^ w2) (mix() written out:
    the real-data run calls this for every level change)."""
    z = ((locate << 40 | side << 32 | price) + 0x9E3779B97F4A7C15) & M64
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & M64
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & M64
    z = ((z ^ (z >> 31) ^ orders) + 0x9E3779B97F4A7C15) & M64
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & M64
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & M64
    z = ((z ^ (z >> 31) ^ shares) + 0x9E3779B97F4A7C15) & M64
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & M64
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & M64
    return z ^ (z >> 31)


@dataclass
class _Side:
    """One side of one locate: price -> [shares, orders], and the prices sorted best last."""

    levels: dict[int, list[int]] = field(default_factory=dict)
    keys: list[int] = field(default_factory=list)  # ascending; best last (bids: price, asks: -price)


@dataclass(slots=True)
class _Order:
    locate: int
    side: Side
    price: int
    shares: int


class Book:
    def __init__(self, locates, levels: int, orders: int) -> None:
        if levels < 1 or orders < 1:
            raise ValueError(f"capacities {levels} levels, {orders} orders")
        self.locates = frozenset(locates)
        self.level_cap = levels
        self.order_cap = orders
        self.counts = [0] * len(Count)
        self.reset()

    # ---- state -------------------------------------------------------------------------------------------------

    def reset(self) -> None:
        """Empty book and table, marks cleared, partial until the next Start of Messages."""
        self._clear()
        self.unreliable: tuple[Reason, int | None] | None = None
        self.partial = True
        self.day_seq: int | None = None  # the seq of the day's Start of Messages

    def _clear(self) -> None:
        self.sides = {(loc, s): _Side() for loc in self.locates for s in Side}
        self.orders: dict[int, _Order] = {}
        self.digest = 0
        self.n_levels = 0

    def _mark(self, reason: Reason, seq: int | None) -> None:
        if self.unreliable is None:
            self.unreliable = (reason, seq)

    def _count(self, c: Count) -> None:
        self.counts[c] += 1

    # ---- queries ------------------------------------------------------------------------------------------------

    def best(self, locate: int, side: Side) -> Level | None:
        b = self._best(locate, side)
        return None if b is None else Level(*b)

    def _best(self, locate: int, side: Side) -> tuple[int, int, int] | None:
        s = self.sides[(locate, side)]
        if not s.keys:
            return None
        price = s.keys[-1] if side == Side.BID else -s.keys[-1]
        shares, orders = s.levels[price]
        return price, shares, orders

    def tops(self) -> int:
        """The tops digest (audit/23 §2.21): level_hash of the best level of each booked locate's two sides, summed
        mod 2^64, an empty side 0. The summary's digest is a sum over every level and cannot see their order; this
        sees which level is best."""
        out = 0
        for locate in self.locates:
            for side in Side:
                b = self._best(locate, side)
                if b is not None:
                    out += level_hash(locate, side, *b)
        return out & M64

    def top(self, locate: int, side: Side, n: int) -> list[Level]:
        """The n best levels, best first."""
        s = self.sides[(locate, side)]
        out = []
        for k in reversed(s.keys[-n:] if n else []):
            price = k if side == Side.BID else -k
            out.append(Level(price, *s.levels[price]))
        return out

    def summary(self) -> Summary:
        return Summary(self.digest, len(self.orders), self.n_levels, tuple(self.counts), self.unreliable,
                       self.partial)  # fmt: skip

    def audit(self) -> None:
        """Rebuild the levels and the digest from the order table and compare (the model's own check)."""
        want: dict[tuple[int, Side, int], list[int]] = {}
        for o in self.orders.values():
            lv = want.setdefault((o.locate, o.side, o.price), [0, 0])
            lv[0] += o.shares
            lv[1] += 1
        got = {(loc, side, p): lv for (loc, side), s in self.sides.items() for p, lv in s.levels.items()}
        assert got == want, "levels differ from the order table"
        for (loc, side), s in self.sides.items():
            assert s.keys == sorted(p if side == Side.BID else -p for p in s.levels), f"{loc} {side.name}: keys"
            assert len(s.levels) <= self.level_cap
        assert all(o.shares > 0 for o in self.orders.values())
        assert self.n_levels == len(got) and len(self.orders) <= self.order_cap
        assert self.digest == sum(level_hash(*k, *v) for k, v in got.items()) & M64, "digest"

    # ---- loss markers -------------------------------------------------------------------------------------------

    def on_gap(self, seq: int, first_seq: int) -> None:
        """A GAP entry: seq the first missing message, first_seq the packet's first one (S4-c)."""
        if self.day_seq is not None and _serial_le(first_seq, self.day_seq):
            return
        self._mark(Reason.GAP, seq)

    def on_overflow(self, seq: int) -> None:
        self._mark(Reason.OVERFLOW, seq)

    def restart(self) -> None:
        self._mark(Reason.RESTART, None)

    # ---- messages -----------------------------------------------------------------------------------------------

    def on_message(self, seq: int, ev: Event) -> list[LevelChange | TopChange]:
        if ev.cls != ItchClass.ORDER:
            if ev.cls == ItchClass.MALFORMED and ev.type in ORDER_TYPES:
                self._mark(Reason.MALFORMED, seq)
            elif ev.cls == ItchClass.ADMIN and ev.type == ord("S") and ev.raw[S_EVENT_CODE] == START_OF_MESSAGES:
                self._clear()
                self.unreliable = None
                self.partial = False
                self.day_seq = seq
            return []
        if ev.locate not in self.locates:
            self._count(Count.OTHER_LOCATE)
            return []
        self._touched: dict[tuple[int, Side, int], tuple[int, int] | None] = {}  # level -> state before
        self._tops: dict[tuple[int, Side], tuple[int, int, int] | None] = {}  # side -> best before
        t = ev.type
        if t in b"AF":
            self._add_msg(seq, ev)
        elif t == ord("U"):
            self._replace(seq, ev)
        else:
            self._reduce(seq, ev)
        return self._changes()

    def _integrity(self, seq: int) -> None:
        self._count(Count.INTEGRITY)
        self._mark(Reason.INTEGRITY, seq)

    def _capacity(self, seq: int) -> None:
        self._count(Count.CAPACITY)
        self._mark(Reason.CAPACITY, seq)

    def _order_of(self, ref: int) -> _Order | None:
        """The order ref names, or None after counting it as unknown."""
        o = self.orders.get(ref)
        if o is None:
            self._count(Count.UNKNOWN_REF)
            return None
        return o

    def _add_msg(self, seq: int, ev: Event) -> None:
        ref = ev.order_ref
        if ref == 0 or ref in self.orders or ev.side not in SIDES or ev.shares == 0 or not 0 < ev.price <= PRICE_MAX:
            self._integrity(seq)
            return
        side = Side(SIDES.index(ev.side))
        s = self.sides[(ev.locate, side)]
        if len(self.orders) >= self.order_cap or (ev.price not in s.levels and len(s.levels) >= self.level_cap):
            self._capacity(seq)
            return
        self._add(ref, _Order(ev.locate, side, ev.price, ev.shares))

    def _reduce(self, seq: int, ev: Event) -> None:
        """E, C, X, D."""
        o = self._order_of(ev.order_ref)
        if o is None:
            return
        if o.locate != ev.locate:
            self._integrity(seq)
            return
        if ev.type == ord("D"):
            self._take(ev.order_ref, o, o.shares)
            return
        if ev.shares == 0:
            self._integrity(seq)
            return
        if ev.shares > o.shares:
            self._integrity(seq)
            self._take(ev.order_ref, o, o.shares)
            return
        self._take(ev.order_ref, o, ev.shares)

    def _replace(self, seq: int, ev: Event) -> None:
        o = self._order_of(ev.order_ref)
        if o is None:
            return
        if o.locate != ev.locate:
            self._integrity(seq)
            return
        new = ev.new_ref
        if new == 0 or new in self.orders or ev.shares == 0 or not 0 < ev.price <= PRICE_MAX:
            self._integrity(seq)
            self._take(ev.order_ref, o, o.shares)
            return
        s = self.sides[(o.locate, o.side)]
        freed = s.levels[o.price][1] == 1  # the old order is alone at its level: removing it frees the level
        # A new level is needed only at a price with no level now (the old price has one, the old order's own).
        # It fits when the side has room, or when the old order's level is freed.
        if ev.price not in s.levels and not freed and len(s.levels) >= self.level_cap:
            self._capacity(seq)
            return
        self._take(ev.order_ref, o, o.shares)
        self._add(new, _Order(o.locate, o.side, ev.price, ev.shares))

    # ---- book changes -------------------------------------------------------------------------------------------

    def _note(self, o: _Order) -> _Side:
        """Remember the level's and the side's state before the message's first change to them."""
        key = (o.locate, o.side, o.price)
        s = self.sides[(o.locate, o.side)]
        if key not in self._touched:
            lv = s.levels.get(o.price)
            self._touched[key] = None if lv is None else (lv[0], lv[1])
        if (o.locate, o.side) not in self._tops:
            self._tops[(o.locate, o.side)] = self._best(o.locate, o.side)
        return s

    def _set(self, o: _Order, s: _Side, shares: int, orders: int) -> None:
        """The level of o becomes (shares, orders); orders 0 removes it. Keeps the digest."""
        lv = s.levels.get(o.price)
        if lv is not None:
            self.digest = (self.digest - level_hash(o.locate, o.side, o.price, *lv)) & M64
        key = o.price if o.side == Side.BID else -o.price
        if orders == 0:
            del s.levels[o.price]
            del s.keys[bisect.bisect_left(s.keys, key)]
            self.n_levels -= 1
            return
        if lv is None:
            bisect.insort(s.keys, key)
            self.n_levels += 1
        s.levels[o.price] = [shares, orders]
        self.digest = (self.digest + level_hash(o.locate, o.side, o.price, shares, orders)) & M64

    def _add(self, ref: int, o: _Order) -> None:
        s = self._note(o)
        shares, orders = s.levels.get(o.price, (0, 0))
        self._set(o, s, shares + o.shares, orders + 1)
        self.orders[ref] = o

    def _take(self, ref: int, o: _Order, shares: int) -> None:
        """shares off order o (at most what is left); the order closes at 0."""
        s = self._note(o)
        lv_shares, lv_orders = s.levels[o.price]
        close = shares == o.shares
        self._set(o, s, lv_shares - shares, lv_orders - close)
        if close:
            del self.orders[ref]
        else:
            o.shares -= shares

    def _changes(self) -> list[LevelChange | TopChange]:
        out: list[LevelChange | TopChange] = []
        for (loc, side, price), before in self._touched.items():
            lv = self.sides[(loc, side)].levels.get(price)
            after = None if lv is None else (lv[0], lv[1])
            if after != before:
                out.append(LevelChange(loc, side, price, *(after or (0, 0))))
        for (loc, side), before in self._tops.items():
            after = self._best(loc, side)
            if after != before:
                out.append(TopChange(loc, side, None if after is None else Level(*after)))
        return out


def _serial_le(a: int, b: int) -> bool:
    """a <= b as 64-bit sequence numbers: (a - b) as a signed 64-bit number is <= 0."""
    d = (a - b) & M64
    return d == 0 or d >= 1 << 63


def counts_dict(counts: tuple[int, ...]) -> dict[str, int]:
    return {c.name: counts[c] for c in Count if counts[c]}

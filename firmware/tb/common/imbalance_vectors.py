"""Vectors of hft::apps::Imbalance's test (audit/24 S5): tops of a book and order events, each with the order the model
(model/host_strategy.py) gives and its state after it. The C++ side holds no second golden:
software/tests/unit/imbalance_test.cpp reads software/tests/unit/imbalance_sample.vec, which this writes.

  new <locate> <stock> <qty> <enter> <exit> <max_spread> <max_buy> <inventory>   a new Imbalance and a whole, empty book
  book <day> <marked>     a new book: day 1 after a Start of Messages, 0 without (partial); marked 1: after a restart()
  top <bid shares> <bid price> <ask shares> <ask price> <is_open> <full> <side> <qty> <price> <state>
                          the book's two best levels set (shares 0: the side empty), then on_top(); full 1: the gateway
                          takes no order; side 0: no order given (an order given and not taken is listed)
  order <fate> <source> <id> <reason> <state>                    on_order(); the first order sent has id 0
  pause <state>, resume <state>
<state>: run, stopped_by, ready to buy, ready to sell, held and spent of the buys, of the sells, pending, drops for a
pending order, no room, the gateway. Numbers in hex without 0x, the stock as hex pairs; enums by the models' numbers.

Usage: python firmware/tb/common/imbalance_vectors.py <out file>   writes the sample (firmware/tb on PYTHONPATH)
"""

import random
import sys
from dataclasses import replace
from pathlib import Path

from model.book import Book, Side
from model.host_strategy import Drop, Fate, HostOrder, Imbalance, ImbalanceConfig, OrderEvent
from model.order import PRICE_LIMIT_MAX, QTY_LIMIT, Source
from model.risk import Reason
from selftest.test_host_strategy_model import ev, system

SAMPLE_FILE = Path(__file__).resolve().parents[3] / "software" / "tests" / "unit" / "imbalance_sample.vec"
B, S = Side.BID, Side.ASK
LOC = 0x1234
BID, ASK = 10_000, 10_100
CFG = ImbalanceConfig(LOC, b"ABCDEFG ", qty=100, enter=800, exit=200, max_spread=200, max_buy=1000, inventory=700)
HUGE = 1 << 54  # the most shares a level can hold: 2^22 orders of 2^32 (N1)
STEPS = 120
# Each side of both thresholds of CFG, and the other way round.
SIZES = (
    (900, 100),
    (899, 100),
    (600, 400),
    (599, 400),
    (500, 500),
    (950, 30),
    (9 * HUGE // 10, HUGE // 10),
    (HUGE, 1),
    (HUGE, HUGE // 2),
)  # the last: no signal, but enter * (b + a) passes 2^64
PRICES = (
    (BID, ASK), (BID, ASK), (BID, ASK), (BID, ASK), (BID, BID + 200), (BID, BID + 201), (ASK, ASK), (ASK + 1, ASK),
    (PRICE_LIMIT_MAX - 1, PRICE_LIMIT_MAX), (PRICE_LIMIT_MAX, PRICE_LIMIT_MAX + 1),
    (PRICE_LIMIT_MAX + 1, PRICE_LIMIT_MAX + 2),
)  # fmt: skip


def words(*values: int) -> str:
    return " ".join(f"{int(v):x}" for v in values)


class Script:
    def __init__(self, cfg: ImbalanceConfig) -> None:
        self.cfg, self.s, self.sent = cfg, Imbalance(cfg), 0
        self.lines = [
            f"new {cfg.locate:x} {cfg.stock.hex()} "
            + words(cfg.qty, cfg.enter, cfg.exit, cfg.max_spread, cfg.max_buy, cfg.inventory)
        ]
        self._new_book(True, False)

    def _new_book(self, day: bool, marked: bool) -> None:
        self.b, self.seq, self.refs = Book({LOC}, 8, 64), 0, {}
        if day:
            self._msg(system("O"))
        if marked:
            self.b.restart()

    def book(self, day: bool = True, marked: bool = False) -> None:
        self._new_book(day, marked)
        self.lines.append(f"book {words(day, marked)}")

    def _msg(self, e) -> None:
        self.seq += 1
        self.b.on_message(self.seq, e)

    def _state(self) -> str:
        s, e = self.s, self.s.exposure
        return words(s.run, s.stopped_by, s.ready[B], s.ready[S], e[B].held, e[B].spent, e[S].held, e[S].spent,
                     s.pending is not None, *(s.drops[d] for d in Drop))  # fmt: skip

    def top(self, bid: int, ask: int, prices=(BID, ASK), is_open: bool = True, full: bool = False) -> None:
        for side, shares, price in ((B, bid, prices[0]), (S, ask, prices[1])):
            if side in self.refs:
                self._msg(ev("D", LOC, order_ref=self.refs.pop(side)))
            if shares:
                self.refs[side] = ref = self.seq + 1
                add = ev("A", LOC, order_ref=ref, side="BS"[side], shares=1, stock=self.cfg.stock, price=price)
                self._msg(replace(add, shares=shares))  # HUGE: one order for a level of many
        given: list[HostOrder] = []

        def send(o: HostOrder) -> int | None:
            given.append(o)
            if full:
                return None
            self.sent += 1
            return self.sent - 1

        self.s.on_top(self.b, is_open, send)
        o = given[0] if given else None
        if o:
            assert (o.locate, o.stock, o.tif) == (LOC, self.cfg.stock, ord("3"))
        order = (o.side, o.qty, o.price) if o else (0, 0, 0)
        self.lines.append(f"top {words(bid, prices[0], ask, prices[1], is_open, full, *order)} {self._state()}")

    def order(self, fate: Fate, reason: Reason = Reason.NONE, source: Source = Source.HOST, back: int = 1) -> None:
        """The event of the last order sent, or of an earlier one."""
        oid = max(self.sent - back, 0)
        self.s.on_order(OrderEvent(fate, source, order_id=oid, reason=reason))
        self.lines.append(f"order {words(fate, source, oid, reason)} {self._state()}")

    def call(self, op: str) -> None:
        {"pause": self.s.pause, "resume": self.s.resume}[op]()
        self.lines.append(f"{op} {self._state()}")


def each_fate() -> list[str]:
    out = []
    for fate, reason in [(f, Reason.NONE) for f in (Fate.SENT, Fate.LOST, Fate.UNRESOLVED)] + [
        (Fate.REJECTED, r) for r in list(Reason)[1:]
    ]:
        s = Script(CFG)
        s.top(900, 100)
        s.order(fate, reason)
        s.top(100, 900)
        s.call("resume")
        s.top(900, 100)
        out += s.lines
    return out


def by_hand() -> list[str]:
    """Each rule of on_top() once on its own."""
    s = Script(CFG)
    for sizes in SIZES:  # the thresholds, both ways, from ready
        for bid, ask in (sizes, sizes[::-1]):
            s.top(500, 500)
            s.top(bid, ask)
            s.order(Fate.LOST)
    for prices in PRICES:  # a bad top gives nothing and keeps what is ready
        for bid, ask in ((900, 100), (100, 900), (500, 500), (900, 0), (0, 900)):
            s.top(500, 500)
            s.top(bid, ask, prices)
            s.top(bid or 100, ask or 100)
            s.order(Fate.LOST)
    s.top(500, 500)
    s.top(900, 100, is_open=False)
    s.call("pause")
    s.top(900, 100)
    s.call("resume")
    for day, marked in ((False, False), (True, True)):
        s.book(day, marked)
        s.top(900, 100)
    s.book()
    s.top(900, 100, full=True)
    s.top(900, 100)  # used up
    s.top(100, 900)
    s.order(Fate.SENT, source=Source.RULE)  # not its orders
    s.order(Fate.SENT, back=2)
    s.top(900, 100)  # pending
    s.order(Fate.SENT)
    s.order(Fate.SENT)  # twice
    return s.lines


def to_the_limits() -> list[str]:
    """Both sides spent to the last share, the last orders cut to the room."""
    s = Script(replace(CFG, max_buy=250, inventory=130))
    for _ in range(4):
        for bid, ask in ((900, 100), (100, 900)):
            s.top(bid, ask)
            s.order(Fate.SENT)
    return s.lines


def crossed_at_the_widest_spread() -> list[str]:
    """ask - bid, wrapped in 32 bits, is not above this max_spread: only the crossed rule refuses the top."""
    s = Script(replace(CFG, max_spread=(1 << 32) - 1))
    s.top(900, 100, (ASK + 1, ASK))
    s.top(900, 100, (1, PRICE_LIMIT_MAX))
    return s.lines


def random_calls(seed: int, cfg: ImbalanceConfig) -> list[str]:
    rng = random.Random(seed)
    s = Script(cfg)
    for _ in range(STEPS):
        op = rng.choices(("top", "order", "pause", "resume", "book"), (60, 25, 2, 6, 4))[0]
        if op == "top":
            bid, ask = rng.choice(SIZES)[:: rng.choice((1, -1))]
            if rng.random() < 0.05:
                bid, ask = rng.choice(((bid, 0), (0, ask), (0, 0)))
            s.top(bid, ask, rng.choice(PRICES), rng.random() < 0.9, rng.random() < 0.1)
        elif op == "order":
            fate = rng.choice(list(Fate))
            reason = rng.choice(list(Reason)[1:]) if fate == Fate.REJECTED and rng.random() < 0.2 else Reason.RATE
            source = Source.HOST if rng.random() < 0.9 else Source.RULE
            s.order(fate, reason if fate == Fate.REJECTED else Reason.NONE, source, rng.choice((1, 1, 1, 2)))
        elif op == "book":
            s.book(rng.random() < 0.8, rng.random() < 0.2)
        else:
            s.call(op)
    return s.lines


def sample() -> list[str]:
    configs = (
        CFG,
        CFG,
        replace(CFG, exit=0),
        replace(CFG, enter=1000, exit=999),
        replace(CFG, enter=200, exit=199),
        replace(CFG, qty=QTY_LIMIT - 1, max_buy=1 << 60, inventory=0),
        replace(CFG, max_spread=1, max_buy=0, inventory=1 << 63),
    )
    return (
        each_fate()
        + by_hand()
        + to_the_limits()
        + crossed_at_the_widest_spread()
        + [ln for i, c in enumerate(configs) for ln in random_calls(i, c)]
    )


def sample_text() -> str:
    return "# generated by firmware/tb/common/imbalance_vectors.py; do not edit\n" + "\n".join(sample()) + "\n"


if __name__ == "__main__":
    Path(sys.argv[1]).write_text(sample_text(), encoding="utf-8")

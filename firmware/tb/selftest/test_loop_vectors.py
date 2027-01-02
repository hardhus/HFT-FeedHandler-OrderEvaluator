"""common/loop_vectors.py and model/host_loop.py: the closed loop of the strategies and the core's models (audit/24 S6).
No simulator. The scripts check themselves while they are built (World.settled, World.within_limits); here: that they
reach what they are for, so the C++ test cannot pass on scripts that lost a case, and the loop's order of work."""

import re
from collections import Counter
from pathlib import Path

import pytest
from common import loop_vectors as lv
from model.book import Book, Reason
from model.host_loop import HostLoop, HostSymbol
from model.host_strategy import Command, Fate, OrderEvent, ThresholdTaker, TradingState
from model.order import Source
from model.risk import Reason as RiskReason
from selftest.test_host_strategy_model import action, ev, listing, system

CPP_TEST = Path(__file__).resolve().parents[3] / "software" / "tests" / "replay" / "loop_replay_test.cpp"


@pytest.fixture(scope="module")
def scripts() -> dict[str, lv.World]:
    return lv.scripts()


def test_the_cpp_test_plays_every_script(scripts):
    text = CPP_TEST.read_text(encoding="utf-8")
    values = re.search(r"Combine\(\s*testing::Values\((.*?)\)", text, re.S)
    assert values and re.findall(r'"(\w+)"', values[1]) == list(scripts)


def test_the_day_reaches_every_case(scripts):
    w = scripts["day"]
    assert w.names >= {
        "ARM", "DISARM", "rule fired", "order B 5", "order B 6", "mailbox full", "lost RULE reject", "lost HOST reject",
        "OPEN", "LOSS", "NOT_LISTED", "HOURS", "HALTED", "OP_HALTED",
    }  # fmt: skip
    assert set(w.fates) >= {
        (Fate.SENT, Source.RULE, RiskReason.NONE), (Fate.SENT, Source.HOST, RiskReason.NONE),
        (Fate.REJECTED, Source.RULE, RiskReason.KILL), (Fate.REJECTED, Source.RULE, RiskReason.BUDGET),
        (Fate.LOST, Source.HOST, RiskReason.NONE),
    }  # fmt: skip
    assert w.book.unreliable and w.book.unreliable[0] == Reason.CAPACITY


def test_the_scripts_log_every_kind_of_record(scripts):
    """model/host_loop.py's kinds and the caller's own; the C++ test compares every record."""
    kinds = {
        "state", "fate", "run", "book", "arm", "disarm", "order", "noorder", "command", "failed", "error",
    }  # fmt: skip
    assert set().union(*(w.kinds for w in scripts.values())) == kinds
    assert set(scripts["day"].kinds) == kinds - {"failed", "error"}


def test_the_reset_has_orders_under_way(scripts):
    w = scripts["reset"]
    assert (Fate.LOST, Source.HOST, RiskReason.NONE) in w.fates
    assert (Fate.UNRESOLVED, Source.HOST, RiskReason.NONE) in w.fates
    assert w.taker.exposure.spent == 2 * lv.TAKER.qty, "both holds: the rule may have fired again"
    assert w.imbalance(0).exposure[0].spent == 80


def test_the_random_days_trade(scripts):
    """Both strategies, both sides, and the rejects the script by hand does not have."""
    days = [w for name, w in scripts.items() if name.startswith("random_")]
    fates = sum((w.fates for w in days), start=type(days[0].fates)())
    names = set().union(*(w.names for w in days))
    assert fates[(Fate.SENT, Source.RULE, RiskReason.NONE)] > 30
    assert fates[(Fate.SENT, Source.HOST, RiskReason.NONE)] > 30
    assert {"order B 5", "order S 5", "order B 6"} <= names
    for source in Source:
        for reason in (RiskReason.KILL, RiskReason.RATE):
            assert fates[(Fate.REJECTED, source, reason)], (source, reason)


def test_the_random_days_change_orders_in_every_way(scripts):
    types = sum((w.types for name, w in scripts.items() if name.startswith("random_")), start=Counter())
    assert all(types[t] >= 20 for t in "DECXU") and types["partial"] >= 20 and types["bad"] >= 5


# ---- the loop by hand -------------------------------------------------------------------------------------------------


class Bench:
    """One symbol with a taker (locate 7, as test_host_strategy_model's messages), open."""

    def __init__(self):
        self.out: list[tuple[int, Command]] = []
        self.taker = ThresholdTaker(lv.TakerConfig(7, b"TEST    ", 3, 10_000, 10, 100, 1000))
        symbol = HostSymbol(TradingState(7, b"TEST    "), self.taker)
        self.loop = HostLoop(Book({7}, 4, 8), [symbol], lambda *c: self.out.append(c), lambda o: None)
        self.seq = 0
        for e in (system("O"), listing(), action("T"), system("Q")):
            self(ev=e)
        assert self.sent() == [(3, Command.ARM)]

    def __call__(self, **entry):
        self.seq += 1
        self.loop.on_entry(self.seq, **entry)

    def sent(self):
        out, self.out = self.out, []
        return out


SENT = OrderEvent(Fate.SENT, Source.RULE, 3, qty=50)


def test_the_loss_flag_comes_before_the_entrys_own_order():
    """The entry settles the hold, but the state is closed already: no new arm command."""
    b = Bench()
    b(overflow=True, orders=[SENT])
    assert b.sent() == [] and not b.taker.live  # its only arm command is used up: nothing to disarm
    assert (b.taker.holds, b.taker.exposure.spent) == (0, 50)


def test_the_loss_flag_comes_before_the_entrys_own_message():
    b = Bench()
    b(overflow=True, ev=system("O"))
    assert not b.loop.symbols[0].state.lost and b.loop.book.unreliable is None
    b(overflow=True, ev=ev("Y", stock=b"TEST    "))
    assert b.loop.symbols[0].state.lost and b.loop.book.unreliable == (Reason.OVERFLOW, b.seq)


def test_an_order_arms_again_in_the_same_entry():
    b = Bench()
    b(orders=[SENT])
    assert b.sent() == [(3, Command.ARM)]
    b(first_seq=b.seq + 5)
    assert b.sent() == [(3, Command.DISARM)]
    assert b.loop.symbols[0].state.lost and b.loop.book.unreliable == (Reason.GAP, b.seq)
    b.loop.confirm_open(0)
    assert b.sent() == [(3, Command.ARM)]

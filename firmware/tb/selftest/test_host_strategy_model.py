"""Simulator-free tests of the host strategies' model (tb/model/host_strategy.py); audit/24 §2.4-2.7, §2.11, §2.14.

Messages go through itch.encode/expect, as the ring carries them; books are built by the book model. Expected orders,
commands and exposures are worked out by hand. The last test closes the loop with the core's rule engine model
(model/strategy.py) under random halts, delays and lost entries: the shares sent never pass the limit.
"""

import random
from collections import deque
from dataclasses import replace

import pytest
from model.book import Book, Side
from model.host_strategy import (
    IOC,
    Closed,
    Command,
    Drop,
    Exposure,
    Fate,
    HostOrder,
    Imbalance,
    ImbalanceConfig,
    OrderEvent,
    Run,
    TakerConfig,
    ThresholdTaker,
    TradingState,
)
from model.itch import Bitmap, ItchConfig, encode, expect
from model.order import PRICE_LIMIT_MAX, Source
from model.risk import Reason
from model.strategy import Strategy, static_error

LOC, OTHER = 7, 9
STOCK = b"TEST    "
B, S = Side.BID, Side.ASK
CENT = 100


def ev(typ, locate=LOC, extra=b"", **fields):
    e, _ = expect(encode(typ, locate=locate, **fields) + extra, ItchConfig(), Bitmap())
    return e


def system(code):
    return ev("S", 0, event_code=code)


def listing(locate=LOC, stock=STOCK):
    return ev("R", locate, stock=stock)


def action(state, locate=LOC):
    return ev("H", locate, stock=STOCK, trading_state=state)


def op_halt(act, market="Q", locate=LOC):
    return ev("h", locate, stock=STOCK, market_code=market, halt_action=act)


# ---- the trading state ----------------------------------------------------------------------------------------------


class Day:
    """A TradingState with sequence numbers from 100."""

    def __init__(self, *events):
        self.state, self.seq = TradingState(LOC, STOCK), 99
        self(*events)

    def __call__(self, *events):
        for e in events:
            self.seq += 1
            self.state.on_message(self.seq, e)
        return self.state.closed()


def open_day():
    day = Day(system("O"), listing(), action("T"), system("S"), system("Q"))
    assert day.state.is_open()
    return day


def test_opens_only_with_every_condition():
    day = Day()
    assert day() == Closed.NOT_LISTED
    assert day(system("O")) == Closed.NOT_LISTED
    assert day(listing()) == Closed.HOURS
    assert day(action("T")) == Closed.HOURS
    assert day(system("S")) == Closed.HOURS  # system hours are not market hours
    assert day(system("Q")) == Closed.OPEN


def test_no_trading_action_counts_as_halted():
    assert Day(system("O"), listing(), system("Q"))() == Closed.HALTED


@pytest.mark.parametrize("code", "MEC")
def test_the_hours_end(code):
    assert open_day()(system(code)) == Closed.HOURS


@pytest.mark.parametrize("state", "HPQ")
def test_only_trading_state_t_is_open(state):
    day = open_day()
    assert day(action(state)) == Closed.HALTED
    assert day(action("T")) == Closed.OPEN


def test_the_two_halts_never_lift_each_other():
    day = open_day()
    assert day(op_halt("H")) == Closed.OP_HALTED
    assert day(action("T")) == Closed.OP_HALTED
    assert day(action("H"), op_halt("T")) == Closed.HALTED
    assert day(action("T")) == Closed.OPEN


def test_operational_halts_of_other_markets_do_not_count():
    day = open_day()
    assert day(op_halt("H", "B"), op_halt("H", "X")) == Closed.OPEN
    assert day(op_halt("H")) == Closed.OP_HALTED
    assert day(op_halt("T", "B"), op_halt("T", "X")) == Closed.OP_HALTED


def test_other_locates_do_not_count():
    day = open_day()
    assert day(action("H", OTHER), op_halt("H", locate=OTHER), listing(OTHER, b"OTHER   ")) == Closed.OPEN


def test_a_wrong_symbol_closes_for_the_day():
    day = open_day()
    assert day(listing(stock=b"TESTA   ")) == Closed.WRONG_SYMBOL
    assert day(listing()) == Closed.WRONG_SYMBOL
    assert day(system("O"), listing(), action("T"), system("Q")) == Closed.OPEN


def test_a_new_day_forgets_everything():
    day = open_day()
    day(op_halt("H"))
    day.state.on_loss()
    assert day(system("O")) == Closed.NOT_LISTED
    assert day(listing()) == Closed.HOURS
    assert day(system("Q")) == Closed.HALTED
    assert day(action("T")) == Closed.OPEN


def test_loss_closes_until_confirmed():
    day = open_day()
    day.state.on_loss()
    assert day(action("T"), system("Q"), listing()) == Closed.LOSS  # messages after it do not say what was lost
    day.state.confirm_open()
    assert day() == Closed.OPEN
    assert day(action("H")) == Closed.HALTED


def test_confirm_open_stands_for_the_lost_messages_but_not_for_the_directory():
    day = Day(system("O"), listing(), op_halt("H"))  # Q and T lost
    day.state.on_loss()
    day.state.confirm_open()
    assert day() == Closed.OPEN
    for events, want in (([system("O")], Closed.NOT_LISTED), ([listing(stock=b"X       ")], Closed.WRONG_SYMBOL)):
        day = Day(*events)
        day.state.confirm_open()
        assert day() == want


def test_a_gap_is_a_loss_unless_it_is_from_before_the_day():
    day = open_day()  # S 'O' is message 100
    day.state.on_gap(first_seq=100)
    assert day() == Closed.OPEN
    day.state.on_gap(first_seq=101)
    assert day() == Closed.LOSS
    fresh = Day()
    fresh.state.on_gap(first_seq=1)
    assert fresh() == Closed.LOSS


@pytest.mark.parametrize("typ", "SRHh")
def test_a_malformed_state_message_is_a_loss(typ):
    assert open_day()(ev(typ, OTHER, extra=b"\0")) == Closed.LOSS


@pytest.mark.parametrize("typ", "AY")
def test_other_malformed_messages_are_not(typ):
    assert open_day()(ev(typ, extra=b"\0")) == Closed.OPEN


@pytest.mark.parametrize("locate, stock", [(0, STOCK), (1 << 16, STOCK), (LOC, b"TEST")])
def test_trading_state_config(locate, stock):
    with pytest.raises(ValueError):
        TradingState(locate, stock)


# ---- exposure -------------------------------------------------------------------------------------------------------


def test_exposure():
    e = Exposure(100)
    e.hold(60)
    e.hold(40)
    assert e.room() == 0
    e.spend(60, 25)  # 35 free again
    e.release(40)
    assert (e.held, e.spent, e.room()) == (0, 25, 75)
    with pytest.raises(AssertionError):
        e.hold(76)


# ---- the book strategy ----------------------------------------------------------------------------------------------

CFG = ImbalanceConfig(LOC, STOCK, qty=100, enter=800, exit=200, max_spread=2 * CENT, max_buy=1000, inventory=1000)
BID, ASK = 10_000, 10_000 + CENT


class Loop:
    """An Imbalance on a book whose two best levels are set directly; send() gives ids from 1 or None."""

    def __init__(self, **changes):
        self.s = Imbalance(replace(CFG, **changes))
        self.full, self.sent = False, []
        self.is_open = True
        self.clear()

    def clear(self, start=True):
        self.book, self.seq, self.refs = Book({LOC}, 8, 64), 0, {}
        if start:
            self.msg(system("O"))

    def msg(self, e):
        self.seq += 1
        self.book.on_message(self.seq, e)

    def send(self, order):
        if self.full:
            return None
        self.sent.append(order)
        return len(self.sent)

    def top(self, bid, ask, bid_price=BID, ask_price=ASK):
        """The two best levels (0: none), then on_top(); the orders it sent."""
        for side, shares, price in ((B, bid, bid_price), (S, ask, ask_price)):
            if side in self.refs:
                self.msg(ev("D", order_ref=self.refs.pop(side)))
            if shares:
                self.refs[side] = self.seq + 1
                self.msg(ev("A", order_ref=self.seq + 1, side="BS"[side], shares=shares, stock=STOCK, price=price))
        n = len(self.sent)
        self.s.on_top(self.book, self.is_open, self.send)
        return self.sent[n:]

    def fate(self, fate=Fate.SENT, reason=Reason.NONE):
        self.s.on_order(OrderEvent(fate, Source.HOST, order_id=len(self.sent), reason=reason))


def buy(qty=100, price=ASK):
    return HostOrder(ord("B"), qty, price, LOC, STOCK, IOC)


def sell(qty=100, price=BID):
    return HostOrder(ord("S"), qty, price, LOC, STOCK, IOC)


def test_enter_threshold_both_ways():
    # 900 against 100: (900 - 100) / 1000 = 0.8 exactly; 899 against 100: 799/999 = 0.7998
    assert Loop().top(900, 100) == [buy()]
    assert Loop().top(899, 100) == []
    assert Loop().top(100, 900) == [sell()]
    assert Loop().top(100, 899) == []


def test_one_order_per_crossing_until_below_the_exit():
    lp = Loop()
    assert lp.top(900, 100) == [buy()]
    lp.fate()
    assert lp.top(950, 100) == []
    assert lp.top(600, 400) == []  # 0.2 exactly: not below the exit
    assert lp.top(900, 100) == []
    assert lp.top(599, 400) == []  # 199/999: below
    assert lp.top(900, 100) == [buy()]
    lp.fate()
    assert lp.top(400, 600) == []
    assert lp.top(900, 100) == []
    assert lp.top(400, 599) == []  # below, from the sell side
    assert lp.top(900, 100) == [buy()]


def test_the_other_direction_makes_it_ready():
    lp = Loop()
    for want, sizes in ((buy(), (900, 100)), (sell(), (100, 900)), (buy(), (900, 100))):
        assert lp.top(*sizes) == [want]
        lp.fate()


def test_exit_zero_never_makes_ready():
    lp = Loop(exit=0)
    assert lp.top(900, 100) == [buy()]
    lp.fate()
    assert lp.top(500, 500) == []
    assert lp.top(900, 100) == []


def test_quantity_is_the_least_of_qty_level_and_room():
    assert Loop().top(900, 30) == [buy(30)]
    assert Loop(qty=20).top(900, 30) == [buy(20)]
    assert Loop(max_buy=10).top(900, 30) == [buy(10)]
    assert Loop(inventory=7).top(30, 900) == [sell(7)]


@pytest.mark.parametrize(
    "sizes, prices",
    [((900, 0), (BID, ASK)), ((0, 900), (BID, ASK)), ((900, 100), (ASK, ASK)), ((900, 100), (ASK + 1, ASK)),
     ((900, 100), (BID, BID + 2 * CENT + 1))],
)  # fmt: skip
def test_no_signal_and_no_change_on_a_bad_top(sizes, prices):
    lp = Loop()
    assert lp.top(*sizes, *prices) == []
    assert lp.top(900, 100) == [buy()]  # still ready
    lp.fate()
    assert lp.top(*((500, 500) if all(sizes) else sizes), *prices) == []
    assert lp.top(900, 100) == []  # and not made ready


def test_widest_spread_allowed():
    assert Loop().top(900, 100, BID, BID + 2 * CENT) == [buy(price=BID + 2 * CENT)]


def test_order_price_limit():
    top = PRICE_LIMIT_MAX
    assert Loop().top(900, 100, top - 1, top) == [buy(price=top)]
    lp = Loop()
    assert lp.top(900, 100, top, top + 1) == []
    assert lp.s.ready[B]
    assert lp.top(100, 900, top, top + 1) == [sell(price=top)]
    assert Loop().top(100, 900, top + 1, top + 2) == []


def test_nothing_while_closed_paused_or_the_book_is_not_whole():
    lp = Loop()
    lp.is_open = False
    assert lp.top(900, 100) == []
    lp.is_open = True
    lp.s.pause()
    assert lp.top(900, 100) == []
    lp.s.resume()
    assert lp.top(900, 100) == [buy()]
    lp = Loop()
    lp.book.on_overflow(1)
    assert lp.top(900, 100) == []
    lp.clear(start=False)  # partial
    assert lp.top(900, 100) == []
    lp.clear()
    assert lp.top(900, 100) == [buy()]


def test_a_dropped_signal_is_used_up_and_counted():
    lp = Loop(max_buy=100)
    assert lp.top(900, 100) == [buy()]
    assert lp.top(100, 900) == []  # the buy is pending
    assert lp.top(900, 100) == []
    assert lp.s.drops == {Drop.PENDING: 2}
    lp.fate()
    assert lp.top(900, 100) == []  # the crossing was used up
    assert lp.s.drops == {Drop.PENDING: 2}
    assert lp.top(500, 500) == [] and lp.top(900, 100) == []
    assert lp.s.drops == {Drop.PENDING: 2, Drop.NO_ROOM: 1}
    lp.full = True
    assert lp.top(100, 900) == []
    assert lp.s.drops == {Drop.PENDING: 2, Drop.NO_ROOM: 1, Drop.MAILBOX: 1}
    assert lp.s.pending is None and lp.s.exposure[S].held == 0
    lp.full = False
    assert lp.top(100, 900) == []


@pytest.mark.parametrize(
    "fate, reason, spent, run",
    [
        (Fate.SENT, Reason.NONE, 100, Run.RUNNING),
        (Fate.UNRESOLVED, Reason.NONE, 100, Run.RUNNING),
        (Fate.LOST, Reason.NONE, 0, Run.RUNNING),
        (Fate.REJECTED, Reason.RATE, 0, Run.RUNNING),
        (Fate.REJECTED, Reason.TX_BUSY, 0, Run.RUNNING),
        (Fate.REJECTED, Reason.RING_FULL, 0, Run.RUNNING),
        (Fate.REJECTED, Reason.KILL, 0, Run.PAUSED),
        (Fate.REJECTED, Reason.TX_OFF, 0, Run.PAUSED),
        (Fate.REJECTED, Reason.BUDGET, 0, Run.PAUSED),
        (Fate.REJECTED, Reason.INVALID, 0, Run.STOPPED),
        (Fate.REJECTED, Reason.LOCATE, 0, Run.STOPPED),
        (Fate.REJECTED, Reason.QTY, 0, Run.STOPPED),
        (Fate.REJECTED, Reason.NOTIONAL, 0, Run.STOPPED),
    ],
)
def test_fates(fate, reason, spent, run):
    """The same table for both strategies."""
    lp = Loop()
    lp.top(900, 100)
    assert lp.s.exposure[B].held == 100
    lp.fate(fate, reason)
    assert (lp.s.exposure[B].held, lp.s.exposure[B].spent, lp.s.exposure[S].spent) == (0, spent, 0)
    assert lp.s.run == run and lp.s.pending is None
    lp.s.resume()
    assert lp.s.run == (Run.STOPPED if run == Run.STOPPED else Run.RUNNING)
    if fate in (Fate.SENT, Fate.REJECTED):
        t = taker()
        assert t.update(True) == Command.ARM
        t.on_order(rule_event(fate, reason, 100))
        assert (t.exposure.held, t.exposure.spent, t.run) == (0, spent, run)
        assert t.update(True) == (Command.ARM if run == Run.RUNNING else None)
        assert t.stopped_by == (reason if run == Run.STOPPED else Reason.NONE)


def test_the_first_stop_stays():
    lp = Loop()
    lp.top(900, 100)
    lp.fate(Fate.REJECTED, Reason.QTY)
    lp.s.pause()
    lp.s.resume()
    assert (lp.s.run, lp.s.stopped_by) == (Run.STOPPED, Reason.QTY)
    t = taker()
    t.update(True), t.update(False), t.update(True)  # two orders under way
    t.on_order(rule_event(Fate.REJECTED, Reason.LOCATE))
    t.on_order(rule_event(Fate.REJECTED, Reason.NOTIONAL))
    assert (t.run, t.stopped_by) == (Run.STOPPED, Reason.LOCATE)


def test_other_orders_do_not_count():
    lp = Loop()
    lp.top(900, 100)
    lp.s.on_order(OrderEvent(Fate.SENT, Source.HOST, order_id=2))
    lp.s.on_order(OrderEvent(Fate.SENT, Source.RULE, order_id=1))
    assert lp.s.pending == (1, B, 100)


@pytest.mark.parametrize(
    "change",
    [{"locate": 0}, {"stock": b"TEST"}, {"qty": 0}, {"qty": 1_000_000}, {"enter": 1001}, {"enter": 200}, {"exit": -1},
     {"max_spread": 0}, {"max_buy": -1}, {"inventory": -1}],
)  # fmt: skip
def test_imbalance_config(change):
    with pytest.raises(ValueError):
        replace(CFG, **change)


# ---- the hardware rule's strategy -----------------------------------------------------------------------------------

TAKER = TakerConfig(LOC, STOCK, slot=3, threshold=BID, min_shares=10, qty=100, max_buy=300)


def taker(**changes):
    return ThresholdTaker(replace(TAKER, **changes))


def rule_event(fate=Fate.SENT, reason=Reason.NONE, qty=100, rule=3):
    return OrderEvent(fate, Source.RULE, rule=rule, reason=reason, qty=qty)


def fires(shares=50, price=BID, side="S", typ="A", locate=LOC):
    """The order the taker's rule sends for this message, through the core's model."""
    core = Strategy()
    core.commit(3, TAKER.rule())
    core.arm(1 << 3)
    core.message(ev(typ, locate, order_ref=1, side=side, shares=shares, stock=STOCK, price=price), 1, 0, 1)
    return [(chr(o.side), o.qty, o.price, o.stock, chr(o.tif), o.rule) for o in core.packet(True)]


def test_the_rule_buys_cheap_offers():
    assert not static_error(TAKER.rule())
    assert fires() == [("B", 50, BID, STOCK, "3", 3)]
    assert fires(typ="F", shares=500, price=BID - 1) == [("B", 100, BID - 1, STOCK, "3", 3)]
    assert fires(shares=10) == [("B", 10, BID, STOCK, "3", 3)]
    for miss in ({"price": BID + 1}, {"shares": 9}, {"side": "B"}, {"locate": OTHER}, {"typ": "P"}):
        assert fires(**miss) == [], miss


def test_arms_once_and_again_after_each_order_while_qty_fits():
    t = taker()
    assert t.update(False) is None
    assert t.update(True) == Command.ARM
    assert t.update(True) is None
    t.on_order(rule_event(qty=60))  # 40 free again
    assert (t.exposure.held, t.exposure.spent) == (0, 60)
    assert t.update(True) == Command.ARM
    t.on_order(rule_event(qty=100))
    assert t.update(True) == Command.ARM  # 160 spent, 140 left
    t.on_order(rule_event(qty=41))
    assert t.exposure.room() == 99
    assert t.update(True) is None


def test_closing_disarms_once_and_keeps_the_hold():
    t = taker()
    t.update(True)
    assert t.update(False) == Command.DISARM
    assert t.update(False) is None
    assert t.exposure.held == 100
    assert t.update(True) == Command.ARM  # a hold of its own (S2-a)
    assert t.exposure.held == 200
    t.on_order(rule_event())  # fired before the halt, or after: either way one hold is settled
    assert (t.exposure.held, t.exposure.spent) == (100, 100)
    assert t.update(True) == Command.ARM
    assert t.exposure.room() == 0


def test_a_late_order_while_closed_settles_and_does_not_arm():
    t = taker()
    t.update(True)
    t.update(False)
    t.on_order(rule_event(qty=70))
    assert (t.exposure.held, t.exposure.spent) == (0, 70)
    assert t.update(False) is None


def test_a_rule_that_may_still_be_armed_is_disarmed():
    t = taker(max_buy=200)
    t.update(True), t.update(False), t.update(True)  # two holds, no room for a third
    t.on_order(rule_event())
    assert t.update(True) is None  # not armed by its own account, but the order may be the first hold's
    assert t.update(False) == Command.DISARM


def test_pause_disarms_and_reconciled_frees_the_holds():
    t = taker()
    t.update(True)
    with pytest.raises(ValueError):
        t.reconciled()
    t.pause()
    with pytest.raises(ValueError):
        t.reconciled()  # the disarm has not gone out
    assert t.update(True) == Command.DISARM
    t.reconciled()
    assert (t.exposure.held, t.exposure.spent, t.holds) == (0, 0, 0)
    assert t.update(True) is None
    t.resume()
    assert t.update(True) == Command.ARM


def test_a_reset_spends_the_holds():
    t = taker()
    t.update(True)
    t.after_reset()
    assert (t.exposure.held, t.exposure.spent, t.run) == (0, 100, Run.PAUSED)
    assert t.update(True) is None  # nothing to disarm: the reset did it
    t.resume()
    assert t.update(True) == Command.ARM
    t.after_reset()
    t.resume()  # before any update()
    assert t.update(True) == Command.ARM


def test_orders_the_rule_could_not_send():
    t = taker()
    with pytest.raises(ValueError):
        t.on_order(rule_event())
    t.update(True)
    for qty in (0, 101):
        with pytest.raises(ValueError):
            t.on_order(rule_event(qty=qty))
    t.on_order(rule_event(rule=2))  # another rule's
    t.on_order(OrderEvent(Fate.SENT, Source.HOST, qty=100))
    assert t.holds == 1


@pytest.mark.parametrize(
    "change",
    [{"locate": 0}, {"stock": b""}, {"slot": 8}, {"threshold": 0}, {"threshold": PRICE_LIMIT_MAX + 1}, {"qty": 0},
     {"qty": 1_000_000}, {"min_shares": -1}, {"max_buy": -1}],
)  # fmt: skip
def test_taker_config(change):
    with pytest.raises(ValueError):
        replace(TAKER, **change)


def closed_loop(seed):
    """The taker against the core's rule engine: commands and entries arrive late, in order; halts come and go; some
    rejects are lost (a loss, which closes the state until it is confirmed); now and then a kill and a reconcile.
    Returns the shares sent and the most the taker ever held."""
    rng = random.Random(seed)
    t, core = taker(max_buy=1000), Strategy()
    core.commit(3, TAKER.rule())
    commands, entries = deque(), deque()
    is_open, lost = True, False
    sent = most_held = ref = 0

    def to_core():
        if commands:
            (core.arm if commands.popleft() == Command.ARM else core.disarm)(1 << 3)

    def packet(killed=False):
        nonlocal sent
        for o in core.packet(True):
            if killed or rng.random() < 0.2:
                reason = Reason.KILL if killed else Reason.RATE
                entries.append(None if rng.random() < 0.5 else rule_event(Fate.REJECTED, reason))
            else:
                sent += o.qty
                entries.append(rule_event(qty=o.qty))

    def host(is_open):
        if (c := t.update(is_open)) is not None:
            commands.append(c)

    for _ in range(400):
        step = rng.choices(("msg", "packet", "command", "entry", "halt", "kill"), (8, 6, 6, 6, 1, 0.2))[0]
        if step == "msg":
            ref += 1
            shares = rng.choice((10, 60, 100, 500))
            core.message(ev("A", order_ref=ref, side="S", shares=shares, stock=STOCK, price=BID), ref, 0, 1)
        elif step == "packet":
            packet()
        elif step == "command":
            to_core()
        elif step == "entry" and entries:
            e = entries.popleft()
            if e is None:
                lost = True  # the next entry's overflow_before
            else:
                t.on_order(e)
        elif step == "halt":
            is_open = not is_open
            lost = lost and not is_open  # the operator confirms with the reopening
        elif step == "kill":
            t.pause()
            host(is_open)
            while commands:
                to_core()
            core.disarm(0xFF)
            packet(killed=True)
            while entries:
                if (e := entries.popleft()) is not None:
                    t.on_order(e)
            t.reconciled()
            assert t.exposure.held == 0 and t.exposure.spent == sent  # the taker knows exactly what left
            t.resume()
        host(is_open and not lost)
        most_held = max(most_held, t.exposure.held)
        assert sent <= 1000, f"seed {seed}: {sent} shares sent"
        assert t.exposure.held + t.exposure.spent <= 1000
    return sent, most_held


def test_closed_loop_never_passes_the_limit():
    runs = [closed_loop(seed) for seed in range(300)]
    assert max(sent for sent, _ in runs) > 900  # the limit is reached for real
    assert max(held for _, held in runs) >= 300  # several arm commands under way at once

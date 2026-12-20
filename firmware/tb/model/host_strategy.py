"""Golden model of the host strategies (audit/24 §2.4-2.7, §2.11 N1-N7, §2.14 S2-a..e). Pure Python.

Written from the plan's rules, not from the C++ code. Not model/strategy.py, which is the core's rule engine
(strategy_engine): ThresholdTaker here programs and arms one of those rules, Imbalance sends mailbox orders.
Everything is an integer, so the C++ side gives the same decisions bit for bit.

Per ring entry the caller goes in this order: the trading state (its loss flag first, then its message), the
gateway's order events, the book, the strategies (ThresholdTaker.update() after any change, Imbalance.on_top() when
the entry changed the top of its locate's book).

Exposure (§2.5): the exchange's answers do not reach the host, so an order that left counts as filled whole, and
buys and sells never net. Per strategy and side: hold() before the order can exist, then spend() what left (the
rest is free again) or release(). held + spent never passes the limit.

TradingState (§2.6, N3, N4, N7), of one locate and its symbol: open only when all of this holds, else closed, the
first that fails given as the reason:
- nothing was lost since the day's Start of Messages (S 'O') or confirm_open(): a GAP entry (but for the messages
  before the day's S 'O', the book's S4-c rule), an entry with overflow_before, a ring restart, or a MALFORMED S, R,
  H or h of any locate (S2-c) may hide a halt or the close;
- the day's Stock Directory (R) gave this locate this symbol (locates are assigned anew every day). One R that names
  another symbol keeps it closed for the day;
- the market hours are on: S 'Q' came, and no 'M', 'E' or 'C' after it;
- the last Stock Trading Action (H) is 'T'; none yet counts as halted (specification 1.2.2);
- no Operational Halt (h) of Nasdaq (market code 'Q') is on; it and H never lift each other (1.2.8).
confirm_open() is the operator's word, from another source, that the market and the symbol are open (S2-d): it clears
the loss and both halts and turns the hours on, but does not replace R.

Run state, both strategies (S2-e): a reject of INVALID, LOCATE, QTY or NOTIONAL is a configuration error and stops the
strategy for good; KILL, TX_OFF or BUDGET pauses it until resume(); RATE, TX_BUSY, RING_FULL and a Lost order let it
go on. pause() is also the owner's, whenever it closes the order path. The first stop's reason is kept.

Imbalance (§2.4), at a change of the best level of its locate, while running, the state open and the book neither
unreliable nor partial: with b and a the shares of the best bid and ask,
- no signal, and nothing remembered changes, when a side is empty, bid >= ask, or ask - bid > max_spread;
- |b - a| * 1000 < exit * (b + a) makes both directions ready again;
- (b - a) * 1000 >= enter * (b + a) is a buy signal at the best ask, the mirror a sell signal at the best bid; not
  when that price is above OUCH's PRICE_LIMIT_MAX (N2);
- a signal counts only if its direction is ready; it then uses the direction up and makes the other one ready, whether
  or not an order leaves (S2-b: one crossing, at most one try). It is dropped, and counted, while an order is pending,
  with no room left, or when the mailbox takes none, in this order;
- the order: IOC, min(qty, shares of the level it takes, room).

ThresholdTaker (§2.7): one rule of the core buys sell orders (A, F) at or below the threshold, at their price, IOC,
min(shares, qty). The rule disarms itself when it fires. A rule never sends more orders than the arm commands it got,
but one that fired before a disarm still sends, so every arm command holds qty of its own (S2-a) and every entry of the
rule settles one hold. It is armed while running and the state is open, if qty fits the room; closing disarms it. A hold
whose entry never comes (the rule had not fired, or its reject was lost) stays until reconciled(); after a reset it
counts as spent.
"""

from collections import Counter
from collections.abc import Callable
from dataclasses import dataclass, field
from enum import IntEnum

from model.book import Book, Side, _serial_le
from model.itch import Event, ItchClass
from model.order import PRICE_LIMIT_MAX, QTY_LIMIT, Source
from model.risk import Reason
from model.strategy import N_RULES, ActionSide, PriceMode, PriceOp, QtyMode, Rule

IOC = ord("3")
STATE_TYPES = b"SRHh"
CONFIG_ERRORS = (Reason.INVALID, Reason.LOCATE, Reason.QTY, Reason.NOTIONAL)
PATH_CLOSED = (Reason.KILL, Reason.TX_OFF, Reason.BUDGET)
U32 = (1 << 32) - 1


class Fate(IntEnum):
    """hft::OrderFate."""

    SENT = 0
    REJECTED = 1
    LOST = 2
    UNRESOLVED = 3


@dataclass(frozen=True)
class OrderEvent:
    """What a strategy reads of hft::OrderEvent."""

    fate: Fate
    source: Source
    rule: int = 0
    order_id: int = 0
    reason: Reason = Reason.NONE
    qty: int = 0


@dataclass(frozen=True)
class HostOrder:
    """hft::HostOrder."""

    side: int
    qty: int
    price: int
    locate: int
    stock: bytes
    tif: int = IOC


@dataclass
class Exposure:
    limit: int
    held: int = 0
    spent: int = 0

    def room(self) -> int:
        return self.limit - self.held - self.spent

    def hold(self, n: int) -> None:
        assert 0 < n <= self.room(), (n, self)
        self.held += n

    def release(self, n: int) -> None:
        assert 0 <= n <= self.held, (n, self)
        self.held -= n

    def spend(self, held: int, used: int) -> None:
        """An order that held `held` left with `used` of it."""
        assert 0 <= used <= held, (held, used)
        self.release(held)
        self.spent += used


# ---- the trading state ----------------------------------------------------------------------------------------------


class Closed(IntEnum):
    """Why the state is closed: the first of these that holds."""

    OPEN = 0
    LOSS = 1
    NOT_LISTED = 2  # no R of this locate yet
    WRONG_SYMBOL = 3
    HOURS = 4
    HALTED = 5
    OP_HALTED = 6


class TradingState:
    def __init__(self, locate: int, stock: bytes) -> None:
        if not 0 < locate < 1 << 16 or len(stock) != 8:
            raise ValueError(f"locate {locate}, stock {stock!r}")
        self.locate, self.stock = locate, stock
        self.day_seq: int | None = None
        self._new_day()

    def _new_day(self) -> None:
        self.lost = False
        self.listed: bool | None = None
        self.hours = False
        self.trading = False
        self.op_halted = False

    def closed(self) -> Closed:
        if self.lost:
            return Closed.LOSS
        if self.listed is None:
            return Closed.NOT_LISTED
        if not self.listed:
            return Closed.WRONG_SYMBOL
        if not self.hours:
            return Closed.HOURS
        if not self.trading:
            return Closed.HALTED
        return Closed.OP_HALTED if self.op_halted else Closed.OPEN

    def is_open(self) -> bool:
        return self.closed() == Closed.OPEN

    def on_loss(self) -> None:
        """An entry with overflow_before (before the entry itself), or a ring restart."""
        self.lost = True

    def on_gap(self, first_seq: int) -> None:
        """A GAP entry; first_seq: the packet's first message."""
        if self.day_seq is None or not _serial_le(first_seq, self.day_seq):
            self.lost = True

    def on_message(self, seq: int, ev: Event) -> None:
        if ev.cls == ItchClass.MALFORMED and ev.type in STATE_TYPES:
            self.lost = True
        if ev.cls != ItchClass.ADMIN:
            return
        if ev.type == ord("S"):
            code = chr(ev.raw[11])
            if code == "O":
                self._new_day()
                self.day_seq = seq
            elif code in "QMEC":
                self.hours = code == "Q"
        elif ev.locate != self.locate:
            return
        elif ev.type == ord("R"):
            self.listed = ev.raw[11:19] == self.stock and self.listed is not False
        elif ev.type == ord("H"):
            self.trading = ev.raw[19] == ord("T")
        elif ev.type == ord("h") and ev.raw[19] == ord("Q"):
            self.op_halted = ev.raw[20] != ord("T")

    def confirm_open(self) -> None:
        self.lost = self.op_halted = False
        self.hours = self.trading = True


# ---- the run state --------------------------------------------------------------------------------------------------


class Run(IntEnum):
    RUNNING = 0
    PAUSED = 1
    STOPPED = 2


class RunState:
    def __init__(self) -> None:
        self.run = Run.RUNNING
        self.stopped_by = Reason.NONE

    def _rejected(self, reason: Reason) -> None:
        if reason in CONFIG_ERRORS and self.run != Run.STOPPED:
            self.run, self.stopped_by = Run.STOPPED, reason
        elif reason in PATH_CLOSED:
            self._pause()

    def _pause(self) -> None:
        if self.run == Run.RUNNING:
            self.run = Run.PAUSED

    def _resume(self) -> None:
        if self.run == Run.PAUSED:
            self.run = Run.RUNNING


# ---- the book strategy ----------------------------------------------------------------------------------------------


@dataclass(frozen=True)
class ImbalanceConfig:
    locate: int
    stock: bytes
    qty: int  # the most shares of one order
    enter: int  # thousandths of |b - a| / (b + a)
    exit: int
    max_spread: int  # Price(4)
    max_buy: int = 0  # shares
    inventory: int = 0  # shares held at the start: the most it may sell (B3: the core only marks long sales)

    def __post_init__(self) -> None:
        ok = (
            0 < self.locate < 1 << 16
            and len(self.stock) == 8
            and 0 < self.qty < QTY_LIMIT
            and 0 <= self.exit < self.enter <= 1000
            and 0 < self.max_spread <= U32
            and self.max_buy >= 0
            and self.inventory >= 0
        )
        if not ok:
            raise ValueError(str(self))


class Drop(IntEnum):
    """Why a signal gave no order."""

    PENDING = 0
    NO_ROOM = 1
    MAILBOX = 2


class Imbalance(RunState):
    def __init__(self, cfg: ImbalanceConfig) -> None:
        super().__init__()
        self.cfg = cfg
        self.exposure = {Side.BID: Exposure(cfg.max_buy), Side.ASK: Exposure(cfg.inventory)}  # BID: what it bought
        self.ready = {Side.BID: True, Side.ASK: True}
        self.pending: tuple[int, Side, int] | None = None  # order id, direction, shares
        self.drops: Counter[Drop] = Counter()

    def pause(self) -> None:
        self._pause()

    def resume(self) -> None:
        self._resume()

    def signal(self, book: Book) -> Side | None:
        """The direction of a signal now (BID: buy), ready or not; makes both ready below the exit."""
        bid, ask = book.best(self.cfg.locate, Side.BID), book.best(self.cfg.locate, Side.ASK)
        if bid is None or ask is None or bid.price >= ask.price or ask.price - bid.price > self.cfg.max_spread:
            return None
        lean, total = (bid.shares - ask.shares) * 1000, bid.shares + ask.shares
        if abs(lean) < self.cfg.exit * total:
            self.ready = {Side.BID: True, Side.ASK: True}
        if lean >= self.cfg.enter * total and ask.price <= PRICE_LIMIT_MAX:
            return Side.BID
        if -lean >= self.cfg.enter * total and bid.price <= PRICE_LIMIT_MAX:
            return Side.ASK
        return None

    def on_top(self, book: Book, is_open: bool, send: Callable[[HostOrder], int | None]) -> None:
        """send: the gateway's, the OrderId or None when it takes no order now."""
        if self.run != Run.RUNNING or not is_open or book.unreliable is not None or book.partial:
            return
        way = self.signal(book)
        if way is None or not self.ready[way]:
            return
        self.ready = {way: False, Side(1 - way): True}
        if self.pending is not None:
            self.drops[Drop.PENDING] += 1
            return
        level = book.best(self.cfg.locate, Side(1 - way))
        assert level is not None
        qty = min(self.cfg.qty, level.shares, self.exposure[way].room())
        if qty == 0:
            self.drops[Drop.NO_ROOM] += 1
            return
        order_id = send(HostOrder(b"BS"[way], qty, level.price, self.cfg.locate, self.cfg.stock))
        if order_id is None:
            self.drops[Drop.MAILBOX] += 1
            return
        self.exposure[way].hold(qty)
        self.pending = (order_id, way, qty)

    def on_order(self, o: OrderEvent) -> None:
        if o.source != Source.HOST or self.pending is None or o.order_id != self.pending[0]:
            return  # another strategy's
        _, way, qty = self.pending
        self.pending = None
        if o.fate in (Fate.SENT, Fate.UNRESOLVED):
            self.exposure[way].spend(qty, qty)
        else:
            self.exposure[way].release(qty)
        if o.fate == Fate.REJECTED:
            self._rejected(o.reason)


# ---- the hardware rule's strategy -----------------------------------------------------------------------------------


@dataclass(frozen=True)
class TakerConfig:
    locate: int
    stock: bytes
    slot: int  # the rule
    threshold: int  # Price(4): buys at or below it
    min_shares: int
    qty: int
    max_buy: int  # shares

    def __post_init__(self) -> None:
        ok = (
            0 < self.locate < 1 << 16
            and len(self.stock) == 8
            and 0 <= self.slot < N_RULES
            and 0 < self.threshold <= PRICE_LIMIT_MAX
            and 0 <= self.min_shares <= U32
            and 0 < self.qty < QTY_LIMIT
            and self.max_buy >= 0
        )
        if not ok:
            raise ValueError(str(self))

    def rule(self) -> Rule:
        """Committed after Driver::load() (N5): never in the Config, whose rules a first load arms."""
        return Rule(
            enable=True,
            msg_mask=0b011,  # A, F
            locate=self.locate,
            side_match=0b10,  # S
            price_op=PriceOp.LE,
            price_threshold=self.threshold,
            min_shares=self.min_shares,
            action_side=ActionSide.BUY,
            qty_mode=QtyMode.MIN,
            qty=self.qty,
            price_mode=PriceMode.EVENT,
            tif=IOC,
        )


class Command(IntEnum):
    """To the rule's slot: RULE_ARM or RULE_DISARM."""

    ARM = 0
    DISARM = 1


@dataclass
class ThresholdTaker(RunState):
    cfg: TakerConfig
    exposure: Exposure = field(init=False)
    holds: int = 0  # arm commands whose order entry has not come
    armed: bool = False  # armed, and no entry of the rule since
    live: bool = False  # the core may still have the rule armed

    def __post_init__(self) -> None:
        super().__init__()
        self.exposure = Exposure(self.cfg.max_buy)

    def update(self, is_open: bool) -> Command | None:
        """The command the rule needs now, if any."""
        if self.run == Run.RUNNING and is_open:
            if self.armed or self.exposure.room() < self.cfg.qty:
                return None
            self.exposure.hold(self.cfg.qty)
            self.holds += 1
            self.armed = self.live = True
            return Command.ARM
        self.armed = False
        if not self.live:
            return None
        self.live = False
        return Command.DISARM

    def on_order(self, o: OrderEvent) -> None:
        """Then update()."""
        if o.source != Source.RULE or o.rule != self.cfg.slot:
            return
        if self.holds == 0 or (o.fate == Fate.SENT and not 0 < o.qty <= self.cfg.qty):
            raise ValueError(f"an order the rule could not send: {o}, {self.holds} holds")
        self.holds -= 1
        self.armed = False
        if self.holds == 0:
            self.live = False  # every arm command is used up
        if o.fate == Fate.SENT:
            self.exposure.spend(self.cfg.qty, o.qty)
        else:
            self.exposure.release(self.cfg.qty)
            self._rejected(o.reason)

    def pause(self) -> None:
        """Then update(). A kill disarms the rule in the core by itself: the owner pauses with it."""
        self._pause()

    def resume(self) -> None:
        self._resume()

    def reconciled(self) -> None:
        """After OrderGateway::reconcile_end(): killed, and every order entry read, so no order is under way."""
        if self.run == Run.RUNNING or self.live:
            raise ValueError("reconciled() while the rule may be armed")
        self.exposure.release(self.holds * self.cfg.qty)
        self.holds = 0

    def after_reset(self) -> None:
        """The reset disarmed the rule and may have erased entries: what is held may have been sent."""
        self.exposure.spend(self.holds * self.cfg.qty, self.holds * self.cfg.qty)
        self.holds = 0
        self.armed = self.live = False
        self._pause()

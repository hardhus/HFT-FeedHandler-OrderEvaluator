"""Closed-loop scripts of the strategies' replay test (audit/24 S6): ReplayDevice plays the core, hft::apps::Loop is the
host. The core's side comes from its models (the receive chain, model/strategy.py's rules, model/risk.py, model/order.py's
TX, model/ring.py), the host's from model/host_loop.py; each reacts to the other: an arm command or a mailbox order the
host model gives changes what the core's models do next, and their entries go back to the host. ReplayDevice takes exactly
the host's register accesses, in order, so a missing, extra or late one fails. Read by
software/tests/replay/loop_replay_test.cpp.

Scripts (a ring of 16 entries; LOC with a taker and an imbalance strategy, LOC2 with an imbalance strategy):
- day: each rule of the loop by hand, see day();
- reset: an order only the reconcile settles, then orders under way when the core is reset;
- random_<n>: random messages, halts, losses, rejects, kills and reconciles; the first 8 with A and D alone, the others
  with every order type and now and then an execution or a cancel of more than is left;
- fatal_<part>: an entry the core never writes, for each part that finds one.
After a reconcile the strategies' spent shares must be exactly what the TX model sent (settled()).

Format: replay_vectors.py's, and lines the device skips that the test plays in file order:
  loop <levels> <orders> <prefix>              the book's capacities, the gateway's ClOrdID prefix (ASCII in hex)
  symbol <locate> <stock>                      then its strategies:
  taker <slot> <threshold> <min_shares> <qty> <max_buy>
  imbalance <qty> <enter> <exit> <max_spread> <max_buy> <inventory>
  host start, host stop, host resume, host confirm <symbol>, host reconcile_end, host after_reset
                                               Loop's calls; host budget <n>: Driver::add_budget
  host reconcile_begin <index>                 its result
  host poll <n>                                step() until it took n entries
  host fatal <code> <addr> <value>             the next entry gives this error, kept; code: its name
  expect_state <symbol> <closed>               after the action before it; and
  expect_taker <symbol> <run> <stopped_by> <holds> <held> <spent>
  expect_imbalance <symbol> <run> <stopped_by> <ready to buy> <to sell> <held, spent of the buys> <of the sells>
                   <pending> <drops: pending order> <no room> <gateway>
  expect_log <entries taken> <record>          the log records of the action before it, all of them, in order (the kinds
                                               are model/host_loop.py's; and command <name> <value>, failed <name> <error>
                                               <addr> <value>, error <error> <addr> <value>):
    fate <fate> <source> <rule> <id> <reason> <qty>    noorder: not taken, <error> <addr> <value> for <id>
    order <locate> <side> <qty> <price> <id>
Usage: python firmware/tb/common/loop_vectors.py <out dir>   writes <out dir>/<script>.vec (firmware/tb on PYTHONPATH)
"""

import random
import sys
from collections import Counter
from collections.abc import Callable
from dataclasses import dataclass, field, replace
from pathlib import Path

from model import desc_gen
from model.book import Book, Side
from model.desc_gen import FLAG_OVERFLOW_BEFORE, Kind
from model.host_loop import HostLoop, HostSymbol
from model.host_strategy import (
    Command,
    Drop,
    Fate,
    HostOrder,
    Imbalance,
    ImbalanceConfig,
    OrderEvent,
    TakerConfig,
    ThresholdTaker,
    TradingState,
)
from model.itch import ItchClass, encode
from model.order import OrderReq, Sent, Source
from model.ring import RingOrder, RingPacket, expect_entries
from model.risk import Limits, Reason
from model.strategy import Strategy

from common import itch_vectors
from common.cfg_vectors import OrderPath
from common.csr_env import COMMANDS, RISK_CTRL, TX_STATUS, TX_USERREF, LimCfg, MboxOrder, RuleCfg
from common.driver_vectors import FEED, NET, TX, addr, load_lines, model_rule
from common.order_vectors import DONE_IDX, EPOCH, MBOX_SPACE, PREFIX, USERREF, Scenario, clordid
from common.replay_vectors import LOC, RING_IOVA, RING_LOG2

LOC2 = 6
STOCKS = {LOC: b"AAPL    ", LOC2: b"MSFT    "}
LEVELS, ORDERS = 6, 64
BID, ASK = 10_100, 10_200
CHEAP = 10_000  # the taker's threshold
TAKER = TakerConfig(LOC, STOCKS[LOC], slot=3, threshold=CHEAP, min_shares=10, qty=100, max_buy=900)
IMBALANCE = ImbalanceConfig(LOC, STOCKS[LOC], qty=80, enter=800, exit=200, max_spread=200, max_buy=400, inventory=300)
IMBALANCE2 = replace(IMBALANCE, locate=LOC2, stock=STOCKS[LOC2], qty=50, max_buy=120, inventory=0)
LIMITS = LimCfg(max_qty=500, max_notional=200_000_000, refill=1, period=100, burst=10)
SLOW = replace(LIMITS, period=1500, burst=2)  # RATE rejects
PACKET_CYCLES = 100
ADDS_AND_DELETES, N_RANDOM, STEPS = 8, 12, 500  # random days: the first ones with A and D alone, all of them


def words(*values: int) -> str:
    return " ".join(f"{int(v):x}" for v in values)


# ---- messages ---------------------------------------------------------------------------------------------------------


def add(ref: int, side: str, shares: int, price: int, loc: int = LOC) -> bytes:
    return encode("A", locate=loc, order_ref=ref, side=side, shares=shares, stock=STOCKS[loc], price=price)


def delete(ref: int, loc: int = LOC) -> bytes:
    return encode("D", locate=loc, order_ref=ref)


def system(code: str) -> bytes:
    return encode("S", event_code=code)


def listing(loc: int) -> bytes:
    return encode("R", locate=loc, stock=STOCKS[loc])


def action(state: str, loc: int = LOC) -> bytes:
    return encode("H", locate=loc, stock=STOCKS[loc], trading_state=state)


def op_halt(act: str, loc: int = LOC) -> bytes:
    return encode("h", locate=loc, stock=STOCKS[loc], market_code="Q", halt_action=act)


# ---- both sides -------------------------------------------------------------------------------------------------------


@dataclass
class World(Scenario):
    """order_vectors.Scenario's core side (risk, TX, the register steps), with the core's rules and the host model."""

    limits: LimCfg = LIMITS
    start_budget: int = 100
    engine: Strategy = field(default_factory=Strategy)
    pending: set[int] = field(default_factory=set)  # host orders whose fate the gateway does not know
    left: Counter = field(default_factory=Counter)  # shares the TX model sent, by (locate or rule, side)
    ref: int = 0  # the last order reference
    committed: int = 0  # rules RULE_STATUS shows without an error
    names: set[str] = field(default_factory=set)  # what happened, for the selftest
    fates: Counter = field(default_factory=Counter)
    records: list[str] = field(default_factory=list)  # the log, not written yet
    kinds: Counter = field(default_factory=Counter)  # what was logged, for the selftest
    given: dict[int, HostOrder] = field(default_factory=dict)  # every order the mailbox took
    types: Counter[str] = field(default_factory=Counter)  # random days: changes of the feed's orders, by type

    def __post_init__(self) -> None:
        order = OrderPath(self.limits, TX, USERREF, self.start_budget, frozenset(STOCKS), {})
        self.lines += load_lines(RING_IOVA, NET, set(STOCKS), RING_LOG2, FEED, order)[:-1]
        lim = self.limits
        self.risk.commit(Limits(lim.max_qty, lim.max_notional, lim.refill, lim.period, lim.burst), 0)
        self.risk.budget_add(self.start_budget)
        for loc in STOCKS:
            self.risk.allow.set(loc)
            self.feed.bitmap.set(loc)
        self.risk.controls(self.tx, tx_en=True)
        self.risk.controls(self.tx, kill=False)
        self.symbols = [
            HostSymbol(TradingState(LOC, STOCKS[LOC]), ThresholdTaker(TAKER), Imbalance(IMBALANCE)),
            HostSymbol(TradingState(LOC2, STOCKS[LOC2]), None, Imbalance(IMBALANCE2)),
        ]
        self.book = Book(set(STOCKS), LEVELS, ORDERS)
        self.loop = HostLoop(self.book, self.symbols, self.command, self.mailbox, self.log)
        self.lines.append(f"loop {LEVELS:x} {ORDERS:x} {PREFIX.hex()}")
        for s in self.symbols:
            self.lines.append(f"symbol {s.state.locate:x} {s.state.stock.hex()}")
            if s.taker:
                c = s.taker.cfg
                self.lines.append(f"taker {words(c.slot, c.threshold, c.min_shares, c.qty, c.max_buy)}")
            if s.imbalance:
                i = s.imbalance.cfg
                fields = words(i.qty, i.enter, i.exit, i.max_spread, i.max_buy, i.inventory)
                self.lines.append(f"imbalance {fields}")

    @property
    def taker(self) -> ThresholdTaker:
        t = self.symbols[0].taker
        assert t is not None
        return t

    def imbalance(self, i: int) -> Imbalance:
        s = self.symbols[i].imbalance
        assert s is not None
        return s

    # ---- the log ----
    def log(self, kind: str, *f) -> None:
        """One record of the host's log, at the entries taken so far."""
        if kind == "fate":
            (o,) = f
            qty = self.given[o.order_id].qty if o.source == Source.HOST else o.qty
            text = words(o.fate, o.source, o.rule, o.order_id, o.reason, qty)
        elif kind == "order":
            locate, o, oid = f
            text = words(locate, o.side, o.qty, o.price)
            kind, text = (
                ("noorder", f"{text} kMailboxFull {MBOX_SPACE:x} 0") if oid is None else ("order", f"{text} {oid:x}")
            )
        else:
            text = " ".join(x if isinstance(x, str) else f"{int(x):x}" for x in f)
        self.kinds[kind] += 1
        self.records.append(f"expect_log {self.index:x} {kind} {text}")

    def flush_log(self) -> None:
        self.lines += self.records
        self.records.clear()

    # ---- the core ----
    def decide(self, req: OrderReq, want: Reason | None = None) -> None:
        """Scenario's, with the model's own reason."""
        self.cycle += 10
        reason = self.risk.decide(req, self.cycle, self.tx)
        assert want is None or reason == want, (req, reason, want)
        if reason == Reason.NONE:
            return
        o = RingOrder(req, reason, ts=self.now(), dropped=not self.risk.last_written)
        if o.dropped:
            self.overflow = True  # on the next entry committed, of any kind
            self.names.add(f"lost {req.source.name} reject")
        else:
            self.queued.append(o)

    def packet(self, *msgs: bytes, skip: int = 0, dropped: bool = False) -> None:
        """A packet through the receive chain and the rules; skip: sequence numbers lost before it; dropped: it did not
        fit the commit FIFO (the rules saw it, the host does not)."""
        self.feed.seq += skip
        self.feed.rx(self.feed.seq, list(msgs))
        self.feed.seq += len(msgs)
        self.feed.ts += 0x100
        p = replace(self.feed.packets.pop(), sof_ts=self.feed.ts, epoch=EPOCH, dropped=dropped)
        if not self.risk.kill:
            for seq, ev in p.msgs:
                self.engine.message(ev, seq, p.sof_ts, EPOCH)
        self.queued.append(p)
        for req in self.engine.packet(True):
            self.names.add("rule fired")
            self.decide(req)
        self.cycle += PACKET_CYCLES

    def sent_entry(self, s: Sent) -> RingOrder:
        key = s.req.rule if s.req.source == Source.RULE else s.req.locate
        self.left[(s.req.source, key, chr(s.req.side))] += s.req.qty
        return super().sent_entry(s)

    def tx_all(self) -> None:
        self.tx_send(len(self.tx.queue))

    def without_credit(self, *msgs: bytes) -> None:
        """A packet whose orders find no ring credit. Set by hand: these strategies keep too few orders under way to
        use the packer's 16 credits."""
        credits, self.risk.credits = self.risk.credits, 0
        self.packet(*msgs)
        self.risk.credits = credits

    def kill_core(self) -> None:
        self.w(RISK_CTRL, 1)
        self.engine.disarm(0xFF)
        self.cancel(self.risk.set_kill(True, self.tx), Reason.KILL)

    # ---- the host's register accesses ----
    def command(self, slot: int, c: Command) -> None:
        self.names.add(c.name)
        if c == Command.ARM:
            self.w(COMMANDS["RULE_ARM"], 1 << slot)
            self.engine.arm(1 << slot)
        else:
            self.w(COMMANDS["RULE_DISARM"], 1 << slot)
            self.engine.disarm(1 << slot)

    def mailbox(self, o: HostOrder) -> int | None:
        if self.credit == 0:
            self.credit = self.spaces.pop(0) if self.spaces else 16
            self.r(MBOX_SPACE, self.credit)
            if self.credit == 0:
                self.names.add("mailbox full")
                return None
        oid, self.next_id = self.next_id, self.next_id + 1
        self.credit -= 1
        for a, d in MboxOrder(o.side, o.qty, o.price, o.locate, o.stock, o.tif, clordid(oid)).writes():
            self.w(a, d)
        self.w(addr("TX.MBOX_SEND"), 1)
        self.pending.add(oid)
        self.given[oid] = o
        self.names.add(f"order {chr(o.side)} {o.locate}")
        self.decide(OrderReq(Source.HOST, o.side, o.qty, o.price, o.locate, o.stock, o.tif, clordid=clordid(oid),
                             epoch=EPOCH))  # fmt: skip
        return oid

    # ---- the ring ----
    def gateway(self, o: RingOrder) -> list[OrderEvent]:
        """hft::OrderGateway's events of an order entry (audit/22 S4, B18)."""
        req, fate = o.req, Fate.SENT if o.reason == Reason.NONE else Fate.REJECTED
        if req.source == Source.RULE:
            return self._told([OrderEvent(fate, Source.RULE, req.rule, reason=o.reason, qty=req.qty)])
        assert req.clordid is not None
        oid = int(req.clordid[len(PREFIX) : 12].decode(), 36)
        lost = self.lose(oid) if fate == Fate.SENT else []
        self.pending.remove(oid)
        return self._told([*lost, OrderEvent(fate, Source.HOST, order_id=oid, reason=o.reason, qty=req.qty)])

    def lose(self, below: int, fate: Fate = Fate.LOST) -> list[OrderEvent]:
        out = [OrderEvent(fate, Source.HOST, order_id=j) for j in sorted(self.pending) if j < below]
        self.pending -= {o.order_id for o in out}
        return out

    def _told(self, events: list[OrderEvent]) -> list[OrderEvent]:
        self.fates.update((e.fate, e.source, e.reason) for e in events)
        return events

    def poll(self, items: int | None = None) -> None:
        """The host takes the entries of the next `items` queued items, or of all, its own orders' included."""
        at = len(self.lines)
        start = self.index
        while self.queued and items != 0:
            item = self.queued.pop(0)
            exp = expect_entries([item], self.overflow)
            self.overflow = exp.overflow_pending
            if isinstance(item, RingOrder):
                self.risk.credit_return()
            msgs = iter(item.msgs if isinstance(item, RingPacket) else ())
            for entry in exp.entries:
                self.lines.append(f"ring {entry.hex()}")
                self.index += 1
                self.take(entry, item, msgs)
            items = None if items is None else items - 1
        self.lines.insert(at, f"host poll {self.index - start:x}")
        self.state()

    def take(self, entry: bytes, item: RingPacket | RingOrder, msgs) -> None:
        f = desc_gen.decode(entry)
        kind, overflow = Kind(f["kind"]), bool(f["flags"] & FLAG_OVERFLOW_BEFORE)
        if kind in (Kind.ITCH, Kind.ITCH_RAW):
            seq, ev = next(msgs)
            assert seq == f["seq"]
            self.loop.on_entry(seq, overflow, ev=ev)
        elif kind == Kind.GAP:
            self.loop.on_entry(f["seq"], overflow, first_seq=f["first_seq"])
        else:
            assert isinstance(item, RingOrder)
            self.loop.on_entry(f["seq"], overflow, orders=self.gateway(item))

    # ---- the owner's calls ----
    def state(self) -> None:
        self.flush_log()
        for i, s in enumerate(self.symbols):
            self.lines.append(f"expect_state {i:x} {words(s.state.closed())}")
            self.names.add(s.state.closed().name)
            if (t := s.taker) is not None:
                e = t.exposure
                self.lines.append(f"expect_taker {i:x} {words(t.run, t.stopped_by, t.holds, e.held, e.spent)}")
            if (m := s.imbalance) is not None:
                b, a = m.exposure[Side.BID], m.exposure[Side.ASK]
                self.lines.append(
                    f"expect_imbalance {i:x} "
                    + words(
                        m.run,
                        m.stopped_by,
                        m.ready[Side.BID],
                        m.ready[Side.ASK],
                        b.held,
                        b.spent,
                        a.held,
                        a.spent,
                        m.pending is not None,
                        *(m.drops[d] for d in Drop),
                    )  # fmt: skip
                )

    def start(self) -> None:
        self.lines.append("host start")
        self.log("command", "start", 0)
        for s in self.symbols:
            if s.taker is None:
                continue
            c = s.taker.cfg
            rule = RuleCfg(enable=1, msg_mask=0b011, locate=c.locate, side_match=0b10, threshold=c.threshold,
                           min_shares=c.min_shares, qty_min=1, qty=c.qty, tif=ord("3"))  # fmt: skip
            assert model_rule(rule) == c.rule()
            self.w(addr("STRATEGY.RULE_SEL"), c.slot)
            for a, d in rule.writes():
                self.w(a, d)
            self.w(COMMANDS["RULE_COMMIT"], 1)
            self.committed |= 1 << c.slot
            self.r(addr("STRATEGY.RULE_STATUS"), 0xFF & ~self.committed)
            self.engine.commit(c.slot, c.rule())
        self.state()

    def stop(self) -> None:
        self.lines.append("host stop")
        self.log("command", "stop", 0)
        self.kill_core()
        self.loop.pause()
        self.state()

    def resume(self) -> None:
        self.lines.append("host resume")
        self.log("command", "resume", 0)
        self.w(RISK_CTRL, 0)
        self.r(RISK_CTRL, 0)
        self.risk.set_kill(False, self.tx)
        self.loop.resume()
        self.state()

    def budget(self, n: int) -> None:
        super().budget(n)  # its "host budget" line

    def confirm(self, i: int) -> None:
        self.lines.append(f"host confirm {i:x}")
        self.log("command", "confirm_open", i)
        self.loop.confirm_open(i)
        self.state()

    def reconcile(self) -> None:
        """Loop::reconcile_begin() (the gateway's steps as order_vectors.py's, without its waits), the ring read to the
        index, Loop::reconcile_end(); nothing the strategies count may differ from what left."""
        at = len(self.lines)
        self.log("command", "reconcile_begin", 0)
        self.loop.pause()
        self.kill_core()
        ref = self.tx.user_ref_next
        self.r(TX_USERREF, ref)
        self.w(COMMANDS["USERREF"], ref)
        self.r(TX_STATUS, 1)
        assert self.tx.write_user_ref_next(ref)
        overflow, total = self.overflow, self.index
        for item in self.queued:
            exp = expect_entries([item], overflow)
            overflow, total = exp.overflow_pending, total + len(exp.entries)
        self.snapshot_lines(self.counters(total, 0))
        self.live(total)
        self.r(DONE_IDX, total)
        self.lines.insert(at, f"host reconcile_begin {total:x}")
        self.flush_log()
        self.poll()
        assert self.index == total, "no order can be sent while the core is killed"
        self.lines.append("host reconcile_end")
        self.log("command", "reconcile_end", 0)
        self.loop.reconciled(self._told(self.lose(self.next_id)))
        self.state()
        self.settled()

    def settled(self) -> None:
        t = self.taker
        assert (t.holds, t.exposure.held, t.exposure.spent) == (0, 0, self.left[(Source.RULE, t.cfg.slot, "B")])
        for s in self.symbols:
            for side, name in ((Side.BID, "B"), (Side.ASK, "S")):
                assert s.imbalance is not None
                e = s.imbalance.exposure[side]
                assert (e.held, e.spent) == (0, self.left[(Source.HOST, s.state.locate, name)])

    def within_limits(self) -> None:
        """What left, not what the strategies think."""
        assert self.left[(Source.RULE, TAKER.slot, "B")] <= TAKER.max_buy
        for cfg in (IMBALANCE, IMBALANCE2):
            assert self.left[(Source.HOST, cfg.locate, "B")] <= cfg.max_buy
            assert self.left[(Source.HOST, cfg.locate, "S")] <= cfg.inventory

    def after_reset(self) -> None:
        """The core is reset: what it had not written to the ring is gone."""
        assert not self.queued, "the host read the ring to its end"
        self.lines.append("host after_reset")
        self.log("command", "after_reset", 0)
        self.loop.after_reset(self._told(self.lose(self.next_id, Fate.UNRESOLVED)))
        self.state()

    def fatal(
        self,
        entry: bytes,
        code: str,
        value: int,
        at: int | None = None,
        taken: bool = True,
        before: Callable[[], None] = lambda: None,
    ) -> None:
        """An entry the core never writes; taken: the ring took it, so a part after it found the error."""
        at = self.index if at is None else at
        self.lines.append(f"host fatal {code} {at:x} {value:x}")
        self.lines.append(f"ring {entry.hex()}")
        self.index += taken
        before()  # what the parts before the one that found the error did
        self.log("error", code, at, value)
        self.kill_core()
        self.loop.pause()
        self.log("command", "resume", 0)  # the test tries it
        self.log("failed", "resume", code, at, value)
        self.state()

    # ---- shorthands ----
    def new_ref(self) -> int:
        self.ref += 1
        return self.ref

    def open_day(self) -> None:
        self.packet(system("O"), *map(listing, STOCKS), *(action("T", loc) for loc in STOCKS), system("Q"))

    def cheap(self, *shares: int) -> None:
        """Offers the taker's rule takes, gone again in the next packet."""
        refs = [self.new_ref() for _ in shares]
        self.packet(*(add(r, "S", n, CHEAP - 100) for r, n in zip(refs, shares, strict=True)))
        self.packet(*map(delete, refs))

    def tops(self, bid: int, ask: int, loc: int = LOC) -> None:
        """The two best levels of loc as these sizes, in one packet; the last message makes the signal, if any."""
        for r in self.best.get(loc, ()):
            self.packet(delete(r, loc))
        b, a = self.new_ref(), self.new_ref()
        self.best[loc] = (b, a)
        self.packet(add(b, "B", bid, BID, loc), add(a, "S", ask, ASK, loc))

    best: dict[int, tuple[int, int]] = field(default_factory=dict)


# ---- the scripts ------------------------------------------------------------------------------------------------------


def done(w: World) -> World:
    assert not w.records, "every action ends with its log records written"
    w.within_limits()
    w.lines.append("end")
    return w


def day() -> World:
    w = World(spaces=[0, 2])
    w.start()
    # Nothing is armed and nothing sent before the market opens.
    w.packet(system("O"), *map(listing, STOCKS), *(action("T", loc) for loc in STOCKS))
    w.cheap(50)
    w.tops(900, 100)
    w.poll()
    w.packet(system("Q"))
    w.poll()
    assert w.taker.armed and not w.left and not w.pending
    # The rule fires once per arm command, and is armed again after each ORDER_SENT.
    w.cheap(60, 70)
    w.tx_all()
    w.poll()
    w.cheap(40)
    w.tx_all()
    w.poll()
    assert w.left[(Source.RULE, 3, "B")] == 100 and w.taker.armed
    # A host order: the mailbox full first (the signal is used up), then sent; the other symbol's too.
    w.tops(500, 500)
    w.tops(900, 100)
    w.poll()
    w.tops(100, 900)
    w.tops(900, 70, LOC2)
    w.poll()
    assert w.imbalance(0).drops[Drop.MAILBOX] == 1 and len(w.pending) == 2
    w.tops(900, 100)  # dropped: an order is pending
    w.poll()
    w.tx_all()
    w.poll()
    # A halt while the rule's order is under way (S2-a): the rule fired before the disarm reaches the core, the host
    # arms again after the halt before it knows, and both orders leave.
    w.cheap(100)
    w.packet(action("H"))
    w.poll(2)
    w.poll()
    w.packet(action("T"))
    w.poll()
    assert w.taker.holds == 2, "the first order's entry has not come"
    w.cheap(100)
    w.tx_all()
    w.poll()
    assert w.left[(Source.RULE, 3, "B")] == 300
    w.packet(op_halt("H"))
    w.cheap(30)  # fires: the host has not read the halt
    w.poll()
    w.cheap(30)  # does not
    w.packet(op_halt("T"))
    w.tx_all()
    w.poll()
    # The rule's reject is lost: closed until the operator confirms, the hold kept until the reconcile.
    ref, holds = w.new_ref(), w.taker.holds
    w.without_credit(add(ref, "S", 50, CHEAP))
    w.packet(delete(ref))
    w.poll()
    assert w.symbols[0].state.lost and w.taker.holds == holds
    w.confirm(0)
    assert w.taker.holds == holds + 1
    w.confirm(1)
    w.reconcile()
    w.resume()
    # A new day makes the book whole again; a host reject is lost, another symbol's ORDER_SENT tells (B18).
    w.open_day()
    w.best.clear()
    w.tops(500, 500)
    w.poll()
    credits, w.risk.credits = w.risk.credits, 0
    w.tops(900, 100)
    w.poll()
    w.risk.credits = credits
    return day_two(w)


def day_two(w: World) -> World:
    assert len(w.pending) == 1 and w.overflow, "a host order whose reject is lost, the flag not out yet"
    w.open_day()  # takes the flag; the new day clears the loss
    w.best.clear()
    w.tops(500, 500, LOC2)  # ready again
    w.tops(900, 50, LOC2)
    w.tx_all()
    w.poll()
    w.tx_all()
    w.poll()
    assert not w.pending and (Fate.LOST, Source.HOST, Reason.NONE) in w.fates
    # The owner stops with an order in the TX queue (cancelled: KILL), then goes on.
    w.cheap(20)
    w.poll()
    w.stop()
    w.poll()
    w.cheap(20)  # nothing: killed
    w.poll()
    w.resume()
    # The budget runs out: a BUDGET reject pauses the taker alone; the owner adds some and goes on.
    w.risk.budget = 0
    w.cheap(20)
    w.poll()
    assert w.taker.run == 1 and w.imbalance(0).run == 0
    w.budget(50)
    w.resume()
    # A side of the book full: the book is marked and its strategy silent, the taker goes on.
    w.packet(*(add(w.new_ref(), "B", 1, BID - 100 * i) for i in range(1, LEVELS + 2)))
    w.tops(900, 10)
    w.poll()
    assert w.book.unreliable is not None
    w.cheap(10)
    w.tx_all()
    w.poll()
    assert w.taker.armed
    # A gap, a packet the commit FIFO dropped (the rule fired on it), a MALFORMED halt message: each a loss.
    w.packet(add(w.new_ref(), "B", 1, 100), skip=2)
    w.poll()
    w.confirm(0)
    w.packet(add(w.new_ref(), "S", 15, CHEAP), dropped=True)
    w.tx_all()
    w.poll()
    w.confirm(0)
    w.packet(action("H", LOC2) + b"\0")
    w.poll()
    w.confirm(1)
    w.confirm(0)
    w.packet(system("M"))
    w.poll()
    w.reconcile()
    return done(w)


def reset() -> World:
    w = World()
    w.start()
    w.open_day()
    w.tops(500, 500)
    w.poll()
    # A host order whose RING_FULL reject is lost: only the reconcile tells (LOST), and its shares are free again.
    credits, w.risk.credits = w.risk.credits, 0
    w.tops(900, 100)
    w.poll()
    w.risk.credits = credits
    assert len(w.pending) == 1 and w.imbalance(0).exposure[0].held == 80 and w.overflow
    w.reconcile()
    assert (Fate.LOST, Source.HOST, Reason.NONE) in w.fates
    w.resume()
    # The orders under way when the core is reset.
    w.open_day()  # takes the loss flag, makes the book whole
    w.best.clear()
    w.tops(500, 500)
    w.poll()
    w.tops(900, 100)
    w.poll()
    w.packet(add(w.new_ref(), "S", 50, CHEAP))
    w.poll()
    assert w.pending and w.taker.holds == 2 and len(w.tx.queue) == 2  # the disarm at the loss keeps its hold
    w.after_reset()
    return done(w)


def random_day(seed: int) -> World:
    rng = random.Random(seed)
    w = World(limits=rng.choice((LIMITS, SLOW)), spaces=[rng.choice((0, 1, 2, 5)) for _ in range(20)])
    live: dict[int, tuple[int, str, int]] = {}  # references the feed holds: locate, side, shares
    w.start()
    w.open_day()
    w.poll()

    def price_of(side: str) -> int:
        bid, ask = rng.choice((BID, BID, BID - 100)), rng.choice((ASK, ASK, ASK, ASK, CHEAP, ASK + 100))
        return bid if side == "B" else ask

    def change(ref: int) -> bytes:
        """D, E, C, X or U of an order the feed holds."""
        loc, side, shares = live.pop(ref)
        typ = "D" if seed < ADDS_AND_DELETES else rng.choice("DDECXU")
        w.types[typ] += 1
        if typ == "D":
            return delete(ref, loc)
        if typ == "U":
            new, n = w.new_ref(), rng.choice((5, 20, 100, 600))
            live[new] = (loc, side, n)
            return encode("U", locate=loc, orig_ref=ref, new_ref=new, shares=n, price=price_of(side))
        if rng.random() < 0.04:  # more than are left: the book is unreliable until the next day
            w.types["bad"] += 1
            n = shares + 1
        else:
            n = shares if rng.random() < 0.4 else rng.randint(1, shares)
        if n < shares:
            live[ref] = (loc, side, shares - n)
            w.types["partial"] += 1
        if typ == "X":
            return encode("X", locate=loc, order_ref=ref, cancelled_shares=n)
        more = {"printable": "Y", "exec_price": price_of(side)} if typ == "C" else {}
        return encode(typ, locate=loc, order_ref=ref, executed_shares=n, match=w.ref, **more)

    def message() -> bytes:
        loc = rng.choice((LOC, LOC, LOC2))
        kind = rng.random()
        if kind < 0.30 and live:
            return change(rng.choice(list(live)))
        if kind < 0.95:
            ref, side = w.new_ref(), rng.choice("BS")
            price, shares = price_of(side), rng.choice((5, 20, 100, 600))
            live[ref] = (loc, side, shares)
            return add(ref, side, shares, price, loc)
        return rng.choice((action("H", loc), action("T", loc), op_halt("H", loc), op_halt("T", loc), system("Q")))

    ops = {"packet": 50, "poll": 25, "some": 15, "tx": 18, "reopen": 5, "confirm": 5, "resume": 5, "stop": 1, "new_day": 8,
           "gap": 0.7, "dropped": 0.7, "credit": 1, "budget": 1, "reconcile": 1}  # fmt: skip
    for _ in range(STEPS):
        op = rng.choices(list(ops), list(ops.values()))[0]
        if op in ("packet", "gap", "dropped", "credit"):
            msgs = [message() for _ in range(rng.randint(1, 4))]
            if op == "credit":
                w.without_credit(*msgs)
            else:
                w.packet(*msgs, skip=3 * (op == "gap"), dropped=op == "dropped")
        elif op == "poll":
            w.poll()
        elif op == "some":
            w.poll(rng.randint(1, 3))
        elif op == "tx" and w.tx.queue:
            w.tx_send(rng.randint(1, len(w.tx.queue)))
        elif op == "reopen":
            w.packet(*(m for loc in STOCKS for m in (action("T", loc), op_halt("T", loc))))
        elif op == "confirm":
            w.confirm(rng.randrange(2))
        elif op == "resume":
            w.resume()
        elif op == "stop":
            w.stop()
        elif op == "new_day":
            live.clear()
            w.open_day()
        elif op == "budget":
            w.risk.budget = 0  # spent elsewhere
            w.packet(message())
            w.budget(40)
        elif op == "reconcile":
            w.reconcile()
            w.resume()
        w.within_limits()
    w.reconcile()
    return done(w)


def fatal(part: str) -> World:
    w = World()
    w.start()
    w.open_day()
    w.poll()
    assert w.taker.armed
    order = {"side": ord("B"), "tif": ord("3"), "locate": LOC, "price": CHEAP, "stock": STOCKS[LOC], "user_ref": 9}
    if part == "ring":
        broken = itch_vectors.with_byte(desc_gen.encode(Kind.EOS), 20, 0)  # no such kind
        w.fatal(broken, "kRingKind", 0, taken=False)
    elif part == "state":
        state = w.symbols[0].state  # the first one looked at

        def loss() -> None:
            state.on_loss()
            w.log("state", state.locate, state.closed())

        w.fatal(itch_vectors.raw("S", ItchClass.ADMIN, 13), "kItchEntry", 2 << 16 | 2 << 8 | ord("S"), before=loss)
    elif part == "gateway":
        entry = desc_gen.encode(Kind.ORDER_SENT, source=2, qty=50, clordid=b"ZZ0000000000  ", **order)
        w.fatal(entry, "kUnknownOrder", 0xFFFF_FFFF)
    elif part == "taker":
        entry = desc_gen.encode(Kind.ORDER_SENT, source=1, rule=3, qty=101, clordid=b"HW3 000000009 ", **order)
        order_event = OrderEvent(Fate.SENT, Source.RULE, 3, qty=101)
        w.fatal(entry, "kStrategyOrder", 101, at=3, before=lambda: w.log("fate", order_event))
    else:
        assert part == "book"
        entry = desc_gen.encode(Kind.ITCH, itch_class=int(ItchClass.ADMIN), msg_type=ord("A"), locate=LOC)
        w.fatal(entry, "kItchEntry", 1 << 16 | 2 << 8 | ord("A"))
    return done(w)


FATAL = ("ring", "state", "gateway", "taker", "book")


def scripts() -> dict[str, World]:
    return {
        "day": day(),
        "reset": reset(),
        **{f"random_{n}": random_day(n) for n in range(N_RANDOM)},
        **{f"fatal_{part}": fatal(part) for part in FATAL},
    }


def write(out: Path) -> None:
    out.mkdir(parents=True, exist_ok=True)
    for name, w in scripts().items():
        text = "# generated by firmware/tb/common/loop_vectors.py; do not edit\n" + "\n".join(w.lines) + "\n"
        (out / f"{name}.vec").write_text(text, encoding="utf-8")


if __name__ == "__main__":
    write(Path(sys.argv[1]))

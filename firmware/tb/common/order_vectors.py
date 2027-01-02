"""Vectors of the order gateway's replay test (audit/22 S5, question 7; audit/26 S3): ReplayDevice scripts in which the host
loads the core (driver_vectors.load_lines), sends orders through hft::OrderGateway, moves kill, tx_en and the budget
through hft::Driver, consumes the ring and settles the rest with reconcile. Every decision, entry and counter comes
from the models (model/risk.py, model/order.py, model/ring.py, feed_chain.py); C++ plays the script and compares, it
holds no second golden. Read by software/tests/replay/order_replay_test.cpp.

rules, the script by hand (a ring of 16 entries, so it wraps; one rule, hardware orders between the host's):
- host orders rejected for every reason (risk_check's decision) and accepted; KILL and TX_OFF also as cancels of
  orders queued for TX (a kill rise, a tx_en fall), for host and hardware orders;
- fates in another order than the sends: rejects before the earlier orders' ORDER_SENT;
- two decision rejects lost (no ring credit: TX stalled, the packer's queue full): the first one becomes Lost at the
  ORDER_SENT of a host order sent after it (B18), the second at reconcile (no host order after it);
- MBOX_SPACE answers 0 once (the send fails with kMailboxFull and is tried again), then a few, then 16;
- reconcile with a cancel still draining (the probe ignored once, RING_ORDER_QUEUED 1 then 0, RING_WRITTEN one
  behind), then a snapshot at a quiet moment for the counter identities (B10).

random_<n>: thousands of orders, good and bad, at random (Stream, MOODS): TX stalls until the credits and then the
gateway's 64 slots run out, kill and tx_en held for a while, a budget and tokens that run out, packets lost, the host
behind the ring, reconcile at any moment with orders sent before its end. Every decision is the model's own;
test_order_vectors.py asks for every reason and every way to settle.

Format: replay_vectors.py's, and lines the device skips that the test plays in file order:
  host open <prefix>                           OrderGateway::create with this ClOrdID prefix (ASCII in hex)
  host send <side> <qty> <price> <locate> <stock> <tif> <id|full|table <id>>
                                               send(); the OrderId it returns, kMailboxFull, or kOrderTableFull
                                               with the pending order that has the slot
  host kill <0|1>, host tx_en <0|1>, host budget <n>
                                               Driver::set_kill, set_tx_en, add_budget
  host poll <n>                                take n more ring entries, each through on_entry()
  host reconcile_begin <index>                 its result; then host poll up to it, then
  host reconcile_early <index>                 reconcile_end() before the ring is read to it: kNotCaughtUp
  host reconcile_end                           reconcile_end() at the consumer's index
  host snapshot <n>                            Driver::snapshot(), for the counter identities; n: hardware orders'
                                               rejects lost so far
  expect_order <at> <fate> <source> <rule> <id> <user_ref> <reason> <lost_by> <ts> <cfg_epoch> <side> <qty> <price>
               <locate> <stock> <tif>
                                               the events in order; at: the ring index of the entry that gave
                                               it, ffffffff for reconcile_end; fate 0 Sent, 1 Rejected, 2 Lost;
                                               lost_by 0 none, 1 a later send, 2 reconcile
  expect_gateway <budget_spent> <max_user_ref> <pending>       at this place in the file
Snapshot registers the test does not use read 0.
Usage: python firmware/tb/common/order_vectors.py <out dir>   writes <out dir>/<script>.vec (firmware/tb on PYTHONPATH)
"""

import random
import sys
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path

from model.csr import addr
from model.order import OrderReq, Sent, Source, TxConfig, TxPort
from model.ring import RingOrder, RingPacket, expect_entries
from model.risk import Limits, Reason, Risk

from common.cfg_vectors import OrderPath
from common.csr_env import (
    COMMANDS,
    REASONS,
    RISK_CTRL,
    SINGLE,
    SNAP_NAMES,
    STATS_CTRL,
    STATS_SEQ,
    TX_CTRL,
    TX_STATUS,
    TX_USERREF,
    LimCfg,
    MboxOrder,
)
from common.driver_vectors import FEED, LIVE, NET, RULE, TX, load_lines, snap_addr
from common.replay_vectors import LOC, RING_IOVA, RING_LOG2
from common.ring_vectors import STOCK, Feed, hw_order

PREFIX = b"C3"
DIGITS = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
EPOCH = 1  # cfg_epoch after the load (FEED_COMMIT)
LIMITS = LimCfg(
    max_qty=500, max_notional=200_000_000, refill=0, period=0, burst=20
)  # no refill: 40 takes the last token
BUDGET = 5
USERREF = 1
NOT_ALLOWED = 6  # a locate outside LOCATE_ALLOW
MBOX_SPACE = addr("TX.MBOX_SPACE")
DONE_IDX = addr("RING.RING_DONE_IDX")
USERREF_IGNORED = 1 << 2  # TX_STATUS.userref_ignored; cfg_valid is bit 0
SENT, REJECTED, LOST = 0, 1, 2
LATER_SEND, RECONCILE = 1, 2
AT_RECONCILE = 0xFFFF_FFFF
RULE_N = 3  # the loaded rule's slot: its hardware orders carry it


def clordid(n: int) -> bytes:
    """The gateway's ClOrdID of OrderId n: the prefix, 10 base-36 digits, spaces."""
    digits = ""
    for _ in range(10):
        n, d = divmod(n, 36)
        digits = DIGITS[d] + digits
    return (PREFIX + digits.encode()).ljust(14)


@dataclass
class Host:
    """A host order as sent: its OrderId and request."""

    id: int
    req: OrderReq


@dataclass
class Scenario:
    lines: list[str] = field(default_factory=list)
    expect: list[str] = field(default_factory=list)
    risk: Risk = field(default_factory=Risk)
    tx: TxPort = field(default_factory=lambda: TxPort(TxConfig(TX.template, TX.display, TX.capacity, TX.ise,
                                                                TX.cross_type), USERREF))  # fmt: skip
    feed: Feed = field(default_factory=Feed)
    spaces: list[int] = field(default_factory=list)  # MBOX_SPACE's answers, in turn
    credit: int = 0  # the gateway's: sends before it reads MBOX_SPACE again
    next_id: int = 0
    hosts: dict[int, Host] = field(default_factory=dict)  # by the ClOrdID's OrderId, pending
    queued: list[RingPacket | RingOrder] = field(default_factory=list)  # in the packer, not committed yet
    overflow: bool = False  # a drop whose flag has not gone out
    index: int = 0  # entries committed (the ring index of the next one)
    lost: list[int] = field(default_factory=list)  # OrderIds whose reject was dropped, not given as Lost yet
    ts: int = 0x10_0000
    stats_seq: int = 0x40
    sent_host: int = 0
    sent_hw: int = 0
    cycle: int = 0
    # the gateway's view, for expect_gateway
    spent: int = 0
    max_user_ref: int = 0
    reasons_host: set[Reason] = field(default_factory=set)  # every decision reject of a host order
    cancels: set[tuple[Source, Reason]] = field(default_factory=set)

    # ---- the device's steps ----
    def w(self, a: int, d: int) -> None:
        self.lines.append(f"csr_w {a:x} {d & 0xFFFF_FFFF:x}")

    def r(self, a: int, d: int) -> None:
        self.lines.append(f"csr_r {a:x} {d:x}")

    def now(self) -> int:
        self.ts += 0x40
        return self.ts

    # ---- the host's actions ----
    def send(self, side: int, qty: int, price: int, locate: int = LOC, tif: int = ord("0"),
             want: Reason | None = Reason.NONE) -> Host | None:  # fmt: skip
        """The gateway's send and the core's decision (want: the reason the model must give; None: the mailbox is
        full and nothing is sent)."""
        fields = f"{side:x} {qty:x} {price:x} {locate:x} {STOCK.hex()} {tif:x}"
        if self.credit == 0:
            space = self.spaces.pop(0)
            if space == 0:
                assert want is None
                self.lines.append(f"host send {fields} full")
                self.r(MBOX_SPACE, 0)
                return None
            self.lines.append(f"host send {fields} {self.next_id:x}")
            self.r(MBOX_SPACE, space)
            self.credit = space
        else:
            self.lines.append(f"host send {fields} {self.next_id:x}")
        assert want is not None
        h = Host(self.next_id, OrderReq(Source.HOST, side, qty, price, locate, STOCK, tif,
                                        clordid=clordid(self.next_id), epoch=EPOCH))  # fmt: skip
        m = MboxOrder(side, qty, price, locate, STOCK, tif, h.req.clordid or b"")
        for a, d in m.writes():
            self.w(a, d)
        self.w(addr("TX.MBOX_SEND"), 1)
        self.credit -= 1
        self.next_id += 1
        self.hosts[h.id] = h
        self.decide(h.req, want)
        return h

    def decide(self, req: OrderReq, want: Reason) -> None:
        self.cycle += 10
        reason = self.risk.decide(req, self.cycle, self.tx)
        assert reason == want, (req, reason, want)
        if reason == Reason.NONE:
            return
        if req.source == Source.HOST:
            self.reasons_host.add(reason)
        o = RingOrder(req, reason, ts=self.now(), dropped=not self.risk.last_written)
        if o.dropped:
            self.commit_drop(req)
        else:
            self.queued.append(o)

    def commit_drop(self, req: OrderReq) -> None:
        self.overflow = True
        if req.source == Source.HOST:
            assert req.clordid is not None
            self.lost.append(int(req.clordid[2:12].decode(), 36))

    def packet(self, hw: Reason | None = None) -> None:
        """A packet of the subscribed locate; hw: its rule fires, with the decision the model must give."""
        p = self.feed.packet(2, EPOCH)
        self.queued.append(p)
        if hw is not None:
            self.decide(hw_order(RULE_N, p), hw)

    def tx_send(self, n: int = 1) -> None:
        """The MAC takes n orders from the TX queue: their ORDER_SENT."""
        for _ in range(n):
            s = self.tx.send()
            assert s is not None
            self.queued.append(self.sent_entry(s))

    def sent_entry(self, s: Sent) -> RingOrder:
        if s.req.source == Source.HOST:
            self.sent_host += 1
        else:
            self.sent_hw += 1
        return RingOrder(s.req, user_ref=s.user_ref, ts=self.now())

    def cancel(self, out: list[OrderReq], reason: Reason) -> None:
        for req in out:
            self.cancels.add((req.source, reason))
            self.queued.append(RingOrder(req, reason, ts=self.now(), cancel=True))

    def kill(self, on: bool) -> None:
        self.lines.append(f"host kill {int(on)}")
        self.w(RISK_CTRL, int(on))
        if not on:
            self.r(RISK_CTRL, 0)  # Driver::set_kill(false) waits until the core has the write
        self.cancel(self.risk.set_kill(on, self.tx), Reason.KILL)

    def tx_en(self, on: bool) -> None:
        self.lines.append(f"host tx_en {int(on)}")
        self.w(TX_CTRL, int(on))
        self.cancel(self.risk.set_tx_en(on, self.tx), Reason.TX_OFF)

    def budget(self, n: int) -> None:
        self.lines.append(f"host budget {n:x}")
        self.w(COMMANDS["BUDGET_ADD"], n)
        self.risk.budget_add(n)

    # ---- the ring ----
    def commit(self, items: int | None = None) -> int:
        """The packer moves the next `items` queued items to the ring, or all, in order; the gateway's events of each.
        Returns the number of entries."""
        start = self.index
        moved, self.queued = self.queued[:items], [] if items is None else self.queued[items:]
        for item in moved:
            exp = expect_entries([item], self.overflow)
            self.overflow = exp.overflow_pending
            if isinstance(item, RingOrder):
                self.risk.credit_return()
                self.gateway_event(item, self.index)
            self.lines += [f"ring {e.hex()}" for e in exp.entries]
            self.index += len(exp.entries)
        return self.index - start

    def poll(self, items: int | None = None) -> None:
        n = self.commit(items)
        self.lines.append(f"host poll {n:x}")

    def gateway_event(self, o: RingOrder, at: int) -> None:
        req = o.req
        common = f"{req.side:x} {req.qty:x} {req.price % (1 << 32):x} {req.locate:x} {req.stock.hex()} {req.tif:x}"
        if req.source == Source.HOST:
            assert req.clordid is not None
            oid = int(req.clordid[2:12].decode(), 36)
            if o.reason == Reason.NONE:
                for j in sorted(x for x in self.lost if x < oid):  # B18
                    self.lost_event(j, at, LATER_SEND)
            self.hosts.pop(oid)
        else:
            oid = 0
        if o.reason == Reason.NONE:
            self.spent += 1
            self.max_user_ref = max(self.max_user_ref, o.user_ref)
            self.expect.append(f"expect_order {at:x} {SENT:x} {int(req.source):x} {req.rule:x} {oid:x} "
                               f"{o.user_ref:x} 0 0 {o.ts:x} {req.epoch:x} {common}")  # fmt: skip
            return
        self.spent += o.reason in (Reason.KILL, Reason.TX_OFF)
        self.expect.append(f"expect_order {at:x} {REJECTED:x} {int(req.source):x} {req.rule:x} {oid:x} 0 "
                           f"{int(o.reason):x} 0 {o.ts:x} {req.epoch:x} {common}")  # fmt: skip

    def lost_event(self, j: int, at: int, by: int) -> None:
        req = self.hosts.pop(j).req
        self.lost.remove(j)
        self.expect.append(f"expect_order {at:x} {LOST:x} {int(Source.HOST):x} 0 {j:x} 0 0 {by:x} 0 0 "
                           f"{req.side:x} {req.qty:x} {req.price:x} {req.locate:x} {req.stock.hex()} {req.tif:x}")  # fmt: skip

    # ---- reconcile and the counters ----
    def snapshot_lines(self, values: dict[str, int]) -> None:
        self.r(STATS_SEQ, self.stats_seq)
        self.w(STATS_CTRL, 1)
        self.stats_seq += 1
        self.r(STATS_SEQ, self.stats_seq)
        for n in sorted(SNAP_NAMES, key=snap_addr):
            v = values.get(n, 0)
            if n in SINGLE:
                self.r(addr(n), v)
            else:
                self.r(addr(f"{n}.LO"), v & 0xFFFF_FFFF)
                self.r(addr(f"{n}.HI"), v >> 32)

    def counters(self, committed: int, queued: int) -> dict[str, int]:
        v = {f"RISK.RISK_REJECT_{r}": self.risk.rejects[Reason[r]] for r in REASONS}
        v |= {"RISK.ORDERS_SENT_HOST": self.sent_host, "RISK.ORDERS_SENT_HW": self.sent_hw,
              "RING.RING_DROP_ORDERS": self.risk.ring_drops, "RING.RING_COMMIT_ENTRIES": committed,
              "RING.RING_ORDER_QUEUED": queued, "STRATEGY.RULE_ARMED": 1, "RISK.BUDGET": self.risk.budget}  # fmt: skip
        return v

    def live(self, written: int) -> None:
        for name, value in zip(LIVE, (written, 0, 0), strict=True):
            lo, hi = addr(f"{name}.LO"), addr(f"{name}.HI")
            self.r(hi, value >> 32)
            self.r(lo, value & 0xFFFF_FFFF)
            self.r(hi, value >> 32)

    def reconcile(self) -> None:
        """kill (a cancel still in the core), the probe ignored once, a snapshot with the cancel still queued, one
        with nothing queued, RING_WRITTEN one behind, RING_DONE_IDX; then the cancel's entry, the end."""
        assert len(self.tx.queue) == 1 and not self.queued, "one order to cancel, the ring committed"
        before = self.index
        self.lines.append(f"host reconcile_begin {before + 1:x}")
        self.w(RISK_CTRL, 1)
        self.cancel(self.risk.set_kill(True, self.tx), Reason.KILL)
        ref = self.tx.user_ref_next
        self.r(TX_USERREF, ref)
        self.w(COMMANDS["USERREF"], ref)
        self.r(TX_STATUS, 1 | USERREF_IGNORED)  # the cancel still in risk_check's queue
        self.r(TX_USERREF, ref)
        self.w(COMMANDS["USERREF"], ref)
        self.r(TX_STATUS, 1)
        assert self.tx.write_user_ref_next(ref)
        self.snapshot_lines(self.counters(before, 1))
        total = before + 1
        sent_host, sent_hw = self.sent_host, self.sent_hw
        self.snapshot_lines(self.counters(total, 0))
        assert (sent_host, sent_hw) == (self.sent_host, self.sent_hw)
        self.live(total - 1)
        self.live(total)
        self.r(DONE_IDX, total)
        n = self.commit()
        assert self.index == total
        self.lines.append(f"host poll {n:x}")
        self.lines.append("host reconcile_end")
        for j in sorted(self.lost):
            self.lost_event(j, AT_RECONCILE, RECONCILE)


def start(s: Scenario, limits: LimCfg) -> None:
    """The load, and the core after it: limits, budget, LOCATE_ALLOW, tx_en, then kill released."""
    order = OrderPath(limits, TX, USERREF, BUDGET, frozenset({LOC}), {RULE_N: RULE})
    s.lines += load_lines(RING_IOVA, NET, {LOC}, RING_LOG2, FEED, order)[:-1]  # without its end
    s.risk.commit(Limits(limits.max_qty, limits.max_notional, limits.refill, limits.period, limits.burst), 0)
    s.risk.budget_add(BUDGET)
    s.risk.allow.set(LOC)
    s.risk.controls(s.tx, tx_en=True)
    s.risk.controls(s.tx, kill=False)
    s.feed.bitmap.set(LOC)
    s.lines.append(f"host open {PREFIX.hex()}")


def scenario() -> Scenario:
    s = Scenario(spaces=[0, 5] + [16] * 64)
    start(s, LIMITS)
    b, sl, p = ord("B"), ord("S"), 1_000_000

    # 1. Decisions of every kind; the rejects reach the ring before the earlier orders' ORDER_SENT.
    s.send(b, 100, p, want=None)  # MBOX_SPACE 0: kMailboxFull, nothing sent
    s.send(b, 100, p)  # 0 (MBOX_SPACE 5)
    s.send(b, 100, p, locate=NOT_ALLOWED, want=Reason.LOCATE)  # 1
    s.send(sl, 600, p, want=Reason.QTY)  # 2
    s.send(sl, 100, p, tif=ord("3"))  # 3
    s.packet(hw=Reason.NONE)
    s.send(b, 300, p, want=Reason.NOTIONAL)  # 4
    s.send(b, 0, p, want=Reason.INVALID)  # 5 (MBOX_SPACE 16)
    s.poll()
    s.tx_send(3)  # 0, 3, the hardware order
    s.poll()
    # 2. The budget runs out (5: three spent above), then more.
    s.send(b, 100, p)  # 6
    s.send(sl, 100, p)  # 7
    s.send(b, 100, p, want=Reason.BUDGET)  # 8
    s.budget(100)
    s.tx_send(2)
    s.poll()
    # 3. Kill: queued orders cancelled (host and hardware), then decisions rejected.
    s.send(b, 100, p)  # 9
    s.send(b, 100, p)  # 10
    s.packet(hw=Reason.NONE)
    s.kill(True)
    s.send(b, 100, p, want=Reason.KILL)  # 11
    s.packet(hw=Reason.KILL)
    s.kill(False)
    s.poll()
    # 4. tx_en: the same with TX_OFF.
    s.send(sl, 100, p)  # 12
    s.tx_en(False)
    s.send(sl, 100, p, want=Reason.TX_OFF)  # 13
    s.packet(hw=Reason.TX_OFF)
    s.tx_en(True)
    s.poll()
    # 5. TX stalls with 2 orders, 14 rejects wait in the packer: no credit left, 30's reject is dropped.
    s.send(b, 100, p)  # 14
    s.send(b, 100, p)  # 15
    for _ in range(14):
        s.send(b, 100, p, locate=NOT_ALLOWED, want=Reason.LOCATE)  # 16..29
    s.send(b, 100, p, want=Reason.RING_FULL)  # 30: lost
    s.packet()
    s.poll()  # the overflow flag on 16's reject
    s.tx_send(2)  # 14 and 15 were sent before 30: it stays pending
    s.poll()
    # 6. A full TX queue; the ORDER_SENT of 31, sent after 30, makes 30 Lost (B18).
    for _ in range(8):
        s.send(sl, 100, p)  # 31..38
    s.send(sl, 100, p, want=Reason.TX_BUSY)  # 39
    s.poll()
    s.tx_send(8)
    s.poll()
    # 7. The last token, then RATE; TX stalls with 41.
    s.send(b, 100, p)  # 40
    s.send(b, 100, p, want=Reason.RATE)  # 41
    s.poll()
    # 8. 15 rejects wait in the packer and 40 holds the last credit: 57's reject (RATE) is dropped. No host order
    # after it: only reconcile tells.
    for _ in range(15):
        s.send(b, 100, p, locate=NOT_ALLOWED, want=Reason.LOCATE)  # 42..56
    s.send(b, 100, p, want=Reason.RATE)  # 57: lost
    s.poll()
    assert s.lost == [57]
    # 9. reconcile: 40 cancelled (KILL), 57 Lost; then the counters at a quiet moment.
    s.reconcile()
    s.lines.append("host snapshot 0")
    s.snapshot_lines(s.counters(s.index, 0))
    assert not s.hosts and not s.lost
    s.expect.append(f"expect_gateway {s.spent:x} {s.max_user_ref:x} {len(s.hosts):x}")
    s.lines += [*s.expect, "end"]
    return s


# ---- random streams ------------------------------------------------------------------------------------------

PENDING_SLOTS = 64  # hft::kPendingSlots: an order without a fate keeps its slot (OrderId mod 64)
N_RANDOM, STEPS = 4, 5000
STREAM_LIMITS = (LimCfg(500, 200_000_000, 1, 20, 20), LimCfg(500, 200_000_000, 1, 60, 3))  # the second: many RATE
# What the host and the core do in each mood, by weight.
MOODS = {
    "calm": {"good": 40, "bad": 8, "tx": 25, "packet": 8, "poll": 15, "some": 10},
    "stalled": {"good": 20, "bad": 25, "tx": 1, "packet": 3, "some": 2},  # no credits, then no slots
    "killed": {"good": 20, "bad": 2, "packet": 5, "poll": 5, "some": 5},
    "tx_off": {"good": 20, "bad": 2, "packet": 5, "poll": 5, "some": 5},
}


@dataclass
class Stream(Scenario):
    """A host that sends at random and a core whose every decision is the model's own."""

    rng: random.Random = field(default_factory=random.Random)
    seen: Counter[str] = field(default_factory=Counter)  # what happened, for the selftest
    hw_lost: int = 0  # rejects of hardware orders that found no credit
    most_pending: int = 0

    def decide(self, req: OrderReq, want: Reason | None = None) -> None:
        self.cycle += 10
        reason = self.risk.decide(req, self.cycle, self.tx)
        self.seen[f"{req.source.name} {reason.name}"] += 1
        if reason == Reason.NONE:
            return
        if self.risk.last_written:
            self.queued.append(RingOrder(req, reason, ts=self.now()))
        else:
            self.commit_drop(req)
            self.hw_lost += req.source == Source.RULE
            self.seen[f"{req.source.name} lost"] += 1

    def order(self, good: bool) -> None:
        rng = self.rng
        side, qty, price, locate, tif = rng.choice(b"BS"), rng.randint(1, 200), rng.randint(1, 1_000_000), LOC, b"035E"
        if not good:
            match rng.randrange(7):
                case 0:
                    locate = NOT_ALLOWED
                case 1:
                    qty = rng.choice((501, 999_999))
                case 2:
                    qty, price = 500, rng.choice((400_001, 1_999_999_900))
                case 3:
                    qty = rng.choice((0, 1_000_000, 0xFFFF_FFFF))
                case 4:
                    price = rng.choice((0, 1_999_999_901, 0xFFFF_FFFF))
                case 5:
                    side = ord("T")
                case _:
                    tif = b"6"
        if (old := self.next_id - PENDING_SLOTS) in self.hosts:
            self.lines.append(f"host send {side:x} {qty:x} {price:x} {locate:x} {STOCK.hex()} {tif[0]:x} table {old:x}")
            self.seen["table full"] += 1
            return
        if self.credit == 0:
            self.spaces = [rng.choice((0, 1, 2, 5, 9, 16))]
        full = self.credit == 0 and self.spaces == [0]
        self.seen["mailbox full"] += full
        self.send(side, qty, price, locate, rng.choice(tif), want=None if full else Reason.NONE)
        self.most_pending = max(self.most_pending, len(self.hosts))

    def step(self, op: str) -> None:
        rng = self.rng
        self.cycle += rng.choice((0, 0, 0, 100))
        if op in ("good", "bad"):
            self.order(op == "good")
        elif op == "tx" and self.tx.queue:
            self.tx_send(rng.randint(1, len(self.tx.queue)))
        elif op == "packet":
            p = self.feed.packet(rng.randint(1, 3), EPOCH, skip=rng.choice((0, 0, 0, 2)), dropped=rng.random() < 0.1)
            self.queued.append(p)
            if rng.random() < 0.7:
                self.decide(hw_order(rng.randrange(8), p))
        elif op == "poll":
            self.poll()
        elif op == "some":  # the host is behind
            self.poll(rng.randint(1, 4))

    def poll(self, items: int | None = None) -> None:
        before = len(self.expect)
        super().poll(items)
        lost = sum(int(x.split()[2], 16) == LOST for x in self.expect[before:])
        self.seen["lost by a later send"] += lost
        self.gateway_line()

    def gateway_line(self) -> None:
        self.lines.append(f"expect_gateway {self.spent:x} {self.max_user_ref:x} {len(self.hosts):x}")

    def settle(self) -> None:
        """reconcile at any moment: orders in the TX queue, entries in the packer; the host may send (KILL) before
        reconcile_end, which settles only the orders from before reconcile_begin."""
        rng = self.rng
        at = len(self.lines)
        self.w(RISK_CTRL, 1)
        self.cancel(self.risk.set_kill(True, self.tx), Reason.KILL)
        ref = self.tx.user_ref_next
        for status in (*([1 | USERREF_IGNORED] * rng.randrange(3)), 1):
            self.r(TX_USERREF, ref)
            self.w(COMMANDS["USERREF"], ref)
            self.r(TX_STATUS, status)
        assert self.tx.write_user_ref_next(ref)
        orders = sum(isinstance(x, RingOrder) for x in self.queued)
        overflow, total = self.overflow, self.index
        for item in self.queued:
            exp = expect_entries([item], overflow)
            overflow, total = exp.overflow_pending, total + len(exp.entries)
        for queued in sorted(rng.sample(range(1, orders + 1), min(orders, rng.randrange(3))), reverse=True):
            self.snapshot_lines(self.counters(total - queued, queued))
        self.snapshot_lines(self.counters(total, 0))
        if total > self.index and rng.random() < 0.5:
            self.live(total - 1)
        self.live(total)
        self.r(DONE_IDX, total)
        self.lines.insert(at, f"host reconcile_begin {total:x}")
        below = self.next_id
        if total > self.index and rng.random() < 0.5:
            self.lines.append(f"host reconcile_early {total:x}")
            self.seen["reconcile_end too early"] += 1
        if rng.random() < 0.5:
            for _ in range(rng.choice((1, 3, 20))):
                self.order(good=True)
        self.poll()
        assert self.index >= total
        self.lines.append("host reconcile_end")
        for j in sorted(x for x in self.lost if x < below):
            self.lost_event(j, AT_RECONCILE, RECONCILE)
            self.seen["lost by reconcile"] += 1
        self.seen["pending after reconcile_end"] += bool(self.hosts)
        assert all(j >= below for j in self.hosts), "reconcile settles every order from before it"
        self.gateway_line()
        if not self.hosts:
            self.lines.append(f"host snapshot {self.hw_lost:x}")
            self.snapshot_lines(self.counters(self.index, 0))


def random_stream(seed: int) -> Stream:
    rng = random.Random(seed)
    s = Stream(rng=rng)
    start(s, STREAM_LIMITS[seed % len(STREAM_LIMITS)])
    steps = 0
    while steps < STEPS:
        mood = rng.choice(("calm", "calm", "calm", *MOODS))
        if rng.random() < 0.7:  # else it may run out
            s.budget(rng.randint(1, 25))
        if mood == "killed":
            s.kill(True)
        elif mood == "tx_off":
            s.tx_en(False)
        ops = MOODS[mood]
        n = rng.randint(20, 120)
        for op in rng.choices(list(ops), list(ops.values()), k=n):
            s.step(op)
        steps += n
        if mood == "killed":
            s.kill(False)
        elif mood == "tx_off":
            s.tx_en(True)
        if s.next_id - PENDING_SLOTS in s.hosts:  # a host order still queued may settle it
            s.tx_send(len(s.tx.queue))
            s.poll()
        if s.next_id - PENDING_SLOTS in s.hosts or rng.random() < 0.2:
            s.settle()
            s.kill(False)
    while True:
        s.settle()
        if not s.hosts:
            break
    s.lines += [*s.expect, "end"]
    return s


def scripts() -> dict[str, Scenario]:
    return {"rules": scenario(), **{f"random_{n}": random_stream(n) for n in range(N_RANDOM)}}


def write(out: Path) -> None:
    out.mkdir(parents=True, exist_ok=True)
    for name, s in scripts().items():
        text = "# generated by firmware/tb/common/order_vectors.py; do not edit\n" + "\n".join(s.lines) + "\n"
        (out / f"{name}.vec").write_text(text, encoding="utf-8")


if __name__ == "__main__":
    write(Path(sys.argv[1]))

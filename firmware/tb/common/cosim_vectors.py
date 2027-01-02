"""Vectors of the C++ co-simulation test (audit/15 §2.7 P11, decision 6): two scenarios through HFT_Core,
with every expected value from the Python models (no second golden in C++).

smoke: the configuration (cfg lines: NET, SYMBOL, the ring, FEED with ITCH_CTRL, the order path with limits,
LOCATE_ALLOW, budget, one rule, the TX template and the next UserRefNum) loaded by the C++ driver (hft::Driver, the
software contract after reset, audit/20 S6), then a packet whose Add Order fires the rule, a packet with a bad FCS, a duplicate of the first, a packet the
disarmed rule ignores (one message filtered by SYMBOL), and two host orders through hft::OrderGateway (audit/22 S7):
one risk_check rejects (LOCATE), then one it sends. The reject goes first: host orders are decided in send order and
the packer's queue is FIFO, so its entry precedes the second order's ORDER_SENT whatever TX does (the other way round
the ring order would depend on the TX timing, B2). Every decision is the risk model's (model/risk.py), every
UserRefNum and frame the TX model's. Expected: every ring entry (ring_idx and both ctrl bytes stamped), every TX
frame, every event of the gateway (it takes every entry, from the load on), and the snapshot counters.

The order book of LOC (audit/23 S7) takes every entry in the same loop as the gateway, as a strategy's consumer does:
its events and its summary after the last entry are the book model's over the expected entries
(book_vectors.take). The order entries leave it alone. The book's rules are S5's (the model's bytes); here the live
chain feeds both consumers at once.

The hybrid part (audit/24 S8) comes last: hft::apps::Loop takes the ring from then on, over the same driver, ring,
gateway and book, with a threshold taker (rule slot 3, committed by Loop::start()) and an imbalance strategy on LOC.
A new day opens LOC and the taker arms its rule; an offer below the threshold fires it, the ORDER_SENT comes, the
taker arms it again, and a second offer fires it again: the arm command's effect in the RTL. Then a large bid makes
the imbalance strategy buy through the mailbox. The host's commands and orders are model/host_loop.py's, the rule's
firing model/strategy.py's; each packet is sent once the host has taken every entry before it (a drain), so the
ring order does not depend on how fast it is. Its entries, events and frames are checked like the others, and at
the end the trading state and both strategies (loop_vectors.py's expect_state, expect_taker, expect_imbalance).

lost (audit/26 S5): what the real core does to host orders in trouble, which the replay tests only know from the
models. The host stops reading, so the ring and the packer's FIFO fill up and order entries wait in its queue until
the ring credits run out: the next rejects are lost. Three become Lost at the ORDER_SENT of a later order, two at
OrderGateway's reconcile. In between TX stalls with one frame started and two orders queued, which a kill, then a
tx_en fall, cancels: their rejects come before the first order's ORDER_SENT.

Timestamps (sof_ts, tx_ts, reject_ts) depend on the cycle and the models do not predict them: they are 0 in the
expected entry and listed as masked fields on its line. The C++ test checks that each masked field is non-decreasing
in ring order and lies between TS_SNAPSHOT of the first and the last snapshot; every other byte must be equal. A host
order's sof_ts is 0 (no packet), so it is not masked.

Format: one command per line, fields separated by spaces, numbers in hex without 0x, '#' starts a comment.
  memory <iova> <bytes>          host memory the AXI write slave answers (the ring region); it starts with stale
                                 bytes (0x81: a first-pass entry to a reader), so the load must zero it
  cfg ...                        the configuration (common/cfg_vectors.py), read whole before the run
  load <epoch>                   hft::Driver loads it; its cfg_epoch must be <epoch> after
  host open <prefix>             hft::OrderGateway with this ClOrdID prefix (ASCII in hex); every ring entry read
                                 from then on goes through its on_entry()
  host send <side> <qty> <price> <locate> <stock> <tif> <id>
                                 send(), which must return OrderId <id>
  host kill <0|1>, host tx_en <0|1>
                                 Driver::set_kill, set_tx_en
  host reconcile_begin <index>   its result, every entry before it read; host reconcile_end: its events
  expect_order <at> ...          an event of the gateway, in order (order_vectors.py's format); its ts is the
                                 entry's masked timestamp, checked there, so it is 0 here and not compared
  expect_gateway <budget_spent> <max_user_ref> <pending>
                                 at the end, with the counter identities of audit/22 B10 against the last snapshot
  book <levels> <orders> <locate>
                                 hft::Book with these options; every ring entry read from then on goes through its
                                 on_entry() as well (after the gateway's)
  symbol ..., taker ..., imbalance ...
                                 the strategies' symbol (loop_vectors.py's format)
  host loop                      hft::apps::Loop over the driver, ring, gateway, book and the symbol, then start();
                                 from then on it takes every ring entry (its entry, order and book events are
                                 checked as before)
  expect_state ..., expect_taker ..., expect_imbalance ...
                                 the symbol's state and strategies there (loop_vectors.py's format)
  expect_event ..., expect_summary ...
                                 the book's events in order, then its summary after the last entry
                                 (book_vectors.py's format)
  csr_r <addr> <data> <mask>     AXI-Lite read, OKAY and (rdata & mask) == data
  poll <addr> <data> <mask>      csr_r repeated until it matches (a bounded number of reads)
  tx_ready <percent>             probability of m_axis_tx_tready per net cycle
  rx <frame> [bad_fcs]           one frame on s_axis_rx_* (bad_fcs: tuser on its last beat)
  idle <cycles>                  net clock cycles
  snapshot                       hft::Driver's snapshot (after load); TS_SNAPSHOT is recorded
  drain <entries> <frames>       wait until that many ring entries are in memory and frames were sent
  expect_ring <entry> [<name>@<offset>:<size> ...]
  expect_tx <frame>
  end
Usage: python firmware/tb/common/cosim_vectors.py <out dir>   writes smoke.vec and lost.vec (firmware/tb on PYTHONPATH)
"""

import sys
from collections import Counter
from dataclasses import dataclass, field, replace
from pathlib import Path

from model.book import Book, Side
from model.csr import addr
from model.desc_gen import FIELDS, Kind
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
from model.itch import Bitmap, Event, ItchClass, Outcome, encode
from model.mold import FeedState, MoldStatus
from model.net import RxReason, ip_int
from model.order import OrderReq, Source, TxConfig, TxPort, template
from model.ring import RingOrder, RingPacket, expect_entries, stamp
from model.risk import RING_CREDITS, Limits, Reason, Risk
from model.strategy import PriceMode, PriceOp, QtyMode, Rule, Strategy, make_order

from common.book_vectors import ring_messages, summary_line, take
from common.cfg_vectors import OrderPath, cfg_lines
from common.csr_env import REASONS, LimCfg, MboxOrder, NetCfg, RuleCfg, TxCfg
from common.feed_chain import EPOCH, FEED, FEED_IP, FEED_PORT, LOCAL_MAC, add_order, chain_rx, feed_frame
from common.order_vectors import AT_RECONCILE, LATER_SEND, LOST, PREFIX, RECONCILE, REJECTED, SENT, clordid

LOC, OTHER = 5, 70  # the subscribed locate (the rule's), one that is not
RING_IOVA = 0x0000_0001_0000_0000  # not 0, 4 KiB aligned (above 4 GiB: RING_BASE_HI is used)
RING_LOG2 = 6
UPDATE_EVERY = 3  # the test's host writes CONS_IDX every so many entries (smoke_test.cpp kUpdateEvery)
# Entries the path holds past a full ring: event_packer's FIFO and the one event_ring_writer keeps (core README).
PAST_RING = 256 + 1
NET = NetCfg(rx_en=1, mac=int(LOCAL_MAC.replace(":", ""), 16), ip=(ip_int(FEED_IP),) + (0,) * 7,
             port=(FEED_PORT,) + (0,) * 7, en=(1,) + (0,) * 7)  # fmt: skip
LIMITS = LimCfg(max_qty=999_999, max_notional=(1 << 64) - 1, refill=1, period=1, burst=1000)
BUDGET = 1000
RULE = RuleCfg(enable=1, msg_mask=0b001, locate=LOC, side_match=0b11, price_ge=0, threshold=0xFFFF_FFFF,
               min_shares=0, action_side=0, qty_min=0, qty=100, price_mode=0, offset=0, tif=ord("0"))  # fmt: skip
MODEL_RULE = Rule(True, RULE.msg_mask, LOC, RULE.side_match, PriceOp(RULE.price_ge), RULE.threshold, RULE.min_shares,
                  RULE.action_side, QtyMode(RULE.qty_min), RULE.qty, PriceMode(RULE.price_mode), 0, RULE.tif)  # fmt: skip
TXC = TxCfg(template(), ord("Y"), ord("P"), ord("N"), ord("N"))
TX_MODEL = TxConfig(TXC.template, TXC.display, TXC.capacity, TXC.ise, TXC.cross_type)
USERREF = 1
# The host orders, OrderId 0 and 1 (the ClOrdID is the gateway's): the first's locate is not in LOCATE_ALLOW.
REJECTED_ORDER = MboxOrder(side=ord("B"), qty=100, price=2_000_000, locate=OTHER, stock=b"MSFT    ", tif=ord("0"),
                           clordid=clordid(0))  # fmt: skip
MBOX = MboxOrder(side=ord("S"), qty=250, price=1_234_500, locate=LOC, stock=b"AAPL    ", tif=ord("3"),
                 clordid=clordid(1))  # fmt: skip
TS_FIELDS = ("sof_ts", "tx_ts", "reject_ts")
BOOK_LEVELS, BOOK_ORDERS = 4, 16  # the book of LOC (audit/23 S7)
STOCK = b"AAPL    "
TAKER = TakerConfig(LOC, STOCK, slot=3, threshold=10_000, min_shares=10, qty=100, max_buy=1000)
IMBALANCE = ImbalanceConfig(LOC, STOCK, qty=50, enter=800, exit=200, max_spread=200, max_buy=1000, inventory=0)


def core_risk() -> Risk:
    """risk_check after the load: the limits committed, the budget, LOCATE_ALLOW, tx_en, then kill released."""
    r = Risk()
    r.commit(Limits(LIMITS.max_qty, LIMITS.max_notional, LIMITS.refill, LIMITS.period, LIMITS.burst), 0)
    r.budget_add(BUDGET)
    r.allow.set(LOC)
    r.kill, r.tx_en = False, True
    return r


@dataclass
class Vectors:
    lines: list[str] = field(default_factory=list)
    bitmap: Bitmap = field(default_factory=Bitmap)
    items: list[RingPacket | RingOrder] = field(default_factory=list)  # ring entries in order
    frames: list[bytes] = field(default_factory=list)  # TX frames in order
    risk: Risk = field(default_factory=core_risk)
    tx: TxPort = field(default_factory=lambda: TxPort(TX_MODEL, USERREF))
    state: FeedState = field(default_factory=FeedState)  # moldudp64_rx's feed state in the model
    count: Counter[str] = field(default_factory=Counter)  # snapshot counters, from the models
    next_id: int = 0  # the gateway's next OrderId
    hybrid_state: list[str] = field(default_factory=list)  # the strategies at the end (expect_* lines)
    full: bool = False  # the ring and the FIFO are full: order entries wait in the packer, holding their credits
    stalled: bool = False  # TX takes nothing
    builder: RingOrder | None = None  # the order whose frame waits for TX
    settled: list[int] = field(default_factory=list)  # the items before each reconcile_end

    def rx(self, seq: int, msgs: list[bytes], bad_fcs: bool = False) -> list[tuple[int, Event]]:
        """One feed frame through the chain models (net, mold, ITCH): counters, and for an accepted packet its ring
        entries; returns its OUT messages (seq, event)."""
        f = feed_frame(seq, msgs)
        self.lines.append(f"rx {f.hex()}" + (" bad_fcs" if bad_fcs else ""))
        self.state, pkt, out = chain_rx(f, seq, bad_fcs, self.bitmap, self.state, self.count)
        if pkt is not None:
            self.items.append(pkt)
        return out

    def r(self, a: int, d: int, mask: int = 0xFFFF_FFFF) -> None:
        self.lines.append(f"csr_r {a:x} {d:x} {mask:x}")

    def decide(self, req: OrderReq) -> Reason:
        """risk_check's decision. An accepted order leaves at once, or, with TX stalled, order_tx_builder takes the
        first and the others queue. A reject with no ring credit is lost."""
        reason = self.risk.decide(req, 0, self.tx)
        if reason != Reason.NONE:
            self.reject(RingOrder(req, reason=reason, dropped=not self.risk.last_written))
        elif self.builder is None:
            sent = self.tx.send()
            assert sent is not None and sent.req is req
            self.builder = RingOrder(req, user_ref=sent.user_ref)
            self.frames.append(sent.frame)
            if not self.stalled:
                self.sent()
        return reason

    def written(self, item: RingOrder) -> None:
        """Its entry, whose credit comes back when the FIFO takes it."""
        self.items.append(item)
        if not (self.full or item.dropped):
            self.risk.credit_return()

    def reject(self, item: RingOrder) -> None:
        self.written(item)
        self.count[f"RISK.RISK_REJECT_{item.reason.name}"] += 1
        self.count["RING.RING_DROP_ORDERS"] += item.dropped

    def sent(self) -> None:
        """TX takes the waiting frame's first beat: the ORDER_SENT."""
        item, self.builder = self.builder, None
        assert item is not None
        self.written(item)
        self.count[f"RISK.ORDERS_SENT_{'HOST' if item.req.source == Source.HOST else 'HW'}"] += 1

    def host_send(self, m: MboxOrder) -> Reason:
        """send() through the gateway: OrderId next_id, its ClOrdID the gateway's."""
        assert m.clordid == clordid(self.next_id)
        self.lines.append(f"host send {m.side:x} {m.qty:x} {m.price:x} {m.locate:x} {m.stock.hex()} {m.tif:x} "
                          f"{self.next_id:x}")  # fmt: skip
        self.next_id += 1
        return self.decide(OrderReq(Source.HOST, m.side, m.qty, m.price, m.locate, m.stock, m.tif,
                                    clordid=m.clordid, epoch=EPOCH))  # fmt: skip

    def drain(self) -> None:
        """The host reads everything; the credits come back."""
        self.full = False
        self.risk.credits = RING_CREDITS
        self.lines.append(f"drain {len(expect_entries(self.items).entries):x} {len(self.frames):x}")


def masks(entry: bytes, req: OrderReq | None) -> list[str]:
    """The timestamp fields of this entry kind, except a host order's sof_ts (0, no packet)."""
    kind = Kind(entry[20])
    out = []
    for name in TS_FIELDS:
        if name not in FIELDS[kind] or (name == "sof_ts" and req is not None and req.source == Source.HOST):
            continue
        ofs, size, _ = FIELDS[kind][name]
        assert not any(entry[ofs : ofs + size]), f"{kind.name}.{name} must be 0 in the expected entry"
        out.append(f"{name}@{ofs}:{size}")
    return out


def start() -> Vectors:
    """Up to the first snapshot: the load, the gateway and the book."""
    v = Vectors()
    v.lines.append(f"memory {RING_IOVA:x} {128 << RING_LOG2:x}")
    v.lines.append("tx_ready 64")  # 100: the MAC takes every beat (the smoke test also runs with backpressure)
    # The configuration, loaded by the driver (the software contract after reset): rule 0 armed, kill released.
    v.bitmap.set(LOC)
    order = OrderPath(LIMITS, TXC, USERREF, BUDGET, frozenset({LOC}), {0: RULE})
    v.lines += cfg_lines(NET, {LOC}, RING_LOG2, FEED, order)
    v.lines.append(f"load {EPOCH:x}")
    v.lines.append(f"host open {PREFIX.hex()}")
    v.lines.append(f"book {BOOK_LEVELS:x} {BOOK_ORDERS:x} {LOC:x}")
    v.lines.append("snapshot")
    return v


def scenario() -> Vectors:
    v = start()
    # A: an admin message (raw entry) and an Add Order of LOC that fires the rule.
    msgs_a = [encode("S", timestamp=3, event_code="O"), add_order(LOC, 1)]
    out_a = v.rx(100, msgs_a)
    v.lines.append("idle 600")
    assert [ev.cls for _, ev in out_a] == [ItchClass.ADMIN, ItchClass.ORDER]
    seq_trigger, ev = out_a[1]
    hw = v.decide(make_order(0, MODEL_RULE, ev, seq_trigger, 0, EPOCH))  # one-shot: the rule is disarmed now
    assert hw == Reason.NONE
    # B: a bad FCS (MOLD_ABORT, nothing in the ring); C: A again (DUP, nothing in the ring).
    assert not v.rx(102, [add_order(LOC, 2)], bad_fcs=True)
    v.lines.append("idle 300")
    assert not v.rx(100, msgs_a)
    v.lines.append("idle 300")
    # D: an Add Order of LOC (the disarmed rule ignores it) and one of OTHER (filtered by SYMBOL).
    assert len(v.rx(102, [add_order(LOC, 3), add_order(OTHER, 4, "MSFT")])) == 1
    v.lines.append("idle 600")
    # Two host orders through the gateway: the reject first (see the top).
    assert v.host_send(REJECTED_ORDER) == Reason.LOCATE
    assert v.host_send(MBOX) == Reason.NONE
    v.drain()
    hybrid(v)
    assert not expect_entries(v.items).drop_orders
    return finish(v)


def finish(v: Vectors) -> Vectors:
    """The last drain and snapshot, then everything the file expects."""
    exp = expect_entries(v.items)
    assert not exp.drop_pkts and v.builder is None
    reqs = [None if isinstance(i, RingPacket) else i.req for i in v.items for _ in range(_n_entries(i))]
    v.lines.append(f"drain {len(exp.entries):x} {len(v.frames):x}")
    v.lines.append("snapshot")
    for idx, (entry, req) in enumerate(zip(exp.entries, reqs, strict=True)):
        v.lines.append(" ".join([f"expect_ring {stamp(entry, idx, RING_LOG2).hex()}", *masks(entry, req)]))
    for f in v.frames:
        v.lines.append(f"expect_tx {f.hex()}")
    v.lines += order_events(v.items, v.settled)
    v.lines += book_lines(v.items, exp.entries)
    v.lines += v.hybrid_state
    sent = [i for i in v.items if isinstance(i, RingOrder) and i.reason == Reason.NONE]
    # What the orders spent is what risk_check took from the budget, and a KILL or TX_OFF reject that was a decision's:
    # the gateway cannot tell it from a cancel (B17).
    closed = sum(isinstance(i, RingOrder) and i.reason in (Reason.KILL, Reason.TX_OFF) and not i.cancel
                 for i in v.items)  # fmt: skip
    v.lines.append(f"expect_gateway {BUDGET - v.risk.budget + closed:x} {max(i.user_ref for i in sent):x} 0")
    # Counters of the last snapshot, from the models; every one this scenario can move, 0s included.
    v.count["RING.RING_COMMIT_ENTRIES"] = len(exp.entries)
    names = ["STATS.RX_PKTS", *(f"STATS.DROP_{r.name}" for r in list(RxReason)[1:]),
             *(f"FEED.MOLD_{s.name}" for s in MoldStatus), *(f"ITCH.ITCH_{o.name}" for o in Outcome),
             "RISK.ORDERS_SENT_HW", "RISK.ORDERS_SENT_HOST", *(f"RISK.RISK_REJECT_{r}" for r in REASONS),
             "RING.RING_COMMIT_ENTRIES", *(["RING.RING_DROP_ORDERS"] if exp.drop_orders else [])]  # fmt: skip
    for name in names:
        v.r(addr(f"{name}.LO"), v.count[name])
        v.r(addr(f"{name}.HI"), 0)
    v.r(addr("RISK.BUDGET"), v.risk.budget)
    v.r(addr("RING.PROD_IDX"), len(exp.entries))
    v.r(addr("RING.RING_DONE_IDX"), len(exp.entries))
    v.lines.append("end")
    return v


def lost_scenario() -> Vectors:
    """The order entries the smoke test never sees (audit/26 S5; see the top)."""
    v = start()
    seq = 100

    def packet(msgs: list[bytes]) -> None:
        nonlocal seq
        assert len(v.rx(seq, msgs)) == len(msgs)
        seq += len(msgs)
        v.lines.append("idle 600")

    def fill() -> None:
        """Messages until the ring, which the host does not read, and the FIFO are full: no order entry fits."""
        n = len(expect_entries(v.items).entries)
        cons = read - read % UPDATE_EVERY
        room = (1 << RING_LOG2) + PAST_RING - (n - cons)
        while room:
            k = min(room, 60)
            packet([encode("D", locate=LOC, order_ref=7)] * k)  # no such order: the book only counts it
            room -= k
        v.full = True

    def send(want: Reason, lost: bool = False) -> None:
        """A host order; one risk_check rejects for its locate, or a good one."""
        m = REJECTED_ORDER if want == Reason.LOCATE else MBOX
        assert v.host_send(replace(m, clordid=clordid(v.next_id))) == want
        assert v.risk.last_written != lost

    def drain() -> None:
        nonlocal read
        v.drain()
        read = len(expect_entries(v.items).entries)

    def tx(on: bool) -> None:
        v.lines.append(f"tx_ready {64 if on else 0:x}")
        v.stalled = not on
        if on and v.builder is not None:
            v.sent()

    def control(name: str, on: bool) -> None:
        """Driver::set_kill or set_tx_en; the orders it cancels."""
        v.lines += ["idle 100", f"host {name} {on:x}"]
        for req in (v.risk.set_kill if name == "kill" else v.risk.set_tx_en)(on, v.tx):
            v.reject(RingOrder(req, reason=v.risk.last_cancel, cancel=True))
        v.lines.append("idle 100")

    read = 0
    packet([encode("S", timestamp=3, event_code="O")])
    # Lost, then a later send: a sent order and 15 rejects take the credits, the next three rejects have none.
    fill()
    send(Reason.NONE)
    v.lines.append("idle 100")
    for _ in range(RING_CREDITS - 1):
        send(Reason.LOCATE)
    send(Reason.LOCATE, lost=True)
    send(Reason.RING_FULL, lost=True)
    send(Reason.LOCATE, lost=True)
    drain()
    send(Reason.LOCATE)  # its entry has the flag, and does not settle them
    send(Reason.NONE)  # its ORDER_SENT does
    drain()
    # Cancels by a kill and by tx_en: of three orders the first's frame has started and waits for TX, so its
    # ORDER_SENT comes after the cancels of the two sent after it and a later order's reject.
    for name, closed in (("kill", Reason.KILL), ("tx_en", Reason.TX_OFF)):
        tx(False)
        for _ in range(3):
            send(Reason.NONE)
        control(name, name == "kill")
        send(closed)
        v.lines.append("idle 100")
        tx(True)
        v.lines.append("idle 100")
        control(name, name != "kill")
        send(Reason.NONE)
        drain()
    # Lost with no order after it: reconcile settles it. The flag waits for the next entry.
    fill()
    for _ in range(RING_CREDITS):
        send(Reason.LOCATE)
    for _ in range(2):
        send(Reason.LOCATE, lost=True)
    drain()
    v.lines += [f"host reconcile_begin {read:x}", "host reconcile_end"]
    assert not v.risk.set_kill(True, v.tx)
    v.settled.append(len(v.items))
    control("kill", False)
    send(Reason.NONE)
    return finish(v)


class Hybrid:
    """The host model of the hybrid part: it takes the ring items from where hft::apps::Loop starts."""

    def __init__(self, v: Vectors) -> None:
        self.v = v
        self.book = Book({LOC}, BOOK_LEVELS, BOOK_ORDERS)
        for item in v.items:  # what the book took before the loop (the same Book object in C++)
            if isinstance(item, RingPacket):
                for seq, ev in item.msgs:
                    self.book.on_message(seq, ev)
        self.taken = len(v.items)
        self.engine = Strategy()
        self.engine.commit(TAKER.slot, TAKER.rule())
        self.symbol = HostSymbol(TradingState(LOC, STOCK), ThresholdTaker(TAKER), Imbalance(IMBALANCE))
        self.loop = HostLoop(self.book, [self.symbol], self.command, self.send)
        self.commands: list[Command] = []

    def command(self, slot: int, c: Command) -> None:
        self.commands.append(c)
        (self.engine.arm if c == Command.ARM else self.engine.disarm)(1 << slot)

    def send(self, o: HostOrder) -> int:
        oid, v = self.v.next_id, self.v
        v.next_id += 1
        v.decide(OrderReq(Source.HOST, o.side, o.qty, o.price, o.locate, o.stock, o.tif, clordid=clordid(oid),
                          epoch=EPOCH))  # fmt: skip
        return oid

    def packet(self, seq: int, msgs: list[bytes]) -> None:
        """The packet through the chain and the rules (its orders decided at its end), then the host takes every
        item it has not, its own orders' included, and the file waits for that (drain)."""
        v = self.v
        for s, ev in v.rx(seq, msgs):
            self.engine.message(ev, s, 0, EPOCH)  # sof_ts: masked in the entry
        for req in self.engine.packet(True):
            assert v.decide(req) == Reason.NONE
        while self.taken < len(v.items):
            item = v.items[self.taken]
            self.taken += 1
            if isinstance(item, RingPacket):
                for s, ev in item.msgs:
                    self.loop.on_entry(s, ev=ev)
                continue
            req = item.req
            fate = Fate.SENT if item.reason == Reason.NONE else Fate.REJECTED
            oid = int(req.clordid[len(PREFIX) : len(PREFIX) + 10].decode(), 36) if req.source == Source.HOST else 0
            self.loop.on_entry(0, orders=[OrderEvent(fate, req.source, req.rule, oid, item.reason, req.qty)])
        v.drain()

    def state(self) -> list[str]:
        s, t, m = self.symbol.state, self.symbol.taker, self.symbol.imbalance
        assert t is not None and m is not None
        b, a = m.exposure[Side.BID], m.exposure[Side.ASK]
        nums = lambda *xs: " ".join(f"{int(x):x}" for x in xs)  # noqa: E731
        return [f"expect_state 0 {nums(s.closed())}",
                f"expect_taker 0 {nums(t.run, t.stopped_by, t.holds, t.exposure.held, t.exposure.spent)}",
                "expect_imbalance 0 " + nums(m.run, m.stopped_by, m.ready[Side.BID], m.ready[Side.ASK], b.held,
                                             b.spent, a.held, a.spent, m.pending is not None,
                                             *(m.drops[d] for d in Drop))]  # fmt: skip


def hybrid(v: Vectors) -> Hybrid:
    """The hybrid part (see the top); its expectations go at the end of the file."""
    h = Hybrid(v)
    t, i = TAKER, IMBALANCE
    v.lines += [f"symbol {LOC:x} {STOCK.hex()}",
                f"taker {t.slot:x} {t.threshold:x} {t.min_shares:x} {t.qty:x} {t.max_buy:x}",
                f"imbalance {i.qty:x} {i.enter:x} {i.exit:x} {i.max_spread:x} {i.max_buy:x} {i.inventory:x}",
                "host loop"]  # fmt: skip

    def offer(ref: int, side: str, shares: int, price: int) -> bytes:
        return encode("A", locate=LOC, order_ref=ref, side=side, shares=shares, stock=STOCK, price=price)

    hw = lambda: sum(isinstance(x, RingOrder) and x.req.source == Source.RULE for x in v.items)  # noqa: E731
    before = hw()
    # E: a new day lists and opens LOC; the taker arms its rule.
    h.packet(104, [encode("S", event_code="O"), encode("R", locate=LOC, stock=STOCK),
                   encode("H", locate=LOC, stock=STOCK, trading_state="T"), encode("S", event_code="Q")])  # fmt: skip
    assert h.commands == [Command.ARM] and h.symbol.state.is_open()
    # F, G: two offers below the threshold, each fires the rule: the second only because the taker armed it again.
    h.packet(108, [offer(20, "S", 60, 9_950)])
    assert hw() == before + 1 and h.commands == [Command.ARM] * 2
    h.packet(109, [offer(21, "S", 40, TAKER.threshold)])
    assert hw() == before + 2 and h.commands == [Command.ARM] * 3
    # H: a large bid; the imbalance strategy buys the best offer through the mailbox.
    n = v.next_id
    h.packet(110, [offer(22, "B", 900, 9_900)])
    assert v.next_id == n + 1 and h.symbol.imbalance.pending is None
    v.hybrid_state = h.state()
    return h


def book_lines(items: list[RingPacket | RingOrder], entries: list[bytes]) -> list[str]:
    """The book model over every entry (audit/23 S7, book_vectors.take): its events, then its summary after the
    last entry. The order entries give none; only a lost reject's flag marks it, and nothing fails here."""
    book = Book({LOC}, BOOK_LEVELS, BOOK_ORDERS)
    msgs = ring_messages(items)
    out = [line for idx, entry in enumerate(entries) for line in take(book, idx, entry, msgs)]
    lost = any(isinstance(i, RingOrder) and i.dropped for i in items)
    assert not msgs and (book.unreliable is not None) == lost and not any(ln.startswith("expect_error") for ln in out)
    return [*out, summary_line(len(entries) - 1, book)]


def order_events(items: list[RingPacket | RingOrder], settled: list[int]) -> list[str]:
    """The gateway's event of each order entry, at its ring index. A hardware order has no OrderId; a host order's is
    in its ClOrdID. A reject with no entry is Lost at the next ORDER_SENT of a host order sent after it, or at a
    reconcile_end (settled: the items before each)."""
    out, at = [], 0
    lost: dict[int, OrderReq] = {}

    def event(at: int, fate: int, req: OrderReq, oid: int, ref: int, reason: int, lost_by: int, epoch: int) -> None:
        out.append(f"expect_order {at:x} {fate:x} {int(req.source):x} {req.rule:x} {oid:x} {ref:x} "
                   f"{reason:x} {lost_by:x} 0 {epoch:x} {req.side:x} {req.qty:x} {req.price:x} "
                   f"{req.locate:x} {req.stock.hex()} {req.tif:x}")  # fmt: skip

    def settle(at: int, below: int | None, lost_by: int) -> None:
        for oid in [o for o in lost if below is None or o < below]:
            event(at, LOST, lost.pop(oid), oid, 0, 0, lost_by, 0)

    for n, item in enumerate(items):
        if n in settled:
            settle(AT_RECONCILE, None, RECONCILE)
        if isinstance(item, RingOrder):
            req = item.req
            oid = int(req.clordid[len(PREFIX) : len(PREFIX) + 10].decode(), 36) if req.source == Source.HOST else 0
            if item.dropped:
                lost[oid] = req
                continue
            if item.reason == Reason.NONE and req.source == Source.HOST:
                settle(at, oid, LATER_SEND)
            event(at, SENT if item.reason == Reason.NONE else REJECTED, req, oid, item.user_ref, int(item.reason), 0,
                  req.epoch)  # fmt: skip
        at += _n_entries(item)
    assert not lost
    return out


def _n_entries(item: RingPacket | RingOrder) -> int:
    if isinstance(item, RingOrder):
        return int(not item.dropped)
    return len(item.msgs) + int(bool(item.gap)) + int(item.status == MoldStatus.EOS)


def write(out: Path) -> None:
    out.mkdir(parents=True, exist_ok=True)
    for name, v in (("smoke", scenario()), ("lost", lost_scenario())):
        (out / f"{name}.vec").write_text("# generated by firmware/tb/common/cosim_vectors.py; do not edit\n"
                                         + "\n".join(v.lines) + "\n", encoding="utf-8")  # fmt: skip


if __name__ == "__main__":
    write(Path(sys.argv[1]))

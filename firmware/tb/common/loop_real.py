"""The strategies' loop on real data (audit/24 S7, §2.20): one pass over a Nasdaq range of the manifest
(itch_real.toml) writes the ring entries a core subscribed to six stocks gives, with the ORDER_SENT entries of the
host model's orders mixed in, and what the host model does on them, for software/tests/real/loop_real.cpp
(hft_loop_real), which plays them through ReplayDevice and hft::apps::Loop and compares. C++ holds no second golden.

The feed (S7-b): every message in itch_real.packets()'s packing goes through itch.expect with the ORDER class through
the symbol filter and the six locates subscribed, as FEED.class_filter does: the orders of other stocks give no entry,
every other class does. Message n (from 1) has seq n, sof_ts its packet's number (from 1), epoch 1, no flags. The
locates come from the day's Stock Directory (STOCKS by name).

The host (model/host_loop.py): one imbalance strategy per stock (S7-a, S7-d), its book on the six locates. Its order
(S7-c) gets an ORDER_SENT entry after the next DELAY entries the core writes (entries of either kind), in the order the
orders were given; those still due at the range's end come last. No reject, no fill: what was sent is spent.

Checked here (an AssertionError, exit code 1): the six stocks are in the directory, the book never unreliable and
never partial, nothing over a limit; a range without an S 'Q' gives no order and ends with every stock HOURS.

Out: <build>/itch-real/<name>.loop.vec, the script (the ring bring-up; `loop`, `symbol` and `imbalance` lines as
loop_vectors.py's; `ring_file <name>.loop.bin <count>`; then
  expect_send <entry> <side> <qty> <price> <locate> <stock> <tif> <clordid>   the host's order while it takes <entry>
  expect_loop <entry> then per symbol <closed> and the 12 fields of loop_vectors.py's expect_imbalance
                                                after every SUMMARY_EVERY entries and after the last)
and <name>.loop.bin, the entries (128 bytes each, unstamped). Written to .tmp and renamed.

Usage: python firmware/tb/common/loop_real.py <source name>   (firmware/tb on PYTHONPATH; the range fetched)
"""

import resource
import sys
import time
from collections import deque
from pathlib import Path

from model.book import Book, Side
from model.host_loop import HostLoop, HostSymbol
from model.host_strategy import (
    Closed,
    Command,
    Drop,
    Fate,
    HostOrder,
    Imbalance,
    ImbalanceConfig,
    OrderEvent,
    TradingState,
)
from model.itch import Bitmap, ItchClass, ItchConfig, expect
from model.order import OrderReq, Source
from model.ring import RingOrder, message_entry, order_entry

from common.book_real import header
from common.itch_real import BUILD, load, messages, packets, path_of
from common.order_vectors import PREFIX, clordid

STOCKS = ("AAPL", "MSFT", "AMD", "CSCO", "MU", "SPY")  # S0's proposal (audit/24 §2.12)
QTY, ENTER, EXIT, MAX_SPREAD, MAX_BUY, INVENTORY = 100, 800, 200, 200, 5000, 5000
LEVELS, ORDERS = 4096, 1 << 20  # the book on six locates
DELAY = 64  # entries between an order and its ORDER_SENT (S7-c)
SUMMARY_EVERY = 1 << 16  # entries
EPOCH = 1
USERREF = 1  # the first ORDER_SENT's UserRefNum


def paths(name: str, build: Path = BUILD) -> tuple[Path, Path]:
    """The script and the entry file of source `name`."""
    d = build / "itch-real"
    return d / f"{name}.loop.vec", d / f"{name}.loop.bin"


def locates(path: Path) -> dict[str, int]:
    """STOCKS by name -> locate, from the Stock Directory (it comes before the day's orders)."""
    out: dict[str, int] = {}
    for m in messages(path):
        if m[0] == ord("R") and (name := m[11:19].decode().strip()) in STOCKS:
            out[name] = int.from_bytes(m[1:3], "big")
            if len(out) == len(STOCKS):
                return out
    raise AssertionError(f"not in the directory: {set(STOCKS) - set(out)}")


def summary_line(idx: int, symbols: list[HostSymbol]) -> str:
    words = [f"expect_loop {idx:x}"]
    for s in symbols:
        m = s.imbalance
        assert m is not None
        b, a = m.exposure[Side.BID], m.exposure[Side.ASK]
        fields = (s.state.closed(), m.run, m.stopped_by, m.ready[Side.BID], m.ready[Side.ASK], b.held, b.spent, a.held,
                  a.spent, m.pending is not None, *(m.drops[d] for d in Drop))  # fmt: skip
        words += [f"{int(v):x}" for v in fields]
    return " ".join(words)


class Run:
    """The core's entries and the host model on them, in one pass."""

    def __init__(self, locs: dict[str, int], out) -> None:
        self.out = out
        self.book = Book(set(locs.values()), LEVELS, ORDERS)
        self.symbols = []
        for name, loc in locs.items():
            stock = name.ljust(8).encode()
            cfg = ImbalanceConfig(loc, stock, QTY, ENTER, EXIT, MAX_SPREAD, MAX_BUY, INVENTORY)
            self.symbols.append(HostSymbol(TradingState(loc, stock), None, Imbalance(cfg)))
        self.loop = HostLoop(self.book, self.symbols, self.command, self.send)
        self.index = 0  # entries written
        self.sends: list[str] = []
        self.summaries: list[str] = []
        self.due: deque[tuple[int, int, HostOrder]] = deque()  # (entry index it comes after, OrderId, order)
        self.next_id = 0
        self.user_ref = USERREF
        self.sof_ts = 0
        self.peak_orders = self.peak_levels = 0

    def command(self, slot: int, c: Command) -> None:
        raise AssertionError(f"no taker here: {c} to slot {slot}")

    def send(self, o: HostOrder) -> int:
        oid, self.next_id = self.next_id, self.next_id + 1
        self.sends.append(
            f"expect_send {self.index - 1:x} {o.side:x} {o.qty:x} {o.price:x} {o.locate:x} {o.stock.hex()} {o.tif:x} "
            f"{clordid(oid).hex()}"
        )
        self.due.append((self.index - 1 + DELAY, oid, o))
        return oid

    def write(self, entry: bytes) -> None:
        self.out.write(entry)
        self.index += 1
        if self.index % SUMMARY_EVERY == 0:
            self.summaries.append(summary_line(self.index - 1, self.symbols))

    def message(self, seq: int, ev) -> None:
        self.write(message_entry(seq, self.sof_ts, EPOCH, 0, ev))
        self.loop.on_entry(seq, ev=ev)
        self.peak_orders = max(self.peak_orders, len(self.book.orders))
        self.peak_levels = max(self.peak_levels, self.book.n_levels)
        self.sent(self.index - 1)

    def sent(self, after: int) -> None:
        """The ORDER_SENT entries due after entry `after` (each one counts too)."""
        while self.due and self.due[0][0] <= after:
            _, oid, o = self.due.popleft()
            req = OrderReq(Source.HOST, o.side, o.qty, o.price, o.locate, o.stock, o.tif, clordid=clordid(oid),
                           epoch=EPOCH)  # fmt: skip
            self.write(order_entry(RingOrder(req, user_ref=self.user_ref, ts=self.sof_ts), 0))
            self.user_ref += 1
            self.loop.on_entry(0, orders=[OrderEvent(Fate.SENT, Source.HOST, order_id=oid, qty=o.qty)])
            after = self.index - 1

    def finish(self) -> None:
        while self.due:
            self.sent(self.due[0][0])
        if self.index % SUMMARY_EVERY != 0:
            self.summaries.append(summary_line(self.index - 1, self.symbols))


def generate(name: str, build: Path = BUILD) -> str:
    """Writes source `name`'s script and entries; returns the run's figures."""
    src = load()[name]
    path = path_of(src, build)
    t0 = time.perf_counter()
    locs = locates(path)
    cfg, bitmap = ItchConfig(class_filter=1 << ItchClass.ORDER), Bitmap()
    for loc in locs.values():
        bitmap.set(loc)
    vec, bin_ = paths(name, build)
    vec.parent.mkdir(parents=True, exist_ok=True)
    tmp_vec, tmp_bin = vec.with_suffix(".vec.tmp"), bin_.with_suffix(".bin.tmp")
    market = False
    with tmp_bin.open("wb", buffering=1 << 20) as out:
        run = Run(locs, out)
        n = 0
        for pkt_no, msgs in enumerate(packets(path), 1):
            run.sof_ts = pkt_no
            for msg in msgs:
                n += 1
                ev, _ = expect(msg, cfg, bitmap)
                if ev is None:
                    continue
                market = market or (msg[0] == ord("S") and msg[11] == ord("Q"))
                run.message(n, ev)
        run.finish()
    s = run.book.summary()
    assert s.unreliable is None and not s.partial, (s.unreliable, s.partial)
    for sym in run.symbols:
        m = sym.imbalance
        assert m is not None
        for side, limit in ((Side.BID, MAX_BUY), (Side.ASK, INVENTORY)):
            assert m.exposure[side].held + m.exposure[side].spent <= limit
    if not market:
        assert not run.sends and all(sym.state.closed() == Closed.HOURS for sym in run.symbols)
    lines = [*header(set(), bin_.name, run.index)]
    book_line = next(i for i, x in enumerate(lines) if x.startswith("book "))
    loop_lines = [f"loop {LEVELS:x} {ORDERS:x} {PREFIX.hex()}"]
    for sym in run.symbols:
        m = sym.imbalance
        assert m is not None
        c = m.cfg
        loop_lines += [f"symbol {c.locate:x} {c.stock.hex()}",
                       f"imbalance {c.qty:x} {c.enter:x} {c.exit:x} {c.max_spread:x} {c.max_buy:x} {c.inventory:x}"]  # fmt: skip
    lines[book_line : book_line + 1] = loop_lines
    tmp_vec.write_text(
        f"# generated by firmware/tb/common/loop_real.py from {name}; do not edit\n"
        + "\n".join([*lines, *run.sends, *run.summaries, "end"])
        + "\n",
        encoding="utf-8",
    )
    tmp_bin.replace(bin_)
    tmp_vec.replace(vec)
    per = {sym.state.stock.decode().strip(): sum(x.split()[5] == f"{sym.state.locate:x}" for x in run.sends)
           for sym in run.symbols}  # fmt: skip
    return (
        f"{name}: {n} messages, {run.index} entries ({len(run.sends)} orders {per}) in "
        f"{time.perf_counter() - t0:.0f} s; book peaks {run.peak_orders} orders, {run.peak_levels} levels; "
        f"{len(run.summaries)} summaries; peak RSS {resource.getrusage(resource.RUSAGE_SELF).ru_maxrss >> 10} MiB"
    )


if __name__ == "__main__":
    print(generate(sys.argv[1]), flush=True)

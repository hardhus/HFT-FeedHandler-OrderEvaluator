"""common/loop_real.py's run on hand messages (audit/24 S7-c): where its ORDER_SENT entries go. No data, no simulator:
the C++ side cannot tell the delay (it takes the entries wherever they are), so it is checked here."""

import io

from common import loop_real as lr
from model import desc_gen
from model.desc_gen import Kind
from model.itch import Bitmap, ItchClass, ItchConfig, encode, expect
from model.order import Source

LOC = 7
STOCK = b"AAPL    "


def run() -> tuple[lr.Run, io.BytesIO, list]:
    out = io.BytesIO()
    r = lr.Run({"AAPL": LOC}, out)
    cfg, bitmap = ItchConfig(class_filter=1 << ItchClass.ORDER), Bitmap()
    bitmap.set(LOC)
    seq = [0]

    def feed(msg: bytes) -> None:
        seq[0] += 1
        ev, _ = expect(msg, cfg, bitmap)
        if ev is not None:
            r.message(seq[0], ev)

    for m in (encode("S", event_code="O"), encode("R", locate=LOC, stock=STOCK),
              encode("H", locate=LOC, stock=STOCK, trading_state="T"), encode("S", event_code="Q")):  # fmt: skip
        feed(m)
    return r, out, feed


def add(ref: int, side: str, shares: int, price: int, loc: int = LOC) -> bytes:
    return encode("A", locate=loc, order_ref=ref, side=side, shares=shares, stock=STOCK, price=price)


def kinds(out: io.BytesIO) -> list[dict]:
    data = out.getvalue()
    return [desc_gen.decode(data[i : i + 128]) for i in range(0, len(data), 128)]


def test_the_order_sent_comes_delay_entries_later():
    r, out, feed = run()
    feed(add(1, "B", 900, 10_100))
    feed(add(2, "S", 100, 10_200))  # the signal: a buy
    at = r.index - 1
    assert r.sends and r.sends[0].startswith(f"expect_send {at:x} 42 ")
    feed(add(3, "B", 5, 9_000, loc=LOC + 1))  # another stock's order: filtered, no entry
    assert r.index == at + 1
    for ref in range(4, 4 + lr.DELAY):
        feed(add(ref, "B", 5, 9_000))  # below the best bid: no top change
    e = kinds(out)
    assert len(e) == at + 1 + lr.DELAY + 1
    assert [x["kind"] for x in e[at + 1 :]] == [Kind.ITCH] * lr.DELAY + [Kind.ORDER_SENT]
    sent = e[-1]
    assert (sent["source"], sent["qty"], sent["price"], sent["user_ref"]) == (Source.HOST, 100, 10_200, lr.USERREF)
    assert sent["clordid"] == lr.clordid(0)
    assert r.symbols[0].imbalance.pending is None


def test_the_orders_still_due_come_last():
    r, out, feed = run()
    feed(add(1, "B", 900, 10_100))
    feed(add(2, "S", 100, 10_200))
    n = r.index
    r.finish()
    e = kinds(out)
    assert len(e) == n + 1 and e[-1]["kind"] == Kind.ORDER_SENT
    assert r.summaries[-1].startswith(f"expect_loop {n:x} ")

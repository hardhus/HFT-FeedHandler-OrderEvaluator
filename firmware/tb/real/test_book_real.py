"""The order book model on real Nasdaq TotalView-ITCH 5.0 data (audit/23 S1, Soru 6, N4, §2.11).

Marker `real`, run with `just itch-real` (common/itch_real.py downloads each manifest source).

Per source, every message through itch.expect (no mask, no filter) and the book, with every locate of the
day's Stock Directory booked and the capacities the C++ test uses (4096 levels per side, 2^22 orders):
- nothing unknown, nothing at another locate, no integrity or capacity error, never unreliable, and not
  partial (each range starts at the day's Start of Messages);
- the model's own audit (levels and digest rebuilt from the order table) every AUDIT_EVERY messages and at
  the end.
Crossed and locked books are not errors (N4). The run's figures are printed (pytest -s or the log).
The cyclic garbage collector is off during the run: the model makes no reference cycles, and with millions of
live orders its passes cost about a third of the run (audit/23 S1).
"""

import gc
import resource
import time

import pytest
from common.itch_real import Retired, fetch, load, messages
from model.book import Book, counts_dict
from model.itch import Bitmap, ItchConfig, expect

pytestmark = pytest.mark.real

SOURCES = load()
LEVELS = 4096  # per side of one locate (audit/23 §2.11: the largest seen is 3694)
ORDERS = 1 << 22  # the largest seen is 1,636,266
AUDIT_EVERY = 1 << 20


def directory(path) -> set[int]:
    """The locates of the range's Stock Directory messages (the book's configuration)."""
    return {int.from_bytes(m[1:3], "big") for m in messages(path) if m[0] == ord("R")}


@pytest.mark.parametrize("name", SOURCES)
def test_book_real(name: str):
    src = SOURCES[name]
    try:
        path = fetch(src)
    except Retired as e:
        pytest.skip(str(e))
    t0 = time.perf_counter()
    locates = directory(path)
    assert len(locates) == src.expect["directory"]
    book = Book(locates, LEVELS, ORDERS)
    cfg, bitmap = ItchConfig(), Bitmap()
    peak_orders = peak_levels = 0
    n = 0
    gc.disable()
    try:
        for n, msg in enumerate(messages(path), 1):
            ev, _ = expect(msg, cfg, bitmap)
            book.on_message(n, ev)
            peak_orders = max(peak_orders, len(book.orders))
            peak_levels = max(peak_levels, book.n_levels)
            if n % AUDIT_EVERY == 0:
                book.audit()
        book.audit()
    finally:
        gc.enable()
    s = book.summary()
    print(
        f"\n{name}: {n} messages in {time.perf_counter() - t0:.0f} s; at the end {s.orders} orders, "
        f"{s.levels} levels, digest {s.digest:016x}; peaks {peak_orders} orders, {peak_levels} levels, "
        f"peak RSS {resource.getrusage(resource.RUSAGE_SELF).ru_maxrss >> 10} MiB"
    )
    assert counts_dict(s.counts) == {}
    assert s.unreliable is None and not s.partial

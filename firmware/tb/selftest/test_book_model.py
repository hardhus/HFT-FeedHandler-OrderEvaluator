"""Simulator-free tests of the order book model (tb/model/book.py); audit/23 Soru 2-6, §2.11, §2.13.

Events come from ITCH messages through itch.encode/expect, as the ring carries them. Expected levels, events
and counters are written out by hand; every test ends with the model's own audit() (levels and digest rebuilt
from the order table).
"""

import pytest
from model.book import (
    M64,
    Book,
    Count,
    Level,
    LevelChange,
    Reason,
    Side,
    TopChange,
    level_hash,
    mix,
)
from model.itch import PRICE_MAX, Bitmap, ItchConfig, encode, expect

LOC = 7
LOC2 = 9  # booked too
OTHER = 11  # not booked
B, S = Side.BID, Side.ASK


def ev(typ, locate=LOC, **fields):
    e, _ = expect(encode(typ, locate=locate, **fields), ItchConfig(), Bitmap())
    return e


def add(ref, side="B", shares=100, price=10_000, locate=LOC, typ="A"):
    extra = {"attribution": "MPID"} if typ == "F" else {}
    return ev(typ, locate, order_ref=ref, side=side, shares=shares, stock="TEST    ", price=price, **extra)


def exe(ref, shares, locate=LOC):
    return ev("E", locate, order_ref=ref, executed_shares=shares, match=1)


def exe_c(ref, shares, price, locate=LOC):
    return ev("C", locate, order_ref=ref, executed_shares=shares, match=1, printable="Y", exec_price=price)


def cancel(ref, shares, locate=LOC):
    return ev("X", locate, order_ref=ref, cancelled_shares=shares)


def delete(ref, locate=LOC):
    return ev("D", locate, order_ref=ref)


def replace(old, new, shares, price, locate=LOC):
    return ev("U", locate, orig_ref=old, new_ref=new, shares=shares, price=price)


def system(code):
    return ev("S", 0, event_code=code)


def malformed(typ):
    msg = encode(typ, locate=LOC) + b"\0"  # one byte too long
    e, _ = expect(msg, ItchConfig(), Bitmap())
    return e


class Run:
    """A book after Start of Messages, fed with sequence numbers from 1."""

    def __init__(self, levels=16, orders=64, start=True):
        self.book = Book({LOC, LOC2}, levels, orders)
        self.seq = 0
        if start:
            self(system("O"))

    def __call__(self, e):
        self.seq += 1
        return self.book.on_message(self.seq, e)

    def counts(self):
        return {c: n for c, n in zip(Count, self.book.counts) if n}

    def levels(self, side, locate=LOC):
        return [(lv.price, lv.shares, lv.orders) for lv in self.book.top(locate, side, 100)]

    def done(self):
        self.book.audit()


def lc(side, price, shares, orders, locate=LOC):
    return LevelChange(locate, side, price, shares, orders)


def tc(side, price=None, shares=0, orders=0, locate=LOC):
    return TopChange(locate, side, None if price is None else Level(price, shares, orders))


# ---- splitmix64 and the digest ------------------------------------------------------------------------------


def test_mix_is_splitmix64():
    # The first two outputs of Vigna's splitmix64 seeded with 0 (state += gamma before each mix).
    assert mix(0) == 0xE220A8397B1DCDAF
    assert mix(0x9E3779B97F4A7C15) == 0x6E789E6AA1B965F4


def test_level_hash_chains_every_field():
    base = level_hash(LOC, B, 10_000, 100, 1)
    assert base == mix(mix(mix(LOC << 40 | 0 << 32 | 10_000) ^ 1) ^ 100)
    # the definition the C++ test repeats (audit/23 M7): every field in its place, the ask side as bit 32
    assert level_hash(65535, S, PRICE_MAX, (1 << 64) - 1, 7) == mix(
        mix(mix(65535 << 40 | 1 << 32 | PRICE_MAX) ^ 7) ^ (1 << 64) - 1
    )
    for other in (level_hash(LOC2, B, 10_000, 100, 1), level_hash(LOC, S, 10_000, 100, 1),
                  level_hash(LOC, B, 10_001, 100, 1), level_hash(LOC, B, 10_000, 101, 1),
                  level_hash(LOC, B, 10_000, 100, 2)):  # fmt: skip
        assert other != base


def test_digest_is_the_sum_of_level_hashes():
    r = Run()
    r(add(1, "B", 100, 10_000))
    r(add(2, "B", 50, 10_000))
    r(add(3, "S", 70, 10_100, locate=LOC2))
    want = (level_hash(LOC, B, 10_000, 150, 2) + level_hash(LOC2, S, 10_100, 70, 1)) % (1 << 64)
    assert r.book.digest == want
    r(delete(1))
    r(delete(2))
    r(delete(3, locate=LOC2))
    assert r.book.digest == 0 and r.book.n_levels == 0
    r.done()


def test_tops_is_the_sum_of_the_best_levels_hashes():
    """The highest bid and the lowest ask of each booked side; an empty side (all of LOC2) adds nothing."""
    r = Run()
    assert r.book.tops() == 0
    r(add(1, "B", 100, 10_000))
    r(add(2, "B", 50, 9_900))
    r(add(3, "B", 10, 10_000))
    r(add(4, "S", 70, 10_200))
    r(add(5, "S", 30, 10_100))
    m = 1 << 64
    assert r.book.tops() == (level_hash(LOC, B, 10_000, 110, 2) + level_hash(LOC, S, 10_100, 30, 1)) % m
    r(delete(1))
    r(delete(3))
    r(delete(5))
    assert r.book.tops() == (level_hash(LOC, B, 9_900, 50, 1) + level_hash(LOC, S, 10_200, 70, 1)) % m
    r(delete(2))
    r(delete(4))
    assert r.book.tops() == 0
    r.done()


# ---- adds, levels, tops -------------------------------------------------------------------------------------


def test_adds_build_sorted_levels_best_first():
    r = Run()
    assert r(add(1, "B", 100, 10_000)) == [lc(B, 10_000, 100, 1), tc(B, 10_000, 100, 1)]
    assert r(add(2, "B", 30, 9_900)) == [lc(B, 9_900, 30, 1)]  # worse: no top change
    assert r(add(3, "B", 20, 10_000, typ="F")) == [lc(B, 10_000, 120, 2), tc(B, 10_000, 120, 2)]
    assert r(add(4, "B", 5, 10_100)) == [lc(B, 10_100, 5, 1), tc(B, 10_100, 5, 1)]
    assert r(add(5, "S", 40, 10_300)) == [lc(S, 10_300, 40, 1), tc(S, 10_300, 40, 1)]
    assert r(add(6, "S", 10, 10_200)) == [lc(S, 10_200, 10, 1), tc(S, 10_200, 10, 1)]
    assert r(add(7, "S", 10, 10_400)) == [lc(S, 10_400, 10, 1)]
    assert r.levels(B) == [(10_100, 5, 1), (10_000, 120, 2), (9_900, 30, 1)]
    assert r.levels(S) == [(10_200, 10, 1), (10_300, 40, 1), (10_400, 10, 1)]
    assert r.book.best(LOC, B) == Level(10_100, 5, 1) and r.book.best(LOC2, S) is None
    assert r.book.top(LOC, S, 2) == [Level(10_200, 10, 1), Level(10_300, 40, 1)]
    assert r.counts() == {} and r.book.unreliable is None
    r.done()


def test_crossed_book_is_allowed():
    r = Run()
    r(add(1, "S", 10, 10_000))
    assert r(add(2, "B", 10, 10_100)) == [lc(B, 10_100, 10, 1), tc(B, 10_100, 10, 1)]
    assert r(add(3, "B", 10, 10_000)) == [lc(B, 10_000, 10, 1)]  # locked too
    assert r.counts() == {} and r.book.unreliable is None
    r.done()


# ---- E, C, X, D --------------------------------------------------------------------------------------------


def test_execute_cancel_delete():
    r = Run()
    r(add(1, "B", 100, 10_000))
    r(add(2, "B", 50, 10_000))
    r(add(3, "B", 70, 9_900))
    assert r(exe(1, 30)) == [lc(B, 10_000, 120, 2), tc(B, 10_000, 120, 2)]
    assert r(cancel(1, 20)) == [lc(B, 10_000, 100, 2), tc(B, 10_000, 100, 2)]
    assert r(exe(1, 50)) == [lc(B, 10_000, 50, 1), tc(B, 10_000, 50, 1)]  # closes order 1
    assert 1 not in r.book.orders
    assert r(delete(2)) == [lc(B, 10_000, 0, 0), tc(B, 9_900, 70, 1)]
    assert r(cancel(3, 70)) == [lc(B, 9_900, 0, 0), tc(B)]  # side empty
    assert r.book.orders == {} and r.counts() == {}
    r.done()


def test_c_takes_shares_off_the_orders_own_level():
    r = Run()
    r(add(1, "S", 100, 10_000))
    assert r(exe_c(1, 40, 9_000)) == [lc(S, 10_000, 60, 1), tc(S, 10_000, 60, 1)]
    assert r.levels(S) == [(10_000, 60, 1)]
    r.done()


def test_trades_do_not_touch_the_book():
    r = Run()
    r(add(1, "B", 100, 10_000))
    before = r.book.summary()
    assert r(ev("P", order_ref=0, side="B", shares=5, stock="TEST    ", price=10_000, match=3)) == []
    assert r(ev("Q", shares=5, stock="TEST    ", cross_price=10_000, match=4, cross_type="O")) == []
    assert r(ev("B", match=3)) == []
    assert r.book.summary() == before
    r.done()


# ---- U ------------------------------------------------------------------------------------------------------


def test_replace_moves_the_order_and_keeps_its_side():
    r = Run()
    r(add(1, "S", 100, 10_200))
    r(add(2, "S", 50, 10_300))
    assert r(replace(1, 5, 80, 10_300)) == [
        lc(S, 10_200, 0, 0), lc(S, 10_300, 130, 2), tc(S, 10_300, 130, 2),
    ]  # fmt: skip
    assert 1 not in r.book.orders and r.book.orders[5].side == S
    assert r(replace(5, 6, 80, 10_100)) == [lc(S, 10_300, 50, 1), lc(S, 10_100, 80, 1), tc(S, 10_100, 80, 1)]
    r.done()


def test_replace_to_the_same_state_gives_no_event():
    r = Run()
    r(add(1, "B", 100, 10_000))
    assert r(replace(1, 2, 100, 10_000)) == []  # level (100, 1) before and after
    assert list(r.book.orders) == [2]
    assert r(replace(2, 3, 60, 10_000)) == [lc(B, 10_000, 60, 1), tc(B, 10_000, 60, 1)]
    r.done()


# ---- unknown references and other locates ----------------------------------------------------------------------


@pytest.mark.parametrize("msg", [exe(9, 1), exe_c(9, 1, 1), cancel(9, 1), delete(9), replace(9, 10, 5, 10_000)])
def test_unknown_reference_is_counted_and_changes_nothing(msg):
    r = Run()
    r(add(1, "B", 100, 10_000))
    before = r.book.summary()
    assert r(msg) == []
    assert r.counts() == {Count.UNKNOWN_REF: 1} and r.book.unreliable is None
    assert 10 not in r.book.orders and r.book.digest == before.digest
    r.done()


def test_other_locate_is_counted_before_the_table():
    r = Run()
    r(add(1, "B", 100, 10_000))
    # order 1 is in the table under LOC; messages of a locate that is not booked never reach it
    for msg in (add(2, locate=OTHER), exe(1, 10, locate=OTHER), delete(1, locate=OTHER),
                replace(1, 3, 5, 10_000, locate=OTHER)):  # fmt: skip
        assert r(msg) == []
    assert r.counts() == {Count.OTHER_LOCATE: 4}
    assert r.levels(B) == [(10_000, 100, 1)] and r.book.unreliable is None
    r.done()


# ---- integrity ------------------------------------------------------------------------------------------------


@pytest.mark.parametrize("msg", [
    add(0), add(1), add(2, side="X"), add(2, shares=0), add(2, price=0), add(2, price=PRICE_MAX + 1),
])  # fmt: skip
def test_bad_add_is_not_added(msg):
    r = Run()
    r(add(1, "B", 100, 10_000))
    assert r(msg) == []
    assert r.counts() == {Count.INTEGRITY: 1} and r.book.unreliable == (Reason.INTEGRITY, 3)
    assert list(r.book.orders) == [1] and r.levels(B) == [(10_000, 100, 1)]
    r.done()


def test_add_at_the_largest_price_is_valid():
    r = Run()
    assert r(add(1, "S", 1, PRICE_MAX)) == [lc(S, PRICE_MAX, 1, 1), tc(S, PRICE_MAX, 1, 1)]
    assert r(add(2, "B", 1, 1)) == [lc(B, 1, 1, 1), tc(B, 1, 1, 1)]
    assert r.counts() == {}
    r.done()


@pytest.mark.parametrize("msg", [exe(1, 0), cancel(1, 0), exe(1, 5, locate=LOC2), delete(1, locate=LOC2),
                                 replace(1, 2, 5, 10_000, locate=LOC2)])  # fmt: skip
def test_zero_shares_or_another_locate_changes_nothing(msg):
    r = Run()
    r(add(1, "B", 100, 10_000))
    assert r(msg) == []
    assert r.counts() == {Count.INTEGRITY: 1} and r.book.unreliable == (Reason.INTEGRITY, 3)
    assert r.levels(B) == [(10_000, 100, 1)] and list(r.book.orders) == [1]
    r.done()


@pytest.mark.parametrize("msg", [exe(1, 101), exe_c(1, 101, 10_000), cancel(1, 101)])
def test_more_shares_than_left_closes_the_order(msg):
    r = Run()
    r(add(1, "B", 100, 10_000))
    r(add(2, "B", 10, 10_000))
    assert r(msg) == [lc(B, 10_000, 10, 1), tc(B, 10_000, 10, 1)]
    assert list(r.book.orders) == [2]
    assert r.counts() == {Count.INTEGRITY: 1} and r.book.unreliable == (Reason.INTEGRITY, 4)
    r.done()


@pytest.mark.parametrize("new,shares,price", [
    (0, 10, 10_000), (2, 10, 10_000), (1, 10, 10_000), (3, 0, 10_000), (3, 10, 0), (3, 10, PRICE_MAX + 1),
])  # fmt: skip
def test_bad_replace_removes_the_old_order_only(new, shares, price):
    r = Run()
    r(add(1, "B", 100, 10_000))
    r(add(2, "B", 10, 9_000))
    assert r(replace(1, new, shares, price)) == [lc(B, 10_000, 0, 0), tc(B, 9_000, 10, 1)]
    assert list(r.book.orders) == [2]
    assert r.counts() == {Count.INTEGRITY: 1} and r.book.unreliable == (Reason.INTEGRITY, 4)
    r.done()


# ---- capacity -------------------------------------------------------------------------------------------------


def test_full_table_refuses_an_add():
    r = Run(orders=2)
    r(add(1))
    r(add(2))
    assert r(add(3)) == []
    assert r.counts() == {Count.CAPACITY: 1} and r.book.unreliable == (Reason.CAPACITY, 4)
    assert r(replace(1, 4, 100, 10_000)) == []  # a U never grows the table
    assert sorted(r.book.orders) == [2, 4]
    r.done()


def test_full_side_refuses_a_new_level_only():
    r = Run(levels=2)
    r(add(1, "B", 10, 10_000))
    r(add(2, "B", 10, 9_000))
    assert r(add(3, "B", 10, 9_500)) == []
    assert r.counts() == {Count.CAPACITY: 1} and r.book.unreliable == (Reason.CAPACITY, 4)
    assert r(add(4, "B", 5, 9_000)) == [lc(B, 9_000, 15, 2)]  # an existing level
    assert r(add(5, "S", 5, 11_000)) == [lc(S, 11_000, 5, 1), tc(S, 11_000, 5, 1)]  # the other side
    assert r.counts() == {Count.CAPACITY: 1}
    r.done()


def test_replace_on_a_full_side_fits_when_it_frees_its_level():
    r = Run(levels=2)
    r(add(1, "B", 10, 10_000))
    r(add(2, "B", 10, 9_000))
    # order 1 is alone at 10_000: its level goes, the new one fits
    assert r(replace(1, 3, 20, 9_500)) == [lc(B, 10_000, 0, 0), lc(B, 9_500, 20, 1), tc(B, 9_500, 20, 1)]
    assert r.counts() == {}
    r(add(4, "B", 5, 9_000))
    # order 4 shares 9_000 with order 2: nothing is freed, a third level does not fit; not applied at all
    before = r.book.summary()
    assert r(replace(4, 5, 5, 8_000)) == []
    assert r.counts() == {Count.CAPACITY: 1} and r.book.unreliable == (Reason.CAPACITY, 6)
    assert sorted(r.book.orders) == [2, 3, 4] and r.book.digest == before.digest
    assert r(replace(4, 6, 7, 9_500)) == [lc(B, 9_000, 10, 1), lc(B, 9_500, 27, 2), tc(B, 9_500, 27, 2)]
    r.done()


def test_replace_at_its_own_price_on_a_full_side():
    r = Run(levels=1)
    r(add(1, "B", 10, 10_000))
    assert r(replace(1, 2, 30, 10_000)) == [lc(B, 10_000, 30, 1), tc(B, 10_000, 30, 1)]
    r(add(3, "B", 5, 10_000))
    # order 2 shares its level with order 3: nothing is freed, but its own level is there for the new order
    assert r(replace(2, 4, 20, 10_000)) == [lc(B, 10_000, 25, 2), tc(B, 10_000, 25, 2)]
    assert r.counts() == {}
    r.done()


# ---- unreliable, partial, new day ------------------------------------------------------------------------------


def test_first_reason_is_kept():
    r = Run()
    r.book.on_gap(40, 45)
    r.book.on_overflow(50)
    r.book.restart()
    r(add(0))
    assert r.book.unreliable == (Reason.GAP, 40)
    r(add(1))
    assert r.levels(B) == [(10_000, 100, 1)]  # the book goes on
    r.done()


@pytest.mark.parametrize("mark,args,want", [
    ("on_overflow", (7,), (Reason.OVERFLOW, 7)), ("restart", (), (Reason.RESTART, None)),
])  # fmt: skip
def test_loss_markers(mark, args, want):
    r = Run()
    getattr(r.book, mark)(*args)
    assert r.book.unreliable == want


@pytest.mark.parametrize("typ", list("AFECXDU"))
def test_malformed_order_type_marks_the_book(typ):
    r = Run()
    assert r(malformed(typ)) == []
    assert r.book.unreliable == (Reason.MALFORMED, 2) and r.counts() == {}


@pytest.mark.parametrize("typ", ["R", "P", "S"])
def test_other_malformed_types_do_not(typ):
    r = Run()
    assert r(malformed(typ)) == []
    assert r.book.unreliable is None and not r.book.partial


def test_start_of_messages_starts_a_new_day():
    r = Run(start=False)
    assert r.book.partial
    r(add(1, "B", 100, 10_000))
    r.book.on_gap(5, 6)
    for code in "SQMEC":  # other event codes change nothing
        assert r(system(code)) == []
    assert r.book.partial and r.book.unreliable == (Reason.GAP, 5) and list(r.book.orders) == [1]
    assert r(system("O")) == []
    s = r.book.summary()
    assert (s.digest, s.orders, s.levels, s.unreliable, s.partial) == (0, 0, 0, None, False)
    assert r(exe(1, 10)) == []  # the table is empty too
    assert r.counts() == {Count.UNKNOWN_REF: 1}
    r(add(1, "S", 5, 10_000))  # the same reference on a new day
    assert r.levels(S) == [(10_000, 5, 1)]
    r.done()


@pytest.mark.parametrize("first", [10, 9])  # the day's S 'O' (seq 10) first in its packet, or after one more
def test_gap_of_the_packet_with_the_start_of_messages(first):
    """S4-c: the GAP entry follows its packet's messages; the missing ones come before the packet's first, so
    before the day: the new day is not marked."""
    r = Run(start=False)
    r.seq = 9
    assert r(system("O")) == []
    r(add(1))
    r.book.on_gap(5, first)
    assert r.book.unreliable is None and not r.book.partial
    r.done()


def test_gap_after_the_day_marks():
    r = Run()  # S 'O' at seq 1
    r.book.on_gap(2, 2)  # the next packet: its missing messages are the day's
    assert r.book.unreliable == (Reason.GAP, 2)


def test_gap_before_any_day_marks():
    r = Run(start=False)
    r.book.on_gap(1, 4)
    assert r.book.unreliable == (Reason.GAP, 1)


@pytest.mark.parametrize("first,marked", [
    (M64 - 2, False), (M64 - 1, False), (M64, True), (0, True), (1, True),
    ((1 << 63) - 3, True), ((1 << 63) - 2, False),  # first - day: 2^63 - 1 is after, -2^63 before
])  # fmt: skip
def test_gap_compares_across_the_wrap(first, marked):
    """Sequence numbers compare as 64-bit serial numbers (the core's D = S - E): after the day's S 'O' at
    2^64 - 2, a packet from 2^64 - 1 or from the wrap on is the day's."""
    r = Run(start=False)
    r.seq = M64 - 2
    r(system("O"))
    assert r.book.day_seq == M64 - 1
    r.book.on_gap(7, first)
    assert r.book.unreliable == ((Reason.GAP, 7) if marked else None)


def test_reset_forgets_the_day():
    r = Run()  # S 'O' at seq 1
    r.book.reset()
    r.book.on_gap(1, 1)  # would not mark with the day kept
    assert r.book.unreliable == (Reason.GAP, 1)


def test_reset_empties_and_waits_for_the_day():
    r = Run()
    r(add(1))
    r.book.on_gap(3, 4)
    r.book.reset()
    s = r.book.summary()
    assert (s.digest, s.orders, s.levels, s.unreliable, s.partial) == (0, 0, 0, None, True)
    r.done()


def test_counters_survive_a_new_day():
    r = Run()
    r(delete(5))
    r(system("O"))
    assert r.counts() == {Count.UNKNOWN_REF: 1}

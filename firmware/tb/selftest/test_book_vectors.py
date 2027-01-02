"""common/book_vectors.py: the order book's replay scripts (audit/23 S5, audit/26 S2). No simulator. They hold what the
docstring promises, so the C++ test cannot pass on scripts that lost a case."""

import re
from collections import Counter
from pathlib import Path

import pytest
from common import book_vectors as bv
from model import desc_gen
from model.book import Book, Count, Reason
from model.desc_gen import FLAG_OVERFLOW_BEFORE, Kind
from model.itch import ItchClass
from model.ring import expect_entries

CPP_TEST = Path(__file__).resolve().parents[3] / "software" / "tests" / "replay" / "book_replay_test.cpp"


@pytest.fixture(scope="module")
def scripts() -> dict[str, tuple[bv.Scenario, bv.Played]]:
    return bv.scripts()


@pytest.fixture(scope="module")
def sp(scripts) -> tuple[bv.Scenario, bv.Played]:
    return scripts["rules"]


@pytest.fixture(scope="module")
def streams(scripts) -> list[tuple[bv.Scenario, bv.Played]]:
    return [x for name, x in scripts.items() if name.startswith("random_")]


def test_the_cpp_test_plays_every_script(scripts):
    text = CPP_TEST.read_text(encoding="utf-8")
    values = re.search(r"BookReplay,\s*testing::Values\((.*?)\)", text, re.S)
    assert values and re.findall(r'"(\w+)"', values[1]) == list(scripts)


def words(s: bv.Scenario, cmd: str) -> list[list[str]]:
    return [ln.split() for ln in s.lines if ln.split()[0] == cmd]


def test_each_day_ends_with_its_own_mark(sp):
    """Before the first S 'O' nothing; day 1 integrity; then one loss per day, the S4-c day clean, the stretch after
    the reset its gap, capacity last."""
    _, p = sp
    assert [None if r is None else r[0] for r in p.reasons] == [
        None, Reason.INTEGRITY, Reason.MALFORMED, Reason.OVERFLOW, Reason.GAP, None, Reason.OVERFLOW,
        Reason.MALFORMED, Reason.GAP, Reason.CAPACITY,
    ]  # fmt: skip


def test_counters(sp):
    """Every integrity case of the docstring (6 A, 5 under another locate, 3 with 0 shares, 3 with too many, 5 U),
    5 unknown references and the one never seen after the dropped packet, 3 messages of the locate not booked, the
    three capacity refusals (table, side, U on a full side)."""
    _, p = sp
    assert dict(zip(Count, p.counts, strict=True)) == {
        Count.UNKNOWN_REF: 6, Count.OTHER_LOCATE: 3, Count.INTEGRITY: 22, Count.CAPACITY: 3,
    }  # fmt: skip
    assert p.errors == 3


def test_every_entry_kind_and_both_flags(sp):
    s, _ = sp
    entries = expect_entries(s.items).entries
    kinds = {Kind(desc_gen.decode(e)["kind"]) for e in entries}
    assert kinds == {Kind.ITCH, Kind.ITCH_RAW, Kind.GAP, Kind.EOS, Kind.ORDER_SENT}
    assert sum(desc_gen.decode(e)["flags"] & FLAG_OVERFLOW_BEFORE != 0 for e in entries) == 2
    assert len(entries) > 4 << bv.RING_LOG2, "the ring wraps four times"


def test_events_cover_both_sides_of_both_locates_and_an_emptied_side(sp):
    s, _ = sp
    ev = words(s, "expect_event")
    assert {(w[3], w[4]) for w in ev if w[2] == "L"} == {
        (f"{loc:x}", side) for loc in (bv.LOC, bv.LOC2) for side in "01"
    }
    assert any(w[2] == "T" and w[7] == "0" for w in ev), "a side emptied"


def test_summaries_at_every_day_end_and_the_last_entry(sp):
    s, _ = sp
    at = [int(w[1], 16) for w in words(s, "expect_summary")]
    n = len(words(s, "ring"))
    assert at[-1] == n - 1
    assert words(s, "expect_summary")[0][-1] == "1", "the book starts partial"
    assert len(at) == len(set(at)) >= 10 + n // bv.SUMMARY_EVERY - 1


def u_entry(s: bv.Scenario, orig: int, new: int) -> int:
    """The ring index of the U entry orig -> new."""
    entries = expect_entries(s.items).entries
    return next(
        i for i, e in enumerate(entries)
        if (f := desc_gen.decode(e))["kind"] == Kind.ITCH and f["msg_type"] == ord("U") and f["order_ref"] == orig
        and f["new_ref"] == new
    )  # fmt: skip


def at(s: bv.Scenario, cmd: str, idx: int) -> list[list[str]]:
    return [w for w in words(s, cmd) if int(w[1], 16) == idx]


def bid_levels_before(s: bv.Scenario, idx: int) -> set[int]:
    """The prices of bv.LOC's bids before entry idx, from the level events (a day's S 'O' empties the book)."""
    entries = expect_entries(s.items).entries
    days = {
        i for i, e in enumerate(entries)
        if (f := desc_gen.decode(e))["kind"] == Kind.ITCH_RAW and f["raw_lo"][0] == ord("S") and f["raw_lo"][11] == ord("O")
    }  # fmt: skip
    levels: dict[int, int] = {}
    events = [w for w in words(s, "expect_event") if w[2] == "L" and w[3] == f"{bv.LOC:x}" and w[4] == "0"]
    for i in range(idx):
        if i in days:
            levels.clear()
        for w in (w for w in events if int(w[1], 16) == i):
            if w[7] == "0":
                levels.pop(int(w[5], 16), None)
            else:
                levels[int(w[5], 16)] = int(w[7], 16)
    return set(levels)


def test_level_back_to_its_state_gives_no_event(sp):
    """U of order 14 to its own price and shares: its entry has no event."""
    s, _ = sp
    assert not at(s, "expect_event", u_entry(s, 14, 15))


def test_replace_on_a_full_side(sp):
    """M8 through the ring: on a full side, a U whose old order is alone at its level fits a new price; one whose
    old order shares its level does not (kBookCapacity), and the book keeps what it had."""
    s, _ = sp
    freed = u_entry(s, 6, 13)
    assert len(bid_levels_before(s, freed)) == bv.LEVELS
    assert not at(s, "expect_error", freed)
    assert {w[5] for w in at(s, "expect_event", freed) if w[2] == "L"} == {f"{10_000:x}", f"{9_000:x}"}
    shared = u_entry(s, 1, 14)
    assert len(bid_levels_before(s, shared)) == bv.LEVELS
    assert at(s, "expect_error", shared) and not at(s, "expect_event", shared)


def test_only_malformed_order_types_mark(sp):
    """The MALFORMED entries are R, A and U, in that order; R leaves the book alone, so day 2 is marked at the A (an
    R marking would come first), and day 7 at the U."""
    s, p = sp
    entries = [desc_gen.decode(e) for e in expect_entries(s.items).entries]
    bad = [
        (f["raw_lo"][0], f["seq"])
        for f in entries
        if f["kind"] == Kind.ITCH_RAW and f["itch_class"] == ItchClass.MALFORMED
    ]
    assert [chr(t) for t, _ in bad] == ["R", "A", "U"]
    assert bad[0][1] < bad[1][1]
    assert p.reasons[2] == (Reason.MALFORMED, bad[1][1])
    assert p.reasons[7] == (Reason.MALFORMED, bad[2][1])


def test_reset_after_a_marked_day_and_a_gap_from_before_it(sp):
    """One reset(), after day 7 (marked, not partial): the stretch after it is partial and marked by its gap only,
    and that gap starts before day 7's S 'O' (with the day kept, S4-c would leave it unmarked)."""
    s, p = sp
    (reset,) = [int(w[1], 16) for w in words(s, "reset")]
    entries = [desc_gen.decode(e) for e in expect_entries(s.items).entries]
    day = max(
        f["seq"] for f in entries[:reset]
        if f["kind"] == Kind.ITCH_RAW and f["raw_lo"][0] == ord("S") and f["raw_lo"][11] == ord("O")
    )  # fmt: skip
    before = [w for w in words(s, "expect_summary") if int(w[1], 16) < reset][-1]
    assert before[-3:] == [str(int(Reason.MALFORMED)), before[-2], "0"]
    nxt = next(i for i in range(reset, len(entries)) if entries[i]["seq"] > day)  # the next day's S 'O'
    gaps = [f for f in entries[reset:nxt] if f["kind"] == Kind.GAP]
    assert len(gaps) == 1 and gaps[0]["first_seq"] <= day
    after = [w for w in words(s, "expect_summary") if reset <= int(w[1], 16) < nxt][-1]
    assert after[-3:] == [str(int(Reason.GAP)), f"{gaps[0]['seq']:x}", "1"]
    assert p.reasons[8] == (Reason.GAP, gaps[0]["seq"])


# ---- the random streams ---------------------------------------------------------------------------------------------

ADD = ["reference 0", "known reference", "side", "no shares", "price", "table full", "level", "new level", "side full",
       "deep level", "deep new level"]  # fmt: skip
REDUCE = ["unknown reference", "another locate", "no shares", "more than left", "whole", "partial"]
REPLACE = [
    "unknown reference", "another locate", "reference 0", "its own reference", "known reference", "no shares", "price",
    "same price", "alone level", "alone new level", "alone side full", "alone deep level", "alone deep new level",
    "shared level", "shared new level", "shared side full", "shared deep level", "shared deep new level",
]  # fmt: skip
CASES = {
    *(f"A {c}" for c in ADD), "F level", "F new level", *(f"{t} {c}" for t in "ECX" for c in REDUCE),
    *(f"D {c}" for c in ("unknown reference", "another locate", "level", "deep level")), *(f"U {c}" for c in REPLACE),
    *(f"{t} not booked" for t in "AFECXDU"), *(f"malformed {t}" for t in "AFECXDU"), "malformed, no order type", "other",
}  # fmt: skip


def test_the_streams_meet_every_rule(streams):
    cases = sum((p.cases for _, p in streams), start=Counter())
    assert CASES - set(cases) == set()
    assert cases["A deep new level"] > 100 and cases["A deep level"] > 100, "the binary search of a side"


def test_the_streams_have_every_first_mark_and_days_without_one(streams):
    marks = Counter(None if r is None else r[0] for _, p in streams for r in p.reasons)
    assert set(marks) == {None, *Reason}
    assert marks[None] >= 10


def test_a_stream_wraps_the_sequence_numbers(streams):
    """In a day's first packet, with a gap before it that is the day before's (S4-c): first_seq is above the S 'O's."""
    at = [n for n, shape in enumerate(bv.STREAMS) if shape.first_seq != 1]
    assert at
    for n in at:
        s, _ = streams[n]
        (p,) = [it for it in s.items if isinstance(it, bv.RingPacket) and it.seq == bv.SEQ_MOD - 1]
        day = [seq for seq, ev in p.msgs if ev.type == ord("S") and ev.raw[11] == ord("O")]
        assert p.gap and day and max(day) < 100 and not p.dropped


def test_resets_and_restarts(streams):
    assert sum(len(words(s, "reset")) for s, _ in streams) >= 8
    assert sum(len(words(s, "restart")) for s, _ in streams) >= 8


def test_case_of_names_the_rule_the_model_takes():
    """case_of() looks at the book before the message; what the model then counts must fit its name."""
    for n in (0, 3, 6):
        s = bv.random_stream(n)
        book = Book(s.booked, s.levels, s.orders)
        for seq, ev in bv.ring_messages(s.items):
            if ev.cls != ItchClass.ORDER or ev.locate not in book.locates:
                book.on_message(seq, ev)
                continue
            case, before = bv.case_of(book, ev), list(book.counts)
            book.on_message(seq, ev)
            counted = [c for c in Count if book.counts[c] != before[c]]
            fine = ("level", "whole", "partial", "same price")
            want = [] if case.endswith(fine) else (
                [Count.UNKNOWN_REF] if case.endswith("unknown reference")
                else [Count.CAPACITY] if case.endswith("table full") or (case.endswith("side full") and "alone" not in case)
                else [] if case.endswith("side full") else [Count.INTEGRITY]
            )  # fmt: skip
            assert counted == want, case

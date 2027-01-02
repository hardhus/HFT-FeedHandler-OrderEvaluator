"""common/cosim_vectors.py: the co-simulation vectors pass the models' own checks (audit/15 §2.7). No simulator."""

import pytest
from common import cosim_vectors as cv
from common.exchange import Exchange
from model.csr import addr
from model.desc_gen import CTRL_BYTES, FIELDS, FLAG_OVERFLOW_BEFORE, VERSION, Kind, decode
from model.order import Source, decode_ouch, ip_checksum_ok, unwrap_soupbin

COMMANDS = {"memory": 2, "cfg": None, "load": 1, "host": None, "csr_r": 3, "poll": 3, "tx_ready": 1, "rx": (1, 2),
            "idle": 1, "snapshot": 0, "drain": 2, "expect_ring": None, "expect_tx": 1, "expect_order": 16,
            "expect_gateway": 3, "book": 3, "expect_event": 7, "expect_summary": 12, "symbol": 2, "taker": 5,
            "imbalance": 6, "expect_state": 2, "expect_taker": 6, "expect_imbalance": 13, "end": 0}  # fmt: skip
HOST = {"open": 1, "send": 7, "loop": 0, "kill": 1, "tx_en": 1, "reconcile_begin": 1, "reconcile_end": 0}


def parsed(scenario=cv.scenario) -> list[tuple[str, list[str]]]:
    return [(ln.split()[0], ln.split()[1:]) for ln in scenario().lines]


def last_drain() -> list[str]:
    """The drain after every entry and frame (each part waits for its own before the next)."""
    return [args for cmd, args in parsed() if cmd == "drain"][-1]


@pytest.mark.parametrize("name", ["scenario", "lost_scenario"])
def test_every_line_is_a_known_command(name):
    scenario = getattr(cv, name)
    for cmd, args in parsed(scenario):
        assert cmd in COMMANDS, cmd
        n = COMMANDS[cmd]
        if isinstance(n, int):
            assert len(args) == n, (cmd, args)
        elif isinstance(n, tuple):
            assert len(args) in n, (cmd, args)
        if cmd == "host":
            assert len(args) == 1 + HOST[args[0]], args
    assert parsed(scenario)[-1] == ("end", [])
    assert scenario().lines == scenario().lines, "the scenario is deterministic"


def test_ring_entries_decode_and_masks_are_the_timestamps():
    entries = [args for cmd, args in parsed() if cmd == "expect_ring"]
    assert int(last_drain()[0], 16) == len(entries) > 0
    kinds = []
    for idx, (hexed, *masks) in enumerate(entries):
        e = bytes.fromhex(hexed)
        d = decode(e)
        kinds.append(Kind(d["kind"]))
        assert d["ring_idx"] == idx
        assert all(e[b] == 0x80 | VERSION for b in CTRL_BYTES), "first pass: phase 1"
        for m in masks:
            name, place = m.split("@")
            ofs, size = (int(x) for x in place.split(":"))
            assert name in cv.TS_FIELDS and FIELDS[Kind(d["kind"])][name][:2] == (ofs, size), m
            assert not any(e[ofs : ofs + size]), f"masked {name} is not 0"
        if Kind(d["kind"]) in (Kind.ITCH, Kind.ITCH_RAW):
            assert [m.split("@")[0] for m in masks] == ["sof_ts"]
        if Kind(d["kind"]) == Kind.ORDER_SENT:
            want = ["tx_ts"] if d["source"] == Source.HOST else ["sof_ts", "tx_ts"]
            assert [m.split("@")[0] for m in masks] == want, d
    assert kinds.count(Kind.ORDER_SENT) == 5 and Kind.ITCH_RAW in kinds and Kind.ITCH in kinds
    assert kinds.count(Kind.RISK_REJECT) == 1


def test_tx_frames_pass_the_exchange_model():
    frames = [bytes.fromhex(args[0]) for cmd, args in parsed() if cmd == "expect_tx"]
    assert int(last_drain()[1], 16) == len(frames) == 5
    ex = Exchange(cv.TXC.template, cv.USERREF)
    got = [ex.receive(f) for f in frames]
    assert all(ip_checksum_ok(f[14:34]) for f in frames)
    assert [o.user_ref for o in got] == [1, 2, 3, 4, 5]
    assert [decode_ouch(unwrap_soupbin(f[42:])) for f in frames] == got
    assert got[1].clordid == cv.MBOX.clordid == b"C30000000001  ", "the host order keeps the gateway's ClOrdID"
    assert got[4].clordid == b"C30000000002  ", "the imbalance strategy's order: the gateway's next OrderId"
    assert got[2].clordid[:2] == got[3].clordid[:2] == b"HW", "the rearmed rule's two orders are the core's"


def test_host_orders_go_through_the_gateway_and_each_entry_gives_its_event():
    """audit/22 S7: no raw mailbox write; the gateway opens right after the load (it sees every entry), sends OrderId 0
    (the LOCATE reject) and 1; each order entry gives one event, at its ring index, with the entry's fields."""
    lines = parsed()
    cmds = [cmd for cmd, _ in lines]
    assert cmds[cmds.index("load") + 1] == "host"
    hosts = [args for cmd, args in lines if cmd == "host"]
    assert hosts[0] == ["open", cv.PREFIX.hex()] and hosts[-1] == ["loop"]
    assert [(h[0], int(h[4], 16), int(h[7], 16)) for h in hosts[1:-1]] == [("send", cv.OTHER, 0), ("send", cv.LOC, 1)]
    entries = [bytes.fromhex(args[0]) for cmd, args in lines if cmd == "expect_ring"]
    events = [args for cmd, args in lines if cmd == "expect_order"]
    want = [(cv.SENT, Source.RULE, 0, 0, 1, 0), (cv.REJECTED, Source.HOST, 0, 0, 0, 4), (cv.SENT, Source.HOST, 0, 1, 2, 0),
            (cv.SENT, Source.RULE, 3, 0, 3, 0), (cv.SENT, Source.RULE, 3, 0, 4, 0), (cv.SENT, Source.HOST, 0, 2, 5, 0)]  # fmt: skip
    assert [tuple(int(e[k], 16) for k in (1, 2, 3, 4, 5, 6)) for e in events] == want
    for e in events:
        d = decode(entries[int(e[0], 16)])
        assert Kind(d["kind"]) == (Kind.ORDER_SENT if int(e[1], 16) == cv.SENT else Kind.RISK_REJECT)
        assert (d["source"], d["side"], d["qty"], d["price"], d["locate"], d["tif"]) == tuple(
            int(x, 16) for x in (e[2], e[10], e[11], e[12], e[13], e[15])
        )
        assert d["cfg_epoch"] == int(e[9], 16) and int(e[8], 16) == 0
    gateway = next(args for cmd, args in lines if cmd == "expect_gateway")
    assert [int(x, 16) for x in gateway] == [5, 5, 0]


def test_the_book_takes_every_entry_with_the_gateway():
    """audit/23 S7: the book of LOC opens with the gateway, before the first entry; its events come from the Add
    Orders of LOC, none from the order entries or the new day that empties it (audit/24 S8); its summary follows the
    last entry. The first two Adds (one bid level) give the level and the top each; then the offer at 9 950 (level,
    top), the one at 10 000 behind it (level only) and the bid at 9 900 (level, top)."""
    lines = parsed()
    cmds = [cmd for cmd, _ in lines]
    assert cmds.index("book") < cmds.index("rx") and cmds.index("book") == cmds.index("host") + 1
    assert [int(x, 16) for x in dict(lines)["book"]] == [cv.BOOK_LEVELS, cv.BOOK_ORDERS, cv.LOC]
    entries = [decode(bytes.fromhex(args[0])) for cmd, args in lines if cmd == "expect_ring"]
    adds = [i for i, d in enumerate(entries) if d["kind"] == Kind.ITCH and d["msg_type"] == ord("A")]
    events = [args for cmd, args in lines if cmd == "expect_event"]
    kinds = ["LT", "LT", "LT", "L", "LT"]
    assert len(adds) == 5 and [(int(e[0], 16), e[1]) for e in events] == [
        (i, k) for i, ks in zip(adds, kinds, strict=True) for k in ks
    ]
    assert all(int(e[2], 16) == cv.LOC for e in events)
    summary = [args for cmd, args in lines if cmd == "expect_summary"]
    assert len(summary) == 1 and int(summary[0][0], 16) == len(entries) - 1
    assert (int(summary[0][3], 16), int(summary[0][4], 16)) == (3, 3), "the new day's three orders, each its level"
    assert summary[0][1] != summary[0][2], "two of the three levels are tops: the digests differ"
    assert cmds[cmds.index("expect_summary") - 1] == "expect_event" and cmds[-2] == "csr_r"


def test_counters_follow_the_scenario():
    """The counters the models give, against hand counts of the scenario: 8 frames (one bad FCS), A, D and the hybrid
    part's four accepted, C a duplicate, B aborted; ITCH: A's two messages, D's first, the new day's four and the three
    Adds out, D's second filtered; hardware orders: rule 0 once, rule 3 twice; host: the smoke's and the strategy's."""
    want = {"STATS.RX_PKTS": 8, "STATS.DROP_FCS": 1, "FEED.MOLD_OK": 6, "FEED.MOLD_DUP": 1, "FEED.MOLD_ABORT": 1,
            "ITCH.ITCH_OUT": 10, "ITCH.ITCH_FILTERED": 1, "RISK.ORDERS_SENT_HW": 3, "RISK.ORDERS_SENT_HOST": 2,
            "RISK.RISK_REJECT_LOCATE": 1, "RISK.RISK_REJECT_KILL": 0}  # fmt: skip
    reads = {int(args[0], 16): int(args[1], 16) for cmd, args in parsed() if cmd == "csr_r"}
    for name, n in want.items():
        assert reads[addr(f"{name}.LO")] == n, name
    assert reads[addr("RISK.BUDGET")] == cv.BUDGET - 5
    entries = sum(cmd == "expect_ring" for cmd, _ in parsed())
    assert reads[addr("RING.RING_COMMIT_ENTRIES.LO")] == entries == reads[addr("RING.PROD_IDX")]
    rx = [args for cmd, args in parsed() if cmd == "rx"]
    assert sum(args[1:] == ["bad_fcs"] for args in rx) == 1


def test_the_hybrid_part():
    """audit/24 S8: the loop starts after the smoke's entries are drained; each packet of the part waits for the host
    (a drain after it); the rule's two orders are the two offers below the threshold (60 at 9 950, 40 at 10 000), the
    strategy's buy is 50 at the best offer; at the end the taker holds its third arm and spent 100, the imbalance
    strategy spent 50 on buys and waits for the exit threshold."""
    lines = parsed()
    cmds = [cmd for cmd, _ in lines]
    loop = cmds.index("host", cmds.index("book") + 1)
    while lines[loop][1] != ["loop"]:
        loop = cmds.index("host", loop + 1)
    assert cmds[loop - 4] == "drain" and cmds[loop - 3 : loop] == ["symbol", "taker", "imbalance"]
    after = cmds[loop + 1 : cmds.index("drain", len(cmds) - cmds[::-1].index("rx"))]
    assert after == ["rx", "drain"] * 3 + ["rx"]
    entries = [decode(bytes.fromhex(args[0])) for cmd, args in lines if cmd == "expect_ring"]
    rule3 = [(d["qty"], d["price"]) for d in entries if d["kind"] == Kind.ORDER_SENT and d["rule"] == cv.TAKER.slot]
    assert rule3 == [(60, 9_950), (40, cv.TAKER.threshold)]
    host = [d for d in entries if d["kind"] == Kind.ORDER_SENT and d["source"] == Source.HOST][-1]
    assert (chr(host["side"]), host["qty"], host["price"]) == ("B", 50, 9_950)
    state = {cmd: [int(x, 16) for x in args[1:]] for cmd, args in lines if cmd.startswith("expect_") and args[0] == "0"
             and cmd in ("expect_state", "expect_taker", "expect_imbalance")}  # fmt: skip
    assert state["expect_state"] == [0]
    assert state["expect_taker"] == [0, 0, 1, cv.TAKER.qty, 100]
    assert state["expect_imbalance"] == [0, 0, 0, 1, 0, 50, 0, 0, 0, 0, 0, 0]


def test_the_lost_scenario():
    """audit/26 S5, by hand. The ring credits run out twice: three rejects are lost before a later send settles them,
    two before reconcile does, and the flag is on the next committed entry each time. A kill and a tx_en fall each
    cancel the two queued orders, ahead of the ORDER_SENT of the one whose frame had started."""
    lines = parsed(cv.lost_scenario)
    entries = [decode(bytes.fromhex(args[0])) for cmd, args in lines if cmd == "expect_ring"]
    events = [[int(x, 16) for x in args[:8]] for cmd, args in lines if cmd == "expect_order"]
    sent, rejected, lost = cv.SENT, cv.REJECTED, cv.LOST
    assert [(e[4], e[7]) for e in events if e[1] == lost] == [(16, 1), (17, 1), (18, 1), (47, 2), (48, 2)]
    assert sorted(e[4] for e in events) == list(range(50)), "each order has one fate"
    # (fate, OrderId, reason) around the cancels: 1 KILL, 2 TX_OFF, 4 LOCATE
    fates = [(e[1], e[4], e[6]) for e in events]
    first = fates.index((rejected, 22, 1))
    assert fates[first : first + 10] == [
        (rejected, 22, 1), (rejected, 23, 1), (rejected, 24, 1), (sent, 21, 0), (sent, 25, 0),
        (rejected, 27, 2), (rejected, 28, 2), (rejected, 29, 2), (sent, 26, 0), (sent, 30, 0)]  # fmt: skip
    flagged = [i for i, d in enumerate(entries) if d["flags"] & FLAG_OVERFLOW_BEFORE]
    by_id = {e[4]: e[0] for e in events if e[1] != lost}
    assert flagged == [by_id[19], by_id[49]], "the order after each loss"
    # Both losses need the ring and the FIFO full: 64 + 257 entries ahead of the first waiting order.
    assert by_id[0] == (1 << cv.RING_LOG2) + cv.PAST_RING
    reads = {int(args[0], 16): int(args[1], 16) for cmd, args in lines if cmd == "csr_r"}
    want = {"RING.RING_DROP_ORDERS": 5, "RISK.ORDERS_SENT_HOST": 7, "RISK.RISK_REJECT_LOCATE": 15 + 2 + 1 + 16 + 2,
            "RISK.RISK_REJECT_RING_FULL": 1, "RISK.RISK_REJECT_KILL": 3, "RISK.RISK_REJECT_TX_OFF": 3}  # fmt: skip
    for name, n in want.items():
        assert reads[addr(f"{name}.LO")] == n, name
    # 7 sent and 4 cancelled took the budget; the gateway also counts the two closed-path rejects (B17).
    assert reads[addr("RISK.BUDGET")] == cv.BUDGET - 11
    assert [int(x, 16) for x in dict(lines)["expect_gateway"]] == [13, 7, 0]

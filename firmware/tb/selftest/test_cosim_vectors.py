"""common/cosim_vectors.py: the co-simulation vectors pass the models' own checks (audit/15 §2.7). No simulator."""

from common import cosim_vectors as cv
from common.exchange import Exchange
from model.csr import addr
from model.desc_gen import CTRL_BYTES, FIELDS, VERSION, Kind, decode
from model.order import Source, decode_ouch, ip_checksum_ok, unwrap_soupbin

COMMANDS = {"memory": 2, "cfg": None, "load": 1, "host": None, "csr_r": 3, "poll": 3, "tx_ready": 1, "rx": (1, 2),
            "idle": 1, "snapshot": 0, "drain": 2, "expect_ring": None, "expect_tx": 1, "expect_order": 16,
            "expect_gateway": 3, "book": 3, "expect_event": 7, "expect_summary": 12, "end": 0}  # fmt: skip
HOST = {"open": 1, "send": 7}


def parsed() -> list[tuple[str, list[str]]]:
    return [(ln.split()[0], ln.split()[1:]) for ln in cv.scenario().lines]


def test_every_line_is_a_known_command():
    for cmd, args in parsed():
        assert cmd in COMMANDS, cmd
        n = COMMANDS[cmd]
        if isinstance(n, int):
            assert len(args) == n, (cmd, args)
        elif isinstance(n, tuple):
            assert len(args) in n, (cmd, args)
        if cmd == "host":
            assert len(args) == 1 + HOST[args[0]], args
    assert parsed()[-1] == ("end", [])
    assert cv.scenario().lines == cv.scenario().lines, "the scenario is deterministic"


def test_ring_entries_decode_and_masks_are_the_timestamps():
    entries = [args for cmd, args in parsed() if cmd == "expect_ring"]
    drain = next(args for cmd, args in parsed() if cmd == "drain")
    assert int(drain[0], 16) == len(entries) > 0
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
    assert kinds.count(Kind.ORDER_SENT) == 2 and Kind.ITCH_RAW in kinds and Kind.ITCH in kinds
    assert kinds.count(Kind.RISK_REJECT) == 1


def test_tx_frames_pass_the_exchange_model():
    frames = [bytes.fromhex(args[0]) for cmd, args in parsed() if cmd == "expect_tx"]
    drain = next(args for cmd, args in parsed() if cmd == "drain")
    assert int(drain[1], 16) == len(frames) == 2
    ex = Exchange(cv.TXC.template, cv.USERREF)
    got = [ex.receive(f) for f in frames]
    assert all(ip_checksum_ok(f[14:34]) for f in frames)
    assert [o.user_ref for o in got] == [1, 2]
    assert [decode_ouch(unwrap_soupbin(f[42:])) for f in frames] == got
    assert got[1].clordid == cv.MBOX.clordid == b"C30000000001  ", "the host order keeps the gateway's ClOrdID"


def test_host_orders_go_through_the_gateway_and_each_entry_gives_its_event():
    """audit/22 S7: no raw mailbox write; the gateway opens right after the load (it sees every entry), sends OrderId 0
    (the LOCATE reject) and 1; each order entry gives one event, at its ring index, with the entry's fields."""
    lines = parsed()
    cmds = [cmd for cmd, _ in lines]
    assert cmds[cmds.index("load") + 1] == "host"
    hosts = [args for cmd, args in lines if cmd == "host"]
    assert hosts[0] == ["open", cv.PREFIX.hex()]
    assert [(h[0], int(h[4], 16), int(h[7], 16)) for h in hosts[1:]] == [("send", cv.OTHER, 0), ("send", cv.LOC, 1)]
    entries = [bytes.fromhex(args[0]) for cmd, args in lines if cmd == "expect_ring"]
    events = [args for cmd, args in lines if cmd == "expect_order"]
    want = [(cv.SENT, Source.RULE, 0, 1, 0), (cv.REJECTED, Source.HOST, 0, 0, 4), (cv.SENT, Source.HOST, 1, 2, 0)]
    assert [(int(e[1], 16), int(e[2], 16), int(e[4], 16), int(e[5], 16), int(e[6], 16)) for e in events] == want
    for e in events:
        d = decode(entries[int(e[0], 16)])
        assert Kind(d["kind"]) == (Kind.ORDER_SENT if int(e[1], 16) == cv.SENT else Kind.RISK_REJECT)
        assert (d["source"], d["side"], d["qty"], d["price"], d["locate"], d["tif"]) == tuple(
            int(x, 16) for x in (e[2], e[10], e[11], e[12], e[13], e[15])
        )
        assert d["cfg_epoch"] == int(e[9], 16) and int(e[8], 16) == 0
    gateway = next(args for cmd, args in lines if cmd == "expect_gateway")
    assert [int(x, 16) for x in gateway] == [2, 2, 0]


def test_the_book_takes_every_entry_with_the_gateway():
    """audit/23 S7: the book of LOC opens with the gateway, before the first entry; its events come from the two Add
    Orders of LOC (the level and the top), none from the order entries; its summary follows the last entry."""
    lines = parsed()
    cmds = [cmd for cmd, _ in lines]
    assert cmds.index("book") < cmds.index("rx") and cmds.index("book") == cmds.index("host") + 1
    assert [int(x, 16) for x in dict(lines)["book"]] == [cv.BOOK_LEVELS, cv.BOOK_ORDERS, cv.LOC]
    entries = [decode(bytes.fromhex(args[0])) for cmd, args in lines if cmd == "expect_ring"]
    adds = [i for i, d in enumerate(entries) if d["kind"] == Kind.ITCH and d["msg_type"] == ord("A")]
    events = [args for cmd, args in lines if cmd == "expect_event"]
    assert len(adds) == 2 and [(int(e[0], 16), e[1]) for e in events] == [(i, k) for i in adds for k in "LT"]
    assert all(int(e[2], 16) == cv.LOC for e in events)
    summary = [args for cmd, args in lines if cmd == "expect_summary"]
    assert len(summary) == 1 and int(summary[0][0], 16) == len(entries) - 1
    assert int(summary[0][3], 16) == 2 and summary[0][1] == summary[0][2], "two orders on one level: it is the top"
    assert cmds[cmds.index("expect_summary") - 1] == "expect_event" and cmds[-2] == "csr_r"


def test_counters_follow_the_scenario():
    """The counters the models give, against hand counts of the scenario: 4 frames (one bad FCS), A and D accepted,
    C a duplicate, B aborted; ITCH: A's two messages and D's first out, D's second filtered."""
    want = {"STATS.RX_PKTS": 4, "STATS.DROP_FCS": 1, "FEED.MOLD_OK": 2, "FEED.MOLD_DUP": 1, "FEED.MOLD_ABORT": 1,
            "ITCH.ITCH_OUT": 3, "ITCH.ITCH_FILTERED": 1, "RISK.ORDERS_SENT_HW": 1, "RISK.ORDERS_SENT_HOST": 1,
            "RISK.RISK_REJECT_LOCATE": 1, "RISK.RISK_REJECT_KILL": 0}  # fmt: skip
    reads = {int(args[0], 16): int(args[1], 16) for cmd, args in parsed() if cmd == "csr_r"}
    for name, n in want.items():
        assert reads[addr(f"{name}.LO")] == n, name
    assert reads[addr("RISK.BUDGET")] == cv.BUDGET - 2
    entries = sum(cmd == "expect_ring" for cmd, _ in parsed())
    assert reads[addr("RING.RING_COMMIT_ENTRIES.LO")] == entries == reads[addr("RING.PROD_IDX")]
    rx = [args for cmd, args in parsed() if cmd == "rx"]
    assert sum(args[1:] == ["bad_fcs"] for args in rx) == 1

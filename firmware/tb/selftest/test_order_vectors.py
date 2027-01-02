"""common/order_vectors.py: the order gateway's replay scripts (audit/22 S5, audit/26 S3). No simulator. They hold
what the docstring promises, so the C++ test cannot pass on scripts that lost a case."""

import re
from collections import Counter
from pathlib import Path

import pytest
from common import order_vectors as ov
from model import desc_gen
from model.order import Source
from model.risk import Reason

CPP_TEST = Path(__file__).resolve().parents[3] / "software" / "tests" / "replay" / "order_replay_test.cpp"


@pytest.fixture(scope="module")
def scripts() -> dict[str, ov.Scenario]:
    return ov.scripts()


@pytest.fixture(scope="module")
def s(scripts) -> ov.Scenario:
    return scripts["rules"]


@pytest.fixture(scope="module")
def streams(scripts) -> list[ov.Stream]:
    return [x for x in scripts.values() if isinstance(x, ov.Stream)]


def test_the_cpp_test_plays_every_script(scripts):
    text = CPP_TEST.read_text(encoding="utf-8")
    values = re.search(r"OrderReplay,\s*testing::Values\((.*?)\)", text, re.S)
    assert values and re.findall(r'"(\w+)"', values[1]) == list(scripts)


def words(s: ov.Scenario, cmd: str) -> list[list[str]]:
    return [ln.split() for ln in s.lines if ln.split()[0] == cmd]


def events(s: ov.Scenario) -> list[dict[str, int]]:
    keys = ("at", "fate", "source", "rule", "id", "user_ref", "reason", "lost_by")
    return [dict(zip(keys, (int(x, 16) for x in w[1:9]), strict=True)) for w in words(s, "expect_order")]


def test_rejects_host_orders_for_every_reason(s):
    assert s.reasons_host == {r for r in Reason if r != Reason.NONE}


def test_cancels_with_kill_and_tx_off_host_and_hardware(s):
    assert {(Source.HOST, Reason.KILL), (Source.RULE, Reason.KILL), (Source.HOST, Reason.TX_OFF)} <= s.cancels


def test_has_hardware_orders_sent_and_rejected(s):
    hw = [e for e in events(s) if e["source"] == Source.RULE]
    assert {e["fate"] for e in hw} == {ov.SENT, ov.REJECTED}
    assert {e["rule"] for e in hw} == {ov.RULE_N}


def test_fates_come_in_another_order_than_the_sends(s):
    ids = [e["id"] for e in events(s) if e["source"] == Source.HOST]
    assert sorted(ids) == list(range(len(ids))), "every host order gets one fate"
    assert ids != sorted(ids)


def test_two_lost_rejects_one_by_a_later_send_one_by_reconcile(s):
    lost = [e for e in events(s) if e["fate"] == ov.LOST]
    assert [e["lost_by"] for e in lost] == [ov.LATER_SEND, ov.RECONCILE]
    assert lost[1]["at"] == ov.AT_RECONCILE
    # B18: the first one at the ORDER_SENT of a host order sent after it, before that order's own event.
    i = events(s).index(lost[0])
    nxt = events(s)[i + 1]
    assert (nxt["fate"], nxt["source"], nxt["at"]) == (ov.SENT, Source.HOST, lost[0]["at"])
    assert nxt["id"] > lost[0]["id"]


def test_each_drop_has_its_flag(s):
    flagged = [e for e in (bytes.fromhex(w[1]) for w in words(s, "ring"))
               if desc_gen.decode(e)["flags"] & desc_gen.FLAG_OVERFLOW_BEFORE]  # fmt: skip
    assert len(flagged) == 2 == s.risk.ring_drops


def test_the_ring_wraps(s):
    assert len(words(s, "ring")) > 4 << ov.RING_LOG2


def test_the_mailbox_is_full_once_then_gives_credit(s):
    sends = [w[-1] for w in words(s, "host") if w[1] == "send"]
    assert sends[0] == "full" and sends.count("full") == 1
    space = [w[2] for w in words(s, "csr_r") if int(w[1], 16) == ov.MBOX_SPACE]
    assert space[:3] == ["0", "5", "10"]


def test_reconcile_waits_for_the_probe_the_queue_and_the_writes(s):
    status = [int(w[2], 16) for w in words(s, "csr_r") if int(w[1], 16) == ov.TX_STATUS]
    assert status[-2:] == [1 | ov.USERREF_IGNORED, 1]
    queued = [int(w[2], 16) for w in words(s, "csr_r") if int(w[1], 16) == ov.addr("RING.RING_ORDER_QUEUED")]
    assert queued == [1, 0, 0]


def test_writes_the_files(tmp_path: Path, scripts):
    ov.write(tmp_path)
    assert {p.stem for p in tmp_path.iterdir()} == set(scripts)
    for name, x in scripts.items():
        text = (tmp_path / f"{name}.vec").read_text(encoding="utf-8")
        assert text.endswith("end\n") and len(text.splitlines()) == len(x.lines) + 1


# ---- the random streams ---------------------------------------------------------------------------------------------


def test_the_streams_meet_every_reason_and_way_to_settle(streams):
    seen = sum((x.seen for x in streams), start=Counter())
    want = {f"HOST {r.name}": 20 for r in Reason}
    # A rule's order is valid and within the limits: what is left are the reasons of the core's state.
    want |= {f"RULE {r}": 3 for r in ("NONE", "KILL", "TX_OFF", "BUDGET", "RATE", "TX_BUSY", "RING_FULL")}
    want |= {"HOST lost": 100, "RULE lost": 10, "lost by a later send": 100, "lost by reconcile": 50, "mailbox full": 20,
             "table full": 20, "reconcile_end too early": 5, "pending after reconcile_end": 3}  # fmt: skip
    assert {k: seen[k] for k, n in want.items() if seen[k] < n} == {}


def test_every_order_of_a_stream_gets_one_fate(streams):
    for x in streams:
        ids = [e["id"] for e in events(x) if e["source"] == Source.HOST]
        assert sorted(ids) == list(range(x.next_id)) and ids != sorted(ids)
        assert x.next_id > 1000


def test_the_streams_hold_every_slot_at_once(streams):
    """A send is refused when its own slot is held, which needs fewer pending orders; here all 64 are."""
    assert max(x.most_pending for x in streams) == ov.PENDING_SLOTS
    assert all(x.seen["table full"] >= 20 for x in streams)

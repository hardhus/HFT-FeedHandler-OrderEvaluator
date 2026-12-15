"""common/order_vectors.py: the order gateway's replay scenario (audit/22 S5). No simulator. The scenario holds what
its docstring promises, so the C++ test cannot pass on a scenario that lost a case."""

from pathlib import Path

import pytest
from common import order_vectors as ov
from model import desc_gen
from model.order import Source
from model.risk import Reason


@pytest.fixture(scope="module")
def s() -> ov.Scenario:
    return ov.scenario()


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


def test_writes_the_file(tmp_path: Path):
    out = ov.write(tmp_path / "order.vec")
    text = (tmp_path / "order.vec").read_text(encoding="utf-8")
    assert text.endswith("end\n") and len(text.splitlines()) == len(out.lines) + 1

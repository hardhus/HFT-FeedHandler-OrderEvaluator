"""common/taker_vectors.py: the calls hft::apps::ThresholdTaker's test reads (audit/24 S4). No simulator."""

from common import taker_vectors as tv
from model.host_strategy import Run
from model.risk import Reason


def test_sample_file_is_current():
    """software/tests/unit/taker_sample.vec, which the C++ test reads, is what the writer writes now."""
    assert tv.SAMPLE_FILE.read_text(encoding="utf-8") == tv.sample_text(), (
        "regenerate: PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/taker_vectors.py "
        "software/tests/unit/taker_sample.vec"
    )


def test_the_calls_reach_every_answer():
    """Every command, both answers of on_order() and reconciled(), every reason, run state and stop reason."""
    lines = [ln.split() for ln in tv.sample()]
    by = {op: [w[1:] for w in lines if w[0] == op] for op in {w[0] for w in lines}}
    assert {w[1] for w in by["update"]} == {"0", "1", "2"}
    assert {w[5] for w in by["order"]} == {w[0] for w in by["reconciled"]} == {"0", "1"}
    assert {Reason(int(w[3], 16)) for w in by["order"]} == set(Reason)
    states = [w[-5:] for op, ws in by.items() if op not in ("new", "rule") for w in ws]
    assert {Run(int(s[0], 16)) for s in states} == set(Run)
    stops = {Reason.INVALID, Reason.LOCATE, Reason.QTY, Reason.NOTIONAL}
    assert {Reason(int(s[1], 16)) for s in states} == stops | {Reason.NONE}
    assert max(int(s[2], 16) for s in states) >= 3, "three arm commands under way"

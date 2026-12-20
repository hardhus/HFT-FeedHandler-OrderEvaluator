"""common/imbalance_vectors.py: the calls hft::apps::Imbalance's test reads (audit/24 S5). No simulator."""

from common import imbalance_vectors as iv
from model.host_strategy import Fate, Run
from model.risk import Reason


def test_sample_file_is_current():
    """software/tests/unit/imbalance_sample.vec, which the C++ test reads, is what the writer writes now."""
    assert iv.SAMPLE_FILE.read_text(encoding="utf-8") == iv.sample_text(), (
        "regenerate: PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/imbalance_vectors.py "
        "software/tests/unit/imbalance_sample.vec"
    )


def test_the_calls_reach_every_answer():
    """Orders of both sides, whole and cut, every fate, reason, run state and drop, a level past 2^53 shares."""
    lines = [ln.split() for ln in iv.sample()]
    tops = [[int(x, 16) for x in w[1:]] for w in lines if w[0] == "top"]
    orders = [w for w in lines if w[0] == "order"]
    given = [t for t in tops if t[6]]
    assert {t[6] for t in given} == set(b"BS")
    assert {t[7] for t in given} >= {100, 50, 30}, "by qty, by the room, by the level"
    assert any(max(t[0], t[2]) > 1 << 53 for t in given)
    assert {Fate(int(w[1], 16)) for w in orders} == set(Fate)
    assert {Reason(int(w[4], 16)) for w in orders} == set(Reason)
    states = [[int(x, 16) for x in w[-12:]] for w in lines if w[0] not in ("new", "book")]
    assert {Run(s[0]) for s in states} == set(Run)
    assert all(any(s[i] for s in states) for i in (9, 10, 11)), "every drop"

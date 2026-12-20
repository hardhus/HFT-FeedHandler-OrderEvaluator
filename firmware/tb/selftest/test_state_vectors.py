"""common/state_vectors.py: the scenario hft::apps::TradingState's test reads (audit/24 S3). No simulator."""

from common import state_vectors as sv
from model import desc_gen
from model.desc_gen import Kind
from model.host_strategy import Closed


def test_sample_file_is_current():
    """software/tests/unit/state_sample.vec, which the C++ test reads, is what the writer writes now."""
    assert sv.SAMPLE_FILE.read_text(encoding="utf-8") == sv.sample_text(), (
        "regenerate: PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/state_vectors.py "
        "software/tests/unit/state_sample.vec"
    )


def test_every_state_and_every_entry_kind():
    lines = [ln.split() for ln in sv.sample()]
    assert {Closed(int(w[1], 16)) for w in lines if w[0] != "new"} == set(Closed)
    assert {Kind(desc_gen.decode(bytes.fromhex(w[2]))["kind"]) for w in lines if w[0] == "entry"} == set(Kind)

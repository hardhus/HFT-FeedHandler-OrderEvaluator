"""common/cfg_vectors.py: the `cfg` lines the C++ reader takes (audit/20 S3). No simulator."""

from common import cfg_vectors as cfg
from common.csr_env import FeedCfg, NetCfg


def test_sample_file_is_current():
    """software/tests/unit/cfg_sample.vec, which the C++ reader's test reads, is what the writer writes now: a field
    added on the Python side reaches the C++ test (it rejects an unknown key) only through this file."""
    assert cfg.SAMPLE_FILE.read_text(encoding="utf-8") == cfg.sample_text(), (
        "regenerate: PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/cfg_vectors.py "
        "software/tests/unit/cfg_sample.vec"
    )


def test_without_an_order_path_no_order_line():
    lines = cfg.cfg_lines(NetCfg(), [3, 3], 4, FeedCfg(), None)
    assert [ln.split()[1] for ln in lines] == ["net", *["filter"] * 8, "symbol", "ring", "feed"]
    assert "cfg feed enable=0 session_check=0 resync_learn=0 filter_mask=0 session=00000000000000000000" in lines[-1]

"""common/driver_vectors.py: the driver's ReplayDevice scripts (audit/20 S4). No simulator."""

import re
from pathlib import Path

from common import driver_vectors as dv

DRIVER_TEST = Path(__file__).resolve().parents[3] / "software" / "tests" / "replay" / "driver_replay_test.cpp"


def test_cpp_test_plays_every_scenario():
    """The C++ test names its scenarios (a missing file fails it, an unnamed one would never run)."""
    text = DRIVER_TEST.read_text(encoding="utf-8")
    values = re.search(r"testing::Values\(([^)]*)\)", text)
    assert values, "no testing::Values in driver_replay_test.cpp"
    assert re.findall(r'"(\w+)"', values.group(1)) == list(dv.scenarios())
    # The counter scenarios are read by name in their own tests.
    assert sorted(re.findall(r'slurp\("(\w+)"\)', text)) == sorted(dv.counter_scenarios())

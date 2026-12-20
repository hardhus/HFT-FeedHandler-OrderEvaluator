"""The strategies' loop on real Nasdaq TotalView-ITCH 5.0 data (audit/24 S7, §2.20).

Marker `real`, run with `just itch-real` (common/itch_real.py downloads each manifest source; the recipe builds
hft_loop_real in Release and gives its path in HFT_LOOP_REAL).

Per source, two processes in turn:
- common/loop_real.py: the entries of a core subscribed to six stocks, the host model's imbalance strategies on them,
  the ORDER_SENT entries of their orders 64 entries later; its checks and the script and entries for C++.
- hft_loop_real: the entries through ReplayDevice, a mailbox tap and hft::apps::Loop; every order and summary equal
  to the model's (software/tests/real/loop_real.cpp).
The figures of both are printed (pytest -s or the log). On success the entry file is deleted; on a failure it stays
and the message gives the command that runs the C++ side again.
"""

import os
import subprocess
import sys
from pathlib import Path

import pytest
from common import loop_real
from common.itch_real import Retired, fetch, load

pytestmark = pytest.mark.real

SOURCES = load()
TB = Path(__file__).resolve().parents[1]  # firmware/tb


def run(cmd: list[str]) -> subprocess.CompletedProcess[str]:
    env = {**os.environ, "PYTHONPATH": str(TB)}
    return subprocess.run(cmd, capture_output=True, text=True, env=env, check=False)


@pytest.mark.parametrize("name", SOURCES)
def test_loop_real(name: str):
    exe = os.environ.get("HFT_LOOP_REAL", "")
    assert exe and Path(exe).is_file(), f"HFT_LOOP_REAL='{exe}' is not hft_loop_real (just itch-real builds it)"
    try:
        fetch(SOURCES[name])
    except Retired as e:
        pytest.skip(str(e))
    gen = run([sys.executable, str(TB / "common" / "loop_real.py"), name])
    print(f"\n{gen.stdout}{gen.stderr}", end="")
    assert gen.returncode == 0, f"loop_real.py {name} failed:\n{gen.stdout}{gen.stderr}"
    vec, entries = loop_real.paths(name)
    cpp = run([exe, str(vec)])
    print(f"{cpp.stdout}{cpp.stderr}", end="")
    assert cpp.returncode == 0, (
        f"hft_loop_real {name} failed:\n{cpp.stdout}{cpp.stderr}\nthe entries stay; again: {exe} {vec}"
    )
    entries.unlink()

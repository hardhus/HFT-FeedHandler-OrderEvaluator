"""The order book on real Nasdaq TotalView-ITCH 5.0 data (audit/23 S1, S6; Soru 6, N4, §2.11).

Marker `real`, run with `just itch-real` (common/itch_real.py downloads each manifest source; the recipe builds
hft_book_real in Release and gives its path in HFT_BOOK_REAL).

Per source, two processes in turn:
- common/book_real.py: every message through itch.expect and the Python book model, every locate of the day's
  Stock Directory booked (4096 levels per side, 2^22 orders); the model's checks (nothing unknown, nothing at
  another locate, no integrity or capacity error, never unreliable, not partial, its audit) and the script and
  ring entries for C++. Its own process, so its memory is free before C++ runs.
- hft_book_real: the entries through ReplayDevice and hft::EventRing into hft::Book, every summary equal to the
  model's (software/tests/real/book_real.cpp). One source at a time under a file lock: the book takes about
  1.7 GiB on the 2025 range, and WSL has 2.9 GiB (audit/23 S6-d).
The figures of both are printed (pytest -s or the log). On success the entry file (over 1 GiB) is deleted; on a
failure it stays and the message gives the command that runs the C++ side again.
"""

import fcntl
import os
import subprocess
import sys
from pathlib import Path

import pytest
from common import book_real
from common.itch_real import Retired, fetch, load

pytestmark = pytest.mark.real

SOURCES = load()
TB = Path(__file__).resolve().parents[1]  # firmware/tb


def run(cmd: list[str]) -> subprocess.CompletedProcess[str]:
    env = {**os.environ, "PYTHONPATH": str(TB)}
    return subprocess.run(cmd, capture_output=True, text=True, env=env, check=False)


@pytest.mark.parametrize("name", SOURCES)
def test_book_real(name: str):
    exe = os.environ.get("HFT_BOOK_REAL", "")
    assert exe and Path(exe).is_file(), f"HFT_BOOK_REAL='{exe}' is not hft_book_real (just itch-real builds it)"
    try:
        fetch(SOURCES[name])
    except Retired as e:
        pytest.skip(str(e))
    gen = run([sys.executable, str(TB / "common" / "book_real.py"), name])
    print(f"\n{gen.stdout}{gen.stderr}", end="")
    assert gen.returncode == 0, f"book_real.py {name} failed:\n{gen.stdout}{gen.stderr}"
    vec, entries = book_real.paths(name)
    with (vec.parent / "book_real.lock").open("w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        cpp = run([exe, str(vec)])
    print(f"{cpp.stdout}{cpp.stderr}", end="")
    assert cpp.returncode == 0, (
        f"hft_book_real {name} failed:\n{cpp.stdout}{cpp.stderr}\nthe entries stay; again: {exe} {vec}"
    )
    entries.unlink()

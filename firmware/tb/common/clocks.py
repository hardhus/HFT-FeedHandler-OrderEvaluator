"""Clock helpers: fixed-period or jittered clocks and named clock-ratio profiles.

The clock ratio is a runtime setting (env RATIO), not an HDL parameter, so one
build can be exercised under every profile.
"""

import os
import random

import cocotb
from cocotb.clock import Clock
from cocotb.triggers import Timer

# name -> (first/write/source clock period ps, second/read/destination clock period ps, jitter %)
PROFILES: dict[str, tuple[int, int, int]] = {
    "same": (6400, 6400, 0),
    "net2host": (6400, 4000, 0),  # 156.25 MHz -> 250 MHz
    "host2net": (4000, 6400, 0),  # 250 MHz -> 156.25 MHz
    "jitter": (6400, 4000, 20),  # both clocks drift +/-20 % per half period
    # The rest of the host clocks of audit/04 scenario 9 (net 156.25 MHz): the system tests run them in `just stress`.
    "h125": (6400, 8000, 0),  # 156.25 MHz -> 125 MHz
    "h300": (6400, 3334, 0),  # 156.25 MHz -> 299.94 MHz: cocotb's Clock needs an even period; the ratio is not whole
}
# Profiles the system tests run only in the clock-ratio matrix (marker stress); "same" puts both edges together.
MATRIX = ("h125", "same", "h300")


def profile(name: str | None = None) -> tuple[int, int, int]:
    """Profile `name`, or the one selected by env RATIO (default "same")."""
    return PROFILES[name or os.environ.get("RATIO", "same")]


async def _jittered(sig, period_ps: int, jitter_pct: int, rng: random.Random) -> None:
    half = period_ps // 2
    span = half * jitter_pct // 100
    sig.value = 0  # start low: the first rising edge comes after inputs are driven
    while True:
        await Timer(half + rng.randint(-span, span), unit="ps")
        sig.value = 1
        await Timer(half + rng.randint(-span, span), unit="ps")
        sig.value = 0


def start_clock(sig, period_ps: int, jitter_pct: int = 0, seed: int | None = None):
    """Start a clock on `sig`. With jitter, each half period varies by +/-jitter_pct %.

    The clock starts LOW, so its first rising edge is half a period later. Starting high (the
    cocotb default) gives the DUT a rising edge at t=0, before the testbench has driven its
    inputs: flops then capture random input values (seen in CI as a spurious FIFO overflow).
    Drive all inputs before calling this anyway.
    """
    if jitter_pct == 0:
        return Clock(sig, period_ps, unit="ps").start(start_high=False)
    rng = random.Random(seed if seed is not None else random.getrandbits(32))
    return cocotb.start_soon(_jittered(sig, period_ps, jitter_pct, rng))

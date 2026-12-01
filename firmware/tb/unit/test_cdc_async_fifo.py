"""cdc_async_fifo (portable): order, no loss/duplication, full/empty boundaries, overflow and
underflow, latency, reset/busy protocol and gray pointers, across clock ratios and with the
CDC jitter model. Built with WR_COUNT=1: every test also checks the fill level (FillWatch). start() is
shared with test_cdc_async_fifo_commit (WR_COUNT=0, no fill level): the WR_COUNT env says which build runs."""

import os
import random

import cocotb
import pytest
from cocotb.triggers import Combine, FallingEdge, ReadOnly, RisingEdge
from cocotb.utils import get_sim_time
from common.clocks import PROFILES, profile, start_clock
from common.runner import run_cocotb
from common.scoreboard import Scoreboard

RUNTIME_PARAMS = ("ratio",)
# Build parameters, passed to the simulation via env.
WIDTH = int(os.environ.get("WIDTH", "32"))
SYNC_STAGES = int(os.environ.get("SYNC_STAGES", "2"))


def depth() -> int:
    return 2 ** int(os.environ["DEPTH_LOG2"])


def jitter() -> int:
    return int(os.environ["JITTER"])


def wr_count_built() -> bool:
    """The build's WR_COUNT, passed via env by every runner that uses start() (no default: a runner that
    forgets it fails here instead of skipping or wrongly running FillWatch)."""
    return {"0": False, "1": True}[os.environ["WR_COUNT"]]


class Pulses:
    """Counts overflow / underflow pulses for the whole test."""

    def __init__(self, dut) -> None:
        self.overflow = 0
        self.underflow = 0
        cocotb.start_soon(self._count(dut.wr_clk, dut.overflow, "overflow"))
        cocotb.start_soon(self._count(dut.rd_clk, dut.underflow, "underflow"))

    async def _count(self, clk, sig, name: str) -> None:
        while True:
            await RisingEdge(clk)
            await ReadOnly()
            if sig.value:
                setattr(self, name, getattr(self, name) + 1)


class FillWatch:
    """wr_count against the true fill level, on every write edge: never below it (the write side sees
    the read pointer late, so it may only be above), full == (wr_count == depth) and wr_count == depth
    while busy. The true level counts the words taken (wr_fire) and popped (rd_fire) at each edge,
    sampled after the falling edge where the tests drive the enables; a reset empties the FIFO, so both
    counts restart while busy."""

    def __init__(self, dut) -> None:
        self.dut = dut
        self.writes = 0
        self.pops = 0
        self.checked = 0
        cocotb.start_soon(self._wr())
        cocotb.start_soon(self._rd())

    def busy(self) -> bool:
        return bool(self.dut.wr_rst_busy.value or self.dut.rd_rst_busy.value or self.dut.rst.value)

    async def _rd(self) -> None:
        while True:
            await FallingEdge(self.dut.rd_clk)
            await ReadOnly()
            fire = bool(self.dut.g_portable.rd_fire.value)
            await RisingEdge(self.dut.rd_clk)
            self.pops += fire

    async def _wr(self) -> None:
        dut = self.dut
        while True:
            await FallingEdge(dut.wr_clk)
            await ReadOnly()
            fire = bool(dut.g_portable.wr_fire.value)
            await RisingEdge(dut.wr_clk)
            self.writes += fire
            await ReadOnly()
            count = int(dut.wr_count.value)
            if dut.wr_rst_busy.value:
                assert count == depth(), f"wr_count {count} while busy, expected {depth()}"
            if self.busy():
                self.writes = self.pops = 0
                continue
            level = self.writes - self.pops
            g = dut.g_portable
            assert count >= level, (
                f"wr_count {count} below the fill level {level} ({self.writes} taken, {self.pops} popped; "
                f"wbin {int(g.wbin_q.value)}, rbin {int(g.rbin_q.value)})"
            )
            assert bool(dut.full.value) == (count == depth()), f"full {int(dut.full.value)}, wr_count {count}"
            self.checked += 1


async def start(dut) -> Pulses:
    """Inputs and reset first, then the clocks; power-up reset held long enough (see the module
    header); wait for both busy flags."""
    wr_ps, rd_ps, jit = profile()
    dut.wr_en.value = 0
    dut.rd_en.value = 0
    dut.din.value = 0
    dut.rst.value = 1
    start_clock(dut.wr_clk, wr_ps, jit)
    start_clock(dut.rd_clk, rd_ps, jit)
    for _ in range(2 * SYNC_STAGES + 4):
        await RisingEdge(dut.wr_clk)
        await RisingEdge(dut.rd_clk)
    await FallingEdge(dut.wr_clk)
    assert dut.full.value, "full must be 1 during reset (like XPM FULL_RESET_VALUE=1)"
    dut.rst.value = 0
    await wait_not_busy(dut)
    if wr_count_built():
        FillWatch(dut)
    return Pulses(dut)


async def wait_not_busy(dut, limit: int = 100) -> None:
    for _ in range(limit):
        await RisingEdge(dut.wr_clk)
        await ReadOnly()
        if not dut.wr_rst_busy.value and not dut.rd_rst_busy.value:
            return
    raise AssertionError("reset handshake never finished (busy stuck high)")


async def writer(dut, words: list[int], sb: Scoreboard, p: float = 1.0) -> None:
    """Write when full and wr_rst_busy are low (both registered, stable at the falling edge)."""
    pending = list(words)
    while pending:
        await FallingEdge(dut.wr_clk)
        if not dut.full.value and not dut.wr_rst_busy.value and random.random() < p:
            dut.wr_en.value = 1
            dut.din.value = pending[0]
            sb.push(pending.pop(0))
        else:
            dut.wr_en.value = 0
    await FallingEdge(dut.wr_clk)
    dut.wr_en.value = 0


async def reader(dut, sb: Scoreboard, count: int, p: float = 1.0) -> None:
    """FWFT read: dout is valid while empty is low; rd_en pops it at the next edge. Also checks
    that dout holds still while a valid word is not popped."""
    held = None
    while sb.checked < count:
        await FallingEdge(dut.rd_clk)
        if dut.empty.value:
            dut.rd_en.value = 0
            held = None
            continue
        word = int(dut.dout.value)
        assert held is None or word == held, f"FWFT dout changed without rd_en: {held:#x} -> {word:#x}"
        if random.random() < p:
            dut.rd_en.value = 1
            sb.pop_check(word)
            held = None
        else:
            dut.rd_en.value = 0
            held = word
    await FallingEdge(dut.rd_clk)
    dut.rd_en.value = 0


async def traffic(dut, n: int, p_wr: float, p_rd: float, name: str) -> Scoreboard:
    sb = Scoreboard(name)
    words = [random.getrandbits(WIDTH) for _ in range(n)]
    await Combine(cocotb.start_soon(writer(dut, words, sb, p_wr)), cocotb.start_soon(reader(dut, sb, n, p_rd)))
    sb.check_empty()
    return sb


@cocotb.test(timeout_time=5, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_random_traffic(dut):
    """Random enables on both sides: every word arrives once, in order; no overflow/underflow
    when the protocol is respected."""
    pulses = await start(dut)
    await traffic(dut, 2000, 0.7, 0.6, "random")
    await traffic(dut, 500, 1.0, 0.3, "writer-fast")  # mostly full
    await traffic(dut, 500, 0.3, 1.0, "reader-fast")  # mostly empty
    assert pulses.overflow == 0 and pulses.underflow == 0, (pulses.overflow, pulses.underflow)


@cocotb.test(timeout_time=5, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_fill_drain(dut):
    """Without reads the FIFO takes exactly 2**DEPTH_LOG2 words, then drains them in order."""
    await start(dut)
    sb = Scoreboard("fill")
    accepted = 0
    for _ in range(4 * depth() + 20):
        await FallingEdge(dut.wr_clk)
        if dut.full.value:
            dut.wr_en.value = 0
            continue
        word = random.getrandbits(WIDTH)
        dut.wr_en.value = 1
        dut.din.value = word
        sb.push(word)
        accepted += 1
    assert accepted == depth(), f"accepted {accepted} words, depth is {depth()}"
    await ReadOnly()
    assert int(dut.wr_count.value) == depth(), f"wr_count {int(dut.wr_count.value)} when full"
    await reader(dut, sb, depth())
    sb.check_empty()
    for _ in range(SYNC_STAGES + 4):
        await RisingEdge(dut.wr_clk)
    await ReadOnly()
    assert dut.empty.value and not dut.full.value, "flags after drain"
    assert int(dut.wr_count.value) == 0, f"wr_count {int(dut.wr_count.value)} after drain"


@cocotb.test(timeout_time=5, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_overflow_underflow(dut):
    """Writes while full and reads while empty are rejected, each pulsing overflow/underflow
    once; rejected words never appear."""
    pulses = await start(dut)
    sb = Scoreboard("ovf")
    await writer(dut, [random.getrandbits(WIDTH) for _ in range(depth())], sb)
    for _ in range(5):  # attempt writes while full
        await FallingEdge(dut.wr_clk)
        assert dut.full.value
        dut.wr_en.value = 1
        dut.din.value = random.getrandbits(WIDTH)
    await FallingEdge(dut.wr_clk)
    dut.wr_en.value = 0
    await reader(dut, sb, depth())
    sb.check_empty()
    for _ in range(SYNC_STAGES + 4):
        await FallingEdge(dut.rd_clk)
    for _ in range(4):  # attempt reads while empty
        await FallingEdge(dut.rd_clk)
        assert dut.empty.value
        dut.rd_en.value = 1
    await FallingEdge(dut.rd_clk)
    dut.rd_en.value = 0
    for _ in range(3):
        await RisingEdge(dut.rd_clk)
        await RisingEdge(dut.wr_clk)
    assert pulses.overflow == 5, f"overflow pulses: {pulses.overflow}"
    assert pulses.underflow == 4, f"underflow pulses: {pulses.underflow}"


@cocotb.test(timeout_time=5, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_latency_bound(dut):
    """A single write into an empty FIFO is visible (empty low) within SYNC_STAGES+3 rd edges."""
    await start(dut)
    for _ in range(20):
        await FallingEdge(dut.wr_clk)
        dut.wr_en.value = 1
        dut.din.value = word = random.getrandbits(WIDTH)
        await RisingEdge(dut.wr_clk)  # accepted here
        dut.wr_en.value = 0
        edges = 0
        while True:
            await RisingEdge(dut.rd_clk)
            edges += 1
            await ReadOnly()
            if not dut.empty.value:
                break
            assert edges < 20, "word never became visible"
        assert int(dut.dout.value) == word
        assert edges <= SYNC_STAGES + 3 + jitter(), f"latency {edges} rd edges"
        await FallingEdge(dut.rd_clk)
        dut.rd_en.value = 1
        await FallingEdge(dut.rd_clk)
        dut.rd_en.value = 0
        for _ in range(SYNC_STAGES + 4):
            await RisingEdge(dut.wr_clk)


@cocotb.test(timeout_time=5, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_reset_mid_traffic(dut):
    """1-cycle rst while busy with data: enables are ignored (and pulse overflow/underflow) until
    both busy flags drop; afterwards the FIFO is empty and no pre-reset word ever appears."""
    pulses = await start(dut)
    sb = Scoreboard("pre")
    words = [random.getrandbits(WIDTH) for _ in range(depth())]
    await writer(dut, words, sb)  # leave data inside

    await FallingEdge(dut.wr_clk)
    dut.rst.value = 1
    dut.wr_en.value = 1
    dut.din.value = 0xDEAD
    await FallingEdge(dut.wr_clk)
    dut.rst.value = 0
    assert dut.full.value, "full must be 1 during reset (like XPM FULL_RESET_VALUE=1)"
    rejected_wr = 2  # the edge with rst high, and the next edge (wr_en still high, busy already set)
    while True:  # keep trying to write while wr_rst_busy (registered: its falling-edge value holds)
        await FallingEdge(dut.wr_clk)
        if not dut.wr_rst_busy.value:
            dut.wr_en.value = 0
            break
        dut.din.value = random.getrandbits(WIDTH)
        rejected_wr += 1

    rejected_rd = 0
    while True:  # rd side may still be busy; reads must be ignored too
        await FallingEdge(dut.rd_clk)
        if not dut.rd_rst_busy.value:
            dut.rd_en.value = 0
            break
        dut.rd_en.value = 1
        rejected_rd += 1
    await wait_not_busy(dut)
    for _ in range(SYNC_STAGES + 3):
        await RisingEdge(dut.rd_clk)
    await ReadOnly()
    assert dut.empty.value, "FIFO not empty after reset"
    assert not dut.full.value, "FIFO full after reset"
    assert pulses.overflow == rejected_wr, f"{pulses.overflow} overflow pulses for {rejected_wr} rejected writes"
    assert pulses.underflow == rejected_rd, f"{pulses.underflow} underflow pulses for {rejected_rd} rejected reads"

    await traffic(dut, 300, 0.7, 0.7, "post-reset")  # a stale word would break the order


async def reset_storm(dut, commit: bool, pulses_n: int = 1000) -> None:
    """Traffic under reset pulses of 1..3 wr cycles at any time, many in the tail of a reset handshake (the
    request already dropped, the previous ack still high): such a pulse must wait for that ack and then run
    a whole handshake of its own. Started at once, the old ack ended it after one cycle, the read side could
    miss it and read words that were never written (formal, audit/16 S5). Each word is its serial number:
    every read is a written (with commit: committed) word, later than the read before it, and the next one
    unless the words between were dropped by a reset or a rollback (then it is the first word after it).
    With commit the writer sends units of 1..depth words ending in a commit or a rollback."""
    g = dut.g_portable
    rng = random.Random(random.getrandbits(32))
    st = {"serial": 0, "committed": 0, "reads": 0, "jumps": 0, "tail": 0, "stop": False}
    ep_start = {0}

    async def monitor() -> None:
        """At each wr edge, from the inputs the drivers set at the falling edge: the serial, commit and
        epoch bookkeeping (a clear drops every unread word; a rollback the uncommitted ones)."""
        while True:
            await FallingEdge(dut.wr_clk)
            await ReadOnly()
            fire = bool(g.wr_fire.value)
            clr = bool(g.wr_clr.value)
            rollback = commit and bool(dut.wr_rollback.value)
            do_commit = commit and bool(dut.wr_commit.value)
            await RisingEdge(dut.wr_clk)
            nxt = st["serial"] + fire
            if clr:
                ep_start.add(st["serial"])
                st["committed"] = st["serial"]
            elif rollback:
                ep_start.add(nxt)
            elif do_commit:
                st["committed"] = nxt
            st["serial"] = nxt

    async def writer() -> None:
        left = 0
        while not st["stop"]:
            await FallingEdge(dut.wr_clk)
            dut.wr_commit.value = 0
            dut.wr_rollback.value = 0
            if commit and left == 0:
                left = rng.randint(1, depth())
            if not dut.full.value and not dut.wr_rst_busy.value and rng.random() < 0.7:
                dut.wr_en.value = 1
                dut.din.value = st["serial"]
                left -= 1
                if commit and left == 0:
                    end = rng.choice(("wr_commit", "wr_commit", "wr_rollback"))
                    getattr(dut, end).value = 1
            else:
                dut.wr_en.value = 0
        await FallingEdge(dut.wr_clk)
        dut.wr_en.value = 0
        dut.wr_commit.value = 0
        dut.wr_rollback.value = 0

    async def reader() -> None:
        """empty and rd_rst_busy are registered: at the falling edge they hold until the next rising one, so
        rd_en set here pops exactly when both are low. rd_en is also set while busy (rejected reads)."""
        last = None
        while not st["stop"]:
            await FallingEdge(dut.rd_clk)
            if rng.random() >= 0.7:
                dut.rd_en.value = 0
                continue
            dut.rd_en.value = 1
            if dut.empty.value or dut.rd_rst_busy.value:
                continue
            tag = int(dut.dout.value)
            limit = st["committed"] if commit else st["serial"]
            assert tag < limit, f"read word {tag}: never written{' or committed' if commit else ''} (next {limit})"
            if last is not None:
                assert tag > last, f"read word {tag} after {last}: out of order or twice"
                if tag != last + 1:
                    assert tag in ep_start, f"words {last + 1}..{tag - 1} lost without a reset or a rollback"
                    st["jumps"] += 1
            else:
                assert tag == 0 or tag in ep_start, f"first read {tag} skipped words"
            last = tag
            st["reads"] += 1
        await FallingEdge(dut.rd_clk)
        dut.rd_en.value = 0

    async def pulser() -> None:
        for _ in range(pulses_n):
            mode = rng.choice(("random", "tail", "tail", "after", "after"))
            # "tail" right away: the previous pulse's handshake is still running; "after" often right away too
            # (a tail pulse, a write as busy drops, then a pulse: the sequence formal found); else traffic
            wait = 0 if mode == "tail" or (mode == "after" and rng.random() < 0.5) else rng.randint(0, 150)
            for _ in range(wait):
                await FallingEdge(dut.wr_clk)
            if mode != "random":
                # registered state after a wr edge holds until the next one: rst set at the falling edge in
                # between is sampled in exactly that state. A tail pulse comes 0..3 edges into the tail (while it
                # lasts): fixed clock ratios would otherwise always put it at the same phase to the rd clock.
                skip = rng.randint(0, 3)
                for _ in range(200):
                    await RisingEdge(dut.wr_clk)
                    await ReadOnly()
                    tail = not g.rst_req_q.value and g.ack_s.value
                    if mode == "tail" and tail and skip:
                        skip -= 1
                        continue
                    if (mode == "tail" and tail) or (mode == "after" and not dut.wr_rst_busy.value):
                        break
            await FallingEdge(dut.wr_clk)
            st["tail"] += bool(not g.rst_req_q.value and g.ack_s.value)
            dut.rst.value = 1
            for _ in range(1 if mode != "random" else rng.choice((1, 1, 2, 3))):
                await FallingEdge(dut.wr_clk)
            dut.rst.value = 0
        st["stop"] = True

    cocotb.start_soon(monitor())
    tasks = [cocotb.start_soon(c()) for c in (writer, reader, pulser)]
    await Combine(*tasks)
    dut.rd_en.value = 0
    await wait_not_busy(dut)
    dut._log.info(f"reset storm: {pulses_n} pulses ({st['tail']} in a handshake's tail), {st['reads']} reads, "
                  f"{st['jumps']} over dropped words")  # fmt: skip
    assert st["tail"] >= pulses_n // 5, f"only {st['tail']} pulses in a handshake's tail"
    assert st["reads"] >= 100 and st["jumps"] >= 1, (st["reads"], st["jumps"])


@cocotb.test(timeout_time=50, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_reset_storm(dut):
    """Reset pulses at any time, also during a reset handshake (reset_storm); afterwards the FIFO is empty
    and plain traffic runs clean (a stale word would break its order)."""
    await start(dut)
    await reset_storm(dut, commit=False)
    for _ in range(SYNC_STAGES + 3):
        await RisingEdge(dut.rd_clk)
    await ReadOnly()
    assert dut.empty.value, "FIFO not empty after the storm"
    await traffic(dut, 300, 0.7, 0.7, "post-storm")


@cocotb.test(timeout_time=5, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_gray_one_bit_step(dut):
    """Gray pointers change by exactly one bit per step, wrap included."""
    await start(dut)
    steps = {"wgray_q": 0, "rgray_q": 0}

    async def watch(clk, name: str):
        sig = getattr(dut.g_portable, name)
        prev = int(sig.value)
        while True:
            await RisingEdge(clk)
            await ReadOnly()
            cur = int(sig.value)
            if cur != prev:
                assert bin(cur ^ prev).count("1") == 1, f"{name}: {prev:#x} -> {cur:#x}"
                steps[name] += 1
            prev = cur

    cocotb.start_soon(watch(dut.wr_clk, "wgray_q"))
    cocotb.start_soon(watch(dut.rd_clk, "rgray_q"))
    await traffic(dut, 4 * depth() + 50, 0.8, 0.8, "gray")
    assert min(steps.values()) > 2 * depth(), f"pointers did not wrap: {steps}"


@cocotb.test(timeout_time=5, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_capacity_after_wrap(dut):
    """Exactly 2**DEPTH_LOG2 words fit whatever the pointer position: the read pointer is moved
    to a random offset (and around the wrap) before each fill, not only to 0 after reset."""
    await start(dut)
    for _ in range(6):
        await traffic(dut, random.randint(1, 2 * depth() - 1), 1.0, 1.0, "move pointers")
        for _ in range(2 * SYNC_STAGES + 6):  # let the read pointer reach the write side
            await RisingEdge(dut.wr_clk)
        sb = Scoreboard("fill")
        accepted = 0
        for _ in range(4 * depth() + 20):
            await FallingEdge(dut.wr_clk)
            if dut.full.value:
                dut.wr_en.value = 0
                continue
            word = random.getrandbits(WIDTH)
            dut.wr_en.value = 1
            dut.din.value = word
            sb.push(word)
            accepted += 1
        assert accepted == depth(), f"accepted {accepted} words at a non-zero offset, depth is {depth()}"
        await reader(dut, sb, depth())
        sb.check_empty()


@cocotb.test(timeout_time=5, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_wr_count_bound(dut):
    """A producer that reads wr_count once and then writes depth - wr_count words without looking at
    full again (the mailbox's MBOX_SPACE) never loses one, whatever the reader does meanwhile. Each
    round reads the count at a random moment, then writes on random cycles; the reader's rate changes
    per round (stopped included), so rounds find the FIFO empty, partly full and full. Rounds go on until
    at least 300 rounds, more than 300 words and all three fill states at the count have been seen (a
    fixed 300 rounds wrote only 298 words with seed 1111410980)."""
    pulses = await start(dut)
    sb = Scoreboard("space")
    total = 0
    done = False
    p_rd = 0.4

    async def drain() -> None:
        held = None
        while not done or sb.checked < total:
            await FallingEdge(dut.rd_clk)
            if dut.empty.value or random.random() >= p_rd:
                dut.rd_en.value = 0
                held = None if dut.empty.value else int(dut.dout.value)
                continue
            word = int(dut.dout.value)
            assert held is None or word == held, "FWFT dout changed without rd_en"
            dut.rd_en.value = 1
            sb.pop_check(word)
            held = None
        await FallingEdge(dut.rd_clk)
        dut.rd_en.value = 0

    rd = cocotb.start_soon(drain())
    rounds = 0
    seen = set()  # fill state at the count: empty, partly full, full
    while rounds < 300 or total <= 300 or len(seen) < 3:
        assert rounds < 3000, f"3000 rounds: {total} words, fill states seen {sorted(seen)}"
        rounds += 1
        p_rd = random.choice([0.0, 0.0, 0.1, 0.5, 1.0])
        for _ in range(random.randint(0, 6)):
            await FallingEdge(dut.wr_clk)
            dut.wr_en.value = 0
        await FallingEdge(dut.wr_clk)
        space = depth() - int(dut.wr_count.value)
        seen.add("empty" if space == depth() else "full" if space == 0 else "partly")
        for _ in range(space):
            dut.wr_en.value = 0
            while random.random() < 0.3:
                await FallingEdge(dut.wr_clk)
            word = random.getrandbits(WIDTH)
            dut.wr_en.value = 1
            dut.din.value = word
            sb.push(word)
            total += 1
            await FallingEdge(dut.wr_clk)
        dut.wr_en.value = 0
    done = True
    p_rd = 1.0
    await rd
    sb.check_empty()
    assert pulses.overflow == 0, f"{pulses.overflow} writes lost although wr_count gave room"
    assert len(seen) == 3 and total > 300, f"fill states seen {sorted(seen)}, {total} words"


@cocotb.test(timeout_time=5, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_throughput(dut):
    """Both sides enabled every cycle: 1 word/cycle on each side, i.e. at least 95 % of the
    slower clock's word rate (module header). Checked at the minimum depth (16)."""
    wr_ps, rd_ps, _ = profile()
    await start(dut)
    n = 400
    sb = Scoreboard("rate")
    words = [random.getrandbits(WIDTH) for _ in range(n)]
    t0 = get_sim_time("ps")
    await Combine(cocotb.start_soon(writer(dut, words, sb)), cocotb.start_soon(reader(dut, sb, n)))
    elapsed = get_sim_time("ps") - t0
    rate = n * max(wr_ps, rd_ps) / elapsed
    dut._log.info(f"throughput: depth {depth()}, {rate:.3f} of the slower side's word rate")
    assert rate >= 0.95, f"throughput {rate:.3f} of the slower side's rate, documented >= 0.95"


# (DEPTH_LOG2, WIDTH, SYNC_STAGES) at the minimum depth 16: the default synchronizer, and the
# longest pointer round trip the contract covers (3 stages) with 64-bit words.
@pytest.mark.parametrize("ratio", list(PROFILES))
@pytest.mark.parametrize("jitter", [0, 1], ids=["nojit", "jit"])
@pytest.mark.parametrize("depth_log2, width, sync_stages", [(4, 32, 2), (4, 64, 3)], ids=["d16s2", "d16w64s3"])
def test_cdc_async_fifo(depth_log2, width, sync_stages, jitter, ratio):
    run_cocotb(
        toplevel="cdc_async_fifo",
        filelists=["common.f"],
        test_module="test_cdc_async_fifo",
        parameters={"WIDTH": width, "DEPTH_LOG2": depth_log2, "SYNC_STAGES": sync_stages, "WR_COUNT": 1},
        defines={"HFT_SIM_CDC_JITTER": 1} if jitter else {},
        extra_env={
            "DEPTH_LOG2": depth_log2,
            "JITTER": jitter,
            "RATIO": ratio,
            "WIDTH": width,
            "SYNC_STAGES": sync_stages,
            "WR_COUNT": 1,
        },  # fmt: skip
    )

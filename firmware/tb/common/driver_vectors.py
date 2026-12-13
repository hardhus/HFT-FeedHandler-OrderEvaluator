"""ReplayDevice scripts of the C++ driver's load (audit/20 S4, decision 5): for each scenario's configuration, its
`cfg` lines (cfg_vectors.py) and the whole register sequence of the software contract after reset (core README), in
the order the driver must play it. ReplayDevice rejects any other write, so the C++ side holds no second golden.

The sequence is written here from the contract, with the register values from the csr_env objects' writes() (the
same ones the RTL tests drive). The device's answers come from the models where they decide: RULE_STATUS from
model.strategy.static_error, TX_STATUS from model.order.tx_config_errors. Every scenario loads without an error (the
error paths are gmock tests): its rules and template are checked valid here.

The counter scenario (counter_scenarios) reads the counters after a load: the live ones (HI, LO, HI) and two STATS
snapshots by the protocol, every snapshot register in address order. The answers are chosen, not modelled: each
register's value is its own (no two equal, LO and HI differ, LO above 2^31), so the C++ test can tell which register
landed in which member; it takes the expected values from the script's answers.

Format: replay_vectors.py's (memory, csr_w, csr_r, end) with the cfg lines after memory.
Usage: python firmware/tb/common/driver_vectors.py <out dir>   writes <out dir>/<scenario>.vec (firmware/tb on
PYTHONPATH)
"""

import random
import sys
from dataclasses import replace
from pathlib import Path

from model.csr import addr
from model.itch import Bitmap
from model.net import ip_int
from model.order import TxConfig, template, tx_config_errors
from model.strategy import PriceMode, PriceOp, QtyMode, Rule, static_error

from common.cfg_vectors import OrderPath, cfg_lines
from common.csr_env import (
    COMMANDS,
    LOCATE_ALLOW,
    RISK_CTRL,
    SINGLE,
    SNAP_NAMES,
    STATS_CTRL,
    STATS_SEQ,
    SYMBOL,
    TX_CTRL,
    FeedCfg,
    LimCfg,
    NetCfg,
    RuleCfg,
    TxCfg,
)
from common.feed_chain import FEED, FEED_IP, FEED_PORT, LOCAL_MAC

CORE_ID = 0x4846_5431
VERSION = 0x0005_0005
ENTRY_BYTES = 128
N_RULES = 8


def model_rule(r: RuleCfg) -> Rule:
    offset = r.offset - (1 << 32) if r.offset >> 31 else r.offset  # RULE_OFFSET is s32
    return Rule(bool(r.enable), r.msg_mask, r.locate, r.side_match, PriceOp(r.price_ge), r.threshold, r.min_shares,
                r.action_side, QtyMode(r.qty_min), r.qty, PriceMode(r.price_mode), offset, r.tif)  # fmt: skip


def load_lines(iova: int, net: NetCfg, symbols: set[int], ring_log2: int, feed: FeedCfg,
               order: OrderPath | None, resync: bool = False) -> list[str]:  # fmt: skip
    out = [f"memory {iova:x} {ENTRY_BYTES << ring_log2:x}", *cfg_lines(net, symbols, ring_log2, feed, order, resync)]

    def w(a: int, d: int) -> None:
        out.append(f"csr_w {a:x} {d & 0xFFFF_FFFF:x}")

    def r(a: int, d: int) -> None:
        out.append(f"csr_r {a:x} {d:x}")

    def words(base: int, locates: set[int] | frozenset[int]) -> None:
        bm = Bitmap()
        for loc in locates:
            bm.set(loc)
        for i, word in enumerate(bm.words):
            w(base + 4 * i, word)

    # 1. ID and VERSION, RESET_SEEN = 0
    r(addr("GLOBAL.ID"), CORE_ID)
    r(addr("GLOBAL.VERSION"), VERSION)
    w(addr("GLOBAL.RESET_SEEN"), 0)
    # 2. NET; 3. every SYMBOL word
    for a, d in net.writes():
        w(a, d)
    w(addr("NET.NET_COMMIT"), 1)
    words(SYMBOL.addr, symbols)
    # 4. the ring (host rules 1, 6, 8): not busy, CONS_IDX = 0, base, size, enable, then enable_err. ReplayDevice
    # takes CONS_IDX at any time (it is not a step), so its place before the enable is checked by the gmock test.
    r(addr("RING.RING_BUSY"), 0)
    w(addr("RING.RING_BASE_LO"), iova & 0xFFFF_F000)
    w(addr("RING.RING_BASE_HI"), iova >> 32)
    w(addr("RING.RING_SIZE_LOG2"), ring_log2)
    w(addr("RING.RING_CTRL"), 1)
    r(addr("RING.RING_STATUS"), 0)
    # 5. FEED with ITCH_CTRL; 6. both commits in effect
    for a, d in feed.writes():
        w(a, d)
    w(addr("FEED.FEED_COMMIT"), 1 | int(resync) << 1)  # one write: commit, and resync if asked
    r(addr("NET.NET_STATUS"), 0)
    r(addr("FEED.FEED_STATUS"), 0)
    if order is not None:
        # 7. the order path, kill still 1
        for a, d in order.limits.writes():
            w(a, d)
        w(COMMANDS["RISK_COMMIT"], 1)
        words(LOCATE_ALLOW.addr, order.locate_allow)
        w(COMMANDS["BUDGET_ADD"], order.budget)
        status, armed = (1 << N_RULES) - 1, 0  # every rule has an error after reset
        for n, rule in sorted(order.rules.items()):
            w(addr("STRATEGY.RULE_SEL"), n)
            for a, d in rule.writes():
                w(a, d)
            w(COMMANDS["RULE_COMMIT"], 1)
            assert not static_error(model_rule(rule)), f"rule {n} must load"
            status &= ~(1 << n)
            r(addr("STRATEGY.RULE_STATUS"), status)
            armed |= 1 << n
        if armed:
            w(COMMANDS["RULE_ARM"], armed)
        tx = order.tx
        for a, d in tx.writes():
            w(a, d)
        w(COMMANDS["TX_COMMIT"], 1)
        assert not tx_config_errors(TxConfig(tx.template, tx.display, tx.capacity, tx.ise, tx.cross_type))
        r(addr("TX.TX_STATUS"), 1)  # cfg_valid
        assert order.userref != 0
        w(COMMANDS["USERREF"], order.userref)
        r(addr("TX.TX_STATUS"), 1)  # cfg_valid, userref_ignored 0 (kill 1, nothing queued, not 0)
        w(TX_CTRL, 1)
        # 8. kill released last
        w(RISK_CTRL, 0)
    r(addr("GLOBAL.RESET_SEEN"), 0)
    out.append("end")
    return out


NET = NetCfg(rx_en=1, mac=int(LOCAL_MAC.replace(":", ""), 16),
             ip=(ip_int(FEED_IP),) + (0,) * 7, port=(FEED_PORT,) + (0,) * 7,
             en=(1,) + (0,) * 7)  # fmt: skip
LIMITS = LimCfg(max_qty=999_999, max_notional=(1 << 64) - 1, refill=1, period=1, burst=1000)
TX = TxCfg(template(), ord("Y"), ord("P"), ord("N"), ord("N"))
RULE = RuleCfg(enable=1, msg_mask=0b001, locate=5, side_match=0b11, threshold=0xFFFF_FFFF, qty=100, tif=ord("0"))


def rules(ns: list[int]) -> dict[int, RuleCfg]:
    """Valid rules that differ in every field the driver packs."""
    out = {}
    for k, n in enumerate(ns):
        out[n] = RuleCfg(enable=k & 1 ^ 1, msg_mask=1 + k % 7, locate=100 + n, side_match=k % 4, price_ge=k & 1,
                         threshold=0x1000 * (k + 1), min_shares=k, action_side=k % 3, qty_min=k >> 1 & 1,
                         qty=10 * (k + 1), price_mode=0, offset=(-k) & 0xFFFF_FFFF, tif=b"035E"[k % 4])  # fmt: skip
    return out


def scenarios() -> dict[str, list[str]]:
    rng = random.Random(20)
    big = 0x0000_0001_0000_0000  # above 4 GiB: RING_BASE_HI is used
    order = OrderPath(LIMITS, TX, userref=1, budget=1000, locate_allow=frozenset({5}))
    return {
        # No order path: steps 7 and 8 are skipped, kill stays 1. A small ring below 4 GiB.
        "feed_only": load_lines(0x2000_0000, NET, {5, 70}, 4, FEED, None),
        # The expected sequence number set at the load (resync_learn 0, a value above 2^32).
        "feed_resync": load_lines(
            0x2000_0000, NET, {5}, 4, replace(FEED, resync_learn=0, resync_seq=0x1_0000_0005), None, resync=True
        ),  # fmt: skip
        # An order path without rules: no RULE_* write at all.
        "order_no_rules": load_lines(big, NET, {5}, 6, FEED, order),
        "one_rule": load_lines(big, NET, {5}, 6, FEED, OrderPath(LIMITS, TX, 1, 1000, frozenset({5}), {0: RULE})),
        # Random NET and FEED (every filter, every field), rules in three slots, a large bitmap.
        "three_rules": load_lines(
            big + 0x10_0000,
            NetCfg.random(rng),
            set(range(0, 0x10000, 97)),
            10,
            FeedCfg.random(rng),
            OrderPath(
                LimCfg.random(rng), TX, 0x7FFF_FFFF, 0xFFFF_FFFF, frozenset(range(3, 0x10000, 1009)), rules([0, 3, 7])
            ),
        ),  # fmt: skip
        "all_rules": load_lines(
            big, NET, {5}, 16, FEED, OrderPath(LIMITS, TX, 2, 1, frozenset({0xFFFF}), rules(list(range(N_RULES))))
        ),  # fmt: skip
    }


LIVE = ("RING.RING_WRITTEN", "RING.RING_BRESP_ERR", "TX.MBOX_DROP")  # the driver's read order
# The one-word snapshot registers, per snapshot: every field bit is 1 in one of the two, 0 in the other.
SINGLE_VALUES = (
    {"FEED.FEED_STATE": 0b01, "RING.RING_ORDER_QUEUED": 0x15, "STRATEGY.RULE_ARMED": 0xA5, "RISK.BUDGET": 0xFFFF_FFFE},
    {"FEED.FEED_STATE": 0b10, "RING.RING_ORDER_QUEUED": 0x0A, "STRATEGY.RULE_ARMED": 0x5A, "RISK.BUDGET": 0x0000_0001},
)  # fmt: skip


def snap_addr(name: str) -> int:
    return addr(name) if name in SINGLE else addr(f"{name}.LO")


def counter_lines() -> list[str]:
    """feed_only's load, the live counters (RING_BRESP_ERR's LO wraps between its two HI reads: one more round),
    then two snapshots: the first waits two reads and STATS_SEQ wraps to 0, the second lands on the first read."""
    out = load_lines(0x2000_0000, NET, {5}, 4, FEED, None)[:-1]  # without its end

    def r(a: int, d: int) -> None:
        out.append(f"csr_r {a:x} {d:x}")

    for k, name in enumerate(LIVE):
        lo, hi = addr(f"{name}.LO"), addr(f"{name}.HI")
        h = 0x10 + k
        if name == "RING.RING_BRESP_ERR":
            r(hi, h), r(lo, 0xFFFF_FFFF), r(hi, h + 1)
            h += 1
        r(hi, h), r(lo, 0x8000_0100 + k), r(hi, h)
    assert set(SINGLE) == set(SINGLE_VALUES[0]) == set(SINGLE_VALUES[1])
    names = sorted(SNAP_NAMES, key=snap_addr)
    for k, (before, waits, after) in enumerate(((0xFFFF_FFFF, 2, 0), (0, 0, 1))):
        r(STATS_SEQ, before)
        out.append(f"csr_w {STATS_CTRL:x} 1")
        for _ in range(waits):
            r(STATS_SEQ, before)
        r(STATS_SEQ, after)
        for i, n in enumerate(names):
            if n in SINGLE:
                r(addr(n), SINGLE_VALUES[k][n])
                continue
            r(addr(f"{n}.LO"), 0x8000_0000 | k << 8 | i)
            r(addr(f"{n}.HI"), (k + 1) << 8 | i)
    out.append("end")
    return out


def counter_scenarios() -> dict[str, list[str]]:
    return {"counters": counter_lines()}


def write(out: Path) -> None:
    out.mkdir(parents=True, exist_ok=True)
    for name, lines in (scenarios() | counter_scenarios()).items():
        (out / f"{name}.vec").write_text(
            "# generated by firmware/tb/common/driver_vectors.py; do not edit\n" + "\n".join(lines) + "\n",
            encoding="utf-8")  # fmt: skip


if __name__ == "__main__":
    write(Path(sys.argv[1]))

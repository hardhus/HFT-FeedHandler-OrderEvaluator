"""Vectors of hft::apps::ThresholdTaker's test (audit/24 S4): calls by hand for each reject reason and the reset, then
random ones, the impossible included, each with what the model (model/host_strategy.py) answers and its state after it. The C++ side holds no second golden:
software/tests/unit/threshold_taker_test.cpp reads software/tests/unit/taker_sample.vec, which this writes.

  new <locate> <slot> <threshold> <min_shares> <qty> <max_buy>   a new ThresholdTaker
  rule <field> ...                                  its rule(): hft::Rule's fields in order
  update <is_open> <command> <state>                command: 0 none, 1 arm, 2 disarm
  order <fate> <source> <rule> <reason> <qty> <ok> <state>       on_order(); ok 0: kStrategyOrder
  pause <state>, resume <state>, reset <state>      reset: after_reset()
  reconciled <ok> <state>                           ok 0: kRuleArmed
<state>: run, stopped_by, holds, held, spent. Numbers in hex without 0x; enums by the models' numbers.

Usage: python firmware/tb/common/taker_vectors.py <out file>   writes the sample (firmware/tb on PYTHONPATH)
"""

import random
import sys
from pathlib import Path

from model.host_strategy import Command, Fate, OrderEvent, TakerConfig, ThresholdTaker
from model.itch import PRICE_MAX
from model.order import PRICE_LIMIT_MAX, QTY_LIMIT, Source
from model.risk import Reason
from model.strategy import PriceMode, PriceOp, QtyMode, Rule

SAMPLE_FILE = Path(__file__).resolve().parents[3] / "software" / "tests" / "unit" / "taker_sample.vec"
STOCK = b"TEST    "
U32 = (1 << 32) - 1
STEPS = 100
CONFIGS = (
    TakerConfig(7, STOCK, 3, 10_000, 10, 100, 300),
    TakerConfig(7, STOCK, 0, 10_000, 0, 100, 350),  # room for a part of qty at the end
    TakerConfig(0xFFFF, STOCK, 7, PRICE_LIMIT_MAX, U32, QTY_LIMIT - 1, 1 << 40),
    TakerConfig(1, STOCK, 5, 1, 1, 1, 8),
    TakerConfig(7, STOCK, 3, 10_000, 10, 100, 99),  # never room
    TakerConfig(7, STOCK, 3, 10_000, 10, 100, 100),
    *(TakerConfig(0x1234, STOCK, slot, 0x12345678, 0x1ABCDEF0, 0x54321, 0x54321 * 6) for slot in range(8)),
)
assert all(c.threshold <= PRICE_MAX for c in CONFIGS)


def words(*values: int) -> str:
    return " ".join(f"{int(v):x}" for v in values)


def rule_line(r: Rule) -> str:
    return "rule " + words(
        r.enable, r.msg_mask, r.locate, r.side_match, r.price_op == PriceOp.GE, r.price_threshold, r.min_shares,
        r.action_side, r.qty_mode == QtyMode.MIN, r.qty, r.price_mode == PriceMode.THRESHOLD, r.price_offset, r.tif,
    )  # fmt: skip


def state(t: ThresholdTaker) -> str:
    return words(t.run, t.stopped_by, t.holds, t.exposure.held, t.exposure.spent)


def event(rng: random.Random, cfg: TakerConfig) -> OrderEvent:
    """Mostly the rule's own orders as it can send them; some rejects stop it for good, so they are rare."""
    qty = rng.choice((1, cfg.qty, rng.randint(1, cfg.qty)))
    kind = rng.random()
    if kind < 0.04:
        return OrderEvent(Fate.SENT, Source.RULE, cfg.slot, qty=rng.choice((0, cfg.qty + 1)))
    if kind < 0.10:
        return OrderEvent(Fate.SENT, Source.RULE, (cfg.slot + 1) % 8, qty=qty)
    if kind < 0.16:
        return OrderEvent(Fate.SENT, Source.HOST, cfg.slot, qty=qty)
    if kind < 0.60:
        return OrderEvent(Fate.SENT, Source.RULE, cfg.slot, qty=qty)
    stops = kind > 0.97
    reasons = (Reason.INVALID, Reason.LOCATE, Reason.QTY, Reason.NOTIONAL) if stops else (
        Reason.KILL, Reason.TX_OFF, Reason.BUDGET, Reason.RATE, Reason.TX_BUSY, Reason.RING_FULL)  # fmt: skip
    return OrderEvent(Fate.REJECTED, Source.RULE, cfg.slot, reason=rng.choice(reasons), qty=qty)


def accepts(call, *args) -> bool:
    try:
        call(*args)
    except ValueError:
        return False
    return True


class Script:
    def __init__(self, cfg: TakerConfig) -> None:
        self.cfg, self.t = cfg, ThresholdTaker(cfg)
        self.lines = [
            f"new {words(cfg.locate, cfg.slot, cfg.threshold, cfg.min_shares, cfg.qty, cfg.max_buy)}",
            rule_line(cfg.rule()),
        ]

    def _line(self, op: str, answer: str = "") -> None:
        self.lines.append(" ".join(filter(None, (op, answer, state(self.t)))))

    def update(self, is_open: bool) -> None:
        c = self.t.update(is_open)
        self._line("update", words(is_open, {None: 0, Command.ARM: 1, Command.DISARM: 2}[c]))

    def order(self, e: OrderEvent) -> None:
        ok = accepts(self.t.on_order, e)
        self._line("order", words(e.fate, e.source, e.rule, e.reason, e.qty, ok))

    def reject(self, reason: Reason) -> None:
        self.order(OrderEvent(Fate.REJECTED, Source.RULE, self.cfg.slot, reason=reason, qty=self.cfg.qty))

    def reconciled(self) -> None:
        self._line("reconciled", words(accepts(self.t.reconciled)))

    def call(self, op: str) -> None:
        {"pause": self.t.pause, "resume": self.t.resume, "reset": self.t.after_reset}[op]()
        self._line(op)


def rejected_twice(first: Reason, second: Reason) -> list[str]:
    """Two arm commands under way, both orders rejected; then what resume() brings back."""
    s = Script(CONFIGS[0])
    for is_open in (True, False, True):
        s.update(is_open)
    s.reject(first)
    s.reject(second)
    s.call("resume")
    s.update(True)
    return s.lines


def reset_while_armed() -> list[str]:
    s = Script(CONFIGS[0])
    s.update(True)
    s.call("reset")
    s.call("resume")  # before any update()
    s.update(True)
    return s.lines


def random_calls(seed: int, cfg: TakerConfig) -> list[str]:
    rng = random.Random(seed)
    s = Script(cfg)
    for _ in range(STEPS):
        op = rng.choices(("update", "order", "pause", "resume", "reconciled", "reset"), (50, 25, 4, 12, 8, 2))[0]
        if op == "update":
            s.update(rng.random() < 0.7)
        elif op == "order":
            s.order(event(rng, cfg))
        elif op == "reconciled":
            s.reconciled()
        else:
            s.call(op)
    return s.lines


def sample() -> list[str]:
    reasons = list(Reason)[1:]
    out = reset_while_armed()
    for first, second in zip(reasons, reasons[1:] + reasons[:1], strict=True):
        out += rejected_twice(first, second)
    return out + [ln for seed, cfg in enumerate(CONFIGS) for ln in random_calls(seed, cfg)]


def sample_text() -> str:
    return "# generated by firmware/tb/common/taker_vectors.py; do not edit\n" + "\n".join(sample()) + "\n"


if __name__ == "__main__":
    Path(sys.argv[1]).write_text(sample_text(), encoding="utf-8")

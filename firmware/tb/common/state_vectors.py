"""Vectors of hft::apps::TradingState's test (audit/24 S3): ring entries (model/ring.py) and calls, each with the state
the model (model/host_strategy.py) gives after it. The C++ side holds no second golden:
software/tests/unit/trading_state_test.cpp reads software/tests/unit/state_sample.vec, which this writes.

  new <locate> <stock>       a new TradingState
  entry <closed> <entry>     on_entry(entry), then closed()
  restart <closed>           restart(), then closed()
  confirm <closed>           confirm_open(), then closed()
Numbers in hex without 0x, the stock and the entries as hex pairs; closed is the number of the model's Closed.

Usage: python firmware/tb/common/state_vectors.py <out file>   writes the sample (firmware/tb on PYTHONPATH)
"""

import sys
from pathlib import Path

from model import desc_gen
from model.desc_gen import FLAG_OVERFLOW_BEFORE, Kind
from model.host_strategy import TradingState
from model.itch import Event
from model.ring import message_entry
from selftest.test_host_strategy_model import LOC, OTHER, STOCK, action, ev, listing, op_halt, system

SAMPLE_FILE = Path(__file__).resolve().parents[3] / "software" / "tests" / "unit" / "state_sample.vec"


class Script:
    def __init__(self) -> None:
        self.lines: list[str] = []

    def new(self, seq: int) -> None:
        self.state, self.seq = TradingState(LOC, STOCK), seq
        self.lines.append(f"new {LOC:x} {STOCK.hex()}")

    def _line(self, command: str, *words: str) -> None:
        self.lines.append(" ".join([command, f"{int(self.state.closed()):x}", *words]))

    def msg(self, *events: Event, overflow: bool = False) -> None:
        """Messages in sequence; overflow: entries were lost before the first one."""
        for e in events:
            if overflow:
                self.state.on_loss()
            self.state.on_message(self.seq, e)
            self._line("entry", message_entry(self.seq, 0, 0, FLAG_OVERFLOW_BEFORE * overflow, e).hex())
            self.seq, overflow = (self.seq + 1) % (1 << 64), False

    def gap(self, first_seq: int) -> None:
        self.state.on_gap(first_seq)
        first_seq %= 1 << 64
        missing = (first_seq - 2) % (1 << 64)
        self._line("entry", desc_gen.encode(Kind.GAP, seq=missing, first_seq=first_seq, gap=2).hex())

    def other_kind(self, kind: Kind, overflow: bool = False) -> None:
        if overflow:
            self.state.on_loss()
        self._line("entry", desc_gen.encode(kind, flags=FLAG_OVERFLOW_BEFORE * overflow).hex())

    def restart(self) -> None:
        self.state.on_loss()
        self._line("restart")

    def confirm(self) -> None:
        self.state.confirm_open()
        self._line("confirm")

    def open(self) -> int:
        """A day up to open; the seq of its S 'O'."""
        day = self.seq
        self.msg(system("O"), listing(), action("T"), system("Q"))
        assert self.state.is_open()
        return day


def sample() -> list[str]:
    s = Script()
    # Every condition in turn, then what closes it and what does not.
    s.new(100)
    s.msg(system("O"), action("T"), listing(), system("S"), system("Q"))
    for code in "MEC":
        s.msg(system(code), system("Q"))
    for state in "HPQ":
        s.msg(action(state), action("T"))
    s.msg(op_halt("H"), action("T"), action("H"), op_halt("T"), action("T"))  # they never lift each other
    s.msg(op_halt("H", "B"), op_halt("H", "X"), op_halt("H"), op_halt("T", "B"), op_halt("T", "X"), op_halt("T"))
    s.msg(action("H", OTHER), op_halt("H", locate=OTHER), listing(OTHER, b"OTHER   "))
    s.msg(ev("A", order_ref=1, side="B", shares=1, stock=STOCK, price=1), ev("Y", stock=STOCK), ev("I", stock=STOCK))
    s.msg(ev("A", extra=b"\0"), ev("Y", extra=b"\0"))  # malformed, but not a message of the state
    for kind in (Kind.EOS, Kind.ORDER_SENT, Kind.RISK_REJECT):
        s.other_kind(kind)
    # A new day forgets everything: the halts, the hours, the loss and a wrong symbol.
    s.msg(action("H"), op_halt("H"))
    s.restart()
    s.msg(system("O"), listing(), system("Q"), action("T"))
    for wrong in (b"TESTA   ", b"TEST   A"):
        s.msg(listing(stock=wrong), listing())  # the right symbol after it does not open it
        s.confirm()
        s.open()
    # Every loss, and what clears it.
    for typ in "SRHh":
        s.msg(ev(typ, OTHER, extra=b"\0"), action("T"), system("Q"), listing())
        s.confirm()
    s.msg(action("T"), overflow=True)
    s.confirm()
    s.msg(action("H"), overflow=True)
    s.confirm()  # the halt too
    for kind in (Kind.EOS, Kind.ORDER_SENT, Kind.RISK_REJECT):
        s.other_kind(kind, overflow=True)
        s.confirm()
    s.msg(system("O"), overflow=True)  # lost before the new day
    s.open()
    s.restart()
    s.msg(op_halt("H"), system("M"))
    s.confirm()
    # A gap from before the day, at its first message, and within it; then with no day seen.
    day = s.open()
    s.gap(day - 5)
    s.gap(day)
    s.gap(day + 1)
    s.open()
    s.new(5)
    s.msg(listing(), action("T"), system("Q"))
    s.gap(1)
    # Sequence numbers wrap: the day starts at 2^64 - 1.
    s.new((1 << 64) - 1)
    s.open()
    s.gap((1 << 64) - 1)
    s.gap(0)
    # confirm_open() before the Stock Directory.
    s.new(1)
    s.confirm()
    s.msg(listing())
    return s.lines


def sample_text() -> str:
    return "# generated by firmware/tb/common/state_vectors.py; do not edit\n" + "\n".join(sample()) + "\n"


if __name__ == "__main__":
    Path(sys.argv[1]).write_text(sample_text(), encoding="utf-8")

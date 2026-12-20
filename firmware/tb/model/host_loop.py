"""Golden model of the strategies' loop (audit/24 §2.8): what the host does with one ring entry. Pure Python.

Per entry, in this order: the trading state of every symbol (the entry's loss flag, then its gap or message), the
gateway's order events to every strategy, the book, then per symbol ThresholdTaker.update() and, when the entry changed
the best level of the symbol's locate, Imbalance.on_top(). A command goes to the rule's slot and an order to the mailbox
at once, before the next symbol is looked at.

The gateway's events come from the caller (it knows what the core did). A capacity error of the book is not one of the
loop's: the book marks itself. After a permanent error the caller kills the core and calls pause().
"""

from collections.abc import Callable, Iterable, Sequence
from dataclasses import dataclass

from model.book import Book, TopChange
from model.host_strategy import Command, HostOrder, Imbalance, OrderEvent, ThresholdTaker, TradingState
from model.itch import Event


@dataclass
class HostSymbol:
    state: TradingState
    taker: ThresholdTaker | None = None
    imbalance: Imbalance | None = None


class HostLoop:
    """command: (slot, command) to the Driver; send: the gateway's, the OrderId or None when it takes no order."""

    def __init__(
        self,
        book: Book,
        symbols: Sequence[HostSymbol],
        command: Callable[[int, Command], None],
        send: Callable[[HostOrder], int | None],
    ) -> None:
        self.book, self.symbols, self._command, self._send = book, symbols, command, send

    def on_entry(
        self,
        seq: int,
        overflow: bool = False,
        first_seq: int | None = None,
        ev: Event | None = None,
        orders: Iterable[OrderEvent] = (),
    ) -> None:
        """first_seq: a GAP entry's; ev: the message of an ITCH or ITCH_RAW entry; orders: the gateway's events."""
        for s in self.symbols:
            if overflow:
                s.state.on_loss()
            if first_seq is not None:
                s.state.on_gap(first_seq)
            if ev is not None:
                s.state.on_message(seq, ev)
        self._orders(orders)
        if overflow:
            self.book.on_overflow(seq)
        if first_seq is not None:
            self.book.on_gap(seq, first_seq)
        changes = self.book.on_message(seq, ev) if ev is not None else []
        tops = {c.locate for c in changes if isinstance(c, TopChange)}
        for s in self.symbols:
            self._update(s)
            if s.imbalance is not None and s.state.locate in tops:
                s.imbalance.on_top(self.book, s.state.is_open(), self._send)

    def _orders(self, orders: Iterable[OrderEvent]) -> None:
        for o in orders:
            for s in self.symbols:
                if s.taker is not None:
                    s.taker.on_order(o)
                if s.imbalance is not None:
                    s.imbalance.on_order(o)

    def _update(self, s: HostSymbol) -> None:
        if s.taker is not None and (c := s.taker.update(s.state.is_open())) is not None:
            self._command(s.taker.cfg.slot, c)

    def update(self) -> None:
        for s in self.symbols:
            self._update(s)

    def pause(self) -> None:
        for s in self.symbols:
            for strategy in filter(None, (s.taker, s.imbalance)):
                strategy.pause()
        self.update()

    def resume(self) -> None:
        for s in self.symbols:
            for strategy in filter(None, (s.taker, s.imbalance)):
                strategy.resume()
        self.update()

    def confirm_open(self, i: int) -> None:
        self.symbols[i].state.confirm_open()
        self.update()

    def reconciled(self, orders: Iterable[OrderEvent]) -> None:
        """After reconcile_end(), whose events are orders."""
        self._orders(orders)
        for s in self.symbols:
            if s.taker is not None:
                s.taker.reconciled()

    def after_reset(self, orders: Iterable[OrderEvent]) -> None:
        """After the gateway's after_reset(), whose events are orders, before the load: the ring starts again, so the
        book and the states count a loss; everything is paused."""
        self._orders(orders)
        for s in self.symbols:
            if s.taker is not None:
                s.taker.after_reset()
            if s.imbalance is not None:
                s.imbalance.pause()
            s.state.on_loss()
        self.book.restart()

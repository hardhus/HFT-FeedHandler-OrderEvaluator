"""C++ constants that come from RTL parameters (audit/22 S0, S6): hft/order_gateway.hpp's M, the ORDER_SENT entries
a reset can erase once the ring memory was read to its end. A term that drifts from the RTL would make the next
UserRefNum after a reset too small, and the exchange would ignore the orders that carry it. No simulator."""

import re
from pathlib import Path

import pytest

FW = Path(__file__).resolve().parents[2]
REPO = FW.parent
GATEWAY = REPO / "software/include/hft/order_gateway.hpp"
RTL = FW / "rtl"


def cpp_terms(text: str) -> dict[str, int]:
    """The reset_unseen namespace's constants and kResetUnseenSent's static_assert value."""
    block = re.search(r"namespace reset_unseen \{(.*?)\}  // namespace reset_unseen", text, re.S)
    assert block, "no reset_unseen namespace in hft/order_gateway.hpp"
    terms = {m[1]: int(m[2]) for m in re.finditer(r"inline constexpr \w+ (k\w+) = (\d+);", block[1])}
    total = re.search(r"static_assert\(kResetUnseenSent == (\d+)\);", text)
    assert total, "no static_assert on kResetUnseenSent"
    terms["total"] = int(total[1])
    return terms


def sv_param(path: Path, name: str) -> int:
    """The default of an SV parameter or localparam, declared once in path."""
    found = re.findall(rf"\b(?:parameter|localparam)\s+int\s+unsigned\s+{name}\s*=\s*(\d+)", path.read_text("utf-8"))
    assert len(found) == 1, f"{name} in {path.name}: {found}"
    return int(found[0])


def instance_params(path: Path, module: str) -> str:
    """The parameter list of module's one instance in path ('' when it has none)."""
    found = re.findall(rf"\b{module}\s*(#\s*\((.*?)\))?\s*u_\w+\s*\(", path.read_text("utf-8"), re.S)
    assert len(found) == 1, f"{module} instances in {path.name}: {len(found)}"
    return found[0][1]


def test_m_terms_match_the_rtl():
    t = cpp_terms(GATEWAY.read_text("utf-8"))
    core = RTL / "core"
    assert t["kPackerQueue"] == sv_param(core / "hft_pkg.sv", "RISK_RING_CREDITS")
    assert t["kRingFifoLog2"] == sv_param(core / "HFT_Core.sv", "RING_DEPTH_LOG2")
    assert t["kRingFifoLog2"] == sv_param(RTL / "platform/synth_ooc/hft_core_ooc.sv", "RING_DEPTH_LOG2")
    assert t["kOutstanding"] == sv_param(core / "event_ring_writer.sv", "MAX_OUTSTANDING")
    # HFT_Core keeps the writer's default and sizes the FIFO by RING_DEPTH_LOG2.
    assert "MAX_OUTSTANDING" not in instance_params(core / "HFT_Core.sv", "event_ring_writer")
    assert re.search(
        r"\.DEPTH_LOG2\s*\(\s*RING_DEPTH_LOG2\s*\)", instance_params(core / "HFT_Core.sv", "cdc_async_fifo")
    )
    assert t["kTxBuilder"] == 1 and t["kWriterHeld"] == 1
    sum_ = t["kTxBuilder"] + t["kPackerQueue"] + (1 << t["kRingFifoLog2"]) + t["kWriterHeld"] + t["kOutstanding"]
    assert t["total"] == sum_ == 278


def test_the_check_reads_what_it_compares():
    """The parser itself: a changed term is seen, a missing namespace is refused."""
    text = GATEWAY.read_text("utf-8")
    changed = text.replace("kOutstanding = 4;", "kOutstanding = 5;")
    assert changed != text
    assert cpp_terms(changed)["kOutstanding"] == 5
    with pytest.raises(AssertionError, match="no reset_unseen namespace"):
        cpp_terms(text.replace("namespace reset_unseen {", "namespace other {"))

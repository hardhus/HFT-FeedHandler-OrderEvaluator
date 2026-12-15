"""common/itch_vectors.py: the `itch` lines hft::itch::decode()'s test reads (audit/23 S2). No simulator."""

import pytest
from common import itch_vectors as iv
from model import desc_gen
from model.itch import SPEC, decode
from selftest.test_itch_model import HAND, hexbytes


def test_sample_file_is_current():
    """software/tests/unit/itch_sample.vec, which the C++ test reads, is what the writer writes now."""
    assert iv.SAMPLE_FILE.read_text(encoding="utf-8") == iv.sample_text(), (
        "regenerate: PYTHONPATH=firmware/tb uv run --frozen python firmware/tb/common/itch_vectors.py "
        "software/tests/unit/itch_sample.vec"
    )


@pytest.mark.parametrize("i", range(len(iv.EXTRA)))
def test_extra_hand_messages(i):
    """The writer's own hand-written messages decode to their hand-written values (as HAND's do in
    test_itch_model.py)."""
    typ, text, values = iv.EXTRA[i]
    msg = hexbytes(text)
    assert len(msg) == SPEC[typ].length
    assert decode(msg) == {"type": typ.encode(), **values}


def test_every_type_once_with_every_field():
    """One line per hand-written message, in HAND's order then EXTRA's; a decoded type lists every field of its
    specification (header included, the type byte under `type`), so the C++ side cannot leave one out."""
    lines = [ln.split() for ln in iv.sample() if ln.startswith("itch ")]
    types = [*HAND, *(t for t, _, _ in iv.EXTRA)]
    assert len(lines) == len(types) + 6 == 31
    for words, typ in zip(lines, types, strict=False):
        entry = bytes.fromhex(words[1])
        assert desc_gen.decode(entry)["seq"] == int(words[3].removeprefix("seq="), 16)
        if typ in iv.MESSAGE:
            names = [w.split("=")[0] for w in words[3:]]
            spec = [name for name, *_ in SPEC[typ].fields]  # "type" first, then the header and the fields
            extra = ["attribution"] if typ == "A" else []
            assert names == ["seq", *spec, *extra]
        else:
            assert words[2] == "Other"


def test_error_values_name_the_kind_class_and_type():
    """kItchEntry's value is kind << 16 | class << 8 | type of the entry as written."""
    for ln in iv.sample():
        if not ln.startswith("itch_error "):
            continue
        _, entry_hex, want = ln.split()
        e = desc_gen.decode(bytes.fromhex(entry_hex))
        typ = e["msg_type"] if "msg_type" in e else e["raw_lo"][0] if "raw_lo" in e else 0  # GAP, EOS: 0
        assert int(want, 16) == e["kind"] << 16 | e.get("itch_class", 0) << 8 | typ

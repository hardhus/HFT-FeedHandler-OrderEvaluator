"""Offline tests of the real-data fetcher (common/itch_real.py, audit/12 S11).

No network: fetch() gets a fake download that writes given bytes, download() a server on this
machine, and the data is a small gzip'd BinaryFile stream built here.
"""

import gzip
import hashlib
import random
import threading
import time
import urllib.error
from collections.abc import Iterator
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from dataclasses import replace
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import pytest
from common import itch_real
from common.itch_real import CutShort, Retired, Source, download, fetch, load, messages, path_of

GOOD_SHA = "0" * 64


def binary_file(msgs: list[bytes]) -> bytes:
    return b"".join(len(m).to_bytes(2, "big") + m for m in msgs)


def some_msgs(rng: random.Random, n: int) -> list[bytes]:
    return [bytes([rng.choice(b"ADEXUPR")]) + rng.randbytes(rng.randint(5, 49)) for _ in range(n)]


def source(data: bytes, status: str = "active", note: str = "") -> Source:
    return Source("t", "https://example.invalid/x.gz", 0, len(data) - 1, hashlib.sha256(data).hexdigest(), status,
                  note)  # fmt: skip


def test_manifest():
    """The committed manifest loads, every source names a Nasdaq file and a range that starts at
    the stream's start (messages() needs the gzip header), has its expected results and system
    test windows inside its packets."""
    sources = load()
    assert any(src.status == "active" for src in sources.values())
    for src in sources.values():
        assert src.url.startswith("https://emi.nasdaq.com/ITCH/"), src.name
        assert src.first == 0, src.name
        assert set(src.expect) == {"msgs", "last_timestamp", "directory", "packets", "types"}, src.name
        assert src.system and src.system[-1][0] + src.system[-1][1] <= src.expect["packets"], src.name


@pytest.mark.parametrize(
    "entry,error",
    [
        ('status = "gone"', "status"),
        ('sha256 = "abc"', "SHA-256"),
        ('status = "retired"', "note"),
        ("range = [10, 5]", "range"),
        ("system = [[0, 10], [5, 3]]", "system windows"),
        ("system = [[0, 0]]", "system windows"),
    ],
)
def test_manifest_rules(tmp_path: Path, entry: str, error: str):
    fields = {"name": '"a"', "url": '"https://emi.nasdaq.com/ITCH/a.gz"', "range": "[0, 99]",
              "sha256": f'"{GOOD_SHA}"', "status": '"active"'}  # fmt: skip
    key, value = entry.split(" = ")
    fields[key] = value
    p = tmp_path / "m.toml"
    p.write_bytes(("[[source]]\n" + "".join(f"{k} = {v}\n" for k, v in fields.items())).encode("utf-8"))
    with pytest.raises(ValueError, match=error):
        load(p)


def test_manifest_duplicate_name(tmp_path: Path):
    one = f'[[source]]\nname = "a"\nurl = "u"\nrange = [0, 9]\nsha256 = "{GOOD_SHA}"\nstatus = "active"\n'
    p = tmp_path / "m.toml"
    p.write_bytes((one + one).encode("utf-8"))
    with pytest.raises(ValueError, match="twice"):
        load(p)


def test_messages_of_a_cut_stream(tmp_path: Path):
    """A range of the compressed file gives a prefix of the messages, each one complete, for
    cuts anywhere (in the gzip header, mid-block, mid-message); the whole file gives all."""
    rng = random.Random(1)
    msgs = some_msgs(rng, 20000)
    gz = gzip.compress(binary_file(msgs), mtime=0)
    p = tmp_path / "x.gz.part"
    cuts = [1, 10, 11, 100, *rng.sample(range(100, len(gz)), 30), len(gz) - 8]
    for cut in cuts:
        p.write_bytes(gz[:cut])
        got = list(messages(p))
        assert got == msgs[: len(got)], cut
    p.write_bytes(gz)
    assert list(messages(p)) == msgs


def test_fetch(tmp_path: Path):
    """Downloads once, checks the hash, re-downloads a file that does not match, and fails on
    a download that does not match the manifest."""
    data = b"range bytes"
    src = source(data)
    calls = []

    def get(s: Source, dest: Path, payload: bytes = data) -> None:
        calls.append(s.name)
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(payload)

    p = fetch(src, tmp_path, get)
    assert p == path_of(src, tmp_path) and p.read_bytes() == data and len(calls) == 1
    assert fetch(src, tmp_path, get) == p and len(calls) == 1  # kept, not downloaded again
    p.write_bytes(b"stale")
    assert fetch(src, tmp_path, get).read_bytes() == data and len(calls) == 2
    p.unlink()
    with pytest.raises(RuntimeError, match="changed"):
        fetch(src, tmp_path, lambda s, d: get(s, d, b"other bytes"))


def test_fetch_concurrent(tmp_path: Path):
    """Regression (CI itch-real-rtl, 2026-10-28): the unit and system tests of one source fetched
    it at once on two workers, both wrote the same temporary file and one rename failed. Two
    fetches at once: one download, both get the checked file."""
    data = b"range bytes" * 1000
    src = source(data)
    calls = []

    def get(s: Source, dest: Path) -> None:
        calls.append(s.name)
        tmp = dest.with_suffix(".tmp")
        tmp.write_bytes(data[:10])
        time.sleep(0.3)  # the other fetch arrives while this one downloads
        tmp.write_bytes(data)
        tmp.replace(dest)

    with ThreadPoolExecutor(2) as pool:
        paths = list(pool.map(lambda _: fetch(src, tmp_path, get), range(2)))
    assert len(calls) == 1
    assert all(p.read_bytes() == data for p in paths)


def test_fetch_retired(tmp_path: Path):
    """A retired source is never downloaded; the error carries its note."""
    src = source(b"x", "retired", "removed from emi.nasdaq.com on 2027-01-01")

    def get(s: Source, dest: Path) -> None:
        raise AssertionError("downloaded a retired source")

    with pytest.raises(Retired, match="2027-01-01"):
        fetch(src, tmp_path, get)


@contextmanager
def server(data: bytes, answers: list[str]) -> Iterator[tuple[str, list[str]]]:
    """A server that gives one of `answers` per request: "good" (the range), "silent" (none until
    the test ends), "cut" (half of the range) or a status code. Yields its URL and the Range
    headers it got."""
    asked: list[str] = []
    end = threading.Event()

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self) -> None:
            answer = answers[len(asked)]
            asked.append(self.headers["Range"])
            if answer == "silent":
                end.wait(30)
                return
            self.send_response(int(answer) if answer.isdigit() else 206)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data[: len(data) // 2] if answer == "cut" else data)

        def log_message(self, format: str, *args: object) -> None:
            pass

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as http:
        thread = threading.Thread(target=http.serve_forever)
        thread.start()
        try:
            yield f"http://127.0.0.1:{http.server_address[1]}/x.gz", asked
        finally:
            end.set()
            http.shutdown()
            thread.join()


@pytest.fixture
def quick(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(itch_real, "TIMEOUT", 0.5)
    monkeypatch.setattr(itch_real, "WAITS", (0, 0, 0))


@pytest.mark.usefixtures("quick")
def test_download_tries_again(tmp_path: Path):
    """Regression (CI itch-real, 2026-12-26): Nasdaq's server did not answer the first request for
    a range within the timeout, and the tests of that range failed. Such a try, a cut one and a
    server error are made again, each for the whole range."""
    data = random.Random(2).randbytes(100_000)
    with server(data, ["silent", "cut", "503", "good"]) as (url, asked):
        download(replace(source(data), url=url), tmp_path / "x.part")
    assert (tmp_path / "x.part").read_bytes() == data
    assert asked == [f"bytes=0-{len(data) - 1}"] * 4


@pytest.mark.usefixtures("quick")
@pytest.mark.parametrize(
    "answers,error",
    [
        (["cut"] * 4, CutShort),  # the last try's error, not a fifth try
        (["404"], urllib.error.HTTPError),
        (["200"], RuntimeError),  # Range ignored
    ],
)
def test_download_gives_up(tmp_path: Path, answers: list[str], error: type[Exception]):
    """An answer that says no is not asked again, and the tries end; no file is left as the range."""
    data = b"range bytes" * 100
    with server(data, answers) as (url, asked), pytest.raises(error):
        download(replace(source(data), url=url), tmp_path / "x.part")
    assert len(asked) == len(answers)
    assert not (tmp_path / "x.part").exists()

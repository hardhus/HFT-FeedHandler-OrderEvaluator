"""The feed side the C++ test vectors share (cosim_vectors.py, replay_vectors.py): one feed's addresses and
configuration, frame builders, and the receive chain's models (net, mold, ITCH) applied to one frame. Every
expected value comes from these models (audit/15 decision 6, audit/17 section 5)."""

from collections import Counter

from model import mold, net
from model.itch import Bitmap, Event, ItchClass, ItchConfig, Outcome, encode, expect
from model.mold import ACCEPTED, FeedConfig, FeedState
from model.net import RxConfig, RxReason, pad_to, udp_frame
from model.ring import RingPacket

from common.csr_env import FeedCfg

LOCAL_MAC = "02:00:00:00:00:01"
FEED_IP, FEED_PORT = "10.0.0.2", 5000
SESSION = b"SESSION001"
EPOCH = 1  # one FEED_COMMIT before the traffic
FEED = FeedCfg(enable=1, session_check=1, filter_mask=0x01, session=int.from_bytes(SESSION, "big"),
               class_en=(1 << len(ItchClass)) - 1, class_filter=1 << ItchClass.ORDER)  # fmt: skip
ITCH = ItchConfig(FEED.class_en, FEED.class_filter)
RX = RxConfig(True, LOCAL_MAC, False, ((FEED_IP, FEED_PORT, True),))  # the model's view of NET
MOLD_CFG = FeedConfig(True, True, SESSION, FEED.filter_mask)  # the model's view of FEED


def add_order(locate: int, ref: int, stock: str = "AAPL") -> bytes:
    return encode("A", locate=locate, tracking=7, timestamp=34_200_000_000_000 + ref, order_ref=ref, side="B",
                  shares=100 + ref, stock=stock.ljust(8), price=1_850_000)  # fmt: skip


def feed_frame(seq: int, msgs: list[bytes]) -> bytes:
    return pad_to(udp_frame(mold.pack(SESSION, seq, msgs), dst_mac=LOCAL_MAC, dst_ip=FEED_IP, dport=FEED_PORT))


def chain_rx(
    f: bytes, seq: int, bad_fcs: bool, bitmap: Bitmap, state: FeedState, count: Counter[str]
) -> tuple[FeedState, RingPacket | None, list[tuple[int, Event]]]:
    """Frame f (sequence number seq) through the chain models: counts it in count, and returns the next feed state,
    the ring packet of an accepted packet (None otherwise) and its OUT messages (seq, event)."""
    r = net.expect(f, bad_fcs, RX)
    count["STATS.RX_PKTS"] += 1
    if r.reason != RxReason.OK:
        count[f"STATS.DROP_{r.reason.name}"] += 1
    if r.payload is None:
        return state, None, []
    res, state = mold.expect(r.payload, r.aborted, 0, MOLD_CFG, state)
    count[f"FEED.MOLD_{res.status.name}"] += 1
    if res.status not in ACCEPTED:
        return state, None, []
    out = []
    for s, m in res.msgs:
        ev, result = expect(m, ITCH, bitmap)
        count[f"ITCH.ITCH_{result.outcome.name}"] += 1
        if result.outcome == Outcome.OUT:
            assert ev is not None
            out.append((s, ev))
    return state, RingPacket(res.status, seq=seq, gap=res.gap, epoch=EPOCH, msgs=tuple(out)), out

"""Line-rate load for the ring path (audit/04 §3.4 scenario 8, audit/16 S2, Karar 10 and 11).

The hot path (eth_ip_udp_rx -> moldudp64_rx -> itch_decoder -> event_packer) has no backpressure: the one place a
line-rate feed can lose data is the commit FIFO between event_packer and event_ring_writer (256 entries). The writer
takes one entry every 1024/RING_DATA_W host cycles, so its capacity in entries per net cycle is
net_ps / (2 * host_ps) at RING_DATA_W = 512.

queue_peak() runs the FIFO as a queue over a planned sequence of back-to-back frames (IPG 0). The fill counts an
entry from the cycle event_packer writes it (COMMIT=1: an uncommitted word holds its space), and the writer may read
it only after its packet's commit and the crossing (cdc_async_fifo: the crossing pointer walks one word per net cycle
from the commit; then the synchronizer and the writer's pop). The times come from the module headers (see
entry_times). The model has no drops: a peak above the FIFO's depth means the real FIFO must have been full at least
once, so at least one packet must drop; verdict() turns the peak into that expectation, with a margin ALLOW for what
the model rounds (the write side's late view of the read pointer, the crossing, the writer's register).

Traffic: 'valid ITCH 5.0' messages are 12 to 50 bytes; 12 is the smallest ('S' System Event, 'W' MWCB Status, class
ADMIN). The MoldUDP64 line-rate floor is lower, length >= 6 (moldudp64_rx MOLD_MIN_LEN): a 6-byte message of an
unknown type (class UNKNOWN) is one 8-byte block per beat, the worst case the contract allows.
"""

import random

from model import mold
from model.itch import ALPHA, SPEC, UNKNOWN_TYPES, encode

FIFO_DEPTH = 256  # HFT_Core RING_DEPTH_LOG2 = 8
ALLOW = 16  # entries of margin on each side of FIFO_DEPTH in verdict()
UDP_MAX = 1472  # UDP payload of a 1514-byte frame
UDP_HDR = 42  # Ethernet, IPv4, UDP
ENTRY_BEATS = 1024 // 512  # host cycles per entry at RING_DATA_W = 512
SMALL = "SW"  # 12-byte valid ITCH 5.0 (ADMIN)
LARGE = "IPFQAC"  # 50, 44, 40, 40, 36, 36 bytes
# Edges from a payload beat taken at edge b to event_packer's write of the message whose last byte it holds:
# m_msg_valid after b + 1 (moldudp64_rx), m_ev_valid 2 later (itch_decoder), fifo_wr_en 1 cycle after that, taken on
# the next edge (event_packer).
WRITE_AFTER_BEAT = 1 + 2 + 1 + 1
STEP_AFTER_TLAST = 7  # the payload's tlast taken at edge U: the crossing pointer steps to word 0 at U + 7 (S1)
POP_HOST_EDGES = 4  # from that step: 2 synchronizer stages, empty falls, the writer pops (S1, HOST_EDGES)


def capacity(net_ps: float, host_ps: float) -> float:
    """Entries per net cycle event_ring_writer takes, with the memory always ready."""
    return net_ps / (ENTRY_BEATS * host_ps)


def payload_of(msgs: list[bytes]) -> int:
    return mold.HDR_LEN + sum(len(m) + 2 for m in msgs)


def fits(msgs: list[bytes], extra: int) -> bool:
    """A message of extra bytes still fits the packet."""
    return payload_of(msgs) + extra + 2 <= UDP_MAX


def entry_times(msgs: list[bytes], sof: int) -> tuple[list[int], int]:
    """For a frame whose first beat is taken at net edge sof, every OUT message's write edge and the net edge from
    which its words become readable (word k: that edge + k). Frames here carry at least 18 payload bytes, so they
    are not padded, and the payload ends in the frame's last beat."""
    payload = payload_of(msgs)
    beats = -(-(UDP_HDR + payload) // 8)
    eof = sof + beats - 1
    last = UDP_HDR + payload - 8 * (beats - 1)
    tlast = eof + (2 if min(last, payload) > 2 else 1)  # eth_ip_udp_rx: > 2 payload bytes in the last beat
    writes, end = [], mold.HDR_LEN
    for m in msgs:
        end += len(m) + 2
        writes.append(sof + 7 + (end - 1) // 8 + WRITE_AFTER_BEAT)  # first payload beat at sof + 7
    return writes, tlast + STEP_AFTER_TLAST


def frame_beats(msgs: list[bytes]) -> int:
    return -(-(UDP_HDR + payload_of(msgs)) // 8)


def queue_peak(packets: list[list[bytes]], net_ps: float, host_ps: float) -> float:
    """The commit FIFO's highest fill (entries) for these packets sent back to back from net edge 0, every message
    an OUT entry, no GAP or EOS, no order entries."""
    cap = capacity(net_ps, host_ps)
    pop = -(-POP_HOST_EDGES * host_ps // net_ps)  # net cycles from a word's step to the writer's pop
    events: list[tuple[int, int, int]] = []  # (edge, writes, words that become readable)
    sof = 0
    for msgs in packets:
        writes, step = entry_times(msgs, sof)
        events += [(t, 1, 0) for t in writes]
        events += [(step + pop + k, 0, 1) for k in range(len(msgs))]
        sof += frame_beats(msgs)
    events.sort()
    written = readable = 0
    read, peak, now, i = 0.0, 0.0, 0, 0
    while i < len(events) or read < readable:
        while i < len(events) and events[i][0] <= now:
            written += events[i][1]
            readable += events[i][2]
            i += 1
        read = min(read + cap, readable)
        peak = max(peak, written - read)
        now += 1
    return peak


def verdict(peak: float) -> bool:
    """True: at least one packet must drop; False: none may. A peak within ALLOW of the depth is neither."""
    if peak + ALLOW <= FIFO_DEPTH:
        return False
    if peak - ALLOW > FIFO_DEPTH:
        return True
    raise AssertionError(f"queue peak {peak:.1f} is within {ALLOW} of the FIFO's {FIFO_DEPTH}: no clear expectation")


def itch_msg(rng: random.Random, typ: str) -> bytes:
    """A valid ITCH 5.0 message of type typ with random fields."""
    v = {n: rng.randbytes(s) if k == ALPHA else rng.randrange(1 << 8 * s) for n, _, s, k in SPEC[typ].fields[1:]}
    return encode(typ, **v)


def unknown_msg(rng: random.Random, n: int = mold.MIN_LEN) -> bytes:
    """n bytes, a type byte no ITCH 5.0 message has (class UNKNOWN)."""
    typ = rng.choice([*UNKNOWN_TYPES, *(b for b in range(256) if chr(b) not in SPEC)])
    return bytes([typ]) + rng.randbytes(n - 1)


def flood(rng: random.Random, n_packets: int, make) -> list[list[bytes]]:
    """Full packets (as many messages as fit in UDP_MAX) of make(rng)'s messages."""
    out = []
    for _ in range(n_packets):
        msgs = [make(rng)]
        while fits(msgs, len(msgs[0])):
            msgs.append(make(rng))
        out.append(msgs)
    return out


def flood_unknown(rng: random.Random, n_packets: int) -> list[list[bytes]]:
    """The contract's worst case: 6-byte messages, 181 per packet."""
    return flood(rng, n_packets, unknown_msg)


def flood_small(rng: random.Random, n_packets: int) -> list[list[bytes]]:
    """The valid ITCH 5.0 worst case: 12-byte 'S' and 'W' messages, 103 per packet."""
    return flood(rng, n_packets, lambda r: itch_msg(r, r.choice(SMALL)))


def flood_sized(rng: random.Random, n_packets: int, n_msgs: int) -> list[list[bytes]]:
    """n_packets packets of n_msgs 6-byte messages of unknown types each."""
    return [[unknown_msg(rng) for _ in range(n_msgs)] for _ in range(n_packets)]


def unknown_demand() -> float:
    """Entries per net cycle a back-to-back flood of full 6-byte packets asks for."""
    msgs = flood_unknown(random.Random(0), 1)[0]
    return len(msgs) / frame_beats(msgs)


# The depth edge (audit/16 S7): two floods that take the queue model's peak to either side of FIFO_DEPTH, so a FIFO
# of another depth breaks a verdict. The low phase must not drop, yet a FIFO of half the depth must, and it sends more
# than FIFO_DEPTH entries, so a slower writer fills the FIFO too. The high phase must drop, yet a FIFO of twice the
# depth must not. The low band's ceiling 220 keeps ALLOW and the jitter profile's drift (+/-20 % per half period, about 2
# entries over a flood) below 256. A profile whose capacity meets the 6-byte demand has no high phase (h300: the
# peak stops at 184).
EDGE_LOW = (160, 220)
EDGE_HIGH = (300, 460)
# profile -> (packets, messages per packet) of the low and the high phase, searched with queue_peak
DEPTH_EDGE: dict[str, tuple[tuple[int, int], tuple[int, int] | None]] = {
    "same": ((10, 45), (3, 181)),
    "net2host": ((11, 90), (5, 181)),
    "host2net": ((11, 30), (2, 181)),
    "jitter": ((11, 90), (5, 181)),
    "h125": ((8, 45), (3, 150)),
    "h300": ((12, 181), None),
}


def small_share(cap: float, target: float = 0.8, most: float = 0.75) -> float:
    """The share of 12-byte messages in the sustained mix, so that the payload alone (headers ignored, the safe side)
    asks at most target * cap entries per net cycle; at most `most`, so the mix always holds both sizes."""
    large = sum(len(itch_msg(random.Random(0), t)) + 2 for t in LARGE) / len(LARGE)
    block = 8 / (target * cap)  # bytes per entry the writer keeps up with
    return max(0.0, min(most, (large - block) / (large - (12 + 2))))


def sustained(rng: random.Random, n_packets: int, cap: float) -> list[list[bytes]]:
    """Packets of 1 message up to full, every ITCH category of the smallest and the largest sizes mixed, the share of
    small ones from small_share()."""
    p = small_share(cap)
    out = []
    for k in range(n_packets):
        msgs: list[bytes] = []
        want = UDP_MAX if k % 2 else rng.randint(mold.HDR_LEN + 14, UDP_MAX)
        while True:
            m = itch_msg(rng, rng.choice(SMALL) if rng.random() < p else rng.choice(LARGE))
            if payload_of(msgs) + len(m) + 2 > min(want, UDP_MAX) and msgs:
                break
            msgs.append(m)
        out.append(msgs)
    return out

"""HFT_Core (audit/15 S1; before F8 the sim-only rx_csr_top): eth_ip_udp_rx and moldudp64_rx configured and
counted through the host CSR block (audit/10 S6, audit/11 S8).

Software's view: write the NET and FEED registers, commit, wait for commit_busy = 0, send frames,
take a snapshot and read the counters. The reference for every frame is the F2 golden model
(model/net.py) under the configuration the receiver really used: cfg_rx_en at the SOF beat and the
other cfg_* at the stage A beat (09 §2.3), read from the wrapper's outputs. So commits may land
while frames are in flight. Stat events, payload bytes and metadata are checked frame by frame.

Every payload packet then goes on to moldudp64_rx, checked as a chain: the F2 model's payload,
abort flag and filter index go into the MoldUDP64 model (model/mold.py) under the FEED cfg_* of the
packet's first beat and the feed state carried from packet to packet, with the resync pulses
applied as the RTL applies them (11 S4 notes: on a first beat or between packets at once, later in
a packet after it, the last one if several wait). Every message (seq, length, bytes, zero bytes
after the length, the packet's SOF timestamp), every packet event (fields and its latency, 3
cycles after tlast) and feed_expected_seq/synced/eos in every cycle are compared with the model.

Every message then goes on to itch_decoder (audit/12 S8): the ITCH model (model/itch.py) under
the ITCH_CTRL of its packet's first beat (m_msg_ctx must carry exactly that) and a copy of the
symbol bitmap that follows the writes itch_decoder's command port takes (a lookup in a write's
cycle sees the old word). Every result, every event (all m_ev_* fields) and every forwarded packet
event, 2 cycles after its input, are compared with the model. Every snapshot also satisfies the two
ITCH accounting identities: the ITCH_<class> counters sum to MOLD_MSGS, and ITCH_OUT +
ITCH_FILTERED + ITCH_MASKED to the ITCH_<class> sum.

Every packet then goes on to the ring path (audit/13 S7): the ring model (model/ring.py) takes the packet
event and its OUT messages from the chain model. Order entries (ORDER_SENT, RISK_REJECT; audit/14) are set apart
as they are read (ring_orders, checked by the order tests) and must sit between two packets' entries. The one input it needs from the bench is which packets did
not fit: a write attempt in a cycle when the FIFO's own port says full. Every snapshot holds the ring
identity RING_COMMIT_ENTRIES + RING_DROP_ENTRIES = ITCH_OUT + MOLD_GAP_EVENTS + MOLD_EOS. A test that
attaches a RingHost (host memory and the consumer) also reads each entry through the ring protocol and
compares it, byte by byte, with the model; quiet, RING_COMMIT_ENTRIES = RING_WRITTEN + RING_BRESP_ERR.
A test without one leaves the ring off: the FIFO fills and the path counts what it drops.

Every snapshot equals the counters at its acceptance edge (common/csr_env.Snap, fed by the
receiver's stat_* and moldudp64_rx's packet events and feed state). Between two snapshots in sync
with no resync in between, the accounting identity of the MoldUDP64 counters holds:
EXPECTED_SEQ moves by MOLD_MSGS + MOLD_OVERSIZE_MSGS + MOLD_GAP_MSGS (11 S1 notes, rule 3).

Clocks: the RATIO profile is (net period, host period), as in test_hft_csr_wrap.py. One async reset
source (rst_in) goes through one reset_sync per domain.

HFT_Core has only its platform ports. The checkers read the blocks' ports between them by hierarchy, under
the names they had as rx_csr_top debug ports: TAPS maps each name to its path, and CoreTaps is the dut as
the checkers see it. Timestamps come from HFT_Core's own counter ts_q; start() sets it to a random value
once the resets are released (the old ts_now started at a random value too), so the 64-bit wrap is reached
at random.
"""

import json
import logging
import os
import random
from collections import Counter, deque
from dataclasses import dataclass, field, replace
from pathlib import Path

import cocotb
import pytest
from cocotb.triggers import Event as Signal
from cocotb.triggers import FallingEdge, ReadOnly, RisingEdge
from cocotb.utils import get_sim_time
from common import line_rate
from common.axi_ram import Ram, write_bus
from common.clocks import MATRIX, PROFILES, profile, start_clock
from common.coverage import Coverage
from common.csr_env import (
    COUNTERS,
    FEED_DELAY,
    MASK64,
    SNAP_NAMES,
    STATS_CTRL,
    SYMBOL,
    FeedCfg,
    NetCfg,
    Snap,
    Wrap,
    read_cfg,
    read_feed_cfg,
)
from common.itch_real import Retired, fetch, load, packets, tally_text
from common.places import PLACE_BINS, msg_place, place_bin, place_sweep
from common.runner import run_cocotb
from model import mold
from model.csr import OKAY
from model.desc_gen import FLAG_OVERFLOW_BEFORE, Kind, decode
from model.itch import DECODED, N_WORDS, Bitmap, Event, ItchClass, ItchConfig, Outcome, Result, encode, itch_stream
from model.itch import expect as itch_expect
from model.mold import ACCEPTED, HDR_LEN, MAX_MSG, SEQ_MOD, FeedConfig, FeedState, MoldResult, MoldStatus
from model.net import (
    RxConfig,
    RxExpect,
    RxMeta,
    RxReason,
    expect,
    ip_int,
    mcast_mac,
    pad_to,
    random_config,
    random_traffic,
    udp_frame,
)
from model.ring import PACINGS, RingConsumer, RingPacket, expect_entries, stamp

RUNTIME_PARAMS = ("ratio", "group")
STAGE_A_BEAT = 4  # eth_ip_udp_rx samples cfg_* (except rx_en) with input beat 4 (09 §2.3)
N_RANDOM = 2000  # frames of tc_rx_csr_random (audit/10 S6); do not lower
N_FEED = 2000  # frames of tc_feed_random (audit/11 §2.9); do not lower
PKT_LATENCY = 3  # moldudp64_rx: input tlast -> m_pkt_valid (11 §2.5)
ITCH_LATENCY = 2  # itch_decoder: message / packet event -> result, event / forwarded event (12 §2.4)
N_CLASS = len(ItchClass)
EV_PORTS = ("order_ref", "new_ref", "shares", "price", "match", "side", "stock", "attribution", "printable",
            "cross_type")  # fmt: skip
FWD_PORTS = ("status", "seq", "count", "gap", "msgs", "dup_msgs", "oversize", "synced_now", "sof_ts")

# Hand-written: DROP_<reason>.LO at 0x0420 + 8 * (reason - 1), and the two totals.
RX_PKTS_LO, RX_BYTES_LO = 0x0410, 0x0418
DROP_LO = {"DISABLED": 0x0420, "FCS": 0x0428, "MAC": 0x0430, "ETHERTYPE": 0x0438, "IP_HDR": 0x0440,
           "FRAG": 0x0448, "PROTO": 0x0450, "FILTER": 0x0458, "LEN": 0x0460}  # fmt: skip
ID, VERSION = 0x0000, 0x0004
RESET_SEEN, NET_CTRL = 0x000C, 0x0100  # F8; the NET block's first shadow register
IRQ_EN, IRQ_RING_IDX, IRQ_STATUS, RING_DONE_IDX, RING_BUSY = 0x0018, 0x001C, 0x0020, 0x081C, 0x0830  # F8 S5

# Hand-written: the RING block (audit/13 S6).
RING_CTRL, RING_BASE_LO, RING_BASE_HI, RING_SIZE_LOG2, CONS_IDX, PROD_IDX, RING_STATUS = (
    0x0800, 0x0804, 0x0808, 0x080C, 0x0810, 0x0814, 0x0818)  # fmt: skip
RING_WRITTEN_LO, RING_BRESP_ERR_LO = 0x0820, 0x0828
RING_BASE = 0x1234_5678_9ABC_D000  # 4 KiB aligned, high bits set
RING_MEM = 1 << 24  # bytes of host memory (addresses wrap at this size in the memory model)
FIFO_ENTRIES = 256  # the commit FIFO of HFT_Core (RING_DEPTH_LOG2 = 8)
# event_packer's write attempts, from moldudp64_rx's outputs (audit/13 S3): a message + WRITE_MSG, a packet's GAP
# or EOS entry + WRITE_MSG after its event, an EOS behind a GAP one cycle later.
WRITE_MSG = ITCH_LATENCY + 1
ANSWER_POLLS = 20  # reads of the answer counters after the last entry is read (each takes tens of cycles)
N_REPLAY = 10_000  # messages of tc_ring_replay (audit/04 §3.4 scenario 2); do not lower

# The feed tests' network: entry 0 = line A (unicast), entry 1 = line B (multicast), both in the feed
# mask; entries 2..7 = other feeds.
LOCAL_MAC = "02:00:00:00:00:01"
FEED_LINES = [("10.0.0.2", 5000), ("233.54.12.1", 5001), *((f"10.0.1.{k}", 6000 + k) for k in range(2, 8))]
NET_FEED = RxConfig(True, LOCAL_MAC, False, tuple((ip, port, True) for ip, port in FEED_LINES))
SESSION = b"SESSION001"
FEED_ON = FeedCfg(enable=1, session_check=1, filter_mask=0x03, session=int.from_bytes(SESSION, "big"))
S = MoldStatus

# The rx_csr_top debug port names the checkers use -> the block ports in HFT_Core they were wired to. An entry
# ending in "_" maps every name with that prefix. A path that is not in the model fails the test by name.
TAPS = {
    "m_axis_udp_": "u_rx.m_axis_udp_",  # eth_ip_udp_rx -> moldudp64_rx
    "m_udp_": "u_rx.m_udp_",
    "m_msg_": "u_mold.m_msg_",  # moldudp64_rx -> itch_decoder
    "m_pkt_": "u_mold.m_pkt_",
    "m_ev_": "u_itch.m_ev_",  # itch_decoder's events, results and forwarded packet events
    "m_res_": "u_itch.m_res_",
    "m_fwd_pkt_": "u_itch.m_pkt_",
    "ring_fifo_underflow": "u_ring_fifo.underflow",  # the commit FIFO read empty
}


def tap_path(name: str) -> str | None:
    """The HFT_Core path of a TAPS name, None if the name is not in TAPS."""
    for key, path in TAPS.items():
        if name == key or (key.endswith("_") and name.startswith(key)):
            return path + name[len(key) :]
    return None


def tap(dut, name: str):
    """The HFT_Core signal behind a TAPS name."""
    full = tap_path(name)
    if full is None:
        raise AttributeError(f"{name}: not in TAPS")
    h = dut
    for part in full.split("."):
        try:
            h = getattr(h, part)
        except AttributeError:
            raise AttributeError(f"tap {name}: HFT_Core has no {full}") from None
    return h


class CoreTaps:
    """The dut as the checkers see it: a TAPS name reads its block port (never an HFT_Core net of the same name),
    every other name is HFT_Core's own (ports, instances)."""

    def __init__(self, dut) -> None:
        self._dut, self._taps = dut, {}

    def __getattr__(self, name: str):
        if tap_path(name) is None:
            return getattr(self._dut, name)
        if name not in self._taps:
            self._taps[name] = tap(self._dut, name)
        return self._taps[name]


def to_net(cfg: RxConfig) -> NetCfg:
    """The NET registers that hold an RxConfig (8 entries; missing ones disabled)."""
    entries = [*cfg.filters, *[("0.0.0.0", 0, False)] * (8 - len(cfg.filters))]
    return NetCfg(
        rx_en=int(cfg.rx_en),
        accept_bcast=int(cfg.accept_bcast),
        mac=int(cfg.local_mac.replace(":", ""), 16),
        ip=tuple(ip_int(ip) for ip, _, _ in entries),
        port=tuple(port for _, port, _ in entries),
        en=tuple(int(en) for _, _, en in entries),
    )


def to_rx(cfg: NetCfg, rx_en: int) -> RxConfig:
    """The model configuration of what the receiver sampled (rx_en from the SOF beat)."""
    return RxConfig(
        rx_en=bool(rx_en),
        local_mac=cfg.mac.to_bytes(6, "big").hex(":"),
        accept_bcast=bool(cfg.accept_bcast),
        filters=tuple(
            (".".join(str(b) for b in ip.to_bytes(4, "big")), port, bool(en))
            for ip, port, en in zip(cfg.ip, cfg.port, cfg.en)
        ),
    )


def to_mold(cfg: FeedCfg) -> FeedConfig:
    """The model configuration of the FEED cfg_* moldudp64_rx sampled."""
    return FeedConfig(bool(cfg.enable), bool(cfg.session_check), cfg.session.to_bytes(10, "big"), cfg.filter_mask)


def feed_frame(payload: bytes, idx: int, dport: int | None = None) -> bytes:
    """A frame carrying a MoldUDP64 payload on filter entry idx of NET_FEED (padded to 60 B)."""
    ip, port = FEED_LINES[idx]
    mac = mcast_mac(ip) if ip_int(ip) >> 28 == 0xE else LOCAL_MAC
    return pad_to(udp_frame(payload, dst_mac=mac, dst_ip=ip, dport=port if dport is None else dport))


@dataclass
class Sent:
    name: str
    frame: bytes
    tuser: bool
    rx_en: int | None = None  # cfg_rx_en at the SOF beat
    cfg: NetCfg | None = None  # cfg_* at the stage A beat
    want: RxExpect | None = None


@dataclass
class MoldPkt:
    """One packet into moldudp64_rx: the model's outcome and what the monitor saw."""

    sent: Sent
    ts: int  # m_udp_sof_ts of the packet
    cfg: FeedConfig  # FEED cfg_* at the first beat
    before: FeedState
    want: MoldResult
    itch: ItchConfig  # ITCH_CTRL at the first beat (moldudp64_rx's per-packet context)
    msgs: deque = field(default_factory=deque)  # messages still expected
    tlast: int = -1  # cycle of the input tlast
    resync_waited: bool = False
    epoch: int = 0  # cfg_epoch at the first beat (the same context)
    out: list = field(default_factory=list)  # (seq, event) of its OUT messages, for the ring model


class System:
    """Frame driver and the frame-by-frame checker on net_clk (F2, then moldudp64_rx)."""

    def __init__(self, dut, w: Wrap):
        self.dut, self.w, self.root, self.mold = CoreTaps(dut), w, dut.u_wrap, dut.u_mold
        self.keep = True  # keep every outcome in the lists below (off: only the tally, for long runs)
        self.itch_tally: Counter[Result] = Counter()  # ITCH results checked
        self.places: Counter[tuple[ItchClass, str, int]] = Counter()  # accepted packets' messages: msg_place()
        self.queue: deque[Sent] = deque()  # sent, outcome not seen yet
        self.stat_q: deque[Sent] = deque()
        self.pay_q: deque[Sent] = deque()
        self.done: list[Sent] = []
        self.in_flight: Sent | None = None
        self.start_cfg: NetCfg | None = None  # cfg_* at the SOF beat of the frame in flight
        self.beat = 0
        self.cfg_changed_in_frame = 0
        self.pkt = bytearray()
        # moldudp64_rx chain
        self.cycle = 0
        self.mold_q: deque[Sent] = deque()  # payload packets not yet at moldudp64_rx
        self.cur: MoldPkt | None = None  # packet at moldudp64_rx, first beat seen, tlast not
        self.cur_cfg: FeedCfg | None = None  # its FEED cfg_* at the first beat
        self.state = FeedState()  # model feed state after everything applied so far
        self.waiting: tuple[bool, int] | None = None  # resync waiting for the packet in flight
        self.timeline: list[tuple[int, FeedState]] = []  # (cycle it becomes visible, state)
        self.exp = FeedState()  # model state now visible on feed_*
        self.out_q: deque[MoldPkt] = deque()  # packets whose messages or event are outstanding
        self.mold_done: list[MoldPkt] = []
        self.accepted_msgs: list[tuple[int, bytes]] = []  # messages of accepted packets, in order
        self.resyncs: list[tuple[int, bool, str]] = []  # (net edge, learn, where: first/waited/between)
        self.resync_applied: list[int] = []  # net edge of the cycle in which each resync is applied
        self.feed_cfg_changed_in_pkt = 0
        # itch_decoder chain
        self.bm = Bitmap()  # the decoder's bitmap: writes as its command port takes them
        self.itch_q: deque[tuple[int, Event | None, Result, int, int, str, int]] = deque()  # (cycle, ...)
        self.fwd_q: deque[tuple[int, dict[str, int]]] = deque()
        self.itch_results: list[tuple[str, Result]] = []  # every result, with its packet's name
        self.itch_events: list[tuple[str, dict[str, int]]] = []  # every event as the DUT gave it
        self.sym_writes: list[int] = []  # cycles in which the decoder took a bitmap write
        # ring path
        self.fifo = dut.u_ring_fifo
        self.ring_attempts: deque[int] = deque()  # cycles of event_packer's write attempts to come
        self.ring_open: deque[tuple[int, RingPacket]] = deque()  # (cycle of its last write attempt, packet)
        self.ring_fail = False  # an attempt found the FIFO full since the last packet closed
        self.ring_pending = False  # a drop whose overflow_before has not gone out
        self.ring_commit = self.ring_drop_pkts = self.ring_drop_entries = 0  # the model's counters
        self.ring_want: deque[bytes] = deque()  # model entries not read from the ring yet
        self.ring_got: deque[tuple[int, bytes]] = deque()  # (index, entry) read, not compared yet
        self.ring_read = 0  # entries read and compared
        self.ring_flags: list[int] = []  # indexes of the entries read with overflow_before
        self.ring_orders: list[tuple[int, bytes]] = []  # (index, entry) of the order entries read
        self.ring_order_pos: list[int] = []  # packet entries read before each order entry
        self.ring_bounds: set[int] = {0}  # packet entries in the model before each packet's first entry
        self.ring_wanted = 0  # packet entries the model has given so far
        self.ring_log: list[dict] = []  # entries read, decoded (with keep)
        self.ring_size_log2 = 0
        self.retired = False  # set before a reset of the core: the chain model does not follow resets
        self.free_at: int | None = None  # sim time at which the last send() returned, just after a net edge
        cocotb.start_soon(self._monitor())

    async def send(self, frame: bytes, tuser: bool = False, gap: int = 0, name: str = "") -> Sent:
        s = Sent(name or f"frame {len(self.done) + len(self.queue)}", frame, tuser)
        self.queue.append(s)
        self.stat_q.append(s)
        d = self.dut
        if not gap and get_sim_time() != self.free_at:
            # Called between net edges (e.g. after a host_clk wait): every beat must be driven just after a
            # net edge, where the monitor reads the beat the next edge takes. A beat driven mid-cycle is taken
            # at the next edge but already replaced when the monitor looks (HFT_SEED=454425983 net2host).
            await RisingEdge(d.net_clk)
        for _ in range(gap):
            d.s_axis_rx_tvalid.value = 0
            await RisingEdge(d.net_clk)
        beats = [frame[i : i + 8] for i in range(0, len(frame), 8)]
        for k, beat in enumerate(beats):
            last = k == len(beats) - 1
            d.s_axis_rx_tdata.value = int.from_bytes(beat.ljust(8, b"\0"), "little")
            d.s_axis_rx_tkeep.value = (1 << len(beat)) - 1
            d.s_axis_rx_tlast.value = int(last)
            d.s_axis_rx_tuser.value = int(tuser and last)
            d.s_axis_rx_tvalid.value = 1
            await RisingEdge(d.net_clk)
        d.s_axis_rx_tvalid.value = 0
        self.free_at = get_sim_time()
        return s

    async def finish(self, limit: int = 50) -> None:
        for _ in range(limit):
            if not (self.stat_q or self.pay_q or self.in_flight or self.mold_q or self.cur or self.out_q
                    or self.itch_q or self.fwd_q or self.ring_open):  # fmt: skip
                return
            await RisingEdge(self.dut.net_clk)
        raise AssertionError(
            f"{len(self.stat_q)} frame(s) without a stat event, {len(self.pay_q)} without payload, "
            f"{len(self.mold_q) + len(self.out_q) + int(self.cur is not None)} without a packet event"
        )

    async def _monitor(self) -> None:
        d, r = self.dut, self.root
        while True:
            await RisingEdge(d.net_clk)
            await ReadOnly()
            if self.retired:
                return
            self.cycle += 1
            assert not r.net_rst.value, "net reset after start (the chain model does not follow resets)"
            self._itch_out()
            if d.s_axis_rx_tvalid.value:  # this beat and the cfg_* now are sampled at the next edge
                if self.in_flight is None:
                    self.in_flight, self.beat = self.queue.popleft(), 0
                    self.in_flight.rx_en = int(r.cfg_rx_en.value)
                    self.start_cfg = read_cfg(r)
                s = self.in_flight
                if self.beat == STAGE_A_BEAT:
                    s.cfg = read_cfg(r)
                    s.want = expect(s.frame, s.tuser, to_rx(s.cfg, s.rx_en))
                    if s.want.payload is not None:
                        self.pay_q.append(s)
                        self.mold_q.append(s)
                if d.s_axis_rx_tlast.value and s.want is None:
                    # Ends before stage A: shorter than the Ethernet + IPv4 headers, so only rx_en
                    # (at SOF) and tuser decide (DISABLED, FCS or LEN); the other cfg_* are unused.
                    assert len(s.frame) < 42, f"{s.name}: {len(s.frame)} B frame without a stage A beat"
                    s.cfg = self.start_cfg
                    s.want = expect(s.frame, s.tuser, to_rx(s.cfg, s.rx_en))
                    assert s.want.payload is None
                if d.s_axis_rx_tlast.value:
                    beats = -(-len(s.frame) // 8)
                    assert self.beat + 1 == beats, f"{s.name}: tlast after {self.beat + 1} beats, frame has {beats}"
                    if read_cfg(r) != self.start_cfg:
                        self.cfg_changed_in_frame += 1
                    self.in_flight = None
                self.beat += 1
            if r.stat_valid.value:
                self._stat()
            if d.m_msg_valid.value:
                self._mold_msg()
            if d.m_pkt_valid.value:
                self._mold_pkt()
            self._mold_feed()
            self._mold_input()  # after the output checks: its timeline entries are for later cycles
            if d.m_axis_udp_tvalid.value:
                self._payload_beat()
            self._sym_port()  # after this cycle's lookups (_mold_msg): READ_FIRST
            self._ring_net()

    def _stat(self) -> None:
        assert self.stat_q, "stat event with no frame outstanding"
        s = self.stat_q.popleft()
        assert s.want is not None, f"{s.name}: stat event before its stage A beat"
        got = (int(self.root.stat_reason.value), int(self.root.stat_bytes.value))
        assert got == (s.want.reason, s.want.nbytes), (
            f"{s.name}: stat {got}, model ({s.want.reason.name}, {s.want.nbytes})"
        )
        if self.keep:
            self.done.append(s)

    def _payload_beat(self) -> None:
        d = self.dut
        assert self.pay_q, "payload beat with no packet expected"
        s = self.pay_q[0]
        keep = int(d.m_axis_udp_tkeep.value)
        self.pkt += int(d.m_axis_udp_tdata.value).to_bytes(8, "little")[: keep.bit_count()]
        if d.m_axis_udp_tlast.value:
            self.pay_q.popleft()
            assert bytes(self.pkt) == s.want.payload, f"{s.name}: payload differs from the model"
            assert bool(d.m_axis_udp_tuser.value) == s.want.aborted, f"{s.name}: abort flag"
            meta = RxMeta(*(int(h.value) for h in (d.m_udp_src_ip, d.m_udp_dst_ip, d.m_udp_dst_port,
                                                   d.m_udp_len, d.m_udp_filter_idx)))  # fmt: skip
            assert meta == s.want.meta, f"{s.name}: metadata {meta}, model {s.want.meta}"
            self.pkt.clear()

    # ---- moldudp64_rx: the chain model
    def _resync(self, where: str) -> tuple[bool, int]:
        learn, seq = bool(self.root.cfg_resync_learn.value), int(self.root.cfg_resync_seq.value)
        self.resyncs.append((get_sim_time(), learn, where))
        return learn, seq

    def _mold_input(self) -> None:
        """The beat on moldudp64_rx's input in this cycle (sampled at the next edge) and the resync
        pulse with it: a first beat takes the FEED cfg_* and the pulse before the packet; a pulse in
        a later beat of the packet (gaps and tlast included) waits for the packet's update."""
        d, r = self.dut, self.root
        resync = bool(r.cfg_resync.value)
        if d.m_axis_udp_tvalid.value and self.cur is None:
            assert self.mold_q, "packet into moldudp64_rx that F2 did not deliver"
            s = self.mold_q.popleft()
            if resync:
                self.state = mold.resync(self.state, *self._resync("first"))
                self.resync_applied.append(get_sim_time())
                self.timeline.append((self.cycle + 1, self.state))
            self.cur_cfg = read_feed_cfg(r)
            cfg = to_mold(self.cur_cfg)
            want, self._after = mold.expect(s.want.payload, s.want.aborted, s.want.meta.filter_idx, cfg, self.state)
            itch = ItchConfig(self.cur_cfg.class_en, self.cur_cfg.class_filter)
            self.cur = MoldPkt(s, int(d.m_udp_sof_ts.value), cfg, self.state, want, itch, deque(want.msgs))
            self.cur.epoch = int(r.cfg_epoch.value)
            self.out_q.append(self.cur)
        elif self.cur is not None:
            if resync:
                self.waiting = self._resync("waited")
                self.cur.resync_waited = True
        elif resync:
            self.state = mold.resync(self.state, *self._resync("between"))
            self.resync_applied.append(get_sim_time())
            self.timeline.append((self.cycle + 1, self.state))
        if self.cur is not None and d.m_axis_udp_tvalid.value and d.m_axis_udp_tlast.value:
            after = self._after
            if self.waiting:  # the last waiting request, after the packet's own update
                after = mold.resync(after, *self.waiting)
                self.resync_applied.append(get_sim_time())
                self.waiting = None
            if read_feed_cfg(r) != self.cur_cfg:
                self.feed_cfg_changed_in_pkt += 1
            self.state = after
            self.timeline.append((self.cycle + 2, after))
            self.cur.tlast = self.cycle
            self.cur = None

    def _mold_feed(self) -> None:
        """feed_* against the model state visible in this cycle."""
        while self.timeline and self.timeline[0][0] <= self.cycle:
            self.exp = self.timeline.pop(0)[1]
        m = self.mold
        got = FeedState(int(m.feed_expected_seq.value), bool(m.feed_synced.value), bool(m.feed_eos.value))
        assert got == self.exp, f"cycle {self.cycle}: feed state {got}, model {self.exp}"

    def _mold_msg(self) -> None:
        d = self.dut
        assert self.out_q, "message with no packet outstanding"
        p = self.out_q[0]
        name = p.sent.name
        assert p.msgs, f"{name}: message after the last expected one (seq {int(d.m_msg_seq.value)})"
        seq, data = p.msgs.popleft()
        got_seq, n = int(d.m_msg_seq.value), int(d.m_msg_len.value)
        vec = int(d.m_msg_data.value).to_bytes(MAX_MSG, "little")
        assert got_seq == seq, f"{name}: message seq {got_seq}, model {seq}"
        assert n == len(data) and vec[:n] == data, f"{name}: seq {seq}: {vec[:n].hex()}, model {data.hex()}"
        assert not any(vec[n:]), f"{name}: seq {seq}: bytes after the length are not 0"
        assert int(d.m_msg_sof_ts.value) == p.ts, f"{name}: seq {seq}: m_msg_sof_ts is not its packet's"
        ctx = int(d.m_msg_ctx.value)
        assert ctx == p.epoch << 2 * N_CLASS | p.itch.class_filter << N_CLASS | p.itch.class_en, (
            f"{name}: seq {seq}: m_msg_ctx {ctx:#x}"
        )
        ev, res = itch_expect(data, p.itch, self.bm)  # the lookup in this cycle: before its write
        if p.want.status in ACCEPTED:
            self.places[(res.cls, *msg_place(p.sent.want.payload, seq))] += 1
        self.itch_q.append((self.cycle, ev, res, seq, p.ts, name, p.epoch))
        if ev is not None:
            p.out.append((seq, ev))
            self.ring_attempts.append(self.cycle + WRITE_MSG)

    def _mold_pkt(self) -> None:
        d = self.dut
        assert self.out_q, "packet event with no packet outstanding"
        p = self.out_q.popleft()
        name, w = p.sent.name, p.want
        assert not p.msgs, f"{name}: packet event before {len(p.msgs)} message(s)"
        status = int(d.m_pkt_status.value)
        assert status == w.status, f"{name}: status {status}, model {w.status.name}"
        got = (int(d.m_pkt_gap.value), int(d.m_pkt_msgs.value), int(d.m_pkt_dup_msgs.value),
               int(d.m_pkt_oversize.value), bool(d.m_pkt_synced_now.value))  # fmt: skip
        want = (w.gap, len(w.msgs), w.dup_msgs, w.oversize, w.synced_now)
        assert got == want, f"{name}: (gap, msgs, dup, oversize, synced_now) {got}, model {want}"
        payload = p.sent.want.payload
        if len(payload) >= HDR_LEN:
            hdr = (int.from_bytes(payload[10:18], "big"), int.from_bytes(payload[18:20], "big"))
            assert (int(d.m_pkt_seq.value), int(d.m_pkt_count.value)) == hdr, f"{name}: header seq/count"
        assert self.cycle - p.tlast == PKT_LATENCY, f"{name}: packet event {self.cycle - p.tlast} cycles after tlast"
        assert int(d.m_pkt_sof_ts.value) == p.ts, f"{name}: m_pkt_sof_ts is not its packet's"
        ctx = int(d.m_pkt_ctx.value)
        assert ctx == p.epoch << 2 * N_CLASS | p.itch.class_filter << N_CLASS | p.itch.class_en, (
            f"{name}: m_pkt_ctx {ctx:#x}"
        )
        if self.keep:
            if w.status in ACCEPTED:
                self.accepted_msgs += w.msgs
            self.mold_done.append(p)
        want_fwd = {k: int(getattr(d, f"m_pkt_{k}").value) for k in FWD_PORTS} | {"epoch": p.epoch}
        self.fwd_q.append((self.cycle, want_fwd))
        ring = RingPacket(S(status), want_fwd["seq"], w.gap, p.ts, p.epoch, tuple(p.out))
        last = self.cycle + WRITE_MSG - 1
        if status in ACCEPTED:
            for _ in range(int(w.gap != 0) + int(status == S.EOS)):
                last += 1
                self.ring_attempts.append(last)
        self.ring_open.append((max(last, self.cycle + WRITE_MSG + 1), ring))

    # ---- itch_decoder: the chain model
    def _itch_out(self) -> None:
        """Results, events and forwarded packet events due in this cycle (exact latency)."""
        d = self.dut
        if d.m_res_valid.value:
            assert self.itch_q, f"cycle {self.cycle}: ITCH result with no message outstanding"
            cyc, ev, res, seq, ts, name, epoch = self.itch_q.popleft()
            assert self.cycle - cyc == ITCH_LATENCY, (
                f"{name}: seq {seq}: result {self.cycle - cyc} cycles after the message"
            )
            got = Result(ItchClass(int(d.m_res_class.value)), Outcome(int(d.m_res_outcome.value)))
            assert got == res, f"{name}: seq {seq}: result {got}, model {res}"
            assert bool(d.m_ev_valid.value) == (ev is not None), f"{name}: seq {seq}: m_ev_valid"
            if ev is not None:
                event = {k: int(getattr(d, f"m_ev_{k}").value) for k in (*EV_PORTS, "class", "type", "len", "seq",
                                                                          "sof_ts", "locate", "tracking", "ts", "raw")}  # fmt: skip
                want = {k: getattr(ev, k) for k in EV_PORTS} | {
                    "class": ev.cls.value, "type": ev.type, "len": ev.length, "seq": seq, "sof_ts": ts,
                    "locate": ev.locate, "tracking": ev.tracking, "ts": ev.timestamp,
                    "raw": int.from_bytes(ev.raw.ljust(MAX_MSG, b"\0"), "little"),
                }  # fmt: skip
                diff = {k: (event[k], want[k]) for k in want if event[k] != want[k]}
                assert not diff, f"{name}: seq {seq}: event (DUT, model) differ: {diff}"
                assert int(d.m_ev_epoch.value) == epoch, f"{name}: seq {seq}: m_ev_epoch, its packet's {epoch}"
                if self.keep:
                    self.itch_events.append((name, event))
            self.itch_tally[got] += 1
            if self.keep:
                self.itch_results.append((name, got))
        else:
            assert not d.m_ev_valid.value, f"cycle {self.cycle}: m_ev_valid without m_res_valid"
            assert not self.itch_q or self.cycle - self.itch_q[0][0] < ITCH_LATENCY, (
                f"{self.itch_q[0][5]}: seq {self.itch_q[0][3]}: ITCH result missing"
            )
        if d.m_fwd_pkt_valid.value:
            assert self.fwd_q, f"cycle {self.cycle}: forwarded packet event with none outstanding"
            cyc, want = self.fwd_q.popleft()
            assert self.cycle - cyc == ITCH_LATENCY, f"forwarded packet event {self.cycle - cyc} cycles late"
            got = {k: int(getattr(d, f"m_fwd_pkt_{k}").value) for k in (*FWD_PORTS, "epoch")}
            assert got == want, f"forwarded packet event {got}, moldudp64_rx's {want}"
        else:
            assert not self.fwd_q or self.cycle - self.fwd_q[0][0] < ITCH_LATENCY, "forwarded packet event missing"

    def _sym_port(self) -> None:
        """A bitmap write the decoder takes in this cycle: the model copy changes after the cycle's
        lookups."""
        u = self.dut.u_itch
        if u.sym_req_valid.value and u.sym_req_ready.value and u.sym_req_wr.value:
            self.bm.write(int(u.sym_req_addr.value), int(u.sym_req_wdata.value), int(u.sym_req_wstrb.value))
            self.sym_writes.append(self.cycle)

    # ---- the ring path: the ring model
    def _ring_net(self) -> None:
        """event_packer never raises wr_en on a full FIFO, so the attempts come from the model. A packet's attempts
        end before the next packet's start, so those that found the FIFO full up to its end are that packet's."""
        while self.ring_open and self.ring_open[0][0] < self.cycle:
            self._ring_close(self.ring_open.popleft()[1])
        if self.ring_attempts and self.ring_attempts[0] == self.cycle:
            self.ring_attempts.popleft()
            f = self.fifo
            if f.full.value or f.wr_rst_busy.value:
                self.ring_fail = True

    def _ring_close(self, pkt: RingPacket) -> None:
        r = expect_entries([replace(pkt, dropped=self.ring_fail)], self.ring_pending)
        self.ring_fail, self.ring_pending = False, r.overflow_pending
        self.ring_commit += len(r.entries)
        self.ring_drop_pkts += r.drop_pkts
        self.ring_drop_entries += r.drop_entries
        self.ring_want.extend(r.entries)
        self.ring_wanted += len(r.entries)
        self.ring_bounds.add(self.ring_wanted)
        self._ring_compare()

    def ring_entry(self, idx: int, entry: bytes) -> None:
        """An entry the host read from the ring. An order entry is set apart with the number of packet entries
        read before it."""
        if decode(entry)["kind"] in (Kind.ORDER_SENT, Kind.RISK_REJECT):
            self.ring_orders.append((idx, entry))
            self.ring_order_pos.append(self.ring_read + len(self.ring_got))
            return
        self.ring_got.append((idx, entry))
        self._ring_compare()

    def check_order_positions(self) -> None:
        """After drain(): every order entry sits between two packets' entries (P8: an order entry never enters a
        packet unit)."""
        inside = [(k, pos) for k, pos in enumerate(self.ring_order_pos) if pos not in self.ring_bounds]
        assert not inside, f"order entries inside a packet's entries (order k, packet entries before): {inside}"

    def _ring_compare(self) -> None:
        while self.ring_want and self.ring_got:
            idx, entry = self.ring_got.popleft()
            want = stamp(self.ring_want.popleft(), idx, self.ring_size_log2)
            assert entry == want, f"ring entry {idx}: {entry.hex()}, model {want.hex()}"
            self.ring_read += 1
            got = decode(entry)
            if got["flags"] & FLAG_OVERFLOW_BEFORE:
                self.ring_flags.append(idx)
            if self.keep:
                self.ring_log.append(got)

    def check_ring_counters(self, v: dict[str, int]) -> None:
        """A snapshot taken after finish(): the ring counters against the model (order entries: those read)."""
        got = (v["RING_COMMIT_ENTRIES"], v["RING_DROP_PKTS"], v["RING_DROP_ENTRIES"])
        want = (self.ring_commit + len(self.ring_orders), self.ring_drop_pkts, self.ring_drop_entries)
        assert got == want, f"(commit, drop packets, drop entries) {got}, model {want}"


class RingHost:
    """Host memory on m_axi_hmw_* and the host: RING registers through the CSR bus, the model's consumer."""

    def __init__(self, dut, w: Wrap, sysm: System, size_log2: int, base: int = RING_BASE):
        self.dut, self.w, self.sysm = dut, w, sysm
        self.mem = Ram(write_bus(dut, "m_axi_hmw"), dut.host_clk, dut.u_wrap.host_rst, size=RING_MEM)
        self.mem.log.setLevel(logging.WARNING)  # it logs one line per burst at INFO
        self.size_log2, self.base = size_log2, base
        self.cons = RingConsumer(self.read, self._post, base, size_log2)
        self.pacing = PACINGS["fast"]
        self.hold = False  # the consumer stops reading
        self.polling = False  # a poll or its CONS_IDX write is under way
        self.post: int | None = None  # CONS_IDX value to write
        sysm.ring_size_log2 = size_log2
        cocotb.start_soon(self._no_underflow())

    def read(self, addr: int, n: int) -> bytes:
        return self.mem.read(addr % RING_MEM, n)

    def _post(self, idx: int) -> None:
        self.post = idx

    async def _no_underflow(self) -> None:
        await RisingEdge(tap(self.dut, "ring_fifo_underflow"))
        raise AssertionError("event_ring_writer read the commit FIFO while it was empty")

    async def configure(self) -> None:
        """The host's bring-up: the region is zero; base, size, CONS_IDX = 0."""
        for reg, value in ((RING_BASE_LO, self.base & 0xFFFF_FFFF), (RING_BASE_HI, self.base >> 32),
                           (RING_SIZE_LOG2, self.size_log2), (CONS_IDX, 0)):  # fmt: skip
            assert await self.w.drv.write(reg, value) == OKAY

    async def enable(self) -> None:
        await self.configure()
        assert await self.w.drv.write(RING_CTRL, 1) == OKAY
        cocotb.start_soon(self._consumer())

    async def _consumer(self) -> None:
        clk, done = self.dut.host_clk, 0
        while True:
            if self.hold:
                await RisingEdge(clk)
                continue
            self.polling = True
            entry = self.cons.poll()
            wait = self.pacing.period
            if entry is not None:
                self.sysm.ring_entry(self.cons.idx - 1, entry)
                done += 1
                wait = self.pacing.wait_after(done)
            if self.post is not None:
                idx, self.post = self.post, None
                assert await self.w.drv.write(CONS_IDX, idx) == OKAY
            self.polling = False
            for _ in range(wait):
                await RisingEdge(clk)

    async def stop(self) -> None:
        """Stop reading and tell the hardware how far the host got."""
        self.hold = True
        while self.polling:
            await RisingEdge(self.dut.host_clk)
        self.cons.flush()
        idx, self.post = self.post, None
        assert await self.w.drv.write(CONS_IDX, idx) == OKAY

    async def settle(self, cycles: int = 400) -> None:
        """Long enough for what can move to move: the FIFO pointers, the writer and the memory."""
        for _ in range(cycles):
            await RisingEdge(self.dut.host_clk)

    async def live(self, lo: int) -> int:
        """A live 64-bit counter by the host rule: HI, LO, HI, again if the two HI differ."""
        drv = self.w.drv
        while True:
            hi = (await drv.read(lo + 4))[0]
            low = (await drv.read(lo))[0]
            if (await drv.read(lo + 4))[0] == hi:
                return hi << 32 | low

    async def answered(self) -> int:
        return await self.live(RING_WRITTEN_LO) + await self.live(RING_BRESP_ERR_LO)

    async def drain(self, limit: int = 2_000_000, orders: int = 0) -> None:
        """Read until every committed entry is read and answered: then the ring and the FIFO are empty. orders:
        the order entries the test expects (they come from the order path, not from the packet model)."""
        sysm = self.sysm
        await sysm.finish()
        self.pacing, self.hold = PACINGS["fast"], False
        for _ in range(limit):
            await RisingEdge(self.dut.host_clk)
            if sysm.ring_read == sysm.ring_commit and len(sysm.ring_orders) >= orders:
                break
        else:
            raise AssertionError(f"{sysm.ring_read} ring entries read, {sysm.ring_commit} committed; "
                                 f"{len(sysm.ring_orders)} order entries read, {orders} expected")  # fmt: skip
        assert not sysm.ring_want and not sysm.ring_got
        assert len(sysm.ring_orders) == orders, f"{len(sysm.ring_orders)} order entries read, {orders} expected"
        total = sysm.ring_commit + orders
        for _ in range(ANSWER_POLLS):  # an entry read is in memory: its answer is a few cycles away
            if (answered := await self.answered()) == total:
                sysm.check_order_positions()
                return
        raise AssertionError(f"{total} entries committed and read, the counters answer for {answered}")

    async def check_quiet(self, v: dict[str, int]) -> None:
        """A snapshot taken after drain(): the model's counters and the host side of the identity."""
        self.sysm.check_ring_counters(v)
        written, errors = await self.live(RING_WRITTEN_LO), await self.live(RING_BRESP_ERR_LO)
        assert v["RING_COMMIT_ENTRIES"] == written + errors, (
            f"RING_COMMIT_ENTRIES {v['RING_COMMIT_ENTRIES']}, RING_WRITTEN {written}, RING_BRESP_ERR {errors}"
        )
        assert await self.w.drv.read(PROD_IDX) == (self.cons.idx & 0xFFFF_FFFF, OKAY)
        assert await self.w.drv.read(RING_STATUS) == (0, OKAY)
        assert await self.w.drv.read(RING_BUSY) == (1, OKAY), "the ring runs"


async def start(dut) -> tuple[Wrap, System]:
    """Idle inputs, the reset source asserted, both clocks; release the reset and wait until both
    synchronized resets are low, then start the timestamp counter at a random value."""
    net_ps, host_ps, jit = profile()
    for name in ("awvalid", "wvalid", "bready", "arvalid", "rready"):
        getattr(dut, f"s_axil_{name}").value = 0
    for name, v in (("tvalid", 0), ("tdata", 0), ("tkeep", 0), ("tlast", 0), ("tuser", 0)):
        getattr(dut, f"s_axis_rx_{name}").value = v
    for name in ("awready", "wready", "bvalid", "bresp"):  # no host memory until a test attaches a RingHost
        getattr(dut, f"m_axi_hmw_{name}").value = 0
    dut.m_axis_tx_tready.value = 1  # the order MAC takes every beat unless a test holds it
    dut.rst_in.value = 1
    start_clock(dut.net_clk, net_ps, jit)
    start_clock(dut.host_clk, host_ps, jit)
    for _ in range(6):
        await RisingEdge(dut.host_clk)
        await RisingEdge(dut.net_clk)
    dut.rst_in.value = 0
    for _ in range(100):
        await RisingEdge(dut.host_clk)
        if not (dut.u_wrap.host_rst.value or dut.u_wrap.net_rst.value):
            break
    else:
        raise AssertionError("the synchronized resets never fell")
    t0 = random.getrandbits(64)
    dut.ts_q.value = t0  # counts on from here, one per net_clk edge
    await RisingEdge(dut.net_clk)
    await ReadOnly()
    assert int(dut.ts_q.value) == (t0 + 1) & MASK64, "ts_q did not take the random start value"
    await RisingEdge(dut.host_clk)
    w = Wrap(dut, dut.u_wrap)
    w.snap = Snap(w, drive=False)
    return w, System(dut, w)


async def configure(w: Wrap, cfg: RxConfig) -> None:
    """Software: write the NET registers, commit, wait until applied."""
    await w.write_cfg(to_net(cfg))
    await w.commit()
    await w.wait_idle()


async def configure_feed(w: Wrap, cfg: FeedCfg, resync: bool = False) -> None:
    """Software: write the FEED registers, FEED_COMMIT (commit or resync), wait until applied."""
    await w.feed.write_cfg(cfg)
    await w.feed.commit(resync)
    await w.feed.wait_idle()


async def snapshot_checked(w: Wrap) -> list[int]:
    """Software protocol (read STATS_SEQ, request, wait, read), checked against the model and the
    ITCH accounting identities."""
    seq, got = await w.snap.snapshot()
    await w.snap.check(seq, got)
    check_itch_identities(got)
    return got


def check_itch_identities(values: list[int]) -> None:
    """Both ITCH identities hold in every snapshot (all counters start at 0 with the reset, so a
    snapshot holds them absolutely, and every pair of snapshots holds them for the difference):
    the ITCH_<class> counters sum to MOLD_MSGS (the same committed messages), and the outcome
    counters sum to the class counters (one class and one outcome per result). The ring identity too
    (audit/13 S6, audit/14 decision 30): every OUT message, GAP and EOS of an accepted packet, every ORDER_SENT
    and every RISK_REJECT is committed, dropped (a packet's entries, or a lost reject) or waiting in
    event_packer's order queue."""
    v = named(values)
    classes = sum(v[f"ITCH_{c.name}"] for c in ItchClass) & MASK64
    outcomes = sum(v[f"ITCH_{o.name}"] for o in Outcome) & MASK64
    assert classes == v["MOLD_MSGS"], f"sum of ITCH_<class> {classes}, MOLD_MSGS {v['MOLD_MSGS']}"
    assert outcomes == classes, f"ITCH_OUT + FILTERED + MASKED {outcomes}, sum of ITCH_<class> {classes}"
    ring = (v["RING_COMMIT_ENTRIES"] + v["RING_DROP_ENTRIES"] + v["RING_DROP_ORDERS"] + v["RING_ORDER_QUEUED"]) & MASK64
    rejects = sum(v[k] for k in v if k.startswith("RISK_REJECT_"))
    entries = (v["ITCH_OUT"] + v["MOLD_GAP_EVENTS"] + v["MOLD_EOS"] + v["ORDERS_SENT_HW"] + v["ORDERS_SENT_HOST"]
               + rejects) & MASK64  # fmt: skip
    assert ring == entries, (
        f"RING_COMMIT_ENTRIES + DROP_ENTRIES + DROP_ORDERS + ORDER_QUEUED {ring}, "
        f"ITCH_OUT + GAP_EVENTS + EOS + ORDERS_SENT_* + RISK_REJECT_* {entries} ({v})"
    )


def named(values: list[int]) -> dict[str, int]:
    """Snapshot values by register name (STATS.<n> as <n>, FEED.<n> as <n>)."""
    return {n.split(".", 1)[1]: v for n, v in zip(SNAP_NAMES, values)}


def accounted(v: dict[str, int]) -> int:
    """MOLD_MSGS + MOLD_OVERSIZE_MSGS + MOLD_GAP_MSGS (mod 2^64)."""
    return (v["MOLD_MSGS"] + v["MOLD_OVERSIZE_MSGS"] + v["MOLD_GAP_MSGS"]) & MASK64


class FeedIdentity:
    """The MoldUDP64 accounting identity between consecutive snapshots (audit/11 S1 notes, rule 3):
    EXPECTED_SEQ moves by MOLD_MSGS + MOLD_OVERSIZE_MSGS + MOLD_GAP_MSGS. Checked when the feed is
    in sync at both snapshots and no resync was applied from FEED_DELAY + 2 net edges before the
    first acceptance edge on (a waiting one counts at its packet's tlast), so E moved only by
    accepted packets. It also catches a feed state that is not aligned with the counters."""

    def __init__(self, w: Wrap, sysm: System):
        self.w, self.sysm = w, sysm
        self.prev: tuple[int, dict[str, int]] | None = None
        self.checked = 0

    def check(self, seq: int, values: list[int]) -> None:
        snap = self.w.snap
        edge = snap.accepts[seq - 1]
        v, prev = named(values), self.prev
        self.prev = (edge, v)
        if prev is None:
            return
        p_edge, p = prev
        lo = snap.edge_index[p_edge] - FEED_DELAY - 2
        if not (v["FEED_STATE"] & 1 and p["FEED_STATE"] & 1):
            return
        if any(lo <= snap.edge_index[t] and t <= edge for t in self.sysm.resync_applied):
            return
        moved = (v["EXPECTED_SEQ"] - p["EXPECTED_SEQ"]) & MASK64
        counted = (accounted(v) - accounted(p)) & MASK64
        assert moved == counted, f"snapshot {seq}: EXPECTED_SEQ moved {moved}, counters account for {counted}"
        self.checked += 1


# ---------------------------------------------------------------------------------------------


@cocotb.test(timeout_time=5, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_bring_up(dut):
    """02 §3.4 scenario 1, F5 part: identify the device, frames before any commit are dropped
    (DISABLED), configure one filter and commit, then accepted frames, wrong-port frames and FCS
    errors; the counters read through a snapshot are the hand-counted values. The feed is never
    committed, so every payload packet reaches moldudp64_rx as MOLD_DISABLED."""
    w, sysm = await start(dut)
    assert await w.drv.read(ID) == (0x48465431, OKAY)
    assert await w.drv.read(VERSION) == (0x0005_0005, OKAY)
    frames = []
    for i in range(5):  # before any commit: receiver off
        frames.append((await sysm.send(udp_frame(bytes(range(20 + i))), gap=2)).frame)
    await configure(w, RxConfig(True, "02:00:00:00:00:01", False, (("10.0.0.2", 5000, True),)))
    for i in range(10):
        frames.append((await sysm.send(udp_frame(random.randbytes(18 + 7 * i)), gap=1)).frame)
    for _ in range(3):
        frames.append((await sysm.send(udp_frame(random.randbytes(30), dport=5001), gap=1)).frame)
    for _ in range(2):
        frames.append((await sysm.send(udp_frame(random.randbytes(30)), tuser=True, gap=1)).frame)
    await sysm.finish()
    values = await snapshot_checked(w)
    got = dict(zip(COUNTERS, values))
    assert got["RX_PKTS"] == 20 and got["RX_BYTES"] == sum(len(f) for f in frames)
    assert (got["DROP_DISABLED"], got["DROP_FILTER"], got["DROP_FCS"]) == (5, 3, 2)
    assert sum(got[f"DROP_{n}"] for n in DROP_LO) == 10
    assert [s.want.reason for s in sysm.done].count(RxReason.OK) == 10
    v = named(values)
    assert v["MOLD_DISABLED"] == 12, "10 accepted and 2 FCS frames reach moldudp64_rx"
    assert sum(v[f"MOLD_{s.name}"] for s in S) == 12 and accounted(v) == 0 and v["MOLD_DUP_MSGS"] == 0
    assert (v["EXPECTED_SEQ"], v["FEED_STATE"]) == (0, 0)


@cocotb.test(timeout_time=5, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_send_between_edges(dut):
    """Frames sent with no gap between net edges (after a falling net edge or a host_clk edge, as after a
    snapshot): the driver starts them on the next net edge, so the monitor sees every beat. One beat, one
    beat plus a byte and longer, each also back to back (HFT_SEED=454425983 net2host: a 5 B frame sent
    after a snapshot went unseen and the next stat event found it before its stage A beat)."""
    w, sysm = await start(dut)
    lengths = [5, 8, 9, 16, 17, 60]
    for n in lengths:
        await FallingEdge(dut.net_clk)
        await sysm.send(random.randbytes(n))
        await RisingEdge(dut.host_clk)
        await sysm.send(random.randbytes(n))
        await sysm.send(random.randbytes(n))
    await sysm.finish()
    want = [(n, RxReason.DISABLED) for n in lengths for _ in range(3)]
    assert [(len(s.frame), s.want.reason) for s in sysm.done] == want


@cocotb.test(timeout_time=10, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_reason_counter_map(dut):
    """One frame for every reason code: exactly the counter at the hand-written address
    0x0420 + 8 * (reason - 1) moves by one (OK moves none), RX_PKTS by one, RX_BYTES by the frame
    length."""
    w, sysm = await start(dut)
    rng = random.Random(random.getrandbits(32))
    cfg = random_config(rng)
    by_reason = {}
    for t in random_traffic(rng, 400, cfg):
        by_reason.setdefault(t.intent, t)
    assert set(by_reason) == set(RxReason)

    async def read_all() -> dict[int, int]:
        addrs = [RX_PKTS_LO, RX_BYTES_LO, *DROP_LO.values()]
        await snapshot_checked(w)
        return {a: (await w.drv.read(a))[0] for a in addrs}

    for reason, t in by_reason.items():
        await configure(w, RxConfig(t.rx_en, cfg.local_mac, cfg.accept_bcast, cfg.filters))
        before = await read_all()
        s = await sysm.send(t.frame, t.tuser, gap=2, name=reason.name)
        await sysm.finish()
        assert s.want.reason == reason
        after = await read_all()
        moved = {a for a in after if after[a] != before[a]}
        want = {RX_PKTS_LO, RX_BYTES_LO} | ({DROP_LO[reason.name]} if reason != RxReason.OK else set())
        assert moved == want, f"{reason.name}: moved {sorted(hex(a) for a in moved)}"
        assert after[RX_PKTS_LO] - before[RX_PKTS_LO] == 1
        assert after[RX_BYTES_LO] - before[RX_BYTES_LO] == min(len(t.frame), 0xFFFF)


@cocotb.test(timeout_time=10, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_feed_bring_up(dut):
    """02 §3.4 scenario 1, F3 part. NET with line A (unicast) and line B (multicast), one packet
    before the FEED commit (DISABLED), then FEED (session check, mask A|B) and a hand-written
    MoldUDP64 stream: sync, the A/B copy, in order on B, heartbeat, a gap of 5, a partial overlap,
    another session, an oversize message, an FCS error, another feed's entry, end of session. The
    messages of the accepted packets and every FEED snapshot value are hand-counted. Then a resync
    to 5000 (set) and a learn resync, each followed by a packet."""
    w, sysm = await start(dut)
    await configure(w, NET_FEED)
    itch = {t: mold.itch_like(random, t) for t in "SADXEUCFPW"}

    async def send(payload: bytes, idx: int = 0, tuser: bool = False) -> None:
        await sysm.send(feed_frame(payload, idx), tuser, gap=2)

    await send(mold.pack(SESSION, 1, [itch["S"]]))  # feed not committed yet: DISABLED
    await sysm.finish()
    await configure_feed(w, FEED_ON)
    big = random.randbytes(100)
    await send(mold.pack(SESSION, 1000, [itch["S"], itch["A"], itch["D"]]))  # sync: E = 1003
    await send(mold.pack(SESSION, 1000, [itch["S"], itch["A"], itch["D"]]), idx=1)  # B copy: DUP, 3 dups
    await send(mold.pack(SESSION, 1003, [itch["X"], itch["E"]]), idx=1)  # E = 1005
    await send(mold.heartbeat(SESSION, 1005))
    await send(mold.pack(SESSION, 1010, [itch["U"]]))  # gap 5, E = 1011
    await send(mold.pack(SESSION, 1009, [itch["C"], itch["F"], itch["P"]]))  # 2 dups, 1011 out, E = 1012
    await send(mold.pack(b"SESSION002", 1012, [itch["S"]]))  # SESSION
    await send(mold.pack(SESSION, 1012, [big, itch["A"]]))  # 1012 oversize, 1013 out, E = 1014
    await send(mold.pack(SESSION, 1014, [itch["S"]]), tuser=True)  # ABORT (1014 out, discarded)
    await send(mold.pack(SESSION, 1014, [itch["S"]]), idx=2)  # OTHER_FEED
    await send(mold.eos(SESSION, 1014))
    await sysm.finish()
    statuses = [S(p.want.status) for p in sysm.mold_done]
    assert statuses == [S.DISABLED, S.OK, S.DUP, S.OK, S.HEARTBEAT, S.OK, S.OK, S.SESSION, S.OK, S.ABORT,
                        S.OTHER_FEED, S.EOS], statuses  # fmt: skip
    hand = [(1000, itch["S"]), (1001, itch["A"]), (1002, itch["D"]), (1003, itch["X"]), (1004, itch["E"]),
            (1010, itch["U"]), (1011, itch["P"]), (1013, itch["A"])]  # fmt: skip
    assert sysm.accepted_msgs == hand
    v = named(await snapshot_checked(w))
    want = {"OK": 5, "HEARTBEAT": 1, "EOS": 1, "DUP": 1, "DISABLED": 1, "OTHER_FEED": 1, "ABORT": 1, "SESSION": 1,
            "MSGS": 8, "DUP_MSGS": 5, "OVERSIZE_MSGS": 1, "GAP_EVENTS": 1, "GAP_MSGS": 5}  # fmt: skip
    for n in [s.name for s in S] + ["MSGS", "DUP_MSGS", "OVERSIZE_MSGS", "GAP_EVENTS", "GAP_MSGS"]:
        assert v[f"MOLD_{n}"] == want.get(n, 0), f"MOLD_{n} = {v[f'MOLD_{n}']}, hand-counted {want.get(n, 0)}"
    assert (v["EXPECTED_SEQ"], v["FEED_STATE"]) == (1014, 0b11)  # synced, eos
    assert (v["EXPECTED_SEQ"] - 1000) == accounted(v) == 14  # E_end - E_sync

    await configure_feed(w, replace(FEED_ON, resync_seq=5000), resync=True)  # set
    assert sysm.resyncs[-1][1:] == (False, "between")
    v = named(await snapshot_checked(w))
    assert (v["EXPECTED_SEQ"], v["FEED_STATE"]) == (5000, 0b01), "set: E = 5000, eos cleared"
    await send(mold.pack(SESSION, 5000, [itch["S"], itch["W"]]))
    await sysm.finish()
    v = named(await snapshot_checked(w))
    assert (v["EXPECTED_SEQ"], v["FEED_STATE"], v["MOLD_OK"], v["MOLD_MSGS"], v["MOLD_GAP_MSGS"]) == (5002, 1, 6, 10, 5)

    await configure_feed(w, replace(FEED_ON, resync_learn=1), resync=True)  # learn
    v = named(await snapshot_checked(w))
    assert (v["EXPECTED_SEQ"], v["FEED_STATE"]) == (5002, 0), "learn: not synced, E kept"
    await send(mold.pack(SESSION, 9000, [itch["S"]]))  # synchronizes: no gap
    await sysm.finish()
    assert sysm.mold_done[-1].want.synced_now
    v = named(await snapshot_checked(w))
    assert (v["EXPECTED_SEQ"], v["FEED_STATE"], v["MOLD_OK"], v["MOLD_MSGS"], v["MOLD_GAP_EVENTS"]) == (
        9001,
        1,
        7,
        11,
        1,
    )
    assert sysm.accepted_msgs[len(hand) :] == [(5000, itch["S"]), (5001, itch["W"]), (9000, itch["S"])]
    w.feed.check_done()


RANDOM_BINS = [
    "commit_while_busy", "snapshot_while_busy", "snapshot_on_stat_edge", "cfg_change_in_frame",
    *(f"reason_{r.name}" for r in RxReason),
]  # fmt: skip


@cocotb.test(timeout_time=2000, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_rx_csr_random(dut):
    """N_RANDOM frames from the F2 traffic generator (about half rejected) while software commits
    new random configurations (sometimes twice in a row) and takes snapshots (sometimes in bursts).
    Then, while no snapshot has landed on a stat edge, short frames back to back with a snapshot
    (coverage independent of the seed). Every frame is checked against the model under the
    configuration it was sampled with; every snapshot read is exact; coverage gate of audit/10
    §2.12 (CDC bins)."""
    w, sysm = await start(dut)
    rng = random.Random(random.getrandbits(32))
    cov = Coverage("rx_csr.tc_rx_csr_random", RANDOM_BINS)
    r = dut.u_wrap
    configs = [random_config(rng) for _ in range(6)]
    current = {"traffic": deque()}

    async def host_monitor():
        """Commit/snapshot requests that arrive while their path is busy (the coalescing bins)."""
        commit, snap = r.hwif_out.NET.NET_COMMIT.commit.value, r.hwif_out.STATS.STATS_CTRL.snapshot.value
        while True:
            await RisingEdge(r.host_clk)
            await ReadOnly()
            if commit.value and (r.commit_pending_q.value or not r.cfg_src_ready.value):
                cov.hit("commit_while_busy")
            if snap.value and (r.snap_pending_q.value or not r.snap_req_ready.value):
                cov.hit("snapshot_while_busy")

    async def software():
        n_commit = 0
        while len(sysm.done) < N_RANDOM:
            for _ in range(rng.randint(100, 800)):
                await RisingEdge(r.host_clk)
            if rng.random() < 0.5:
                cfg = rng.choice(configs)
                cfg = RxConfig(rng.random() < 0.85, cfg.local_mac, cfg.accept_bcast, cfg.filters)
                await w.write_cfg(to_net(cfg))
                await w.commit()
                if rng.random() < 0.3:
                    await w.commit()  # again at once: the first is still in flight
                current["traffic"] = deque(random_traffic(rng, 200, cfg))
                n_commit += 1
            else:
                for _ in range(rng.randint(1, 3)):
                    assert await w.drv.write(STATS_CTRL, 1) == OKAY
                await w.snap.quiet()
                seq = await w.snap.seq()
                values = await w.snap.read_counters()
                await w.snap.check(seq, values)
                check_itch_identities(values)
        assert n_commit > 5

    await configure(w, configs[0])
    current["traffic"] = deque(random_traffic(rng, 200, configs[0]))
    cocotb.start_soon(host_monitor())
    task = cocotb.start_soon(software())
    sent = 0
    while sent < N_RANDOM:
        if not current["traffic"]:
            current["traffic"] = deque(random_traffic(rng, 200, rng.choice(configs)))
        t = current["traffic"].popleft()
        await sysm.send(t.frame, t.tuser, gap=rng.choice([0, 0, 1, 3]))
        sent += 1
    await sysm.finish()
    await task

    def on_stat_edge() -> bool:
        events = {t for t, _, _ in w.snap.events}
        return any(a in events for a in w.snap.accepts)

    async def burst(frames: list) -> None:
        for t in frames:
            await sysm.send(t.frame, t.tuser)

    # Top-up: in the random phase a snapshot on a stat edge is chance (about 1.6 % of seeds have
    # none, e.g. HFT_SEED=1641716438). Short frames back to back put a stat event on every few net
    # edges, and a snapshot taken meanwhile lands on one within a few rounds; each is checked.
    for _ in range(200):
        if on_stat_edge():
            break
        short = [t for t in random_traffic(rng, 200, rng.choice(configs)) if len(t.frame) <= 64][:30]
        frames = cocotb.start_soon(burst(short))
        await snapshot_checked(w)
        await frames
        sent += len(short)
    await sysm.finish()
    await w.snap.quiet()
    final = await snapshot_checked(w)
    assert final[0] == sent
    for s in sysm.done:
        cov.hit(f"reason_{s.want.reason.name}")
    if sysm.cfg_changed_in_frame:
        cov.hit("cfg_change_in_frame")
    if on_stat_edge():
        cov.hit("snapshot_on_stat_edge")
    dut._log.info(f"{len(sysm.done)} frames, {len(w.committed)} commits, {len(w.snap.accepts)} snapshots, "
                  f"{sysm.cfg_changed_in_frame} frames with a cfg change in flight")  # fmt: skip
    cov.check(Path.cwd())  # the run directory


class ActionBag:
    """The random tests' software actions, drawn from a shuffled bag: the first bag holds one of each kind, every
    later one each kind `weights` times. Each kind runs within the first len(weights) actions and once in every
    bag after, so no software bin depends on the seed: drawn one by one, a 5 % resync never came in a whole
    tc_itch_random run (HFT_SEED=1921044236, jitter)."""

    def __init__(self, rng: random.Random, weights: dict[str, int]) -> None:
        self.rng, self.weights = rng, weights
        self.bag = list(weights)
        rng.shuffle(self.bag)

    def next(self) -> str:
        if not self.bag:
            self.bag = [kind for kind, n in self.weights.items() for _ in range(n)]
            self.rng.shuffle(self.bag)
        return self.bag.pop()


FEED_BINS = [
    *(f"status_{s.name}" for s in MoldStatus), "gap", "partial_dup", "oversize", "synced_now",
    "ab_dup", "ab_b_first", "f2_fcs", "f2_cut", "f2_filter_drop",
    "resync_learn", "resync_set", "resync_waited", "resync_between", "feed_cfg_change_in_packet",
    "identity_checked", "snapshot_while_traffic",
]  # fmt: skip
N_IDENTITY = 5  # snapshot pairs whose accounting identity tc_feed_random must check at least


@cocotb.test(timeout_time=3000, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_feed_random(dut):
    """N_FEED frames of random_feed packets (every MoldUDP64 outcome category) on lines A and B,
    with A/B copies (the copy right after, a few packets later or before the original), F2 faults
    (FCS error, a frame cut short, a wrong port), while software commits FEED configurations (mask
    without B, no session check, another session, feed off), resyncs (learn, or set near the
    expected seq), recommits NET and takes snapshots. Every message, packet event and feed state
    against the chain model; every snapshot exact; the accounting identity between consecutive
    snapshots in sync with no resync between them; coverage gate (11 §2.9)."""
    w, sysm = await start(dut)
    rng = random.Random(random.getrandbits(32))
    cov = Coverage("rx_csr.tc_feed_random", FEED_BINS)
    r = dut.u_wrap
    variants = [FEED_ON] * 6 + [
        replace(FEED_ON, filter_mask=0x01),  # line B is another feed's
        replace(FEED_ON, session_check=0),
        replace(FEED_ON, session=int.from_bytes(b"SESSION002", "big")),
        replace(FEED_ON, enable=0),
    ]
    identity = FeedIdentity(w, sysm)
    # Variants come from a shuffled bag, refilled when empty: each of them (feed off included) is
    # committed once in every 10 FEED configurations, so status_DISABLED does not depend on the seed.
    bag: list[FeedCfg] = []

    def next_variant() -> FeedCfg:
        if not bag:
            bag.extend(variants)
            rng.shuffle(bag)
        return bag.pop()

    async def snapshot() -> None:
        for _ in range(rng.randint(1, 3)):
            assert await w.drv.write(STATS_CTRL, 1) == OKAY
        await w.snap.quiet()
        seq = await w.snap.seq()
        values = await w.snap.read_counters()
        await w.snap.check(seq, values)
        identity.check(seq, values)
        check_itch_identities(values)
        if sysm.cur is not None or sysm.out_q:
            cov.hit("snapshot_while_traffic")

    done = {"traffic": False}
    # 40 % snapshots, 25 % FEED commits, 25 % resyncs (30 % of them learn), 10 % NET commits.
    actions = ActionBag(rng, {"snapshot": 16, "feed": 10, "resync_set": 7, "resync_learn": 3, "net": 4})

    async def software():
        while not done["traffic"]:
            for _ in range(rng.randint(100, 800)):
                await RisingEdge(r.host_clk)
            act = actions.next()
            if act == "snapshot":
                await snapshot()
            elif act == "feed":
                await configure_feed(w, next_variant())
            elif act.startswith("resync"):
                learn = act == "resync_learn"
                e = (sysm.state.expected + rng.randint(-30, 30)) % SEQ_MOD
                cfg = replace(FEED_ON, resync_learn=int(learn), resync_seq=e)
                cov.hit("resync_learn" if learn else "resync_set")
                await configure_feed(w, cfg, resync=True)
            else:
                await configure(w, NET_FEED)

    await configure(w, NET_FEED)
    await configure_feed(w, FEED_ON)
    task = cocotb.start_soon(software())
    pkts = mold.random_feed(rng, N_FEED, FeedConfig(True, True, SESSION, 0x03))
    later: list[tuple[int, mold.FeedPacket]] = []  # (send before this many more frames, copy)
    sent = 0

    async def send(p: mold.FeedPacket, idx: int) -> None:
        nonlocal sent
        frame, tuser = feed_frame(p.payload, idx), p.abort
        fault = rng.random()
        if fault < 0.03:
            tuser = True
            cov.hit("f2_fcs")
        elif fault < 0.06 and len(frame) > 43:
            frame = frame[: rng.randint(43, len(frame) - 1)]  # truncated: F2 aborts it
            cov.hit("f2_cut")
        elif fault < 0.08:
            frame = feed_frame(p.payload, idx, dport=7777)  # no filter entry: F2 drops it
            cov.hit("f2_filter_drop")
        await sysm.send(frame, tuser, gap=rng.choice([0, 0, 1, 3]))
        sent += 1

    for p in pkts:
        if sent >= N_FEED:
            break
        copy = p.filter_idx in (0, 1) and rng.random() < 0.4
        other = 1 - p.filter_idx if p.filter_idx in (0, 1) else p.filter_idx
        if copy and rng.random() < 0.2:
            await send(p, other)  # the copy first
            cov.hit("ab_b_first")
            copy = False
        await send(p, p.filter_idx)
        if copy:
            if rng.random() < 0.6:
                await send(p, other)
            else:
                later.append((rng.randint(1, 5), (p, other)))
        for item in [x for x in later if x[0] <= 1]:
            later.remove(item)
            await send(*item[1])
        later = [(k - 1, x) for k, x in later]
    for _, (p, idx) in later:
        await send(p, idx)
    await sysm.finish()
    done["traffic"] = True
    await task
    await w.feed.wait_idle()
    w.feed.check_done()
    await snapshot()
    assert sent >= N_FEED

    for p in sysm.mold_done:
        w_ = p.want
        cov.hit(f"status_{S(w_.status).name}")
        if w_.gap:
            cov.hit("gap")
        if w_.dup_msgs and w_.status == S.OK:
            cov.hit("partial_dup")
        if w_.oversize:
            cov.hit("oversize")
        if w_.synced_now:
            cov.hit("synced_now")
        if w_.status == S.DUP and p.sent.want.meta.filter_idx in (0, 1):
            cov.hit("ab_dup")
    for _, _, where in sysm.resyncs:
        if where in ("waited", "between"):
            cov.hit(f"resync_{where}")
    if sysm.feed_cfg_changed_in_pkt:
        cov.hit("feed_cfg_change_in_packet")
    if identity.checked >= N_IDENTITY:
        cov.hit("identity_checked")
    dut._log.info(f"{len(sysm.done)} frames, {len(sysm.mold_done)} MoldUDP64 packets, "
                  f"{len(sysm.accepted_msgs)} accepted messages, {len(sysm.resyncs)} resyncs, "
                  f"{len(w.snap.accepts)} snapshots, {identity.checked} identity checks")  # fmt: skip
    cov.check(Path.cwd())  # the run directory


def bit(c: ItchClass) -> int:
    return 1 << c.value


@cocotb.test(timeout_time=10, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_itch_bring_up(dut):
    """02 §3.4 scenario 1, F4 part (audit/12 §2.10). The feed with ITCH_CTRL: every class output,
    ORDER and TRADE through the symbol bitmap. The day starts with two Stock Directory messages and
    a System Event; software learns stock -> locate from the R events (their raw vector, as the
    host does) and subscribes to AAPL only. Then mixed types: AAPL orders out, MSFT orders and
    trades filtered, a MSFT halt (ADMIN, not filtered), an ITCH 4.1 'T' (UNKNOWN), a 35-byte A
    (MALFORMED, not filtered), an order with locate 0 (never filtered); a packet with an FCS error
    (ABORT: its result is not counted); then ADMIN masked by a FEED commit. Every result and
    every counter is hand-counted, with both identities."""
    w, sysm = await start(dut)
    C, O = ItchClass, Outcome
    await configure(w, NET_FEED)
    cfg = replace(FEED_ON, class_en=(1 << N_CLASS) - 1, class_filter=bit(C.ORDER) | bit(C.TRADE))
    await configure_feed(w, cfg)

    async def packet(seq: int, msgs: list[bytes], tuser: bool = False) -> None:
        await sysm.send(feed_frame(mold.pack(SESSION, seq, msgs), 0), tuser, gap=2)
        await sysm.finish()

    def add(locate: int, ref: int, stock: str) -> bytes:
        return encode("A", locate=locate, tracking=1, timestamp=34_200_000_000_000 + ref, order_ref=ref, side="B",
                      shares=100, stock=stock.ljust(8), price=1_850_000)  # fmt: skip

    await packet(100, [
        encode("R", locate=5, tracking=1, timestamp=1, stock="AAPL    ", market_category="Q", round_lot_size=100),
        encode("R", locate=70, tracking=1, timestamp=2, stock="MSFT    ", market_category="Q", round_lot_size=100),
        encode("S", timestamp=3, event_code="O"),
    ])  # fmt: skip
    directory = {}
    for _, ev in sysm.itch_events:
        raw = ev["raw"].to_bytes(MAX_MSG, "little")
        if raw[0] == ord("R"):
            directory[raw[11:19].decode().strip()] = ev["locate"]
    assert directory == {"AAPL": 5, "MSFT": 70}, f"stock directory learned from the events: {directory}"
    aapl = directory["AAPL"]
    word, mask = aapl >> 5, 1 << (aapl & 31)
    assert await w.drv.write(SYMBOL.addr + 4 * word, mask) == OKAY  # waits if the sweep still runs
    assert await w.drv.read(SYMBOL.addr + 4 * word) == (mask, OKAY)

    await packet(103, [
        add(5, 1, "AAPL"),
        add(70, 2, "MSFT"),
        encode("E", locate=5, tracking=1, timestamp=10, order_ref=1, executed_shares=40, match=77),
        encode("P", locate=70, tracking=1, timestamp=11, side="B", shares=10, stock="MSFT    ", price=4_100_100,
               match=78),
        encode("H", locate=70, tracking=1, timestamp=12, stock="MSFT    ", trading_state="H", reason="T1  "),
        b"T" + (70).to_bytes(2, "big") + bytes(9),  # ITCH 4.1 seconds message
        add(5, 3, "AAPL")[:35],  # one byte short
        add(0, 4, "ZZZZ"),
    ])  # fmt: skip
    await packet(111, [add(5, 5, "AAPL")], tuser=True)  # FCS error: ABORT
    await configure_feed(w, replace(cfg, class_en=cfg.class_en & ~bit(C.ADMIN)))
    await packet(111, [encode("S", timestamp=20, event_code="C"), add(5, 6, "AAPL")])

    statuses = [S(p.want.status) for p in sysm.mold_done]
    assert statuses == [S.OK, S.OK, S.ABORT, S.OK], statuses
    want = [
        (C.ADMIN, O.OUT), (C.ADMIN, O.OUT), (C.ADMIN, O.OUT),
        (C.ORDER, O.OUT), (C.ORDER, O.FILTERED), (C.ORDER, O.OUT), (C.TRADE, O.FILTERED), (C.ADMIN, O.OUT),
        (C.UNKNOWN, O.OUT), (C.MALFORMED, O.OUT), (C.ORDER, O.OUT),
        (C.ORDER, O.OUT),  # the aborted packet's message: out, but not counted
        (C.ADMIN, O.MASKED), (C.ORDER, O.OUT),
    ]  # fmt: skip
    assert [(r.cls, r.outcome) for _, r in sysm.itch_results] == want
    v = named(await snapshot_checked(w))
    hand = {"ORDER": 5, "TRADE": 1, "ADMIN": 5, "AUCTION": 0, "UNKNOWN": 1, "MALFORMED": 1,
            "OUT": 10, "FILTERED": 2, "MASKED": 1}  # fmt: skip
    for n, k in hand.items():
        assert v[f"ITCH_{n}"] == k, f"ITCH_{n} = {v[f'ITCH_{n}']}, hand-counted {k}"
    assert (v["MOLD_MSGS"], v["MOLD_OK"], v["MOLD_ABORT"]) == (13, 3, 1)
    assert sum(hand[c.name] for c in C) == 13 == hand["OUT"] + hand["FILTERED"] + hand["MASKED"]
    w.feed.check_done()


ITCH_BINS = [
    *(f"itch_{c.name}_{o.name}" for c in ItchClass for o in Outcome),
    "sym_write_in_traffic", "sym_read", "itch_cfg_commit", "resync", "snapshot_while_traffic", "identities",
    "feed_identity_checked", "ring_wrap", "ring_drop", "ring_overflow_flag", "ring_recovered",
    *PLACE_BINS,  # message class x position in the packet x lane (audit/04 §4)
]  # fmt: skip
N_RING_RANDOM_LOG2 = 6  # entries of the ring in tc_itch_random, log2: small, so it wraps many times
N_ITCH = 2000  # frames of tc_itch_random (audit/12 §2.10); do not lower
N_ITCH_SNAPSHOTS = 5  # snapshots tc_itch_random must take at least (identities in each)
# ITCH_CTRL (class_en, class_filter) of the FEED commits, from a shuffled bag like tc_feed_random:
# all classes out and filtered, out unfiltered, all masked, half masked / half filtered.
ITCH_VARIANTS = [(0x3F, 0x3F), (0x3F, 0x00), (0x00, 0x00), (0x15, 0x3F), (0x2A, 0x3F), (0x3F, 0x15), (0x3F, 0x2A)]


@cocotb.test(timeout_time=3000, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_itch_random(dut):
    """N_ITCH frames of random_feed packets whose messages are real ITCH 5.0 from the model's
    generator (every category: 23 types, short and long ones, unknown types, edge locates, field
    extremes), while software commits FEED configurations with new ITCH_CTRL values, writes the
    symbol bitmap (random words and byte strobes, the generator's subscribed locates among them)
    and reads it back, resyncs and takes snapshots. The chain model checks every message, result,
    event and packet event (F2 -> F3 -> F4); every snapshot is exact and holds both ITCH
    identities, and consecutive ones the MoldUDP64 identity (FeedIdentity); coverage gate: every
    class with every outcome. The ring path (audit/13 S7): a small ring whose consumer first stops until
    packets drop, then runs fast, slow and pausing in turn. Each entry read against the model."""
    w, sysm = await start(dut)
    rng = random.Random(random.getrandbits(32))
    cov = Coverage("rx_csr.tc_itch_random", ITCH_BINS)
    r = dut.u_wrap
    sw_bm = Bitmap()  # software's copy of the bitmap (the generator draws subscribed locates from it)
    bag: list[tuple[int, int]] = []
    current = {"itch": ITCH_VARIANTS[0]}
    snapshots = {"n": 0}
    identity = FeedIdentity(w, sysm)
    host = RingHost(dut, w, sysm, N_RING_RANDOM_LOG2)
    host.hold = True

    async def pacing() -> None:
        """The consumer stays stopped until a packet drops (so that bin does not depend on the seed)."""
        while not int(r.cnt_ring_drop_pkts.value) and not done["traffic"]:
            await RisingEdge(r.host_clk)
        host.hold = False
        while not done["traffic"]:
            for name in ("fast", "slow", "pausing"):
                host.pacing = PACINGS[name]
                for _ in range(20_000):
                    await RisingEdge(r.host_clk)

    def feed(itch: tuple[int, int], **kw) -> FeedCfg:
        return replace(FEED_ON, class_en=itch[0], class_filter=itch[1], **kw)

    async def snapshot() -> None:
        assert await w.drv.write(STATS_CTRL, 1) == OKAY
        await w.snap.quiet()
        seq = await w.snap.seq()
        values = await w.snap.read_counters()
        await w.snap.check(seq, values)
        identity.check(seq, values)
        check_itch_identities(values)
        snapshots["n"] += 1
        if sysm.cur is not None or sysm.out_q or sysm.itch_q:
            cov.hit("snapshot_while_traffic")

    done = {"traffic": False}
    # 25 % snapshots, 25 % FEED commits (ITCH_CTRL), 30 % bitmap writes, 15 % bitmap reads, 5 % resyncs.
    actions = ActionBag(rng, {"snapshot": 5, "itch_cfg": 5, "sym_write": 6, "sym_read": 3, "resync": 1})

    async def software():
        while not done["traffic"]:
            for _ in range(rng.randint(100, 800)):
                await RisingEdge(r.host_clk)
            act = actions.next()
            if act == "snapshot":
                await snapshot()
            elif act == "itch_cfg":
                if not bag:
                    bag.extend(ITCH_VARIANTS)
                    rng.shuffle(bag)
                current["itch"] = bag.pop()
                await configure_feed(w, feed(current["itch"]))
                cov.hit("itch_cfg_commit")
            elif act == "sym_write":
                for _ in range(rng.randint(1, 4)):
                    word = rng.choice([0, 1, SYMBOL.entries - 1, rng.randrange(SYMBOL.entries)])
                    data, strb = rng.getrandbits(32), rng.choice([0xF, 0xF, rng.getrandbits(4)])
                    assert await w.drv.write(SYMBOL.addr + 4 * word, data, strb) == OKAY
                    sw_bm.write(word, data, strb)
                    if sysm.cur is not None or sysm.out_q:
                        cov.hit("sym_write_in_traffic")
            elif act == "sym_read":
                word = rng.randrange(SYMBOL.entries) if rng.random() < 0.5 else rng.choice([0, 1, 2047])
                assert await w.drv.read(SYMBOL.addr + 4 * word) == (sw_bm.read(word), OKAY), f"SYMBOL word {word}"
                cov.hit("sym_read")
            else:
                learn = rng.random() < 0.5
                e = (sysm.state.expected + rng.randint(-30, 30)) % SEQ_MOD
                await configure_feed(w, feed(current["itch"], resync_learn=int(learn), resync_seq=e), resync=True)
                cov.hit("resync")

    await configure(w, NET_FEED)
    await configure_feed(w, feed(current["itch"]))
    await host.enable()
    # Initial subscriptions (the first write waits for the sweep after reset): edge words and a few
    # random ones, half of their bits set.
    for word in [0, 1, SYMBOL.entries - 1, *(rng.randrange(SYMBOL.entries) for _ in range(5))]:
        data = rng.getrandbits(32) & 0x5555_5555 | 0x2
        assert await w.drv.write(SYMBOL.addr + 4 * word, data) == OKAY
        sw_bm.write(word, data, 0xF)
    task = cocotb.start_soon(software())
    pace = cocotb.start_soon(pacing())
    stream = itch_stream(rng, ItchConfig(*current["itch"]), sw_bm)
    pkts = mold.random_feed(rng, N_ITCH, FeedConfig(True, True, SESSION, 0x03), msg_source=lambda: next(stream).msg)
    for p in pkts:
        await sysm.send(feed_frame(p.payload, p.filter_idx), p.abort, gap=rng.choice([0, 0, 1, 3]))
    await sysm.finish()
    done["traffic"] = True
    await task
    pace.cancel()
    await host.drain()

    def recovered() -> bool:
        return bool(sysm.ring_flags) and sysm.ring_flags[-1] < host.cons.idx - 1

    # Top-up: when the last loss falls at the end of the run, no entry follows it (HFT_SEED=1887017098, jitter). Two
    # packets with every class out, after a resync to the expected seq, while the consumer keeps up: the first carries
    # the flag if it is still pending, the second comes after it. Each is checked like the rest.
    if not recovered():
        e = sysm.state.expected
        await configure_feed(w, feed((0x3F, 0x00), resync_seq=e), resync=True)
        for _ in range(2):
            msgs = [next(stream).msg for _ in range(3)]
            await sysm.send(feed_frame(mold.pack(SESSION, e, msgs), 0), gap=2)
            e += len(msgs)
        await host.drain()
    # Every class in every place (PLACE_BINS), seed-free; all classes masked, so no ring entry and no ring bin moves.
    e = sysm.state.expected
    await configure_feed(w, feed((0x00, 0x00), resync_seq=e), resync=True)
    for msgs in place_sweep(rng, stream):
        await sysm.send(feed_frame(mold.pack(SESSION, e, msgs), 0), gap=rng.choice([0, 2]))
        e += len(msgs)
    await sysm.finish()
    await w.feed.wait_idle()
    w.feed.check_done()
    await snapshot()
    v = named(await w.snap.read_counters())
    await host.check_quiet(v)
    if host.cons.idx >= 4 << N_RING_RANDOM_LOG2:
        cov.hit("ring_wrap")
    if v["RING_DROP_PKTS"]:
        cov.hit("ring_drop")
    if sysm.ring_flags:
        cov.hit("ring_overflow_flag")
    if sysm.ring_flags and sysm.ring_flags[-1] < host.cons.idx - 1:
        cov.hit("ring_recovered")
    for _, res in sysm.itch_results:
        cov.hit(f"itch_{res.cls.name}_{res.outcome.name}")
    for (cls, pos, lane), n in sysm.places.items():
        for _ in range(n):
            cov.hit(place_bin(cls, pos, lane))
    if snapshots["n"] >= N_ITCH_SNAPSHOTS:
        cov.hit("identities")
    if identity.checked >= N_IDENTITY:
        cov.hit("feed_identity_checked")
    dut._log.info(f"{len(sysm.done)} frames, {len(sysm.mold_done)} MoldUDP64 packets, {len(sysm.itch_results)} "
                  f"ITCH results, {len(sysm.itch_events)} events, {len(sysm.sym_writes)} bitmap writes, "
                  f"{snapshots['n']} snapshots, {identity.checked} feed identity checks, ring: {host.cons.idx} "
                  f"entries read, {v['RING_DROP_PKTS']} packets dropped, {len(sysm.ring_flags)} overflow flags")  # fmt: skip
    cov.check(Path.cwd())  # the run directory


@cocotb.test(timeout_time=200, timeout_unit="ms")
async def tc_real_itch(dut):
    """Real Nasdaq data (audit/12 S11; the pytest entry downloads the range, ITCH_REAL): the
    manifest's packet windows of the range (ITCH_REAL_WINDOWS: the start of the day, then an
    open), each packet in its UDP frame on a feed line with the feed's sequence numbers (the jump
    between windows is a gap), back to back. FEED with every class enabled and every class but
    ADMIN filtered (the host learns locates from the Stock Directory events), every fourth locate
    subscribed. Every frame, packet, message, result and event by the chain model; at the end the
    counters against what was sent and the tally, with both identities. Every entry is read back from a
    host ring and compared with the model; a consumer that keeps up loses nothing (audit/13 S7)."""
    path, windows = Path(os.environ["ITCH_REAL"]), json.loads(os.environ["ITCH_REAL_WINDOWS"])
    w, sysm = await start(dut)
    sysm.keep = False
    C, all_en = ItchClass, (1 << N_CLASS) - 1
    await configure(w, NET_FEED)
    await configure_feed(w, replace(FEED_ON, class_en=all_en, class_filter=all_en & ~bit(C.ADMIN)))
    host = RingHost(dut, w, sysm, 12)
    await host.enable()
    for word in range(N_WORDS):
        assert await w.drv.write(SYMBOL.addr + 4 * word, 0x11111111) == OKAY  # locates 0 mod 4
    seq, msgs, pkts, skipped = 1, 0, 0, 0
    for i, batch in enumerate(packets(path)):
        if any(a <= i < a + n for a, n in windows):
            await sysm.send(feed_frame(mold.pack(SESSION, seq, batch), 0), name=f"packet {i}")
            msgs += len(batch)
            pkts += 1
        elif i >= windows[-1][0] + windows[-1][1]:
            break
        elif msgs:
            skipped += len(batch)  # a gap for the feed
        seq += len(batch)
    await host.drain()
    v = named(await snapshot_checked(w))
    await host.check_quiet(v)
    assert v["RING_DROP_PKTS"] == 0 and not sysm.ring_flags, "a consumer that keeps up lost a packet"
    assert v["RING_COMMIT_ENTRIES"] == v["ITCH_OUT"] + v["MOLD_GAP_EVENTS"] == host.cons.idx
    dut._log.info(f"{path.name}: {pkts} packets, {msgs} messages, gap {skipped}, results {tally_text(sysm.itch_tally)}, "
                  f"{host.cons.idx} ring entries")  # fmt: skip
    assert (v["MOLD_OK"], v["MOLD_MSGS"], v["MOLD_GAP_MSGS"]) == (pkts, msgs, skipped)
    for c in C:
        assert v[f"ITCH_{c.name}"] == sum(k for r, k in sysm.itch_tally.items() if r.cls == c), c.name
    for o in Outcome:
        assert v[f"ITCH_{o.name}"] == sum(k for r, k in sysm.itch_tally.items() if r.outcome == o), o.name
    assert v["ITCH_OUT"] and v["ITCH_FILTERED"]
    w.feed.check_done()


def order(locate: int, ref: int, stock: str = "AAPL") -> bytes:
    """An Add Order with fields a test can check by hand."""
    return encode("A", locate=locate, tracking=7, timestamp=34_200_000_000_000 + ref, order_ref=ref, side="B",
                  shares=100 + ref, stock=stock.ljust(8), price=1_850_000)  # fmt: skip


async def ring_system(dut, size_log2: int, cfg: FeedCfg | None = None) -> tuple[Wrap, System, RingHost]:
    """A system with NET, the FEED configuration (every class out, nothing filtered, by default) and the ring on."""
    all_en = (1 << N_CLASS) - 1
    w, sysm = await start(dut)
    host = RingHost(dut, w, sysm, size_log2)
    await configure(w, NET_FEED)
    await host.enable()
    await configure_feed(w, cfg or replace(FEED_ON, class_en=all_en))
    return w, sysm, host


async def send_feed(sysm: System, seq: int, msgs: list[bytes], tuser: bool = False, gap: int = 2) -> None:
    await sysm.send(feed_frame(mold.pack(SESSION, seq, msgs), 0), tuser, gap=gap)


@cocotb.test(timeout_time=10, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_ring_bring_up(dut):
    """audit/04 §3.4 scenario 1: reset, ID and VERSION, ring, filter, symbol, enable. Every field of the entries
    is checked by hand in host memory, at the address the protocol gives, as software would read it."""
    C = ItchClass
    w, sysm = await start(dut)
    assert await w.drv.read(ID) == (0x48465431, OKAY)
    assert await w.drv.read(VERSION) == (0x0005_0005, OKAY)
    host = RingHost(dut, w, sysm, 4)
    await host.enable()
    assert await w.drv.read(RING_BASE_LO) == (RING_BASE & 0xFFFF_FFFF, OKAY)
    assert await w.drv.read(RING_BASE_HI) == (RING_BASE >> 32, OKAY)
    assert await w.drv.read(RING_SIZE_LOG2) == (4, OKAY)
    assert await w.drv.read(RING_CTRL) == (1, OKAY)
    await configure(w, NET_FEED)
    assert await w.drv.write(SYMBOL.addr, 1 << 5) == OKAY  # locate 5 subscribed
    all_en = (1 << N_CLASS) - 1
    await configure_feed(w, replace(FEED_ON, class_en=all_en, class_filter=bit(C.ORDER)))  # epoch 1
    admin = encode("S", timestamp=3, event_code="O")
    await send_feed(sysm, 100, [admin, order(5, 1), order(70, 2, "MSFT"), order(5, 3)])  # MSFT filtered
    await host.drain()
    v = named(await snapshot_checked(w))
    await host.check_quiet(v)
    assert (v["ITCH_OUT"], v["ITCH_FILTERED"], v["RING_COMMIT_ENTRIES"], v["RING_DROP_PKTS"]) == (3, 1, 3, 0)

    entries = sysm.ring_log
    assert [e["kind"] for e in entries] == [Kind.ITCH_RAW, Kind.ITCH, Kind.ITCH]
    assert [e["seq"] for e in entries] == [100, 101, 103], "seq 102 was filtered: the host sees the hole in seq"
    assert [e["ring_idx"] for e in entries] == [0, 1, 2]
    assert all(e["cfg_epoch"] == 1 and e["flags"] == 0 for e in entries)
    sof = entries[0]["sof_ts"]
    assert all(e["sof_ts"] == sof for e in entries), "one packet, one SOF timestamp"
    raw = entries[0]
    assert (raw["itch_class"], raw["len"], raw["raw_lo"][:12]) == (C.ADMIN, 12, admin)
    assert not any(raw["raw_lo"][12:]) and not any(raw["raw_hi"])
    add = entries[2]
    assert (add["itch_class"], add["msg_type"], add["len"]) == (C.ORDER, ord("A"), 36)
    assert (add["locate"], add["tracking"], add["itch_ts"]) == (5, 7, 34_200_000_000_003)
    assert (add["order_ref"], add["shares"], add["price"], add["side"]) == (3, 103, 1_850_000, ord("B"))
    assert add["stock"] == b"AAPL    "
    in_mem = host.read(RING_BASE + 2 * 128, 128)
    assert (in_mem[0:8], in_mem[16:20]) == ((103).to_bytes(8, "little"), (2).to_bytes(4, "little"))
    assert (in_mem[63], in_mem[127]) == (0x81, 0x81), "version 1, phase 1 in both lines"
    assert not any(host.read(RING_BASE + 3 * 128, 128)), "the next slot is untouched"
    w.feed.check_done()


@cocotb.test(timeout_time=500, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_ring_replay(dut):
    """audit/04 §3.4 scenario 2: N_REPLAY messages of every ITCH category in order through a 64-entry ring that wraps
    many times, read at the host's pace (the test holds the sender while a packet might not fit, as a feed slower
    than the ring would). Every entry read equals the model, byte by byte; none lost, none repeated, in order."""
    w, sysm, host = await ring_system(dut, 6)
    rng = random.Random(random.getrandbits(32))
    subscribed = Bitmap()  # only the generator's: nothing is filtered, so the decoder's bitmap does not matter
    subscribed.write(0, 0x5555_5555, 0xF)
    stream = itch_stream(rng, ItchConfig((1 << N_CLASS) - 1, 0), subscribed)
    first, seq = 1000, 1000
    while seq - first < N_REPLAY:
        msgs = [next(stream).msg for _ in range(rng.randint(1, 20))]
        while seq - first - host.cons.idx + len(msgs) > FIFO_ENTRIES // 2:
            await RisingEdge(dut.net_clk)
        await send_feed(sysm, seq, msgs, gap=rng.choice([0, 1, 3]))
        seq += len(msgs)
    await host.drain()
    v = named(await snapshot_checked(w))
    await host.check_quiet(v)
    total = seq - first
    assert (v["RING_COMMIT_ENTRIES"], v["RING_DROP_PKTS"], v["RING_DROP_ENTRIES"]) == (total, 0, 0)
    assert v["ITCH_OUT"] == total == host.cons.idx >= 8 << 6
    assert [e["seq"] for e in sysm.ring_log] == list(range(first, seq))
    assert not sysm.ring_flags
    for e in sysm.ring_log:
        assert e["kind"] == (Kind.ITCH if ItchClass(e["itch_class"]) in DECODED else Kind.ITCH_RAW)
    w.feed.check_done()


@cocotb.test(timeout_time=10, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_ring_gap_recovery(dut):
    """audit/04 §3.4 scenarios 3 and 7. A gap gives a GAP entry after the packet's messages, also in a heartbeat
    with no message. A packet with a bad FCS, a duplicate and a packet of another session write nothing. The host
    resyncs: the new epoch is in the entries from the next packet on. A gap in an end of session gives GAP, then
    EOS. Kinds, sequence numbers and epochs by hand."""
    w, sysm, host = await ring_system(dut, 4)  # epoch 1
    await send_feed(sysm, 100, [order(1, 1), order(1, 2)])  # E = 102
    await send_feed(sysm, 102, [order(1, 3)], tuser=True)  # bad FCS: nothing
    await send_feed(sysm, 100, [order(1, 4)])  # duplicate: nothing
    await sysm.send(feed_frame(mold.pack(b"SESSION002", 102, [order(1, 5)]), 0), gap=2)  # another session: nothing
    await send_feed(sysm, 110, [order(1, 6)])  # gap 8, E = 111
    await sysm.send(feed_frame(mold.heartbeat(SESSION, 120), 0), gap=2)  # gap 9, E = 120
    await host.drain()
    await configure_feed(w, replace(FEED_ON, class_en=(1 << N_CLASS) - 1, resync_seq=200), resync=True)  # epoch 2
    await send_feed(sysm, 200, [order(1, 7)])  # E = 201
    await sysm.send(feed_frame(mold.eos(SESSION, 205), 0), gap=2)  # gap 4
    await host.drain()
    v = named(await snapshot_checked(w))
    await host.check_quiet(v)
    log = sysm.ring_log
    got = [(Kind(e["kind"]), e["seq"], e["cfg_epoch"]) for e in log]
    assert got == [
        (Kind.ITCH, 100, 1), (Kind.ITCH, 101, 1), (Kind.ITCH, 110, 1), (Kind.GAP, 102, 1), (Kind.GAP, 111, 1),
        (Kind.ITCH, 200, 2), (Kind.GAP, 201, 2), (Kind.EOS, 205, 2),
    ], got  # fmt: skip
    gaps = [(e["first_seq"], e["gap"]) for e in log if e["kind"] == Kind.GAP]
    assert gaps == [(110, 8), (120, 9), (205, 4)], gaps
    assert (v["MOLD_GAP_EVENTS"], v["MOLD_EOS"], v["ITCH_OUT"], v["RING_COMMIT_ENTRIES"]) == (3, 1, 4, 8)
    assert not sysm.ring_flags and v["RING_DROP_PKTS"] == 0
    w.feed.check_done()


@cocotb.test(timeout_time=50, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_ring_pressure(dut):
    """audit/04 §3.4 scenario 4. The consumer stops: the ring fills, the writer waits, the FIFO fills, and then whole
    packets drop and are counted (hand-computed from the sizes: these packets come slower than the writer takes them,
    so its register is empty when the ring fills and holds no 17th entry). The consumer returns:
    every committed entry arrives in order and the first one after the loss has overflow_before, only that one.
    Then a packet that fits only in part drops whole and a smaller one behind it still fits."""
    w, sysm, host = await ring_system(dut, 4)
    room = (1 << 4) + FIFO_ENTRIES
    await host.stop()
    extra = 30
    seq = 1000
    for i in range(room + extra):
        await send_feed(sysm, seq, [order(1, i)])
        seq += 1
    await sysm.finish()
    await host.settle()
    assert await w.drv.read(PROD_IDX) == (1 << 4, OKAY), "the writer stops at a full ring"
    assert await host.live(RING_WRITTEN_LO) == 1 << 4
    v = named(await snapshot_checked(w))
    sysm.check_ring_counters(v)
    assert (v["RING_COMMIT_ENTRIES"], v["RING_DROP_PKTS"], v["RING_DROP_ENTRIES"]) == (room, extra, extra)

    await host.drain()  # the backlog: nothing lost, no flag yet (the flag goes on the next committed entry)
    assert host.cons.idx == room and not sysm.ring_flags
    assert [e["seq"] for e in sysm.ring_log] == list(range(1000, 1000 + room))
    await send_feed(sysm, seq, [order(1, 1)])
    await send_feed(sysm, seq + 1, [order(1, 2)])
    seq += 2
    await host.drain()
    assert sysm.ring_flags == [room], f"overflow_before on {sysm.ring_flags}"
    assert sysm.ring_log[room]["seq"] == 1000 + room + extra, "the first entry after the lost packets"

    await host.stop()  # CONS_IDX is up to date: all the room is free again
    before = named(await snapshot_checked(w))
    start_idx = host.cons.idx
    for i in range(room - 2):
        await send_feed(sysm, seq, [order(1, i)])
        seq += 1
    await sysm.finish()
    await host.settle()
    await send_feed(sysm, seq, [order(1, i) for i in range(5)])  # 2 fit, the third finds the FIFO full
    seq += 5
    await send_feed(sysm, seq, [order(1, 9)])  # room for it: the rollback gave back the 2
    seq += 1
    await host.drain()
    v = named(await snapshot_checked(w))
    await host.check_quiet(v)
    assert v["RING_DROP_PKTS"] - before["RING_DROP_PKTS"] == 1
    assert v["RING_DROP_ENTRIES"] - before["RING_DROP_ENTRIES"] == 5
    assert v["RING_COMMIT_ENTRIES"] - before["RING_COMMIT_ENTRIES"] == room - 1
    assert sysm.ring_flags == [room, start_idx + room - 2], f"overflow_before on {sysm.ring_flags}"
    assert sysm.ring_log[-1]["seq"] == seq - 1
    w.feed.check_done()


@cocotb.test(timeout_time=10, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_ring_errors(dut):
    """The writer's errors as software reads them. An enable with a stale CONS_IDX or a bad size is refused: bit 1 of
    RING_STATUS, nothing written, and a clean enable clears it. A burst the memory refuses: bit 0, RING_BRESP_ERR,
    and the identity RING_COMMIT_ENTRIES = RING_WRITTEN + RING_BRESP_ERR with an error in it."""
    w, sysm = await start(dut)
    host = RingHost(dut, w, sysm, 4)
    drv = w.drv
    await configure(w, NET_FEED)
    await host.configure()
    await configure_feed(w, replace(FEED_ON, class_en=(1 << N_CLASS) - 1))
    await send_feed(sysm, 100, [order(1, i) for i in range(4)])
    await sysm.finish()

    async def refused(reg: int, bad: int, good: int) -> None:
        assert await drv.write(reg, bad) == OKAY
        assert await drv.write(RING_CTRL, 1) == OKAY
        await host.settle(32)
        assert await drv.read(RING_STATUS) == (0b10, OKAY), f"register {reg:#x} = {bad}"
        assert await drv.read(PROD_IDX) == (0, OKAY)
        assert not any(host.read(RING_BASE, 128)), "a refused enable wrote"
        assert await drv.write(RING_CTRL, 0) == OKAY
        assert await drv.write(reg, good) == OKAY

    await refused(CONS_IDX, 3, 0)
    await refused(RING_SIZE_LOG2, 3, 4)
    await refused(RING_SIZE_LOG2, 21, 4)
    host.mem.bad_addrs |= {RING_BASE + 128, RING_BASE + 128 + 64}  # both beats of slot 1: the model takes beat by beat
    assert await drv.write(RING_CTRL, 1) == OKAY
    await host.settle(64)
    assert await drv.read(RING_STATUS) == (0b01, OKAY), "the clean enable cleared bit 1; the refused burst set bit 0"
    assert await drv.read(PROD_IDX) == (4, OKAY)
    assert await host.live(RING_WRITTEN_LO) == 3
    assert await host.live(RING_BRESP_ERR_LO) == 1
    v = named(await snapshot_checked(w))
    assert v["RING_COMMIT_ENTRIES"] == 4 == 3 + 1
    assert not any(host.read(RING_BASE + 128, 128)), "the refused burst reached memory"
    assert host.read(RING_BASE + 2 * 128, 8) == (102).to_bytes(8, "little"), "no retry: the next entry follows"
    w.feed.check_done()


async def reset_core(dut) -> None:
    """A reset of the core mid-run (rst_in, as the platform gives it): both synchronized resets rise and fall. ts_q
    is 0 while the net reset holds it and then counts the net edges after it (no random start here: the restart
    itself is checked; u_wrap's copy of the net reset stands for ts_q's, every copy is equal in every cycle).
    Each domain's reset copies fall together on the 4th edge of their own clock after rst_in falls (HFT_Core's
    reset_syncs: STAGES 3 + the output copy), so neither domain takes rst_in without its synchronizer."""
    dut.rst_in.value = 1
    for _ in range(6):
        await RisingEdge(dut.host_clk)
        await RisingEdge(dut.net_clk)
    dut.rst_in.value = 0

    async def release(clk, rst, name: str) -> None:
        ones = (1 << len(rst)) - 1
        for edge in range(1, 5):
            await RisingEdge(clk)
            await ReadOnly()
            want = 0 if edge == 4 else ones
            got = int(rst.value)
            assert got == want, f"{name} {got:#x} at edge {edge} after rst_in fell, want {want:#x}"

    checks = [cocotb.start_soon(release(dut.net_clk, dut.net_rst, "net_rst")),
              cocotb.start_soon(release(dut.host_clk, dut.host_rst, "host_rst"))]  # fmt: skip
    low = 0  # net edges that sampled the net reset low
    for _ in range(200):
        await ReadOnly()
        assert int(dut.ts_q.value) == low, f"ts_q {int(dut.ts_q.value)} after {low} net edges out of reset"
        rst = bool(dut.u_wrap.net_rst.value)
        if low >= 8 and not dut.u_wrap.host_rst.value:
            break
        await RisingEdge(dut.net_clk)
        low += int(not rst)
    else:
        raise AssertionError("the synchronized resets never fell")
    for c in checks:
        await c
    await RisingEdge(dut.host_clk)


@cocotb.test(timeout_time=20, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_reset_seen(dut):
    """F8 decisions 3 and 10 as software sees a reset: RESET_SEEN is 1 after reset; software writes 0 right after ID
    and VERSION, configures and runs traffic (a snapshot and the traffic leave it 0). A reset of the core mid-run
    sets it again, puts the configuration and every counter back (the receiver drops frames as DISABLED, the
    snapshot registers read 0) and restarts ts_q at 0; software sees the 1, writes 0, configures again, and the
    traffic is right again (every outcome against the chain model, the counters against the snapshot model)."""
    w, sysm = await start(dut)
    assert await w.drv.read(ID) == (0x48465431, OKAY)
    assert await w.drv.read(VERSION) == (0x0005_0005, OKAY)
    assert await w.drv.read(RESET_SEEN) == (1, OKAY), "RESET_SEEN after the first reset"
    assert await w.drv.write(RESET_SEEN, 0) == OKAY
    await configure(w, NET_FEED)
    await configure_feed(w, FEED_ON)
    for i in range(5):
        await send_feed(sysm, 100 + i, [order(1, i)])
    await sysm.finish()
    v = named(await snapshot_checked(w))
    assert (v["MOLD_OK"], v["MOLD_MSGS"]) == (5, 5)
    assert await w.drv.read(RESET_SEEN) == (0, OKAY), "traffic or a snapshot changed RESET_SEEN"

    sysm.retired = True
    await reset_core(dut)
    w.regs = {}
    w.snap = Snap(w, drive=False)
    sysm = System(dut, w)
    assert await w.drv.read(RESET_SEEN) == (1, OKAY), "the reset did not set RESET_SEEN"
    assert await w.snap.seq() == 0
    assert await w.snap.read_counters() == [0] * len(SNAP_NAMES), "a snapshot register survived the reset"
    assert await w.drv.read(NET_CTRL) == (0, OKAY), "the NET shadow survived the reset"
    for i in range(3):  # the configuration is gone: the receiver is off
        await send_feed(sysm, 105 + i, [order(1, i)])
    await sysm.finish()
    assert await w.drv.write(RESET_SEEN, 0) == OKAY
    await configure(w, NET_FEED)
    await configure_feed(w, FEED_ON)
    for i in range(5):
        await send_feed(sysm, 200 + i, [order(1, i)])
    await sysm.finish()
    v = named(await snapshot_checked(w))
    assert (v["DROP_DISABLED"], v["MOLD_OK"], v["MOLD_MSGS"]) == (3, 5, 5)
    assert await w.drv.read(RESET_SEEN) == (0, OKAY)
    w.feed.check_done()


@cocotb.test(timeout_time=50, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_ts_snapshot(dut):
    """TS_SNAPSHOT against the ring (F8 decision 9): 60 packets while snapshots are taken. Every entry a snapshot
    counts in RING_COMMIT_ENTRIES has a sof_ts below that snapshot's TS_SNAPSHOT (its packet came before the
    snapshot), and two snapshots' TS_SNAPSHOT differ by exactly the net edges between their acceptance edges (ts_q
    counts one per edge). The test checks that some snapshot caught a packet in flight (arrived, not committed)."""
    w, sysm, host = await ring_system(dut, 8)
    sent = False

    async def traffic() -> None:
        nonlocal sent
        for i in range(60):
            await send_feed(sysm, 100 + 2 * i, [order(1, 2 * i), order(1, 2 * i + 1)], gap=random.randint(0, 20))
        sent = True

    task = cocotb.start_soon(traffic())
    snaps: list[tuple[int, int, int]] = []  # (STATS_SEQ, TS_SNAPSHOT, RING_COMMIT_ENTRIES)

    async def take() -> None:
        v = named(await snapshot_checked(w))
        snaps.append((len(w.snap.accepts), v["TS_SNAPSHOT"], v["RING_COMMIT_ENTRIES"]))

    while not sent:
        await take()
        for _ in range(random.randint(0, 30)):
            await RisingEdge(dut.host_clk)
    await task
    await host.drain()
    await take()
    entries = sysm.ring_log
    assert len(entries) == 120 == snaps[-1][2]
    caught = 0
    for seq, ts, n in snaps:
        late = [e["sof_ts"] for e in entries[:n] if e["sof_ts"] >= ts]
        assert not late, f"snapshot {seq}: TS_SNAPSHOT {ts:#x}, counted entries with sof_ts {late}"
        caught += any(e["sof_ts"] < ts for e in entries[n:])
    assert caught, "no snapshot caught a packet between its first beat and its commit"
    for (s1, t1, _), (s2, t2, _) in zip(snaps, snaps[1:]):
        edges = w.snap.edge_index[w.snap.accepts[s2 - 1]] - w.snap.edge_index[w.snap.accepts[s1 - 1]]
        assert (t2 - t1) & MASK64 == edges, f"snapshots {s1}, {s2}: TS_SNAPSHOT moved {t2 - t1}, {edges} net edges"
    w.feed.check_done()


@cocotb.test(timeout_time=50, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_irq_ring(dut):
    """The ring interrupt as a host driven only by it (audit/15 decisions 4 and 11, A6, A7). The shell is MSI-like:
    one interrupt per rising edge of irq. The handler reads every entry in memory, writes CONS_IDX and IRQ_RING_IDX,
    then reads IRQ_STATUS and goes on while it is 1 (the host rule: an entry answered after its last poll leaves irq
    high, with no new edge). 60 packets in bursts: every entry is read (against the chain model) with no polling
    outside the handler, and the test checks that the re-check found work at least once (the race happened). Then:
    irq stays 0 with IRQ_EN off; after a disable IRQ_STATUS is 0 with entries unhandled and busy falls; a refused
    enable (stale CONS_IDX) leaves IRQ_STATUS 0 although the old PROD_IDX differs from IRQ_RING_IDX (A6); a clean
    enable starts RING_DONE_IDX at 0."""
    w, sysm = await start(dut)
    drv = w.drv
    host = RingHost(dut, w, sysm, 6)
    host.hold = True  # its own consumer never runs: entries are read only in the handler
    assert await drv.write(IRQ_RING_IDX, 0) == OKAY
    assert await drv.write(IRQ_EN, 1) == OKAY
    await configure(w, NET_FEED)
    await host.enable()
    await configure_feed(w, replace(FEED_ON, class_en=(1 << N_CLASS) - 1))
    for a in (IRQ_STATUS, RING_DONE_IDX, PROD_IDX):
        assert await drv.read(a) == (0, OKAY), f"{a:#06x} before any entry"
    assert not dut.irq.value
    stats = Counter()
    edge = Signal()  # cocotb Event (model.itch has its own Event)

    async def msi() -> None:
        prev = 0
        while True:
            await RisingEdge(dut.host_clk)
            await ReadOnly()
            now = int(dut.irq.value)
            if now and not prev:
                stats["msi"] += 1
                edge.set()
            prev = now

    async def handler() -> None:
        while True:
            await edge.wait()
            edge.clear()
            while True:
                while (entry := host.cons.poll()) is not None:
                    sysm.ring_entry(host.cons.idx - 1, entry)
                idx = host.cons.idx & 0xFFFF_FFFF
                assert await drv.write(CONS_IDX, idx) == OKAY
                assert await drv.write(IRQ_RING_IDX, idx) == OKAY
                pending, resp = await drv.read(IRQ_STATUS)
                assert resp == OKAY
                if not pending:
                    break
                stats["recheck"] += 1

    cocotb.start_soon(msi())
    cocotb.start_soon(handler())
    seq = 100
    for burst in range(12):
        for _ in range(5):
            n = random.randint(1, 3)
            await send_feed(sysm, seq, [order(1, seq + k) for k in range(n)], gap=random.randint(0, 3))
            seq += n
        for _ in range(random.randint(0, 400)):
            await RisingEdge(dut.net_clk)
    await sysm.finish()
    for _ in range(20_000):
        await RisingEdge(dut.host_clk)
        if sysm.ring_read == sysm.ring_commit == seq - 100:
            break
    else:
        raise AssertionError(f"{sysm.ring_read} entries read by the handler, {sysm.ring_commit} committed")
    for _ in range(50):
        await RisingEdge(dut.host_clk)
    assert stats["msi"] >= 2 and stats["recheck"] >= 1, f"no race exercised: {dict(stats)}"
    assert not dut.irq.value
    total = seq - 100
    assert await drv.read(RING_DONE_IDX) == (total, OKAY)
    assert await drv.read(PROD_IDX) == (total, OKAY)
    assert await drv.read(IRQ_STATUS) == (0, OKAY)

    # Entries left unhandled (the host index behind): pending; IRQ_EN off silences irq, not IRQ_STATUS.
    assert await drv.write(IRQ_EN, 0) == OKAY
    assert await drv.write(IRQ_RING_IDX, total - 1) == OKAY
    assert await drv.read(IRQ_STATUS) == (1, OKAY)
    for _ in range(4):
        await RisingEdge(dut.host_clk)
        await ReadOnly()
        assert not dut.irq.value, "irq with IRQ_EN off"
    await RisingEdge(dut.host_clk)
    # A disable: nothing pending any more, busy falls (no burst in flight).
    assert await drv.write(IRQ_EN, 1) == OKAY
    assert await drv.write(RING_CTRL, 0) == OKAY
    assert await drv.read(IRQ_STATUS) == (0, OKAY), "pending with the ring stopped"
    assert await drv.read(RING_BUSY) == (0, OKAY), "busy with the ring stopped and idle"
    # A refused enable (stale CONS_IDX): the old PROD_IDX stays, the ring does not run, nothing pending (A6).
    assert await drv.write(RING_CTRL, 1) == OKAY  # CONS_IDX is still `total`
    assert await drv.read(RING_STATUS) == (0b010, OKAY)
    assert await drv.read(PROD_IDX) == (total, OKAY)
    assert await drv.read(IRQ_STATUS) == (0, OKAY), "pending after a refused enable"
    for _ in range(4):
        await RisingEdge(dut.host_clk)
        await ReadOnly()
        assert not dut.irq.value, "irq after a refused enable"
    await RisingEdge(dut.host_clk)
    # The host rule before an enable: CONS_IDX = 0 and IRQ_RING_IDX = 0 (the region is still all read entries:
    # nothing is sent after this, so nothing is read from it).
    assert await drv.write(RING_CTRL, 0) == OKAY
    assert await drv.write(CONS_IDX, 0) == OKAY
    assert await drv.write(IRQ_RING_IDX, 0) == OKAY
    assert await drv.write(RING_CTRL, 1) == OKAY
    assert await drv.read(RING_STATUS) == (0, OKAY), "accepted: no error"
    assert await drv.read(RING_BUSY) == (1, OKAY), "accepted: running"
    for a in (RING_DONE_IDX, PROD_IDX, IRQ_STATUS):
        assert await drv.read(a) == (0, OKAY), f"{a:#06x} after the clean enable"
    assert not dut.irq.value
    w.feed.check_done()


# ---- line rate (audit/04 §3.4 scenario 8, audit/16 S2)

LINE_RING_LOG2 = 12  # a ring the fast consumer never fills: the commit FIFO is the only place to lose data
N_LINE = {"short": 40, "full": 400}  # packets per phase; the daily run takes the short one, `just stress` the full


def line_packets() -> int:
    return N_LINE[os.environ.get("STRESS", "short")]


async def line_rate_phase(dut, w: Wrap, sysm: System, host: RingHost, seq: int, packets: list[list[bytes]],
                          name: str) -> tuple[int, dict[str, int]]:  # fmt: skip
    """Send the packets back to back (IPG 0: every frame starts in the edge after the last beat of the one before),
    read the ring empty and take a snapshot. Returns the next sequence number and what the counters moved by."""
    before = named(await snapshot_checked(w))
    await RisingEdge(dut.net_clk)
    for k, msgs in enumerate(packets):
        if k:
            assert get_sim_time() == sysm.free_at, f"{name}: a gap before packet {k}"
        await sysm.send(feed_frame(mold.pack(SESSION, seq, msgs), 0), name=f"{name} {k}")
        seq += len(msgs)
    await host.drain()
    after = named(await snapshot_checked(w))
    await host.check_quiet(after)
    return seq, {n: (after[n] - before[n]) & MASK64 for n in after}


def check_line_rate(name: str, d: dict[str, int], packets: list[list[bytes]], drops: bool) -> None:
    """No loss before the commit FIFO (every frame received, every packet accepted, every message decoded and OUT);
    at the FIFO, whole packets dropped if and only if the queue model says the FIFO must fill."""
    n_msgs = sum(len(m) for m in packets)
    hot = (d["RX_PKTS"], d["MOLD_OK"], d["MOLD_MSGS"], d["ITCH_OUT"])
    assert hot == (len(packets), len(packets), n_msgs, n_msgs), f"{name}: (frames, packets, messages, OUT) {hot}"
    ring = (d["RING_COMMIT_ENTRIES"], d["RING_DROP_PKTS"], d["RING_DROP_ENTRIES"])
    assert ring[0] + ring[2] == n_msgs, f"{name}: (committed, dropped packets, dropped entries) {ring}"
    if drops:
        assert ring[1] > 0, f"{name}: the queue model fills the FIFO, yet no packet dropped"
    else:
        assert ring[1:] == (0, 0), f"{name}: the queue model keeps the FIFO below its depth, yet {ring[1]} dropped"


@cocotb.test(timeout_time=500, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_line_rate_sustained(dut):
    """Scenario 8, sustained: IPG 0, packets of 1 message up to full, the smallest (12-byte) and the largest valid
    ITCH 5.0 messages mixed, all OUT; the share of small ones chosen so the commit FIFO's queue model stays clear of
    its depth at this profile's capacity (asserted before the run). Nothing may drop: every frame, message, event and
    ring entry is checked against the models as in the other tests, and every counter against them."""
    net_ps, host_ps, _ = profile()
    w, sysm, host = await ring_system(dut, LINE_RING_LOG2)
    sysm.keep = False  # long runs: only the tallies (the checks run on every item)
    cap = line_rate.capacity(net_ps, host_ps)
    packets = line_rate.sustained(random.Random(random.getrandbits(32)), line_packets(), cap)
    peak = line_rate.queue_peak(packets, net_ps, host_ps)
    assert not line_rate.verdict(peak), f"the sustained mix fills the FIFO (queue peak {peak:.1f})"
    _, d = await line_rate_phase(dut, w, sysm, host, 1000, packets, "sustained")
    check_line_rate("sustained", d, packets, drops=False)
    assert not sysm.ring_orders, "no order entries (no rules, no mailbox)"
    beats = sum(line_rate.frame_beats(m) for m in packets)
    dut._log.info(f"sustained: {len(packets)} packets, {sum(map(len, packets))} messages in {beats} beats, "
                  f"small share {line_rate.small_share(cap):.2f}, capacity {cap:.3f}/net cycle, queue peak {peak:.1f}")  # fmt: skip
    w.feed.check_done()


@cocotb.test(timeout_time=500, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_line_rate_overload(dut):
    """Scenario 8, overload (Karar 10): two floods at IPG 0, all OUT, full packets. First 6-byte messages of unknown
    types (the MoldUDP64 line-rate floor, 181 per packet), then 12-byte 'S' and 'W' (the smallest valid ITCH 5.0,
    103 per packet). For each, the queue model says whether the commit FIFO must fill at this profile's capacity:
    then at least one whole packet drops, else none may. Loss only at the FIFO: every frame, message and event
    arrives; each dropped packet is counted with all its entries, the next committed entry has overflow_before
    (the ring model checks every entry byte by byte)."""
    net_ps, host_ps, _ = profile()
    w, sysm, host = await ring_system(dut, LINE_RING_LOG2)
    sysm.keep = False
    rng = random.Random(random.getrandbits(32))
    seq, verdicts = 1000, {}
    for name, flood in (("6-byte unknown", line_rate.flood_unknown), ("12-byte valid", line_rate.flood_small)):
        packets = flood(rng, line_packets())
        peak = line_rate.queue_peak(packets, net_ps, host_ps)
        seq, dropped = await flood_phase(dut, w, sysm, host, seq, packets, name, line_rate.verdict(peak))
        verdicts[name] = (round(peak, 1), dropped)
    assert not sysm.ring_orders, "no order entries (no rules, no mailbox)"
    dut._log.info(f"overload at capacity {line_rate.capacity(net_ps, host_ps):.3f}/net cycle: "
                  f"(queue peak, packets dropped) {verdicts}")  # fmt: skip
    w.feed.check_done()


async def flood_phase(dut, w: Wrap, sysm: System, host: RingHost, seq: int, packets: list[list[bytes]], name: str,
                      drops: bool) -> tuple[int, int]:  # fmt: skip
    """One flood (line_rate_phase, check_line_rate) and its overflow_before flags. Returns the next sequence number
    and the packets dropped."""
    flags, first, pending = len(sysm.ring_flags), sysm.ring_read, sysm.ring_pending
    seq, d = await line_rate_phase(dut, w, sysm, host, seq, packets, name)
    check_line_rate(name, d, packets, drops)
    # A drop's flag goes on the next committed entry: one of the last flood's drops may flag this flood's first
    # entry, and one of this flood's may still wait for the next (the model's pending flag).
    new = sysm.ring_flags[flags:]
    if drops:
        assert new[int(pending) :] or sysm.ring_pending, f"{name}: packets dropped, no overflow_before"
    else:
        assert new == ([first] if pending else []), f"{name}: overflow_before on {new}, no drop in this flood"
    return seq, d["RING_DROP_PKTS"]


@cocotb.test(timeout_time=500, timeout_unit="ms")  # a broken DUT must fail, not hang
async def tc_line_rate_depth_edge(dut):
    """The commit FIFO's depth (audit/16 S7): 6-byte floods sized per profile (line_rate.DEPTH_EDGE) so the queue
    model's peak lies just below the depth (EDGE_LOW: nothing may drop, more entries than the depth sent) and well
    above it (EDGE_HIGH: a packet must drop). A FIFO of half or twice the depth, or a writer slower than the model's
    capacity, breaks one of them; the other floods' peaks are far from the depth. No high phase where the capacity
    meets the 6-byte demand (h300). Checked as the overload floods are."""
    ratio = os.environ["RATIO"]
    net_ps, host_ps, _ = profile()
    low, high = line_rate.DEPTH_EDGE[ratio]
    assert (high is None) == (line_rate.capacity(net_ps, host_ps) >= line_rate.unknown_demand()), (ratio, high)
    w, sysm, host = await ring_system(dut, LINE_RING_LOG2)
    sysm.keep = False
    rng = random.Random(random.getrandbits(32))
    seq, peaks = 1000, {}
    for name, size, band, drops in (("low", low, line_rate.EDGE_LOW, False), ("high", high, line_rate.EDGE_HIGH, True)):
        if size is None:
            continue
        packets = line_rate.flood_sized(rng, *size)
        peak = line_rate.queue_peak(packets, net_ps, host_ps)
        assert band[0] <= peak <= band[1], f"{name}: {size} gives queue peak {peak:.1f}, out of {band}"
        assert line_rate.verdict(peak) == drops
        assert drops or size[0] * size[1] > line_rate.FIFO_DEPTH, f"{name}: {size} sends no more than the depth"
        seq, dropped = await flood_phase(dut, w, sysm, host, seq, packets, f"depth edge {name}", drops)
        peaks[name] = (round(peak, 1), dropped)
    assert not sysm.ring_orders, "no order entries (no rules, no mailbox)"
    dut._log.info(f"depth edge at capacity {line_rate.capacity(net_ps, host_ps):.3f}/net cycle: "
                  f"(queue peak, packets dropped) {peaks}")  # fmt: skip
    w.feed.check_done()


# The long tests run as their own pytest entries.
LONG_TESTS = ("tc_rx_csr_random", "tc_feed_random", "tc_itch_random")


REAL_TESTS = ("tc_real_itch",)  # marker real: needs the downloaded data
LINE_TESTS = ("tc_line_rate_sustained", "tc_line_rate_overload", "tc_line_rate_depth_edge")  # group line_rate


def directed_tests() -> list[str]:
    return [name for name in globals() if name.startswith("tc_") and name not in LONG_TESTS + REAL_TESTS + LINE_TESTS]


def group_tests(group: str) -> list[str] | str:
    return directed_tests() if group == "directed" else list(LINE_TESTS) if group == "line_rate" else group


# Clock profiles: (net period, host period); jitter = the CDC jitter model in the build.
@pytest.mark.parametrize(
    "group, jit, ratio",
    [("directed", 0, "net2host"), ("directed", 0, "host2net"),
     ("tc_rx_csr_random", 0, "net2host"), ("tc_rx_csr_random", 1, "jitter"),
     ("tc_feed_random", 0, "net2host"), ("tc_feed_random", 1, "jitter"),
     ("tc_itch_random", 0, "net2host"), ("tc_itch_random", 1, "jitter"),
     ("line_rate", 0, "net2host"), ("line_rate", 0, "host2net"), ("line_rate", 1, "jitter")],
)  # fmt: skip
def test_rx_csr(group, jit, ratio):
    run_group(group, jit, ratio, "short")


# The clock-ratio matrix (audit/16 S3, marker stress: `just stress`, not `just test`): net 156.25 MHz with the host
# clocks of audit/04 scenario 9 the daily entries do not run (125 MHz, 156.25 MHz with both edges together, 300 MHz),
# and the line-rate tests at full length (STRESS=full) in every profile.
@pytest.mark.stress
@pytest.mark.parametrize(
    "group, jit, ratio",
    [*((g, 0, r) for r in MATRIX for g in ("directed", *LONG_TESTS, "line_rate")),
     ("line_rate", 0, "net2host"), ("line_rate", 0, "host2net"), ("line_rate", 1, "jitter")],
)  # fmt: skip
def test_rx_csr_stress(group, jit, ratio):
    run_group(group, jit, ratio, "full")


def run_group(group: str, jit: int, ratio: str, stress: str) -> None:
    assert ratio in PROFILES
    run_cocotb(
        toplevel="HFT_Core",
        filelists=["common.f", "core.f", "csr.f", "top.f"],
        test_module="test_rx_csr",
        defines={"HFT_SIM_CDC_JITTER": 1} if jit else {},
        testcase=group_tests(group),
        extra_env={"GROUP": group, "JITTER": jit, "RATIO": ratio, "STRESS": stress},
    )


@pytest.mark.real
@pytest.mark.parametrize("name", load())
def test_rx_csr_real(name):
    src = load()[name]
    try:
        path = fetch(src)
    except Retired as e:
        pytest.skip(str(e))
    run_cocotb(
        toplevel="HFT_Core",
        filelists=["common.f", "core.f", "csr.f", "top.f"],
        test_module="test_rx_csr",
        testcase="tc_real_itch",
        extra_env={
            "GROUP": "tc_real_itch",
            "JITTER": 0,
            "RATIO": "net2host",
            "ITCH_REAL": path,
            "ITCH_REAL_WINDOWS": json.dumps(src.system),
        },  # fmt: skip
    )

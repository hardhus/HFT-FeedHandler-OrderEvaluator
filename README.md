# HFT FeedHandler & OrderEvaluator

[![ci](https://github.com/hardhus/HFT-FeedHandler-OrderEvaluator/actions/workflows/ci.yml/badge.svg)](https://github.com/hardhus/HFT-FeedHandler-OrderEvaluator/actions/workflows/ci.yml)

An FPGA feed handler and order evaluator for NASDAQ TotalView-ITCH 5.0 over MoldUDP64. The design is hybrid. The FPGA
parses the feed, maintains state, and runs software-programmed tick-to-trade rules and pre-trade risk checks. Events
reach the host through a DMA ring buffer that the host busy-polls, and a C++ application runs the more complex
strategies. The RTL core is board-agnostic and is verified in simulation only (Verilator + cocotb); no FPGA board is
required.

## Quick Start

Linux, WSL or Raspberry Pi 5 (64-bit):

```bash
git clone https://github.com/hardhus/HFT-FeedHandler-OrderEvaluator.git
cd HFT-FeedHandler-OrderEvaluator
./scripts/bootstrap.sh && just ci
```

Windows (PowerShell): `just setup` and then `just ci`. Both run inside WSL.

See [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) for details and [firmware/CODING_STYLE.md](firmware/CODING_STYLE.md)
for the RTL rules.

## Repository Structure

| Path | Contents |
|------|----------|
| `justfile` | Single entry point (`just` lists all recipes) |
| `firmware/rtl/common/` | Reusable building blocks (reset/CDC/AXIS helpers) |
| `firmware/rtl/core/` | Board-agnostic core and its top `HFT_Core`: receive filter, MoldUDP64 de-framer, ITCH 5.0 decoder with the symbol filter, host event ring (entry packer and AXI4 ring writer), order path (strategy rules, pre-trade risk, OUCH 5.0 order TX), CSR block and counters |
| `firmware/rdl/` | SystemRDL register map (single source of the RTL register block and the C header) |
| `firmware/rtl/platform/` | Out-of-context synthesis harnesses (`synth_ooc/`), the XPM FIFO wrapper (`xilinx/`) and the PCIe shell contract (`pcie_xdma/README.md`) |
| `firmware/filelists/` | `.f` filelists shared by Verilator, cocotb and Vivado |
| `firmware/tb/` | cocotb tests (`unit/`, `system/`), shared runner (`common/`), SVA checkers (`sva/`), self-checking SV testbenches (`sv/`) |
| `firmware/scripts/vivado/` | Vivado Tcl: project generation, OOC synthesis gate, XSIM runs |
| `firmware/constraints/` | Netlist-driven CDC constraints (`cdc.tcl`) |
| `firmware/lint/` | Verilator waivers and Verible format flags |
| `scripts/` | Bootstrap, setup and doctor scripts; `gen_csr.sh` (PeakRDL) |
| `software/` | C++ host side ([`software/README.md`](software/README.md)): the host library `libhft` (`lib/`, `include/hft/`: the `hft::Device` interface, typed CSR access, the driver, the event ring consumer, the ITCH messages and the order book, the order gateway), the example strategies (`apps/`), generated headers (`include/gen/`: CSR map, ring descriptors), the test devices (`devices/`: `ReplayDevice`, the Verilator `SimDevice`, `MockDevice`, their shared vector reader), the GoogleTest suites (`tests/`) and the benchmarks (`bench/`) |

## Stack

- **RTL:** SystemVerilog
- **Verification:** Verilator 5, cocotb 2, pytest; C++ co-simulation through Verilator's CMake package; Verible for
  SV style lint and formatting, ruff for the Python
- **Formal:** SymbiYosys with the yosys-slang front end (k-induction) for the skid buffer and the async FIFO
- **Synthesis checks (optional):** AMD Vivado (OOC timing/`report_cdc` gate, XSIM for the cross-simulator FIFO test)
- **Registers:** SystemRDL 2.0, PeakRDL (regblock, C header, Markdown)
- **Tooling:** just, uv, pinned OSS CAD Suite (Linux x86_64 and arm64)
- **Software:** C++23 (GCC 14 or newer), CMake, GoogleTest/GoogleMock; clang-format and clang-tidy; ASan, UBSan
  and libstdc++'s assertions in a sanitizer build, ThreadSanitizer in another

## Status

- **F0, infrastructure:** cross-platform toolchain (WSL, Raspberry Pi 5, GitHub Actions x64/arm64), lint gate and
  cocotb test harness with build reuse, per-run seeds and randomized initial state.
- **F1, common blocks:** verified CDC and AXI-Stream building blocks in
  [`firmware/rtl/common/`](firmware/rtl/common/README.md): `reset_sync`, `sync_bit`, `cdc_handshake`,
  `cdc_async_fifo` (portable and XPM), `axis_register` and `axis_skid_buffer`.
  - Multi-clock tests with jittered clocks and a metastability model, plus SVA protocol checkers.
  - The portable and XPM FIFOs pass the same testbench in Verilator and XSIM.
  - Netlist-driven CDC constraints, with an OOC synthesis gate on timing and `report_cdc`.
- **F2, receive filter:** `eth_ip_udp_rx` in [`firmware/rtl/core/`](firmware/rtl/core/README.md).
  - It checks the Ethernet/IPv4/UDP headers (checksum included) against an 8-entry (IP, port) filter table that
    accepts unicast, multicast and optionally broadcast.
  - It streams the UDP payload at line rate, realigned to byte 0, with an abort flag.
  - It emits one stat event per frame with the drop reason.
  - Every frame is checked against an independent scapy-based golden model: 10⁴ random frames and a coverage gate,
    plus directed regressions for the legacy parser's bugs (sticky match, byte order, counter overflow).
  - SVA checkers are bound in every test.
  - Timing passes at 156.25 MHz in OOC synthesis.
- **F5, host registers:** a SystemRDL map generates the AXI4-Lite register block, the C header and the register
  reference ([`firmware/rtl/core/`](firmware/rtl/core/README.md#csr-block-hft_csr-hft_csr_wrap-rx_stats-mold_stats));
  CI fails if a generated file is stale.
  - The receiver's configuration is committed atomically across clock domains, and the counters are read through
    a snapshot taken in one network clock cycle.
  - Regressions for the legacy register bank's bugs (lost writes, unlatched write data, lost responses under
    backpressure) and an AXI4-Lite assertion checker.
  - A system test runs the receiver through the CSR block: 2000 random frames while software commits new
    configurations and takes snapshots, each frame checked against the model.
  - Placed and routed out of context: Kintex UltraScale+ at 156.25/250 MHz and Artix-7 at 156.25/125 MHz.
  - `just ci` is green on GitHub Actions (x64, arm64) and on a Raspberry Pi 5 (235 tests).
- **F3, MoldUDP64:** `moldudp64_rx` in [`firmware/rtl/core/`](firmware/rtl/core/README.md#moldudp64_rx).
  - It splits each packet into messages at line rate, one 64-byte message vector per cycle, for any block alignment
    (legacy: one message per packet at a fixed offset).
  - It tracks the expected sequence number: gaps, duplicates and A/B line arbitration (partial overlaps included),
    heartbeat, end of session, session check, and a software resync. One event per packet tells downstream whether
    to keep its messages, which leave cut-through before the packet is fully checked.
  - A FEED register block: configuration and resync over an atomic commit, the expected sequence number and 16
    counters in the same snapshot as the receive counters.
  - Every message and packet event is checked against a pure-Python MoldUDP64 model (10⁴ random packets with a
    coverage gate, line rate at back-to-back packets); the system test chains it with the F2 model on 2000 frames
    with A/B copies, resyncs and snapshots, and checks the sequence accounting between snapshots.
  - Placed and routed out of context at 156.25 MHz on Artix-7 and Kintex UltraScale+.
  - `just ci` is green on GitHub Actions (x64, arm64) and on a Raspberry Pi 5 (338 tests).
- **F4, ITCH 5.0:** `itch_decoder` in [`firmware/rtl/core/`](firmware/rtl/core/README.md#itch_decoder).
  - It classifies all 23 TotalView-ITCH 5.0 message types (revision 2023-04-28) by type and length and turns the
    big-endian fields of the order and trade messages into numbers, one message per cycle. Admin, auction, unknown
    and malformed messages pass with their header and the raw message for the host (legacy: wrong type codes and
    byte order).
  - A stock-locate filter: a 64 Kbit bitmap in block RAM that the host writes through the register map; a write's
    response means it is in effect. Software chooses per message class what is output, filtered or masked, and the
    change applies to whole packets.
  - ITCH counters count only messages of packets that are kept, in the same snapshot as the feed counters, with two
    accounting identities checked in every snapshot.
  - Every message is checked against a pure-Python ITCH model written from the specification (10⁵ random messages
    with a coverage gate, line rate); the system test chains it with the F2 and F3 models on 2000 frames of real
    ITCH with bitmap and class-mask changes, resyncs and snapshots.
  - The driver's rule after a reset (restore every register and the whole bitmap) is written down in the core
    README.
  - Placed and routed out of context at 156.25 MHz on Artix-7 and Kintex UltraScale+.
  - Checked on real Nasdaq data as well (next section).
- **F6, host event ring:** `event_packer` and `event_ring_writer` in
  [`firmware/rtl/core/`](firmware/rtl/core/README.md#host-event-ring-event_packer-cdc_async_fifo-commit1-event_ring_writer).
  - Every output message, and a GAP or EOS entry where the feed has one, becomes a 128-byte entry in a host memory
    ring, written by an AXI4 master in one burst per entry. A packet's entries arrive whole or not at all: a packet
    the feed rejects writes nothing (legacy: events read from one register and overwritten, K9; MMIO polling, M1).
  - The host polls a phase bit in both 64-byte lines of an entry and hands back slots through `CONS_IDX`. A full
    ring makes the writer wait; a loss happens only when the commit FIFO is full too, of whole packets, counted and
    flagged on the next entry. The host's rules are in the core README.
  - The entry layout has one source (a TOML schema) that generates the SV package, the C++ header and the Python
    model. The ring counters sit in the same snapshot as the feed and ITCH counters, with one more identity.
  - Every entry is read back from host memory and compared byte by byte with a pure-Python model: 10⁶ entries in
    order with no loss at the writer, 10⁵ random messages at the packer, and in the system test bring-up, replay,
    gap recovery, ring pressure and real Nasdaq windows. 25 mutants of the path, all caught.
  - Placed and routed out of context on Artix-7 and Kintex UltraScale+, the register block included.
- **F7, order path:** `strategy_engine`, `risk_check` and `order_tx_builder` in
  [`firmware/rtl/core/`](firmware/rtl/core/README.md#order-path-strategy_engine-risk_check-order_tx_builder).
  - Eight host-programmed rules fire on ITCH Add Order and Trade messages (price, side, size, locate). An order
    leaves only when its trigger packet is accepted by the feed, so a bad, duplicate or foreign packet never sends
    one; the first TX beat follows the trigger frame's last beat by 12 to 13 cycles (77 to 83 ns at 156.25 MHz). The
    order book stays in software.
  - Every order, from a rule or from the host's mailbox, passes one pre-trade gate: kill switch, TX enable,
    exchange validity, a locate allow bitmap, quantity and notional limits, an order budget, a token bucket, the TX
    queue and a reserved ring slot. A kill or a TX disable cancels the queue; nothing is lost silently.
  - Each order goes out as one 92-byte frame: the host's Ethernet/IPv4/UDP header and the exact OUCH 5.0 Enter
    Order in a SoupBinTCP envelope ([`docs/protocol/order_msg.md`](docs/protocol/order_msg.md)), with a hardware
    UserRefNum. Its `ORDER_SENT`, or its `RISK_REJECT` with the reason, is a ring entry, so the host learns the fate
    of every order.
  - New register blocks behind an AXI4-Lite router: commands take effect in bus order and answer once in effect,
    fenced behind earlier mailbox orders; the driver's restore order after a reset (kill released last) is in the
    core README.
  - Cycle-exact golden models for each block, assertions bound in every test, and system tests for the audit/04
    scenarios 5 to 7, a random hybrid run, real Nasdaq windows and the kill latency under load. 53 mutants of the
    path: all caught or shown equivalent.
  - Placed and routed out of context on Artix-7 and Kintex UltraScale+, the order path and the register blocks
    included.
- **F8, core top:** [`HFT_Core`](firmware/rtl/core/README.md#hft_core), the board-independent top a platform shell
  instantiates.
  - Plain ports only: the host's AXI4-Lite bus, the MAC's receive and transmit streams, AXI4 writes into host memory
    and a level interrupt; two asynchronous clocks and one reset, synchronized inside the core per domain. A 64-bit
    timestamp counter replaces the timestamp input. `RESET_SEEN` tells software that the core was reset,
    `TS_SNAPSHOT` dates each counter snapshot, and the ring interrupt follows the entries answered in host memory.
  - Every system test runs on `HFT_Core`; the legacy RTL, its testbenches and the C++ register mock are gone.
  - A C++ co-simulation: `HFT_Core` under Verilator behind the `hft::Device` interface a board will implement, with
    a smoke test whose every expected entry, frame and counter comes from the Python models.
  - The whole core placed and routed out of context: Kintex UltraScale+ at 156.25/250 MHz (+0.399 ns) and Artix-7
    at 156.25/125 MHz (+0.015 ns, 36 % of its LUTs). How a PCIe bridge and a 10G MAC connect to it is written down in
    [`platform/pcie_xdma/README.md`](firmware/rtl/platform/pcie_xdma/README.md).
  - 62 mutants of the phase: 60 caught, 2 shown equivalent. The Python is formatted and linted with ruff.
  - `just ci` is green on GitHub Actions (x64, arm64), on WSL and on a Raspberry Pi 5 (924 tests, 2 long ones and
    the co-simulation); so are the real Nasdaq windows through the RTL (`itch-real-rtl`).
- **F9, verification closure:** latency, line rate, clock ratios, coverage and formal proofs, on `HFT_Core`.
  - A latency report: `tc_latency_report` measures the frame's first and last beat to the message vector, the ITCH
    event, the first order beat and the host-memory write of both ring entries, each hop exactly, over every phase of
    the two clocks; `just latency` prints the tables (core README, `HFT_Core` Latency). The first order beat leaves
    12 to 13 net cycles after the trigger frame's last beat, the packet's first entry is in host memory 71 to 85 ns
    after it.
  - Line rate at IPG 0 (audit/04 scenario 8): a sustained mix of the smallest and largest ITCH messages loses
    nothing; floods of 6- and 12-byte messages lose data only at the commit FIFO, whole packets, exactly when a
    queue model says it must fill; two floods sized to either side of its depth pin the depth and the writer's rate.
  - The clock-ratio matrix (scenario 9): the system tests also at host clocks of 125, 156.25 (both edges together)
    and 300 MHz, and the line-rate tests at full length in every profile (`just stress`).
  - Coverage: every run's bins merged, the five crosses of audit/04 §4 mapped to bins and all hit; `just ci` fails
    on a missing group or an empty bin.
  - Formal proofs (`just formal`, part of `just ci`): `axis_skid_buffer` and `cdc_async_fifo` in both of its
    configurations in the core, by k-induction, with resets at any time; 16 mutants, each caught in every run. The
    proof found a bug: a reset pulse during the tail of the reset handshake could leave the read side unreset, which
    then read an unwritten slot. Fixed, and a reset storm (1000 pulses) runs in every clock profile.
  - Mutants of the phase (latency, stress, the coverage tool): 14, all caught; two new tests came out of them.
  - Placed and routed again after the FIFO fix, every gate passes: the core on Artix-7 +0.034 ns and Kintex
    UltraScale+ +0.478 ns.
  - On Windows, the forwarded recipes keep their arguments intact (`just test -k "a or b"`).
  - `just ci` is green on GitHub Actions (x64, arm64), on WSL and on a Raspberry Pi 5 (998 tests, 2 long ones, the
    co-simulation, the formal proofs and the strict coverage report); so are `just stress` (24 runs) and the real
    Nasdaq windows through the RTL (`itch-real-rtl`).

F9 closes the RTL round; the C++ host side comes next.

- **C0, C++ infrastructure:** the base every later C++ phase builds on, in [`software/`](software/README.md).
  - C++23 with GCC 14 or newer: `include/hft/features.hpp` checks every language and library feature the code uses
    by its feature-test macro, and a test removes each one in turn to prove the check stops the build.
  - One CMake project (`devices/`, `tests/`); every source belongs to a target (selftest). GoogleTest and GoogleMock
    pinned and built from source without network.
  - `ReplayDevice`: a scenario from the Python models played into the ring with no simulator, as the ring writer
    does (phase, `ring_idx`, wrap, a full ring, torn entries), checking the host's ring rules. The vector reader is
    shared with the co-simulation's `SimDevice`.
  - clang-format and clang-tidy (pinned) in `just lint`, every finding an error; a sanitizer build (ASan, UBSan,
    `_GLIBCXX_ASSERTIONS`) in `just ci`, with a test that each tool stops its kind of bug. `just cpp`, `just cpp-san`
    and the Windows forwarders. CI installs GCC 14 on Ubuntu 24.04 (x64 and arm64).
  - 47 mutants of the phase: 46 caught by a named test, one closed by a CI run (the doctor's compiler check).
- **C1, device and CSR driver:** `libhft`, the host library, in [`software/`](software/README.md).
  - Typed register access from the generated map: every register with its access (a read-only one cannot be
    written, nor a write-only one read: neither compiles), fields from the generated masks, filters by a constant
    index, the bitmaps and the TX template written whole; a selftest checks every declaration against the RDL.
    64-bit counters: snapshot ones LO then HI, live ones HI, LO, HI.
  - `hft::Driver` loads a configuration by the core's software contract after reset, in its order, checking every
    status and error bit, and starts over when a reset hit the load; it keeps `cfg_epoch`. It reads a whole STATS
    snapshot into one structure and the live counters; a snapshot request that timed out is waited for before the
    next one. Errors return as `std::expected`; the library throws nothing (a test compiles each file without
    exceptions).
  - Tested three ways: the whole register sequence the Python side writes from the contract and the models, played
    by `ReplayDevice`; the error paths on `MockDevice` (GoogleMock); and the co-simulation, where the driver loads
    `HFT_Core` and takes the snapshots, with the ring memory full of stale bytes before the load.
  - 28 mutants in the phase's gate, each caught by a named test (more while the steps were written).
  - `just ci` is green on GitHub Actions (x64, arm64), on WSL and on a Raspberry Pi 5 (1003 tests, 2 long ones,
    `just cpp-san` and `just cosim` with 128 and 127 C++ tests).
- **C2, event ring consumer:** `hft::EventRing` in `libhft` ([`software/`](software/README.md#the-host-library)).
  - Busy-poll by the core's ring protocol: an entry is taken when both 64-byte lines show the pass's phase, then
    checked (equal ctrl bytes, version, `ring_idx`, kind); a broken check is an error it keeps returning.
    `CONS_IDX` every N/4 entries by default; counts by kind and of `overflow_before`. No allocation, exception or
    virtual call on the hot path but the `CONS_IDX` write. After every load the consumer restarts at entry 0.
  - `hft::RingRegion`: page-aligned, zeroed, prefaulted ring memory, used by the test devices and the benchmarks.
  - Tested on hand-written entries (both lines, the wrap, each check, the 2^32 boundary of `ring_idx`), on a
    scenario from the Python ring model (four passes, every kind, both loss flags, torn entries both ways) read
    byte for byte at eight paces, and in the co-simulation, where it reads `HFT_Core`'s ring and its count must
    match the core's counters and `CONS_IDX`.
  - Google Benchmark pinned; `just bench` measures `poll()` (not a gate). On warm memory a ready entry takes about
    23 ns on the Pi 5 and 13 to 17 ns on WSL, an idle poll about 11 ns on both.
  - 33 mutants in the phase's gate, each caught by a named test; C1's gate (28) and C0's lint gate (7) pass again.
  - `just ci` is green on GitHub Actions (x64, arm64), on WSL and on a Raspberry Pi 5 (1010 tests, 2 long ones,
    `just cpp-san` and `just cosim` with 163 and 162 C++ tests).
- **C3, order path:** `hft::OrderGateway` and the driver's order path commands in `libhft`
  ([`software/`](software/README.md#the-host-library)).
  - Host orders through the mailbox, field by field, with ClOrdIDs the gateway makes and `MBOX_SPACE` read only
    when needed (a full mailbox is refused, never written). Every order's fate comes from the ring: Sent, Rejected
    (a decision's reject or a cancel), Lost (a reject whose entry was lost, found by a later send or by `reconcile`,
    which settles the rest at the price of the kill switch), and Unresolved after a reset.
  - The driver's commands (kill, `tx_en`, limits, budget, rules, `LOCATE_ALLOW`, the TX template, the next
    UserRefNum) change the core and the kept configuration together. After a reset the path stays closed: the next
    UserRefNum is computed from the largest one the ring showed plus the most a reset can erase (278, each term
    checked against the RTL), and until a load takes it the kill switch cannot be released.
  - Tested on `MockDevice`, on a replay scenario from the Python risk, order and ring models (every reject reason,
    cancels, fates out of send order, lost rejects, reconcile, a full mailbox), and in the co-simulation, where two
    host orders go through `HFT_Core` and the gateway's events and counts must match the core's counters. Which
    entry reports a lost reject is checked against the models' reading of the contract only (replay).
  - `just bench` also measures `send()` (12 register writes to a counting device) and `on_entry()`: about 50 to 70
    ns per order each on the Pi 5 and WSL, about 8 to 10 ns for an entry that is not an order.
  - 40 mutants in the phase's gate, each caught by a named test; C2's (33), C1's (28) and C0's lint gate (7) pass
    again.
  - `just ci` is green on GitHub Actions (x64, arm64), on WSL and on a Raspberry Pi 5 (1023 tests, 2 long ones,
    `just cpp-san` and `just cosim` with 203 and 202 C++ tests).
- **C4, order book:** `hft::itch` and `hft::Book` in `libhft` ([`software/`](software/README.md#the-host-library)).
  - Every ITCH entry of the ring as a typed message, and from them the order book of the booked symbols: sorted price
    levels, an `order_ref` table, all memory taken at the start. Each entry gives the levels it changed and the new
    best price. After a loss, a contradicting message or a full capacity the book says so until the next trading day
    or a reset.
  - Tested against a Python book model: on a replay scenario with every message type, integrity error and kind of
    loss, in the co-simulation, where one loop feeds the order gateway and the book from `HFT_Core`'s ring, and on
    both real Nasdaq ranges (below). Its capacities were measured on those ranges, not on a whole day.
  - `just bench` also measures the book: a mix of messages like the real ranges' takes about 220 to 255 ns per
    message on the Pi 5 and 150 to 190 ns on WSL.
  - 68 mutants in the phase's gate, each caught by its gate; C3's (40), C2's (33), C1's (28) and C0's lint gate (7)
    pass again.
  - `just ci` is green on GitHub Actions (x64, arm64), on WSL and on a Raspberry Pi 5 (1108 tests, 2 long ones,
    `just cpp-san` and `just cosim` with 257 and 256 C++ tests).
- **C5, strategies:** two examples and the loop that runs them, in `software/apps/`
  ([`software/`](software/README.md#the-strategies)). They show the hybrid split; they make no claim of profit.
  - `ThresholdTaker` programs a rule of the core and arms it again each time it fires: the core sends the order, the
    host decides when it may. `Imbalance` follows the order book and sends its own orders through the mailbox.
  - Every order holds its shares of a fixed limit before it can exist. A symbol is traded only while the feed says it is
    open and nothing was lost; an error the loop cannot go on from sets the kill switch.
  - Tested against Python models: in closed-loop replay scripts, where the core's models react to the host's orders; in
    the co-simulation, where a rule armed again by the host fires a second time in `HFT_Core` and a book signal sends a
    mailbox order; and on the real Nasdaq ranges (below). Lost orders, the timing of the `MBOX_SPACE` reads and the
    kill switch's cancels are checked in the loop on replay only.
  - `just bench` also measures the whole step of the loop, from the ring entry to the register writes: with one symbol
    traded about 310 ns per message on the Pi 5 and 180 ns on WSL, and about 15 and 10 ns more for each further symbol.
  - 84 mutants in the phase's gate, each caught by its gate; C4's (68), C3's (40), C2's (33), C1's (28) and C0's lint
    gate (7) pass again.
  - `just ci` is green on GitHub Actions (x64, arm64), on WSL and on a Raspberry Pi 5 (1207 tests, 2 long ones,
    `just cpp-san` and `just cosim` with 305 and 304 C++ tests).
- **C6, hot path:** the loop on a thread of its own, and its latency measured
  ([`software/`](software/README.md#the-strategies)).
  - `HotThread` runs the loop on one CPU, takes commands from a management thread through a lock-free queue and never
    sleeps. An emergency kill goes to the core past it, and nothing opens the order path again until the process starts
    again.
  - `LogWriter` writes the log on a thread of its own: the hot path puts 64-byte records into a queue and never waits;
    a full queue drops records, and the log says how many.
  - The loop makes no allocation, no system call, no page fault and no wait in any replay script, its error paths and
    commands included: the tests count them. The tests with two threads run under ThreadSanitizer on WSL and on GitHub
    (x64, arm64); it cannot start on the Pi's kernel.
  - The book's tables can be put in 2 MiB pages (x86-64): 6 to 39 % less time per message in four pairs of runs on real
    data, on a noisy WSL.
  - `just cpp-latency` measures the latency as a distribution, `just pi-latency` on two isolated CPUs of a Pi 5
    (Latency, below).
  - 135 mutants in the phase's gate, each caught by its gate; C5's (84), C4's (68), C3's (40), C2's (33), C1's (28) and
    C0's lint gate (7) pass again.
  - `just ci` is green on GitHub Actions (x64, arm64), on WSL and on a Raspberry Pi 5 (1239 tests, 2 long ones,
    `just cpp-san` and `just cosim` with 362 and 370 C++ tests, and 28 under `just cpp-tsan`, not on the Pi).

## Latency

### The core

From the trigger frame's last beat (EOF) on `HFT_Core`'s receive stream, measured exactly by `tc_latency_report`
over every phase of the two clocks (details per hop in the core README, `HFT_Core` Latency):

| Output | net 156.25 / host 250 MHz | net 250 / host 156.25 MHz |
|--------|---------------------------|---------------------------|
| First beat of the order on the transmit stream | 12–13 net cycles (77–83 ns) | 12–13 net cycles (48–52 ns) |
| The packet's first ring entry in host memory (`wlast`) | 76.4–85.2 ns | 70.8–80.4 ns |
| The order's `ORDER_SENT` entry in host memory (writer idle) | 134.8–142.8 ns | 109.2–116.4 ns |

The test memory takes every write at once; the platform's DMA and PCIe latency and the host's read of the entry
come on top.

### The host's loop

Measured on a Raspberry Pi 5 by `just pi-latency measure`: one thread writes ring entries (the 2019 range's message
mix) on a fixed schedule, another runs the loop on each, with one symbol traded. The time counts from the moment the
schedule gives an entry to the end of its step, so waiting behind earlier entries is in it. Two CPUs isolated at full
clock, 10 million entries per load, in ns:

| Load (share of the highest rate) | p50 | p99.9 | p99.99 | Largest | p99.9 not isolated |
|---|---|---|---|---|---|
| 10 % | 621 | 1 372 | 28 210 | 2 671 090 | 3 931 |
| 50 % | 543 | 5 196 | 24 373 | 89 851 | 24 211 |
| 80 % | 543 | 12 224 | 32 453 | 48 329 | 31 220 |
| 50 %, in bursts of 64 | 13 927 | 29 543 | 38 293 | 104 206 | 784 713 |

- This is not a board's latency: another CPU writes the entries, not DMA, and there is no PCIe.
- Isolated CPUs still get the kernel's 250 Hz timer interrupt. At 50 and 80 % load it accounts for nearly every pause of
  more than 2 µs, and the tail is those pauses and the entries waiting behind them. In the entries no pause touched (98.6
  to 99.9 %) p99.9 is 1.1 to 1.3 µs at every load. Removing the tick needs another kernel.
- Not explained: one pause of 2.67 ms in the 10 % run, and what the few other threads were that ran on the isolated CPUs.

## Real-data check

The chain is also checked on real Nasdaq TotalView-ITCH 5.0 data: the start of two trading days from Nasdaq's
public sample files ([emi.nasdaq.com/ITCH](https://emi.nasdaq.com/ITCH/)). Nasdaq publishes them without a license
to redistribute, so the data is not in this repository. [`firmware/tb/data/itch_real.toml`](firmware/tb/data/itch_real.toml)
holds only where to get it (URL and byte range of the compressed file), the SHA-256 of that range and the expected
results. `just itch-real` downloads the ranges straight from Nasdaq into `build/itch-real/`, checks the hashes and
runs the checks, so anyone gets the same bytes and the same results. CI does the same in every run; the data is
never cached or uploaded.

| Source (first 128 MiB) | Messages | Until | Types | Model | `itch_decoder` | System test |
|---|---|---|---|---|---|---|
| 2019-12-30 | 10 403 622 | 09:32:30 | 17 | pass | every message, pass | 2100 packets (79 816 messages) at the 09:30 open, 22 629 ring entries, pass |
| 2025-12-08 | 10 916 110 | 07:10:27 | 13 | pass | every message, pass | 2100 packets (95 301 messages) at the 04:00 pre-market open, pass |

- **Model** (`just itch-real`, every push): every message is a known type of its specification length; timestamps
  never go back; every locate was announced once by a Stock Directory message and every stock field matches it;
  every order reference of an execute, cancel, delete or replace names a live order, and executed or cancelled
  shares never exceed what is left. The order checks go through the same normalized fields the RTL is compared
  against. The messages, packed into MoldUDP64 packets, come out of the Mold model unchanged. The counts per type
  are pinned in the manifest.
- **Order book** (`just itch-real`, every push): `hft::Book` takes every message of each range, through the event
  ring's consumer, with every symbol booked. Its levels, orders, best prices and counters equal the Python book
  model's after every 65 536 messages and at the end, with no unknown order and no integrity error.
- **Strategies** (`just itch-real`, every push): the loop runs `Imbalance` on six stocks (AAPL, AMD, CSCO, MSFT, MU,
  SPY), with each order's `ORDER_SENT` coming 64 entries later. On the 2019 range it sends the same 492 orders as the
  Python model, each at the same entry; the 2025 range ends before the market opens, and it sends none. No fill is
  simulated.
- **RTL** (`just itch-real-rtl`, the manual `itch-real-rtl` workflow, once per phase): `itch_decoder` takes every
  message of each range at line rate in its real packets, with the symbol filter on and the host subscribing to
  symbols as their Stock Directory messages pass; every result and event is checked against the model. The system
  test sends windows of each range through the receiver, `moldudp64_rx`, `itch_decoder` and the host ring, checks
  every counter in the snapshot and reads every ring entry back from host memory: none lost. With the order path
  (F7), 8 rules on the most active subscribed symbols must send exactly the strategy model's orders, each checked
  as the exchange would read it, with its `ORDER_SENT`.
- Not seen in these ranges: broken trade (B), LULD (J), retail interest (N), DLCR (O), MWCB decline (W) and
  operational halt (h). The synthetic tests cover them.

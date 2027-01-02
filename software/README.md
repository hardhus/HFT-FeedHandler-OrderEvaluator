# Host side (C++)

The C++ software that runs the FPGA from the host. Today it holds the host library `libhft` (typed register access,
the driver: the load after reset, the order path's commands, the snapshot and the counters; the event ring's
consumer; the ITCH messages and the order book built from them; the order gateway: host orders through the mailbox
and every order's fate from the ring), two example strategies, the loop that runs them and its two threads (the hot
path's and the log's), the device interface it runs on, three test devices, the vector files they play, the tests,
the benchmarks and a latency program.

C++23 with GCC 14 or newer, built with CMake. GoogleTest with GoogleMock and Google Benchmark are pinned in
[`deps.env`](deps.env) and built from the source trees `just setup` unpacks into `.tools/googletest` and
`.tools/benchmark` (no network at build time).

## Layout

| Path | Contents |
|------|----------|
| `include/hft/device.hpp` | `hft::Device`: the FPGA as the host sees it (32-bit CSR access, the event ring memory and its bus address, a poll hook). The simulator, the test devices and a board implement it |
| `include/hft/csr.hpp`, `lib/csr.cpp` | `hft::csr`: typed register access (see below) |
| `include/hft/config.hpp`, `lib/config.cpp` | `hft::Config`: what the driver loads (NET, SYMBOL, the ring, FEED, the optional order path) and `validate` |
| `include/hft/driver.hpp`, `lib/driver.cpp` | `hft::Driver`: the load after reset, `cfg_epoch`, the order path's commands, the snapshot and the live counters |
| `include/hft/order_gateway.hpp`, `lib/order_gateway.cpp` | `hft::OrderGateway`: host orders through the mailbox, their ClOrdIDs, every order's fate from the ring, `reconcile` and the step after a reset |
| `include/hft/counters.hpp` | `hft::Snapshot` and `hft::LiveCounts` |
| `include/hft/event_ring.hpp`, `lib/event_ring.cpp` | `hft::EventRing`: the event ring's busy-poll consumer, `hft::Entry` and the run's counts |
| `include/hft/itch.hpp` | `hft::itch`: the ITCH messages of the ring's ITCH and ITCH_RAW entries as typed values |
| `include/hft/book.hpp`, `lib/book.cpp` | `hft::Book`: the order book of the booked locates, its events, marks and counters |
| `include/hft/order_table.hpp`, `lib/order_table.cpp` | `hft::OrderTable`: the book's `order_ref` to order map |
| `include/hft/ring_region.hpp`, `lib/ring_region.cpp` | `hft::RingRegion`: page-aligned, zeroed, prefaulted memory for the ring |
| `include/hft/pages.hpp`, `lib/pages.cpp` | The book's memory, in normal or, on request, 2 MiB pages |
| `include/hft/spsc_queue.hpp` | `hft::SpscQueue`: a bounded lock-free queue from one thread to one other |
| `include/hft/error.hpp`, `lib/error.cpp` | `hft::Error` and `hft::Result<T>` (`std::expected`) |
| `include/hft/features.hpp` | Every C++23 feature the code uses, checked by its feature-test macro: a compiler or library without one stops with the feature's name. A new feature is added here before its first use |
| `include/gen/` | Generated, never edited: the CSR map (`hft_csr.h`, from `firmware/rdl/`) and the ring entry layout (`event_desc.h`); `just gen` writes them, `just gen-check` checks them |
| `lib/` | `libhft` (`hft`): the host library, without exceptions (a test compiles each file with `-fno-exceptions`) |
| `apps/` | The strategies (`ThresholdTaker`, `Imbalance`), their parts (`TradingState`, `Exposure`) and `Loop`, which runs them, `HotThread`, the loop's thread, and the log (`log_record`, `LogWriter`) (`hft_apps`), by the same rules: no exceptions, nothing allocated on the hot path |
| `devices/vectors/` | The vector file reader the test devices share, `read_config` for the `cfg` lines, the order gateway's lines (`order_lines`), the book's (`book_lines`) and the strategies' (`loop_lines`) (`hft_vectors`) |
| `devices/mock/` | `hft::MockDevice`: `hft::Device` in GoogleMock, for the driver's error paths (`hft_mock`) |
| `devices/replay/` | `hft::ReplayDevice`: a scenario played into the ring, no simulator (`hft_replay`) |
| `devices/sim/` | `hft::SimDevice`: `HFT_Core` under Verilator (`hft_sim`; only with `HFT_COSIM=ON`) |
| `tests/unit/` | GoogleTest unit tests: the reader, ReplayDevice, the CSR layer, the configuration, the driver (on MockDevice), the ring consumer, the order gateway, the ITCH messages, the order table, the book, and the strategies, their parts and their loop |
| `tests/replay/` | Tests on the scenarios `replay_vectors.py`, `driver_vectors.py`, `ring_vectors.py`, `order_vectors.py`, `book_vectors.py` and `loop_vectors.py` write, played by ReplayDevice |
| `tests/fuzz/` | The robustness tests: random entries, also ones the core cannot write, into the ring consumer, the decoder, the book, the trading state, the order gateway and the loop |
| `tests/hotpath/` | The loop and `HotThread` play the strategies' scripts while every allocation is counted, a system call ends the process, and page faults and waits are read: there must be none (not in the sanitizer builds) |
| `tests/thread/` | The tests with two threads: the queue, `EventRing` against a writer, the emergency kill, `HotThread`, `LogWriter`; and a test that ThreadSanitizer stops a race (`just cpp-tsan`) |
| `tests/real/` | `hft_book_real` and `hft_loop_real`: the book and the strategies' loop on a real Nasdaq range (built always, run only by `just itch-real`) |
| `tests/features/` | `features.hpp` compiled with each feature taken away, one below the version the code needs and at exactly it |
| `tests/san/` | The sanitizer build's own test: ASan, UBSan and libstdc++'s assertions each stop their kind of bug |
| `tests/cosim/` | The co-simulation test on `SimDevice`: the smoke and the lost-order scenario (only with `HFT_COSIM=ON`) |
| `bench/` | Google Benchmark: `EventRing::poll()`, `OrderGateway::send()` and `on_entry()`, `Book::on_entry()`, `Loop::step()` (`just bench`); and `hft_latency`, the loop's latency as a distribution (`just cpp-latency`) |

Every source file belongs to a CMake target; the selftest `test_every_cpp_file_is_built` checks it, so a file is
neither left unbuilt nor unlinted.

## The host library

The layers, from the device up (the order book and the order gateway stand side by side on the event ring):

- **`hft::Device`**: 32-bit CSR reads and writes, the ring memory, a poll hook. Nothing above it knows which device
  it runs on.
- **`hft::csr`**: every register the library uses, declared once with its address from the generated header
  (`offsetof` into `hft_csr_t`) and its access: a read-only register cannot be written and a write-only one
  cannot be read (neither compiles). Fields come from the generated masks. A 64-bit snapshot counter is read LO then
  HI; a live one HI, LO, HI, again while the two HI differ. A filter is reached by a constant index (one past the
  last does not compile); `SYMBOL`, `LOCATE_ALLOW` and the TX template are written whole from an array of their
  exact length. Waits count reads, not time (`csr::Limits`). The selftest `test_cpp_register_access_matches_the_rdl`
  checks every declaration against the RDL.
- **`hft::Driver`**: `load()` checks the configuration and the ring memory before any access, then runs the core's
  software contract after reset in its order (core README), starting over when `RESET_SEEN` shows a reset hit
  it; without an order path the kill switch stays on. It keeps `cfg_epoch` as the core stamps it.
  `snapshot()` runs the STATS protocol and returns every register of one snapshot; after a timeout it waits for
  the late request before the next one, so two are never in flight. `live_counts()` reads the three live counters.
  `loads()` counts the loads that completed.
  The order path's commands (each fails with `kNoOrderPath` without an order path) change the core and the
  driver's kept `Config` together, so the next load writes what they changed: `set_kill`, `set_tx_en`,
  `commit_limits`, `add_budget` (the kept total saturates as the core's budget does), `commit_rule` (a rule the
  core refuses empties its slot), `arm_rules`/`disarm_rules` (arming is not kept), `set_locate_allowed` (the one
  `LOCATE_ALLOW` word), `commit_tx` (only while the path is closed, else `kPathOpen`) and `set_userref_next` (the
  core takes it only with kill on and no order queued). Kill and `tx_en` are kept as levels the next load leaves.
- **`hft::EventRing`**: the consumer of the event ring the driver enabled (core README "Ring protocol" and "Host
  rules"). `poll()` waits for entry k in slot k mod N until both 64-byte lines show the pass's phase (two acquire
  loads of the ctrl bytes), copies its 128 bytes and checks them: equal ctrl bytes, version 1, `ring_idx` = the low
  32 bits of k, a kind 1 to 6. It returns `true` with the entry, `false` while the entry is not in memory whole, or
  the error of a broken check, which it then keeps returning: a broken entry is the core's or the memory's fault,
  not a state to read on from. Every `update_every` entries (N/4 by default) it writes `CONS_IDX`, never past an
  entry not read and never while idle. It counts the entries, those with `overflow_before` and each kind;
  `cfg_epoch` is passed on unchecked, because ring order does not keep it monotonic. The hot path allocates nothing,
  throws nothing and makes no virtual call but the `CONS_IDX` write; the polling loop calls `Device::poll_hook()`,
  not `poll()`.
- **`hft::itch`**: `decode()` gives the message of an ITCH or ITCH_RAW entry as one typed value per TotalView-ITCH
  5.0 message. The ORDER and TRADE classes come with the fields the core normalized; of the raw messages S, R, H and h
  are decoded here (big-endian, `std::byteswap`) and every other one is `Other`: its class, length and first 64
  bytes. Values are passed as they are. An entry whose kind, class and type do not go together is `kItchEntry`.
- **`hft::Book`**: the order book of the booked locates. `on_entry()` takes every ring entry, of every kind, in ring
  order, applies A, F, E, C, X, D and U, and returns at most three events: each touched price level's net change, then
  the side's new best level if it changed. Per locate and side the levels are one sorted array with the best price
  last (most changes are near the top); a price is searched in the 16 levels from the top, then by binary search.
  `OrderTable` maps `order_ref` to the order: open addressing at a load of at most 1/2, deletion without tombstones.
  The booked locates and both capacities are fixed at `create()`, which takes and zeroes all memory: 24 bytes per
  table slot, 16 per level. The hot path allocates nothing and throws nothing.
- **`hft::OrderGateway`**: the host's orders (core README "Order path"). `send()` writes one order field by field,
  then `MBOX_SEND` (12 writes, posted), and returns its OrderId: the count of orders sent before it. Its ClOrdID is
  a 2 to 4 character prefix, the OrderId in 10 base-36 digits, spaces to 14 bytes; the prefix is kept unique per
  trading day by whoever runs the gateway. `MBOX_SPACE` is read only when the sends it allowed are used up; with
  none free `send()` returns `kMailboxFull` and writes nothing (a send into a full mailbox would be dropped). A
  pending order holds a slot (OrderId mod 64) until its fate is known; a send whose slot is held returns
  `kOrderTableFull`. `on_entry()` takes every ring entry `EventRing` reads, in ring order, and gives the fates it
  learns: Sent (`ORDER_SENT`, with its UserRefNum), Rejected (`RISK_REJECT`: a decision's reject, or a kill or a
  `tx_en` fall cancelling an order queued for TX) and Lost; hardware orders' entries give events too (their rule,
  no OrderId). The hot path allocates nothing and throws nothing; the register accesses are its virtual calls.

**When the book can be trusted.** `unreliable()` gives the first reason the book may be wrong, with its sequence
number: a gap in the feed, entries lost on a full ring (`overflow_before`), a malformed order message, a message that
contradicts the book (an integrity error), an add that did not fit, or a `restart()`. The book goes on taking
entries, but the mark stays until the next day's Start of Messages (System Event `O`), which empties the book, or
`reset()`. `partial()` is true until a Start of Messages was seen: a book started within the day misses the orders
added before. An `order_ref` the book does not know is counted, not an error (a symbol filter or a late start gives
them); a crossed or locked book is not an error either (both real ranges have them). Lost messages are not recovered
here: that needs a session outside this library (MoldUDP64 retransmission, GLIMPSE). Call `Book::restart()` with every
`EventRing::restart()`, and `reset()` when the sequence numbers go back without a Start of Messages.

**The book's capacities.** An add that finds the table or its side full is not applied: `on_entry()` returns
`kBookCapacity` for that entry, the book is marked and the next entry is taken. The real-data test books every locate
with 4096 levels per side and 2^22 orders, where the most seen was 3694 levels and 1 636 266 live orders. Those come
from the first 128 MiB of two days' files, which end at 09:32:30 and 07:10:27: a whole day can need more, and has not
been measured.

**Every order's fate.** A decision's `RISK_REJECT` that found no ring credit is not written; the next committed entry
of any kind has `overflow_before`. Host orders are decided in send order, and an accepted order's `ORDER_SENT` or
cancel comes before the `ORDER_SENT` of any host order sent after it. So at host order k's `ORDER_SENT`, every host
order sent before it and still pending was rejected with its entry lost: Lost (by a later send), then k's Sent. That
without an `overflow_before` seen since such an order was sent is an error the gateway keeps. The orders no later
send settles are settled by `reconcile_begin()`/`reconcile_end()`, at the price of the kill switch: kill on (the
caller releases it, and arms the rules again), `TX_USERREF` read and written back until the core takes it (only
with no order in risk_check's queue), snapshots until `RING_ORDER_QUEUED` is 0, live counters until `RING_WRITTEN`
reaches that snapshot's `RING_COMMIT_ENTRIES` with `RING_BRESP_ERR` 0, then `RING_DONE_IDX`: once the consumer has
read that far, every order sent before `reconcile_begin()` and still pending is Lost. Both rules assume
`RING_BRESP_ERR` = 0 (a failed write loses an entry of any kind).

**Budget.** `budget_spent()` counts what the orders took from the core's budget: every Sent and every KILL or
`TX_OFF` reject, because a cancel from the TX queue (the budget already taken) and a decision's reject carry the same
reason and no flag tells them apart; an Unresolved order counts as spent too. So the count is never below what the
core spent, at most above it.

**After a reset** (`Driver::reset_seen()`, a slow-path health check): read the ring to its end through `on_entry()`
(the reset did not erase the host's ring memory, but the next load zeroes it), then `after_reset()`, then
`Driver::load()`, then `restart()` on the ring. `after_reset()` gives every order still pending as Unresolved (the
reset erased its entry if it had one: it may have been sent) and forgets the sends `MBOX_SPACE` allowed and a
reconcile begun. It refuses a ring not read to its end (`kNotCaughtUp`) or in error.

**UserRefNum after a reset.** The exchange ignores an order whose UserRefNum is not above every one the session
used, and the core's counter starts again at reset. `after_reset()` gives the driver the next safe value: max(the
largest UserRefNum seen + 1, the kept `userref_next`) + M, in 64 bits; above 2^32 - 1 it is `kUserrefExhausted`, not
a wrap. M = 278 is the most `ORDER_SENT` entries a reset can erase after the last one seen: order_tx_builder's
register (1), event_packer's queue (16), the FIFO to the ring writer (2^8), the entry the writer holds (1) and its
bursts in flight (4); a selftest checks each term against the RTL. A load after the first one is a reload: it leaves
kill on, arms no rule and adds no budget, and its UserRefNum is stale unless `after_reset()` gave a fresh one;
while stale, `set_kill(false)` fails with `kUserrefStale`. Only `after_reset()` can give a fresh value (the driver's
setter for it is private), and only the next load that completes takes it. When the process restarts within the
day, the first load's `userref_next` is the operator's, as the prefix is.

**Known limit.** The replay test's expected fates come from a Python reading of the gateway's contract (which entry
reports a Lost order, when `MBOX_SPACE` is read, the cancels): a misreading made on both sides is not seen. The RTL's
own behaviour there is tested against the models in cocotb, and the co-simulation checks the gateway on the real
core's entries for a reject and an accepted order only (audit/22 "S7 sonucu").

**After every `Driver::load()`, call `restart()` on each `EventRing`.** A load zeroes the ring and enables it again
at entry 0; a consumer that keeps its old index waits on zeroed slots forever, without an error. `restart()` starts
again at entry 0 and forgets the error and the counts.

The two ctrl bytes are there because PCIe does not order the bytes of one write in host memory. The contract
assumes each 64-byte line becomes visible whole, as the NVMe phase-tag pattern does; no specification states it and
it cannot be checked without a board (audit/21 B2).

`hft::RingRegion` maps the ring memory: anonymous `mmap`, zeroed, page aligned (host rule 1 asks 4 KiB), every page
faulted in at creation. The test devices and the benchmarks hold their ring in one, so entries sit on cache lines as
they will on a board. The ring stays in normal pages; the book's order table and levels can be put in huge ones
(`BookOptions::pages`, x86-64: the Pi 5's kernel has none), and asked for and not had is an error.

Errors are values: `hft::Result<T>` is `std::expected<T, hft::Error>`, and an `Error` names its kind, the register
and the value read. The library throws nothing.

## The strategies

`apps/` holds two examples on top of the library. They show how the host and the core share the work; they make no
claim of profit. The exchange's answers do not reach the host (no session, so no fills and no cancels of a resting
order), so both send only IOC orders and count every order that left as filled whole.

- **`ThresholdTaker`**, the hybrid one: it programs one rule of the core (buy sell orders at or below a fixed
  threshold) and decides when that rule is armed. The core sends the order without the host. A rule disarms itself
  when it fires; the strategy arms it again when the rule's `ORDER_SENT` comes through the ring, while the symbol is
  open and the limit has room for another order. After a reject the reason decides: some go on, some pause it until
  `resume()`, a configuration error stops it for good (`run_state.hpp`). Closing or pausing disarms it.
- **`Imbalance`**, on the book: when the shares of the two best levels lean far to one side, it takes the best level of
  the other side with a host order through the mailbox. It has at most one order pending, a largest spread, and two
  thresholds (enter and exit), so one crossing gives at most one try. It is silent while the book is unreliable or
  partial.
- **`Exposure`**: the shares a strategy may still trade on one side. They are held before an order can exist (before
  the send, or before the arm command), then spent or released when its fate is known; held plus spent never passes
  the limit. Buys and sells do not net. The limits count from `create()`: one per trading day.
- **`TradingState`**: whether a symbol may be traded now. Open needs all of: nothing lost since the day's Start of
  Messages, the day's Stock Directory naming the symbol for its locate, market hours (System Event `Q`), a last
  Trading Action of `T`, and no Operational Halt. A loss may have hidden a halt, so it closes the symbol until the
  next day or the operator's `confirm_open()`.
- **`Loop`**: `step()` takes one ring entry and gives it, in this order, to every symbol's trading state, the order
  gateway, the book and the strategies, whose commands and orders go out at once. An error it cannot go on from (the
  ring's, the gateway's, a refused register command) sets the kill switch, pauses every strategy and stays. A full
  book is not one: the book marks itself unreliable, `Imbalance` stays silent and `ThresholdTaker` goes on. The
  owner's sequence at the start and after a reset is in `loop.hpp`.
- **`HotThread`**: the thread that runs `Loop::step()` on a CPU of its own. Only it touches the driver, the ring and the
  strategies; the management thread sends commands through a queue and gets one reply to each. The management thread
  reads `RESET_SEEN` itself, and `emergency_kill()` goes to the core past the hot thread, which may be stuck. That kill
  is for good: nothing opens the order path again until the process starts again.
- **`LogWriter`**: the thread that turns the loop's 64-byte log records into text. A full queue drops records, never
  waits, and the text says how many are missing.

**Known limits.** Lost orders, the timing of the `MBOX_SPACE` reads and the kill switch's cancels are checked in the
loop only against the Python models, on `ReplayDevice`; the co-simulation's hybrid part has none of them. Every
entry goes to every symbol, so the loop's cost grows with the number of symbols traded (`BM_LoopMix`,
[DEVELOPMENT.md](../docs/DEVELOPMENT.md)).

## Devices

Tests run against `hft::Device`, so the same host code can run on any of these:

- **ReplayDevice** (`devices/replay/`): the FPGA as a script. It answers the host's CSR accesses from the script
  (a write that is not the next one in the script is an error, `CONS_IDX` excepted: the host writes it at its own
  pace) and writes the script's ring entries into the ring memory as `event_ring_writer` does: slot, `ring_idx` and
  both ctrl bytes with the phase, waiting while the ring is full. It can tear an entry (one 64-byte line visible a
  poll before the other) and checks the host rules: the ring zeroed before the enable, `CONS_IDX` never past the
  entries written whole. No simulator.
- **SimDevice** (`devices/sim/`): `HFT_Core` verilated with its assertions, two clocks and bus models on its ports
  (AXI4-Lite master, AXI4 write slave into host memory, frame injector and capture), with the cocotb builds'
  Verilator flags.
- **MockDevice** (`devices/mock/`): `hft::Device` in GoogleMock. The driver's tests answer one register
  differently and check what the driver does next.
- A board behind PCIe comes in a later phase.

The test devices and the tests report errors with exceptions; the rule "no exceptions, `std::expected`" is for the
host library itself (audit/17 §4).

## Vector files

The C++ side has no golden model: every expected value comes from the Python models of `firmware/tb/model/`,
written into a text file the C++ test plays and compares.

- `firmware/tb/common/replay_vectors.py` writes ReplayDevice's scenario (`replay.vec`): the host's ring bring-up and
  four ITCH packets whose 21 entries wrap a 16-entry ring, two of them torn.
- `firmware/tb/common/ring_vectors.py` writes `EventRing`'s scenario (`ring.vec`): 72 entries, four passes of a
  16-entry ring, every kind, both `overflow_before` sources (a packet and an order lost), `cfg_epoch` going back in
  ring order, and seven torn entries in both directions, on the first pass and after the wraps. The replay test reads
  it at eight paces and `update_every` values and compares every entry byte for byte.
- `firmware/tb/common/driver_vectors.py` writes the driver's scenarios (`driver/*.vec`): a configuration and the
  whole register sequence of its load, the device's answers from the models; and one that reads the counters.
- `firmware/tb/common/order_vectors.py` writes the order gateway's scripts (`order/*.vec`). `rules`, by hand: the host
  loads the core, sends orders through `OrderGateway`, moves kill, `tx_en` and the budget through the driver and reads a
  16-entry ring that wraps: host orders rejected for every reason and accepted, cancels of host and hardware orders, fates in
  another order than the sends, two rejects lost (one settled by a later send, one by reconcile), `MBOX_SPACE`
  answering 0, a few, then 16, and a reconcile while a cancel drains. Every decision, entry and counter comes from
  the models; the test compares the events, the gateway's counts and the snapshot's counters. `random_0` to `random_3`:
  thousands of orders at random, with stalls until the gateway's 64 slots are full, and a reconcile at any moment.
- `firmware/tb/common/book_vectors.py` writes the order book's scripts (`book/*.vec`). `rules`, by hand: days of two
  booked locates with 3 levels per side and 10 orders on a 16-entry ring, with every message type, integrity error, kind
  of loss and full capacity. `random_0` to `random_7`: an exchange's orders seen through a feed that loses packets, with
  messages that break each rule, resets and restarts, on shallow books that fill up and on deep ones. The events of
  every entry and a summary (a digest of all levels, one of the best levels, the counters and marks) at least every 32
  entries come from the book model (`firmware/tb/model/book.py`).
- `firmware/tb/common/book_real.py` does the same for a whole real range (`just itch-real`): the entries go into a
  binary file beside the script, which `ReplayDevice` streams (over 1 GiB a source), with a summary every 65 536
  entries.
- `firmware/tb/common/loop_vectors.py` writes the strategies' closed-loop scripts (`loop/*.vec`): the core's models
  answer the arm commands and orders of the host model (`firmware/tb/model/host_loop.py`), through a day, a reset,
  twelve random runs (four with every order type), and for each part that can find an entry the core never writes one
  script with it. The test compares every register access in order and, after every action, the trading states and the
  strategies, with the entries coming one by one and up to 16 at a time.
- `firmware/tb/common/loop_real.py` does the same for a real range (`just itch-real`): `Imbalance` on six stocks, every
  order with the entry it follows, and the strategies' state every 65 536 entries.
- `firmware/tb/common/itch_vectors.py` writes `tests/unit/itch_sample.vec`, the hand-written messages `hft::itch` is
  tested on; the file is in the repository.
- `firmware/tb/common/cosim_vectors.py` writes the smoke test's scenario (`smoke.vec`): a configuration the driver
  loads into `HFT_Core`, packets through the whole core, two host orders through `OrderGateway` (one the risk model
  rejects, one it accepts), then the hybrid part, where `Loop` runs both strategies on the core, and every expected
  ring entry, TX frame, order event, book event, strategy state and counter. Its second scenario (`lost.vec`) is the
  orders in trouble: rejects lost for want of a ring credit, cancels by a kill and by `tx_en`, a reconcile.
- A configuration travels as `cfg` lines (`firmware/tb/common/cfg_vectors.py` writes them, `read_config` reads
  them); a sample with a different value in every field checks the two against each other.

Both formats share one syntax, read by `devices/vectors/`: one command per line, fields separated by spaces, numbers
in hex without `0x`, `#` starts a comment. Each generator's docstring lists its commands and their meaning; it is the
reference. The recipes write the files before each run, so they never go stale.

## Building and testing

| Recipe | What it does |
|--------|--------------|
| `just cpp` | Unit, replay, robustness, features and no-exceptions tests (Release, `$HFT_BUILD_DIR/cpp`); arguments go to ctest, e.g. `just cpp -R Driver` |
| `just cpp-san` | The same plus the sanitizer test, with ASan, UBSan (no recovery) and `_GLIBCXX_ASSERTIONS` on every target (Debug, `$HFT_BUILD_DIR/cpp-san`) |
| `just cpp-tsan` | The tests with several threads under ThreadSanitizer (`$HFT_BUILD_DIR/cpp-tsan`). It cannot start on the Pi 5's kernel: the recipe says `NOT RUN` and passes there, and `just cpp` runs the same tests without it |
| `just cpp-fuzz` | The robustness tests for a minute each on new random input, with the sanitizers, in `cpp-san`'s build; `just cpp-fuzz 600 42` for 600 seconds from seed 42. The recipes above play a fixed number of runs from fixed seeds |
| `just cpp-coverage` | The tests of `just cpp` with gcov's counters, and gcovr's report of the lines, branches and conditions they reach (Debug, `$HFT_BUILD_DIR/cpp-coverage`); not a gate |
| `just cosim` | `HFT_COSIM=ON`: every test above and the two co-simulation scenarios on two seeds each; clang-tidy on the co-simulation files (`$HFT_BUILD_DIR/cosim`) |
| `just bench` | The benchmarks in Release (`$HFT_BUILD_DIR/bench`), the results also in `results.json`; fails if a benchmark's own check failed. Arguments go to the benchmark, e.g. `just bench --benchmark_filter=PollEmpty` or `--benchmark_filter=BM_Loop` |
| `just cpp-latency` | The latency program in Release, the numbers also in `$HFT_BUILD_DIR/bench/latency.json`; arguments go to it, e.g. `just cpp-latency --cpu 3 --writer-cpu 2` |
| `just pi-latency` | The same on two isolated CPUs of a Raspberry Pi 5; without an argument it only says what it would do ([DEVELOPMENT.md](../docs/DEVELOPMENT.md)) |
| `just itch-real` | The models, the book and the strategies' loop on real Nasdaq data: builds `hft_book_real` and `hft_loop_real` in Release (`$HFT_BUILD_DIR/cpp-real`) and compares them with their models on each range (downloads the data; about 12 minutes) |
| `just lint` | clang-format and clang-tidy on the other C++ files (with the RTL and Python gates) |
| `just fmt` | clang-format in place |

`just ci` runs `cpp-san`, `cpp-tsan` and `cosim`. Every build compiles the benchmarks; only `just bench` runs them, and their
numbers are not a gate. From Windows the same recipes run inside WSL.

## Style and checks

- Google style, 2-space indent, 100 columns: [`.clang-format`](.clang-format). clang-format and clang-tidy are
  pinned in `uv.lock`, so every machine gives the same result.
- [`.clang-tidy`](.clang-tidy): bugprone, cppcoreguidelines, misc, modernize, performance and readability
  checks; every finding is an error. A check is turned off only with its reason in that file, and a
  `NOLINT` names its check and says why.
- `-Wall -Wextra -Werror` on this project's sources; Verilator's generated code, GoogleTest and Google Benchmark do
  not get them.

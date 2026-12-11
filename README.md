# Ledgerline

A C++20 limit order book. One symbol, one writer, price-time priority,
fixed-point prices, a hot path that does not allocate. In front of it: a
public Coinbase level2 feed, a fee-aware backtest, and a gRPC gateway whose
round trip is measured separately from the book.

The book matches an independent oracle on the runs that were actually
executed. The imbalance strategy, on the held-out half of a 28-minute
BTC-USD recording, loses money at every published Coinbase spot fee tier.
It is positive only with the fees removed, and then by nine cents. The
gateway's median localhost round trip is 39 microseconds. Its 99th
percentile is 3.8 milliseconds. That is not the book's 74 nanoseconds.

## Headline numbers

Measured here, on a 4-vCPU KVM guest (Intel Xeon family 6 model 207,
Clang 18.1.3). Each row is a different experiment. The
[limitations](#limitations) say what was not measured.

| | Result |
|---|---|
| Book vs oracle | Seed 23, five scenarios, 10/10 PASS and VALID. Normal audit 192/192. A 200-seed sample of the 10,000-seed pool, 200/200. |
| Harness throughput | Worst-case median 7.76M msgs/s (tight window) and 7.71M (wide). Clang `-O3 -march=native`. Ten repeats. |
| Open-loop book | At 2M offered, fast path p50 74 ns, p99 162 ns. 399,500 samples. This is the book, not the gateway. |
| Live BTC-USD, 900 s | 16,659 messages, 0 gaps. Wire-to-book on 15,838 updates: p50 19.6 µs, p99 76.8 µs, p99.9 142 µs. |
| Held-out imbalance | 1,678.8 s log, 0 gaps. Intro tier **−$9.45280600**. VIP 8 **−$1.12223006**. Zero fees **+$0.08993050**. |
| Gateway, localhost | 100,000 submits and 100,000 cancels, 0 failures, one RPC in flight. p50 39 µs, p99 3.83 ms, p99.9 3.96 ms. 1,966 rpc/s. |
| v2 harness, held-out profile | Median worst-case **14.48M** msgs/s across 5 scoring seeds (13.93–15.13). Map book **6.59M** (2.20×). lcv3 **10.75M**. PGO is ahead of lcv3 on all 5 seeds. Ten reps, engines rotated. The profile was not trained on these seeds. |
| v2 service loop | Packed book **28 ns**, v1 **33 ns**, map **45 ns**. Tight window, 2.5M messages, core 1. A 22 ns PGO run of this loop was trained on the same seed-23 mix it measured. |

![Same-machine worst-case harness throughput](docs/charts/v2-head-to-head.svg)

![Held-out PnL against the published Coinbase spot fee ladder](docs/charts/m5-fee-breakeven.svg)

The other charts are the [open-loop sweep](docs/charts/latency_vs_load.svg),
the [wire-to-book CDF](docs/charts/m3-wire-cdf.svg), and the
[shorter backtest's delay sweep](docs/charts/m4-latency-sweep.svg).
The v2 flamegraphs are [before](docs/charts/v2-flamegraph-before.svg) and
[after](docs/charts/v2-flamegraph-after.svg).

## Reproduce

Release build, then one command. The demo replays `examples/demo.txt`
through the book and runs the short public level2 log through the
backtester. It does not open a socket.

```sh
cmake --preset clang-release -DLEDGERLINE_BUILD_FUZZ=OFF -DLEDGERLINE_BUILD_BENCH=OFF
cmake --build --preset clang-release
./scripts/demo.sh
```

`./scripts/demo.sh --live` also subscribes to public BTC-USD for 30 seconds.

```sh
docker build -t ledgerline:m5 .
docker run --rm --entrypoint /opt/ledgerline/demo.sh ledgerline:m5
docker run --rm -p 50051:50051 ledgerline:m5
```

The last command is the gateway on `0.0.0.0:50051`. Compose is
`docker-compose.yml` (`gateway`, and the `demo` / `live` profiles).
CI builds the image and runs the demo. It does not call Coinbase.

The 28-minute fee sweep, which does not retune on the held-out half:

```sh
./build/clang-release/tools/ledgerline-backtest \
  --replay fixtures/coinbase/btc-usd-long.llf3 \
  --product BTC-USD --latency-ns 10000000 --qty 0.0001 --levels 1 \
  --maker-bps 50 --taker-bps 90 \
  --fee-sweep bench-results/m5-fee-sweep.csv
python3 scripts/m5_charts.py
```

## Architecture

```mermaid
flowchart LR
  grpc["gRPC handlers"] --> inbox["mutex inbox"]
  inbox --> ingress["ingress thread<br/>sole SPSC producer"]
  ingress --> ring["SPSC ring"]
  ring --> engine["engine thread<br/>sole book writer"]
  engine --> book["OrderBook"]
  engine --> reports["unary reply and<br/>one market-data stream"]
  coinbase["Coinbase level2"] --> log["LLF3 log"]
  log --> backtest["backtest<br/>train, then freeze"]
  book --> sha["canonical SHA-256"]
```

Handlers do not touch the book. The ring from the feed work is
single-producer, and a gRPC server is not, so the mutex is only the fan-in.
The engine thread is the only caller of `add`, `cancel`, `modify`, and
`visit`. The design note is [docs/DESIGN.md](docs/DESIGN.md#gateway).

```mermaid
flowchart TB
  cli["ledgerline-replay"] --> book["OrderBook"]
  abi["flash1 C ABI<br/>libledgerline_flash1.so"] --> book
  book --> idx["uint32 tick index<br/>0 = empty"]
  book --> bits["hierarchical occupancy bitmap"]
  idx --> slab["level slab<br/>only occupied prices"]
  slab --> fifo["intrusive FIFO per level"]
  fifo --> pool["order pool + id index"]
  book --> sink["noexcept event sink"]
  sink --> sha["canonical SHA-256"]
  ref["ReferenceBook<br/>std::map + std::list"] -. "same events, same state" .-> book
```

A limit order that rests is one slot from a preallocated pool, linked at the
tail of a level. The level is a slab slot, found through a 4-byte-per-tick
index, not a 64-byte object per tick. Best bid and best ask are cached. When
the touch level empties, the bitmap finds the next occupied tick without
scanning the window. Cancel is an unlink. A same-price size decrease edits the
quantity in place and keeps queue position. A price change or a size increase
unlinks and reinserts at the tail, then matches if the new price crosses.
`replace()` always reinserts. That is the harness rule, and it is a separate
function so the native rule stays intact.

The design write-up, including the cache tradeoff and the conservation
identity, is [docs/DESIGN.md](docs/DESIGN.md).

## Why this is worth reading

In 2026 the [matching-engine benchmark](https://github.com/flash1-dev/matching-engine-benchmark)
ran **249** public matching engines against one byte-identical oracle (a SHA-256
of the full report stream, plus random probes of best bid, best ask, and
depth). **162** reproduce that oracle. **113** of those did it only after a
documented correctness fix at the pinned commit; two of those fixes have since
landed upstream, so **111** still carry the survey's patch. That leaves **51**
conforming as shipped. The other **87** diverge, time out, or crash. The survey
filed 183 upstream issues. The numbers are the survey's, from its README as
fetched while M1 was written, not a ranking this repository invented.

A fast book that disagrees with the oracle is a wrong book. Ledgerline's M1
bet is to make disagreement expensive: an independent `std::map` book, a
differential fuzzer, a frozen canonical hash, and an allocation counter that
fails the build if the hot path calls `operator new`.

The same survey's fastest conforming C++ and Rust engines land around **5–9M
worst-case msgs/s** (lcv3 9.25, geseq/cpp-orderbook 7.94, llc993 7.14, on their
hardware, their harness). Flat tick arrays, as a family, topped out at **5.60M**
because a wide empty window thrashes cache. Those figures are a calibration
band from the survey. They are not a ranking of Ledgerline, and this repository's
numbers were taken on a noisy 4-vCPU KVM guest, not on the survey's Graviton 4.
What this tree actually measured is in [Results](#results). The v2 section
below is a same-machine run of the engines whose adapters build here. It is
an x86_64 KVM guest. It is not the Graviton 4 table, and it is not a place
in the list of 162.

## Layout

```
include/ledgerline/    book, reference book, replay, SHA-256, L2 book, SPSC ring, gateway
src/                   replay, feed, backtest, Coinbase session, gateway
proto/ledgerline.proto submit, cancel, modify, snapshot, stream
adapters/flash1/       C ABI for the survey harness
tests/                 unit, differential, allocation, adapter, feed, backtest, gateway
fuzz/                  libFuzzer over the same differential check
bench/                 closed-loop Google Benchmark (not the latency claim)
tools/ledgerline-gateway   gRPC server
tools/ledgerline-load      sequential localhost round trip
tools/ledgerline-replay
tools/ledgerline-feed      live top of book, record, probe, offline replay
tools/ledgerline-backtest  imbalance backtest and the fee sweep
Dockerfile             multi-stage image, gateway as the default command
scripts/demo.sh        replay, then the short backtest, optional live feed
fixtures/coinbase/     BTC-USD captures, book digests, backtest digests
bench-results/         the CSVs the charts were drawn from
docs/charts/           open-loop, feed, delay sweep, fee break-even
docs/DESIGN.md
```

## Correctness

Two books, written separately:

| | `OrderBook` | `ReferenceBook` |
|---|---|---|
| Levels | tick index + slab | `std::map` |
| FIFO | intrusive list in an order pool | `std::list` |
| Allocates on add/cancel | no | yes |
| Role | the engine | the oracle inside this repo |

After every command the tests compare the event list, the price-time snapshot,
best bid, best ask, and the volume counters. `audit()` checks that the book is
not crossed, that level totals match the FIFO, that the id index points at
live orders, and that

```
admitted == 2 * executed + pulled + resting
```

A trade is counted once and retires one admitted unit on each side, so it
appears twice on the left.

What has actually been run, on this machine, debug and ASan/UBSan builds:

- Unit cases: price-time sweep, partial fill leaving the maker at the head,
  IOC, FOK (fail with no mutation, and success), market, duplicate id, unknown
  cancel, book full, best-price repair across a gap, modify priority versus
  replace priority.
- **100,000** random commands, 20 fixed seeds × 5,000, differential against the
  reference book with `audit()` after each command. Debug clang, under 0.3 s.
- Adversarial script at ticks 0, 1, 2, 63, 64, 65, and 95 (the bitmap word
  boundaries).
- **10,000** libFuzzer inputs, ASan + UBSan, `LLVMFuzzerTestOneInput` driving
  the same differential check. Exit 0.
- A global `operator new` counter around the hot path. It stays still.
- Canonical SHA-256 of a small stream, and of `examples/demo.txt`, frozen in
  tests. The binary `LLOB` encoding of that file hashes to the same digest
  (`d050cb0f1341281bb989e494cf705bf977381ac7e1ac5247d942c5770a2de3dd`).

The frozen hash is a tripwire against silent matching changes. It is not the
survey's hash. Conformance to that oracle is still future work: build
`libledgerline_flash1.so`, point their harness at it, and do not update this
paragraph until the published digest matches. See [the adapter](adapters/flash1/ledgerline_adapter.cpp)
for the build line. `engine_on_batch` is deliberately not exported.

## Build

C++20. CMake presets. Warnings are errors. GoogleTest and Google Benchmark are
fetched for tests and `bench/`. The feed also fetches simdjson 3.13.0
(`0c0ce1bd48baa0677dc7c0945ea7cd1e8b52b297`) and IXWebSocket 11.4.5
(`c5a02f1066fb0fde48f80f51178429a27f689a39`) with CMake FetchContent. TLS is
the system OpenSSL, and the deflate extension uses the system zlib. The fuzz
preset turns tests and tools off, so that job does not fetch the feed
libraries. CI installs `libssl-dev` and `zlib1g-dev` on every job that
compiles the feed.

```sh
cmake --preset clang-release
cmake --build --preset clang-release
ctest --preset clang-release
```

Other presets: `gcc-debug`, `clang-debug`, `asan`, `ubsan`, `tsan`, `fuzz`. The
fuzz preset needs Clang. TSan is not combined with ASan. The allocation test
replaces `operator new`, which TSan's runtime also defines, so that one
binary is not linked in the TSan build. The gRPC test is also left out of
TSan: Ubuntu's gRPC 1.51 races inside libgrpc and abseil when a server
starts. The gateway engine tests still run under TSan, and they do not
link that library. A short fuzz run:

```sh
cmake --preset fuzz -DLEDGERLINE_BUILD_TESTS=OFF -DLEDGERLINE_BUILD_BENCH=OFF
cmake --build --preset fuzz --target ledgerline_fuzz
./build/fuzz/fuzz/ledgerline_fuzz -runs=10000 -max_len=256
```

The gateway is built when tests or tools are on. It uses the system
gRPC (`grpc++` 1.51 and protobuf 3.21 on Ubuntu 24.04). The fuzz preset
turns tests and tools off, so that job does not look up gRPC and does not
fetch the feed libraries.

CI (`.github/workflows/ci.yml`) builds with gcc and clang, runs the tests,
runs ASan+UBSan, runs TSan (including the SPSC stress test), runs those
10,000 fuzz inputs, builds the release tools, and builds the Docker image.
The image job runs the replay and the short backtest. None of those jobs
open a socket to Coinbase. The live capture is `scripts/m5_record.sh`, and
it is not CI. `scripts/m4_measure.sh` and `scripts/m5_measure.sh` replay
logs that are already in the tree, and the measure script also runs the
localhost load generator.

## Replay

```
N   <seq> <id> <B|S> <price> <qty> <GTC|IOC|FOK>
MKT <seq> <id> <B|S> <qty> <GTC|IOC|FOK>
X   <seq> <id>
M   <seq> <id> <price> <qty>     # size decrease keeps priority
R   <seq> <id> <price> <qty>     # always loses priority
```

A price with no decimal point is a raw tick. `100.5` is 8-decimal fixed point.
A binary file starts with the four bytes `LLOB`.

```sh
./build/clang-release/tools/ledgerline-replay \
  --ticks 1000 --orders 100 --max-id 100 examples/demo.txt
```

That command, on the file in the tree, prints:

```
ACK seq=1 id=1 side=BUY px=101 qty=8
ACK seq=2 id=2 side=BUY px=100 qty=5
ACK seq=3 id=3 side=SELL px=102 qty=4
ACK seq=4 id=4 side=SELL px=101 qty=3
TRADE seq=4 px=101 qty=3 maker=1 taker=4
REJECT seq=5 id=5 reason=FOK_UNFILLED
ACK seq=6 id=6 side=BUY px=102 qty=6
TRADE seq=6 px=102 qty=4 maker=3 taker=6
CANCEL seq=7 id=2 side=BUY px=100 qty=5
MODIFY seq=8 id=1 side=BUY px=100 qty=4
MODIFY seq=9 id=6 side=BUY px=103 qty=2
CANCEL seq=10 id=6 side=BUY px=103 qty=2
REJECT seq=11 id=6 reason=UNKNOWN_ORDER
ACK seq=12 id=7 side=SELL px=0 qty=10
TRADE seq=12 px=100 qty=4 maker=1 taker=7
CANCEL seq=12 id=7 side=SELL px=0 qty=6
SHA256 d050cb0f1341281bb989e494cf705bf977381ac7e1ac5247d942c5770a2de3dd
```

`--check <hex>` exits non-zero on a mismatch. Same input, same bytes.

## Live feed

`ledgerline-feed` reads public market data. It does not sign orders and it
does not send a JWT. The URL is `wss://advanced-trade-ws.coinbase.com`. The
user socket (`wss://advanced-trade-ws-user.coinbase.com`) is not used.

```sh
./build/clang-release/tools/ledgerline-feed --product BTC-USD
./build/clang-release/tools/ledgerline-feed --product BTC-USD --duration 900 \
  --csv bench-results/m3-latency.csv
./build/clang-release/tools/ledgerline-feed --product BTC-USD --duration 30 \
  --record capture.llf3 --max-record-bytes 4500000
./build/clang-release/tools/ledgerline-feed --probe --product BTC-USD
./build/clang-release/tools/ledgerline-feed --replay capture.llf3 \
  --product BTC-USD --expect <hex>
```

Omitting `--duration` runs for 30 seconds. The latency run below passed 900.
`--record` stops on a record boundary once the file would pass
`--max-record-bytes` (default 3,000,000). The product is restricted to
letters, digits, and a dash, so it cannot close the JSON string.

### What Coinbase documents, and what this code does

Level 2 is a public channel. The subscribe has no JWT. One channel per
message. A client that does not subscribe within five seconds is
disconnected. Heartbeats are a separate subscribe, with no `product_ids`,
and Coinbase says most channels close after 60–90 seconds without updates,
which is why the heartbeat subscribe is not optional. Received level2
messages use channel `l2_data`. An event is `snapshot` or `update`. Each
update is `side`, `price_level`, `new_quantity`, and `event_time`.
`new_quantity` is the absolute size at that price. `"0"` removes the level.

Those statements are the level2 reference and the channels page:

- <https://docs.cdp.coinbase.com/api-reference/advanced-trade-api/websocket/level2>
- <https://docs.cdp.coinbase.com/coinbase-business/advanced-trade-apis/websocket/websocket-channels>
- <https://docs.cdp.coinbase.com/coinbase-app/advanced-trade-apis/websocket/websocket-overview>

The level2 schema enumerates `side` as `"bid"` or `"offer"`. The snapshot in
`fixtures/coinbase/btc-usd-level2.llf3` matches that: 11,524 bids and 27,065
offers. The parser also accepts `"ask"` as the same side.

`sequence_num` is not described the same way on every page. The level2
reference and the AsyncAPI schema say it is a per-connection counter, "use
it to detect dropped or out-of-order messages":

<https://docs.cdp.coinbase.com/api-reference/advanced-trade-api/advanced-trade-asyncapi.json>

The overview instead says sequence numbers "are increasing integer values
for each product, with each new message being exactly one sequence number
greater than the one before it," and that a number lower than the previous
one "can be ignored." This code follows the schema. One counter covers
`l2_data`, `heartbeats`, and `subscriptions` on that socket. A counter kept
only on `l2_data` would call a heartbeat a gap. The first six records of the
fixture are sequences 0, 1, 2, 3, 4, 5 and the channels `l2_data`,
`l2_data`, `subscriptions`, `l2_data`, `l2_data`, `subscriptions`. Replay of
the file reports zero gaps. The first accepted sequence is the baseline. In
that capture the baseline was 0, not 1. A duplicate or a lower number is not
applied, and the book stays live, which is the overview's "can be ignored."
The counter resets only when the book thread observes a disconnect.
Unsubscribe and subscribe do not reset it.

The rate-limit pages disagree with each other. The Coinbase App page says
WebSocket connections and unauthenticated messages are each limited to 8 per
second per IP. The Coinbase Business page says 750 connections per second
per IP and 8 unauthenticated messages per second per IP.

- <https://docs.cdp.coinbase.com/coinbase-app/advanced-trade-apis/websocket/websocket-rate-limits>
- <https://docs.cdp.coinbase.com/coinbase-business/advanced-trade-apis/websocket/websocket-rate-limits>

The client sends a handful of messages and sleeps 150 ms between them, which
is under the tighter message limit. It does not open more than one
connection except to reconnect after a close.

A second `subscribe` on an already-subscribed level2 channel is not
documented by Coinbase as a way to obtain a snapshot. The recovery used
here is `unsubscribe` and then `subscribe` on level2 only. Heartbeats stay
on. That behavior was checked once, from this machine, on 2026-12-10, with
`--probe --product BTC-USD`:

```
first_snapshot=1 snapshots_after_duplicate=0 snapshot_after_resubscribe=1 contiguous=1 messages=77 heartbeats=3 l2=69
bid 48104.1 x 0.00000053  ask 48104.39 x 0.03118446
duplicate subscribe added no snapshot; unsubscribe then subscribe did
```

The duplicate subscribe added no snapshot. Unsubscribe then subscribe did,
and the sequence counter stayed contiguous across that resubscribe
(`gaps=0` and `malformed=0` for the probe). That is one observation.

### Feed path

```mermaid
flowchart LR
  cb["Coinbase<br/>level2 + heartbeats"] --> ix["IX callback thread<br/>CLOCK_MONOTONIC at copy"]
  ix --> ring["SPSC ring<br/>8192 frames"]
  ring --> bookth["book thread<br/>simdjson DOM, then FeedController"]
  bookth --> l2["L2Book<br/>two std::maps"]
  bookth --> log["LLF3 log<br/>raw bytes + recv time"]
  bookth --> resub["gap, malformed, or crossed:<br/>unsubscribe, then subscribe"]
  resub --> cb
  log --> replay["replayFeedLog<br/>same parser and controller"]
```

IXWebSocket 11.4.5 owns the TLS socket. simdjson 3.13.0 parses each frame
with the DOM API. Ondemand was not used: it walks the buffer forward, and
Coinbase does not promise field order. A frame is copied into a
`padded_string` before parse. `parse(const char*, size)` reads past the
buffer, and a log record is an exact size.

`L2Book` is not the M1 order book. Level 2 has no order id and no FIFO, and
a BTC-USD snapshot runs from pennies to six figures. A dense tick index of
that span is mostly empty. The feed is hundreds of messages per second, not
the matching engine's millions. Bids are a `std::map` with `std::greater`.
Asks are an ascending map. Price and quantity are `int64` scaled by 1e8.
More than eight non-zero fractional digits is a parse error. The argument
is in [DESIGN.md](docs/DESIGN.md#market-data-book).

The queue is `SpscRing<Frame, 8192>`. The callback is the only producer.
The book thread is the only consumer. Indexes are cache-line aligned
atomics. `tryPush` release-stores the write index after the slot write.
`tryPop` acquire-loads it before reading the slot. The full/empty check is
the acquire load in the other direction. `memory_order_seq_cst` is not
used. The proof is written against those two functions in
[DESIGN.md](docs/DESIGN.md#spsc-ring). A failed push frees the bytes and
counts an overflow. It does not call `stop()` on the socket from the
callback. The missing sequence is a gap, and the book is cleared.

### When the book is wrong

The book is live only after a snapshot that matches its own levels and is
not crossed. A locked book (`best bid >= best ask`) is crossed.

| Input | What happens |
|---|---|
| Sequence jumps, and the message is an update | Book cleared, one resubscribe, later updates ignored until a snapshot |
| Sequence jumps, and the message is a snapshot | Gap counted, snapshot installed, no extra resubscribe |
| Duplicate or older sequence | Not applied, book stays live |
| Malformed JSON, bad decimal, or levels that do not match the last write | Book cleared, resubscribe |
| Crossed snapshot or a crossed update | Book cleared, resubscribe |
| Disconnect | Sequence reset, book cleared. The next connection's first message is a new baseline |

`levelsMatch` requires that the last `new_quantity` for each price is the
quantity in the book, and that the number of positive levels equals
`bidLevels + askLevels`.

The offline tests that lock this down, all of which passed under gcc debug,
clang debug, ASan+UBSan, and TSan:

- `DroppedMessageResyncsAndSnapshotRestores`: snapshot at seq 1, update at
  2, update at 4. The book is empty, one resubscribe is requested, the
  update at 5 is ignored, the snapshot at 6 restores qty 1.50 / 2.00 and
  is not crossed.
- `DuplicateAndReorderDoNotChangeTheBook`: a repeated seq 2 and an older
  seq 1 leave the level at 1.25. Seq 3 then removes it.
- `MalformedAndDisconnectRecover`: `{` clears the book. A disconnect clears
  the sequence. A snapshot at seq 0 is applied.
- `CrossedUpdateClearsTheBook` and `CrossedSnapshotIsRejected`: the book
  does not stay crossed.
- `SnapshotThatJumpsSequenceIsTheRecovery`: a snapshot at seq 4 after a
  snapshot at seq 1 is applied, the gap is counted, and seq 5 applies.
- `ReplayHashAndGap`: a clean log replays to a digest. A log that skips a
  sequence does not.
- `SpscRing.StressPreservesOrder`: 200,000 integers, capacity 1024, one
  producer thread. TSan reported no race on that binary.

### Binary log

```
'LLF3' | u32le version 1
repeated: u32le nbytes | u64le recv_ns | payload
```

The book digest is SHA-256 of `B <price> <qty>\n` for each bid, then
`A <price> <qty>\n` for each ask, using the scaled integers. Timestamps are
not in the hash. Replay runs the bytes through `FeedParser` and
`FeedController`. It fails if any envelope asks for a resubscribe or is a
gap, a malformed frame, or a crossed book, or if the book is not live at
the end.

`fixtures/coinbase/btc-usd-level2.llf3` is a real BTC-USD capture from
2026-12-10, cut on a record boundary at 4,500,000 bytes. The file is
4,497,131 bytes and 44 records. The first record is the snapshot,
4,228,579 bytes. Replay reports 1 snapshot, 39 updates, 2 heartbeats, 0
gaps, and digest

```
9d2b82e203087cb19f91f6055f07f016c6e7cb42dc736726fabde1caefb0a969
```

A second replay produced the same digest. `FeedLog.RecordedCoinbaseFixtureReplays`
checks that hex, which is also `fixtures/coinbase/btc-usd-level2.sha256`.
CI replays this file. CI does not connect to Coinbase. The 900-second run
did not record. Writing the snapshot is a disk write on the book thread,
and that write would be inside the histogram.

### Wire-to-book

The clock is `CLOCK_MONOTONIC`. Wire time is the book-thread return from
`FeedController::onEnvelope` minus the timestamp taken at the start of the
copy out of the IX buffer. Queue time is dequeue minus the timestamp after
`memcpy`. Parse is the JSON parse. Apply is the controller. The three parts
do not add up to wire. The rest is the copy and the time until the push
succeeds. Snapshots are a separate histogram. Heartbeats are not book
updates. A percentile is the inclusive upper edge of an HDR bucket, the
same recorder as M2. p100 is the exact maximum.

One run, `--duration 900`, product `BTC-USD`, no `--record`. The process
wall clock was 2026-12-10T14:51:27Z to 2026-12-10T15:07:34Z. The binary was
Clang 18.1.3 `-O3 -DNDEBUG`. The machine is the same KVM guest as M2: Intel
Xeon family 6 model 207, 4 vCPU, KVM, L1d 48 KiB × 4, L1i 32 KiB × 4, L2
2 MiB × 4, L3 320 MiB, kernel 6.18.67+. Threads were not pinned. The main
thread printed the top of book. That print is not inside the histogram.

The path is public internet from this cloud VM to
`advanced-trade-ws.coinbase.com`, which resolved to `104.18.35.15`. A GET
of that host immediately before the run took 2.2 ms to DNS, 2.4 ms to TCP
connect, and 20.1 ms to finish TLS. Those times are the network. They are
not in the table. There is no kernel bypass and no colo. There is still no
PMU, so there is no cache-miss split and no flamegraph.

The run applied 15,838 updates and one snapshot. It counted 16,659 messages,
818 heartbeats, and 102 frames that were neither. `last_seq` was 16,658.
Message count equals `last_seq + 1`, which is what a counter that started at
0 and never skipped looks like. Gaps 0, resyncs 0, malformed 0, duplicates
0, reorders 0, crossed 0, disconnects 0, overflows 0, reconnects 0. The book
was live at the end: bid 47575.19, ask 47575.2, 11,338 bid levels, 27,050
ask levels. The largest frame was the snapshot, 4,265,456 bytes. Its
wire time was 21.6 ms (exact max 21,604,828 ns; the bucket upper edge
reported for that single sample is 21,626,879 ns).

| Stage | Samples | p50 | p99 | p99.9 | max |
|---|---:|---:|---:|---:|---:|
| Wire, updates | 15,838 | 19,583 ns | 76,799 ns | 142,335 ns | 20,231,242 ns |
| Queue | 15,838 | 995 ns | 8,447 ns | 43,519 ns | 20,214,124 ns |
| Parse | 15,838 | 8,767 ns | 31,999 ns | 49,407 ns | 91,243 ns |
| Apply | 15,838 | 9,023 ns | 39,423 ns | 59,647 ns | 109,940 ns |
| Wire, snapshot | 1 | 21,626,879 ns | 21,626,879 ns | 21,626,879 ns | 21,604,828 ns |

At the median, queue + parse + apply is 18.8 µs and wire is 19.6 µs. The
rest is the copy. The update maximum, 20.2 ms, is the queue: those frames
sat in the ring while the snapshot was parsed and inserted. p99 does not
include that stall. p99.9 on this guest is the noisy part, as it was in M2.
A percentile is a bucket upper edge and can sit above the exact maximum.
The snapshot row does.

![Wire-to-book CDF, 15,838 updates](docs/charts/m3-wire-cdf.svg)

![p50 and p99 by stage](docs/charts/m3-breakdown.svg)

CSV:
[`bench-results/m3-latency.csv`](bench-results/m3-latency.csv) and
[`bench-results/m3-latency.csv.cdf.csv`](bench-results/m3-latency.csv.cdf.csv).
`scripts/m3_measure.sh` repeats the capture. It needs the network and takes
fifteen minutes. CI does not run it.

## Results

Every number below was measured on this machine and is in
[`bench-results/`](bench-results/). Nothing here is projected, and nothing here
is the survey's Graviton 4 number wearing a different label.

### Hardware

KVM guest. Intel Xeon, family 6 model 207, 4 vCPUs at 2400 MHz, AVX2 and
AVX-512. L1d 48 KiB × 4, L1i 32 KiB × 4, L2 2 MiB × 4, L3 320 MiB. Kernel
6.18.67+. Compiler for every measurement: Clang 18.1.3, `-O3 -march=native`.
The flash1 harness pins the matcher to core 2 and the report drainer to core 3.
The open-loop tool pins itself to core 1 with `sched_setaffinity`. The box is
a shared cloud VM. Repeating a run moves the tail by microseconds and sometimes
moves a median by a few million messages per second. Treat the medians as the
result and the min/max as the noise.

`perf` cannot see this guest. `perf_event_open` of user-space hardware events
returns `ENOENT` (no PMU). Kernel-inclusive events return `EPERM`
(`perf_event_paranoid` is 2). `/usr/bin/perf` has no build for this kernel.
There is no cache-miss count, no branch-miss count, no IPC, and no flamegraph.
The cycle numbers are `rdtsc` around the whole service loop, bracketed by
`lfence`. `bench-results/perf_unavailable.txt` is that statement, written by
the same script that writes the CSVs.

### Conformance

Harness commit `424e4e5649652febb5b0c4c80859d74c4654131e`
(`flash1-dev/matching-engine-benchmark`, the tree these runs were built from).
Liquibook baseline pinned by that tree at `2427613b32f1667abae68a01df6af9ba8270f8e7`.

Seed 23, count 1,000,000 (1,996,097 messages). All five scenarios match the
published digest. Ten perf repetitions of each scenario, on both the 131,072-tick
window and the 2,000,000-tick window, were `PASS` and `VALID`.

| Scenario | Published SHA-256 |
|---|---|
| normal | `e9b2e3926854410b01a035aeb25dd05f1e597c233be8263de9eb49b6713d367e` |
| static | `9803843ee404fc29c9a0aa5614f8f0d5a58b5c44fcac9ef89067886fcaaa30d1` |
| swing-25 | `61a84be9469661bd039e00dbc9a7c011e70b6ace37aadfe60045ea083b05f4df` |
| swing-40 | `3cb0175e7982ff09ea220d1feaee3844cf9116a5ce455757879dea1d880b9b9f` |
| flash-crash | `cff8d3f94b709fc64a8b2058a6ca4fb6920364904796e46906895e362d2bb16b` |

Audit mode on `normal`, same count, against `liquibook_adapter.so`: hash `PASS`
on that digest, and 192/192 book-state probes pass. Audit mode reports
throughput as 0; that is the harness, not the book.

`engine_on_batch` is not exported. Modify is cancel-and-reinsert
(`OrderBook::replace`). Fill price is the maker's price.

The published pool is 10,000 seeds × 5 scenarios. That full pool was not run.
`validate_seeds.py --seeds 40 --sample-seed 23` drew 40 seeds and ran all five
scenarios: **200/200 cells `PASS` and `VALID`**, 4.3 minutes, 3 jobs. The seed
list and the per-cell hashes are in `bench-results/validate_seeds.txt` and
`bench-results/validate_seeds.json`. Reproduce with the command in the text
file. The claim is those 200 cells, the five canonical digests, and the normal
audit. It is not the other 9,960 seeds.

The 200-cell sample ran before `LEDGERLINE_FLASH1_TICKS` was added. That
override only changes the empty book's index width in `engine_init` /
`engine_prebuild`. The seed-23 hashes in the table below were re-checked on
the library after the override.

### Harness throughput

Seed 23, count 1,000,000, ten repetitions, one message at a time, including the
harness's SPSC report transport. Median of the ten, with the min and max of
those ten. Million messages per second.

| Scenario | 131,072-tick window | 2,000,000-tick window |
|---|---:|---:|
| static | 11.80 (10.11–14.04) | 10.52 (9.11–15.82) |
| normal | 8.43 (7.46–9.29) | 8.43 (7.77–10.51) |
| swing-25 | **7.76** (6.30–8.43) | 8.14 (6.75–9.19) |
| swing-40 | 8.00 (7.40–8.58) | 8.47 (7.71–8.93) |
| flash-crash | 7.90 (6.51–9.58) | **7.71** (7.02–10.37) |

The worst-case median is swing-25 at 7.76M on the tight window and flash-crash
at 7.71M on the wide one. Wide static ran from 9.11M to 15.82M in the same ten
reps. That spread is the guest, so the table does not support "the tight
window is faster". Both worst-case medians sit in the survey's 5–9M band, on
different hardware, so the comparison stops at "same order of magnitude".
Prebuild is outside the throughput clock. It cost about 6 ns/msg here, under
a tenth of the timed run, which is below the harness's warn threshold.
Rows are `bench-results/harness_throughput.csv`. The wide column is the same
library with `LEDGERLINE_FLASH1_TICKS=2000000` (centred on tick 33,504).

![Harness throughput, median of ten](docs/charts/harness_throughput.svg)

### Open-loop latency

`tools/open_loop.cpp` offers one message at a time. Intended send time is
`origin + i / rate`. Latency is completion minus that intended time. If the
loop is already late it still runs the message and counts it late. It does not
drop the message and it does not reset the schedule, which is the coordinated
omission those two shortcuts would hide. While early it spins on `_mm_pause`.

The mix is not the flash1 generator. It holds a 32-level book around tick
33,504: 45% passive GTC add of quantity 2, 8% one-lot IOC take, 37% cancel,
8% replace that steps one tick toward the mid and increases quantity, 2%
in-place size shrink. The book is prefilled with 4,096 orders. 500 messages
warm up and are not recorded. Each rate is 400,000 further messages, so the
percentiles are 399,500 samples.

The histogram stores exact nanoseconds below 256 ns. Above that, 128 buckets
per power-of-two magnitude. A reported percentile is the inclusive upper edge
of its bucket, so it does not understate. p100 is the exact maximum.

Tight window (256 ticks, which is the whole mix). Fast book, then the
`std::map` book on the same stream.

| Offered | p50 | p99 | p99.9 | p99.99 | max | late | achieved |
|---|---:|---:|---:|---:|---:|---:|---:|
| 0.5M | 82 ns | 231 ns | 3.09 µs | 14.0 µs | 49.7 µs | 0.15% | 0.50M |
| 2M | 74 ns | 162 ns | 5.41 µs | 15.6 µs | 24.5 µs | 0.33% | 2.00M |
| 6M | 73 ns | 144 ns | 6.24 µs | 10.4 µs | 11.3 µs | 1.24% | 6.00M |
| 8M | 72 ns | 2.78 µs | 13.3 µs | 22.3 µs | 22.7 µs | 12.3% | 8.00M |
| 12M | 112 ns | 118 µs | 126 µs | 127 µs | 127 µs | 93.2% | 12.0M |
| 16M | 3.49 ms | 7.41 ms | 7.47 ms | 7.50 ms | 7.47 ms | 100% | 12.3M |
| 24M | 7.77 ms | 15.7 ms | 15.8 ms | 15.8 ms | 15.8 ms | 100% | 12.3M |

`std::map` on the same driver, same samples:

| Offered | p50 | p99 | p99.9 | max | late | achieved |
|---|---:|---:|---:|---:|---:|---:|
| 0.5M | 97 ns | 194 ns | 2.69 µs | 51.5 µs | 0.14% | 0.50M |
| 2M | 91 ns | 184 ns | 27.4 µs | 179 µs | 0.44% | 2.00M |
| 6M | 90 ns | 779 ns | 11.7 µs | 20.7 µs | 5.0% | 6.00M |
| 8M | 92 ns | 19.2 µs | 35.3 µs | 43.1 µs | 40.4% | 8.00M |
| 12M | 3.24 ms | 6.36 ms | 6.36 ms | 6.35 ms | 100% | 10.1M |
| 16M | 7.57 ms | 14.9 ms | 14.9 ms | 14.9 ms | 100% | 10.0M |

Below about 6M offered, the fast book's p50 is 72–82 ns and its p99 is
144–231 ns. The map's p50 is 90–97 ns and its p99 is 184–204 ns through 4M,
then 779 ns at 6M. The fast book's p99 leaves the sub-microsecond band at 8M
offered (2.78 µs, 12% late). The map is already late on 40% of messages there,
and at 12M its p50 is milliseconds. The fast book still completes the 12M
offered run at 12.0M achieved, with p50 112 ns and p99 118 µs, and then
saturates: 16M and 24M offered both achieve 12.3M msgs/s, with every sample
late. The map saturates near 10.1M msgs/s.

p99.9 and above, at loads where p50 is still ~75 ns, are the guest. At 4M
offered the fast book's p99.9 is 70 µs; at 6M offered it is 6.2 µs. A quieter
machine would be required before that tail meant anything about the book.
The survey's published strong-book p99 band of 170–330 ns is a calibration
mark. This guest's open-loop p99 at 2M offered is 162 ns (fast) and 184 ns
(map), on a different mix, on a different machine. That is a measurement, not
a claim to have beaten the survey.

![Open-loop p99 against offered load](docs/charts/latency_vs_load.svg)

![Latency CDF, tight window](docs/charts/latency_cdf.svg)

![Percentiles at 2M offered, tight window](docs/charts/latency_percentiles.svg)

The wide-index open-loop rows are in the same CSV. At 2M offered the fast
book's wide-window p50 is 73 ns and its p99 is 152 ns, against 74 ns and
162 ns on the tight window. The map has no dense index, and its wide and tight
rows match to a few nanoseconds. The 2,000,000-tick index does not move this
32-level working set. Untouched index pages stay cold, and even the harness
flash-crash span (about 38k ticks, 152 KB of index per side) fits in the 2 MiB
L2.

### Fast book against `std::map`

Same mix, 2,500,000 messages, no per-message clock. `rdtsc` around the loop,
core 1. `bench-results/service_*.csv`. The p50 column of a `service` row is
this mean, because the loop has no histogram. `cycles_per_op` is the rdtsc
delta divided by the message count.

| Book | Window | Mean | Cycles / message |
|---|---|---:|---:|
| fast | 256 ticks | 33 ns | 80.2 |
| fast | 2,000,000 ticks | 34 ns | 83.4 |
| map | 256 ticks | 49 ns | 118.0 |
| map | 2,000,000 ticks | 49 ns | 118.9 |

A previous pass of the same binary, same length, printed 32 ns / 77.6 cycles
(fast, tight) and 39 ns / 93.6 cycles (fast, wide). The wide-minus-tight gap
moved by about 5 ns between the two passes. A few-nanosecond index effect is
not resolved on this guest. The fast-versus-map gap is: 33–34 ns against
49 ns on this pass, and 32 ns against 53 ns on the previous one. About 15–20 ns,
about 40 cycles, on this mix.

A separate pass recorded a per-message histogram, which includes two
`clock_gettime` calls per message, so it is an upper bound and the same
overhead on both books (`bench-results/service_clocked_*.csv`, 2,500,000
samples). Fast tight p50 51 ns, p99 141 ns, max 23.5 µs. Map tight p50 71 ns,
p99 178 ns, max 41.2 µs. Same ~20 ns median gap. Not the service time.

There is no cache-miss or branch-miss explanation, because those counters do
not exist here. The structural difference is the one in
[DESIGN.md](docs/DESIGN.md): the fast book is an index plus an intrusive FIFO,
the reference book is `std::map` plus `std::list` and allocates as it goes.

### Closed-loop microbenchmark

Google Benchmark, one thread, not pinned, same compiler and the same guest.
These three rows were measured in M1. The book hot path has not changed since.
Each iteration `DoNotOptimize`s `liveOrders()`. This is a hot 64-tick band,
not the harness and not the open-loop mix.

| Benchmark | One iteration | CPU time | Items/s | Iterations |
|---|---|---:|---:|---:|
| `BM_AddCancel` | GTC bid, then cancel | 22.5 ns | 88.9M | 31,142,763 |
| `BM_RefAddCancel` | the same, on `ReferenceBook` | 39.3 ns | 50.9M | 17,805,610 |
| `BM_CrossOne` | one-lot take, then a new ask | 27.7 ns | 72.3M | 25,558,607 |

Items/s counts both calls of the add/cancel pair. 88.9M is not a throughput
claim. The open-loop cliff at 12.3M msgs/s is what this loop cannot see.

### Methodology

`scripts/m2_measure.sh` rebuilds the release binaries, reruns the open-loop
sweep, reruns the rdtsc service loops, writes `bench-results/perf_unavailable.txt`
when the PMU is missing, and redraws `docs/charts/`. With `HARNESS_DIR` set to
a checkout of the harness it also runs ten repetitions of each scenario on both
windows (`LEDGERLINE_FLASH1_TICKS=2000000` for the wide one) and the normal
audit. `SEEDS=N` adds an N-seed `validate_seeds.py` sample. The harness is not
vendored.

### What M3 measured, and what it did not

Not a faster book. The open-loop cliff and the harness transport are already
visible, and exporting `engine_on_batch` would measure a different question.
The 33 ns mean is the book alone. The live feed's clock is different: it
starts when this process copies a websocket message, not at an
intended-send time, and not at the exchange. That number is in
[Live feed](#live-feed). It is not a strategy result. The strategy replay
is [Backtest](#backtest), and on this sample it loses money after fees.

## Backtest

`ledgerline-backtest` replays an `.llf3` log through the same parser and
book as the feed. Same bytes, same fills, same SHA-256. The digest is
integers only: the signal name, the delay, the clip, the depth, the
thresholds, the fee rates, the window, every fill, and the pnl, fees,
ending base, turnover, closes, wins, and gaps. The per-second mean and
standard deviation are printed for the report and are not in the digest.

```sh
./build/clang-release/tools/ledgerline-backtest \
  --replay fixtures/coinbase/btc-usd-180s.llf3 \
  --product BTC-USD --latency-ns 10000000 --qty 0.0001 --levels 1 \
  --csv bench-results/m4-latency-sweep.csv --logistic
```

`scripts/m4_measure.sh` rebuilds that binary and reruns the command. It
does not open a socket. CI replays the committed logs and checks the
digest files next to them.

This is a research backtest of a public level2 recording. It is not
evidence of a profitable strategy. The strategy lost money after fees on
both logs. That is the result.

### What was replayed

The long file is `fixtures/coinbase/btc-usd-180s.llf3`, 10,318,527 bytes,
SHA-256 `5485c27d67d429a753027c661322edb437c67f47449d3b2202b05c34e156a36b`.
It was recorded on 2026-12-10 from 19:56:49Z, with the M3 release
`ledgerline-feed --product BTC-USD --duration 180 --record ... --max-record-bytes 20000000`.
The feed ended `live=1`, bid 47449.99, ask 47450, 3,459 messages, 3,277
level2, 180 heartbeats, 1 snapshot, 3,276 updates, 0 gaps, 0 crossed, 0
disconnects, last sequence 3458. The receive-time span is 179.800143716
seconds. The other file is the M3 fixture, 44 records over 1.802147455
seconds. Neither file is a day of trading.

The account is spot. It starts with 0.0001 BTC and enough quote for two
clips at the ask. It cannot sell a second clip, and a buy that does not
fit is killed. There is no borrow. The signal is top-of-book imbalance.
At or above the taker threshold it crosses. Between the maker and taker
thresholds it joins the touch. One order at a time. A cancel takes the
same delay as a new order, and the replacement waits for the cancel.

Fees are the US spot Intro tier on Coinbase Advanced, maker 0.50% and
taker 0.90%, from the schedule dated 16 September 2026
([table](https://www.coinbase.com/advanced-vip),
[post](https://www.coinbase.com/blog/were-lowering-fees-for-many-active-traders-on-coinbase-advanced)).
Maker and taker are defined
[here](https://help.coinbase.com/en/coinbase/trading-and-funding/advanced-trade/advanced-trade-fees).
The charge is `ceil(notional * bps / 10000)` quote atoms, so the drag is
not rounded away. BTC-USD is not a stablecoin pair, and this account has
no volume. The queue rule, the delay, and the train split are in
[DESIGN.md](docs/DESIGN.md#backtest). The short version: a resting order
fills only after it is active and the touch trades strictly through its
price. A size cut while that price is still the touch is not a fill.
There is no trade tape, so a through can be cancels, and the fill is the
whole clip. Both of those lean optimistic. The timing rule leans the
other way.

The split is the midpoint of the first and last live receive time. The
tuner stops before that record is applied. The grid is 50, 100, 200, 400,
600 thousandths, the maker threshold is half, and a tie keeps the smaller
one. The held-out run is a new account. The headline delay is 10 ms,
picked before the sweep as a round number between the 2.4 ms TCP connect
and the 20 ms TLS handshake from the M3 note. It is not the 20 µs
wire-to-book median, and it was not chosen because it made money.

The published run is Clang 18.1.3 `-O3 -DNDEBUG`, which is the
`clang-release` preset. It is not `-march=native`. That flag is on the M2
numbers and not on this one.

### Held-out result, 10 ms

The tuner saw only the first 89.900071858 seconds. Every threshold lost
money there. The least bad was 600, so that is the one that was frozen.

| Take threshold | Train pnl |
|---:|---:|
| 0.050 | −5.92026134 |
| 0.100 | −5.92026134 |
| 0.200 | −5.15165300 |
| 0.400 | −4.47012971 |
| 0.600 | **−3.32278093** |

Quote units are USD. The atoms are in `bench-results/m4-run.txt`.

Out of sample, the next 89.900071858 seconds, 1,707 records, threshold
0.600 / 0.300, delay 10 ms:

| | |
|---|---:|
| PnL | **−3.94486025** |
| Fees | 3.95143575 |
| PnL with fees added back | +0.00657550 |
| Turnover | 441.156499 |
| Fills | 93 (1 maker, 92 taker) |
| Closes that reduced inventory | 46 |
| Of those, profitable after fees | 0 |
| Ending base | 0 |
| Ending mid | 47449.995 |
| Gaps | 0 |

Adding the fees back is exact: −394,486,025 + 395,143,575 = 657,550 atoms.
The book was flat to well under a cent before fees, and the fees were the
loss. A round trip that crosses twice pays 180 bps at this tier. The touch
on this capture was one cent, about 0.2 bps. Zero winning closes is what
that fee does to this signal. It is not a sign that the next sample would
be different. It is a sign that this signal, on this sample, did not clear
0.90%.

The per-second mark-to-market changes, 89 of them, had mean −4.33671e6
atoms and sample standard deviation 5.97979e6. The ratio is −0.725 and the
t-stat is −6.84. That is not an annualized Sharpe. It is a minute and a
half of fee bleed, and it is not in the digest.

Digest, held-out, 10 ms:
`f515c52a36205467b4de73014796355fc8609d4b58b02f0c04bd39755975640e`

### Latency

Median time between live records on this capture is 49.883276 ms. A
simulated delay of 20 µs, 1 ms, or 10 ms all land on the same next record,
so those three rows match. The sample cannot resolve them. Zero delay
fills on the decision record and is 196,018 atoms (−$0.00196018) less bad.
At 100 ms and at 1 s the strategy trades less and therefore pays less.
It does not start making money. The pre-fee residual stays under a cent
at every row. The chart is the held-out pnl. The dark bar is the
pre-specified 10 ms row. Nothing in the sweep was used to pick it.

![Held-out PnL against simulated latency](docs/charts/m4-latency-sweep.svg)

| One-way delay | PnL | Fills | Fees |
|---|---:|---:|---:|
| 0 | −3.94290007 | 93 | 3.95143157 |
| 20 µs | −3.94486025 | 93 | 3.95143575 |
| 1 ms | −3.94486025 | 93 | 3.95143575 |
| 10 ms | **−3.94486025** | 93 | 3.95143575 |
| 100 ms | −3.43387996 | 81 | 3.43914846 |
| 1 s | −1.74951781 | 41 | 1.75041331 |

### The short fixture

Same rule on `fixtures/coinbase/btc-usd-level2.llf3`. The held-out half is
0.901067728 seconds, 20 records. Threshold 0.600 again, because the train
half also lost money at every grid point and 600 lost the least
(−$0.04263492). Held-out pnl **−$0.21444459**, fees $0.21598809, five
taker fills, two closes, no wins, ending flat. Digest
`1ff251ccec0541735e16bfae0b6962ba94eabe47b90813ee9e3e18adfc88f875`.
One second of delay is longer than that half, so the 1 s row is zero
fills and zero pnl. There is one per-second sample, so there is no
Sharpe-like number.

### Logistic comparison

A logistic regression on imbalance and spread, fit only on the train half
of the long file, was worse out of sample: **−$5.07521380**, fees
$5.08043030, turnover $564.492196, 119 taker fills, 59 closes, no wins.
The horizon is 20 records, the step count is 400, the learning rate is
0.05, and the probability cuts are 0.55 / 0.45 and 0.52 / 0.48. None of
those were searched. The fit is `double`, so this figure is the Clang
`-O3` binary above and is not the locked digest. A different compiler can
move the weights. Inference is in the C++ binary. Python draws the chart
and does not run at replay time.

## Gateway

`ledgerline-gateway` listens for submit, cancel, modify, a book snapshot,
and one market-data stream. Prices are integer ticks. The default book is
`minPrice` 0, 100,000 ticks, 65,536 orders, order ids up to 2,000,000.
The load generator sends a GTC buy at tick 100 for quantity 1, then cancels
it, one pair at a time.

The measurement is Clang 18.1.3 `-O3 -DNDEBUG`, not `-march=native`,
`CLOCK_MONOTONIC`, on the same guest as the other rows. `sched_setaffinity`
succeeded: ingress on cpu 0, the engine on cpu 1, the client on cpu 2.
The gRPC threads were not pinned. Warmup was 2,000 pairs on order id 1.
The timed run is 100,000 pairs, ids 1001 through 101000, zero failures,
one RPC in flight. Elapsed 101.715095571 s, which is 1,966.28 rpc/s over
the submits and the cancels together. The average RPC is therefore about
509 µs even though the median is 39 µs. The tail is the difference.
Percentiles are bucket upper edges of the same histogram the open-loop
table uses, so they do not understate a sample.

| Call | Samples | p50 | p99 | p99.9 | Max |
|---|---:|---:|---:|---:|---:|
| Submit | 100,000 | 38,911 ns | 3,833,855 ns | 3,964,927 ns | 6,597,354 ns |
| Cancel | 100,000 | 38,911 ns | 3,833,855 ns | 3,964,927 ns | 6,810,824 ns |

That table is not the open-loop book. The 74 ns figure does not include
protobuf, the inbox, the ring, or the reply. FIX 4.2 is not implemented.

## Fee break-even

The log is `fixtures/coinbase/btc-usd-long.llf3`, 89,998,683 bytes,
SHA-256 `54cb2a87d7f52ba399ac1a5362b6fbeb881bd935dd8672006b50df73bd12e946`.
Recording started 2026-12-10T21:07:22Z. The writer stopped at a
90,000,000-byte cap so the file would stay under the 100MB GitHub limit.
The committed bytes span 1,678.799826 seconds of receive time, 27.98
minutes, from one connection. Replay reports `ok=1 live=1 gaps=0`,
one snapshot, 32,125 updates, 1,679 heartbeats, book digest
`fbbff713f8a7e0eb6b2fd37b38aa3b1cf42fcb0a2fdda2d6e34ac65a3c98d065`.
Sequence numbers run 0 through 33,806 with no hole. Median gap between
live records is 49.681377 ms. A first attempt the same day, with no
websocket ping, stopped receiving at 1,176.257633 seconds while the TCP
session was still established and the receive queue was empty. That file
is not in the tree. This one sends a websocket ping every 15 seconds.

The threshold is chosen once, on the train half, at the Intro tier
(50 bp maker, 90 bp taker). Every grid point lost money. 0.200 / 0.100
lost the least, −$9.45530433, so that pair is frozen. It is not refit
per fee and it is not refit on the held-out half. The held-out window is
the second 839.399913 seconds, 16,887 live records, latency 10 ms, clip
0.0001 BTC. The account rules are the ones in the backtest section.

Held-out at Intro: pnl **−$9.45280600**, fees $9.43872850, turnover
$1,052.943486, 223 fills (2 maker, 221 taker), 111 closes, 0 wins, flat
at the end, mid 47478.575. Digest
`720be8793195a5f868ca388c40cfe029f46425301b6c0ce24ea10d7f046e3b6f`
in `fixtures/coinbase/btc-usd-long.backtest.sha256`. Adding the fees back
to the pnl leaves −$0.01407750, so this fill set loses a little before
fees as well.

The sweep charges parts per million because 0.0250% and 0.0225% are not
an integer number of basis points. 0.5000% is 5,000 ppm. 1 bp is 100 ppm.
The fee is `ceil(notional * ppm / 1,000,000)`. For the Intro row that
matches the basis-point fee, and the pnl matches the digest run above.
The digest bytes differ because the ppm run records `maker_ppm` and
`taker_ppm`. A buy that does not fit cash plus fee is killed, so cheaper
tiers get more fills. The rows are re-simulated. They are not scaled off
the Intro result.

Rates are the spot columns on
[coinbase.com/advanced-vip](https://www.coinbase.com/advanced-vip), fetched 2026-12-10.
The Intro row matches the US entry rate in the 16 September 2026 post,
[We're lowering fees for many active traders](https://www.coinbase.com/blog/were-lowering-fees-for-many-active-traders-on-coinbase-advanced):
US 0.50% maker and 0.90% taker. The page says rates vary by market and
that Advanced tiers start at $10,000 of volume. The VIP page's table is
not labeled as a US-only schedule, so this sweep treats it as the spot
schedule that was published there. The zero row is not a published tier.

| Tier | Maker | Taker | Held-out pnl | Fees | Fills |
|---|---:|---:|---:|---:|---:|
| Intro | 0.5000% | 0.9000% | −9.45280600 | 9.43872850 | 223 |
| Advanced 1 | 0.3500% | 0.7500% | −9.49661982 | 9.48794732 | 269 |
| Advanced 2 | 0.1500% | 0.3000% | −9.43861758 | 9.46909508 | 669 |
| Advanced 3 | 0.1000% | 0.1500% | −7.15184146 | 7.21175446 | 1,018 |
| VIP 1 | 0.0600% | 0.1000% | −5.42628420 | 5.50733220 | 1,166 |
| VIP 2 | 0.0400% | 0.0600% | −3.55411019 | 3.64404069 | 1,285 |
| VIP 3 | 0.0100% | 0.0500% | −2.94235416 | 3.03228466 | 1,285 |
| VIP 4 | 0 | 0.0400% | −2.33438448 | 2.42431498 | 1,285 |
| VIP 5 | 0 | 0.0300% | −1.72830776 | 1.81823826 | 1,285 |
| VIP 6 | 0 | 0.0250% | −1.42526853 | 1.51519903 | 1,285 |
| VIP 7 | 0 | 0.0225% | −1.27374958 | 1.36368008 | 1,285 |
| VIP 8 | 0 | 0.0200% | −1.12223006 | 1.21216056 | 1,285 |
| Zero, not a tier | 0 | 0 | +0.08993050 | 0 | 1,285 |

From VIP 2 through zero the fill count, the close count (642), and the
turnover ($6,079.700101) do not move. Wins go from 1 at VIP 2 to 9 at
VIP 8 to 218 at zero, which is the fee deciding whether a close counts
as a win. The pnl is still negative at VIP 8. It turns positive only at
zero fees, by $0.08993050. No published tier in this table breaks even.
The sign change is between VIP 8 and a fee of zero. There is no
interpolated rate.

### v2, held-out profile

The M2 table above is unchanged. The headline below is a later run on the
same guest and the same harness commit. The Clang profile was trained on
five published seeds (`116116`, `1103584`, `1295991`, `1394335`, `1491242`),
all five scenarios, and on nothing else. Those seeds are listed in
`bench-results/v2-pgo-seeds.txt`. Scoring is seed 23 plus four other
published seeds that were not in the training list (`1583889`, `1608599`,
`2139141`, `2186144`). Count 1,000,000. Ten repetitions. Engines rotated
inside each repetition. Worst case for a seed is the lowest scenario median.
The number in the chart is the median of those five worst cases, and the
bar label is the min and max across the five seeds.

The engines in the table are `PASS` and `VALID` on every cell. The harness
pinned the matcher to core 2 and the drainer to core 3. Rows are
`bench-results/v2-heldout.csv`.

| Seed | PGO | no PGO | v1 | map | lcv3 | PGO/map | no PGO/map | PGO/lcv3 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 23 | 14.48 | 9.65 | 8.18 | 6.59 | 10.75 | 2.20 | 1.46 | 1.35 |
| 1583889 | 15.13 | 8.91 | 8.64 | 5.55 | 7.94 | 2.73 | 1.61 | 1.91 |
| 1608599 | 14.32 | 9.54 | 8.64 | 7.25 | 13.30 | 1.98 | 1.32 | 1.08 |
| 2139141 | 14.72 | 9.38 | 8.34 | 7.09 | 13.10 | 2.08 | 1.32 | 1.12 |
| 2186144 | 13.93 | 9.84 | 8.63 | 5.54 | 8.02 | 2.52 | 1.78 | 1.74 |
| median | **14.48** | 9.54 | 8.63 | 6.59 | 10.75 | 2.20 | 1.45 | 1.35 |
| min–max | 13.93–15.13 | 8.91–9.84 | 8.18–8.64 | 5.54–7.25 | 7.94–13.30 | | | |

PGO over the map book is 14.48 / 6.59 = **2.20×**. The packed book without
PGO is 9.54 / 6.59 = **1.45×**. Both are short of 3×. PGO over lcv3 is
14.48 / 10.75 = **1.35×**. PGO's worst case is higher than lcv3's on every
scoring seed. The closest seed is 1608599, 14.32 against 13.30. Kautenja's
median worst case is 5.92 (5.42–6.92) and CppTrader's is 5.42 (4.08–5.70).

geseq/cpp-orderbook is not in the table. On 48 of its cells the report hash
matched and the threads were pinned, and the harness still marked the cell
`INVALID` because the excluded probe fraction was above 0.25. A cell that
is not `VALID` is not a throughput result.

Footnote, not the headline: an earlier profile was trained on seed 23,
including the five scenarios it was then scored on, five repetitions, engines
interleaved. That run's PGO worst case was 14.23M and the map book was 6.50M
(2.19×). `bench-results/v2-h2h.csv` is that run. The held-out profile, scored
on seed 23 with ten repetitions, is the 14.48 row above.

The published Graviton 4 worst-case figures (FlashOne 103.39, lcv3 9.25,
e820 8.19, geseq/cpp-orderbook 7.94, melin 7.86, CppTrader 7.26, raymondshe
7.20, llc993 7.14, Kautenja 6.88, ndfex 6.825) are a different machine. They
are not in this ranking.

Adapters that built, at the harness `SNAPSHOTS.md` pins: lcv3
`f956a091`, cpp-orderbook `81e5a29`, CppTrader `731ea646` (this guest needed
`libfmt-dev`), Kautenja `88416a12`. Skipped: FlashOne (no public adapter),
e820, melin, raymondshe, and ndfex (no adapter in `additional_references`),
llc993 (rustc 1.83.0 rejected `time-macros` 0.2.30, which wants Cargo
edition 2024).

Service loop, tight window, 2,500,000 messages, seed 23, core 1, 107,825
live orders at the end. No per-message clock. `rdtsc` around the loop.

| Book | Mean | Cycles/op |
|---|---:|---:|
| v1 | 33 ns | 80 |
| v2, packed node | 28 ns | 68 |
| v2, PGO | 22 ns | 54 |
| `std::map` | 45 ns | 110 |

The 22 ns row is a profile trained on one service pass of this same seed-23
mix, then measured on it. It is not the held-out harness profile. The packed
node with no PGO is 45 / 28 = **1.61×** the map book on this loop.

Open loop, same tool, 399,500 samples after a 500-message warmup, core 1.
At 2,000,000 offered. The PGO row used the same seed-23-trained service
profile as the 22 ns mean.

| Book | p50 | p99 | p99.9 | max |
|---|---:|---:|---:|---:|
| v2 | 68 ns | 113 ns | 9,279 ns | 151,716 ns |
| v2 PGO | 66 ns | 108 ns | 2,527 ns | 17,279 ns |
| v1 | 72 ns | 211 ns | 3,983 ns | 26,884 ns |
| map | 90 ns | 178 ns | 239,615 ns | 370,568 ns |

p99.9 on this guest moves from one rate to the next. The v2 row at 500,000
offered is 1,655 ns, and at 4,000,000 offered it is 3,663 ns. The table is
the 2,000,000 row, not a picked percentile. Histogram edges are the M2
buckets, so a percentile can sit above a sample. v2 and the PGO binary still
matched 12,000,000 offered (p50 stayed under 80 ns) and missed 16,000,000.
The map book's p50 broke at 12,000,000. Curves are
`bench-results/v2-open-*.csv`.

Audit of the PGO library, `normal`, seed 23, count 1,000,000, against
`liquibook_adapter.so`: hash `PASS`, 192/192 state checks, verdict `VALID`.
`validate_seeds.py --seeds 10 --sample-seed 23 --jobs 1` drew 10 published
seeds and ran all five scenarios: **50/50 `PASS`**, 3.0 minutes. The seed
list is in `bench-results/v2-validate_seeds.txt`. The claim is those 50
cells, the five seed-23 digests, and the normal audit.

`perf stat` hardware events (`cycles`, `instructions`, `cache-references`,
`cache-misses`) are `<not supported>` on this guest. There is no IPC and no
cache-miss count. The flamegraphs are `cpu-clock:u` at 997 Hz from
`/usr/lib/linux-tools/6.8.0-155-generic/perf` (the `/usr/bin/perf` wrapper
refuses kernel 6.18). Call graphs needed `perf_event_paranoid` at 1; it was
2 when the run started. 739 samples before (v1 `OrderBook::cancel` is the
hottest leaf) and 566 after (PGO inlines the book into `applyMix`). Software
samples, not a PMU.

The id table is a direct `uint32` slot per id. Ids are dense and capped at
16,000,000, so the hot path does not probe an open-address map. Orders are
32 bytes, linked by pool index. Price is `minPrice + tick`. Construction
allocates; add, cancel, modify, and replace do not. The level2 parser was
left on simdjson. A faster parser was not measured, so the M3 wire-to-book
figures stand.

![cpu-clock samples, v1 service loop](docs/charts/v2-flamegraph-before.svg)

![cpu-clock samples, v2 PGO service loop](docs/charts/v2-flamegraph-after.svg)

## Roadmap

| | What | Status |
|---|---|---|
| M1 | Book, reference book, differential fuzz, replay, CI, harness adapter | this tree |
| M2 | Harness conformance for the runs in Results, open-loop p50/p99/p99.9, fast vs `std::map`, charts | this tree |
| M3 | Coinbase Advanced Trade level2, gap resync, L2 book, SPSC ring ([DESIGN.md](docs/DESIGN.md#spsc-ring)), binary log, wire-to-book on one 900-second BTC-USD run | this tree |
| M4 | Deterministic replay of the level2 log into an imbalance backtest, with Intro-tier fees, a delay, and a last-in-queue fill rule. The logistic comparison is in the same section and lost more | this tree |
| M5 | gRPC gateway, measured localhost round trip, Docker image, 1,678.8 s BTC-USD log, fee sweep through the published spot tiers. FIX 4.2 was not built | this tree |
| v2 | 32-byte orders. Held-out PGO profile: median worst case 14.48M across 5 scoring seeds, 2.20× the map book (6.59M), ahead of lcv3 (10.75M) on all 5 seeds. Short of 3× | this tree |

## Limitations

- One symbol, one thread, no accounts, no self-trade prevention.
- No stops, icebergs, discretion, auctions, or expiry.
- The price window and the max order id are fixed at construction. Outside
  them the book rejects. It does not grow on the hot path.
- A GTC is rejected when the pool is empty even if the order would have fully
  filled. Market orders never rest, including market+GTC.
- `replace` and `modify` disagree on a same-price size decrease, on purpose.
- Conservation treats a replace as a pull of the old size plus an admit of the
  new one.
- Quantity sums are not checked for `uint64` overflow.
- Conformance is the five seed-23 digests, the normal 192-probe audit, and
  whatever `validate_seeds` sample is in `bench-results/`. It is not the full
  published pool, and it is not a claim about seeds that were not run.
- The harness throughput includes that harness's report transport. The
  open-loop numbers are a different mix and do not include it. The 33 ns
  service mean is the book alone, with no per-message clock.
- p99.9 and the maximum, at offered rates where p50 is still tens of
  nanoseconds, move around between runs. That is the KVM guest. p50 and p99
  below 6M offered are the stable part.
- The 2,000,000-tick index versus the 131,072-tick index did not produce a
  stable latency difference on this machine. A tighter window was tried. The
  before and after are the two columns in the harness table and the two fast
  rows in the service table.
- No PMU, so no cache-miss, branch-miss, or IPC breakdown, and no flamegraph.
  Cycles are `rdtsc`.
- These numbers are not comparable to the survey's Graviton 4 table beyond
  the order of magnitude already stated.
- The feed is one product, public market data, no accounts, and no orders.
- Wire-to-book starts inside this process, after the kernel has delivered a
  message IX has already assembled. It is not a colo figure and it is not
  a trading result.
- The two Coinbase rate-limit pages do not agree, and the sequence-number
  prose does not agree with the AsyncAPI schema. The code follows the
  schema and the tighter send spacing. Both pages are linked above.
- The committed capture is a short prefix of one connection, not the
  900-second run. A log that contains a gap does not replay as success.
- p99.9 and the maximum on this KVM guest move around. The feed histogram
  uses the same bucket edges as the M2 recorder, so a percentile can sit
  above the exact maximum.
- The backtest is one 179.8-second BTC-USD recording and the shorter M3
  fixture. Both held-out runs lost money after the Intro taker fee. That
  is not a claim about any other day, product, or fee tier.
- There is no trade tape. A resting fill requires the touch to trade
  through the limit, and the fill is the whole clip. A through can be
  cancels. Size cuts at the touch are not fills.
- The account is spot, one clip of base plus cash for two clips at the
  ask. It cannot naked short. One order is in flight.
- Delays shorter than the median record gap (49.9 ms on the long file)
  land on the same next record. The flat part of the latency chart is
  that fact.
- The logistic number is `double` gradient descent in the Clang `-O3`
  binary. It is not the locked digest. It was not refit on the 28-minute log.
- No PMU. The guest is KVM. `sched_setaffinity` succeeded for the gateway
  ingress, engine, and load client, and the vCPUs are still not pinned to
  host cores.
- The gateway numbers are one sequential run of 100,000 submit/cancel
  pairs. p50 is 39 µs and p99 is 3.8 ms on that run. They are not the
  open-loop book, and they are not a colocated trading round trip.
- The public Coinbase socket is not colocated. A receive-only connection
  went silent at 19.6 minutes. The committed log is the later run, with a
  15-second websocket ping, cut at 90,000,000 bytes (1,678.8 s, 0 gaps).
- The held-out imbalance book loses money at every published spot tier in
  the table above, including VIP 8. It makes $0.08993050 at zero fees.
  That is one afternoon of BTC-USD, one frozen threshold, one clip.
- FIX 4.2 is not in the tree.
- The v2 harness table is this x86_64 guest. The Graviton 4 figures in the
  survey stay on that machine. Eight engines ran here. FlashOne, e820, melin,
  raymondshe, ndfex, and llc993 did not, for the reasons in the v2 section.
  That is not a rank among the 162.
- The v2 headline is the held-out profile: median worst case 14.48M
  (13.93–15.13) across five scoring seeds, 2.20× the map book at 6.59M and
  1.35× lcv3 at 10.75M. It is ahead of lcv3 on each of those seeds. The
  target was 3×. The 14.23M figure is an earlier profile trained on seed 23
  and scored on seed 23. The 22 ns service figure was trained on the mix it
  measured.
- v2 has no PMU counts. The flamegraphs are software `cpu-clock` samples.
- Order-id lookup is a direct slot table. An open-address map was not built.
- The level2 JSON parser was not replaced. Wire-to-book is still the M3 run.
- v1 in the held-out session has a median worst case of 8.63M across the
  five scoring seeds. The M2 table's 7.76M is the earlier ten-rep seed-23
  run. An intermediate five-rep seed-23 session measured v1 at 8.96M. All
  three are in the tree.

## License

The engine is the author's. `adapters/flash1/matching_engine_api.h` is vendored
from the matching-engine benchmark under its MIT license (Copyright 2026 Flash
One Technologies LLC). The header's notice is in the file.

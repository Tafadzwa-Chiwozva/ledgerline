# Ledgerline

A C++20 limit order book and matching engine. One symbol, one thread, price-time
priority, fixed-point prices, and a hot path that does not allocate. M1 is the
book and the evidence that it is the book you think it is. M2 is the measurement:
the flash1 harness, an open-loop latency sweep, and the same driver on the
`std::map` book. A live Coinbase feed, a backtester, and a gateway are not in
this tree.

This is a portfolio project. The interesting part is not that an order book can
match a buy and a sell. It is that most public ones do not match each other.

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
What this tree actually measured is in [Results](#results).

## Layout

```
include/ledgerline/    book, reference book, replay, SHA-256
src/replay.cpp         text and binary order files
adapters/flash1/       C ABI for the survey harness
tests/                 unit, differential, allocation, adapter
fuzz/                  libFuzzer over the same differential check
bench/                 closed-loop Google Benchmark (not the latency claim)
tools/ledgerline-replay
tools/open_loop.cpp    open-loop latency and the rdtsc service loop
scripts/m2_measure.sh  rebuilds the numbers, CSVs, and charts
bench-results/         the CSVs those charts were drawn from
docs/charts/           SVG: latency vs load, CDF, percentiles, harness bars
docs/DESIGN.md
```

## Architecture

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

C++20. CMake presets. Warnings are errors. Dependencies are fetched: GoogleTest
for tests, Google Benchmark for `bench/`. No other libraries.

```sh
cmake --preset clang-release
cmake --build --preset clang-release
ctest --preset clang-release
```

Other presets: `gcc-debug`, `clang-debug`, `asan`, `ubsan`, `fuzz`. The fuzz
preset needs Clang. A short run:

```sh
cmake --preset fuzz -DLEDGERLINE_BUILD_TESTS=OFF -DLEDGERLINE_BUILD_BENCH=OFF
cmake --build --preset fuzz --target ledgerline_fuzz
./build/fuzz/fuzz/ledgerline_fuzz -runs=10000 -max_len=256
```

CI (`.github/workflows/ci.yml`) builds with gcc and clang, runs the tests,
runs ASan+UBSan, runs those 10,000 fuzz inputs, and builds the release bench.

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

### What M3 should do

Not a faster book. The open-loop cliff and the harness transport are already
visible, and exporting `engine_on_batch` would measure a different question.
M3 is the live path: Coinbase Advanced Trade level 2, with sequence-gap
detection and snapshot resync; the lock-free SPSC from the network thread to
the book thread, with the memory-order argument written against the code
rather than the sketch in DESIGN.md; a binary event log; and wire-to-book
latency on the same intended-send-time definition. The 33 ns mean is the book
alone. It is not a wire-to-book number.

## Roadmap

| | What | Status |
|---|---|---|
| M1 | Book, reference book, differential fuzz, replay, CI, harness adapter | this tree |
| M2 | Harness conformance for the runs in Results, open-loop p50/p99/p99.9, fast vs `std::map`, charts | this tree |
| M3 | Coinbase Advanced Trade WebSocket level2: sequence gaps, snapshot resync, book validation. Lock-free SPSC from the network thread to the book thread, with the memory-order argument in [DESIGN.md](docs/DESIGN.md#m3-the-spsc-argument-this-file-does-not-yet-prove). Binary event log. Wire-to-book latency | not started |
| M4 | Deterministic replay of that log, backtest of an order-book-imbalance strategy with fees and a latency model. A small in-process ML signal is the stretch and the first thing to cut | not started |
| M5 | gRPC order gateway, Docker, charts in this README. A FIX 4.2 subset is the stretch | not started |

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

## License

The engine is the author's. `adapters/flash1/matching_engine_api.h` is vendored
from the matching-engine benchmark under its MIT license (Copyright 2026 Flash
One Technologies LLC). The header's notice is in the file.

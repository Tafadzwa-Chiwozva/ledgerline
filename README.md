# Ledgerline

A C++20 limit order book and matching engine. One symbol, one thread, price-time
priority, fixed-point prices, and a hot path that does not allocate. M1 is the
book and the evidence that it is the book you think it is. Later milestones add
a latency harness, a live Coinbase feed, a backtester, and a gateway. None of
those are in this tree yet.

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
because a wide empty window thrashes cache. Those are calibration targets for
M2. They are not Ledgerline measurements. Ledgerline has not been run through
that harness, so it is **not** claimed to conform and **not** claimed to hit
those rates.

## Layout

```
include/ledgerline/    book, reference book, replay, SHA-256
src/replay.cpp         text and binary order files
adapters/flash1/       C ABI for the survey harness
tests/                 unit, differential, allocation, adapter
fuzz/                  libFuzzer over the same differential check
bench/                 Google Benchmark scaffold (M2 fills this out)
tools/ledgerline-replay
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

## Preliminary numbers

Closed-loop Google Benchmark, one thread, Clang 18.1.3 `-O3`. The loop body
is not deleted: each iteration `DoNotOptimize`s `liveOrders()`.

Hardware, as reported by the bench and `lscpu`: Intel Xeon, family 6 model 207,
4 vCPUs at 2400 MHz, KVM guest. L1d 48 KiB × 4, L2 2 MiB × 4, L3 320 MiB.
Not a pinned core, not a quiet box.

| Benchmark | What one iteration does | CPU time | Items/s |
|---|---|---:|---:|
| `BM_AddCancel` | GTC bid in a 64-tick band, then cancel it | 22.5 ns | 88.9M |
| `BM_RefAddCancel` | the same, on `ReferenceBook` | 39.3 ns | 50.9M |
| `BM_CrossOne` | a 1-lot take at a single price, then a new ask | 27.7 ns | 72.3M |

Iterations: 31,142,763 / 17,805,610 / 25,558,607. "Items/s" counts both calls
in the add/cancel pair, so 88.9M is not 88.9M messages in the survey's sense.
The pair is 22.5 ns. On this toy working set the array book is about 1.7× the
`std::map` book. That ratio will move once the book is deep and the window is
wide. There is no p50, p99, or p99.9 here. There is no open-loop load, no
inter-thread report queue, and no 2M-message mix. Treating 88.9M as a
throughput claim would be the coordinated-omission mistake M2 exists to avoid,
just in the other direction: a closed loop on a hot cache with nothing else
to do.

## Benchmark plan (M2)

Measure the same way the survey does, and publish the number only after the
run, with the hardware in the same sentence.

- Throughput is the median of repeated trials, with the standard deviation.
  The number that matters is the **worst** scenario, not the best. The survey's
  scenarios are `static`, `normal`, `swing-25`, `swing-40`, and `flash-crash`.
  Calibration, not a target we have hit: the best conforming C++/Rust engines
  are about **5–9M worst-case msgs/s**. Flat arrays in that table sit at the
  bottom of that band.
- Latency is **p50 / p99 / p99.9 / max**, with the sample count next to each.
  Load is **open-loop**: the next message is offered on a schedule, not when
  the previous one returns. Closed-loop timing hides queueing and produces
  coordinated omission. Plot latency against offered load, including the cliff
  as utilization approaches 1.
- No batching trick. Do not export `engine_on_batch` to move the number. The
  harness already notes that batching is a few nanoseconds for a native
  matcher and a crutch for a language boundary. Report the per-message figure.
- Disclose the machine: CPU, frequency, caches, whether it is a VM, compiler
  and flags, core pinning, and whether the box was quiet.
- Put the fast book next to this repo's `std::map` book on the same driver and
  explain the gap with perf counters (cycles, cache misses, branch misses),
  not with a second stopwatch.
- The latency band cited for strong books, **p99 around 170–330 ns per
  message**, is a calibration target from published figures. It is not a
  Ledgerline result. M2 either measures it or does not mention it as ours.
- Gate any of those numbers on the oracle. A throughput line for an engine
  that fails the hash is not a result.

## Roadmap

| | What | Status |
|---|---|---|
| M1 | Book, reference book, differential fuzz, replay, CI, harness adapter | this tree |
| M2 | Google Benchmark for real, replay harness, p50/p99/p99.9 without coordinated omission, perf counters and flamegraphs. Confirm or abandon the 5M msgs/s and sub-microsecond p99 talk with a measurement | not started |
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
- The flash1 adapter is unproven against their published hashes.
- The benchmark section above is a closed-loop microbenchmark on a KVM guest.
  It is not a latency distribution and not a survey result.

## License

The engine is the author's. `adapters/flash1/matching_engine_api.h` is vendored
from the matching-engine benchmark under its MIT license (Copyright 2026 Flash
One Technologies LLC). The header's notice is in the file.

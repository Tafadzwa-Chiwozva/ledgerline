# Design

Ledgerline is a single-symbol, single-threaded limit order book. M1 is the book
and the proof that it matches an independent implementation. Latency work that
needs a methodology (percentiles, open-loop load, perf counters) is M2. The
choices below are about making the hot path small and the failures loud.

## Hot path

`OrderBook::add`, `cancel`, `modify`, and `replace` do not allocate and do not
throw. Construction does both: it takes a `BookConfig` and builds every array
the book will ever use. A bad config throws `std::invalid_argument` before any
order is accepted.

The sink is a template parameter with a noexcept `on(const Event&)`. The book
`static_assert`s that. There is no `std::function`, no virtual call, and no
status return that would force the caller to allocate an error string. Rejects
are events.

`tests/test_allocations.cpp` replaces global `operator new` and checks the
counter around a mix of adds, cancels, modifies, replaces, a market, an IOC,
a failing FOK, BBO queries, `audit()`, and `visit()`. The counter must not
move. That is the allocation proof. It is not a proof about the standard
library's `reference_book`, which allocates on purpose.

## Price

Prices are `int64` ticks. `Price` is a trivial 8-byte wrapper so the book never
does floating-point arithmetic. Eight decimal places exist for the replay
parser (`100.5` → `10050000000`); the book itself only sees the raw tick.

The book does not own a global tick size. The caller picks a window
`[minPrice, minPrice + tickCount)`. Anything outside it is `OutOfRange` and
does not mutate the book. This is a real limitation. An exchange gateway knows
the band; a book that accepts every `int64` cannot also be a flat array.

## Order identity

Ids are dense and 1-based, up to `maxOrderId`, the shape of a session-scoped
OUCH `UserRefNum`. Lookup is `byId_[id]`, one dependent load. Id 0 is
`InvalidOrder` on insert and `UnknownOrder` on cancel or modify. An id above
the configured maximum is the same, not a hash-table miss and not a realloc.

The survey's methodology makes the same point: a flat id index is what a
production gateway would use, and it is the fair comparison against engines
that key their API by client id. A general `uint64 → order` hash is the wrong
default here. It can be added later for sparse ids without changing matching.

## Price levels

A dense `PriceLevel` per tick is the textbook layout and, in the 2026
matching-engine survey, the flat-array family topped out at 5.60M worst-case
msgs/s. The published reason is cache: a wide window of fat level objects
thrashes even when almost all of them are empty.

Ledgerline keeps three structures:

1. `uint32_t index[tickCount]` per side. 0 means empty, otherwise
   `slot + 1`. Four bytes per tick, so a 2,000,000-tick window is 16MB of
   index for both sides, not 16MB of level bodies. Pages that matching never
   touches stay cold. M2 measured a 32-level mix on a 2^17-tick index and on
   a 2,000,000-tick index; the difference was a few nanoseconds and moved
   between repeats on this guest, so the shipped adapter window is 2^17
   because that covers the canonical scenarios, not because a latency win
   was demonstrated. See the README results.
2. A slab of `PriceLevel`, sized to `maxOrders` per side. A level exists only
   while it has resting quantity. The slot goes back on a free list when the
   level drains.
3. A hierarchical occupancy bitset (see below) so "next occupied tick" does
   not scan the index.

A level header is the FIFO (head slot, tail slot, count) plus the total
quantity and the tick. Orders themselves live in the order pool, not in the
level, because a level does not know how many orders it will hold.

The level slab is the same size as the order pool. Every occupied level holds
at least one resting order, so occupied levels cannot exceed `live_`.
`createLevel` runs before the new order is counted in `live_`, and a replace
unlinks (which may free the old level) before it rests at the new price.
A free slot therefore remains. `createLevel` asserts that rather than
underflowing the free list.

Best bid and best ask are cached indexes. An insert that improves the touch
updates them in constant time. They move only when the touch level drains, and
then the bitmap answers.

## Occupancy bitmap

Six layers of `uint64` words. Setting a bit that takes a word from 0 to
non-zero sets the corresponding bit in the parent. Clearing the last bit
clears the parent. `next` / `prev` mask the current word and, if that misses,
ask the parent for the neighbouring non-zero word. The top layer is tiny and
is scanned directly. Four or five layers cover the configured maximum of
2^22 ticks; the class allows six.

`tests/test_core.cpp` checks the bitmap against `std::set` across word
boundaries (0, 63, 64, 65, 127, 128, 199). The book tests the same boundary
inside the matcher: a bid at 70 and a bid at 1, cancel 70, best bid must be 1,
and the reference book must agree.

The bitmap makes the *search* cheap. It does not make a wide index hot. M2
should show that with cache-miss counters, not with a slogan.

## FIFO

Each resting order is 32 bytes, aligned to 32, and linked by pool-slot index
rather than by pointer: `prev`, `next`, id, tick, open quantity, an audit
mark, and the side. The price is not stored. It is `minPrice + tick`. A
pointer pair would have put the node over one half of a cache line, and a
walk by pointer chases nodes that the allocator did not keep adjacent. The
slot links keep the FIFO walk inside the order array.

The id table is a direct `uint32` slot index, one entry per id in
`1..maxOrderId` (0 means not resting). Ids are dense and capped at 16,000,000,
so an open-address probe would add a dependent load and a miss path that this
workload never needs. `config.hpp` still says lookup is an index, not a hash.
That is the v2 layout too.

`IntrusiveList` remains in the tree for the unit test. The book no longer
uses it.

The pool allocates the order once, at construction. Push is at the tail.
A partial fill leaves the order at the head. A full fill unlinks it and
returns the slot to the free list. `add`, `cancel`, `modify`, and `replace`
do not allocate. Cold rejects (empty book, duplicate id, book full) are
marked `[[unlikely]]`.

Time priority is lost when the price changes or the open quantity increases,
because that is how exchanges treat an order that is no longer the same
economic object. A same-price size decrease keeps the node where it is and
subtracts from the level total. `replace()` always unlinks and reinserts,
including a same-price decrease. The flash1 harness requires that, and its
canonical workload happens to contain only increases, which both rules treat
the same way. The native rule and the harness rule are separate methods so
neither is silently weakened.

## Matching

Price-time. A buy trades asks from the lowest tick up, while the ask is at or
below the limit. A sell trades bids from the highest tick down. The fill price
is the maker's price. One `Trade` event per resting order touched, in FIFO
order, not an aggregate.

Validation order, shared with the reference book so the two cannot drift on
rejects:

1. Quantity 0 → `InvalidQuantity`.
2. Id 0 or id above `maxOrderId` → `InvalidOrder`.
3. Limit price outside the window → `OutOfRange`. Market orders skip this.
4. Id already resting → `DuplicateId`.
5. GTC limit and the order pool is empty → `BookFull`, before any match.
   A GTC that would have fully filled is still rejected. That is harsher than
   a production gateway and it is deliberate: the alternative is matching
   first and then failing to rest the remainder.
6. FOK whose opposite side cannot fill the whole quantity → `FokUnfilled`,
   with no mutation. The check walks the book, then the real match runs.

Event order for an accepted new order is Ack, then Trades, then a Cancel of
the residual if the order does not rest. IOC never rests. Market orders never
rest either: a market marked GTC is treated as IOC. FOK that passes the
pre-check fills completely. An IOC that fully fills does not also emit a
cancel.

Cancel of a live order emits `Cancel` with the open quantity and the resting
price. A second cancel is `UnknownOrder`. Modify of a missing id is
`UnknownOrder`. The adapter maps those to the harness's `CancelReject` and
`ModifyReject`.

There is no self-trade prevention. There are no accounts. Two orders always
match if they cross.

## Events and the canonical hash

`Event` is a plain struct. Trades carry maker id, taker id, maker price, fill
quantity, and the aggressor's sequence number. Ack quantity is the admitted
size. Modify quantity is the *requested* new size, not the post-fill
remainder, which matches the harness serializer.

`appendCanonical` writes one ASCII line per event into a stack buffer and
feeds it to SHA-256. No `std::string` on that path. The replay tool prints a
human line and, separately, the hex digest of those canonical bytes. The same
file run twice must produce the same digest. `Book.CanonicalHashIsStable`
freezes one small stream, and `Replay.DemoFileIsDeterministic` freezes
`examples/demo.txt`, including a binary `LLOB` encoding of the same commands.
A matching change that preserves a green build but changes the economics fails
those tests.

This hash is Ledgerline's. The flash1 harness hashes a different line format
(it stable-sorts by `(sequence, type)` before hashing). Passing ours does not
mean we pass theirs.

## Conservation

After every public call:

```
admitted == 2 * executed + pulled + resting
```

`executed` is trade quantity counted once. Each trade retires one admitted
unit on the maker and one on the taker, so the trade is on the left twice and
on the right once. `pulled` is explicit cancels, IOC and market residuals,
in-place size decreases, and the old open size of a replace. A replace then
admits the new size. Both books keep the same counters. `audit()` checks the
identity, the touch, that the book is not locked or crossed, that every
occupied tick has a level whose total equals the FIFO, and that the id index
points back at those orders.

## Reference book and the fuzzer

`ReferenceBook` is a `std::map<tick, std::list<order>>` per side. It allocates.
The matching rules are written out a second time in that file, not called
through a shared helper, so a bug in a helper cannot satisfy both sides.

The differential test runs both books on the same command and compares events,
the price-time snapshot, BBO, volume, and `audit()`. The random driver is
20 seeds × 5,000 commands (100,000 commands): a mix of limits, IOC, FOK,
markets, cancels, and modifies, with ids and prices small enough to cross
often. An adversarial script repeats that at ticks 0, 1, 2, 63, 64, 65, and
95. `fuzz/diff_fuzzer.cpp` is the same comparison behind `LLVMFuzzerTestOneInput`.
A mismatch calls `abort()`.

## Flash1 adapter

`adapters/flash1/ledgerline_adapter.cpp` exports the C ABI in the vendored
`matching_engine_api.h` (MIT, Flash One Technologies, 2026). The shared library
is `libledgerline_flash1.so`.

- `engine_init` builds one book. The default window is 131,072 ticks centred
  on the harness mid (33,504), so the origin is tick −32,032. Capacity is
  250,000 resting orders and ids up to 2,000,000. That covers every canonical
  seed-23 span, including flash-crash (about 27.5k..65.4k). `LEDGERLINE_FLASH1_TICKS`
  raises the floor (rounded up to a power of two, capped at 2^22) so the wide
  index can be measured again. Peak resting book in those workloads is about 42k.
- `engine_prebuild` records min/max price and max id. While the book is still
  empty it recentres a power-of-two window on the observed range, starting at
  the floor above, and rebuilds only when the current window does not cover
  the range or is more than 2× off the target. It does not insert orders. The
  harness calls this before the clock starts. On seed 23 the default window
  already fits, so prebuild does not rebuild.
- `engine_on_modify` calls `replace`, not `modify`.
- `engine_on_batch` is not exported. The harness times one message at a time.
- `engine_flush` is empty. Matching is synchronous on the calling thread.
- Queries return `INT64_MIN` / `INT64_MAX` / 0 on an empty side, as specified.

What conforms, and what does not, is in the README results. The claim is the
runs listed there, with the harness commit, not the whole published seed pool.

## What this is not

Single symbol. Single thread. No accounts, no self-trade prevention, no stops,
no icebergs, no discretion, no auctions, no good-till-date, no fees, no clock.
Sequence numbers are supplied by the caller so a replay does not depend on
`steady_clock`. Quantity sums are not overflow-checked; the fuzzer uses small
quantities. A gateway would cap size.

The GTC-when-the-pool-is-empty reject can refuse an order that would have
fully filled. Market+GTC does not rest.

## Market-data book

`L2Book` is not `OrderBook`. The matching engine is order-level: an order id,
FIFO, and a dense 4-byte tick index over a window the harness keeps small.
A Coinbase level2 book has none of that. `new_quantity` is the absolute size
at a price, there is no order id, and a BTC-USD snapshot runs from pennies to
six figures. A 4-byte index over that span, at the 1e-8 scale the parser uses,
is not a cache-resident structure. It is a sparse array with a huge empty
middle. The feed is also hundreds of messages per second, not the millions the
tick index was built for. Two `std::map`s match the data: bids ordered by
`std::greater`, asks ascending, price and quantity as `int64` scaled by 1e8.
Best bid is `begin()` on the bid map. Best ask is `begin()` on the ask map.
A locked book (`best bid >= best ask`) is treated as crossed and is an anomaly.

More than eight non-zero fractional digits is a parse failure. The parser does
not round.

## SPSC ring

`SpscRing<T, Capacity>` in `include/ledgerline/spsc_ring.hpp` is the queue
from the IXWebSocket callback thread to the book thread. The live queue is
`SpscRing<Frame, 8192>`. `Frame` is trivially copyable: a kind, two
timestamps, a size, and a `char*` the consumer `free`s. The pointer is the
slot payload. The bytes it points at are not in the ring.

`T` must be trivially copyable. `Capacity` must be a power of two and at
least 2. The indexes are `uint64_t` counters, not wrapped positions, so a
full ring holds `Capacity` frames. Empty is `read == write`. Full is
`write - read == Capacity`. The capacity-2 test fills both slots. One slot
is not held back.

`write_` and `read_` are `alignas(64) std::atomic<uint64_t>`. The slot array
is also `alignas(64)`, so it does not share a line with `read_`. A store of
one index does not bounce the line the other thread is spinning on. Nothing
here uses `memory_order_seq_cst`.

`tryPush`, in the order the function runs:

1. `write_.load(relaxed)`. Only the producer stores `write_`. The relaxed
   load is of this thread's own counter. The later operations in `tryPush`
   are sequenced after it.
2. `read_.load(acquire)`. This is the other thread's counter.
3. If `w - r == Capacity`, return false. The producer does not write a slot.
4. `slots_[w & mask] = item`. The mask is `Capacity - 1`.
5. `write_.store(w + 1, release)`.

`tryPop`:

1. `read_.load(relaxed)`. Only the consumer stores `read_`.
2. `write_.load(acquire)`.
3. If `r == w`, return false.
4. `out = slots_[r & mask]`.
5. `read_.store(r + 1, release)`.

The publication edge is steps 4–5 of `tryPush` with step 2 of `tryPop`. The
slot assignment is sequenced-before the release store of `write_`. If the
consumer's acquire load observes that store, the load synchronizes-with the
store, and the slot write happens-before the consumer's read of the slot.
That is the C++ rule this code relies on. A release store and an acquire
load are enough. `seq_cst` would add a total order the algorithm does not
use.

The reuse edge is the other way. The consumer's read of the slot is
sequenced-before its release store of `read_`. The producer's acquire load
of `read_` synchronizes-with that store when it observes it. The consumer
has finished with the slot before the producer writes it again. If that
load were relaxed, the producer could see a stale `read_`, treat the ring
as full, and drop, or — if it ignored the full check — overwrite a slot the
consumer is still reading. The acquire is the check that prevents both.

A relaxed load of the other side's index would also be a data race if that
index were a plain `uint64_t`. Both indexes are `std::atomic`. The argument
is the memory model, not "x86 will usually make an aligned store visible."
The same orders are what make the ring correct on a machine that is not
TSO.

The producer owns a slot only while `write - read` has not yet covered it.
It does not read a slot the consumer owns, and the consumer does not write
one. A `Frame` is copied as a value. There is no torn write of the pointer:
one producer stores the slot, then publishes, and does not store it again
until the consumer's release has been observed.

On a failed `tryPush` of a market-data frame the callback `free`s the bytes
and increments `overflows`. It does not call `socket.stop()` from the
callback. The dropped frame's `sequence_num` will not be applied, so the
next frame is a gap and the controller clears the book. A local drop is not
a silent divergence. `malloc` and `free` sit outside the ring. The ring is
the lock-free part. The allocator is not.

The stress test is `SpscRing.StressPreservesOrder`: one producer thread, the
test thread as consumer, 200,000 `uint64_t` values, capacity 1024. CI runs
it under TSan as well as the ordinary builds. TSan is not combined with
ASan.

## Feed sequence and resync

`sequence_num` is one counter for the connection. Heartbeats, subscription
acks, and `l2_data` all advance it. A counter kept only on `l2_data` would
see a heartbeat as a gap. The counter resets in `onDisconnect`, which runs
when the book thread observes a disconnect frame. A resubscribe does not
reset it. Unsubscribe then subscribe is a new snapshot on the same
connection, not a new connection.

The book thread is the only caller of `FeedController`. On a jump
(`sequence > last + 1`) the counter moves to the received value, `gaps`
increments, and the book is cleared unless that same envelope is a level2
snapshot. A snapshot is a full replace. Applying it is the recovery, and
the gap is still counted. An update that jumps is not applied. The book is
cleared, `live` is false, and one resubscribe is requested.
`resyncOutstanding` suppresses a second request until a snapshot installs.
Updates while the book is not live increment `ignoredWhileStale` and do not
change a level.

A duplicate (`sequence == last`) and an older sequence are not applied.
The book stays live. Those are flags, not resyncs.

A malformed envelope, a negative price or size, a snapshot whose levels do
not match the last write at each price, or a crossed book clears the book
and asks for the same resubscribe. `levelsMatch` checks that the last
`new_quantity` for each price is the quantity in the book and that the
count of positive levels equals `bidLevels + askLevels`.

## Wire-to-book clock

The clock is `CLOCK_MONOTONIC`. `recvNs` is taken at the start of the copy
out of the IX callback buffer. `enqueueNs` is taken after `memcpy`. The book
thread stamps dequeue, the return from the JSON parse, and the return from
`FeedController::onEnvelope`.

- wire = applied − recv
- queue = dequeue − enqueue (time in the ring, not the copy)
- parse = parsed − dequeue
- apply = applied − parsed

The three parts do not add up to wire. The remainder is the copy and the
time between the copy and a successful push. Samples are kept only when the
five timestamps are monotonic. Snapshots are a separate histogram. One
multi-megabyte snapshot would otherwise own `max`. Heartbeats are not
book updates and are not recorded. The histogram is the M2 recorder: exact
nanoseconds below 256, then 128 buckets per power of two. A percentile is
the inclusive upper edge of its bucket. p100 is the exact maximum.

## Backtest

The backtester reads an `.llf3` log through the same parser and
`FeedController` as the live book. A gap clears the book. Working orders
are dropped with no fill, and nothing is traded until the next snapshot.
The run does not stop at the gap. `replayFeedLog` still fails closed,
because that tool is a book-hash check. The backtest is a trading
simulation and a hole in the feed is a hole, not a reason to invent a fill.

Decisions are integers. Order-book imbalance on the top `levels` is
`(bidQty - askQty) * 1000 / (bidQty + askQty)`. The grid, the fees, the
position, and every fill are integers. The SHA-256 digest is those
integers. The per-second mean and standard deviation are doubles printed
for the report. They are not in the digest.

### Fees

US spot Intro 1 on Coinbase Advanced, the schedule dated 16 September 2026:
maker 50 bps, taker 90 bps. One basis point is 0.01%. The fee in quote
atoms is `ceil(notional * bps / 10000)`. A zero or negative notional is
not charged. BTC-USD is not on the stablecoin schedule, and this account
has no volume, so the Intro row is the one that applies. The published
table is `https://www.coinbase.com/advanced-vip`. The same entry rates are
in the 16 September 2026 post
`https://www.coinbase.com/blog/were-lowering-fees-for-many-active-traders-on-coinbase-advanced`.
Maker and taker are defined at
`https://help.coinbase.com/en/coinbase/trading-and-funding/advanced-trade/advanced-trade-fees`:
a taker executes immediately, a maker rests, and a partial that does both
is split. This simulator does not split a single order. A resting order
that would lock or cross on arrival is killed. It is not turned into a
taker.

### Latency

The strategy sees the book at the decision record. The order is eligible
on the first later record whose receive time is at least `latencyNs` after
that decision, and it is filled against that record's book. There is no
timer between records. A delay shorter than the gap to the next record
cannot be distinguished from that gap. Cancels use the same delay. A
replacement is not submitted until the cancel has become effective.

The headline delay is 10 ms. It was chosen before the sweep, as a round
number between the 2.4 ms TCP connect and the 20 ms TLS handshake measured
for this host in M3. It is not an exchange round trip, and it is not the
20 µs in-process wire-to-book median. The sweep reruns the held-out window
at 0, 20 µs, 1 ms, 10 ms, 100 ms, and 1 s with the threshold frozen. It
does not pick the latency with the best pnl.

### Queue and inventory

The public level2 feed has no trade tape. `new_quantity` does not say
whether size left because of a trade or a cancel. The passive rule is
last in queue, and it is strict about that: a resting order fills only
when, after it has become active, the touch trades strictly through its
price. A bid at 100 fills only once the best bid is missing or strictly
below 100. Size cuts while 100 is still the touch are not fills. A through
that is already true at arrival kills the order, because it arrived late.
A through can still be a stack of cancels. That residual is optimistic.
So is the size: the fill is the whole clip, including when the displayed
size at the limit was smaller than the clip. The clip in the reported run
is 0.0001 BTC. Top-of-book sizes on that capture were larger than that,
which is why the size assumption is the less important of the two, but it
is still an assumption.

The account is spot. It starts with one clip of base and quote cash equal
to two clips at the ask, so one buy and one sell fit, a second sell does
not, and a buy that no longer fits because the ask ran away is killed.
There is no borrow and no borrow fee. Coinbase spot cannot naked short.
At most one order is in flight.

### Train and hold-out

The split is the midpoint of the first and last live receive timestamps.
The tuner runs each threshold with the replay stopping before the split
record is applied, so an in-flight order that has not arrived is not
filled and the tuner does not see the held-out book. That biases the tuner
against a long delay. The grid is 50, 100, 200, 400, 600 thousandths, the
maker threshold is half the taker threshold, and a tie keeps the earlier
entry. The held-out run is a new account on the book built from the
prefix. Train inventory does not carry.

The logistic comparison, when it is run, fits on the train half only.
Features are the imbalance and the spread, each divided by 1000. The
label is the sign of the mid 20 live records later, and that later record
has to fall before the split. Four hundred gradient steps at learning rate
0.05, then fixed probability cuts at 0.55 / 0.45 (taker) and 0.52 / 0.48
(maker). Those cuts are not searched. The arithmetic is `double`. The
comparison is not part of the locked digest, and a different compiler can
move it. Inference is the same C++ binary. Nothing calls Python at replay
time.

## Gateway

The book has one writer. gRPC handlers do not call `OrderBook`. They push a
command onto a mutex-protected inbox. One ingress thread is the only
producer of the SPSC ring. One engine thread is the only consumer and the
only caller of `add`, `cancel`, `modify`, and `visit`. The mutex is the
fan-in in front of the ring, because the ring is single-producer and a
gRPC server is not.

A command carries a correlation. The engine writes the result into that
slot, then release-stores the correlation. The handler acquire-loads it
before reading the result. The slot's owner flag is an acquire CAS so the
next user of the same slot does not overlap the previous read. The report
stream is a second SPSC ring with one consumer. If that ring is full the
engine counts a drop and does not wait. The unary RPC still returns its
own result. A snapshot walks at most 32 orders and says when it stopped.

The gateway round trip is not the open-loop book time. It includes
protobuf, the inbox, the ring, the book, and the reply. Those numbers stay
in their own table. A fee sweep on a later recording uses the same rule as
the backtest: the threshold is chosen once on the train half at the Intro
tier, then frozen. Parts-per-million fees exist so a 2.25 bp taker rate
can be charged without changing the basis-point digest of an older run.

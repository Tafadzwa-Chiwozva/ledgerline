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

A level header is the intrusive FIFO (head, tail, size) plus the total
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

Each order carries an `IntrusiveListNode` of prev/next pointers. The pool
allocates the order once; the node never allocates. Push is at the tail.
A partial fill leaves the order at the head. A full fill unlinks it and
returns the slot to the free list.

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

## M3: the SPSC argument this file does not yet prove

M3 adds a single-producer single-consumer ring from a network thread to the
book thread. The argument that has to be written down with the code, not
before it:

- One producer owns the write index. One consumer owns the read index. Those
  two indexes sit on separate cache lines so the producer's store does not
  bounce the consumer's line.
- The producer writes the slot, then publishes the write index with a release
  store. The consumer acquire-loads the write index, then reads the slot.
  That pairs, in the C++ memory model, so the slot writes happen-before the
  consumer's reads. `memory_order_seq_cst` is not required for that pair.
- The empty/full test is the other direction: the consumer's release store of
  the read index must be visible to the producer's acquire load, or the
  producer will observe a stale full ring and drop or spin forever.
- A relaxed load of the other side's index is a data race if the other side
  stores non-atomically, even if the architecture would usually make the
  aligned word visible. "It works on x86" is not the argument. The indexes
  are `std::atomic` with the orders above, or the ring is wrong.
- Capacity is a power of two so the indexes can wrap with a mask. The slot
  itself is not torn: a single producer writes a slot only while it owns it,
  and does not reuse it until the consumer has published a read index past it.

Until that ring exists, there is nothing to prove. The list above is the
obligation, not the proof.

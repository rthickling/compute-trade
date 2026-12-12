# [Order entry] and matching latency

This note records the findings from the order-entry review and the experiments
they suggest. The size and instruction findings came from source inspection and
GCC 16 x86-64 probes. They give hypotheses for [RedZone] timing runs.

## Where latency can accumulate

[BlueZone] selects complete [frames] and sends them in [Simplx] [Events]. The
[gateway] decodes, plans, reserves output, commits and flushes each request
before decoding the next. Measure the time between dispatch and handling
as well as the work on the [matcher]. Several frames can share a Simplx
transfer, and the first output can wait for the rest of the turn.
[`book_in_time`](glossary.md#book-in-time) and [`trade_time`](glossary.md#trade-time) are samples from the BlueZone clock feed, so use
separate elapsed-time measurements for matcher work.
[Gateway flow](../src/app.cpp) · [Exchange architecture](architecture.md#sequencing-publication-and-memory)

## [Resting orders] and allocation

The [book] is a map of [price levels] with a list of orders at each level. A [sweep]
does one initial tree lookup, then walks [crossing] levels and their [FIFOs].
`commit()` looks up affected orders by ID again. A resting order's `priority`
is the token for its FIFO position. Repricing or increasing [leaves] assigns a
fresh token. At startup each distinct [Optiq] [firm] name gets one 16-bit `FirmID`
shared across its authorised [sessions]. The gateway obtains this ID in the same
lookup that checks the session's allowlist. Private [fills] and [disconnect notices]
recover the eight wire bytes by indexing the startup firm table.
`session` is the 8-bit index of the original entry session, which receives fills and determines
which disconnect removes the order. An authorised session can amend another
session's order for the same firm.
[BookOrder and matcher](../include/compute_trade/matcher.hpp)

The live book already uses Simplx's [Actor] allocator for the price map, order
lists, and ID index. A newly resting order allocates a list node and an ID node,
plus a map node when it opens a price. The allocator replenishes its free lists
on demand. The [plan] vectors, [replay] history and socket storage are allocated up front.
[Ingress], [private replies] and market updates use the Simplx Event allocator.
The [page probe](redzone.md#fresh-event-pages-during-a-stalled-notice-burst)
measures fresh backing allocations during a burst.
[Gateway setup](../src/app.cpp) · [Publication](../src/workers.cpp)

On the GCC 16 x86-64 release build, `BookOrder` occupies 48 bytes. Its five
64-bit fields occupy the first 40 bytes, followed by [instrument], firm ID, side
and [session index]. The libstdc++ list links add 16 bytes. Simplx allocates the
resulting node from its 64-byte class, down from 128 bytes. A fresh 4 KiB page
supplies 63 such slots. Simplx keeps its page link at the front and carves
slots from the aligned end. The node starts at cache-line offset 0, its FIFO
links occupy bytes 0–15, and the payload occupies bytes 16–63. The
[actor allocation test](../tests/simplx_alignment_test.cpp) checks this placement
using a real list on a Simplx actor.
Cancels, interleaved prices and repricing can break FIFO locality even when
new allocations have a regular stride. The [arena] stores the order fields, and
each price holds a contiguous run of slot indices. The sweep reads that run
from the head of the [ring] and skips gaps left by cancels. When dead indices
outnumber live orders, a command rewrites at most 16 of those indices and
continues on a later command. Rebuilding a run copies indices, not the order slots.

The same build measured `MatchCommand` at 40 bytes, `BookChange` at 48,
`MatchFill` at 72 and `MatchPlan` at 152, excluding the plan vectors' buffers.

A preallocated vector of `alignas(64)` slots could fit each order record on one
cache line. A shared vector with a free-slot list and FIFO links stored as
indices would let cancellations unlink an order without shifting records.
Keep the [exchange ID] index and space for one staged insertion. The standard
allocator can provide the required alignment at startup. The Actor allocator aligns
slots of 64 bytes and larger on this target. FIFO links still need to be read,
and churn can scatter successive [makers] across the vector. Measure the whole sweep as well as the record density.

## Compile-time specialization

- **Side.** The matcher dispatches once to the buy or sell price walk. The
  opposite side and comparison direction are compile-time constants. The
  shared tree still has side in its keys. The maker loop mainly carries side
  as output data. Removing it alone leaves `BookOrder`, the list node, `PriceKey`, and
  `MatchFill` the same size. Specializing the whole sweep raised machine-code
  size in a probe from about 2.9 KB to 5.7 KB.
- **Firm.** Firms share price FIFOs. The compact runtime ID supports a single
  ownership comparison when an authorised session amends or cancels an order.
- **Kind.** `CommandKind` could select a narrow operation-specific helper after
  runtime dispatch. In the earlier wire-name layout, removing the tag reduced
  `MatchCommand` from 64 to 56 bytes and `MatchPlan` from 168 to 160 bytes. The gateway uses stack-local
  commands and reuses one plan, so neither saving shrinks resting orders.
  A probe specializing all four kinds across both `prepare`
  and `commit` grew emitted code from 15,241 to 20,073 bytes. Mixed traffic
  may bring more of that code into the instruction cache. Check cycles on a
  representative command mix to see whether fewer branches repay that cost.
- **Change kind and order type.** A single sweep can emit several change kinds.
  In the earlier layout, moving a one-byte change tag into padding reduced
  `BookChange` from 64 to 56 bytes. The commit loop could exploit the prefix of complete
  maker removals followed by at most one partial maker and any incoming-order
  change. Preserve publication order and stage allocations before mutating
  makers. The resting book already holds only [limit orders] and has no
  order-type field.

## Measurements to run

Use the [sweep-churn runner](../tools/sweep_scenario.py) to compare the list and
aligned-vector versions on the same pinned RedZone cores. Compare clean and churned
queues with one and 16 fills. Check the ordered fills and final book before
comparing client p50 and p99 send-to-[ack] and send-to-last-fill latency.

For `Side`, add sweeps spanning several prices and exercise both sides. For
`CommandKind`, time a representative mix of New, Cancel, and Replace separately
by operation. The current scenario times [taker] New orders and keeps churn
outside the timed interval. For attribution, measure preparation and commit
separately and collect scoped branch and instruction-cache counters where
available. The existing acceptance controls are disabled in RedZone, so use
separate measurements for matcher timings. Compare one change at a time.
An instrumented build can record [backpressure] [observations] for peak outstanding replies
and market updates during RedZone runs. See the [telemetry setup](redzone.md#backpressure-observations).
For timing runs, see the [benchmark guide](matcher-benchmark.md) and the RedZone [CPU placement] [instructions](redzone.md#launch-and-record).

[arena]: glossary.md#arena
[ring]: glossary.md#ring
[Order entry]: glossary.md#order-entry
[RedZone]: glossary.md#redzone
[BlueZone]: glossary.md#bluezone
[frames]: glossary.md#frame
[Simplx]: glossary.md#simplx
[Events]: glossary.md#event
[gateway]: glossary.md#gateway
[matcher]: glossary.md#matcher
[Resting orders]: glossary.md#resting-order
[book]: glossary.md#book
[price levels]: glossary.md#price-level
[sweep]: glossary.md#sweep
[crossing]: glossary.md#crossing
[FIFOs]: glossary.md#fifo
[leaves]: glossary.md#leaves
[Optiq]: glossary.md#optiq
[firm]: glossary.md#firm
[sessions]: glossary.md#session
[fills]: glossary.md#fill
[disconnect notices]: glossary.md#disconnect-notice
[Actor]: glossary.md#actor
[plan]: glossary.md#match-plan
[replay]: glossary.md#replay
[Ingress]: glossary.md#ingress
[private replies]: glossary.md#private-reply
[instrument]: glossary.md#instrument
[session index]: glossary.md#session-index
[exchange ID]: glossary.md#exchange-order-id
[makers]: glossary.md#maker
[limit orders]: glossary.md#limit-order
[ack]: glossary.md#ack
[taker]: glossary.md#taker
[backpressure]: glossary.md#backpressure
[observations]: glossary.md#observation
[CPU placement]: glossary.md#cpu-placement

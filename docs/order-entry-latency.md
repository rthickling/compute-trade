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

The [book] is a directory of at most 32 [instrument] ids. The default build uses
a bid [ring] and an ask [ring] per instrument, best price first. See the
[matcher memory layout](architecture.md#matcher-memory-layout) for the optional
flat map. Each price holds a contiguous run of [arena] slot indices in [FIFO] order.
The run is circular in its span. The next order at that price can reuse the
index freed by a head removal.
Cancelling the newest order retreats the tail, including back across the end of the span.
The [sweep] starts at the head of the opposite ring and skips cancel gaps. A cancel
of the head advances the head. Emptying the best price advances that side ring's head.
A price removed from inside the ring shifts the shorter side of the 32-bit
level-pool indices.
A resting order locates its price once. The best price is recognised from the head;
any other price is one binary search, and insertion reuses that position.
A cancel elsewhere leaves a tombstone. When dead indices outnumber live orders,
that command rewrites at most 16 indices. `commit()` finds an order by probing
the open-addressed id table. A resting order's `priority`
is the token for its FIFO position. Repricing or increasing [leaves] assigns a
fresh token. At startup each distinct [Optiq] [firm] name gets one 16-bit `FirmID`
shared across its authorised [sessions]. The gateway obtains this ID in the same
lookup that checks the session's allowlist. Private [fills] and [disconnect notices]
recover the eight wire bytes by indexing the startup firm table.
`session` is the 8-bit index of the original entry session, which receives fills and determines
which disconnect removes the order. An authorised session can amend another
session's order for the same firm.
[BookOrder and matcher](../include/compute_trade/matcher.hpp)

The directory, rings, [arena], id table and session index chain are sized when
the matcher starts. Commit reserves the incoming order's slot from that arena.
The id table is rebuilt when live entries and tombstones would fill more
than half of it. The rebuild swaps in a second table reserved at startup, and
commit reuses that storage. The [plan] vectors, [replay] history and socket
storage are allocated up front.
[Ingress], [private replies] and market updates use the Simplx Event allocator.
The [page probe](redzone.md#fresh-event-pages-during-a-stalled-notice-burst)
measures fresh backing allocations during a burst.
[Gateway setup](../src/app.cpp) · [Publication](../src/workers.cpp)

On the GCC 16 x86-64 release build, `BookOrder` occupies 48 bytes. Its five
64-bit fields occupy the first 40 bytes, followed by [instrument], firm ID, side
and [session index]. The [actor allocation test](../tests/simplx_alignment_test.cpp)
still builds a real `std::list` node from that payload plus 16 bytes of links.
Simplx allocates that 64-byte node from its 64-byte class. The arena stores the
order fields, and each price holds a contiguous run of slot indices. Rebuilding
a run copies indices, not the order slots.

The same build measured `MatchCommand` at 40 bytes, `BookChange` at 48,
`MatchFill` at 72 and `MatchPlan` at 152, excluding the plan vectors' buffers.

The release baseline for this layout is in the [benchmark guide](matcher-benchmark.md#recorded-release-runs).
Touch and one-fill takes sit on the timer floor. Commit of a 16-fill sweep
measured 230 ns, against 380 ns for the same command on the earlier map-of-lists book.

## Compile-time specialization

- **Side.** The sweep is one loop from the head of the opposite ring. Side stays
  on the decoded message, the book change, the fill and the market update.
  An earlier probe that specialized the whole sweep on the map-of-lists book
  raised machine-code size from about 2.9 KB to 5.7 KB.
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

The in-process prepare and commit comparison is the [recorded baseline](matcher-benchmark.md#recorded-release-runs).
Use the [sweep-churn runner](../tools/sweep_scenario.py) for the client round trip
on pinned RedZone cores. Compare clean and churned queues with one and 16 fills.
Check the ordered fills and final book before comparing client p50 and p99
send-to-[ack] and send-to-last-fill latency.

For `Side`, add sweeps spanning several prices and exercise both sides. For
`CommandKind`, time a representative mix of New, Cancel, and Replace separately
by operation. The current scenario times [taker] New orders and keeps churn
outside the timed interval. For attribution, measure preparation and commit
separately and collect scoped branch and instruction-cache counters where
available. The existing acceptance controls are disabled in RedZone, so use
separate measurements for matcher timings. Compare one change at a time.
Backward-shift deletion closes an id's probe cluster on each cancel.
The current deletion leaves a tombstone and rebuilds the table later. Measure
both on a cancel-heavy book before changing that path.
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
[FIFO]: glossary.md#fifo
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

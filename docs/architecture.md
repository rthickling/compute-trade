# Exchange architecture and limits

The [README](../README.md) covers startup and the sample client. Source comments document the [gateway] in
[app.cpp](../src/app.cpp), the [matcher] in [matcher.hpp](../include/compute_trade/matcher.hpp),
the [order transport](../src/order_transport.cpp) and the worker [actors] in [workers.cpp](../src/workers.cpp).

## Startup settings

[main()](../src/main.cpp) fills [AppOptions](../include/compute_trade/app.hpp) from
command-line arguments, keeping the member defaults for omitted options. It passes
the settings by const reference to [run_app()](../src/app.cpp). The `config` member
holds the path supplied with `--config`. At startup, [load_config()](../src/app_config.hpp)
reads the exchange settings and limits from that file, while `choose_cores()` resolves
the requested CPU assignments. A CPU value of `-1` requests automatic selection.

## Matcher memory layout

The matcher keeps up to 32 instrument entries sorted by id. A command finds its
entry with one binary search. Each entry owns a `PriceDirectory` for each side.
Logical positions run from best price to worst. Sweeps, snapshots and debug
checks use `size()` and `at(logical)` to walk the level-pool indices.

During preparation, `locate` checks the best price first, then uses binary
search if needed. The plan carries the resulting `LevelPlace` into commit. If
a replacement empties an earlier level, commit adjusts the saved position
before insertion.

The [build option](matcher-benchmark.md#price-directory-selection)
`COMPUTE_TRADE_FLAT_PRICE_DIRECTORY` selects one implementation at compile
time for both the exchange and the matcher benchmark.

- [`RingPriceDirectory`](../include/compute_trade/matcher.hpp#L195) is the default.
  It stores a preallocated [ring] of 32-bit indices and reads prices from the
  shared level pool. Adding or removing the best price moves the head. Interior
  insertion shifts later indices, and interior removal shifts the shorter side.
  Removal finds the level by scanning indices from the head.
- [`FlatPriceDirectory`](../include/compute_trade/matcher.hpp#L283) stores one
  `std::flat_map` entry per active price. Keys are bid prices or negated ask
  prices. All legal prices are positive signed 64-bit integers, so both sides
  sort worst to best and the best key is last. With `n` entries, logical
  position `i` reads or erases entry `n - 1 - i` and hints insertion at `n - i`.
  Removal looks up the key. Moving keys and indices leaves levels and orders
  in their original slots.

Each side reserves `active_prices + 1` entries at startup. The spare entry
allows a resting remainder to be linked before the sweep removes makers.
The flat map takes two vectors reserved with the matcher's rebound allocator.
Construction checks both capacities before the matcher accepts orders.

Each price owns a span of [arena] [slot] indices.
The [FIFO] is circular in that span: taking the head frees its index, and the
next order at that price is written there. The [sweep] reads from the head.
Cancel and replace find an order through the open-addressed id table. A cancel
of the head advances the head and drops leading [holes]. A cancel further along
writes `no_slot` into that index and leaves the hole in the run. Hole cursors
and bounded compaction address a linear run. When the FIFO has already reused
the consumed prefix, cancelling the newest order retreats the tail, including from
the start of the span back to the last index. An interior cancel copies that run
back to the front first. The [cursor] [`tomb_at`](../include/compute_trade/matcher.hpp#L185) is the earliest known
hole, and [`compact_from`](../include/compute_trade/matcher.hpp#L186) is the cursor where compaction resumes. Either value
is `no_slot` while that index is unknown. When holes outnumber live orders,
that command rewrites at most 16 index entries and leaves the rest for a later
command. Disconnect walks a session index chain in order-id order. Commit reserves the incoming order's [slot] before it removes
makers, and returns that slot when the command does not rest.

The [arena] holds `live_orders_total + 1` slots, and an open-addressed table
maps an exchange Order ID to a [slot]. A removed id leaves a tombstone so a later
probe can continue. A [hole] is the empty index left in a price's FIFO run.
The table is rebuilt when live entries and tombstones would
fill more than half of it, swapping in a second table reserved at startup.
Its length is a power of two. The first bucket is the
low bits of [`id_hash_multiplier`](../build/doxygen/html/classcompute__trade_1_1Matcher.html#matcher_id_hash_multiplier) times the order id. That multiplier, `0x9E3779B185EBCA87`,
is xxHash's 64-bit prime `PRIME64_1`, taken from the fractional part of the golden
ratio. An odd multiplier is one-to-one on 64-bit ids, so different ids still have
different products. Two ids share a bucket because the mask keeps the low bits,
and the linear probe continues from that bucket.

Exchange Order IDs are issued in order. Masking the id with no multiply would
place successive ids in neighboring buckets, and linear probing would join those
buckets into one run. A lookup that starts in the run walks every bucket in it,
and the next id that lands in the run makes it longer. The multiply replaces that
step of one bucket with `id_hash_multiplier` modulo the table length. The step is
odd, so it shares no factor with the power-of-two length, and the first pass of
ids visits every bucket once. The step is also large, so those buckets sit far
apart and a burst of new orders stays a set of short probes. Rebuilding before
the table is half full bounds each probe once the ids are spread out.

Knuth recommends a golden-ratio multiplier because each new fractional part
`{k/φ}` falls into a largest remaining gap, which spreads sequential keys. Malte
Skarupke's
[Fibonacci hashing](https://probablydance.com/2018/06/16/fibonacci-hashing-the-optimization-that-the-world-forgot-or-a-better-alternative-to-integer-modulo/)
explains that property for a power-of-two table. His form keeps the high bits of
the product, the bits that carry the gap. The low bits kept here are, for ids
issued in order, the odd stride above.

A slot stores the id, priority, remaining and executed quantity, firm, and
entry session. Price and side live on the level. The extra slot holds an order
that rests in the same commit that removes other orders. One extra level header
is reserved for that same staged price.

The alignment test still builds a `std::list<BookOrder>` node on a Simplx actor.
On x86-64 with GCC 16 that node is 64 bytes: the 48-byte `BookOrder` plus two
links. It needs 8-byte alignment, and Simplx places it at cache-line offset 0.

Each `MatchFillParty` uses 19 bytes of fields and 5 bytes of trailing padding.
Moving each one-byte `Side` into its party leaves the party at 24 bytes and
`MatchFill` at 72 bytes. One bit identifies the taker side in a standalone fill.
Within a `MatchPlan`, every fill shares the taker side in `plan.result.side`.
The maker always takes the opposite side, so the report encoder could derive
both sides once per sweep. Dropping both side fields alone would still leave
`MatchFill` at 72 bytes due to trailing padding.
Benchmark fill storage separately from the live book, including a layout
that groups both parties' 64-bit fields together to avoid padding per party.

## [Order entry] and ownership

An [Optiq] [session] is identified by the [Logical Access ID] and [OE Partition ID]
in [Logon]. The access has an allowlist of [executing firms]. A firm owns the
orders it enters and may cancel or amend via any session on which it is
authorised. Each order retains its original session for disconnect handling.
An [exchange Order ID] is unique during the run and is stable across a
successful [amendment]. Cancel and amend look it up by [instrument], side and
firm. When both IDs are present the exchange Order ID takes precedence.
Requests addressed only by Original [Client Order ID] are rejected.
A zero or all-ones [exchange Order ID] is how that request is addressed.
[`Matcher::prepare`](../build/doxygen/html/classcompute__trade_1_1Matcher.html#matcher_prepare)
rejects both before the id table is probed.

Each [resting order] records its instrument, side, [maker] price, remaining
quantity, executed quantity, priority, firm and original session. A [limit
order] executes at the best eligible resting price, oldest first at that
price. It may consume multiple makers and leave a resting remainder.
An amendment supplies the new total quantity including earlier executions.
An unchanged price and no increase in total quantity preserve priority. A
price change or size increase gets fresh priority and executes immediately
when [crossing].
The new total must exceed executed quantity. Rejected changes leave the
original live order intact. Side and order type are fixed.

## TCP contract

The supported Optiq [SBE] envelope contains an inclusive [frame] length followed by
the fixed block length, template ID, schema ID and version. Each is a
little-endian 16-bit value. Encoding and decoding share the
[field offsets](../include/compute_trade/optiq_offsets.hpp). The Optiq subset uses schema 0 and version 354.
[BlueZone] assembles fragmented frames and delimits coalesced frames.
A frame with invalid length, layout, or a template unexpected in the
connection's current state closes that connection. Supported layouts include
NewOrder (01), [Ack] (03), [Fill] (04), [Kill] (05), CancelReplace (06), [Reject] (07),
CancelRequest (12) and Logon
(100 through 102). Optional groups carry their v354 headers and are empty
in the supported workflow. The selected segment is continuous lit limit
trading. Use instrument IDs configured for this run and prices in integer
[ticks]. [Optiq OEG SBE specification](https://connect.euronext.com/sites/default/files/it-documentation/Optiq%20OEG%20SBE%20Messages%20-%20Interface%20Specification%20-%20Euronext%20Cash%20and%20Derivatives%20Markets%20-%20External%20-%20v5.354.0.pdf)

Each completed application request produces one Ack, Kill
or Reject carrying its Client Order ID. Ack Type identifies entry or replace.
The Ack includes the exchange ID, submitted total quantity, symbol, side, limit price,
priority and the executed-on-entry flags. Fill (04) identifies each side's
order and execution, maker price, execution quantity and [leaves] after that
fill. Private fills and [disconnect Kill notices] carry the signed numeric
null Client Order ID. Kill reason 1 identifies requested cancellation and
11 identifies automatic cancellation on disconnect. Sequence numbers describe
the private stream, including unsolicited messages. The request response
precedes any fills routed to the same session for that command.

[Book IN] and [Trade Time] are UTC epoch times in nanoseconds drawn from clock
samples published by BlueZone. A successful live request keeps the Book IN
sample observed at decode. A disconnect takes
its sample before committing its removals. A trading command uses one
post-commit sample for both sides of all its fills. Reject Book IN Time and
unmeasured optional gateway transport timings use their numeric nulls.
Clock samples can repeat or move backwards after a clock correction.
Use sequence numbers for stream ordering.

Reject Error Code is local to this exchange. Values 1 through 7 indicate
invalid or unsupported request, unauthorised firm, unknown instrument,
unknown or inaccessible exchange ID, incompatible or invalid amendment,
capacity limit, and invalid [inbound sequence], respectively. Reject carries
the request template and its supplied Order ID field. Transport errors may
close the stream without a reply.

## [Sequencing], publication and memory

See [order-entry latency notes](order-entry-latency.md) for the hot-path review
and the layout and specialization experiments.

The [redesign decisions](https://docs.google.com/document/d/16YkcHgexLb4-eBLsT93cQI0PLOQ6L3OCbQpH6GUTkQ8/edit)
describe the trade-offs. The current TCP implementation has one [ingress] actor,
one writer for all configured [books] and a separate market encoder.

1. BlueZone frames TCP input and places eligible requests in [frame-completion
   order] on one [Simplx] pipe. A batch contains consecutive frames from one
   connection and ends before an earlier-ranked frame from another connection.
   A [socket slot] becomes reusable when a return `Retired` [Event] follows all its
   private output. See [order-entry ingress](#order-entry-ingress).
2. The gateway decodes one frame, checks its session and assigns a
   [global command number] to each order request or disconnect. It prepares
   the full change and counts every [private reply] by destination, including
   the Ack and both sides of a self-match. It checks sequence space,
   [disconnect reservations] and the number of market updates.
3. Before mutation the gateway stages both output chains in Simplx
   `Event::BufferedPipe` storage. It commits the [plan] once, encodes private
   replies in [replay] history, copies them into the reserved Events and
   flushes the chains before decoding another frame. A business rejection
   uses one private [credit] and leaves the book unchanged. There is no
   decoded-command [FIFO] or retry of a blocked plan.
4. The [publisher] consumes each `MarketEvent` inside its handler. It assigns
   [feed sequences] and encodes directly into the final TCP frame storage.
   An `EncodedEvent` releases that range to BlueZone. BlueZone also copies
   private Event bytes to its own socket storage. Both paths return credits
   only after a complete frame is sent, including any short-write retries.

Event arrays use the same batch as their envelope. Each output chunk holds
at most 128 records. Ordinary private Events reserve space for the largest
encoded reply (145 bytes) plus routing metadata. Receivers discard all
references before their handlers return. Credits bound in-flight frames,
including unsent bytes, but Simplx can still allocate additional [Event pages].
Flush makes work eligible for transfer at the batch boundary. It does not guarantee delivery in that turn.
See [private reply reservation and filling](../src/order_transport.hpp),
[market update staging and publication](../src/workers.cpp),
[worker Event layouts](../src/worker_events.hpp) and
[acceptance controls](../tests/acceptance/README.md#test-controls).

**Overload during qualification.** If a selected input batch, a private
destination or the publisher lacks credits, the exchange stops with a
diagnostic on standard error. A request that needs market output before
the [subscriber] is ready also hits this condition. The failing command
cannot mutate the book. A later failure in delivery cannot undo an
execution. The diagnostic reports `last_committed` (command committed),
`last_published` (command flushed for publication) and `market_sent`
(complete feed frames sent to TCP). These are different milestones.

Each sending actor registers a Simplx undelivered handler for every critical
Event it sends. A return identifies the Event and sender in the fatal diagnostic
and halts the exchange. For a returned market batch the diagnostic also names
its original command, first feed sequence and update count. Other commands can
commit before the sender observes the return. The supervisor reports the final
[watermarks] after the worker threads join. Successful delivery needs no extra
acknowledgement or per-command delivery check.

A private connection that stalls for 30 seconds closes and uses normal
disconnect recovery. A market send that detects loss or stalls for 30
seconds ends the run. An idle feed can detect loss on its next write.

On SIGTERM or SIGINT, each TCP actor records any frame still partly written
when it closes its sockets. If a live private reply or market update has an
unsent suffix, the supervisor exits with status 1 and reports the stream
sequence, byte offset and final watermarks. The private diagnostic identifies
the first affected socket slot. The check covers frames for which the local
kernel accepted a prefix. Once it accepts the final byte, the frame is complete
for this check.

The [matcher](../include/compute_trade/matcher.hpp) records one command (`CommandKind`)
in each `MatchPlan`. Each entry in `changes` describes the effect on one displayed
order (`BookChangeKind`). For example, a new buy for 70 units against two sells of 50
units each at the same price removes the first sell and reduces the second to 30.
The buyer receives two fills. The buy never rests, so it generates no Add.

Each `MatchFill` contains two `MatchFillParty` snapshots. After the first execution,
the first seller has 0 units left and the buyer has 20. After the second, the
second seller has 30 left and the buyer has 0. [send_fill()](../src/app.cpp) uses
these snapshots to send each side its own leaves under the same execution ID.

The market client sends Subscribe (template 1) and waits for Ready (2) at
sequence zero. BookUpdate (3) uses a 64-byte frame, including the same
two-byte TCP length and eight-byte SBE header as order entry. Its sequence
starts at one, and its command number links related changes. A Remove
carries zero remaining units. A Modify may carry a new price and priority
for the same order ID. The subscriber reconstructs the book from an empty
state and must discard it after a sequence gap or loss of the stream.
See the [market data] [schema](../schema/market-data.xml) for field order and
types and the [subscriber](../tools/market_subscriber.py) for a reader.

The Actor allocator holds book records and price and ID indexes across
requests. Disconnect records have their own reserved lifetime through
confirmation, independent of the transient Event batches.
BlueZone periodically samples the cumulative command count. Verbose
diagnostics are available only when the explicitly local Unix control
socket is enabled.

## Disconnect and replay

When a session closes, the matcher cancels its remaining live orders at
the disconnect command's place in the global sequence. Other sessions'
orders and completed executions stand. Each live order reserves future
notice capacity. Full fills and requested cancels release the reservation.
Disconnect transfers the reservation to a compact Kill record. The matcher
assigns its [private sequence] and hands records to the BlueZone actor in
bounded batches. If the handoff is full, ready records remain in reserved
storage. The BlueZone copy remains until client confirmation.

Every configured session has an independent private sequence and ordinary
reply history. The history keeps the newest messages up to its limit
and records each encoded reply before sending. Logon supplies the largest
private sequence already processed. The exchange sends Logon Ack then
retained messages in private sequence order. A missed ordinary reply that
aged out is reported as an inclusive gap. The client records unknown
outcomes and receives remaining messages, including unconfirmed notices.
BlueZone encodes Logon replies and newly constructed replay frames and sends
them alongside the saved, already encoded ordinary replies. A ReplayComplete marker
precedes processing new requests on that connection.

Compute Trade schema 1, version 1 uses the same TCP and SBE envelope as
order entry and these fixed bodies, with no repeating groups.

| Template | Body fields in wire order | Meaning |
| --- | --- | --- |
| 200 Confirm | `sequence` (uint32) | Client has accounted for private messages through this sequence, including recorded gaps |
| 201 [ReplayGap] | `first_sequence`, `last_sequence` (uint32 each) | Inclusive missing sequence range in replay order |
| 202 ReplayComplete | `sequence` (uint32) | End of replay at the private frontier, including when replay is empty |

The inbound application sequence starts at one and resumes immediately
after the last client sequence returned in Logon Ack. A client can confirm
the largest accounted-for private sequence once it has recorded gaps and
processed replay.
Confirmations free retained notice capacity. After an interrupted replay,
reconnect with the largest processed sequence and use the sequence numbers
to identify duplicates. The [injector] emits a JSON report for incomplete
recovery. An exchange restart starts new session state and private history.
See the [injector's recovery client](../src/injector.cpp) and
[independent test codec](../tests/acceptance/extensions.py).

## Order-entry ingress

**Priority rule.** For an eligible order-entry session, the priority of a
complete SBE request is the [RX timestamp] of the packet that first makes every
TCP byte through the end of that frame contiguous at the named exchange ingress.
Equal timestamps use packet order on that interface's single [receive queue].
Frames completed by the same packet on one stream use TCP byte order.
For example, if A sends all but its last byte, B completes an order, and A then
finishes, B has priority. A packet that fills a TCP gap can complete several
frames at once. Logon and replay retain their existing eligibility gate.
Requests held during recovery can compete once intake reopens. A local close
is a lifecycle event sequenced behind its staged frames and the observed
ingress boundary when BlueZone handles it.

**Implementation.** The BlueZone transport installs a filtered Linux packet
socket before opening the order [listener]. It records TCP byte ranges from SYN,
checks retransmitted overlaps, and retains the packet rank of each advance of
the contiguous prefix. This lets it see a competing complete frame even while
that session is below its socket-readiness threshold. The rotating TCP service
loop frames the bytes Linux actually delivers. Before dispatch BlueZone checks
them against the observed bytes and releases only the next eligible prefix.
The gateway receives ordinary `InputEvent` batches and remains the sole
book writer. The packet timestamp serves arbitration. The existing SBE
`BookInTime` field still uses the gateway clock sample.
[Packet observation] and dispatch are implemented in [ingress_order.cpp](../src/ingress_order.cpp) and [order_transport.cpp](../src/order_transport.cpp).

**Physical ingress.** Select a dedicated local IPv4 address with `--bind` and
its NIC with `--ingress-interface`. The exchange needs `CAP_NET_RAW` in the
listener's network namespace. Configure one active RX queue, disable receive
packet steering and aggregation (GRO, hardware GRO and LRO), and enable hardware
RX timestamping for all packets. Startup checks these settings. Keep the path
and settings fixed while trading. Run member traffic directly to that address
using ordinary in-band TCP and an MTU that avoids IP fragmentation. A physical
NIC must supply a raw hardware timestamp for every sequenced packet. Missing
or regressing timestamps, capture drops, conflicting bytes, or exhausted
observation capacity halt the exchange. If a ranked frame holds up other work
and TCP service cannot supply it for 30 seconds, the exchange also halts.
This deadline never allows a later order to overtake it.
Qualify queue order, driver timestamp
behaviour, capture headroom and latency on the intended NIC under load.
[Linux timestamping](https://docs.kernel.org/networking/timestamping.html)

**Local testing.** The default `lo` interface supplies kernel software RX
timestamps to the same sequencer. The two [ingress history limits](#configured-limits)
bound BlueZone memory independently of the gateway's in-flight frame credits.
The acceptance fixture checks socket service order separately from the
private execution report. [Frame-completion test](../tests/acceptance/README.md#frame-completion-priority)

## Configured limits

Start from the [sample exchange configuration](../config/local.json). It
contains `instruments`, `sessions` and a `limits` object. Configure one to
32 instruments and one to 32 session identities. Each session has a unique
`logical_access_id` and `partition_id` pair and one to 16 distinct entries
in its `firms` allowlist. Instrument IDs range from 1 to 4,294,967,294, with
no duplicates. Session identifier fields allow zero and reserve their all-ones
numeric nulls. Firm names use one to eight non-NUL ASCII bytes.

Missing limit keys use the defaults below. Socket slots are bounded by twice
the configured session count plus four. Input storage is 4,096 bytes per
connection and the largest supported frame is 256 bytes. See the [configuration parser](../src/app_config.hpp) for
the hard maximum accepted for each override.

| Configuration | Default | Effect |
| --- | --- | --- |
| `live_orders_total` | 1024 | Global live index and book limit |
| `live_orders_per_session` | 64 | Live orders and maximum disconnect removal work per session |
| `active_prices` | 512 | Active [price levels] across instruments and sides |
| `matching_max_fills` | 16 | Maximum maker fills per order or amendment |
| `reply_slots_per_session` | 64 | Private frames in flight or pending TCP delivery per connection |
| `ordinary_replay_capacity` | 128 | Newest ordinary messages retained per session |
| `notice_slots` | 2048 | Live reservations plus unconfirmed disconnect notices |
| `notice_handoff_slots` | 4 | In-flight notice batches |
| `notice_batch_size` | 32 | Maximum records per notice batch |
| `publication_capacity` | 1024 | Market updates from admission to complete TCP send |
| `ingress_window_bytes` | 262144 | Maximum per-flow distance from dispatched bytes to the furthest observed byte, including TCP gaps |
| `ingress_packet_slots` | 4096 | Maximum combined outstanding completion marks and disjoint out-of-order ranges per flow |
| `inbound_slots_per_connection` | 64 | Complete frames staged or dispatched and still unconsumed |
| `receive_frames_per_connection_turn` | 4 | Frames BlueZone can hand off per connection per turn |
| `decode_frames_per_connection_turn` | 4 | Additional per-connection cap on frames selected by BlueZone |
| `decode_frames_per_turn` | 32 | Aggregate BlueZone dispatch cap per turn |
| `commands_per_turn` | 32 | Additional aggregate cap on frames dispatched per BlueZone turn |
| `replies_per_connection_turn` | 8 | Private replies BlueZone can send per connection per turn |

Set these values in `limits` at startup. The old `command_queue_capacity`
setting has no effect. The inbound default increased from four to 64 to
allow several dispatches in flight without pausing intake. Tune it against
measured bursts. Each BlueZone poll uses the smaller receive/decode limit
per connection and the smaller decode/command limit overall. Every selected
frame counts, even a session message. A close travels as a separate Event.
On a failed private write BlueZone stages eligible complete frames in its
receive buffer and dispatches them in rank order before the close.
Simplx can deliver multiple batches in one matcher iteration, so these
settings do not cap work per receiving iteration.

The publication capacity must accommodate the maximum single-command batch.
For a session trading with its own resting orders, a [sweep] of `N` makers
needs `1 + 2N` free private credits. Allow for earlier unsent replies too.
An order that exceeds a business limit on live orders, prices, sweep depth
or notice reservations receives a Reject if its reply fits. An internal
output shortage halts the run. See the
[optional occupancy log](redzone.md#backpressure-observations) and
[paced workload guide](workloads.md) for sizing evidence.

[arena]: glossary.md#arena
[ring]: glossary.md#ring
[gateway]: glossary.md#gateway
[matcher]: glossary.md#matcher
[actors]: glossary.md#actor
[Order entry]: glossary.md#order-entry
[Optiq]: glossary.md#optiq
[session]: glossary.md#session
[Logical Access ID]: glossary.md#logical-access-id
[OE Partition ID]: glossary.md#partition-id
[Logon]: glossary.md#logon
[executing firms]: glossary.md#firm
[exchange Order ID]: glossary.md#exchange-order-id
[amendment]: glossary.md#cancel-replace
[instrument]: glossary.md#instrument
[Client Order ID]: glossary.md#client-order-id
[resting order]: glossary.md#resting-order
[maker]: glossary.md#maker
[limit order]: glossary.md#limit-order
[crossing]: glossary.md#crossing
[SBE]: glossary.md#sbe
[frame]: glossary.md#frame
[BlueZone]: glossary.md#bluezone
[Ack]: glossary.md#ack
[Fill]: glossary.md#fill
[Kill]: glossary.md#kill
[Reject]: glossary.md#reject
[ticks]: glossary.md#tick
[leaves]: glossary.md#leaves
[disconnect Kill notices]: glossary.md#disconnect-notice
[Book IN]: glossary.md#book-in-time
[Trade Time]: glossary.md#trade-time
[inbound sequence]: glossary.md#inbound-sequence
[Sequencing]: glossary.md#sequenced
[ingress]: glossary.md#ingress
[books]: glossary.md#book
[frame-completion order]: glossary.md#frame-completion-priority
[Simplx]: glossary.md#simplx
[socket slot]: glossary.md#socket-slot
[Event]: glossary.md#event
[global command number]: glossary.md#command-sequence
[private reply]: glossary.md#private-reply
[disconnect reservations]: glossary.md#notice-reservation
[plan]: glossary.md#match-plan
[replay]: glossary.md#replay
[credit]: glossary.md#credit
[FIFO]: glossary.md#fifo
[publisher]: glossary.md#publisher
[feed sequences]: glossary.md#market-sequence
[Event pages]: glossary.md#event-page
[subscriber]: glossary.md#subscriber
[watermarks]: glossary.md#watermark
[market data]: glossary.md#market-data
[private sequence]: glossary.md#private-sequence
[ReplayGap]: glossary.md#replay-gap
[injector]: glossary.md#injector
[RX timestamp]: glossary.md#rx-timestamp
[receive queue]: glossary.md#rx-queue
[listener]: glossary.md#listener
[Packet observation]: glossary.md#packet-observation
[price levels]: glossary.md#price-level
[sweep]: glossary.md#sweep
[slot]: glossary.md#slot
[hole]: glossary.md#hole
[holes]: glossary.md#hole
[cursor]: glossary.md#cursor

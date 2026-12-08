# Exchange architecture and limits

The [README](../README.md) covers startup and the sample client. The source
comments describe function contracts in the [gateway](../src/app.cpp),
[matcher](../include/compute_trade/matcher.hpp),
[order transport](../src/order_transport.cpp) and [worker actors](../src/workers.cpp).

## Order entry and ownership

An Optiq session is identified by the Logical Access ID and OE Partition ID
in Logon. The access has an allowlist of executing firms. A firm owns the
orders it enters and may cancel or amend via any session on which it is
authorised. Each order retains its original session for disconnect handling.
An exchange Order ID is unique during the run and is stable across a
successful amendment. Cancel and amend look it up by instrument, side and
firm. When both IDs are present the exchange Order ID takes precedence.
Requests addressed only by Original Client Order ID are rejected.

Each resting order records its instrument, side, maker price, remaining
quantity, executed quantity, priority, firm and original session. A limit
order executes at the best eligible resting price, oldest first at that
price. It may consume multiple makers and leave a resting remainder.
An amendment supplies the new total quantity including earlier executions.
An unchanged price and no increase in total quantity preserve priority. A
price change or size increase gets fresh priority and executes immediately
when crossing.
The new total must exceed executed quantity. Rejected changes leave the
original live order intact. Side and order type are fixed.

## TCP contract

The supported Optiq envelope contains an inclusive frame length followed by
the fixed block length, template ID, schema ID and version. Each is a
little-endian 16-bit value. The Optiq subset uses schema 0 and version 354.
The gateway assembles fragmented frames and processes coalesced frames.
A frame with invalid length, layout, or a template unexpected in the
connection's current state closes that connection. Supported layouts include
NewOrder (01), Ack (03), Fill (04), Kill (05), CancelReplace (06), Reject (07),
CancelRequest (12) and Logon
(100 through 102). Optional groups carry their v354 headers and are empty
in the supported workflow. The selected segment is continuous lit limit
trading. Use instrument IDs configured for this run and prices in integer
ticks. [Optiq OEG SBE specification](https://connect.euronext.com/sites/default/files/it-documentation/Optiq%20OEG%20SBE%20Messages%20-%20Interface%20Specification%20-%20Euronext%20Cash%20and%20Derivatives%20Markets%20-%20External%20-%20v5.354.0.pdf)

Each application request admitted to the command FIFO produces one Ack, Kill
or Reject carrying its Client Order ID. Ack Type identifies entry or replace.
The Ack includes the exchange ID, submitted total quantity, symbol, side, limit price,
priority and the executed-on-entry flags. Fill (04) identifies each side's
order and execution, maker price, execution quantity and leaves after that
fill. Private fills and disconnect Kill notices carry the signed numeric
null Client Order ID. Kill reason 1 identifies requested cancellation and
11 identifies automatic cancellation on disconnect. Sequence numbers describe
the private stream, including unsolicited messages. The request response
precedes any fills routed to the same session for that command.

Book IN and Trade Time are UTC epoch times in nanoseconds drawn from clock
samples published by BlueZone. A successful live request keeps the Book IN
sample observed at decode, even if it waits in the queue. A disconnect takes
its sample before committing its removals. A trading command uses one
post-commit sample for both sides of all its fills. Reject Book IN Time and
unmeasured optional gateway transport timings use their numeric nulls.
Clock samples can repeat or move backwards after a clock correction.
Use sequence numbers for stream ordering.

Reject Error Code is local to this exchange. Values 1 through 7 indicate
invalid or unsupported request, unauthorised firm, unknown instrument,
unknown or inaccessible exchange ID, incompatible or invalid amendment,
capacity limit, and invalid inbound sequence, respectively. Reject carries
the request template and its supplied Order ID field. Transport errors may
close the stream without a reply.

## Sequencing, publication and memory

See [order-entry latency notes](order-entry-latency.md) for the hot-path review
and the layout and specialization experiments.

BlueZone owns the TCP sockets. It passes framed bytes to the matcher
through per-connection queues. The matcher sequences application requests
and detected disconnects in a global FIFO. With no earlier work or output
backpressure, decode, book mutation and response encoding can share one
Simplx iteration. See the [acceptance controls](../tests/acceptance/README.md#test-controls)
for the observations used to check that path.

The matcher plans exact book and output changes before applying them. It
checks live order, price and sweep limits, notice reservations, complete
private reply space, and publication credits. A temporary shortage at the
head pauses matching while output drains. Later requests remain queued.
Intake pauses if the command queue fills. A private socket that makes no
write progress for 30 seconds closes. A market write that detects subscriber
loss or remains blocked for 30 seconds ends the run. An idle feed can detect
a lost subscriber on the next write.

The matching worker converts its planned book changes directly into
immutable handoff slots and sends their indexes through Simplx Events.
The publisher assigns consecutive market sequence numbers, encodes the
frames and releases them to the BlueZone socket actor. BlueZone returns
publication credits after sending complete frames.

The market client sends Subscribe (template 1) and waits for Ready (2) at
sequence zero. BookUpdate (3) uses a 64-byte frame, including the same
two-byte TCP length and eight-byte SBE header as order entry. Its sequence
starts at one, and its command number links related changes. A Remove
carries zero remaining units. A Modify may carry a new price and priority
for the same order ID. The subscriber reconstructs the book from an empty
state and must discard it after a sequence gap or loss of the stream.
See the [market data schema](../schema/market-data.xml) for field order and
types and the [subscriber](../tools/market_subscriber.py) for a reader.

The Actor allocator holds book records and price and ID indexes across
requests. Simplx Events carry temporary handoff metadata. Bounded
publication and disconnect arrays hold the records referred to by Events.
The writer can reuse handoff slots when the receiving actor releases them.
BlueZone periodically samples the cumulative command count. Verbose
diagnostics are available only when the explicitly local Unix control
socket is enabled.

## Disconnect and replay

When a session closes, the matcher cancels its remaining live orders at
the disconnect command's place in the global sequence. Other sessions'
orders and completed executions stand. Each live order reserves future
notice capacity. Full fills and requested cancels release the reservation.
Disconnect transfers the reservation to a compact Kill record. The matcher
assigns its private sequence and hands records to the BlueZone actor in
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
| 201 ReplayGap | `first_sequence`, `last_sequence` (uint32 each) | Inclusive missing sequence range in replay order |
| 202 ReplayComplete | `sequence` (uint32) | End of replay at the private frontier, including when replay is empty |

The inbound application sequence starts at one and resumes immediately
after the last client sequence returned in Logon Ack. A client can confirm
the largest accounted-for private sequence once it has recorded gaps and
processed replay.
Confirmations free retained notice capacity. After an interrupted replay,
reconnect with the largest processed sequence and use the sequence numbers
to identify duplicates. The injector emits a JSON report for incomplete
recovery. An exchange restart starts new session state and private history.
See the [injector's recovery client](../src/injector.cpp) and
[independent test codec](../tests/acceptance/extensions.py).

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
connection and the largest supported frame is 256 bytes. A full queue applies
TCP backpressure. See the [configuration parser](../src/app_config.hpp) for
the hard maximum accepted for each override.

| Configuration | Default | Effect |
| --- | --- | --- |
| `live_orders_total` | 1024 | Global live index and book limit |
| `live_orders_per_session` | 64 | Live orders and maximum disconnect removal work per session |
| `active_prices` | 512 | Active price levels across instruments and sides |
| `matching_max_fills` | 16 | Maximum maker fills per order or amendment |
| `command_queue_capacity` | 128 | Waiting commands in the global FIFO |
| `reply_slots_per_session` | 64 | Unsent private frame slots per connection |
| `ordinary_replay_capacity` | 128 | Newest ordinary messages retained per session |
| `notice_slots` | 2048 | Live reservations plus unconfirmed disconnect notices |
| `notice_handoff_slots` | 4 | In-flight notice batches |
| `notice_batch_size` | 32 | Maximum records per notice batch |
| `publication_capacity` | 1024 | Outstanding immutable market updates |
| `inbound_slots_per_connection` | 4 | Complete inbound frames buffered per connection |
| `receive_frames_per_connection_turn` | 4 | Frames BlueZone can hand off per connection per turn |
| `decode_frames_per_connection_turn` | 4 | Frames the matcher can decode per connection per turn |
| `decode_frames_per_turn` | 32 | Total frames the matcher can decode per turn |
| `commands_per_turn` | 32 | Commands the matcher can retire per turn |
| `replies_per_connection_turn` | 8 | Private replies BlueZone can send per connection per turn |

Set these values in `limits` at startup. Capacity controls buffering, while
per-turn budgets control how much work an actor does before yielding. The
[RedZone backpressure log](redzone.md#backpressure-observations) can help
identify which limit the workload is reaching.

The maximum single-command publication batch must fit the configured
publisher capacity. Orders beyond a logical order, sweep, reply-per-command,
price or notice limit receive a rejection before book mutation. Retries use
the next inbound sequence and a suitable request identifier. Exhausting an
identifier or hitting an internal invariant stops the run. Operating rates
and sustained backlog evidence are reported by the paced workload runner.

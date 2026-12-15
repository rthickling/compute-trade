# Glossary

A dagger (†) after a term in a source comment points here. Each entry links to the implementation and a guide that uses the term in context.

## Ack

The private acknowledgement that a new order or a [cancel-replace](#cancel-replace) request was accepted. It
echoes the [client order ID](#client-order-id) and gives the [exchange order ID](#exchange-order-id). Any [fills](#fill) for the same [session](#session)
follow it.
[`Template::Ack`](../include/compute_trade/optiq.hpp#L28) · [TCP contract](architecture.md#tcp-contract)

## Actor

A [Simplx](#simplx) object that owns state and handles messages on its assigned thread. For example,
the [gateway](#gateway) handles incoming orders on the [matcher](#matcher) CPU.
[`tredzone::Actor`](https://github.com/rthickling/simplx/blob/afe6a481344c21dcd5f30cc3057f22e59406f695/include/trz/engine/actor.h#L91) · [Sequencing and publication](architecture.md#sequencing-publication-and-memory)

## Arena

The matcher's pre-sized array of resting-order [slots](#slot). It holds `live_orders_total + 1`
slots, allocated when the matcher starts. Each slot stores the [exchange order ID](#exchange-order-id),
[priority](#price-time-priority), remaining and executed quantity, [firm](#firm), and entry [session](#session).
The extra slot is for an order that rests in the same commit that removes other orders.
Each price level holds a contiguous run of these slot indices. The [sweep](#sweep)
reads that run from the best price. Commit copies each live order into its slot.
[`OrderSlot`](../include/compute_trade/matcher.hpp#L153) · [Matcher memory layout](architecture.md#matcher-memory-layout)

## Ask

An order to sell, or its quoted price. The best ask is the lowest price at which a seller
has units available.
[`Side::Sell`](../include/compute_trade/types.hpp#L28) · [Prepared-book examples](debug-scenarios.md#choose-a-starting-book)

## Backpressure

A build-up of work when the next stage consumes it more slowly than it arrives.
Outstanding replies and market updates use [credits](#credit). If the exchange lacks the output
credits required for a command, it halts before changing the [book](#book).
[`BackpressureLog`](../src/backpressure.hpp#L20) · [Backpressure measurements](redzone.md#backpressure-observations)

## Bid

An order to buy, or its quoted price. The best bid is the highest price at which a buyer
still wants units.
[`Side::Buy`](../include/compute_trade/types.hpp#L28) · [Prepared-book examples](debug-scenarios.md#choose-a-starting-book)

## BlueZone

The worker on a general-purpose CPU that handles order and market sockets, copies
[disconnect notices](#disconnect-notice) and samples statistics. Several [actors](#actor) share this thread.
[`Workers::add_actors`](../src/workers.cpp#L507) · [RedZone operation](redzone.md)

## Book

Short for *order book*. The resting buy and sell orders for an [instrument](#instrument), grouped by side
and price. One matcher holds the books for all configured instruments.
[`Matcher`](../include/compute_trade/matcher.hpp#L141) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Book change

An addition, modification or removal of one displayed order (`BookChangeKind`). One matcher command (`CommandKind`) can produce zero or more
changes, published in the order the matcher planned them.
[`BookChange`](../include/compute_trade/matcher.hpp#L82) · [Sequencing and publication](architecture.md#sequencing-publication-and-memory)

## Book IN Time

The exchange timestamp carried by successful [private replies](#private-reply). A live request uses the
clock sample available when decoded. A disconnect uses the sample taken before its
removals are committed.
[`Message::book_in_time`](../include/compute_trade/optiq.hpp#L111) · [TCP contract](architecture.md#tcp-contract)

## Cancel-replace

An amendment to an existing order that keeps its exchange order ID. The new quantity
includes units already executed. Changing the price or increasing the remaining quantity
gives the order fresh priority.
[`Matcher::prepare_replace`](../include/compute_trade/matcher.hpp#L655) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Client order ID

The number a client supplies to identify a request and match it to its reply. A client can
issue several requests about the same exchange order ID.
[`Message::client_order_id`](../include/compute_trade/optiq.hpp#L101) · [TCP contract](architecture.md#tcp-contract)

## Command sequence

The exchange-wide number the gateway assigns to each order request or disconnect before
applying it. All market updates from that command carry that number.
[`Gateway::execute`](../src/app.cpp#L370) · [Sequencing and publication](architecture.md#sequencing-publication-and-memory)

## CPU affinity

The set of [logical CPUs](#logical-cpu) on which Linux allows a thread to run. Pinning a worker narrows
its affinity to its assigned CPU.
[`current_affinity`](../src/app_config.hpp#L232) · [CPU selection](redzone.md#choose-cpus)

## CPU placement

The assignment of the matcher, [publisher](#publisher) and [BlueZone](#bluezone) workers to specific Linux CPUs.
Startup selects the CPUs from the options and host topology. The placement file records
where the workers actually started.
[`choose_cores`](../src/app_config.hpp#L244) · [CPU selection](redzone.md#choose-cpus)

## Credit

Room for one more item in a bounded transport path. An input credit returns when the
gateway consumes a [frame](#frame). A private-reply or market-update credit returns when TCP accepts
the last byte of its frame.
[`Slot`](../src/order_transport.hpp#L48) · [Sequencing and publication](architecture.md#sequencing-publication-and-memory)

## Crossing

An order crosses when its limit allows a trade with the opposite side. A buy crosses an
[ask](#ask) at or below its limit. A sell crosses a [bid](#bid) at or above its limit.
[`Matcher::plan_sweep`](../include/compute_trade/matcher.hpp#L700) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Cursor

A remembered index into one price’s [FIFO](#fifo) run. `tomb_at` names the earliest known
[hole](#hole). `compact_from` names the index where a bounded compaction continues. The
all-ones value `no_slot` means that index is unknown. The cursor moves back when a cancel
proves an earlier hole. An unknown cursor stays unknown: the next cancel can sit further
along than a hole the cursor has lost. Compaction that then starts past that hole reaches
the tail and sets the dead count to zero, so the hole leaves the count.
[`Level::tomb_at`](../include/compute_trade/matcher.hpp#L183) · [Matcher memory layout](architecture.md#matcher-memory-layout)

## Disconnect notice

A private [Kill](#kill) reporting that the exchange cancelled a [resting order](#resting-order) when its entry
session disconnected. The exchange retains the notice for [replay](#replay) until the client confirms
it.
[`NoticeRecord`](../include/compute_trade/workers.hpp#L38) · [Disconnect and replay](architecture.md#disconnect-and-replay)

## Ephemeral port

A TCP port number chosen by the kernel when the exchange requests port zero. The READY
line reports the actual port so clients can connect.
[`app_io::listener`](../src/app_io.hpp#L70) · [Run guide](../README.md#run)

## Event

A typed message sent from one Simplx actor to another. For example, an `InputEvent`
carries complete [order-entry](#order-entry) frames to the gateway. The receiving actor consumes the
batch-owned data inside its handler.
[`Actor::Event`](https://github.com/rthickling/simplx/blob/afe6a481344c21dcd5f30cc3057f22e59406f695/include/trz/engine/actor.h#L1954) · [Sequencing and publication](architecture.md#sequencing-publication-and-memory)

## Event page

A block of memory from which Simplx allocates [Events](#event) and their payloads. A burst can need
fresh pages even when the number of outstanding frames stays within its credit limit.
[`Burst allocation probe`](../tools/event_page_positive_control.cpp#L27) · [Event page measurement](redzone.md#fresh-event-pages-during-a-stalled-notice-burst)

## Exchange market mechanism

Optiq† code for the trading model of an instrument†. This exchange admits only continuous
trading (`continuous_trading` / EMM 1) on the lit book†. See the
[TCP contract](architecture.md#tcp-contract).
[`Message::emm`](../include/compute_trade/optiq.hpp) ·
[`optiq::continuous_trading`](../include/compute_trade/optiq.hpp)

## Exchange order ID

The identifier the matcher gives an accepted new order. It stays with the order through
fills and amendments. Cancel and replace requests use it to find the order.
[`BookOrder::order_id`](../include/compute_trade/matcher.hpp#L55) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Execution ID

The number identifying one trade. The [maker](#maker) and [taker](#taker) receive separate fills with the same
execution ID and their respective order IDs.
[`Message::execution_id`](../include/compute_trade/optiq.hpp#L130) · [TCP contract](architecture.md#tcp-contract)

## FIFO

First in, first out. At one price the matcher takes units from the order at the front of
the queue first. An order that earns fresh priority joins the tail. The queue is a run of
[slot](#slot) indices in a fixed span. When that run reaches the end of the span, the next
order reuses the index freed by a head removal. Removing the newest order retreats the
tail. Removing an order from the middle of the run leaves a [hole](#hole).
[`Matcher::Level`](../include/compute_trade/matcher.hpp#L172) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Fill

One execution between a resting maker and an incoming taker, at the maker’s price. Each
side receives a private Fill for the traded quantity with its own order ID and [leaves](#leaves).
[`MatchFill`](../include/compute_trade/matcher.hpp#L96) · [TCP contract](architecture.md#tcp-contract)

## Firm

The trading entity that owns an order. A session can act for the firms on its configured
allowlist. The gateway maps each eight-byte wire name to a small internal firm ID.
[`FirmID`](../include/compute_trade/types.hpp#L16) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Frame

One complete protocol message in a TCP byte stream. Its leading two-byte length counts the
whole message, including the length itself. A single read may contain part of a frame or
several frames.
[`optiq::Frame`](../include/compute_trade/optiq.hpp#L135) · [TCP contract](architecture.md#tcp-contract)

## Frame-completion priority

The rule that orders eligible requests by the packet that first makes all stream bytes
through the frame’s end contiguous. Equal timestamps use receive-queue order, then byte
order for frames completed together on one stream.
[`TcpWorker::sequence`](../src/order_transport.cpp#L292) · [Order-entry ingress](architecture.md#order-entry-ingress)

## Gateway

The actor that decodes order-entry frames, checks sessions and [firms](#firm), sequences commands
and calls the matcher. It also arranges private replies and publication of the resulting
[book changes](#book-change).
[`Gateway`](../src/app.cpp#L299) · [Sequencing and publication](architecture.md#sequencing-publication-and-memory)

## Hole

A [FIFO](#fifo) index that still lies in a price’s live run and stores `no_slot` instead of
an arena [slot](#slot). The order at that index was removed. Cancelling the head drops
leading holes by advancing the head. A hole with a live order ahead of it stays until
compaction slides later live indices over it, or until holes at the tail are trimmed. The
level’s `dead` count is the number of holes in the run. When holes outnumber live orders,
the command rewrites at most 16 indices.
[`Matcher::Level`](../include/compute_trade/matcher.hpp#L172) · [Matcher memory layout](architecture.md#matcher-memory-layout)

## Housekeeping

General-purpose work such as socket I/O, statistics and Linux background tasks. In [RedZone](#redzone)
runs this work belongs on the CPUs outside the two reserved cores. BlueZone runs on one of
those CPUs.
[`run_app`](../src/app.cpp#L1318) · [CPU selection](redzone.md#choose-cpus)

## Inbound sequence

A session’s count of client order requests, starting at one. Logon Ack reports the last
accepted inbound number so the client can continue on reconnect.
[`Session::received`](../src/app.cpp#L115) · [Disconnect and replay](architecture.md#disconnect-and-replay)

## Ingress

The point where order-entry traffic reaches the exchange, and the path that delivers
complete requests to the gateway. The selected network interface supplies packet arrival
order.
[`ingress::PacketObserver`](../src/ingress_order.hpp#L74) · [Order-entry ingress](architecture.md#order-entry-ingress)

## Injector

The example order-entry client. It logs on as a configured session, submits requests and
reads private replies. On reconnect it can also process replay.
[`ct_injector`](../src/injector.cpp#L673) · [Run guide](../README.md#run)

## Instrument

The asset an order buys or sells. Each configured numeric ID identifies a GPU model with
its own bids and asks. Orders for different instruments cannot match. The matcher keeps one
directory entry per configured id, holding that id and its bid and ask [price directories](#price-directory).
[`InstrumentBook`](../include/compute_trade/matcher.hpp#L256) · [Configured limits](architecture.md#configured-limits)

## Kill

The private order-entry message reporting a cancellation. Reason 1 means a requested
cancel, and reason 11 means automatic cancellation on disconnect.
[`Template::Kill`](../include/compute_trade/optiq.hpp#L30) · [TCP contract](architecture.md#tcp-contract)

## Leaves

The quantity still open on an order. If an order for ten units trades three, its leaves
are seven. Each Fill reports the leaves immediately after that execution.
[`Message::leaves`](../include/compute_trade/optiq.hpp#L109) · [TCP contract](architecture.md#tcp-contract)

## Level 3

[Market data](#market-data) that identifies each individual order. A [subscriber](#subscriber) can reconstruct the book,
including queue priority, by applying every Add, Modify and Remove from the start of the
feed.
[`Level3`](../tools/market_subscriber.py#L16) · [Sequencing and publication](architecture.md#sequencing-publication-and-memory)

## Limit order

An instruction to buy up to a maximum price or sell down to a minimum price. It trades
against eligible opposite-side orders first. Any unfilled quantity can rest at the limit
price.
[`optiq::limit_order`](../include/compute_trade/types.hpp#L24) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Liquidity

Units currently available to trade. For a buy order, eligible liquidity is the quantity
resting on the sell side at prices the buyer’s limit permits.
[`Matcher::plan_sweep`](../include/compute_trade/matcher.hpp#L700) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Listener

A socket that accepts new connections at a bound endpoint. The exchange has separate TCP
listeners for order entry and market data. Its optional local control listener uses a Unix
socket path.
[`app_io::listener`](../src/app_io.hpp#L70) · [Run guide](../README.md#run)

## Logical access ID

One of the two identifiers a client sends at [logon](#logon). Together with the order-entry
[partition ID](#partition-id) it selects the configured session and its permitted firms.
[`SessionKey`](../src/app_config.hpp#L24) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Logical CPU

A hardware thread that Linux can schedule work on, identified by a CPU number. A [physical
core](#physical-core) can expose more than one logical CPU when simultaneous multithreading is enabled.
[`Cores`](../src/app_config.hpp#L184) · [CPU selection](redzone.md#choose-cpus)

## Logon

The first order-entry handshake. The client identifies its session and supplies its last
processed [private sequence](#private-sequence) so the exchange can replay any outstanding replies before
taking new orders.
[`Gateway::logon`](../src/app.cpp#L572) · [Disconnect and replay](architecture.md#disconnect-and-replay)

## Loopback

The host-local network interface, normally named `lo`. The default exchange binds to
`127.0.0.1` and uses kernel software [receive timestamps](#rx-timestamp) on this interface.
[`AppOptions::ingress_interface`](../include/compute_trade/app.hpp#L18) · [Order-entry ingress](architecture.md#order-entry-ingress)

## Maker

The resting order that supplies units to a trade, or the participant that entered it. Its
price sets the execution price.
[`MatchFill::maker`](../include/compute_trade/matcher.hpp#L97) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Market data

The public stream of changes to displayed orders. The publisher encodes each change and
BlueZone sends it to the subscriber, which can rebuild the book.
[`MarketUpdate`](../include/compute_trade/workers.hpp#L25) · [Sequencing and publication](architecture.md#sequencing-publication-and-memory)

## Market sequence

The consecutive number for one update on the public feed. Ready announces zero and the
first update is one. A subscriber that misses a number must discard its reconstructed
book.
[`market_wire::encode`](../src/market_wire.hpp#L49) · [Sequencing and publication](architecture.md#sequencing-publication-and-memory)

## Match plan

The matcher’s proposed result for one command, including fills, book changes and
reservation changes, or a rejection reason. Preparation leaves the book untouched. Commit
applies an accepted plan.
[`MatchPlan`](../include/compute_trade/matcher.hpp#L115) · [Sequencing and publication](architecture.md#sequencing-publication-and-memory)

## Matcher

The sole writer of the order books. It finds opposite-side orders by price and time,
prepares the result of a command and applies the accepted changes.
[`Matcher`](../include/compute_trade/matcher.hpp#L141) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Normalized

Converted from the wire message to the fields the matcher uses. For example, the gateway
supplies the internal [session index](#session-index) and firm ID alongside the order’s price and quantity.
[`MatchCommand`](../include/compute_trade/matcher.hpp#L41) · [Sequencing and publication](architecture.md#sequencing-publication-and-memory)

## Notice lane

A reusable batch slot for handing disconnect notices from the matcher to BlueZone. Once
BlueZone has copied a batch the lane can be reused, even while its notices await
confirmation.
[`NoticeLane`](../src/workers.cpp#L94) · [Disconnect and replay](architecture.md#disconnect-and-replay)

## Notice reservation

Capacity set aside for a future disconnect notice when an order rests. A full fill or
explicit cancel releases it. A disconnect uses it to retain the cancellation for the
client.
[`MatchPlan::needs_reservation`](../include/compute_trade/matcher.hpp#L121) · [Disconnect and replay](architecture.md#disconnect-and-replay)

## Acceptance control

A local Unix domain socket that lets tests inspect the exchange and force conditions
such as [backpressure](#backpressure) while orders still arrive over TCP. The test driver
supplies the socket path with `--acceptance-control`. Leaving the path empty disables
the interface. RedZone runs reject a non-empty path.
[Control protocol](../tests/acceptance/README.md#test-controls) · [Test driver](../tests/acceptance/driver.py)

## Observation

A measurement or diagnostic record of what the running exchange actually did. The startup
options can write worker CPU and thread IDs to a [placement](#cpu-placement) file or expose snapshots and
event history through the local acceptance-control socket.
[`AppOptions`](../include/compute_trade/app.hpp#L14) · [`Diagnostics`](../src/diagnostics.hpp#L17) · [Acceptance controls](../tests/acceptance/README.md#test-controls)

## Optiq

Euronext’s trading platform and the name used here for its order-entry protocol. The
exchange implements a subset of version 354 of the Order Entry Gateway (OEG) messages.
Wire layouts come from the [v354 binary schema](#v354-binary-schema).
[`optiq::Template`](../include/compute_trade/optiq.hpp#L26) · [TCP contract](architecture.md#tcp-contract)

## Order entry

The private TCP interface clients use to log on, submit, amend or cancel orders, and
receive replies about their orders.
[`TcpWorker`](../src/order_transport.cpp#L86) · [TCP contract](architecture.md#tcp-contract)

## Packet observation

Recording TCP byte ranges and their receive timestamps at the order-entry interface.
BlueZone uses these records to rank complete frames and checks them against the bytes read
from each client socket.
[`PacketObserver`](../src/ingress_order.hpp#L74) · [Order-entry ingress](architecture.md#order-entry-ingress)

## Partition ID

The order-entry partition number in Logon. The exchange looks up the pair of [logical
access ID](#logical-access-id) and partition ID to identify a session.
[`SessionKey::partition`](../src/app_config.hpp#L25) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Physical core

A hardware execution core in a processor. Two Linux CPU numbers can refer to threads on
the same physical core. RedZone checks both the processor package and core ID when
separating workers.
[`physical_core`](../src/app_config.hpp#L189) · [CPU selection](redzone.md#choose-cpus)

## Price directory

The index of active [price levels](#price-level) on one side of an
[instrument](#instrument). A `std::flat_map` stores prices from worst to best.
The [sweep](#sweep) starts at the last entry, the highest bid or lowest ask.
[`PriceDirectory`](../include/compute_trade/matcher.hpp#L192) · [Matcher memory layout](architecture.md#matcher-memory-layout)

## Price level

All resting orders for one instrument on one side at one price. The matcher keeps a [FIFO](#fifo)
queue there and removes the level when the queue empties.
[`Matcher::Level`](../include/compute_trade/matcher.hpp#L172) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Price-time priority

The matching rule that takes the best eligible price first, then the oldest queue position
at that price. A same-price size reduction keeps the position. Repricing or increasing the
quantity gives fresh priority.
[`Matcher::prepare_replace`](../include/compute_trade/matcher.hpp#L655) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Private reply

A message for a particular order-entry session, such as an [Ack](#ack), Fill, Kill or [Reject](#reject). A
firm’s private execution details travel on this stream.
[`order_transport::Reply`](../src/order_transport.hpp#L38) · [TCP contract](architecture.md#tcp-contract)

## Private sequence

A session’s outbound number for an ordinary reply or a disconnect notice. The client
reports how far it has processed this stream when it reconnects.
[`Gateway::private_sequence`](../src/app.cpp#L662) · [Disconnect and replay](architecture.md#disconnect-and-replay)

## Publisher

The actor that assigns [market sequences](#market-sequence) and encodes book changes into [Level 3](#level-3) updates on
its own CPU. BlueZone sends the encoded frames to the subscriber.
[`Workers::Impl::Publisher`](../src/workers.cpp#L175) · [Sequencing and publication](architecture.md#sequencing-publication-and-memory)

## RedZone

The exchange’s isolated real-time mode. The matcher and publisher each run on a reserved
physical core with Linux [SCHED_FIFO](#sched_fifo) scheduling at priority 10. BlueZone handles I/O on a
separate [housekeeping](#housekeeping) CPU.
[`run_app scheduling setup`](../src/app.cpp#L1357) · [RedZone operation](redzone.md)

## Reject

A private reply that identifies the failed request and gives a reason, such as an unknown
instrument or an order exceeding a business limit. The rejected order request makes no
change to the book.
[`Template::Reject`](../include/compute_trade/optiq.hpp#L32) · [TCP contract](architecture.md#tcp-contract)

## Replay

Delivery of retained private replies and disconnect notices when a session reconnects. The
exchange resumes after the client’s last processed private sequence and sends
ReplayComplete before admitting new requests.
[`Gateway::stage_replay`](../src/app.cpp#L513) · [Disconnect and replay](architecture.md#disconnect-and-replay)

## Replay gap

An inclusive range of private sequence numbers whose ordinary replies have aged out of
retained history. The exchange reports the range in a ReplayGap message during recovery.
[`Template::ReplayGap`](../include/compute_trade/optiq.hpp#L38) · [Disconnect and replay](architecture.md#disconnect-and-replay)

## Resting order

A live order with unfilled units waiting in the book. It can trade against a later
incoming order, be amended or cancelled, or be removed when its original session
disconnects.
[`BookOrder`](../include/compute_trade/matcher.hpp#L54) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## RX queue

Receive queue. The network interface places incoming packets here. The exchange requires
one queue so packet order can break ties between equal receive timestamps.
[`check_interface`](../src/ingress_order.cpp#L111) · [Order-entry ingress](architecture.md#order-entry-ingress)

## RX timestamp

Receive timestamp. The arrival time attached to an incoming packet. Physical interfaces
must supply hardware timestamps. [Loopback](#loopback) uses software timestamps from Linux.
[`Arrival::nanoseconds`](../src/ingress_order.hpp#L24) · [Order-entry ingress](architecture.md#order-entry-ingress)

## SBE

Simple Binary Encoding. An SBE header identifies the message layout (template), fixed
block length, schema and version so the receiver can interpret the bytes. Both TCP
interfaces use it. Order entry selects schema 0 and version 354 from the
v354 binary schema†.
[`optiq::offset::envelope`](../include/compute_trade/optiq_offsets.hpp#L11) · [TCP contract](architecture.md#tcp-contract)

## SCHED_FIFO

Linux’s real-time, first-in, first-out scheduling policy. In RedZone mode the matcher and
publisher run at priority 10 under this policy.
[`real_time`](../src/app.cpp#L1311) · [CPU selection](redzone.md#choose-cpus)

## Sequenced

Given a definite position relative to other work. The gateway sequences trading commands
and disconnects across sessions before the matcher changes the book. Private replies and
public updates each have their own sequence numbers.
[`Gateway::execute`](../src/app.cpp#L370) · [Sequencing and publication](architecture.md#sequencing-publication-and-memory)

## Session

A configured trading identity selected by logical access ID and partition ID. A TCP
connection attaches to that identity at logon. Orders remember their entry session, and
the identity’s private history survives a reconnect.
[`Session`](../src/app.cpp#L108) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Session index

The small, zero-based number assigned to a configured session inside the exchange. The
matcher uses it to track an order’s entry session across connections.
[`SessionIndex`](../include/compute_trade/types.hpp#L18) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Simplx

The C++ runtime that starts the exchange’s worker threads, runs its actors and transfers
Events between them.
[`tredzone::Engine`](https://github.com/rthickling/simplx/blob/afe6a481344c21dcd5f30cc3057f22e59406f695/include/trz/engine/engine.h#L316) · [Build guide](../README.md#build-and-test)

## Slot

One resting order in the [arena](#arena), addressed by a 32-bit index. A price’s [FIFO](#fifo)
stores those indices in priority order. `no_slot`, with every bit set, names no order: the
end of a free list, or a [hole](#hole) in a FIFO run. A [socket slot](#socket-slot) is the
transport record for one accepted connection.
[`OrderSlot`](../include/compute_trade/matcher.hpp#L153) · [Matcher memory layout](architecture.md#matcher-memory-layout)

## SMT sibling

Another logical CPU on the same physical core when simultaneous multithreading (SMT) is
enabled. A RedZone worker needs its core’s other hardware threads offline.
[`choose_cores`](../src/app_config.hpp#L244) · [CPU selection](redzone.md#choose-cpus)

## Socket slot

A reusable transport record for one accepted connection. It tracks input and output in
flight. BlueZone can reuse it after the gateway has retired the previous connection’s
replies. An arena [slot](#slot) is a resting order in the matcher.
[`order_transport::Slot`](../src/order_transport.hpp#L48) · [Sequencing and publication](architecture.md#sequencing-publication-and-memory)

## Subscriber

The market-data client. It sends Subscribe, waits for Ready, then applies each numbered
order update to a local copy of the book.
[`Level3 subscriber`](../tools/market_subscriber.py#L16) · [Run guide](../README.md#run)

## Sweep

The matching pass that takes units from successive makers, best price first, until the
incoming order is filled or no eligible units remain. If completing the sweep would exceed
the configured fill limit, the matcher rejects the entire command.
[`Matcher::plan_sweep`](../include/compute_trade/matcher.hpp#L700) · [Prepared-book examples](debug-scenarios.md#choose-a-starting-book)

## Taker

The incoming or amended order that executes against one or more resting makers. Any
quantity left over can become a resting order itself.
[`MatchFill::taker`](../include/compute_trade/matcher.hpp#L98) · [Order entry and ownership](architecture.md#order-entry-and-ownership)

## Tick

The smallest price step on the integer scale for an instrument. For example, an ask at 101
is one tick above an ask at 100.
[`MatchCommand::price`](../include/compute_trade/matcher.hpp#L48) · [TCP contract](architecture.md#tcp-contract)

## Trade Time

The timestamp of a fill, sampled from the BlueZone clock after the matcher commits. Both
sides of all fills from the same command receive the same time.
[`Message::time`](../include/compute_trade/optiq.hpp#L110) · [TCP contract](architecture.md#tcp-contract)

## v354 binary schema

Euronext’s Optiq Order Entry Gateway SBE definition for version 354. It names each
template’s fixed block and the byte width of every repeating-group entry. The exchange
encodes schema ID 0 and version 354 in the SBE header and keeps optional groups empty
while still writing those widths in the group headers.
[`optiq::group_width`](../include/compute_trade/optiq.hpp#L211) · [TCP contract](architecture.md#tcp-contract) · [Published XML](https://connect.euronext.com/sites/default/files/it-documentation/oeg_binary_sbe_input_354.xml)

## Watermark

The furthest position reached at one stage of a stream. For example, the exchange
separately records the last command committed, the last command flushed for publication
and the number of market frames sent.
[`AppState::last_committed`](../src/app.cpp#L226) · [Sequencing and publication](architecture.md#sequencing-publication-and-memory)

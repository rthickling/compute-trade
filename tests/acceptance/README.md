# Compute Trade acceptance tests

The standard CTest suite runs C++ [matcher] and [Simplx] [event] tests, [Optiq] startup
checks, and self-tests for the independent acceptance framework.
A new acceptance case starts a real exchange on [loopback] using [ephemeral ports]. The
Python client reads and writes the published wire format independently of the C++
codec. The reference model uses a scan and sort for matching and compares
ordered [fills], displayed [book] state, and reply semantics. A separate [subscriber]
reconstructs a [Level 3] book from the ordered updates.

## Build and run

Follow [Build and test](../../README.md#build-and-test) for the pinned
Simplx dependency, compiler requirements and sanitizer setup. The harness uses
bounded socket I/O, sends SIGTERM at teardown and includes child output if
shutdown fails. See the [fixture driver](driver.py).

The live specification suite is enabled by the acceptance preset and exercises
the exchange with real sockets. The framework self-tests check the independent
oracles and evidence validators with fixed fixtures.

```sh
CXX=g++-16 cmake --preset acceptance
cmake --build --preset acceptance --parallel
ctest --preset acceptance
cd tests
python3 -m acceptance.runner --list
python3 with_loopback.py python3 -m acceptance.runner --exchange ../build/acceptance/bin/ct_exchange \
    --case flow.publication_order
```

Add `-DSIMPLX_SOURCE_DIR=/absolute/path/to/simplx` at configure time for a
non-sibling dependency checkout. Use the same command with
`--group book`, `--group flow`, or `--group transport` to rerun a suite.
The live tests use TCP and a local Unix socket under ordinary scheduling.
The transport [placement] case requires three distinct [physical cores]
available to the exchange process.

### [Frame-completion priority]

Run `--case flow.frame_completion_priority` to check which of two buyers
gets the only resting unit. A sends all but its final byte. The
[loopback fixture](ingress.py) peeks at B's complete [SBE] [frame] on the exchange
side of its TCP connection before A sends that final byte. A temporary
`SO_RCVLOWAT` setting holds B out of socket readiness until the transport
reports A's input batch. The [case](cases_flow.py) then releases B, verifies
service order, and checks the matcher outcome against the private Fill.

B receives the only private Fill. The loopback run uses Linux software [RX
timestamps]. In acceptance diagnostics, `input_batch` reports which socket
was serviced, and `ingress_release` records the first frame's `rx_ns` and
`rx_packet` in each ordered handoff. The fixture requires Linux procfs and
permission for libc `pidfd_getfd` to duplicate a socket from its child process.

The companion `flow.interleaved_input_batch` case verifies that A1 and A2
from one TCP read are dispatched on either side of B when their completion
order is A1, B, A2. The [stream unit test](../ingress_order_test.cpp)
exercises ties, gap filling, sequence wrap, conflicting bytes and capacity
limits with deterministic packet histories.
[Exchange priority rule](../../docs/architecture.md#order-entry-ingress)

## Coverage

| Area | Automated check |
| --- | --- |
| Wire and framing | Independent golden bytes for supported [v354 binary schema](../../docs/glossary.md#v354-binary-schema) messages and [session]-control frames, malformed headers and groups, mandatory [logon], fragmented input, coalesced requests, ordered replies, short writes, retry and reconnect after a partial [Ack] |
| Matching and ownership | Exact [price/time] order, partial fills, price [sweeps], separate [instruments], stale IDs, selected [amendment] rules, [exchange-ID] precedence, request reference echo, [firm] authorisation across sessions, and two fixed-seed tests |
| Limits and ordering | Price and [live-order] capacity, atomic refusal above the sweep bound, immediate execution, exact-fit multi-chunk sweep, diagnosed halt on [ingress], reply or publication exhaustion |
| Disconnect and [replay] | Command-order disconnect, original session provenance across firms, notices and reservations, saturated handoff, ordinary-reply eviction, retained fills, replay-before-new-work, interrupted replay and confirmation |
| Level 3 | Reconstruct after normal commands and disconnect, compare with the matcher, and invalidate the view on a missing update |
| Runtime | Compare the worker and actual Simplx loop counter at decode start, match and encoded Ack. Check [BlueZone] socket I/O placement and the [market-data] Simplx Event handoff |
| Later run evidence | Verify regenerated traces, paced-run accounting, matched experimental work, and [RedZone] host and trace evidence |

The [wire fixtures](test_wire.py) are fixed vectors derived from the
v354 binary schema†
([published XML](https://connect.euronext.com/sites/default/files/it-documentation/oeg_binary_sbe_input_354.xml)).
The [order-entry] [codec](wire.py) and [replay extension codec](extensions.py)
are independent of the production encoder.

## Interfaces exercised by the suite

The fixture starts the exchange with ephemeral TCP ports and a temporary
[sample-format configuration](../../docs/architecture.md#configured-limits).
It uses two instruments and five session identities, including two
partitions under the same [Logical Access ID]. Each case can override limits
to exercise a specific capacity or pressure condition.

```text
ct_exchange --bind 127.0.0.1 --port 0 --market-port 0 \
  --config /path/to/exchange.json --acceptance-control /path/to/control.sock
```

The fixtures exercise the exchange's [TCP contract](../../docs/architecture.md#tcp-contract),
[private replay](../../docs/architecture.md#disconnect-and-replay) and
[market data stream](../../docs/architecture.md#sequencing-publication-and-memory).
The [Level 3 oracle](level3.py) consumes the received deltas and compares its
book to exchange snapshots and the [reference matcher](reference.py).

## Test controls

The Unix socket is an explicit test interface, available through
`--acceptance-control`. Its requests and responses are newline-terminated
JSON. Each request has an `operation`. A successful response is
`{"ok":true,"result":...}`. An operation that cannot complete within its
deadline returns an error. Use bounded recording and keep diagnostics out of
performance runs. Tests use control barriers to trigger states while sending
real requests through the TCP [gateway].

- `gate` sets a named gate, with `value` and optional `logical_access_id`
  and `partition_id`. `publication_credits` limits available update slots.
  `fail_staging` injects a pre-commit failure after both output chains are ready.
  `misroute_market_event=true` routes subsequent committed market batches to
  the order TCP [actor], which has no market handler. The
  [undelivered Event case](cases_transport.py) checks the exchange exits on
  the Simplx return and reports the delivery [watermarks] described in the [architecture guide](../../docs/architecture.md#sequencing-publication-and-memory).
  `private_send_bytes` gives the selected session a byte budget, preserving
  offsets and producing retryable [backpressure] after the budget is consumed.
  `market_frame_prefix_bytes` caps how many bytes of the current market update
  may reach TCP until the gate is cleared with `null`. The shutdown cases read
  the actual prefix on the client socket before signaling the live exchange.
  They check the exit status and [shutdown diagnostic](../../docs/architecture.md#sequencing-publication-and-memory).
  `private_send` and `notice_copy` pause their
  respective work when false. `replay_send_through` permits replay through
  an inclusive [private sequence] and holds later replay and its completion.
  It leaves Logon Ack eligible. A null numeric gate value removes the override.
- `wait` takes `event`, a `match` map and `timeout_ms`. It checks retained
  test events first and returns the matching event object. Field names match
  those of the Python cases. `event_index` increases globally and allows
  tests to verify ordering across actors.
- `snapshot` returns the live `orders` as market records without
  `action`, `sequence`, or `command_sequence`. It also returns
  `last_committed` and `last_published` command positions. Separate notice
  counters track current and peak occupied slots, current and peak outstanding handoffs, ready records
  waiting for a slot and IDs for batches in flight.
- `placement` returns `workers`. A worker has a `role`, `cpu` and
  `thread_id` as a Linux thread ID. Exchange roles used in the portable
  test are `gateway_matcher`, [`publisher`](../../docs/glossary.md#publisher), `statistics`,
  `disconnect_replay`, and `order_transport`. The last three roles share
  a single BlueZone thread.
- `statistics` reports the sampled completed-command count, fully sent market
  updates, copied notices and publisher activity. `publisher_callbacks` counts
  the startup callback and each payload handler when diagnostics are enabled.

The [injector] recovery case invokes `ct_injector --replay-only` with the
session's `--logical-access`, `--partition`, and `--firm` in addition to
the host and port. Its `--recovery-state` file supplies the last processed
private sequence and pending [Client Order IDs]. Its `--report-json` output
records gaps, unknown Client Order IDs, received disconnect Order IDs and
the new processed frontier. This checks the application's own recovery report.

Overload cases require the exchange to exit on its own with status 1 and a
single matching error. They check the last successful command positions
described in the [architecture](../../docs/architecture.md#sequencing-publication-and-memory).

Command events include `command_sequenced` and `command_complete`. They identify commands by `command_sequence`, session
and per-request Client Order ID. A [sequenced] disconnect has
`kind="disconnect"`. Completion includes every ordered fill and the number
of market updates. A reject that leaves the book untouched has an empty
fill list and zero updates. Background events include notice-batch copy and
release, [private reply] readiness, notice confirmation, replay request and
replay completion. A replay request marks `resuming=true` for a returning
identity. See the
[flow cases](cases_flow.py) and [transport cases](cases_transport.py) for field
filters and capacity overrides.

Iteration records in `command_complete.stages` are keyed by
`decode_started`, `book_applied` and `ack_encoded`. The retained
`frame_complete` key is an alias for `decode_started` on the matcher.
Each record contains `thread_id`, `cpu` and `iteration`, read from the
actual executing worker and Simplx per-core loop counter. All three stages
of a completed request share one matcher iteration. `input_batch` records
the first frame number, count and BlueZone iteration at dispatch. The
burst cases check that each command completes before the next is sequenced.
`input_buffered`, `private_write_blocked` and `private_frame_written`
identify the BlueZone transport thread and CPU. BlueZone emits
`private_frame_written` after sending the final byte, including any retries.
The test uses global event indices to order these events across cores. `market_event_received`
records thread and CPU IDs across the actual Simplx Event handoff.

## Verify run evidence

From `tests`, validate a RedZone run using a manifest with the recorded
host state and the text output of `trace-cmd report`. Capture the scheduling
and IRQ trace from before startup through load to see both dedicated workers
scheduled. Worker placement includes the test client and subscriber. The
validator requires actual effective [affinity], real-time policy for the two
RedZone workers and offline sibling threads. Record movable interrupt
affinities and explain residual threads and interrupts observed on those CPUs.
Kernel, power settings, number of completed commands and build/run IDs
identify the [observations].

```sh
python3 -m acceptance.hardware --capture placement.json
python3 -m acceptance.hardware --verify redzone-manifest.json scheduler-irq.txt
```

Use the capture output as the manifest's `host` section. The manifest also
records any verified cgroup v2 isolated CPUs and a `notice_burst` observation
at the largest permitted live-order count with the notice reader delayed.
Record fresh backing allocation from Simplx's Event allocator on each
sending RedZone core, the separate BlueZone count, probe and sample losses, notice capacity,
previously unconfirmed notices, effective live-order limit and handoff peaks.
A recycled page is distinct from a fresh allocation.
The [hardware fixture](test_framework.py) shows the manifest fields.

From the repository root, verify the workload and matcher artifacts with the
evidence checker. Use reproducibly generated inputs and measurements from the
actual build. These checks require the run artifacts as inputs.

```sh
python3 tests/acceptance/evidence.py workload --trace frozen.json \
  --regenerated regenerated.json --runs paced-runs.json
python3 tests/acceptance/evidence.py matcher --runs matcher-runs.json
```

The [evidence validator](evidence.py) documents the JSON record formats.
Paced-load runs include exchange diagnostics for work verification. Collect
cache-source evidence separately from matcher timing and sanitizer runs.
See the [workload guide](../../docs/workloads.md#reproduction) and
[matcher benchmark](../../docs/matcher-benchmark.md).

[matcher]: ../../docs/glossary.md#matcher
[Simplx]: ../../docs/glossary.md#simplx
[event]: ../../docs/glossary.md#event
[Optiq]: ../../docs/glossary.md#optiq
[loopback]: ../../docs/glossary.md#loopback
[ephemeral ports]: ../../docs/glossary.md#ephemeral-port
[fills]: ../../docs/glossary.md#fill
[book]: ../../docs/glossary.md#book
[subscriber]: ../../docs/glossary.md#subscriber
[Level 3]: ../../docs/glossary.md#level-3
[placement]: ../../docs/glossary.md#cpu-placement
[physical cores]: ../../docs/glossary.md#physical-core
[Frame-completion priority]: ../../docs/glossary.md#frame-completion-priority
[SBE]: ../../docs/glossary.md#sbe
[frame]: ../../docs/glossary.md#frame
[RX timestamps]: ../../docs/glossary.md#rx-timestamp
[session]: ../../docs/glossary.md#session
[logon]: ../../docs/glossary.md#logon
[Ack]: ../../docs/glossary.md#ack
[price/time]: ../../docs/glossary.md#price-time-priority
[sweeps]: ../../docs/glossary.md#sweep
[instruments]: ../../docs/glossary.md#instrument
[amendment]: ../../docs/glossary.md#cancel-replace
[exchange-ID]: ../../docs/glossary.md#exchange-order-id
[firm]: ../../docs/glossary.md#firm
[live-order]: ../../docs/glossary.md#resting-order
[ingress]: ../../docs/glossary.md#ingress
[replay]: ../../docs/glossary.md#replay
[BlueZone]: ../../docs/glossary.md#bluezone
[market-data]: ../../docs/glossary.md#market-data
[RedZone]: ../../docs/glossary.md#redzone
[order-entry]: ../../docs/glossary.md#order-entry
[Logical Access ID]: ../../docs/glossary.md#logical-access-id
[gateway]: ../../docs/glossary.md#gateway
[actor]: ../../docs/glossary.md#actor
[watermarks]: ../../docs/glossary.md#watermark
[backpressure]: ../../docs/glossary.md#backpressure
[private sequence]: ../../docs/glossary.md#private-sequence
[injector]: ../../docs/glossary.md#injector
[Client Order IDs]: ../../docs/glossary.md#client-order-id
[sequenced]: ../../docs/glossary.md#sequenced
[private reply]: ../../docs/glossary.md#private-reply
[affinity]: ../../docs/glossary.md#cpu-affinity
[observations]: ../../docs/glossary.md#observation

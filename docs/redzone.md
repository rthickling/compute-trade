# [RedZone] operation on Linux

RedZone reserves two [physical cores]. [Simplx] runs the [matcher] and market
[publisher] on those cores with [`SCHED_FIFO`](../doc/glossary.md#sched_fifo) priority 10. The [BlueZone]
worker runs under ordinary Linux scheduling on a separate [housekeeping]
core, where it handles both TCP streams, [disconnect notice] copying and
statistics. See [exchange architecture](architecture.md#sequencing-publication-and-memory)
for the data path and [TCP contract](architecture.md#tcp-contract) for
timestamp semantics.

## Choose CPUs

Inspect the host with `lscpu -e=CPU,CORE,SOCKET,ONLINE`. Use [logical CPU]
numbers everywhere. The exchange checks that RedZone workers sit on different
physical cores (including socket identity).

`isolcpus=domain` keeps CPUs out of load balancing. A process launched on
housekeeping CPUs can still explicitly pin its workers to isolated CPUs
that are online and available in its effective cgroup cpuset. The exchange
requests that [placement] itself. When RedZone CPUs are omitted on the
exchange command line, it looks for isolated online candidates and checks
their effective [affinity] at startup. [Linux CPU isolation guide](https://docs.kernel.org/admin-guide/cpu-isolation.html#scheduler-domain-isolation)

The [layout tool](../tools/redzone_layout.py) uses the two existing online
isolated CPUs when auto-selecting both RedZone workers and exactly two such
CPUs are available. It otherwise derives defaults from non-boot physical
cores. Its output includes both the current housekeeping set and the
primaries expected after `nosmt`.

Override with arguments or `REDZONE_MATCHER`, `REDZONE_PUBLISHER`, and
`REDZONE_BLUE`. The tool can print JSON, the kernel command-line fragment,
or shell assignments.

```sh
python3 tools/redzone_layout.py
python3 tools/redzone_layout.py --cmdline
eval "$(python3 tools/redzone_layout.py --export)"
```

## just recipes

RedZone recipes live in [`redzone.just`](../redzone.just) and are imported by
the root justfile. From the repository root:

| Recipe | Purpose |
| --- | --- |
| `just redzone-layout` | Show the selected CPUs and suggested cmdline |
| `just redzone-grub` | Install a GRUB menu entry for that layout |
| `just redzone-preflight` | Write layout + status under `build/redzone/` |
| `just redzone-exchange` | Build release and launch with `--redzone` |
| `just redzone-subscribe` | Pin the market [subscriber] to housekeeping |
| `just redzone-placement` | Verify the running exchange against its startup placement file |
| `just redzone-stop` | Stop exchange/subscriber and restore saved IRQ/workqueue files |
| `just redzone-reboot` | `redzone-stop`, then reboot to the default GRUB entry |

CPU overrides are positional, for example `just redzone-layout 14 12 10`, or
set the `REDZONE_*` environment variables. `just redzone-exchange` also accepts
`config`, `mode`, `port`, and `market_port`.

Typical isolated run after a RedZone boot:

```sh
just redzone-preflight
just redzone-exchange          # terminal A
just redzone-subscribe         # terminal B
just redzone-placement
```

## Prepare an isolated boot

In the bootloader, boot once with these Linux kernel arguments. Replace `M`
and `P` with the matcher and publisher logical CPUs and `HK` with the
post-`nosmt` housekeeping primary list from `redzone_layout.py --cmdline`:

```text
nosmt isolcpus=domain,managed_irq,M,P nohz_full=M,P rcu_nocbs=M,P irqaffinity=HK
```

To install a selectable GRUB entry without changing the default boot:

```sh
just redzone-grub
```

Hold Shift/Esc if needed, then choose **Ubuntu … (Compute Trade RedZone)**.
The default menu entry remains ordinary Ubuntu.

After boot, confirm siblings are offline and the reserved CPUs are online:

```sh
lscpu -e=CPU,CORE,SOCKET,ONLINE
just redzone-preflight
```

The status includes kernel boot settings, the workqueue CPU mask, effective
IRQ targets and power settings. Where needed, move the global workqueue and
movable IRQs to the housekeeping set. Linux uses a comma-separated list of
indices and ranges for `smp_affinity_list`, and a hexadecimal bitmask for
the workqueue `cpumask`. Keep the previous values if making runtime changes
(for example under `build/redzone/workqueue.before` and
`build/redzone/irq-*.before` so `just redzone-stop` can restore them).

```sh
eval "$(python3 tools/redzone_layout.py --export)"
mkdir -p build/redzone
cat /sys/devices/virtual/workqueue/cpumask > build/redzone/workqueue.before
printf '%s\n' "$housekeeping_mask" | sudo tee /sys/devices/virtual/workqueue/cpumask
cat "/proc/irq/$irq/smp_affinity_list" > "build/redzone/irq-$irq.before"
printf '%s\n' "$housekeeping" | sudo tee "/proc/irq/$irq/smp_affinity_list"
```

Apply the IRQ change for each movable IRQ whose effective target includes
a reserved CPU. A managed or per-CPU interrupt may reject the write or
retain its effective target. Document any unavoidable residual IRQ with
the IRQ identity, reason and trace evidence. If `irqbalance` is active,
configure its exclusions or temporarily stop it and record its prior state.
Use a consistent power profile across compared runs and record its settings.

See the Linux kernel [CPU isolation guide](https://docs.kernel.org/admin-guide/cpu-isolation.html)
and [IRQ affinity documentation](https://docs.kernel.org/core-api/irq/irq-affinity.html)
for the kernel controls.

## Launch and record

The [loopback] recipes use software [RX timestamps]. The transient exchange
service grants packet-socket access to the exchange process. Physical NIC
qualification uses the [order-entry] [ingress] [settings](architecture.md#order-entry-ingress).

The equivalent manual launch follows.

```sh
eval "$(python3 tools/redzone_layout.py --export)"
workers="$PWD/build/redzone/workers.json"
mkdir -p build/redzone
rm -f "$workers"
sudo systemd-run --wait --pipe --collect --uid="$(id -u)" --gid="$(id -g)" \
  -p AmbientCapabilities=CAP_NET_RAW -p LimitRTPRIO=10 --working-directory="$PWD" \
  "$PWD/build/release/bin/ct_exchange" --config "$PWD/config/local.json" \
    --bind 127.0.0.1 --port 9000 --market-port 9001 \
    --core "$matcher_cpu" --publisher-core "$publisher_cpu" \
    --blue-core "$blue_cpu" --redzone --placement-file "$workers"
```

The placement file records the supervisor PID, the short-lived engine
startup thread and the three observed worker locations. By `READY`, the
startup thread has exited and its task entry has disappeared from `/proc`.
The supervisor remains on BlueZone. Use ordinary scheduling with
`--acceptance-control` for snapshots, gates or command traces. See the
[launch implementation](../src/app.cpp).

For `scenario-bench`, follow the RedZone [sweep] [procedure](matcher-benchmark.md#redzone-sweep-scenario).
That runner handles the market subscription. The separate subscriber command
below is for runs where the order-entry client leaves the feed to another process.

Start the [market-data] subscriber on housekeeping CPUs and wait for its
ready message before sending the first order. A stream is qualified to
reconstruct from the beginning of one run. Start a new exchange and
subscriber together after a gap or disconnect.

```sh
just redzone-subscribe
# or:
taskset -c "$housekeeping" python3 tools/market_subscriber.py --port 9001 --quiet &
subscriber_pid=$!
```

Pin the test client to housekeeping CPUs in the same way. While the client
and subscriber are active, inspect effective thread affinity and scheduler
policy using their PIDs and the running exchange. Add `--residual-irq`
once per recorded unavoidable IRQ if applicable.

```sh
just redzone-placement
# or:
python3 tools/redzone_status.py --strict --matcher "$matcher_cpu" \
  --publisher "$publisher_cpu" --blue "$blue_cpu" --placement "$workers" \
  --subscriber-pid "$subscriber_pid" --client-pid "$client_pid" > placement.json
```

A nonzero result identifies an invalid configuration or a placement file
whose thread IDs fail verification. The verifier checks that the workers
belong to the running process and that the startup thread has exited. The
`bluezone` row lists order transport, statistics and disconnect notice
copying as responsibilities of its single thread. The recipe writes the
verified report to `build/redzone/placement.json`. See the
[placement checker](../tools/redzone_status.py).

Capture scheduler and interrupt activity separately, beginning before
exchange startup and continuing during the loaded run. In a separate
terminal, choose a duration that covers startup and the workload.

```sh
sudo trace-cmd record -o redzone.dat -e sched:sched_switch \
  -e irq:irq_handler_entry -e irq:irq_handler_exit sleep 120
sudo trace-cmd report -i redzone.dat > scheduler-irq.txt
```

Review tasks scheduled and interrupts observed on the reserved CPUs. Record
task identities, event loss, trace interval and any residual interruption.
For a trace that includes startup, use `engine_startup_thread_id` from the
placement report to identify Simplx's pre-`READY` activity. If the trace
contains that thread on a reserved CPU during startup, record it in the
evidence manifest's `residual_threads` with that explanation.
Use the [test guide](../tests/acceptance/README.md) to qualify the captured
evidence. Trace collection and high-volume diagnostic controls add work,
so collect timing separately under equivalent placement. Shared last-level
cache, memory bandwidth, power management, firmware and kernel work can
still affect timing. Keep the evidence with the run and build IDs.

## [Backpressure] [observations]

Backpressure telemetry is compiled out by default. Build an instrumented
exchange separately and use its executable in the
[manual launch command](#launch-and-record).

```sh
CXX=g++-16 cmake --preset release -B build/backpressure \
  -DCOMPUTE_TRADE_BACKPRESSURE_TELEMETRY=ON
cmake --build build/backpressure --target ct_exchange
```

The instrumented build records peak outstanding publication [credits] and
[private replies] per [session]. At shutdown the supervisor writes a single
`backpressure_summary` JSON record to standard error. To use a file, set
`backpressure_log` at the top level of the exchange configuration. The
supervisor replaces the file at startup. The default build rejects a
`backpressure_log` path.

The matcher never waits for output space. Both builds report fatal
capacity failures on standard error, including the stage and available
credits. Use the [configuration reference](architecture.md#configured-limits)
to size for bursts and the [notes](architecture.md#sequencing-publication-and-memory) on [sequencing]
to interpret the last committed, published and sent positions.

## Fresh [Event pages] during a stalled notice burst

Use a dedicated GCC build to measure fresh [Event] backing allocations during
a stalled notice burst. The tool verifies the probe with a
[positive control](../tools/event_page_positive_control.cpp) before running
the exchange. It attributes allocations to Simplx's fresh-page branch using
GNU objdump, addr2line and a [linker wrapper](../tools/event_page_wrap.cpp).

```sh
CXX=g++-16 cmake -S . -B build/event-pages -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCOMPUTE_TRADE_EVENT_PAGE_PROBE=ON \
  -DSIMPLX_SOURCE_DIR=/absolute/path/to/pinned/simplx
cmake --build build/event-pages --parallel --target ct_exchange ct_event_page_probe
python3 tools/measure_event_pages.py --build build/event-pages \
  --output /path/to/new/event-page-run
```

The probe launches the exchange on loopback under ordinary scheduling. It
fills 1,024 [live order] reservations across 16 sessions while retaining
one older unconfirmed notice. With BlueZone copying paused it disconnects
all 16 sessions, observes four full handoff batches and 896 notices
waiting in reserved storage, and then checks all removals, [replay] and
confirmations. The timestamps delimit the burst after prefill. The report
records both RedZone CPUs and the BlueZone ingress CPU separately, capture losses,
binary hashes, inline call stacks and the pinned Simplx source revision.
Use this build for allocation evidence and a regular build for latency
measurement. It can run without hardware performance counter or tracing
privileges. See the [measurement script](../tools/measure_event_pages.py)
for the experiment and evidence fields.

## Rollback

Stop the client and any trace first. Then:

```sh
just redzone-stop      # stop exchange/subscriber and restore saved IRQ/workqueue files
just redzone-reboot    # also reboot into the default (non-RedZone) GRUB entry
```

`nosmt` / `isolcpus` / `nohz_full` only clear after a normal reboot. The
default GRUB entry is ordinary Ubuntu; the RedZone entry is opt-in.
After reboot, verify with `lscpu`, `/proc/cmdline` and the workqueue mask.

[RedZone]: ../doc/glossary.md#redzone
[physical cores]: ../doc/glossary.md#physical-core
[Simplx]: ../doc/glossary.md#simplx
[matcher]: ../doc/glossary.md#matcher
[publisher]: ../doc/glossary.md#publisher
[BlueZone]: ../doc/glossary.md#bluezone
[housekeeping]: ../doc/glossary.md#housekeeping
[disconnect notice]: ../doc/glossary.md#disconnect-notice
[logical CPU]: ../doc/glossary.md#logical-cpu
[placement]: ../doc/glossary.md#cpu-placement
[affinity]: ../doc/glossary.md#cpu-affinity
[subscriber]: ../doc/glossary.md#subscriber
[loopback]: ../doc/glossary.md#loopback
[RX timestamps]: ../doc/glossary.md#rx-timestamp
[order-entry]: ../doc/glossary.md#order-entry
[ingress]: ../doc/glossary.md#ingress
[sweep]: ../doc/glossary.md#sweep
[market-data]: ../doc/glossary.md#market-data
[Backpressure]: ../doc/glossary.md#backpressure
[observations]: ../doc/glossary.md#observation
[credits]: ../doc/glossary.md#credit
[private replies]: ../doc/glossary.md#private-reply
[session]: ../doc/glossary.md#session
[sequencing]: ../doc/glossary.md#sequenced
[Event pages]: ../doc/glossary.md#event-page
[Event]: ../doc/glossary.md#event
[live order]: ../doc/glossary.md#resting-order
[replay]: ../doc/glossary.md#replay

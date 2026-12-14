# [Matcher] benchmarks

See the [order-entry] [latency notes](order-entry-latency.md#measurements-to-run) for
the questions these measurements can help answer.

## Price directory comparison

The exchange and `ct_matcher_bench` both use the [flat-map price directory](architecture.md#matcher-memory-layout).
Commit `a9c4e66` retains both implementations for historical comparisons.

A separate in-process replay at that commit measured preparation and commit
for one instrument and three firms. Each trial ran on one isolated Ryzen 7 PRO
7840U core (CPU 12 or 14) with SMT disabled and `SCHED_FIFO` priority 10.
The book started with 512 levels per side and four orders per level. The
dense ladder had two ticks between prices. The sparse ladder spread the same
ranks across 128-tick bands with deterministic jitter.

The table gives the median per-run p99.9 in nanoseconds across 12 matched
pairs per price distribution. Each run measured 950,272 commands after warm-up.

| Command | Dense ring | Dense flat map | Sparse ring | Sparse flat map |
| --- | ---: | ---: | ---: | ---: |
| New | 1,668 | 466 | 1,693 | 420.5 |
| Cancel | 1,743.5 | 711.5 | 1,829 | 711.5 |
| Replace | 2,820 | 626 | 3,090.5 | 616.5 |
| Disconnect | 416 | 406 | 731.5 | 376 |

New, Cancel and Replace had lower p99.9 with the flat map in every pair.
Disconnect results varied. The advantage depended on depth and how often
commands opened or emptied levels. At 120 levels per side with the exchange's
default limits, Cancel and Disconnect p99.9 rose by about 4% with the flat map.
The allocator benchmark below exercises a different workload.

## In-process allocator benchmark

Build the release preset and select one permitted CPU.

```sh
CXX=g++-16 cmake --preset release
cmake --build --preset release --target ct_matcher_bench
python3 tools/run_matcher_bench.py --executable build/release/bin/ct_matcher_bench \
  --cpu 4 --orders 256 4096 32768 262144 --pairs 2 \
  --report matcher-exploration.json
python3 tests/acceptance/evidence.py matcher --runs matcher-exploration.json
```

The CPU number is an example. Check the current shell [affinity] with
`taskset -pc $$`. Run the same command with `--phase confirmation` and a
different report path for a fresh run after choosing the comparison. Add
`--figure matcher.svg` to generate the spread and paired differences if
Matplotlib is available. To regenerate the figure from a saved JSON or gzip
JSON report, use `python3 tools/run_matcher_bench.py --plot-report matcher-exploration.json --figure matcher.svg`.
Larger runs store every [fill] in the JSON evidence.

The [runner](../tools/run_matcher_bench.py) starts each trial in its own
process on the selected CPU and alternates the allocator order. Each
pair identifies the executable by SHA-256 and the workload by a digest
of its prefill and command pattern.

Every starting order is a one-unit sell at one price. A [sweep] executes against
the oldest [makers] and the same number of one-unit sell orders restores the
level. Each timed run rotates through the entire starting [FIFO] at least once.
Use `--fills 4` for a separate fixed-footprint run that changes the work per
sweep. The maximum accepted working-set value is 1,048,576 [live orders]. The
case value counts bytes in the live order records and excludes links, index
storage, and allocator metadata. Treat it as the approximate scale of the
live record working set.

The default `match` mode measures one sweep plus restoration, including
copying the ordered fills. Prefill and warm-up are outside the timed region.
TCP, [SBE], publication, [replay] and statistics are outside this experiment.
Raw samples are whole-batch times in nanoseconds. Divide by
`sweeps_per_sample` for time per sweep and restoration. Timer overhead is
recorded separately. The [benchmark implementation](../src/matcher_bench.cpp)
defines the timing boundaries and the [validator](../tests/acceptance/evidence.py)
checks work equivalence within each pair.

Run hardware observations separately. The generated report identifies the
ordinary scheduling configuration and records timings only. Allocator results
include both allocation/recycling and matcher traversal.

### Separate controls

```sh
python3 tools/run_matcher_bench.py --executable build/release/bin/ct_matcher_bench \
  --cpu 4 --mode prepare --fills 4 --orders 256 4096 32768 262144 \
  --pairs 2 --report matcher-prepare.json
python3 tests/acceptance/evidence.py matcher --runs matcher-prepare.json
python3 tools/run_matcher_bench.py --executable build/release/bin/ct_matcher_bench \
  --cpu 4 --mode recycle --fills 4 --orders 256 4096 32768 262144 \
  --pairs 2 --report matcher-recycle.json
python3 tests/acceptance/evidence.py matcher --runs matcher-recycle.json
```

`prepare` measures lookup and prospective fill copying without [book] mutation. Each preparation visits one price with exactly
`--fills` makers. The size sweep also changes the number of [instruments]
and indexed prices.

`recycle` measures allocation and recycling of a `std::list` node, the node the
alignment test builds. It holds depth constant. The chart reports time per recycled node.

The controls help locate which effects warrant a targeted experiment. Their
layouts and timed work differ from `match`, so subtracting the control timings
from the matcher totals would mix different work and cache histories.

### Current-book baseline

`baseline` times preparation and commit separately on the current book.
It runs four cases on one instrument. `touch` joins, reduces and cancels
one bid and one ask at an existing best bid and best ask. `take-1` lifts the
oldest ask. `sweep` lifts `--fills` asks at that price, and `sweep-churn`
cancels and reposts four interior asks before the same sweep. Prefill, churn
and replenishment are outside the timers. A sample sums the timed commands
repeated `--sweeps-per-sample` times.

```sh
just matcher-baseline
just matcher-baseline release 4
```

The first form builds the release bench and pins it to the first CPU the
shell may use. The second selects the preset and the CPU. `orders` must leave
four interior orders behind the swept prefix. The JSON report has
`prepare_samples_ns` and `commit_samples_ns` for each case.

### Recorded release runs

These historical measurements predate the flat map. Both runs used
`just matcher-baseline release 4` with a release build, CPU 4,
256 orders, 16 fills, 100 repetitions and 20 samples. Each sample sums those
repetitions. The figures are the median time per timed command after subtracting
the measured 30 ns timer overhead. Touch and take-1 sit on that clock floor.
This host had no isolated CPUs for the ring run.

| Case | Map-of-lists prepare | Map-of-lists commit | Ring prepare | Ring commit |
| --- | ---: | ---: | ---: | ---: |
| touch | 9 ns | 8 ns | 3 ns | below the overhead |
| take-1 | below the overhead | 1 ns | 2 ns | 1 ns |
| sweep | 127 ns | 380 ns | 100 ns | 230 ns |
| sweep-churn | 88 ns | 305 ns | 105 ns | 187 ns |

Each sweep visits 16 makers at one price. Commit of that sweep is about 24 ns
per maker on the map-of-lists book and about 14 ns per maker on the ring book.
On the ring book, prepare for the churned sweep matches the clean sweep.
The host setting `perf_event_paranoid=4` prevented instruction-cache
measurements during those runs.

## [RedZone] sweep scenario

Use [sweep-churn](../config/scenarios/sweep-churn.json) to compare end-to-end
order-entry latency on a pinned RedZone exchange. Three maker [sessions] seed
144 one-unit [asks] at 100 and 48 at 101. A fourth session sends buy orders
limited to 100, so the number of fills changes while the [crossing] price
stays fixed.

Start a fresh Release exchange with `just redzone-exchange` using the local
config and default ports. Run the benchmark in another terminal. The
[runner](../tools/sweep_scenario.py) opens the market subscription and uses
the exchange [placement] file to keep the client off the matcher and [publisher]
[physical cores]. See [RedZone launch and placement](redzone.md#launch-and-record)
to check the running exchange.

```sh
just scenario-bench sweep-churn 16 churn 10000 > sweep-churn-16.json
```

The recipe arguments are the scenario, fills per sweep, mode, and measured
sweep count. Use `1` for the single-fill control and `clean` to run only the
sweep and replenishment. In `churn` mode, a fixed seed selects four interior
orders at each price to cancel and repost before each sweep. Both modes
warm up for one best-level FIFO rotation and replenish each fill on its
original maker session. Start a fresh exchange for every case. Compare
builds at the same core placement, mode, fill count, and sample count. For
custom ports, see `python3 tools/sweep_scenario.py --help`.

The report records placement, p50 and p99 send-to-[ack] and send-to-last-fill
latency in nanoseconds, and evidence that the work matched. The timings
cover the client and exchange round trip, including TCP and reply decoding.
They exclude the churn, replenishment, and checks of maker fills and market
removals. The in-process benchmark above provides a separate view of matcher
work. Compare `maker_order_sha256` and `final_book` between runs of the same
case before comparing latency. The report captures the book at the end of
measurement, before the runner cancels its remaining orders and drains those
removals.

[Matcher]: glossary.md#matcher
[order-entry]: glossary.md#order-entry
[affinity]: glossary.md#cpu-affinity
[fill]: glossary.md#fill
[sweep]: glossary.md#sweep
[makers]: glossary.md#maker
[FIFO]: glossary.md#fifo
[live orders]: glossary.md#resting-order
[SBE]: glossary.md#sbe
[replay]: glossary.md#replay
[book]: glossary.md#book
[instruments]: glossary.md#instrument
[RedZone]: glossary.md#redzone
[sessions]: glossary.md#session
[asks]: glossary.md#ask
[crossing]: glossary.md#crossing
[placement]: glossary.md#cpu-placement
[publisher]: glossary.md#publisher
[physical cores]: glossary.md#physical-core
[ack]: glossary.md#ack

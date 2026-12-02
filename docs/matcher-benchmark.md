# Matcher allocator benchmark

Build the release preset and select one permitted CPU.

```sh
CXX=g++-16 cmake --preset release
cmake --build --preset release --target ct_matcher_bench
python3 tools/run_matcher_bench.py --executable build/release/bin/ct_matcher_bench \
  --cpu 4 --orders 256 4096 32768 262144 --pairs 2 \
  --report matcher-exploration.json
python3 tests/acceptance/evidence.py matcher --runs matcher-exploration.json
```

The CPU number is an example. Check the current shell affinity with
`taskset -pc $$`. Run the same command with `--phase confirmation` and a
different report path for a fresh run after choosing the comparison. Add
`--figure matcher.svg` to generate the spread and paired differences if
Matplotlib is available. To regenerate the figure from a saved JSON or gzip
JSON report, use `python3 tools/run_matcher_bench.py --plot-report matcher-exploration.json --figure matcher.svg`.
Larger runs store every fill in the JSON evidence.

The [runner](../tools/run_matcher_bench.py) starts each trial in its own
process on the selected CPU and alternates the allocator order. Each
pair identifies the executable by SHA-256 and the workload by a digest
of its prefill and command pattern.

Every starting order is a one-unit sell at one price. A sweep executes against
the oldest makers and the same number of one-unit sell orders restores the
level. Each timed run rotates through the entire starting FIFO at least once.
Use `--fills 4` for a separate fixed-footprint run that changes the work per
sweep. The maximum accepted working-set value is 1,048,576 live orders. The
case value counts bytes in the live order records and excludes links, index
storage, and allocator metadata. Treat it as the approximate scale of the
live record working set.

The default `match` mode measures one sweep plus restoration, including
copying the ordered fills. Prefill and warm-up are outside the timed region.
TCP, SBE, publication, replay and statistics are outside this experiment.
Raw samples are whole-batch times in nanoseconds. Divide by
`sweeps_per_sample` for time per sweep and restoration. Timer overhead is
recorded separately. The [benchmark implementation](../src/matcher_bench.cpp)
defines the timing boundaries and the [validator](../tests/acceptance/evidence.py)
checks work equivalence within each pair.

Run hardware observations separately. The generated report identifies the
ordinary scheduling configuration and records timings only. Allocator results
include both allocation/recycling and matcher traversal.

## Separate controls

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

`prepare` measures live-node traversal, lookup and prospective fill copying
without book mutation. Each preparation visits one price with exactly
`--fills` makers. The size sweep also changes the number of instruments
and indexed prices.

`recycle` measures allocation and recycling in the production list node type.
It holds depth constant. The chart reports time per recycled node.

The controls help locate which effects warrant a targeted experiment. Their
layouts and timed work differ from `match`, so subtracting the control timings
from the matcher totals would mix different work and cache histories.

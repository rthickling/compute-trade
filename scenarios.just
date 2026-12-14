## @file
# @brief Recipes for preparing, probing, benchmarking, and stopping a scenario.
# @see docs/debug-scenarios.md for scenario definitions and the attach workflow.
# @see docs/matcher-benchmark.md#redzone-sweep-scenario for benchmark setup and results.

# Scenario names for shell completion of argument `scenario` (`just scenario-start <TAB>`).
[private]
_completion_scenario:
    #!/usr/bin/env python3
    from pathlib import Path
    for path in sorted(Path("config/scenarios").glob("*.json"), key=lambda path: path.stem):
        print(path.stem)

# Build a debug exchange and load a named scenario or JSON file. Leave it running for GDB.
# The packet observer needs CAP_NET_RAW. Reapply it after the build: the link replaces the binary.
# The runner still starts ct_exchange directly, so the PID on SCENARIO READY is the process GDB attaches to.
[positional-arguments]
scenario-start scenario: (configure "debug")
    cmake --build --preset debug --target ct_exchange --parallel
    sudo setcap cap_net_raw+ep build/debug/bin/ct_exchange
    python3 tools/debug_scenario.py start "$1" build/debug/bin/ct_exchange

# Run repeated sweeps† using the active exchange's placement† file to pin the client.
[positional-arguments]
scenario-bench scenario fills="16" mode="churn" samples="10000":
    python3 tools/sweep_scenario.py "$1" --fills "$2" --mode "$3" --samples "$4" --placement-file build/redzone/workers.json

# Time prepare and commit on the current book†. An empty CPU uses the first allowed CPU.
# @see docs/matcher-benchmark.md#current-book-baseline
[positional-arguments]
matcher-baseline mode="release" cpu="" orders="256" fills="16" sweeps="100" samples="20": (configure mode)
    #!/usr/bin/env bash
    set -euo pipefail
    cmake --build --preset "$1" --target ct_matcher_bench --parallel
    cpu="$2"
    if [[ -z "$cpu" ]]; then
        cpu=$(python3 -c 'import os; print(sorted(os.sched_getaffinity(0))[0])')
    fi
    exec "./build/$1/bin/ct_matcher_bench" system "$cpu" "$3" "$4" "$5" "$6" baseline

# Send the scenario's one probe order. Use the socket path printed by scenario-start.
[positional-arguments]
scenario-inject socket:
    python3 tools/debug_scenario.py inject "$1"

# Stop all scenarios from this checkout by default, or pass a printed stop socket.
[positional-arguments]
scenario-stop target="--all":
    python3 tools/debug_scenario.py stop "$1"

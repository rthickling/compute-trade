## @file
# @brief Local build, test and exchange launch recipes.
# @see README.md for the equivalent CMake and CLI commands.

export CXX := env("CXX", "g++-16")
export CMAKE_BUILD_PARALLEL_LEVEL := env("CMAKE_BUILD_PARALLEL_LEVEL", "2")

import 'redzone.just'
import 'scenarios.just'
import 'doxygen.just'

# List available recipes when invoked without a recipe name.
default:
    @just --list

# Configure the named CMake preset with the selected compiler.
configure mode="debug":
    cmake --preset "{{ mode }}"

# Configure and build the named preset.
build mode="debug": (configure mode)
    cmake --build --preset "{{ mode }}" --parallel

# Run the named test preset and grant SCHED_FIFO† priority separately on a RedZone† boot.
test mode="debug": (build mode)
    #!/usr/bin/env bash
    set -euo pipefail
    # The isolation test needs SCHED_FIFO†. Ask for that permission here, in the
    # terminal, instead of letting ctest skip the test inside a captured process.
    if [[ -s /sys/devices/system/cpu/isolated ]]; then
        ctest --preset "{{ mode }}" -E '^redzone_isolation$'
        sudo systemd-run --wait --pipe --collect --uid="$(id -u)" --gid="$(id -g)" \
            -p PrivateNetwork=yes -p AmbientCapabilities=CAP_NET_RAW -p LimitRTPRIO=10 -p TimeoutStopSec=5s --working-directory="$PWD" \
            python3 tests/isolation_test.py "$PWD/build/{{ mode }}/bin/ct_exchange"
    else
        ctest --preset "{{ mode }}"
    fi

# Run both standard build types through the local tests.
check: (test "debug") (test "release")

# Run the sample exchange with an optional explicit matcher† CPU.
[positional-arguments]
exchange core="" mode="release" config="config/local.json": (build mode)
    #!/usr/bin/env bash
    set -euo pipefail
    args=(--config "$3")
    if [[ -n "$1" ]]; then
        args+=(--core "$1")
    fi
    exec "./build/$2/bin/ct_exchange" "${args[@]}"

# Run a batch of injector† orders using the selected configured identity.
[positional-arguments]
inject count="1000" window="1" price="10000" mode="release" logical_access="1" partition="1" firm="FIRM1": (build mode)
    #!/usr/bin/env bash
    set -euo pipefail
    exec "./build/$4/bin/ct_injector" --logical-access "$5" --partition "$6" --firm "$7" \
        --count "$1" --window "$2" --price "$3"

# List visible CMake preset names for shell completion.
[private]
_completion_mode:
    #!/usr/bin/env python3
    import json
    from pathlib import Path
    presets = json.loads(Path("CMakePresets.json").read_text())
    for preset in presets["configurePresets"]:
        if not preset.get("hidden"):
            print(preset["name"])

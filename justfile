## @file
# @brief Local build and test recipes.
# @see docs/build.md for the toolchain, presets and equivalent CMake commands.

export CXX := env("CXX", "g++-16")
export CMAKE_BUILD_PARALLEL_LEVEL := env("CMAKE_BUILD_PARALLEL_LEVEL", "2")

import 'demo.just'
import 'web.just'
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
    isolated="$(tr -d '[:space:]' < /sys/devices/system/cpu/isolated 2>/dev/null || true)"
    if [[ -n "$isolated" ]]; then
        ctest --preset "{{ mode }}" -E '^redzone_isolation$'
        sudo systemd-run --wait --pipe --collect --uid="$(id -u)" --gid="$(id -g)" \
            -p PrivateNetwork=yes -p AmbientCapabilities=CAP_NET_RAW -p LimitRTPRIO=10 -p TimeoutStopSec=5s --working-directory="$PWD" \
            python3 tests/isolation_test.py "$PWD/build/{{ mode }}/bin/ct_exchange"
    else
        ctest --preset "{{ mode }}"
    fi

# Run both standard build types through the local tests.
check: (test "debug") (test "release")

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

## @file
# @brief Imported operations for planning, running and rolling back a RedZone† boot.
# @see docs/redzone.md for topology, argument overrides and evidence collection.

# Print the selected worker layout and proposed boot parameters.
redzone-layout matcher="" publisher="" blue="":
    #!/usr/bin/env bash
    set -euo pipefail
    args=()
    [[ -n "{{ matcher }}" ]] && args+=(--matcher "{{ matcher }}")
    [[ -n "{{ publisher }}" ]] && args+=(--publisher "{{ publisher }}")
    [[ -n "{{ blue }}" ]] && args+=(--blue "{{ blue }}")
    python3 tools/redzone_layout.py "${args[@]}"

# Install the opt-in boot menu entry for the host layout.
redzone-grub:
    ./tools/install_redzone_grub.sh

# Save the layout and observe kernel isolation before starting the exchange.
redzone-preflight matcher="" publisher="" blue="":
    #!/usr/bin/env bash
    set -euo pipefail
    mkdir -p build/redzone
    args=()
    [[ -n "{{ matcher }}" ]] && args+=(--matcher "{{ matcher }}")
    [[ -n "{{ publisher }}" ]] && args+=(--publisher "{{ publisher }}")
    [[ -n "{{ blue }}" ]] && args+=(--blue "{{ blue }}")
    python3 tools/redzone_layout.py "${args[@]}" | tee build/redzone/layout.json
    eval "$(python3 tools/redzone_layout.py --export "${args[@]}")"
    python3 tools/redzone_status.py --matcher "$matcher_cpu" --publisher "$publisher_cpu" \
        --blue "$blue_cpu" | tee build/redzone/preflight.json

# Run the unprivileged exchange with SCHED_FIFO† priority through a transient systemd unit.
redzone-exchange matcher="" publisher="" blue="" config="config/local.json" mode="release" port="9000" market_port="9001":
    #!/usr/bin/env bash
    set -euo pipefail
    just build "{{ mode }}"
    mkdir -p build/redzone
    args=()
    [[ -n "{{ matcher }}" ]] && args+=(--matcher "{{ matcher }}")
    [[ -n "{{ publisher }}" ]] && args+=(--publisher "{{ publisher }}")
    [[ -n "{{ blue }}" ]] && args+=(--blue "{{ blue }}")
    eval "$(python3 tools/redzone_layout.py --export "${args[@]}")"
    python3 tools/redzone_layout.py "${args[@]}" > build/redzone/layout.json
    workers="$PWD/build/redzone/workers.json"
    rm -f "$workers"
    echo "layout matcher=$matcher_cpu publisher=$publisher_cpu blue=$blue_cpu" >&2
    echo "worker placement: $workers" >&2
    exec sudo systemd-run --wait --pipe --collect --uid="$(id -u)" --gid="$(id -g)" \
        -p AmbientCapabilities=CAP_NET_RAW -p LimitRTPRIO=10 --working-directory="$PWD" \
        "$PWD/build/{{ mode }}/bin/ct_exchange" --config "$PWD/{{ config }}" \
        --bind 127.0.0.1 --port "{{ port }}" --market-port "{{ market_port }}" \
        --core "$matcher_cpu" --publisher-core "$publisher_cpu" \
        --blue-core "$blue_cpu" --redzone --placement-file "$workers"

# Start the market reader on housekeeping† and save its PID for placement† and cleanup.
redzone-subscribe housekeeping="" port="9001":
    #!/usr/bin/env bash
    set -euo pipefail
    mkdir -p build/redzone
    if [[ -n "{{ housekeeping }}" ]]; then
        hk="{{ housekeeping }}"
    else
        eval "$(python3 tools/redzone_layout.py --export)"
        hk="$housekeeping"
    fi
    # Prefer post-nosmt primaries when the layout recorded them.
    if [[ -z "{{ housekeeping }}" ]]; then
        boot=$(python3 -c 'import json; print(",".join(map(str, json.load(open("build/redzone/layout.json")).get("housekeeping_boot", []))))' 2>/dev/null || true)
        [[ -n "$boot" ]] && hk="$boot"
    fi
    echo "pinning subscriber to $hk" >&2
    taskset -c "$hk" python3 tools/market_subscriber.py --port "{{ port }}" --quiet &
    echo $! | tee build/redzone/subscriber.pid

# Check live worker placement† and allow explicitly supplied residual IRQs.
redzone-placement matcher="" publisher="" blue="" workers="build/redzone/workers.json" residual="":
    #!/usr/bin/env bash
    set -euo pipefail
    args=()
    [[ -n "{{ matcher }}" ]] && args+=(--matcher "{{ matcher }}")
    [[ -n "{{ publisher }}" ]] && args+=(--publisher "{{ publisher }}")
    [[ -n "{{ blue }}" ]] && args+=(--blue "{{ blue }}")
    eval "$(python3 tools/redzone_layout.py --export "${args[@]}")"
    sub_args=()
    for role in subscriber client; do
        pid_file="build/redzone/${role}.pid"
        [[ -f "$pid_file" ]] || continue
        pid="$(tr -d '[:space:]' < "$pid_file")"
        [[ "$pid" =~ ^[0-9]+$ ]] || continue
        kill -0 "$pid" 2>/dev/null || continue
        sub_args+=(--"${role}-pid" "$pid")
    done
    # The explicit comma-separated IRQ list takes precedence over the environment.
    residual_spec="{{ residual }}"
    if [[ -z "$residual_spec" ]]; then
        residual_spec="${REDZONE_RESIDUAL:-}"
    fi
    residual_args=()
    if [[ -n "$residual_spec" ]]; then
        IFS=',' read -r -a irq_list <<< "$residual_spec"
        for irq in "${irq_list[@]}"; do
            irq="${irq// /}"
            [[ -n "$irq" ]] && residual_args+=(--residual-irq "$irq")
        done
    fi
    python3 tools/redzone_status.py --strict --matcher "$matcher_cpu" \
        --publisher "$publisher_cpu" --blue "$blue_cpu" \
        --placement "{{ workers }}" "${sub_args[@]}" "${residual_args[@]}" \
        | tee build/redzone/placement.json

# Stop the saved subscriber† and transient exchange and restore any saved runtime masks.
redzone-stop:
    #!/usr/bin/env bash
    set -euo pipefail
    if [[ -f build/redzone/subscriber.pid ]]; then
        pid=$(cat build/redzone/subscriber.pid)
        if kill -0 "$pid" 2>/dev/null; then
            echo "stopping subscriber pid $pid" >&2
            kill "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
        fi
        rm -f build/redzone/subscriber.pid
    fi
    # systemd-run units are named run-*.service; match our exchange binary.
    units=$(systemctl list-units --type=service --state=running --no-legend 'run-*.service' 2>/dev/null \
        | awk '{print $1}' || true)
    for unit in $units; do
        if systemctl show -p ExecStart "$unit" 2>/dev/null | grep -q 'ct_exchange'; then
            echo "stopping $unit" >&2
            sudo systemctl stop "$unit" || true
        fi
    done
    rm -f build/redzone/workers.json
    if [[ -f build/redzone/workqueue.before ]]; then
        echo "restoring workqueue cpumask" >&2
        sudo tee /sys/devices/virtual/workqueue/cpumask < build/redzone/workqueue.before >/dev/null
    fi
    shopt -s nullglob
    for saved in build/redzone/irq-*.before; do
        irq=${saved##*/irq-}
        irq=${irq%.before}
        echo "restoring IRQ $irq affinity" >&2
        sudo tee "/proc/irq/$irq/smp_affinity_list" < "$saved" >/dev/null || true
    done
    echo "Runtime RedZone processes cleared." >&2
    if grep -Eq 'isolcpus=|nosmt|nohz_full=' /proc/cmdline; then
        echo "This boot still has RedZone kernel flags. Reboot and pick the normal Ubuntu entry (or: just redzone-reboot)." >&2
    else
        echo "Kernel cmdline is already normal." >&2
    fi

# Clean up the runtime and reboot through the default GRUB entry.
redzone-reboot: redzone-stop
    #!/usr/bin/env bash
    set -euo pipefail
    echo "Rebooting to the default (non-RedZone) GRUB entry…" >&2
    exec sudo reboot

# Run the scheduling and affinity† test with SCHED_FIFO† priority available.
test-isolation mode="debug":
    #!/usr/bin/env bash
    set -euo pipefail
    just build "{{ mode }}"
    exec sudo systemd-run --wait --pipe --collect --uid="$(id -u)" --gid="$(id -g)" \
        -p PrivateNetwork=yes -p AmbientCapabilities=CAP_NET_RAW -p LimitRTPRIO=10 -p TimeoutStopSec=5s --working-directory="$PWD" \
        python3 tests/isolation_test.py "$PWD/build/{{ mode }}/bin/ct_exchange"

## @file
# @brief Imported recipes for the local exchange, subscriber and injector demo.
# @see docs/local-demo.md for packet-socket setup, ports and recovery.

# Prepare the local demo loopback. A host that can already open a packet socket needs no namespace.
demo-setup:
    python3 tools/demo_namespace.py setup

# Stop the demo namespace holder after the exchange and subscriber have exited.
demo-stop:
    python3 tools/demo_namespace.py stop

# Run the sample exchange with an optional explicit matcher† CPU.
[positional-arguments]
exchange core="" mode="release" config="config/local.json": (build mode)
    #!/usr/bin/env bash
    set -euo pipefail
    args=(--config "$3")
    if [[ -n "$1" ]]; then
        args+=(--core "$1")
    fi
    exec python3 tools/demo_namespace.py exec -- "./build/$2/bin/ct_exchange" "${args[@]}"

# Subscribe to the sample market-data† feed on the demo loopback.
subscribe port="9001":
    python3 tools/demo_namespace.py exec -- python3 tools/market_subscriber.py --port "{{ port }}"

# Run a batch of injector† orders using the selected configured identity.
[positional-arguments]
inject count="1000" window="1" price="10000" mode="release" logical_access="1" partition="1" firm="FIRM1": (build mode)
    #!/usr/bin/env bash
    set -euo pipefail
    exec python3 tools/demo_namespace.py exec -- "./build/$4/bin/ct_injector" --logical-access "$5" --partition "$6" --firm "$7" \
        --count "$1" --window "$2" --price "$3"

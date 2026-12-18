# Compute Trade

Compute Trade is a local demonstration exchange for physical GPUs. [Instrument](docs/glossary.md#instrument)
IDs identify separate GPU models. The exchange supports visible [limit orders](docs/glossary.md#limit-order),
cancellation, and [cancel-replace](docs/glossary.md#cancel-replace) over TCP using a subset of [Optiq](docs/glossary.md#optiq) OEG [SBE](docs/glossary.md#sbe) [v354](docs/glossary.md#v354-binary-schema).
The [market data](docs/glossary.md#market-data) stream publishes order-level changes over TCP so a [subscriber](docs/glossary.md#subscriber)
can reconstruct the [Level 3](docs/glossary.md#level-3) [book](docs/glossary.md#book). [Demo SBE schema](schema/market-data.xml)

The exchange is for local experimentation. [Session](docs/glossary.md#session) identities and permitted
[firms](docs/glossary.md#firm) come from its startup configuration. Access to the [loopback](docs/glossary.md#loopback) [listener](docs/glossary.md#listener) is
the trust boundary.

The [glossary](docs/glossary.md) defines the terms marked with † in source comments.

## Build and test

Use Linux, CMake 3.28 or newer, Ninja, a C++26 compiler with a standard library
that provides `std::flat_map`, `std::indirect` and `std::polymorphic`, Python 3.10 or newer, and the json-c development
package. The CI builds use GCC 16 or Clang 22 with libstdc++ 16.
On Ubuntu the CMake dependencies include
`pkg-config` and `libjson-c-dev`. The baseline [Simplx](docs/glossary.md#simplx) revision is
`afe6a481344c21dcd5f30cc3057f22e59406f695`. It places cache-line-sized allocator slots on a cache-line boundary, and includes
the startup fixes for sparse Linux CPU IDs on [RedZone](docs/glossary.md#redzone) boots. Keep a sibling
checkout or point at one with `-DSIMPLX_SOURCE_DIR=/path/to/simplx`.

```sh
git clone https://github.com/rthickling/simplx.git ../simplx
git -C ../simplx switch --detach afe6a481344c21dcd5f30cc3057f22e59406f695
CXX=g++-16 cmake --preset acceptance
cmake --build --preset acceptance --parallel
ctest --test-dir build/acceptance --output-on-failure
```

The application needs three allowed CPUs. Automatic ordinary [placement](docs/glossary.md#cpu-placement)
prefers distinct [physical cores](docs/glossary.md#physical-core) and can fall back to [logical CPUs](docs/glossary.md#logical-cpu). The
tests launch ordinary pinned workers and [ephemeral loopback sockets](docs/glossary.md#ephemeral-port). The
`acceptance` preset adds live Optiq scenarios. Use the
[acceptance guide](tests/acceptance/README.md) to select individual cases
and validate run evidence. For live tests, CTest uses a private loopback
namespace if the caller lacks packet-socket permission. This requires
`unshare`, `ip`, and enabled unprivileged user namespaces, or a test
environment with `CAP_NET_RAW`.

ASan and UBSan use the same Simplx revision. The focused `simplx_alignment`
test exercises startup, handler registration and actual Simplx [Event](docs/glossary.md#event) delivery.

```sh
CXX=g++-16 cmake --preset sanitizers \
  -DCOMPUTE_TRADE_ACCEPTANCE_LIVE=ON
cmake --build --preset sanitizers --parallel
UBSAN_OPTIONS=print_stacktrace=1 ctest --preset sanitizers
```

The [CMake build](CMakeLists.txt) defines targets and test registration.
[CMakePresets.json](CMakePresets.json) defines the Ninja build directories,
build types and test selections. The acceptance test preset selects the
live cases, while the `ctest --test-dir` command above runs the whole suite.

For editor setup, [clangd](.clangd) uses the debug compile database and
[Pyright](pyrightconfig.json) resolves the Python acceptance helpers under
`tests`. The [VS Code launch profiles](.vscode/launch.json) start the debug
exchange with the local config or attach GDB to a running process. The launch
profile uses the debug [build tasks](.vscode/tasks.json). The
[workspace settings](.vscode/settings.json) include machine-specific tool paths.

Use `just scenario-start sweep` to start a debug exchange with a prepared
book and wait for a single order. The [debugging guide](docs/debug-scenarios.md)
describes the editable scenarios, GDB attachment, and injection command.

## Run

Start the exchange from the repository root and pass its configuration file.
[Order entry](docs/glossary.md#order-entry) needs packet-socket access for [frame-completion priority](docs/glossary.md#frame-completion-priority). See the [ingress rule](docs/architecture.md#order-entry-ingress).
For a local demo without host capabilities, start a shell with
`unshare --user --map-root-user --net sh -c 'ip link set lo up && exec bash'`.
Run the exchange, subscriber and [injector](docs/glossary.md#injector) inside that same namespace
(for example, as background and foreground jobs in that shell).
See the [configuration reference](docs/architecture.md#configured-limits)
for instruments, sessions and capacity overrides.

```sh
./build/acceptance/bin/ct_exchange --config config/local.json
```

The READY line reports the TCP ports, the worker CPUs and the scheduling
mode. The defaults are loopback ports 9000 for order entry and 9001 for
market data. Start the subscriber in another terminal and wait for its
ready message, then select a configured injector session with `--logical-access`.
A [book change](docs/glossary.md#book-change) without a ready subscriber triggers the
[capacity halt](docs/architecture.md#sequencing-publication-and-memory).

```sh
python3 tools/market_subscriber.py --port 9001
```

```sh
./build/acceptance/bin/ct_injector --port 9000 \
  --logical-access 1 --partition 1 --firm FIRM1 --count 10
```

`just exchange` and `just inject` build and run the release exchange and
injector with the sample configuration and session.

Orders match or rest and the subscriber prints the resulting updates.
An injector disconnect cancels its [live orders](docs/glossary.md#resting-order) and publishes those removals.
Stop the exchange with Ctrl-C and then stop the subscriber. A stream gap or
subscriber loss requires a fresh run with an empty book.

See [Exchange architecture and limits](docs/architecture.md) for matching,
request correlation, recovery and overload handling. The
[order-entry codec](include/compute_trade/optiq.hpp) documents supported
fields and validation, and the [market schema](schema/market-data.xml)
defines the public feed. For reproducible measurements, see the [workload guide](docs/workloads.md)
and the [matcher](docs/glossary.md#matcher) [benchmark guide](docs/matcher-benchmark.md).

### RedZone

Isolated real-time runs use two reserved physical cores; all other cores stay
general-purpose. CPU selection, a GRUB menu entry, launch, placement checks and
rollback are wrapped as `just` recipes in [`redzone.just`](redzone.just). See
the [RedZone guide](docs/redzone.md) for the full procedure.

```sh
just redzone-layout          # portable defaults for this host
just redzone-grub            # optional GRUB entry (default boot unchanged)
just redzone-preflight       # after a RedZone boot
just redzone-exchange        # RT launch
just redzone-subscribe
just redzone-placement
just redzone-stop            # or: just redzone-reboot
```

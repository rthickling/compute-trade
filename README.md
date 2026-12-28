# Compute Trade

Compute Trade is a local demonstration exchange. Trading physical GPUs is an
arbitrary demo choice: the same exchange could trade most tradable entities,
such as stocks, bonds, commodities, currencies and their derivatives.
[Instrument](docs/glossary.md#instrument) IDs identify separate GPU models in this demo.
The exchange supports visible [limit orders](docs/glossary.md#limit-order),
cancellation, and [cancel-replace](docs/glossary.md#cancel-replace) over TCP using a subset of [Optiq](docs/glossary.md#optiq) OEG [SBE](docs/glossary.md#sbe) [v354](docs/glossary.md#v354-binary-schema).
The [market data](docs/glossary.md#market-data) stream publishes order-level changes over TCP so a [subscriber](docs/glossary.md#subscriber)
can reconstruct the [Level 3](docs/glossary.md#level-3) [book](docs/glossary.md#book). [Demo SBE schema](schema/market-data.xml)

The exchange is for local experimentation. [Session](docs/glossary.md#session) identities and permitted
[firms](docs/glossary.md#firm) come from its startup configuration. Access to the [loopback](docs/glossary.md#loopback) [listener](docs/glossary.md#listener) is
the trust boundary.

The [glossary](docs/glossary.md) defines the terms marked with † in source comments.

The [documentation site](https://rthickling.github.io/compute-trade/) publishes
these guides and the API pages.

![The Compute Trade web demo with the candle chart after signing in](docs/web-demo.png)

## Run this now

A demonstration instance is running at
[https://kennel.hopto.org/compute-trade/](https://kennel.hopto.org/compute-trade/).
Sign up with an email and password, choose or create a [firm](docs/glossary.md#firm),
then trade. If the books grow too large, the page sends buy and sell orders
to reduce them.

A signed-in GitHub user can also start this demo in a Codespace.

1. Open [codespaces.new/rthickling/compute-trade](https://codespaces.new/rthickling/compute-trade),
   or open the repository on GitHub, choose **Code**, then **Codespaces**,
   and create a codespace. The repository asks for the 4-core machine.
2. Wait for creation and setup to finish. Setup installs the compiler,
   checks out [Simplx](docs/glossary.md#simplx), and builds the release exchange.
3. In the codespace terminal, run:

```sh
just web-demo
```

4. Open the forwarded port 8080. Sign up with an email and password, choose
   or create a [firm](docs/glossary.md#firm), then trade.
5. The forwarded page stays private to the GitHub account that created the
   codespace. To share it, set that port's visibility to Public. The public
   URL looks like `https://CODESPACENAME-8080.app.github.dev`.
6. Stop the codespace when the demo is idle.

Each codespace uses that GitHub account's own monthly Codespaces allowance.
The [web guide](docs/web.md) covers the page, the free quota, and a
loopback-backed server deploy.

## Build and test

Use Linux and the toolchain in the [build guide](docs/build.md), including the
pinned [Simplx](docs/glossary.md#simplx) checkout beside this repository.

```sh
just build
just test
```

`just build` configures and builds the debug preset. `just test` runs that
suite. `just check` runs the debug and release suites.

The build guide covers the other presets, sanitizers, live acceptance tests
and editor setup. Use `just scenario-start sweep` to start a debug exchange
with a prepared book. The [debugging guide](docs/debug-scenarios.md) describes
the scenarios and debugger attachment.

## Run

From the repository root, use a separate terminal for each long-lived program:

```sh
just demo-setup
just exchange
just subscribe
just inject 10
```

`just demo-setup` prepares a loopback the exchange can observe. `just exchange`
builds the release exchange and prints READY with the ports, worker CPUs and
scheduling mode. Wait for the subscriber's ready record before injecting.
Orders match or rest, and the subscriber prints the updates.

Stop the exchange with Ctrl-C, then stop the subscriber. Run `just demo-stop`
when the demo loopback is no longer needed.

`just web-demo` starts the same exchange with a browser page. Sign up,
choose or create a firm, then trade. To run that page in a GitHub
Codespace, follow [Run this now](#run-this-now). The [web guide](docs/web.md)
covers the page and a loopback-backed server deploy.
The [local demo guide](docs/local-demo.md) explains the packet-socket setup,
ports, configuration and recovery after a stream gap. See
[Exchange architecture and limits](docs/architecture.md) for matching, request
correlation, recovery and overload handling. The
[order-entry codec](include/compute_trade/optiq.hpp) documents supported fields
and validation, and the [market schema](schema/market-data.xml) defines the
public feed. For reproducible measurements, see the [workload guide](docs/workloads.md)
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

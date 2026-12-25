# Local demo

The [Run](../README.md#run) commands start the sample exchange, a [market-data](glossary.md#market-data)
[subscriber](glossary.md#subscriber) and the [injector](glossary.md#injector) on [loopback](glossary.md#loopback).
This note records why those commands share one setup step.

## Packet socket

[Order entry](glossary.md#order-entry) ranks completed frames by the packet that finished them.
The exchange reads those packets from a packet socket. See the
[ingress rule](architecture.md#order-entry-ingress). Opening that socket needs
permission the ordinary user account does not have.

`just demo-setup` checks for that permission. When the host already allows the
socket, the later recipes use the host loopback. Otherwise the setup starts a
private user and network namespace, maps this account to root inside it, and
brings that namespace's loopback up. The exchange, subscriber and injector
recipes join the same namespace, so they share one loopback and one set of
ports. `just demo-stop` ends the holder process after those programs have
exited.

The namespace needs `unshare`, `ip`, `newuidmap` and `newgidmap`, and a kernel
that allows this account to create a user namespace. The same requirement
applies to the live tests when the caller lacks packet-socket permission.

## Running the sample

Run the recipes from the repository root, each long-lived program in its own
terminal:

```sh
just demo-setup
just exchange
just subscribe
just inject 10
```

`just exchange` builds the release exchange and starts it with
[`config/local.json`](../config/local.json). The READY line reports the TCP
ports, the worker CPUs and the scheduling mode. The defaults are port 9000 for
order entry and port 9001 for market data. `just subscribe` waits for the
publisher and prints a ready record. Start it before the injector. A
[book change](glossary.md#book-change) with no ready subscriber uses the
publication [capacity](architecture.md#sequencing-publication-and-memory) and
halts the exchange.

`just inject 10` builds the release injector and sends ten orders as logical
access 1, partition 1, firm `FIRM1`. The sample configuration defines that
[session](glossary.md#session). Other counts and identities are arguments of
`just inject` and `just exchange`. Instruments, sessions and capacity overrides
are in the [configuration reference](architecture.md#configured-limits).

Orders match or rest, and the subscriber prints the resulting updates. When the
injector disconnects, the exchange cancels that session's
[resting orders](glossary.md#resting-order) and publishes the removals.

Stop the exchange with Ctrl-C, then stop the subscriber, then run
`just demo-stop`. A stream gap or a lost subscriber leaves the market view
invalid. Start a fresh exchange with an empty [book](glossary.md#book).

## Direct commands

The recipes are the supported local path. The same programs can be started
directly after a successful setup, from a process that has joined the demo
namespace when setup created one:

```sh
./build/release/bin/ct_exchange --config config/local.json
python3 tools/market_subscriber.py --port 9001
./build/release/bin/ct_injector --port 9000 \
  --logical-access 1 --partition 1 --firm FIRM1 --count 10
```

A shell inside a new namespace does not share loopback with these recipes.
Use one setup method for a given run.

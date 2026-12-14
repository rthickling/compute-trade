# Debugging [order entry] with a prepared [book]

Each scenario starts a fresh debug exchange on temporary [loopback] ports. The
exchange records order timestamps from a packet socket, and that socket needs
`CAP_NET_RAW`. `just scenario-start` grants that capability on the debug binary
after the build. The runner then starts the exchange itself, so the PID on
`SCENARIO READY` is the process the debugger attaches to.
The runner logs on the clients, subscribes to [market data], submits the seed orders
in file order, and verifies that each one rests. It prints the starting book
and leaves all the connections open. This keeps the seed orders live and gives
the exchange publication [credits] while you step.

## Choose a starting book

- [`passive`](../config/scenarios/passive.json) sends a buy for 3 at 99.
  The best [ask] is 100, so the buy joins the tail of the existing 99 [bid]
  level. Watch the price check break out of the [sweep] and the [FIFO] append.
  The feed shows one Add.
- [`sweep`](../config/scenarios/sweep.json) sends a buy for 5 at 105.
  It takes 1 and 2 from the two 100 asks in FIFO order, then takes 2
  from the older 101 ask. Watch price priority take precedence over arrival
  across levels. The feed shows Remove, Remove, Modify. The 101 [maker]
  retains its priority and has 2 left.
- [`fill-and-rest`](../config/scenarios/fill-and-rest.json) sends a sell for
  5 at 102. It trades 1 at 103 and 2 at 102, then rests 2 at 102.
  The 101 bid stays live. In commit, the new ask is inserted before the
  matched bids are removed. The feed shows Remove, Remove, Add.
- [`sweep-reject`](../config/scenarios/sweep-reject.json) sends a buy for 3
  at 100 with a one-[fill] limit. The second maker would be needed, so
  preparation discards the first planned fill and rejects with
  `sweep_capacity`. Inspect the [plan] before and after the limit check.
  The client receives a [Reject] and the two asks stay live.
- [`sweep-churn`](../config/scenarios/sweep-churn.json) loads a deep ask book
  at two prices and fills the oldest 16 orders at the best ask. See the
  [RedZone] [sweep benchmark](matcher-benchmark.md#redzone-sweep-scenario) for repeated sweeps.

## Start, attach, and inject

1. In a terminal at the repository root, run `just scenario-start sweep`
   and wait for `SCENARIO READY`. Keep the terminal running. It shows the
   exchange PID, the scenario number, and the probe's [client order ID].
   The runner reuses the lowest free number, starting at 1.
2. In the Cursor editor opened by `grok-build .`, select
   **Attach to exchange (GDB)** in Run and Debug, press F5, and choose the
   printed `ct_exchange` PID. If the picker does not open, start
   **Attach to exchange by PID (GDB)** and enter the PID from
   `SCENARIO READY`. Both profiles use the C++ debugger and
   `/usr/bin/gdb`. The scenario enables Linux debugger attachment for the
   local exchange process so the editor can attach even when it did not
   start that process. If attaching appears to stall, check the debug
   terminal for a superuser password prompt. Enter your password there
   to allow the attach to proceed.
3. Set breakpoints and continue the inferior if it is paused after attach.
   In a second terminal, run `just scenario-inject` with the number printed
   by the first terminal, for example `just scenario-inject 1`. The command
   sends one NewOrder on an already logged-on [session] and returns after the
   socket accepts the bytes. The first terminal prints private [Ack], Fill,
   and Reject messages and market updates as they arrive.
4. To repeat, stop that scenario with the same number, for example
   `just scenario-stop 1`, or press Ctrl+C in the first terminal. Detach GDB
   if it is still attached, then start the scenario again. A stopped number
   is free for the next start.
   The runner accepts one probe per startup so an accidental second
   injection cannot change the book you're inspecting.

Run `just scenario-stop` from the repository root to stop all ready scenarios
you started from this checkout. You can also pass `--all` explicitly. To stop
one, pass the number printed for that session.

For a path through the application, start at
[`Gateway::service_input`](../src/app.cpp) or set a line breakpoint after
`Gateway::apply` binds `request`. At that point you can use
`request.client_order_id == 5` as a condition for `sweep`, or use the
ID printed for your scenario. Then step into
[`Matcher::prepare_new`, `plan_sweep`, and `commit`](../include/compute_trade/matcher.hpp).
At the end of preparation, inspect `plan.result`, `plan.fills`, and
`plan.changes`. For the earliest byte-handling path, break in
[`TcpWorker::read_frames`](../src/order_transport.cpp) and follow the
handoff to the [gateway] on the [matcher] thread.

## Make a variation

```sh
cp config/scenarios/sweep.json /tmp/my-sweep.json
# Edit /tmp/my-sweep.json, then start it.
just scenario-start /tmp/my-sweep.json
```

In the [scenario format](../tools/debug_scenario.py), `book` is the list of
NewOrders used to populate the starting book. They
must all rest. Their order in the file determines FIFO position at a shared
price. A book row may specify `count` to repeat that order consecutively.
`probe` is the separate NewOrder sent when you trigger injection.
Use the [instruments], [logical access IDs] (`session`), and authorized [firms]
from [the local config](../config/local.json). The runner uses partition 1.
Prices are integer [ticks], and quantities are positive whole units. Optional
`limits` entries override the local exchange defaults for this run. Update
`description` as you change the example so the printed description matches
your intended outcome.

[order entry]: glossary.md#order-entry
[book]: glossary.md#book
[loopback]: glossary.md#loopback
[market data]: glossary.md#market-data
[credits]: glossary.md#credit
[ask]: glossary.md#ask
[bid]: glossary.md#bid
[sweep]: glossary.md#sweep
[FIFO]: glossary.md#fifo
[maker]: glossary.md#maker
[fill]: glossary.md#fill
[plan]: glossary.md#match-plan
[Reject]: glossary.md#reject
[RedZone]: glossary.md#redzone
[client order ID]: glossary.md#client-order-id
[session]: glossary.md#session
[Ack]: glossary.md#ack
[gateway]: glossary.md#gateway
[matcher]: glossary.md#matcher
[instruments]: glossary.md#instrument
[logical access IDs]: glossary.md#logical-access-id
[firms]: glossary.md#firm
[ticks]: glossary.md#tick

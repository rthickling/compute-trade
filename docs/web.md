# Web interface

The [web recipes](../web.just) start the exchange and a small page for the
live [book](glossary.md#book). The page is the exchange's single
[market-data](glossary.md#market-data) [subscriber](glossary.md#subscriber), so
it cannot run beside `just subscribe`.

## Local demo

```sh
just web-demo
```

The recipe prepares the demo loopback, builds the release exchange, and serves
the page at `http://127.0.0.1:8080`. Ctrl-C stops the exchange and the page.
`just web-stop` stops a demo that was left running. Run `just demo-stop` when
the demo loopback is no longer needed.

Sign up with an email and password, then choose an existing
[firm](glossary.md#firm) or create a new one. Firm names are one to eight ASCII
characters. The sample configuration starts with `FIRM1`, `FIRM2` and `FIRM3`.
A signed-in user trades as that firm: the page shows each configured
[instrument](glossary.md#instrument), accepts a limit order, and cancels that
firm's working orders. Prices are integer [ticks](glossary.md#tick). Users who
join the same firm share its working orders.

The exchange reads firms from its startup configuration. Creating a new firm
therefore restarts the exchange and clears the live book. Accounts and firms
are stored in `build/web/users.db`.

When the demo uses a private network namespace, the page listens inside that
namespace and a host forwarder publishes the same port on `127.0.0.1`.

## Server

The exchange listeners stay on loopback. That remains the trust boundary.
The web process is the public face. Sign-up is open, and the page is served
over HTTP. Put HTTPS in front of it on an untrusted network.

The host must allow the exchange to open a packet socket. After the release
build, that can be granted with
`sudo setcap cap_net_raw+ep build/release/bin/ct_exchange`.

```sh
just web-deploy
just web-stop
```

`just web-deploy` binds the page to `0.0.0.0:8080` by default. Pass another
address or port as `just web-deploy 127.0.0.1 8080`. Deployment does not use
the demo namespace, because that namespace would hide the public listener.

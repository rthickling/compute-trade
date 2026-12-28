# Web interface

The [web recipes](../web.just) start the exchange and a small page for the
live [book](glossary.md#book). The page is the exchange's single
[market-data](glossary.md#market-data) [subscriber](glossary.md#subscriber), so
it cannot run beside `just subscribe`.

![The Compute Trade web demo with the candle chart after signing in](web-demo.png)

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
[instrument](glossary.md#instrument), a candle chart of recent fills, accepts a
limit order, and cancels that firm's working orders. Prices are integer
[ticks](glossary.md#tick). Users who join the same firm share its working
orders. The chart can show five-second, fifteen-second or one-minute candles.

The exchange reads firms from its startup configuration. Creating a new firm
therefore restarts the exchange and clears the live book. Accounts and firms
are stored in `build/web/users.db`.

`HOUSE` is reserved for the page itself. When an instrument has more than 16
resting orders, or the whole book has more than 32, that firm sends crossing
buy and sell orders until each instrument is back to 8 orders and the book is
back to 12. Those orders take the resting liquidity instead of leaving the
book to grow toward the exchange live-order limit.

`MAKE` is reserved for the market maker. It keeps three bid levels and three
ask levels on each instrument, replenishes a quote after a fill, and moves
those quotes with the last trade. A buy at the default ticket price of 10000
can take the inside offer.

When the demo uses a private network namespace, the page listens inside that
namespace and a host forwarder publishes the same port on `127.0.0.1`.

## GitHub Codespaces

A signed-in GitHub user can start this demo in a Codespace. The
[dev container](../.devcontainer/devcontainer.json) uses the default
Codespaces image, so the container itself stays outside the free storage
quota. Creation installs GCC 16, checks out the pinned
[Simplx](glossary.md#simplx) sibling, and builds the release exchange.
The configuration has to be on the GitHub branch before a codespace can use
it.

1. Open [codespaces.new/rthickling/compute-trade](https://codespaces.new/rthickling/compute-trade),
   or open the repository on GitHub, choose **Code**, then **Codespaces**,
   and create a codespace. The repository asks for the 4-core machine.
   The exchange places three workers on distinct CPUs.
2. Wait for creation and setup to finish, then run `just web-demo` in the
   codespace terminal.
3. Open the forwarded port 8080. Sign up with an email and password, choose
   or create a firm, then trade. The forwarded URL stays private to the
   GitHub account that created the codespace.
4. To share the page, set that port's visibility to Public. The public URL
   looks like `https://CODESPACENAME-8080.app.github.dev`. Anyone with the
   link can sign up. Public visibility returns to private after a restart.
5. Stop the codespace when the demo is idle, and delete it when it is no
   longer needed.

A personal GitHub account includes 120 core-hours and 15 GB-month of
Codespaces storage each month. The 4-core machine uses that allowance at
about 30 hours of runtime. The codespace stops after the idle timeout,
30 minutes by default, and after 12 hours of runtime. Closing the browser
tab leaves it running until that timeout.

## Server

A public instance is running at
[https://kennel.hopto.org/compute-trade/](https://kennel.hopto.org/compute-trade/).
Sign up with an email and password, choose or create a firm, then trade.
If the books grow too large, the page sends buy and sell orders to reduce them.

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

`just web-serve` keeps the same host deployment in the foreground on
`127.0.0.1:8082`, which a service manager can restart. Put the HTTPS proxy in
front of that loopback port.

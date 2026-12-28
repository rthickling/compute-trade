#!/usr/bin/env python3
"""Serve a local trading page for one Compute Trade exchange.

The process is the exchange's single market-data subscriber and keeps the
configured order-entry sessions open. Signed-in users trade as their firm.
The exchange listeners stay on loopback.
"""

from __future__ import annotations

import argparse
import json
import socket
import struct
import sys
import threading
import time
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

from acceptance import extensions, wire  # noqa: E402
from book_sweep import HOUSE_FIRM, plan_sweep  # noqa: E402
from candles import CANDLE_SCALES, CandleScales  # noqa: E402
from market_maker import MAKE_FIRM, plan_make  # noqa: E402
from web_auth import COOKIE, RESERVED_FIRMS, Accounts, cookie_value, firms_from_config  # noqa: E402

WEB_ROOT = Path(__file__).resolve().parent / "web"
MARKET_HEADER = struct.Struct("<5H")
MARKET_UPDATE = struct.Struct("<QQBIQBqQQ")
MARKET_SUBSCRIBE = MARKET_HEADER.pack(10, 0, 1, 2, 1)
RESTART_EXIT = 75
REJECT_TEXT = {
    1: "invalid or unsupported request",
    2: "unauthorised firm",
    3: "unknown instrument",
    4: "unknown or inaccessible order",
    5: "incompatible or invalid amendment",
    6: "capacity limit",
    7: "invalid inbound sequence",
}


def read_exact(connection: socket.socket, size: int) -> bytes:
    chunks = bytearray()
    while len(chunks) < size:
        piece = connection.recv(size - len(chunks))
        if not piece:
            raise EOFError("connection closed")
        chunks.extend(piece)
    return bytes(chunks)


def read_frame(connection: socket.socket) -> bytes:
    header = read_exact(connection, wire.HEADER.size)
    length, *_ = wire.HEADER.unpack(header)
    if not wire.HEADER.size <= length <= 65535:
        raise ValueError(f"invalid frame length {length}")
    return header + read_exact(connection, length - wire.HEADER.size)


class OrderSession:
    def __init__(self, logical_access: int, partition: int, firms: list[str]):
        self.logical_access = logical_access
        self.partition = partition
        self.firms = firms
        self.socket: socket.socket | None = None
        self.private_sequence = 0
        self.next_client_id = 1
        self.next_request_sequence = 1
        self.pending: dict[int, dict] = {}
        self.send_lock = threading.Lock()


class ExchangeWeb:
    def __init__(self, args: argparse.Namespace):
        self.args = args
        self.lock = threading.Lock()
        self.changed = threading.Condition(self.lock)
        self.orders_by_id: dict[int, dict] = {}
        self.working: dict[int, dict] = {}
        self.events: deque[dict] = deque(maxlen=40)
        self.market_sequence = 0
        self.status = "starting"
        self.detail = ""
        self.market_socket: socket.socket | None = None
        self.sessions: list[OrderSession] = []
        self.firm_session: dict[str, OrderSession] = {}
        self.restart_requested = False
        self.sweep_firm = getattr(args, "sweep_firm", HOUSE_FIRM)
        self.sweep_active = False
        self.sweep_busy = False
        self.sweep_client_id = 0
        self.make_firm = getattr(args, "make_firm", MAKE_FIRM)
        self.make_busy = False
        self.make_client_id = 0
        self.last_trade: dict[int, int] = {}
        self.make_announced = False
        config = json.loads(Path(args.config).read_text())
        limits = config.get("limits") or {}
        self.sweep_max_fills = int(limits.get("matching_max_fills", 16))
        self.instruments = list(config["instruments"])
        self.candles = CandleScales(self.instruments)
        self.configured_firms = firms_from_config(Path(args.config))
        for row in config["sessions"]:
            session = OrderSession(int(row["logical_access_id"]), int(row["partition_id"]), list(row["firms"]))
            self.sessions.append(session)
            for firm in session.firms:
                self.firm_session[firm] = session

    def snapshot(self, firm: str) -> dict:
        book = sorted(
            self.orders_by_id.values(),
            key=lambda row: (
                row["instrument"],
                row["side"],
                -row["price"] if row["side"] == 1 else row["price"],
                row["priority"],
                row["order_id"],
            ),
        )
        session = self.firm_session[firm]
        return {
            "status": self.status,
            "detail": self.detail,
            "instruments": self.instruments,
            "session": {
                "logical_access": session.logical_access,
                "partition": session.partition,
                "firm": firm,
            },
            "book": book,
            "working": [order for order in self.working.values() if order["firm"] == firm],
            "events": list(self.events),
            "candles": self.candles.snapshot(),
            "candle_interval": self.candles.interval,
            "candle_scales": list(CANDLE_SCALES),
            "market_sequence": self.market_sequence,
        }

    def note(self, kind: str, text: str) -> None:
        self.events.appendleft({"kind": kind, "text": text, "time": time.strftime("%H:%M:%S")})

    def publish(self) -> None:
        self.changed.notify_all()

    def connect(self) -> None:
        self.market_socket = socket.create_connection((self.args.host, self.args.market_port), timeout=5)
        self.market_socket.sendall(MARKET_SUBSCRIBE)
        ready = self.read_market()
        if ready != {"type": "ready", "sequence": 0}:
            raise RuntimeError("market publisher did not start a fresh stream")
        self.market_socket.settimeout(None)

        for session in self.sessions:
            session.socket = socket.create_connection((self.args.host, self.args.order_port), timeout=5)
            session.socket.sendall(wire.logon(session.logical_access, session.partition, 0))
            ack = extensions.decode(read_frame(session.socket))
            if ack.template_id != wire.LOGON_ACK:
                raise RuntimeError(f"logon failed: {ack!r}")
            last_client = ack.fields["last_client_sequence"]
            session.next_request_sequence = max(1, int(last_client) + 1)
            session.next_client_id = session.next_request_sequence
            while True:
                message = extensions.decode(read_frame(session.socket))
                if message.template_id == extensions.REPLAY_COMPLETE:
                    break
                if message.template_id == extensions.REPLAY_GAP:
                    session.private_sequence = int(message.fields["last_sequence"])
                    continue
                self.apply_private(session, message)
            if session.private_sequence:
                self.confirm(session, session.private_sequence)
            session.socket.settimeout(None)
        self.status = "ready"
        self.detail = "Market stream and order sessions are open."
        self.note("session", "Order sessions are open.")

    def read_market(self) -> dict:
        assert self.market_socket is not None
        header = read_exact(self.market_socket, MARKET_HEADER.size)
        size, block, template, schema, version = MARKET_HEADER.unpack(header)
        if (schema, version) != (2, 1) or size != MARKET_HEADER.size + block:
            raise ValueError("invalid market header")
        body = read_exact(self.market_socket, block)
        if (template, block) == (2, 8):
            return {"type": "ready", "sequence": struct.unpack("<Q", body)[0]}
        if (template, block) != (3, MARKET_UPDATE.size):
            raise ValueError("unexpected market template")
        sequence, command, action, instrument, order_id, side, price, remaining, priority = MARKET_UPDATE.unpack(body)
        if action >= 3:
            raise ValueError("invalid market action")
        return {
            "type": "update",
            "sequence": sequence,
            "command_sequence": command,
            "action": ("add", "modify", "remove")[action],
            "instrument": instrument,
            "order_id": order_id,
            "side": side,
            "price": price,
            "remaining": remaining,
            "priority": priority,
        }

    def apply_market(self, record: dict) -> None:
        if record["sequence"] != self.market_sequence + 1:
            raise ValueError("market sequence gap")
        order_id = record["order_id"]
        previous = self.orders_by_id.get(order_id)
        action = record["action"]
        visible = {name: record[name] for name in ("instrument", "order_id", "side", "price", "remaining", "priority")}
        if action == "add" and previous is None and record["remaining"] > 0:
            self.orders_by_id[order_id] = visible
        elif action == "modify" and previous is not None and record["remaining"] > 0:
            self.orders_by_id[order_id] = visible
        elif action == "remove" and previous is not None and record["remaining"] == 0:
            del self.orders_by_id[order_id]
        else:
            raise ValueError(f"invalid {action} for order {order_id}")
        working = self.working.get(order_id)
        if working is not None:
            if action == "remove":
                self.working.pop(order_id, None)
            else:
                working["price"] = record["price"]
                working["quantity"] = record["remaining"]
        self.market_sequence = record["sequence"]

    def send_order(self, session: OrderSession, frame: bytes) -> None:
        assert session.socket is not None
        with session.send_lock:
            session.socket.sendall(frame)

    def confirm(self, session: OrderSession, sequence: int) -> None:
        self.send_order(session, extensions.encode(extensions.CONFIRM, sequence=sequence))

    def apply_private(self, session: OrderSession, message: wire.Message) -> None:
        fields = message.fields
        sequence = fields.get("sequence")
        if isinstance(sequence, int):
            session.private_sequence = sequence
        firm = fields.get("firm_id")
        if message.template_id == wire.ACK:
            order_id = int(fields["order_id"])
            previous = self.working.get(order_id)
            self.working[order_id] = {
                "order_id": order_id,
                "client_order_id": int(fields["client_order_id"]),
                "instrument": int(fields["symbol_index"]),
                "side": int(fields["side"]),
                "price": int(fields["price"]),
                "quantity": previous["quantity"] if previous is not None else int(fields["quantity"]),
                "firm": firm if isinstance(firm, str) else previous["firm"] if previous else "",
            }
            if self.working[order_id]["firm"] != self.make_firm:
                self.note("ack", f"{self.working[order_id]['firm']} order {order_id} accepted at {fields['price']} for {fields['quantity']}.")
            self.finish_pending(session, int(fields["client_order_id"]), {"ok": True, "order_id": order_id})
        elif message.template_id == wire.FILL:
            order_id = int(fields["order_id"])
            leaves = int(fields["leaves_quantity"])
            trade_time = fields.get("trade_time")
            when = int(trade_time) / 1_000_000_000 if isinstance(trade_time, int) and trade_time > 0 else None
            instrument = int(fields["symbol_index"])
            price = int(fields["execution_price"])
            if self.candles.add_fill(
                int(fields["execution_id"]),
                instrument,
                price,
                int(fields["execution_quantity"]),
                when,
            ):
                self.last_trade[instrument] = price
            if firm != self.make_firm:
                self.note(
                    "fill",
                    f"Order {order_id} filled {fields['execution_quantity']} at {fields['execution_price']}, leaves {leaves}.",
                )
            if leaves == 0:
                self.working.pop(order_id, None)
            elif order_id in self.working:
                self.working[order_id]["quantity"] = leaves
        elif message.template_id == wire.KILL:
            order_id = int(fields["order_id"])
            self.working.pop(order_id, None)
            if firm != self.make_firm:
                self.note("kill", f"Order {order_id} cancelled.")
            cid = int(fields["client_order_id"])
            if cid in session.pending:
                self.finish_pending(session, cid, {"ok": True, "order_id": order_id})
        elif message.template_id == wire.REJECT:
            code = int(fields["error_code"])
            text = REJECT_TEXT.get(code, f"reject {code}")
            if firm not in {self.sweep_firm, self.make_firm}:
                self.note("reject", text)
            self.finish_pending(session, int(fields["client_order_id"]), {"ok": False, "error": text})
        cid = fields.get("client_order_id")
        if isinstance(cid, int) and cid == self.sweep_client_id and firm == self.sweep_firm:
            self.sweep_busy = False
            self.sweep_client_id = 0
        if isinstance(cid, int) and cid == self.make_client_id and firm == self.make_firm:
            self.make_busy = False
            self.make_client_id = 0

    def finish_pending(self, session: OrderSession, client_order_id: int, result: dict) -> None:
        slot = session.pending.get(client_order_id)
        if slot is not None:
            slot["result"] = result
            self.changed.notify_all()

    def market_loop(self) -> None:
        try:
            while True:
                record = self.read_market()
                with self.lock:
                    self.apply_market(record)
                    self.publish()
                self.maybe_sweep()
                self.maybe_make()
        except Exception as error:
            with self.lock:
                self.status = "stopped"
                self.detail = f"Market stream ended: {error}"
                self.note("error", self.detail)
                self.publish()

    def private_loop(self, session: OrderSession) -> None:
        assert session.socket is not None
        try:
            while True:
                message = extensions.decode(read_frame(session.socket))
                with self.lock:
                    self.apply_private(session, message)
                    sequence = session.private_sequence
                    self.publish()
                if sequence:
                    self.confirm(session, sequence)
                self.maybe_sweep()
                self.maybe_make()
        except Exception as error:
            with self.lock:
                self.status = "stopped"
                self.detail = f"Order session ended: {error}"
                self.note("error", self.detail)
                self.publish()

    def house_orders(self) -> list[dict]:
        return [order for order in self.working.values() if order["firm"] == self.sweep_firm]

    def send_house(self, kind: str, body: dict) -> None:
        session = self.firm_session.get(self.sweep_firm)
        if session is None or session.socket is None:
            return
        client_id = session.next_client_id
        session.next_client_id += 1
        sequence = session.next_request_sequence
        session.next_request_sequence += 1
        if kind == "order":
            frame = wire.new_order(
                client_id,
                self.sweep_firm,
                int(body["instrument"]),
                int(body["side"]),
                int(body["price"]),
                int(body["quantity"]),
                sequence=sequence,
            )
        else:
            order = body["order"]
            frame = wire.cancel(
                client_id,
                self.sweep_firm,
                order["instrument"],
                order["side"],
                order["order_id"],
                sequence=sequence,
            )
        self.sweep_busy = True
        self.sweep_client_id = client_id
        try:
            self.send_order(session, frame)
        except OSError as error:
            self.sweep_busy = False
            self.sweep_client_id = 0
            self.note("error", f"House sweep failed: {error}")

    def maybe_sweep(self) -> None:
        with self.lock:
            if self.status != "ready" or self.sweep_busy or self.sweep_firm not in self.firm_session:
                return
            leftovers = [order for order in self.house_orders() if order["order_id"] in self.orders_by_id]
            if leftovers:
                self.send_house("cancel", {"order": leftovers[0]})
                return
            plan = plan_sweep(
                self.orders_by_id,
                active=self.sweep_active,
                max_fills=self.sweep_max_fills,
            )
            if plan is None:
                self.sweep_active = False
                return
            self.sweep_active = True
            side = "buy" if plan["side"] == 1 else "sell"
            self.note(
                "sweep",
                f"House {side} {plan['quantity']} @ {plan['price']} on instrument {plan['instrument']} to reduce the book.",
            )
            self.send_house("order", plan)
            self.publish()

    def make_orders(self) -> list[dict]:
        return [order for order in self.working.values() if order["firm"] == self.make_firm]

    def send_make(self, kind: str, body: dict) -> None:
        session = self.firm_session.get(self.make_firm)
        if session is None or session.socket is None:
            return
        client_id = session.next_client_id
        session.next_client_id += 1
        sequence = session.next_request_sequence
        session.next_request_sequence += 1
        if kind == "order":
            frame = wire.new_order(
                client_id,
                self.make_firm,
                int(body["instrument"]),
                int(body["side"]),
                int(body["price"]),
                int(body["quantity"]),
                sequence=sequence,
            )
        else:
            order = body["order"]
            frame = wire.cancel(
                client_id,
                self.make_firm,
                order["instrument"],
                order["side"],
                order["order_id"],
                sequence=sequence,
            )
        self.make_busy = True
        self.make_client_id = client_id
        try:
            self.send_order(session, frame)
        except OSError as error:
            self.make_busy = False
            self.make_client_id = 0
            self.note("error", f"Market maker failed: {error}")

    def maybe_make(self) -> None:
        with self.lock:
            if (
                self.status != "ready"
                or self.make_busy
                or self.sweep_busy
                or self.make_firm not in self.firm_session
            ):
                return
            live = self.make_orders()
            if self.sweep_active:
                if live:
                    self.send_make("cancel", {"order": live[0]})
                return
            plan = plan_make(self.instruments, self.orders_by_id, live, self.last_trade)
            if plan is None:
                if live and not self.make_announced:
                    self.note("make", "Market maker quotes are open.")
                    self.make_announced = True
                    self.publish()
                return
            self.send_make(plan["action"], plan)
            self.publish()

    def submit(self, firm: str, kind: str, body: dict) -> dict:
        with self.lock:
            session = self.firm_session.get(firm)
            if self.status != "ready" or session is None or session.socket is None:
                return {"ok": False, "error": self.detail or "exchange session is not ready"}
            client_id = session.next_client_id
            session.next_client_id += 1
            sequence = session.next_request_sequence
            session.next_request_sequence += 1
            session.pending[client_id] = {}
            try:
                if kind == "order":
                    frame = wire.new_order(
                        client_id,
                        firm,
                        int(body["instrument"]),
                        int(body["side"]),
                        int(body["price"]),
                        int(body["quantity"]),
                        sequence=sequence,
                    )
                elif kind == "cancel":
                    order = self.working[int(body["order_id"])]
                    if order["firm"] != firm:
                        raise ValueError("unknown or inaccessible order")
                    frame = wire.cancel(
                        client_id,
                        firm,
                        order["instrument"],
                        order["side"],
                        order["order_id"],
                        sequence=sequence,
                    )
                elif kind == "replace":
                    order = self.working[int(body["order_id"])]
                    if order["firm"] != firm:
                        raise ValueError("unknown or inaccessible order")
                    frame = wire.replace(
                        client_id,
                        firm,
                        order["instrument"],
                        order["side"],
                        order["order_id"],
                        int(body["price"]),
                        int(body["quantity"]),
                        sequence=sequence,
                    )
                else:
                    raise ValueError("unknown request")
            except (KeyError, TypeError, ValueError) as error:
                session.pending.pop(client_id, None)
                return {"ok": False, "error": str(error)}
        try:
            self.send_order(session, frame)
        except OSError as error:
            with self.lock:
                session.pending.pop(client_id, None)
            return {"ok": False, "error": str(error)}
        with self.lock:
            deadline = time.time() + 5
            while "result" not in session.pending[client_id]:
                remaining = deadline - time.time()
                if remaining <= 0:
                    session.pending.pop(client_id, None)
                    return {"ok": False, "error": "timed out waiting for the exchange reply"}
                self.changed.wait(remaining)
            result = session.pending.pop(client_id)["result"]
            result["client_order_id"] = client_id
            return result


def make_handler(app: ExchangeWeb, accounts: Accounts, server_holder: dict):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, format, *args):
            return

        def current_user(self) -> dict | None:
            return accounts.user_for(cookie_value(self.headers.get("Cookie"), COOKIE))

        def send_json(self, payload: dict, status: int = 200, cookie: str | None = None) -> None:
            data = json.dumps(payload).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store")
            if cookie:
                self.send_header("Set-Cookie", cookie)
            self.end_headers()
            self.wfile.write(data)

        def require_user(self) -> dict | None:
            user = self.current_user()
            if user is None:
                self.send_json({"ok": False, "error": "sign in required"}, 401)
            return user

        def do_GET(self) -> None:
            path = urlparse(self.path).path
            if path in {"/", "/index.html"}:
                page = (WEB_ROOT / "index.html").read_bytes()
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(page)))
                self.end_headers()
                self.wfile.write(page)
                return
            if path == "/api/firms":
                firms = [firm for firm in accounts.firms() if firm not in RESERVED_FIRMS]
                self.send_json({"ok": True, "firms": firms})
                return
            if path == "/api/me":
                user = self.current_user()
                if user is None:
                    self.send_json({"ok": False, "error": "sign in required"}, 401)
                    return
                self.send_json({"ok": True, **user})
                return
            if path == "/api/state":
                user = self.require_user()
                if user is None:
                    return
                with app.lock:
                    self.send_json(app.snapshot(user["firm"]))
                return
            if path == "/api/events":
                user = self.current_user()
                if user is None:
                    self.send_json({"ok": False, "error": "sign in required"}, 401)
                    return
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                previous = None
                try:
                    while True:
                        with app.lock:
                            payload = json.dumps(app.snapshot(user["firm"]))
                            if payload == previous:
                                app.changed.wait(app.candles.interval)
                                payload = json.dumps(app.snapshot(user["firm"]))
                        if payload == previous:
                            self.wfile.write(b": keepalive\n\n")
                        else:
                            self.wfile.write(f"data: {payload}\n\n".encode())
                            previous = payload
                        self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError):
                    return
                return
            self.send_error(404)

        def do_POST(self) -> None:
            path = urlparse(self.path).path
            length = int(self.headers.get("Content-Length", "0"))
            try:
                body = json.loads(self.rfile.read(length) or b"{}")
            except json.JSONDecodeError:
                self.send_json({"ok": False, "error": "invalid JSON"}, 400)
                return
            if path == "/api/signup":
                try:
                    token = accounts.signup(
                        body.get("email"),
                        body.get("password"),
                        body.get("firm"),
                        body.get("create_firm"),
                    )
                except ValueError as error:
                    self.send_json({"ok": False, "error": str(error)}, 400)
                    return
                user = accounts.user_for(token)
                restart = user is not None and user["firm"] not in app.configured_firms
                self.send_json({"ok": True, **user, "restart": restart}, cookie=accounts.session_cookie(token))
                if restart:
                    app.restart_requested = True
                    server = server_holder.get("server")
                    if server is not None:
                        threading.Thread(target=server.shutdown, daemon=True).start()
                return
            if path == "/api/login":
                try:
                    token = accounts.login(body.get("email"), body.get("password"))
                except ValueError as error:
                    self.send_json({"ok": False, "error": str(error)}, 400)
                    return
                user = accounts.user_for(token)
                self.send_json({"ok": True, **user}, cookie=accounts.session_cookie(token))
                return
            if path == "/api/logout":
                accounts.logout(cookie_value(self.headers.get("Cookie"), COOKIE))
                self.send_json({"ok": True}, cookie=accounts.clear_cookie())
                return
            user = self.require_user()
            if user is None:
                return
            routes = {"/api/orders": "order", "/api/cancel": "cancel", "/api/replace": "replace"}
            if path not in routes:
                self.send_error(404)
                return
            self.send_json(app.submit(user["firm"], routes[path], body))

    return Handler


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--order-port", type=int, default=9000)
    parser.add_argument("--market-port", type=int, default=9001)
    parser.add_argument("--bind", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8080)
    parser.add_argument("--config", default=str(ROOT / "config" / "local.json"))
    parser.add_argument("--accounts", default=str(ROOT / "build" / "web" / "users.db"))
    parser.add_argument("--seed-config", default=str(ROOT / "config" / "local.json"))
    parser.add_argument("--sweep-firm", default=HOUSE_FIRM)
    parser.add_argument("--make-firm", default=MAKE_FIRM)
    args = parser.parse_args()
    accounts = Accounts(Path(args.accounts), firms_from_config(Path(args.seed_config)))
    app = ExchangeWeb(args)
    app.connect()
    threading.Thread(target=app.market_loop, daemon=True).start()
    for session in app.sessions:
        threading.Thread(target=app.private_loop, args=(session,), daemon=True).start()
    app.maybe_make()
    server_holder: dict = {}
    server = ThreadingHTTPServer((args.bind, args.port), make_handler(app, accounts, server_holder))
    server_holder["server"] = server
    print(f"WEB READY http://{args.bind}:{args.port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    if app.restart_requested:
        return RESTART_EXIT
    return 0


if __name__ == "__main__":
    sys.exit(main())

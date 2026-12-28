#!/usr/bin/env python3
"""Start or stop the exchange together with its web interface."""

from __future__ import annotations

import argparse
import os
import signal
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
STATE = ROOT / "build" / "web"
EXCHANGE_LOG = STATE / "exchange.log"
WEB_LOG = STATE / "web.log"
PIDS = STATE / "pids"
BASE_CONFIG = ROOT / "config" / "local.json"
EXCHANGE_CONFIG = STATE / "exchange.json"
ACCOUNTS = STATE / "users.db"
RESTART_EXIT = 75

sys.path.insert(0, str(ROOT / "tools"))
from web_auth import Accounts, firms_from_config, write_exchange_config  # noqa: E402


def packet_socket_allowed() -> bool:
    try:
        with socket.socket(socket.AF_PACKET, socket.SOCK_DGRAM, 0):
            return True
    except PermissionError:
        return False


def namespace_active() -> bool:
    mode = ROOT / "build" / "demo" / "mode"
    return mode.exists() and mode.read_text().strip() == "namespace"


def write_pids(pids: list[int]) -> None:
    STATE.mkdir(parents=True, exist_ok=True)
    PIDS.write_text("".join(f"{pid}\n" for pid in pids))


def read_pids() -> list[int]:
    if not PIDS.exists():
        return []
    return [int(line) for line in PIDS.read_text().split() if line]


def stop_pid(pid: int) -> None:
    try:
        os.kill(pid, signal.SIGTERM)
    except ProcessLookupError:
        return
    for _ in range(40):
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return
        time.sleep(0.05)
    try:
        os.kill(pid, signal.SIGKILL)
    except ProcessLookupError:
        pass


def stop(*, announce: bool = True) -> int:
    for pid in read_pids():
        stop_pid(pid)
    PIDS.unlink(missing_ok=True)
    if announce:
        print("Web exchange stopped.")
    return 0


def wait_for(path: Path, needle: str, process: subprocess.Popen, timeout: float = 20) -> None:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"{path.name} exited before {needle}")
        if path.exists() and needle in path.read_text(errors="replace"):
            return
        time.sleep(0.05)
    raise RuntimeError(f"timed out waiting for {needle}")


def launch(command: list[str], log: Path) -> subprocess.Popen:
    STATE.mkdir(parents=True, exist_ok=True)
    handle = log.open("w")
    process = subprocess.Popen(command, cwd=ROOT, stdout=handle, stderr=subprocess.STDOUT, start_new_session=True)
    handle.close()
    return process


def demo_command(command: list[str]) -> list[str]:
    return [sys.executable, str(ROOT / "tools" / "demo_namespace.py"), "exec", "--", *command]


def prepare_config() -> None:
    STATE.mkdir(parents=True, exist_ok=True)
    accounts = Accounts(ACCOUNTS, firms_from_config(BASE_CONFIG))
    write_exchange_config(BASE_CONFIG, accounts.firms(), EXCHANGE_CONFIG)


def launch_exchange_and_web(mode: str, bind: str, port: int) -> list[subprocess.Popen]:
    exchange_bin = ROOT / "build" / "release" / "bin" / "ct_exchange"
    exchange_cmd = [str(exchange_bin), "--config", str(EXCHANGE_CONFIG), "--bind", "127.0.0.1"]
    web_bind = "127.0.0.1" if mode in {"demo", "serve"} else bind
    web_cmd = [
        sys.executable,
        str(ROOT / "tools" / "exchange_web.py"),
        "--bind",
        web_bind,
        "--port",
        str(port),
        "--config",
        str(EXCHANGE_CONFIG),
        "--accounts",
        str(ACCOUNTS),
        "--seed-config",
        str(BASE_CONFIG),
    ]
    if mode == "demo":
        exchange_cmd = demo_command(exchange_cmd)
        web_cmd = demo_command(web_cmd)
    children: list[subprocess.Popen] = []
    exchange = launch(exchange_cmd, EXCHANGE_LOG)
    children.append(exchange)
    wait_for(EXCHANGE_LOG, "READY", exchange)
    web = launch(web_cmd, WEB_LOG)
    children.append(web)
    wait_for(WEB_LOG, "WEB READY", web)
    return children


def start(mode: str, bind: str, port: int) -> int:
    exchange_bin = ROOT / "build" / "release" / "bin" / "ct_exchange"
    if not exchange_bin.exists():
        print("Release exchange is not built. Run just build release.", file=sys.stderr)
        return 1
    if mode in {"deploy", "serve"} and not packet_socket_allowed():
        print(
            "Deployment needs packet-socket permission on this host.\n"
            "After the release build: sudo setcap cap_net_raw+ep build/release/bin/ct_exchange",
            file=sys.stderr,
        )
        return 1
    stop(announce=False)

    children: list[subprocess.Popen] = []
    forward: subprocess.Popen | None = None
    announced = False
    try:
        while True:
            prepare_config()
            children = launch_exchange_and_web(mode, bind, port)
            if mode == "demo" and namespace_active() and forward is None:
                forward = launch(
                    [sys.executable, str(ROOT / "tools" / "demo_namespace.py"), "forward", "--port", str(port), "--target", str(port)],
                    STATE / "forward.log",
                )
                time.sleep(0.2)
                if forward.poll() is not None:
                    raise RuntimeError("web port forwarder exited")
            write_pids([child.pid for child in children] + ([forward.pid] if forward else []))
            if not announced:
                url_host = "127.0.0.1" if mode == "demo" else bind
                print(f"Open http://{url_host}:{port}")
                print("Sign up or log in. Creating a new firm restarts the exchange and clears the book.")
                if mode == "deploy":
                    print("The exchange stays on loopback. Use HTTPS in front of the page on an untrusted network.")
                    announced = True
                    # Keep supervising firm-creation restarts after the recipe returns.
                    if os.fork() > 0:
                        return 0
                elif mode == "serve":
                    print("The exchange stays on loopback. Use HTTPS in front of the page on an untrusted network.")
                    print("This process stays in the foreground for a service manager.")
                else:
                    print("Press Ctrl-C to stop the exchange and the web page.")
                announced = True
            web = children[1]
            while all(child.poll() is None for child in children) and (forward is None or forward.poll() is None):
                time.sleep(0.3)
            restart = web.poll() == RESTART_EXIT
            for child in children:
                stop_pid(child.pid)
            children = []
            if not restart:
                break
    except KeyboardInterrupt:
        pass
    except Exception as error:
        for child in children:
            stop_pid(child.pid)
        if forward is not None:
            stop_pid(forward.pid)
        print(error, file=sys.stderr)
        if EXCHANGE_LOG.exists():
            print(EXCHANGE_LOG.read_text(errors="replace"), file=sys.stderr)
        if WEB_LOG.exists():
            print(WEB_LOG.read_text(errors="replace"), file=sys.stderr)
        return 1
    stop(announce=False)
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("demo", "deploy", "serve", "stop"))
    parser.add_argument("--bind", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8080)
    args = parser.parse_args()
    if args.action == "stop":
        return stop()
    bind = "127.0.0.1" if args.action == "serve" and args.bind == "0.0.0.0" else args.bind
    return start(args.action, bind, args.port)


if __name__ == "__main__":
    sys.exit(main())

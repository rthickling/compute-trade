#!/usr/bin/env python3
"""Prepare and join the local demo loopback used by the just launch recipes."""

from __future__ import annotations

import os
import select
import signal
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
STATE = ROOT / "build" / "demo"
PID_FILE = STATE / "holder.pid"
START_FILE = STATE / "holder.start"
MODE_FILE = STATE / "mode"


def packet_socket_allowed() -> bool:
    try:
        with socket.socket(socket.AF_PACKET, socket.SOCK_DGRAM, 0):
            return True
    except PermissionError:
        return False


def process_start(pid: int) -> str | None:
    try:
        stat = Path(f"/proc/{pid}/stat").read_text()
    except OSError:
        return None
    # The command name is in parentheses and may contain spaces.
    close = stat.rfind(")")
    fields = stat[close + 2 :].split()
    return fields[19] if len(fields) > 19 else None


def holder_pid() -> int | None:
    try:
        pid = int(PID_FILE.read_text().strip())
        expected = START_FILE.read_text().strip()
    except (OSError, ValueError):
        return None
    if process_start(pid) != expected:
        return None
    return pid


def clear_state() -> None:
    for path in (PID_FILE, START_FILE, MODE_FILE):
        path.unlink(missing_ok=True)


def stop_holder() -> None:
    pid = holder_pid()
    clear_state()
    if pid is None:
        return
    try:
        os.kill(pid, signal.SIGTERM)
    except ProcessLookupError:
        return
    for _ in range(50):
        if process_start(pid) is None:
            return
        time.sleep(0.05)
    try:
        os.kill(pid, signal.SIGKILL)
    except ProcessLookupError:
        pass


def namespace_inode(pid: int, name: str) -> int:
    return os.stat(f"/proc/{pid}/ns/{name}").st_ino


def wait_for_namespace(pid: int) -> None:
    self_user = namespace_inode(os.getpid(), "user")
    for _ in range(100):
        if process_start(pid) is None:
            raise RuntimeError("demo namespace holder exited during startup")
        try:
            if namespace_inode(pid, "user") != self_user:
                return
        except OSError:
            pass
        time.sleep(0.05)
    raise RuntimeError("demo namespace holder did not enter a user namespace")


def map_holder(pid: int) -> None:
    Path(f"/proc/{pid}/setgroups").write_text("deny\n")
    uid = str(os.getuid())
    gid = str(os.getgid())
    subprocess.run(["newgidmap", str(pid), "0", gid, "1"], check=True)
    subprocess.run(["newuidmap", str(pid), "0", uid, "1"], check=True)


def enter_holder(pid: int) -> None:
    user = os.open(f"/proc/{pid}/ns/user", os.O_RDONLY)
    net = os.open(f"/proc/{pid}/ns/net", os.O_RDONLY)
    try:
        os.setns(user, os.CLONE_NEWUSER)
        os.setgid(0)
        os.setuid(0)
        os.setns(net, os.CLONE_NEWNET)
    finally:
        os.close(user)
        os.close(net)


def bring_loopback_up(pid: int) -> None:
    child = os.fork()
    if child == 0:
        try:
            enter_holder(pid)
            os.execvp("ip", ["ip", "link", "set", "lo", "up"])
        except Exception as error:
            print(f"demo namespace: {error}", file=sys.stderr)
            os._exit(1)
    _, status = os.waitpid(child, 0)
    if status != 0:
        raise RuntimeError("could not bring up loopback in the demo namespace")


def start_holder() -> None:
    STATE.mkdir(parents=True, exist_ok=True)
    holder = subprocess.Popen(
        ["unshare", "--user", "--net", "sleep", "infinity"],
        cwd=ROOT,
        start_new_session=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        wait_for_namespace(holder.pid)
        map_holder(holder.pid)
        bring_loopback_up(holder.pid)
    except Exception:
        holder.kill()
        holder.wait()
        err = holder.stderr.read().strip() if holder.stderr else ""
        if err:
            print(err, file=sys.stderr)
        raise
    start = process_start(holder.pid)
    if start is None:
        holder.kill()
        raise RuntimeError("demo namespace holder exited after startup")
    PID_FILE.write_text(f"{holder.pid}\n")
    START_FILE.write_text(f"{start}\n")
    MODE_FILE.write_text("namespace\n")


def setup() -> int:
    STATE.mkdir(parents=True, exist_ok=True)
    if packet_socket_allowed():
        if holder_pid() is not None:
            stop_holder()
        MODE_FILE.write_text("host\n")
        print("Host loopback already allows the packet socket.")
        return 0
    if holder_pid() is not None and MODE_FILE.read_text().strip() == "namespace":
        print("Demo namespace is already running.")
        return 0
    stop_holder()
    try:
        start_holder()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        clear_state()
        print(f"Could not prepare the demo loopback: {error}", file=sys.stderr)
        print("See docs/local-demo.md for the packet-socket requirement.", file=sys.stderr)
        return 1
    print("Demo namespace is ready. Run the exchange, subscriber and injector with the just recipes.")
    return 0


def stop() -> int:
    stop_holder()
    print("Demo namespace stopped.")
    return 0


def exec_in_demo(command: list[str]) -> int:
    if not command:
        print("demo_namespace.py exec needs a command", file=sys.stderr)
        return 2
    mode = MODE_FILE.read_text().strip() if MODE_FILE.exists() else ""
    pid = holder_pid()
    if pid is not None:
        enter_holder(pid)
        os.execvp(command[0], command)
    if mode == "namespace":
        print("The demo namespace is not running. Run just demo-setup.", file=sys.stderr)
        return 1
    if packet_socket_allowed():
        os.execvp(command[0], command)
    print("Order entry needs packet-socket access. Run just demo-setup.", file=sys.stderr)
    return 1


def relay(left: socket.socket, right: socket.socket) -> None:
    sockets = [left, right]
    try:
        while True:
            readable, _, _ = select.select(sockets, [], [])
            for source in readable:
                data = source.recv(65536)
                if not data:
                    return
                target = right if source is left else left
                target.sendall(data)
    except OSError:
        return
    finally:
        left.close()
        right.close()


def forward(listen_host: str, listen_port: int, target_port: int) -> int:
    """Publish a namespace TCP port on the host. setns is process-wide, so each client is forked."""
    pid = holder_pid()
    if pid is None:
        print("The demo namespace is not running.", file=sys.stderr)
        return 1
    signal.signal(signal.SIGCHLD, signal.SIG_IGN)
    server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind((listen_host, listen_port))
    server.listen(16)
    print(f"Forwarding {listen_host}:{listen_port} to the demo namespace port {target_port}.", flush=True)
    while True:
        client, _ = server.accept()
        child = os.fork()
        if child == 0:
            server.close()
            try:
                enter_holder(pid)
                upstream = socket.create_connection(("127.0.0.1", target_port), timeout=5)
                upstream.settimeout(None)
                relay(client, upstream)
            except OSError as error:
                print(f"demo forward: {error}", file=sys.stderr)
                client.close()
            os._exit(0)
        client.close()


def main(argv: list[str]) -> int:
    if len(argv) < 2 or argv[1] in {"-h", "--help"}:
        print("usage: demo_namespace.py setup|stop|exec|forward -- command...", file=sys.stderr)
        return 2
    action = argv[1]
    if action == "setup":
        return setup()
    if action == "stop":
        return stop()
    if action == "exec":
        command = argv[2:]
        if command[:1] == ["--"]:
            command = command[1:]
        return exec_in_demo(command)
    if action == "forward":
        parser_host = "127.0.0.1"
        parser_port = 8080
        target = 8080
        args = argv[2:]
        if args[:1] == ["--"]:
            args = args[1:]
        index = 0
        while index < len(args):
            if args[index] == "--listen" and index + 1 < len(args):
                parser_host = args[index + 1]
                index += 2
            elif args[index] == "--port" and index + 1 < len(args):
                parser_port = int(args[index + 1])
                index += 2
            elif args[index] == "--target" and index + 1 < len(args):
                target = int(args[index + 1])
                index += 2
            else:
                print(f"unknown forward argument: {args[index]}", file=sys.stderr)
                return 2
        return forward(parser_host, parser_port, target)
    print(f"unknown action: {action}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))

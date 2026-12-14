## @file
# @brief Loads a live exchange scenario and handles probe and stop commands.
# @see [Debug scenarios](../docs/debug-scenarios.md) for the scenario format and attach workflow.
"""Prepare a resting book† for a debugger, inject one order, and stop the exchange."""

import argparse
import hashlib
import json
import os
import select
import shutil
import socket
import stat
import subprocess
import sys
from contextlib import ExitStack, suppress
from itertools import repeat
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCENARIOS = ROOT / "config" / "scenarios"
RUNTIME_DIR = Path("/tmp")
RUNTIME_PREFIX = f"ct-debug-{hashlib.sha256(os.fsencode(ROOT)).hexdigest()[:16]}-"
STOP_SOCKET = "stop.sock"
STOPPED = b"OK Scenario stopped.\n"
sys.path.insert(0, str(ROOT / "tests"))
from acceptance import wire
from acceptance.driver import Exchange, check_fields
from acceptance.level3 import Level3View

SIDES = {"buy": wire.BUY, "sell": wire.SELL}
ORDER_MAXIMUM = {
    "session": 2**32 - 2, "instrument": 2**32 - 2,
    "price": 2**63 - 1, "quantity": 2**64 - 2,
}
MAX_SEED_ORDERS = 16384  # Maximum live_orders_total accepted by the exchange.


## @brief Loads a named scenario or path and prepares its exchange configuration.
# @details Both runners consume the same expanded order list in submission order.
def load_scenario(name):
    path = Path(name)
    if path.parent == Path(".") and path.suffix == "":
        path = SCENARIOS / f"{name}.json"
    scenario = json.loads(path.read_text())
    config = json.loads((ROOT / "config" / "local.json").read_text())
    config["limits"].update(scenario.get("limits", {}))
    for order in [*scenario["book"], scenario["probe"]]:
        if order["side"] not in SIDES:
            raise ValueError(f"side must be buy or sell in {order!r}")
        for field, maximum in ORDER_MAXIMUM.items():
            if type(order[field]) is not int or not 0 < order[field] <= maximum:
                raise ValueError(f"{field} must be an integer from 1 to {maximum} in {order!r}")
        if not isinstance(order["firm"], str):
            raise TypeError(f"firm must be a string in {order!r}")
    # A row count repeats adjacent submissions, preserving same-price FIFO† order.
    orders = []
    for row in scenario["book"]:
        order = row.copy()
        count = order.pop("count", 1)
        if type(count) is not int or not 0 < count <= MAX_SEED_ORDERS - len(orders):
            raise ValueError(f"invalid count or too many seed orders in {row!r}")
        orders.extend(repeat(order, count))
    scenario["book"] = orders
    return scenario, config


## @brief Sends a single NewOrder through an already logged-on client.
def send_order(session, cid, order):
    session.new_order(cid, order["instrument"], SIDES[order["side"]], order["price"],
                      order["quantity"], firm=order["firm"])


## @brief Posts an order and verifies that its full quantity rested.
# @return The exchange ID† used for later cancels and fill† checks.
def rest_order(session, subscriber, book, cid, order):
    send_order(session, cid, order)
    ack = session.expect(wire.ACK, client_order_id=cid).fields
    # A traded order may still publish an Add for its resting remainder.
    if int(ack["ack_qualifiers"]) & 0x80:
        raise ValueError("order crossed existing liquidity")
    update = subscriber.read()
    check_fields(update, {
        "action": "add", "order_id": ack["order_id"], "price": order["price"],
        "instrument": order["instrument"], "side": SIDES[order["side"]],
        "remaining": order["quantity"], "priority": ack["priority"],
    })
    book.apply(update)
    return int(ack["order_id"])


## @brief Seeds the book† over TCP and verifies each input against its Ack† and its market Add.
# @details Any crossing† during setup invalidates the requested starting state.
def seed_book(orders, sessions, subscriber, book):
    for cid, order in enumerate(orders, 1):
        try:
            rest_order(sessions[order["session"]], subscriber, book, cid, order)
        except (AssertionError, ValueError, OSError, EOFError) as error:
            raise ValueError(f"invalid seed order {cid}, {order!r}. {error}") from error


## @brief Prints the private fields most useful while stepping a probe.
def print_private(session_id, message):
    details = message.fields
    if message.template_id == wire.ACK:
        kind = "Ack"
        fields = ("client_order_id", "order_id", "priority", "price", "quantity")
    elif message.template_id == wire.FILL:
        kind = "Fill"
        fields = ("order_id", "execution_id", "execution_price", "execution_quantity",
                  "leaves_quantity")
    elif message.template_id == wire.REJECT:
        kind = "Reject"
        fields = ("client_order_id", "error_code")
    else:
        raise ValueError(f"unexpected private frame {message!r}")
    print(f"Session {session_id} {kind} " +
          " ".join(f"{field}={details[field]}" for field in fields), flush=True)


## @brief Waits for the probe or stop request while keeping all exchange sockets open.
# @details Client reads have no deadline here so a breakpoint can hold the exchange.
def serve(process, listener, stop_listener, subscriber, sessions, book, probe, cid):
    clients = {session.socket: (session_id, session) for session_id, session in sessions.items()}
    exchange_sockets = [subscriber.socket, *clients]
    for connection in exchange_sockets:
        connection.settimeout(None)
    sockets = [stop_listener, listener, *exchange_sockets]
    sent = False
    while process.poll() is None:
        ready, _, _ = select.select(sockets, [], [], 0.25)
        if stop_listener in ready:
            request, _ = stop_listener.accept()
            return request
        for connection in ready:
            if connection is listener:
                trigger, _ = listener.accept()
                with trigger:
                    if sent:
                        trigger.sendall(b"Probe already sent. Start a fresh scenario.\n")
                    else:
                        send_order(sessions[probe["session"]], cid, probe)
                        sent = True
                        trigger.sendall(b"OK Probe sent.\n")
                        print(f"Sent probe client_order_id={cid}", flush=True)
            elif connection is subscriber.socket:
                update = subscriber.read()
                book.apply(update)
                print("Market " + json.dumps(update), flush=True)
            else:
                session_id, session = clients[connection]
                print_private(session_id, session.read())
    raise RuntimeError(f"exchange exited with status {process.returncode}")


## @brief Checks Linux thread states when a debugger still owns the exit notifications.
def exchange_threads_exited(pid):
    task_dir = Path(f"/proc/{pid}/task")
    with suppress(FileNotFoundError, ProcessLookupError):
        for task in task_dir.iterdir():
            with suppress(FileNotFoundError, ProcessLookupError):
                status = (task / "status").read_text().splitlines()
                if not any(line.startswith(("State:\tZ", "State:\tX")) for line in status):
                    return False
    return True


## @brief Shuts down the exchange, escalating if a debugger has paused it.
def stop_exchange(process):
    if process.poll() is not None:
        return
    process.terminate()
    try:
        process.wait(timeout=3)
        return
    except subprocess.TimeoutExpired:
        process.kill()
    try:
        process.wait(timeout=1)
    except subprocess.TimeoutExpired as error:
        # GDB can retain dead threads until it handles their exit notifications.
        if not exchange_threads_exited(process.pid):
            raise RuntimeError(f"exchange PID {process.pid} did not exit after SIGKILL") from error


def slot_directory(number):
    return RUNTIME_DIR / f"{RUNTIME_PREFIX}{number}"


## @brief Reports whether the scenario runner that owns this slot is still alive.
def slot_live(directory):
    try:
        pid = int((directory / "runner.pid").read_text())
        command = Path(f"/proc/{pid}/cmdline").read_bytes()
    except (FileNotFoundError, ValueError, ProcessLookupError):
        return False
    return b"debug_scenario.py" in command


## @brief Removes a leftover slot directory owned by this user.
def reclaim_slot(directory):
    try:
        info = directory.lstat()
    except FileNotFoundError:
        return
    if info.st_uid != os.getuid() or not stat.S_ISDIR(info.st_mode) or slot_live(directory):
        return
    shutil.rmtree(directory)


## @brief Takes the lowest unused scenario number and creates its runtime directory.
def allocate_slot():
    number = 1
    while True:
        directory = slot_directory(number)
        if directory.exists():
            reclaim_slot(directory)
        try:
            directory.mkdir(mode=0o700)
        except FileExistsError:
            number += 1
            continue
        (directory / "runner.pid").write_text(str(os.getpid()))
        return number, directory


## @brief Returns the runtime directory for a scenario number printed by scenario-start.
def resolve_slot(number):
    if not number.isdigit() or number.startswith("0"):
        raise ValueError("use the scenario number printed by scenario-start")
    directory = slot_directory(int(number))
    try:
        info = directory.lstat()
    except FileNotFoundError as error:
        raise ValueError(f"scenario {number} is not running") from error
    if info.st_uid != os.getuid() or not stat.S_ISDIR(info.st_mode) or not slot_live(directory):
        raise ValueError(f"scenario {number} is not running")
    return directory


## @brief Starts an isolated loopback† exchange, verifies the seed, and prints the attach PID.
def start(name, executable):
    scenario, config = load_scenario(name)
    number, directory = allocate_slot()
    with ExitStack() as stop_requests:
        try:
            config_path = Path(directory) / "exchange.json"
            trigger_path = Path(directory) / "inject.sock"
            stop_path = Path(directory) / STOP_SOCKET
            config_path.write_text(json.dumps(config))
            process = subprocess.Popen(
                [executable, "--config", str(config_path), "--port", "0", "--market-port", "0",
                 "--allow-debugger-attach"],
                stdout=subprocess.PIPE, text=True, start_new_session=True,
            )
            exchange = None
            try:
                assert process.stdout is not None
                if not select.select([process.stdout], [], [], 10)[0]:
                    raise TimeoutError("exchange did not report READY within 10 seconds")
                line = process.stdout.readline()
                if not line.startswith("READY "):
                    raise RuntimeError(f"exchange failed before READY {line.strip()}")
                ports = dict(item.split("=", 1) for item in line.split()[1:])
                exchange = Exchange(ports, None)
                subscriber = exchange.subscribe()
                probe = scenario["probe"]
                sessions = {access: exchange.connect(access) for access in sorted(
                    {order["session"] for order in scenario["book"]} | {probe["session"]}
                )}
                book = Level3View()
                seed_book(scenario["book"], sessions, subscriber, book)
                with (socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener,
                      socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as stop_listener):
                    listener.bind(str(trigger_path))
                    listener.listen()
                    stop_listener.bind(str(stop_path))
                    stop_listener.listen()
                    cid = len(scenario["book"]) + 1
                    print(scenario["description"])
                    print(f"Starting book ({len(book.book)} orders)")
                    for row in book.book:
                        print("  " + json.dumps(row))
                    print(f"SCENARIO READY  exchange PID {process.pid}  scenario {number}")
                    print(f"Probe client_order_id={cid}  {json.dumps(probe)}")
                    print(f"Attach and continue the exchange, then run\n"
                          f"  just scenario-inject {number}")
                    print(f"To stop this scenario, run\n"
                          f"  just scenario-stop {number}", flush=True)
                    stop_request = stop_requests.enter_context(
                        serve(process, listener, stop_listener, subscriber, sessions, book, probe, cid)
                    )
            finally:
                try:
                    stop_exchange(process)
                finally:
                    if exchange is not None:
                        exchange.close()
                    if process.stdout is not None:
                        process.stdout.close()
        finally:
            shutil.rmtree(directory, ignore_errors=True)
        with suppress(BrokenPipeError, ConnectionResetError):
            stop_request.sendall(STOPPED)
        print("Scenario stopped.", flush=True)


## @brief Signals the prepared scenario and reports whether the probe was queued to TCP.
def inject(number):
    path = str(resolve_slot(number) / "inject.sock")
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as trigger:
        trigger.settimeout(5)
        trigger.connect(path)
        with trigger.makefile("rb") as stream:
            reply = stream.readline().decode().strip()
    if reply != "OK Probe sent.":
        raise RuntimeError(reply or "scenario closed before confirming the trigger")
    print("Probe sent. Continue or step in the debugger to process it.")


## @brief Requests shutdown and waits until the exchange and its temporary directory are gone.
def stop_socket(path):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as request:
        request.settimeout(8)
        request.connect(str(path))
        with request.makefile("rb") as stream:
            if stream.readline() != STOPPED:
                raise RuntimeError("scenario closed before confirming shutdown")


## @brief Stops the scenario whose number was printed by scenario-start.
def stop(number):
    stop_socket(resolve_slot(number) / STOP_SOCKET)


## @brief Stops the ready scenarios owned by this user in this checkout.
def stop_all():
    stopped = 0
    failures = []
    for directory in sorted(RUNTIME_DIR.glob(f"{RUNTIME_PREFIX}*")):
        try:
            info = directory.lstat()
            if info.st_uid != os.getuid() or not stat.S_ISDIR(info.st_mode):
                continue
            stop_socket(directory / STOP_SOCKET)
        except (FileNotFoundError, ConnectionRefusedError):
            reclaim_slot(directory)
            continue
        except (OSError, RuntimeError) as error:
            failures.append(f"{directory}: {error}")
        else:
            stopped += 1
    if failures:
        details = "\n".join(failures)
        raise RuntimeError(f"stopped {stopped} scenario(s); shutdown failed for:\n{details}")
    print(f"Stopped {stopped} scenario(s).")


## @brief Dispatches the scenario coordinator, injection, and shutdown commands.
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    run = commands.add_parser("start")
    run.add_argument("scenario")
    run.add_argument("exchange")
    send = commands.add_parser("inject")
    send.add_argument("number")
    shutdown = commands.add_parser("stop")
    target = shutdown.add_mutually_exclusive_group(required=True)
    target.add_argument("number", nargs="?")
    target.add_argument("--all", action="store_true", dest="all_scenarios")
    args = parser.parse_args()
    try:
        if args.command == "start":
            start(args.scenario, args.exchange)
        elif args.command == "inject":
            inject(args.number)
        elif args.all_scenarios:
            stop_all()
        else:
            stop(args.number)
            print("Scenario stopped.")
    except KeyboardInterrupt:
        return 130
    except (AssertionError, EOFError, KeyError, OSError, OverflowError, RuntimeError,
            TypeError, ValueError) as error:
        print(f"debug scenario: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

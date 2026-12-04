## @file
# @brief Loads a live exchange scenario and waits for a separate probe command.
"""Prepare a resting book for a debugger and inject one order on demand."""

import argparse
import json
import select
import shlex
import socket
import subprocess
import sys
from pathlib import Path
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[1]
SCENARIOS = ROOT / "config" / "scenarios"
sys.path.insert(0, str(ROOT / "tests"))
from acceptance import wire
from acceptance.driver import Exchange, check_fields
from acceptance.level3 import Level3View

SIDES = {"buy": wire.BUY, "sell": wire.SELL}
ORDER_MAXIMUM = {
    "session": 2**32 - 2, "instrument": 2**32 - 2,
    "price": 2**63 - 1, "quantity": 2**64 - 2,
}


## @brief Builds the exchange config and checks the editable order fields before launch.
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
    return scenario, config


## @brief Sends a single NewOrder through an already logged-on client.
def send_order(session, cid, order):
    session.new_order(cid, order["instrument"], SIDES[order["side"]], order["price"],
                      order["quantity"], firm=order["firm"])


## @brief Seeds the book over TCP and verifies each input against its Ack and its market Add.
# @details Any crossing during setup invalidates the requested starting state.
def seed_book(orders, sessions, subscriber, book):
    for cid, order in enumerate(orders, 1):
        try:
            session = sessions[order["session"]]
            send_order(session, cid, order)
            ack = session.expect(wire.ACK, client_order_id=cid).fields
            if int(ack["ack_qualifiers"]) & 0x80:
                raise ValueError("seed order crossed existing liquidity")
            update = subscriber.read()
            check_fields(update, {
                "action": "add", "order_id": ack["order_id"], "price": order["price"],
                "instrument": order["instrument"], "side": SIDES[order["side"]],
                "remaining": order["quantity"], "priority": ack["priority"],
            })
            book.apply(update)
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


## @brief Waits for the one-shot trigger while keeping all exchange sockets open.
# @details Client reads have no deadline here so a breakpoint can hold the exchange.
def serve(process, listener, subscriber, sessions, book, probe, cid):
    clients = {session.socket: (session_id, session) for session_id, session in sessions.items()}
    sockets = [listener, subscriber.socket, *clients]
    for connection in sockets[1:]:
        connection.settimeout(None)
    sent = False
    while process.poll() is None:
        ready, _, _ = select.select(sockets, [], [], 0.25)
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


## @brief Starts an isolated loopback exchange, verifies the seed, and prints the attach PID.
def start(name, executable):
    scenario, config = load_scenario(name)
    with TemporaryDirectory(prefix="ct-debug-", dir="/tmp") as directory:
        config_path = Path(directory) / "exchange.json"
        trigger_path = Path(directory) / "inject.sock"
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
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
                listener.bind(str(trigger_path))
                listener.listen()
                cid = len(scenario["book"]) + 1
                print(scenario["description"])
                print(f"Starting book ({len(book.book)} orders)")
                for row in book.book:
                    print("  " + json.dumps(row))
                print(f"SCENARIO READY  exchange PID {process.pid}")
                print(f"Probe client_order_id={cid}  {json.dumps(probe)}")
                print(f"Attach and continue the exchange, then run\n"
                      f"  just scenario-inject {shlex.quote(str(trigger_path))}", flush=True)
                serve(process, listener, subscriber, sessions, book, probe, cid)
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
            if exchange is not None:
                exchange.close()
            if process.stdout is not None:
                process.stdout.close()


## @brief Signals the prepared scenario and reports whether the probe was queued to TCP.
def inject(path):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as trigger:
        trigger.settimeout(5)
        trigger.connect(path)
        with trigger.makefile("rb") as stream:
            reply = stream.readline().decode().strip()
    if reply != "OK Probe sent.":
        raise RuntimeError(reply or "scenario closed before confirming the trigger")
    print("Probe sent. Continue or step in the debugger to process it.")


## @brief Dispatches the scenario coordinator or the separate injection command.
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    run = commands.add_parser("start")
    run.add_argument("scenario")
    run.add_argument("exchange")
    send = commands.add_parser("inject")
    send.add_argument("socket")
    args = parser.parse_args()
    try:
        if args.command == "start":
            start(args.scenario, args.exchange)
        else:
            inject(args.socket)
    except KeyboardInterrupt:
        return 130
    except (AssertionError, EOFError, KeyError, OSError, OverflowError, RuntimeError,
            TypeError, ValueError) as error:
        print(f"debug scenario: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

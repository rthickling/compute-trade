## @file
# @brief Live cases for socket framing, output backpressure† and worker responsibility.
"""Transport, admission, and observable order-path cases."""

import itertools
import json
import os
import socket
import struct
import subprocess
import time
from pathlib import Path
from tempfile import TemporaryDirectory

from . import wire
from .driver import check_fields, read_exact

SESSION = {"logical_access_id": 1, "partition_id": 1}
OTHER = {"logical_access_id": 2, "partition_id": 1}


## @brief Gets the completion event for a request on the given identity.
def completed(exchange, cid, session=SESSION):
    return exchange.wait_for("command_complete", client_order_id=cid, **session)


## @brief Requires a correlated Reject† and returns its fields.
def rejects(session, cid):
    message = session.reply(cid)
    assert message.template_id == wire.REJECT, message
    return message


## @brief Requires a correlated Ack† and checks the exchange Order ID†.
def acks(session, cid):
    message = session.reply(cid)
    assert message.template_id == wire.ACK, message
    assert 0 < message.fields["order_id"] < (1 << 64) - 1, message
    return message


## @brief Splits one request over writes and coalesces following frames† to check stream framing.
def case_fragmented_and_coalesced(exchange):
    exchange.subscribe()
    client = exchange.connect()
    first = client.encode_new_order(101, 1, wire.SELL, 105, 3)
    invalid = client.encode_new_order(102, 1, wire.SELL, 105, 0)
    last = client.encode_new_order(103, 1, wire.SELL, 105, 2)

    offsets = (0, 1, wire.HEADER.size - 1, len(first) - 1)
    for start, end in itertools.pairwise(offsets):
        client.send(first[start:end])
        exchange.wait_for("input_buffered", buffered_bytes=end, **SESSION)
        assert exchange.snapshot()["orders"] == []
        client.expect_quiet()

    client.send(first[offsets[-1]:] + invalid + last)
    answers = [acks(client, 101), rejects(client, 102), acks(client, 103)]
    sequences = [answer.fields["sequence"] for answer in answers]
    assert sequences == list(range(sequences[0], sequences[0] + 3)), sequences
    commands = [completed(exchange, cid) for cid in (101, 102, 103)]
    order = [command["command_sequence"] for command in commands]
    assert order == list(range(order[0], order[0] + 3)), order
    assert commands[1]["fills"] == [] and commands[1]["market_update_count"] == 0
    assert {row["remaining"] for row in exchange.snapshot()["orders"]} == {2, 3}


## @brief Sends an invalid frame† on one socket and verifies another connection still works.
def case_invalid_framing_is_connection_local(exchange):
    exchange.subscribe()
    good = exchange.connect()
    bad = exchange.connect(access=2)
    bad.send(wire.HEADER.pack(0, 0, wire.NEW_ORDER, 0, 354))
    try:
        data = bad.socket.recv(1)
    except ConnectionResetError:
        data = b""
    assert data == b"", data
    good.new_order(104, 1, wire.BUY, 100, 1)
    acks(good, 104)


## @brief Verifies that a valid frame† reaches the matcher† before a malformed header queued behind it.
def case_malformed_suffix_follows_complete_frame(exchange):
    market = exchange.subscribe()
    client = exchange.connect()
    good = client.encode_new_order(199, 1, wire.SELL, 100, 1)
    client.send(good + wire.HEADER.pack(0, 0, wire.NEW_ORDER, 0, 354))
    entered = completed(exchange, 199)
    departed = exchange.wait_for("command_complete", kind="disconnect", **SESSION)
    assert departed["command_sequence"] == entered["command_sequence"] + 1
    added, removed = market.consume(2)
    assert (added["action"], removed["action"]) == ("add", "remove")
    assert added["order_id"] == removed["order_id"]


## @brief A clean EOF must follow all complete frames†, even across dispatch turns.
def case_eof_after_burst(exchange):
    market = exchange.subscribe()
    client = exchange.connect()
    # The incomplete suffix must create neither a command nor an order.
    burst = [client.encode_new_order(cid, 1, wire.SELL, 100, 1) for cid in range(1, 11)]
    client.send(b"".join(burst) + burst[-1][:20])
    client.socket.shutdown(socket.SHUT_WR)
    close = exchange.wait_for("command_complete", kind="disconnect", **SESSION)
    assert close["command_sequence"] == 11 and close["market_update_count"] == 10, close
    changes = market.consume(20)
    assert [row["command_sequence"] for row in changes] == list(range(1, 11)) + [11] * 10
    assert [row["action"] for row in changes] == ["add"] * 10 + ["remove"] * 10
    assert exchange.snapshot()["orders"] == []


## @brief Confirms that sending an application frame† before Logon† closes the connection.
def case_logon_required(exchange):
    with exchange.raw_connection() as socket_without_logon:
        socket_without_logon.sendall(wire.new_order(105, "FIRM1", 1, wire.BUY, 100, 1))
        try:
            data = socket_without_logon.recv(1)
        except ConnectionResetError:
            data = b""
        assert data == b"", data
    unknown = exchange.connect(access=999, wait=False)
    unknown.expect(wire.LOGON_REJECT)
    assert exchange.snapshot()["orders"] == []


## @brief Uses a one-entry replay† ring and a byte gate to force partial writes and history reuse.
def case_partial_output_retry(exchange):
    """Pending TCP bytes survive reuse of their ordinary replay† slot."""
    exchange.subscribe()
    client = exchange.connect()
    exchange.control("gate", name="private_send_bytes", value=5, **SESSION)
    first = client.encode_new_order(106, 1, wire.SELL, 110, 1)
    second = client.encode_new_order(107, 1, wire.SELL, 110, 1)
    client.send(first + second)
    completed(exchange, 106)
    completed(exchange, 107)
    pending = exchange.wait_for("private_write_blocked", bytes_written=5, **SESSION)
    prefix = read_exact(client.socket, 5)
    client.expect_quiet()
    exchange.control("gate", name="private_send_bytes", value=None, **SESSION)
    first_ack = client.read(prefix=prefix)
    assert first_ack.template_id == wire.ACK, first_ack
    check_fields(first_ack.fields, {"client_order_id": 106})
    second_ack = acks(client, 107)
    assert first_ack.fields["sequence"] == pending["sequence"]
    assert second_ack.fields["sequence"] == pending["sequence"] + 1
    assert first_ack.fields["order_id"] != second_ack.fields["order_id"]
    writes = [exchange.wait_for("private_frame_written", sequence=ack.fields["sequence"], **SESSION)
              for ack in (first_ack, second_ack)]
    assert writes[0]["iteration"] == writes[1]["iteration"], writes
    client.expect_quiet()


## @brief Drops a connection mid-Ack† and checks reconnect replays the entire original reply before the notice.
def case_partial_ack_disconnect_replays_full_frame(exchange):
    exchange.subscribe()
    client = exchange.connect()
    exchange.control("gate", name="private_send_bytes", value=5, **SESSION)
    client.new_order(108, 1, wire.SELL, 110, 1, firm="FIRM2")
    ack = exchange.wait_for("private_reply_ready", client_order_id=108, **SESSION)
    exchange.wait_for("private_write_blocked", sequence=ack["sequence"], bytes_written=5,
                      **SESSION)
    read_exact(client.socket, 5)
    client.close(reset=True)
    exchange.wait_for("command_complete", kind="disconnect", **SESSION)

    exchange.control("gate", name="private_send_bytes", value=None, **SESSION)
    returning = exchange.connect(last_processed=0, wait=False)
    returning.accept_logon()
    reply, notice = returning.finish_logon()
    assert reply.template_id == wire.ACK, reply
    check_fields(reply.fields, {
        "client_order_id": 108, "order_id": ack["order_id"], "sequence": ack["sequence"],
    })
    assert notice.template_id == wire.KILL, notice
    check_fields(notice.fields, {
        "order_id": ack["order_id"], "sequence": ack["sequence"] + 1, "firm_id": "FIRM2",
    })
    assert returning.replay_complete.fields["sequence"] == notice.fields["sequence"]
    returning.new_order(109, 1, wire.SELL, 110, 1)
    assert acks(returning, 109).fields["sequence"] == notice.fields["sequence"] + 1


## @brief Hold an Ack† inside a real TCP frame† and signal the exchange after the feed has caught up.
def case_sigterm_with_partial_private_reply(exchange):
    market = exchange.subscribe()
    client = exchange.connect()
    exchange.control("gate", name="private_send_bytes", value=5, **SESSION)
    client.new_order(1, 1, wire.SELL, 100, 1)
    check_fields(market.read(), {"sequence": 1, "command_sequence": 1})
    prefix = read_exact(client.socket, 5)
    size, _, template = struct.unpack("<HHB", prefix)
    assert template == wire.ACK and size > len(prefix), prefix
    exchange.expect_failure("shutdown with partial TCP write", "private_slot=",
                            f"private_sequence=1 private_bytes_written=5 private_frame_bytes={size}",
                            "last_committed=1 last_published=1 market_sent=1", on_sigterm=True)


## @brief Stop inside the second feed frame†. Both private Acks and the first update reach TCP in full.
def case_sigterm_with_partial_market_update(exchange):
    market = exchange.subscribe()
    client = exchange.connect()
    client.new_order(1, 1, wire.SELL, 100, 1)
    acks(client, 1)
    check_fields(market.read(), {"sequence": 1, "command_sequence": 1})
    exchange.control("gate", name="market_frame_prefix_bytes", value=5)
    client.new_order(2, 1, wire.SELL, 101, 1)
    acks(client, 2)
    assert read_exact(market.socket, 5) == bytes.fromhex("4000360003")
    exchange.expect_failure("shutdown with partial TCP write", "market_sequence=2 market_bytes_written=5",
                            "last_committed=2 last_published=2 market_sent=1", on_sigterm=True)


## @brief Once both sockets send their suffixes, the fixture's SIGTERM must exit cleanly.
def case_sigterm_after_partial_writes_complete(exchange):
    market = exchange.subscribe()
    client = exchange.connect()
    exchange.control("gate", name="private_send_bytes", value=5, **SESSION)
    exchange.control("gate", name="market_frame_prefix_bytes", value=5)
    client.new_order(1, 1, wire.SELL, 100, 1)
    reply_prefix = read_exact(client.socket, 5)
    market_prefix = read_exact(market.socket, 5)
    exchange.control("gate", name="private_send_bytes", value=None, **SESSION)
    exchange.control("gate", name="market_frame_prefix_bytes", value=None)
    ack = client.read(prefix=reply_prefix)
    assert ack.template_id == wire.ACK, ack
    check_fields(market.read(prefix=market_prefix), {"sequence": 1, "order_id": ack.fields["order_id"]})


## @brief A pending Ack† occupies its credit† until the final byte is written.
def case_reply_capacity_halts(exchange):
    exchange.subscribe()
    client = exchange.connect()
    exchange.control("gate", name="private_send", value=False, **SESSION)
    client.new_order(110, 1, wire.SELL, 110, 1)
    completed(exchange, 110)
    exchange.wait_for("private_write_blocked", **SESSION)
    client.new_order(111, 1, wire.SELL, 105, 1)
    exchange.expect_failure("stage=reply command=2 ", "access=1 partition=1 required=1 available=0",
                            "last_committed=1 last_published=1")


## @brief Even an empty one-slot destination cannot accommodate an Ack† plus a Fill†.
def case_sweep_reply_capacity(exchange):
    market = exchange.subscribe()
    seller, buyer = exchange.connect(), exchange.connect(access=2)
    seller.new_order(112, 1, wire.SELL, 100, 1)
    acks(seller, 112)
    market.consume(1)
    buyer.new_order(113, 1, wire.BUY, 100, 1)
    exchange.expect_failure("stage=reply command=2 ", "access=2 partition=1 required=2 available=1",
                            "last_committed=1 last_published=1")


## @brief A coalesced batch larger than the ingress† allowance fails before dispatch.
def case_ingress_capacity(exchange):
    exchange.subscribe()
    client = exchange.connect()
    client.send(b"".join(client.encode_new_order(cid, 1, wire.SELL, 100, 1) for cid in (114, 115)))
    exchange.expect_failure("capacity exceeded stage=ingress", "required=2 available=1")


## @brief A legal logon† fits the packet observation† window, but the first order exceeds it.
def case_ingress_byte_window(exchange):
    exchange.subscribe()
    client = exchange.connect()
    client.new_order(114, 1, wire.SELL, 100, 1)
    exchange.expect_failure("capacity exceeded stage=ingress_byte_window", "last_committed=0")


## @brief Cross page and chunk boundaries with an exact-fit self-match.
# A single slot of replay† history is overwritten at each Fill†. Every prior
# reply must survive in its own Event† bytes with the correct sequence.
def case_chunked_sweep(exchange):
    market = exchange.subscribe()
    client = exchange.connect()
    makers = []
    for cid in range(1, 129):
        client.new_order(cid, 1, wire.SELL, 100, 1)
        makers.append(acks(client, cid).fields["order_id"])
    assert [row["order_id"] for row in market.consume(128)] == makers
    client.new_order(129, 1, wire.BUY, 100, 129)
    ack = acks(client, 129).fields
    assert ack["sequence"] == 129
    for offset, order in enumerate(makers):
        client.expect(wire.FILL, order_id=order, side=wire.SELL, leaves_quantity=0,
                      execution_quantity=1, sequence=130 + 2 * offset)
        client.expect(wire.FILL, order_id=ack["order_id"], side=wire.BUY,
                      leaves_quantity=128 - offset, execution_quantity=1, sequence=131 + 2 * offset)
    rows = market.consume(129)
    assert [row["sequence"] for row in rows] == list(range(129, 258))
    assert all(row["command_sequence"] == 129 for row in rows)
    assert [(row["action"], row["order_id"]) for row in rows] == [
        *(("remove", order) for order in makers), ("add", ack["order_id"])
    ]
    same_iteration(completed(exchange, 129), worker_for(exchange.control("placement"), "gateway_matcher"))


## @brief Fail after staging both chains. Neither destination may receive a byte.
def case_discard_staged_events(exchange):
    market = exchange.subscribe()
    client = exchange.connect()
    exchange.control("gate", name="fail_staging", value=True)
    client.new_order(1, 1, wire.SELL, 100, 1)
    exchange.expect_failure("injected Event staging failure command=1 ",
                            "last_committed=0 last_published=0 market_sent=0")
    for stream in (client.socket, market.socket):
        try:
            assert stream.recv(1) == b"", "uncommitted output escaped"
        except ConnectionResetError:
            pass


## @brief Commit an order whose market Event† Simplx† returns to the gateway†.
def case_undelivered_market_event_halts(exchange):
    market = exchange.subscribe()
    client = exchange.connect()
    client.new_order(1, 1, wire.SELL, 100, 1)
    acks(client, 1)
    check_fields(market.read(), {"sequence": 1, "command_sequence": 1})

    # The next publication has a live destination with no MarketEvent handler.
    # The fixture waits for spontaneous exit and checks the single fatal line.
    exchange.control("gate", name="misroute_market_event", value=True)
    client.new_order(2, 1, wire.SELL, 101, 1)
    exchange.expect_failure("undelivered critical Event type=MarketEvent sender=gateway_matcher",
                            "command=2 first_market_sequence=2 count=1",
                            "last_committed=2 last_published=2 market_sent=1")


## @brief A market send failure must distinguish a committed order from a delivered update.
def case_market_lost_after_commit(exchange):
    market = exchange.subscribe()
    client = exchange.connect()
    # A reset makes the first send fail. The feed detects loss on write.
    market.socket.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    market.close()
    client.new_order(1, 1, wire.SELL, 100, 1)
    exchange.expect_failure("market subscriber lost or blocked",
                            "last_committed=1 last_published=1 market_sent=0")


## @brief Checks per-session† and global limits and reuse after a live order† is removed.
def case_live_order_capacity(exchange):
    exchange.subscribe()
    first = exchange.connect()
    second = exchange.connect(access=2)
    first.new_order(120, 1, wire.SELL, 110, 1)
    stored = acks(first, 120).fields["order_id"]
    first.new_order(121, 1, wire.SELL, 110, 1)
    rejects(first, 121)
    refused = completed(exchange, 121)
    assert refused["rejection_reason"] == "session_live_order_capacity", refused
    assert refused["market_update_count"] == 0

    second.new_order(122, 1, wire.SELL, 110, 1)
    accepted = acks(second, 122)
    third = exchange.connect(access=3)
    third.new_order(123, 1, wire.SELL, 110, 1, firm="FIRM2")
    rejects(third, 123)
    assert completed(exchange, 123, {"logical_access_id": 3, "partition_id": 1})[
        "rejection_reason"
    ] == "live_order_capacity"
    assert {row["order_id"] for row in exchange.snapshot()["orders"]} == {
        stored, accepted.fields["order_id"]
    }

    first.cancel(124, stored)
    assert first.reply(124).template_id == wire.KILL
    third.new_order(125, 1, wire.SELL, 110, 1, firm="FIRM2")
    acks(third, 125)


## @brief Fills the price level† budget and checks existing levels remain usable.
def case_price_capacity(exchange):
    exchange.subscribe()
    client = exchange.connect()
    client.new_order(130, 1, wire.SELL, 110, 1)
    resting = acks(client, 130).fields["order_id"]
    client.new_order(131, 1, wire.SELL, 111, 1)
    rejects(client, 131)
    refused = completed(exchange, 131)
    assert refused["rejection_reason"] == "active_price_capacity", refused
    assert refused["market_update_count"] == 0
    assert [row["order_id"] for row in exchange.snapshot()["orders"]] == [resting]

    client.cancel(132, resting)
    assert client.reply(132).template_id == wire.KILL
    client.new_order(133, 1, wire.SELL, 111, 1)
    acks(client, 133)


## @brief Exceeds the fill† limit and verifies no maker† changes or partial fills† escape.
def case_sweep_capacity_is_atomic(exchange):
    exchange.subscribe()
    seller, buyer = exchange.connect(), exchange.connect(access=2)
    for cid in (140, 141):
        seller.new_order(cid, 1, wire.SELL, 100, 1)
        acks(seller, cid)
    before = exchange.snapshot()["orders"]
    buyer.new_order(142, 1, wire.BUY, 100, 2)
    rejects(buyer, 142)
    refused = completed(exchange, 142, OTHER)
    assert refused["rejection_reason"] == "sweep_capacity", refused
    assert refused["fills"] == [] and refused["market_update_count"] == 0
    assert exchange.snapshot()["orders"] == before

    buyer.new_order(143, 1, wire.BUY, 100, 1)
    acks(buyer, 143)
    assert len(completed(exchange, 143, OTHER)["fills"]) == 1


## @brief Finds a unique worker for a diagnostic role.
def worker_for(placement, role):
    matches = [row for row in placement["workers"] if row["role"] == role]
    assert len(matches) == 1, (role, matches)
    return matches[0]


## @brief Checks that decode, apply and Ack† encoding share the observed matcher† thread and iteration.
def same_iteration(command, worker):
    stages = command["stages"]
    assert stages["decode_started"] == stages["frame_complete"], stages
    seen = [stages[phase] for phase in ("decode_started", "book_applied", "ack_encoded")]
    for sample in seen:
        assert sample["thread_id"] == worker["thread_id"], (sample, worker)
        assert sample["cpu"] == worker["cpu"], (sample, worker)
        assert type(sample["iteration"]) is int and sample["iteration"] >= 0, sample
    assert len({sample["iteration"] for sample in seen}) == 1, seen


## @brief Submits a burst large enough to observe the bounded callback turn.
def case_burst_yields_between_callback_turns(exchange, *, decode_limit=4, command_limit=32):
    exchange.subscribe()
    client = exchange.connect()
    ids = range(200, 240)
    client.send(b"".join(client.encode_new_order(cid, 1, wire.SELL, 100, 1) for cid in ids))
    last = exchange.wait_for("command_sequenced", client_order_id=239, **SESSION)

    replies = [acks(client, cid) for cid in ids]
    assert 0 < last["book_in_time"] < (1 << 64) - 1
    assert replies[-1].fields["book_in_time"] == last["book_in_time"]
    applied = [completed(exchange, cid) for cid in ids]
    assert [command["command_sequence"] for command in applied] == list(
        range(last["command_sequence"] - len(ids) + 1, last["command_sequence"] + 1)
    )
    # BlueZone† chooses bounded batches. Several can arrive in a single
    # Simplx† turn on the receiving core, each processed without deferral.
    frame = 2  # Logon† was the first inbound frame†.
    previous_turn = -1
    while frame < len(ids) + 2:
        batch = exchange.wait_for("input_batch", first_frame=frame, **SESSION)
        assert 0 < batch["count"] <= min(decode_limit, command_limit), batch
        assert batch["iteration"] > previous_turn, batch
        previous_turn = batch["iteration"]
        frame += batch["count"]
    assert frame == len(ids) + 2
    worker = worker_for(exchange.control("placement"), "gateway_matcher")
    for cid, command in zip(ids, applied):
        same_iteration(command, worker)
        if cid != ids[-1]:
            following = exchange.wait_for("command_sequenced", client_order_id=cid + 1, **SESSION)
            assert command["event_index"] < following["event_index"], (command, following)
    snapshot = exchange.snapshot()
    assert snapshot["last_committed"] == snapshot["last_published"] == last["command_sequence"]


## @brief Verifies actual decode, matching and reply stage observations† across matcher† and transport.
def case_actual_simplx_iteration(exchange):
    exchange.subscribe()
    placement = exchange.control("placement")
    worker = worker_for(placement, "gateway_matcher")
    transport = worker_for(placement, "order_transport")
    transport_identity = {field: transport[field] for field in ("thread_id", "cpu")}
    assert transport["thread_id"] != worker["thread_id"]
    assert transport["cpu"] != worker["cpu"]
    seller, buyer = exchange.connect(), exchange.connect(access=2)
    check_fields(exchange.wait_for("logon_ack_encoded", **SESSION), transport_identity)

    frame = seller.encode_new_order(150, 1, wire.SELL, 100, 2)
    seller.send(frame[:-1])
    incomplete = exchange.wait_for("input_buffered", buffered_bytes=len(frame) - 1, **SESSION)
    check_fields(incomplete, transport_identity)
    assert exchange.snapshot()["orders"] == []
    seller.send(frame[-1:])
    resting_ack = acks(seller, 150)
    resting = completed(exchange, 150)
    assert resting["fills"] == []
    assert incomplete["event_index"] < resting["event_index"]
    same_iteration(resting, worker)
    delivered = exchange.wait_for("private_frame_written", sequence=resting_ack.fields["sequence"],
                                  **SESSION)
    check_fields(delivered, transport_identity)

    buyer.new_order(151, 1, wire.BUY, 100, 2)
    full_ack = acks(buyer, 151)
    buyer.expect(wire.FILL, order_id=full_ack.fields["order_id"],
                 execution_quantity=2, leaves_quantity=0)
    full = completed(exchange, 151, OTHER)
    assert [fill["quantity"] for fill in full["fills"]] == [2]
    same_iteration(full, worker)
    assert exchange.snapshot()["orders"] == []

    seller.new_order(152, 1, wire.SELL, 100, 1)
    acks(seller, 152)
    exchange.control("gate", name="private_send", value=False, **OTHER)
    buyer.new_order(153, 1, wire.BUY, 100, 2)
    partial = completed(exchange, 153, OTHER)
    assert [fill["quantity"] for fill in partial["fills"]] == [1]
    assert [row["remaining"] for row in exchange.snapshot()["orders"]] == [1]
    same_iteration(partial, worker)
    blocked = exchange.wait_for("private_write_blocked", bytes_written=0, **OTHER)
    check_fields(blocked, transport_identity)
    buyer.expect_quiet()
    exchange.control("gate", name="private_send", value=True, **OTHER)
    partial_ack = acks(buyer, 153)
    delivered = exchange.wait_for("private_frame_written", sequence=partial_ack.fields["sequence"],
                                  **OTHER)
    check_fields(delivered, transport_identity)
    assert blocked["event_index"] < delivered["event_index"]


## @brief Checks symmetric private execution records, stable sequence and replay† correlation.
def case_private_fills_and_replay(exchange):
    exchange.subscribe()
    first = exchange.connect()
    second = exchange.connect(access=2)
    buyer = exchange.connect(access=3)
    first.new_order(170, 1, wire.SELL, 100, 2)
    second.new_order(171, 1, wire.SELL, 101, 3)
    first_ack, second_ack = acks(first, 170), acks(second, 171)
    execution_enabled, executed = 1 << 6, 1 << 7
    mask = execution_enabled | executed
    for ack in (first_ack, second_ack):
        assert ack.fields["ack_qualifiers"] & mask == execution_enabled, ack

    buyer.new_order(172, 1, wire.BUY, 101, 4, firm="FIRM2")
    buy_ack = buyer.expect(wire.ACK, client_order_id=172, ack_type=wire.NEW_ORDER_ACK, quantity=4)
    assert buy_ack.fields["ack_qualifiers"] & mask == mask, buy_ack
    assert 0 < buy_ack.fields["book_in_time"] < (1 << 64) - 1, buy_ack
    common = {"client_order_id": wire.NULL_CLIENT_ORDER_ID, "symbol_index": 1}
    sold = []
    for session, ack, price, leaves in [
        (first, first_ack, 100, 0), (second, second_ack, 101, 1)
    ]:
        sold.append(session.expect(
            wire.FILL, order_id=ack.fields["order_id"], side=wire.SELL, firm_id="FIRM1",
            execution_price=price, execution_quantity=2, leaves_quantity=leaves,
            sequence=ack.fields["sequence"] + 1, **common
        ))
    bought = []
    for index, (price, leaves) in enumerate([(100, 2), (101, 0)], start=1):
        bought.append(buyer.expect(
            wire.FILL, order_id=buy_ack.fields["order_id"], side=wire.BUY, firm_id="FIRM2",
            execution_price=price, execution_quantity=2, leaves_quantity=leaves,
            sequence=buy_ack.fields["sequence"] + index, **common
        ))
    for maker_fill, taker_fill in zip(sold, bought, strict=True):
        timestamp = maker_fill.fields["trade_time"]
        assert 0 < timestamp < (1 << 64) - 1
        assert timestamp == taker_fill.fields["trade_time"]
    buyer.close(reset=True)
    exchange.wait_for("command_complete", kind="disconnect", logical_access_id=3, partition_id=1)
    returning = exchange.connect(access=3, last_processed=buy_ack.fields["sequence"])
    assert returning.replay == bought, (returning.replay, bought)
    assert [row["remaining"] for row in exchange.snapshot()["orders"]] == [1]


## @brief Runs the recovery CLI against evicted history and checks its exit status and JSON report.
def case_injector_reports_incomplete_recovery(exchange):
    exchange.subscribe()
    client = exchange.connect()
    for cid in (180, 181):
        client.new_order(cid, 1, wire.SELL, 100, 1)
    missed, retained = [acks(client, cid) for cid in (180, 181)]
    client.close(reset=True)
    exchange.wait_for("command_complete", kind="disconnect", **SESSION)

    with TemporaryDirectory(prefix="ct-recovery-") as root:
        state = Path(root) / "recovery.json"
        report_path = Path(root) / "report.json"
        state.write_text(json.dumps({"last_processed": 0, "pending_client_order_ids": [180, 181]}))
        result = subprocess.run([
            str(exchange.injector), "--host", "127.0.0.1", "--port", exchange.ports["port"],
            "--logical-access", "1", "--partition", "1", "--firm", "FIRM1",
            "--replay-only", "--recovery-state", str(state), "--report-json", str(report_path),
        ], capture_output=True, text=True, timeout=8, check=False)
        assert report_path.is_file(), (result.returncode, result.stdout, result.stderr)
        report = json.loads(report_path.read_text())
        missing_seq = missed.fields["sequence"]
        check_fields(report, {
            "recovery_complete": False,
            "gaps": [{"first_sequence": missing_seq, "last_sequence": missing_seq}],
            "unknown_client_order_ids": [180],
            "last_processed": retained.fields["sequence"] + 2,
        })
        assert sorted(report["disconnect_order_ids"]) == sorted([
            missed.fields["order_id"], retained.fields["order_id"]
        ]), report


## @brief Keeps one identity in recovery while other sessions† continue matching.
def case_replay_holds_history_while_other_sessions_trade(exchange):
    exchange.subscribe()
    seller = exchange.connect()
    buyer = exchange.connect(access=2)
    other_seller = exchange.connect(access=3)
    seller.new_order(190, 1, wire.SELL, 100, 1)
    seller.new_order(191, 1, wire.SELL, 101, 1)
    first, second = [acks(seller, cid) for cid in (190, 191)]
    seller.close(reset=True)
    exchange.wait_for("command_complete", kind="disconnect", **SESSION)

    exchange.control("gate", name="replay_send_through", value=first.fields["sequence"], **SESSION)
    returning = exchange.connect(last_processed=0, wait=False)
    returning.accept_logon()
    assert returning.expect(wire.ACK, sequence=first.fields["sequence"]) == first
    returning.new_order(194, 1, wire.SELL, 105, 1)

    buyer.new_order(192, 1, wire.BUY, 100, 1)
    acks(buyer, 192)
    assert completed(exchange, 192, OTHER)["fills"] == []
    # Other sessions† can continue matching. The disconnected seller's orders
    # are gone, and its pipelined request waits until replay† is finished.
    other_seller.new_order(193, 1, wire.SELL, 100, 1, firm="FIRM2")
    acks(other_seller, 193)
    assert len(completed(exchange, 193, {"logical_access_id": 3, "partition_id": 1})["fills"]) == 1
    returning.expect_quiet()

    exchange.control("gate", name="replay_send_through", value=None, **SESSION)
    replay = returning.finish_logon()
    assert [message.template_id for message in replay] == [wire.ACK, wire.KILL, wire.KILL], replay
    assert replay[0] == second
    assert [message.fields["order_id"] for message in replay[1:]] == [
        first.fields["order_id"], second.fields["order_id"],
    ]
    assert acks(returning, 194).fields["sequence"] == second.fields["sequence"] + 3


## @brief Returns the package and core identifiers for a Linux logical CPU†.
def physical_core(cpu, sysfs="/sys/devices/system/cpu"):
    topology = Path(sysfs) / f"cpu{cpu}" / "topology"
    return ((topology / "physical_package_id").read_text().strip(),
            (topology / "core_id").read_text().strip())


## @brief Checks worker placement† and sender and receiver identities on a real market Event†.
def case_worker_placement_and_event_handoff(exchange):
    subscriber = exchange.subscribe()
    placement = exchange.control("placement")
    matcher = worker_for(placement, "gateway_matcher")
    publisher = worker_for(placement, "publisher")
    core_roles = [matcher, publisher]
    red_cpu_set = {worker["cpu"] for worker in core_roles}
    assert len(red_cpu_set) == 2, core_roles
    for worker in core_roles:
        assert set(os.sched_getaffinity(worker["thread_id"])) == {worker["cpu"]}, worker
    reserved_physical = {physical_core(cpu) for cpu in red_cpu_set}
    assert len(reserved_physical) == 2, core_roles
    blue = worker_for(placement, "order_transport")
    for role in ("statistics", "disconnect_replay", "order_transport"):
        worker = worker_for(placement, role)
        cpus = os.sched_getaffinity(worker["thread_id"])
        assert worker["thread_id"] == blue["thread_id"]
        assert worker["cpu"] in cpus
        assert all(physical_core(cpu) not in reserved_physical for cpu in cpus), worker

    client = exchange.connect()
    client.new_order(160, 1, wire.SELL, 100, 1)
    ack = acks(client, 160)
    command = completed(exchange, 160)
    event = exchange.wait_for("market_event_received", command_sequence=command["command_sequence"])
    assert event["sender_thread_id"] == matcher["thread_id"]
    assert event["sender_cpu"] == matcher["cpu"]
    assert event["receiver_thread_id"] == publisher["thread_id"]
    assert event["receiver_cpu"] == publisher["cpu"]
    message = subscriber.read()
    assert message["sequence"] == 1
    assert message["command_sequence"] == command["command_sequence"]
    assert message["order_id"] == ack.fields["order_id"]
    sent = exchange.wait_for("market_frames_sent", sequence=1)
    assert sent["thread_id"] == blue["thread_id"]
    assert sent["cpu"] == blue["cpu"]



## @brief Compares the callback counter before and after submitting a publishable order.
def case_publisher_encodes_only_when_an_event_arrives(exchange):
    """An idle publisher† does not keep its callback armed."""
    subscriber = exchange.subscribe()
    placement = exchange.control("placement")
    publisher = worker_for(placement, "publisher")
    matcher = worker_for(placement, "gateway_matcher")
    blue = worker_for(placement, "order_transport")
    before = exchange.control("statistics")["publisher_callbacks"]
    assert before >= 1
    time.sleep(0.05)
    assert exchange.control("statistics")["publisher_callbacks"] == before

    session = exchange.connect()
    session.new_order(170, 1, wire.SELL, 100, 1)
    received = exchange.wait_for("market_event_received", command_sequence=1)
    assert received["receiver_thread_id"] == publisher["thread_id"]
    assert received["receiver_cpu"] == publisher["cpu"]
    assert received["sender_thread_id"] == matcher["thread_id"]
    assert received["sender_cpu"] == matcher["cpu"]
    sent = exchange.wait_for("market_frames_sent", sequence=1)
    assert sent["thread_id"] == blue["thread_id"]
    assert sent["cpu"] == blue["cpu"]
    assert subscriber.read()["sequence"] == 1
    after = exchange.control("statistics")["publisher_callbacks"]
    assert before < after <= before + 2
    time.sleep(0.05)
    assert exchange.control("statistics")["publisher_callbacks"] == after
    acks(session, 170)


## @brief Both sides of an immediate match share the trade sample, which can equal the decode sample.
def case_execution_clock_is_sampled_after_the_match(exchange):
    """book_in_time stays at decode; the fill† time is taken when the match commits."""
    exchange.subscribe()
    seller, buyer = exchange.connect(), exchange.connect(access=2)
    seller.new_order(180, 1, wire.SELL, 100, 1)
    acks(seller, 180)
    buyer.new_order(181, 1, wire.BUY, 100, 1)
    sequenced = exchange.wait_for("command_sequenced", client_order_id=181, **OTHER)
    done = completed(exchange, 181, OTHER)
    assert done["book_in_time"] == sequenced["book_in_time"]
    assert acks(buyer, 181).fields["book_in_time"] == done["book_in_time"]
    fill = buyer.expect(wire.FILL, execution_quantity=1, leaves_quantity=0)
    maker = seller.expect(wire.FILL, execution_quantity=1, leaves_quantity=0)
    assert fill.fields["trade_time"] == maker.fields["trade_time"] >= done["book_in_time"]


CASES = {
    "fragmented_and_coalesced": (case_fragmented_and_coalesced, {}),
    "invalid_framing_is_connection_local": (case_invalid_framing_is_connection_local, {}),
    "malformed_suffix_follows_complete_frame": (case_malformed_suffix_follows_complete_frame, {}),
    "eof_after_burst": (case_eof_after_burst, {"commands_per_turn": 1}),
    "logon_required": (case_logon_required, {}),
    "partial_output_retry": (case_partial_output_retry, {"ordinary_replay_capacity": 1}),
    "partial_ack_disconnect_replays_full_frame": (
        case_partial_ack_disconnect_replays_full_frame, {"reply_slots_per_session": 1},
    ),
    "sigterm_with_partial_private_reply": (case_sigterm_with_partial_private_reply, {}),
    "sigterm_with_partial_market_update": (case_sigterm_with_partial_market_update, {}),
    "sigterm_after_partial_writes_complete": (case_sigterm_after_partial_writes_complete, {}),
    "reply_capacity_halts": (case_reply_capacity_halts, {"reply_slots_per_session": 1}),
    "sweep_reply_capacity": (case_sweep_reply_capacity, {"reply_slots_per_session": 1}),
    "ingress_byte_window": (case_ingress_byte_window, {"ingress_window_bytes": 64}),
    "ingress_capacity": (case_ingress_capacity, {"inbound_slots_per_connection": 1}),
    "discard_staged_events": (case_discard_staged_events, {}),
    "undelivered_market_event_halts": (case_undelivered_market_event_halts, {}),
    "market_lost_after_commit": (case_market_lost_after_commit, {}),
    "chunked_sweep": (case_chunked_sweep, {
        "matching_max_fills": 128, "live_orders_per_session": 128,
        "reply_slots_per_session": 257, "ordinary_replay_capacity": 1,
    }),
    "live_order_capacity": (case_live_order_capacity, {
        "live_orders_per_session": 1, "live_orders_total": 2,
    }),
    "active_price_capacity": (case_price_capacity, {"active_prices": 1}),
    "sweep_capacity_is_atomic": (case_sweep_capacity_is_atomic, {"matching_max_fills": 1}),
    "burst_yields_between_callback_turns": (case_burst_yields_between_callback_turns, {}),
    "asymmetric_callback_budgets": (
        lambda exchange: case_burst_yields_between_callback_turns(exchange, decode_limit=2, command_limit=3),
        {"inbound_slots_per_connection": 48, "receive_frames_per_connection_turn": 6,
         "decode_frames_per_connection_turn": 2, "decode_frames_per_turn": 5,
         "commands_per_turn": 3, "replies_per_connection_turn": 1},
    ),
    "actual_simplx_iteration": (case_actual_simplx_iteration, {}),
    "private_fills_and_replay": (case_private_fills_and_replay, {}),
    "injector_reports_incomplete_recovery": (case_injector_reports_incomplete_recovery, {
        "ordinary_replay_capacity": 1,
    }),
    "replay_holds_history_while_other_sessions_trade": (
        case_replay_holds_history_while_other_sessions_trade, {"ordinary_replay_capacity": 2},
    ),
    "worker_placement_and_event_handoff": (case_worker_placement_and_event_handoff, {}),
    "publisher_encodes_only_when_an_event_arrives": (
        case_publisher_encodes_only_when_an_event_arrives, {},
    ),
    "execution_clock_is_sampled_after_the_match": (
        case_execution_clock_is_sampled_after_the_match, {},
    ),
}

## @file
# @brief Runs the repeated FIFO† sweep† scenario against a fresh exchange.
# @see [RedZone† sweep† scenario](../docs/matcher-benchmark.md#redzone-sweep-scenario) for the run procedure and report.
# @see [Latency experiments](../docs/order-entry-latency.md#measurements-to-run) for the cases this runner helps compare.
"""Measure and verify a clean or churned FIFO† sweep† over order entry† and Level 3† TCP."""

import argparse
import hashlib
import json
import os
import random
import sys
import time
from contextlib import nullcontext
from itertools import count, islice
from pathlib import Path
from statistics import median

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tests"))
from acceptance import wire
from acceptance.driver import Exchange, check_fields, json_line
from acceptance.level3 import Level3View
from debug_scenario import load_scenario, rest_order
from paced_load import housekeeping


## @brief Drives one session† set and checks the exchange against the expected FIFO†.
# @details The submitted orders determine expected order and ownership. The
# Level 3† view independently reconstructs the published book† from the wire.
class SweepRun:
    ## @brief Opens every session† and seeds the book† in scenario order.
    def __init__(self, exchange, scenario):
        # Subscribe before sending orders so the view starts at market sequence† one.
        self.subscriber = exchange.subscribe()
        self.probe = scenario["probe"]
        makers = {order["session"] for order in scenario["book"]}
        self.makers = {access: exchange.connect(access) for access in sorted(makers)}
        self.taker = exchange.connect(self.probe["session"])
        self.book = Level3View()
        # Within a price, dict insertion order is expected FIFO† order.
        self.levels = {}
        self.client_ids = count(1)
        for order in scenario["book"]:
            self.post(order)

    ## @brief Posts a passive order and appends its assigned exchange ID† to the expected level.
    def post(self, order):
        order_id = rest_order(
            self.makers[order["session"]],
            self.subscriber,
            self.book,
            next(self.client_ids),
            order,
        )
        self.levels.setdefault(order["price"], {})[order_id] = order

    ## @brief Validates the published removal before advancing the expected book†.
    # @details Call after a private fill† or cancel reply. This step consumes an
    # existing market update and leaves request sequencing† to the caller.
    def remove(self, order_id, order):
        update = self.subscriber.read()
        check_fields(
            update,
            {
                "action": "remove",
                "order_id": order_id,
                "instrument": order["instrument"],
                "side": wire.SELL,
                "price": order["price"],
                "remaining": 0,
            },
        )
        self.book.apply(update)
        del self.levels[order["price"]][order_id]

    ## @brief Cancels by exchange ID† through the original maker† session† and drains its removal.
    def cancel(self, order_id, order):
        maker = self.makers[order["session"]]
        cid = next(self.client_ids)
        maker.cancel(cid, order_id, instrument=order["instrument"], firm=order["firm"])
        maker.expect(
            wire.KILL,
            client_order_id=cid,
            order_id=order_id,
            kill_reason=wire.CLIENT_CANCEL,
        )
        self.remove(order_id, order)

    ## @brief Perturbs the FIFO† while restoring the same depth and session† ownership.
    def churn(self, rng, per_price):
        # Select from both queues before changing them. Keep the head and tail
        # out of the draw so each cancel unlinks an interior order.
        chosen = [
            (order_id, level[order_id])
            for level in self.levels.values()
            for order_id in rng.sample(list(level)[1:-1], per_price)
        ]
        # Free slots across prices first so a repost can reuse storage from the other level.
        for order_id, order in chosen:
            self.cancel(order_id, order)
        for _, order in chosen:
            self.post(order)

    ## @brief Times one taker† request, validates its fills†, and restores the consumed depth.
    # @return Send-to-ack† and send-to-last-fill† durations in nanoseconds,
    # followed by the maker† IDs in FIFO† order.
    def sweep(self, fills):
        probe = self.probe
        expected = list(islice(self.levels[probe["price"]].items(), fills))
        cid = next(self.client_ids)
        frame = self.taker.encode_new_order(
            cid,
            probe["instrument"],
            wire.BUY,
            probe["price"],
            fills,
            firm=probe["firm"],
        )
        # Time from the socket send through client-side decoding. Prepare the
        # request first and do detailed validation and replenishment afterward.
        started = time.perf_counter_ns()
        self.taker.send(frame)
        ack = self.taker.read()
        acknowledged = time.perf_counter_ns()
        if ack.template_id != wire.ACK:
            raise AssertionError(f"sweep expected Ack, received {ack!r}")
        taker_fills = [self.taker.read() for _ in expected]
        filled = time.perf_counter_ns()

        check_fields(
            ack.fields,
            {"client_order_id": cid, "quantity": fills, "price": probe["price"]},
        )
        for index, ((order_id, order), fill) in enumerate(
            zip(expected, taker_fills, strict=True)
        ):
            if fill.template_id != wire.FILL or any(fill.groups):
                raise AssertionError(f"sweep expected taker Fill, received {fill!r}")
            check_fields(
                fill.fields,
                {
                    "order_id": ack.fields["order_id"],
                    "execution_quantity": 1,
                    "execution_price": order["price"],
                    "leaves_quantity": fills - index - 1,
                },
            )
            # The shared execution ID† pairs the taker† fill† with the exact maker†.
            maker = self.makers[order["session"]]
            maker.expect(
                wire.FILL,
                order_id=order_id,
                execution_id=fill.fields["execution_id"],
                execution_quantity=1,
                execution_price=order["price"],
                leaves_quantity=0,
            )
            self.remove(order_id, order)
        for _, order in expected:
            self.post(order)
        return (
            acknowledged - started,
            filled - started,
            [order_id for order_id, _ in expected],
        )

    ## @brief Captures the verified public book† in price-time† order before teardown.
    def final_book(self):
        book = self.book.book
        expected = [
            order_id for price in sorted(self.levels) for order_id in self.levels[price]
        ]
        if [order["order_id"] for order in book] != expected:
            raise AssertionError(
                "final published book differs from expected price-time order"
            )
        return book

    ## @brief Drains the final cancels while the market subscriber† is still connected.
    # @details Closing maker† sockets with live orders† can queue disconnect
    # removals that reach the publisher† after the subscriber† closes.
    def clear(self):
        for level in self.levels.values():
            for order_id, order in list(level.items()):
                self.cancel(order_id, order)


## @brief Computes the median and nearest-rank p99 for nonempty nanosecond samples.
def latency(samples):
    ordered = sorted(samples)
    return {"p50": median(ordered), "p99": ordered[(99 * len(ordered) - 1) // 100]}


## @brief Validates the profile, runs a single case, and collects comparable evidence.
def run(args):
    scenario, _ = load_scenario(args.scenario)
    profile = scenario.get("benchmark")
    if profile is None:
        raise ValueError("this scenario has no repeated sweep benchmark")
    fills = args.fills if args.fills is not None else scenario["probe"]["quantity"]
    samples = args.samples if args.samples is not None else profile["samples"]
    per_price = profile["churn_per_price"] if args.mode == "churn" else 0
    if fills not in profile["fills"] or fills < 1 or samples < 1 or per_price < 0:
        raise ValueError(
            f"fills must be one of {profile['fills']}, with a positive sample count and nonnegative churn"
        )

    # The FIFO† check assumes each maker† fills† one unit at the probe price.
    probe = scenario["probe"]
    depth = {}
    for order in scenario["book"]:
        if (
            order["side"] != "sell"
            or order["quantity"] != 1
            or order["price"] < probe["price"]
            or order["instrument"] != probe["instrument"]
            or order["session"] == probe["session"]
        ):
            raise ValueError(
                "the sweep requires one-unit asks on the probe instrument and separate maker sessions"
            )
        depth[order["price"]] = depth.get(order["price"], 0) + 1
    best_depth = depth.get(probe["price"], 0)
    if (
        probe["side"] != "buy"
        or best_depth < fills
        or (per_price and min(depth.values()) < per_price + 2)
    ):
        raise ValueError(
            "the book must hold enough asks for the buy sweep and interior cancels"
        )
    # Remove at least the original best-level depth through sweeps† before sampling.
    warmup = (best_depth + fills - 1) // fills
    rng = random.Random(profile["seed"])

    # Share the paced client's physical-core† exclusion when a placement† file is supplied.
    placement = (
        json.loads(args.placement_file.read_text()) if args.placement_file else None
    )
    affinity = (
        housekeeping(placement)
        if placement
        else nullcontext(sorted(os.sched_getaffinity(0)))
    )
    exchange = Exchange({"port": args.port, "market_port": args.market_port}, None)
    ack_samples, fill_samples = [], []
    maker_order = hashlib.sha256()
    try:
        with affinity as cpus:
            workload = SweepRun(exchange, scenario)
            for iteration in range(warmup + samples):
                if per_price:
                    workload.churn(rng, per_price)
                ack_ns, fill_ns, maker_ids = workload.sweep(fills)
                if iteration >= warmup:
                    ack_samples.append(ack_ns)
                    fill_samples.append(fill_ns)
                    # Keep each measured sweep's† fill† order in the digest, independent of timing.
                    maker_order.update(json_line(maker_ids))
            final_book = workload.final_book()
            workload.clear()
    finally:
        exchange.close()

    return {
        "scenario": args.scenario,
        "mode": args.mode,
        "fills_per_sweep": fills,
        "churn_per_price": per_price,
        "seed": profile["seed"],
        "warmup_sweeps": warmup,
        "samples": samples,
        "placement": placement,
        "client_cpus": cpus,
        "send_to_ack_ns": latency(ack_samples),
        "send_to_last_fill_ns": latency(fill_samples),
        "maker_order_sha256": maker_order.hexdigest(),
        "final_book": final_book,
    }


## @brief Parses the scenario options and emits a JSON report after successful validation.
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scenario")
    parser.add_argument("--mode", choices=("clean", "churn"), default="churn")
    parser.add_argument("--fills", type=int)
    parser.add_argument("--samples", type=int)
    parser.add_argument("--port", type=int, default=9000)
    parser.add_argument("--market-port", type=int, default=9001)
    parser.add_argument("--placement-file", type=Path)
    try:
        print(json.dumps(run(parser.parse_args()), indent=2))
    except (
        AssertionError,
        EOFError,
        KeyError,
        OSError,
        RuntimeError,
        TypeError,
        ValueError,
    ) as error:
        parser.exit(1, f"sweep scenario: {error}\n")


if __name__ == "__main__":
    sys.exit(main())

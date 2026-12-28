#!/usr/bin/env python3
"""Unit tests for the demonstration market-maker planner."""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
from market_maker import BUY, SELL, desired_quotes, plan_make  # noqa: E402


def order(order_id, instrument, side, price, remaining=10):
    return {
        "order_id": order_id,
        "instrument": instrument,
        "side": side,
        "price": price,
        "remaining": remaining,
        "priority": order_id,
    }


class MarketMakerTest(unittest.TestCase):
    def test_empty_book_posts_the_first_bid(self):
        plan = plan_make([1], [], [])
        self.assertEqual(plan["action"], "order")
        self.assertEqual(plan["side"], BUY)
        self.assertEqual(plan["price"], 9998)
        self.assertEqual(plan["quantity"], 10)

    def test_default_ask_is_the_ticket_price(self):
        quotes = desired_quotes(1, 10000)
        asks = [quote["price"] for quote in quotes if quote["side"] == SELL]
        self.assertEqual(asks[0], 10000)

    def test_missing_ask_is_posted_after_bids_are_present(self):
        own = [
            order(1, 1, BUY, 9998),
            order(2, 1, BUY, 9997),
            order(3, 1, BUY, 9996),
        ]
        plan = plan_make([1], own, own)
        self.assertEqual(plan["action"], "order")
        self.assertEqual(plan["side"], SELL)
        self.assertEqual(plan["price"], 10000)

    def test_stale_quote_is_cancelled(self):
        own = [order(1, 1, BUY, 9900)]
        plan = plan_make([1], own, own)
        self.assertEqual(plan["action"], "cancel")
        self.assertEqual(plan["order"]["order_id"], 1)

    def test_crossing_quote_is_skipped(self):
        book = [order(9, 1, SELL, 9990)]
        own = [
            order(1, 1, BUY, 9998),
            order(2, 1, BUY, 9997),
            order(3, 1, BUY, 9996),
        ]
        plan = plan_make([1], book + own, own)
        self.assertEqual(plan["side"], SELL)
        self.assertGreater(plan["price"], 9990)

    def test_complete_quotes_need_no_action(self):
        own = []
        order_id = 1
        for quote in desired_quotes(1, 10000) + desired_quotes(2, 10000):
            own.append(order(order_id, quote["instrument"], quote["side"], quote["price"]))
            order_id += 1
        self.assertIsNone(plan_make([1, 2], own, own))

    def test_last_trade_moves_the_quotes(self):
        own = [order(1, 1, BUY, 9998)]
        plan = plan_make([1], own, own, {1: 10020})
        self.assertEqual(plan["action"], "cancel")


if __name__ == "__main__":
    unittest.main()

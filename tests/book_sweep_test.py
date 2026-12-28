#!/usr/bin/env python3
"""Unit tests for the house book sweeper planner."""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
from book_sweep import BUY, SELL, plan_sweep  # noqa: E402


def order(order_id, instrument, side, price, remaining, priority=None):
    return {
        "order_id": order_id,
        "instrument": instrument,
        "side": side,
        "price": price,
        "remaining": remaining,
        "priority": order_id if priority is None else priority,
    }


class BookSweepTest(unittest.TestCase):
    def test_small_book_is_left_alone(self):
        book = {
            1: order(1, 1, BUY, 100, 2),
            2: order(2, 1, SELL, 110, 2),
        }
        self.assertIsNone(plan_sweep(book))

    def test_large_bid_side_is_sold_through(self):
        book = {i: order(i, 1, BUY, 100 - i, 3) for i in range(1, 18)}
        plan = plan_sweep(book, above_instrument=16, max_fills=16)
        self.assertEqual(plan["instrument"], 1)
        self.assertEqual(plan["side"], SELL)
        self.assertEqual(plan["quantity"], 48)
        self.assertEqual(plan["price"], 100 - 16)

    def test_large_ask_side_is_bought_through(self):
        book = {i: order(i, 2, SELL, 200 + i, 1) for i in range(1, 18)}
        plan = plan_sweep(book, above_instrument=16, max_fills=4)
        self.assertEqual(plan["side"], BUY)
        self.assertEqual(plan["quantity"], 4)
        self.assertEqual(plan["price"], 204)

    def test_active_sweep_continues_until_the_low_watermark(self):
        book = {i: order(i, 1, BUY, 100, 1) for i in range(1, 11)}
        self.assertIsNone(plan_sweep(book, active=False, above_instrument=16, above_total=32))
        plan = plan_sweep(book, active=True, below_instrument=8, below_total=12)
        self.assertIsNotNone(plan)
        self.assertEqual(plan["side"], SELL)


if __name__ == "__main__":
    unittest.main()

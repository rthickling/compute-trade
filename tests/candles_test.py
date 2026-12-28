#!/usr/bin/env python3
"""Unit tests for fill-based OHLC candles."""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
from candles import CandleBook  # noqa: E402


class CandleBookTest(unittest.TestCase):
    def test_first_trade_opens_a_candle(self):
        book = CandleBook([1], interval=5, limit=8)
        self.assertTrue(book.add_fill(1, 1, 100, 4, when=12))
        candle = book.snapshot(now=12)[1][0]
        self.assertEqual(candle, {"t": 10, "o": 100, "h": 100, "l": 100, "c": 100, "v": 4})

    def test_later_trade_in_the_same_bucket_updates_the_candle(self):
        book = CandleBook([1], interval=5, limit=8)
        book.add_fill(1, 1, 100, 4, when=12)
        book.add_fill(2, 1, 103, 2, when=14)
        book.add_fill(3, 1, 99, 1, when=14.5)
        candle = book.snapshot(now=14.5)[1][0]
        self.assertEqual(candle, {"t": 10, "o": 100, "h": 103, "l": 99, "c": 99, "v": 7})

    def test_duplicate_execution_is_ignored(self):
        book = CandleBook([1], interval=5, limit=8)
        self.assertTrue(book.add_fill(7, 1, 100, 4, when=12))
        self.assertFalse(book.add_fill(7, 1, 100, 4, when=12))
        self.assertEqual(book.snapshot(now=12)[1][0]["v"], 4)

    def test_new_bucket_opens_the_next_candle(self):
        book = CandleBook([1], interval=5, limit=8)
        book.add_fill(1, 1, 100, 4, when=12)
        book.add_fill(2, 1, 110, 3, when=16)
        rows = book.snapshot(now=16)[1]
        self.assertEqual([row["t"] for row in rows], [10, 15])
        self.assertEqual(rows[1], {"t": 15, "o": 110, "h": 110, "l": 110, "c": 110, "v": 3})

    def test_quiet_buckets_carry_the_last_close(self):
        book = CandleBook([1], interval=5, limit=8)
        book.add_fill(1, 1, 100, 4, when=12)
        rows = book.snapshot(now=22)[1]
        self.assertEqual([row["t"] for row in rows], [10, 15, 20])
        self.assertEqual(rows[1], {"t": 15, "o": 100, "h": 100, "l": 100, "c": 100, "v": 0})
        self.assertEqual(rows[2]["c"], 100)

    def test_unknown_instrument_is_ignored(self):
        book = CandleBook([1], interval=5, limit=8)
        book.add_fill(1, 2, 100, 4, when=12)
        self.assertEqual(book.snapshot(now=12)[1], [])


if __name__ == "__main__":
    unittest.main()

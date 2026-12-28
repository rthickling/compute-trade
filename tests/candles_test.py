#!/usr/bin/env python3
"""Unit tests for fill-based OHLC candles."""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
from candles import CandleBook, CandleScales  # noqa: E402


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


class CandleScalesTest(unittest.TestCase):
    def test_one_fill_updates_every_scale(self):
        scales = CandleScales([1])
        self.assertTrue(scales.add_fill(1, 1, 100, 4, when=12))
        snap = scales.snapshot(now=12)
        self.assertEqual(snap[5][1][0]["t"], 10)
        self.assertEqual(snap[15][1][0]["t"], 0)
        self.assertEqual(snap[60][1][0]["t"], 0)
        self.assertEqual(snap[5][1][0]["c"], 100)
        self.assertEqual(snap[60][1][0]["v"], 4)
        for interval in (900, 3600, 14400, 86400, 604800, 2592000):
            self.assertEqual(snap[interval][1][0]["v"], 4)
            self.assertEqual(snap[interval][1][0]["c"], 100)

    def test_duplicate_execution_is_ignored_on_every_scale(self):
        scales = CandleScales([1])
        self.assertTrue(scales.add_fill(7, 1, 100, 4, when=12))
        self.assertFalse(scales.add_fill(7, 1, 100, 4, when=12))
        snap = scales.snapshot(now=12)
        self.assertEqual(snap[5][1][0]["v"], 4)
        self.assertEqual(snap[15][1][0]["v"], 4)
        self.assertEqual(snap[60][1][0]["v"], 4)
        self.assertEqual(snap[2592000][1][0]["v"], 4)

    def test_minute_scale_keeps_an_older_trade_in_view(self):
        scales = CandleScales([1])
        scales.add_fill(1, 1, 100, 4, when=12)
        five = scales.snapshot(now=12 + 10 * 60)[5][1]
        minute = scales.snapshot(now=12 + 10 * 60)[60][1]
        self.assertTrue(five)
        self.assertTrue(all(candle["v"] == 0 for candle in five))
        self.assertTrue(any(candle["v"] > 0 for candle in minute))
        self.assertEqual(minute[0]["c"], 100)

    def test_longer_scales_keep_a_trade_after_the_minute_window(self):
        scales = CandleScales([1])
        scales.add_fill(1, 1, 100, 4, when=12)
        later = 12 + 2 * 60 * 60
        minute = scales.snapshot(now=later)[60][1]
        hour = scales.snapshot(now=later)[3600][1]
        day = scales.snapshot(now=later)[86400][1]
        month = scales.snapshot(now=later)[2592000][1]
        self.assertTrue(all(candle["v"] == 0 for candle in minute))
        self.assertTrue(any(candle["v"] > 0 for candle in hour))
        self.assertTrue(any(candle["v"] > 0 for candle in day))
        self.assertTrue(any(candle["v"] > 0 for candle in month))

    def test_month_candles_start_on_the_first_utc_day(self):
        book = CandleBook([1], interval=2592000, limit=24, calendar_unit="month")
        when = 1767225600  # 2026-01-01 00:00:00 UTC
        book.add_fill(1, 1, 100, 4, when=when + 15 * 86400)
        candle = book.snapshot(now=when + 15 * 86400)[1][0]
        self.assertEqual(candle["t"], when)


if __name__ == "__main__":
    unittest.main()

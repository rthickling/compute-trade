"""Build time-bucketed OHLC candles from unique exchange fills."""

from __future__ import annotations

import calendar
import time
from collections import deque


# Interval seconds, candle count, button label and chart title for each live scale.
CANDLE_SCALES = (
    {"interval": 5, "limit": 48, "label": "5s", "title": "Five-second candles"},
    {"interval": 15, "limit": 48, "label": "15s", "title": "Fifteen-second candles"},
    {"interval": 60, "limit": 60, "label": "1m", "title": "One-minute candles"},
    {"interval": 900, "limit": 48, "label": "15m", "title": "Fifteen-minute candles"},
    {"interval": 3600, "limit": 48, "label": "1h", "title": "One-hour candles"},
    {"interval": 14400, "limit": 42, "label": "4h", "title": "Four-hour candles"},
    {"interval": 86400, "limit": 30, "label": "1d", "title": "One-day candles"},
    {"interval": 604800, "limit": 52, "label": "1w", "title": "One-week candles"},
    {"interval": 2592000, "limit": 24, "label": "1M", "title": "One-month candles", "calendar": "month"},
)


def bucket_start(when: float, interval: int, calendar_unit: str | None = None) -> int:
    if calendar_unit == "month":
        stamp = time.gmtime(when)
        return int(calendar.timegm((stamp.tm_year, stamp.tm_mon, 1, 0, 0, 0, 0, 0, 0)))
    return int(when) // interval * interval


def next_bucket(stamp: int, interval: int, calendar_unit: str | None = None) -> int:
    if calendar_unit == "month":
        current = time.gmtime(stamp)
        year = current.tm_year + (1 if current.tm_mon == 12 else 0)
        month = 1 if current.tm_mon == 12 else current.tm_mon + 1
        return int(calendar.timegm((year, month, 1, 0, 0, 0, 0, 0, 0)))
    return stamp + interval


def shift_buckets(stamp: int, count: int, interval: int, calendar_unit: str | None = None) -> int:
    if calendar_unit == "month":
        current = time.gmtime(stamp)
        month_index = current.tm_year * 12 + (current.tm_mon - 1) + count
        year, month = divmod(month_index, 12)
        return int(calendar.timegm((year, month + 1, 1, 0, 0, 0, 0, 0, 0)))
    return stamp + count * interval


class CandleBook:
    """Keep a rolling candle series for each configured instrument."""

    def __init__(
        self,
        instruments: list[int],
        *,
        interval: int = 5,
        limit: int = 48,
        seen_limit: int = 4096,
        calendar_unit: str | None = None,
    ):
        if interval < 1 or limit < 1 or seen_limit < 1:
            raise ValueError("candle interval, limit and seen_limit must be positive")
        self.interval = interval
        self.limit = limit
        self.calendar_unit = calendar_unit
        self._series: dict[int, list[dict]] = {int(instrument): [] for instrument in instruments}
        self._seen: set[int] = set()
        self._seen_order: deque[int] = deque()
        self._seen_limit = seen_limit

    def add_fill(
        self,
        execution_id: int,
        instrument: int,
        price: int,
        quantity: int,
        when: float | None = None,
    ) -> bool:
        """Record one trade. The second fill of the same execution is ignored."""
        execution_id = int(execution_id)
        if execution_id in self._seen:
            return False
        if len(self._seen_order) == self._seen_limit:
            self._seen.discard(self._seen_order.popleft())
        self._seen.add(execution_id)
        self._seen_order.append(execution_id)
        self.add_trade(instrument, price, quantity, when)
        return True

    def add_trade(
        self,
        instrument: int,
        price: int,
        quantity: int,
        when: float | None = None,
    ) -> None:
        instrument = int(instrument)
        series = self._series.get(instrument)
        if series is None or int(quantity) <= 0:
            return
        price = int(price)
        quantity = int(quantity)
        when = time.time() if when is None else float(when)
        bucket = bucket_start(when, self.interval, self.calendar_unit)
        if series and bucket < series[-1]["t"]:
            self._insert_late(series, bucket, price, quantity)
            return
        if series and series[-1]["t"] == bucket:
            candle = series[-1]
            candle["h"] = max(candle["h"], price)
            candle["l"] = min(candle["l"], price)
            candle["c"] = price
            candle["v"] += quantity
        else:
            series.append({"t": bucket, "o": price, "h": price, "l": price, "c": price, "v": quantity})
        self._trim(series, bucket)

    def snapshot(self, now: float | None = None) -> dict[int, list[dict]]:
        now = time.time() if now is None else float(now)
        current = bucket_start(now, self.interval, self.calendar_unit)
        out: dict[int, list[dict]] = {}
        for instrument, series in self._series.items():
            out[instrument] = self._window(series, current)
        return out

    def _insert_late(self, series: list[dict], bucket: int, price: int, quantity: int) -> None:
        for candle in series:
            if candle["t"] == bucket:
                candle["h"] = max(candle["h"], price)
                candle["l"] = min(candle["l"], price)
                candle["v"] += quantity
                return
            if candle["t"] > bucket:
                break
        series.append({"t": bucket, "o": price, "h": price, "l": price, "c": price, "v": quantity})
        series.sort(key=lambda candle: candle["t"])

    def _trim(self, series: list[dict], bucket: int) -> None:
        cutoff = shift_buckets(bucket, -(self.limit * 2), self.interval, self.calendar_unit)
        while series and series[0]["t"] < cutoff:
            series.pop(0)

    def _window(self, series: list[dict], current: int) -> list[dict]:
        if not series:
            return []
        start = max(series[0]["t"], shift_buckets(current, -(self.limit - 1), self.interval, self.calendar_unit))
        by_time = {candle["t"]: candle for candle in series}
        last_close = None
        for candle in series:
            if candle["t"] < start:
                last_close = candle["c"]
            else:
                break
        rows: list[dict] = []
        stamp = start
        while stamp <= current:
            candle = by_time.get(stamp)
            if candle is not None:
                rows.append(dict(candle))
                last_close = candle["c"]
            elif last_close is not None:
                rows.append(
                    {"t": stamp, "o": last_close, "h": last_close, "l": last_close, "c": last_close, "v": 0}
                )
            stamp = next_bucket(stamp, self.interval, self.calendar_unit)
        return rows[-self.limit :]


class CandleScales:
    """Keep the same fills on each selectable candle scale."""

    def __init__(self, instruments: list[int], scales: tuple[dict, ...] = CANDLE_SCALES):
        if not scales:
            raise ValueError("at least one candle scale is required")
        self.scales = tuple(dict(scale) for scale in scales)
        self.books = {
            int(scale["interval"]): CandleBook(
                instruments,
                interval=int(scale["interval"]),
                limit=int(scale["limit"]),
                calendar_unit=scale.get("calendar"),
            )
            for scale in self.scales
        }
        self.interval = min(self.books)

    def add_fill(
        self,
        execution_id: int,
        instrument: int,
        price: int,
        quantity: int,
        when: float | None = None,
    ) -> bool:
        added = False
        for book in self.books.values():
            if book.add_fill(execution_id, instrument, price, quantity, when):
                added = True
        return added

    def snapshot(self, now: float | None = None) -> dict[int, dict[int, list[dict]]]:
        return {interval: book.snapshot(now) for interval, book in self.books.items()}

"""Build time-bucketed OHLC candles from unique exchange fills."""

from __future__ import annotations

import time
from collections import deque


# Interval seconds, candle count, and the button label for each live scale.
CANDLE_SCALES = (
    {"interval": 5, "limit": 48, "label": "5s"},
    {"interval": 15, "limit": 48, "label": "15s"},
    {"interval": 60, "limit": 60, "label": "1m"},
)


class CandleBook:
    """Keep a rolling candle series for each configured instrument."""

    def __init__(
        self,
        instruments: list[int],
        *,
        interval: int = 5,
        limit: int = 48,
        seen_limit: int = 4096,
    ):
        if interval < 1 or limit < 1 or seen_limit < 1:
            raise ValueError("candle interval, limit and seen_limit must be positive")
        self.interval = interval
        self.limit = limit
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
        bucket = int(when) // self.interval * self.interval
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
        current = int(now) // self.interval * self.interval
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
        cutoff = bucket - (self.limit * 2 * self.interval)
        while series and series[0]["t"] < cutoff:
            series.pop(0)

    def _window(self, series: list[dict], current: int) -> list[dict]:
        if not series:
            return []
        start = max(series[0]["t"], current - (self.limit - 1) * self.interval)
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
            stamp += self.interval
        return rows[-self.limit :]


class CandleScales:
    """Keep the same fills on each selectable candle scale."""

    def __init__(self, instruments: list[int], scales: tuple[dict, ...] = CANDLE_SCALES):
        if not scales:
            raise ValueError("at least one candle scale is required")
        self.scales = tuple(dict(scale) for scale in scales)
        self.books = {
            int(scale["interval"]): CandleBook(
                instruments, interval=int(scale["interval"]), limit=int(scale["limit"])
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

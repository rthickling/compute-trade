"""Choose crossing house orders that shrink an oversized book."""

from __future__ import annotations

BUY = 1
SELL = 2
HOUSE_FIRM = "HOUSE"


def plan_sweep(
    orders: dict[int, dict] | list[dict],
    *,
    active: bool = False,
    above_instrument: int = 16,
    below_instrument: int = 8,
    above_total: int = 32,
    below_total: int = 12,
    max_fills: int = 16,
) -> dict | None:
    """Return one aggressive house order, or None when the book is small enough.

    The first call uses the high watermarks. Once a sweep is active, later
    calls keep going until every instrument and the whole book are under the
    low watermarks.
    """
    rows = list(orders.values()) if isinstance(orders, dict) else list(orders)
    if not rows or max_fills < 1:
        return None

    by_instrument: dict[int, list[dict]] = {}
    for row in rows:
        by_instrument.setdefault(int(row["instrument"]), []).append(row)

    instrument_limit = below_instrument if active else above_instrument
    total_limit = below_total if active else above_total
    crowded = [instrument for instrument, items in by_instrument.items() if len(items) > instrument_limit]
    if len(rows) <= total_limit and not crowded:
        return None

    candidates = crowded or list(by_instrument)
    instrument = max(candidates, key=lambda item: (len(by_instrument[item]), item))
    items = by_instrument[instrument]
    buys = [row for row in items if int(row["side"]) == BUY]
    sells = [row for row in items if int(row["side"]) == SELL]
    if len(buys) >= len(sells) and buys:
        resting = sorted(buys, key=lambda row: (-int(row["price"]), int(row["priority"]), int(row["order_id"])))
        take_side = SELL
    elif sells:
        resting = sorted(sells, key=lambda row: (int(row["price"]), int(row["priority"]), int(row["order_id"])))
        take_side = BUY
    else:
        return None

    chosen = resting[:max_fills]
    quantity = sum(int(row["remaining"]) for row in chosen)
    if quantity <= 0:
        return None
    return {
        "instrument": instrument,
        "side": take_side,
        "price": int(chosen[-1]["price"]),
        "quantity": quantity,
    }

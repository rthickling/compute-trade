"""Plan two-sided market-maker quotes for the demonstration book."""

from __future__ import annotations

BUY = 1
SELL = 2
MAKE_FIRM = "MAKE"
DEFAULT_MID = 10000
LEVELS = 3
QUANTITY = 10
HALF_SPREAD = 2


def default_mid(instrument: int) -> int:
    return DEFAULT_MID


def desired_quotes(
    instrument: int,
    mid: int,
    *,
    levels: int = LEVELS,
    quantity: int = QUANTITY,
    half_spread: int = HALF_SPREAD,
) -> list[dict]:
    quotes: list[dict] = []
    for offset in range(levels):
        bid = mid - half_spread - offset
        ask = mid + offset
        if bid >= 1:
            quotes.append(
                {"instrument": int(instrument), "side": BUY, "price": bid, "quantity": quantity}
            )
        if ask >= 1:
            quotes.append(
                {"instrument": int(instrument), "side": SELL, "price": ask, "quantity": quantity}
            )
    return quotes


def _others(book: list[dict], instrument: int, own_ids: set[int]) -> list[dict]:
    return [
        row
        for row in book
        if int(row["instrument"]) == instrument and int(row["order_id"]) not in own_ids
    ]


def would_cross(quote: dict, book: list[dict], own_ids: set[int]) -> bool:
    others = _others(book, int(quote["instrument"]), own_ids)
    if int(quote["side"]) == BUY:
        asks = [int(row["price"]) for row in others if int(row["side"]) == SELL]
        return bool(asks) and int(quote["price"]) >= min(asks)
    bids = [int(row["price"]) for row in others if int(row["side"]) == BUY]
    return bool(bids) and int(quote["price"]) <= max(bids)


def plan_make(
    instruments: list[int],
    book: dict[int, dict] | list[dict],
    own_orders: list[dict],
    last_prices: dict[int, int] | None = None,
    *,
    levels: int = LEVELS,
    quantity: int = QUANTITY,
) -> dict | None:
    """Return one cancel or quote that moves the book toward the target quotes."""
    rows = list(book.values()) if isinstance(book, dict) else list(book)
    last_prices = last_prices or {}
    own_ids = {int(order["order_id"]) for order in own_orders}
    desired: list[dict] = []
    for instrument in instruments:
        mid = int(last_prices.get(int(instrument), default_mid(int(instrument))))
        desired.extend(desired_quotes(int(instrument), mid, levels=levels, quantity=quantity))

    wanted = {(quote["instrument"], quote["side"], quote["price"]) for quote in desired}
    claimed: set[tuple[int, int, int]] = set()
    for order in own_orders:
        key = (int(order["instrument"]), int(order["side"]), int(order["price"]))
        if key not in wanted or key in claimed:
            return {"action": "cancel", "order": order}
        claimed.add(key)

    present = {
        (int(order["instrument"]), int(order["side"]), int(order["price"]))
        for order in own_orders
    }
    for quote in desired:
        key = (quote["instrument"], quote["side"], quote["price"])
        if key in present or would_cross(quote, rows, own_ids):
            continue
        return {"action": "order", **quote}
    return None

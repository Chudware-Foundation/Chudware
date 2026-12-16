"""Catalog offers shared by the Parts workspace and MCP. See contracts/parts.md §11."""
from __future__ import annotations

from decimal import Decimal
import math

from .fulfillment import shipment


def _positive(value) -> float | None:
    if isinstance(value, bool):
        return None
    try:
        number = float(value)
    except (TypeError, ValueError, OverflowError):
        return None
    return number if math.isfinite(number) and number > 0 else None


def catalog_price(record: dict, quantity: int = 1) -> dict:
    """Keep each seller, currency and packaging option together. Never extrapolate down."""
    params = record.get("params") or {}
    rows = [r for r in record.get("sourcing") or [] if isinstance(r, dict)]
    row = next((r for r in rows if r.get("price_breaks") or any(
        r.get(k) is not None for k in ("price", "unit_price", "price_usd"))), rows[0] if rows else params)
    currency = str(row.get("currency") or "").strip().upper()
    base = _positive(row.get("unit_price")) or _positive(row.get("price"))
    if not base and _positive(row.get("price_usd")):
        base, currency = _positive(row["price_usd"]), "USD"
    prices = {}
    ladder = row.get("price_breaks")
    valid = ladder is None or isinstance(ladder, list)
    for tier in (ladder or []) if valid else []:
        if not isinstance(tier, dict):
            valid = False
            break
        qty = tier.get("qty", tier.get("quantity"))
        unit = _positive(tier.get("unit_price"))
        cur = str(tier.get("currency") or currency).strip().upper()
        if (type(qty) is not int or not 0 < qty <= 2147483647 or unit is None
                or cur != currency or (qty in prices and prices[qty] != unit)):
            valid = False
            break
        prices[qty] = unit
    moq = row.get("moq") if row.get("moq") is not None else 1
    if type(moq) is not int or moq < 1:
        valid = False
    if not valid:
        base, prices, moq = None, {}, 1
    tiers = [{"qty": q, "unit_price": prices[q]} for q in sorted(prices)]
    # VendorPart.unit_price is an independent single-unit price. Browser hits
    # instead carry a display price copied from the first (possibly bulk) tier.
    price = _positive(row.get("unit_price")) if tiers else base
    for tier in tiers:
        if tier["qty"] <= quantity:
            price = tier["unit_price"]
    if quantity < moq:
        price = None
    total = float(Decimal(str(price)) * quantity) if price else None
    out = {"price": price, "currency": currency, "quantity": quantity,
           "ext_price": total if total and math.isfinite(total) else None,
           "price_breaks": tiers}
    for k in ("moq", "supplier", "offer_url", "fetched_ts"):
        if row.get(k) is not None:
            out[k] = row[k]
    stock = row.get("stock") if row.get("stock") is not None else params.get("stock")
    if type(stock) is int and stock >= 0:
        out.update(stock=stock, sufficient_stock=stock >= quantity)
    out.update(shipment(record))
    return out

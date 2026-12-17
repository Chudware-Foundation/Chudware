"""Catalog offers shared by the Parts workspace and MCP. See contracts/parts.md §11."""
from __future__ import annotations

from datetime import datetime, timezone
from decimal import Decimal
import math
import time

from .fulfillment import shipment

#: A price read longer ago than this is flagged as possibly out of date.
PRICE_STALE_S = 3600


def _positive(value) -> float | None:
    if isinstance(value, bool):
        return None
    try:
        number = float(value)
    except (TypeError, ValueError, OverflowError):
        return None
    return number if math.isfinite(number) and number > 0 else None


def _epoch(stamp) -> float | None:
    """``fetched_ts`` as epoch seconds: vendor parts store a number, browser rows ISO-8601."""
    if isinstance(stamp, (int, float)) and not isinstance(stamp, bool):
        return float(stamp) if math.isfinite(stamp) and stamp > 0 else None
    try:
        when = datetime.fromisoformat(str(stamp).strip().replace("Z", "+00:00"))
    except ValueError:
        return None
    return (when if when.tzinfo else when.replace(tzinfo=timezone.utc)).timestamp()


def catalog_price(record: dict, quantity: int = 1) -> dict:
    """Keep each seller, currency and packaging option together. Never extrapolate down."""
    params = record.get("params") or {}
    rows = [r for r in record.get("sourcing") or [] if isinstance(r, dict)]
    row = next((r for r in rows if r.get("price_breaks") or any(
        r.get(k) is not None for k in ("price", "unit_price", "price_usd", "listed_price"))),
        rows[0] if rows else params)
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
    basis = row.get("price_basis")
    pack, pack_price = row.get("pack_qty"), _positive(row.get("pack_price"))
    packed = (basis == "pack" and not tiers and type(pack) is int and pack > 1
              and pack_price is not None)
    if basis == "unknown" or (basis == "pack" and not packed):
        # The page did not say what the figure buys: never total it as a unit price.
        price, tiers = None, []
    elif packed:
        price = float(Decimal(str(pack_price)) / pack)
    if quantity < moq:
        price = None
    if packed and price:
        packs = -(-quantity // pack)
        total = float(Decimal(str(pack_price)) * packs)
    else:
        total = float(Decimal(str(price)) * quantity) if price else None
    out = {"price": price, "currency": currency, "quantity": quantity,
           "ext_price": total if total and math.isfinite(total) else None,
           "price_breaks": tiers}
    if packed:
        out.update(price_basis="pack", pack_qty=pack, pack_price=pack_price)
        if price:
            out["packs"] = packs
    elif basis == "unknown" or basis == "pack":
        listed = _positive(row.get("listed_price")) or pack_price
        if listed:
            out.update(price_basis="unknown", listed_price=listed)
    for k in ("moq", "supplier", "offer_url", "fetched_ts"):
        if row.get(k) is not None:
            out[k] = row[k]
    fetched = _epoch(row.get("fetched_ts"))
    if fetched is not None:
        age = max(0, int(time.time() - fetched))
        out.update(price_age_s=age, price_stale=age > PRICE_STALE_S)
    stock = row.get("stock") if row.get("stock") is not None else params.get("stock")
    if type(stock) is int and stock >= 0:
        out.update(stock=stock, sufficient_stock=stock >= quantity)
    out.update(shipment(record))
    return out

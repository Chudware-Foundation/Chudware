"""Shipment evidence and search priority. See contracts/parts.md §13."""
from __future__ import annotations

import re

# Discovery hints only. A distributor can also list backorders, marketplace
# offers and factory-direct shipments. Never infer the warehouse of an SKU.
US_DISTRIBUTION = frozenset({
    "mcmaster", "fastenal", "grainger", "misumi", "onlinemetals", "metalsdepot",
    "speedymetals", "coremarkmetals", "digikey", "mouser", "pololu", "servocity",
    "homedepot", "lowes", "acehardware", "harborfreight", "tractorsupply",
})


def shipment(record: dict) -> dict:
    """Use only offer-level dispatch data. Never consult country of manufacture."""
    if record.get("source") != "live":
        return {}
    params = record.get("params") or {}
    site = params.get("site") or str(record.get("part_id", "")).removeprefix("catalog:").split("::")[0]
    country = str(params.get("ship_from_country") or "").strip().upper()
    evidence = str(params.get("ship_from_source") or "")
    if re.fullmatch("[A-Z]{2}", country) and evidence.startswith("https://"):
        return {"shipping_status": "us_dispatch" if country == "US" else "international_dispatch",
                "ship_from_country": country, "ship_from_source": evidence}
    return {"shipping_status": "us_distribution" if site in US_DISTRIBUTION else "unverified"}


def dispatch_rank(status: str) -> int:
    return {"": 0, "us_dispatch": 1, "us_distribution": 2,
            "unverified": 3, "international_dispatch": 4}.get(status, 3)

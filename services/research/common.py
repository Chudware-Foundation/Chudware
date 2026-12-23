"""Shared helpers for ``services/research``: the v1 answer envelope, and timestamps.
Contract: ``contracts/research_tools.md`` §1 (envelope), §6 (degradation).

Kept dependency-light on purpose: no network, no heavy imports at module load.
"""
from __future__ import annotations

import datetime as _dt
from typing import Any

# confidence enum — contract §1.1
HIGH = "high"
MEDIUM = "medium"
LIMITED = "limited"
BUNDLED = "bundled"


def now_ts() -> str:
    """Current UTC instant as ISO-8601 with a ``Z`` suffix (contract ``fetched_ts``)."""
    return _dt.datetime.now(_dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def envelope(
    answer: Any,
    *,
    units: str | None = None,
    source_url: str | None = None,
    quote: str | None = None,
    fetched_ts: str | None = None,
    confidence: str = HIGH,
    cached: bool = False,
    **extra: Any,
) -> dict:
    """Build a §1 success envelope. Helper-specific fields pass through ``extra`` and
    sit *alongside* the envelope keys (never renaming them)."""
    env: dict[str, Any] = {
        "ok": True,
        "answer": answer,
        "units": units,
        "source_url": source_url,
        "quote": quote,
        "fetched_ts": fetched_ts or now_ts(),
        "confidence": confidence,
        "cached": cached,
    }
    env.update(extra)
    return env


def fail(reason: str, hint: str) -> dict:
    """Contract §6 degradation shape — never raise across the tool boundary."""
    return {"ok": False, "reason": reason, "hint": hint}

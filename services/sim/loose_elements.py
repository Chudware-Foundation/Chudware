"""Headline values that lie on loose elements of the mesh (core/sim/loose_elements.h).

The solver keeps such a value, adds ``<key>_note`` beside it and gives the same value for the
rest of the part in ``summary["loose_elements"]``. Whatever copies one of those values takes its
mark along with ``marks``.
"""

import math


def _block(summary):
    block = summary.get("loose_elements") if isinstance(summary, dict) else None
    return block if isinstance(block, dict) else {}


def affected(summary, key) -> bool:
    return key in (_block(summary).get("affected") or [])


def elsewhere(summary, key):
    """The value of ``key`` over the rest of the part, or None."""
    value = (_block(summary).get("elsewhere") or {}).get(key)
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
        return None
    return value


def note(summary, key) -> str:
    if not affected(summary, key):
        return ""
    return (summary.get(f"{key}_note")
            or "Lies on or beside a loose element of the mesh and may be false.")


def marks(summary) -> dict:
    """What a copied row must carry: the block and the note of every marked value."""
    block = _block(summary)
    if not block:
        return {}
    return {"loose_elements": block,
            **{f"{key}_note": note(summary, key) for key in block.get("affected") or []}}

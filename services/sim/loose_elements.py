"""Headline values that are not the part's own: those on loose elements of the mesh
(core/sim/loose_elements.h) and those at a sharp inner corner (core/sim/inner_corner.h).

The solver keeps such a value, adds ``<key>_note`` beside it and gives the same value for the
rest of the part in ``summary["loose_elements"]`` or ``summary["inner_corner"]``. Whatever copies
one of those values takes its mark along with ``marks``.
"""

import math

_BLOCKS = {
    "loose_elements": ("on a loose mesh element, may be false",
                       "Lies on or beside a loose element of the mesh and may be false."),
    "inner_corner": ("at a sharp inner corner, where it follows the mesh",
                     "Lies at a sharp inner corner, where the exact stress has no limit, so it "
                     "follows the mesh."),
}


def _blocks(summary):
    """The name and content of every block the summary carries."""
    if not isinstance(summary, dict):
        return []
    return [(name, summary[name]) for name in _BLOCKS if isinstance(summary.get(name), dict)]


def block_name(summary, key) -> str:
    """The block that marks ``key``: "loose_elements", "inner_corner" or ""."""
    return next((name for name, block in _blocks(summary) if key in (block.get("affected") or [])), "")


def affected(summary, key) -> bool:
    return bool(block_name(summary, key))


def elsewhere(summary, key):
    """The value of ``key`` over the rest of the part, or None."""
    name = block_name(summary, key)
    value = (summary[name].get("elsewhere") or {}).get(key) if name else None
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
        return None
    return value


def where(summary, key) -> str:
    """A few words for a value in running text."""
    name = block_name(summary, key)
    return _BLOCKS[name][0] if name else ""


def note(summary, key) -> str:
    name = block_name(summary, key)
    return (summary.get(f"{key}_note") or _BLOCKS[name][1]) if name else ""


def marks(summary) -> dict:
    """What a copied row must carry: the blocks and the note of every marked value."""
    out = {}
    for name, block in _blocks(summary):
        out[name] = block
        out.update({f"{key}_note": note(summary, key) for key in block.get("affected") or []})
    return out

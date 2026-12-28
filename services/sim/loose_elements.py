"""Headline values that are not the part's own: those on loose elements of the mesh
(core/sim/loose_elements.h), those at a sharp inner corner (core/sim/inner_corner.h), those
beside a sharp edge that a part presses on, and those where a bolt squeezes the part.

The solver keeps such a value, adds ``<key>_note`` beside it and gives the same value for the
rest of the part in the block of that name, one of ``BLOCKS``. Whatever copies one of those
values takes its mark along with ``marks``.
"""

import math

# Words for the place in running text, the note, and what the value elsewhere leaves out.
_BLOCKS = {
    "loose_elements": ("on a loose mesh element, may be false",
                       "Lies on or beside a loose element of the mesh and may be false.",
                       "the loose elements"),
    "inner_corner": ("at a sharp inner corner, where it follows the mesh",
                     "Lies at a sharp inner corner, where the exact stress has no limit, so it "
                     "follows the mesh.",
                     "the sharp inner corners"),
    "contact_edges": ("beside a sharp edge that a part presses on, where it follows the mesh",
                      "Lies beside a sharp edge that a part presses on, where the exact stress has "
                      "no limit, so it follows the mesh.",
                      "the sharp edges where parts touch"),
    "bolt_squeeze": ("between the head and nut of a bolt, where the pressure under the head decides",
                     "Lies between the head and nut of a bolt. The pressure under the head judges how "
                     "hard the bolt may squeeze the part there.",
                     "the squeeze of the bolts"),
}
BLOCKS = tuple(_BLOCKS)


def _blocks(summary):
    """The name and content of every block the summary carries."""
    if not isinstance(summary, dict):
        return []
    return [(name, summary[name]) for name in _BLOCKS if isinstance(summary.get(name), dict)]


def block_name(summary, key) -> str:
    """The block that marks ``key``, one of ``BLOCKS``, or ""."""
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


def judged(summary, key):
    """The value of ``key`` that decides. A tight bolt squeezes the metal under its head on purpose, and
    the bolt check judges that, so there it is the value without the squeeze. Any other mark leaves the
    value as it is: nothing vouches for those places. The safety factor of a study with a honeycomb core
    or a ply is also that along its own directions, and None where nobody gave its strengths."""
    if key == "min_fos" and isinstance(summary, dict) and "directional_fos" in summary:
        along, beside = summary["directional_fos"], summary.get("directional_fos_raw")
        rest = judged({k: v for k, v in summary.items() if k != "directional_fos"}, key)
        if along is None or rest is None:
            return None
        return min(rest, along, beside if beside is not None and beside < 1.0 else along)
    if block_name(summary, key) == "bolt_squeeze" and not summary["bolt_squeeze"].get("also_left_out"):
        value = elsewhere(summary, key)
        if value is not None:
            return value
    return summary.get(key) if isinstance(summary, dict) else None


def where(summary, key) -> str:
    """A few words for a value in running text."""
    name = block_name(summary, key)
    return _BLOCKS[name][0] if name else ""


def left_out(summary, key) -> str:
    """What the value elsewhere leaves out."""
    name = block_name(summary, key)
    if not name:
        return ""
    also = [other for other in summary[name].get("also_left_out") or [] if other in _BLOCKS]
    return " and ".join(_BLOCKS[place][2] for place in (name, *also))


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

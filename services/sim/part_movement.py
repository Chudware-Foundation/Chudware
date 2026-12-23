"""Results of a part that moves more than its own size (core/sim/part_movement.h).

The solver keeps stress and movement for diagnosis, sets every safety factor to null and puts
the reason in ``summary["fos_note"]``. No reader may work out a margin, a verdict or a life.
"""


def not_valid(summary) -> str:
    """Why the stress of this result says nothing about strength, or ""."""
    if isinstance(summary, dict) and summary.get("min_fos") is None:
        note = summary.get("fos_note")
        if isinstance(note, str):
            return note
    return ""


def no_safety_factor(summary) -> str:
    """Why this result has no safety factor, or "" when it has one. Contact on linear elements
    gives the reason in ``draft`` and has none of the keys."""
    if why := not_valid(summary):
        return why
    if isinstance(summary, dict) and summary.get("min_fos") is None:
        draft = summary.get("draft")
        if isinstance(draft, str):
            return draft
    return ""

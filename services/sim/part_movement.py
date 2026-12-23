"""Results of a part that moves more than its own size (core/sim/part_movement.h).

The solver keeps stress and movement for diagnosis, sets every safety factor to null and puts
the reason in ``summary["fos_note"]``. No reader may work out a margin, a verdict or a life.
"""


def no_safety_factor(summary) -> str:
    """Why this result has no safety factor, or "" when it has one."""
    if isinstance(summary, dict) and summary.get("min_fos") is None:
        for key in ("fos_note", "draft"):  # draft: linear elements, no safety factor at all
            if isinstance(summary.get(key), str):
                return summary[key]
    return ""

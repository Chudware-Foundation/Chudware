"""Criterion rows that carry no verdict (contracts/civil_schema.md, amendment 2026-12-22).

``pass`` is True or False only when the check was made on a valid result. It is
None when it was not, and ``note`` says why, so nothing can count it as a pass.
"""
from __future__ import annotations


def not_checked(check, element_id, value, limit, units, criterion, reference, note, **extra):
    return {"check": check, "element_id": element_id, "value": value, "limit": limit, "units": units,
            "pass": None, "criterion": criterion, "reference": reference, "note": note, **extra}


def withhold(rows, note):
    """The same rows with every verdict removed, for a result that is not a solution."""
    return [{**row, "pass": None, "note": note} for row in rows]


def tally(rows):
    return {"checks_failed": sum(row["pass"] is False for row in rows),
            "checks_not_checked": sum(row["pass"] is None for row in rows),
            "checks_total": len(rows)}

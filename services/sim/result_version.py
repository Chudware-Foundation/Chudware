"""Which solver a saved simulation result came from.

`RESULT_VERSION` is saved with every result as `result_version`. It equals `kResultVersion` in
core/sim/result_version.h, which says when to raise it; raise both together
(services/mcp/test_gsl_tools.py compares them). A result without a number is from 0.3.11 or older.
"""
from __future__ import annotations

RESULT_VERSION = 1
OLD_RESULT = ("Solved with an earlier version of Chudware. Run it again before you rely on it.")

# Pipe networks, sizing and site records: formula results in their own panels, merged from several
# calculations, so one number cannot say what each part came from.
_NOT_VERSIONED = {"piping_network", "vessel", "duct_system", "hydraulic_circuit", "civil_site"}
_NO_RESULT = ("failed", "cancelled", "discarded")


def stamp(record: dict) -> None:
    """Mark a record whose results were just computed."""
    if record.get("results") and record.get("type") not in _NOT_VERSIONED:
        record["result_version"] = RESULT_VERSION


def is_old(record: dict) -> bool:
    """Whether a saved study holds a result of an earlier solver. Topology: its latest run."""
    if record.get("type") in _NOT_VERSIONED:
        return False
    results = record.get("results")
    source = record
    runs = record.get("runs")
    if record.get("type") == "topology" and isinstance(runs, list):
        if not runs or not isinstance(runs[-1], dict):
            return False
        source = runs[-1]
    elif not results:
        headline = str(record.get("result_summary") or "")
        if not headline or headline.startswith("Contact:") or any(w in headline for w in _NO_RESULT):
            return False
    version = source.get("result_version")
    if version is None and isinstance(results, dict):
        version = results.get("result_version")
    return not isinstance(version, int) or version < RESULT_VERSION

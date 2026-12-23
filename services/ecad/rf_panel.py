"""RF panel bridge. The desktop and the tool surface share the same calculations."""
from __future__ import annotations

import math
import json

_ACTIONS = {
    "design": "ecad_antenna_design",
    "place": "ecad_antenna_design",
    "analyze": "ecad_antenna_analyze",
}


def _antenna(name, options):
    """Bind just one of the nested tool functions, without starting an MCP server."""
    from services.mcp.antenna_tools import register_antenna_tools
    from services.mcp.cad_common import script_call_scope

    class Capture:
        def tool(self, *args, **kwargs):
            def bind(fn):
                if fn.__name__ == name:
                    self.handler = fn
                return fn
            return bind

    capture = Capture()
    register_antenna_tools(capture)
    with script_call_scope(True):  # the panel waits for the answer; it cannot poll a job
        return json.loads(capture.handler(**options))


def _measure(board, action, args):
    # Work directly on the session snapshot. An inspection must never bind an
    # unsaved board to a new path or save pending edits.
    from services.ecad import board_em
    from services.mcp.ecad_sim_tools import _validate_stackup_for_sim

    _validate_stackup_for_sim(board)
    target = float(args.get("target", 100 if action == "pair" else 50))
    tolerance = float(args.get("tolerance_pct", 10))
    freq = float(args["freq_ghz"])
    if not all(math.isfinite(n) and n > 0 for n in (target, tolerance, freq)):
        raise ValueError("Enter a positive target, tolerance and frequency.")
    if action == "line":
        r = board_em.net_impedance(board, args["net_or_ref"], target, tolerance)
    else:
        if args["net_p"] == args["net_n"]:
            raise ValueError("Select two different nets.")
        r = board_em.pair_impedance(board, args["net_p"], args["net_n"], target, tolerance)
    roughness = float((board.get("rules") or {}).get("roughness_um") or 0)
    return {"ok": True, "complete": r["complete"],
            "pass": r["complete"] and r["within_tolerance"],
            "loss": board_em.net_loss(r, freq, roughness),
            "warnings": r["problems"],
            **{k: r[k] for k in ("z0", "z0_min", "z0_max", "delay_ps", "skew_mm",
                                  "off_target_mm") if k in r}}


def run_action(params: dict) -> dict:
    from services.mcp.ecad_common import ecad_session, schema

    try:
        action = params.get("action")
        args = dict(params.get("options") or {})
        if action not in _ACTIONS and action not in ("line", "pair", "polish"):
            raise ValueError("Unknown RF panel action.")
        if {"doc_id", "place", "base_revision"} & args.keys():
            raise ValueError("Use the panel document and revision fields.")
        if action in ("line", "pair", "polish", "place"):
            doc_id = params.get("doc_id")
            if not isinstance(doc_id, str) or not doc_id:
                raise ValueError("Open a PCB document first.")
            session = ecad_session.get_session(doc_id)
            if not schema.is_board(session.doc) or session.doc_id != doc_id:
                raise ValueError("The selected document is not the active board.")
            if session.revision != params.get("base_revision"):
                raise ValueError("The board changed. Refresh the preview and try again.")
            if action in ("line", "pair"):
                return _measure(session.doc, action, args)
            if action == "polish":
                from services.mcp import board_flow
                if not isinstance(args.get("organic"), bool):
                    raise ValueError("Select the trace processing mode.")
                opts = {"organic": args["organic"]}
                if args.get("net"):
                    opts["targets"] = {str(args["net"]): float(args["target"])}
                return board_flow.optimize_board_traces(session, opts)
            args.update(place=True, doc_id=doc_id, base_revision=session.revision)
        result = _antenna(_ACTIONS[action], args)
        if not result.get("ok") and not isinstance(result.get("error"), str):
            result["error"] = str(result.get("error") or result.get("message") or "RF request failed.")
        return result
    except Exception as exc:
        return {"ok": False, "error": str(exc)}

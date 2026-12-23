"""mission_tools.py — MCP surface for deterministic mission planning.

Three thin tools over the deterministic pipeline glue:

  * ``mission_start(request)``   — validate the request into a manifest (via an
    injected or role-driven intake) and compile the mission DAG; returns the
    run_id + manifest + planned graph (or the block reason).
  * ``mission_status(run_id)``   — render the mission's phase state from the ledger
    (what mission control + the GUI consume — a pure ledger read).
  * ``replan_request(payload)``  — route an ``aicad.replan/1`` request per §17 and
    report who must approve.

These mirror the ``register_<family>_tools(mcp)`` + nested ``@mcp.tool()`` pattern
used by ``services/dag/mcp_tools.py`` and ``services/mcp/ledger_tools.py``.
These tools expose mission planning to MCP clients and the GUI worker.

Process model: missions planned here execute in-process —
``dag_run`` drives the compiled graph inside the calling MCP/GUI-worker
process; nothing here spawns worker subprocesses. Any future subprocess-based
agent worker must go through ``daemon_bridge.spawn_agent_worker`` so it runs
as a supervised child of chudware-hostd (survives client exit, dies with the
daemon, blocks daemon idle-exit while running).
"""
from __future__ import annotations

from typing import Any, Optional


def register_mission_tools(mcp) -> None:
    """Register mission_start / mission_status / replan_request on *mcp*."""

    @mcp.tool()
    def mission_start(
        request: str,
        manifest: Optional[dict] = None,
        run_id: Optional[str] = None,
        autonomy_default: str = "approve",
        tier: Optional[str] = None,
    ) -> dict:
        """Validate a deliverable manifest and compile a mission DAG; run it with dag_run.

        Without manifest, returns a template, valid deliverable kinds and check
        tools. Author it or use intake_analyst. Invalid manifests or blocking
        ambiguities return findings rather than a graph.
        tier (local-24k, local-48k, mid or frontier) sets each node's generation
        profile, not its provider or model; omit it to leave the graph unchanged.
        """
        from services.agent.pipeline import (
            validate_manifest, manifest_valid, blocking_ambiguities,
            manifest_template, manifest_draft, normalize_manifest)
        from services.agent.pipeline.manifest import (
            VALID_KINDS, KNOWN_CHECK_TOOLS)
        from services.dag.mission_template import build_mission_graph
        from services.dag import session

        if manifest is None:
            # The refusal has to be ACTIONABLE. It used to name
            # `run_mission(request, provider, intake_fn=...)` — a Python API no
            # model can call — and never said what a manifest looks like, so the
            # only reachable path was to guess §16 from nothing. Live 2026-07-29
            # (case bench, K3): the model reasoned "manifest shape - unknown
            # schema", declined to risk the call, narrated its next step instead,
            # and the turn ended no_code having built nothing. Hand back the
            # template it needs to succeed on the very next completion.
            return {
                "ok": False,
                "reason": "INTAKE not run: mission_start needs a deliverable "
                          "manifest. Fill in `manifest_template` below (or have "
                          "intake_analyst produce one) and call mission_start "
                          "again with it as `manifest`.",
                "manifest_template": manifest_template(),
                "valid_kinds": sorted(VALID_KINDS),
                "known_check_tools": sorted(KNOWN_CHECK_TOOLS),
                "request": request,
            }

        # Repair the mechanical fields (schema constant, request_verbatim already
        # in hand as `request`, positional ids, string-shorthand deliverables)
        # before judging, so the model is bounced on meaning and never on
        # boilerplate. See pipeline.manifest.normalize_manifest for the live run
        # that motivated this.
        manifest, interpreted = normalize_manifest(manifest, request=request)
        findings = validate_manifest(manifest)
        finding_strs = [str(f) for f in findings]
        if not manifest_valid(findings):
            return {"ok": False, "reason": "manifest invalid (§16)",
                    "findings": finding_strs,
                    "interpreted": interpreted,
                    # Hand back the caller's OWN manifest with the blanks marked:
                    # findings alone say what is wrong, not what right looks like,
                    # and a generic template makes it re-derive work it already did.
                    "manifest_draft": manifest_draft(manifest),
                    "valid_kinds": sorted(VALID_KINDS),
                    "known_check_tools": sorted(KNOWN_CHECK_TOOLS)}
        blocking = blocking_ambiguities(findings)
        if blocking:
            return {"ok": False, "reason": "blocking ambiguity — route to CLARIFY",
                    "findings": [str(f) for f in blocking]}

        gid = run_id or "mission"
        graph = build_mission_graph(manifest, graph_id=gid,
                                    default_autonomy=autonomy_default,
                                    tier=tier)
        # Register the compiled graph as this session's plan so a bare dag_run()
        # executes IT.  Without this, dag_run's documented "omit graph_json to
        # reuse the last plan" affordance only ever saw dag_plan's output, and a
        # mission compiled here answered "no graph has been planned in this
        # session yet" (live 2026-08-06, run-92188923731943: three denials in a
        # row on a valid 7-node mission graph).
        session.remember_graph(graph, source=gid)
        return {
            "ok": True,
            "run_id": gid,
            "graph": graph,
            "deliverables": [d.get("id") for d in manifest.get("deliverables", [])],
            "findings": finding_strs,
            # What the harness filled in for you. A mission that starts on an
            # auto-supplied request_verbatim must SAY so -- silently accepting a
            # paraphrase as the user's words is how a mission drifts from the ask.
            "interpreted": interpreted,
            # Naming dag_run is only useful if the caller can REACH it: the
            # general lane starts without it and has to pull the pack first.
            # run_id=gid names a run that does not exist on disk yet: dag_run
            # STARTS it under that id, and only then can dag_status see it.
            "hint": f"execute with dag_run(graph_json=<graph>, run_id={gid!r}) — or just "
                    "dag_run(), which reuses this graph — then track via "
                    f"mission_status(run_id={gid!r}). If dag_run is not in your loadout, "
                    "call enable_tools(categories=[\"delegate\"]) first.",
            "next_actions": [f"dag_run(run_id={gid!r})",
                             f"dag_status(run_id={gid!r})"],
        }

    @mcp.tool()
    def mission_status(run_id: str, budget_tokens: int = 1200) -> dict:
        """Render a mission's phase state from the ledger (pure read).

        Returns the stage_log (phase entries/exits with their exit gates), the
        deliverable count, open questions, and a budgeted ledger render — the exact
        surface mission control + the GUI display.
        """
        try:
            from services.agent.ledger import Ledger, ledger_render, run_ledger_exists
        except Exception as exc:  # noqa: BLE001
            return {"ok": False, "reason": f"ledger unavailable: {exc}"}
        if not run_ledger_exists(run_id):
            return {"ok": False, "reason": f"nothing is noted under run {run_id!r}",
                    "hint": "ledger_note returns the run_id it wrote to; dag_status shows "
                            "the graph of a mission that has no notes yet."}
        try:
            led = Ledger.load(run_id)
        except Exception as exc:  # noqa: BLE001
            return {"ok": False, "reason": f"no ledger for run {run_id!r}: {exc}"}
        state = led.state
        stage_log = state.get("stage_log", [])
        current = None
        for s in reversed(stage_log):
            if not s.get("exited"):
                current = s.get("stage")
                break
        return {
            "ok": True,
            "run_id": run_id,
            "current_phase": current,
            "stage_log": stage_log,
            "phases_complete": [s["stage"] for s in stage_log if s.get("exited")],
            "open_questions": [q for q in state.get("questions", [])
                               if q.get("status") == "open"],
            "artifacts": state.get("artifacts", []),
            "render": ledger_render(led, budget_tokens),
        }

    @mcp.tool()
    def replan_request(payload: dict, run_id: Optional[str] = None) -> dict:
        """Route an ``aicad.replan/1`` request per §17 and report the approvers.

        This performs the DETERMINISTIC routing only (who must approve, whether an
        overseer audit fires, whether the user is required).  It does NOT auto-apply
        the change — approval is an orchestrator/overseer/user judgement; call the
        in-app ``apply_replan`` (or dag_replan for the splice) once ruled on.
        """
        from services.agent.pipeline import route_replan, validate_replan_request
        errs = validate_replan_request(payload)
        if errs:
            return {"ok": False, "reason": "invalid replan request", "errors": errs}
        decision = route_replan(payload)
        return {
            "ok": True,
            "scope": decision.scope,
            "approvers": list(decision.approvers),
            "overseer_audit": decision.overseer_audit,
            "user_required": decision.user_required,
            "routing_reason": decision.reason,
        }

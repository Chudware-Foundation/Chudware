"""tool_guidance.workspace — curated options for workspace tools + pseudo-tools.

The pseudo-tools (enable_tools / list_tool_categories / design_recipe /
delegate) have no live registry callable outside a mission dispatcher; their
guidance lives here with the workspace family.
"""
from __future__ import annotations

from typing import Any

ENTRIES: dict[str, dict[str, Any]] = {
    "workspace_status": {
        "prompt_note": (
            "One-call orient snapshot: project dir and open docs. Omit run_id "
            "in a chat turn. Call it before you touch docs you did not create."
        ),
    },
    "set_project": {
        "prompt_note": (
            "External MCP sessions only. If workspace_status shows the wrong project_dir, "
            "set this session's folder. It survives reload_server and leaves other "
            "sessions unchanged. The app uses its workspace folder."
        ),
    },
    "workspace_doc_events": {
        "prompt_note": (
            "Incremental per-doc event stream — pass the count of events you "
            "already have as since_seq."
        ),
    },
    "submit_bug_report": {
        "prompt_note": (
            "Only for OUR bugs (a schema-conformant call still fails, a crash, "
            "an unknown method) — never for ordinary retry-and-fix errors."
        ),
    },
    "reload_server": {
        "prompt_note": (
            "Only after the Chudware Python tools changed on disk mid-session; "
            "open documents survive, so call list_parts() afterwards for their ids."
        ),
    },
    "restart_engine": {
        "prompt_note": (
            "For hostd_unavailable or daemon_draining failures. It ends every session "
            "on the daemon, so a single stuck edit is ended with sim_cancel(job_id)."
        ),
    },
    "enable_tools": {
        "prompt_note": (
            "Enable only the packs the current step needs — every enabled "
            "tool costs prompt tokens for the rest of the turn. Eval's tool.X "
            "failing with 'registered but not available' means call "
            "enable_tools(tools=['X']) first."
        ),
    },
    "list_tool_categories": {
        "prompt_note": (
            "List the requestable category packs, then unlock with "
            "enable_tools(categories=[...])."
        ),
    },
    "design_recipe": {
        "prompt_note": (
            "Empty query lists the recipe catalog; a natural-language query "
            "returns ordered steps with params and verify hints."
        ),
    },
    "delegate": {
        "prompt_note": (
            "The brief must be fully self-contained — the child sees no chat "
            "history. Give role + concrete task + acceptance criteria."
        ),
    },
}

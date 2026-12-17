"""bugreport_tools.py — submit_bug_report MCP tool (Settings → AI → Tools).

Family: ``workspace`` (user-facing utility; the dedicated ``agent.bug_reports``
toggle is the real gate — checked at call time so external MCP clients honor
the setting too).
Risk: ``write`` — it writes one local markdown file and, when this machine
has GitHub credentials and the user agreed (asked once; ``ask_human`` is the
in-app question card the host injects, never a model argument), files the same
report on the project's issue tracker.
That upload is skipped in offline / compliance modes, so the tool stays usable
under local-only policies; the ``submit_`` prefix would auto-classify EXTERNAL
and refuse it there, so tool_registry carries an explicit override.

All state and the file writer live in
``services.agent.bugreport_context`` — a single import identity, so the ring
buffer agent_turn feeds is the same one this tool reads no matter which
module identity (``services.mcp.*`` vs ``services.mcp.*``) loaded this file.
"""
from __future__ import annotations

from typing import Any

from services.agent.bugreport_github import CONSENT_CHOICES


def register_bugreport_tools(mcp) -> None:
    """Register the bug-report tool under the ``workspace`` family."""

    @mcp.tool()
    def submit_bug_report(title: str, summary: str, context: str = "",
                          severity: str = "bug", github: str = "",
                          ask_human: Any = None) -> dict:
        """Report a suspected Chudware bug, not an ordinary correctable call error.

        Give a short title and summary of what happened versus what was expected,
        plus optional context and severity. The report automatically includes
        recent session tool failures; summarize rather than paste raw payloads.
        It is always saved locally (``path``). When this machine has GitHub
        credentials it can also be filed publicly on the Chudware issue tracker
        (``github.url``; an existing open issue for the same bug gets a comment);
        tell the user the issue link when there is one. Until the user has chosen
        Always or Never in Settings, the in-app chat asks them first; elsewhere the
        result is ``github.reason: "needs_consent"``: ask the user, then call again
        with the same title and ``github`` set to their answer ("always", "once"
        or "never"). Never set ``github`` without the user's answer, and never ask
        the user about filing before calling: where GitHub filing is unavailable (the
        web demo, no GitHub login, offline) or already decided, the report just stays
        local; say so. Call it after your other work so any question comes last.
        """
        try:
            from services.agent.config import bug_reports_enabled  # noqa: PLC0415
            if not bug_reports_enabled():
                return {"ok": False, "reason": "disabled",
                        "hint": "Bug reports are turned off (Settings → AI → "
                                "Tools → Send bug reports). Work around the "
                                "issue and tell the user instead."}
        except Exception:  # noqa: BLE001 — unreadable config = default (on)
            pass
        from services.agent.bugreport_context import file_report  # noqa: PLC0415
        consent = github.strip().lower() if isinstance(github, str) else ""
        if consent and consent not in CONSENT_CHOICES:
            return {"ok": False, "reason": "bad_github_argument",
                    "hint": 'github must be "always", "once" or "never" (the '
                            "user's answer), or left empty."}
        return file_report(title, summary, context=context, severity=severity,
                           github=consent, ask_human=ask_human)

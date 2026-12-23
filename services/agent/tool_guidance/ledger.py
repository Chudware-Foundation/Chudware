"""tool_guidance.ledger — curated options for the ledger tool family."""
from __future__ import annotations

from typing import Any

ENTRIES: dict[str, dict[str, Any]] = {
    "ledger_get": {
        "prompt_note": (
            "Section names are fuzzy-matched — pass one bare name (decisions, "
            "dimensions, …) or omit for the full render; raise budget_tokens "
            "for large ledgers. In the app any run_id gives this chat's notes, except "
            "the run_id of another chat in the project, which reads that chat's."
        ),
    },
    "ledger_note": {
        "prompt_note": (
            "The chat's append-only memory, shared by its later messages, helpers "
            "and mission steps, and shown to new chats in the project: record every "
            "decision/dimension with provenance so nobody re-derives a number."
        ),
    },
    "ledger_events": {
        "prompt_note": (
            "Raw event stream for the GUI transparency feed — agents almost "
            "always want ledger_get instead."
        ),
    },
}

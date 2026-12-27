"""copilot_mode_tools.py — per-mode tool allowlists for Agent|Plan|Swarm|Edit|Ask.

Contract (frozen): contracts/copilot_modes.md — the machine-readable data lives
in contracts/copilot_modes.json (``aicad.copilot_modes/1``) and is loaded at
import time below; this module keeps NO private copy of the sets. Parity of the
mode × tool matrix: services/agent/test_copilot_modes_parity.py.

  options.mode ∈ agent|plan|swarm|edit|ask
  Mode gates the tool set applied at agent_turn.run_turn (intersected with any
  role-card allowlist the caller already computed).

Policies:
  * ask/plan/edit — restricted mode lists UNION SHARED_DEFAULT_TOOLS (doc
    lifecycle, web, advisor, ask_user, baseline read/help) plus meta-tools
    enable_tools / list_tool_categories so the model can pull more categories.
  * plan  — agent-broad tool access MINUS geometry commit mutators; shared
            defaults (incl. make/save/open/close) stay so plan can build.
  * edit  — doc-scoped mutating tools; shared defaults still include new_part
            / close / import so edit can finish a simple part.
  * agent — full (None = unrestricted at mode layer; role card still applies)
  * swarm — full + the delegate/coordination tools kept in the set

Subagents (``delegate``) stay available in services/agent/swarm/edit/plan. Ask also
gets shared defaults (doc lifecycle + advise + web) so it never dead-ends.
"""
from __future__ import annotations

import json
import os
from pathlib import Path
from typing import Any, Iterable, Optional


def _contract_path() -> Path:
    """Locate contracts/copilot_modes.json (canonical mode data).

    Resolution: ``CHUDWARE_COPILOT_MODES_JSON`` (explicit file, tests) →
    ``<repo>/contracts/copilot_modes.json`` via this file's parents[2]
    (services/agent/ → repo root). Mirrors the C++ loader's order.
    """
    env = os.environ.get("CHUDWARE_COPILOT_MODES_JSON")
    if env:
        return Path(env)
    return Path(__file__).resolve().parents[2] / "contracts" / "copilot_modes.json"


def _load_contract() -> dict:
    with open(_contract_path(), encoding="utf-8") as fh:
        return json.load(fh)


_CONTRACT = _load_contract()

# Canonical mode vocabulary (frozen with host/core).
COPILOT_MODES = frozenset(_CONTRACT["modes"])
DEFAULT_MODE = _CONTRACT["default_mode"]

# Always-available floor across restricted modes so the agent can get work done,
# talk to the user, reach the advisor, search the web, and manage docs.
SHARED_DEFAULT_TOOLS: frozenset[str] = frozenset(_CONTRACT["shared_default_tools"])

# ---------------------------------------------------------------------------
# Allowlists (None = no mode-level restriction) — loaded from the contract JSON
# ---------------------------------------------------------------------------

# Ask: read, measure, check, simulate, calculate and research. Nothing that edits the design.
ASK_TOOLS: frozenset[str] = frozenset(_CONTRACT["mode_tools"]["ask"])

# Plan: same breadth as agent for research/sim/inspect/sourcing/delegate, but
# NEVER geometry/document commit mutators. Used when role_tools is empty (a
# concrete list is required because None cannot express a denylist). When a
# role card is present, apply_mode_tools subtracts mutators from that card
# instead of intersecting with this set — callers that must stay broad should
# pass role_tools=None for plan.
PLAN_TOOLS: frozenset[str] = frozenset(_CONTRACT["mode_tools"]["plan"])

# Edit: mutate current doc; no new_part / mission.
EDIT_TOOLS: frozenset[str] = frozenset(_CONTRACT["mode_tools"]["edit"])

# Explicit denylists used when intersecting open-ended role cards.
_MUTATING_TOOLS: frozenset[str] = frozenset(_CONTRACT["mutating_tools"])

_EDIT_DENIED: frozenset[str] = frozenset(_CONTRACT["edit_denied"])

# Tool-name prefix -> arguments that make a read-only tool write a file or a study.
READ_ONLY_REFUSED_ARGS: dict[str, tuple[str, ...]] = {
    prefix: tuple(names)
    for prefix, names in _CONTRACT.get("read_only_refused_args", {}).items()
}

# Swarm extras always kept when mode is swarm (unioned onto an open allowlist).
SWARM_EXTRA_TOOLS: frozenset[str] = frozenset(_CONTRACT["swarm_extra_tools"])

# Always-on MAIN-agent loadout (file handling, shell, web fetch) unioned onto
# the advertised list AND the dispatch policy for unrestricted modes
# (services/agent/swarm) even when a role card narrows the tool list. Absent key ->
# empty (older contracts without the floor keep prior behavior).
AGENT_DEFAULT_TOOLS: frozenset[str] = frozenset(_CONTRACT.get("agent_default_tools", ()))

# File-handling floor unioned onto every DAG-node/subagent role loadout.
SUBAGENT_DEFAULT_TOOLS: frozenset[str] = frozenset(_CONTRACT.get("subagent_default_tools", ()))

# The universal main chat needs the complete fs family plus shell/web fetch.
# Keep this derived from the two contract-owned floors so prompt assembly has
# one name and cannot silently omit the read half or the write half.
MAIN_CHAT_DEFAULT_TOOLS: frozenset[str] = (
    AGENT_DEFAULT_TOOLS | SUBAGENT_DEFAULT_TOOLS
)


def normalize_mode(mode: str | None) -> str:
    """Return a canonical mode string (default ``agent``)."""
    m = (mode or DEFAULT_MODE).strip().lower()
    return m if m in COPILOT_MODES else DEFAULT_MODE


def tools_for_mode(mode: str | None) -> Optional[frozenset[str]]:
    """Return the mode allowlist, or None when the mode is unrestricted.

    ``agent`` and ``swarm`` return None (full catalog at the mode layer). Callers
    that need swarm extras should use :func:`apply_mode_tools` which unions
    ``SWARM_EXTRA_TOOLS`` onto any existing allowlist.
    """
    m = normalize_mode(mode)
    if m == "ask":
        return ASK_TOOLS
    if m == "plan":
        return PLAN_TOOLS
    if m == "edit":
        return EDIT_TOOLS
    # agent / swarm — unrestricted at mode layer
    return None


def apply_mode_tools(
    mode: str | None,
    role_tools: Iterable[str] | None = None,
    *,
    plan_only: bool | None = None,
    subagent: bool = False,
    preferences: Any | None = None,
) -> Optional[list[str]]:
    """Apply mode policy while preserving open-vs-explicit tool scopes.

    ``role_tools=None`` means unrestricted in services/agent/swarm. An explicit empty
    iterable still receives the applicable always-on floor. Child turns use
    :data:`SUBAGENT_DEFAULT_TOOLS`; main turns use
    :data:`AGENT_DEFAULT_TOOLS`.
    """
    if preferences is not None:
        # Auto's task kind tunes model/thinking/delegation only; the mode is
        # the user's work style and is never downgraded by classification.
        chosen_mode = "ask" if preferences.mode == "ask" else (mode or preferences.mode)
        allowed = apply_mode_tools(chosen_mode, role_tools, plan_only=plan_only,
                                   subagent=subagent)
        return apply_preference_tools(allowed, preferences, mode=chosen_mode)
    m = normalize_mode(mode)
    if plan_only:
        m = "plan"

    mode_set = tools_for_mode(m)
    role_specified = role_tools is not None
    role_list = [str(t) for t in (role_tools or []) if t]
    role_set = set(role_list)
    default_floor = SUBAGENT_DEFAULT_TOOLS if subagent else AGENT_DEFAULT_TOOLS

    if m == "swarm":
        if not role_specified:
            return None
        return sorted(
            role_set | SWARM_EXTRA_TOOLS | SHARED_DEFAULT_TOOLS | default_floor
        )

    if m == "agent":
        if not role_specified:
            return None
        # Agent mode stays lean: CAD document-lifecycle tools remain behind
        # enable_tools. Only the correct lane's fs/shell floor is automatic.
        return sorted(role_set | default_floor)

    # Plan: open like agent minus geometry commit mutators (add_features etc.)
    # AND the main-agent write floor (fs_write/fs_edit/run_shell) — a plan is
    # read-only whatever the role card carried — then floor with
    # SHARED_DEFAULT_TOOLS so make/save/open/close stay.
    if m == "plan":
        _plan_deny = _MUTATING_TOOLS | {
            "new_assembly", "edit_feature", "fs_write", "fs_edit", "run_shell",
        }
        # new_part / close_part / import_part live in SHARED_DEFAULT_TOOLS and
        # are re-added below (product: plan can build simple parts).
        if role_set:
            allowed = role_set - _plan_deny
        else:
            allowed = set(PLAN_TOOLS) - _plan_deny
        allowed |= SHARED_DEFAULT_TOOLS
        return sorted(allowed)

    # Restricted modes: ask / edit
    assert mode_set is not None
    if not role_set:
        allowed = set(mode_set)
    else:
        allowed = role_set & mode_set

    if m == "edit":
        allowed -= _EDIT_DENIED
    if m == "ask":
        allowed -= _MUTATING_TOOLS

    # Shared floor always wins for restricted modes (doc lifecycle + advise +
    # web + meta enable_tools / list_tool_categories).
    allowed |= SHARED_DEFAULT_TOOLS
    return sorted(allowed)


def read_only_refused_args(tool: str, args: Any) -> list[str]:
    """The arguments of this call that an Ask or Plan turn may not use."""
    return [name for prefix, names in READ_ONLY_REFUSED_ARGS.items() if tool.startswith(prefix)
            for name in names if args.get(name)]


def apply_preference_tools(allowed, preferences, *, mode=None):
    """Apply derived restrictions after every floor and on-demand tool load."""
    from services.agent.guardrails import MUTATING_TOOLS

    tools = set(allowed) if allowed is not None else None
    readonly = (mode or preferences.mode) in ("ask", "plan")
    if tools is None:
        if not readonly and preferences.delegation_depth and preferences.advisor:
            return None
        from services.agent.tool_categories import tool_menu_groups
        tools = {name for _, _, names in tool_menu_groups() for name in names}
    if readonly:
        # Denylists cannot cover newly loaded tool families. Start with the
        # frozen read-only roster and non-mutating capability floors. ask_user
        # mutates nothing, and Plan is exactly where the agent should ask.
        tools &= (set(ASK_TOOLS) | set(META_TOOL_FLOOR) | set(MAIN_CHAT_DEFAULT_TOOLS)
                  | {"task_list", "advise", "verify_battery", "render_part", "ask_user"})
        tools -= set(MUTATING_TOOLS) | set(_MUTATING_TOOLS) | {
            "new_part", "new_assembly", "close_part", "save_part", "import_part",
            "export_part", "export_solidworks", "export_nx", "fs_write", "fs_edit", "run_shell",
            "mission_start",
            "delegate", "run_dag",
        }
    if preferences.delegation_depth == 0:
        tools -= {"delegate", "mission_start", "run_dag"}
    if not preferences.advisor:
        tools.discard("advise")
    if not preferences.task_list:
        tools.discard("task_list")
    if preferences.verify_battery and tools.intersection(set(MUTATING_TOOLS) | set(_MUTATING_TOOLS)):
        tools.add("verify_battery")
    return sorted(tools)


# Escape hatches a restricted lane must be able to SEE, not merely call.
# ``cad_skill`` joined them when the [SKILLS] catalog started riding in EVERY
# role prompt (``mission_dispatch.linear_role_prompt``): that catalog names each
# pack and tells the model to fetch the body with ``cad_skill(name=...)``, so a
# capped role that cannot see the verb is told to call a tool it has no way to
# reach. It is risk-class read with two string params — the cheapest possible
# floor entry.
META_TOOL_FLOOR: tuple[str, ...] = (
    "enable_tools",
    "list_tool_categories",
    "cad_skill",
)

# Polling dependencies named by the curated guidance for background-capable
# tools.  The registry has no ``list_jobs`` sibling for ``get_job``; ``sim_jobs``
# belongs to the separate sim_run/sim_status lifecycle.
JOB_POLL_FLOOR: dict[str, frozenset[str]] = {
    "get_job": frozenset({
        "add_features",
        "run_cfd_flow",
        "run_cfd_accurate",
        "run_fea_adaptive",
        "run_fea_fatigue",
        "run_fea_frequency_response",
        "run_fea_modal",
        "run_fea_sensitivity",
        "run_fea_static",
        "run_pipe_flow",
        "run_topology_optimization",
    }),
}


def apply_meta_tool_floor(allowed: Iterable[str] | None, *,
                          advisor: bool | None = None) -> Optional[list[str]]:
    """Union shared capability floors onto a RESTRICTED tool grant.

    A restricted allowlist without ``enable_tools`` / ``list_tool_categories``
    is a closed world: role cards cap at ``roles.MAX_TOOLS_PER_ROLE = 14``, so
    every other tool in the catalog becomes unreachable with no way to ask for
    it. ``advise`` and ``advisory_dispute`` ride along when the advisor is on,
    matching the child lanes that receive advisory verdicts. Background-capable
    tools also bring their polling dependency from :data:`JOB_POLL_FLOOR`.

    ``allowed=None`` (unrestricted) passes straight through — the open-vs-
    explicit tri-state must survive, or an open lane collapses into an
    allowlist of three tools.

    THE POINT IS THE CALL ORDER. Every caller must apply this BEFORE rendering
    the tools slot: ``agent_turn.run_turn`` adds the meta tools to its dispatch
    gate regardless, so omitting them here does not make them uncallable — it
    makes them INVISIBLE, which is worse, because the model then has no way to
    learn the hatch exists. That is exactly how compiled DAG nodes ran for
    months confined to their 14 card tools while the delegate lane (which did
    apply this floor, inline) could expand at will.
    """
    if allowed is None:
        return None
    out = {str(t) for t in allowed if t}
    out.update(META_TOOL_FLOOR)
    for poll_tool, producers in JOB_POLL_FLOOR.items():
        if not out.isdisjoint(producers):
            out.add(poll_tool)
    use_advisor = advisor
    if use_advisor is None:
        use_advisor = True
    if use_advisor:
        try:
            from services.agent.config import advisor_enabled  # noqa: PLC0415
            if advisor_enabled():
                out.update(("advise", "advisory_dispute"))
        except Exception:  # noqa: BLE001 — advisor probe never narrows the floor
            pass
    return sorted(out)


def is_tool_allowed(
    tool: str,
    mode: str | None,
    *,
    role_tools: Iterable[str] | None = None,
    plan_only: bool | None = None,
    subagent: bool = False,
) -> bool:
    """True when *tool* may run under *mode* (+ optional role intersection)."""
    name = (tool or "").strip()
    if not name:
        return False
    allowed = apply_mode_tools(
        mode, role_tools, plan_only=plan_only, subagent=subagent)
    if allowed is None:
        return True
    return name in allowed


def mode_options_from_mapping(options: Any | None) -> dict[str, Any]:
    """Normalize a host/core ``options`` mapping into mode-related fields.

    Keys (all optional):
      mode, plan_only, approved_plan, execute_as, advisor
    """
    if not isinstance(options, dict):
        options = {}
    mode = normalize_mode(options.get("mode"))
    plan_only = bool(options.get("plan_only", False))
    if mode == "plan" and "plan_only" not in options:
        plan_only = True
    execute_as = str(options.get("execute_as") or "").strip().lower()
    if execute_as not in ("agent", "swarm", ""):
        execute_as = ""
    advisor = options.get("advisor")
    if advisor is None:
        advisor = True
    else:
        advisor = bool(advisor)
    approved_plan = options.get("approved_plan")
    if approved_plan is not None and not isinstance(approved_plan, str):
        approved_plan = str(approved_plan)
    return {
        "mode": mode,
        "plan_only": plan_only,
        "approved_plan": approved_plan,
        "execute_as": execute_as or None,
        "advisor": advisor,
    }

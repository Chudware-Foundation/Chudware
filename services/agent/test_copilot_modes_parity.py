"""Contract test for the copilot mode tool-gating data
(contracts/copilot_modes.json + .md).

Encodes the mode × tool verdict matrix; any change to the contract data or rules
must keep this green in the same commit.

Also pins that the Python module's public sets are exactly the contract data
(no private copy that could drift from the contract).
"""
from __future__ import annotations

import json
from pathlib import Path

import pytest

from services.agent import copilot_mode_tools as cmt

_CONTRACT_PATH = Path(__file__).resolve().parents[2] / "contracts" / "copilot_modes.json"


@pytest.fixture(scope="module")
def contract() -> dict:
    with open(_CONTRACT_PATH, encoding="utf-8") as fh:
        return json.load(fh)


# THE parity matrix: mode × tool verdicts for the contract data.
#                 tool                 agent plan swarm edit  ask
_MATRIX = [
    ("describe_part",                   True, True, True, True, True),
    ("measure_part",                    True, True, True, True, True),
    ("research_web_search",             True, True, True, True, True),
    ("ask_user",                        True, True, True, True, True),
    ("enable_tools",                    True, True, True, True, True),
    ("list_tool_categories",            True, True, True, True, True),
    ("new_part",                        True, True, True, True, True),  # shared floor
    ("save_part",                       True, True, True, True, True),
    ("add_features",                    True, False, True, True, False),
    ("edit_feature",                    True, False, True, True, False),
    ("scad_convert",                    True, False, True, False, False),
    ("new_assembly",                    True, False, True, False, False),
    ("cam_generate",                    True, False, True, False, False),
    ("delegate",                        True, True, True, True, False),
    ("run_fea_static",                  True, True, True, False, True),
    ("inspect_part",                    True, True, True, True, True),
    ("check_interference",              True, True, True, True, True),
    ("render_views",                    True, True, True, True, True),
    # Classed "read" in the catalogue, but it records a verdict on a requirement.
    ("req_status",                      True, False, True, False, False),
    ("dag_run",                         True, False, True, False, False),
    # T-file-floor: agent_default_tools main-agent floor. Absent from ask/
    # plan mode_tools and shared_default_tools -> unrestricted services/agent/swarm
    # only (no role card here, so both are None-unrestricted regardless).
    ("fs_write",                        True, False, True, False, False),
    ("fs_edit",                         True, False, True, False, False),
    ("fs_list",                         True, False, True, False, False),
    ("run_shell",                       True, False, True, False, False),
    # research_fetch_page is already in ask/plan/edit mode_tools directly.
    ("research_fetch_page",             True, True, True, True, True),
]

_MODES = ("agent", "plan", "swarm", "edit", "ask")


class TestContractDataIsWhatTheModuleExposes:
    def test_module_sets_match_contract_json(self, contract):
        assert cmt.COPILOT_MODES == frozenset(contract["modes"])
        assert cmt.DEFAULT_MODE == contract["default_mode"]
        assert cmt.SHARED_DEFAULT_TOOLS == frozenset(contract["shared_default_tools"])
        assert cmt.ASK_TOOLS == frozenset(contract["mode_tools"]["ask"])
        assert cmt.PLAN_TOOLS == frozenset(contract["mode_tools"]["plan"])
        assert cmt.EDIT_TOOLS == frozenset(contract["mode_tools"]["edit"])
        assert cmt._MUTATING_TOOLS == frozenset(contract["mutating_tools"])
        assert cmt._EDIT_DENIED == frozenset(contract["edit_denied"])
        assert cmt.SWARM_EXTRA_TOOLS == frozenset(contract["swarm_extra_tools"])
        assert cmt.AGENT_DEFAULT_TOOLS == frozenset(contract["agent_default_tools"])
        assert cmt.SUBAGENT_DEFAULT_TOOLS == frozenset(contract["subagent_default_tools"])
        assert set(contract["unrestricted_modes"]) == {"agent", "swarm"}

    def test_schema_tag(self, contract):
        assert contract["schema"] == "aicad.copilot_modes/1"


class TestVerdictMatrix:
    @pytest.mark.parametrize("tool,agent,plan,swarm,edit,ask", _MATRIX)
    def test_verdicts(self, tool, agent, plan, swarm, edit, ask):
        expected = dict(zip(_MODES, (agent, plan, swarm, edit, ask)))
        for mode, want in expected.items():
            got = cmt.is_tool_allowed(tool, mode)
            assert got is want, f"{tool!r} under {mode!r}: expected {want}, got {got}"


class TestAskAnswersQuestions:
    """Ask once offered 43 of 624 tools: it could not check a clash, a wall or a section."""

    # Classed "read" in the catalogue, kept out of Ask: they record a decision or edit a job.
    NOT_FOR_ASK = {"req_status", "cam_audit"}

    def test_every_read_only_tool_is_offered(self):
        from services.mcp.tool_registry import _CATALOG

        reads = {name for name, entry in _CATALOG.items() if entry.get("risk") == "read"}
        # Directory listing belongs to the main-agent floor; fs_glob covers it here.
        missing = reads - set(cmt.apply_mode_tools("ask")) - self.NOT_FOR_ASK - {"fs_list"}
        assert not missing, sorted(missing)

    def test_nothing_that_edits_is_offered(self):
        from services.agent.guardrails import MUTATING_TOOLS

        assert not cmt.ASK_TOOLS & (set(MUTATING_TOOLS) | cmt._MUTATING_TOOLS | self.NOT_FOR_ASK)
        assert not cmt.ASK_TOOLS & {
            "delegate", "run_shell", "fs_write", "fs_edit", "piping_edit", "civil_site_edit",
        }

    def test_the_chat_gets_the_same_list_in_ask_and_plan(self):
        from services.agent.preferences import resolve_turn_preferences

        for style, mode in (("answer_only", "ask"), ("check_with_me", "plan")):
            preferences = resolve_turn_preferences(
                "is it strong enough", cfg={"copilot": {"work_style": style}}, task_kind="analysis")
            offered = set(cmt.apply_mode_tools(mode, None, preferences=preferences))
            assert cmt.ASK_TOOLS <= offered | {"advise", "task_list"}, mode
            assert not offered & {"add_features", "save_part", "export_part", "run_shell"}, mode

    def test_arguments_that_write_are_named(self):
        assert cmt.read_only_refused_args("render_part", {"save_path": "a.png"}) == ["save_path"]
        assert cmt.read_only_refused_args("run_fea_static", {"vtu_path": "a.vtu"}) == ["vtu_path"]
        # Reading a result file, and leaving the argument empty, are fine.
        assert cmt.read_only_refused_args("fea_probe", {"vtu_path": "a.vtu"}) == []
        assert cmt.read_only_refused_args("render_part", {"save_path": None}) == []


class TestRoleCardSemantics:
    def test_agent_swarm_unrestricted_without_role(self):
        assert cmt.apply_mode_tools("agent", None) is None
        assert cmt.apply_mode_tools("swarm", None) is None

    def test_agent_keeps_role_set(self):
        # T-lean-floor: agent mode floors with AGENT_DEFAULT_TOOLS (the
        # main-agent fs/shell/web floor) only — SHARED_DEFAULT_TOOLS (CAD
        # document-lifecycle tools) is NOT unioned onto agent-mode role
        # cards; those packs are pulled on demand via enable_tools.
        out = cmt.apply_mode_tools("agent", ["add_features", "new_part", "delegate"])
        assert out == sorted(
            {"add_features", "new_part", "delegate"} | cmt.AGENT_DEFAULT_TOOLS
        )

    def test_agent_role_card_no_longer_gains_shared_default_floor(self):
        # T-lean-floor: CAD document-lifecycle tools (SHARED_DEFAULT_TOOLS)
        # must NOT leak onto an agent-mode role card that doesn't request
        # them; they stay reachable via enable_tools/family packs instead.
        out = cmt.apply_mode_tools("agent", ["add_features"])
        for tool in (
            "close_part", "new_part", "save_part", "measure_part",
            "cad_guide", "advise", "import_part", "export_part",
        ):
            assert tool not in out, (tool, out)

    def test_agent_narrowed_role_card_gains_file_handling_floor(self):
        out = cmt.apply_mode_tools("agent", ["add_features"])
        for tool in ("fs_write", "fs_edit", "fs_list", "research_fetch_page"):
            assert tool in out, (tool, out)
        assert "run_shell" not in out

    def test_swarm_unions_extras(self):
        out = cmt.apply_mode_tools("swarm", ["add_features"])
        assert "add_features" in out
        assert "delegate" in out
        assert "coordinate_board" in out
        for tool in ("fs_write", "fs_edit", "fs_list", "research_fetch_page"):
            assert tool in out, (tool, out)
        assert "run_shell" not in out

    def test_plan_strips_mutators_keeps_shared_floor(self):
        out = cmt.apply_mode_tools(
            "plan",
            ["describe_part", "add_features", "run_fea_static", "delegate",
             "new_part", "research_web_search", "edit_feature"],
        )
        assert "describe_part" in out
        assert "run_fea_static" in out
        assert "delegate" in out
        assert "research_web_search" in out
        assert "add_features" not in out
        assert "edit_feature" not in out
        assert "new_part" in out      # shared floor restores it
        assert "enable_tools" in out  # meta floor

    def test_ask_intersects_role_strips_mutators(self):
        out = cmt.apply_mode_tools(
            "ask", ["describe_part", "add_features", "new_part", "measure_part"])
        assert "describe_part" in out
        assert "measure_part" in out
        assert "add_features" not in out
        assert "new_part" in out  # shared floor

    def test_ask_plan_do_not_gain_agent_default_floor(self):
        # T-file-floor: fs_write/fs_edit/fs_list/run_shell are the main-agent
        # (services/agent/swarm-only) floor; ask/plan keep only the read-only shared
        # floor and must never gain them, narrowing role card or not.
        ask_out = cmt.apply_mode_tools("ask", ["describe_part"])
        plan_out = cmt.apply_mode_tools("plan", ["describe_part"])
        for tool in ("fs_write", "fs_edit", "fs_list", "run_shell"):
            assert tool not in ask_out, (tool, ask_out)
            assert tool not in plan_out, (tool, plan_out)

    def test_plan_only_forces_plan_semantics(self):
        out = cmt.apply_mode_tools(
            "agent",
            ["add_features", "describe_part", "buildgraph_plan", "new_part",
             "run_fea_static", "delegate"],
            plan_only=True,
        )
        assert "buildgraph_plan" in out
        assert "describe_part" in out
        assert "run_fea_static" in out
        assert "delegate" in out
        assert "add_features" not in out
        assert "new_part" in out  # shared floor

    def test_empty_tool_denied(self):
        assert cmt.is_tool_allowed("", "agent") is False
        assert cmt.is_tool_allowed("   ", "swarm") is False

    def test_delegate_gate_verdicts(self):
        assert cmt.is_tool_allowed("delegate", "") is True  # empty -> agent
        assert cmt.is_tool_allowed("delegate", "agent") is True
        assert cmt.is_tool_allowed("delegate", "plan") is True
        assert cmt.is_tool_allowed("delegate", "edit") is True
        assert cmt.is_tool_allowed("delegate", "swarm") is True
        assert cmt.is_tool_allowed("delegate", "ask") is False

"""run_fea_contact live regression — the MCP tool boundary over the real engine.

Everything below the tool (candidate pairing, the active-set penalty loop, the contact
report) is gated by the C++ ctest ``fea_contact`` on inline meshes. What is only
observable HERE is the tool's own contract: two boxes built with add_features, meshed by
the real mesher, solved through ``sim_run_static`` with ``study.contact``, and the packet
an agent actually reads back —

  * the load really crosses the closed 0.05 mm gap into the fixture
    (``reactions.equilibrium_error_pct`` under 1 %, ``contact.pairs[0].contact_force_n``
    equal to the applied force), and
  * reversing that load is REFUSED as a mechanism rather than reported as a solve.
  * a steel pin transfers a lateral load into a bronze bore, with each body's
    factor of safety measured against its own yield strength.
  * a bonded plate/bushing joint and a unilateral bushing/pin clearance coexist
    without fusing their material identities, and transmit bearing load into the plate.

These solves ask for linear elements (``mesh_order=1``): their limits were measured with
them. ``test_element_order_live.py`` checks contact with the default, quadratic elements.

Skips honestly when libchudware is not staged (same convention as the sibling live
suites); the services/mcp conftest gives the run its own private hostd.
"""
from __future__ import annotations

import json
import math
import re
import sys
import time
from pathlib import Path

import pytest

_ROOT = str(Path(__file__).resolve().parents[2])
if _ROOT not in sys.path:
    sys.path.insert(0, _ROOT)

from services.mcp import cad_animation_tools, core_bridge as cb  # noqa: E402
from services.mcp.cad_tools import register_cad_tools  # noqa: E402
from services.sim import loose_elements  # noqa: E402

pytestmark = pytest.mark.skipif(
    not cb.available(),
    reason="libchudware not staged; engine-backed MCP tools unavailable",
)

GAP_MM = 0.05
FORCE_N = 4000.0


class _CaptureMCP:
    """FastMCP stand-in that just collects the @mcp.tool() registrations."""

    def __init__(self) -> None:
        self.tools: dict = {}

    def tool(self, *args, **kwargs):
        def dec(fn):
            self.tools[kwargs.get("name", fn.__name__)] = fn
            return fn
        return dec


@pytest.fixture(scope="module")
def tools() -> dict:
    m = _CaptureMCP()
    register_cad_tools(m)
    return m.tools


def _stacked_boxes(tools: dict, name: str) -> str:
    """Two 20x20x10 mm boxes stacked along z with GAP_MM of air between them."""
    r = json.loads(tools["new_part"](name=name))
    assert r.get("ok"), r
    doc = r["doc_id"]
    rr = json.loads(tools["add_features"](doc_id=doc, ops=[
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Lower",
            "params": {"length": 20, "width": 20, "height": 10}}},
        {"op": "add_feature", "feature": {
            "type": "transform", "name": "Upper",
            "params": {"translate": [0.0, 0.0, 10.0 + GAP_MM], "copy": True}}},
    ]))
    assert rr.get("ok"), rr
    return doc


def _plate_bushing_pin(tools: dict, name: str) -> str:
    """Aluminium plate, touching bronze sleeve, and a steel pin with 0.05 mm clearance."""
    made = json.loads(tools["new_part"](name=name))
    assert made.get("ok"), made
    doc = made["doc_id"]
    built = json.loads(tools["add_features"](doc_id=doc, ops=[
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Plate", "centered": True,
            "params": {"length": 30, "width": 30, "height": 20}}},
        {"op": "add_feature", "feature": {
            "type": "cylinder", "name": "PlateBore", "mode": "cut", "centered": True,
            "params": {"radius": 7.5, "height": 40}}},
        {"op": "add_feature", "feature": {
            "type": "cylinder", "name": "Bushing", "centered": False, "merge": False,
            "at": [0, 0, -8], "params": {"radius": 7.5, "height": 16}}},
        {"op": "add_feature", "feature": {
            "type": "cylinder", "name": "BushingBore", "mode": "cut", "centered": True,
            "params": {"radius": 5.05, "height": 40}}},
        {"op": "add_feature", "feature": {
            "type": "cylinder", "name": "Pin", "centered": False, "merge": False,
            "at": [0, 0, -5], "params": {"radius": 5, "height": 20}}},
    ]))
    assert built.get("ok"), built
    return doc


def _contact_result(tools: dict, out: dict) -> dict:
    if out.get("job_id") and "provenance" not in out:
        job_id = out["job_id"]
        try:
            # A wait deadline ends only the wait, not the nonlinear solve.
            # These checks require terminal physics results, not a timing SLA.
            while True:
                status = json.loads(tools["wait_job"](job_id, timeout_s=900))
                if not status.get("still_running"):
                    return json.loads(tools["sim_results"](job_id))
        finally:
            status = json.loads(tools["sim_status"](job_id))
            if status.get("state") in ("queued", "running"):
                cancelled = json.loads(tools["sim_cancel"](job_id))
                assert cancelled.get("ok"), cancelled
    return out


def _contact(tools: dict, doc: str, fz: float, vtu: str = None,
             plasticity: dict = None, mesh_size_mm: float = 6.0, mesh_order: int = 1) -> dict:
    return json.loads(tools["run_fea_contact"](
        mesh_order=mesh_order,
        fixtures=["bottom"],
        load={"face": "top", "force": [0.0, 0.0, fz]},
        material="steel",
        max_gap_mm=0.2,
        mesh_size_mm=mesh_size_mm,
        doc_id=doc,
        vtu_path=vtu,
        plasticity=plasticity,
    ))


def test_compression_closes_the_gap_and_carries_the_load_into_the_fixture(tools, tmp_path):
    vtu = str(tmp_path / "contact.vtu")
    out = _contact(tools, _stacked_boxes(tools, "contact_live_press"), -FORCE_N, vtu)
    assert out.get("ok"), out.get("error")

    contact = out["contact"]
    assert contact["converged"] is True, contact
    assert contact["candidate_pairs"] > 0 and contact["active_pairs"] > 0, contact
    assert contact["contact_iterations"] >= 1, contact
    # Exactly one of the two bodies reaches the fixture only THROUGH the contact:
    # the box that is merely stacked on top (whichever ordinal the mesher gave it).
    assert len(contact["held_by_contact_only"]) == 1, contact
    # Frictionless: the tangential stabilizer must not be the load path.
    assert contact["tangential_force_fraction"] < 0.01, contact
    # ... and the interface IS the load path: the whole applied resultant on the
    # contact-held box crosses it, so the reported pressure is a seat pressure.
    assert contact["contact_carries_load"] is True, contact
    lp = contact["load_path"]
    assert abs(lp["applied_n"] - FORCE_N) < 0.01 * FORCE_N, lp
    assert abs(lp["fraction"] - 1.0) < 0.05, lp

    assert len(contact["pairs"]) == 1, contact["pairs"]
    pair = contact["pairs"][0]
    assert pair["bodies"] == [0, 1], pair
    # The whole applied force crosses the interface, and body 0 pushes body 1 UP.
    assert abs(pair["contact_force_n"] - FORCE_N) < 0.05 * FORCE_N, pair
    assert pair["force_vector_n"][2] > 0.0, pair
    assert pair["max_contact_pressure_mpa"] > 0.0, pair
    assert 0.0 <= pair["max_penetration_mm"] < 0.01, pair

    # ... and arrives at the fixture: equilibrium is the independent check.
    reactions = out["reactions"]
    assert reactions["equilibrium_error_pct"] < 1.0, reactions
    assert abs(reactions["reaction_force_n"][2] - FORCE_N) < 0.01 * FORCE_N, reactions
    # The gap really closed (0.05 mm of travel before any elastic squash).
    assert out["summary"]["max_disp_mm"] > GAP_MM, out["summary"]
    # The standard evidence envelope still rides along.
    assert out["mesh_quality"]["connected_components"] == 2, out["mesh_quality"]
    assert out["provenance"]["engine_build_id"] == cad_animation_tools._engine_build_id()[0]
    assert out["vtu_path"] == vtu, out.get("vtu_path")
    assert Path(vtu).stat().st_size > 0, "contact run wrote no field file"


def test_the_contact_check_runs_the_real_tool_and_fails_a_part_that_yields(tools):
    from services.dag.verify import run

    doc = _stacked_boxes(tools, "contact_check_live")
    for fz, expected in ((-2.0e3, "done"), (-4.0e5, "retry")):
        inputs = {"check_type": "contact", "doc_id": doc, "fixtures": ["bottom"], "material": "steel",
                  "load": {"face": "top", "force": [0.0, 0.0, fz]}, "max_gap_mm": 0.2, "mesh_size_mm": 6.0}
        node = {"id": "v", "type": "verify", "name": "seat", "inputs": inputs}
        verdict, out = run(node, {"node_inputs": inputs, "retry_remaining": 2})
        result = out["data"]["tool_result"]
        assert result["contact"]["converged"], out["summary"]
        assert verdict == expected, (fz, result["summary"]["min_fos"], out["summary"])


def test_pull_apart_is_refused_as_a_mechanism(tools):
    out = _contact_result(tools, _contact(
        tools, _stacked_boxes(tools, "contact_live_pull"), FORCE_N))
    assert out.get("ok") is False, out
    assert out["contact"]["load_path_refusal"]["criterion"] == "normal_cone_excludes_load", out
    assert out["mesh_quality"]["n_elems"] == 0, out


def test_friction_holds_a_side_load_and_names_the_part_that_slides(tools):
    """Pressed with 4000 N and pushed sideways: 0.3 holds 1200 N of it, 0.1 only 400 N."""
    doc = _stacked_boxes(tools, "contact_live_friction")

    def run(**friction):
        return _contact_result(tools, json.loads(tools["run_fea_contact"](
            mesh_order=1, fixtures=["bottom"], material="steel", max_gap_mm=0.2,
            load={"face": "top", "force": [600.0, 0.0, -FORCE_N]},
            mesh_size_mm=6.0, doc_id=doc, **friction)))

    held = run(friction=0.3)
    assert held.get("ok"), held.get("error")
    grip = held["contact"]["pairs"][0]["friction"]
    assert grip["bodies"] == [1, 2] and grip["coefficient"] == 0.3, grip
    # A side load on top of the box also tips it, so some points may slide before the box does.
    assert grip["state"] in ("sticks", "partly slides"), grip
    assert abs(grip["force_n"] - 600.0) < 6.0 and abs(grip["limit_n"] - 1200.0) < 12.0, grip
    assert abs(grip["slip_safety_factor"] - 2.0) < 0.02, grip
    solved = held["contact"]["friction"]
    assert solved["unbalanced_n"] <= solved["unbalanced_allowed_n"], solved

    # The same part with a coefficient for this pair alone, which is too low.
    slid = run(friction=0.3, friction_pairs=[[1, 2, 0.1]])
    assert slid.get("ok") is False, slid
    why = slid.get("solver_error", slid["error"])
    assert "slides away" in why and "Not held: body 2" in why, slid
    assert "summary" not in slid, slid


def test_steel_pin_in_bronze_bore_uses_each_bodys_yield(tools, tmp_path):
    made = json.loads(tools["new_part"](name="contact_live_steel_pin_bronze_bore"))
    assert made.get("ok"), made
    doc = made["doc_id"]
    built = json.loads(tools["add_features"](doc_id=doc, ops=[
        {"op": "add_feature", "feature": {
            "type": "box", "name": "BearingBlock", "centered": True,
            "params": {"length": 30, "width": 30, "height": 20}}},
        {"op": "add_feature", "feature": {
            "type": "cylinder", "name": "Bore", "mode": "cut", "centered": True,
            "params": {"radius": 5.2, "height": 40}}},
        {"op": "add_feature", "feature": {
            "type": "cylinder", "name": "Pin", "centered": False,
            "at": [0, 0, -5], "params": {"radius": 5, "height": 20}}},
    ]))
    assert built.get("ok"), built
    # STEP export traverses the block-with-bore first and the disconnected pin second.
    bore, pin = 1, 2
    bronze = {"name": "bronze", "E_mpa": 110000.0, "nu": 0.34, "yield_mpa": 125.0}
    out = json.loads(tools["run_fea_contact"](
        mesh_order=1,
        # The block bottom is z=-10; pin bottom -5 and top 15 isolate both selections.
        fixtures=["bottom"],
        load={"face": "top", "force": [FORCE_N, 0.0, 0.0]},
        material={"per_body": {str(bore): bronze, str(pin): "steel"}, "default": "steel"},
        max_gap_mm=0.4,
        max_iterations=100,
        mesh_size_mm=4.0,
        # Coarse on purpose: this checks which yield each body is measured against. At
        # 0.5 mm it meshed half a million elements and took 20 minutes without CHOLMOD.
        # The mesher_contact ctest covers a sub-millimetre bore.
        interface_size_mm=1.5,
        min_size_mm=0.5,
        doc_id=doc,
        vtu_path=str(tmp_path / "steel_pin_bronze_bore.vtu"),
    ))
    out = _contact_result(tools, out)
    assert out.get("ok"), json.dumps(out)
    assert out["provenance"]["material_mode"] == "per_body", out["provenance"]
    assert out["contact"]["converged"] is True, out["contact"]
    assert out["contact"]["contact_carries_load"] is True, out["contact"]
    assert out["reactions"]["equilibrium_error_pct"] < 1.0, out["reactions"]
    material = out["material"]
    summaries = material["body_summary"]
    bore_result = summaries[str(bore)]
    pin_result = summaries[str(pin)]
    bore_stress = bore_result["max_von_mises_mpa"]
    assert bore_stress > 0.0 and pin_result["max_von_mises_mpa"] > 0.0, summaries
    steel_yield = material["per_body"][str(pin)]["yield_mpa"]
    assert steel_yield != bronze["yield_mpa"]
    # Linear elements read contact stress far too low, so no safety factor is given.
    assert "not for a safety factor" in out["summary"]["draft"], out["summary"]
    assert "min_fos" not in out["summary"] and "min_fos" not in bore_result, out["summary"]
    from xml.etree import ElementTree
    grid = ElementTree.parse(out["vtu_path"])
    material_cells = grid.find(".//CellData/DataArray[@Name='material_id']")
    assert material_cells is not None
    assert {int(value) for value in material_cells.text.split()} == {
        material["per_body"][str(bore)]["material_id"],
        material["per_body"][str(pin)]["material_id"],
    }


def test_bonded_plate_bushing_and_contact_pin_transmit_bearing_load(tools, tmp_path):
    doc = _plate_bushing_pin(tools, "contact_live_mixed_bearing")
    bronze = {"name": "bronze", "E_mpa": 110000.0, "nu": 0.34, "yield_mpa": 125.0}
    penalty_scale = 0.5
    max_iterations = 100
    out = _contact_result(tools, json.loads(tools["run_fea_contact"](
        mesh_order=1,
        # Plate bottom z=-10 and pin top z=15 isolate the fixture and load.
        fixtures=["bottom"],
        load={"face": "top", "force": [FORCE_N, 0.0, 0.0]},
        material={"per_body": {"1": "aluminum", "2": bronze, "3": "steel"}},
        interfaces={"bonded": [[1, 2]], "contact": [[2, 3]], "default": "free"},
        bond_gap_mm=0.05,
        max_gap_mm=0.4,
        penalty_scale=penalty_scale,
        max_iterations=max_iterations,
        mesh_size_mm=4.0,
        interface_size_mm=0.5,
        min_size_mm=0.5,
        doc_id=doc,
        vtu_path=str(tmp_path / "plate_bushing_pin.vtu"),
    )))

    assert out.get("ok"), json.dumps(out)
    contact = out["contact"]
    assert contact["penalty_scale"] == pytest.approx(penalty_scale), contact
    assert contact["max_iterations"] == max_iterations, contact
    for kind, expected in (("bonded", (1, 2)), ("contact", (2, 3))):
        group = contact["interfaces"][kind]
        assert [(pair["a"], pair["b"]) for pair in group] == [expected], group
        assert group[0]["pairs"] > 0, group
        assert group[0]["area_mm2"] > 0.0, group
    assert contact["interfaces"]["unmatched"] == [], contact["interfaces"]
    assert contact["converged"] is True, contact
    assert contact["active_pairs"] > 0, contact
    assert contact["contact_carries_load"] is True, contact
    assert contact["tangential_force_fraction"] < 0.01, contact
    assert out["reactions"]["equilibrium_error_pct"] < 1.0, out["reactions"]
    assert out["reactions"]["reaction_force_n"][0] == pytest.approx(-FORCE_N, rel=0.01)
    # A fused plate/sleeve would erase the mixed-interface/material contract.
    assert out["mesh_quality"]["connected_components"] == 3, out["mesh_quality"]
    assert out["provenance"]["material_mode"] == "per_body", out["provenance"]
    material = out["material"]
    assert set(material["body_summary"]) == {"1", "2", "3"}, material
    assert material["per_body"]["2"]["yield_mpa"] == bronze["yield_mpa"], material
    assert material["per_body"]["1"]["material_id"] != material["per_body"]["2"]["material_id"]
    assert material["per_body"]["3"]["material_id"] != material["per_body"]["1"]["material_id"]


@pytest.mark.parametrize("sizes", [
    # At 10 mm four pairs carry the pin, and the study is refused as too coarse.
    {"mesh_size_mm": 6.0},
    {"mesh_size_mm": 4.0, "interface_size_mm": 1.0, "min_size_mm": 0.5},
], ids=["coarse", "fine"])
def test_a_pin_levered_in_its_bushing_is_not_called_loose(tools, sizes):
    out = _contact_result(tools, json.loads(tools["run_fea_contact"](
        mesh_order=1,
        fixtures=["bottom"],
        load={"face": "top", "force": [FORCE_N, 0.0, 0.0]},
        interfaces={"bonded": [[1, 2]], "contact": [[2, 3]], "default": "free"},
        bond_gap_mm=0.05, max_gap_mm=0.4, max_iterations=100,
        doc_id=_plate_bushing_pin(tools, f"contact_live_levered_pin_{sizes['mesh_size_mm']}"), **sizes)))
    assert out.get("ok"), json.dumps(out)
    path = out["contact"]["load_path"]
    # The facets of the bore push the pin along its axis, never along the load.
    assert path["unsupported_along_load"] < 0.005, path
    assert out["plausibility"]["flag"] == "ok", out["plausibility"]
    assert "contact_unheld" not in json.dumps(out.get("warnings") or []), out["warnings"]


def test_a_loose_pin_moves_the_same_whatever_the_mesh(tools):
    """A 0.2 mm clearance used to be closed on a coarse mesh and open on a finer one."""
    doc = json.loads(tools["new_part"](name="contact_live_loose_pin"))["doc_id"]
    built = json.loads(tools["add_features"](doc_id=doc, ops=[
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Block", "centered": True,
            "params": {"length": 30, "width": 30, "height": 20}}},
        {"op": "add_feature", "feature": {
            "type": "cylinder", "name": "Bore", "mode": "cut", "centered": True,
            "params": {"radius": 5.2, "height": 40}}},
        {"op": "add_feature", "feature": {
            "type": "cylinder", "name": "Pin", "centered": False,
            "at": [0, 0, -5], "params": {"radius": 5, "height": 20}}},
    ]))
    assert built.get("ok"), built

    def solve(interface_size_mm, force=FORCE_N, **fit):
        return _contact_result(tools, json.loads(tools["run_fea_contact"](
            mesh_order=1,
            fixtures=["bottom"], load={"face": "top", "force": [force, 0.0, 0.0]},
            max_gap_mm=0.4, max_iterations=100, mesh_size_mm=4.0, min_size_mm=0.5,
            interface_size_mm=interface_size_mm, doc_id=doc, **fit)))

    def run(interface_size_mm, **fit):
        out = solve(interface_size_mm, **fit)
        assert out.get("ok"), json.dumps(out)
        return out

    coarse, middle, fine = run(3.0), run(2.0), run(1.5)
    for out in (coarse, middle, fine):
        assert out["contact"]["resolution"]["mode"] == "resolved", out["contact"]["resolution"]
        assert "contact_resolution_note" not in out["summary"], out["summary"]
    for out in (coarse, middle, fine):
        assert any("contact_edge_peak" in text for text in out["warnings"]), out["warnings"]
        assert out["summary"]["peak_stress_converges"] is False, out["summary"]
    moved = [out["summary"]["max_disp_mm"] for out in (coarse, middle, fine)]
    # The pin crosses the clearance and tilts until its two ends bite: 0.333 mm at the
    # loaded end by geometry alone, plus the bending of the parts.
    assert min(moved) > 0.33, moved
    assert max(moved) - min(moved) < 0.05 * moved[2], moved
    # From 1.2 mm down the clearance once read 0, and a steel pin then moved 0.25 to 0.96 mm.
    # At 2.0 mm it once read 0.751 mm: 0.36 sideways and 0.52 of free sliding along its own axis.
    # A coarse mesh may be refused, but an answer must be right.
    steel = {size: solve(size, force=400.0, material="steel") for size in (2.0, 1.5, 1.2, 1.0)}
    for size, out in steel.items():
        if size > 1.0 and "surface node(s)" in json.dumps(out):
            continue
        measured = out["contact"]["resolution"]
        assert measured["gap_mm"] == pytest.approx(0.2, abs=0.002), (size, measured)
        assert measured["gap_fallback_nodes"] == 0, (size, measured)
        assert out.get("ok"), (size, json.dumps(out))
        assert 0.33 < out["summary"]["max_disp_mm"] < 0.42, (size, out["summary"])
    # Under a light load a few points of the mesh touch. The movement by the play stands, 0.333 mm to the
    # side and 0.133 mm up at the rim. What depends on the points themselves is not given.
    light = solve(1.5, force=10.0, material="steel")
    assert light.get("ok"), json.dumps(light)
    contact = light["contact"]
    assert contact["resolution"]["mode"] == "movement_only", contact["resolution"]
    assert contact["resolution"]["active_nodes"] < 6, contact["resolution"]
    assert 0.0 < contact["movement_error_percent"] <= 5.0, contact
    assert light["summary"]["max_disp_mm"] == pytest.approx(0.359, rel=0.02), light["summary"]
    assert contact["mean_contact_pressure_mpa"] is None, contact
    assert contact["pairs"][0]["max_contact_pressure_mpa"] is None, contact["pairs"]
    assert light["summary"].get("min_fos") is None, light["summary"]
    assert "too few points" in light["summary"]["fos_note"], light["summary"]
    assert any("contact_few_points" in text for text in light["warnings"]), light["warnings"]
    closed = run(3.0, closed_fit=True)
    assert closed["contact"]["resolution"]["mode"] == "closed_fit", closed["contact"]
    assert "leaves out the clearance" in closed["summary"]["contact_resolution_note"], closed["summary"]


@pytest.mark.parametrize("order, mesh_mm, drop_mm, moves_mm", [
    (1, 1.0, 0.0, 0.059), (2, 3.0, 0.0, 0.059), (1, 1.0, 0.05, 0.075), (2, 3.0, 0.05, 0.075)])
def test_a_plate_pulled_on_a_loose_pin_moves_by_the_clearance(tools, order, mesh_mm, drop_mm,
                                                              moves_mm):
    """0.05 mm of play all round. CalculiX moves the plate 0.009 mm once it bears.

    With the pin at the bottom of the bore the plate also drops or rises 0.05 mm until the pull
    passes through the pin. It can swing about the pin freely, which must not show as movement.
    """
    # A name of its own: new_part resumes an open part of the same name, features and all.
    doc = json.loads(tools["new_part"](
        name=f"contact_live_pulled_plate_{order}_{mesh_mm}_{drop_mm}"))["doc_id"]
    built = json.loads(tools["add_features"](doc_id=doc, ops=[
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Plate", "at": [13.35, 0, 0],
            "params": {"length": 51.4, "width": 6, "height": 24.7}}},
        {"op": "add_feature", "feature": {
            "type": "cylinder", "name": "Bore", "mode": "cut",
            "params": {"radius": 6.35, "height": 30, "axis": [0, 1, 0]}}},
        {"op": "add_feature", "feature": {
            "type": "cylinder", "name": "Pin", "mode": "new",
            "at": [0, 0, -drop_mm], "params": {"radius": 6.3, "height": 16, "axis": [0, 1, 0]}}},
    ]))
    assert built.get("ok"), built

    def end(x, y):
        return {"of": "face", "surf": "flat", "near": [x, y, -drop_mm if x == 0 else 0], "count": 1}

    out = _contact_result(tools, json.loads(tools["run_fea_contact"](
        fixtures=[end(0, -8), end(0, 8)], load={"face": end(39.05, 0), "force": [1000.0, 0, 0]},
        material="steel", max_gap_mm=0.2, mesh_size_mm=mesh_mm, mesh_order=order, doc_id=doc)))
    assert out.get("ok"), json.dumps(out)
    assert out["contact"]["resolution"]["gap_fallback_nodes"] == 0, out["contact"]["resolution"]
    assert out["summary"]["max_disp_mm"] == pytest.approx(moves_mm, rel=0.1), out["summary"]
    assert out["contact"]["free_motion_mm"] >= 0.0, out["contact"]


@pytest.mark.parametrize("mesh_mm", [6.0, 3.0])
def test_a_part_loaded_past_its_edge_is_refused_as_tipping(tools, mesh_mm):
    """A 6 mm wide stem tips once the load is more than 3 mm off its middle."""
    def run(offset_mm):
        doc = json.loads(tools["new_part"](name=f"contact_live_tip_{offset_mm}_{mesh_mm}"))["doc_id"]
        built = json.loads(tools["add_features"](doc_id=doc, ops=[
            {"op": "add_feature", "feature": {
                "type": "box", "name": "Base", "at": [0, 0, 5],
                "params": {"length": 60, "width": 40, "height": 10}}},
            {"op": "add_feature", "feature": {
                "type": "box", "name": "Stem", "mode": "new", "at": [0, 0, 15],
                "params": {"length": 6, "width": 20, "height": 10}}},
            {"op": "add_feature", "feature": {
                "type": "box", "name": "Cap", "mode": "add", "at": [offset_mm, 0, 22.5],
                "params": {"length": 20, "width": 20, "height": 5}}},
        ]))
        assert built.get("ok"), built
        return _contact_result(tools, json.loads(tools["run_fea_contact"](
            mesh_order=1,
            fixtures=["bottom"], load={"face": "top", "force": [0.0, 0.0, -FORCE_N]},
            max_gap_mm=0.2, mesh_size_mm=mesh_mm, doc_id=doc)))

    stands = run(2.8)
    assert stands.get("ok"), json.dumps(stands)
    assert stands["summary"]["max_disp_mm"] < 0.2, stands["summary"]
    tips = run(3.2)
    assert tips.get("ok") is False, json.dumps(tips)
    assert "tips over" in json.dumps(tips), tips
    assert "min_fos" not in (tips.get("summary") or {}), tips


@pytest.mark.parametrize("mesh_mm", [6.0, 3.0])
def test_a_leaning_block_stands_only_above_its_limit(tools, mesh_mm):
    """Without friction the foot turns a 1000 N block until the push on it is 60 mm up."""
    def run(height_mm):
        doc = json.loads(tools["new_part"](name=f"contact_live_lean_{height_mm}_{mesh_mm}"))["doc_id"]
        built = json.loads(tools["add_features"](doc_id=doc, ops=[
            {"op": "add_feature", "feature": {
                "type": "box", "name": "Floor", "at": [0, 0, -5],
                "params": {"length": 24, "width": 40, "height": 10}}},
            {"op": "add_feature", "feature": {
                "type": "box", "name": "Wall", "mode": "new", "at": [20, 0, 87.5],
                "params": {"length": 20, "width": 20, "height": 15}}},
            {"op": "add_feature", "feature": {
                "type": "box", "name": "Block", "mode": "new", "at": [0, 0, 50],
                "params": {"length": 20, "width": 20, "height": 100}}},
            {"op": "add_feature", "feature": {
                "type": "box", "name": "Tab", "mode": "add", "at": [-11, 0, height_mm],
                "params": {"length": 2, "width": 10, "height": 4}}},
        ]))
        assert built.get("ok"), built
        return _contact_result(tools, json.loads(tools["run_fea_contact"](
            mesh_order=1,
            fixtures=[{"of": "face", "surf": "flat", "near": [0, 0, -10], "count": 1},
                      {"of": "face", "surf": "flat", "near": [30, 0, 87.5], "count": 1}],
            load=[{"face": {"of": "face", "surf": "flat", "near": [0, 0, 100], "count": 1},
                   "force": [0.0, 0.0, -1000.0]},
                  {"face": {"of": "face", "surf": "flat", "near": [-12, 0, height_mm], "count": 1},
                   "force": [500.0, 0.0, 0.0]}],
            max_gap_mm=0.2, mesh_size_mm=mesh_mm, doc_id=doc)))

    for height_mm in (62, 75):
        stands = run(height_mm)
        assert stands.get("ok"), (height_mm, json.dumps(stands))
    for height_mm in (56, 30):
        slides = run(height_mm)
        assert slides.get("ok") is False, (height_mm, json.dumps(slides))


def test_a_plate_that_can_spin_on_its_pin_is_refused(tools):
    """A load on the plate's end turns it about the pin; the same load at the pin is held."""
    def run(x_mm):
        doc = json.loads(tools["new_part"](name=f"contact_live_spin_{x_mm}"))["doc_id"]
        built = json.loads(tools["add_features"](doc_id=doc, ops=[
            {"op": "add_feature", "feature": {
                "type": "box", "name": "Plate", "at": [20, 0, 0],
                "params": {"length": 80, "width": 40, "height": 10}}},
            {"op": "add_feature", "feature": {
                "type": "cylinder", "name": "Bore", "mode": "cut", "at": [0, 0, 0],
                "params": {"radius": 12, "height": 20}}},
            {"op": "add_feature", "feature": {
                "type": "box", "name": "Tab", "mode": "add", "at": [x_mm, 21, 0],
                "params": {"length": 4, "width": 2, "height": 10}}},
            {"op": "add_feature", "feature": {
                "type": "cylinder", "name": "Pin", "mode": "new", "at": [0, 0, 0],
                "params": {"radius": 11.95, "height": 20}}},
        ]))
        assert built.get("ok"), built
        return _contact_result(tools, json.loads(tools["run_fea_contact"](
            mesh_order=1,
            fixtures=[{"of": "face", "surf": "flat", "near": [0, 0, 10], "count": 1},
                      {"of": "face", "surf": "flat", "near": [0, 0, -10], "count": 1}],
            load=[{"face": {"of": "face", "surf": "flat", "near": [x_mm, 22, 0], "count": 1},
                   "force": [0.0, 1000.0, 0.0]}],
            max_gap_mm=0.2, mesh_size_mm=6.0, doc_id=doc)))

    held = run(0)
    assert held.get("ok"), json.dumps(held)
    spins = run(50)
    assert spins.get("ok") is False, json.dumps(spins)
    assert "tips over or slides away" in json.dumps(spins), spins


def test_the_life_of_an_arm_counts_the_load_at_which_it_meets_its_stop(tools):
    # 120 x 20 x 10 mm, held at one end, over a stop 60 mm out and 0.1 mm below. Beam theory: it touches at
    # 185.2 N with 66.7 MPa at the root, and at 296.3 N the root has 15 % less.
    made = json.loads(tools["new_part"](name="ArmOnStop"))
    doc = made["doc_id"]
    built = json.loads(tools["add_features"](doc_id=doc, ops=[
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Arm", "centered": False,
            "params": {"length": 120, "width": 20, "height": 10}}},
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Stop", "centered": False, "merge": False, "at": [50, 0, -20.1],
            "params": {"length": 10, "width": 20, "height": 20}}},
    ]))
    assert built.get("ok"), built
    out = _contact_result(tools, json.loads(tools["run_fea_fatigue"](
        fixtures=["left", "bottom"], loads=[{"face": "right", "force": [0, 0, -296.3]}],
        material={"name": "Test steel", "E_mpa": 200000, "nu": 0.29, "density_g_cm3": 7.85, "yield_mpa": 350,
                  "ultimate_mpa": 500, "endurance_mpa": 250},
        load_type="zero_based", kf=1, stress_basis="resolved", contact={"max_gap_mm": 0.3}, doc_id=doc)))
    assert out.get("ok"), json.dumps(out)
    assert out["crit_loads"][0] == 0 and out["crit_loads"][1] == pytest.approx(0.625, rel=0.05), out
    assert set(out["crit_loads"]) <= set(out["cycle_loads"])
    # Half of 66.7 MPa up and down about the same mean, by Goodman.
    assert out["theories"]["goodman"]["sa_eq_mpa"] == pytest.approx(33.3 / (1 - 33.3 / 500), rel=0.05), out


def test_a_glued_joint_does_not_hold_past_its_edge(tools):
    """At 5 mm the glue used to reach past the stem and read 5011 Hz; a brick mesh gives 4215."""
    doc = json.loads(tools["new_part"](name="contact_live_glued_stem"))["doc_id"]
    built = json.loads(tools["add_features"](doc_id=doc, ops=[
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Base", "at": [0, 0, 5],
            "params": {"length": 60, "width": 40, "height": 10}}},
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Stem", "mode": "new", "at": [0, 0, 20],
            "params": {"length": 6, "width": 20, "height": 20}}},
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Cap", "mode": "add", "at": [0, 0, 32.5],
            "params": {"length": 20, "width": 20, "height": 5}}},
    ]))
    assert built.get("ok"), built
    steel = {"name": "steel", "E_mpa": 200000.0, "nu": 0.3, "density_g_cm3": 7.85, "yield_mpa": 250.0}
    out = json.loads(tools["run_fea_modal"](
        fixtures=["bottom"], n_modes=1, mesh_size_mm=5.0, doc_id=doc,
        material={"per_body": {"1": steel, "2": steel}},
        interfaces={"bonded": [[1, 2]], "default": "free"}))
    assert out.get("ok"), json.dumps(out)
    assert out["freqs_hz"][0] == pytest.approx(4215.0, rel=0.07), out["freqs_hz"]


@pytest.mark.parametrize("width_mm", [20, 40], ids=["narrower", "flush"])
def test_a_fixture_beside_the_contact_holds_only_its_own_body(tools, width_mm):
    """The lower edge of the upper block's side also lies on the lower block."""
    doc = json.loads(tools["new_part"](name=f"contact_live_beside_{width_mm}"))["doc_id"]
    built = json.loads(tools["add_features"](doc_id=doc, ops=[
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Lower", "at": [0, 0, 5],
            "params": {"length": 40, "width": 40, "height": 10}}},
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Upper", "mode": "new", "at": [0, 0, 20],
            "params": {"length": width_mm, "width": 40, "height": 20}}},
    ]))
    assert built.get("ok"), built
    side = {"of": "face", "surf": "flat", "near": [width_mm / 2, 0, 20], "count": 1}
    out = _contact_result(tools, json.loads(tools["run_fea_contact"](
        fixtures=["bottom", side], load={"face": "top", "force": [0.0, 0.0, -FORCE_N]},
        max_gap_mm=0.2, mesh_size_mm=5.0, doc_id=doc)))
    assert out.get("ok"), json.dumps(out)
    assert out["contact"]["active_pairs"] > 0, out["contact"]
    if width_mm != 40:
        return
    # Only the upper block is held. The edge the two sides share must not hold the lower one.
    def lower(force_z):
        return _contact_result(tools, json.loads(tools["run_fea_contact"](
            fixtures=[side], load={"face": "bottom", "force": [0.0, 0.0, force_z]},
            max_gap_mm=0.2, mesh_size_mm=3.0, doc_id=doc)))
    pushed = lower(FORCE_N)
    assert pushed.get("ok"), json.dumps(pushed)
    assert pushed["contact"]["pairs"][0]["contact_force_n"] == pytest.approx(FORCE_N, rel=1e-3)
    assert not lower(-FORCE_N).get("ok")


@pytest.mark.parametrize("clearance_mm", [0.0, -0.01], ids=["same_size", "press_fit"])
def test_a_pin_that_fills_its_bore_is_in_contact_from_the_start(tools, clearance_mm):
    """The two meshes leave small gaps and overlaps there; the fit must still hold the pin."""
    doc = json.loads(tools["new_part"](name=f"contact_live_full_{clearance_mm}"))["doc_id"]
    built = json.loads(tools["add_features"](doc_id=doc, ops=[
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Block", "centered": True,
            "params": {"length": 30, "width": 30, "height": 20}}},
        {"op": "add_feature", "feature": {
            "type": "cylinder", "name": "Bore", "mode": "cut", "centered": True,
            "params": {"radius": 5 + clearance_mm, "height": 40}}},
        {"op": "add_feature", "feature": {
            "type": "cylinder", "name": "Pin", "mode": "new", "centered": False,
            "at": [0, 0, -5], "params": {"radius": 5, "height": 20}}},
    ]))
    assert built.get("ok"), built

    def run(**mesh):
        result = _contact_result(tools, json.loads(tools["run_fea_contact"](
            mesh_order=1,
            fixtures=["bottom"], load={"face": "top", "force": [FORCE_N, 0.0, 0.0]},
            max_gap_mm=0.4, max_iterations=100, doc_id=doc, **mesh)))
        assert result.get("ok"), json.dumps(result)
        return result

    out = run(mesh_size_mm=4.0, min_size_mm=0.5, interface_size_mm=2.0)
    assert out["contact"]["resolution"]["mode"] == "resolved", out["contact"]["resolution"]
    # A 0.02 mm clearance measured 0.10 mm; a pin that started loose would move further.
    assert out["summary"]["max_disp_mm"] < 0.15, out["summary"]
    # A 6 mm mesh reads a little low on the same parts.
    coarse = run(mesh_size_mm=6.0)
    for result in (out, coarse):  # the bore holds the pin; it is not free to slide
        assert "contact_unheld" not in json.dumps(result.get("warnings") or []), result["warnings"]
    low = coarse["summary"]["max_disp_mm"] / out["summary"]["max_disp_mm"]
    assert 0.85 < low < 1.05, (low, coarse["summary"])


def test_deferred_unmatched_interface_refusal_keeps_diagnostics(tools):
    from services.mcp.cad_sim_tools import _build_contact_study
    from services.sim import jobs

    doc = _stacked_boxes(tools, "contact_unmatched_durable")
    ctx = _build_contact_study(
        ["bottom"], {"face": "top", "force": [0, 0, -FORCE_N]}, "steel",
        0.001, 25, 6.0, 1, doc, [],
        interfaces={"contact": [[1, 2]], "default": "free"},
    )
    # Submit the real solve durably instead of depending on wall-clock handoff
    # timing: a late FAILED result must preserve the same interface diagnosis.
    submitted = jobs.start("fea_contact", "core_rpc",
                           {"method": "sim_run_static", "params": {"study": ctx["study"]}})
    out = _contact_result(tools, submitted)
    assert out["ok"] is False and out["state"] == "failed", out
    assert out["contact"]["interfaces"]["unmatched"] == [
        {"a": 1, "b": 2, "type": "contact"}
    ], out
    assert out["mesh_quality"]["connected_components"] == 2, out
    assert "no fixture" in out["solver_error"], out
    assert "summary" not in out and "displacement" not in out, out


def test_per_body_refuses_an_ordinal_absent_from_the_mesh(tools):
    doc = _stacked_boxes(tools, "contact_material_missing_ordinal")
    out = json.loads(tools["run_fea_contact"](
        mesh_order=1,
        fixtures=["bottom"], load={"face": "top", "force": [0, 0, -FORCE_N]},
        material={"per_body": {"99": "steel"}, "default": "steel"},
        max_gap_mm=0.2, mesh_size_mm=6, doc_id=doc))
    assert out.get("ok") is False, out
    assert "ordinal 99" in out["error"] and "not in the mesh" in out["error"], out


def test_per_body_refuses_mixed_materials_after_body_fusion(tools):
    made = json.loads(tools["new_part"](name="contact_material_fused"))
    assert made.get("ok"), made
    doc = made["doc_id"]
    built = json.loads(tools["add_features"](doc_id=doc, ops=[
        {"op": "add_feature", "feature": {"type": "box",
         "params": {"length": 20, "width": 20, "height": 10}}},
        {"op": "add_feature", "feature": {"type": "transform",
         "params": {"translate": [0, 0, 5], "copy": True}}},
    ]))
    assert built.get("ok"), built
    out = json.loads(tools["run_fea_static"](
        fixtures=["bottom"], loads=[{"face": "top", "force": [0, 0, -FORCE_N]}],
        material={"per_body": {"1": "steel", "2": "aluminum"}},
        mesh_size_mm=6, doc_id=doc))
    assert out.get("ok") is False, out
    assert "touch and have different materials, so say how they are joined" in out["error"], out
    assert "[1,2]" in out["error"], out


# ── material.plasticity across the MCP seam ─────────────────────────────────────
# The law itself is gated by ctest ``fea_plastic`` (bilinear closed form, collapse
# refusal, patch growth on a pin-on-edge bearing). What is only observable HERE is
# the seam: that ``plasticity=`` reaches the engine as ``study.material.plasticity``,
# that the packet an agent reads carries the block and the nodal field, that the .vtu
# gains the array, and that the two refusals arrive as refusals.
# A 20 x 20 mm seat carrying 4000 N is a 10 MPa nominal stress, so a 5 MPa yield puts
# the whole interface into the hardening branch at the load the elastic sibling test
# already uses. Real steel would need 100 kN for the same picture and a much finer
# mesh to resolve it; the law does not care which number is small.
SOFT_YIELD_MPA = 5.0
HARDENING_MPA = 200.0


def test_plasticity_caps_the_seat_stress_and_reports_its_state(tools, tmp_path):
    doc = _stacked_boxes(tools, "contact_live_plastic")
    elastic = _contact(tools, doc, -FORCE_N)
    assert elastic.get("ok"), elastic.get("error")
    assert "plasticity" not in elastic, "an elastic run must not claim a plastic state"

    vtu = str(tmp_path / "plastic.vtu")
    out = _contact(tools, doc, -FORCE_N, vtu, plasticity={
        "yield_mpa": SOFT_YIELD_MPA,
        "hardening_mpa": HARDENING_MPA,
        "max_increments": 6,
    })
    assert out.get("ok"), out.get("error")
    pl = out["plasticity"]
    assert pl["enabled"] is True and pl["converged"] is True, pl
    assert pl["yield_mpa"] == SOFT_YIELD_MPA and pl["hardening_mpa"] == HARDENING_MPA
    assert abs(pl["load_fraction"] - 1.0) < 1e-6, pl
    assert pl["requested_increments"] == 6, pl
    assert pl["increments"] >= 1 and pl["newton_iterations_total"] >= 1, pl
    # The seat really yielded, and the packet says how much of the part did.
    assert pl["max_equivalent_plastic_strain"] > 0.0, pl
    assert pl["yielded_nodes"] > 0, pl
    assert 0.0 < pl["plastic_fraction"] <= 1.0, pl
    assert pl["plastic_volume_mm3"] > 0.0, pl

    # The stress is BOUNDED by the flow stress the law admits. It is not compared with the
    # elastic peak here: equilibrium alone holds a plain seat at F/A = 10 MPa, yielded or
    # not, so the two peaks differ only by mesh noise. The drilled stack below compares them.
    flow = SOFT_YIELD_MPA + HARDENING_MPA * pl["max_equivalent_plastic_strain"]
    plastic_peak = out["summary"]["max_von_mises_raw_mpa"]
    assert plastic_peak <= flow * 1.02, (plastic_peak, flow)
    # Still a contact solve, still in equilibrium, and the load still crosses the seat.
    assert out["contact"]["converged"] is True, out["contact"]
    assert out["reactions"]["equilibrium_error_pct"] < 1.0, out["reactions"]
    assert abs(out["contact"]["pairs"][0]["contact_force_n"] - FORCE_N) < 0.05 * FORCE_N

    # The field that says WHERE it yielded rides in the .vtu. (Nodal arrays do not
    # cross this seam — the MCP envelope carries scalars and evidence blocks, and the
    # engine's own sim_run_static reply is where equivalent_plastic_strain[] lives.)
    assert out["vtu_path"] == vtu, out.get("vtu_path")
    assert "equivalent_plastic_strain" in Path(vtu).read_text()


def test_yielding_caps_a_stress_peak_the_elastic_run_overstates(tools):
    # A hole across the upper block concentrates the stress, so yielding has a peak to cap.
    # (Stress next to the fixture is left out of the summary, which rules out the lower one.)
    doc = _stacked_boxes(tools, "contact_live_plastic_hole")
    drilled = json.loads(tools["add_features"](doc_id=doc, ops=[
        {"op": "add_feature", "feature": {
            "type": "cylinder", "name": "Hole", "mode": "cut", "axis": [0, 1, 0],
            "at": [0, 0, 10.0 + GAP_MM], "params": {"radius": 3, "height": 30}}},
    ]))
    assert drilled.get("ok"), drilled
    elastic = _contact(tools, doc, -FORCE_N, mesh_size_mm=3.0)
    assert elastic.get("ok"), elastic.get("error")
    out = _contact(tools, doc, -FORCE_N, plasticity={
        "yield_mpa": SOFT_YIELD_MPA, "hardening_mpa": HARDENING_MPA, "max_increments": 6,
    }, mesh_size_mm=3.0)
    assert out.get("ok"), out.get("error")
    elastic_peak = elastic["summary"]["max_von_mises_raw_mpa"]
    plastic_peak = out["summary"]["max_von_mises_raw_mpa"]
    flow = SOFT_YIELD_MPA + HARDENING_MPA * out["plasticity"]["max_equivalent_plastic_strain"]
    # The hole must really concentrate the stress above the net section's 4000 / (20 * 14).
    assert elastic_peak > 1.5 * FORCE_N / (20.0 * 14.0), elastic_peak
    assert plastic_peak <= flow * 1.02, (plastic_peak, flow)
    assert plastic_peak < 0.85 * elastic_peak, (plastic_peak, elastic_peak)


@pytest.mark.parametrize("mesh_order", [1, 2])
def test_plasticity_past_the_limit_load_is_refused_with_the_load_fraction(tools, mesh_order):
    # Perfectly plastic (no hardening) at twice the section's limit load: there is no
    # equilibrium, so the run must refuse and name the load that the part does carry.
    doc = _stacked_boxes(tools, f"contact_live_collapse_{mesh_order}")
    out = _contact(tools, doc, -FORCE_N, plasticity={
        "yield_mpa": SOFT_YIELD_MPA, "hardening_mpa": 0.0, "max_increments": 6,
    }, mesh_order=mesh_order)
    assert out.get("ok") is False, out
    err = out.get("error", "")
    assert "elastic-plastic collapse" in err, err
    # A 20 x 20 mm section that yields at 5 MPa carries 2000 N, half of what is asked.
    assert out["plasticity"]["load_fraction"] == pytest.approx(0.5, rel=0.06 if mesh_order == 1 else 0.015)
    # Linear elements only say how far the load steps came.
    assert (out["plasticity"].get("collapse_factor") is None) is (mesh_order == 1), out["plasticity"]
    assert "summary" not in out, "a collapsed run must not report a stress state"


def test_plasticity_is_refused_where_it_would_be_ignored(tools):
    doc = _stacked_boxes(tools, "contact_live_plastic_refuse")
    # In the material dict it would be an elastic answer under a plastic label.
    out = json.loads(tools["run_fea_static"](
        fixtures=["bottom"],
        loads=[{"face": "top", "force": [0.0, 0.0, -FORCE_N]}],
        material={"E_mpa": 200000.0, "nu": 0.3, "yield_mpa": 250.0,
                  "plasticity": {"hardening_mpa": 1000.0}},
        doc_id=doc,
    ))
    assert out.get("ok") is False, out
    assert "not a material property" in out.get("error", ""), out.get("error")
    # And a modal study has no stress for a yield surface to bound.
    modal = cb.call("sim_run_modal", {
        "study": {
            "mesh": {"points": [[0, 0, 0], [1, 0, 0], [0, 1, 0], [0, 0, 1]],
                     "tets": [[0, 1, 2, 3]]},
            "material": {"E_mpa": 200000.0, "nu": 0.3, "density_g_cm3": 7.85,
                         "plasticity": {"hardening_mpa": 1000.0}},
            "fixtures": [],
        },
        "n_modes": 1,
    })
    assert modal.get("ok") is False, modal
    assert "not applicable to a modal study" in modal.get("error", ""), modal


def test_real_stack_open_saddle_refuses_missing_normal_reaction(tools, tmp_path):
    import os
    import shutil
    source = os.environ.get("CHUDWARE_CONTACT_STACK")
    if not source:
        pytest.skip("set CHUDWARE_CONTACT_STACK to the private CC-006R stack fixture")
    path = tmp_path / "contact-stack.step+"
    shutil.copy2(source, path)
    opened = json.loads(tools["import_part"](path=str(path)))
    assert opened.get("ok"), opened
    started = time.monotonic()
    out = _contact_result(tools, json.loads(tools["run_fea_contact"](
        mesh_order=1,
        fixtures=["F12a36f"],
        load=[{"face": "Fb9679a", "force": [0, 0, -723]},
              {"face": "F0ec55c", "force": [0, 0, -723]}],
        material={"per_body": {
            "1": {"name": "6061-T6", "E_mpa": 68900, "nu": 0.33, "yield_mpa": 276},
            "2": {"name": "C93200", "E_mpa": 100000, "nu": 0.34, "yield_mpa": 125},
            "3": {"name": "4140", "E_mpa": 205000, "nu": 0.29, "yield_mpa": 655}}},
        interfaces={"bonded": [[1, 2]], "contact": [[2, 3]], "default": "free"},
        mesh_size_mm=4, min_size_mm=0.3, interface_size_mm=0.6,
        max_gap_mm=0.4, max_iterations=100, closed_fit=True,
        doc_id=opened["doc_id"],
    )))
    assert out.get("ok") is False, out
    contact = out["contact"]
    assert time.monotonic() - started < 120, out
    assert out["mesh_quality"]["n_elems"] == 0, out
    assert out["provenance"]["governor"]["probes"] == [], out
    refusal = contact["load_path_refusal"]
    assert refusal["criterion"] == "normal_cone_excludes_load", refusal
    assert refusal["bodies"] == [2, 3], refusal
    assert refusal["axis"] == "X", refusal
    assert refusal["normal_range"]["max"][0] < -0.6, refusal
    assert refusal["load_direction"] == pytest.approx([0, 0, -1]), refusal
    assert 80 < refusal["supported_arc_deg"] < 95, refusal
    assert "friction or an opposing bearing surface" in out.get("solver_error", out.get("error", "")), out
    assert "summary" not in out, out
    assert out["provenance"]["peak_rss_gb"] < 10, out
    print("REAL_STACK_REFUSAL", json.dumps({
        "elapsed_s": time.monotonic() - started, "refusal": refusal,
        "resolution": contact["resolution"], "n_elems": out["n_elems"],
        "mesh_quality": out["mesh_quality"], "provenance": out["provenance"]}))


def _drilled_plates(tools, name, hole):
    """Two square plates of 60 mm on each other, 15 and 12 mm thick, with one hole of this radius through both."""
    doc = json.loads(tools["new_part"](name=name))["doc_id"]

    def drill(name):  # a cut goes through the newest body only
        return {"op": "add_feature", "feature": {
            "type": "cylinder", "name": name, "mode": "cut", "centered": True,
            "params": {"radius": hole, "height": 80}}}

    built = json.loads(tools["add_features"](doc_id=doc, ops=[
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Lower", "at": [0, 0, 7.5], "centered": True,
            "params": {"length": 60, "width": 60, "height": 15}}},
        drill("Lower hole"),
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Upper", "at": [0, 0, 21], "centered": True, "merge": False,
            "params": {"length": 60, "width": 60, "height": 12}}},
        drill("Upper hole"),
    ]))
    assert built.get("ok"), built
    return doc


@pytest.mark.parametrize("thick", [12, 5])
def test_pressure_between_bolted_discs_matches_their_cross_section(tools, thick):
    """Two equal discs under one bolt on a very soft foot, against an independent solution of their cross-section."""
    from benchmarks.machine_elements.bolted_discs import joint_pressure

    def rod(name, z, radius, height, mode):
        return {"op": "add_feature", "feature": {"type": "cylinder", "name": name, "mode": mode, "at": [0, 0, z],
                                                 "centered": True, "params": {"radius": radius, "height": height}}}

    doc = json.loads(tools["new_part"](name=f"bolted_discs_live_{thick}"))["doc_id"]
    # A cut goes through the newest body only, so each disc is drilled on its own.
    built = json.loads(tools["add_features"](doc_id=doc, ops=[
        rod("Lower", -thick / 2, 18, thick, "new"), rod("Lower hole", 0, 2.75, 80, "cut"),
        rod("Upper", thick / 2, 18, thick, "new"), rod("Upper hole", 0, 2.75, 80, "cut")]))
    assert built.get("ok"), built
    force = 7000.0
    out = _contact_result(tools, json.loads(tools["run_fea_contact"](
        doc_id=doc, material="steel", fixtures=[{"face": "bottom", "stiffness_n_mm": 100}],
        load=[{"face": "top", "force": [0, 0, -0.01]}],
        bolts=[{"head": [0, 0, thick], "nut": [0, 0, -thick], "size": "M5", "grade": "12.9", "preload_n": force}])))
    assert out.get("ok"), out
    if out["n_nodes"] >= 40000:  # quicker there, on this soft foot too
        assert "CG(two-level)" in json.dumps(out["provenance"]), out["provenance"]
    seat = math.sqrt(force / out["bolts"]["bolts"][0]["head_pressure_mpa"] / math.pi + 2.75**2)
    _, pressure = joint_pressure(2.75, seat, 18, thick, force)
    pair = out["contact"]["pairs"][0]
    assert pair["contact_force_n"] == pytest.approx(force, rel=1e-3)
    assert pair["max_contact_pressure_mpa"] == pytest.approx(pressure.max(), rel=0.05)


def test_bolted_plates_swing_slower_than_glued_ones(tools):
    """From the CAD parts and the wall of the hole: the joint is only as wide as the bolt presses it."""
    doc = _drilled_plates(tools, "bolted_modes_live", 4.5)
    bolts = [{"face": {"of": "face", "surf": "cylinder"}, "grade": "8.8"}]
    fixtures = ["bottom"]
    asked = dict(fixtures=fixtures, material="steel", doc_id=doc, mesh_fineness=0.0)

    def solve(tool, **more):
        return _contact_result(tools, json.loads(tools[tool](**asked, **more)))

    glued = solve("run_fea_modal", n_modes=3, interfaces={"default": "bonded"})
    held = solve("run_fea_modal", n_modes=3, bolts=bolts)
    assert glued["ok"] and held["ok"], held.get("error", glued)
    assert held["bolts"]["bolts"][0]["size"] == "M8", held["bolts"]
    assert 0 < held["joint"]["pressed_area_mm2"] < 0.8 * held["joint"]["touching_area_mm2"], held["joint"]
    assert held["joint"]["touching_area_mm2"] == pytest.approx(60 * 60 - math.pi * 4.5**2, rel=0.01)
    assert held["freqs_hz"][0] < 0.9 * glued["freqs_hz"][0], (held["freqs_hz"], glued["freqs_hz"])
    # The upper plate rocks on the ring that the bolt presses. With the faces joined all over nothing swings like that.
    assert held["joint"].pop("joined_hz") == [None] * 3, held["joint"]
    range_of = next(w for w in held["warnings"] if w.startswith("joint_matters: "))
    first = re.match(r"joint_matters: mode 1 between (\S+) and above (\S+) Hz", range_of)
    assert float(first[1]) == pytest.approx(held["freqs_hz"][0], rel=1e-3), range_of
    assert float(first[2]) > glued["freqs_hz"][-1], range_of

    # On a soft foot the tight plates bounce as one mass, with the joint as stiff as before.
    soft = _contact_result(tools, json.loads(tools["run_fea_modal"](**{
        **asked, "fixtures": [{"face": "bottom", "stiffness_n_mm": [2e4, 2e4, 1e4]}]}, n_modes=3, bolts=bolts)))
    assert soft["ok"], soft
    bounce = math.sqrt(1e4 / (soft["effective_mass"]["mass_g"] * 1e-6)) / (2 * math.pi)
    assert min(abs(f / bounce - 1) for f in soft["freqs_hz"]) < 0.01, (bounce, soft["freqs_hz"])

    shaken = solve("run_fea_frequency_response", sweep_hz=[20, 2000], bolts=bolts)
    assert shaken["ok"], shaken
    # Where memory runs short, one of the two can get larger elements under the bolt than the other, and says so.
    # Four elements there instead of six moved the first mode by 1.4 %.
    coarser = [[w for w in out["warnings"] if w.startswith("bolt_seats_coarse")] for out in (held, shaken)]
    alike = coarser[0] == coarser[1]
    assert shaken["freqs_hz"][0] == pytest.approx(held["freqs_hz"][0], rel=1e-3 if alike else 2e-2), coarser
    assert not alike or shaken["joint"] == held["joint"]
    tight = shaken["shaking"]["sine"]["bolts"]
    assert tight["verdict"] == "pass", tight
    parts = shaken["shaking"]["sine"]["peak_parts_mpa"]  # nothing but the bolt loads the plates at rest
    assert parts["steady"] > 1.0, parts
    assert tight["bolts"][0]["bolt_force_n"] >= held["bolts"]["bolts"][0]["preload_n"], (tight, held["bolts"])

    saved = [s for s in cb.call("sim_study_list", {"doc_id": doc})["studies"] if s["type"] == "fea_modal"][-1]
    assert saved["bolts"][0]["nut"] and saved["joint_results"]["bolts"]["bolts"], saved


def test_a_selected_bolt_carries_its_preload_and_share_in_the_real_parts(tools, tmp_path):
    """bolt_select's own fea_bolt, on two drilled plates, against statics and the hand numbers."""
    from services.mcp.mechanical_tools import register_mechanical_tools

    calculators = _CaptureMCP()
    register_mechanical_tools(calculators)
    pull = 4000.0
    picked = json.loads(calculators.tools["bolt_select"](
        top_thickness_mm=12, bottom_thickness_mm=15, tension_n=pull, more={"count": 1}))
    assert picked["ok"] and picked["verdict"] == "pass", picked
    bolt = {**picked["data"]["fea_bolt"], "head": [0, 0, 27], "nut": [0, 0, 0]}

    doc = _drilled_plates(tools, "bolted_plates_live", picked["data"]["drawing"]["hole_mm"] / 2)

    def solve(**load):
        out = _contact_result(tools, json.loads(tools["run_fea_contact"](
            fixtures=[{"of": "face", "side": "left", "pick": "largest"},
                      {"of": "face", "side": "right", "pick": "largest"}], material="steel",
            mesh_order=1, mesh_size_mm=5.0, doc_id=doc, vtu_path=str(tmp_path / "bolted.vtu"), bolts=[bolt], **load)))
        assert out.get("ok"), out.get("error")
        return out

    # Without a load the study shows the joint as tightened.
    alone = solve()
    assert "moment_error" not in json.dumps(alone.get("warnings") or []), alone["warnings"]
    tightened = alone["bolts"]
    for force in (tightened["bolts"][0]["bolt_force_n"], tightened["clamped_faces"][0]["clamp_in_service_n"]):
        assert force == pytest.approx(bolt["preload_n"], rel=0.01), tightened

    out = solve(load={"face": "top", "force": [0.0, 0.0, pull]})

    joint = out["bolts"]
    assert joint["verdict"] == "draft", joint  # linear elements: no pass from this mesh
    result, face = joint["bolts"][0], joint["clamped_faces"][0]
    preload = picked["data"]["fea_bolt"]["preload_n"]
    assert abs(result["preload_n"] - preload) < 1e-3 * preload, result
    # Statics: the bolt pulls with the clamp that is left plus the whole outside pull.
    assert abs(result["bolt_force_n"] - face["clamp_in_service_n"] - pull) < 0.01 * preload, joint
    # The bolt takes no more of the pull than the hand calculation gives. Here it is nearly nothing:
    # -0.2 % of the pull with 5 mm quadratic elements, because the pull also bends the upper plate.
    share = next(r["value"] for r in picked["results"] if r["key"] == "load_share")
    assert -0.01 < result["added_by_load_n"] / pull < 1.5 * share, (result, share)
    assert out["reactions"]["equilibrium_error_pct"] < 1.0, out["reactions"]

    # Pulled again and again, the tightening stays. Only the little that the pull changes counts for the life.
    life = _contact_result(tools, json.loads(tools["run_fea_fatigue"](
        fixtures=[{"of": "face", "side": "left", "pick": "largest"},
                  {"of": "face", "side": "right", "pick": "largest"}], material="steel", doc_id=doc,
        loads=[{"face": "top", "force": [0.0, 0.0, pull]}], load_type="zero_based", kf=1, stress_basis="resolved",
        contact={"mesh_size_mm": 5.0}, bolts=[bolt])))
    assert life.get("ok"), life.get("error")
    assert life["cycle_loads"] == [0.0, 1.0], life
    # The head presses past the yield strength of soft steel, within its pressure limit: no reason to deny a life.
    assert life["yield_fos"] > 1.0, life
    assert life["regime"] == "infinite", life
    pressure = alone["bolts"]["bolts"][0]["head_pressure_mpa"]
    assert 0.0 < life["theories"]["goodman"]["sa_eq_mpa"] < 0.1 * pressure, life


def test_bolts_and_welds_found_from_a_face_survive_in_the_saved_study(tools, tmp_path):
    """{"face": ...} finds the points and sizes; the saved study keeps them as setup."""
    doc = json.loads(tools["new_part"](name="joints_by_face_live"))["doc_id"]

    def drill(plate):  # a cut goes through the newest body only
        return [{"op": "add_feature", "feature": {
            "type": "cylinder", "name": f"{plate} hole {x}", "at": [x, 0, 0], "mode": "cut", "centered": True,
            "params": {"radius": 4.5, "height": 80}}} for x in (-25, 25)]

    built = json.loads(tools["add_features"](doc_id=doc, ops=[
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Lower", "at": [0, 0, 6], "centered": True,
            "params": {"length": 100, "width": 60, "height": 12}}},
        *drill("Lower"),
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Upper", "at": [0, 0, 17], "centered": True, "merge": False,
            "params": {"length": 100, "width": 60, "height": 10}}},
        *drill("Upper"),
    ]))
    assert built.get("ok"), built
    faces = cb.call("doc_query", {"doc_id": doc, "query": {"of": "face", "surf": "cylinder"}})["matches"]
    wall = next(f for f in faces if f["kind"] == "face")
    found = cb.call("doc_joint_at", {"doc_id": doc, "kind": "bolt", "selector": wall})
    assert found["ok"] and found["hole_diameter_mm"] == pytest.approx(9), found
    assert [b["size"] for b in found["bolts"]] == ["M8", "M8"], found
    assert sorted({round(p) for b in found["bolts"] for p in (b["head"][2], b["nut"][2])}) == [0, 22], found
    flat = cb.call("doc_query", {"doc_id": doc, "query": "top"})["matches"][0]
    refused = cb.call("doc_joint_at", {"doc_id": doc, "kind": "bolt", "selector": flat})
    assert refused["ok"] is False and refused["error"], refused

    out = _contact_result(tools, json.loads(tools["run_fea_contact"](
        fixtures=[{"of": "face", "side": "left", "pick": "largest"},
                  {"of": "face", "side": "right", "pick": "largest"}],
        load={"face": "top", "force": [0.0, 0.0, 3000.0]}, material="steel", mesh_size_mm=6.0, doc_id=doc,
        vtu_path=str(tmp_path / "by_face.vtu"),
        bolts=[{"face": {"of": "face", "surf": "cylinder"}, "grade": "10.9"}])))
    assert out.get("ok"), out.get("error")
    assert len(out["bolts"]["bolts"]) == 2 and {b["grade"] for b in out["bolts"]["bolts"]} == {"10.9"}, out["bolts"]
    studies = cb.call("sim_study_list", {"doc_id": doc})["studies"]
    saved = next(s for s in studies if s["id"] == out["study_id"])
    assert len(saved["bolts"]) == 2 and saved["bolts"][0]["grade"] == "10.9", saved["bolts"]
    assert saved["joint_results"]["bolts"]["verdict"] == out["bolts"]["verdict"]


def test_a_welded_rib_is_checked_with_its_softened_metal(tools, tmp_path):
    """Two fillets from one face, on 6061: published heat-affected strength, and statics at the seam."""
    doc = json.loads(tools["new_part"](name="welded_rib_live"))["doc_id"]
    built = json.loads(tools["add_features"](doc_id=doc, ops=[
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Plate", "at": [0, 0, 4], "centered": True,
            "params": {"length": 80, "width": 60, "height": 8}}},
        {"op": "add_feature", "feature": {
            "type": "box", "name": "Rib", "at": [0, 0, 23], "centered": True, "merge": False,
            "params": {"length": 50, "width": 8, "height": 30}}},
    ]))
    assert built.get("ok"), built
    sides = [f for f in cb.call("doc_query", {"doc_id": doc, "query": {"of": "face", "surf": "plane"}})["matches"]
             if abs(abs(f["centroid"][1]) - 4) < 1e-6]
    assert len(sides) == 2, sides
    welds = []
    for side in sides:
        found = cb.call("doc_joint_at", {"doc_id": doc, "kind": "weld", "selector": side})
        assert found["ok"] and len(found["welds"]) == 1 and found["welds"][0]["type"] == "fillet", found
        assert all(p[2] == pytest.approx(8) for p in found["welds"][0]["path"]), found
        welds += found["welds"]
    pull = 4000.0
    out = _contact_result(tools, json.loads(tools["run_fea_contact"](
        fixtures=["bottom"], load={"face": "top", "force": [0.0, 0.0, pull]}, material="6061-T6",
        mesh_size_mm=4.0, doc_id=doc, vtu_path=str(tmp_path / "welded.vtu"), welds=welds)))
    assert out.get("ok"), out.get("error")
    rows = out["welds"]["welds"]
    assert len(rows) == 2, out["welds"]
    # Symmetry and statics: each weld carries half of the pull.
    for row in rows:
        assert row["force_n"] == pytest.approx(pull / 2, rel=0.1), row
        assert row["length_mm"] == pytest.approx(50), row
        assert row["haz_yield_mpa"] < 0.7 * row["base_yield_mpa"] and not row["haz_is_estimate"], row
    assert out["reactions"]["equilibrium_error_pct"] < 1.0, out["reactions"]


def _drilled(tools, name, boxes, holes, radius=4.5, at=None):
    """Boxes (length, width, height, middle height), centred or `at` these x and y, each drilled at every hole."""
    doc = json.loads(tools["new_part"](name=name))["doc_id"]
    ops = []
    for i, (length, width, height, z) in enumerate(boxes):
        ops.append({"op": "add_feature", "feature": {
            "type": "box", "name": f"Box {i}", "at": [*(at[i] if at else (0, 0)), z], "centered": True, "merge": i == 0,
            "params": {"length": length, "width": width, "height": height}}})
        ops += [{"op": "add_feature", "feature": {
            "type": "cylinder", "name": f"Hole {i} {j}", "mode": "cut", "centered": True, "at": [x, y, 0],
            "params": {"radius": radius, "height": 80}}} for j, (x, y) in enumerate(holes)]
    built = json.loads(tools["add_features"](doc_id=doc, ops=ops))
    assert built.get("ok"), built
    return doc


def _face_at(doc, axis, value):
    faces = [f for f in cb.call("doc_query", {"doc_id": doc, "query": {"of": "face", "surf": "plane"}})["matches"]
             if abs(f["centroid"][axis] - value) < 1e-6]
    assert len(faces) == 1, faces
    return faces[0]


def test_overloaded_metal_between_two_bolt_holes_is_not_passed(tools, tmp_path):
    """A 40 x 5 mm strip with two 9 mm holes side by side keeps 110 of its 200 mm2 there."""
    doc = _drilled(tools, "net_section_live", [(160, 40, 5, 2.5), (30, 40, 5, 7.5)], [(0, -10), (0, 10)])
    bolts = [{"head": [0, y, 10], "nut": [0, y, 0], "size": "M8", "grade": "8.8"} for y in (-10, 10)]
    peaks = {}
    for pull in (6000.0, 36000.0):
        out = _contact_result(tools, json.loads(tools["run_fea_contact"](
            fixtures=[_face_at(doc, 0, -80)], load={"face": _face_at(doc, 0, 80), "force": [pull, 0, 0]},
            material={"name": "steel_a36", "E_mpa": 200000, "nu": 0.3, "yield_mpa": 250}, mesh_size_mm=4.0,
            doc_id=doc, vtu_path=str(tmp_path / f"net_{pull:.0f}.vtu"), bolts=bolts)))
        assert out.get("ok"), out.get("error")
        peaks[pull] = out["summary"]
    # 55 MPa between the holes is safe, also at the wall of a hole, where the clamping adds up with
    # the pull: at 9000 N that is 249 to 252 MPa on any mesh from 4 to 2 mm, the yield strength.
    # 327 MPa is not safe, although the full strip beside it carries only 180, and although the bolts squeeze it.
    assert peaks[6000.0]["min_fos"] > 1.0, peaks
    assert peaks[36000.0]["max_von_mises_mpa"] > 36000.0 / 110, peaks
    assert peaks[36000.0]["min_fos"] < 1.0, peaks
    assert (loose_elements.elsewhere(peaks[36000.0], "min_fos") or 0.0) < 1.0, peaks


def _plate_over_the_edge(tools, gap, size=None):
    """A 10 mm plate, bolted down at one end, that 300 N bend over the sharp end of the plate below. That one is held `gap` mm from the nut."""
    left = 6.5 + gap
    doc = _drilled(tools, f"over_the_edge_live_{gap}_{size}", [(40 + left, 40, 10, -5), (100 + left, 40, 10, 5)], [(0, 0)],
                   at=[((40 - left) / 2, 0), ((100 - left) / 2, 0)])
    out = _contact_result(tools, json.loads(tools["run_fea_contact"](
        fixtures=[{"near": [-left, 0, -5]}], load={"face": {"near": [100, 0, 5]}, "force": [0, 0, -300]},
        material={"name": "steel_a36", "E_mpa": 200000, "nu": 0.3, "yield_mpa": 250}, interface_size_mm=size, doc_id=doc,
        bolts=[{"head": [0, 0, 10], "nut": [0, 0, -10], "size": "M8", "grade": "8.8"}])))
    assert out.get("ok"), out.get("error")
    return out


def test_the_edge_that_a_bolted_plate_bends_over_is_set_aside(tools):
    """The stress there has no limit: 193, 112 and 408 MPa with elements of 2.4, 1.6 and 1.2 mm where the plates touch. The bolt presses 20
    times as hard, and the edge has to be found beside it."""
    rest = {}
    for size in (2.4, None):
        out = _plate_over_the_edge(tools, 15, size)
        summary = out["summary"]
        assert any(w.startswith("contact_edge_") for w in out["warnings"]), out["warnings"]
        assert out["contact"]["edge_force_fraction"] < 0.2
        # At 2.4 mm the edge has 193 MPa and the metal under the nut 191, so the highest can be either. Both are left out.
        block, = [b for b in (summary.get("bolt_squeeze"), summary.get("contact_edges")) if b and "max_von_mises_mpa" in b["affected"]]
        assert abs(block["elsewhere_at_mm"]["max_von_mises_mpa"][0] - 40) > 4, block
        rest[size] = block["elsewhere"]["max_von_mises_mpa"]
        assert summary["peak_stress_mesh_error_percent"] < 35, summary
    assert rest[2.4] == pytest.approx(rest[None], rel=0.15)


def test_a_clamp_right_beside_a_bolt_gives_no_mesh_error(tools):
    """Its stress is read in metal that the bolt squeezes: 275 and 175 MPa on two meshes."""
    out = _plate_over_the_edge(tools, 1)
    assert out["summary"]["peak_stress_mesh_error_percent"] is None
    assert any(w.startswith("clamp_beside_bolt") for w in out["warnings"]), out["warnings"]


# Linear elements read bending too low: 32 MPa here at 4 mm, 46 at 2 mm. Quadratic ones read 49 at 4 mm.
@pytest.mark.parametrize("order, mesh_size", [(1, 2.0), (2, 4.0)])
def test_a_rib_pushed_sideways_reads_the_hand_stress_beside_its_welds(tools, tmp_path, order, mesh_size):
    doc = _drilled(tools, f"pushed_rib_live_{order}", [(100, 70, 8, 4), (60, 8, 40, 28)], [])
    welds = [{"path": [[-30, y, 8], [30, y, 8]], "leg_mm": 5.5, "thickness_mm": 8} for y in (-4, 4)]
    out = _contact_result(tools, json.loads(tools["run_fea_contact"](
        fixtures=[_face_at(doc, 1, -35), _face_at(doc, 1, 35)],
        load={"face": _face_at(doc, 2, 48), "force": [0, 900, 0]}, material="6061-T6", mesh_size_mm=mesh_size,
        mesh_order=order, doc_id=doc, vtu_path=str(tmp_path / "rib.vtu"), welds=welds)))
    assert out.get("ok"), out.get("error")
    # Bending at the edge of the bead: 900 N x 34.5 mm / (60 x 8^2 / 6 mm3).
    hand = 900 * 34.5 / 640
    for row in out["welds"]["welds"]:
        assert 0.75 * hand < row["beside_stress_mpa"] < 1.25 * hand, row
    summary = out["summary"]
    assert summary["max_von_mises_reduction"] == "node_averaged_excluding_fixture_ring2_and_weld_bead", summary
    assert 0.75 * hand < summary["max_von_mises_mpa"] < 1.4 * hand, summary
    if order == 1:  # linear elements: no safety factor and no pass
        assert "min_fos" not in summary and out["welds"]["verdict"] == "draft", (summary, out["welds"])
    else:
        assert summary["min_fos"] > 1.0 and out["welds"]["verdict"] == "pass", (summary, out["welds"])


def test_a_repeated_push_on_a_welded_rib_gives_the_life_of_its_weld(tools):
    doc = _drilled(tools, "pushed_rib_fatigue_live", [(100, 70, 8, 4), (60, 8, 40, 28)], [])
    welds = [{"path": [[-30, y, 8], [30, y, 8]], "leg_mm": 5.5, "thickness_mm": 8} for y in (-4, 4)]
    study = dict(fixtures=[_face_at(doc, 1, -35), _face_at(doc, 1, 35)],
                 loads=[{"face": _face_at(doc, 2, 48), "force": [0, 450, 0]}],
                 material={"name": "6061-T6", "E_mpa": 68900, "nu": 0.33, "yield_mpa": 276, "ultimate_mpa": 310,
                           "endurance_mpa": 97},
                 kf=1.0, doc_id=doc, contact={"mesh_size_mm": 4.0})
    out = _contact_result(tools, json.loads(tools["run_fea_fatigue"](**study, welds=welds)))
    assert out.get("ok"), out.get("error")
    hand = 2 * 450 * 34.5 / 640  # to and fro, bending at the edge of the bead
    for row in out["welds"]["welds"]:
        edge = next(c for c in row["checks"] if c["crack"] == "at the edge of the weld")
        assert edge["stress_range_mpa"] == pytest.approx(hand, rel=0.12), row
        assert edge["fatigue_class_mpa"] == 36, row
        assert row["cycles"] <= edge["cycles"], row
    # The metal alone would last for good. The weld does not, and that is the answer.
    assert out["metal"]["regime"] == "infinite", out["metal"]
    assert out["regime"] == "finite" and out["governed_by"].startswith("weld"), out
    assert out["cycles"] == pytest.approx(out["welds"]["cycles"], abs=1), out
    saved = next(s for s in cb.call("sim_study_list", {"doc_id": doc})["studies"] if s["type"] == "fea_fatigue")
    assert saved["results"]["governed_by"] == out["governed_by"], saved["results"]


def test_shaking_a_welded_rib_loads_its_welds_as_the_same_push_does(tools):
    """From the CAD parts: far below its resonance, a mass of 2 kg shaken with 20 g pushes with 392 N."""
    doc = _drilled(tools, "shaken_rib_live", [(100, 70, 8, 4), (60, 8, 40, 28)], [])
    welds = [{"path": [[-30, y, 8], [30, y, 8]], "leg_mm": 5.5, "thickness_mm": 8} for y in (-4, 4)]
    asked = dict(fixtures=["bottom"], material="6061-T6", doc_id=doc,
                 masses=[{"face": _face_at(doc, 2, 48), "mass_g": 2000}])

    def solve(tool, **more):
        return _contact_result(tools, json.loads(tools[tool](**asked, **more)))

    glued = solve("run_fea_modal", n_modes=2, mesh_fineness=0.0, interfaces={"default": "bonded"})
    one = solve("run_fea_modal", n_modes=2, mesh_fineness=0.0, welds=welds[:1])
    assert glued["ok"] and one["ok"], one.get("error", glued)
    # On one side only the rib turns about its weld as on a hinge.
    assert one["freqs_hz"][0] < 0.95 * glued["freqs_hz"][0], (one["freqs_hz"], glued["freqs_hz"])
    hinge = [w for w in one["warnings"] if w.startswith("weld_hinge:")]
    assert hinge and "more than twice too high" in hinge[0], one["warnings"]  # these elements are larger than the bead

    out = solve("run_fea_frequency_response", welds=welds, excitation_dir=[0, 1, 0], base_accel_g=20.0, sweep_hz=[5, 6])
    assert out["ok"], out
    report = out["shaking"]["sine"]["welds"]
    # The fatigue study of that push, to and fro, finds the same crack with the same stress. The rib's own
    # weight adds less than 1 %.
    push = _contact_result(tools, json.loads(tools["run_fea_fatigue"](
        fixtures=["bottom"], loads=[{"face": _face_at(doc, 2, 48), "force": [0, 20 * 9.80665 * 2, 0]}],
        material={"name": "6061-T6", "E_mpa": 68900, "nu": 0.33, "yield_mpa": 276, "ultimate_mpa": 310, "endurance_mpa": 97},
        kf=1.0, doc_id=doc, contact={"mesh_size_mm": 4.0}, welds=welds)))
    assert push["ok"], push
    for row, pushed in zip(report["welds"], push["welds"]["welds"], strict=True):
        assert row["crack"]["where"] == "through the weld", row
        same = next(c for c in pushed["checks"] if c["crack"] == "through the weld")
        assert row["crack"]["stress_range_mpa"] == pytest.approx(same["stress_range_mpa"], rel=0.06), (row, same)
        assert row["crack"]["fatigue_class_mpa"] == same["fatigue_class_mpa"], (row, same)
        assert 0 < row["used"] < 1, row
    saved = [s for s in cb.call("sim_study_list", {"doc_id": doc})["studies"] if s["type"] == "fea_frequency_response"][-1]
    assert saved["welds"][0]["path"] and saved["results"]["shaking"]["sine"]["welds"]["welds"], saved


if __name__ == "__main__":
    raise SystemExit(pytest.main([__file__, "-q"]))

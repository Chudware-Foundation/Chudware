"""Strength studies use quadratic elements by default and hit beam and torsion theory.

A bar 90 mm long, held at one end, is bent or twisted at the other, as one piece and through a
contact: eight cases, each within 5 %. With linear elements they read stress 34 to 75 % too low, so
an explicit linear run must come back without a safety factor. Reference: beam theory, and Saint-Venant
torsion of a rectangle (0.208 and 0.312 are the handbook factors for 1:1 and 10:1).
"""
from __future__ import annotations

import inspect
import json
import math
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

import numpy as np
import pytest

_ROOT = str(Path(__file__).resolve().parents[2])
if _ROOT not in sys.path:
    sys.path.insert(0, _ROOT)

from services.mcp import cad_sim_tools as sim_tools  # noqa: E402
from services.mcp import core_bridge as cb  # noqa: E402
from services.mcp.cad_tools import register_cad_tools  # noqa: E402
from services.mcp.gsl_tools import register_gsl_tools  # noqa: E402
from services.mcp.test_fea_contact_live import _CaptureMCP, _contact_result, _stacked_boxes  # noqa: E402

pytestmark = pytest.mark.skipif(
    not cb.available(),
    reason="libchudware not staged; engine-backed MCP tools unavailable",
)

STEEL = {"name": "steel", "E_mpa": 200000.0, "nu": 0.3, "density_g_cm3": 7.85, "yield_mpa": 250.0}
SECTIONS = {"square": (10.0, 10.0, 500.0, 0.208), "strip": (20.0, 2.0, 10.0, 0.312)}


@pytest.fixture(scope="module")
def tools() -> dict:
    mcp = _CaptureMCP()
    register_cad_tools(mcp)
    register_gsl_tools(mcp)
    return mcp.tools


def _solve(tools, section, case, contact, vtu, **extra) -> dict:
    width, height, force, _ = SECTIONS[section]
    twist = case == "twist"

    def box(name, length, depth, tall, at, mode):
        return {"op": "add_feature", "feature": {
            "type": "box", "name": name, "mode": mode, "at": at,
            "params": {"length": length, "width": depth, "height": tall}}}

    pad = "new" if contact else "add"
    ops = [box("Bar", width, 90, height, [0, 0, 0], "new"),
           box("Head", 20, 10, 20, [0, 50, 0], "add"),
           box("Top", 10, 10, 5, [5 if twist else 0, 50, 12.5], pad)]
    loads = [{"face": "top", "force": [0, 0, -force]}]
    if twist:
        ops.append(box("Bottom", 10, 10, 5, [-5, 50, -12.5], pad))
        loads.append({"face": "bottom", "force": [0, 0, force]})
    doc = json.loads(tools["new_part"](name=f"{section} {case} {contact} {extra}"))["doc_id"]
    built = json.loads(tools["add_features"](doc_id=doc, ops=ops))
    assert built.get("ok"), built
    common = dict(fixtures=["front"], material=STEEL, doc_id=doc, vtu_path=str(vtu), **extra)
    out = json.loads(tools["run_fea_contact"](load=loads, **common) if contact
                     else tools["run_fea_static"](loads=loads, **common))
    out = _contact_result(tools, out)
    assert out.get("ok"), out
    return out


def _nodes(vtu: Path) -> tuple[np.ndarray, np.ndarray]:
    arrays = {(a.get("Name") or "Points"): np.array(a.text.split(), float)
              for a in ET.parse(vtu).iter("DataArray") if a.text and a.get("format") == "ascii"}
    points = next(v for k, v in arrays.items() if k.lower() == "points").reshape(-1, 3)
    return points, arrays["von_mises"]


@pytest.mark.parametrize("contact", [False, True], ids=["one piece", "contact"])
@pytest.mark.parametrize("case", ["bend", "twist"])
@pytest.mark.parametrize("section", list(SECTIONS))
def test_default_elements_match_theory(tools, tmp_path, section, case, contact):
    width, height, force, factor = SECTIONS[section]
    out = _solve(tools, section, case, contact, tmp_path / "r.vtu")
    assert "draft" not in out["summary"]
    assert out["summary"]["min_fos"] > 0
    points, stress = _nodes(tmp_path / "r.vtu")
    middle = np.abs(points[:, 1]) < 20
    if case == "bend":
        faces = middle & (np.abs(np.abs(points[:, 2]) - height / 2) < 1e-6)
        exact = 6 * force * (50 - points[faces, 1]) / (width * height**2)
        assert np.abs(stress[faces] / exact - 1).max() < 0.05
    else:
        exact = math.sqrt(3) * force * 10 / (factor * width * height**2)
        assert stress[middle].max() == pytest.approx(exact, rel=0.05)


# Peak over nominal stress for D/d = 20/14 and r = 1.5 mm, from benchmarks/simsuite/shoulder_reference.py.
@pytest.mark.parametrize("load,factor", [("tension", 2.035), ("bending", 1.753), ("torsion", 1.357)])
def test_default_elements_read_the_exact_peak_in_a_shaft_fillet(tools, load, factor):
    doc = json.loads(tools["new_part"](name=f"Shaft {load}"))["doc_id"]
    built = json.loads(tools["add_features"](doc_id=doc, ops=[
        {"op": "add_feature", "feature": {
            "type": "cylinder", "name": "Big", "centered": False, "at": [0, 0, 0],
            "params": {"radius": 10, "height": 30}}},
        {"op": "add_feature", "feature": {
            "type": "cylinder", "name": "Small", "centered": False, "at": [0, 0, 30],
            "params": {"radius": 7, "height": 30}}},
        {"op": "add_feature", "feature": {
            "type": "fillet", "name": "Root", "params": {"radius": 1.5},
            "refs": {"edges": [{"of": "edge", "near": [7, 0, 30]}]}}}]))
    assert built.get("ok"), built
    push, nominal = {
        "tension": ({"force": [0, 0, 10000]}, 10000 * 4 / (math.pi * 14**2)),
        "bending": ({"moment": [0, 50000, 0]}, 50000 * 32 / (math.pi * 14**3)),
        "torsion": ({"moment": [0, 0, 50000]}, 50000 * 16 / (math.pi * 14**3))}[load]
    out = _contact_result(tools, json.loads(tools["run_fea_static"](
        fixtures=["bottom"], loads=[{"face": "top", **push}], doc_id=doc, material=STEEL)))
    assert out.get("ok"), out
    peak = (out["summary"]["max_von_mises_mpa"] / math.sqrt(3) if load == "torsion"
            else out["summary"]["max_principal_mpa"])
    assert peak == pytest.approx(factor * nominal, rel=0.04)


def test_a_contact_too_small_for_the_mesh_says_how_far_its_pressure_is_off(tools):
    """Domes of radius 100 mm on a block, against Hertz. The peak found depends on where the few elements lie, so five."""
    modulus = 200000 / (2 * (1 - 0.3**2))
    missing, said = [], []
    for radius in (0.6, 0.8, 1.0, 1.2, 1.5):  # of the contact
        force = 4 * modulus * radius**3 / (3 * 100)
        doc = json.loads(tools["new_part"](name=f"Dome {radius}"))["doc_id"]
        built = json.loads(tools["add_features"](doc_id=doc, ops=[
            {"op": "add_feature", "feature": {
                "type": "sphere", "name": "Ball", "at": [0, 0, 110], "params": {"radius": 100}}},
            {"op": "add_feature", "feature": {
                "type": "cylinder", "name": "Trim", "merge": False, "centered": False,
                "at": [0, 0, 9], "params": {"radius": 10, "height": 11}}},
            {"op": "add_feature", "feature": {
                "type": "boolean", "name": "Dome", "params": {"op": "common", "a": "$0", "b": "$1"}}},
            {"op": "add_feature", "feature": {
                "type": "cylinder", "name": "Block", "merge": False, "centered": False,
                "at": [0, 0, 0], "params": {"radius": 10, "height": 10}}}]))
        assert built.get("ok"), built
        out = _contact_result(tools, json.loads(tools["run_fea_contact"](
            fixtures=["bottom"], load=[{"face": "top", "force": [0, 0, -force]}], doc_id=doc,
            material={"E_mpa": 200000, "nu": 0.3, "yield_mpa": 5000}, max_gap_mm=0.1)))
        assert out.get("ok"), out
        pair = out["contact"]["pairs"][0]
        missing.append(1 - pair["max_contact_pressure_mpa"] * 2 * math.pi * radius**2 / (3 * force))
        said.append(pair["peak_pressure_loss"])
        assert said[-1] == pytest.approx(missing[-1], abs=0.3)
        warning = [w for w in out["warnings"] if w.startswith("contact_pressure_coarse:")]
        assert len(warning) == 1 and "body 1 and body 2" in warning[0], out["warnings"]
    assert np.mean(missing) > 0.2, "the default mesh now resolves these contacts: use smaller ones here"
    assert np.mean(said) == pytest.approx(np.mean(missing), abs=0.1)


def test_linear_elements_give_no_safety_factor(tools, tmp_path):
    out = _solve(tools, "square", "bend", True, tmp_path / "r.vtu", mesh_order=1)
    assert "not for a safety factor" in out["summary"]["draft"]
    assert "min_fos" not in json.dumps(out["summary"])
    assert "factor_of_safety" not in json.dumps(out)
    assert "not for a safety factor" in tools["describe_results"](doc_id=out["doc_id"])


def test_no_study_defaults_to_linear_elements(tools):
    asked = [name for name in tools if name.startswith("run_fea_")
             and "mesh_order" in inspect.signature(tools[name]).parameters]
    assert "run_fea_contact" in asked
    for name in asked:
        assert inspect.signature(tools[name]).parameters["mesh_order"].default == 2, name


def test_every_study_asks_the_solver_for_quadratic_elements(tools, monkeypatch):
    """The studies the tools build, caught before they are solved."""
    doc = json.loads(tools["new_part"](name="order asked"))["doc_id"]
    built = json.loads(tools["add_features"](doc_id=doc, ops=[{"op": "add_feature", "feature": {
        "type": "box", "params": {"length": 20, "width": 20, "height": 20}}}]))
    assert built.get("ok"), built
    pair = _stacked_boxes(tools, "order asked in contact")
    asked = {}
    call = cb.call

    def catch_call(method, params=None, *args, **kwargs):
        if method.startswith("sim_run_"):
            asked[current] = params["study"].get("mesh_order")
            return {"ok": False, "error": "not solved here"}
        return call(method, params, *args, **kwargs)

    def catch_job(kind, stage, payload, *args, **kwargs):
        asked[current] = payload.get("params", payload)["study"].get("mesh_order")
        return {"ok": False, "error": "not solved here"}

    monkeypatch.setattr(cb, "call", catch_call)
    monkeypatch.setattr(sim_tools, "_run_solve", catch_job)
    push = [{"face": "top", "force": [0, 0, -100.0]}]
    steel = {**STEEL, "ultimate_mpa": 400.0, "endurance_mpa": 200.0}
    studies = {
        "run_fea_static": {"fixtures": ["bottom"], "loads": push, "material": steel},
        "run_fea_adaptive": {"fixtures": ["bottom"], "loads": push, "material": steel},
        "run_fea_fatigue": {"fixtures": ["bottom"], "loads": push, "material": steel, "kf": 1.0},
        "run_fea_buckling": {"fixtures": ["bottom"], "load": push, "material": steel},
        "run_fea_contact": {"fixtures": ["bottom"], "load": push, "material": steel},
        "run_fea_modal": {"fixtures": ["bottom"], "material": steel},
        "run_fea_frequency_response": {"fixtures": ["bottom"], "material": steel},
        "run_fea_thermal": {"hot_faces": [{"face": "top", "temperature": 80.0}],
                            "cold_faces": [{"face": "bottom", "temperature": 20.0}],
                            "material": steel, "conductivity_w_mk": 50.0},
    }
    for current, arguments in studies.items():
        part = pair if current == "run_fea_contact" else doc
        reply = tools[current](doc_id=part, **arguments)
        assert asked.get(current) == 2, (current, asked, reply)

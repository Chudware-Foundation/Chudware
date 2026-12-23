"""CAD geometry, tool dispatch and field export for the 3D composite solver."""
import asyncio
import json
import math
from types import SimpleNamespace

import numpy as np
import pytest

from services.mcp import cad_sim_tools, core_bridge as cb, print_tools


def invoke(**kwargs):
    from services.mcp import server

    _, result = asyncio.run(server.mcp.call_tool("run_fea_composite", kwargs))
    return json.loads(result["result"])


def test_skin_welds_seams_and_checks_selection(monkeypatch):
    mesh = SimpleNamespace(
        faces=[SimpleNamespace(sid="a", body=0), SimpleNamespace(sid="b", body=0)],
        tri_face=np.array([0, 1]), triangles=np.array([[0, 1, 2], [3, 4, 5]]),
        vertices=np.array([[0, 0, 0], [1, 0, 0], [1, 1, 0],
                           [0, 0, 1e-12], [1, 1, 0], [0, 1, 0]]))
    monkeypatch.setattr(print_tools, "load_doc", lambda doc: (mesh, None, None))
    skin = cad_sim_tools._composite_skin("d", ["a", "b"], 1, True, 2)
    assert len(skin["points_mm"]) == 4
    assert skin["triangles"][0][0] == skin["triangles"][1][0]
    assert skin["inward"] and skin["refinements"] == 1 and skin["layers_per_ply"] == 2
    for selection in ([], ["a", "a"], ["c"]):
        with pytest.raises(ValueError, match="SIDs"):
            cad_sim_tools._composite_skin("d", selection, 0, False)
    mesh.faces[1].body = 1
    with pytest.raises(ValueError, match="single body"):
        cad_sim_tools._composite_skin("d", ["a", "b"], 0, False)


def test_geometry_options_are_exclusive(tmp_path):
    args = dict(plies=[], constraints=[], reference=[1, 0, 0], mesh={})
    for option in (dict(doc_id="d"), dict(mesh_size_mm=2.), dict(inward=True),
                   dict(layers_per_ply=2), dict(vtu_path=str(tmp_path / "invalid.txt"))):
        assert invoke(**args, **option).get("error")
    assert not (tmp_path / "invalid.txt").exists()


@pytest.mark.skipif(not cb.available(), reason="Requires native CAD engine")
def test_cylinder_cad_skin_and_volume(tmp_path):
    """The curved face is a tool surface. The full solid is a separate mesh route."""
    import pyvista as pv

    doc = cb.call("doc_new", {"kind": "part", "name": "composite-cylinder"})["doc_id"]
    try:
        cb.call("doc_apply_ops", {"doc_id": doc, "ops": [{"op": "add_feature", "feature": {
            "type": "cylinder", "params": {"radius": 10., "height": 20.}}}]})
        faces = cb.call("doc_query", {"doc_id": doc, "query": {"of": "face", "surf": "curved"}})["matches"]
        common = dict(doc_id=doc, reference=[0, 0, 1], constraints=[
            {"box_mm": [[-12, -12, -10.01], [12, 12, -9.99]], "displacement_mm": [0, 0, 0]}],
            loads=[{"box_mm": [[-12, -12, 9.99], [12, 12, 10.01]], "force_n": [0, 0, 100]}])
        skin = dict(skin_faces=[faces[0]["sid"]], refinements=2, plies=[
            dict(material="ud_carbon_epoxy_55", angle_deg=0, thickness_mm=.5),
            dict(material="ud_eglass_epoxy_55", angle_deg=90, thickness_mm=.5)],
            interfaces=[dict(plies=[1, 2], source="synthetic test", K_n_mm3=10000, normal_mpa=20,
                             shear_mpa=30, GI_n_mm=.2, GII_n_mm=.5, eta=1.5)])
        path = tmp_path / "tube.vtu"
        r = invoke(**common, **skin, load_factors=[.25, .5, .75, 1], vtu_path=str(path))
        assert r["ok"], r
        assert "elements" not in r
        assert r["reactions"][0][2] == pytest.approx(-100)
        assert r["mass_g"] == pytest.approx(math.pi * 20 * (10.25 * 1.6 + 10.75 * 2) / 1000, rel=.02)
        grid = pv.read(path)
        tets = grid.cell_data["ply"] != 0
        assert tets.sum() == r["mesh_quality"]["tet4"]
        assert (~tets).sum() == 6 * r["mesh_quality"]["interface_triangles"]
        assert np.isfinite(grid.cell_data["stress_mpa"][tets]).all()
        assert np.isfinite(grid.cell_data["interface_damage"][~tets]).all()
        assert np.isfinite(grid.point_data["displacement_mm"]).all()
        solid = invoke(**common, mesh_size_mm=3., plies=[
            dict(material="ud_carbon_epoxy_55", angle_deg=0, normal=[1, 0, 0])])
        assert solid["ok"], solid
        assert solid["mesh_quality"]["interface_triangles"] == 0
        assert solid["reactions"][0][2] == pytest.approx(-100)
    finally:
        cb.call("doc_close", {"doc_id": doc})


def test_solve_runs_as_a_durable_job_inside_the_harness_ceiling(monkeypatch):
    """The solve must hand off before the outer tool ceiling and stay cancellable."""
    from services.agent.tool_guidance import sim as sim_guidance
    from services.mcp import cad_common

    seen = {}

    def durable(kind, stage, payload, meta=None, budget_s=cad_common._SYNC_SOLVE_BUDGET_S):
        seen.update(kind=kind, stage=stage, payload=payload, meta=meta, budget_s=budget_s)
        return {"ok": True, "job_id": "sim-test", "status": "running"}

    monkeypatch.setattr(cad_sim_tools, "solve_durable_or_handoff", durable)
    mesh = {"points_mm": [[0, 0, 0]], "tets": [], "ply_ids": []}
    r = invoke(plies=[{"material": "ud_carbon_epoxy_55", "angle_deg": 0, "normal": [0, 0, 1]}],
               reference=[1, 0, 0], constraints=[], mesh=mesh)
    assert r["job_id"] == "sim-test"
    assert seen["kind"] == "fea_composite" and seen["stage"] == "core_rpc"
    assert seen["payload"]["method"] == "sim_run_composite"
    assert seen["payload"]["params"]["study"]["mesh"] == mesh
    assert seen["meta"]["geometry"] == {"kind": "inline"}
    assert seen["budget_s"] < sim_guidance.ENTRIES["run_fea_composite"]["timeout_s"]


def test_job_payload_validation():
    from services.sim import jobs

    study = {"study": {"mesh": {"points_mm": []}}}
    for payload, match in (
            ({"method": "sim_run_composite", "params": study, "open_step": "x.step"}, "open_step"),
            ({"method": "sim_run_composite", "params": {**study, "doc_id": "d"}}, "only study"),
            ({"method": "sim_run_composite", "params": {"study": {}}}, "inline mesh")):
        with pytest.raises(ValueError, match=match):
            jobs._validate_core_rpc_payload(payload)


def test_collect_keeps_solver_refusals_and_stamps_geometry(tmp_path):
    raw = {"ok": True, "provenance": {"solver": "chudware/fea_composite"}, "summary": {}}
    st = {"job_id": "sim-1", "meta": {"geometry": {"kind": "inline"}}}
    out = cad_sim_tools._collect_job_composite(st, raw)
    assert out["provenance"] == {"solver": "chudware/fea_composite", "geometry": {"kind": "inline"}}
    refusal = {"ok": False, "code": "nonconvergence", "failed_factor": .5, "history": [{"factor": .25}],
               "error": "Damage iteration did not converge."}
    out = cad_sim_tools._collect_unfinished_composite({**st, "state": "failed"}, refusal)
    assert out["code"] == "nonconvergence" and out["history"] == refusal["history"]
    assert out["job_id"] == "sim-1" and out["state"] == "failed" and out["ok"] is False
    killed = cad_sim_tools._collect_unfinished_composite({**st, "state": "cancelled"}, None)
    assert killed["ok"] is False and killed["state"] == "cancelled"

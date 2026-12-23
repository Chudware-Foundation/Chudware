"""Internal turbulent flow through OpenFOAM: geometry, case setup, routing and one real solve."""
import math
import re
import struct

import numpy as np
import pytest

from services.sim import foam_pipe as fp
from services.sim.foam_runner import get_runner


def _ring(centre, along, radius, n=48):
    """Counter-clockwise about ``along`` (a direction in the x-y plane)."""
    side = np.array([-along[1], along[0], 0.0])
    a = 2 * np.pi * np.arange(n) / n
    return centre + radius * (np.outer(np.cos(a), side) + np.outer(np.sin(a), [0, 0, 1.0]))


def _tube(sections):
    """Closed outward shell through (centre, direction, radius) sections."""
    rings = [_ring(np.array(c, float), np.array(d, float), r) for c, d, r in sections]
    n = len(rings[0])
    tris = []
    for a, b in zip(rings, rings[1:]):
        for i in range(n):
            j = (i + 1) % n
            tris += [(a[i], a[j], b[j]), (a[i], b[j], b[i])]
    first, last = np.array(sections[0][0], float), np.array(sections[-1][0], float)
    for i in range(n):
        j = (i + 1) % n
        tris += [(first, rings[0][j], rings[0][i]), (last, rings[-1][i], rings[-1][j])]
    return np.array(tris, np.float32)


def _save(path, tris):
    with open(path, "wb") as out:
        out.write(b" " * 80 + struct.pack("<I", len(tris)))
        for t in tris:
            out.write(struct.pack("<12fH", 0, 0, 0, *t.reshape(-1), 0))
    return str(path)


def _straight(path, length=20.0, r1=5.0, r2=5.0):
    x = (1.0, 0.0, 0.0)
    half = length / 2
    sections = [((0, 0, 0), x, r1), ((half, 0, 0), x, r1)]
    if r2 != r1:
        sections.append(((half, 0, 0), x, r2))
    return _save(path, _tube(sections + [((length, 0, 0), x, r2)]))


def _bend(path, radius=15.0, leg=10.0):
    sections = [((0, 0, 0), (1.0, 0.0, 0.0), 5.0)]
    for a in np.linspace(0, math.pi / 2, 17):
        sections.append(((leg + radius * math.sin(a), radius * (1 - math.cos(a)), 0),
                         (math.cos(a), math.sin(a), 0.0), 5.0))
    sections.append(((leg + radius, radius + leg, 0), (0.0, 1.0, 0.0), 5.0))
    return _save(path, _tube(sections))


IN = {"point": [0, 0, 0], "normal": [1, 0, 0]}
BEND_OUT = {"point": [25, 25, 0], "normal": [0, 1, 0]}


def _ends(mesh, out):
    return (fp.find_end(mesh, IN["point"], IN["normal"], "inlet"),
            fp.find_end(mesh, out["point"], out["normal"], "outlet"))


def test_caps_give_the_outward_side_whatever_normal_was_passed(tmp_path):
    mesh = fp.load_bore(_bend(tmp_path / "b.stl"))
    ends = _ends(mesh, BEND_OUT)
    assert ends[0].outward == pytest.approx([-1, 0, 0], abs=1e-6)
    assert ends[1].outward == pytest.approx([0, 1, 0], abs=1e-6)
    assert ends[0].diameter == pytest.approx(10 * math.cos(math.pi / 48), rel=1e-4)


def test_a_plane_off_the_end_cap_is_refused(tmp_path):
    mesh = fp.load_bore(_bend(tmp_path / "b.stl"))
    with pytest.raises(ValueError, match="no flat end cap"):
        fp.find_end(mesh, [5, 0, 0], [1, 0, 0], "inlet")


def test_zero_area_triangles_do_not_count_as_holes(tmp_path):
    x = (1.0, 0.0, 0.0)
    path = _save(tmp_path / "s.stl", _tube([((c, 0, 0), x, 5.0) for c in (0, 10, 10, 20)]))
    assert fp.load_bore(path).volume == pytest.approx(20 * _ring_area(5.0), rel=1e-5)


def _ring_area(radius, n=48):
    return n / 2 * radius ** 2 * math.sin(2 * math.pi / n)


def test_lengthened_bore_is_closed_and_adds_exactly_the_legs(tmp_path):
    import trimesh

    mesh = fp.load_bore(_bend(tmp_path / "b.stl"))
    ends = _ends(mesh, BEND_OUT)
    parts = fp.extended_surfaces(mesh, ends, (60.0, 150.0))
    tris = np.concatenate(list(parts.values()))
    whole = trimesh.Trimesh(tris.reshape(-1, 3), np.arange(len(tris) * 3).reshape(-1, 3))
    whole.merge_vertices(digits_vertex=5)
    assert whole.is_watertight and whole.is_winding_consistent
    assert whole.volume == pytest.approx(mesh.volume + 210.0 * ends[0].area, rel=1e-5)


def test_each_side_of_an_area_change_gets_layers_for_its_own_flow(tmp_path):
    # One thickness for both ends of a 1:2 step filled the narrow pipe, and its layers fell away.
    mesh = fp.load_bore(_straight(tmp_path / "s.stl", r2=10.0))
    ends = _ends(mesh, {"point": [20, 0, 0], "normal": [-1, 0, 0]})
    parts = fp.extended_surfaces(mesh, ends, (60.0, 120.0))
    radius = {k: np.linalg.norm(parts[k].mean(axis=1)[:, 1:], axis=1) for k in ("wall", "wallOut")}
    assert radius["wall"].max() < 5.01 and radius["wallOut"].min() > 5.01
    assert set(fp.extended_surfaces(mesh, (ends[0], ends[0]), (1, 1))) == {"inlet", "outlet", "wall"}

    info = fp.build_case(str(tmp_path / "c"), mesh, ends, 1e5, 20)
    text = (tmp_path / "c" / "system" / "snappyHexMeshDict").read_text()
    grown = re.findall(r"(wall\w*) \{ nSurfaceLayers (\d+); firstLayerThickness (\S+);", text)
    assert [g[0] for g in grown] == ["wall", "wallOut"]
    for (_, n, first), u, d in zip(grown, (1.0, 0.25), (1.0, 2.0)):
        y_plus = float(first) / 2 * u * math.sqrt(fp.colebrook(1e5 * u * d) / 8) * 1e5
        assert 40.0 <= y_plus <= 60.0
        assert float(first) * sum(1.25 ** k for k in range(int(n))) < 0.3 * d
    assert info.y_plus > 50.0


def test_first_cell_stays_out_of_the_buffer_layer():
    # Friction reads 4 to 16 % high with the first cell at y+ 5 to 15.
    for re_, rough in ((3e4, 0.0), (1e5, 0.0), (9e5, 0.0), (1e7, 0.0), (1e5, 1e-3), (1e6, 1e-3)):
        y_plus, first, _ = fp.wall_layers(re_, 0.05, rough)
        assert first / 2 * math.sqrt(fp.colebrook(re_, rough) / 8) * re_ == pytest.approx(y_plus)
        assert 40.0 <= y_plus <= 60.0


def test_a_wall_too_rough_for_any_wall_treatment_is_refused():
    with pytest.raises(ValueError, match="too rough"):
        fp.wall_layers(1e6, 0.05, 0.2)
    with pytest.raises(ValueError, match="Re too low"):
        fp.wall_layers(1e4, 0.05, 0.0)


def test_wall_faces_off_the_regime_are_counted_over_all_processes(tmp_path):
    for i, values in enumerate(("2\n(\n0.5\n9\n)\n", "2(40 50)")):
        d = tmp_path / f"processor{i}" / "600"
        d.mkdir(parents=True)
        (d / "yPlus").write_text(
            "boundaryField\n{\n    outlet\n    {\n        type calculated;\n        value uniform 0;\n"
            "    }\n    wall\n    {\n        type            calculated;\n        value           "
            f"nonuniform List<scalar> \n{values};\n    }}\n}}\n".replace("wall", "wallOut" * i or "wall"))
    y = fp.read_y_plus(str(tmp_path))
    assert sorted(y) == [0.5, 9.0, 40.0, 50.0]
    shear = 0.5 ** 2 + 9 ** 2
    assert fp.off_regime_pct(y) == pytest.approx(100 * shear / (shear + 40 ** 2 + 50 ** 2))
    assert fp.off_regime_pct(np.zeros(0)) == 100.0     # unknown is not fine


def test_a_mesh_with_inverted_cells_is_refused_before_the_solve():
    class Runner:
        def __init__(self, line):
            self.line = line

        def run(self, case, app, on_line):
            on_line(self.line)

    fp.refuse_broken_mesh(Runner("    Mesh OK."), "")
    with pytest.raises(fp.FoamError, match="negative cell volume"):
        fp.refuse_broken_mesh(Runner(" ***Zero or negative cell volume detected.  Minimum"), "")


def test_roughness_shifts_the_log_law_as_colebrook_does():
    # Fully rough: Colebrook's shift 1 + 0.3 ks+ against 1 + 0.5 ks+ of Nikuradse's grains.
    assert fp.sand_grain(1000.0) == pytest.approx(600.0, rel=1e-6)
    # ks/D 0.001 at Re 1e6, Moody chart 0.0199.
    assert fp.colebrook(1e6, 1e-3) == pytest.approx(0.0199, abs=1e-4)


def test_loss_keeps_the_kinetic_change_and_removes_the_legs():
    # Synthetic pressures of a 1:2 expansion with loss 0.3 (units rho U^2) between the ends.
    info = fp.PipeCase(1e5, 10.0, 20, 43.0, (6.0, 30.0), 4.0, 2.0,
                       {**{f"in{i}": float(i) for i in range(1, 6)},
                        **{f"out{i}": 30.0 * s for i, s in enumerate(fp.OUT_STATIONS, 1)}})
    g1 = fp.colebrook(1e5) / 2
    g2 = fp.colebrook(5e4) / 2 / 16 / 2
    p = {n: (g2 * 30 + 0.3 + g1 * (6 - s)) if n.startswith("in") else g2 * s
         for n, s in info.stations.items()}
    out = fp.loss_from_stations(info, p.__getitem__)
    assert out["dp"] == pytest.approx(0.3, rel=1e-6)
    assert out["outlet_recovery_left"] == pytest.approx(0.0, abs=1e-9)


def test_recovery_still_under_way_at_the_end_of_the_leg_is_reported():
    info = fp.PipeCase(1e5, 10.0, 20, 43.0, (6.0, 15.0), 1.0, 1.0,
                       {**{f"in{i}": float(i) for i in range(1, 6)},
                        **{f"out{i}": 15.0 * s for i, s in enumerate(fp.OUT_STATIONS, 1)}})
    g = fp.colebrook(1e5) / 2
    p = {n: (1.17 * g * 15 + 0.1 + g * (6 - s)) if n.startswith("in") else 1.17 * g * s
         for n, s in info.stations.items()}
    out = fp.loss_from_stations(info, p.__getitem__)
    # Friction above the developed level belongs to the fitting, and more of it lies beyond.
    over = 1.17 - fp.OUTLET_FRICTION
    assert out["dp"] == pytest.approx(0.1 + over * g * 15, rel=1e-6)
    assert out["outlet_recovery_left"] == pytest.approx(10.0 * over * g, rel=1e-6)


def test_a_straight_bore_loses_its_friction_whatever_the_outlet_leg_does():
    info = fp.PipeCase(1e5, 10.0, 20, 43.0, (6.0, 60.0), 1.0, 1.0,
                       {**{f"in{i}": float(i) for i in range(1, 6)},
                        **{f"out{i}": 60.0 * s for i, s in enumerate(fp.OUT_STATIONS, 1)}}, 2.0)
    g = fp.colebrook(1e5) / 2
    p = {n: (0.99 * g * 60 + g * (8 - s)) if n.startswith("in") else 0.99 * g * s
         for n, s in info.stations.items()}
    assert fp.loss_from_stations(info, p.__getitem__)["dp"] == pytest.approx(2.0 * g, rel=1e-6)


def test_rounds_are_read_in_the_order_they_were_solved(tmp_path):
    for start in (0, 600, 1200, 1800, 2400):
        folder = tmp_path / "postProcessing" / "in1" / str(start)
        folder.mkdir(parents=True)
        (folder / "surfaceFieldValue.dat").write_text(
            "# Time p\n" + "".join(f"{start + i} {i}\n" for i in (10, 600)))
    rows = fp.read_station(str(tmp_path), "in1")
    assert list(rows[:, 0]) == [10, 600, 610, 1200, 1210, 1800, 1810, 2400, 2410, 3000]


def test_stations_sit_at_the_centres_of_the_long_outlet_cells(tmp_path):
    mesh = fp.load_bore(_straight(tmp_path / "s.stl"))
    info = fp.build_case(str(tmp_path / "c"), mesh,
                         _ends(mesh, {"point": [20, 0, 0], "normal": [1, 0, 0]}), 1e5, 14)
    text = (tmp_path / "c" / "system" / "extrudeMeshDict").read_text()
    layers = int(text.split("nLayers ")[1].split(";")[0])
    edges = np.concatenate([[0.0], np.cumsum(fp.LEG_GROWTH ** np.arange(layers))])
    edges = 54.0 * (1.0 - edges / edges[-1])                     # distances from the outlet
    centres = 0.5 * (edges[1:] + edges[:-1])
    for i in range(1, 9):
        assert np.abs(centres - info.stations[f"out{i}"]).min() < 1e-6
    assert info.straight == pytest.approx(2.0, rel=5e-3)      # a polygon is a little narrower


def test_laminar_and_transitional_flow_is_refused(tmp_path):
    with pytest.raises(ValueError, match="not fully turbulent"):
        fp.run_openfoam_pipe(_straight(tmp_path / "s.stl"), IN, {"point": [20, 0, 0],
                             "normal": [1, 0, 0]}, 1000.0, 1e-3, mean_velocity_ms=0.3)
    with pytest.raises(ValueError, match="outside the tested range"):
        fp.run_openfoam_pipe(_straight(tmp_path / "s.stl"), IN, {"point": [20, 0, 0],
                             "normal": [1, 0, 0]}, 1000.0, 1e-3, mean_velocity_ms=1.0)


def _native(calls, **over):
    def native(params):
        calls.append(params)
        if not params.get("survey") and over.get("reynolds", 1e5) > 2300 and \
                over.get("bends_detected", True):
            return {"ok": False, "reason": "openfoam_required", "hint": "use the handbook K"}
        return {"ok": True, "dp_pa": 1.0, "total_loss_pa": 1.0, "reynolds": 1e5,
                "bends_detected": True, "mean_velocity_ms": 10.0, "caveats": [], "warnings": [],
                "fluid": {"density_kgm3": 1000.0, "viscosity_pas": 1e-3},
                "accuracy": {"rating": "not_converged"}, "path_length_mm": 43.6,
                "pressure_profile": [1], "one_d_estimate_pa": 50.0, "inlet_area_mm2": 78.0,
                "outlet_area_mm2": 20.0, "section_area_mm2": {"min": 20.0, "max": 79.0}, **over}
    return native


def test_turbulent_fitting_goes_to_openfoam_and_keeps_the_one_d_comparison(monkeypatch):
    monkeypatch.setattr("services.sim.foam_runner.get_runner", lambda: object())
    monkeypatch.setattr(fp, "run_openfoam_pipe", lambda *a, **k: {
        "dp_pa": 60.0, "total_loss_pa": 55.0, "accuracy": {"rating": "verified"}})
    calls = []
    out = fp.solve_bore(_native(calls), {"inlet": IN, "outlet": BEND_OUT}, lambda e: None,
                        required=False)
    assert out["dp_pa"] == 60.0 and out["accuracy"]["rating"] == "verified"
    assert out["cfd_over_one_d"] == pytest.approx(1.1) and out["path_length_mm"] == 43.6
    assert "pressure_profile" not in out      # it belonged to the unsolved survey
    assert len(calls) == 1 and calls[0]["survey"]


@pytest.mark.parametrize("over", [{"bends_detected": False}, {"reynolds": 900.0}])
def test_flows_the_built_in_solver_is_right_for_stay_there(monkeypatch, over):
    monkeypatch.setattr("services.sim.foam_runner.get_runner",
                        lambda: pytest.fail("OpenFOAM is not needed"))
    calls = []
    out = fp.solve_bore(_native(calls, **over), {"inlet": IN, "outlet": BEND_OUT},
                        lambda e: None, required=False)
    assert out["dp_pa"] == 1.0 and "survey" not in calls[-1]


@pytest.mark.parametrize("section", [{"min": 9.0, "max": 79.0}, {"min": 20.0, "max": 120.0}])
def test_an_orifice_or_chamber_is_not_offered_as_a_checked_loss(monkeypatch, section):
    monkeypatch.setattr("services.sim.foam_runner.get_runner", lambda: object())
    monkeypatch.setattr(fp, "run_openfoam_pipe", lambda *a, **k: pytest.fail("not checked"))
    args = (_native([], section_area_mm2=section), {"inlet": IN, "outlet": BEND_OUT}, lambda e: None)
    out = fp.solve_bore(*args, required=False)
    assert not out["ok"] and "no such loss has been checked" in out["hint"]
    assert out["one_d_estimate_pa"] == 50.0 and "dp_pa" not in out
    assert not fp.solve_bore(*args, required=True)["ok"]


def test_without_openfoam_a_turbulent_fitting_gets_no_loss(monkeypatch):
    monkeypatch.setattr("services.sim.foam_runner.get_runner", lambda: None)
    args = ({"inlet": IN, "outlet": BEND_OUT}, lambda e: None)
    out = fp.solve_bore(_native([]), *args, required=False)
    assert out["reason"] == "openfoam_required" and "handbook" in out["hint"]

    def missing(*a, **k):
        raise RuntimeError("OpenFOAM is not available")
    monkeypatch.setattr(fp, "run_openfoam_pipe", missing)
    out = fp.solve_bore(_native([]), *args, required=True)
    assert not out["ok"] and "not available" in out["hint"]


@pytest.mark.skipif(get_runner() is None, reason="OpenFOAM is not installed")
def test_meshed_bend_keeps_every_boundary_and_its_wall_layers(tmp_path):
    mesh = fp.load_bore(_bend(tmp_path / "b.stl"))
    case = str(tmp_path / "case")
    info = fp.build_case(case, mesh, _ends(mesh, BEND_OUT), 1e5, fp.CELLS["coarse"], inlet_leg=5.0,
                         outlet_leg=60.0, outlet_meshed=2.0)
    log = []
    runner = get_runner()
    for app, args in (("blockMesh", []), ("surfaceFeatureExtract", []),
                      ("snappyHexMesh", ["-overwrite"])):
        runner.run(case, app, args, on_line=log.append)
    short = fp.recycle_inlet(case)
    runner.run(case, "extrudeMesh")
    assert fp.recycle_inlet(case) > short > 5000
    boundary = (tmp_path / "case" / "constant" / "polyMesh" / "boundary").read_text()
    assert set(re.findall(r"^\s{4}(\w+)\s*$", boundary, re.M)) == {"inlet", "outlet", "wall"}
    # Each outlet station sits in the middle of a layer of the mesh itself.
    text = (tmp_path / "case" / "constant" / "polyMesh" / "points").read_text()
    points = np.array(re.findall(r"\((\S+) (\S+) (\S+)\)", text), float)
    along = fp._frame(_ends(mesh, BEND_OUT)) @ _ends(mesh, BEND_OUT)[1].outward
    depth = np.round((points @ along).max() - points @ along, 5)
    edges, count = np.unique(depth, return_counts=True)
    edges = edges[(count > 50) & (edges < 57.9)]
    centres = 0.5 * (edges[1:] + edges[:-1])
    for i in range(1, 9):
        assert np.abs(centres - info.stations[f"out{i}"]).min() < 1e-3
    # The swept leg keeps the pipe's section to its end.
    runner.run(case, "checkMesh", on_line=log.append)
    volume = next(float(m.group(1)) for m in (re.search(r"Total volume = ([\d.eE+-]+)\.", ln)
                                              for ln in log) if m)
    d = info.scale_mm
    expected = mesh.volume / d ** 3 + 65.0 * _ends(mesh, BEND_OUT)[0].area / d ** 2
    assert volume == pytest.approx(expected, rel=0.015)
    rows = [m for m in (re.match(r"wall\s+\d+\s+(\d+)\s+(\S+)\s", ln) for ln in log) if m]
    assert float(rows[-1].group(2)) > 0.95 * int(rows[-1].group(1))


def test_only_the_measured_shapes_count_as_checked(tmp_path):
    def shape(path, out):
        mesh = fp.load_bore(path)
        return fp.checked_shape(mesh, _ends(mesh, out))

    for radius, name in ((10.0, None), (15.0, "bend 1.5"), (30.0, "bend 3"), (50.0, None)):
        out = {"point": [10 + radius, 10 + radius, 0], "normal": [0, 1, 0]}
        assert shape(_bend(tmp_path / "b.stl", radius), out) == name, radius
    out = {"point": [20, 0, 0], "normal": [1, 0, 0]}
    for r1, r2, name in ((5.0, 5.0, "straight"), (5.0, 10.0, "expansion"), (5.0, 7.5, None),
                         (5.0, 15.0, None), (10.0, 5.0, "contraction"), (7.5, 5.0, None)):
        assert shape(_straight(tmp_path / "s.stl", r1=r1, r2=r2), out) == name, (r1, r2)
    x = (1.0, 0.0, 0.0)
    cone = _tube([((0, 0, 0), x, 5.0), ((7, 0, 0), x, 5.0), ((13, 0, 0), x, 10.0),
                  ((20, 0, 0), x, 10.0)])
    assert shape(_save(tmp_path / "c.stl", cone), out) is None


def test_a_steady_wobble_is_settled_and_a_slow_trend_is_not():
    step = np.arange(60.0)
    wobble = 0.145 * (1.0 + 0.003 * np.sin(2.0 * math.pi * step / 6.5))    # seen on a real bend
    drift, swing = fp.settling(wobble, 15)
    assert drift < 0.2 * fp.SETTLED and 0.005 < swing < fp.MAX_SWING
    slow = wobble * (1.0 + 0.01 * step / 59.0)                             # 1 % over the round
    assert fp.settling(slow, 15)[0] > fp.SETTLED
    assert fp.settling(wobble[:40], 15) == (math.inf, math.inf)            # stopped early
    assert fp.settling(0.145 * (1.0 + 0.03 * np.sin(step)), 15)[1] > fp.MAX_SWING


class _Sound:
    def require_sound(self):
        pass

    def version(self):
        return "test"


@pytest.mark.parametrize("kind,off_pct", [("bend", 2.0), ("expansion", 2.0), ("straight", 2.0),
                                          ("straight", 40.0), ("tight bend", 2.0)])
def test_a_fitting_loss_says_which_way_it_is_off_and_by_how_much(tmp_path, monkeypatch, kind,
                                                                 off_pct):
    monkeypatch.setattr("services.sim.openfoam._require_runner", _Sound)
    monkeypatch.setattr(fp, "solve_case", lambda *a: {
        "dp": 0.1, "cells": 1, "iterations": 1, "drift": 0.0, "swing": 0.0, "developed_friction_ratio": 1.0,
        "outlet_recovery_left": 0.0, "inlet_gradient": 0.009, "leg_friction_error": 0.0027,
        "y_plus": 40.0, "layer_pct": 99.0, "y_plus_off_pct": off_pct,
        "info": fp.PipeCase(1e5, 10.0, 14, 43.0, (6.0, 15.0), 1.0, 1.0)})
    path = (_bend(tmp_path / "b.stl", 15.0 if kind == "bend" else 10.0) if "bend" in kind else
            _straight(tmp_path / "s.stl", r2=10.0 if kind == "expansion" else 5.0))
    end = 25 if kind == "bend" else 20
    args = (path, IN, {"point": [end, end, 0], "normal": [0, 1, 0]} if "bend" in kind else
            {"point": [20, 0, 0], "normal": [1, 0, 0]},
            1000.0, 1e-3, 10.0)
    if off_pct > 10.0:
        with pytest.raises(ValueError, match="outside y"):
            fp.run_openfoam_pipe(*args)
        return
    out = fp.run_openfoam_pipe(*args)
    if kind == "tight bend":                    # radius 1 D: no measurement, so no error figure
        assert out["accuracy"]["rating"] == "unchecked" and out["accuracy"]["dp_error_pct"] is None
        assert "outside_checked_range" in out["warnings"]
        assert "fitting_loss_error_pct" not in out["accuracy"]
        return
    assert ("fitting_loss_approximate" in out["warnings"]) == (kind != "straight")
    if kind == "straight":
        assert "fitting_loss_error_pct" not in out["accuracy"]
        assert out["accuracy"]["rating"] == "verified"
        return
    # Friction of the added outlet leg: 0.0027 of a loss of 0.1 (expansion: 0.1 + 0.46875).
    assert out["accuracy"]["leg_friction_error_pct"] == pytest.approx(
        2.7 if kind == "bend" else 0.47, abs=0.01)
    assert any("measured only in a smooth straight pipe" in c for c in out["caveats"])
    low, high = out["accuracy"]["fitting_loss_error_pct"]
    assert out["accuracy"]["rating"] == "approximate" and low <= 0.0 < high
    said = f"{-low:g} % low and {high:g} % high" if low else f"up to {high:g} % high"
    assert said in out["caveats"][0]
    # The handoff compares whole losses: the figure beside one covers a true loss at either end.
    for error in (low, high):
        true = out["total_loss_pa"] / (1.0 + error / 100.0)
        off_pct = 100.0 * abs(true / out["total_loss_pa"] - 1.0)
        assert off_pct <= out["accuracy"]["dp_error_pct"] + 0.05


def test_a_loss_that_did_not_settle_is_not_given(tmp_path, monkeypatch):
    monkeypatch.setattr("services.sim.openfoam._require_runner", _Sound)
    monkeypatch.setattr(fp, "solve_case", lambda *a: {
        "drift": 2 * fp.SETTLED, "swing": 0.0, "y_plus_off_pct": 0.0,
        "info": fp.PipeCase(1e5, 10.0, 14, 43.0, (6.0, 60.0), 1.0, 1.0)})
    with pytest.raises(RuntimeError, match="did not settle, so none is given"):
        fp.run_openfoam_pipe(_bend(tmp_path / "b.stl"), IN, BEND_OUT, 1000.0, 1e-3, 10.0)


@pytest.mark.parametrize("unsure, rating", [(0.0027, "approximate"), (0.01, "unchecked")])
def test_a_loss_smaller_than_the_doubt_about_leg_friction_gets_no_figure(monkeypatch, tmp_path,
                                                                        unsure, rating):
    # The bend's own loss is 0.1 less 4.4 diameters of friction at 0.009: 0.06.
    monkeypatch.setattr("services.sim.openfoam._require_runner", _Sound)
    monkeypatch.setattr(fp, "solve_case", lambda *a: {
        "dp": 0.1, "cells": 1, "iterations": 1, "drift": 0.0, "swing": 0.0,
        "developed_friction_ratio": 1.0, "outlet_recovery_left": 0.0, "inlet_gradient": 0.009,
        "leg_friction_error": unsure, "y_plus": 40.0, "layer_pct": 99.0, "y_plus_off_pct": 0.0,
        "info": fp.PipeCase(1e5, 10.0, 14, 43.0, (6.0, 60.0), 1.0, 1.0)})
    out = fp.run_openfoam_pipe(_bend(tmp_path / "b.stl"), IN, BEND_OUT, 1000.0, 1e-3, 10.0)
    assert out["accuracy"]["rating"] == rating
    assert (out["accuracy"]["dp_error_pct"] is None) == (rating == "unchecked")
    assert ("loss_too_small_to_resolve" in out["warnings"]) == (rating == "unchecked")


def test_the_doubt_about_leg_friction_is_the_larger_of_the_measured_and_the_seen_one():
    names = {**{f"in{i}": float(i) for i in range(1, 6)},
             **{f"out{i}": 60.0 * s for i, s in enumerate(fp.OUT_STATIONS, 1)}}
    g = fp.colebrook(1e5) / 2
    developed = fp.OUTLET_FRICTION * g

    def unsure(slope, straight=0.0):
        info = fp.PipeCase(1e5, 10.0, 20, 43.0, (6.0, 60.0), 1.0, 1.0, names, straight)
        p = {n: (slope * 60 + 0.1 + g * (6 - s)) if n.startswith("in") else slope * s
             for n, s in names.items()}
        return fp.loss_from_stations(info, p.__getitem__)["leg_friction_error"]

    assert unsure(developed) == pytest.approx(0.005 * developed * 60)
    assert unsure(0.98 * developed) == pytest.approx(0.02 * developed * 60)
    assert unsure(developed, straight=2.0) == 0.0          # no leg is taken off a straight pipe

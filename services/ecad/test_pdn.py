"""PDN v1 tests: analytic validation + fixture behaviour + sidecar shape.

Analytic cases (DoD: within 5% of closed form):
  * uniform strip  — R = R_sheet * L/W
  * annular washer — radial spreading R = R_sheet * ln(r_out/r_in) / (2*pi)
  * via barrel     — R = rho * L / (pi * (r_plated^2 - r_drill^2)), in-circuit
Fixtures:
  * seeded undersized 3 A trace -> flags voltage drop AND current-density hotspots
  * clean generously-sized board -> no violations
  * pour-based board solves well inside the 10 s budget
"""
from __future__ import annotations

import math
import time
import tracemalloc

import numpy as np
import pytest

from services.ecad import pdn, schema


RHO = pdn.RHO_CU_OHM_M
T_CU = 0.035  # default stackup foil, mm
RS = RHO / (T_CU * 1e-3)  # ohm/sq


# ── fixture helpers ──────────────────────────────────────────────────────────────

def _fp(ref: str, x: float, y: float, net: str, pad_w: float = 1.0, pad_h: float = 1.0,
        layer: str = "F.Cu", eng: dict | None = None, libid: str = "") -> dict:
    fp = {
        "id": f"fp_{ref}", "ref": ref, "fpid": "Test:PAD1", "pos": [x, y],
        "angle": 0.0, "side": "top",
        "pads": [{"id": "p1", "number": "1", "pin": "1", "pos": [0.0, 0.0], "angle": 0.0,
                  "shape": "rect", "size": [pad_w, pad_h], "type": "smd",
                  "layers": [layer], "net": net}],
    }
    if eng:
        fp["eng_overrides"] = eng
    if libid:
        fp["libid"] = libid
    return fp


def _track(tid: str, p1, p2, width: float, net: str, layer: str = "F.Cu") -> dict:
    return {"id": tid, "kind": "segment", "p1": list(p1), "p2": list(p2),
            "width": width, "net": net, "layer": layer}


def _board() -> dict:
    b = schema.new_board("pdn_test")
    b["nets"].append({"name": "+5V", "class": "default"})
    return b


class _StubLib:
    """Library stub: makes ref-prefixed 'REG' components regulator-like (power_out pin 1)."""

    def resolve(self, libid):
        if libid == "Test:REG":
            return {"libid": libid, "pins": [{"number": "1", "etype": "power_out"}]}
        return None

    def resolve_footprint(self, fpid):
        return None


# ── analytic: uniform strip ──────────────────────────────────────────────────────

def test_strip_matches_closed_form():
    """50 mm x 2 mm strip carrying 1 A: drop within 5% of R_sheet * L/W * I."""
    b = _board()
    L_mm, W_mm, I = 50.0, 2.0, 1.0
    # full-width contact pads at both ends, track body between them
    b["tracks"].append(_track("t1", (0, 0), (L_mm, 0), W_mm, "+5V"))
    b["footprints"].append(_fp("J1", 0.0, 0.0, "+5V", pad_w=0.4, pad_h=W_mm))
    b["footprints"].append(_fp("U1", L_mm, 0.0, "+5V", pad_w=0.4, pad_h=W_mm))
    r = pdn.solve_pdn(b, "+5V", vsrc=5.0, source_refs=["J1"],
                      sink_overrides={"U1": I}, resolution_mm=0.2)
    assert r["ok"], r
    drop = next(d for d in r["drops"] if d["ref"] == "U1")["drop_v"]
    expected = RS * (L_mm / W_mm) * I
    assert drop == pytest.approx(expected, rel=0.05), (drop, expected)
    # energy conservation: total I2R == I * drop (single 1-sink chain) within 5%
    assert r["i2r_map"]["total_w"] == pytest.approx(I * drop, rel=0.05)


def test_strip_single_cell_chain_is_exact():
    """A one-cell-wide strip is a 1D chain — the discretisation is exact (<1%)."""
    b = _board()
    b["tracks"].append(_track("t1", (0, 0.25), (50, 0.25), 0.5, "+5V"))
    b["footprints"].append(_fp("J1", 0.0, 0.0, "+5V", pad_w=0.5, pad_h=0.5))
    b["footprints"].append(_fp("U1", 50.0, 0.25, "+5V", pad_w=0.5, pad_h=0.5))
    r = pdn.solve_pdn(b, "+5V", vsrc=5.0, source_refs=["J1"],
                      sink_overrides={"U1": 2.0}, resolution_mm=0.5)
    assert r["ok"], r
    drop = next(d for d in r["drops"] if d["ref"] == "U1")["drop_v"]
    expected = RS * (50.0 / 0.5) * 2.0
    assert drop == pytest.approx(expected, rel=0.02), (drop, expected)


# ── analytic: annular (radial spreading) ─────────────────────────────────────────

def test_annulus_matches_closed_form():
    """Washer r_in=2, r_out=8 mm, Dirichlet rims: R = RS*ln(r_out/r_in)/(2*pi) ±5%.

    Exercises the 2D mesh machinery directly (grid + network + Dirichlet solve).
    """
    r_in, r_out, res = 2.0, 8.0, 0.1
    b = _board()
    items = {"cu_ids": ["F.Cu"], "tracks": [], "vias": [], "zones": [], "pads": []}
    grid = pdn._Grid(-r_out - 1, -r_out - 1, int(2 * (r_out + 1) / res),
                     int(2 * (r_out + 1) / res), res, ["F.Cu"])
    grid.stamp_disk("F.Cu", 0.0, 0.0, r_out)
    netw = pdn._Network(b, items, grid)
    X, Y = np.meshgrid(grid.xs, grid.ys)
    R2 = X * X + Y * Y
    idx = netw.node_of["F.Cu"]
    inner = idx[(R2 <= r_in * r_in) & (idx >= 0)]
    outer = idx[(R2 >= (r_out - 2 * res) ** 2) & (idx >= 0)]
    L = netw.laplacian().tolil()
    # fix inner at 1 V, outer at 0 V; measure total current through the sheet
    fixed = np.concatenate([inner, outer])
    vfix = np.concatenate([np.ones(inner.size), np.zeros(outer.size)])
    n = netw.n
    mask = np.zeros(n, dtype=bool)
    mask[fixed] = True
    free = np.nonzero(~mask)[0]
    import scipy.sparse as sp
    import scipy.sparse.linalg as spla
    Lc = netw.laplacian()
    Vf = np.zeros(n)
    Vf[fixed] = vfix
    rhs = -(Lc[free][:, fixed] @ Vf[fixed])
    V = Vf.copy()
    V[free] = spla.spsolve(Lc[free][:, free].tocsc(), rhs)
    # total current out of the inner rim
    dv = V[netw.er] - V[netw.ec]
    ie = netw.eg * dv
    cur = np.zeros(n)
    np.add.at(cur, netw.er, -ie)
    np.add.at(cur, netw.ec, ie)
    I_total = float(-cur[inner].sum())
    R_meas = 1.0 / I_total
    # effective radii: Dirichlet regions are r<=r_in and r>=r_out-2res
    expected = RS * math.log((r_out - 2 * res) / r_in) / (2 * math.pi)
    assert R_meas == pytest.approx(expected, rel=0.05), (R_meas, expected)


# ── analytic: via barrel ─────────────────────────────────────────────────────────

def test_via_resistance_closed_form():
    drill, span, plating = 0.3, 1.53, 0.025
    r_i = drill / 2 * 1e-3
    r_o = r_i + plating * 1e-3
    expected = RHO * span * 1e-3 / (math.pi * (r_o ** 2 - r_i ** 2))
    assert pdn.via_resistance(drill, span, plating) == pytest.approx(expected, rel=1e-9)


def test_via_in_circuit():
    """F.Cu chain -> via -> B.Cu chain: total R = 2 chains + barrel, within 5%."""
    b = _board()
    b["tracks"].append(_track("t1", (0, 0.25), (20, 0.25), 0.5, "+5V", "F.Cu"))
    b["tracks"].append(_track("t2", (20, 0.25), (40, 0.25), 0.5, "+5V", "B.Cu"))
    b["vias"].append({"id": "v1", "at": [20.0, 0.25], "diameter": 0.6, "drill": 0.3,
                      "type": "through", "layers": ["F.Cu", "B.Cu"], "net": "+5V"})
    b["footprints"].append(_fp("J1", 0.0, 0.25, "+5V", pad_w=0.5, pad_h=0.5, layer="F.Cu"))
    b["footprints"].append(_fp("U1", 40.0, 0.25, "+5V", pad_w=0.5, pad_h=0.5, layer="B.Cu"))
    I = 2.0
    r = pdn.solve_pdn(b, "+5V", vsrc=5.0, source_refs=["J1"],
                      sink_overrides={"U1": I}, resolution_mm=0.5)
    assert r["ok"], r
    drop = next(d for d in r["drops"] if d["ref"] == "U1")["drop_v"]
    span = pdn._dielectric_span_mm(b, "F.Cu", "B.Cu")
    expected = (RS * (40.0 / 0.5) + pdn.via_resistance(0.3, span)) * I
    assert drop == pytest.approx(expected, rel=0.05), (drop, expected)
    # the via shows up in the I2R map with its own dissipation
    vias = r["i2r_map"]["vias"]
    assert len(vias) == 1 and vias[0]["p_w"] == pytest.approx(
        I * I * pdn.via_resistance(0.3, span), rel=0.05)


# ── fixtures: undersized 3 A trace vs clean board ────────────────────────────────

def _rail_eng(i_a: float, v_min: float = 4.75) -> dict:
    return {"supply": {"rails": [{"name": "+5V", "voltage_v_min": v_min,
                                  "voltage_v_nom": 5.0, "voltage_v_max": 5.25,
                                  "current_a_active": i_a, "current_a_sleep": None}],
                       "voltage_domains": ["+5V"], "sequencing": []},
            "sources": ["test fixture"]}


def test_undersized_3a_trace_flags_drop_and_density():
    """0.3 mm trace @ 3 A: expect ~148 mV drop (v_min 4.9 violated) + J >> 30 A/mm²."""
    b = _board()
    b["tracks"].append(_track("t1", (0, 0), (30, 0), 0.3, "+5V"))
    b["footprints"].append(_fp("J1", 0.0, 0.0, "+5V", pad_w=0.3, pad_h=0.3))
    b["footprints"].append(_fp("U1", 30.0, 0.0, "+5V", pad_w=0.3, pad_h=0.3,
                               eng=_rail_eng(3.0, v_min=4.9)))
    r = pdn.solve_pdn(b, "+5V", source_refs=["J1"])  # vsrc from rail metadata (5.0)
    assert r["ok"], r
    assert r["vsrc"] == 5.0  # inferred from the rail metadata
    u1 = next(d for d in r["drops"] if d["ref"] == "U1")
    assert u1["i_a"] == 3.0                      # sink current from engineering metadata
    assert u1["within_tolerance"] is False       # delivered < voltage_v_min
    assert u1["drop_v"] > 0.1
    # current density on the 0.3 mm trace: 3 / (0.3*0.035) ~ 286 A/mm²
    assert r["max_j_a_mm2"] > 100
    assert r["hotspots"], "expected current-density hotspots"
    assert any("delivered" in v for v in r["violations"])
    assert any("current density" in v for v in r["violations"])


def test_clean_board_passes():
    b = _board()
    b["tracks"].append(_track("t1", (0, 0), (30, 0), 3.0, "+5V"))
    b["footprints"].append(_fp("J1", 0.0, 0.0, "+5V", pad_w=1.0, pad_h=3.0))
    b["footprints"].append(_fp("U1", 30.0, 0.0, "+5V", pad_w=1.0, pad_h=3.0,
                               eng=_rail_eng(0.1)))
    r = pdn.solve_pdn(b, "+5V", vsrc=5.0, source_refs=["J1"])
    assert r["ok"], r
    u1 = next(d for d in r["drops"] if d["ref"] == "U1")
    assert u1["within_tolerance"] is True
    assert r["violations"] == []
    assert r["hotspots"] == []


def test_unknown_sink_reported_not_zeroed():
    """A component with no rail metadata lands in unknown_sinks (honesty rule)."""
    b = _board()
    b["tracks"].append(_track("t1", (0, 0), (10, 0), 1.0, "+5V"))
    b["footprints"].append(_fp("J1", 0.0, 0.0, "+5V"))
    b["footprints"].append(_fp("U9", 10.0, 0.0, "+5V"))  # no eng metadata
    r = pdn.solve_pdn(b, "+5V", vsrc=5.0, source_refs=["J1"])
    assert r["ok"]
    assert "U9" in r["unknown_sinks"]
    u9 = next(d for d in r["drops"] if d["ref"] == "U9")
    assert u9["i_a"] is None


def test_disconnected_sink_flagged():
    b = _board()
    b["tracks"].append(_track("t1", (0, 0), (10, 0), 1.0, "+5V"))
    b["tracks"].append(_track("t2", (30, 30), (40, 30), 1.0, "+5V"))  # island
    b["footprints"].append(_fp("J1", 0.0, 0.0, "+5V"))
    b["footprints"].append(_fp("U1", 40.0, 30.0, "+5V", eng=_rail_eng(0.5)))
    r = pdn.solve_pdn(b, "+5V", vsrc=5.0, source_refs=["J1"])
    assert r["ok"]
    u1 = next(d for d in r["drops"] if d["ref"] == "U1")
    assert u1["connected"] is False
    assert any("not connected" in v for v in r["violations"])


def test_auto_source_detection_via_power_out_pin():
    b = _board()
    b["tracks"].append(_track("t1", (0, 0), (10, 0), 1.0, "+5V"))
    b["footprints"].append(_fp("VR1", 0.0, 0.0, "+5V", libid="Test:REG"))
    b["footprints"].append(_fp("U1", 10.0, 0.0, "+5V", eng=_rail_eng(0.2)))
    r = pdn.solve_pdn(b, "+5V", vsrc=5.0, library=_StubLib())
    assert r["ok"], r
    assert r["sources"] == ["VR1"]


def test_no_source_is_actionable_error():
    b = _board()
    b["tracks"].append(_track("t1", (0, 0), (10, 0), 1.0, "+5V"))
    b["footprints"].append(_fp("U1", 10.0, 0.0, "+5V"))
    r = pdn.solve_pdn(b, "+5V", vsrc=5.0, library=_StubLib())
    assert not r["ok"] and "source" in r["error"]


# ── sidecar extension shape (the thermal-handoff seam) ─────────────────────────

def test_i2r_sidecar_extension_shape():
    b = _board()
    b["tracks"].append(_track("t1", (0, 0), (30, 0), 0.5, "+5V"))
    b["footprints"].append(_fp("J1", 0.0, 0.0, "+5V"))
    b["footprints"].append(_fp("U1", 30.0, 0.0, "+5V", eng=_rail_eng(1.0)))
    r = pdn.solve_pdn(b, "+5V", vsrc=5.0, source_refs=["J1"])
    assert r["ok"]
    sidecar = {"schema": "aicad.boardphys/1", "board": {"name": "x"}, "components": []}
    out = pdn.attach_pdn(sidecar, [r])
    blk = out["pdn"]
    assert blk["schema"] == "aicad.pdn/1"
    net = blk["nets"][0]
    assert net["net"] == "+5V" and net["vsrc"] == 5.0
    m = net["i2r_map"]
    assert m["columns"] == ["layer", "x_mm", "y_mm", "p_w"]
    assert m["cell_size_mm"] > 0
    assert m["copper_thickness_mm"]["F.Cu"] == pytest.approx(T_CU)
    assert m["cells"], "expected per-cell dissipation rows"
    row = m["cells"][0]
    assert row[0] in ("F.Cu", "B.Cu") and isinstance(row[3], float)
    # map totals reconcile: cells + vias + omitted == total (within rounding)
    cell_sum = sum(c[3] for c in m["cells"])
    via_sum = sum(v["p_w"] for v in m["vias"])
    assert cell_sum + via_sum + m["omitted_w"] == pytest.approx(m["total_w"], abs=1e-6)


# ── runtime budget ───────────────────────────────────────────────────────────────

def test_pour_board_solves_inside_budget():
    """Demo-class board (50x50 mm pour + tracks) well inside the 10 s DoD budget."""
    b = _board()
    poly = [[0, 0], [50, 0], [50, 50], [0, 50]]
    b["zones"].append({"id": "z1", "layer": "F.Cu", "net": "+5V",
                       "polygon": poly, "filled_polys": [poly], "fill": "solid"})
    for k in range(6):
        b["footprints"].append(_fp(f"U{k+1}", 5.0 + 7 * k, 25.0, "+5V",
                                   eng=_rail_eng(0.25)))
    b["footprints"].append(_fp("J1", 2.0, 2.0, "+5V"))
    t0 = time.time()
    r = pdn.solve_pdn(b, "+5V", vsrc=5.0, source_refs=["J1"], resolution_mm=0.25)
    dt = time.time() - t0
    assert r["ok"], r
    assert dt < 10.0, f"solve took {dt:.1f}s"
    assert all(d["within_tolerance"] for d in r["drops"] if d["v_min"] is not None)


def _stitched_planes() -> tuple[dict, dict]:
    """Four layers with planes on three, joined by vias, loaded in a row of pads."""
    b = _board()
    b["stackup"]["copper_layers"] = 4
    poly = [[0, 0], [50, 0], [50, 40], [0, 40]]
    for k, layer in enumerate(("F.Cu", "In1.Cu", "B.Cu")):
        b["zones"].append({"id": f"z{k}", "layer": layer, "net": "+5V", "polygon": poly,
                           "filled_polys": [poly], "fill": "solid"})
    for k in range(40):
        b["vias"].append({"id": f"v{k}", "at": [1.3 + 6 * (k % 8), 3.1 + 8 * (k // 8)], "drill": 0.3,
                          "diameter": 0.6, "layers": ["F.Cu", "B.Cu"], "net": "+5V"})
    b["footprints"] = [_fp("J1", 2.0, 2.0, "+5V")]
    b["footprints"] += [_fp(f"U{k}", 8.0 + 6 * k, 31.0, "+5V") for k in range(7)]
    return b, dict(vsrc=5.0, source_refs=["J1"], sink_overrides={f"U{k}": 0.3 * (k + 1) for k in range(7)})


def test_a_large_plane_is_solved_without_the_factors_of_its_matrix(monkeypatch):
    """A direct solver takes 1.5 kB and more per node, which no Python counter sees."""
    b, kw = _stitched_planes()
    factored = []
    splu = pdn.spla.splu
    monkeypatch.setattr(pdn.spla, "splu", lambda A: factored.append(A.shape[0]) or splu(A))
    monkeypatch.setattr(pdn.spla, "spsolve", lambda A, b: pytest.fail(f"factors of {A.shape[0]} nodes"))
    pdn.solve_pdn(b, "+5V", resolution_mm=1.0, **kw)    # its imports
    factored.clear()
    tracemalloc.start()
    try:
        r = pdn.solve_pdn(b, "+5V", resolution_mm=0.2, **kw)
        peak = tracemalloc.get_traced_memory()[1]
    finally:
        tracemalloc.stop()
    assert r["ok"] and r["n_nodes"] > 150_000, r
    assert len(factored) == 1 and factored[0] <= pdn.COARSEST_NODES, factored
    assert peak < 370 * r["n_nodes"], peak / r["n_nodes"]


@pytest.mark.parametrize("constant, value", [("COARSEST_NODES", 10 ** 9), ("MAX_ITERATIONS", 3)])
def test_the_coarse_grids_give_what_a_direct_solver_gives(monkeypatch, constant, value):
    """Everything at once by the direct solver, and by it after conjugate gradients gave up."""
    b, kw = _stitched_planes()
    b["tracks"].append(_track("t1", (20, 45), (30, 45), 1.0, "+5V"))    # an island
    seen = []
    solve = pdn._solve_spd
    monkeypatch.setattr(pdn, "_solve_spd", lambda *a: seen.append(solve(*a)) or seen[-1])
    reports = [pdn.solve_pdn(b, "+5V", resolution_mm=0.5, **kw)]
    monkeypatch.setattr(pdn, constant, value)
    reports.append(pdn.solve_pdn(b, "+5V", resolution_mm=0.5, **kw))
    assert seen[0].size > pdn.COARSEST_NODES or constant == "COARSEST_NODES"
    assert np.abs(seen[0] - seen[1]).max() < 1e-11 * seen[1].max()
    for key in ("drops", "worst_drop", "max_j_a_mm2", "hotspots", "worst_via", "hot_vias", "load_a"):
        assert reports[0][key] == reports[1][key], key


def test_a_pour_with_thousands_of_corners_is_solved_in_seconds():
    """A filled pour has a few corners around every pad it clears: 8,000 on a small dense board."""
    b = _board()
    teeth = [[0.0, 50.0], [0.0, 0.0], [50.0, 0.0], [50.0, 50.0]]
    for k in range(2000, 0, -1):
        x = k * 0.025
        teeth += [[x, 50.0], [x, 49.9], [x - 0.0125, 49.9], [x - 0.0125, 50.0]]
    b["zones"].append({"id": "z1", "layer": "F.Cu", "net": "+5V", "polygon": teeth,
                       "filled_polys": [teeth], "fill": "solid"})
    b["footprints"] = [_fp("J1", 2.0, 2.0, "+5V"), _fp("U1", 40.0, 25.0, "+5V", eng=_rail_eng(1.0))]
    t0 = time.process_time()
    r = pdn.solve_pdn(b, "+5V", vsrc=5.0, source_refs=["J1"], resolution_mm=0.25)
    assert r["ok"] and r["load_a"] == pytest.approx(1.0), r
    assert time.process_time() - t0 < 15.0


def test_a_net_nobody_loads_and_tracks_the_grid_cannot_hold_are_reported():
    board = schema.new_board("idle")
    board["nets"].append({"name": "V", "class": "default"})
    board["tracks"] = [{"id": "t1", "kind": "segment", "net": "V", "layer": "F.Cu",
                        "width": 0.12, "p1": [0.0, 0.037], "p2": [40.0, 0.037]}]
    pad = {"id": "p1", "number": "1", "type": "smd", "shape": "rect", "pos": [0.0, 0.0],
           "size": [0.5, 0.5], "layers": ["F.Cu"], "net": "V"}
    board["footprints"] = [
        {"id": f"fp{i}", "ref": ref, "pos": [x, 0.037], "angle": 0.0, "side": "top", "pads": [pad]}
        for i, (ref, x) in enumerate((("J1", 0.0), ("U1", 40.0)), 1)]
    idle = pdn.solve_pdn(board, "V", vsrc=5.0, source_refs=["J1"])
    assert idle["ok"] and idle["load_a"] == 0 and idle["unresolved_tracks"] == []
    loaded = pdn.solve_pdn(board, "V", vsrc=5.0, source_refs=["J1"], sink_overrides={"U1": 1.0})
    ohms = pdn.sheet_resistance(0.035) * 39.5 / 0.12
    assert loaded["load_a"] == pytest.approx(1.0)
    assert loaded["worst_drop"]["drop_v"] == pytest.approx(ohms, rel=0.02)
    coarse = pdn.solve_pdn(board, "V", vsrc=5.0, source_refs=["J1"], resolution_mm=0.25)
    assert coarse["unresolved_tracks"] == ["t1"]


# ── plated holes ─────────────────────────────────────────────────────────────────

def _via_board(span, run_layer, n_cu=4):
    """1 A from J1 to U1: up to ``run_layer`` through one 0.5/0.25 via and back through another."""
    b = _board()
    b["stackup"]["copper_layers"] = n_cu
    b["footprints"] += [_fp("J1", 5, 5, "+5V"), _fp("U1", 35, 5, "+5V")]
    b["tracks"] += [_track("a", (5, 5), (8, 5), 1, "+5V"), _track("b", (32, 5), (35, 5), 1, "+5V"),
                    _track("c", (8, 5), (32, 5), 4, "+5V", run_layer)]
    b["vias"] += [{"id": i, "net": "+5V", "at": [x, 5], "diameter": 0.5, "drill": 0.25,
                   "layers": list(span)} for i, x in (("v1", 8), ("v2", 32))]
    return b


def _solve_via_board(board, amps=1.0, **kw):
    return pdn.solve_pdn(board, "+5V", vsrc=5.0, source_refs=["J1"], sink_overrides={"U1": amps},
                         **kw)


@pytest.mark.parametrize("layer", ["In1.Cu", "In2.Cu", "B.Cu"])
def test_a_via_named_by_its_end_layers_reaches_every_layer_between(layer):
    ends = _solve_via_board(_via_board(("F.Cu", "B.Cu"), layer))
    every = _solve_via_board(_via_board(("F.Cu", "In1.Cu", "In2.Cu", "B.Cu"), layer))
    assert ends["drops"][0]["connected"] and not any("open PDN" in v for v in ends["violations"])
    assert ends["drops"][0]["drop_v"] == pytest.approx(every["drops"][0]["drop_v"])


def test_a_blind_via_stops_at_its_end_layer():
    r = _solve_via_board(_via_board(("F.Cu", "In1.Cu"), "In2.Cu"))
    assert not r["drops"][0]["connected"]


def test_a_through_hole_pad_joins_the_layers():
    b = _via_board(("F.Cu", "B.Cu"), "In2.Cu")
    b["vias"] = []
    for ref, x in (("H1", 8), ("H2", 32)):
        fp = _fp(ref, x, 5, "+5V")
        fp["pads"][0].update(type="tht", drill=0.8, layers=["F.Cu", "B.Cu"], size=[1.5, 1.5])
        b["footprints"].append(fp)
    r = _solve_via_board(b)
    assert next(d for d in r["drops"] if d["ref"] == "U1")["connected"]
    assert r["worst_via"]["name"] in ("pad H1.1", "pad H2.1")
    assert r["worst_via"]["i_a"] == pytest.approx(1.0, rel=0.01)


def test_density_at_a_via_does_not_follow_the_grid_and_the_barrel_has_its_own_limit():
    board = _via_board(("F.Cu", "B.Cu"), "B.Cu")
    peaks = [_solve_via_board(board, resolution_mm=res)["max_j_a_mm2"] for res in (0.1, 0.05)]
    # 1 A leaving a 0.5 mm pad evenly is 18 A/mm^2; fed from one side it is at most a few times that
    assert peaks[1] == pytest.approx(peaks[0], rel=0.25) and peaks[1] < 60
    r = _solve_via_board(board)
    assert r["worst_via"]["i_a"] == pytest.approx(1.0, rel=0.01) and not r["hot_vias"]
    assert r["worst_via"]["limit_a"] == pytest.approx(1.69, abs=0.02)
    hot = _solve_via_board(board, amps=2.0)
    assert {h["id"] for h in hot["hot_vias"]} == {"v1", "v2"}
    assert any("plated hole" in v for v in hot["violations"])


# ── copper that does not follow the grid ─────────────────────────────────────────

def _drop(board, sink="U1", **kw) -> dict:
    return pdn.solve_pdn(board, "+5V", vsrc=5.0, source_refs=["J1"], sink_overrides={sink: 1.0}, **kw)


@pytest.mark.parametrize("width", [0.25, 0.5, 1.0])
@pytest.mark.parametrize("angle", [0, 15, 30, 45, 70])
def test_a_track_has_the_same_resistance_and_density_at_any_angle(angle, width):
    c, s = math.cos(math.radians(angle)), math.sin(math.radians(angle))
    b = _board()
    b["tracks"].append(_track("t1", (0, 0), (40 * c, 40 * s), width, "+5V"))
    for ref, at in (("J1", 0.0), ("U1", 40.0)):
        b["footprints"].append(_fp(ref, at * c, at * s, "+5V", width, width))
        b["footprints"][-1]["pads"][0]["shape"] = "circle"
    r = _drop(b)
    # the current enters and leaves within the round pads, a fifth of a width from their rims
    assert r["worst_drop"]["drop_v"] == pytest.approx(RS * (40.0 - 0.8 * width) / width, rel=0.02)
    assert r["i2r_map"]["total_w"] == pytest.approx(r["worst_drop"]["drop_v"], rel=0.02)
    assert 0.98 < r["max_j_a_mm2"] * width * T_CU < 1.15


@pytest.mark.parametrize("res,limit", [(0.25, 0.01), (0.1, 0.004), (0.05, 0.002)])
def test_a_right_angle_corner_counts_as_056_squares(res, limit):
    # Conformal mapping: the corner square of a bend adds 0.5587 squares (P. M. Hall, 1968).
    corner = [[19.5, -0.5], [20.5, -0.5], [20.5, 0.5], [19.5, 0.5]]
    b = _board()
    b["tracks"] += [_track("a", (0, 0), (20, 0), 1.0, "+5V"), _track("b", (20, 0), (20, 20), 1.0, "+5V")]
    b["zones"].append({"id": "z", "net": "+5V", "layer": "F.Cu", "polygon": corner,
                       "filled_polys": [corner]})
    b["footprints"] += [_fp("J1", 0, 0, "+5V", 0.02, 1.0), _fp("U1", 20, 20, "+5V", 1.0, 0.02)]
    drop = _drop(b, resolution_mm=res)["worst_drop"]["drop_v"]
    assert drop == pytest.approx(RS * (2 * 19.5 + 0.5587), rel=limit)


def test_an_arc_track_conducts_like_its_length():
    b = _board()
    b["tracks"].append({"id": "t1", "kind": "arc", "center": [0, 0], "radius": 20.0, "a0": 0.0,
                        "a1": 90.0, "p1": [20, 0], "p2": [0, 20], "width": 1.0, "net": "+5V",
                        "layer": "F.Cu"})
    b["footprints"] += [_fp("J1", 20, 0, "+5V", 1.0, 0.02), _fp("U1", 0, 20, "+5V", 0.02, 1.0)]
    r = _drop(b)
    assert r["drops"][0]["connected"] and r["unresolved_tracks"] == []
    assert r["worst_drop"]["drop_v"] == pytest.approx(RS * 10 * math.pi, rel=0.015)


@pytest.mark.parametrize("turn", [0.0, 10.0, 30.0])
def test_a_long_pad_across_a_track_is_solved_over_its_whole_length(turn):
    # 10 x 1 mm pads across a 1 mm track. The load is drawn evenly along the pad, so its ends sit
    # about (4.5 mm)^2 / (2 x 10 mm) = 1 square below the track, which adds 19 to 20 squares.
    c, s = math.cos(math.radians(turn)), math.sin(math.radians(turn))
    b = _board()
    b["tracks"].append(_track("t1", (0, 0), (20 * c, 20 * s), 1.0, "+5V"))
    b["footprints"] += [_fp("J1", 0, 0, "+5V", 1.0, 10.0), _fp("U1", 20 * c, 20 * s, "+5V", 1.0, 10.0)]
    for fp in b["footprints"]:
        fp["angle"] = turn
    squares = _drop(b, resolution_mm=0.1)["worst_drop"]["drop_v"] / RS
    assert 20.0 < squares < 21.1


def test_wide_copper_at_the_edge_of_the_net_is_not_cut_off():
    b = _board()
    b["tracks"].append(_track("t1", (0, 0), (60, 0), 12.0, "+5V"))
    b["footprints"] += [_fp("J1", 0, 0, "+5V", 0.4, 12.0), _fp("U1", 60, 0, "+5V", 0.4, 12.0)]
    assert _drop(b)["worst_drop"]["drop_v"] == pytest.approx(RS * 60.0 / 12.0, rel=0.02)

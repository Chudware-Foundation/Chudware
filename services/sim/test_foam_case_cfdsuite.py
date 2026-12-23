"""CFD accurate-path (OpenFOAM) offline tests — deterministic case generation.

Extends test_foam_case.py's patterns: everything here runs WITHOUT OpenFOAM
binaries (pure file generation + physics-derived values written into the case),
so the suite is green on boxes with no foam install. Runner-dependent behavior
is covered by clean availability checks, never by launching a solver.

References used for the value asserts:
  * Reynolds number Re = U*L/nu (definition).
"""

from __future__ import annotations

import hashlib
import math
import re
import shutil
import tempfile
from pathlib import Path

import pytest
import trimesh

from services.sim import foam_case
from services.sim.foam_runner import get_runner


def _sphere_stl(r=50.0, subdivisions=2):
    m = trimesh.creation.icosphere(subdivisions=subdivisions, radius=r)
    p = Path(tempfile.mkdtemp()) / "sphere.stl"
    m.export(str(p))
    return str(p)


def _case_hashes(case_dir: str) -> dict:
    out = {}
    root = Path(case_dir)
    for f in sorted(root.rglob("*")):
        if f.is_file():
            out[str(f.relative_to(root))] = hashlib.sha256(f.read_bytes()).hexdigest()
    return out


# ---------------------------------------------------------------------------
# determinism: same inputs -> byte-identical case
# ---------------------------------------------------------------------------

def test_build_case_deterministic():
    stl = _sphere_stl(50.0)
    d1, d2 = tempfile.mkdtemp(), tempfile.mkdtemp()
    foam_case.build_case(d1, stl, direction=(1, 0, 0), speed_mps=10.0, preset="coarse")
    foam_case.build_case(d2, stl, direction=(1, 0, 0), speed_mps=10.0, preset="coarse")
    h1, h2 = _case_hashes(d1), _case_hashes(d2)
    assert h1.keys() == h2.keys()
    diff = [k for k in h1 if h1[k] != h2[k]]
    assert not diff, f"non-deterministic case files: {diff}"


# ---------------------------------------------------------------------------
# physics values written into the case files
# ---------------------------------------------------------------------------

def test_force_reference_values_are_the_free_stream():
    u, rho, area = 12.5, 1.225, 4321.0
    case = Path(tempfile.mkdtemp())
    info = foam_case.build_case(str(case), _sphere_stl(50.0), speed_mps=u, ref_area_mm2=area)
    assert info.reynolds == pytest.approx(u * 0.1 / 1.5e-5, rel=1e-3)
    text = (case / "system" / "controlDict").read_text()

    def number(key):
        return float(text.split(f" {key}  ")[1].split(";")[0])

    assert number("magUInf") == u and number("Aref") == pytest.approx(area * 1e-6)
    assert number("rhoInf") == rho
    for face in ("0/U", "0/p"):
        assert "freestream" in (case / face).read_text()


# ---------------------------------------------------------------------------
# max_steps / max_iters plumb (mirrors lbm.run_wind_tunnel's cap)
# ---------------------------------------------------------------------------

def test_build_case_max_iters_clamp():
    stl = _sphere_stl(30.0)
    case = tempfile.mkdtemp()
    info = foam_case.build_case(case, stl, speed_mps=10.0, preset="coarse",
                                max_iters=120)
    assert info.iters == 120
    cd_txt = (Path(case) / "system" / "controlDict").read_text()
    assert "endTime         120;" in cd_txt
    assert "writeInterval   120;" in cd_txt

    # cap larger than the preset budget must NOT raise it
    case2 = tempfile.mkdtemp()
    info2 = foam_case.build_case(case2, stl, speed_mps=10.0, preset="coarse",
                                 max_iters=10_000)
    assert info2.iters == foam_case._PRESETS["coarse"]["iters"]


def test_build_case_max_iters_clamp_thermal():
    stl = _sphere_stl(30.0)
    case = tempfile.mkdtemp()
    info = foam_case.build_case(case, stl, speed_mps=5.0, preset="coarse",
                                thermal={"enabled": True, "inlet_temp_c": 20.0,
                                         "wall_mode": "temp", "wall_temp_c": 80.0},
                                max_iters=90)
    assert info.iters == 90 and info.app == "buoyantSimpleFoam"
    cd_txt = (Path(case) / "system" / "controlDict").read_text()
    assert "endTime         90;" in cd_txt

def test_cht_rejects_an_iteration_cap():
    from services.sim.openfoam import run_openfoam_tunnel

    with pytest.raises(ValueError, match="not supported by conjugate"):
        run_openfoam_tunnel(
            "unused.stl", max_steps=20,
            thermal={"enabled": True, "mode": "conjugate"})


# ---------------------------------------------------------------------------
# when a run may stop, and what it then reports
# ---------------------------------------------------------------------------

def _history(cd, cl=lambda i: 0.0, n=600):
    from services.sim.openfoam import History

    h = History()
    for i in range(n):
        h.add("cd", cd(i))
        h.add("cl", cl(i))
    return h


def test_settled_run_reports_its_final_level():
    h = _history(lambda i: 1.05 + 0.7 * math.exp(-i / 30.0))
    assert h.settled()
    assert h.tail()["steady"] and h.tail()["cd"] == pytest.approx(1.05, abs=1e-4)


def test_creeping_or_shedding_forces_never_count_as_settled():
    assert not _history(lambda i: 1.0 + 2e-4 * i).settled()
    assert not _history(lambda i: 1.0, cl=lambda i: 0.3 * math.sin(i / 8.0)).settled()
    assert not _history(lambda i: 1.0, n=150).settled()


def test_oscillating_drag_is_averaged_and_flagged_unsteady():
    tail = _history(lambda i: 1.2 + 0.1 * math.sin(2 * math.pi * i / 50.0)).tail()
    assert not tail["steady"]
    assert tail["cd"] == pytest.approx(1.2, abs=1e-3)      # the last value alone can be 1.3
    assert tail["cd_swing"] == pytest.approx(0.2, rel=0.02)


def test_drag_error_includes_the_lift_that_still_moves():
    """Measured on a 100 x 600 mm wing, medium preset: drag 0.0213 on both meshes, but lift 0.288
    and then 0.341, so the stated drag error was 0.0001. d(CL^2/(pi AR)) for that lift change."""
    from services.sim.foam_post import induced_drag_error, mesh_error

    cl_error = mesh_error(0.341, 0.288, 1.5)
    exact = 2 * 0.341 * cl_error / (math.pi * 6.0)
    assert induced_drag_error(0.341, cl_error, 100 * 600.0, 600.0) == pytest.approx(exact)
    assert exact > 0.003


def _info(size, frontal, ref=None, re=6e6, preset="coarse"):
    from types import SimpleNamespace

    return SimpleNamespace(reynolds=re, preset=preset, thermal=False, mesh=SimpleNamespace(capped=False), size_mm=size,
                           frontal_area_mm2=frontal, ref_area_mm2=ref or frontal)


def test_a_lifting_result_says_that_its_drag_reads_high():
    from services.sim.foam_post import accuracy_notes

    run = {"cd": 0.021, "cl": 0.29, "layer_coverage": 95.0}
    unknown = {"cd": -1.0, "cl": -1.0}
    wing = accuracy_notes(_info((100, 600, 19), 11000, 60000), run, None, unknown,
                          "streamlined and lifting", 0.50)
    brick = accuracy_notes(_info((100, 100, 100), 10000), dict(run, cd=1.05), None, unknown,
                           "blunt", 0.20)
    assert any("lifting body reads high" in note for note in wing)
    assert not any("lifting body reads high" in note for note in brick)


def test_the_kind_of_shape_decides_the_model_error():
    from services.sim.foam_post import shape_class

    assert shape_class(_info((100, 100, 100), 10000), 1.05, 0.0) == "blunt"
    assert shape_class(_info((4, 300, 60), 18000), 1.2, 0.0) == "long and blunt"
    assert shape_class(_info((4, 60, 300), 18000), 1.2, 0.0) == "long and blunt"
    assert shape_class(_info((600, 100, 100), 7854), 0.10, 0.0) == "streamlined"
    # Coefficients on the planform, as wings are quoted.
    assert shape_class(_info((100, 600, 19), 11000, 60000), 0.021, 0.29) == \
        "streamlined and lifting"


def test_a_strong_force_across_the_flow_is_neither_blunt_nor_checked():
    """A short wing at 8.3 degrees has a frontal drag of 0.23 through its lift alone, and "blunt"
    stated 20 % on a drag that read 27 to 34 % above NACA Report 460."""
    from services.sim.foam_post import accuracy_notes, model_error, shape_class

    wing, fin = _info((100, 600, 22), 10460, 60000), _info((100, 22, 600), 10460, 60000)
    plate = _info((100, 300, 22), 6700, 30000)              # 5 mm thick, at 10 degrees
    for info, cd, cl, cs in ((wing, 0.0401, 0.573, 0.0), (fin, 0.0401, 0.0, -0.573),
                             (fin, 0.0401, 0.405, 0.405), (plate, 0.16, 0.75, 0.0)):
        kind = shape_class(info, cd, cl, cs)
        assert kind == "strongly lifting" and model_error(info, kind) is None
        text = " ".join(accuracy_notes(info, {"cd": cd, "cl": cl, "layer_coverage": 95.0}, None,
                                       {"cd": -1.0, "cl": -1.0}, kind, None))
        assert "Unchecked" in text and "lifting body reads high" in text
        assert "flat plate at an angle was not compared" in text and "5:1 plate" not in text
    # 4 degrees keeps its 50 %, upright too.
    gentle = _info((100, 600, 19), 11000, 60000)
    assert shape_class(gentle, 0.021, 0.0, 0.29) == "streamlined and lifting"
    assert model_error(gentle, "streamlined and lifting") == 0.50
    ahmed = _info((1044, 389, 288), 112000, re=4.176e6)
    assert shape_class(ahmed, 0.341, 0.551) == "blunt" and model_error(ahmed, "blunt") == 0.20
    # A long bar tilted a little stays what it was.
    assert shape_class(_info((4, 300, 60), 18000), 1.2, 1.9 * 1.2) == "long and blunt"


def test_an_error_is_stated_only_for_what_was_compared_and_covers_it():
    """Finished runs on the shipping settings: drag and mesh error, against the reference."""
    from services.sim.foam_post import accuracy_notes, model_error

    for kind, re, preset, cd, mesh, references in (
            ("blunt", 1.0e4, "coarse", 0.4315, 0.0, (0.417,)),              # sphere
            ("blunt", 1.0e4, "coarse", 1.0329, 0.041, (1.05,)),             # cube
            ("blunt", 4.176e6, "coarse", 0.3406, 0.0688, (0.285, 0.299)),   # Ahmed, 25 degrees
            ("blunt", 4.176e6, "medium", 0.3247, 0.0337, (0.285, 0.299)),
            ("streamlined and lifting", 6.0e6, "coarse", 0.02126, 0.0, (0.0138,))):
        share = model_error(_info((1, 1, 1), 1.0, re=re, preset=preset), kind)
        assert all(abs(cd - known) <= mesh + share * cd for known in references)

    # No mesh error, as for the sphere: the figure must not pass for a total.
    run = {"cd": 0.4315, "cl": 0.07, "layer_coverage": 100.0, "cells": 38688}
    rough = {"cd": 0.4474, "cl": -0.12, "cells": 33112, "cd_swing": 0.0, "cl_swing": 0.001,
             "residual": 1e-4}
    text = " ".join(accuracy_notes(_info((100, 100, 100), 7854, re=1e4), run, rough,
                                   {"cd": -1.0, "cl": -1.0}, "blunt", 0.20))
    assert "No mesh error could be estimated" in text and "model error alone" in text
    assert "Total" not in text

    def unchecked(kind, re, preset, thermal=False):
        info = _info((1, 1, 1), 1.0, re=re, preset=preset)
        info.thermal = thermal
        return model_error(info, kind) is None

    assert unchecked("long and blunt", 4e5, "coarse") and unchecked("streamlined", 6e6, "coarse")
    assert unchecked("blunt", 4e5, "coarse") and unchecked("blunt", 1e4, "fine")
    assert unchecked("blunt", 1e4, "coarse", thermal=True)
    run = {"cd": 1.4, "cl": 0.0, "layer_coverage": 95.0}
    notes = accuracy_notes(_info((4, 300, 60), 18000, re=4e5), run, None,
                           {"cd": -1.0, "cl": -1.0}, "long and blunt", None)
    assert any(n.startswith("Unchecked") for n in notes) and not any("+/-" in n for n in notes)


def test_a_plate_across_the_flow_is_not_settled():
    """Runs of a 5:1 plate held across the flow, whose measured drag is 1.16 to 1.21. A different
    relaxation factor gave each of them another drag, so none is a result."""
    import numpy as np
    from services.sim.foam_post import settled, unsettled_note

    for cd, cd_swing, cl_swing, residual in (
            (2.057, 0.092, 0.358, 0.083), (1.764, 0.198, 0.286, 0.047), (1.850, 0.249, 0.313, 0.024)):
        run = {"cd": cd, "cl": 0.0, "cd_swing": cd_swing, "cl_swing": cl_swing,
               "residual": residual}
        assert not settled(run)
        assert "not a result to rely on" in unsettled_note(run)
    quiet = {"cd": 1.05, "cl": 0.0, "cd_swing": 0.003, "cl_swing": 0.04, "residual": 0.0028}
    # The solver's averages are numpy numbers; the verdict goes into a JSON job result.
    assert settled({k: np.float64(v) for k, v in quiet.items()}) is True
    # Either sign is enough.
    assert not settled(dict(quiet, residual=0.047))
    assert not settled(dict(quiet, cl_swing=0.3))


def test_a_tiny_swing_is_not_called_unsteady_flow():
    from services.sim.foam_post import forces_note

    sphere = {"cd": 0.4315, "cl": 0.074, "cd_swing": 0.00053, "cl_swing": 0.0047, "window": 216,
              "steady": False, "residual": 1.1e-4}
    assert "0.1 %" in forces_note(sphere) and "unsteady" not in forces_note(sphere)
    assert "unsteady" in forces_note(dict(sphere, cl_swing=0.03))


def test_a_repeating_swing_ends_the_run_but_stays_unsteady():
    """A plate across the flow swings about a mean that is fixed within 300 iterations. It used
    to run on to the iteration cap, an hour and a half on one core."""
    swing = _history(lambda i: 1.63 + 0.05 * math.sin(i / 16.0),
                     cl=lambda i: 0.05 * math.sin(i / 30.0), n=600)
    assert swing.repeating() and not swing.settled()
    assert swing.tail()["steady"] is False
    assert swing.tail()["cd"] == pytest.approx(1.63, rel=5e-3)
    # Neither a drag that still creeps under its swing nor a lift that does.
    assert not _history(lambda i: 1.6 + 5e-5 * i + 0.05 * math.sin(i / 16.0), n=600).repeating()
    assert not _history(lambda i: 0.1 + 0.01 * math.sin(i / 16.0),
                        cl=lambda i: 0.2 + 5e-5 * i, n=600).repeating()


def test_a_run_that_was_stopped_as_settled_stays_settled():
    """The solver does a few more iterations after it is told to stop. A borderline value could
    then flip the verdict: "forces did not settle (drag swings 0 % peak to peak)"."""
    h = _history(lambda i: 1.239, cl=lambda i: 2.4e-3 * (i % 2), n=201)
    assert h.settled()
    for _ in range(4):
        h.add("cd", 1.239)
        h.add("cl", 4e-3)
    assert not h.settled()
    assert h.tail(stopped=True)["steady"]


def test_mesh_error_bounds_first_order_convergence():
    """f(h) = f0 + c h^p sampled at h and 1.5 h: exact for p = 1, never too small above it."""
    from services.sim.foam_post import mesh_error

    for order in (1.0, 1.5, 2.0):
        def f(h):
            return 1.05 + 0.3 * h ** order
        true_error = abs(f(0.4) - 1.05)
        assert mesh_error(f(0.4), f(0.6), 1.5) >= true_error * (1 - 1e-9), order


def test_solver_log_drives_the_stop_and_rejects_nonfinite_forces():
    from services.sim.openfoam import History, _solve_line

    case = Path(tempfile.mkdtemp())
    info = foam_case.build_case(str(case), _sphere_stl(50.0), speed_mps=1.5)
    state = {"converged": False, "last_time": None, "invalid_output": None, "stopping": False,
             "settled": False}
    out = {}
    parse = _solve_line(lambda *_a, **_k: None, info, 1.0, state, History(), 0, 100, out)
    for i in range(1, 260):
        for line in (f"Time = {i}", "    Cd:       0.41\t0.35\t0.06", "    Cl:       0.0\t0\t0"):
            parse(line)
    assert "stopAt          writeNow;" in (case / "system" / "controlDict").read_text()
    parse("    patch part y+ : min = 0.1, max = 2, average = 0.9")
    assert out["y_plus"] == (0.1, 2.0, 0.9)
    assert state["invalid_output"] is None
    parse("    Cd:       nan")
    assert "non-finite" in state["invalid_output"]


def test_a_vanished_part_is_detected():
    from services.sim.openfoam import wall_faces

    case = Path(tempfile.mkdtemp())
    poly = case / "constant" / "polyMesh"
    poly.mkdir(parents=True)
    (poly / "boundary").write_text(
        "1\n(\n    inlet\n    {\n        type patch;\n        nFaces          400;\n    }\n)\n")
    assert wall_faces(case) == 0
    for rank, faces in ((0, 120), (1, 30)):
        d = case / f"processor{rank}" / "constant" / "polyMesh"
        d.mkdir(parents=True)
        (d / "boundary").write_text(
            f"    part\n    {{\n        type wall;\n        inGroups 1(wall);\n"
            f"        nFaces          {faces};\n        startFace 9;\n    }}\n")
    assert wall_faces(case) == 150


def test_cht_stops_only_when_heat_balances_and_temperatures_stand_still():
    from services.sim.foam_runner import FoamError
    from services.sim.openfoam import CHTState, _cht_line

    def feed(heat, peak, n=300):
        case = Path(tempfile.mkdtemp())
        (case / "system").mkdir()
        (case / "system" / "controlDict").write_text("stopAt          endTime;\n")
        state = CHTState(("board", "chip"), 5.0, 293.15)
        parse = _cht_line(lambda *_a, **_k: None, 1000, state, str(case))
        for i in range(1, n):
            for line in (f"Time = {i}", "Solving for fluid region fluid", "Min/max T:293.15 320",
                         "Solving for solid region board", f"Min/max T:300 {peak(i)}",
                         "Solving for solid region chip", f"Min/max T:300 {peak(i) + 5}",
                         f"min/max/integ(fluid_to_board) = 1, 2, {heat * 0.4}",
                         f"min/max/integ(fluid_to_chip) = 1, 2, {heat * 0.6}"):
                parse(line)
        return state, "writeNow" in (case / "system" / "controlDict").read_text()

    state, stopped = feed(5.0, lambda i: 330.0 - 20.0 * math.exp(-i / 20.0))
    assert stopped
    state.require_steady(1000)
    state, stopped = feed(4.0, lambda i: 330.0)            # a fifth of the heat is missing
    assert not stopped
    with pytest.raises(FoamError, match="4 W leaves"):
        state.require_steady(1000)
    state, stopped = feed(5.0, lambda i: 300.0 + 0.1 * i)  # still warming up
    assert not stopped
    with pytest.raises(FoamError, match="not steady"):
        state.require_steady(1000)


# ---------------------------------------------------------------------------
# the solver itself, against an exact solution
# ---------------------------------------------------------------------------

def test_laminar_plate_friction_matches_blasius():
    """Mean friction of a flat plate at Re 1e4, second-order boundary-layer theory:
    1.328/sqrt(Re) + 2.67/Re^(7/8). It holds only if the turbulence model and the wall
    treatment both stay quiet in a laminar flow. Tests run with a private HOME, so point
    CHUDWARE_OPENFOAM at the install to run this one."""
    r = get_runner()
    if r is None or not r.available():
        pytest.skip("OpenFOAM is not installed")
    from benchmarks.openfoam.flat_plate import friction

    exact = 1.328 / math.sqrt(1e4) + 2.67 / 1e4 ** 0.875
    assert friction(1e4, 1.0) == pytest.approx(exact, rel=0.05)


def test_solver_starts_from_a_moving_stream(tmp_path):
    """potentialFoam used to leave the air almost at rest: it was given no potential field, and
    the one it derived let the stream leak out through the open sides."""
    r = get_runner()
    if r is None or not r.available():
        pytest.skip("OpenFOAM is not installed")
    from benchmarks.openfoam.flat_plate import write_plate

    write_plate(tmp_path, 1e4, 1.0)
    control = tmp_path / "system" / "controlDict"
    control.write_text(re.sub(r"writeFormat\s+\w+", "writeFormat ascii", control.read_text()))
    r.run(str(tmp_path), "blockMesh")
    r.run(str(tmp_path), "potentialFoam")
    field = (tmp_path / "0" / "U").read_text().split("internalField")[1].split("boundaryField")[0]
    speeds = [float(v) for v in re.findall(r"^\((\S+) ", field, re.M)]
    assert sorted(speeds)[len(speeds) // 2] == pytest.approx(1.0, abs=0.02)


def test_result_of_a_run_on_two_processes_has_the_part(tmp_path):
    """The part is meshed inside the processor folders, so the undivided mesh never has it. The
    reader then left it out, and every finished run on two or more processes failed."""
    from benchmarks.openfoam.flat_plate import write_plate
    from services.sim.foam_post import _read_case

    r = get_runner()
    if r is None or not r.available():
        pytest.skip("OpenFOAM is not installed")
    write_plate(tmp_path, 1e4, 1.0, iters=3)
    foam_case._write_decompose(tmp_path, 2)
    r.run(str(tmp_path), "blockMesh")
    r.run(str(tmp_path), "simpleFoam")
    whole, patches = _read_case(str(tmp_path), expected_time=3.0)
    expected = patches["part"].n_cells, whole.n_cells, set(patches)

    r.run(str(tmp_path), "decomposePar", ["-latestTime"])
    shutil.rmtree(tmp_path / "3")
    mesh = tmp_path / "system" / "blockMeshDict"        # the bare box, as the tunnel leaves it
    mesh.write_text(mesh.read_text().replace("part { type wall;", "floor { type patch;"))
    r.run(str(tmp_path), "blockMesh")
    split, patches = _read_case(str(tmp_path), expected_time=3.0, parallel=True)
    assert (patches["part"].n_cells, split.n_cells) == expected[:2]
    assert "U" in split.point_data and "p" in patches["part"].point_data
    assert "wall" not in patches                        # the group would repeat the part


def test_overlay_keeps_the_solvers_own_wall_values(tmp_path, monkeypatch):
    """A block with stagnation pressure on its front and a suction peak of Cp -8 on one wall face
    in 2400. The range used to stop at the 1st percentile, and the field was sampled at the 8
    vertices of the block's STL, so neither value reached the legend, the probe or the peak."""
    import numpy as np
    import pyvista as pv
    from services.sim import foam_post
    from services.sim.tessellate import read_aicm

    stl = str(tmp_path / "block.stl")
    trimesh.creation.box((40.0, 40.0, 40.0)).export(stl)
    info = foam_case.build_case(str(tmp_path / "case"), stl, speed_mps=10.0)
    q = 0.5 * 10.0 ** 2
    half = 0.02
    # Air mesh faces point into the part.
    wall = pv.Box((-half, half) * 3, level=19, quads=True)
    wall.flip_faces(inplace=True)
    centre = wall.cell_centers().points
    cp = np.where(centre[:, 0] < -half * 0.999, 1.0, -0.3)
    peak = int(np.argmin(np.linalg.norm(centre - [-0.015, half, 0.001], axis=1)))
    cp[peak] = -8.0
    wall.cell_data["p"] = cp * q
    internal = pv.PointSet(np.zeros((1, 3)))
    internal.point_data["U"] = np.array([[10.0, 0.0, 0.0]])
    monkeypatch.setattr(foam_post, "_read_case", lambda *_a, **_k: (internal, {"part": wall}))
    monkeypatch.setattr(foam_post, "parse_forces", lambda *_a, **_k: (0.0, 0.0, 0.0))
    monkeypatch.setattr(foam_post, "_streamlines", lambda *_a: ([], [], None))
    result = foam_post.postprocess(str(tmp_path), info, dict(
        cd=1.0, cl=0.0, cd_swing=0.0, cl_swing=0.0, steady=True, window=100, last_time=200.0,
        ranks=1, notes=[], cells=1000, y_plus=(1.0, 2.0, 3.0), layer_coverage=1.0, residual=1e-4),
        {"cd": 1.1, "cl": 0.0, "cells": 1060, "cd_swing": 0.0, "cl_swing": 0.0, "residual": 1e-4})
    # The check mesh has as many cells as the reported one, so the two say nothing about the
    # mesh: a plate across the flow once got +/- 0.26 from such a pair, with 25 % to explain.
    assert result.cd_mesh_error == -1.0 and result.cd_error == result.cd_model_error > 0.0
    assert any("No mesh error could be estimated" in note for note in result.solver_notes)
    assert (result.cp_min, result.cp_max) == pytest.approx((-8.0, 1.0))

    shown = read_aicm(Path(result.overlay_path).read_bytes())
    field, body = shown["scalars"][0], shown["bodies"][0]
    values = np.asarray(field["values"])
    corners = np.asarray(body["pos"]).reshape(-1, 3)
    assert (field["vmin"], field["vmax"]) == pytest.approx((-8.0, 1.0))
    # The probe reads the peak where it is, and stagnation pressure in the middle of the front.
    low = corners[values < -7.9]
    assert np.linalg.norm(low.mean(axis=0) - info.case_m_to_world_mm(centre[peak])[0]) < 1.0
    front = corners[:, 0] < -19.99
    assert np.count_nonzero(values[front] > 0.99) >= 2400
    # Lit from outside: the drawn triangles face away from the block.
    a, b, c = corners[0::3], corners[1::3], corners[2::3]
    assert (np.einsum("ij,ij->i", np.cross(b - a, c - a), a + b + c) > 0).all()


def test_meshed_share_counts_an_overlap_once(tmp_path):
    """A chip sunk 0.2 mm into its board is fully meshed although the board owns the overlap;
    the same chip meshed too low is not."""
    import numpy as np
    import pyvista as pv
    from services.sim.foam_post import _meshed_share

    surfaces = tmp_path / "constant" / "triSurface"
    surfaces.mkdir(parents=True)
    trimesh.creation.box(bounds=[[0, 0, 0], [20, 20, 1.6]]).export(surfaces / "board.stl")
    trimesh.creation.box(bounds=[[5, 5, 1.4], [10, 10, 2.6]]).export(surfaces / "chip.stl")

    def cells(size, height, at):
        n = [int(round(v / 0.2)) for v in (size, size, height)]
        grid = pv.ImageData(dimensions=[v + 1 for v in n], spacing=(0.2,) * 3, origin=at)
        return grid, np.full(grid.n_cells, 0.2 ** 3)

    board = cells(20.0, 1.6, (0, 0, 0))
    good = _meshed_share(str(tmp_path), ("board", "chip"), [board, cells(5.0, 1.0, (5, 5, 1.6))])
    assert good == pytest.approx({"board": 1.0, "chip": 1.0}, rel=1e-3)
    poor = _meshed_share(str(tmp_path), ("board", "chip"), [board, cells(5.0, 0.6, (5, 5, 1.6))])
    assert poor["chip"] == pytest.approx(0.8 / 1.2, rel=1e-3)


# ---------------------------------------------------------------------------
# runner availability: clean detection, clean refusal
# ---------------------------------------------------------------------------

def test_get_runner_never_raises():
    r = get_runner()
    if r is not None:
        assert isinstance(r.available(), bool)
        assert isinstance(r.version(), str)


def test_run_openfoam_tunnel_clean_refusal_when_absent():
    r = get_runner()
    if r is not None and r.available():
        pytest.skip("OpenFOAM is installed on this box; refusal path not reachable")
    from services.sim.openfoam import run_openfoam_tunnel
    stl = _sphere_stl(30.0, subdivisions=1)
    with pytest.raises(RuntimeError, match="OpenFOAM is not (available|ready yet)"):
        run_openfoam_tunnel(stl, speed_mps=5.0, preset="coarse")


if __name__ == "__main__":
    raise SystemExit(pytest.main([__file__, "-v"]))


def _wing(chord, span, thick):
    """A symmetrical 4-digit wing section, extruded across the flow."""
    import numpy as np
    x = 0.5 * (1 - np.cos(np.linspace(0, np.pi, 41)))
    y = 5 * thick * (.2969 * x ** .5 - .126 * x - .3516 * x ** 2 + .2843 * x ** 3 - .1036 * x ** 4)
    ring = np.concatenate([np.c_[x, y], np.c_[x, -y][-2:0:-1]]) * chord
    n = len(ring)
    ends = np.r_[np.c_[ring[:, 0], np.full(n, -span / 2), ring[:, 1]],
                 np.c_[ring[:, 0], np.full(n, span / 2), ring[:, 1]]]
    return trimesh.convex.convex_hull(ends)


@pytest.mark.parametrize("name", ["sphere", "cube", "wing at 0", "wing at 8", "thin wing",
                                  "short fin", "plate", "long bar", "car-sized block"])
def test_every_finer_mesh_is_finer_at_the_edges_too(name):
    """The extra levels at edges were counted anew for each preset, so a 12 % wing had 0.69 mm
    cells there on medium and 0.92 mm on fine, and the check mesh of fine was the finer one."""
    box = trimesh.creation.box
    part = {"sphere": lambda: trimesh.creation.icosphere(subdivisions=3, radius=50),
            "cube": lambda: box((100, 100, 100)), "wing at 0": lambda: _wing(100, 600, .12),
            "wing at 8": lambda: _wing(100, 600, .12), "thin wing": lambda: _wing(100, 600, .06),
            "short fin": lambda: _wing(100, 60, .10), "plate": lambda: box((4, 300, 60)),
            "long bar": lambda: box((20, 160, 20)), "car-sized block": lambda: box((1044, 389, 288)),
            }[name]()
    if name == "wing at 8":
        part.apply_transform(trimesh.transformations.rotation_matrix(math.radians(8), (0, 1, 0)))
    size = part.extents

    def cells(preset, coarsen=1.0):
        plan = foam_case.plan_mesh(part, size[1] * size[2], 40.0, 1.5e-5, preset, coarsen)
        return plan.h_surf, plan.h_surf / 2 ** (plan.level_max - plan.level)

    presets = list(foam_case._PRESETS)
    for preset in presets:
        main, check = cells(preset), cells(preset, 1.5)
        assert check == pytest.approx([1.5 * h for h in main])      # surface and edge alike
    for lower, higher in zip(presets, presets[1:]):
        assert cells(higher)[1] < 0.75 * cells(lower)[1], (lower, higher)

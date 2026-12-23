"""The openEMS seam without openEMS: the case files, the far field, the waveguide model. Live runs at the end.

The live tests run where the program is found; ``CHUDWARE_OPENEMS`` names it for a sandboxed test run.
"""
from __future__ import annotations

import math
import os
import struct
import subprocess
import sys
import time
import xml.etree.ElementTree as ET
from pathlib import Path

import numpy as np
import pytest

from services.sim.em import openems
from services.sim.em.adapters import EmSolverError
from services.sim.em.openems_adapter import OpenEmsAdapter

live = pytest.mark.skipif(not openems.status()["installed"], reason="openEMS is not installed")


def _iris(path, opening=12.0, thick=2.0, z=20.0, inside_out=False):
    """Two posts of metal that leave ``opening`` mm of a WR-90 guide free."""
    side, triangles = (22.86 - opening) / 2, []
    for x0, x1 in ((-1, side), (22.86 - side, 23.86)):
        corner = [(x, y, zz) for zz in (z, z + thick) for y in (-1, 11.16) for x in (x0, x1)]
        for a, b, c, d in ((0, 2, 3, 1), (4, 5, 7, 6), (0, 1, 5, 4), (2, 6, 7, 3), (0, 4, 6, 2), (1, 3, 7, 5)):
            triangles += [(corner[a], corner[b], corner[c]), (corner[a], corner[c], corner[d])]
    with open(path, "wb") as f:
        f.write(b"\0" * 80 + struct.pack("<I", len(triangles)))
        for t in triangles:
            f.write(struct.pack("<12fH", 0, 0, 0, *np.ravel(t[::-1] if inside_out else t), 0))
    return str(path)


# ------------------------------------------------------------------ far field


@pytest.mark.parametrize("spelling", ("{:.0f}", "{:.6f}"), ids=("Linux", "Windows"))
def test_field_records_are_found_under_either_name(tmp_path, spelling, capfd):
    """The Windows build writes f=2450000000.000000, so no antenna could be read back there."""
    from vtkmodules.util.numpy_support import numpy_to_vtk
    from vtkmodules.vtkCommonDataModel import vtkRectilinearGrid
    from vtkmodules.vtkIOXML import vtkXMLRectilinearGridWriter

    def write(name, value):
        grid = vtkRectilinearGrid()
        grid.SetDimensions(2, 3, 1)
        for put, axis in ((grid.SetXCoordinates, [0.0, 1.0]), (grid.SetYCoordinates, [0.0, 1.0, 2.0]),
                          (grid.SetZCoordinates, [0.0])):
            put(numpy_to_vtk(np.array(axis), deep=True))
        grid.GetPointData().AddArray(numpy_to_vtk(np.full((6, 3), value), deep=True))
        writer = vtkXMLRectilinearGridWriter()
        writer.SetFileName(str(tmp_path / name))
        writer.SetInputData(grid)
        writer.Write()

    tones = (2_450_000_000, 2_450_100_000)
    for size, hz in enumerate(tones, 1):
        for index in range(6):
            for name in ("surface_e", "surface_h"):
                write(f"{name}_{index}_f={spelling.format(hz)}_abs.vtr", float(size))
                write(f"{name}_{index}_f={spelling.format(hz)}_arg.vtr", math.pi / 2)
    first, second = openems._read_faces(tmp_path, (None, None, tones))
    assert len(first) == 6 and np.allclose(first[0][3], 1j) and np.allclose(second[5][4], 2j)

    (tmp_path / f"surface_h_5_f={spelling.format(tones[0])}_abs.vtr").write_text("damaged")
    (tmp_path / f"surface_e_0_f={spelling.format(tones[1])}_abs.vtr").unlink()
    for wanted, record in ((tones[:1], "surface_h_5"), (tones[1:], "surface_e_0")):
        with pytest.raises(openems.OpenEmsError, match=record):
            openems._read_faces(tmp_path, (None, None, wanted))
    assert capfd.readouterr() == ("", "")  # VTK used to print its own error block


def test_far_field_of_a_short_dipole():
    """Exact fields of an ideal dipole (Balanis 4.2) on a box: 1.5 in directivity, eta (kIl)^2 / 12 pi in watts."""
    hz, moment = 1e9, 0.01
    k = 2 * math.pi * hz / openems.C0
    faces = []
    ticks = np.linspace(-0.1, 0.1, 41)
    for axis in range(3):
        for side in (0, 1):
            axes = [ticks, ticks, ticks]
            axes[axis] = np.array([(-0.1, 0.1)[side]])
            x, y, z = np.meshgrid(*axes, indexing="ij")
            r = np.sqrt(x * x + y * y + z * z)
            cos, sin, phi = z / r, np.hypot(x, y) / r, np.arctan2(y, x)
            wave = moment * np.exp(-1j * k * r)
            near = 1 + 1 / (1j * k * r)
            h_phi = 1j * k * wave * sin / (4 * math.pi * r) * near
            e_r = openems.ETA0 * wave * cos / (2 * math.pi * r * r) * near
            e_t = 1j * openems.ETA0 * k * wave * sin / (4 * math.pi * r) * (near - 1 / (k * r) ** 2)
            e = np.stack([(e_r * sin + e_t * cos) * np.cos(phi), (e_r * sin + e_t * cos) * np.sin(phi),
                          e_r * cos - e_t * sin], -1)
            h = np.stack([-h_phi * np.sin(phi), h_phi * np.cos(phi), 0 * h_phi], -1)
            faces.append((axis, side, axes, e, h))
    out = openems.far_field(faces, hz)
    exact = openems.ETA0 * (k * moment) ** 2 / (12 * math.pi)
    assert 10 ** (out["directivity_dbi"] / 10) == pytest.approx(1.5, rel=0.003)
    assert out["peak_theta_deg"] == 90
    assert out["radiated_w"] == pytest.approx(exact, rel=0.003)
    assert out["sphere_w"] == pytest.approx(exact, rel=0.003)


# ------------------------------------------------------------------ case files


def test_the_case_file_says_what_was_asked(tmp_path):
    case = openems.Case(10e9, 2e9, ["PEC"] * 4 + ["PML_8"] * 2, background_er=2.2)
    case.lines = [np.arange(4.0)] * 3
    case.lumped_port("feed", (1, 1, 0), (2, 1, 1), 50.0)
    case.write(tmp_path / "case.xml")
    root = ET.parse(tmp_path / "case.xml").getroot()
    # openEMS reads "PML_=8" as no absorber at all, without a word.
    assert root.find("FDTD/BoundaryCond").attrib == dict(xmin="PEC", xmax="PEC", ymin="PEC", ymax="PEC",
                                                         zmin="PML_8", zmax="PML_8")
    space = root.find("ContinuousStructure")
    assert float(space.find("BackgroundMaterial").get("Epsilon")) == 2.2
    assert float(space.find("RectilinearGrid").get("DeltaUnit")) == 1e-3
    assert float(space.find("Properties/LumpedElement").get("R")) == 50.0


def test_mesh_lines_pass_through_their_anchors():
    lines = openems.graded_lines([0.0, 3.0, 20.0], [2.0, 0.1, 2.0], 2.0)
    step = np.diff(lines)
    assert {0.0, 3.0, 20.0} <= set(lines.tolist())
    assert step.max() <= 2.0 and step.min() >= 0.05
    assert np.max(step[1:] / step[:-1]) < 1.6 and np.max(step[:-1] / step[1:]) < 1.6


def test_a_missing_or_broken_program_is_named(monkeypatch, tmp_path):
    monkeypatch.setenv("CHUDWARE_OPENEMS", str(tmp_path))
    assert openems.status()["installed"] is False
    assert "CHUDWARE_OPENEMS" in openems.status()["detail"]
    with pytest.raises(openems.OpenEmsError):
        case = openems.Case(1e9, 1e8, ["PEC"] * 6)
        case.lines = [np.arange(4.0)] * 3
        case.run()


# ------------------------------------------------------------------ waveguide model


def test_the_ports_are_the_requested_length_apart():
    plan = OpenEmsAdapter().build_plan({"standard": "WR-90", "length_mm": 50.0, "f_start_ghz": 8, "f_stop_ghz": 12})
    z = np.array(plan["mesh"]["z"])
    assert [port["plane_z_mm"] for port in plan["ports"]] == [0.0, 50.0]
    assert {0.0, 50.0, plan["ports"][0]["source_z_mm"]} <= set(z.tolist())
    # Source and planes stand clear of the absorbing layers.
    assert z[openems.PML_CELLS] < plan["ports"][0]["source_z_mm"] < 0.0
    assert z[-1 - openems.PML_CELLS] > 50.0


@pytest.mark.parametrize("inside_out", (False, True))
def test_metal_gets_a_mesh_line_just_inside_each_face(tmp_path, inside_out):
    """openEMS leaves out an edge that lies exactly on the face of an STL body."""
    path = _iris(tmp_path / "iris.stl", inside_out=inside_out)
    plan = OpenEmsAdapter().build_plan({"standard": "WR-90", "length_mm": 42.0, "f_start_ghz": 8, "f_stop_ghz": 12,
                                        "geometry": {"stl_path": path}})
    x, z = (np.array(plan["mesh"][axis]) for axis in "xz")
    for lines, face, out in ((x, 5.43, 1), (x, 17.43, -1), (z, 20.0, -1), (z, 22.0, 1)):
        depth = (face - lines) * out
        assert 0 < depth[depth > 0].min() < 0.002, face
    assert plan["geometry"][0]["sloped_share"] == 0.0


def test_a_sweep_through_cutoff_is_refused():
    adapter = OpenEmsAdapter()
    plan = adapter.build_plan({"standard": "WR-90", "f_start_ghz": 5.0, "f_stop_ghz": 12.0})
    with pytest.raises(EmSolverError, match="cutoff"):
        adapter._execute(plan)


# ------------------------------------------------------------------ live


@live
@pytest.mark.parametrize("er, band", ((1.0, (8.0, 12.0)), (2.2, (5.4, 8.1))))
def test_live_guide_against_theory(er, band):
    """exp(-j beta L) over the requested length, filled or not (Pozar 3.3)."""
    out = OpenEmsAdapter().driven({
        "waveguide": {"shape": "rectangular", "a_mm": 22.86, "b_mm": 10.16, "eps_r": er}, "length_mm": 50.0,
        "f_start_ghz": band[0], "f_stop_ghz": band[1], "n_freq": 21})
    f = np.array(out["freq_ghz"]) * 1e9
    s11, s21 = (np.array(out[key]) @ [1, 1j] for key in ("s11", "s21"))
    beta = np.sqrt((2 * np.pi * f / openems.C0) ** 2 * er - (np.pi / 0.02286) ** 2)
    assert out["solver_detail"]["settled"]
    assert abs(s21 - np.exp(-1j * beta * 0.05)).max() < 0.012
    assert abs(s11).max() < 0.01


@live
def test_live_iris_against_mode_matching(tmp_path):
    """|S21| of a 12 mm opening 2 mm thick at 10 GHz is 0.6476 by mode matching
    (benchmarks/electromagnetics/openems_checks.py, ``iris_exact``)."""
    out = OpenEmsAdapter().driven({"standard": "WR-90", "length_mm": 42.0, "f_start_ghz": 8.0, "f_stop_ghz": 12.0,
                                   "n_freq": 41, "geometry": {"stl_path": _iris(tmp_path / "iris.stl")}})
    s11, s21 = (np.array(out[key]) @ [1, 1j] for key in ("s11", "s21"))
    assert abs(s21[20]) == pytest.approx(0.6476, abs=0.012)
    assert abs(abs(s11) ** 2 + abs(s21) ** 2 - 1).max() < 0.005


@pytest.mark.skipif(os.name == "nt", reason="uses a shell script as the solver")
def test_sim_cancel_ends_the_solver(tmp_path, monkeypatch):
    """A simulation handed to a job could not be stopped: the job did not say which process was its own."""
    from services.mcp import cad_common, cad_sim_tools

    solver = tmp_path / "openEMS"
    solver.write_text("#!/bin/sh\nexec sleep 60\n")
    solver.chmod(0o755)
    monkeypatch.setattr(openems, "find", lambda: str(solver))
    case = openems.Case(1e9, 1e8, ["PEC"] * 6)
    case.lines = [[0.0, 1.0, 2.0]] * 3
    progress = {}

    def solve():
        with openems.cancellable(progress):
            return case.run(60)

    job_id = cad_common._start_job("antenna_fullwave", solve, progress)

    def wait_for(ready):
        for _ in range(500):
            if ready(cad_sim_tools._thread_job(job_id)):
                return
            time.sleep(0.02)
        pytest.fail("timed out")

    wait_for(lambda job: job["progress"].get("solver_pid"))
    reply = cad_sim_tools._thread_job_cancel(cad_sim_tools._thread_job(job_id))
    wait_for(lambda job: job["state"] != "running")
    job = cad_sim_tools._thread_job(job_id)
    assert reply["ok"] and "was cancelled" in job["error"] and "solver_pid" not in job["progress"]
    with pytest.raises(ProcessLookupError):
        os.kill(reply["pid"], 0)


@pytest.mark.skipif(os.name == "nt", reason="uses a shell script as the solver")
def test_the_solver_does_not_outlive_chudware(tmp_path):
    """A run handed to a background thread used to go on computing after the program had exited."""
    solver = tmp_path / "openEMS"
    solver.write_text(f"#!/bin/sh\necho $$ > {tmp_path}/pid\nexec sleep 60\n")
    solver.chmod(0o755)
    code = """
import threading, time, pathlib, sys
from services.sim.em import openems
openems.find = lambda: sys.argv[1]
case = openems.Case(1e9, 1e8, ["PEC"] * 6)
case.lines = [[0.0, 1.0, 2.0]] * 3
progress = {}
def solve():
    with openems.cancellable(progress):
        case.run(60)
threading.Thread(target=solve, daemon=True).start()
pid = pathlib.Path(sys.argv[1]).with_name("pid")
while not (progress and pid.exists() and pid.read_text().strip()):
    time.sleep(0.02)
"""
    subprocess.run([sys.executable, "-c", code, str(solver)], check=True, timeout=30,
                   cwd=Path(__file__).resolve().parents[3], env={**os.environ, "TMPDIR": str(tmp_path)})
    assert not list(tmp_path.glob("chudware_em_*"))
    pid = int((tmp_path / "pid").read_text())
    with pytest.raises(ProcessLookupError):
        for _ in range(100):  # the system needs a moment to clear a killed process away
            os.kill(pid, 0)
            time.sleep(0.05)

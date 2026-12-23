"""Offline tests for the OpenFOAM case generator + post-parser.

These do NOT require an OpenFOAM install — they cover geometry math (frontal area, the
world<->case transform, Reynolds, domain files) and force-coefficient parsing.  A live
end-to-end solve is exercised by tools/foam_validation.py (Phase 3, needs OpenFOAM).
"""

from __future__ import annotations

import math
import tempfile
from pathlib import Path

import numpy as np
import trimesh
import pytest

from services.sim import foam_case
from services.sim import foam_post


def _sphere_stl(r=50.0):
    m = trimesh.creation.icosphere(subdivisions=3, radius=r)
    p = Path(tempfile.mkdtemp()) / "sphere.stl"
    m.export(str(p))
    return str(p), m


def test_frontal_area_sphere():
    _, m = _sphere_stl(50.0)
    a = foam_case._projected_area_mm2(m)
    true = math.pi * 50.0 ** 2
    # The silhouette of the 1280-facet sphere itself is 0.6 % under pi r^2.
    assert abs(a - true) / true < 0.007


def test_build_case_files_and_physics():
    stl, _ = _sphere_stl(50.0)
    case = tempfile.mkdtemp()
    info = foam_case.build_case(case, stl, direction=(1, 0, 0), speed_mps=10.0,
                                preset="coarse",
                                fluid={"density_kgm3": 1.225, "kinematic_visc_m2s": 1.5e-5})
    # Reynolds = U * L / nu ; L = 100mm = 0.1m -> 10*0.1/1.5e-5
    assert abs(info.reynolds - 10 * 0.1 / 1.5e-5) / info.reynolds < 1e-6
    assert abs(info.char_len_m - 0.1) < 1e-6
    for f in ["system/blockMeshDict", "system/snappyHexMeshDict", "system/controlDict",
              "system/fvSchemes", "system/fvSolution", "constant/transportProperties",
              "constant/turbulenceProperties", "constant/triSurface/part.stl",
              "0/U", "0/p", "0/k", "0/omega", "0/nut"]:
        assert (Path(case) / f).exists(), f"missing {f}"


def test_world_case_transform_roundtrip():
    stl, _ = _sphere_stl(30.0)
    info = foam_case.build_case(tempfile.mkdtemp(), stl, direction=(0, 1, 0), speed_mps=5.0)
    pts = np.array([[10.0, -20.0, 5.0], [0.0, 0.0, 0.0], [-15.0, 7.0, 22.0]])
    back = info.case_m_to_world_mm(info.world_mm_to_case_m(pts))
    assert np.allclose(back, pts, atol=1e-6)


def test_parse_resolved_forces_and_reject_stale_output():
    d = Path(tempfile.mkdtemp())
    dat = d / "postProcessing" / "forces" / "0" / "force.dat"
    dat.parent.mkdir(parents=True)
    dat.write_text(
        "# Time forces(pressure viscous porous) moment\n"
        "1 ((1 2 3) (0.1 0.2 0.3) (0.01 0.02 0.03)) "
        "((0 0 0) (0 0 0) (0 0 0))\n"
        "2 ((4 5 6) (0.4 0.5 0.6) (0.04 0.05 0.06)) "
        "((0 0 0) (0 0 0) (0 0 0))\n"
    )
    drag, side, lift = foam_post.parse_forces(str(d), expected_time=2.0)
    assert drag == pytest.approx(4.44)
    assert side == pytest.approx(5.55)
    assert lift == pytest.approx(6.66)
    with pytest.raises(ValueError, match="stale"):
        foam_post.parse_forces(str(d), expected_time=3.0)
    with dat.open("a") as stream:
        stream.write("3 ((nan 0 0) (0 0 0) (0 0 0)) "
                     "((0 0 0) (0 0 0) (0 0 0))\n")
    with pytest.raises(ValueError, match="latest"):
        foam_post.parse_forces(str(d))

def test_parse_resolved_forces_flat_v2412():
    d = Path(tempfile.mkdtemp())
    dat = d / "postProcessing" / "forces" / "0" / "force.dat"
    dat.parent.mkdir(parents=True)
    dat.write_text(
        "# Time total_x total_y total_z pressure_x pressure_y pressure_z "
        "viscous_x viscous_y viscous_z\n"
        "1 1.1 2.2 3.3 1 2 3 0.1 0.2 0.3\n"
        "2 4.4 5.5 6.6 4 5 6 0.4 0.5 0.6\n"
    )
    drag, side, lift = foam_post.parse_forces(str(d), expected_time=2.0)
    assert drag == pytest.approx(4.4)
    assert side == pytest.approx(5.5)
    assert lift == pytest.approx(6.6)


def test_build_thermal_case():
    stl, _ = _sphere_stl(50.0)
    case = tempfile.mkdtemp()
    info = foam_case.build_case(case, stl, speed_mps=5.0, preset="coarse",
                                thermal={"enabled": True, "inlet_temp_c": 20.0,
                                         "wall_mode": "power", "wall_power_w": 50.0})
    assert info.thermal and info.app == "buoyantSimpleFoam"
    for f in ["constant/thermophysicalProperties", "constant/g", "0/T", "0/p_rgh", "0/alphat"]:
        assert (Path(case) / f).exists(), f"missing {f}"


def test_case_rejects_invalid_setup_before_writing_solver_files():
    stl, _ = _sphere_stl(20.0)
    for kwargs in (
        {"speed_mps": 0.0},
        {"direction": (0.0, 0.0, 0.0)},
        {"fluid": {"density_kgm3": -1.0, "kinematic_visc_m2s": 1.5e-5}},
        {"preset": "unknown"},
        {"thermal": {"enabled": True, "inlet_temp_c": -300.0,
                     "wall_mode": "temp", "wall_temp_c": 20.0}},
        {"max_iters": 0},
    ):
        with pytest.raises(ValueError):
            foam_case.build_case(tempfile.mkdtemp(), stl, **kwargs)


# --------------------------------------------------------------------------- domain and mesh

def _plan(extents, speed, **kwargs):
    p = Path(tempfile.mkdtemp()) / "box.stl"
    trimesh.creation.box(extents=extents).export(str(p))
    case = tempfile.mkdtemp()
    info = foam_case.build_case(case, str(p), speed_mps=speed, **kwargs)
    return Path(case), info


def test_domain_is_wide_enough_for_free_air_drag():
    """Solid blockage raises the speed past the part. The usual wind-tunnel correction for a
    bluff body (Maskell, ARC R&M 3400) is Cd_free = Cd / (1 + 2.5 * blockage * Cd), so keeping it
    under 2 % for a cube (Cd 1.05) takes a blockage below 0.8 %. The old box gave 11 %, and
    read 1.62."""
    for extents in ((100, 100, 100), (100, 600, 12), (1000, 100, 100), (4, 100, 100)):
        _case, info = _plan(extents, 10.0)
        lo, hi = info.mesh.box_min, info.mesh.box_max
        blockage = extents[1] * extents[2] * 1e-6 / ((hi - lo)[1] * (hi - lo)[2])
        assert blockage < 0.008, (extents, blockage)
        assert info.mesh.blockage == pytest.approx(blockage, rel=0.01)


def test_flat_faces_never_lie_on_grid_planes():
    """snappyHexMesh cuts no cell when a face lies exactly between two of them, and the part
    vanishes: that was a cube on the 1.5x coarser grid."""
    for coarsen in (1.0, 1.5):
        for preset in ("coarse", "medium", "fine"):
            _case, info = _plan((100, 100, 100), 1.5, preset=preset, coarsen=coarsen)
            plan = info.mesh
            for face in (-0.05, 0.05):
                cells = (face - plan.box_min) / plan.h_surf
                off_plane = np.abs(cells - np.round(cells))
                assert off_plane.min() > 0.02, (preset, coarsen, off_plane)


def test_wall_cell_follows_the_flat_plate_boundary_layer():
    """y+ of the wall cell from Schlichting's friction line. At wind-tunnel-model Reynolds
    numbers the wall is resolved; at high ones it stays inside the range where the wall
    treatment was measured on a flat plate (benchmarks/openfoam/flat_plate.py)."""
    for speed, top in ((1.5, 1.5), (15.0, 10.0), (150.0, 100.0)):
        _case, info = _plan((100, 100, 100), speed)
        re_l = speed * 0.1 / 1.5e-5
        u_tau = speed * math.sqrt(0.5 * 0.0592 * re_l ** -0.2)
        y_plus = 0.5 * info.mesh.first_cell * u_tau / 1.5e-5
        assert 0.1 < y_plus < top, (speed, y_plus)


def test_free_stream_is_clean_air():
    """Free-stream eddy viscosity must not swamp the molecular one: at 5 % turbulence and a
    tunnel-sized length scale it was 2300 times larger at Re 1e6, a different fluid."""
    case, info = _plan((100, 100, 100), 150.0)

    def value(field):
        text = (case / "0" / field).read_text()
        return float(text.split("internalField   uniform ")[1].split(";")[0])

    assert value("k") / value("omega") < 5.0 * info.nu_m2s
    assert math.sqrt(value("k") / 1.5) / 150.0 < 0.01


def test_fluid_properties_are_used_or_refused():
    assert foam_case.fluid_properties(
        {"density_kgm3": 1000.0, "kinematic_visc_m2s": 1e-6})["density_kgm3"] == 1000.0
    # {"nu", "rho"} used to be ignored, so water silently ran as air.
    with pytest.raises(ValueError, match="unknown fluid"):
        foam_case.fluid_properties({"nu": 1e-6, "rho": 1000.0})
    _case, info = _plan((10, 10, 10), 1.0, fluid={"density_kgm3": 1000.0,
                                                 "kinematic_visc_m2s": 1e-6})
    assert info.reynolds == pytest.approx(1.0 * 0.01 / 1e-6)


# --------------------------------------------------------------------------- heat transfer

def _thermo_number(case: Path, key: str) -> float:
    text = (case / "constant" / "thermophysicalProperties").read_text()
    return float(text.split(f" {key} ")[1].split(";")[0])


def test_heated_air_has_the_requested_density_and_viscosity():
    """Ideal gas (p = rho R T, R = 8314.46/28.96) and Sutherland's law, inverted by hand."""
    thermal = {"enabled": True, "inlet_temp_c": 40.0, "wall_mode": "temp", "wall_temp_c": 90.0}
    case, _info = _plan((50, 50, 50), 2.0, thermal=thermal,
                        fluid={"density_kgm3": 1.1, "kinematic_visc_m2s": 1.7e-5})
    t = 313.15
    p = float((case / "0" / "p").read_text().split("internalField   uniform ")[1].split(";")[0])
    assert p / (8314.46 / 28.96 * t) == pytest.approx(1.1, rel=1e-4)
    mu = _thermo_number(case, "As") * math.sqrt(t) / (1.0 + _thermo_number(case, "Ts") / t)
    assert mu / 1.1 == pytest.approx(1.7e-5, rel=1e-4)


def test_heated_water_is_not_modelled_as_a_gas():
    thermal = {"enabled": True, "inlet_temp_c": 20.0, "wall_mode": "temp", "wall_temp_c": 30.0}
    case, _info = _plan((50, 50, 50), 0.1, thermal=thermal,
                        fluid={"density_kgm3": 998.0, "kinematic_visc_m2s": 1.0e-6})
    text = (case / "constant" / "thermophysicalProperties").read_text()
    assert "Boussinesq" in text and "perfectGas" not in text
    # CRC handbook, water at 20 C: cp 4.18 kJ/kgK, Pr 7.0, expansion 2.07e-4 1/K.
    assert _thermo_number(case, "Cp") == pytest.approx(4182, rel=0.01)
    assert _thermo_number(case, "Pr") == pytest.approx(7.0, rel=0.03)
    assert _thermo_number(case, "beta") == pytest.approx(2.07e-4, rel=0.02)


def test_gravity_and_displaced_air_follow_the_part_rotation():
    """Flow straight up: gravity opposes it, so in case axes it points along -X. Archimedes:
    the still air pushes the part up by rho g V, which is not a drag."""
    thermal = {"enabled": True, "inlet_temp_c": 20.0, "wall_mode": "temp", "wall_temp_c": 60.0}
    _case, info = _plan((10, 200, 200), 0.1, direction=(0, 0, 1), thermal=thermal)
    assert info.g_case == pytest.approx((-9.81, 0.0, 0.0), abs=1e-9)
    assert info.buoyancy_n == pytest.approx((1.225 * 9.81 * 4e-4, 0.0, 0.0), rel=1e-6, abs=1e-9)


def test_wall_heat_mode_applies_the_requested_total():
    thermal = {"enabled": True, "inlet_temp_c": 20.0, "wall_mode": "flux", "wall_flux_w_m2": 500.0}
    _case, info = _plan((100, 100, 100), 2.0, thermal=thermal)
    assert info.wall_power_w == pytest.approx(500.0 * 0.06)      # six faces of 0.01 m2

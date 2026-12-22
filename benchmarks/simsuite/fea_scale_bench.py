"""Signed field, unit and mode checks under a 100-fold change of length.

The same 4:2:1 bar, materials and dimensionless mesh isolate scaling errors from
remeshing. With Poisson ratio zero an axial displacement varying only with x
satisfies both the clamp and traction-free sides exactly. The full run also
refines the middle bar twice to check the axial mode's spatial convergence.
"""
from __future__ import annotations

import math
import time

import numpy as np

from services.sim.fea_thermal_transient import box_mesh


MATERIAL = {"E_mpa": 200000., "nu": 0., "yield_mpa": 250.,
            "density_g_cm3": 7.85, "k_w_mk": 50.}
PRESSURE = 20.  # MPa, inward at x=L
MODES = 8


def _bar(length, nx):
    points, tets, left, right = box_mesh(length, length / 2, length / 4, nx, nx // 2, nx // 4)
    corners = points[tets]
    reversed_tets = np.linalg.det(corners[:, 1:] - corners[:, :1]) < 0
    tets[reversed_tets] = tets[reversed_tets][:, [0, 2, 1, 3]]
    fixed = {"points": points[left].tolist(), "tol_mm": 1e-6 * length}
    end = {"points": points[right].tolist(), "tol_mm": 1e-6 * length,
           "cad_area_mm2": length**2 / 8}
    mesh = {"points": points.ravel().tolist(), "tets": tets.ravel().tolist(),
            "nodes_per_elem": 4, "material": MATERIAL}
    return points, mesh, fixed, end


def _field(values, size):
    a = np.asarray(values, dtype=float)
    if a.shape != (size,) or not np.isfinite(a).all():
        raise ValueError(f"expected {size} finite field values")
    return a


def _static_errors(result, x, length):
    # Hooke's law. The moment about the origin is r_centroid cross (-pA,0,0).
    u = _field(result["displacement"], 3 * len(x)).reshape(-1, 3)
    strain = -PRESSURE / MATERIAL["E_mpa"]
    expected = np.zeros_like(u)
    expected[:, 0] = strain * x
    stress = _field(result["stress_xx"], len(x))
    load = PRESSURE * length**2 / 8
    checks = {"displacement": float(np.max(np.abs(u - expected))) / abs(strain * length),
              "stress_xx": float(np.max(np.abs(stress + PRESSURE))) / PRESSURE}
    balance = result["reactions"]
    for key, sign in (("applied", 1), ("reaction", -1)):
        force = _field(balance[key + "_force_n"], 3)
        moment = _field(balance[key + "_moment_nmm"], 3)
        checks[key + "_force"] = float(np.max(np.abs(force / load - np.array([-sign, 0, 0]))))
        checks[key + "_moment"] = float(np.max(np.abs(
            moment / (load * length) - sign * np.array([0, -1 / 8, 1 / 4]))))
    return checks


def _thermal_errors(result, x, length):
    # Steady Fourier conduction with insulated sides and a 100 K end-to-end rise.
    temperature = _field(result["temperature"], len(x))
    q = MATERIAL["k_w_mk"] * 100 / (length * 1e-3)
    flux = _field([result["flux_max_w_m2"]], 1)[0]
    return {"temperature": float(np.max(np.abs(temperature - (20 + 100 * x / length)))) / 100,
            "flux_magnitude": abs(float(flux) / q - 1)}


def _axial_mode(result, x, length):
    # u(0)=0, u'(L)=0 gives u=sin(pi*x/2L), f=sqrt(E/rho)/(4L).
    # Match by the modal assurance criterion, independent of sign and amplitude.
    frequencies = _field(result["freqs_hz"], MODES)
    shapes = _field(result["mode_shapes"], MODES * 3 * len(x)).reshape(MODES, -1)
    norms = (shapes * shapes).sum(axis=1)
    if np.any(frequencies <= 0) or np.any(norms <= 0):
        raise ValueError("clamped bar needs positive frequencies and nonzero modes")
    target = np.zeros((len(x), 3))
    target[:, 0] = np.sin(math.pi * x / (2 * length))
    target = target.ravel()
    mac = (shapes @ target)**2 / (norms * (target @ target))
    mode = int(np.argmax(mac))
    speed = math.sqrt(MATERIAL["E_mpa"] * 1e6 / (MATERIAL["density_g_cm3"] * 1000))
    return frequencies, mode, float(mac[mode]), speed / (4 * length * 1e-3)


def run(quick: bool = False) -> list[dict]:
    from services.mcp import core_bridge as cb

    cases = []
    scaled_reference = None
    prior_error = None
    grids = [(10., 8), (1000., 8)]
    if not quick:
        grids.extend((100., n) for n in (8, 12, 16))
    for length, nx in grids:
        t0 = time.perf_counter()
        points, mesh, fixed, end = _bar(length, nx)
        mesh_s = time.perf_counter() - t0
        x = points[:, 0]
        studies = {
            "static": dict(mesh, fixtures=[fixed], loads=[
                {"type": "pressure", "faces": end, "magnitude": PRESSURE}]),
            "thermal": dict(mesh, fixtures=[dict(fixed, temp_c=20.), dict(end, temp_c=120.)],
                            loads=[]),
            "modal": dict(mesh, fixtures=[fixed]),
        }
        for kind, study in studies.items():
            row = {"domain": "fea_scale", "case": f"{kind}_{length:g}mm_n{nx}",
                   "setup_s": 0., "mesh_s": mesh_s, "n_nodes": len(x),
                   "n_elems": len(mesh["tets"]) // 4, "metric": None, "ref": None,
                   "rel_err": None, "status": "fail"}
            start = time.perf_counter()
            try:
                args = {"study": study}
                if kind == "modal":
                    args["n_modes"] = MODES
                result = cb.call("sim_run_" + kind, args)
                if not result.get("ok"):
                    raise ValueError(result.get("error", "no successful solve"))
                if kind == "modal":
                    freqs, mode, mac, ref = _axial_mode(result, x, length)
                    got = float(freqs[mode])
                    error = abs(got - ref) / ref
                    passed = mac >= .90 and error < .01
                    if nx == 8:
                        scaled = np.sort(freqs) * length
                        if length == 10.:
                            scaled_reference = scaled
                        elif scaled_reference is None:
                            raise ValueError("missing 10 mm reference spectrum")
                        else:
                            drift = float(np.max(np.abs(scaled / scaled_reference - 1)))
                            row["max_frequency_scale_error"] = drift
                            passed &= drift < 1e-6
                    if length == 100.:
                        if prior_error is not None:
                            passed &= error < prior_error
                        prior_error = error
                    row.update(metric=got, ref=ref, rel_err=error, axial_mac=mac,
                               detail=f"Axial mode {mode + 1}, Hz, MAC={mac:.6g}")
                else:
                    check = _static_errors if kind == "static" else _thermal_errors
                    errors = check(result, x, length)
                    worst = max(errors.values())
                    passed = worst < 1e-8
                    row.update(metric=worst, ref=0., normalized_errors=errors,
                               detail=f"Max normalized {kind} error ({max(errors, key=errors.get)})")
                row["status"] = "ok" if passed else "fail"
            except Exception as exc:
                row["detail"] = f"{type(exc).__name__}: {exc}"
            row["solve_s"] = time.perf_counter() - start
            row["total_s"] = row["mesh_s"] + row["solve_s"]
            cases.append(row)
            mesh_s = 0.  # one shared grid, charged once
    return cases

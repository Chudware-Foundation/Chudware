"""openEMS adapter: rectangular waveguide sections, empty or with metal inside, in three dimensions.

* :meth:`OpenEmsAdapter.build_plan` turns a request into plain data (mesh, ports, pulse) and
  refuses what cannot be solved. It never starts the solver.
* :meth:`OpenEmsAdapter._execute` runs the plan through :mod:`services.sim.em.openems`, which
  starts openEMS as a separate program, and returns the waves at both ports.
* :meth:`driven` and :meth:`timedomain` shape the result.

The two measurement planes are ``length_mm`` apart, at z = 0 and z = ``length_mm``; the guide runs on
beyond both, holding the source on one side and an absorbing end on each.
"""

from __future__ import annotations

import math
import os
from typing import Dict

from .adapters import (
    EmAdapter, EmSolverError, _bounded_int, _finite_float, _positive_range,
    _validate_result_finite, dominant_mode, resolve_cross_section, sparam_payload,
)
from . import openems
from .analytic import C0, ETA0

#: Cells between a measurement plane and the absorbing end; the source stands half way.
_LEAD_CELLS = 12

def _fitted(span: float, step: float, faces: list) -> list:
    """Mesh lines from 0 to ``span``, at most ``step`` apart, at every face and finer beside it.

    openEMS does not count a line lying exactly on the face of an STL body as metal, which would make
    the body a cell too small, so the line goes a thousandth of a step inside it."""
    at = [0.0]
    for face, out in faces:
        line = face - out * step / 1000
        if at[-1] + step / 20 < line < span - step / 20:
            at.append(line)
    at.append(span)
    return [round(float(v), 7) for v in openems.graded_lines(at, [step, *[step / 4] * (len(at) - 2), step], step)]


def _flat_faces(path: str) -> tuple[list[list[tuple[float, int]]], float]:
    """Flat faces of an STL body square to x, y and z, each as (position, direction out of the metal),
    and the share of its area that is not square to an axis."""
    import numpy as np
    from vtkmodules.util.numpy_support import vtk_to_numpy
    from vtkmodules.vtkIOGeometry import vtkSTLReader

    reader = vtkSTLReader()
    reader.SetFileName(path)
    reader.Update()
    mesh = reader.GetOutput()
    if not mesh.GetNumberOfPolys():
        raise EmSolverError(f"geometry stl_path holds no triangles: {path}")
    points = vtk_to_numpy(mesh.GetPoints().GetData()).astype(float)
    corner = points[vtk_to_numpy(mesh.GetPolys().GetConnectivityArray()).reshape(-1, 3)]
    normal = np.cross(corner[:, 1] - corner[:, 0], corner[:, 2] - corner[:, 0])
    area = np.linalg.norm(normal, axis=1)
    # Triangles may be wound either way; a closed body wound outwards has a positive volume.
    out = -1 if np.einsum("ij,ij->", corner[:, 0], np.cross(corner[:, 1], corner[:, 2])) < 0 else 1
    faces, square = [], np.zeros(len(area), bool)
    for axis in range(3):
        flat = (abs(normal[:, axis]) > 0.99999 * area) & (area > 0)
        square |= flat
        faces.append(sorted({(round(float(at), 6), out * (1 if way > 0 else -1))
                             for at, way in zip(corner[flat][:, 0, axis], normal[flat][:, axis])}))
    return faces, float(area[~square].sum() / area.sum())


def _mode_functions(mode: str, a: float, b: float) -> tuple[list[str], list[str]]:
    """Transverse E and H of a TEmn or TMmn mode over the wall-to-wall section (Pozar 3.3)."""
    m, n = int(mode[2]), int(mode[3])
    kx, ky = m * math.pi / a, n * math.pi / b
    along_x, along_y = f"cos({kx!r}*x)*sin({ky!r}*y)", f"sin({kx!r}*x)*cos({ky!r}*y)"
    ex, ey = (ky, -kx) if mode.startswith("TE") else (kx, ky)
    return ([f"{ex!r}*{along_x}", f"{ey!r}*{along_y}", "0"],
            [f"{-ey!r}*{along_y}", f"{ex!r}*{along_x}", "0"])


def _quality(raw: dict) -> dict:
    """What the run itself says about its reliability."""
    out = {"settled": bool(raw.get("settled", True))}
    if not out["settled"]:
        out["warning"] = ("the fields had not died away when the step limit was reached, so the spectra "
                          "are smeared: raise max_timesteps")
    if raw.get("sloped_share", 0) > 0.01:
        out["note"] = ("part of the metal is sloped or curved and is modelled as steps of one cell; "
                       "raise cells_per_wavelength until the result stops changing")
    if raw.get("warnings"):
        out["solver_messages"] = raw["warnings"][:5]
    return out


class OpenEmsAdapter(EmAdapter):
    name = "openems"
    kind = "fdtd"
    license = "GPL-3.0-or-later (separate program; never linked or imported)"
    linkage = "external-process"
    capabilities = ("driven", "timedomain")
    install_hint = ("Chudware sets openEMS up by itself on Windows. On Linux run "
                    "`python -m tools.provision_em --install` (docs/reference/EM_SIMULATION.md).")

    # ------------------------------------------------------------ availability
    def available(self) -> Dict:
        return openems.status()

    # ------------------------------------------------------------ plan (pure)
    def build_plan(self, spec: dict, broadband: bool = False) -> dict:
        """Normalise an RPC spec into an openEMS simulation plan (no solver calls).

        The plan is plain data: mesh lines in mm, two modal ports along +z, perfectly
        conducting side walls, absorbing ends, a Gaussian pulse.

        Time-domain f0_ghz/bw_ghz map directly to SetGaussExcite's centre and
        Gaussian bandwidth parameter (not a full-width conversion), matching
        the analytic backend. Missing pulse fields retain the sweep-derived
        defaults. Explicit spectrum boundaries are never widened; absent ones
        sample the requested nominal pulse band. The mesh resolves f0 + 4*bw,
        matching the analytic backend's time-domain frequency margin.
        """
        cs = resolve_cross_section(spec)
        if cs["shape"] != "rectangular":
            raise EmSolverError("openems adapter v1 handles rectangular guides "
                                "(circular ports are not yet supported)")
        md = dominant_mode(cs, spec.get("mode"))
        fc_hz = md["fc_hz"]
        length_mm = _finite_float(spec.get("length_mm", 50.0), "length_mm", positive=True)
        explicit_pulse = broadband and ("f0_ghz" in spec or "bw_ghz" in spec)
        if explicit_pulse:
            # Validate ordering after absent boundaries have been derived from
            # the pulse; a high explicit start may exceed the old default stop.
            start_ghz = _finite_float(
                spec.get("f_start_ghz", fc_hz / 1e9 * 0.8),
                "f_start_ghz", positive=True)
            stop_ghz = _finite_float(
                spec.get("f_stop_ghz", fc_hz / 1e9 * 2.0),
                "f_stop_ghz", positive=True)
        else:
            start_ghz, stop_ghz = _positive_range(
                spec, "f_start_ghz", "f_stop_ghz",
                fc_hz / 1e9 * (0.8 if broadband else 1.15), fc_hz / 1e9 * 2.0)
        f_start, f_stop = start_ghz * 1e9, stop_ghz * 1e9
        if not math.isfinite(f_start) or not math.isfinite(f_stop):
            raise EmSolverError("frequency range is outside the supported numeric range")
        if broadband and "f_start_ghz" not in spec:
            f_start = min(f_start, fc_hz * 0.5)
        excitation_start = min(f_start, fc_hz * 0.5) if broadband else f_start
        fbw = 0.5 * (f_stop - excitation_start)
        f0 = excitation_start + fbw
        if not explicit_pulse and (
                not math.isfinite(f0) or not math.isfinite(fbw) or fbw <= 0.0):
            raise EmSolverError("openEMS excitation bandwidth is degenerate")
        mesh_frequency = f_stop
        if explicit_pulse:
            pulse = {}
            for key, default_hz in (("f0_ghz", f0), ("bw_ghz", fbw)):
                if key not in spec:
                    pulse[key] = default_hz
                    continue
                if isinstance(spec[key], bool):
                    raise EmSolverError(f"{key} must be a number, not a boolean")
                try:
                    value = _finite_float(spec[key], key, positive=True) * 1e9
                except OverflowError as exc:
                    raise EmSolverError(
                        f"{key} is outside the supported numeric range") from exc
                if not math.isfinite(value) or value <= 0.0:
                    raise EmSolverError(f"{key} is outside the supported numeric range")
                pulse[key] = value
            f0, fbw = pulse["f0_ghz"], pulse["bw_ghz"]
            if not math.isfinite(f0) or f0 <= 0.0:
                raise EmSolverError("f0_ghz produces a degenerate excitation centre")
            if not math.isfinite(fbw) or fbw <= 0.0:
                raise EmSolverError("bw_ghz produces a degenerate excitation bandwidth")
            upper_band = f0 + 4.0 * fbw
            if not math.isfinite(upper_band) or upper_band <= f0:
                raise EmSolverError(
                    "f0_ghz/bw_ghz produce a non-finite or degenerate excitation range")
            # Positive bandwidth alone is insufficient at floating-point extremes:
            # the envelope duration must also be representable, as in gaussian_pulse.
            envelope_time = (9.0 / (2.0 * math.pi)) / fbw
            if not math.isfinite(envelope_time) or envelope_time <= 0.0:
                raise EmSolverError("bw_ghz produces a degenerate Gaussian envelope")
            if "f_start_ghz" not in spec:
                f_start = f0 - fbw if f0 > fbw else min(f_start, f0)
            if "f_stop_ghz" not in spec:
                f_stop = f0 + fbw
            if f_stop <= f_start:
                raise EmSolverError(
                    "f_start_ghz/f_stop_ghz do not define a positive range for f0_ghz/bw_ghz")
            mesh_frequency = max(f_stop, upper_band)

        a_mm, b_mm = cs["a_m"] * 1e3, cs["b_m"] * 1e3
        # Resolve both the shortest wavelength and the narrow wall; the old a-only
        # limit left fewer than 15 cells across b in every canonical WR guide.
        cells_per_wavelength = _bounded_int(
            spec.get("cells_per_wavelength", 20), "cells_per_wavelength", 10, 200)
        lam_min_mm = C0 / (mesh_frequency * math.sqrt(cs["eps_r"])) * 1e3
        res_mm = min(lam_min_mm / cells_per_wavelength, *(
            wall / 15.0 * min(1.0, 20.0 / cells_per_wavelength) for wall in (a_mm, b_mm)))
        if not math.isfinite(res_mm) or res_mm <= 0.0:
            raise EmSolverError("openEMS mesh resolution is degenerate")
        spans = {"x": a_mm, "y": b_mm, "z": length_mm}
        ratios = {axis: span / res_mm for axis, span in spans.items()}
        if any(not math.isfinite(ratio) for ratio in ratios.values()):
            raise EmSolverError("openEMS mesh dimensions are outside the supported numeric range")
        line_counts = {
            axis: max(2, int(math.ceil(ratio)) + 1)
            for axis, ratio in ratios.items()
        }
        mesh_cells = line_counts["x"] * line_counts["y"] * line_counts["z"]
        if max(line_counts.values()) > 200_000 or mesh_cells > 5_000_000:
            raise EmSolverError(
                "openEMS mesh exceeds the adapter capability limit "
                f"({line_counts}, {mesh_cells} cells)")
        geom, body = spec.get("geometry") or {}, None
        faces = [[], [], []]
        if isinstance(geom, dict) and geom.get("stl_path"):
            path = str(geom["stl_path"])
            if not os.path.isfile(path):
                raise EmSolverError(f"geometry stl_path not found: {path}")
            faces, sloped = _flat_faces(path)
            body = {
                "kind": "stl-metal", "path": path,
                "priority": _bounded_int(geom.get("priority", 10), "geometry.priority", 0, 1000),
                "sloped_share": sloped,
            }
        elif geom:
            raise EmSolverError(
                "unsupported geometry spec — v1 supports {'stl_path': ...} (export the "
                "doc body via export_part first); direct doc tess intake is not yet supported")
        lead = [res_mm * n for n in range(1, _LEAD_CELLS + openems.PML_CELLS + 1)]
        mesh = {
            "x": _fitted(a_mm, res_mm, faces[0]),
            "y": _fitted(b_mm, res_mm, faces[1]),
            "z": [round(-v, 6) for v in lead[::-1]] + _fitted(length_mm, res_mm, faces[2])
                 + [round(length_mm + v, 6) for v in lead],
        }
        plan = {
            "unit_m": 1e-3,
            "cross_section": cs,
            "mode": md["name"],
            "fc_hz": fc_hz,
            "length_mm": length_mm,
            "a_mm": a_mm, "b_mm": b_mm,
            "boundaries": ["PEC", "PEC", "PEC", "PEC", "PML_8", "PML_8"],
            "excitation": {"type": "gaussian", "f0_hz": f0, "fc_hz": fbw},
            "freq": {"start_hz": f_start, "stop_hz": f_stop,
                     "n": _bounded_int(spec.get("n_freq", 201), "n_freq", 2, 100_001)},
            "ports": [{"nr": 0, "plane_z_mm": 0.0, "source_z_mm": round(-lead[_LEAD_CELLS // 2 - 1], 6)},
                      {"nr": 1, "plane_z_mm": length_mm}],
            "port_separation_mm": length_mm,
            "geometry": [body] if body else [],
            "nr_ts": _bounded_int(spec.get("max_timesteps", 400_000),
                                   "max_timesteps", 1, 10_000_000),
            "end_criteria": _finite_float(
                spec.get("end_criteria", 1e-5), "end_criteria", positive=True),
            "mesh": mesh,
        }
        if plan["end_criteria"] >= 1.0:
            raise EmSolverError("end_criteria must be less than 1")
        return plan

    # ------------------------------------------------------------ solver seam
    def _execute(self, plan: dict, want_time: bool = False) -> dict:
        """Run openEMS on a plan. Returns the waves at the ports (and time signals).

        {"freq_hz": [...], "p1_inc": [complex...], "p1_ref": [...], "p2_ref": [...],
         "settled": bool, "warnings": [...],
         "time": {"t_s": [...], "port1_v": [...], "port2_v": [...]}?}
        """
        import numpy as np

        fr, cs = plan["freq"], plan["cross_section"]
        if not want_time and fr["start_hz"] <= plan["fc_hz"]:
            raise EmSolverError(
                f"openEMS cannot separate the waves at or below the {plan['mode']} cutoff "
                f"({plan['fc_hz'] / 1e9:.6g} GHz): set f_start_ghz above it, or use "
                "solver='analytic-uniform' for a sweep through cutoff")
        start = max(fr["start_hz"], plan["fc_hz"] * (1.0 + 1e-3)) if want_time else fr["start_hz"]
        if start >= fr["stop_hz"]:
            raise EmSolverError("the pulse has no spectrum above the mode's cutoff")
        case = openems.Case(plan["excitation"]["f0_hz"], plan["excitation"]["fc_hz"], plan["boundaries"],
                            end_db=10 * math.log10(plan["end_criteria"]), max_steps=plan["nr_ts"],
                            background_er=cs["eps_r"])
        case.lines = [np.asarray(plan["mesh"][axis]) for axis in "xyz"]
        for item in plan["geometry"]:
            case.stl(case.metal("body"), item["path"], item["priority"])
        e_field, h_field = _mode_functions(plan["mode"], plan["a_mm"], plan["b_mm"])
        wall = (plan["a_mm"], plan["b_mm"])
        source = plan["ports"][0]["source_z_mm"]
        case.excite("source", (0, 0, source), (*wall, source), (1, 1, 0), weight=e_field)
        for port in plan["ports"]:
            z = port["plane_z_mm"]
            case.probe(f"port{port['nr']}_u", 10, (0, 0, z), (*wall, z), mode=e_field)
            case.probe(f"port{port['nr']}_i", 11, (0, 0, z), (*wall, z), normal=2, mode=h_field)
        try:
            run = case.run()
        except openems.OpenEmsError as exc:
            raise EmSolverError(str(exc)) from exc
        hz = np.linspace(start, fr["stop_hz"], fr["n"])
        root = np.sqrt(1.0 - (plan["fc_hz"] / hz) ** 2)
        eta = ETA0 / math.sqrt(cs["eps_r"])
        wave = eta / root if plan["mode"].startswith("TE") else eta * root
        ahead, back = [], []
        for port in plan["ports"]:
            u, i = run.port(f"port{port['nr']}", hz)
            ahead.append((u + wave * i) / 2.0)
            back.append((u - wave * i) / 2.0)
        out = {"freq_hz": hz.tolist(), "p1_inc": ahead[0], "p1_ref": back[0], "p2_ref": ahead[1],
               "settled": run.settled, "warnings": run.warnings(),
               "sloped_share": max([g["sloped_share"] for g in plan["geometry"]], default=0.0)}
        if want_time:
            (t, port1), (_, port2) = run.probes["port0_u"], run.probes["port1_u"]
            count = min(len(port1), len(port2))
            out["time"] = {"t_s": t[:count].tolist(), "port1_v": port1[:count].tolist(),
                           "port2_v": port2[:count].tolist()}
        return out

    # ------------------------------------------------------------ analyses
    def driven(self, spec: dict) -> dict:
        import numpy as np
        plan = self.build_plan(spec)
        raw = self._execute(plan, want_time=False)
        freq, inc, reflected, transmitted = self._validated_spectra(raw)
        s11 = reflected / inc
        s21 = transmitted / inc
        result = {"solver": self.name, "cross_section": plan["cross_section"],
                  "mode": plan["mode"], "fc_ghz": plan["fc_hz"] / 1e9,
                  "length_mm": plan["length_mm"],
                  "port_separation_mm": plan["port_separation_mm"],
                  **sparam_payload(freq, s11, s21),
                  "solver_detail": {**_quality(raw), "method": "openEMS FDTD, modal waveguide ports",
                                    "mesh_cells": [len(plan["mesh"][ax]) for ax in "xyz"],
                                    "boundaries": plan["boundaries"]}}
        _validate_result_finite(result)
        return result

    @staticmethod
    def _validated_spectra(raw: dict):
        import numpy as np
        try:
            freq = np.asarray(raw["freq_hz"], dtype=float)
            inc = np.asarray(raw["p1_inc"], dtype=complex)
            reflected = np.asarray(raw["p1_ref"], dtype=complex)
            transmitted = np.asarray(raw["p2_ref"], dtype=complex)
        except (KeyError, TypeError, ValueError) as exc:
            raise EmSolverError(f"openEMS returned malformed port spectra: {exc}") from exc
        arrays = (freq, inc, reflected, transmitted)
        if any(a.ndim != 1 for a in arrays) or len(freq) < 2:
            raise EmSolverError("openEMS port spectra must be one-dimensional with at least two samples")
        if not (len(freq) == len(inc) == len(reflected) == len(transmitted)):
            raise EmSolverError("openEMS port spectra have inconsistent sample counts")
        if not np.all(np.isfinite(freq)) or np.any(freq <= 0.0) or np.any(np.diff(freq) <= 0.0):
            raise EmSolverError("openEMS returned invalid frequency samples")
        if not all(np.all(np.isfinite(a.real)) and np.all(np.isfinite(a.imag))
                   for a in (inc, reflected, transmitted)):
            raise EmSolverError("openEMS returned non-finite port spectra")
        peak = float(np.max(np.abs(inc)))
        if not math.isfinite(peak) or peak <= 0.0 or np.any(np.abs(inc) <= peak * 1e-15):
            raise EmSolverError("openEMS incident-port spectrum is zero or numerically unusable")
        return freq, inc, reflected, transmitted

    def timedomain(self, spec: dict) -> dict:
        import numpy as np
        plan = self.build_plan(spec, broadband=True)
        raw = self._execute(plan, want_time=True)
        time = raw.get("time")
        if not isinstance(time, dict):
            raise EmSolverError(raw.get("time_error", "openEMS returned no time-domain signals"))
        try:
            t_s = np.asarray(time["t_s"], dtype=float)
            port1 = np.asarray(time["port1_v"], dtype=float)
            port2 = np.asarray(time["port2_v"], dtype=float)
        except (KeyError, TypeError, ValueError) as exc:
            raise EmSolverError(f"openEMS returned malformed time-domain signals: {exc}") from exc
        if (t_s.ndim != 1 or len(t_s) < 2 or len(t_s) != len(port1) or len(t_s) != len(port2)
                or not np.all(np.isfinite(t_s)) or not np.all(np.diff(t_s) > 0.0)
                or not np.all(np.isfinite(port1)) or not np.all(np.isfinite(port2))):
            raise EmSolverError("openEMS returned non-finite or inconsistent time-domain signals")
        result = {"solver": self.name, "cross_section": plan["cross_section"],
                  "mode": plan["mode"], "fc_ghz": plan["fc_hz"] / 1e9,
                  "length_mm": plan["length_mm"],
                  "excitation": {"f0_ghz": plan["excitation"]["f0_hz"] / 1e9,
                                 "bw_ghz": plan["excitation"]["fc_hz"] / 1e9,
                                 "shape": "gaussian-modulated sine"},
                  "solver_detail": {**_quality(raw), "method": "openEMS FDTD broadband run"},
                  "t_ns": np.round(t_s * 1e9, 6).tolist(),
                  "ports": {"port1_v": port1.tolist(), "port2_v": port2.tolist()}}
        freq, inc, reflected, transmitted = self._validated_spectra(raw)
        result["spectrum"] = sparam_payload(freq, reflected / inc, transmitted / inc)
        _validate_result_finite(result)
        return result

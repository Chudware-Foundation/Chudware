"""EM sim family tests — mock-proven openEMS pipeline + REAL builtin-solver validation.

Discipline (offline-ML track rules): nothing here is all-skip.  The FDFD
eigensolver and analytic adapters run for real and are validated against
textbook numbers (WR-90 TE10 cutoff 6.5571 GHz).  The openEMS adapter's plan
builder, S-parameter math and result shaping run for real with only the
``_execute`` solver seam replaced by an analytic synthesiser; one live test
runs iff openEMS is actually installed.
"""

from __future__ import annotations

import math
import unittest

import numpy as np

from ...sim.em import analytic, fdfd
from ...sim.em.adapters import (
    AnalyticAdapter, BuiltinFdfdAdapter, EmSolverError, registry, select_adapter,
    resolve_cross_section)
from ...sim.em.openems_adapter import OpenEmsAdapter
from ...sim.em.worker_rpc import WORKER_METHODS

WR90_TE10_HZ = 6.5571e9  # c / (2 * 22.86 mm)


class TestAnalytic(unittest.TestCase):
    def test_wr90_te10_cutoff(self):
        fc = analytic.rect_cutoff_hz(0.02286, 0.01016, 1, 0)
        self.assertAlmostEqual(fc / 1e9, WR90_TE10_HZ / 1e9, places=3)

    def test_standard_lookup_variants(self):
        for name in ("WR-90", "WR90", "wr 90", "wr_90"):
            self.assertEqual(analytic.lookup_standard(name), (22.86, 10.16))
        with self.assertRaises(ValueError):
            analytic.lookup_standard("WR-999")

    def test_mode_table_ordering(self):
        table = analytic.rect_mode_table(0.02286, 0.01016, 5)
        self.assertEqual(table[0]["name"], "TE10")
        fcs = [md["fc_hz"] for md in table]
        self.assertEqual(fcs, sorted(fcs))

    def test_uniform_section_sparams_physics(self):
        f = np.array([4e9, 10e9])  # below and above WR-90 cutoff
        s11, s21 = analytic.uniform_section_sparams(f, WR90_TE10_HZ, 0.10)
        self.assertLess(abs(s21[0]), 1e-3)             # evanescent: alpha*L ~ 10.9 Np
        self.assertAlmostEqual(abs(s21[1]), 1.0, places=6)  # propagating: lossless
        self.assertTrue(np.all(np.abs(s11) == 0.0))
        # phase at 10 GHz: beta = sqrt(k^2 - kc^2), S21 = exp(-j beta L)
        k = 2 * math.pi * 10e9 / analytic.C0
        kc = 2 * math.pi * WR90_TE10_HZ / analytic.C0
        beta = math.sqrt(k**2 - kc**2)
        self.assertAlmostEqual(np.angle(s21[1]), math.atan2(-math.sin(beta * 0.10),
                                                            math.cos(beta * 0.10)), places=6)

    def test_timedomain_pulse_delay(self):
        # group delay of TE10 at f0: L / vg, vg = c*sqrt(1-(fc/f0)^2)
        L, f0 = 0.2, 10e9
        res = analytic.timedomain_response(WR90_TE10_HZ, L, f0, 1e9)
        t_in = res["t_s"][np.argmax(np.abs(res["v_in"]))]
        t_out = res["t_s"][np.argmax(np.abs(res["v_out"]))]
        vg = analytic.C0 * math.sqrt(1 - (WR90_TE10_HZ / f0) ** 2)
        self.assertAlmostEqual((t_out - t_in) * 1e9, L / vg * 1e9, delta=0.15)

    def test_nothing_arrives_before_light_and_no_energy_is_lost(self):
        # A short FFT record wraps late arrivals round to the start of the waveform.
        for length in (0.05, 1.0, 3.0, 30.0):
            res = analytic.timedomain_response(WR90_TE10_HZ, length, 1.5 * WR90_TE10_HZ,
                                               0.5 * WR90_TE10_HZ)
            out = res["v_out"] ** 2
            early = out[res["t_s"] < length / analytic.C0].sum() / out.sum()
            self.assertLess(early, 5e-5, length)
            self.assertAlmostEqual(out.sum() / (res["v_in"] ** 2).sum(), 1.0, delta=0.002)

    def test_a_record_too_short_for_the_guide_is_refused(self):
        with self.assertRaisesRegex(ValueError, "too long"):
            analytic.timedomain_response(WR90_TE10_HZ, 1000.0, 10e9, 1e9)
        with self.assertRaisesRegex(ValueError, "n_samples"):
            analytic.timedomain_response(WR90_TE10_HZ, 3.0, 10e9, 1e9, n_samples=1024)

    def test_mode_tables_hold_every_mode_up_to_their_last(self):
        for a, b in ((0.1, 0.01), (0.01, 0.1), (0.02, 0.02), (0.02286, 0.01016)):
            table = analytic.rect_mode_table(a, b, 40)
            top = table[-1]["fc_hz"]
            below = sum(1 + (m > 0 and n > 0) for m in range(90) for n in range(90)
                        if (m or n) and analytic.rect_cutoff_hz(a, b, m, n) < top * (1 - 1e-12))
            held = sum(md["fc_hz"] < top * (1 - 1e-12) for md in table)
            self.assertEqual(held, below, (a, b))
        # Abramowitz and Stegun, tables 9.5 and 9.7
        roots = {md["name"]: round(md["kc_per_m"], 3) for md in analytic.circ_mode_table(1.0, 24)}
        for name, root in {"TE11": 1.841, "TM01": 2.405, "TE21": 3.054, "TE01": 3.832, "TM11": 3.832,
                           "TE31": 4.201, "TM21": 5.136, "TE41": 5.318, "TE12": 5.331, "TM02": 5.520,
                           "TM31": 6.380, "TE51": 6.416, "TM41": 7.588}.items():
            self.assertAlmostEqual(roots[name], root, delta=0.001, msg=name)

    def test_non_finite_and_degenerate_inputs_are_rejected(self):
        with self.assertRaises(ValueError):
            analytic.rect_cutoff_hz(math.nan, 0.01, 1, 0)
        with self.assertRaises(ValueError):
            analytic.uniform_section_sparams(np.array([10e9]), WR90_TE10_HZ, 0.0)
        with self.assertRaises(ValueError):
            analytic.gamma(np.array([1e9, math.inf]), WR90_TE10_HZ)
        with self.assertRaises(ValueError):
            analytic.rect_te_field(0.02, 0.01, 0, 0)
        with self.assertRaises(ValueError):
            analytic.rect_te_field(0.02, 0.01, 1, 0, nx=1)


class TestFdfd(unittest.TestCase):
    def test_masked_laplacian_walls(self):
        # The first three cells form an elbow. The fourth touches only a corner.
        mask = np.array([[True, True, False],
                         [False, True, False],
                         [False, False, True]])
        # hx=1/2, hy=1/4 give x and y face weights of 4 and 16.
        expected = np.array([[16, -16,  0, 0],
                             [-16, 20, -4, 0],
                             [0,   -4,  4, 0],
                             [0,    0,  0, 0]])
        te = fdfd._laplacian(mask, 0.5, 0.25, neumann=True)
        np.testing.assert_array_equal(te.toarray(), expected)
        np.fill_diagonal(expected, [64, 60, 76, 80])
        tm = fdfd._laplacian(mask, 0.5, 0.25, neumann=False)
        np.testing.assert_array_equal(tm.toarray(), expected)

    def test_wr90_validation(self):
        """The headline validation: WR-90 TE10 cutoff within 1% of 6.557 GHz."""
        res = fdfd.solve_eigenmodes("rectangular", 0.02286, 0.01016, n_modes=5)
        te10 = res["modes"][0]
        self.assertEqual(te10["name"], "TE10")
        self.assertLess(abs(te10["fc_hz"] - WR90_TE10_HZ) / WR90_TE10_HZ, 0.01)
        names = [md["name"] for md in res["modes"]]
        self.assertIn("TE20", names)
        self.assertIn("TM11", names)

    def test_circular_te11(self):
        res = fdfd.solve_eigenmodes("circular", 0.01, 0.01, n_modes=3, resolution=100)
        te11 = res["modes"][0]
        ref = 1.8412 * analytic.C0 / (2 * math.pi * 0.01)
        self.assertEqual(te11["name"], "TE11")
        self.assertLess(abs(te11["fc_hz"] - ref) / ref, 0.01)

    def test_field_preview(self):
        res = fdfd.solve_eigenmodes("rectangular", 0.02286, 0.01016, n_modes=1,
                                    resolution=48, want_fields=True)
        field = res["modes"][0]["field"]
        self.assertLessEqual(len(field), 48)
        self.assertLessEqual(max(abs(v) for row in field for v in row), 1.0)

    def test_solver_rejects_invalid_grid_requests(self):
        with self.assertRaises(ValueError):
            fdfd.solve_eigenmodes("rectangular", 0.02286, 0.01016,
                                  n_modes=0)
        with self.assertRaises(ValueError):
            fdfd.solve_eigenmodes("rectangular", math.nan, 0.01016)


class TestAdapters(unittest.TestCase):
    def test_cross_section_resolution(self):
        cs = resolve_cross_section({"standard": "WR-90"})
        self.assertAlmostEqual(cs["a_m"], 0.02286)
        cs = resolve_cross_section({"waveguide": {"shape": "circular", "radius_mm": 10}})
        self.assertEqual(cs["shape"], "circular")
        with self.assertRaises(EmSolverError):
            resolve_cross_section({"waveguide": {"a_mm": 22.86}})


    def test_public_spec_validation_rejects_bad_dimensions_and_ranges(self):
        with self.assertRaises(EmSolverError):
            resolve_cross_section(
                {"waveguide": {"shape": "rectangular", "a_mm": math.nan, "b_mm": 10}})
        with self.assertRaises(EmSolverError):
            resolve_cross_section(
                {"waveguide": {"shape": "rectangular", "a_mm": 10, "b_mm": 20}})
        with self.assertRaises(EmSolverError):
            AnalyticAdapter().driven(
                {"standard": "WR90", "f_start_ghz": 12, "f_stop_ghz": 8})
        with self.assertRaises(EmSolverError):
            BuiltinFdfdAdapter().eigenmode(
                {"standard": "WR90", "resolution": 12})
    def test_registry_and_selection(self):
        names = [ad.name for ad in registry()]
        self.assertEqual(names[0], "openems")           # preference order
        self.assertIn("builtin-fdfd", names)
        # eigenmode auto-pick: openEMS doesn't offer it -> builtin-fdfd
        self.assertEqual(select_adapter("eigenmode").name, "builtin-fdfd")
        with self.assertRaises(EmSolverError):
            select_adapter("driven", solver="builtin-fdfd")  # capability mismatch
        with self.assertRaises(EmSolverError):
            select_adapter("driven", solver="no-such")

    def test_analytic_driven_shape(self):
        res = AnalyticAdapter().driven({"standard": "WR90", "length_mm": 100,
                                        "f_start_ghz": 5, "f_stop_ghz": 12, "n_freq": 51})
        self.assertEqual(len(res["freq_ghz"]), 51)
        self.assertEqual(len(res["s21_db"]), 51)
        self.assertEqual(len(res["s21"][0]), 2)          # [re, im]
        below = res["s21_db"][0]                         # 5 GHz < cutoff (~-77 dB @ 100 mm)
        above = res["s21_db"][-1]                        # 12 GHz > cutoff
        self.assertLess(below, -60.0)
        self.assertAlmostEqual(above, 0.0, places=3)

    def test_analytic_refuses_geometry(self):
        with self.assertRaises(EmSolverError):
            AnalyticAdapter().driven({"standard": "WR90",
                                      "geometry": {"stl_path": "/nope.stl"}})


class _MockedOpenEms(OpenEmsAdapter):
    """openEMS adapter with ONLY the solver-binary seam replaced.

    _execute synthesises port spectra from the analytic TE10 model over the
    plan's port separation — so driven()/timedomain() exercise the real plan
    builder, S-parameter division, and result shaping end-to-end.
    """

    executed_plans: list

    def __init__(self):
        self.executed_plans = []

    def available(self):
        return {"installed": True, "version": "mock", "detail": "test seam"}

    def _execute(self, plan, want_time=False):
        self.executed_plans.append(plan)
        fr = plan["freq"]
        freq = np.linspace(fr["start_hz"], fr["stop_hz"], fr["n"])
        sep_m = plan["port_separation_mm"] / 1e3
        _, s21 = analytic.uniform_section_sparams(freq, plan["fc_hz"], sep_m)
        inc = np.ones_like(freq, dtype=complex)
        out = {"freq_hz": freq.tolist(), "p1_inc": inc,
               "p1_ref": np.zeros_like(inc), "p2_ref": s21 * inc}
        if want_time:
            td = analytic.timedomain_response(
                plan["fc_hz"], sep_m,
                plan["excitation"]["f0_hz"], plan["excitation"]["fc_hz"], n_samples=1024)
            out["time"] = {"t_s": td["t_s"].tolist(),
                           "port1_v": td["v_in"].tolist(),
                           "port2_v": td["v_out"].tolist()}
        return out


class TestModeSolverAgainstExact(unittest.TestCase):
    def test_every_mode_has_its_exact_name_and_cutoff(self):
        from services.sim.em import fdfd
        for shape, a, b, count, limit in (("rectangular", 0.1, 0.01, 12, 0.007),
                                          ("rectangular", 0.02, 0.02, 10, 0.001),
                                          ("rectangular", 0.01, 0.03, 8, 0.001),
                                          ("circular", 0.01, 0.01, 16, 0.015)):
            if shape == "rectangular":
                exact = analytic.rect_mode_table(a, b, count)
            else:  # one mode per polarisation
                exact = [md for md in analytic.circ_mode_table(a, 24)
                         for _ in range(2 if md["m"] else 1)][:count]
            found = fdfd.solve_eigenmodes(shape, a, b, count, 80)["modes"]
            self.assertEqual(sorted(md["name"] for md in found), sorted(md["name"] for md in exact))
            for got, ref in zip(found, exact):
                self.assertAlmostEqual(got["fc_hz"] / ref["fc_hz"], 1.0, delta=limit)

    def test_rounding_does_not_decide_between_te11_and_tm11(self):
        from unittest import mock

        from services.sim.em import fdfd
        solve = fdfd.spla.eigsh

        def tm_slightly_low(A, **kwargs):
            vals, vecs = solve(A, **kwargs)
            return (vals if kwargs["sigma"] < 0 else vals * (1 - 1e-13)), vecs

        with mock.patch.object(fdfd.spla, "eigsh", tm_slightly_low):
            both = fdfd.solve_eigenmodes("rectangular", 0.1, 0.01, 13, 80)["modes"]
            cut = fdfd.solve_eigenmodes("rectangular", 0.1, 0.01, 12, 80)["modes"]
        self.assertEqual([md["name"] for md in both[-2:]], ["TE11", "TM11"])
        self.assertEqual(cut[-1]["name"], "TE11")


class TestOpenEmsPipeline(unittest.TestCase):
    """Mock-proven: everything except the FDTD binary itself."""

    def test_plan_builder(self):
        plan = OpenEmsAdapter().build_plan({"standard": "WR-90", "length_mm": 80,
                                            "f_start_ghz": 6, "f_stop_ghz": 13})
        self.assertEqual(plan["mode"], "TE10")
        self.assertAlmostEqual(plan["fc_hz"] / 1e9, 6.5571, places=3)
        self.assertEqual(len(plan["ports"]), 2)
        self.assertEqual(plan["boundaries"][4], "PML_8")
        # mesh resolves >= 20 cells/wavelength at f_stop
        lam_mm = analytic.C0 / 13e9 * 1e3
        dz = plan["mesh"]["z"][1] - plan["mesh"]["z"][0]
        self.assertLessEqual(dz, lam_mm / 20 + 1e-9)
        self.assertGreaterEqual(len(plan["mesh"]["x"]), 15)
        self.assertGreaterEqual(len(plan["mesh"]["y"]), 16)

    def test_plan_rejects_bad_specs(self):
        ad = OpenEmsAdapter()
        with self.assertRaises(EmSolverError):
            ad.build_plan({"waveguide": {"shape": "circular", "radius_mm": 10}})
        with self.assertRaises(EmSolverError):
            ad.build_plan({"standard": "WR90", "geometry": {"stl_path": "/missing.stl"}})
        with self.assertRaises(EmSolverError):
            ad.build_plan({"standard": "WR90", "f_start_ghz": 10, "f_stop_ghz": 10})

    def test_timedomain_explicit_excitation_resolves_upper_band(self):
        ad = OpenEmsAdapter()
        spec = {"standard": "WR90", "length_mm": 50,
                "f_start_ghz": 8, "f_stop_ghz": 12, "n_freq": 57}
        baseline = ad.build_plan(spec, broadband=True)
        plan = ad.build_plan({**spec, "f0_ghz": 60, "bw_ghz": 5}, broadband=True)
        self.assertEqual(plan["excitation"],
                         {"type": "gaussian", "f0_hz": 60e9, "fc_hz": 5e9})
        self.assertEqual(plan["freq"], {"start_hz": 8e9, "stop_hz": 12e9, "n": 57})
        # The actual mesh, not an echoed requested setting, resolves the same
        # f0 + 4*bw upper frequency used by analytic.timedomain_response.
        max_step = analytic.C0 / 80e9 * 1e3 / 20
        for axis in "xyz":
            self.assertLessEqual(max(np.diff(plan["mesh"][axis])), max_step + 1e-6)
            self.assertGreater(len(plan["mesh"][axis]), len(baseline["mesh"][axis]))

    def test_timedomain_mesh_resolves_spectrum_when_it_is_higher(self):
        plan = OpenEmsAdapter().build_plan(
            {"standard": "WR90", "f0_ghz": 10, "bw_ghz": 2,
             "f_start_ghz": 8, "f_stop_ghz": 80}, broadband=True)
        max_step = analytic.C0 / 80e9 * 1e3 / 20
        for axis in "xyz":
            self.assertLessEqual(max(np.diff(plan["mesh"][axis])), max_step + 1e-6)
        self.assertEqual(plan["excitation"]["f0_hz"], 10e9)
        self.assertEqual(plan["excitation"]["fc_hz"], 2e9)

    def test_timedomain_default_spectrum_tracks_requested_pulse(self):
        ad = OpenEmsAdapter()
        pulse = {"standard": "WR90", "f0_ghz": 30, "bw_ghz": 2}
        plan = ad.build_plan(pulse, broadband=True)
        self.assertEqual(plan["freq"]["start_hz"], 28e9)
        self.assertEqual(plan["freq"]["stop_hz"], 32e9)
        # Each supplied boundary wins independently over the pulse-derived default.
        plan = ad.build_plan({**pulse, "f_start_ghz": 27}, broadband=True)
        self.assertEqual(plan["freq"]["start_hz"], 27e9)
        self.assertEqual(plan["freq"]["stop_hz"], 32e9)
        plan = ad.build_plan({**pulse, "f_stop_ghz": 35}, broadband=True)
        self.assertEqual(plan["freq"]["start_hz"], 28e9)
        self.assertEqual(plan["freq"]["stop_hz"], 35e9)

    def test_timedomain_partial_pulse_parameters_and_explicit_spectrum(self):
        ad = OpenEmsAdapter()
        default = ad.build_plan({"standard": "WR90"}, broadband=True)
        center_only = ad.build_plan({"standard": "WR90", "f0_ghz": 15}, broadband=True)
        self.assertEqual(center_only["excitation"]["f0_hz"], 15e9)
        self.assertEqual(center_only["excitation"]["fc_hz"],
                         default["excitation"]["fc_hz"])
        width_only = ad.build_plan({"standard": "WR90", "bw_ghz": 2}, broadband=True)
        self.assertEqual(width_only["excitation"]["f0_hz"],
                         default["excitation"]["f0_hz"])
        self.assertEqual(width_only["excitation"]["fc_hz"], 2e9)
        sweep = ad.build_plan(
            {"standard": "WR90", "f_start_ghz": 8, "f_stop_ghz": 12},
            broadband=True)
        self.assertEqual(sweep["freq"]["start_hz"], 8e9)
        self.assertEqual(sweep["freq"]["stop_hz"], 12e9)

    def test_timedomain_accepts_bandwidth_at_or_above_center(self):
        ad = OpenEmsAdapter()
        for bandwidth in (10, 14):
            with self.subTest(bandwidth=bandwidth):
                plan = ad.build_plan(
                    {"standard": "WR90", "f0_ghz": 10, "bw_ghz": bandwidth},
                    broadband=True)
                self.assertEqual(plan["excitation"]["f0_hz"], 10e9)
                self.assertEqual(plan["excitation"]["fc_hz"], bandwidth * 1e9)
                self.assertGreater(plan["freq"]["start_hz"], 0)
                self.assertGreater(plan["freq"]["stop_hz"], plan["freq"]["start_hz"])

    def test_timedomain_rejects_malformed_explicit_pulse_by_name(self):
        ad = OpenEmsAdapter()
        spec = {"standard": "WR90", "f0_ghz": 10, "bw_ghz": 2}
        bad_values = (None, "bad", [], {}, True, False, 0, -1,
                      math.nan, math.inf, -math.inf, 1e300, 10**400)
        for key in ("f0_ghz", "bw_ghz"):
            for value in bad_values:
                with self.subTest(key=key, value=value):
                    with self.assertRaisesRegex(EmSolverError, key):
                        ad.build_plan({**spec, key: value}, broadband=True)

    def test_timedomain_rejects_degenerate_or_extreme_pulse_ranges(self):
        ad = OpenEmsAdapter()
        for center, width in ((10, 1e-300), (1e299, 1e299), (1e-320, 1e-320)):
            with self.subTest(center=center, width=width):
                with self.assertRaisesRegex(EmSolverError, "bw_ghz"):
                    ad.build_plan(
                        {"standard": "WR90", "f0_ghz": center, "bw_ghz": width},
                        broadband=True)
        with self.assertRaises(EmSolverError):
            ad.build_plan({"standard": "WR90", "f0_ghz": 1e6, "bw_ghz": 2},
                          broadband=True)
        with self.assertRaisesRegex(EmSolverError, "f_start_ghz"):
            ad.build_plan({"standard": "WR90", "f0_ghz": 8, "bw_ghz": 2,
                           "f_start_ghz": 11}, broadband=True)

    def test_driven_plan_ignores_time_domain_pulse_fields(self):
        ad = OpenEmsAdapter()
        spec = {"standard": "WR90", "f_start_ghz": 8, "f_stop_ghz": 12}
        baseline = ad.build_plan(spec)
        self.assertEqual(baseline["excitation"],
                         {"type": "gaussian", "f0_hz": 10e9, "fc_hz": 2e9})
        self.assertEqual(ad.build_plan({**spec, "f0_ghz": 60, "bw_ghz": 5}), baseline)
        self.assertEqual(ad.build_plan({**spec, "f0_ghz": None, "bw_ghz": math.nan}),
                         baseline)

    def test_driven_pipeline_matches_analytic(self):
        ad = _MockedOpenEms()
        res = ad.driven({"standard": "WR-90", "length_mm": 100,
                         "f_start_ghz": 5, "f_stop_ghz": 12, "n_freq": 101})
        self.assertEqual(res["solver"], "openems")
        self.assertEqual(len(ad.executed_plans), 1)
        f = np.array(res["freq_ghz"])
        s21_db = np.array(res["s21_db"])
        # below cutoff: deep attenuation over the 70 mm port separation; above: ~0 dB
        self.assertTrue(np.all(s21_db[f < 5.5] < -40.0))
        self.assertTrue(np.all(np.abs(s21_db[f > 8.0]) < 0.01))
        self.assertEqual(len(res["s11"]), 101)

    def test_timedomain_pipeline(self):
        res = _MockedOpenEms().timedomain({"standard": "WR-90", "length_mm": 100})
        self.assertIn("t_ns", res)
        self.assertEqual(len(res["ports"]["port1_v"]), len(res["t_ns"]))
        self.assertIn("spectrum", res)
        self.assertGreater(np.max(np.abs(res["ports"]["port2_v"])), 0.05)

    def test_openems_rejects_zero_incident_spectrum(self):
        raw = {
            "freq_hz": [8e9, 9e9],
            "p1_inc": [0j, 0j],
            "p1_ref": [0j, 0j],
            "p2_ref": [0j, 0j],
        }
        with self.assertRaisesRegex(EmSolverError, "incident-port spectrum"):
            OpenEmsAdapter._validated_spectra(raw)

    def test_openems_rejects_missing_time_signals(self):
        class _NoTime(_MockedOpenEms):
            def _execute(self, plan, want_time=False):
                return super()._execute(plan, want_time=False)

        with self.assertRaisesRegex(EmSolverError, "time-domain"):
            _NoTime().timedomain({"standard": "WR90", "length_mm": 100})


class TestWorkerRpc(unittest.TestCase):
    def test_em_status(self):
        res = WORKER_METHODS["em_status"]({}, None)
        self.assertTrue(res["ok"])
        names = {s["name"] for s in res["solvers"]}
        self.assertLessEqual({"openems", "builtin-fdfd", "analytic-uniform",
                              "gmsh-getdp", "meep", "elmer"}, names)
        self.assertEqual(res["defaults"]["eigenmode"], "builtin-fdfd")
        for s in res["solvers"]:
            for key in ("license", "linkage", "installed", "install", "capabilities"):
                self.assertIn(key, s)

    def test_em_eigenmode_rpc(self):
        res = WORKER_METHODS["em_eigenmode"]({"standard": "WR-90", "n_modes": 3}, None)
        self.assertTrue(res["ok"])
        self.assertEqual(res["modes"][0]["name"], "TE10")
        self.assertLess(abs(res["modes"][0]["fc_ghz"] - 6.5571), 0.05)

    def test_em_driven_rpc_auto_falls_back(self):
        # openEMS absent on CI -> analytic-uniform picks up driven
        res = WORKER_METHODS["em_driven"]({"standard": "WR90", "length_mm": 50,
                                           "n_freq": 21}, None)
        self.assertTrue(res["ok"])
        self.assertIn(res["solver"], ("openems", "analytic-uniform"))
        self.assertEqual(len(res["freq_ghz"]), 21)

    def test_em_timedomain_rpc(self):
        res = WORKER_METHODS["em_timedomain"]({"standard": "WR90", "length_mm": 80}, None)
        self.assertTrue(res["ok"])
        self.assertIn("ports", res)

    def test_error_envelope(self):
        res = WORKER_METHODS["em_driven"]({"solver": "no-such"}, None)
        self.assertFalse(res["ok"])
        self.assertIn("error", res)
        self.assertIn("solvers", res)  # capability report rides along on failure
        res = WORKER_METHODS["em_eigenmode"]({}, None)
        self.assertFalse(res["ok"])   # no waveguide spec

    def test_rpc_rejects_non_finite_and_degenerate_inputs(self):
        result = WORKER_METHODS["em_driven"](
            {"standard": "WR90", "length_mm": math.nan}, None)
        self.assertFalse(result["ok"])
        self.assertIn("finite", result["error"])
        result = WORKER_METHODS["em_eigenmode"](
            {"standard": "WR90", "n_modes": 0}, None)
        self.assertFalse(result["ok"])


if __name__ == "__main__":
    unittest.main()

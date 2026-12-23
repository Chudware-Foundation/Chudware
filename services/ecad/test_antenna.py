"""Parametric PCB antenna calculators — dimensions + copper geometry.

The sizes frozen here are the ones benchmarks/electromagnetics simulated: changing a rule means running
it again and updating docs/simulation/SOLVER_VERIFICATION.md.

Run:
  python -X utf8 -m pytest services/ecad/test_antenna.py -q
"""
from __future__ import annotations

import math
import time
import unittest

from services.ecad import impedance as z0_mod
from services.ecad import schema
from services.ecad import antenna as ant


def _ms(t0: float) -> float:
    return (time.perf_counter() - t0) * 1e3


class TestFeedSynthesis(unittest.TestCase):
    def test_microstrip_50ohm_crosscheck(self):
        """50 Ω microstrip width must re-evaluate to ~50 Ω via impedance.py."""
        t0 = time.perf_counter()
        # FR-4 1.6 mm, 1 oz copper — classic ~3 mm 50 Ω microstrip ballpark.
        er, h, t = 4.4, 1.6, 0.035
        feed = ant.synthesize_feed_width(
            50.0, substrate_er=er, substrate_h_mm=h, copper_t_mm=t, kind="microstrip",
        )
        w = feed["width_mm"]
        check = z0_mod.microstrip_z0(w, h, t, er)
        print(f"  feed microstrip 50Ω: w={w:.4f} mm z0={feed['z0']:.3f} "
              f"check={check['z0']:.3f}  [{_ms(t0):.2f} ms]")
        self.assertAlmostEqual(check["z0"], 50.0, delta=0.5)
        self.assertAlmostEqual(feed["z0"], check["z0"], delta=0.05)
        # Sanity: the width for 50 Ω on FR-4 1.6 mm is roughly 2.5–3.5 mm.
        self.assertGreater(w, 1.5)
        self.assertLess(w, 5.0)

    def test_cpwg_50ohm_crosscheck(self):
        t0 = time.perf_counter()
        er, h, t, s = 4.4, 1.6, 0.035, 0.5
        feed = ant.synthesize_feed_width(
            50.0, substrate_er=er, substrate_h_mm=h, copper_t_mm=t,
            kind="cpwg", gap_mm=s,
        )
        w = feed["width_mm"]
        check = z0_mod.coplanar_z0(w, s, h, t, er)
        print(f"  feed cpwg 50Ω: w={w:.4f} mm gap={s} z0={feed['z0']:.3f} "
              f"check={check['z0']:.3f}  [{_ms(t0):.2f} ms]")
        self.assertAlmostEqual(check["z0"], 50.0, delta=1.0)
        self.assertAlmostEqual(feed["z0"], check["z0"], delta=0.1)


class TestPatchTextbook(unittest.TestCase):
    def test_patch_2p4ghz_fr4(self):
        """Rectangular patch @ 2.4 GHz, FR-4 εr=4.4, h=1.6 mm.

        Balanis §14.2 / Pozar §14.2::
            W   = c/(2f √((εr+1)/2))
            εeff = (εr+1)/2 + (εr-1)/2 · (1+12 h/W)^(-1/2)
            ΔL  = 0.412 h (εeff+0.3)(W/h+0.264)/((εeff-0.258)(W/h+0.8))
            L   = c/(2f √εeff) − 2 ΔL
        """
        t0 = time.perf_counter()
        f = 2.4e9
        er, h_mm = 4.4, 1.6
        h = h_mm * 1e-3
        c = ant.C0

        # Hand-worked reference (same equations as the module).
        w_ref = c / (2.0 * f * math.sqrt((er + 1.0) / 2.0))
        u = w_ref / h
        eeff = (er + 1.0) / 2.0 + (er - 1.0) / 2.0 * (1.0 + 12.0 / u) ** -0.5
        dl = 0.412 * h * (eeff + 0.3) * (u + 0.264) / ((eeff - 0.258) * (u + 0.8))
        l_ref = c / (2.0 * f * math.sqrt(eeff)) - 2.0 * dl

        design = ant.design_patch(f, substrate_er=er, substrate_h_mm=h_mm)
        d = design["dimensions"]
        print(f"  patch 2.4GHz: W={d['width_mm']:.3f} L={d['length_mm']:.3f} mm "
              f"(ref W={w_ref*1e3:.3f} L={l_ref*1e3:.3f})  [{_ms(t0):.2f} ms]")

        self.assertAlmostEqual(d["width_mm"], w_ref * 1e3, delta=0.05)
        self.assertAlmostEqual(d["length_mm"], l_ref * 1e3, delta=0.05)
        # Typical FR-4 2.4 GHz patch is ~30–40 mm on a side.
        self.assertGreater(d["width_mm"], 25.0)
        self.assertLess(d["width_mm"], 45.0)
        self.assertGreater(d["length_mm"], 25.0)
        self.assertLess(d["length_mm"], 40.0)
        # Within a few percent of the textbook hand calc.
        self.assertLess(abs(d["width_mm"] - w_ref * 1e3) / (w_ref * 1e3), 0.01)
        self.assertLess(abs(d["length_mm"] - l_ref * 1e3) / (l_ref * 1e3), 0.01)


class TestPatchFeed(unittest.TestCase):
    def test_inset_reaches_the_feed_impedance(self):
        """cos^4 of the depth takes the edge resistance to 50 ohm, and loss lowers both it and Q."""
        lossy, clean = (ant.design_patch(2.45e9, loss_tangent=tan)["dimensions"] for tan in (0.02, 0.0))
        for d in (lossy, clean):
            depth = math.pi * d["inset_mm"] / d["length_mm"]
            self.assertAlmostEqual(d["edge_resistance_ohm"] * math.cos(depth) ** 4, 50.0, delta=0.1)
        self.assertLess(lossy["edge_resistance_ohm"], 0.6 * clean["edge_resistance_ohm"])
        self.assertGreater(lossy["bandwidth_frac"], 1.8 * clean["bandwidth_frac"])

    def test_slot_conductance_of_a_wide_and_a_narrow_slot(self):
        """Balanis 14-13: one slot is (W/lambda)^2/90 when narrow and W/(120 lambda) when wide.
        The two slots are set 40 wavelengths apart, where they no longer affect each other."""
        f = 2.45e9
        lam = ant.C0_MM_S / f
        for width, slot in ((0.05 * lam, 0.05 ** 2 / 90.0), (12.0 * lam, 12.0 / 120.0)):
            ohm, _ = ant._patch_edge(f, width, 40.3 * lam, 1e9, 1.0, 0.0)
            self.assertAlmostEqual(1.0 / ohm / (2.0 * slot), 1.0, delta=0.08)


class TestMonopoleTextbook(unittest.TestCase):
    def test_monopole_quarter_wave(self):
        """Quarter-wave monopole: L = vf · c / (4 f).

        Free-space (vf=1) @ 2.45 GHz → L = 30.59 mm.
        """
        t0 = time.perf_counter()
        f = 2.45e9
        l_free = ant.C0 / (4.0 * f) * 1e3  # mm
        design = ant.design_monopole(f, velocity_factor=1.0)
        d = design["dimensions"]
        print(f"  monopole 2.45GHz vf=1: L={d['length_mm']:.4f} mm "
              f"(ref {l_free:.4f})  [{_ms(t0):.2f} ms]")
        self.assertAlmostEqual(d["length_mm"], l_free, delta=0.05)
        self.assertLess(abs(d["length_mm"] - l_free) / l_free, 0.01)

        # A denser laminate shortens it; the simulations went no further than the last value.
        for er, factor in ((1.0, 0.83), (2.2, 0.7923), (4.4, 0.7233), (10.2, 0.59)):
            fitted = ant.design_monopole(f, substrate_er=er)["dimensions"]
            self.assertAlmostEqual(fitted["length_mm"], factor * l_free, delta=0.005)


class TestIFA(unittest.TestCase):
    def test_ifa_path_is_the_fitted_quarter_wave(self):
        quarter = ant.C0_MM_S / (4.0 * 2.45e9)
        for er, h, turns, factor in ((4.4, 1.6, 0, 0.7706), (4.4, 0.8, 0, 0.8573), (2.2, 1.6, 0, 0.8828),
                                     (4.4, 1.6, 1, 0.9324), (4.4, 1.6, 2, 1.0480), (4.4, 1.6, 3, 1.1328),
                                     (4.4, 1.6, 5, 1.1328), (10.2, 1.6, 0, 0.7100)):
            d = ant.design_ifa(2.45e9, substrate_er=er, substrate_h_mm=h, meander_turns=turns)["dimensions"]
            self.assertAlmostEqual(d["velocity_factor"], factor, delta=0.001)
            self.assertAlmostEqual(d["total_length_mm"], d["velocity_factor"] * quarter, delta=0.001)
        retuned = ant.design_antenna("ifa", 2.45e9, velocity_factor=0.7)["dimensions"]
        self.assertAlmostEqual(retuned["total_length_mm"], 0.7 * quarter, delta=0.001)

    def test_pifa_alias(self):
        t0 = time.perf_counter()
        d = ant.design_pifa(2.45e9)
        self.assertEqual(d["kind"], "pifa")
        self.assertEqual(d["dimensions"]["kind"], "pifa")
        print(f"  pifa kind ok  [{_ms(t0):.2f} ms]")


class TestGeometryCopper(unittest.TestCase):
    def _check_geometry(self, geom: dict):
        self.assertIn("tracks", geom)
        self.assertIn("zones", geom)
        self.assertTrue(len(geom["tracks"]) + len(geom["zones"]) >= 1)
        for t in geom["tracks"]:
            self.assertIn(t.get("kind"), ("segment", "arc", None))
            self.assertIn("layer", t)
            self.assertIn("width", t)
            self.assertGreater(float(t["width"]), 0)
            if "p1" in t and "p2" in t:
                self.assertEqual(len(t["p1"]), 2)
                self.assertEqual(len(t["p2"]), 2)
            if "points" in t:
                self.assertGreaterEqual(len(t["points"]), 2)
        for z in geom["zones"]:
            self.assertIn("polygon", z)
            self.assertGreaterEqual(len(z["polygon"]), 3)
            self.assertIn(z.get("fill", "solid"), ("solid", "hatch"))
            self.assertIn("layer", z)

    def test_patch_geometry_on_board(self):
        t0 = time.perf_counter()
        design = ant.design_antenna("patch", 2.4e9, substrate_er=4.4, substrate_h_mm=1.6)
        geom = design["geometry"]((10.0, 10.0))
        self._check_geometry(geom)

        board = schema.new_board("ant_patch")
        placed = ant.place_antenna_on_board(board, design, (10.0, 10.0))
        self.assertGreaterEqual(len(board["tracks"]), 1)
        self.assertGreaterEqual(len(board["zones"]), 1)
        # Nets registered.
        names = {n["name"] for n in board["nets"]}
        self.assertIn("ANT", names)
        self.assertIn("GND", names)
        # Schema validation should not flag our copper (layers / kinds / nets).
        errs = schema.validate_board(board)
        # Filter only our concerns: no track/zone layer or kind errors.
        serious = [e for e in errs if "layer" in e or "kind" in e or "fill" in e]
        print(f"  patch place: tracks={len(board['tracks'])} zones={len(board['zones'])} "
              f"validate_errs={len(errs)} serious={serious}  [{_ms(t0):.2f} ms]")
        self.assertEqual(serious, [])
        self._check_geometry(placed)

    def test_monopole_and_ifa_geometry(self):
        t0 = time.perf_counter()
        for kind in ("monopole", "ifa", "pifa"):
            design = ant.design_antenna(kind, 2.45e9)
            geom = design["geometry"]((0.0, 0.0))
            self._check_geometry(geom)
            board = schema.new_board(f"ant_{kind}")
            ant.place_antenna_on_board(board, design, (0.0, 0.0))
            errs = schema.validate_board(board)
            serious = [e for e in errs if "layer" in e or "kind" in e or "fill" in e]
            self.assertEqual(serious, [], f"{kind}: {serious}")
        print(f"  monopole/ifa/pifa geometry ok  [{_ms(t0):.2f} ms]")


class TestArray(unittest.TestCase):
    def test_half_wave_array(self):
        design = ant.design_antenna("patch", 2.45e9)
        array = ant.linear_array(design, 4, steer_deg=30)
        self.assertAlmostEqual(array["spacing_mm"], ant.C0_MM_S / 4.9e9)
        self.assertEqual(array["phases_deg"], [0, 270, 180, 90])
        self.assertEqual(len(array["pattern_db"]), 181)
        self.assertEqual(array["pattern_db"][120], 0)
        self.assertEqual(array["pattern_db"][90], -80)
        self.assertEqual(array["grating_lobes_deg"], [])
        geom = ant.design_geometry(design, array, (15, 20))
        self.assertEqual([p["net"] for p in geom["pads"]], ["ANT1", "ANT2", "ANT3", "ANT4"])
        self.assertAlmostEqual(geom["pads"][-1]["pos"][0], 15 + array["span_mm"], places=3)
        self.assertEqual(len(set(z["id"] for z in geom["zones"])), 8)
        board = schema.new_board("array")
        ant.place_geometry(board, geom)
        self.assertEqual(schema.validate_board(board), [])
        self.assertEqual(len(board["footprints"]), 4)
        self.assertEqual(len({fp["ref"] for fp in board["footprints"]}), 4)

    def test_grating_lobes_and_invalid_spacing(self):
        design = ant.design_antenna("monopole", 2.45e9)
        array = ant.linear_array(design, 8, ant.C0_MM_S / 2.45e9, 30)
        self.assertEqual(array["grating_lobes_deg"], [-30])
        self.assertEqual(array["pattern_db"][60], 0)
        for args in ((65, 0, 0), (4, 1, 0), (4, 0, 91), (1, 0, 15), (2, math.inf, 0)):
            with self.assertRaises(ValueError):
                ant.linear_array(design, *args)

    def test_actual_ifa_path_equals_design_length(self):
        for turns in (0, 1, 3, 5):
            design = ant.design_antenna("ifa", 2.45e9, meander_turns=turns)
            tracks = design["geometry"]()["tracks"]
            # Last two tracks feed the arm and are outside the short-to-tip path.
            length = sum(math.dist(t["p1"], t["p2"]) for t in tracks[:-2])
            self.assertAlmostEqual(length, design["dimensions"]["total_length_mm"], delta=0.002)


class TestDispatch(unittest.TestCase):
    def test_unknown_kind(self):
        with self.assertRaises(ValueError):
            ant.design_antenna("helix", 1e9)

    def test_design_antenna_dispatch(self):
        t0 = time.perf_counter()
        for k in ant.SUPPORTED_KINDS:
            d = ant.design_antenna(k, 2.4e9)
            self.assertEqual(d["kind"], k if k != "pifa" else "pifa")
            self.assertIn("dimensions", d)
            self.assertTrue(callable(d["geometry"]))
        print(f"  dispatch all kinds  [{_ms(t0):.2f} ms]")


class ResonanceTolerance(unittest.TestCase):
    """The stated error covers the worst simulated design of each kind (EM_SIMULATION.md)."""

    def test_covers_the_worst_simulated_designs(self):
        cases = [("patch", 5.8, 2.2, 0.8, 2.5), ("patch", 5.8, 2.2, 1.6, 8.4), ("monopole", 0.868, 2.2, 0.8, 16.8),
                 ("monopole", 5.8, 2.2, 1.6, 24.6), ("ifa", 5.8, 2.2, 0.8, 12.8), ("ifa", 5.8, 2.2, 1.6, 30.0)]
        for kind, ghz, er, h, seen in cases:
            dims = ant.design_antenna(kind, ghz * 1e9, substrate_er=er, substrate_h_mm=h)["dimensions"]
            self.assertGreaterEqual(ant.resonance_tolerance_pct(dims), seen, (kind, h))

    def test_states_nothing_for_a_laminate_no_simulation_covered(self):
        for kind, ghz, h in (("patch", 10.0, 3.0), ("monopole", 10.0, 3.0), ("ifa", 5.8, 1.8)):
            dims = ant.design_antenna(kind, ghz * 1e9, substrate_er=4.4, substrate_h_mm=h)["dimensions"]
            self.assertIsNone(ant.resonance_tolerance_pct(dims))


if __name__ == "__main__":
    unittest.main()

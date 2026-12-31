"""Independent hand-calculation validation of services.sim.vibration.

Reference tiers:
  PRECISE  (<1%)  — validated analytic reference, formula cited inline
  EXACT    (<0.01%) — same closed form, machine-exact expected

Every reference value below is derived INDEPENDENTLY in this file (literal
arithmetic shown in comments) — never read back from the module under test.

References:
  [1] Steinberg 2000, "Vibration Analysis for Electronic Equipment" 3e, Eq. 6.6.
  [2] Craig & Kurdila 2006, "Fundamentals of Structural Dynamics" 2e,
      Table 8.1 (cantilever beta_1*L = 1.8751), Sec. 12.3.
  [3] Harris & Piersol 2002, "Harris' Shock and Vibration Handbook" 5e, Ch.2 Eq. 2.41.

No C++ engine required — this module is pure Python/numpy.
"""
from __future__ import annotations

import math

import pytest

from ..sim.vibration import (
    _on_log_paper,
    axis_name,
    band_warning,
    checked_points,
    evaluate_vibration_spec,
    harmonic_response,
    random_response,
    respond_along,
    sdof_transmissibility,
)

PRECISE = 1.0    # % tolerance tier
EXACT = 0.01     # %


def _pct_err(actual: float, expected: float) -> float:
    return abs(actual - expected) / abs(expected) * 100.0


# ---------------------------------------------------------------------------
# SDOF building blocks
# ---------------------------------------------------------------------------

def _sdof_mode(fn_hz: float):
    """A synthetic single-node, single-mode system with unit mode shape along Z.

    gamma = m * 1, gen_mass = m * 1^2  =>  participation = 1 exactly, the classical
    SDOF base-excitation problem, so the references for one oscillator apply directly.
    """
    return {
        "freqs_hz": [fn_hz],
        "mode_shapes_flat": [0.0, 0.0, 1.0],  # 1 mode * 1 node * 3
        "n_nodes": 1,
        "participation": [0.0, 0.0, 1.0],
        "excitation_dir": [0.0, 0.0, 1.0],
    }


def test_transmissibility_at_resonance_equals_q():
    """[3] Eq. 2.41 at r=1: |T| = sqrt(1 + 4 zeta^2) / (2 zeta).

    zeta = 0.02: |T| = sqrt(1.0016) / 0.04 = 1.00079968.../0.04 = 25.01999...
    Literal expected: 25.0200 (and ~= Q = 25 for light damping).
    """
    t = sdof_transmissibility(100.0, [100.0], zeta=0.02)
    assert _pct_err(float(t[0]), 25.0200) < PRECISE


def test_transmissibility_static_limit():
    """[3] Eq. 2.41 at r->0: |T| -> 1 (base motion passes straight through)."""
    t = sdof_transmissibility(100.0, [0.1], zeta=0.02)
    assert _pct_err(float(t[0]), 1.0) < PRECISE


def test_transmissibility_isolation_region():
    """[3] Eq. 2.41 at r = 10, zeta = 0.02:
    num = 1 + (0.4)^2 = 1.16;  den = (1-100)^2 + 0.16 = 9801.16
    |T| = sqrt(1.16 / 9801.16) = sqrt(1.18353e-4) = 0.0108790  (literal)
    """
    t = sdof_transmissibility(10.0, [100.0], zeta=0.02)
    assert _pct_err(float(t[0]), 0.0108790) < PRECISE


# ---------------------------------------------------------------------------
# Random response
# ---------------------------------------------------------------------------

#: NASA GSFC-STD-7000 table 2.4-3, qualification: 14.1 g RMS.
GEVS = [(20.0, 0.026), (50.0, 0.16), (800.0, 0.16), (2000.0, 0.026)]


def test_one_oscillator_under_white_noise():
    """Crandall & Mark 1963: GRMS^2 = pi/2 fn Q W (1 + 4 zeta^2) for a spectrum without ends."""
    for zeta in (0.02, 0.1):
        out = random_response(psd_breakpoints=[(0.01, 0.04), (1e6, 0.04)], zeta=zeta, **_sdof_mode(100.0))
        exact = math.sqrt(math.pi / 2 * 100.0 / (2 * zeta) * 0.04 * (1 + 4 * zeta**2))
        assert out["total_grms"] == pytest.approx(exact, rel=1e-3)
        # What bends it has no base motion in it: Miles' value.
        assert out["per_mode"][0]["grms"] == pytest.approx(math.sqrt(math.pi / 2 * 100.0 / (2 * zeta) * 0.04), rel=1e-3)
    assert out["per_mode"][0]["Q"] == pytest.approx(5.0)
    assert "limitations" in out and "Crandall" in out["citation"]


def test_a_stiff_part_shakes_like_its_supports():
    """Resonances far above the spectrum are not excited. Miles' equation gave 158 g here."""
    out = random_response(psd_breakpoints=GEVS, zeta=0.02, **_sdof_mode(20000.0))
    assert out["input_grms"] == pytest.approx(14.14, rel=2e-3)
    assert out["total_grms"] == pytest.approx(out["input_grms"], rel=0.01)
    assert out["per_mode"][0]["psd_at_fn_g2_per_hz"] == 0.0


@pytest.mark.parametrize("fn", [10.0, 60.0, 700.0, 1900.0, 3000.0])
def test_random_response_is_the_area_below_the_spectrum(fn):
    """The transmissibility of one oscillator over the spectrum, summed in small steps."""
    zeta, step, total = 0.02, 0.02, 0.0
    slope = [(a, b, math.log(b[1] / a[1]) / math.log(b[0] / a[0])) for a, b in zip(GEVS, GEVS[1:])]
    for i in range(int((2000.0 - 20.0) / step)):
        f = 20.0 + (i + 0.5) * step
        a, _, power = next(s for s in slope if f <= s[1][0])
        r = f / fn
        total += step * a[1] * (f / a[0]) ** power * (1 + (2 * zeta * r) ** 2) / ((1 - r * r) ** 2 + (2 * zeta * r) ** 2)
    out = random_response(psd_breakpoints=GEVS, zeta=zeta, **_sdof_mode(fn))
    assert out["total_grms"] == pytest.approx(math.sqrt(total), rel=2e-3)


def test_modes_that_are_close_shake_together():
    """Two equal modes that share the motion are one: added as if apart, they would give 1 / sqrt(2) of it."""
    one = _sdof_mode(100.0)
    two = {**one, "freqs_hz": one["freqs_hz"] * 2, "mode_shapes_flat": one["mode_shapes_flat"] * 2,
           "participation": [0.5 * p for p in one["participation"]] * 2}
    flat = [(10.0, 0.04), (2000.0, 0.04)]
    assert (random_response(psd_breakpoints=flat, **two)["total_grms"]
            == pytest.approx(random_response(psd_breakpoints=flat, **one)["total_grms"], rel=1e-9))


def test_random_response_of_a_beam_is_that_of_its_sines():
    """Every node of a beam with eight modes: the mean square is the area below the spectrum times the square of the
    response to one g, which the beam's own formula checks above."""
    import numpy as np
    x = np.linspace(0.0, 1.0, 101)
    beam = _beam(x, 8)
    grid = np.unique(np.concatenate([np.geomspace(20, 2000, 4000)] +
                                    [f * (1 + 0.02 * np.sinh(np.linspace(-8, 8, 800))) for f in beam["freqs_hz"]]))
    grid = grid[(grid >= 20) & (grid <= 2000)]
    ratio = grid[None, :] / np.asarray(beam["freqs_hz"])[:, None]
    shapes = np.asarray(beam["mode_shapes_flat"]).reshape(8, len(x), 3)
    direction = np.asarray(beam["excitation_dir"], dtype=float)
    gamma = np.asarray(beam["participation"]).reshape(8, 3) @ direction
    response = direction[None, :, None] + np.einsum("mnc,mf->ncf", shapes, gamma[:, None] * ratio**2 / (1 - ratio**2 + 0.04j * ratio))
    square = np.trapezoid(_on_log_paper(GEVS, grid) * (np.abs(response) ** 2).sum(axis=1), grid, axis=1)
    out = random_response(psd_breakpoints=GEVS, zeta=0.02, **beam)
    assert out["total_grms"] == pytest.approx(math.sqrt(square.max()), rel=3e-3)


def test_a_sine_whose_level_changes_with_the_frequency():
    levels = [[20.0, 1.0], [80.0, 4.0], [100.0, 4.0], [100.0, 2.0], [200.0, 2.0]]
    sweep = [10.0, 40.0, 100.0, 150.0, 300.0]
    unit = harmonic_response(sweep_hz=sweep, **_sdof_mode(130.0))
    out = harmonic_response(sweep_hz=sweep, sine_levels=levels, **_sdof_mode(130.0))
    per_g = dict(zip(unit["sweep_hz"], unit["accel_g"]))
    got = dict(zip(out["sweep_hz"], out["accel_g"]))
    assert sorted(got) == [20.0, 40.0, 80.0, 100.0, 150.0, 200.0]
    for hz, level in ((40.0, 2.0), (100.0, 4.0), (150.0, 2.0)):
        assert got[hz] == pytest.approx(level * per_g[hz], rel=1e-9)
    with pytest.raises(ValueError, match="no level"):
        harmonic_response(sweep_hz=[300.0], sine_levels=levels, **_sdof_mode(130.0))


# ---------------------------------------------------------------------------
# Harmonic sweep — resonance capture
# ---------------------------------------------------------------------------

def test_harmonic_sdof_peak_at_resonance():
    """SDOF harmonic sweep peaks at fn with amplification ~= Q ([3] Eq. 2.41).

    1 g base input, zeta = 0.02: peak response = 25.02 g at f = fn (literal;
    sweep includes the exact resonance point so no grid-resolution slack needed).
    """
    fn = 100.0
    sweep = [50.0, 90.0, 99.0, 100.0, 101.0, 110.0, 200.0]
    out = harmonic_response(sweep_hz=sweep, zeta=0.02, base_accel_g=1.0,
                            **_sdof_mode(fn))
    assert out["peak_freq_hz"] == pytest.approx(100.0)
    assert _pct_err(out["peak_accel_g"], 25.0200) < PRECISE
    assert out["combination"] == "complex modal sum per node"
    assert "Harris" in out["citation"]


def _two_modes():
    """Two nodes, one for each mode, 100 and 700 Hz, both shaken along z."""
    return {"freqs_hz": [100.0, 700.0], "mode_shapes_flat": [0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1], "n_nodes": 2,
            "participation": [0, 0, 1, 0, 0, 1], "excitation_dir": [0.0, 0.0, 1.0]}


def test_each_mode_takes_the_damping_at_its_own_frequency():
    levels = [[100.0, 0.01], [700.0, 0.04]]
    out = harmonic_response(sweep_hz=[100.0, 700.0], damping_levels=levels, **_two_modes())
    assert [m["zeta"] for m in out["per_mode"]] == pytest.approx([0.01, 0.04])
    # A node that moves with one mode alone is one oscillator: |1 + 2 i zeta| / (2 zeta) at its resonance.
    assert out["accel_g"] == pytest.approx([math.hypot(1, 2 * z) / (2 * z) for z in (0.01, 0.04)], rel=1e-9)
    assert "zeta" not in out and out["damping_levels"] == levels
    white = [(1.0, 0.01), (1e5, 0.01)]
    mixed = random_response(psd_breakpoints=white, damping_levels=levels, **_two_modes())
    assert [m["Q"] for m in mixed["per_mode"]] == pytest.approx([50.0, 12.5])
    assert [m["grms_sdof"] for m in mixed["per_mode"]] == pytest.approx(
        [random_response(psd_breakpoints=white, zeta=z, **_two_modes())["per_mode"][i]["grms_sdof"]
         for i, z in enumerate((0.01, 0.04))], rel=1e-4)
    # The nearest one beyond the ends, and in between a line on log-log paper.
    inner = harmonic_response(sweep_hz=[50.0], damping_levels=[[200.0, 0.01], [350.0, 0.02]], **_two_modes())
    assert [m["zeta"] for m in inner["per_mode"]] == pytest.approx([0.01, 0.02])
    between = harmonic_response(sweep_hz=[50.0], damping_levels=[[70.0, 0.01], [7000.0, 0.04]], **_two_modes())
    assert between["per_mode"][1]["zeta"] == pytest.approx(0.02)


@pytest.mark.parametrize("levels", [[[100.0, 0.01]], [[100.0, 0.01], [200.0, 1.0]], [[100.0, 0.0], [200.0, 0.1]],
                                    [[100.0, 0.01], [100.0, 0.02], [200.0, 0.02]]])
def test_damping_by_frequency_that_cannot_be_is_refused(levels):
    with pytest.raises(ValueError, match="damping_levels"):
        harmonic_response(sweep_hz=[50.0], damping_levels=levels, **_two_modes())


def test_harmonic_skips_rigid_body_modes():
    """The rigid motions of a free part are at 0 Hz and must not amplify, but a slow vibration counts."""
    slow = harmonic_response(sweep_hz=[0.2], zeta=0.02, base_accel_g=1.0, **_sdof_mode(0.2))
    assert _pct_err(slow["peak_accel_g"], 25.0200) < PRECISE
    out = harmonic_response(
        freqs_hz=[0.0, 100.0],
        mode_shapes_flat=[0.0, 0.0, 1.0, 0.0, 0.0, 1.0],  # 2 modes * 1 node * 3
        n_nodes=1, participation=[0, 0, 1, 0, 0, 1], excitation_dir=[0, 0, 1],
        sweep_hz=[100.0], zeta=0.02)
    assert len(out["per_mode"]) == 1
    assert out["per_mode"][0]["freq_hz"] == pytest.approx(100.0)


def test_harmonic_resonance_decreases_with_damping():
    system = _sdof_mode(100.0)
    lightly_damped = harmonic_response(
        sweep_hz=[100.0], zeta=0.02, base_accel_g=1.0, **system)
    more_damped = harmonic_response(
        sweep_hz=[100.0], zeta=0.04, base_accel_g=1.0, **system)
    ratio = lightly_damped["peak_accel_g"] / more_damped["peak_accel_g"]
    # Absolute base-excitation transmissibility includes sqrt(1 + (2*zeta*r)^2)
    # in the numerator, so the exact r=1 ratio is 1.995225..., not exactly 2.
    expected_ratio = (
        math.sqrt(1.0 + (2.0 * 0.02) ** 2) / (2.0 * 0.02)
        / (math.sqrt(1.0 + (2.0 * 0.04) ** 2) / (2.0 * 0.04))
    )
    assert ratio == pytest.approx(expected_ratio, rel=1e-12)


def test_default_worker_sweep_captures_exact_modal_resonance():
    from ..sim.multiphysics_rpc import _sim_freq_response

    frequency = 123.456
    result = _sim_freq_response({
        "freqs_hz": [frequency],
        "mode_shapes": [0.0, 0.0, 1.0],
        "n_nodes": 1,
        "participation": [0.0, 0.0, 1.0],
        "excitation_dir": [0.0, 0.0, 1.0],
        "zeta": 0.02,
        "base_accel_g": 1.0,
    })
    assert result["ok"], result
    assert result["harmonic"]["peak_freq_hz"] == pytest.approx(frequency)
    assert result["harmonic"]["peak_accel_g"] == pytest.approx(25.019992, rel=1e-6)


def test_mode_shapes_from_a_file_give_what_they_give_in_the_request(tmp_path):
    import numpy as np

    from ..sim.multiphysics_rpc import _sim_freq_response

    shapes, steady = [0.0, 0.0, 1.0, 0.1, 0.0, 0.5, 0.3, 0.0, 1.0, 0.0, 0.2, 0.1], [[0.0, 0.0, -0.02, 0.0, 0.0, -0.01], [0.01, 0.0, 0.0, 0.0, 0.0, 0.0]]
    asked = {"freqs_hz": [100.0, 300.0], "n_nodes": 2, "participation": [0.1, 0.0, 1.0, 0.2, 0.0, 0.4], "excitation_dir": [[0, 0, 1], [1, 0, 0]],
             "psd_breakpoints": [[20.0, 0.01], [2000.0, 0.01]]}
    file = tmp_path / "part.step.shapes"
    np.array([*shapes, *steady[0], *steady[1]], dtype="<f8").tofile(file)
    from_file = _sim_freq_response({**asked, "shapes_path": str(file)})
    assert from_file["ok"], from_file
    assert from_file == _sim_freq_response({**asked, "mode_shapes": shapes, "steady_shape": steady[0], "more_steady_shapes": steady[1:]})
    assert not file.exists()
    assert "run the study again" in _sim_freq_response({**asked, "shapes_path": str(file)})["error"]
    np.zeros(13).tofile(file)
    assert "does not fit" in _sim_freq_response({**asked, "shapes_path": str(file)})["error"]
    other = tmp_path / "notes.txt"
    other.write_text("mine")
    assert not _sim_freq_response({**asked, "shapes_path": str(other)})["ok"] and other.exists()


@pytest.mark.parametrize("override", [
    {"zeta": 0.0},
    {"base_accel_g": 0.0},
    {"freqs_hz": [float("nan")]},
    {"excitation_dir": [0.0, 0.0, 0.0]},
    {"participation": None},
    {"participation": [0.0, 1.0]},
])
def test_worker_frequency_response_rejects_nonfinite_or_zero_excitation(override):
    from ..sim.multiphysics_rpc import _sim_freq_response

    params = {
        "freqs_hz": [100.0],
        "mode_shapes": [0.0, 0.0, 1.0],
        "n_nodes": 1,
        "participation": [0.0, 0.0, 1.0],
        "excitation_dir": [0.0, 0.0, 1.0],
        "sweep_hz": [100.0],
    }
    params.update(override)
    result = _sim_freq_response(params)
    assert result["ok"] is False
    assert "invalid frequency-response setup" in result["error"]


# ---------------------------------------------------------------------------
# Multi-mode response of a real structure, against its closed-form solution
# ---------------------------------------------------------------------------

def _beam(positions, n_modes):
    """Clamped-free Euler beam sampled at `positions` (0..1), first mode at 100 Hz."""
    import numpy as np
    from scipy.optimize import brentq
    fine = np.linspace(0.0, 1.0, 20001)
    freqs, shapes, factors, first = [], [], [], None
    for n in range(n_modes):
        middle = (n + 0.5) * math.pi
        b = brentq(lambda v: math.cos(v) + 1.0 / math.cosh(v), middle - 0.4, middle + 0.4)
        first = first or b
        s = (math.cosh(b) + math.cos(b)) / (math.sinh(b) + math.sin(b))

        def phi(x, b=b, s=s):
            return np.cosh(b * x) - np.cos(b * x) - s * (np.sinh(b * x) - np.sin(b * x))

        curve = phi(fine)
        scale = np.abs(curve).max()
        freqs.append(100.0 * (b / first) ** 2)
        shape = np.zeros((len(positions), 3))
        shape[:, 2] = phi(positions) / scale
        shapes.append(shape)
        factors += [0.0, 0.0,
                    scale * np.trapezoid(curve, fine) / np.trapezoid(curve**2, fine)]
    return {"freqs_hz": freqs, "mode_shapes_flat": np.array(shapes).ravel(),
            "n_nodes": len(positions), "participation": factors,
            "excitation_dir": [0.0, 0.0, 1.0]}


def _shaken_beam_peak(freq):
    """Largest |w| along an undamped beam whose root moves by 1: solves the ODE directly."""
    import numpy as np
    b = 1.8751040687 * math.sqrt(freq / 100.0)
    c, s, ch, sh = math.cos(b), math.sin(b), math.cosh(b), math.sinh(b)
    # w = A cos + B sin + C cosh + D sinh: root moves by 1 with no slope; tip has no
    # bending moment (second derivative) and no shear (third derivative).
    coef = np.linalg.solve([[1, 0, 1, 0], [0, 1, 0, 1], [-c, -s, ch, sh], [s, -c, sh, ch]],
                           [1, 0, 0, 0])
    x = b * np.linspace(0.0, 1.0, 4001)
    return np.abs(coef @ np.array([np.cos(x), np.sin(x), np.cosh(x), np.sinh(x)])).max()


@pytest.mark.parametrize("mesh", ["even", "fine root", "fine tip"])
def test_harmonic_response_matches_the_shaken_beam_on_any_mesh(mesh):
    """Between resonances the modes partly cancel, so phase matters; and the answer must
    not depend on where the nodes are. Both used to be wrong, by up to 4x."""
    import numpy as np
    x = np.linspace(0.0, 1.0, 801)
    x = {"even": x, "fine root": x**2, "fine tip": 1.0 - (1.0 - x) ** 2}[mesh]
    sweep = [5.0, 20.0, 50.0, 80.0, 130.0, 200.0, 300.0, 450.0, 550.0, 750.0, 1000.0]
    out = harmonic_response(sweep_hz=sweep, zeta=1e-6, **_beam(x, 8))
    expected = [_shaken_beam_peak(f) for f in sweep]
    assert out["accel_g"] == pytest.approx(expected, rel=5e-3)


def test_modes_that_were_not_solved_still_bend_the_beam():
    """Two modes and how the beam bends under its own weight come close to the exact beam; two modes alone do not."""
    import numpy as np
    x = np.linspace(0.0, 1.0, 801)
    beam = _beam(x, 2)
    bent = np.zeros((x.size, 3))  # w L^4 / 24 E I (6 x^2 - 4 x^3 + x^4) towards where the weight pulls, in mm per g
    bent[:, 2] = -9806.65 * 1.8751040687**4 / (2 * math.pi * 100.0) ** 2 * (6 * x**2 - 4 * x**3 + x**4) / 24
    sweep = [130.0, 200.0, 300.0, 450.0, 550.0]
    expected = np.array([_shaken_beam_peak(f) for f in sweep])

    def error(**rest):
        return np.abs(np.array(harmonic_response(sweep_hz=sweep, zeta=1e-6, **beam, **rest)["accel_g"]) / expected - 1).max()
    assert error(steady_shape=bent.ravel()) < 0.005 < 0.015 < error()
    psd = [(20.0, 0.04), (550.0, 0.04)]
    full = random_response(psd_breakpoints=psd, **_beam(x, 8))["total_grms"]
    assert random_response(psd_breakpoints=psd, steady_shape=bent.ravel(), **beam)["total_grms"] == pytest.approx(full, rel=0.005)


def test_random_response_does_not_depend_on_the_mesh():
    import numpy as np
    x = np.linspace(0.0, 1.0, 801)
    totals = [random_response(psd_breakpoints=[(10.0, 0.04), (2000.0, 0.04)], zeta=0.02,
                             **_beam(nodes, 4))["total_grms"]
              for nodes in (x, x**2, 1.0 - (1.0 - x) ** 2)]
    assert totals == pytest.approx([totals[0]] * 3, rel=1e-6)


def test_motion_across_a_mode_does_not_excite_it():
    across = {**_sdof_mode(100.0), "excitation_dir": [1.0, 0.0, 0.0]}
    assert harmonic_response(sweep_hz=[100.0], **across)["peak_accel_g"] == pytest.approx(1.0)  # it follows its supports
    with pytest.raises(ValueError, match="participates"):
        harmonic_response(sweep_hz=[100.0], **{**across, "participation": [0.0, 0.0, 0.0]})


# ---------------------------------------------------------------------------
# PSD log-log interpolation
# ---------------------------------------------------------------------------

def test_psd_loglog_interpolation():
    """NAVMAT P-9492-style ramp: (20 Hz, 0.01) -> (80 Hz, 0.04) g^2/Hz.

    Log-log slope = ln(0.04/0.01)/ln(80/20) = ln4/ln4 = 1 (i.e. +3 dB/octave x2).
    W(40) = 0.01 * (40/20)^1 = 0.02 g^2/Hz  (literal, EXACT tier — same closed form).
    """
    bp = [(20.0, 0.01), (80.0, 0.04), (350.0, 0.04), (2000.0, 0.007)]
    assert _pct_err(float(_on_log_paper(bp, 40.0)), 0.02) < EXACT
    # Nothing outside the table, as on the shaker:
    assert _on_log_paper(bp, [5.0, 3000.0]).tolist() == [0.0, 0.0]
    # Flat mid-band:
    assert float(_on_log_paper(bp, 200.0)) == pytest.approx(0.04)


@pytest.mark.parametrize("points", [[], [(20.0, 0.01)], [(0.0, 0.01), (10.0, 0.01)], [(20.0, 0.01), (20.0, 0.02)],
                                    [(20.0, float("inf")), (30.0, 1.0)], [(20.0, -1.0), (30.0, 1.0)], "gevs"])
def test_a_spectrum_that_covers_nothing_is_refused(points):
    with pytest.raises(ValueError, match="psd"):
        checked_points(points, "psd", "g2_per_hz")


@pytest.mark.parametrize("zeta", [0.0, -0.01, 1.0, float("nan")])
def test_random_rejects_invalid_damping(zeta):
    with pytest.raises(ValueError, match="zeta"):
        random_response(
            psd_breakpoints=[(10.0, 0.04), (2000.0, 0.04)],
            zeta=zeta, **_sdof_mode(100.0))


# ---------------------------------------------------------------------------
# Spec verdict (DAG verify-node end condition)
# ---------------------------------------------------------------------------

def test_spec_verdict_pass_and_fail():
    harmonic = {"sweep_hz": [1.0], "peak_accel_g": 10.0}
    random = {"total_grms": 8.0}
    v = evaluate_vibration_spec({"max_peak_accel_g": 12.0, "max_grms": 9.0},
                                harmonic, random)
    assert v["passed"] is True
    v = evaluate_vibration_spec({"max_peak_accel_g": 5.0}, harmonic, random)
    assert v["passed"] is False


def test_a_limit_cannot_pass_while_resonances_in_the_band_are_missing():
    """Two modes solved, 100 and 900 Hz, and an input up to 2000 Hz."""
    modes = [{"freq_hz": 100.0}, {"freq_hz": 900.0}]
    harmonic = {"sweep_hz": [10.0, 2000.0], "peak_accel_g": 10.0, "per_mode": modes}
    random = {"total_grms": 8.0, "psd_top_hz": 800.0, "per_mode": modes}
    limits = {"max_peak_accel_g": 12.0, "max_grms": 9.0}
    peak, grms = evaluate_vibration_spec(limits, harmonic, random)["checks"]
    assert peak["passed"] is False and "highest of the 2 solved modes is 900 Hz" in peak["reason"]
    assert grms["passed"] is True  # its own input ends below the last mode
    text = band_warning(harmonic, random)
    assert "from the peak response. Solve more modes (n_modes)" in text, text

    over = evaluate_vibration_spec({"max_peak_accel_g": 5.0}, harmonic, None)["checks"][0]
    assert over["passed"] is False and "reason" not in over  # over the limit already

    harmonic["sweep_hz"] = [10.0, 900.0]
    assert evaluate_vibration_spec(limits, harmonic, random)["passed"] is True
    assert band_warning(harmonic, random) == "" == band_warning(None, None)


def test_safety_factor_limits_take_the_weaker_input_and_the_parts_own_places():
    harmonic = {"sweep_hz": [10.0, 900.0], "peak_accel_g": 10.0, "per_mode": [{"freq_hz": 900.0}]}
    limits = {"min_safety_factor": 1.5, "min_endurance_factor": 1.0}
    shaking = {"sine": {"min_fos": 3.0, "endurance_fos": 1.4}, "random": {"min_fos": 2.0, "endurance_fos": 0.8}}
    fos, endless = evaluate_vibration_spec(limits, harmonic, None, shaking)["checks"]
    assert (fos["actual"], fos["passed"]) == (2.0, True)
    assert (endless["actual"], endless["passed"]) == (0.8, False)
    # A shock comes once, so only its yielding counts.
    once = {**shaking, "random": {"min_fos": 2.0, "endurance_fos": 1.1}, "shock": {"min_fos": 0.7}}
    judged = evaluate_vibration_spec({"min_safety_factor": 1.0, "min_endurance_factor": 1.0}, harmonic, None, once)
    assert [(c["actual"], c["passed"]) for c in judged["checks"]] == [(0.7, False), (1.1, True)]
    # Only random vibration has a duration, and a limit on the life needs one.
    lasting = {"sine": {"endurance_fos": 1.4}, "random": {"life_factor": 5.0}}
    life = evaluate_vibration_spec({"min_life_factor": 4.0}, harmonic, None, lasting)["checks"][0]
    assert (life["actual"], life["passed"]) == (5.0, True)
    unknown = evaluate_vibration_spec({"min_life_factor": 4.0}, harmonic, None, {"random": {"life_s": 900.0}})["checks"][0]
    assert unknown["passed"] is False and "duration_s" in unknown["reason"]
    # A sine that sweeps has an end too.
    swept = {"sine": {"endurance_fos": 0.7, "sweeps": 2, "life_factor": 3.0}, "random": {"life_factor": 5.0}}
    life = evaluate_vibration_spec({"min_life_factor": 4.0}, harmonic, None, swept)["checks"][0]
    assert (life["actual"], life["passed"]) == (3.0, False)
    # Each lasts long enough alone, but not after the other.
    both = {"sine": {"sweeps": 2, "life_factor": 5.0}, "random": {"life_factor": 5.0}, "life": {"life_factor": 2.5}}
    life = evaluate_vibration_spec({"min_life_factor": 4.0}, harmonic, None, both)["checks"][0]
    assert (life["actual"], life["passed"]) == (2.5, False)
    endless = {"sine": {"endurance_fos": 0.7}, "random": {"life_factor": 5.0}}  # nobody said when the sine ends
    judged = evaluate_vibration_spec({"min_life_factor": 4.0}, harmonic, None, endless)["checks"][0]
    assert judged["passed"] is False and "sweep_oct_min" in judged["reason"]
    # Welds and bolts count like the metal around them.
    bolted = {"sine": {"endurance_fos": 1.4, "bolts": {"bolts": [{"endurance_fos": 0.6}]}}, "random": {"life_factor": 5.0}}
    judged = evaluate_vibration_spec({"min_life_factor": 4.0}, harmonic, None, bolted)["checks"][0]
    assert judged["passed"] is False and "sweep_oct_min" in judged["reason"]
    for joints, actual in (({"bolts": {"bolts": [{"endurance_fos": 0.6}, {"endurance_fos": 2.0}]}}, 0.6),
                           ({"welds": {"welds": [{"crack": {"endurance_fos": 0.7}}, {"name": "unloaded"}]}}, 0.7),
                           ({"welds": {"welds": [{"note": "no data for this metal"}]}}, 1.4)):
        weak = evaluate_vibration_spec({"min_endurance_factor": 1.0}, harmonic, None, {"sine": {"endurance_fos": 1.4, **joints}})
        assert (weak["checks"][0]["actual"], weak["passed"]) == (actual, False)
    del swept["random"], swept["sine"]["life_factor"]  # the material has no endurance limit
    assert evaluate_vibration_spec({"min_life_factor": 1.0}, harmonic, None, swept)["passed"] is False
    # At a sharp inner corner the factor follows the mesh, so the rest of the part is judged.
    shaking = {"sine": {"min_fos": 0.5, "inner_corner": {"affected": ["min_fos"], "elsewhere": {"min_fos": 2.5}}}}
    assert evaluate_vibration_spec({"min_safety_factor": 1.5}, harmonic, None, shaking)["passed"] is True
    # That says nothing about how long the corner stands a changing load.
    corner = {"affected": ["endurance_fos"], "elsewhere": {"endurance_fos": 2.0}}
    for kind in ("sine", "random"):
        shaking = {kind: {"endurance_fos": 1.2, "sweeps": 2, "life_factor": 9.0, "inner_corner": corner}}
        for limit in ("min_endurance_factor", "min_life_factor"):
            judged = evaluate_vibration_spec({limit: 1.0}, harmonic, None, shaking)["checks"][0]
            assert judged["passed"] is False and "sharp inner corner" in judged["reason"], (kind, limit)
    # Nothing passes without the number, or with resonances missing from the band.
    for missing in (None, {}, {"error": "x"}, {"sine": {"min_fos": 3.0}, "random": {}}):
        assert evaluate_vibration_spec({"min_safety_factor": 1.5}, harmonic, None, missing)["passed"] is False
    harmonic["sweep_hz"] = [10.0, 2000.0]
    late = evaluate_vibration_spec({"min_safety_factor": 1.5}, harmonic, None, {"sine": {"min_fos": 3.0}})
    assert late["passed"] is False and "resonances above it are missing" in late["checks"][0]["reason"]


def test_every_axis_of_a_test_in_three_axes_is_judged():
    # A mass that swings along x at 50 Hz and along y at 80, stiff along z.
    basis = dict(freqs_hz=[50.0, 80.0], mode_shapes_flat=[1, 0, 0, 0, 1, 0], n_nodes=1, participation=[1, 0, 0, 0, 0.5, 0],
                 zeta=0.02)
    axes = [[1, 0, 0], [0, 1, 0], [0, 0, 1]]
    kwargs = dict(sweep_hz=[20.0, 50.0, 79.0], base_accel_g=1.0, sine_levels=None, psd=[[20, 0.01], [79, 0.01]])
    shaking = {"life": {"life_factor": 5.0}, "axes": [{"sine": {"min_fos": fos}} for fos in (3.0, 1.2, 9.0)]}
    spec = {"min_safety_factor": 1.5, "min_life_factor": 4.0, "max_peak_accel_g": 30.0}
    sine, random, verdict = respond_along(axes, [None] * 3, spec=spec, shaking=shaking, **kwargs, **basis)
    alone = [respond_along([d], [None], spec=None, shaking=None, **kwargs, **basis) for d in axes]
    assert [a["peak_accel_g"] for a in sine["axes"]] == [one[0]["peak_accel_g"] for one in alone]
    assert [a["total_grms"] for a in random["axes"]] == [one[1]["total_grms"] for one in alone]
    assert (sine["direction"], sine["peak_accel_g"]) == ([1, 0, 0], max(one[0]["peak_accel_g"] for one in alone))
    assert [(c["check"], c.get("axis"), c["passed"]) for c in verdict["checks"] if not c["passed"]] == [("min_safety_factor", "Y", False)]
    assert [c for c in verdict["checks"] if c["check"] == "min_life_factor"] == [
        {"check": "min_life_factor", "limit": 4.0, "actual": 5.0, "passed": True}]
    assert not verdict["passed"]
    shaking["axes"][1]["sine"]["min_fos"] = 2.0
    assert respond_along(axes, [None] * 3, spec=spec, shaking=shaking, **kwargs, **basis)[2]["passed"]
    sine, random, verdict = respond_along(axes, [None] * 3, spec={"typo": 1}, shaking=shaking, **kwargs, **basis)
    assert random and not verdict["passed"] and "no recognized keys" in verdict["reason"]
    with pytest.raises(ValueError, match="run the study again"):
        respond_along(axes, [None], spec=None, shaking=shaking, **kwargs, **basis)
    assert (axis_name([0, -2, 0]), axis_name([0, 3, 4])) == ("Y", "(0, 0.6, 0.8)")


def test_a_bolted_joint_that_slips_passes_no_limit():
    harmonic = {"sweep_hz": [1.0, 10.0], "peak_accel_g": 1.0}
    holds, slips = ({"sine": {"min_fos": 3.0, "bolts": {"verdict": v}}} for v in ("marginal", "fail"))
    assert evaluate_vibration_spec({"max_peak_accel_g": 2.0}, harmonic, None, holds)["passed"] is True
    late = evaluate_vibration_spec({"max_peak_accel_g": 2.0}, harmonic, None, slips)
    assert late["passed"] is False
    assert late["checks"][0]["passed"] is True and "does not hold in the sine" in late["checks"][1]["reason"]
    weld = {"sine": {"min_fos": 3.0, "welds": {"verdict": "fail"}}}
    broken = evaluate_vibration_spec({"max_peak_accel_g": 2.0}, harmonic, None, weld)
    assert broken["passed"] is False and broken["checks"][1]["check"] == "welds"


def test_an_accelerometer_on_the_support_reads_the_input_and_one_on_the_part_its_answer():
    two = {**_sdof_mode(100.0), "mode_shapes_flat": [0.0, 0.0, 1.0, 0.0, 0.0, 0.0], "n_nodes": 2}
    sweep = [50.0, 80.0, 100.0, 141.0, 300.0]
    part, held = harmonic_response(**two, sweep_hz=sweep, zeta=0.05, base_accel_g=2.0, at_nodes=[0, 1])["at"]
    assert held["accel_g"] == pytest.approx([2.0] * 5)
    assert part["accel_g"] == pytest.approx(list(2.0 * sdof_transmissibility(100.0, sweep, 0.05)), rel=1e-9)
    assert part["peak_freq_hz"] == 100.0 and part["xyz_g"] == pytest.approx([0.0, 0.0, part["peak_accel_g"]])
    whole = random_response(**two, psd_breakpoints=[[20.0, 0.01], [2000.0, 0.01]], zeta=0.05, at_nodes=[0, 1])
    part, held = whole["at"]
    assert held["grms"] == pytest.approx(whole["input_grms"], rel=1e-9)
    assert max(part["grms"], held["grms"]) == pytest.approx(whole["total_grms"], rel=1e-9)
    # Miles' formula plus the slow part of the input, which the part follows.
    assert part["grms"] ** 2 == pytest.approx(math.pi / 2 * 100.0 * 10.0 * 0.01 * (1 + 4 * 0.05**2), rel=0.02)
    assert part["xyz_grms"] == pytest.approx([0.0, 0.0, part["grms"]])
    assert "at" not in random_response(**two, psd_breakpoints=[[20.0, 0.01], [2000.0, 0.01]])
    with pytest.raises(ValueError, match="not in this mesh"):
        harmonic_response(**two, sweep_hz=sweep, at_nodes=[2])


def test_an_accelerometer_between_two_nodes_reads_what_lies_between_them():
    """Halfway between the held node and the moving one the part moves half as much, on top of the supports: in step
    below the resonance, and a quarter turn behind at it."""
    two = {**_sdof_mode(100.0), "mode_shapes_flat": [0.0, 0.0, 1.0, 0.0, 0.0, 0.0], "n_nodes": 2}
    zeta = 0.05
    middle, = harmonic_response(**two, sweep_hz=[10.0, 100.0], zeta=zeta, at_nodes=[[[0, 0.5], [1, 0.5]]])["at"]

    def answer(hz):
        r = hz / 100.0
        return abs(1 + 0.5 * r**2 / (1 - r**2 + 2j * zeta * r))

    assert middle["accel_g"] == pytest.approx([answer(10.0), answer(100.0)], rel=1e-9)
    noise, = random_response(**two, psd_breakpoints=[[20.0, 0.01], [2000.0, 0.01]], zeta=zeta, at_nodes=[[[0, 0.5], [1, 0.5]]])["at"]
    step = 0.02
    power = sum(0.01 * answer(20.0 + (i + 0.5) * step) ** 2 * step for i in range(99000))
    assert noise["grms"] == pytest.approx(math.sqrt(power), rel=2e-3)


def test_a_force_moves_an_oscillator_and_a_free_body_as_newton_says():
    """1 kg on a spring at 100 Hz, pushed by 9.80665 N, and the same 1 kg free with a second motion at 100 Hz."""
    import numpy as np
    sweep, zeta = [5.0, 50.0, 100.0, 300.0], 0.03
    ratio = np.array(sweep) / 100.0
    swung = ratio**2 / (1 - ratio**2 + 2j * zeta * ratio)  # acceleration over F / m
    held = {**_sdof_mode(100.0), "participation": [-1.0, 0.0, 0.0], "excitation_dir": [1.0, 0.0, 0.0], "zeta": zeta, "by_force": True}
    out = harmonic_response(sweep_hz=sweep, **held)
    assert out["accel_g"] == pytest.approx(np.abs(swung), rel=1e-9)
    assert out["per_mode"][0]["peak_accel_g"] == pytest.approx(np.abs(swung).max(), rel=1e-9)
    assert "base_accel_g" not in out
    free = {**held, "freqs_hz": [0.0, 100.0], "mode_shapes_flat": [0.0, 0.0, 1.0] * 2, "participation": [-1.0, 0.0, 0.0] * 2}
    assert harmonic_response(sweep_hz=sweep, **free)["accel_g"] == pytest.approx(np.abs(1 - swung), rel=1e-9)
    # A force that grows with the square of the speed, as from an unbalance: two points say it.
    grows = harmonic_response(sweep_hz=sweep, sine_levels=[[1.0, 1e-4], [100.0, 1.0], [1000.0, 100.0]], **held)["accel_g"]
    assert grows == pytest.approx(np.abs(swung) * ratio**2, rel=1e-9)
    # At random: the area below the spectrum of the response.
    line = np.linspace(20.0, 400.0, 200001)
    r = line / 100.0
    for case, answer in ((held, r**2 / (1 - r**2 + 2j * zeta * r)), (free, 1 - r**2 / (1 - r**2 + 2j * zeta * r))):
        noise = random_response(psd_breakpoints=[[20.0, 0.01], [400.0, 0.01]], **case)
        assert noise["total_grms"] == pytest.approx(math.sqrt(0.01 * np.trapezoid(np.abs(answer) ** 2, line)), rel=1e-4)
        assert "input_grms" not in noise and noise["input_rms_share"] == pytest.approx(math.sqrt(3.8))


def test_a_core_needs_its_own_strengths_to_pass():
    def judged(directional, spec, **metal):
        return evaluate_vibration_spec(spec, None, None, {"sine": {**metal, "directional": directional}})

    least = {"min_safety_factor": 1.5}
    good = {"fos": 2.0, "all_judged": True, "verdict": "pass"}
    assert judged(good, least, min_fos=3.0)["passed"]
    assert judged(good, least)["passed"]  # the whole part is of such a material
    assert not judged({**good, "fos": 1.2}, least, min_fos=3.0)["passed"]
    beside = judged({**good, "fos_raw": 0.4}, least, min_fos=3.0)
    assert not beside["passed"] and "0.4 beside a held face" in beside["checks"][0]["reason"]
    unknown = judged({"stresses": []}, least, min_fos=3.0)
    assert not unknown["passed"] and "strength_mpa" in unknown["checks"][0]["reason"]
    assert not judged({**good, "all_judged": False}, least, min_fos=3.0)["passed"]
    tires = judged(good, {"min_endurance_factor": 1.0}, endurance_fos=5.0)
    assert not tires["passed"] and "no life is known" in tires["checks"][0]["reason"]
    # Metal facings that are only judged for wrinkling keep their life, and still have to hold.
    facing = {**good, "stresses": [{"direction": "wrinkling", "fos": 2.0}]}
    assert judged(facing, {"min_endurance_factor": 1.0}, endurance_fos=5.0)["passed"]
    assert not judged({**facing, "fos": 1.2}, least, min_fos=3.0)["passed"]
    ply = {**good, "stresses": [{"direction": "wrinkling", "fos": 2.0}, {"direction": "13", "fos": 3.0}]}
    assert not judged(ply, {"min_endurance_factor": 1.0}, endurance_fos=5.0)["passed"]


def test_spec_verdict_none_when_no_spec():
    assert evaluate_vibration_spec(None, {"peak_accel_g": 1.0}, None) is None
    assert evaluate_vibration_spec({}, {"peak_accel_g": 1.0}, None) is None


def test_spec_verdict_fails_closed_without_random_results():
    """A GRMS limit with no PSD run must FAIL (never silently pass)."""
    v = evaluate_vibration_spec({"max_grms": 9.0},
                                {"sweep_hz": [1.0], "peak_accel_g": 1.0}, None)
    assert v["passed"] is False
    assert "psd" in v["checks"][0]["reason"].lower()


def test_spec_verdict_unknown_keys_fail_closed():
    v = evaluate_vibration_spec({"max_wiggle": 3.0},
                                {"sweep_hz": [1.0], "peak_accel_g": 1.0}, None)
    assert v["passed"] is False


def test_spec_verdict_fails_closed_on_nonfinite_limit():
    verdict = evaluate_vibration_spec(
        {"max_peak_accel_g": float("nan")},
        {"sweep_hz": [100.0], "peak_accel_g": 1.0}, None)
    assert verdict["passed"] is False
    assert verdict["checks"][0]["limit"] is None
    assert "finite" in verdict["checks"][0]["reason"]


def test_the_app_gets_the_answer_to_a_force_whatever_the_supports_were_told_before():
    from ..sim.multiphysics_rpc import _sim_freq_response
    mode = {k: v for k, v in _sdof_mode(100.0).items() if k not in ("participation", "excitation_dir", "zeta")}
    keys = {"freqs_hz": mode["freqs_hz"], "mode_shapes": mode["mode_shapes_flat"], "n_nodes": mode["n_nodes"], "zeta": 0.02,
            "sweep_hz": [100.0]}
    by_force = _sim_freq_response({**keys, "force_participation": [-1.0]})
    assert by_force["ok"], by_force
    stale = _sim_freq_response({**keys, "force_participation": [-1.0], "base_accel_g": 7.0, "excitation_dir": [0.0, 1.0, 0.0]})
    assert stale["harmonic"]["peak_accel_g"] == by_force["harmonic"]["peak_accel_g"]
    direct = harmonic_response(**mode, participation=[-1.0, 0.0, 0.0], excitation_dir=[1.0, 0.0, 0.0], zeta=0.02, sweep_hz=[100.0], by_force=True)
    assert by_force["harmonic"]["peak_accel_g"] == pytest.approx(direct["peak_accel_g"])

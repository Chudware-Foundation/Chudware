"""Independent checks of the reductions used in the scale benchmark."""
import math

import numpy as np
import pytest

from benchmarks.simsuite import fea_scale_bench as scale


def test_balance_alone_cannot_hide_reversed_pressure():
    x = np.array([0., 10.])
    result = {
        "displacement": [0., 0., 0., -0.001, 0., 0.],
        "stress_xx": [-20., -20.],
        "reactions": {"applied_force_n": [-250., 0., 0.],
                      "reaction_force_n": [250., 0., 0.],
                      "applied_moment_nmm": [0., -312.5, 625.],
                      "reaction_moment_nmm": [0., 312.5, -625.]},
    }
    assert max(scale._static_errors(result, x, 10.).values()) < 1e-14
    for vector in result["reactions"].values():
        vector[:] = [-v for v in vector]
    result["displacement"][3] = 0.001
    result["stress_xx"] = [20., 20.]
    errors = scale._static_errors(result, x, 10.)
    assert errors["applied_force"] == errors["reaction_force"] == 2.
    assert errors["applied_moment"] == errors["reaction_moment"] == .5
    assert errors["displacement"] == errors["stress_xx"] == 2.


def test_fourier_flux_and_field_are_checked_separately():
    x = np.array([0., 5., 10.])
    result = {"temperature": [20., 70., 120.], "flux_max_w_m2": 500000.}
    assert max(scale._thermal_errors(result, x, 10.).values()) == 0.
    result["temperature"][1] += 1
    assert scale._thermal_errors(result, x, 10.)["temperature"] == .01
    result["flux_max_w_m2"] /= 1000
    assert scale._thermal_errors(result, x, 10.)["flux_magnitude"] == .999


def test_mode_matching_uses_shape_even_after_a_crossing():
    x = np.linspace(0., 100., 5)
    modes = np.zeros((8, 5, 3))
    modes[:, :, 1] = x
    modes[6, :, 1] = 0.
    modes[6, :, 0] = -5 * np.sin(math.pi * x / 200.)
    exact = math.sqrt(2e11 / 7850.) / .4
    result = {"freqs_hz": [exact * (1 + i / 100) for i in range(8)],
              "mode_shapes": modes.ravel()}
    freqs, mode, mac, ref = scale._axial_mode(result, x, 100.)
    assert mode == 6
    assert mac == pytest.approx(1.)
    assert ref == pytest.approx(exact)
    # The mode closest in frequency has the wrong shape.
    assert freqs[mode] == pytest.approx(1.06 * exact)


@pytest.mark.parametrize("values", [[], [2., 3.], [math.nan], [math.inf]])
def test_missing_or_nonfinite_field_is_a_failure(values):
    with pytest.raises(ValueError, match="finite"):
        scale._field(values, 1)

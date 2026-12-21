"""Independent geometric checks for the native SolidWorks/Parasolid reader."""
from __future__ import annotations

import json
import math
from pathlib import Path
import shutil
import subprocess

import pytest


@pytest.fixture(scope="module")
def samples():
    runtime = shutil.which("node") or shutil.which("bun")
    if not runtime:
        pytest.skip("no Node or Bun runtime for the native reader")
    reader = Path(__file__).resolve().parents[2] / "extern" / "sldprt"
    script = """
        const G = require('./src/geom/eval.js');
        const knots = [0, 0, 0, 1, 1, 1];
        const ctrl = [[1,0,0], [1,1,0], [0,1,0]];
        const weights = [1, Math.SQRT1_2, 1];
        const arc = {degree:2, knots, ctrl, weights};
        const cylinder = {du:2, dv:1, ku:knots, kv:[0,0,2,2],
            ctrl:ctrl.map(([x,y]) => [[x,y,0], [x,y,6]]),
            weights:weights.map(w => [w,w])};
        const repeated = [0,0,0,0.25,0.25,1,1,1];
        const k = G.span(repeated,2,5,0.25);
        const cubic = {degree:3, knots:[0,0,0,0,1,1,1,1],
            ctrl:[[0,0,0],[1/3,0,0],[2/3,1/3,0],[1,1,1]]};
        console.log(JSON.stringify({
            constant:G.basis([0,1],0,0,0.5),
            knot:G.basis(repeated,2,k,0.25),
            values:G.basisFuns(repeated,2,k,0.25),
            cubic:[0,0.125,0.5,0.875,1].map(t => [t,G.bsplineCurve(cubic,t)]),
            arc:G.bsplineCurve(arc,0.5),
            cylinder:[0,0.5,2,2.5].map(v => [v,G.bsplineSurface(cylinder,0.5,v)])
        }));
    """
    return json.loads(subprocess.check_output([runtime, "-e", script], cwd=reader, timeout=30))


def test_zero_degree_and_right_derivative_at_double_knot(samples):
    assert samples["constant"] == {"B": [1], "D": [0]}
    assert samples["knot"]["B"] == samples["values"] == [1, 0, 0]
    # Right-hand quadratic Bernstein span has width 3/4.
    assert samples["knot"]["D"] == pytest.approx([-8/3, 8/3, 0])


def test_cubic_position_and_derivative_including_endpoints(samples):
    for t, curve in samples["cubic"]:
        assert curve["p"] == pytest.approx([t, t*t, t**3], abs=1e-14)
        assert curve["d"] == pytest.approx([1, 2*t, 3*t*t], abs=1e-14)


def test_rational_quarter_circle_and_cylindrical_extension(samples):
    # At the midpoint of the unit arc the rational denominator is
    # (2 + sqrt(2))/4 and its derivative vanishes.
    radius_component = math.sqrt(0.5)
    speed_component = 4 / (2 + math.sqrt(2))
    tangent = [-speed_component, speed_component, 0]
    assert samples["arc"]["p"] == pytest.approx([radius_component, radius_component, 0], abs=1e-14)
    assert samples["arc"]["d"] == pytest.approx(tangent, abs=1e-14)
    for v, surface in samples["cylinder"]:
        assert surface["p"] == pytest.approx([radius_component, radius_component, 3*v], abs=1e-14)
        assert surface["du"] == pytest.approx(tangent, abs=1e-9)
        assert surface["dv"] == pytest.approx([0, 0, 3], abs=1e-14)

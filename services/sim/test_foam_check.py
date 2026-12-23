"""The OpenFOAM build check: passes a build that solves channel flow, refuses one that does not."""
from pathlib import Path

import pytest

from services.sim import foam_check
from services.sim.foam_runner import FoamError, get_runner


def _fake_run(speeds):
    """A runner whose solver writes the given mean speed for each of the six channels."""
    apps = []

    def run(case_dir, app, args=None, on_line=None, **_):
        apps.append(app)
        if app == "blockMesh":
            return
        size = foam_check._CELLS * foam_check._ALONG * foam_check._DEPTH
        rows = []
        for (flow, _wall), speed in zip(foam_check.CASES, speeds):
            v = [0.0, 0.0, 0.0]
            v[flow] = speed
            rows += ["(%r %r %r)" % tuple(v)] * size
        out = Path(case_dir) / "100"
        out.mkdir()
        (out / "U").write_text(
            f"internalField   nonuniform List<vector> \n{len(rows)}\n(\n" + "\n".join(rows)
            + "\n)\n;\n", encoding="ascii")

    return run, apps


def test_exact_channel_flow_passes_in_both_solver_libraries():
    run, apps = _fake_run([foam_check.EXACT_MEAN] * 6)
    assert foam_check.check_build(run) is None
    assert apps == ["blockMesh", "simpleFoam", "blockMesh", "buoyantSimpleFoam"]


@pytest.mark.parametrize("bad", range(6))
def test_one_wrong_direction_is_refused_and_named(bad):
    speeds = [foam_check.EXACT_MEAN] * 6
    speeds[bad] = 0.5525  # what the conda-forge v2412 package gives for flow x, walls z
    with pytest.raises(FoamError) as err:
        foam_check.check_build(_fake_run(speeds)[0])
    flow, wall = foam_check.CASES[bad]
    assert f"flow {'xyz'[flow]}, walls {'xyz'[wall]}: 0.5525" in str(err.value)
    assert f"{foam_check.EXACT_MEAN:.4f}" in str(err.value)


def test_nan_and_missing_results_are_refused():
    with pytest.raises(FoamError):
        foam_check.check_build(_fake_run([float("nan")] * 6)[0])
    with pytest.raises(FoamError, match="wrote no result"):
        foam_check.check_build(lambda *a, **k: None)


def test_installed_build_is_judged_by_its_own_answer():
    runner = get_runner()
    if runner is None:
        pytest.skip("OpenFOAM is not installed")
    means = foam_check.measure_build(runner.run)
    correct = all(abs(v / foam_check.EXACT_MEAN - 1) <= foam_check.TOLERANCE
                  for v in means.values())
    if correct:
        foam_check.check_build(runner.run)
    else:
        with pytest.raises(FoamError):
            foam_check.check_build(runner.run)

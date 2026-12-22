"""Piping -> 3D bridge tests (contract §7). House style: main() + asserts.

Needs the build123d/OCP kernel AND fluids; SKIPS cleanly when either is absent (an
environment SKIP, not a failure — same policy as scripts/gate.sh). A full run does a real
OCCT sweep + STEP export/import and takes a few seconds.

Covers:
  1. A routed run sweeps to a non-empty, positive-volume solid along its 3-D centreline.
  2. All four fitting types build; the assembly exports STEP and re-imports non-empty.
  3. piping_to_part_doc emits a valid aicad.part/1 import envelope pointing at the STEP.
  4. An all-unresolvable doc raises PipingGeometryError (never a bare traceback).

Run (from repo root):  python -m services.piping.test_threed
    # or via pytest:
    python -m pytest services/piping/test_threed.py -q
"""

from __future__ import annotations

import os
import tempfile

try:
    import pytest
except Exception:  # noqa: BLE001
    pytest = None

from services.piping import catalog, schema, threed


def _have_kernel() -> bool:
    if not catalog.have_fluids():
        return False
    try:
        import build123d  # noqa: F401
        return True
    except Exception:  # noqa: BLE001
        return False


HAVE_KERNEL = _have_kernel()
_needs_kernel = (pytest.mark.skipif(not HAVE_KERNEL, reason="build123d/fluids not installed")
                 if pytest else (lambda f: f))


def _sample_doc() -> dict:
    doc = schema.new_piping("Skid line 100")
    doc["runs"].append(schema.new_pipe_run(
        "r1", path=[[0, 0, 0], [1000, 0, 0], [1000, 800, 0], [1000, 800, 600]],
        nps=2, schedule="40"))
    doc["fittings"] += [
        schema.new_fitting("ft1", "elbow", nps=2, origin=(1000, 0, 0),
                           params={"angle": 90, "radius": "LR"}),
        schema.new_fitting("ft2", "tee", nps=2, origin=(0, 0, 0),
                           params={"branch_nps": 2}),
        schema.new_fitting("ft3", "reducer", nps=2, nps2=1.5, origin=(1000, 800, 600)),
        schema.new_fitting("ft4", "flange", nps=2, origin=(-100, 0, 0),
                           params={"flange_class": 150, "flange_face": "RF"}),
    ]
    assert schema.validate_piping(doc) == [], schema.validate_piping(doc)
    return doc


@_needs_kernel
def test_run_sweeps_to_solid():
    doc = schema.new_piping()
    doc["runs"].append(schema.new_pipe_run(
        "r1", path=[[0, 0, 0], [200, 0, 0], [200, 150, 0]], nps=2, schedule="40"))
    with tempfile.TemporaryDirectory() as d:
        res = threed.piping_to_step(doc, os.path.join(d, "run.step"))
    s = res["summary"]
    assert s["n_runs"] == 1 and s["n_skipped"] == 0, s
    assert s["volume"] > 0 and s["total_length"] > 300, s


@_needs_kernel
def test_full_assembly_step_roundtrips():
    doc = _sample_doc()
    with tempfile.TemporaryDirectory() as d:
        step = os.path.join(d, "piping.step")
        res = threed.piping_to_step(doc, step)
        s = res["summary"]
        assert s["n_runs"] == 1 and s["n_fittings"] == 4 and s["n_skipped"] == 0, s
        assert os.path.getsize(step) > 0
        # re-import the STEP -> a non-empty shape (proves valid B-rep landed on disk).
        from build123d import import_step
        shape = import_step(step)
        assert shape is not None and shape.volume > 0

        pd = threed.piping_to_part_doc(doc, step)
        assert pd["schema"] == "aicad.part/1"
        feat = pd["features"][0]
        assert feat["type"] == "import" and feat["params"]["format"] == "step"
        assert os.path.isfile(feat["params"]["source_path"])


@_needs_kernel
def test_pipes_stop_at_their_joints():
    """Two runs meeting at an elbow used to run on through it, and tees and reducers were
    placed without turning them to their pipes."""
    from build123d import import_step
    doc = schema.new_piping()
    for run in (("r1", [[0, 0, 0], [500, 0, 0]], 2), ("r2", [[500, 0, 0], [500, 0, 400]], 2),
                ("r3", [[500, 0, 400], [900, 0, 400]], 2), ("r4", [[500, 0, 400], [100, 0, 400]], 2),
                ("r5", [[900, 0, 400], [1300, 0, 400]], 1)):
        doc["runs"].append(schema.new_pipe_run(run[0], path=run[1], nps=run[2], schedule="40"))
    doc["fittings"] += [
        schema.new_fitting("ft1", "elbow", nps=2, origin=(500, 0, 0), params={"angle": 90, "radius": "LR"}),
        schema.new_fitting("ft2", "tee", nps=2, origin=(500, 0, 400), params={"branch_nps": 2}),
        schema.new_fitting("ft3", "reducer", nps=2, nps2=1, origin=(900, 0, 400)),
        schema.new_fitting("ft4", "valve", nps=2, origin=(250, 0, 0), params={"valve_type": "gate"}),
    ]
    with tempfile.TemporaryDirectory() as d:
        step = os.path.join(d, "joints.step")
        summary = threed.piping_to_step(doc, step)["summary"]
        shape = import_step(step)
    assert summary["n_fittings"] == 4 and not summary["n_skipped"], summary
    solids = shape.solids()
    od = 60.3
    # Nothing is left past the elbow's outside corner.
    corner = [s for s in solids if s.is_inside((500 + od / 2 - 1, 0, -od / 2 + 1))]
    assert not corner, "a pipe pokes through the elbow"
    # The tee's branch leaves downwards, and the reducer narrows towards the NPS 1 pipe.
    assert any(s.is_inside((500 + od / 2 - 2, 0, 350)) for s in solids)
    assert max(s.bounding_box().max.X for s in solids) > 1299
    before = sum(s.is_inside((880, 0, 400 + 26)) for s in solids)
    after = sum(s.is_inside((920, 0, 400 + 26)) for s in solids)
    assert before and not after, (before, after)


@_needs_kernel
def test_unresolvable_doc_raises_clean():
    doc = schema.new_piping()
    doc["runs"].append(schema.new_pipe_run(
        "r1", path=[[0, 0, 0], [10, 0, 0]], nps=999, schedule="40"))  # no such size
    raised = False
    try:
        with tempfile.TemporaryDirectory() as d:
            threed.piping_to_step(doc, os.path.join(d, "x.step"))
    except threed.PipingGeometryError:
        raised = True
    assert raised, "expected PipingGeometryError for all-unresolvable doc"


def main():
    if not HAVE_KERNEL:
        print("test_threed: SKIP (build123d/fluids kernel not installed)")
        return
    test_run_sweeps_to_solid()
    test_full_assembly_step_roundtrips()
    test_pipes_stop_at_their_joints()
    test_unresolvable_doc_raises_clean()
    print("test_threed OK")


if __name__ == "__main__":
    main()

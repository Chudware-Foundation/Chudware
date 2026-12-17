"""SolidWorks compatibility regression: parts go through ``import_part`` as a user's do, without
SolidWorks (the exact native body, then the part's own feature tree read from the file and
rebuilt), and must come out as their rebuilt feature tree at the volume SolidWorks measured.

- The authored fixtures in ``testdata/corpora/sw_fixtures`` (``com_oracle.json`` holds SolidWorks' own
  volumes) run wherever the engine and the native reader do.
- ``testdata/corpora/sw_fixtures/sample_baseline.json`` lists sample parts that ship with SolidWorks,
  chosen to cover the feature types the reader rebuilds; they run when the samples are present
  (``CHUDWARE_SW_SAMPLES``, default the SOLIDWORKS 2026 public documents folder). A part that
  newly rebuilds belongs in the baseline, with the volume SolidWorks reports for it.
"""
from __future__ import annotations

import json
import os
from pathlib import Path

import pytest

from services.mcp import cad_exchange_tools as M
from tools.sw_oracle.roundtrip import _Tools, _close, _tree_kinds, _volume

FIXTURES = Path(__file__).resolve().parents[2] / "testdata" / "corpora" / "sw_fixtures"
SAMPLES = Path(os.environ.get("CHUDWARE_SW_SAMPLES")
               or "C:/Users/Public/Documents/SOLIDWORKS/SOLIDWORKS 2026")
_FIXTURE_VOLUMES = {name: p["mass"]["volume_mm3"] for name, p in json.loads(
    (FIXTURES / "com_oracle.json").read_text(encoding="utf-8"))["parts"].items()}
_SAMPLE_VOLUMES = {rel: p["volume_mm3"] for rel, p in json.loads(
    (FIXTURES / "sample_baseline.json").read_text(encoding="utf-8"))["parts"].items()}

pytestmark = pytest.mark.skipif(not M.cb.available(), reason="CAD engine unavailable")


@pytest.fixture(scope="module")
def import_part(monkeypatch_module):
    monkeypatch_module.delenv("CHUDWARE_SOLIDWORKS_COM", raising=False)   # the native lanes
    t = _Tools()
    M.register_cad_exchange_tools(t)
    return t.tools["import_part"]


@pytest.fixture(scope="module")
def monkeypatch_module():
    mp = pytest.MonkeyPatch()
    yield mp
    mp.undo()


def _rebuilds(import_part, path: Path, sw_volume: float) -> None:
    r = json.loads(import_part(str(path)))
    rec = r.get("feature_recovery") or {}
    try:
        if r.get("import_fidelity") != "exact_native_brep":
            pytest.skip(f"the native SolidWorks reader is unavailable: {r.get('error') or r}")
        assert r.get("feature_source") == "solidworks_tree", rec.get("solidworks_com") or rec
        # what import_part itself demands of a rebuild
        rtol = (M._REBUILD_VOLUME_RTOL_HELIX if "helix" in _tree_kinds(r["doc_id"])
                else M._REBUILD_VOLUME_RTOL)
        v = _volume(r["doc_id"])
        assert v == pytest.approx(sw_volume, rel=rtol), (v, sw_volume)
    finally:
        _close(r.get("doc_id"), r.get("ref_doc_id"), rec.get("ref_doc_id"))


@pytest.mark.parametrize("name", sorted(_FIXTURE_VOLUMES))
def test_an_authored_fixture_rebuilds_from_its_feature_tree(import_part, name):
    _rebuilds(import_part, FIXTURES / name, _FIXTURE_VOLUMES[name])


@pytest.mark.parametrize("rel", sorted(_SAMPLE_VOLUMES))
def test_a_solidworks_sample_part_rebuilds_from_its_feature_tree(import_part, rel):
    path = SAMPLES / rel
    if not path.is_file():
        pytest.skip(f"SolidWorks sample not present: {path}")
    _rebuilds(import_part, path, _SAMPLE_VOLUMES[rel])

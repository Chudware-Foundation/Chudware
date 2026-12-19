"""Freerouting through the ECAD tools: ecad_export(kind='dsn'), ecad_import_ses and
ecad_autoroute(engine='freerouting') (#379).

The session import needs only the engine. The DSN export needs KiCad 10's pcbnew module and
the routing run needs Freerouting; those tests are skipped where either is missing.
Run:  .venv-mcp/bin/python -m pytest services/mcp/test_ecad_freerouting.py -q
"""
from __future__ import annotations

import json
import shutil
import time
from pathlib import Path

import pytest

from services.ecad import freerouting, specctra
from services.mcp import cad_common
from services.mcp.ecad_common import ecad_session
from services.mcp.ecad_tools import register_ecad_tools
from services.mcp.test_ecad_pcb_tools import _crossing_four_layer_board

FIXTURES = Path(__file__).resolve().parents[2] / "testdata/fixtures/ecad/specctra"


@pytest.fixture(autouse=True)
def _isolated_project(tmp_path, monkeypatch):
    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(tmp_path))


class _StubMCP:
    def __init__(self) -> None:
        self.tools: dict = {}

    def tool(self, *a, **k):
        def deco(fn):
            self.tools[fn.__name__] = fn
            return fn
        return deco


@pytest.fixture
def tools() -> dict:
    mcp = _StubMCP()
    register_ecad_tools(mcp)
    return mcp.tools


def _call(tools: dict, name: str, **kw) -> dict:
    return json.loads(tools[name](**kw))


def _board(tmp_path: Path, name: str = "crossing"):
    return ecad_session.open_session(_crossing_four_layer_board(),
                                     path=str(tmp_path / f"{name}.kicad_pcb"))


def _finished(reply: dict, limit_s: float = 600.0) -> dict:
    """The reply of a call that may have gone on as a background job."""
    deadline = time.monotonic() + limit_s
    while reply.get("job_id") and "routed_nets" not in reply:
        job = cad_common._JOBS.get(reply["job_id"])
        assert job is not None, reply
        if job["status"] == "done":
            return job["result"]
        assert job["status"] == "running", job
        assert time.monotonic() < deadline, job.get("progress")
        time.sleep(1.0)
    return reply


def _router_available() -> bool:
    try:
        freerouting.command()
    except freerouting.RouterUnavailable:
        return False
    return True


needs_kicad = pytest.mark.skipif(specctra.kicad_python() is None,
                                 reason="KiCad 10's pcbnew Python module is not installed")
needs_router = pytest.mark.skipif(not (_router_available() and specctra.kicad_python()),
                                  reason="Freerouting (freerouting-cli, or a jar and Java 21+) "
                                         "or KiCad's pcbnew is not installed")


# --------------------------------------------------------------------------- SES import


def test_a_session_replaces_the_unlocked_copper_of_the_nets_it_routes(tools, tmp_path) -> None:
    s = _board(tmp_path)
    ecad_session.apply_ops(s, s.revision, [
        {"op": "pcb_add_track", "net": "H0", "layer": "F.Cu", "width": 0.3,
         "p1": [2, 4], "p2": [20, 10]},
        {"op": "pcb_add_track", "net": "H1", "layer": "F.Cu", "width": 0.3,
         "p1": [2, 6.5], "p2": [10, 6.5]},
    ])
    revision = ecad_session.get_session(s.doc_id).revision
    for name in ("crossing.ses", "crossing.dsn"):
        shutil.copyfile(FIXTURES / name, tmp_path / name)

    r = _call(tools, "ecad_import_ses", path=str(tmp_path / "crossing.ses"), doc_id=s.doc_id)

    assert r["ok"], r
    board = ecad_session.get_session(s.doc_id)
    assert board.revision == revision + 1  # one edit, one undo step
    by_net = {}
    for track in board.doc["tracks"]:
        by_net.setdefault(track["net"], []).append(
            (track["layer"], tuple(track["p1"]), tuple(track["p2"])))
    # the DSN beside the session names its layers: "bottom copper" is B.Cu
    assert by_net["H0"] == [("F.Cu", (2.0, 4.0), (38.0, 4.0))]
    assert sorted(by_net["V0"]) == [("B.Cu", (4.0, 1.5), (4.0, 14.0)),
                                    ("B.Cu", (4.0, 14.0), (4.0, 26.0))]
    assert by_net["H1"] == [("F.Cu", (2.0, 6.5), (10.0, 6.5))]  # not in the session: kept
    (via,) = board.doc["vias"]
    assert via["net"] == "V0" and via["drill"] == 0.3 and via["diameter"] == 0.6
    assert r["routed_nets"] == ["H0", "V0"] and r["failed_nets"] == []
    assert r["airwires_after"] == r["airwires_before"] - 2
    assert r["vias"] == 1 and r["tracks_replaced"] == 1 and r["session_nets"] == 3
    assert any("NOT_ON_BOARD" in w for w in r["warnings"]), r["warnings"]
    assert r["drc"]["ran"], r["drc"]
    # saved to the board's file like any other edit
    assert "(segment" in (tmp_path / "crossing.kicad_pcb").read_text(encoding="utf-8")


def test_a_session_without_its_design_uses_kicads_layer_names(tools, tmp_path) -> None:
    s = _board(tmp_path)
    text = (FIXTURES / "crossing.ses").read_text(encoding="utf-8")
    ses = tmp_path / "alone.ses"
    ses.write_text(text.replace('"top_copper"', "F.Cu").replace('"bottom copper"', "B.Cu")
                   .replace("(base_design crossing)", "(base_design gone)"), encoding="utf-8")
    r = _call(tools, "ecad_import_ses", path=str(ses), doc_id=s.doc_id)
    assert r["ok"] and r["routed_nets"] == ["H0", "V0"], r


def test_a_bad_session_changes_nothing(tools, tmp_path) -> None:
    s = _board(tmp_path)
    revision = ecad_session.get_session(s.doc_id).revision
    bad = tmp_path / "bad.ses"
    bad.write_text("(pcb not_a_session)", encoding="utf-8")
    r = _call(tools, "ecad_import_ses", path=str(bad), doc_id=s.doc_id)
    assert not r["ok"] and r["code"] == "bad_session" and r["board_changed"] is False, r
    r = _call(tools, "ecad_import_ses", path=str(tmp_path / "missing.ses"), doc_id=s.doc_id)
    assert not r["ok"] and r["code"] == "not_found", r
    assert ecad_session.get_session(s.doc_id).revision == revision


# --------------------------------------------------------------------------- engine choice


def test_an_unknown_engine_or_a_missing_router_changes_nothing(tools, tmp_path, monkeypatch) -> None:
    s = _board(tmp_path)
    revision = ecad_session.get_session(s.doc_id).revision
    r = _call(tools, "ecad_autoroute", doc_id=s.doc_id, engine="topor")
    assert not r["ok"] and "engine" in r["error"], r

    def missing():
        raise freerouting.RouterUnavailable("Freerouting is not installed")

    monkeypatch.setattr(freerouting, "command", missing)
    r = _call(tools, "ecad_autoroute", doc_id=s.doc_id, engine="freerouting")
    assert not r["ok"] and r["code"] == "freerouting_unavailable" and r["board_changed"] is False, r
    assert ecad_session.get_session(s.doc_id).revision == revision


# --------------------------------------------------------------------------- DSN export


@needs_kicad
def test_the_dsn_has_power_planes_and_leaves_skipped_nets_out(tools, tmp_path) -> None:
    s = _board(tmp_path)
    out = tmp_path / "out.dsn"
    r = _call(tools, "ecad_export", kind="dsn", path=str(out), doc_id=s.doc_id,
              opts={"skip_nets": ["V7"]})
    assert r["ok"] and r["exists"], r
    assert r["plane_layers"] == ["In1.Cu"] and r["power_layers"] == ["In1.Cu"], r
    assert r["skipped_nets"] == ["V7"]
    design = specctra.parse(out.read_text(encoding="utf-8"))
    nets = [str(net[1]) for net in design.first("network").all("net")]
    assert "V7" not in nets and {"H0", "V0"} <= set(nets), nets
    assert [str(plane[1]) for plane in design.first("structure").all("plane")] == ["GND"]
    assert set(specctra.dsn_layers(design).values()) == {"F.Cu", "In1.Cu", "In2.Cu", "B.Cu"}
    r = _call(tools, "ecad_export", kind="dsn", doc_id=s.doc_id, opts={"bogus": 1})
    assert not r["ok"] and "bogus" in r["error"], r


# --------------------------------------------------------------------------- routing


@pytest.fixture
def _address_space():
    """Lift the test guard's address-space cap (conftest.py, resguard): freerouting-cli is a
    GraalVM native image, which reserves a 32 GB address range at start and cannot start
    under it. The app sets no such cap."""
    try:
        import resource
    except ImportError:  # Windows
        yield
        return
    soft, hard = resource.getrlimit(resource.RLIMIT_AS)
    resource.setrlimit(resource.RLIMIT_AS, (hard, hard))
    try:
        yield
    finally:
        resource.setrlimit(resource.RLIMIT_AS, (soft, hard))


@needs_router
@pytest.mark.usefixtures("_address_space")
def test_freerouting_routes_the_board_and_keeps_signals_off_the_plane(tools, tmp_path) -> None:
    s = _board(tmp_path)
    on_disk = (tmp_path / "crossing.kicad_pcb").read_bytes()
    revision = ecad_session.get_session(s.doc_id).revision

    trial = _finished(_call(tools, "ecad_autoroute", doc_id=s.doc_id, engine="freerouting",
                            passes=20, timeout_s=300, dry_run=True))
    assert trial["ok"] and trial["dry_run"] and trial["routed_nets"], trial
    assert ecad_session.get_session(s.doc_id).revision == revision
    assert (tmp_path / "crossing.kicad_pcb").read_bytes() == on_disk

    r = _finished(_call(tools, "ecad_autoroute", doc_id=s.doc_id, engine="freerouting",
                        passes=20, timeout_s=300))
    assert r["ok"] and r["engine"] == "freerouting" and r["board_changed"], r
    assert r["failed_nets"] == [] and r["airwires_after"] == 0, r
    assert r["plane_layers"] == ["In1.Cu"] and r["router"]["state"] == "COMPLETED", r
    board = ecad_session.get_session(s.doc_id)
    assert board.doc["tracks"] and all(t["layer"] != "In1.Cu" for t in board.doc["tracks"])
    assert r["drc"]["ran"], r["drc"]
    assert Path(r["ses_path"]).is_file() and Path(r["dsn_path"]).is_file()

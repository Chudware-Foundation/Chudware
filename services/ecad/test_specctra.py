"""Specctra DSN editing and SES reading (services/ecad/specctra.py), and the Freerouting log
reader (services/ecad/freerouting.py). Pure Python: no KiCad, no router."""
from __future__ import annotations

from pathlib import Path

import pytest

from services.ecad import freerouting, specctra

FIXTURES = Path(__file__).resolve().parents[2] / "testdata/fixtures/ecad/specctra"


def _dsn() -> str:
    return (FIXTURES / "crossing.dsn").read_text(encoding="utf-8")


def test_the_reader_keeps_kicads_string_quote_and_quoted_names() -> None:
    design = specctra.parse(_dsn())
    assert design.head == "pcb"
    assert design.first("parser").first("string_quote")[1] == '"'
    assert specctra.dsn_layers(design) == {"top_copper": "F.Cu", "In1.Cu": "In1.Cu",
                                           "In2.Cu": "In2.Cu", "bottom copper": "B.Cu"}


def test_planes_become_power_layers_and_skipped_nets_leave_the_netlist() -> None:
    text, info = specctra.adjust_dsn(_dsn(), planes=["In1.Cu"], skip_nets=["V0", "NOPE"],
                                     keepouts=[["top_copper", 1_000_000, 2_000_000, 3_000_000,
                                                2_500_000]])
    design = specctra.parse(text)  # still a well-formed file
    kinds = {str(layer[1]): str(layer.first("type")[1])
             for layer in design.first("structure").all("layer")}
    assert kinds == {"top_copper": "signal", "In1.Cu": "power", "In2.Cu": "signal",
                     "bottom copper": "signal"}
    network = design.first("network")
    assert [str(net[1]) for net in network.all("net")] == ["H0"]
    assert [str(word) for word in network.first("class")[1:3]] == ["kicad_default", "H0"]
    assert "V0" not in [str(word) for word in network.first("class")]
    keepout = design.first("structure").first("keepout").first("polygon")
    # nm with KiCad's y down -> um with y up
    assert [str(word) for word in keepout[1:]] == ["top_copper", "0", "1000", "-2500", "3000",
                                                   "-2500", "3000", "-2000", "1000", "-2000",
                                                   "1000", "-2500"]
    assert info["power_layers"] == ["In1.Cu"] and info["nets"] == ["H0"]
    assert info["skipped_nets"] == ["V0"] and info["unknown_skip_nets"] == ["NOPE"]
    assert info["keepouts"] == 1


def test_plane_layers_follow_the_native_router() -> None:
    doc = {"stackup": {"copper_layers": 4},
           "zones": [{"net": "GND", "layer": "In1.Cu"}, {"net": "GND", "layer": "B.Cu"}]}
    assert specctra.plane_layers(doc) == ["In1.Cu"]  # an outer pour is no plane
    doc["rules"] = {"layer_roles": {"In1.Cu": "signal", "In2.Cu": "plane_pwr"}}
    assert specctra.plane_layers(doc) == ["In2.Cu"]
    assert specctra.plane_layers(doc, ["F.Cu", "B.Cu"]) == ["In1.Cu", "In2.Cu"]
    assert specctra.plane_layers(doc, ["F.Cu", "In1.Cu", "In2.Cu", "B.Cu"]) == []


def test_a_session_reads_in_mm_and_skips_the_routers_fixed_copper() -> None:
    session = specctra.read_session((FIXTURES / "crossing.ses").read_text(encoding="utf-8"))
    assert session["design"] == "crossing"
    assert session["padstacks"]["Via[0-3]_600:300_um"] == {
        "layers": ["top_copper", "bottom copper"], "diameter": pytest.approx(0.6)}
    v0 = session["nets"]["V0"]
    assert v0["wires"][0] == {"layer": "bottom copper", "width": pytest.approx(0.25),
                              "points": [(pytest.approx(4.0), pytest.approx(1.5)),
                                         (pytest.approx(4.0), pytest.approx(14.0))],
                              "fixed": False}
    assert v0["wires"][-1]["fixed"] and v0["vias"][0]["at"] == (pytest.approx(4.0), pytest.approx(14.0))


def test_session_ops_replace_a_nets_unlocked_copper() -> None:
    session = specctra.read_session((FIXTURES / "crossing.ses").read_text(encoding="utf-8"))
    doc = {"stackup": {"copper_layers": 4},
           "nets": [{"name": "H0"}, {"name": "V0"}, {"name": "H1"}],
           "net_classes": {"default": {"via_drill": 0.4, "via_diameter": 0.8}},
           "tracks": [{"id": "t1", "net": "H0"}, {"id": "t2", "net": "H0", "locked": True},
                      {"id": "t3", "net": "H1"}],
           "vias": [{"id": "v1", "net": "V0"}]}
    layers = specctra.dsn_layers(specctra.parse(_dsn()))
    ops, report = specctra.ses_ops(doc, session, layers)
    assert [op for op in ops if op["op"].startswith("pcb_delete")] == [
        {"op": "pcb_delete_track", "id": "t1"}, {"op": "pcb_delete_via", "id": "v1"}]
    tracks = [op for op in ops if op["op"] == "pcb_add_track"]
    assert [(t["net"], t["layer"], t["p1"], t["p2"]) for t in tracks] == [
        ("H0", "F.Cu", [2.0, 4.0], [38.0, 4.0]),
        ("V0", "B.Cu", [4.0, 1.5], [4.0, 14.0]),
        ("V0", "B.Cu", [4.0, 14.0], [4.0, 26.0])]  # the zero-length and fixed wires stay out
    via = next(op for op in ops if op["op"] == "pcb_add_via")
    assert via == {"op": "pcb_add_via", "net": "V0", "at": [4.0, 14.0], "diameter": 0.6,
                   "drill": 0.3, "layers": ["F.Cu", "B.Cu"], "type": "through"}
    assert report["nets"] == ["H0", "V0"] and report["vias"] == 1
    assert report["length_mm"] == pytest.approx(60.5)
    assert report["unknown_nets"] == ["NOT_ON_BOARD"] and report["unknown_layers"] == []


def test_a_file_that_is_not_a_session_is_refused() -> None:
    with pytest.raises(specctra.SpecctraError) as caught:
        specctra.read_session(_dsn())
    assert caught.value.code == "bad_session"
    with pytest.raises(specctra.SpecctraError):
        specctra.parse("(session x (routes")


def test_the_routers_log_becomes_progress() -> None:
    state: dict = {}
    lines = [
        "INFO   [A] Fanout stage started on board 'x' with 2 of 2 SMD pins needing fanout",
        "INFO   [A] Auto-routing stage started on board 'x' with baseline score 216.93 for 85 unrouted items.",
        "INFO   [A] Auto-routing pass #2 on board 'y' was completed in 0.14 seconds with score 968.25 (3 unrouted and 0 violations).",
        "INFO   [A] Optimization stage started on board 'y'. Baseline router score: 978.84",
        "INFO   [A] Optimizer pass #1 on board 'z' was completed in 0.95 seconds with the score of 779.15 (2 unrouted and 1 violations).",
        "INFO   [A] Job 'A' finished with state: TIMED_OUT (elapsed: 5 minutes)",
        "INFO   Saving output file 'b.ses' (SES)...",
    ]
    changed = [freerouting._read_line(line, state) for line in lines]
    assert changed == [True, True, True, True, True, True, False]
    assert state == {"stage": "finished", "unrouted_start": 85, "unrouted": 2, "pass": 2,
                     "optimizer_pass": 1, "violations": 1, "state": "TIMED_OUT"}
    assert freerouting._hms(3725) == "01:02:05"


def test_a_jar_needs_java_21(monkeypatch, tmp_path) -> None:
    jar = tmp_path / "freerouting.jar"
    jar.write_bytes(b"")
    monkeypatch.setattr(freerouting.shutil, "which",
                        lambda name: "/opt/java" if name == "java" else None)
    monkeypatch.setenv(freerouting.JAR_ENV, str(jar))
    monkeypatch.setattr(freerouting, "java_major", lambda _java: 17)
    with pytest.raises(freerouting.RouterUnavailable, match="Java 21"):
        freerouting.command()
    monkeypatch.setattr(freerouting, "java_major", lambda _java: 21)
    assert freerouting.command() == ["/opt/java", "-jar", str(jar), "--gui.enabled=false"]
    monkeypatch.setenv(freerouting.JAR_ENV, str(tmp_path / "missing.jar"))
    with pytest.raises(freerouting.RouterUnavailable, match="not a file"):
        freerouting.command()

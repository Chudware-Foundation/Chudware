"""Offline regression coverage for the Quick quote consent and price boundary."""
from pathlib import Path
import struct
import threading
import time
import zipfile

import pytest

from services.parts import live_quotes as jobs, supplier_quotes as forms
from services.parts.worker_rpc import WORKER_METHODS

prepare = WORKER_METHODS["parts_quote_prepare"]
status = WORKER_METHODS["parts_quote_status"]


@pytest.fixture(autouse=True)
def isolated(monkeypatch):
    monkeypatch.setattr(jobs, "_jobs", {})

    def forbidden(*args):
        raise AssertionError("Offline checks must never access a real supplier")

    monkeypatch.setattr(forms, "compare", forbidden)


def dxf(*variables, newline="\n"):
    """A text DXF with the given header variables: (name, group code, value)."""
    pairs = [(0, "SECTION"), (2, "HEADER")]
    for name, code, value in variables:
        pairs += [(9, name), (code, value)]
    pairs += [(0, "ENDSEC"), (0, "SECTION"), (2, "ENTITIES"), (0, "LINE"), (8, "0"), (10, 0.0),
              (20, 0.0), (11, 1.0), (21, 1.0), (0, "ENDSEC"), (0, "EOF")]
    return "".join(f"{code}{newline}{value}{newline}" for code, value in pairs).encode("ascii")


def binary_dxf(units):
    tags = [(0, b"SECTION"), (2, b"HEADER"), (9, b"$ACADVER"), (1, b"AC1015"), (9, b"$LTSCALE"), (40, 1.0)]
    tags += [(9, b"$INSUNITS"), (70, units)] if units is not None else []
    tags += [(0, b"ENDSEC"), (0, b"EOF")]
    data = b"AutoCAD Binary DXF\r\n\x1a\x00"
    for code, value in tags:
        data += struct.pack("<H", code) + (
            value + b"\0" if isinstance(value, bytes) else
            struct.pack("<d" if isinstance(value, float) else "<h", value))
    return data


def laser(tmp_path):
    path = tmp_path / "plate.dxf"
    path.write_bytes(dxf(("$INSUNITS", 70, 4)))
    packet = prepare({"path": str(path), "category_id": "custom_fab.laser_waterjet", "quantity": 10}, None)
    assert "Conroe" in packet["live_consent"] and "FoxFab" in packet["live_consent"]
    return path, {"token": packet["live_token"]}


def finish(request):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        response = status(request, None)
        if not response["running"]:
            return response
        time.sleep(0.01)
    pytest.fail("Quote thread did not finish")


def test_approval_partial_results_and_reentry(tmp_path, monkeypatch):
    entered, release = threading.Event(), threading.Event()
    calls = []

    def compare(spec, receive):
        calls.append(spec)
        receive({"supplier": "A", "error": "No price"})
        receive({"supplier": "B", "currency": "USD", "subtotal": 50})
        entered.set()
        release.wait(5)
        receive({"supplier": "C", "currency": "USD", "subtotal": 32.42})
        receive({"supplier": "D", "currency": "EUR", "subtotal": 10})

    monkeypatch.setattr(forms, "compare", compare)
    path, request = laser(tmp_path)
    _, second = laser(tmp_path)
    for v in (False, 1, "true"):
        assert not status({**request, "approved": v}, None)["running"]
    assert not calls
    try:
        assert status({**request, "approved": True, "path": "other", "quantity": 1}, None)["running"]
        assert entered.wait(5)
        assert jobs.active_count() == 1
        assert not status({**second, "approved": True}, None)["ok"]
        partial = status({**request, "approved": True}, None)
        assert [r["supplier"] for r in partial["rows"]] == ["B", "A"]
    finally:
        release.set()
    assert [r["supplier"] for r in finish(request)["rows"]] == ["C", "B", "D", "A"]
    assert calls == [{"quantity": 10, "dxf": path.read_bytes()}]
    assert not jobs.active_count()


def test_changed_design_and_invalid_token(tmp_path, monkeypatch):
    path, request = laser(tmp_path)
    path.write_bytes(b"replacement")
    status({**request, "approved": True}, None)
    assert "changed" in finish(request)["error"]
    assert not status({"token": []}, None)["ok"]
    monkeypatch.setattr(jobs, "monotonic", lambda: float("inf"))
    assert not status(request, None)["ok"]
    monkeypatch.setattr(jobs, "in_cell", lambda: True)
    assert status(request, None)["reason"] == "cell_refused"


def test_board_never_leaves_machine(tmp_path, monkeypatch):
    path = tmp_path / "coupon.zip"
    with zipfile.ZipFile(path, "w") as archive:
        archive.writestr("coupon.gtl", "G04 marker*")
    params = dict(category_id="custom_fab.pcb", path=str(path), quantity=10, width_mm=50.8, height_mm=25.4)
    for updates in ({"layers": 4}, {"quantity": 11}, {"height_mm": 0}, {"width_mm": 401}):
        assert "live_token" not in prepare({**params, **updates}, None)
    observed = []
    monkeypatch.setattr(forms, "compare", lambda spec, receive: observed.append(spec))
    packet = prepare(params, None)
    request = {"token": packet["live_token"]}
    status({**request, "approved": True}, None)
    assert not finish(request)["error"]
    assert observed == [{"quantity": 10, "width": 50.8, "height": 25.4}]


def arc(cx, cy, r, a0, a1):
    return {"type": "arc", "center": [cx, cy], "radius": r, "a0": a0, "a1": a1}


def line(*points):
    return {"type": "line", "p1": list(points[:2]), "p2": list(points[2:])}


@pytest.fixture
def open_board(tmp_path, monkeypatch):
    """Quote an open PCB with the given outline. Typed layers and size are deliberately wrong."""
    from services.mcp import core_bridge
    from services.parts import fabrication

    monkeypatch.setattr(fabrication.tempfile, "tempdir", str(tmp_path))

    def quote(shapes, layers=2, graphics=()):
        board = {"stackup": {"copper_layers": layers}, "graphics": list(graphics),
                 "outline": {"shapes": shapes, "closed": True}}

        def call(method, params):
            if method == "ecad_tree":
                return {"kind": "pcb", "tree": board}
            path = Path(params["path"]) / ("top.gbr" if params["kind"] == "gerber" else "holes.drl")
            path.write_text("G04*")
            return {"paths": [str(path)]}

        monkeypatch.setattr(core_bridge, "call", call)
        return prepare({"doc_id": "board", "category_id": "custom_fab.pcb", "quantity": 10,
                        "layers": 6, "width_mm": 11, "height_mm": 12}, None)
    return quote


def test_open_board_live_quote_uses_the_board(open_board, monkeypatch):
    observed = []
    monkeypatch.setattr(forms, "compare", lambda spec, receive: observed.append(spec))
    # 60 x 30 mm, one corner rounded clockwise and a hole in the middle.
    packet = open_board([line(0, 0, 60, 0), line(60, 0, 60, 30), line(60, 30, 5, 30),
                         arc(5, 25, 5, 180, 90), line(0, 25, 0, 0),
                         {"type": "circle", "center": [30, 15], "radius": 4}])
    assert (packet["layers"], packet["width_mm"], packet["height_mm"]) == (2, 60, 30)
    request = {"token": packet["live_token"]}
    status({**request, "approved": True}, None)
    assert not finish(request)["error"]
    assert observed == [{"quantity": 10, "width": 60, "height": 30}]


@pytest.mark.parametrize("shapes", [
    [{"type": "circle", "center": [7, -7], "radius": 25}],
    [arc(7, -7, 25, 13, 163), arc(7, -7, 25, 163, 373)],
    [arc(7, -7, 25, 373, 163), arc(7, -7, 25, 163, 13)],
])
def test_round_board_size_is_exact(open_board, shapes):
    packet = open_board(shapes, layers=4)
    assert (packet["layers"], packet["width_mm"], packet["height_mm"]) == (4, 50, 50)


def test_board_without_closed_outline_is_refused(open_board):
    rect = {"type": "rect", "p1": [0, 0], "p2": [60, 30]}
    polygon = {"type": "gr_poly", "kicad_extra": [["pts"], ["layer", "Edge.Cuts"]]}
    for shapes, graphics in (([], ()), ([line(0, 0, 60, 0), line(60, 0, 60, 30)], ()),
                             ([line(0, 0, 60, 0), line(60, 0, 0, 0)], ()), ([rect], [polygon]),
                             ([rect, {"type": "arc", "p1": [0, 0], "p2": [1, 1]}], ())):
        packet = open_board(shapes, graphics=graphics)
        assert not packet["ok"] and "closed outline" in packet["reason"], (shapes, packet)
    assert open_board([rect], graphics=[{"type": "gr_poly", "kicad_extra": [["layer", "F.SilkS"]]}])["ok"]


# What core/doc/dxf.cpp writes for a flat pattern or drawing: R12, always millimeters.
CHUDWARE_R12 = [("$ACADVER", 1, "AC1009"), ("$DWGCODEPAGE", 3, "ANSI_1252"), ("$INSBASE", 10, "0.0\r\n20\r\n0.0"),
                ("$EXTMIN", 10, "0.0\r\n20\r\n0.0"), ("$EXTMAX", 10, "9.0\r\n20\r\n9.0"),
                ("$LIMMIN", 10, "0.0\r\n20\r\n0.0"), ("$LIMMAX", 10, "9.0\r\n20\r\n9.0"),
                ("$LTSCALE", 40, "1.0"), ("$TEXTSTYLE", 7, "STANDARD")]
LONG = [(f"$USERR{i}", 40, "0.000000000000") for i in range(400)]  # past the first 4096 bytes


@pytest.mark.parametrize("data, refusal", [
    (dxf(("$INSUNITS", 70, 4)), None),
    (dxf(("$INSUNITS", 70, "     4"), newline="\r\n"), None),
    (dxf(*LONG, ("$INSUNITS", 70, 4)), None),
    (dxf(*CHUDWARE_R12, newline="\r\n"), None),
    (binary_dxf(4), None),
    (dxf(("$INSUNITS", 70, 1)), "not in millimeters"),
    (dxf(*LONG, ("$INSUNITS", 70, 1)), "not in millimeters"),
    (dxf(*CHUDWARE_R12, ("$INSUNITS", 70, 1), newline="\r\n"), "not in millimeters"),
    (binary_dxf(1), "not in millimeters"),
    (dxf(("$INSUNITS", 70, 0)), "does not say"),
    (dxf(("$ACADVER", 1, "AC1009")), "does not say"),
    (dxf(("$MEASUREMENT", 70, 1)), "does not say"),
    (b"0\nSECTION\n2\nENTITIES\n0\nENDSEC\n0\nEOF\n", "does not say"),
    (binary_dxf(None), "does not say"),
    (binary_dxf(4)[:60], "Check the file"),
    (b"AutoCAD Binary DXF", "Check the file"),
    (dxf(("$INSUNITS", 70, "mm")), "Check the file"),
], ids=["mm", "mm-crlf", "mm-late", "own-export", "mm-binary", "inch", "inch-late", "r12-inch", "inch-binary",
        "unitless", "r12-no-units", "metric-flag-only", "no-header", "binary-no-units", "binary-cut-short",
        "binary-empty", "bad-value"])
def test_only_millimeter_dxf_is_quoted(tmp_path, data, refusal):
    from services.mcp.cost_tools import _prepare_quote

    path = tmp_path / "plate.dxf"
    path.write_bytes(data)
    packet = prepare({"path": str(path), "category_id": "custom_fab.laser_waterjet", "quantity": 10}, None)
    handoff = _prepare_quote(str(path), "oshcut", 1, None, 2, None, False)
    if refusal is None:
        assert packet["ok"] and packet["live_token"], packet
        assert handoff["reason"] == "upload_handoff_required"
    else:
        assert not packet["ok"] and refusal in packet["reason"] and "live_token" not in packet
        assert handoff["reason"] == "invalid_geometry"
        assert refusal in handoff["hint"] or refusal == "Check the file"


def test_laser_shop_floor_quantity_and_grade():
    assert forms._conroe_result("$50.00", "$5.00 each for 10 parts", 10)["unit_price"] == 5
    with pytest.raises(ValueError):
        forms._conroe_result("$29.80", "$5.00 each for 10 parts", 10)
    fox = ("16 ga steel Finish As cut $3.24 each · $32.42 for 10 ✓ Exact "
           "Economy $32.42 Ships by Jan 4 or sooner Economy trades")
    single = "16 ga steel Finish As cut $25.91 each ✓ Exact Economy $25.91 Ships by Jan 4 Economy trades"
    assert forms._fox_result(single, 1)["subtotal"] == 25.91
    with pytest.raises(ValueError):
        forms._fox_result(fox, 1)
    assert forms._fox_result(fox, 10)["subtotal"] == 32.42
    for invalid in (fox.replace("16 ga", "18 ga"), fox.replace("for 10", "for 100"),
                    fox.replace("Economy $32.42", "Economy $40.00")):
        with pytest.raises(ValueError):
            forms._fox_result(invalid, 10)


def test_pcb_selected_build_row_ignores_freight():
    way = "PCB Price Build Time Qty Total 24hours 10 $19.22 Freight $36.00 Total $55.22"
    assert forms._way_result(way, 10, "$19.22")["subtotal"] == 19.22
    with pytest.raises(ValueError):
        forms._way_result(way, 10, "$55.22")
    jlc = "PCB Build Time 2 days $6.40 Web Price Shipping $25.00"
    assert forms._jlc_result(jlc, 10)["unit_price"] == 0.64
    with pytest.raises(ValueError):
        forms._jlc_result(jlc.replace("$", "€"), 10)


def test_cnc_reject_zero_volume_and_wrong_quantity():
    calloy = ("part.stl · 5× VOLUME 6.00 cm³ CNC Machining Material 6061-T6 Aluminum "
              "Cleaning None Finish As-Machined Standard (±0.125mm) "
              "Calloy's estimate Total $45.00 Includes")
    assert forms._calloy_result(calloy, 5, 6.0)["unit_price"] == 9
    with pytest.raises(ValueError):
        forms._calloy_result(calloy.replace("6.00", "0.00"), 5, 6.0)
    monte = "€197.99 total for 5 pcs Lead time ≈ 5 working days Total (all 5 pieces) €197.99 Estimated machining"
    single = "€178.87 total for 1 pcs Lead time ≈ 5 working days Total €178.87 Estimated machining"
    assert forms._monte_result(single, 1)["subtotal"] == 178.87
    assert forms._monte_result(monte, 5)["currency"] == "EUR"
    with pytest.raises(ValueError):
        forms._monte_result(monte, 1)


@pytest.mark.parametrize("engine_cm3, accepted", [
    (6.0, True), (6.1, True), (5.86, True),
    (0.3661, False),   # 16.4 times the solid: a scaled mesh
    (6000.0, False),   # cm³ mistaken for mm³
    (7.0, False), (0.0, False)])
def test_calloy_volume_matches_engine(engine_cm3, accepted):
    calloy = ("part.stl · 5× VOLUME 6.00 cm³ CNC Machining Material 6061-T6 Aluminum "
              "Cleaning None Finish As-Machined Standard (±0.125mm) "
              "Calloy's estimate Total $45.00 Includes")
    if accepted:
        assert forms._calloy_result(calloy, 5, engine_cm3)["subtotal"] == 45
    else:
        with pytest.raises(ValueError):
            forms._calloy_result(calloy, 5, engine_cm3)


@pytest.mark.parametrize("value", ["$0.00", "$-5.50", "€10.00", "$1,20.00", "$4.20 plus tax", "$5"])
def test_no_unverified_usd(value):
    with pytest.raises(ValueError):
        forms._usd(value)


def test_exact_https_origin():
    origin = "https://example.org/"
    assert forms._same_origin(origin + "quote", origin)
    assert not forms._same_origin("http://example.org", origin)
    assert not forms._same_origin("https://example.org.evil.test", origin)


def test_mesh_uses_facet_checks_when_brep_round_trip_skipped(tmp_path, monkeypatch):
    from services.mcp import core_bridge
    from pathlib import Path
    step = tmp_path / "part.step"
    step.write_bytes(b"example")
    packet = {"quantity": 5, "path": str(step)}
    stages = {"serialized_facet_collapse": {"status": "passed"},
              "source_solid_facet_incidence_and_orientation": {"status": "passed"}}

    volume = {"volume_mm3": 6000.0}

    def export(method, params):
        if method == "eval_mass":
            assert params == {"doc_id": "example"}
            return volume
        assert method == "export_file" and params["format"] == "stl"
        Path(params["path"]).write_bytes(b"0" * 684)
        return {"validated": False, "expected_solids": 1, "validation_stages": stages}

    monkeypatch.setattr(core_bridge, "call", export)
    jobs.offer_live(packet, "custom_fab.cnc_machining", {"doc_id": "example"})
    assert "Calloy" in packet["live_consent"]
    jobs.offer_live(packet, "custom_fab.metal_printing", {"doc_id": "example"})
    spec = jobs._jobs[packet["live_token"]]["spec"]
    assert spec["metal"] and set(spec["files"]) == {"stl"} and spec["stl_volume_cm3"] == 6
    # Without the engine's volume Calloy's figure cannot be checked, so no STL is sent.
    volume["volume_mm3"] = None
    jobs.offer_live(packet, "custom_fab.cnc_machining", {"doc_id": "example"})
    assert "Calloy" not in packet["live_consent"]
    volume["volume_mm3"] = 6000.0
    stages["serialized_facet_collapse"]["status"] = "failed"
    jobs.offer_live(packet, "custom_fab.cnc_machining", {"doc_id": "example"})
    assert "Calloy" not in packet["live_consent"]
    jobs.offer_live(packet, "custom_fab.cnc_machining", {})
    assert "Calloy" not in packet["live_consent"]


def test_dmls_rejects_hybrid_milling_price():
    quote = ("part.stl · 5× VOLUME 6.00 cm³ 3D Printing Material Stainless 316L (DMLS) "
             "Cleaning None Finish As-Printed Standard (±0.125mm) Calloy's estimate Total $829.23 Get")
    assert forms._calloy_result(quote, 5, 6.0, metal=True)["subtotal"] == 829.23
    with pytest.raises(ValueError):
        forms._calloy_result(quote.replace("3D Printing", "2 processes CNC Mill 3D Print"), 5, 6.0, metal=True)
    with pytest.raises(ValueError):
        forms._calloy_result(quote, 5, 6.0)

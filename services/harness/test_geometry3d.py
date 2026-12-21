"""Display geometry plan: wire colours, cavity layout, breakouts and housings."""
from __future__ import annotations

import pytest

from services.harness import geometry3d as G, model as M


def zh_pair(wires: int = 3, colors=("RD", "BK", "blue")) -> dict:
    h = M.new_harness("ZH pair", harness_id="zh")
    M.add_connector(h, ref="M1", family="zh", pins=6,
                    frame=M.make_frame([0, 0, 0], [1, 0, 0], [0, 0, 1]))
    M.add_connector(h, ref="J1", family="jst_zh", pins=6,
                    frame=M.make_frame([60, 0, 0], [-1, 0, 0], [0, 0, 1]))
    for k in range(wires):
        M.add_wire(h, from_=f"M1:{k + 1}", to=f"J1:{k + 1}", insulation_od_mm=0.68,
                   gauge_awg=28, color=colors[k % len(colors)])
    M.add_segment(h, "M1", "J1", [[0, 0, 0], [30, 0, 0], [60, 0, 0]])
    M.recompute_derived(h)
    return h


@pytest.mark.parametrize("color, rgb", [
    ("RD", G.WIRE_COLORS["red"]), ("gray", G.WIRE_COLORS["grey"]),
    ("GNYE", G.WIRE_COLORS["green_yellow"]), ("green/yellow", G.WIRE_COLORS["green_yellow"]),
    ("WH/RD", G.WIRE_COLORS["white"]), ("#ff8000", (1.0, 128 / 255, 0.0)),
    ([0.1, 0.2, 0.3], (0.1, 0.2, 0.3)), ("mauve", None), (None, None), ([2, 0, 0], None),
])
def test_wire_rgb(color, rgb):
    got = G.wire_rgb(color)
    assert got == (pytest.approx(rgb) if rgb else None)


def test_zh_family_and_cavity_row_follow_the_frame():
    h = zh_pair()
    m1 = M.get_connector(h, "M1")
    assert m1["family"] == "jst_zh" and m1["pitch_mm"] == 1.5
    pts = G.cavity_points(m1)
    # normal +X, up +Z: the row runs along up x normal = +Y, centred on the origin.
    assert pts["1"] == pytest.approx([0, -3.75, 0])
    assert pts["6"] == pytest.approx([0, 3.75, 0])
    box = G.housing_envelope(m1)
    assert (box["width_mm"], box["height_mm"], box["depth_mm"]) == pytest.approx((10.5, 3.0, 4.5))
    assert box["x_dir"] == pytest.approx([0, 1, 0])


def test_two_row_cavities_alternate_rows():
    h = M.new_harness("Header", harness_id="hd")
    c, _ = M.add_connector(h, ref="P1", family="header_2p54", pins=4, rows=2,
                           frame=M.make_frame([0, 0, 0], [0, 0, 1], [0, 1, 0]))
    pts = G.cavity_points(c)
    assert pts["1"] == pytest.approx([-1.27, -1.27, 0]) and pts["2"] == pytest.approx([-1.27, 1.27, 0])
    assert pts["3"] == pytest.approx([1.27, -1.27, 0])


def test_plan_trims_the_jacket_and_fans_out_coloured_leads():
    h = zh_pair()
    od = h["segments"][0]["od_mm"]
    plan = G.plan_geometry(h, breakout_mm=8)
    kinds = [b["kind"] for b in plan["bodies"]]
    assert kinds.count("jacket") == 1 and kinds.count("lead") == 6 and kinds.count("housing") == 2
    jacket = next(b for b in plan["bodies"] if b["kind"] == "jacket")
    assert jacket["path"][0] == pytest.approx([8, 0, 0])
    assert jacket["path"][-1] == pytest.approx([52, 0, 0])
    assert jacket["color"] == pytest.approx(G.WIRE_COLORS["black"])
    cav = G.cavity_points(M.get_connector(h, "M1"))
    for lead in (b for b in plan["bodies"] if b["kind"] == "lead" and b["connector"] == "M1"):
        w = M.get_wire(h, lead["wire"])
        assert lead["color"] == pytest.approx(G.wire_rgb(w["color"]))
        # Starts just inside the housing behind its own cavity, ends inside the jacket.
        assert lead["path"][0] == pytest.approx(M.vadd(cav[w["from"]["pin"]], [-0.5, 0, 0]))
        tip = lead["path"][-1]
        assert 8 < tip[0] <= 8 + od and M.vnorm([0, tip[1], tip[2]]) <= (od - 0.68) / 2 + 1e-9
    ends = {tuple(round(c, 6) for c in b["path"][-2]) for b in plan["bodies"] if b["kind"] == "lead"}
    assert len(ends) == 6  # every lead has its own packing slot


def test_single_wire_segment_takes_the_wire_colour_and_short_segments_warn():
    h = zh_pair(wires=1)
    plan = G.plan_geometry(h, breakout_mm=40, jacket_color="#202020")
    jacket = next(b for b in plan["bodies"] if b["kind"] == "jacket")
    assert jacket["color"] == pytest.approx(G.WIRE_COLORS["red"])
    assert jacket["path"][0] == pytest.approx([24, 0, 0])  # capped at 40 % of 60 mm
    assert any("short" in w for w in plan["warnings"])


def test_plan_reports_missing_colours_and_pitchless_connectors():
    h = M.new_harness("Generic", harness_id="g")
    for ref, x in (("A", 0), ("B", 50)):
        M.add_connector(h, ref=ref, family="generic", pins=2,
                        frame=M.make_frame([x, 0, 0], [1 if x == 0 else -1, 0, 0]))
    M.add_wire(h, from_="A:1", to="B:1", insulation_od_mm=1, gauge_awg=24)
    M.add_segment(h, "A", "B", [[0, 0, 0], [50, 0, 0]])
    M.recompute_derived(h)
    plan = G.plan_geometry(h)
    assert not [b for b in plan["bodies"] if b["kind"] == "housing"]
    assert any("render grey" in w for w in plan["warnings"])
    assert any("no pitch" in w for w in plan["warnings"])
    with pytest.raises(M.HarnessError):
        G.plan_geometry(h, jacket_color="mauve")
    with pytest.raises(M.HarnessError):
        G.plan_geometry(h, breakout_mm=-1)


def zh_footprint(angle: float) -> dict:
    """A six-way 1.5 mm footprint with pad 1 at its anchor, as services.ecad stores it."""
    pads = [{"number": str(i + 1), "pos": [1.5 * i, 0.0], "size": [0.9, 1.2], "type": "thru_hole"}
            for i in range(6)]
    pads.append({"number": "", "pos": [3.75, 2.0], "size": [1, 1], "type": "np_thru_hole"})
    return {"ref": "J_M1", "fpid": "Connector_JST:JST_ZH_B6B-ZR_1x06_P1.50mm_Vertical",
            "pos": [138.5, -166.0], "angle": angle, "side": "top", "pads": pads}


@pytest.mark.parametrize("angle", [0.0, 90.0, 180.0])
def test_footprint_frame_puts_cavities_on_the_pads(angle):
    from services.ecad.schema import pad_world

    fp = zh_footprint(angle)
    # Board -> world: turn -90 about z, then move (the AnthroHand R6 controller placement).
    tf = [0, 1, 0, 135, -1, 0, 0, -73.5, 0, 0, 1, -64.5, 0, 0, 0, 1]
    frame, record, _ = M.footprint_frame(fp, 6, tf, height_mm=7.0)
    assert frame["normal"] == pytest.approx([0, 0, 1])
    assert record["pad_pitch_mm"] == pytest.approx(1.5) and record["height_mm"] == 7.0
    h = M.new_harness("Board", harness_id="b")
    conn, _ = M.add_connector(h, ref="J_M1", family="jst_zh", pins=6, frame=frame)
    conn["footprint"] = record
    cav = G.cavity_points(conn)
    for i, pad in enumerate(p for p in fp["pads"] if p["number"]):
        x, y = pad_world(fp, pad)
        assert cav[str(i + 1)] == pytest.approx([135 + y, -73.5 - x, -57.5], abs=1e-4)
    box = G.housing_envelope(conn)
    assert box["depth_mm"] == pytest.approx(7.0)  # down to the board, not the 4.5 mm nominal


def test_footprint_frame_refusals():
    fp = zh_footprint(0.0)
    with pytest.raises(M.HarnessError) as wrong_count:
        M.footprint_frame(fp, 4)
    assert wrong_count.value.code == "footprint_pads_mismatch"
    with pytest.raises(M.HarnessError) as bottom:
        M.footprint_frame({**fp, "side": "bottom"}, 6)
    assert bottom.value.code == "footprint_side_unsupported"
    with pytest.raises(M.HarnessError):
        M.footprint_frame(fp, 6, [1, 0, 0])

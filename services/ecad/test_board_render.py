"""Board raster views (services/ecad/board_render.py) and render_part on a board.

A small 2-layer board built inline: a rounded outline, two SMD resistors (one on the back), a
3-pin THT header, an SOIC, an F.Cu track, a B.Cu track ending in a via, a filled B.Cu GND pour and
an unfilled F.Cu pour. The views must decode at the promised size, put copper where the tracks
are, mirror the bottom view, and say in the caption that a pour is unfilled.

Run:  python -m pytest services/ecad/test_board_render.py -q
"""
from __future__ import annotations

from copy import deepcopy
import io
import json
import time

import pytest
from PIL import Image

from services.ecad import board_render as br
from services.ecad import schema


def _smd_pair(i: int, ref: str, x: float, y: float, angle: float = 0.0,
              side: str = "top") -> dict:
    s = "F" if side == "top" else "B"
    pads = [{"id": f"p{i}{k}", "number": str(k + 1), "pos": [dx, 0.0], "angle": 0,
             "shape": "roundrect", "roundrect_ratio": 0.25, "size": [0.8, 0.95],
             "type": "smd", "layers": [f"{s}.Cu", f"{s}.Mask"], "net": net}
            for k, (dx, net) in enumerate(((-0.8, "SIG"), (0.8, "GND")))]
    return {"id": f"fp{i}", "fpid": "Resistor_SMD:R_0603_1608Metric", "ref": ref,
            "value": "10k", "pos": [x, y], "angle": angle, "side": side, "pads": pads,
            "graphics": [{"type": "rect", "p1": [-1.5, -0.75], "p2": [1.5, 0.75],
                          "layer": f"{s}.CrtYd"},
                         {"type": "text", "text": "REF**", "pos": [0, 1.5],
                          "layer": f"{s}.SilkS"}]}


def make_board() -> dict:
    b = schema.new_board("render_fixture")
    b["outline"] = {"closed": True, "shapes": [
        {"type": "line", "p1": [0, 0], "p2": [30, 0]},
        {"type": "line", "p1": [30, 0], "p2": [30, 20]},
        {"type": "arc", "center": [27, 20], "radius": 3, "a0": 0, "a1": 90},
        {"type": "line", "p1": [27, 23], "p2": [0, 23]},
        {"type": "line", "p1": [0, 23], "p2": [0, 0]}]}
    header = {"id": "fp9", "fpid": "Connector_PinHeader_2.54mm:PinHeader_1x03_P2.54mm_Vertical",
              "ref": "J1", "value": "HDR", "pos": [5, 10], "angle": 0, "side": "top",
              "pads": [{"id": f"p9{k}", "number": str(k + 1), "pos": [0, -2.54 * k],
                        "angle": 0, "shape": "rect" if k == 0 else "circle",
                        "size": [1.7, 1.7], "type": "tht", "layers": ["F.Cu", "B.Cu", "F.Mask", "B.Mask"],
                        "drill": {"diameter": 1.0}, "net": ("SIG", "GND", "VCC")[k]}
                       for k in range(3)],
              "graphics": [{"type": "rect", "p1": [-1.3, -6.4], "p2": [1.3, 1.3],
                            "layer": "F.SilkS", "width": 0.12},
                           {"type": "rect", "p1": [-1.8, -6.9], "p2": [1.8, 1.8],
                            "layer": "F.CrtYd"}]}
    soic = {"id": "fp20", "fpid": "Package_SO:SOIC-8_3.9x4.9mm_P1.27mm", "ref": "U1",
            "value": "IC", "pos": [18, 14], "angle": 90, "side": "top",
            "pads": [{"id": f"p20{k}", "number": str(k + 1),
                      "pos": [-2.475 if k < 4 else 2.475,
                              (-1.905 + 1.27 * (k % 4)) * (1 if k < 4 else -1)],
                      "angle": 0, "shape": "rect", "size": [1.95, 0.6], "type": "smd",
                      "layers": ["F.Cu", "F.Mask"], "net": "SIG"} for k in range(8)],
            "graphics": [{"type": "rect", "p1": [-3.7, -2.7], "p2": [3.7, 2.7],
                          "layer": "F.CrtYd"}]}
    b["footprints"] = [_smd_pair(1, "R1", 12, 5), _smd_pair(2, "R2", 12, 8, 90),
                       _smd_pair(3, "C1", 24, 5, 0, "bottom"), header, soic]
    b["nets"] = [{"name": n, "class": "default"} for n in ("SIG", "GND", "VCC")]
    b["tracks"] = [
        {"id": "t1", "net": "SIG", "layer": "F.Cu", "width": 0.5, "kind": "segment",
         "p1": [5, 10], "p2": [11.2, 5]},
        {"id": "t2", "net": "GND", "layer": "B.Cu", "width": 0.5, "kind": "segment",
         "p1": [5, 7.46], "p2": [20, 7.46]}]
    b["vias"] = [{"id": "v1", "net": "GND", "at": [20, 7.46], "drill": 0.3, "diameter": 0.6,
                  "layers": ["F.Cu", "B.Cu"], "type": "through"}]
    b["zones"] = [
        {"id": "z1", "net": "GND", "layer": "B.Cu",
         "polygon": [[1, 12], [29, 12], [29, 22], [1, 22]],
         "filled_polys": [[[1, 12], [29, 12], [29, 22], [1, 22]]]},
        {"id": "z2", "net": "GND", "layer": "F.Cu",
         "polygon": [[23, 16], [29, 16], [29, 22], [23, 22]]}]
    return b


def _pixel(img: Image.Image, xy) -> tuple[int, int, int]:
    return img.convert("RGB").getpixel((int(round(xy[0])), int(round(xy[1]))))


def test_fixture_is_a_valid_board():
    assert schema.validate_board(make_board()) == []


@pytest.mark.parametrize("view", br.VIEWS)
def test_each_view_renders_at_the_promised_size(view):
    img, caption = br.render_board(make_board(), view)
    assert img.size == (br.TILE[0] * 2, br.TILE[1] * 2)
    buf = io.BytesIO()
    img.save(buf, "PNG")
    again = Image.open(io.BytesIO(buf.getvalue()))
    assert again.size == img.size
    assert br.VIEW_TITLES[view] in caption


def test_grid_is_two_by_two_tiles_and_the_caption_names_the_unfilled_pour():
    board = make_board()
    img, caption = br.render_board(board)
    assert img.size == (br.TILE[0] * 2, br.TILE[1] * 2)
    assert "30 x 23 mm" in caption and "2 copper layers" in caption
    assert "z2" in caption and "ecad_fill_zones" in caption
    assert "z1" not in caption.split("Pour not filled")[1].split(":")[0]


def test_copper_view_puts_layer_colours_on_the_tracks():
    board = make_board()
    size = (br.TILE[0] * 2, br.TILE[1] * 2)
    img = br.render_view(board, "copper", size)
    # F.Cu track midpoint: red dominates
    r, g, b = _pixel(img, br.board_to_pixel(board, "copper", size, (8.1, 7.5)))
    assert r > 150 and r > g + 60 and r > b + 40, (r, g, b)
    # B.Cu track (outside the pour) midpoint: blue dominates
    r, g, b = _pixel(img, br.board_to_pixel(board, "copper", size, (14.0, 7.46)))
    assert b > 150 and b > r + 60, (r, g, b)
    # bare board between them stays dark
    r, g, b = _pixel(img, br.board_to_pixel(board, "copper", size, (26.0, 9.0)))
    assert max(r, g, b) < 80, (r, g, b)


def test_top_view_shows_masked_copper_pads_and_drills():
    board = make_board()
    size = (br.TILE[0] * 2, br.TILE[1] * 2)
    img = br.render_view(board, "top", size)
    track = _pixel(img, br.board_to_pixel(board, "top", size, (8.1, 7.5)))
    substrate = _pixel(img, br.board_to_pixel(board, "top", size, (26.0, 9.0)))
    pad = _pixel(img, br.board_to_pixel(board, "top", size, (11.2, 5.0)))
    drill = _pixel(img, br.board_to_pixel(board, "top", size, (5.0, 10.0)))
    assert track[1] > substrate[1] + 15, (track, substrate)  # copper under mask is lighter
    assert pad[0] > 180 and pad[2] < 120, pad                # exposed pad is gold
    assert max(drill) < 40, drill                            # the drill is a hole


def test_bottom_view_is_mirrored():
    board = make_board()
    size = (br.TILE[0] * 2, br.TILE[1] * 2)
    top = br.board_to_pixel(board, "top", size, (5.0, 10.0))
    bottom = br.board_to_pixel(board, "bottom", size, (5.0, 10.0))
    assert top[0] < size[0] / 2 < bottom[0]
    img = br.render_view(board, "bottom", size)
    pad = _pixel(img, br.board_to_pixel(board, "bottom", size, (24.8, 5.0)))
    assert pad[0] > 180 and pad[2] < 120, pad  # C1 sits on the back


def test_iso_view_draws_board_and_bodies():
    img = br.render_view(make_board(), "iso", (br.TILE[0] * 2, br.TILE[1] * 2)).convert("RGB")
    colours = img.getcolors(maxcolors=1 << 20)
    assert colours and len(colours) > 50
    # FR-4 edge and solder-mask green are both present
    px = img.load()
    w, h = img.size
    seen_green = any(px[x, y][1] > px[x, y][0] + 30 for x in range(0, w, 7) for y in range(0, h, 7))
    assert seen_green


def test_empty_board_without_outline_still_renders():
    b = schema.new_board("empty")
    b["outline"] = {"shapes": [], "closed": False}
    img, caption = br.render_board(b)
    assert img.size == (br.TILE[0] * 2, br.TILE[1] * 2)
    assert "No closed Edge.Cuts outline" in caption


def test_large_board_is_bounded():
    b = make_board()
    b["outline"] = {"closed": True, "shapes": [
        {"type": "rect", "p1": [0, 0], "p2": [200, 200]}]}
    t0 = time.perf_counter()
    img, _ = br.render_board(b)
    assert img.size == (br.TILE[0] * 2, br.TILE[1] * 2)
    assert time.perf_counter() - t0 < 30


def test_render_board_does_not_mutate_the_document():
    board = make_board()
    before = json.dumps(board, sort_keys=True)
    br.render_board(board)
    assert json.dumps(board, sort_keys=True) == before

def dense_board():
    """Three rows of repeated packages and a field of closely spaced passives."""
    b = schema.new_board("Channel bank")
    b["outline"] = {"closed": True, "shapes": [
        {"type": "rect", "p1": [0, 0], "p2": [150, 60]}]}
    header, ic = make_board()["footprints"][-2:]
    names = ("VCC", "SCLK", "DIN", "GND", "CS", "DOUT", "EN", "SIG")
    b["nets"] = [{"name": name, "class": "default"} for name in names]
    b["footprints"] = []
    for i in range(12):
        for part, prefix, y in ((header, "J", 52), (ic, "U", 37), (ic, "U", 14)):
            fp = deepcopy(part)
            fp.update(pos=[8 + 12*i, y], angle=90, ref=prefix + str(i + (13 if y == 14 else 1)))
            fp["id"] = f"fp{1000 + len(b['footprints'])}"
            for k, pad in enumerate(fp["pads"]):
                pad["id"] = fp["ref"] + "_" + pad["number"]
                if prefix == "U":
                    pad["net"] = names[k]
            b["footprints"].append(fp)
        for j in range(12):
            n = i*12 + j + 1
            b["footprints"].append(_smd_pair(n, f"R{n}", 4 + 12*i + 4*(j%3), 22 + 2*(j//3)))
    return b


def test_dense_board_repeats_and_alignment():
    board = dense_board()
    assert schema.validate_board(board) == []
    before = json.dumps(board, sort_keys=True)
    img, caption = br.render_board(board, "top")
    assert "24 matching layouts (U1, U13" in caption
    assert "12 matching layouts (J1" in caption
    assert "144 matching layouts (R1" in caption
    assert "target" in caption
    assert json.dumps(board, sort_keys=True) == before
    fr, cards = br._board_frame(board, "top", img.size, 1)
    assert len(cards) == 3
    for group, (x, y, w, h) in cards:
        assert y > fr.px((0, 0))[1] and x + w < img.width and y + h < img.height
        assert _pixel(img, (x + 5, y + 5)) == br._PANEL
    for fp in board["footprints"]:
        pad = fp["pads"][0]
        pos = schema.pad_world(fp, pad)
        color = _pixel(img, br.board_to_pixel(board, "top", img.size, pos))
        assert max(color) < 50 if pad.get("drill") else color[0] > 165


def test_repeats_keep_orientation_numbering_and_side_separate():
    board = dense_board()
    j1, u1, u13 = board["footprints"][:3]
    j1["side"] = "bottom"
    u1["pads"][0]["number"] = "99"
    u13["angle"] = 180
    board["footprints"][4]["pads"][0]["net"] = "VCC"
    groups = br._repeat_groups(board, "top")
    assert sorted(map(len, groups)) == [11, 22, 144]
    assert not br._repeat_groups(board, "bottom")


def test_label_placement_respects_edges_and_occupied_pixels():
    ink = Image.new("L", (250, 140))
    font = br._font(28)
    assert br._place_label(ink, (100, 1, 140, 30), font, "U1", 10)[0][1] == 40
    ink.paste(255, (0, 0, *ink.size))
    assert br._place_label(ink, (100, 60, 140, 90), font, "U1", 10) is None


def test_target_is_exact_and_uses_mounting_side():
    board = make_board()
    img, note = br.render_board(board, target="C1")
    assert img.size == (1280, 960) and "seen from below" in note
    assert "1=SIG, 2=GND" in note
    with pytest.raises(ValueError, match="is on the bottom"):
        br.render_board(board, "top", target="C1")
    with pytest.raises(ValueError, match="found 0"):
        br.render_board(board, target="C")
    board["footprints"].append(deepcopy(board["footprints"][0]))
    with pytest.raises(ValueError, match="found 2"):
        br.render_board(board, target="R1")

def test_portrait_board_places_details_in_side_margin():
    board = dense_board()
    board["outline"]["shapes"][0]["p2"] = [150, 230]
    fr, cards = br._board_frame(board, "top", (1280, 960), 1)
    assert len(cards) == 3
    assert all(x > fr.px((150, 0))[0] and y+h < fr.height for _, (x, y, w, h) in cards)
    assert not br._board_frame(board, "top", br.TILE, 1)[1]
    assert not br._board_frame(board, "bottom", (1280, 960), 1)[1]
    assert not br._board_frame(board, "copper", (1280, 960), 1)[1]


def test_large_target_keeps_pad_counts_and_bounds_caption():
    board = make_board()
    fp = board["footprints"][-1]
    fp["pads"] = [dict(fp["pads"][0], number=str(i+1), pos=[(i%16)*3, (i//16)*3])
                  for i in range(144)]
    img, note = br.render_board(board, target=fp["ref"])
    assert img.size == (1280, 960)
    assert "144 pads" in note and "16 more pads omitted" in note
    assert "128=SIG" in note and "129=SIG" not in note

def test_overview_keeps_reference_ink_off_visible_routes_and_vias():
    b = make_board()
    fp = _smd_pair(30, "R30", 15, 10)
    b.update(footprints=[fp], tracks=[], vias=[], zones=[])
    # The two routes and via obstruct the preferred three label slots.
    fr = br._fit_frame((0, 0, 30, 20), (1280, 960), False, (0, 0, 0, 0))
    for y in (8.6, 11.4):
        b["tracks"].append({"layer": "F.Cu", "kind": "segment", "width": 0.5,
                            "p1": [10, y], "p2": [20, y]})
    b["vias"] = [{"at": [17, 10], "diameter": 0.6, "drill": 0.3,
                  "layers": ["F.Cu", "B.Cu"], "type": "through"}]
    img = Image.new("RGB", (1280, 960))
    br._paint_references(img, b, fr, "top", [])
    assert img.getbbox() and img.getbbox()[2] <= fr.px((13.5, 10))[0] + 2
    # A fourth obstruction defers the label. No unrelated fifth position is tried.
    b["vias"].append(dict(b["vias"][0], at=[13, 10]))
    img = Image.new("RGB", (1280, 960))
    br._paint_references(img, b, fr, "top", [])
    assert not img.getbbox()


def test_roomy_pad_map_labels_leave_the_copper_clear():
    fp = make_board()["footprints"][-1]
    img, fr = br._pad_map(fp, (1728, 1692), nets=True)
    for pad in fp["pads"]:
        x0, y0, x1, y1 = br._box(fr.pts(br._pad_polygon(fp, pad)))
        inside = img.crop((x0+3, y0+3, x1-3, y1-3))
        assert inside.getcolors() == [(inside.width * inside.height, br._PAD)]

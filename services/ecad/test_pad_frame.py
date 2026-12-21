"""Pad position and direction on turned and back-side footprints (pcb_schema.md, revision v4).

Pads are stored in the library footprint's frame. Every reader must place a pad the same way:
turned by the footprint once, and over the x axis on the back.
"""

from __future__ import annotations

import math

import pytest

from services.ecad import drc, fab_check, pdn, place, schema, threed
from services.mcp import ascii2d, board_flow, ecad_common
from services.plm import visual_diff

POSES = [(side, angle) for side in ("top", "bottom") for angle in (0.0, 45.0, 90.0, 180.0, 270.0)]


def _part(side: str, angle: float, pad_angle: float = 0.0) -> dict:
    layer = "B.Cu" if side == "bottom" else "F.Cu"
    return {"id": "fp1", "ref": "J1", "fpid": "T:P", "pos": [10.0, 20.0], "angle": angle, "side": side,
            "pads": [{"id": "p1", "number": "1", "pos": [2.0, 1.0], "angle": pad_angle, "shape": "rect",
                      "size": [3.0, 0.5], "type": "smd", "layers": [layer], "net": "A"}]}


def _ends(fp: dict) -> list[tuple[float, float]]:
    """The long axis of the pad on the board, worked out from its ends in the part's frame."""
    pad = fp["pads"][0]
    a = math.radians(pad["angle"])
    f, s = math.radians(fp["angle"]), -1.0 if fp["side"] == "bottom" else 1.0
    out = []
    for d in (-1.5, 1.5):
        x, y = pad["pos"][0] + d * math.cos(a), s * (pad["pos"][1] + d * math.sin(a))
        out.append((10.0 + x * math.cos(f) - y * math.sin(f), 20.0 + x * math.sin(f) + y * math.cos(f)))
    return out


@pytest.mark.parametrize("pad_angle", [0.0, 30.0, 90.0])
@pytest.mark.parametrize("side,angle", POSES)
def test_every_reader_places_a_pad_alike(side, angle, pad_angle):
    fp = _part(side, angle, pad_angle)
    pad = fp["pads"][0]
    (x0, y0), (x1, y1) = _ends(fp)
    centre = pytest.approx(((x0 + x1) / 2, (y0 + y1) / 2))
    assert schema.pad_world(fp, pad) == centre
    assert fab_check._pad_world(fp, pad) == centre
    assert ecad_common._pad_world(fp, pad) == centre
    assert visual_diff._pad_world(fp, pad) == centre
    assert ascii2d._fp_point(fp, pad["pos"]) == centre
    assert board_flow._parts_bbox({"footprints": [fp]})[:2] == centre
    assert ecad_common._parts_extents({"footprints": [fp]})[:2] == centre
    cells = ascii2d._board_cell_index({"footprints": [fp]}, "F.Cu", 0.0, 100.0, 1.0, 100, 100)
    assert [o["pos"] for c in cells.values() for o in c if o["kind"] == "pad"] == [centre]
    assert ascii2d._board_focus_crop({"footprints": [fp]}, (x0 + x1) / 2, (y0 + y1) / 2, 0.01)["footprints"] == [fp]

    direction = math.degrees(math.atan2(y1 - y0, x1 - x0))
    assert math.sin(math.radians(schema.pad_world_angle(fp, pad) - direction)) == pytest.approx(0, abs=1e-9)

    board = schema.new_board("frame")
    board["nets"].append({"name": "A", "class": "default"})
    board["footprints"].append(fp)
    board["tracks"].append({"id": "t1", "kind": "segment", "p1": [0, 10], "p2": [25, 35], "width": 0.2,
                            "net": "A", "layer": "In1.Cu"})
    items = pdn._net_items(board, "A")
    grid = pdn._build_grid(board, items, 0.05)
    pdn._rasterise(board, items, grid)
    mask = grid.masks[pad["layers"][0]]
    iy, ix = mask.nonzero()
    assert len(ix) * grid.res ** 2 == pytest.approx(1.5, rel=0.1)
    for along in (-1.4, 0.0, 1.4):
        t = along / 3.0 + 0.5
        at = (x0 + t * (x1 - x0), y0 + t * (y1 - y0))
        cells = pdn._disk_cells(grid, *at, 0.05)
        assert len(cells[0]) and mask[cells].all()


@pytest.mark.parametrize("side,angle", POSES)
def test_a_turned_pad_is_turned_once_in_the_drc_box(side, angle):
    shape = drc._pad_shape(_part(side, angle), _part(side, angle)["pads"][0], 2)
    a = math.radians(angle)
    half = (1.5 * abs(math.cos(a)) + 0.25 * abs(math.sin(a)), 1.5 * abs(math.sin(a)) + 0.25 * abs(math.cos(a)))
    assert shape.half == pytest.approx(half)


def test_the_text_render_boxes_a_turned_part():
    fp = {**_part("bottom", 90.0), "graphics": [{"type": "rect", "layer": "B.CrtYd", "p1": [0, 0], "p2": [4, 1]}]}
    # Flipping then rotating the authored courtyard gives x 0..1, y 0..4 with clearance already included.
    assert ascii2d._world_fp_aabb(fp) == pytest.approx((10.0, 20.0, 11.0, 24.0))


def test_the_text_render_adds_a_margin_to_a_turned_bare_pad():
    fp = _part("bottom", 90.0)
    # The pad is 0.5 by 3 about (11, 22). Only the pad estimate gets a 0.25 mm margin.
    assert ascii2d._world_fp_aabb(fp) == pytest.approx((10.5, 20.25, 11.5, 23.75))


def test_part_extent_uses_the_direction_of_its_pads():
    fp = _part("top", 0.0, 90.0)  # 0.5 wide and 3 high about (2, 1)
    assert place._fp_extent_local(fp) == pytest.approx((1.75, -0.5, 2.25, 2.5))
    flat = threed._footprint_extent(_part("top", 0.0))
    assert threed._footprint_extent(fp) == pytest.approx(flat[::-1])


@pytest.mark.parametrize("side,angle", POSES)
def test_a_3d_part_sits_on_its_pads(side, angle):
    b3d = pytest.importorskip("build123d")
    fp = _part(side, angle)
    # A marker block where the pad is, in the part's own frame.
    block = b3d.Pos(2.0, 1.0, 0.5) * b3d.Box(0.2, 0.2, 1.0)
    centre = threed._place_component(block, fp, 1.6, 0.0).center()
    assert (centre.X, centre.Y) == pytest.approx(schema.pad_world(fp, fp["pads"][0]))
    assert centre.Z == pytest.approx(-0.5 if side == "bottom" else 2.1)


@pytest.mark.parametrize("side,angle", POSES)
def test_the_text_check_joins_a_track_to_a_turned_pad(side, angle):
    first, second = _part(side, angle), _part(side, angle)
    second.update(id="fp2", ref="J2", pos=[40.0, 20.0])
    board = {"footprints": [first, second], "tracks": [{
        "id": "t1", "net": "A", "layer": first["pads"][0]["layers"][0], "width": 0.2,
        "p1": list(schema.pad_world(first, first["pads"][0])),
        "p2": list(schema.pad_world(second, second["pads"][0]))}]}
    assert not [f for f in ascii2d.check_board(board) if f.get("code") == "unconnected_net"]

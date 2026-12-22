"""render_part on an ECAD board: the agent's way to SEE a PCB without KiCad.

The board is adopted into a real engine session (ecad_session.open_session), so this pins the
whole route the in-app agent takes: render_part(doc_id=<board id>) -> board raster grid with the
[Image, caption] shape every render tool returns, save_path copying the exact PNG, one named
view, and clear refusals for a schematic, an unknown view and 3D-only arguments.

Run:  python -m pytest services/mcp/test_render_part_board.py -q
"""
from __future__ import annotations

import time
from pathlib import Path

import pytest
from PIL import Image

import services.paths as paths
from services.ecad.test_board_render import make_board
from services.mcp import cad_common, cad_render_tools
from services.mcp.ecad_common import _ECAD, ecad_session


class _StubMCP:
    def __init__(self) -> None:
        self.tools: dict = {}

    def tool(self, *a, **k):
        def deco(fn):
            self.tools[fn.__name__] = fn
            return fn
        return deco


@pytest.fixture()
def render_part(tmp_path, monkeypatch):
    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", str(tmp_path))
    monkeypatch.setattr(paths, "CACHE", tmp_path / "cache")
    monkeypatch.setattr(cad_common, "_CACHE_PRUNED_AT", {"renders": time.monotonic()})
    mcp = _StubMCP()
    cad_render_tools.register_cad_render_tools(mcp)
    return mcp.tools["render_part"]


@pytest.fixture()
def board_id():
    session = ecad_session.open_session(make_board())
    saved = dict(_ECAD)
    _ECAD["current_pcb"] = _ECAD["current"] = session.doc_id
    yield session.doc_id
    _ECAD.update(saved)
    ecad_session.close_session(session.doc_id)


def test_render_part_on_a_board_returns_the_board_grid(render_part, board_id, tmp_path):
    image, caption = render_part(doc_id=board_id, save_path="figures/board.png")
    with Image.open(image.path) as im:
        assert im.size == (1280, 960)
    assert "30 x 23 mm" in caption and "A Top" in caption and "D Copper" in caption
    assert "2 copper pours" in caption
    saved = tmp_path / "figures" / "board.png"
    assert saved.read_bytes() == Path(image.path).read_bytes()
    assert "saved:" in caption


def test_render_part_board_single_view(render_part, board_id):
    image, caption = render_part(doc_id=board_id, view="copper")
    with Image.open(image.path) as im:
        assert im.size == (1280, 960)
    assert "Copper layers overlaid" in caption and "A Top" not in caption


def test_render_part_board_refuses_unknown_view_and_3d_arguments(render_part, board_id):
    with pytest.raises(ValueError, match="Board views: top, bottom, iso, copper"):
        render_part(doc_id=board_id, view="front")
    with pytest.raises(ValueError, match="section apply to 3D parts"):
        render_part(doc_id=board_id, section="top")


def test_render_part_refuses_a_schematic_with_the_tools_that_draw_it(render_part):
    from services.ecad import schema
    sch = ecad_session.open_session(schema.new_schematic("render_sch"))
    try:
        with pytest.raises(ValueError, match="ecad_plot.*render_schematic_ascii"):
            render_part(doc_id=sch.doc_id)
    finally:
        ecad_session.close_session(sch.doc_id)


def test_board_target_renders_one_footprint(render_part, board_id):
    image, caption = render_part(doc_id=board_id, target="J1")
    with Image.open(image.path) as im:
        assert im.size == (1280, 960)
    assert "J1" in caption and "1=SIG, 2=GND, 3=VCC" in caption
    with pytest.raises(ValueError, match="found 0"):
        render_part(doc_id=board_id, target="J99")

"""Transcript copies of the images an agent turn shows (``tool_images.transcript_copy``)."""
from __future__ import annotations

import base64
import io
import os

import pytest
from PIL import Image

from services.agent import tool_images


@pytest.fixture
def conversation_dir(tmp_path, monkeypatch):
    monkeypatch.setattr(
        tool_images, "transcript_dir", lambda conversation: tmp_path / "agent_images" / conversation
    )
    return tmp_path / "agent_images" / "c7"


def _noise(path, size):
    Image.frombytes("RGB", size, os.urandom(size[0] * size[1] * 3)).save(path)
    return str(path)


def test_small_png_is_copied_byte_for_byte_and_stored_once(tmp_path, conversation_dir):
    source = tmp_path / "render.png"
    Image.new("RGB", (640, 480), (20, 40, 60)).save(source)
    copy = tool_images.transcript_copy(str(source), "c7")
    assert copy is not None and os.path.dirname(copy) == str(conversation_dir)
    with open(copy, "rb") as stored:
        assert stored.read() == source.read_bytes()
    assert tool_images.transcript_copy(str(source), "c7") == copy
    assert len(list(conversation_dir.iterdir())) == 1
    # The copy is what a reopened chat shows once the render cache dropped the original.
    source.unlink()
    assert os.path.isfile(copy)


def test_large_image_is_bounded_in_edge_and_bytes(tmp_path, conversation_dir):
    copy = tool_images.transcript_copy(_noise(tmp_path / "noise.png", (2000, 1500)), "c7")
    assert copy is not None
    assert os.path.getsize(copy) <= tool_images.TRANSCRIPT_BYTES
    with Image.open(copy) as stored:
        assert stored.format in ("PNG", "JPEG")
        assert max(stored.size) <= tool_images.TRANSCRIPT_EDGE_PX


def test_webp_is_stored_in_a_format_the_gui_decodes(tmp_path, conversation_dir):
    source = tmp_path / "shot.webp"
    Image.new("RGBA", (300, 200), (200, 10, 10, 128)).save(source, format="WEBP")
    copy = tool_images.transcript_copy(str(source), "c7")
    assert copy is not None
    with Image.open(copy) as stored:
        assert stored.format in ("PNG", "JPEG")


def test_unreadable_source_gives_no_copy(tmp_path, conversation_dir):
    text = tmp_path / "notes.png"
    text.write_text("not an image", encoding="utf-8")
    assert tool_images.transcript_copy(str(text), "c7") is None
    assert tool_images.transcript_copy(str(tmp_path / "missing.png"), "c7") is None
    assert not conversation_dir.exists() or not list(conversation_dir.iterdir())


def test_conversation_copies_are_bounded_oldest_first(tmp_path, conversation_dir, monkeypatch):
    sizes = []
    copies = []
    for index in range(4):
        source = tmp_path / f"view-{index}.png"
        Image.new("RGB", (400, 300), (index * 40, 0, 0)).save(source)
        sizes.append(source.stat().st_size)
        # Room for two copies: the third and fourth each push the oldest out.
        monkeypatch.setattr(tool_images, "TRANSCRIPT_DIR_BYTES", 2 * max(sizes))
        copy = tool_images.transcript_copy(str(source), "c7")
        assert copy is not None
        os.utime(copy, (1_000_000 + index, 1_000_000 + index))
        copies.append(os.path.basename(copy))
    kept = sorted(entry.name for entry in conversation_dir.iterdir())
    assert kept == sorted(copies[-2:])


def test_transcript_dir_uses_the_gui_session_stem(monkeypatch, tmp_path):
    from services import paths

    monkeypatch.setattr(paths, "CACHE", tmp_path / "cache", raising=False)
    assert tool_images.transcript_dir("c12") == tmp_path / "cache" / "agent_images" / "c12"
    assert tool_images.transcript_dir("a/b:c d").name == "a_b_c_d"
    # The GUI maps every byte outside [A-Za-z0-9_-]; a two-byte character is two.
    assert tool_images.transcript_dir("é").name == "__"
    assert tool_images.transcript_dir("").name == "c0"


def test_content_image_blocks_and_materialize_block(monkeypatch, tmp_path):
    buffer = io.BytesIO()
    Image.new("RGB", (8, 8), (1, 2, 3)).save(buffer, format="PNG")
    data = base64.b64encode(buffer.getvalue()).decode("ascii")
    result = {"content": [{"type": "text", "text": "x"},
                          {"type": "image", "mimeType": "image/png", "data": data},
                          {"type": "image", "mimeType": "text/plain", "data": data},
                          {"type": "image", "mimeType": "image/png", "data": ""}]}
    assert tool_images.content_image_blocks(result) == [{"data": data, "mime": "image/png"}]
    assert tool_images.content_image_blocks({"details": {}}) == []
    stored = {}

    def materialize(raw, mime):
        stored[mime] = raw
        return str(tmp_path / "block.png")

    monkeypatch.setattr(tool_images, "materialize", materialize)
    assert tool_images.materialize_block({"data": data, "mime": "image/png"}) == str(
        tmp_path / "block.png")
    assert stored == {"image/png": buffer.getvalue()}
    assert tool_images.materialize_block({"data": "not base64!", "mime": "image/png"}) is None

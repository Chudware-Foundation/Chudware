"""Parts with large imports for the readers of native files outside the engine (contracts/stepplus.md §50)."""
from __future__ import annotations

import json
import random
import zipfile

import pytest

from services import native_document
from services.mcp.model_card import model_card, read_member
from services.plm import cad_graph, snapshot

_LIMIT = 64 << 10


@pytest.fixture(autouse=True)
def small_limits(monkeypatch):
    """The limits of the engine, a thousandth of their size."""
    monkeypatch.setattr(native_document, "MAX_ENTRY_BYTES", _LIMIT)
    monkeypatch.setattr(native_document, "MAX_GEOMETRY_TEXT_BYTES", 15 * _LIMIT)
    monkeypatch.setattr(snapshot, "_MAX_MEMBER_BYTES", _LIMIT)
    monkeypatch.setattr(snapshot, "_MAX_INFLATED_BYTES", 4 * _LIMIT)


def _text(size):
    return random.Random(1).randbytes(size // 2).hex()


def _part(text, **more):
    return {"schema": "aicad.part/1", "name": "scan", "features": [
        {"id": "f1", "type": "import", "name": "Scan", "params": {"embedded_brep": text}}], **more}


def _write(path, document, compression=zipfile.ZIP_DEFLATED, extra=()):
    with zipfile.ZipFile(path, "w", compression) as archive:
        archive.writestr("document.json", document if isinstance(document, bytes) else json.dumps(document))
        for name, data in extra:
            archive.writestr(name, data)
    return path


def test_every_reader_takes_a_document_with_large_geometry(tmp_path):
    document = _part(_text(6 * _LIMIT))
    path = _write(tmp_path / "scan.step+", document)
    with zipfile.ZipFile(path) as archive:
        assert json.loads(read_member(archive, "document.json")) == document
    assert cad_graph._read_container(path)[0] == document
    exploded = snapshot.explode_container(path)
    assert json.loads(exploded.document_json) == document
    # What the history gives back is a file that is read again.
    restored = snapshot.explode_container(snapshot.reassemble_container(exploded))
    assert restored.document_json == exploded.document_json
    assert model_card(str(path))["content_key"]


def _refused(path):
    with zipfile.ZipFile(path) as archive, pytest.raises((ValueError, zipfile.BadZipFile)):
        read_member(archive, "document.json")
    assert cad_graph._read_container(path) == (None, [], None)
    with pytest.raises((ValueError, zipfile.BadZipFile)):
        snapshot.explode_container(path)


def test_only_geometry_text_passes_the_limit(tmp_path):
    _refused(_write(tmp_path / "notes.step+", _part("AAAA", note=_text(2 * _LIMIT))))
    quoted = '"embedded_brep": "' + _text(2 * _LIMIT) + '"'
    _refused(_write(tmp_path / "quoted.step+", _part("AAAA", note=quoted)))
    # Keys that end in the key with its quotes, and text that needs an escape.
    _refused(_write(tmp_path / "key.step+", _part("AAAA", **{'abc"embedded_brep': _text(2 * _LIMIT)})))
    _refused(_write(tmp_path / "backslash.step+", _part("AAAA", **{'a\\"embedded_brep': _text(2 * _LIMIT)})))
    _refused(_write(tmp_path / "escaped.step+", _part('"' + _text(2 * _LIMIT))))
    _refused(_write(tmp_path / "both.step+", _part(_text(_LIMIT), note=_text(2 * _LIMIT))))


def test_text_that_deflates_to_nothing_or_exceeds_its_limit_is_refused(tmp_path):
    _refused(_write(tmp_path / "ratio.step+", _part("A" * (8 * _LIMIT))))
    _refused(_write(tmp_path / "large.step+", _part(_text(17 * _LIMIT))))


def test_a_document_that_understates_its_size_is_not_inflated_past_it(tmp_path, monkeypatch):
    path = _write(tmp_path / "lying.step+", _part("A" * (60 * _LIMIT)))
    raw = bytearray(path.read_bytes())
    for signature, offset in ((b"PK\x03\x04", 22), (b"PK\x01\x02", 24)):
        at = raw.index(signature) + offset
        raw[at:at + 4] = (1000).to_bytes(4, "little")
    path.write_bytes(raw)
    inflated = []
    read = zipfile.ZipExtFile.read
    monkeypatch.setattr(zipfile.ZipExtFile, "read",
                        lambda self, n=-1: inflated.append(read(self, n)) or inflated[-1])
    _refused(path)
    assert max(map(len, inflated), default=0) <= 1001


def test_geometry_text_has_one_limit_for_the_whole_file(tmp_path):
    part = json.dumps(_part(_text(9 * _LIMIT)))
    path = _write(tmp_path / "two.draw+", part.encode(), extra=[("source/document.json", part)])
    with pytest.raises(ValueError, match="geometry text limit"):
        snapshot.explode_container(path)
    # Beside the geometry a file holds what it held before.
    others = [(f"{i}.bin", _text(_LIMIT - 2)) for i in range(3)]
    large = _part(_text(6 * _LIMIT))
    snapshot.explode_container(_write(tmp_path / "full.step+", large, extra=others))
    with pytest.raises(ValueError, match="aggregate byte limit"):
        snapshot.explode_container(_write(tmp_path / "over.step+", large, extra=[*others, ("4.bin", b"1" * 99)]))


def test_the_limits_are_those_of_the_engine(monkeypatch):
    monkeypatch.undo()
    from pathlib import Path

    header = (Path(__file__).resolve().parents[1] / "core/doc/geometry_text.h").read_text(encoding="utf-8")
    assert f"kMaxGeometryTextBytes = {native_document.MAX_GEOMETRY_TEXT_BYTES >> 20}u * 1024u * 1024u" in header
    assert f"kMaxEditableEntryBytes = {native_document.MAX_ENTRY_BYTES >> 20}u * 1024u * 1024u" in header
    assert f"return bytes > kMaxEditableEntryBytes ? {native_document.MAX_LARGE_RATIO} : 200;" in header

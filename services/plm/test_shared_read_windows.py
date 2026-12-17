"""Readers of a .step+ file while a native save still holds the file it renamed over it.

``publish_open_file`` (core/doc/stepplus.cpp) renames its stage over the target and keeps
that handle, with write and delete access and read sharing only, until it closes. The
Python readers open through ``file_lock.open_shared`` so they read the new file in that
window instead of failing with a sharing violation (issue #147).
"""
from __future__ import annotations

import io
import json
import os
import zipfile
from pathlib import Path

import pytest

from services import file_lock

pytestmark = pytest.mark.skipif(os.name != "nt", reason="Windows share modes only")

DOCUMENT = {"schema": "aicad.part/1", "features": [{"id": "f1", "type": "box"}]}


def _container(document: dict) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("document.json", json.dumps(document))
        zf.writestr("meta.json", json.dumps({"kind": "part", "name": "held"}))
    return buf.getvalue()


@pytest.fixture
def held(tmp_path: Path):
    """A published.step+ whose new content was renamed over it by a handle still open."""
    import ctypes
    from ctypes import wintypes

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    create = kernel.CreateFileW
    create.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                       wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    create.restype = wintypes.HANDLE
    write = kernel.WriteFile
    write.argtypes = [wintypes.HANDLE, wintypes.LPCVOID, wintypes.DWORD,
                      ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]
    set_info = kernel.SetFileInformationByHandle
    set_info.argtypes = [wintypes.HANDLE, ctypes.c_int, wintypes.LPVOID, wintypes.DWORD]
    close = kernel.CloseHandle
    close.argtypes = [wintypes.HANDLE]

    target = tmp_path / "published.step+"
    target.write_bytes(_container({"schema": "aicad.part/1", "features": []}))
    stage = tmp_path / "container.tmp"
    # GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ, CREATE_NEW: the stage
    # handle of publish_open_file.
    handle = create(str(stage), 0x40000000 | 0x00010000 | 0x80, 0x1, None, 1, 0x80, None)
    assert handle not in (None, ctypes.c_void_p(-1).value), ctypes.get_last_error()
    try:
        data = _container(DOCUMENT)
        written = wintypes.DWORD()
        assert write(handle, data, len(data), ctypes.byref(written), None)
        assert written.value == len(data)
        # FILE_RENAME_INFO {union {BOOLEAN ReplaceIfExists; DWORD Flags}; HANDLE RootDirectory;
        # DWORD FileNameLength; WCHAR FileName[]}, FileRenameInfo = 3, as rename_open_file.
        name = str(target).encode("utf-16-le")

        class RenameInfo(ctypes.Structure):
            _fields_ = [("replace", wintypes.DWORD), ("root", wintypes.HANDLE),
                        ("length", wintypes.DWORD),
                        ("name", ctypes.c_ubyte * (len(name) + 2))]

        info = RenameInfo(1, None, len(name))
        ctypes.memmove(info.name, name, len(name))
        assert set_info(handle, 3, ctypes.byref(info), ctypes.sizeof(info)), \
            ctypes.get_last_error()
        assert not stage.exists()
        yield target
    finally:
        close(handle)


def test_plain_open_fails_in_the_window(held: Path) -> None:
    # The condition the helper exists for: without delete sharing the read is refused.
    with pytest.raises(PermissionError):
        open(held, "rb").close()


def test_open_shared_reads_the_published_file(held: Path) -> None:
    with file_lock.open_shared(held) as stream, zipfile.ZipFile(stream) as zf:
        assert json.loads(zf.read("document.json")) == DOCUMENT


def test_open_shared_reports_a_missing_file(tmp_path: Path) -> None:
    with pytest.raises(FileNotFoundError):
        file_lock.open_shared(tmp_path / "missing.step+")


def test_plm_readers_read_the_published_file(held: Path) -> None:
    from services.plm import ai_vc, cad_graph, snapshot

    exploded = snapshot.explode_container(held)
    assert json.loads(exploded.document_json) == DOCUMENT
    assert ai_vc._authored_container_hash(held) is not None
    fingerprint = ai_vc.file_fingerprint(held)
    assert fingerprint is not None and fingerprint["authored_sha256"]
    document, _, digest = cad_graph._read_container(held)
    assert document == DOCUMENT and digest


def test_model_card_reads_the_published_file(held: Path) -> None:
    from services.mcp import model_card

    card = model_card.model_card(held)
    assert card.get("name") == "held", card

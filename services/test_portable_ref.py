"""services.portable_ref: references read and written the same way on every OS (doc_ops §45)."""

from __future__ import annotations

import os
import shutil

from services import portable_ref


def _touch(path):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write("x")
    return path


def test_written_relative_with_forward_slashes(tmp_path):
    board = _touch(str(tmp_path / "proj" / "boards" / "main.kicad_pcb"))
    side = str(tmp_path / "proj" / "out")
    assert portable_ref.to_ref(board, side) == "../boards/main.kicad_pcb"
    assert "\\" not in portable_ref.to_ref(board, side)


def test_absolute_forms_of_every_os():
    assert portable_ref.is_absolute("/home/a/b.step+")
    assert portable_ref.is_absolute("C:\\Users\\a\\b.step+")
    assert portable_ref.is_absolute("c:/Users/a/b.step+")
    assert portable_ref.is_absolute("\\\\server\\share\\a\\b.step+")
    assert not portable_ref.is_absolute("..\\parts\\b.step+")
    assert not portable_ref.is_absolute("parts/b.step+")


def test_windows_relative_reference_with_wrong_case(tmp_path):
    board = _touch(str(tmp_path / "proj" / "Boards" / "Main.kicad_pcb"))
    side = str(tmp_path / "proj" / "out")
    os.makedirs(side)
    found = portable_ref.resolve("..\\boards\\main.kicad_pcb", side)
    assert found and os.path.samefile(found, board)


def test_ambiguous_case_match_is_refused(tmp_path):
    side = tmp_path / "proj"
    _touch(str(side / "a.kicad_pcb"))
    _touch(str(side / "A.kicad_pcb"))
    if len(os.listdir(side)) < 2:  # case-insensitive filesystem
        return
    assert portable_ref.resolve("a.KICAD_PCB", str(side)) is None


def test_absolute_path_from_another_os_after_a_move(tmp_path):
    board = _touch(str(tmp_path / "moved" / "proj" / "boards" / "main.kicad_pcb"))
    side = str(tmp_path / "moved" / "proj" / "out")
    os.makedirs(side)
    stored = "C:\\Users\\someone\\proj\\boards\\main.kicad_pcb"
    found = portable_ref.resolve(stored, side)
    assert found and os.path.samefile(found, board)
    assert portable_ref.names_file(stored, side, board)


def test_sidecar_identity_survives_a_moved_project(tmp_path):
    src = tmp_path / "a" / "proj"
    board = _touch(str(src / "boards" / "main.kicad_pcb"))
    side = str(src / "out")
    os.makedirs(side)
    stored = portable_ref.to_ref(board, side)
    shutil.move(str(src), str(tmp_path / "b"))
    moved_board = str(tmp_path / "b" / "boards" / "main.kicad_pcb")
    moved_side = str(tmp_path / "b" / "out")
    assert portable_ref.names_file(stored, moved_side, moved_board)
    other = _touch(str(tmp_path / "b" / "boards" / "other.kicad_pcb"))
    assert not portable_ref.names_file(stored, moved_side, other)


def test_missing_reference(tmp_path):
    assert portable_ref.resolve("", str(tmp_path)) is None
    assert portable_ref.resolve("gone/none.kicad_pcb", str(tmp_path)) is None
    assert not portable_ref.names_file("gone/none.kicad_pcb", str(tmp_path), "")

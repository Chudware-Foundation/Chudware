"""build.bat finds the installed Visual Studio and recovers an interrupted configure.

Runs the real script with only the Windows system folders on PATH, in a folder without
CMakePresets.json. CMake refusing to configure there is the proof that the script found a
compiler environment and a CMake by itself and went on to configure.
"""
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess

import pytest

ROOT = Path(__file__).resolve().parents[1]
VSWHERE = Path(os.environ.get("ProgramFiles(x86)", "")) / "Microsoft Visual Studio/Installer/vswhere.exe"
pytestmark = pytest.mark.skipif(os.name != "nt" or not VSWHERE.is_file(),
                                reason="needs Windows with Visual Studio or its Build Tools")


def _build_core(repo: Path, **variables: str) -> str:
    shutil.copyfile(ROOT / "build.bat", repo / "build.bat")
    system = Path(os.environ["SystemRoot"])
    path = os.pathsep.join(map(str, (system / "System32", system, system / "System32/WindowsPowerShell/v1.0")))
    result = subprocess.run([os.environ["COMSPEC"], "/d", "/c", r".\build.bat", "core"], cwd=repo,
                            env=dict(os.environ, PATH=path, **variables), stdin=subprocess.DEVNULL,
                            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300)
    assert result.returncode != 0
    return result.stdout + result.stderr


def test_finds_visual_studio_and_cmake_without_a_developer_prompt(tmp_path):
    repo = tmp_path / "check out"
    repo.mkdir()
    # Hide a separately installed CMake, so only the copy inside Visual Studio is left.
    # Windows sets ProgramFiles of a new 64-bit process from ProgramW6432.
    output = _build_core(repo, PROGRAMW6432=str(tmp_path / "no programs"))
    assert "Could not read presets" in output, output


def test_configures_again_after_an_interrupted_configure(tmp_path):
    tree = tmp_path / "build/windows-occt"
    tree.mkdir(parents=True)
    (tree / "CMakeCache.txt").write_text("", encoding="ascii")  # no build.ninja: never generated
    output = _build_core(tmp_path)
    assert "Could not read presets" in output, output

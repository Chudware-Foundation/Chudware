"""A file built with its own CPU flags must not share functions with the rest of the program."""
from __future__ import annotations

import platform
import re
import shutil
import subprocess
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[1]


def test_only_the_wind_tunnel_rows_are_built_for_newer_processors():
    lines = []
    for path in [*REPO.glob("core/**/CMakeLists.txt"), REPO / "host/CMakeLists.txt"]:
        if not any(part.startswith("build") for part in path.relative_to(REPO).parts):
            lines += re.findall(r"^.*(?:-mavx|-mfma|-march=|/arch:).*$", path.read_text(encoding="utf-8"), re.M)
    assert len(lines) == 2 and all("sim/lbm_rows_avx2.cpp" in line for line in lines), lines


@pytest.mark.skipif(platform.system() != "Linux" or platform.machine() != "x86_64"
                    or not (shutil.which("c++") and shutil.which("nm")), reason="needs a Linux x86-64 compiler")
def test_the_avx2_rows_export_nothing_the_linker_could_give_to_other_code(tmp_path):
    """Unoptimised, so that nothing is hidden by inlining. A weak copy built with AVX2 can replace
    the ordinary one everywhere and crash a processor without it."""
    subprocess.run(["c++", "-std=c++17", "-O0", "-mavx2", "-ffp-contract=off", "-Wno-psabi", "-I", REPO / "core",
                    "-c", REPO / "core/sim/lbm_rows_avx2.cpp", "-o", tmp_path / "rows.o"], check=True)
    listing = subprocess.run(["nm", "-C", "--defined-only", "--extern-only", tmp_path / "rows.o"],
                             check=True, capture_output=True, text=True).stdout
    symbols = sorted(line.split(" ", 1)[1].split("(")[0] for line in listing.splitlines())
    assert symbols == [f"T chudware::sim::lbm_avx2::{name}" for name in ("built", "gather_row", "scatter_row")]

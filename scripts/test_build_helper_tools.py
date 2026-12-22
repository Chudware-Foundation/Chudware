"""The Linux helper-program builder: everything except the compiling itself."""
from __future__ import annotations

import hashlib
import importlib.util
import json
import re
import tarfile
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location(
    "build_helper_tools", ROOT / "packaging/linux/build_helper_tools.py")
builder = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(builder)
PINS = builder.PINS

DUMP = """
Dynamic Section:
  NEEDED               libm.so.6
  NEEDED               libc.so.6
  NEEDED               ld-linux-x86-64.so.2
  RPATH                $ORIGIN/../lib
Version References:
  required from libc.so.6:
    0x069691b4 0x00 05 GLIBC_2.34
    0x069691b3 0x00 04 GLIBC_2.2.5
"""


def test_every_program_has_pins_a_recipe_and_a_check():
    assert set(PINS["tools"]) == set(builder.RECIPES)
    used = set()
    for tool, recipe in PINS["tools"].items():
        assert recipe["check"], tool
        used |= set(builder.needed_sources(tool))
        assert set(recipe.get("build_only", [])) <= set(recipe["sources"]), tool
    assert used == set(PINS["sources"])


@pytest.mark.parametrize("name", sorted(PINS["sources"]))
def test_every_source_is_pinned_and_licensed(name):
    pin = PINS["sources"][name]
    assert pin["url"].startswith("https://")
    assert re.fullmatch(r"[0-9a-f]{64}", pin["sha256"])
    assert pin["version"] and pin["license"]
    assert builder.archive_name(name).startswith(f"{name}-{pin['version']}.t")
    if not pin["license_files"]:
        assert any(name in recipe["sources"] and recipe.get("license_text")
                   for recipe in PINS["tools"].values())


def test_fetch_rejects_a_changed_download_and_reuses_a_good_one(tmp_path, monkeypatch):
    origin = tmp_path / "origin.tar.xz"
    origin.write_bytes(b"source")
    pin = {"version": "1", "url": origin.as_uri(), "sha256": hashlib.sha256(b"other").hexdigest()}
    monkeypatch.setitem(PINS["sources"], "demo", pin)
    folder = tmp_path / "sources"
    with pytest.raises(builder.BuildError, match="SHA-256"):
        builder.fetch("demo", folder)
    assert list(folder.iterdir()) == []

    pin["sha256"] = hashlib.sha256(b"source").hexdigest()
    path = builder.fetch("demo", folder)
    origin.unlink()
    assert builder.fetch("demo", folder) == path


def test_a_portable_program_has_no_problems():
    assert builder.elf_problems("bin/x", DUMP, set(), set()) == []


@pytest.mark.parametrize(("line", "problem"), [
    ("  NEEDED               libssl.so.3", "needs libssl.so.3"),
    ("  RUNPATH              /build/lib", "looks for libraries in /build/lib"),
    ("    0x1 0x00 02 GLIBC_2.99", "needs glibc 2.99"),
])
def test_anything_the_package_does_not_carry_is_a_problem(line, problem):
    assert problem in "\n".join(builder.elf_problems("bin/x", DUMP + line + "\n", set(), set()))


def test_bundled_and_declared_libraries_are_allowed():
    dump = DUMP + "  NEEDED               libmpi.so.40\n  NEEDED               libstdc++.so.6\n"
    assert builder.elf_problems("bin/x", dump, {"libmpi.so.40"}, {"libstdc++.so.6"}) == []


def test_packing_the_same_files_twice_gives_the_same_bytes(tmp_path):
    results = []
    for number, name in enumerate(("one", "two")):
        folder = tmp_path / name / "tree"
        (folder / "bin").mkdir(parents=True)
        for file in (("b", "a") if number else ("a", "b")):
            (folder / "bin" / file).write_text(file)
        results.append(builder.pack(folder, tmp_path / name / "x.tar.xz"))
    assert results[0] == results[1]
    with tarfile.open(tmp_path / "one/x.tar.xz") as tar:
        assert tar.getnames() == ["bin", "bin/a", "bin/b"]


def test_license_texts_and_the_source_list_go_into_the_package(tmp_path):
    src = {name: tmp_path / "src" / name for name in builder.needed_sources("calculix")}
    for name, folder in src.items():
        for file in PINS["sources"][name]["license_files"]:
            (folder / file).parent.mkdir(parents=True, exist_ok=True)
            (folder / file).write_text(f"{name} terms")
    stage = tmp_path / "stage"
    builder.add_licenses("calculix", src, stage, [])
    assert (stage / "licenses/GPL-2.0.txt").read_text() == "git terms"
    assert (stage / "licenses/openblas/lapack-netlib/LICENSE").is_file()
    listed = json.loads((stage / "licenses/SOURCES.json").read_text())
    assert [item["name"] for item in listed] == PINS["tools"]["calculix"]["sources"]


def test_a_source_without_its_license_file_stops_the_build(tmp_path):
    with pytest.raises(builder.BuildError, match="license file COPYING"):
        builder.add_licenses("libredwg", {"libredwg": tmp_path}, tmp_path / "stage", [])


def test_licenses_are_read_from_a_librarys_own_archive(tmp_path):
    folder = tmp_path / "lib-1"
    (folder / "deep").mkdir(parents=True)
    (folder / "LICENSE.txt").write_text("terms")
    (folder / "deep/COPYING").write_text("someone else's")
    archive = tmp_path / "lib.tar.gz"
    with tarfile.open(archive, "w:gz") as tar:
        tar.add(folder, "lib-1")
    assert builder.archived_licenses(archive) == {"LICENSE.txt": b"terms"}

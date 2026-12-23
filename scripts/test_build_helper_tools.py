"""The Linux helper-program builder: everything except the compiling itself."""
from __future__ import annotations

import hashlib
import importlib.util
import json
import re
import sys
import tarfile
import zipfile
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
    checks = (ROOT / "packaging/linux" / builder.CHECK).read_text(encoding="utf-8")
    used = set()
    for tool, recipe in PINS["tools"].items():
        assert f"\n{tool})\n" in checks, tool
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


def test_license_texts_one_folder_deeper_are_found(tmp_path):
    for inside in ("LICENSES/LZ4.txt", "expat/COPYING"):
        archive = tmp_path / "lib.zip"
        with zipfile.ZipFile(archive, "w") as pack:
            pack.writestr(f"lib-1/{inside}", "terms")
            pack.writestr("lib-1/src/deep/LICENSE", "of something else")
        assert builder.archived_licenses(archive) == {Path(inside).name: b"terms"}


def test_programs_are_tried_on_the_systems_the_packages_are_tested_on():
    smoke = (ROOT / "packaging/linux/smoke_distros.sh").read_text(encoding="utf-8")
    assert set(PINS["systems"]) == set(re.findall(r"(?m)^smoke (\S+)", smoke))
    command = builder.test_command("podman", "fedora:44", "true", "git", ROOT)
    assert f"{ROOT}:/tool:ro" in " ".join(command) and "--memory=8g" in command


@pytest.mark.parametrize("speed, wrong", [(1.0078125, False), (0.56, True)])
def test_an_openfoam_that_gets_channel_flow_wrong_is_refused(monkeypatch, speed, wrong):
    def run(command, **_options):
        case = Path(next(part for part in command if part.endswith(":/case"))[:-len(":/case")])
        assert (case / "system/blockMeshDict").is_file()
        (case / "3000").mkdir(exist_ok=True)
        rows = "\n".join([f"({speed} {speed} {speed})"] * 768)
        (case / "3000/U").write_text(f"internalField nonuniform List<vector>\n768\n(\n{rows}\n)\n;\n")
        return builder.subprocess.CompletedProcess(command, 0, "", "")

    monkeypatch.setattr(builder.subprocess, "run", run)
    assert ("incorrectly" in builder.flow_error("podman", "fedora:44", ROOT)) == wrong


def test_a_stopped_build_continues_without_repeating_finished_commands(tmp_path, monkeypatch):
    monkeypatch.setattr(builder, "needed_sources", lambda tool: [])
    count = tmp_path / "count"
    count.write_text("")

    def compile_twice():
        b = builder.Build("git", tmp_path, tmp_path, 1)
        add = "import sys; open(sys.argv[1], 'a').write('x')"
        b.run(sys.executable, "-c", add, count, cwd=tmp_path)
        b.run(sys.executable, "-c", add, b.stage / "program", cwd=tmp_path)
        return b

    compile_twice()
    assert (compile_twice().stage / "program").is_file()
    assert count.read_text() == "x"


def test_the_source_bundle_holds_the_sources_and_the_scripts(tmp_path, monkeypatch):
    kept = tmp_path / "libredwg.tar.xz"
    kept.write_bytes(b"source")
    monkeypatch.setattr(builder, "fetch", lambda name, folder: kept)
    result = builder.pack_source("libredwg", tmp_path, [], tmp_path / "x-source.tar")
    with tarfile.open(tmp_path / "x-source.tar") as tar:
        assert set(tar.getnames()) == {*builder.SCRIPTS, "sources/libredwg.tar.xz"}
    assert result["sha256"] == builder.sha256(tmp_path / "x-source.tar")


def test_a_source_is_unpacked_once_and_found_again_beside_a_link(tmp_path):
    (tmp_path / "tree/demo-1").mkdir(parents=True)
    archive = tmp_path / "demo.tar.gz"
    with tarfile.open(archive, "w:gz") as tar:
        tar.add(tmp_path / "tree/demo-1", "demo-1")
    top = builder.unpack(archive, tmp_path / "src/demo")
    (top / "built").touch()
    try:
        (top.parent / "beside").symlink_to(tmp_path, target_is_directory=True)
    except OSError:
        pass  # Windows without the right to make links
    assert builder.unpack(archive, tmp_path / "src/demo") == top
    assert (top / "built").is_file()


def test_a_link_out_of_a_source_is_left_out(tmp_path):
    archive = tmp_path / "demo.tar.gz"
    with tarfile.open(archive, "w:gz") as tar:
        folder, link = tarfile.TarInfo("demo-1"), tarfile.TarInfo("demo-1/include")
        folder.type, folder.mode = tarfile.DIRTYPE, 0o755
        link.type, link.linkname = tarfile.SYMTYPE, "/opt/X11/include"
        tar.addfile(folder)
        tar.addfile(link)
    assert list(builder.unpack(archive, tmp_path / "src/demo").iterdir()) == []


def test_the_license_ledger_names_every_program_and_library_version():
    ledger = (ROOT / "contracts/licenses.md").read_text(encoding="utf-8")
    section = ledger.split("### Linux builds made by Chudware")[1].split("\n## ")[0]
    for tool, recipe in PINS["tools"].items():
        for name in set(recipe["sources"]) - set(recipe.get("build_only", [])):
            if name != "openfoam-thirdparty":  # listed by what is used from it
                pin = PINS["sources"][name]
                assert pin["version"] in section and pin["license"] in section, name

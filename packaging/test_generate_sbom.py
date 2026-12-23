"""The SBOM names what a payload holds, and its hand-kept table matches what the build fetches."""
from __future__ import annotations

import json
import struct
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import generate_sbom  # noqa: E402


def test_the_table_matches_the_build():
    assert generate_sbom.check() == []


def test_a_changed_or_new_download_is_noticed(tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
    table = json.loads(generate_sbom.NATIVE.read_text(encoding="utf-8"))
    changed = tmp_path / "table.json"
    glfw = next(entry for entry in table["components"] if entry["name"] == "GLFW")
    old, glfw["pins"] = glfw["pins"], "f" * 40
    changed.write_text(json.dumps(table), encoding="utf-8")
    monkeypatch.setattr(generate_sbom, "NATIVE", changed)
    problems = generate_sbom.check()
    assert len(problems) == 2
    assert problems[0].startswith("GLFW: " + "f" * 40)
    assert problems[1] == f"CMakeLists.txt downloads {old}, which is not in the table"


def test_versions_that_the_build_states():
    entries = json.loads(generate_sbom.NATIVE.read_text(encoding="utf-8"))["components"]
    cef = next(entry for entry in entries if entry["name"] == "Chromium Embedded Framework")
    for name in cef["pinned_in"]:
        assert cef["version"] in (generate_sbom.REPO / name).read_text(encoding="utf-8")
    names = {entry["name"] for entry in entries} | {"CPython"}
    assert {entry["inside"] for entry in entries if "inside" in entry} <= names


def _payload(root: Path, platform: str, extra: dict[str, bytes]) -> Path:
    windows = platform == "windows-x86_64"
    site = "sidecars/python/Lib/site-packages" if windows else "usr/lib/chudware-python/lib/python3.14/site-packages"
    contents = {
        f"{site}/httpx-0.28.1.dist-info/METADATA":
            b"Metadata-Version: 2.4\nName: httpx\nVersion: 0.28.1\nLicense: BSD-3-Clause\n"
            b"Requires-Dist: Any.IO>=3\nRequires-Dist: h2; extra == 'http2'\n\nbody\n",
        f"{site}/any_io-4.0.dist-info/METADATA":
            b"Metadata-Version: 2.4\nName: any-io\nVersion: 4.0\nLicense-Expression: MIT\n\n",
        f"{site}/h2-4.1.dist-info/METADATA":
            b"Metadata-Version: 2.1\nName: h2\nVersion: 4.1\n"
            b"Classifier: License :: OSI Approved\nClassifier: License :: OSI Approved :: MIT License\n\n",
        f"{site}/setuptools/_vendor/copied-1.0.dist-info/METADATA": b"Name: copied\nVersion: 1.0\n\n",
        **extra,
    }
    for name, data in contents.items():
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    (root / "payload-manifest.v1.json").write_text(json.dumps({
        "version": "9.8.7", "platform": platform.split("-")[0], "arch": "x86_64",
        "files": [{"path": name, "sha256": f"{index:064x}"} for index, name in enumerate(contents)],
    }), encoding="utf-8")
    return root


def _run(root: Path, platform: str) -> dict:
    out = root / "out" / "sbom.json"
    assert generate_sbom.main(["--payload", str(root), "--platform", platform,
                               "--version", "9.8.7", "--out", str(out)]) == 0
    return json.loads(out.read_text(encoding="utf-8"))


def _check_references(sbom: dict) -> None:
    refs: list[str] = []

    def walk(item: dict) -> None:
        refs.append(item["bom-ref"])
        for child in item.get("components", ()):
            walk(child)

    walk(sbom["metadata"]["component"])
    for item in sbom["components"]:
        walk(item)
    assert len(refs) == len(set(refs))
    for entry in sbom["dependencies"]:
        assert {entry["ref"], *entry["dependsOn"]} <= set(refs)


def test_a_windows_payload(tmp_path: Path, capsys: pytest.CaptureFixture[str]):
    runtime = b"\0" * 64 + b"\xbd\x04\xef\xfe" + struct.pack("<III", 0x10000, 14 << 16 | 44, 35211 << 16)
    sbom = _run(_payload(tmp_path, "windows-x86_64", {
        "vcruntime140.dll": runtime, "TKernel.dll": b"", "chudware.exe": b"", "new.dll": b"",
    }), "windows-x86_64")
    _check_references(sbom)
    by_name = {item["name"]: item for item in sbom["components"]}
    assert by_name["Microsoft Visual C++ runtime"]["version"] == "14.44.35211.0"
    assert [child["name"] for child in by_name["Open CASCADE Technology"]["components"]] == ["TKernel.dll"]
    assert by_name["any-io"]["licenses"] == [{"expression": "MIT"}]
    assert by_name["httpx"]["licenses"] == [{"license": {"name": "BSD-3-Clause"}}]
    assert by_name["h2"]["licenses"] == [{"license": {"name": "MIT License"}}]
    assert "copied" not in by_name
    needs = {entry["ref"]: entry["dependsOn"] for entry in sbom["dependencies"]}
    assert needs["pkg:pypi/httpx@0.28.1"] == ["pkg:pypi/any-io@4.0"]
    # A file nobody claimed is in the list and reported; Chudware's own programs are neither.
    assert by_name["new.dll"]["type"] == "file"
    output = capsys.readouterr().out
    assert "new.dll" in output and "chudware.exe" not in output

    tools = {tool["title"] for tool in json.loads(generate_sbom.TOOLS_LOCK.read_text(encoding="utf-8"))["tools"]
             if tool["platform"] == "windows-x86_64"}
    optional = {item["name"] for item in sbom["components"] if item.get("scope") == "optional"}
    assert optional == tools | {"Oh My Pi (omp)"}


def test_a_linux_payload(tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
    monkeypatch.setattr(generate_sbom.shutil, "which", lambda name: None)
    sbom = _run(_payload(tmp_path, "linux-x86_64", {
        "licenses/SOURCES.txt": b"Source packages:\nopenblas-0.3.29-2.fc44.src.rpm\n",
        "usr/lib/libocl.so": b"",
    }), "linux-x86_64")
    _check_references(sbom)
    by_name = {item["name"]: item for item in sbom["components"]}
    assert by_name["openblas"]["purl"] == "pkg:rpm/fedora/openblas@0.3.29-2.fc44?arch=src"
    assert by_name["OpenCAMLib"]["components"][0]["name"] == "usr/lib/libocl.so"
    assert "FFmpeg" not in by_name or by_name["FFmpeg"]["scope"] == "optional"
    assert "Microsoft Visual C++ runtime" not in by_name


def test_another_payload_is_refused(tmp_path: Path):
    root = _payload(tmp_path, "linux-x86_64", {})
    with pytest.raises(SystemExit, match="9.8.7"):
        generate_sbom.build(root, "linux-x86_64", "9.8.6")

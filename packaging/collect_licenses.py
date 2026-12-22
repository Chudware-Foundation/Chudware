#!/usr/bin/env python3
"""Gather the licence texts of everything the installers carry into one folder.

Run with the release Python, whose installed packages are the ones inside the sidecars:

    collect_licenses.py --build-dir build/windows-occt --host-build-dir host/build-win \\
        --cef-dir <CEF SDK> --out <host bin>/licenses

Leave --cef-dir out for a host built with WebView2 instead of CEF (the Microsoft Store build).

The Linux packages also carry libraries of the build host's distribution. List the files they
were copied from in --system-libs, one path per line; the RPM database names their licences.

Fails if the licence of a component that must be present is missing.
"""

from __future__ import annotations

import argparse
import importlib.metadata
import re
import shutil
import subprocess
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
LICENSE_NAME = re.compile(r"^(licen[cs]e|copying|notice|thirdpartynotices|occt_lgpl_exception)", re.I)
SOURCE_SUFFIXES = {".py", ".pyc", ".c", ".h", ".cpp", ".hpp", ".js", ".ts"}
# The only members of the OCCT third-party pack the installer ships.
OCCT_PACK = ("ffmpeg", "freeimage", "freetype", "jemalloc", "openvr", "tbb")
REQUIRED = ("opencascade", "lib3mf", "onnxruntime", "imgui", "glfw", "eigen", "opennurbs",
            "opencamlib", "boost", "python/numpy")
REQUIRED_WINDOWS = ("freeimage", "freetype", "tbb", "ffmpeg", "jemalloc", "openvr")
# Upstream's OCCT pack and lib3mf archive leave these texts out, so they are kept here.
REPO_TEXTS = REPO / "packaging" / "licenses"


def add_text(text: Path, folder: Path) -> None:
    """Copy `text` into `folder`. Every distinct text is kept: one whose name is taken, in any
    letter case, is numbered (LICENSE-2.txt), and an identical one is not copied again."""
    folder.mkdir(parents=True, exist_ok=True)
    present = {path.name.casefold(): path for path in folder.iterdir()}
    content = text.read_bytes()
    name, number = text.name, 1
    while taken := present.get(name.casefold()):
        if taken.is_file() and taken.read_bytes() == content:
            return
        number += 1
        name = f"{text.stem}-{number}{text.suffix}"
    (folder / name).write_bytes(content)


def copy_texts(source: Path, out: Path, *, recursive: bool = False) -> None:
    for path in sorted(source.rglob("*") if recursive else source.glob("*")):
        if path.is_file() and LICENSE_NAME.match(path.name) and path.suffix.lower() not in SOURCE_SUFFIXES:
            add_text(path, out)


def dependency_name(directory: Path) -> str:
    return re.sub(r"(-git-[0-9a-f]+|-src|-\d[\d.]*.*|-vc14.*)$", "", directory.name).lower()


def _rpm(*args: str) -> list[str]:
    return subprocess.run(["rpm", *args], check=True, capture_output=True, text=True).stdout.splitlines()


def collect_system(libraries: list[Path], out: Path) -> None:
    """Licence texts of the distribution packages `libraries` belong to, in a folder each."""
    if not libraries:
        raise SystemExit("--system-libs lists no libraries")
    siblings: dict[str, list[str]] = {}
    for line in _rpm("-qa", "--qf", "%{SOURCERPM} %{NAME}.%{ARCH}\n"):
        source, _, package = line.partition(" ")
        siblings.setdefault(source, []).append(package)
    missing = []
    sources = sorted({line for library in libraries
                      for line in _rpm("-qf", "--qf", "%{SOURCERPM}\n", str(library.resolve()))})
    # Names the exact source of each bundled library, as the copyleft ones require.
    (out / "SOURCES.txt").write_text(
        "Source packages of the bundled system libraries (Fedora):\n" + "\n".join(sources) + "\n",
        encoding="utf-8")
    for source in sources:
        # A split package keeps its licence in one of the packages built with it.
        texts = [Path(text) for package in siblings[source]
                 for text in _rpm("-q", "--licensefiles", package)]
        # Some packages file theirs under documentation instead.
        texts += [Path(text) for package in siblings[source]
                  for text in _rpm("-qd", package) if LICENSE_NAME.match(Path(text).name)]
        texts = [text for text in texts if text.is_file()]
        name = source.removesuffix(".src.rpm").rsplit("-", 2)[0].lower()
        if not texts:
            missing.append(name)
            continue
        for text in texts:
            add_text(text, out / name)
    if missing:
        raise SystemExit(f"no licence text found for the system packages: {', '.join(missing)}; "
                         "install them with their documentation (dnf --setopt=tsflags=)")


def collect(build_dir: Path, host_build_dir: Path, cef_dir: Path | None, out: Path,
            system_libraries: list[Path] | None = None) -> None:
    if out.exists():
        shutil.rmtree(out)
    for root in (build_dir / "_deps", build_dir / "authenticated-source", host_build_dir / "_deps"):
        for directory in sorted(root.glob("*")):
            if directory.is_dir():
                copy_texts(directory, out / dependency_name(directory))
    # The Boost headers sit one folder down, under the archive's own top folder.
    for text in sorted((build_dir / "authenticated-source" / "boost").glob("boost-*/LICENSE_1_0.txt")):
        add_text(text, out / "boost")
    occt = build_dir / "authenticated-sdk" / "occt"
    for directory in sorted([*occt.glob("opencascade-*"), *occt.glob("3rdparty-*/*")]):
        name = dependency_name(directory)
        if name in OCCT_PACK or name == "opencascade":
            copy_texts(directory, out / name)
            for text in directory.glob("license-*.txt"):  # FreeImage's naming
                add_text(text, out / name)
    if cef_dir is not None:
        for name in ("LICENSE.txt", "CREDITS.html"):
            add_text(cef_dir / name, out / "cef")
    if system_libraries is not None:
        collect_system(system_libraries, out)
    for directory in sorted(REPO_TEXTS.iterdir()):
        if system_libraries is not None and directory.name in OCCT_PACK:
            continue
        for text in sorted(directory.iterdir()):
            add_text(text, out / directory.name)
    for name, source in (("glad", "extern/glad"), ("earcut", "extern/mapbox"), ("fonts", "assets/fonts")):
        copy_texts(REPO / source, out / name)
    add_text(REPO / "assets/fonts/OFL.txt", out / "fonts")
    for package in importlib.metadata.distributions():
        name = re.sub(r"[^a-z0-9]+", "-", (package.metadata["Name"] or "unknown").lower())
        for entry in package.files or ():
            path = Path(str(package.locate_file(entry)))
            if (LICENSE_NAME.match(entry.name) and path.is_file()
                    and entry.suffix.lower() not in SOURCE_SUFFIXES
                    and "_vendor" not in entry.parts):
                add_text(path, out / "python" / name)
    required = REQUIRED if system_libraries is not None else REQUIRED + REQUIRED_WINDOWS
    required += ("webview2" if cef_dir is None else "cef",)
    missing = [name for name in required if not any((out / name).glob("*"))]
    if missing:
        raise SystemExit(f"no licence text found for: {', '.join(missing)}")
    print(f"collected {sum(p.is_file() for p in out.rglob('*'))} licence texts into {out}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("--build-dir", "--host-build-dir", "--out"):
        parser.add_argument(option, type=Path, required=True)
    parser.add_argument("--cef-dir", type=Path)
    parser.add_argument("--system-libs", type=Path)
    args = parser.parse_args()
    libraries = None if args.system_libs is None else [
        Path(line) for line in args.system_libs.read_text(encoding="utf-8").splitlines() if line]
    collect(args.build_dir, args.host_build_dir, args.cef_dir, args.out, libraries)


if __name__ == "__main__":
    main()

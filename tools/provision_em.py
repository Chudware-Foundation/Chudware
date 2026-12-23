"""Build openEMS, the full-wave solver of ``services.sim.em``, from its pinned source on Linux.

    python -m tools.provision_em             # is it there?
    python -m tools.provision_em --install   # build it into ~/opt/openEMS, about ten minutes

Upstream publishes Windows builds only, which Chudware's setup installs from
``services/installer/tools.lock.json``. openEMS is GPL-3.0-or-later and runs as a separate program:
nothing here is installed into a Python environment. Nothing needs root either; when the system lacks
a library to build with, its packages are named and nothing is changed.
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
if str(REPO) not in sys.path:
    sys.path.insert(0, str(REPO))

from services.sim.em import openems  # noqa: E402

SOURCE = "https://github.com/thliebig/openEMS-Project.git"
VERSION = "v0.37.0"
# A commit names the exact source, its submodules included.
COMMIT = "974294ba7d812ef5a46a4760593057aee7ce6866"
MODULES = ("fparser", "CSXCAD", "openEMS")
PACKAGES = {
    "dnf": "cmake ninja-build gcc-c++ git tinyxml-devel hdf5-devel vtk-devel boost-devel CGAL-devel",
    "apt-get": "cmake ninja-build g++ git libtinyxml-dev libhdf5-dev libvtk9-dev libboost-all-dev libcgal-dev",
}


def status() -> dict:
    """Never raises."""
    found = openems.status()
    return {"tool": "openems", **found, "path": openems.find(),
            "hint": None if found["installed"] else "python -m tools.provision_em --install"}


def _run(*command: object) -> None:
    print("[provision] $", *command, flush=True)
    subprocess.run([str(part) for part in command], check=True)


def install() -> bool:
    """Build and check it. False, with the reason printed, when that is not possible."""
    if status()["installed"]:
        return True
    if not sys.platform.startswith("linux"):
        print("[provision] on Windows Chudware's setup installs openEMS; there is no build for other systems")
        return False
    missing = [name for name in ("git", "cmake", "ninja", "c++") if not shutil.which(name)]
    if missing:
        print(f"[provision] missing: {', '.join(missing)}")
        return _explain()
    source = Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache") / "chudware" / f"openEMS-{VERSION}"
    prefix = Path(os.environ.get("CHUDWARE_OPENEMS") or Path.home() / "opt" / "openEMS").expanduser()
    try:
        if not (source / ".git").exists():
            _run("git", "clone", "--branch", VERSION, "--depth", 1, SOURCE, source)
        head = subprocess.run(["git", "-C", source, "rev-parse", "HEAD"], check=True, capture_output=True,
                              text=True).stdout.strip()
        if head != COMMIT:
            print(f"[provision] {source} is at {head}, not at the pinned {COMMIT}: refusing to build it")
            return False
        _run("git", "-C", source, "submodule", "update", "--init", "--depth", 1, *MODULES)
        for module in MODULES:
            build = source / "build" / module
            _run("cmake", "-S", source / module, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                 f"-DCMAKE_INSTALL_PREFIX={prefix}", "-DCMAKE_INSTALL_LIBDIR=lib",
                 f"-DFPARSER_ROOT_DIR={prefix}", f"-DCSXCAD_ROOT_DIR={prefix}")
            _run("cmake", "--build", build, "-j", max(1, (os.cpu_count() or 2) // 4))
            _run("cmake", "--install", build)
    except (OSError, subprocess.CalledProcessError) as exc:
        print(f"[provision] the build failed: {exc}")
        return _explain()
    found = status()
    print(f"[provision] {found['detail']}")
    return found["installed"]


def _explain() -> bool:
    manager = next((name for name in PACKAGES if shutil.which(name)), "apt-get")
    print(f"[provision] it is built with these packages: {PACKAGES[manager]}")
    return False


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="openEMS, the full-wave solver")
    parser.add_argument("--install", action="store_true", help="build it from the pinned source")
    if parser.parse_args(argv).install and not install():
        return 1
    found = status()
    print(json.dumps(found, indent=2))
    return 0 if found["installed"] else 1


if __name__ == "__main__":
    sys.exit(main())

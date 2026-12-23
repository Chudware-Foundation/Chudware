"""LibreDWG tool discovery (``dwg2dxf`` reads DWG 2D entities) and the pinned provisioning descriptor.

LibreDWG is GPL-3.0, so Chudware never links or bundles it (contracts/licenses.md). It runs
only as a subprocess, found first in the per-user managed install that
``scripts/provision_libredwg.py`` builds from the pinned upstream release on the user's own
machine, then on ``PATH``. ``core/doc/dwg.cpp`` (``libredwg_tool``) resolves the same two locations in the
same order; keep them in lockstep.
"""
from __future__ import annotations

import os
import shutil
from pathlib import Path

LIBREDWG_VERSION = "0.15"
LIBREDWG_REPOSITORY = "https://github.com/LibreDWG/libredwg"
LIBREDWG_SOURCE_URL = (
    "https://github.com/LibreDWG/libredwg/releases/download/0.15/libredwg-0.15.tar.xz")
LIBREDWG_SOURCE_SHA256 = "fa24ad4798fcb68ac3432bc6658f037a58d094bde764fa2ca32d86a25266b48d"
LIBREDWG_WIN64_URL = (
    "https://github.com/LibreDWG/libredwg/releases/download/0.15/libredwg-0.15-win64.zip")
LIBREDWG_WIN64_SHA256 = "d1470a554df855d6adc6423e6e6dc564ff1ac64506d552c34816ce6b454e23da"


def install_dir() -> Path:
    """Managed install root: ``<appdata>/Chudware/tools/libredwg`` (executables in ``bin/``)."""
    from services.paths import appdata_root
    return appdata_root() / "tools" / "libredwg"


def tool(name: str) -> str | None:
    """Absolute path of LibreDWG tool *name* (e.g. ``dwg2dxf``): managed install, then PATH."""
    exe = name + (".exe" if os.name == "nt" else "")
    candidate = install_dir() / "bin" / exe
    if candidate.is_file() and os.access(candidate, os.X_OK):
        return str(candidate)
    return shutil.which(name)

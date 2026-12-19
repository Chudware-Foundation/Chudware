"""Start one of our own modules in a child process, from source or from a release sidecar."""
from __future__ import annotations

import os
import sys
from pathlib import Path


def module_argv(module: str) -> list[str]:
    """Command that runs *module*: ``-m`` under an interpreter, or the sidecar's own
    ``--module`` dispatcher (services/compiled_entry.py, which lists the modules it accepts).

    A sidecar is not a Python interpreter, and the ``sys.executable`` Nuitka reports names a
    file that does not exist. The child runs the unpacked program directly: going through
    the onefile wrapper would unpack-check for seconds, and needs the user's cache directory.
    """
    if "__compiled__" in globals():
        return [_own_program(), "--module", module]
    return [sys.executable, "-m", module]


def _own_program() -> str:
    if os.name == "nt":
        import ctypes

        buffer = ctypes.create_unicode_buffer(32768)
        if not ctypes.windll.kernel32.GetModuleFileNameW(None, buffer, len(buffer)):
            raise ctypes.WinError()
        return buffer.value
    if sys.platform.startswith("linux"):
        return os.readlink("/proc/self/exe")
    return sys.executable


def install_dir() -> Path | None:
    """The installation a release sidecar runs from, the folder holding the app, the engine
    library and omp_extension.ts; None when running from source.

    A Windows sidecar is a standalone folder in ``<app>/sidecars/<name>``
    (packaging/windows/build_sidecars.ps1). A Linux one is a onefile program in the app's
    own folder, which Nuitka reports as ``containing_dir`` instead of its unpack directory;
    for a standalone program that is the parent of its folder.
    """
    if "__compiled__" not in globals():
        return None
    folder = Path(_own_program()).parent
    if folder.parent.name == "sidecars":
        return folder.parent.parent
    return Path(__compiled__.containing_dir)  # noqa: F821 — defined by Nuitka

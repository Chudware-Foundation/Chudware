"""Start one of our own modules in a child process, from source or from a release sidecar."""
from __future__ import annotations

import os
import sys
from pathlib import Path

from services.packaged import packaged, payload_dir


def module_argv(module: str) -> list[str]:
    """Command that runs *module*: ``-m`` under an interpreter, or the sidecar's own
    ``--module`` dispatcher (services/compiled_entry.py, which lists the modules it accepts).

    A sidecar is not a plain Python interpreter: its launcher runs only that dispatcher
    (packaging/launcher/sidecar_launcher.c), so the child starts the same program again.
    """
    if packaged():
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

    The sidecar launcher names it (services/packaged.py): on Linux the folder holding the
    launcher, and for the Windows programs in ``<app>/sidecars/``
    (packaging/windows/build_sidecars.ps1) the parent of their folder.
    """
    return payload_dir()

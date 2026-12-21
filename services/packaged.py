"""Whether this process is an installed release sidecar, and where its installation is.

A release runs our Python inside the bundled interpreter that ``chudware-worker`` and
``chudware-mcp`` embed (packaging/launcher/sidecar_launcher.c). The launcher passes
``-X chudware_payload=<directory>``: the folder holding the launcher itself, beside the
engine, the daemon and the app. A source run has no such option. The macOS bundle still
compiles the sidecars with Nuitka, which defines ``__compiled__`` in every compiled module,
this one included.
"""
from __future__ import annotations

import sys
from pathlib import Path


def payload_dir() -> Path | None:
    """The installed sidecar's own directory, or None when running from source."""
    value = sys._xoptions.get("chudware_payload")
    if isinstance(value, str) and value:
        return Path(value)
    compiled = globals().get("__compiled__")
    if compiled is not None:
        return Path(compiled.containing_dir)
    return None


def packaged() -> bool:
    return payload_dir() is not None

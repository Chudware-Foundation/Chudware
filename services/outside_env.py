"""The environment for programs that are not part of Chudware (OpenFOAM, CalculiX, slicers).

The Linux launcher (AppRun) puts the app's own libraries first on ``LD_LIBRARY_PATH``. A program
built against other versions of them can crash or fail to start. This is the Python side of
``host/src/platform/host_tool_env.h`` and follows the same rule.
"""
from __future__ import annotations

import os
import sys

from services import packaged

_KEY = "LD_LIBRARY_PATH"


def outside_env() -> dict[str, str]:
    """A copy of ``os.environ`` without the installed app's library folders on
    ``LD_LIBRARY_PATH``. Entries the user set stay, in their order; an empty one is dropped,
    because it means the current folder. Run from source, nothing is taken away."""
    env = dict(os.environ)
    payload = packaged.payload_dir()
    if payload is None or not sys.platform.startswith("linux") or _KEY not in env:
        return env
    ours = os.path.realpath(payload.parent / "lib")
    kept = [folder for folder in env[_KEY].split(":") if folder
            and not (os.path.realpath(folder) + os.sep).startswith(ours + os.sep)]
    if kept:
        env[_KEY] = ":".join(kept)
    else:
        del env[_KEY]
    return env

"""Open a web page in the user's own browser."""
from __future__ import annotations

import os
import shutil
import subprocess
import webbrowser

from services.outside_env import outside_env


def open_url(url: str) -> bool:
    """Whether a browser was asked to show *url*. ``webbrowser`` cannot be given an environment,
    so the Linux package, whose library folders a browser must not load, uses ``xdg-open``."""
    env = outside_env()
    launcher = shutil.which("xdg-open") if env != dict(os.environ) else None
    if launcher is None:
        return webbrowser.open(url)
    subprocess.Popen([launcher, url], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                     stderr=subprocess.DEVNULL, start_new_session=True, env=env)
    return True

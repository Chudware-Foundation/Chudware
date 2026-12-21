"""The worker's ping answers without importing the CAD stack."""
from __future__ import annotations

import json
import subprocess
import sys
from importlib import metadata
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]


def test_ping_reports_build123d_without_importing_it():
    try:
        expected = metadata.version("build123d")
    except metadata.PackageNotFoundError:
        pytest.skip("build123d is not installed here")
    probe = (
        "import json, sys\n"
        "from services import worker_main\n"
        "reply = worker_main._ping({}, lambda *a: None)\n"
        "print(json.dumps({'reply': reply, 'imported': 'build123d' in sys.modules}))\n"
    )
    out = subprocess.run([sys.executable, "-c", probe], cwd=ROOT, capture_output=True,
                         text=True, timeout=120, check=True).stdout
    seen = json.loads(out.strip().splitlines()[-1])
    assert seen["reply"] == {"pong": True, "build123d": expected, "protocol": 2}
    # Importing build123d (OCP, numpy, ...) was 2 s of a 3 s worker start.
    assert seen["imported"] is False

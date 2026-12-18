"""services/__init__.py caps OpenBLAS threads so numpy does not commit a buffer per core."""
from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def _blas_threads(env_value: str | None) -> str:
    env = {k: v for k, v in os.environ.items() if k != "OPENBLAS_NUM_THREADS"}
    if env_value is not None:
        env["OPENBLAS_NUM_THREADS"] = env_value
    env["PYTHONPATH"] = str(ROOT)
    out = subprocess.run(
        [sys.executable, "-c", "import os, services; print(os.environ['OPENBLAS_NUM_THREADS'])"],
        capture_output=True, text=True, check=True, env=env, cwd=str(ROOT),
    )
    return out.stdout.strip()


def test_services_import_caps_blas_threads():
    assert _blas_threads(None) == "2"


def test_an_explicit_setting_wins():
    assert _blas_threads("8") == "8"

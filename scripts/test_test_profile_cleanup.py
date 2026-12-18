"""Removal of a test session's private profile (conftest._remove_test_directory)."""
from __future__ import annotations

import os
import subprocess
import sys
import tempfile
from pathlib import Path

import pytest

import conftest

windows_only = pytest.mark.skipif(sys.platform != "win32",
                                  reason="only Windows refuses to delete a file in use")


def _profile():
    directory = tempfile.TemporaryDirectory(prefix="chudware-profile-test-")
    home = Path(directory.name) / "home"
    home.mkdir()
    (home / "module.bin").write_bytes(b"loaded by a helper")
    return directory, home


def test_an_unused_profile_is_removed():
    directory, _ = _profile()
    conftest._remove_test_directory(directory)
    assert not os.path.exists(directory.name)


@windows_only
def test_a_profile_a_leftover_process_still_uses_is_removed():
    pytest.importorskip("psutil")
    directory, home = _profile()
    holder = subprocess.Popen(
        [sys.executable, "-c",
         "import sys, time; held = open(sys.argv[1], 'rb'); print('ready', flush=True); "
         "time.sleep(120)", str(home / "module.bin")],
        env=dict(os.environ, USERPROFILE=str(home)), stdout=subprocess.PIPE, text=True)
    try:
        assert holder.stdout.readline().strip() == "ready"
        conftest._remove_test_directory(directory, wait_seconds=20)
        assert not os.path.exists(directory.name)
        assert holder.wait(timeout=10) != 0   # stopped, not left to finish its sleep
    finally:
        holder.kill()
        holder.wait()
        holder.stdout.close()


@windows_only
def test_a_profile_that_cannot_be_removed_is_reported_not_raised():
    directory, home = _profile()
    with open(home / "module.bin", "rb"):   # this process is never stopped
        with pytest.warns(UserWarning, match="was not removed"):
            conftest._remove_test_directory(directory, wait_seconds=1)
        assert os.path.exists(home / "module.bin")
    directory.cleanup()
    assert not os.path.exists(directory.name)

"""Programs outside Chudware start without the packaged app's libraries."""
from __future__ import annotations

import os
import subprocess
import sys

import pytest

from services import packaged
from services.outside_env import outside_env

pytestmark = pytest.mark.skipif(not sys.platform.startswith("linux"),
                                reason="only the Linux launcher sets LD_LIBRARY_PATH")


def test_only_the_apps_own_folders_are_taken_off(tmp_path, monkeypatch):
    usr = tmp_path / "app/usr"
    (usr / "lib/cxxrt-36").mkdir(parents=True)
    alias = tmp_path / "alias"
    alias.symlink_to(tmp_path / "app")
    monkeypatch.setattr(packaged, "payload_dir", lambda: usr / "bin")
    monkeypatch.setenv("LD_LIBRARY_PATH", f"{usr}/lib/cxxrt-36:{alias}/usr/lib:/mine:{usr}/library::/opt/x")
    monkeypatch.setenv("SOMETHING", "else")
    env = outside_env()
    assert env["LD_LIBRARY_PATH"] == f"/mine:{usr}/library:/opt/x" and env["SOMETHING"] == "else"
    assert os.environ["LD_LIBRARY_PATH"].startswith(str(usr))       # the app keeps its own

    monkeypatch.setenv("LD_LIBRARY_PATH", f"{usr}/lib")
    assert "LD_LIBRARY_PATH" not in outside_env()


def test_a_source_run_keeps_everything(monkeypatch):
    monkeypatch.setattr(packaged, "payload_dir", lambda: None)
    monkeypatch.setenv("LD_LIBRARY_PATH", "/a::/b")
    assert outside_env() == dict(os.environ)


def test_it_is_cheap_to_import():
    code = "import sys, services.outside_env; assert not {'numpy', 'services.sim'} & set(sys.modules)"
    subprocess.run([sys.executable, "-c", code], check=True)

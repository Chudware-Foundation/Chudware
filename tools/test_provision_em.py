"""tools.provision_em: pinned, without root and without touching a Python environment. Offline."""
from __future__ import annotations

import subprocess
from types import SimpleNamespace

import pytest

from tools import provision_em as pe


@pytest.fixture
def absent(monkeypatch, tmp_path):
    monkeypatch.setenv("CHUDWARE_OPENEMS", str(tmp_path / "openEMS"))
    monkeypatch.setenv("XDG_CACHE_HOME", str(tmp_path / "cache"))
    monkeypatch.setattr(pe.sys, "platform", "linux")
    return tmp_path


def test_absent_is_reported_and_exits_1(absent, capsys):
    assert pe.main([]) == 1
    assert '"installed": false' in capsys.readouterr().out


def _record(monkeypatch, head):
    commands = []

    def run(command, **_):
        commands.append([str(part) for part in command])
        return SimpleNamespace(stdout=head + "\n", returncode=0)
    monkeypatch.setattr(pe.shutil, "which", lambda name: f"/usr/bin/{name}")
    monkeypatch.setattr(pe.subprocess, "run", run)
    return commands


def test_the_build_is_pinned_and_needs_no_root(absent, monkeypatch):
    commands = _record(monkeypatch, pe.COMMIT)
    pe.install()
    words = {word for command in commands for word in command}
    assert {"git", "cmake", pe.VERSION, f"-DCMAKE_INSTALL_PREFIX={absent / 'openEMS'}"} <= words
    assert not {"sudo", "dnf", "apt-get", "pip"} & words


def test_other_source_is_not_built(absent, monkeypatch, capsys):
    commands = _record(monkeypatch, "0" * 40)
    assert pe.install() is False
    assert not any("cmake" in command for command in commands)
    assert "refusing" in capsys.readouterr().out


def test_a_failed_build_names_the_packages(absent, monkeypatch, capsys):
    monkeypatch.setattr(pe.shutil, "which", lambda name: f"/usr/bin/{name}")

    def fail(command, **_):
        raise subprocess.CalledProcessError(1, command)
    monkeypatch.setattr(pe.subprocess, "run", fail)
    assert pe.install() is False
    assert "vtk" in capsys.readouterr().out

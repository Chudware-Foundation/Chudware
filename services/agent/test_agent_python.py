"""The agent's shell gets a working ``python`` and ``pip`` with Chudware's own packages."""
from __future__ import annotations

import os
import subprocess
import sys
import zipfile
from pathlib import Path

import pytest

from services.agent import agent_python

REPO = Path(__file__).resolve().parents[2]
SOURCE = (str(Path(agent_python.__file__).resolve()),)
RELEASE = ("-m", "services.compiled_entry", "--module", "python")
RELEASE_AS_SYS_EXECUTABLE = ("-m", "services.compiled_entry")


def _run(command, tmp_path: Path, *arguments: str, stdin: str = "") -> subprocess.CompletedProcess:
    env = dict(os.environ, PYTHONPATH=str(REPO), CHUDWARE_AGENT_PACKAGES=str(tmp_path / "packages"))
    return subprocess.run([*command, *arguments], cwd=tmp_path, env=env, input=stdin,
                          capture_output=True, text=True, encoding="utf-8", timeout=120, check=False)


@pytest.mark.parametrize("dialect", [SOURCE, RELEASE, RELEASE_AS_SYS_EXECUTABLE],
                         ids=["source", "release", "release-sys-executable"])
def test_runs_every_way_a_shell_starts_python(tmp_path, dialect):
    python = [sys.executable, *dialect]
    (tmp_path / "beside.py").write_text("NAME = 'beside'\n", encoding="utf-8")
    script = tmp_path / "tool.py"
    script.write_text("import sys, beside\nprint(__name__, beside.NAME, sys.argv[1:])\nsys.exit(3)\n",
                      encoding="utf-8")

    inline = _run(python, tmp_path, "-u", "-c", "import sys, numpy; print('\u00b5', sys.argv)", "--module", "x")
    assert (inline.returncode, inline.stdout.strip()) == (0, "\u00b5 ['-c', '--module', 'x']"), inline.stderr
    ran = _run(python, tmp_path, "tool.py", "--module", "x")
    assert (ran.returncode, ran.stdout.strip()) == (3, "__main__ beside ['--module', 'x']"), ran.stderr
    module = _run(python, tmp_path, "-m", "beside")
    assert module.returncode == 0, module.stderr
    failed = _run(python, tmp_path, "-c", "raise ValueError('shown')")
    assert failed.returncode == 1 and "ValueError: shown" in failed.stderr


def test_reads_a_program_from_stdin(tmp_path):
    result = _run([sys.executable, *RELEASE], tmp_path, "-", "a",
                  stdin="import sys\ndef f(): return sys.argv\nprint([f() for _ in range(1)])\n")
    assert (result.returncode, result.stdout.strip()) == (0, "[['-', 'a']]"), result.stderr


def test_pip_installs_beside_the_app_and_later_runs_import_it(tmp_path):
    wheel = tmp_path / "chudware_probe-1.0-py3-none-any.whl"
    with zipfile.ZipFile(wheel, "w") as archive:
        archive.writestr("chudware_probe.py", "VALUE = 7\n")
        archive.writestr("chudware_probe-1.0.dist-info/METADATA",
                         "Metadata-Version: 2.1\nName: chudware-probe\nVersion: 1.0\n")
        archive.writestr("chudware_probe-1.0.dist-info/WHEEL",
                         "Wheel-Version: 1.0\nGenerator: test\nRoot-Is-Purelib: true\nTag: py3-none-any\n")
        archive.writestr("chudware_probe-1.0.dist-info/RECORD", "")
    python = [sys.executable, *RELEASE]

    installed = _run(python, tmp_path, "-m", "pip", "install", "--no-index", str(wheel))
    assert installed.returncode == 0, installed.stderr
    assert list((tmp_path / "packages").glob("chudware_probe.py"))
    used = _run(python, tmp_path, "-c", "import chudware_probe; print(chudware_probe.VALUE)")
    assert used.stdout.strip() == "7", used.stderr


def test_the_commands_work_with_only_the_path_set(tmp_path):
    folder = agent_python.bin_dir(tmp_path)
    ending = ".exe" if os.name == "nt" else ""
    env = {key: value for key, value in os.environ.items() if not key.startswith(("PYTHON", "PIP_"))}

    def start(name: str, *arguments: str) -> str:
        done = subprocess.run([str(folder / (name + ending)), *arguments], cwd=tmp_path, env=env, text=True,
                              capture_output=True, encoding="utf-8", timeout=120, check=False)
        assert done.returncode == 0, done.stderr
        return done.stdout.strip()

    # A whole program in one argument, as the copilot's eval tool starts Python.
    assert start("python", "-c", "import scipy\nif scipy:\n    print(\"found 'it'\")") == "found 'it'"
    assert start("python3", "-c", "import sys; print(sys.path[1])").startswith(str(tmp_path / "agent-python"))
    assert start("pip", "--version").startswith("pip ")

    before = (folder / ("python" + ending)).stat().st_mtime_ns
    assert agent_python.bin_dir(tmp_path) == folder
    assert (folder / ("python" + ending)).stat().st_mtime_ns == before


def test_a_conversation_starts_with_the_commands_first_on_its_path(tmp_path, monkeypatch):
    from services import paths
    from services.agent import omp_host

    started: dict = {}

    class Client:
        def __init__(self, **kwargs):
            started.update(kwargs)

    host = omp_host.OmpSessionHost()
    monkeypatch.setattr(host, "_rpc_factory", lambda: Client)
    monkeypatch.setattr(host, "_resolve_binary", lambda required: "omp")
    monkeypatch.setattr(omp_host, "_cad_system_prompt_template", lambda binary: None)
    monkeypatch.setattr(omp_host, "_binary_help", lambda binary: "usage: omp")
    monkeypatch.setattr(omp_host, "_binary_supports_flag", lambda binary, flag: True)
    monkeypatch.setattr(paths, "ROOT", tmp_path, raising=False)

    host._make_client({"system_prompt": "CAD"}, no_session=False)

    first = started["env"]["PATH"].split(os.pathsep)[0]
    assert Path(first) == tmp_path / "agent-python" / "bin"
    assert started["append_system_prompt"] == f"CAD\n\n{agent_python.PROMPT}"

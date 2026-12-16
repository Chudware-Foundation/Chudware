"""The unattended setup of the helper programs, against a local download server."""
from __future__ import annotations

import functools
import hashlib
import http.server
import json
import os
import shutil
import sys
import threading
import zipfile
from pathlib import Path

import pytest

from services.installer import tool_setup


@pytest.fixture
def world(tmp_path, monkeypatch):
    """An empty app data folder, a web server over ``site/``, and a one-tool catalogue."""
    site = tmp_path / "site"
    site.mkdir()
    monkeypatch.setenv("APPDATA", str(tmp_path / "data"))
    monkeypatch.setenv("PATH", "")
    monkeypatch.setattr(tool_setup, "_SPARE_BYTES", 0)
    monkeypatch.setattr(tool_setup.time, "sleep", lambda _seconds: None)
    tools: list[dict] = []
    monkeypatch.setattr(tool_setup, "catalogue", lambda: tools)

    class Handler(http.server.SimpleHTTPRequestHandler):
        requests: list[str | None] = []

        def log_message(self, *_args):
            pass

        def do_GET(self):  # noqa: N802 - http.server's name
            wanted = self.headers.get("Range")
            Handler.requests.append(wanted)
            body = (site / self.path.lstrip("/")).read_bytes()
            start = int(wanted.split("=")[1].rstrip("-")) if wanted else 0
            self.send_response(206 if wanted else 200)
            self.end_headers()
            self.wfile.write(body[start:])

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), functools.partial(Handler, directory=str(site)))
    threading.Thread(target=server.serve_forever, daemon=True).start()

    def add(name: str, *, member: str = "top/bin/tool.py", sha256: str | None = None) -> dict:
        archive = site / f"{name}.zip"
        with zipfile.ZipFile(archive, "w") as bundle:
            bundle.writestr(member, "print('tool 1.0')")
        data = archive.read_bytes()
        tool = {"name": name, "title": name.title(), "version": "1.0", "license": "MIT", "strip": 1,
                "source": "https://example.invalid/src", "url": f"http://127.0.0.1:{server.server_port}/{name}.zip",
                "sha256": sha256 or hashlib.sha256(data).hexdigest(), "size": len(data), "unpacked": 100,
                "archive": "zip", "bin": ["bin"], "check": ["bin/tool.py"], "check_ok": "tool 1.0",
                "commands": [name]}
        tools.append(tool)
        return tool

    real = tool_setup._run
    # A test cannot ship an .exe: run the unpacked script with this interpreter instead.
    monkeypatch.setattr(tool_setup, "_run", lambda command, **options: real([sys.executable, *command], **options))
    yield type("World", (), {"add": staticmethod(add), "site": site, "requests": Handler.requests})
    server.shutdown()


def test_every_missing_tool_is_installed_unattended(world):
    first, second = world.add("alpha"), world.add("beta")
    said: list[str] = []
    assert tool_setup.run(announce=said.append) == {"state": "ready", "installed": 2, "failed": {}}
    assert said == ["Setting up Alpha (1 of 2)", "Setting up Beta (2 of 2)"]
    assert tool_setup.installed(first) and tool_setup.installed(second)
    assert tool_setup.managed("alpha", "bin/tool.py")
    assert tool_setup.status()["state"] == "ready"
    assert not list((tool_setup.tools_root() / ".downloads").iterdir())
    world.requests.clear()
    assert tool_setup.run()["installed"] == 0 and not world.requests


def test_a_new_pin_replaces_the_old_copy(world):
    tool = world.add("alpha")
    tool_setup.run()
    (tool_setup.tools_root() / "alpha/bin/stale.txt").write_text("old")
    marker = tool_setup.tools_root() / "alpha" / tool_setup.MARKER_NAME
    marker.write_text(json.dumps({"sha256": "0" * 64}))
    assert tool_setup.run()["installed"] == 1
    assert tool_setup.installed(tool) and tool_setup.managed("alpha", "bin/stale.txt") is None


def test_an_interrupted_download_resumes(world):
    tool = world.add("alpha")
    part = tool_setup.tools_root() / ".downloads" / f"{tool['sha256']}.part"
    part.parent.mkdir(parents=True)
    part.write_bytes((world.site / "alpha.zip").read_bytes()[:50])
    world.requests.clear()
    assert tool_setup.run()["state"] == "ready"
    assert world.requests == ["bytes=50-"]


def test_a_changed_download_is_never_installed_and_the_rest_go_on(world):
    world.add("evil", sha256="0" * 64)
    world.add("good")
    result = tool_setup.run()
    assert result["state"] == "incomplete" and result["installed"] == 1
    assert "checksum" in result["failed"]["Evil"]
    assert not (tool_setup.tools_root() / "evil").exists()


@pytest.mark.parametrize("member", ["../outside.py", "/outside.py", "C:/outside.py"])
def test_an_archive_cannot_write_outside_its_folder(world, member):
    world.add("alpha", member=member)
    assert "unsafe path" in tool_setup.run()["failed"]["Alpha"]
    assert not list(tool_setup.tools_root().rglob("outside.py"))


def test_a_tool_that_does_not_run_is_not_put_in_place(world):
    world.add("alpha")["check_ok"] = "something else"
    assert "self-test" in tool_setup.run()["failed"]["Alpha"]
    assert not (tool_setup.tools_root() / "alpha").exists()


def test_the_users_own_copy_is_used_instead(world, tmp_path, monkeypatch):
    world.add("alpha")
    own = tmp_path / "own"
    own.mkdir()
    program = own / ("alpha.exe" if os.name == "nt" else "alpha")
    program.write_bytes(b"")
    program.chmod(0o755)
    monkeypatch.setenv("PATH", str(own))
    if os.name == "nt":
        monkeypatch.setenv("PATHEXT", ".EXE")
    assert tool_setup.run()["installed"] == 0
    tool_setup.expose()
    entries = os.environ["PATH"].split(os.pathsep)
    assert entries == [str(own), str(tool_setup.tools_root() / "alpha" / "bin")]
    assert shutil.which("alpha") and Path(shutil.which("alpha")).parent == own


def test_pausing_stops_and_a_time_limit_leaves_the_rest_for_the_app(world):
    world.add("alpha")
    (tool_setup.tools_root()).mkdir(parents=True)
    (tool_setup.tools_root() / tool_setup.PAUSE_NAME).touch()
    assert tool_setup.run()["state"] == "paused"
    (tool_setup.tools_root() / tool_setup.PAUSE_NAME).unlink()
    assert tool_setup.run(deadline=0)["state"] == "incomplete"
    assert tool_setup.run()["state"] == "ready"


def test_the_release_gate_catches_a_program_nobody_installs():
    import importlib.util

    path = Path(__file__).resolve().parents[2] / "scripts/release_tools_audit.py"
    spec = importlib.util.spec_from_file_location("release_tools_audit", path)
    gate = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(gate)
    lists = {"computed": [], "not_needed": {}, "gaps": {}}
    assert "newtool" in gate.audit({"newtool": "services/x.py:1"}, [], lists)[0]
    assert not gate.audit({"newtool": "services/x.py:1"}, [], {**lists, "gaps": {"newtool": "ships in 0.4"}})
    assert "stale" in gate.audit({}, [], {**lists, "gaps": {"gone": "ships in 0.4"}})[0]
    assert gate.main() == 0


def test_the_steps_after_unpacking_run_before_the_self_test(world, tmp_path):
    tool = world.add("alpha")
    tool["steps"] = [["move", "{dir}/bin/tool.py", "{dir}/app/tool.py"],
                     ["copy", "{dir}/app/tool.py", "{dir}/app/again.py"], ["delete", "{dir}/bin"]]
    tool.update(check=["app/again.py"], bin=["app"])
    assert tool_setup.run()["installed"] == 1
    assert tool_setup.managed("alpha", "app/tool.py") and not (tool_setup.tools_root() / "alpha/bin").exists()


def test_a_tool_is_not_ready_when_its_last_step_fails(world):
    tool = world.add("alpha")
    (world.site / "boom.py").write_text("raise SystemExit(3)")
    tool["after"] = [[str(world.site / "boom.py")]]
    result = tool_setup.run()
    assert "code 3" in result["failed"]["Alpha"] and not tool_setup.installed(tool)

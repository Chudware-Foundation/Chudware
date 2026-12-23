"""The unattended setup of the helper programs, against a local download server."""
from __future__ import annotations

import ast
import functools
import hashlib
import http.server
import io
import json
import os
import re
import shutil
import sys
import tarfile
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
    monkeypatch.setattr(tool_setup, "_owner", None)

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
    if tool_setup._owner is not None:
        tool_setup._owner.close()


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


@pytest.mark.parametrize("member", ["../outside.py", "/outside.py", "C:/outside.py", "top/C:/outside.py"])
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

    # OpenFOAM: the app may refuse the user's build, so ours is installed all the same.
    tool_setup.catalogue()[0]["always"] = True
    assert tool_setup.run()["installed"] == 1


def test_pausing_stops_and_a_time_limit_leaves_the_rest_for_the_app(world):
    world.add("alpha")
    (tool_setup.tools_root()).mkdir(parents=True)
    (tool_setup.tools_root() / tool_setup.PAUSE_NAME).touch()
    assert tool_setup.run()["state"] == "paused"
    (tool_setup.tools_root() / tool_setup.PAUSE_NAME).unlink()
    assert tool_setup.run(deadline=0)["state"] == "incomplete"
    assert tool_setup.run()["state"] == "ready"


def test_a_source_tree_is_checked_by_reading_it_and_goes_nowhere_on_path(world):
    tool = world.add("sdk", member="top/version.cmake")
    # Running the file would print "tool 1.0"; only reading it finds the source text.
    tool.update(data=True, bin=[], commands=[], check=["version.cmake"], check_ok="print('tool 1.0')")
    assert tool_setup.run()["state"] == "ready"
    assert tool_setup.installed(tool) and tool_setup.managed("sdk", "version.cmake")
    assert tool_setup.bin_dirs() == []


def test_the_pinned_source_trees_name_a_file_to_check():
    tools = json.loads(tool_setup.LOCK_FILE.read_text(encoding="utf-8"))["tools"]
    trees = [tool for tool in tools if tool.get("data")]
    assert {tool["name"] for tool in trees} == {"pico-sdk", "tinyusb", "mesa"}
    for tool in trees:
        assert tool["bin"] == [] and tool["commands"] == [] and len(tool["check"]) == 1


def _ubuntu_package(member: str, text: str) -> bytes:
    """A Debian package holding one file and a link to it, compressed as Ubuntu's are."""
    try:
        from compression.zstd import compress       # Python 3.14
    except ImportError:
        compress = pytest.importorskip(
            "zstandard", reason="needs Python 3.14 or the zstandard package to write .zst").compress
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode="w") as files:
        entry = tarfile.TarInfo(f"./{member}")
        entry.size = len(text)
        files.addfile(entry, io.BytesIO(text.encode()))
        link = tarfile.TarInfo(f"./{member}.1")
        link.type, link.linkname = tarfile.SYMTYPE, Path(member).name
        files.addfile(link)
    package = b"!<arch>\n"
    for name, body in (("debian-binary", b"2.0\n"), ("control.tar.zst", b"odd"),
                       ("data.tar.zst", compress(data.getvalue()))):
        package += f"{name:<16}{0:<12}{0:<6}{0:<6}{100644:<8}{len(body):<10}`\n".encode() + body + b"\n" * (len(body) % 2)
    return package


@pytest.mark.skipif(os.name == "nt", reason="Debian packages are the Linux tools")
def test_a_linux_package_is_unpacked_with_its_libraries(world):
    """OpenFOAM comes as an official .deb plus the libraries it needs; no root, no dpkg."""
    tool = world.add("flow")
    pieces = [("flow.deb", _ubuntu_package("usr/bin/tool.py", "print('tool 1.0')")),
              ("mpi.deb", _ubuntu_package("usr/lib/libmpi.so.40", "library"))]
    parts = []
    for name, body in pieces:
        (world.site / name).write_bytes(body)
        parts.append({"url": tool["url"].replace("flow.zip", name), "sha256": hashlib.sha256(body).hexdigest(),
                      "size": len(body)})
    tool.update(parts[0], archive="deb", check=["usr/bin/tool.py"], also=parts[1:], strip=0)
    assert tool_setup.run()["failed"] == {}
    root = tool_setup.tools_root()
    assert (root / "flow/usr/lib/libmpi.so.40.1").read_text() == "library"
    assert not list((root / ".downloads").iterdir())

    # A library that is not the pinned one stops the whole tool.
    shutil.rmtree(root / "flow")
    (world.site / "mpi.deb").write_bytes(b"x" * parts[1]["size"])
    assert "checksum" in tool_setup.run()["failed"]["Flow"]
    assert not (root / "flow").exists()


def test_a_python_that_cannot_unpack_the_package_says_so_plainly(world, tmp_path, monkeypatch):
    package = tmp_path / "tool.deb"
    package.write_bytes(_ubuntu_package("usr/bin/tool.py", "print('tool 1.0')"))
    monkeypatch.delitem(tarfile.TarFile.OPEN_METH, "zst", raising=False)
    monkeypatch.setitem(sys.modules, "zstandard", None)
    with pytest.raises(tool_setup.ToolSetupError, match=r"^this package needs Python 3.14 or newer to unpack; "):
        tool_setup._unpack_deb(package, tmp_path / "out")


def test_a_run_for_some_tools_sets_up_only_those_and_leaves_the_state_to_the_full_run(world):
    """The window's software-graphics fallback sets up Mesa alone (host/src/platform/software_gl.h)."""
    alpha, beta = world.add("alpha"), world.add("beta")
    assert tool_setup.run(only={"beta"}) == {"state": "ready", "installed": 1, "failed": {}}
    assert not tool_setup.installed(alpha) and tool_setup.installed(beta)
    assert tool_setup.status().get("state") != "ready"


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
    # Each platform by itself: a Windows download does not hide that Linux has none.
    windows = [tool for tool in json.loads(tool_setup.LOCK_FILE.read_text(encoding="utf-8"))["tools"]
               if tool["name"] == "ngspice" and tool["platform"] == "windows-x86_64"]
    found = {"ngspice": "services/x.py:1", "ngspice_con": "services/x.py:2"}
    assert all("linux-x86_64" in error for error in gate.audit(found, windows, lists))
    known = {"linux-x86_64": "only source"}
    assert not gate.audit(found, windows, {**lists, "gaps": dict.fromkeys(found, known)})
    stale = {"windows-x86_64": "none", **known}
    assert "stale" in gate.audit(found, windows, {**lists, "gaps": dict.fromkeys(found, stale)})[0]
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


def test_a_copy_in_a_usual_install_folder_is_put_on_path(world, tmp_path, monkeypatch):
    """Found means usable: the newest version, before ours and after what PATH already has."""
    monkeypatch.setenv("CHUDWARE_TEST_PROGRAMS", str(tmp_path / "programs"))
    for version in ("9.0", "10.0"):
        program = tmp_path / "programs" / version / "bin" / "alpha"
        program.parent.mkdir(parents=True)
        program.write_bytes(b"")
    world.add("alpha")["installed_at"] = [os.path.join("$CHUDWARE_TEST_PROGRAMS", "*", "bin", "alpha")]
    assert tool_setup.run()["installed"] == 0
    monkeypatch.setenv("PATH", "first")
    tool_setup.expose()
    assert os.environ["PATH"].split(os.pathsep) == [
        "first", str(tmp_path / "programs/10.0/bin"), str(tool_setup.tools_root() / "alpha" / "bin")]


# The shapes of LibreOffice's own Directory table.
_MSI_FOLDERS = {
    "TARGETDIR": ("", "SourceDir"),
    "ProgramFiles64Folder": ("TARGETDIR", "."),
    "INSTALLLOCATION": ("ProgramFiles64Folder", "LIBREO~1|LibreOffice:."),
    "program": ("INSTALLLOCATION", "program"),
    "messages": ("program", "LC_ME~76|LC_MESSAGES"),
    "FontsFolder": ("TARGETDIR", "Fonts"),
}


def test_an_msi_is_laid_out_as_an_administrative_install_does():
    layout = tool_setup.msi_layout(_MSI_FOLDERS, {
        "soffice.com": ("program", "soffice.com", 1),
        "fwk84.mo": ("messages", "fwk.mo", 2),
        "readme": ("INSTALLLOCATION", "README~1.TXT|readme_en-US.txt", 3),
        "font1": ("FontsFolder", "OPENS~1.TTF|OpenSans.ttf", 4),
    })
    assert layout == {
        "soffice.com": "program/soffice.com",
        "fwk84.mo": "program/LC_MESSAGES/fwk.mo",
        "readme": "readme_en-US.txt",
        "font1": "Fonts/OpenSans.ttf",
    }


def test_an_msi_folder_that_does_not_lead_to_the_root_is_refused():
    with pytest.raises(tool_setup.ToolSetupError, match="does not lead to its root"):
        tool_setup.msi_layout({"a": ("b", "a"), "b": ("a", "b")}, {"f": ("a", "f.txt", 1)})
    with pytest.raises(tool_setup.ToolSetupError, match="does not lead to its root"):
        tool_setup.msi_layout(_MSI_FOLDERS, {"f": ("missing", "f.txt", 1)})


@pytest.mark.parametrize("name", ["..|..", "a:b|c:d"])
def test_an_msi_file_name_that_leaves_its_folder_is_refused(name):
    with pytest.raises(tool_setup.ToolSetupError, match="unsafe path"):
        tool_setup.msi_layout(_MSI_FOLDERS, {"f": ("program", name, 1)})


def test_of_two_msi_files_for_one_place_the_first_in_sequence_stays():
    """LibreOffice's runtime merge module puts an x64 and an Arm vcruntime140.dll in one folder."""
    layout = tool_setup.msi_layout(_MSI_FOLDERS, {
        "arm": ("program", "X.DLL", 9), "x64": ("program", "x.dll", 3), "other": ("program", "y.dll", 5)})
    assert layout == {"x64": "program/x.dll", "other": "program/y.dll"}


def _replace_failing(monkeypatch, failures: int) -> None:
    real, left = os.replace, [failures]

    def replace(source, target):
        if Path(source).name.startswith(".new-") and left[0]:
            left[0] -= 1
            raise PermissionError("a scanner holds the folder")
        real(source, target)

    monkeypatch.setattr(tool_setup.os, "replace", replace)


def _outdated(world) -> Path:
    world.add("alpha")
    tool_setup.run()
    folder = tool_setup.tools_root() / "alpha"
    (folder / tool_setup.MARKER_NAME).write_text(json.dumps({"sha256": "0" * 64}))
    (folder / "bin/mine.txt").write_text("old")
    return folder


def test_the_old_copy_comes_back_when_the_new_one_cannot_take_its_place(world, monkeypatch):
    folder = _outdated(world)
    _replace_failing(monkeypatch, 1000)
    assert "Alpha" in tool_setup.run()["failed"]
    assert (folder / "bin/mine.txt").read_text() == "old"


def test_a_folder_held_for_a_moment_is_tried_again(world, monkeypatch):
    folder = _outdated(world)
    _replace_failing(monkeypatch, 2)
    assert tool_setup.run()["state"] == "ready"
    assert not (folder / "bin/mine.txt").exists()


def test_an_old_copy_left_by_a_crash_is_restored(world, monkeypatch):
    folder = _outdated(world)
    folder.rename(folder.with_name(".old-alpha"))
    monkeypatch.setattr(tool_setup, "unpack", lambda *_args: (_ for _ in ()).throw(OSError("disk full")))
    assert "disk full" in tool_setup.run()["failed"]["Alpha"]
    assert (folder / "bin/mine.txt").read_text() == "old"


@pytest.fixture
def prepared(monkeypatch):
    """The copilot runtime's setup, replaced by a list that records each call."""
    from services.agent import omp_runtime

    calls: list[bool] = []
    monkeypatch.delenv("CHUDWARE_NO_AUTO_SETUP", raising=False)
    monkeypatch.setattr(omp_runtime, "prepare", lambda: calls.append(True) or {"state": "ready"})
    return calls


def _background() -> None:
    thread = tool_setup.start_background()
    thread.join(30)
    assert not thread.is_alive()


def test_the_app_sets_everything_up_by_itself(world, prepared):
    """The Microsoft Store version's whole setup: an empty folder, and nobody clicks anything."""
    tool = world.add("alpha")
    _background()
    assert prepared == [True] and tool_setup.installed(tool)
    assert tool_setup.status()["state"] == "ready"


@pytest.mark.parametrize("windows, missing, preload", [
    (True, "tool", True), (True, "copilot", True), (True, "", False), (False, "tool", False),
], ids=["windows", "windows-copilot", "windows-installed", "elsewhere"])
def test_setup_loads_the_tool_registry_before_its_thread_starts(
        world, prepared, monkeypatch, windows, missing, preload):
    """The Store version hung at its first start when the setup thread and the prompt warm-up
    loaded the registry's DLLs at once. On Windows the caller loads them before the thread
    exists; elsewhere, and once everything is installed, it leaves them to the warm-up, off the
    worker's first reply. Either way the status file says setup started before anything else
    happens."""
    monkeypatch.setattr(tool_setup, "PRELOAD_REGISTRY", windows)
    import importlib.abc
    import importlib.util
    import types

    import services.mcp

    loaded_on: list[threading.Thread] = []

    class Registry(importlib.abc.MetaPathFinder, importlib.abc.Loader):
        def find_spec(self, name, path=None, target=None):
            return importlib.util.spec_from_loader(name, self) if name == "services.mcp.server" else None

        def create_module(self, spec):
            return types.ModuleType(spec.name)

        def exec_module(self, module):
            loaded_on.append(threading.current_thread())

    monkeypatch.delitem(sys.modules, "services.mcp.server", raising=False)
    if hasattr(services.mcp, "server"):
        monkeypatch.setattr(services.mcp, "server", services.mcp.server)
    monkeypatch.setattr(sys, "meta_path", [Registry(), *sys.meta_path])
    from services.agent import omp_runtime

    seen: list[str] = []
    monkeypatch.setattr(omp_runtime, "prepare", lambda: seen.append(tool_setup.status()["state"]) or {"state": "ready"})
    monkeypatch.setattr(omp_runtime, "locate", lambda: None if missing == "copilot" else object())
    world.add("alpha")
    if missing != "tool":
        tool_setup.run()
    _background()
    assert loaded_on == ([threading.current_thread()] if preload else [])
    assert seen == ["starting"]
    assert tool_setup.status()["state"] == ("ready" if missing == "tool" else "idle")


def test_a_wrong_copilot_override_does_not_stop_the_worker(world, prepared, monkeypatch, tmp_path):
    """The worker calls start_background() before it serves: an error there ends the worker."""
    monkeypatch.setattr(tool_setup, "PRELOAD_REGISTRY", True)
    monkeypatch.setenv("CHUDWARE_OMP_BIN", str(tmp_path / "missing"))
    _background()
    assert prepared == [True]


@pytest.mark.parametrize("second", ["ready", "failed"])
def test_setup_is_not_ready_while_the_copilot_is_missing(world, monkeypatch, second):
    """A copilot install that fails beside the tools is tried again after them, and setup
    says what is missing instead of ready."""
    from services.agent import omp_runtime

    tool = world.add("alpha")
    answers = [{"state": "failed", "error": "it did not start"}, {"state": second, "error": "still not"}]
    monkeypatch.delenv("CHUDWARE_NO_AUTO_SETUP", raising=False)
    monkeypatch.setattr(omp_runtime, "prepare", lambda: answers.pop(0))
    _background()
    assert not answers and tool_setup.installed(tool)
    if second == "ready":
        assert tool_setup.status()["state"] == "ready"
    else:
        assert tool_setup.status()["state"] == "incomplete"
        assert tool_setup.status()["failed"] == {tool_setup.COPILOT_TITLE: "still not"}


def test_only_one_worker_does_the_setup(world, prepared):
    world.add("alpha")
    root = tool_setup.tools_root()
    root.mkdir(parents=True)
    with open(root / ".setup-owner.lock", "a+b") as other:
        assert tool_setup._lock(other)  # another worker of this app claimed it
        assert tool_setup.start_background() is None
    assert not prepared and tool_setup.status()["state"] == "idle"
    _background()  # that worker is gone: the next one claims setup
    assert prepared == [True] and tool_setup.status()["state"] == "ready"


def test_a_paused_setup_waits_and_goes_on(world, prepared, monkeypatch):
    world.add("alpha")
    world.requests.clear()
    pause = tool_setup.tools_root() / tool_setup.PAUSE_NAME
    pause.parent.mkdir(parents=True)
    pause.touch()

    def resume(_seconds):
        if not pause.exists():  # subprocess sleeps too, once setup goes on
            return
        assert not prepared and not world.requests
        pause.unlink()

    monkeypatch.setattr(tool_setup.time, "sleep", resume)
    _background()
    assert prepared and tool_setup.status()["state"] == "ready"


def test_a_start_without_space_says_so_and_the_next_start_tries_again(world, prepared, monkeypatch):
    tool = world.add("alpha")
    monkeypatch.setattr(tool_setup, "_SPARE_BYTES", 1 << 60)
    _background()
    assert tool_setup.status()["state"] == "incomplete"
    assert "free disk space" in tool_setup.status()["failed"]["Alpha"]
    monkeypatch.setattr(tool_setup, "_SPARE_BYTES", 0)
    _background()
    assert tool_setup.installed(tool) and tool_setup.status()["state"] == "ready"


def test_a_start_without_network_says_so_and_the_next_start_tries_again(world, prepared):
    tool = world.add("alpha")
    online, tool["url"] = tool["url"], "http://127.0.0.1:1/alpha.zip"
    _background()
    assert tool_setup.status()["state"] == "incomplete"
    assert "could not download" in tool_setup.status()["failed"]["Alpha"]
    tool["url"] = online
    _background()
    assert tool_setup.installed(tool) and tool_setup.status()["state"] == "ready"


def test_managed_machines_can_switch_setup_off(world, monkeypatch):
    world.add("alpha")
    world.requests.clear()
    monkeypatch.setenv("CHUDWARE_NO_AUTO_SETUP", "1")
    assert tool_setup.run() == {"state": "off", "installed": 0, "failed": {}}
    assert tool_setup.start_background() is None and not world.requests


def test_partial_downloads_of_old_versions_are_deleted(world):
    tool = world.add("alpha")
    downloads = tool_setup.tools_root() / ".downloads"
    downloads.mkdir(parents=True)
    (downloads / f"{'1' * 64}.part").write_bytes(b"old")
    (downloads / f"{tool['sha256']}.part").write_bytes(b"x" * (tool["size"] + 1))  # unusable
    assert tool_setup.run()["state"] == "ready"
    assert not list(downloads.iterdir())


def test_a_download_that_stops_early_is_kept_and_says_so(world):
    tool = world.add("alpha")
    tool["size"] += 10
    assert "stopped early" in tool_setup.run()["failed"]["Alpha"]
    assert list((tool_setup.tools_root() / ".downloads").glob("*.part"))


def test_a_status_that_cannot_be_written_stops_nothing(world, monkeypatch):
    world.add("alpha")
    real = Path.write_text

    def write_text(self, *args, **kwargs):
        if tool_setup.STATUS_NAME in self.name:
            raise OSError("no space left")
        return real(self, *args, **kwargs)

    monkeypatch.setattr(Path, "write_text", write_text)
    assert tool_setup.run()["state"] == "ready"


def test_a_bad_override_is_named(monkeypatch):
    monkeypatch.setenv("CHUDWARE_TEST_TOOL", "/nowhere/tool")
    message = tool_setup.not_ready("Tool", "Install it.", "CHUDWARE_TEST_TOOL")
    assert "CHUDWARE_TEST_TOOL" in message and "/nowhere/tool" in message


def test_linux_setup_brings_every_program_a_message_says_it_does():
    """The C++ messages promise the same programs on Windows and Linux."""
    repo = Path(__file__).resolve().parents[2]
    sources = [path.read_text(encoding="utf-8") for folder in ("core", "host/src")
               for path in (repo / folder).rglob("*.cpp") if "extern" not in path.parts]
    named = {name for text in sources for name in re.findall(r'toolNotReady\(\s*"([^"]+)"', text)}
    tools = json.loads(tool_setup.LOCK_FILE.read_text(encoding="utf-8"))["tools"]
    windows, linux = ({name for tool in tools if tool["platform"] == platform
                       for name in (tool["title"], *tool["commands"])}
                      for platform in ("windows-x86_64", "linux-x86_64"))
    assert named & windows and named & windows <= linux


def test_no_message_sends_the_user_to_a_script_the_packages_leave_out():
    """Packages hold no scripts/ folder, and tools/ only as bytecode inside the bundled runtime."""
    repo = Path(__file__).resolve().parents[2]
    developer_only = re.compile(r"(scripts/|-m tools\.|tools/)provision_\w+")
    found = []
    for path in sorted((repo / "services").rglob("*.py")):
        # provision.py sets up a source checkout; its messages are for one.
        if path.name.startswith("test_") or path == repo / "services/installer/provision.py":
            continue
        tree = ast.parse(path.read_text(encoding="utf-8"))
        docs = {id(node.body[0].value) for node in ast.walk(tree)
                if isinstance(node, (ast.Module, ast.ClassDef, ast.FunctionDef, ast.AsyncFunctionDef))
                and node.body and isinstance(node.body[0], ast.Expr)}
        found += [f"{path.relative_to(repo).as_posix()}:{node.lineno}: {match[0]}" for node in ast.walk(tree)
                  if isinstance(node, ast.Constant) and isinstance(node.value, str) and id(node) not in docs
                  for match in developer_only.finditer(node.value)]
    for path in sorted((repo / "services/agent/prompts").rglob("*.md")):
        found += [f"{path.relative_to(repo).as_posix()}: {match[0]}"
                  for match in developer_only.finditer(path.read_text(encoding="utf-8"))]
    hint = (repo / "core/doc/dwg.cpp").read_text(encoding="utf-8").split("kLibredwgInstallHint =")[1].split("#endif")[0]
    found += [f"core/doc/dwg.cpp: {match[0]}" for match in developer_only.finditer(hint)]
    assert not found, "\n".join(found)


def _tar(files: dict[str, bytes], mode: str = "w:xz") -> bytes:
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode=mode) as bundle:
        for name, data in files.items():
            entry = tarfile.TarInfo(name)
            entry.size, entry.mode = len(data), 0o755
            if name.endswith("/"):
                entry.type = tarfile.DIRTYPE
            bundle.addfile(entry, io.BytesIO(data))
    return out.getvalue()


def _deb(files: dict[str, bytes]) -> bytes:
    def member(name: bytes, data: bytes) -> bytes:
        header = b"%-16s%-12d%-6d%-6d%-8s%-10d`\n" % (name, 0, 0, 0, b"100644", len(data))
        return header + data + b"\n" * (len(data) % 2)

    return (b"!<arch>\n" + member(b"debian-binary", b"2.0\n") + member(b"control.tar.xz", b"odd")
            + member(b"data.tar.xz", _tar(files)))


def test_debian_packages_unpack_without_dpkg_or_root(tmp_path):
    """LibreOffice's Linux download is an archive of packages that install to /opt."""
    archive = tmp_path / "office.tar.gz"
    archive.write_bytes(_tar({
        "top/DEBS/a.deb": _deb({"./": b"", "./opt/office/program/run": b"run"}),
        "top/DEBS/b.deb": _deb({"./opt/office/share/help.txt": b"help", "./usr/bin/office": b"menu"}),
    }, "w:gz"))
    tool = {"archive": "tar.gz", "strip": 1, "steps": [["debs", "{dir}/DEBS", "opt/office"]]}
    tool_setup.unpack(archive, tool, tmp_path / "out")
    assert sorted(path.relative_to(tmp_path / "out").as_posix() for path in (tmp_path / "out").rglob("*")
                  if path.is_file()) == ["program/run", "share/help.txt"]


@pytest.mark.parametrize("content", [b"not a package", b"!<arch>\n"])
def test_a_broken_debian_package_is_refused(tmp_path, content):
    (tmp_path / "x.deb").write_bytes(content)
    with pytest.raises(tool_setup.ToolSetupError):
        tool_setup._unpack_deb(tmp_path / "x.deb", tmp_path / "out", "opt")


@pytest.mark.skipif(os.name == "nt", reason="AppImages and mode bits are for Linux")
@pytest.mark.parametrize("folder", ["mkdir squashfs-root", "mkdir AppDir && ln -s ./AppDir squashfs-root"])
def test_an_appimage_unpacks_itself_without_fuse(tmp_path, folder):
    archive = tmp_path / "tool.AppImage"
    archive.write_text(f'#!/bin/sh\n[ "$1" = --appimage-extract ] || exit 9\n{folder}\n'
                       "mkdir -p squashfs-root/usr/bin && echo hi > squashfs-root/usr/bin/tool\n")
    out = tmp_path / "out"
    out.mkdir()
    tool_setup.unpack(archive, {"archive": "appimage"}, out)
    assert [path.name for path in out.iterdir()] == ["usr"] and (out / "usr/bin/tool").read_text() == "hi\n"


@pytest.mark.skipif(os.name == "nt", reason="AppImages and mode bits are for Linux")
def test_a_program_from_a_zip_can_be_started(tmp_path):
    archive = tmp_path / "tool.zip"
    with zipfile.ZipFile(archive, "w") as bundle:
        for name, mode in (("tool", 0o755), ("notes.txt", 0o644)):
            entry = zipfile.ZipInfo(name)
            entry.external_attr = mode << 16
            bundle.writestr(entry, "x")
    out = tmp_path / "out"
    tool_setup.unpack(archive, {"archive": "zip"}, out)
    assert os.access(out / "tool", os.X_OK) and not os.access(out / "notes.txt", os.X_OK)

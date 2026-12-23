"""services.agent.omp_runtime: find, install and keep current the user's official omp.

No test here touches the network or runs a real omp: the build service, the download
and ``omp --version``/``omp update`` are replaced, and every path lives under tmp_path.
"""
from __future__ import annotations

import hashlib
import io
import json
import os
import subprocess
import sys
from pathlib import Path
import time

import pytest

from services.agent import omp_runtime


@pytest.fixture()
def runtime(tmp_path, monkeypatch):
    """Isolated install dir, state dir and PATH; no cell; fresh module state."""
    install_dir = tmp_path / "official"
    monkeypatch.setenv("PI_INSTALL_DIR", str(install_dir))
    monkeypatch.delenv("CHUDWARE_OMP_BIN", raising=False)
    monkeypatch.setenv("PATH", str(tmp_path / "empty-path"))
    monkeypatch.setattr(omp_runtime, "_state_dir", lambda: tmp_path / "state")
    monkeypatch.setattr(omp_runtime, "_in_cell", lambda: False)
    monkeypatch.setattr(omp_runtime, "_status", {"state": "idle"})
    monkeypatch.setattr(omp_runtime, "_versions", {})
    monkeypatch.setattr(omp_runtime, "_worker", None)
    versions: dict[str, tuple[int, ...] | None] = {}
    monkeypatch.setattr(omp_runtime, "binary_version", lambda path: versions.get(str(Path(path).resolve())))
    return {"dir": install_dir, "versions": versions, "tmp": tmp_path}


def _binary(path: Path, content: bytes = b"MZ compiled omp") -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(content)
    path.chmod(0o755)
    return path


def test_locate_prefers_the_pin_then_the_official_install_then_path(runtime, monkeypatch):
    assert omp_runtime.locate() is None
    on_path = _binary(runtime["tmp"] / "empty-path" / omp_runtime.executable_name())
    assert omp_runtime.locate() == omp_runtime.Located(str(on_path.resolve()), "path")
    official = _binary(runtime["dir"] / omp_runtime.executable_name())
    assert omp_runtime.locate() == omp_runtime.Located(str(official.resolve()), "official")
    pinned = _binary(runtime["tmp"] / "pinned" / omp_runtime.executable_name())
    monkeypatch.setenv("CHUDWARE_OMP_BIN", str(pinned))
    found = omp_runtime.locate()
    assert found == omp_runtime.Located(str(pinned.resolve()), "env") and found.pinned


def test_a_broken_pin_never_falls_back_and_scripts_are_not_binaries(runtime, monkeypatch):
    _binary(runtime["dir"] / omp_runtime.executable_name())
    monkeypatch.setenv("CHUDWARE_OMP_BIN", str(runtime["tmp"] / "missing" / "omp"))
    with pytest.raises(omp_runtime.OmpRuntimeError, match="CHUDWARE_OMP_BIN"):
        omp_runtime.locate()
    shim = _binary(runtime["tmp"] / "shim" / "omp", b"#!/usr/bin/env bun\nimport './cli.ts'\n")
    monkeypatch.setenv("CHUDWARE_OMP_BIN", str(shim))
    with pytest.raises(omp_runtime.OmpRuntimeError):
        omp_runtime.locate()


def test_finding_omp_reads_only_the_start_of_the_executable(runtime, monkeypatch):
    """omp is a ~340 MB file and every status poll and client start locates it."""
    from services.agent import omp_host

    official = _binary(runtime["dir"] / omp_runtime.executable_name())
    shim = _binary(runtime["tmp"] / "shim" / "omp", b"#!/usr/bin/env bun\nimport './cli.ts'\n")

    def whole_file(self):
        raise AssertionError(f"read all of {self}")

    monkeypatch.setattr(Path, "read_bytes", whole_file)
    assert omp_runtime.locate() == omp_runtime.Located(str(official.resolve()), "official")
    assert omp_runtime.status()["state"] in {"ready", "outdated"}
    assert not omp_runtime._usable(shim)
    assert omp_host._binary_candidate("explicit binary", str(official)) == (
        str(official.resolve()), None)
    assert omp_host._binary_candidate("explicit binary", str(shim))[0] is None


def test_version_parsing():
    assert omp_runtime.parse_version("omp 19.8.8\n") == (19, 8, 8)
    assert omp_runtime.parse_version("v20.0.1-beta") == (20, 0, 1)
    assert omp_runtime.parse_version("") is None


def test_ensure_installs_a_missing_omp_but_only_when_asked(runtime, monkeypatch):
    installed = []

    def install(*, on_progress=None):
        installed.append(True)
        on_progress(5, 10)
        path = _binary(runtime["dir"] / omp_runtime.executable_name())
        runtime["versions"][str(path.resolve())] = omp_runtime.MIN_VERSION
        return str(path)

    monkeypatch.setattr(omp_runtime, "install", install)
    monkeypatch.setattr(omp_runtime, "update_in_background", lambda path: None)
    assert omp_runtime.ensure(install_missing=False) is None and not installed
    path = omp_runtime.ensure()
    assert installed == [True] and Path(path) == (runtime["dir"] / omp_runtime.executable_name()).resolve()
    assert omp_runtime.status()["state"] == "ready"
    # The install lock is released for the next process.
    assert not (runtime["tmp"] / "state" / "runtime.lock").exists()


def test_starting_a_session_reports_a_missing_omp_without_downloading_it(runtime, monkeypatch):
    from services.agent.omp_host import OmpSessionHost

    monkeypatch.setattr(omp_runtime, "install", lambda **_: pytest.fail("start-up installed omp"))
    host = OmpSessionHost.__new__(OmpSessionHost)
    host._binary_hint = None
    with pytest.raises(omp_runtime.OmpRuntimeError, match="Settings > AI > Providers"):
        host._resolve_binary(required=True)


def test_a_cell_never_installs_or_updates(runtime, monkeypatch):
    monkeypatch.setattr(omp_runtime, "_in_cell", lambda: True)
    monkeypatch.setattr(omp_runtime, "install", lambda **_: pytest.fail("a cell installed omp"))
    monkeypatch.setattr(omp_runtime, "update", lambda path: pytest.fail("a cell updated omp"))
    with pytest.raises(omp_runtime.OmpRuntimeError, match="not installed"):
        omp_runtime.ensure()
    path = _binary(runtime["dir"] / omp_runtime.executable_name())
    runtime["versions"][str(path.resolve())] = (19, 0, 0)
    with pytest.raises(omp_runtime.OmpRuntimeError, match="older than"):
        omp_runtime.ensure()
    runtime["versions"][str(path.resolve())] = omp_runtime.MIN_VERSION
    assert omp_runtime.ensure() == str(path.resolve())


def test_an_old_pin_is_refused_with_the_fix_and_never_updated(runtime, monkeypatch):
    pinned = _binary(runtime["tmp"] / "pinned" / omp_runtime.executable_name())
    runtime["versions"][str(pinned.resolve())] = (18, 13, 3)
    monkeypatch.setenv("CHUDWARE_OMP_BIN", str(pinned))
    monkeypatch.setattr(omp_runtime, "update", lambda path: pytest.fail("a pinned omp was updated"))
    with pytest.raises(omp_runtime.OmpRuntimeError, match="Unset CHUDWARE_OMP_BIN"):
        omp_runtime.ensure()
    assert omp_runtime.status()["state"] == "outdated"


def test_the_updater_finds_the_install_it_is_to_replace(monkeypatch, tmp_path):
    binary = tmp_path / "omp-home" / omp_runtime.executable_name()
    monkeypatch.setenv("PATH", str(tmp_path / "elsewhere"))
    seen = {}

    def run(command, **kwargs):
        seen.update(command=command, path=kwargs["env"]["PATH"].split(os.pathsep))
        return subprocess.CompletedProcess(command, 0, "Already up to date", "")

    monkeypatch.setattr(omp_runtime.subprocess, "run", run)
    assert omp_runtime.update(str(binary)) == (True, "Already up to date")
    assert seen["command"] == [str(binary), "update"]
    assert seen["path"] == [str(binary.parent), str(tmp_path / "elsewhere")]


def test_an_old_official_install_is_updated_with_omps_own_updater(runtime, monkeypatch):
    path = _binary(runtime["dir"] / omp_runtime.executable_name())
    runtime["versions"][str(path.resolve())] = (18, 13, 3)
    calls = []

    def update(target):
        calls.append(target)
        runtime["versions"][str(Path(target).resolve())] = (19, 9, 0)
        return True, "Updated to 19.9.0"

    monkeypatch.setattr(omp_runtime, "update", update)
    assert omp_runtime.ensure() == str(path.resolve())
    assert calls == [str(path.resolve())]
    record = json.loads((runtime["tmp"] / "state" / "runtime-update.json").read_text(encoding="utf-8"))
    assert record["ok"] is True and not omp_runtime._update_due()

    runtime["versions"][str(path.resolve())] = (18, 13, 3)
    monkeypatch.setattr(omp_runtime, "update", lambda target: (False, "network down"))
    with pytest.raises(omp_runtime.OmpRuntimeError, match="network down"):
        omp_runtime.ensure()
    assert omp_runtime.status()["state"] == "outdated"


def test_a_current_install_checks_for_updates_in_the_background_at_omps_cadence(runtime, monkeypatch):
    path = _binary(runtime["dir"] / omp_runtime.executable_name())
    runtime["versions"][str(path.resolve())] = omp_runtime.MIN_VERSION
    checks = []
    monkeypatch.setattr(omp_runtime, "update", lambda target: (checks.append(target), (True, "up to date"))[1])
    assert omp_runtime.ensure() == str(path.resolve())
    omp_runtime._worker.join(timeout=10)
    assert checks == [str(path.resolve())]
    # Within the interval nothing runs; past it the next ensure checks again.
    assert omp_runtime.ensure() == str(path.resolve())
    assert omp_runtime._worker is None or not omp_runtime._worker.is_alive()
    assert checks == [str(path.resolve())]
    stale = time.time() - omp_runtime.UPDATE_INTERVAL_SECONDS - 1
    (runtime["tmp"] / "state" / "runtime-update.json").write_text(
        json.dumps({"checked_at": stale}), encoding="utf-8")
    omp_runtime.ensure()
    omp_runtime._worker.join(timeout=10)
    assert len(checks) == 2


class _Download(io.BytesIO):
    def __init__(self, payload: bytes):
        super().__init__(payload)
        self.headers = {"Content-Length": str(len(payload))}

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


@pytest.mark.parametrize("tampered", [False, True], ids=["verified", "tampered"])
def test_install_verifies_the_published_sha256_before_replacing_anything(runtime, monkeypatch, tampered):
    payload = b"MZ the official omp build"
    monkeypatch.setattr(omp_runtime, "published_build", lambda target=None, version=None: {
        "version": "19.8.8", "name": "omp-windows-x64.exe", "size": len(payload),
        "download": "https://example.invalid/omp", "sha256": hashlib.sha256(payload).hexdigest()})
    monkeypatch.setattr(omp_runtime.urllib.request, "urlopen",
                        lambda request, timeout: _Download(payload + (b"!" if tampered else b"")))
    monkeypatch.setattr(omp_runtime, "_run_version", lambda path, timeout=0: "omp 19.8.8")
    progress = []
    destination = runtime["dir"] / omp_runtime.executable_name()
    if tampered:
        with pytest.raises(omp_runtime.OmpRuntimeError, match="Checksum mismatch"):
            omp_runtime.install(on_progress=lambda *args: progress.append(args))
        assert not destination.exists()
    else:
        assert Path(omp_runtime.install(on_progress=lambda *args: progress.append(args))) == destination.resolve()
        assert destination.read_bytes() == payload
        assert progress[-1] == (len(payload), len(payload))
    # The temporary download never survives.
    assert [item.name for item in runtime["dir"].iterdir()] == ([] if tampered else [destination.name])


def test_a_download_that_does_not_start_is_discarded(runtime, monkeypatch):
    payload = b"MZ wrong architecture"
    monkeypatch.setattr(omp_runtime, "published_build", lambda target=None, version=None: {
        "version": "19.8.8", "name": "omp", "size": 0, "download": "https://example.invalid/omp",
        "sha256": hashlib.sha256(payload).hexdigest()})
    monkeypatch.setattr(omp_runtime.urllib.request, "urlopen", lambda request, timeout: _Download(payload))
    monkeypatch.setattr(omp_runtime, "_run_version", lambda path, timeout=0: "")
    with pytest.raises(omp_runtime.OmpRuntimeError, match="does not start"):
        omp_runtime.install()
    assert list(runtime["dir"].iterdir()) == []


def test_an_install_cut_off_earlier_leaves_no_download_behind(runtime, monkeypatch):
    payload = b"MZ the official omp build"
    monkeypatch.setattr(omp_runtime, "published_build", lambda target=None, version=None: {
        "version": "19.8.8", "name": "omp", "size": len(payload), "download": "https://example.invalid/omp",
        "sha256": hashlib.sha256(payload).hexdigest()})
    monkeypatch.setattr(omp_runtime.urllib.request, "urlopen", lambda request, timeout: _Download(payload))
    seen = []
    monkeypatch.setattr(omp_runtime, "_run_version", lambda path, timeout=0: seen.append(timeout) or "omp 19.8.8")
    runtime["dir"].mkdir(parents=True, exist_ok=True)
    (runtime["dir"] / ".omp.download.cutoff.exe").write_bytes(b"x" * 64)
    destination = Path(omp_runtime.install())
    assert [item.name for item in runtime["dir"].iterdir()] == [destination.name]
    # A fresh download gets the longer first-run allowance.
    assert seen == [omp_runtime._FIRST_RUN_TIMEOUT_SECONDS]


def test_a_version_check_that_hangs_is_ended_with_everything_it_started(tmp_path):
    # A child that outlives the check and keeps its output open: with a pipe this
    # waited forever on Windows; through a file it returns at the timeout.
    script = tmp_path / "hang.py"
    script.write_text(
        "import subprocess, sys, time\n"
        "subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(120)'])\n"
        "time.sleep(120)\n", encoding="utf-8")
    launcher = tmp_path / ("omp.cmd" if os.name == "nt" else "omp")
    launcher.write_text(f'@"{sys.executable}" "{script}" %*\n' if os.name == "nt"
                        else f'#!/bin/sh\nexec "{sys.executable}" "{script}" "$@"\n', encoding="utf-8")
    launcher.chmod(0o755)
    started = time.monotonic()
    assert omp_runtime._run_version(str(launcher), timeout=2) == ""
    assert time.monotonic() - started < 60


def test_only_one_process_installs_at_a_time_and_a_stale_lock_is_reclaimed(runtime):
    first = omp_runtime._cross_process_lock()
    assert first is not None and omp_runtime._cross_process_lock() is None
    old = time.time() - omp_runtime._LOCK_STALE_SECONDS - 1
    os.utime(first, (old, old))
    second = omp_runtime._cross_process_lock()
    assert second == first
    omp_runtime._release(second)
    assert not first.exists()


def test_install_failures_are_reported_as_status_with_the_manual_route(runtime, monkeypatch):
    def unreachable(*, on_progress=None):
        raise omp_runtime.OmpRuntimeError(f"Could not reach omp's build service. {omp_runtime.MANUAL_INSTALL}")

    monkeypatch.setattr(omp_runtime, "install", unreachable)
    omp_runtime.start_setup()
    omp_runtime._worker.join(timeout=10)
    state = omp_runtime.status()
    assert state["state"] == "failed" and "omp.sh" in state["error"]


def test_worker_method_reports_and_starts_setup(runtime, monkeypatch):
    from services.agent import worker_rpc

    handler = worker_rpc.ADMIN_METHODS["omp_runtime_status"]
    assert handler({"install": True}, lambda *_: None)["ok"] is False
    assert handler({"setup": "yes"}, lambda *_: None)["ok"] is False
    assert handler({}, lambda *_: None) == {"ok": True, "state": "missing"}
    started = []
    monkeypatch.setattr(omp_runtime, "start_setup", lambda: (started.append(True), {"state": "installing"})[1])
    assert handler({"setup": True}, lambda *_: None) == {"ok": True, "state": "installing"}
    assert started == [True]
    monkeypatch.setattr(omp_runtime, "status", lambda: {"state": "failed", "error": "boom"})
    failed = handler({}, lambda *_: None)
    assert failed["help"] == omp_runtime.MANUAL_INSTALL
    monkeypatch.setattr(worker_rpc, "in_cell", lambda: True)
    assert handler({}, lambda *_: None)["code"] == "cell_refused"


def test_a_background_update_of_a_working_install_does_not_block_the_copilot(runtime, monkeypatch):
    path = _binary(runtime["dir"] / omp_runtime.executable_name())
    runtime["versions"][str(path.resolve())] = omp_runtime.MIN_VERSION
    monkeypatch.setattr(omp_runtime, "_status", {"state": "updating"})
    state = omp_runtime.status()
    assert state["state"] == "ready" and state["updating"] is True
    assert omp_runtime.wait_until_usable(lambda message: pytest.fail(message))["state"] == "ready"


def test_setup_calls_wait_for_a_first_install_and_stream_its_progress(runtime, monkeypatch):
    from services.agent import worker_rpc

    def install(*, on_progress=None):
        on_progress(1 << 20, 4 << 20)
        time.sleep(1.5)
        path = _binary(runtime["dir"] / omp_runtime.executable_name())
        runtime["versions"][str(path.resolve())] = omp_runtime.MIN_VERSION
        return str(path)

    monkeypatch.setattr(omp_runtime, "install", install)
    monkeypatch.setattr(omp_runtime, "update_in_background", lambda path: None)
    events = []
    assert worker_rpc._await_omp_runtime(events.append) is None
    assert {"kind": "progress", "message":
            "Installing the copilot runtime (Oh My Pi) from omp.sh… 25% of 4 MB"} in events

    monkeypatch.setattr(omp_runtime, "status", lambda: {"state": "failed", "error": "offline"})
    monkeypatch.setattr(omp_runtime, "start_setup", lambda: {"state": "failed", "error": "offline"})
    refusal = worker_rpc._await_omp_runtime(None)
    assert refusal == {"ok": False, "reason": "offline", "code": "omp_unavailable",
                       "help": omp_runtime.MANUAL_INSTALL}
    # Sign-in and key saving refuse the same way instead of failing inside the agent service.
    assert worker_rpc._omp_login({"providerId": "anthropic"}, lambda *_: None)["code"] == "omp_unavailable"
    assert worker_rpc._omp_set_key({"providerId": "anthropic", "apiKey": "k"},
                                   lambda *_: None)["code"] == "omp_unavailable"
    assert worker_rpc._omp_test_connection({}, lambda *_: None)["code"] == "omp_unavailable"


def test_build_service_requests_name_a_user_agent(monkeypatch):
    # The build service answers urllib's default User-Agent with HTTP 403.
    seen = []
    payload = json.dumps({"build": {"version": "19.8.8"}, "download": "https://example.invalid/omp",
                          "file": {"name": "omp", "sha256": "0" * 64, "size": 1}}).encode()

    def urlopen(request, timeout):
        seen.append(request)
        return _Download(payload)

    monkeypatch.setattr(omp_runtime.urllib.request, "urlopen", urlopen)
    assert omp_runtime.published_build("linux-x86_64")["version"] == "19.8.8"
    assert seen[0].get_header("User-agent") == "Chudware"
    assert seen[0].full_url.endswith("/omp/latest/linux-x86_64?channel=stable")


def test_setup_reports_progress_from_the_moment_it_starts_and_always_settles(runtime, monkeypatch):
    path = _binary(runtime["dir"] / omp_runtime.executable_name())
    runtime["versions"][str(path.resolve())] = (18, 18, 8)
    release = __import__("threading").Event()

    def update(target):
        release.wait(10)
        runtime["versions"][str(Path(target).resolve())] = omp_runtime.MIN_VERSION
        return True, "updated"

    monkeypatch.setattr(omp_runtime, "update", update)
    # No window where a poller sees the pre-setup state and gives up.
    assert omp_runtime.start_setup()["state"] == "updating"
    assert omp_runtime.status()["state"] == "updating"
    release.set()
    omp_runtime._worker.join(timeout=10)
    assert omp_runtime.status()["state"] == "ready"

    # A refusal that never reaches the updater (an old pin) still ends as failed.
    pinned = _binary(runtime["tmp"] / "pinned" / omp_runtime.executable_name())
    runtime["versions"][str(pinned.resolve())] = (18, 13, 3)
    monkeypatch.setenv("CHUDWARE_OMP_BIN", str(pinned))
    omp_runtime.start_setup()
    if omp_runtime._worker is not None:
        omp_runtime._worker.join(timeout=10)
    state = omp_runtime.status()
    assert state["state"] == "outdated" and "Unset CHUDWARE_OMP_BIN" in (state.get("error") or "")


def test_a_fresh_install_counts_as_the_update_check(runtime, monkeypatch):
    payload = b"MZ the official omp build"
    monkeypatch.setattr(omp_runtime, "published_build", lambda target=None, version=None: {
        "version": "19.8.8", "name": "omp", "size": len(payload),
        "download": "https://example.invalid/omp", "sha256": hashlib.sha256(payload).hexdigest()})
    monkeypatch.setattr(omp_runtime.urllib.request, "urlopen", lambda request, timeout: _Download(payload))
    monkeypatch.setattr(omp_runtime, "_run_version", lambda path, timeout=0: "omp 19.8.8")
    assert omp_runtime._update_due()
    omp_runtime.install()
    # No `omp update` re-downloads the build that was just installed.
    assert not omp_runtime._update_due()


def test_sign_in_waits_for_an_install_another_thread_is_running(runtime, monkeypatch):
    # The agent service's warm-up installs through ensure() on its own thread, not the
    # setup worker; sign-in must wait for it rather than report omp as not installed.
    import threading

    def install(*, on_progress=None):
        time.sleep(1.0)
        path = _binary(runtime["dir"] / omp_runtime.executable_name())
        runtime["versions"][str(path.resolve())] = omp_runtime.MIN_VERSION
        return str(path)

    monkeypatch.setattr(omp_runtime, "install", install)
    monkeypatch.setattr(omp_runtime, "update_in_background", lambda path: None)
    monkeypatch.setattr(omp_runtime, "start_setup", lambda: omp_runtime.status())
    warm = threading.Thread(target=omp_runtime.ensure)
    warm.start()
    deadline = time.monotonic() + 5
    while omp_runtime._status.get("state") != "installing" and time.monotonic() < deadline:
        time.sleep(0.01)
    assert omp_runtime.wait_until_usable(poll_seconds=0.05)["state"] == "ready"
    warm.join(timeout=10)


def test_prepare_installs_now_and_leaves_no_update_running(runtime, monkeypatch):
    def install(*, on_progress=None):
        path = _binary(runtime["dir"] / omp_runtime.executable_name())
        runtime["versions"][str(path.resolve())] = omp_runtime.MIN_VERSION
        omp_runtime._record_update(str(path), True, "installed")
        return str(path)

    monkeypatch.setattr(omp_runtime, "install", install)
    monkeypatch.setattr(omp_runtime, "update", lambda target: pytest.fail("no update after a fresh install"))
    assert omp_runtime.prepare()["state"] == "ready"
    assert omp_runtime._worker is None
    assert not (runtime["tmp"] / "state" / "runtime.lock").exists()
    # Already set up: nothing to do, not even an update check.
    assert omp_runtime.prepare()["state"] == "ready" and omp_runtime._worker is None


def test_prepare_reports_an_offline_install_instead_of_raising(runtime, monkeypatch):
    def unreachable(*, on_progress=None):
        raise omp_runtime.OmpRuntimeError("Could not reach omp's build service (offline)")

    monkeypatch.setattr(omp_runtime, "install", unreachable)
    result = omp_runtime.prepare()
    assert result["state"] == "failed" and "offline" in result["error"]


@pytest.mark.parametrize("download", ["http://example.invalid/omp", "file:///etc/passwd", "omp"])
def test_a_download_that_is_not_https_is_refused(monkeypatch, download):
    payload = json.dumps({"build": {"version": "19.8.8"}, "download": download,
                          "file": {"name": "omp", "sha256": "0" * 64, "size": 1}}).encode()
    monkeypatch.setattr(omp_runtime.urllib.request, "urlopen",
                        lambda request, timeout: _Download(payload))
    with pytest.raises(omp_runtime.OmpRuntimeError, match="not https"):
        omp_runtime.published_build("linux-x86_64")


# ------------------------------------------------------- held at one approved version

@pytest.fixture()
def held(runtime, monkeypatch):
    """The administrator approved 19.8.9; the build service serves any version asked for."""
    monkeypatch.setattr(omp_runtime.egress, "copilot_runtime_version", lambda: "19.8.9")
    monkeypatch.setattr(omp_runtime, "host_target", lambda: "linux-x86_64")
    monkeypatch.setattr(omp_runtime, "update", lambda path: pytest.fail("a held omp ran its own updater"))
    monkeypatch.setattr(omp_runtime, "update_in_background", lambda path: pytest.fail("a held omp was updated"))
    asked = []

    def urlopen(request, timeout):
        url = request.full_url
        asked.append(url)
        if "/api/" not in url:
            return _Download(b"MZ omp " + url.rsplit("/", 1)[1].encode())
        version = url.split("/versions/")[1].split("/")[0]
        return _Download(json.dumps({
            "build": {"version": version}, "download": f"https://build.example/{version}",
            "file": {"name": "omp", "sha256": hashlib.sha256(b"MZ omp " + version.encode()).hexdigest()},
        }).encode())

    def run_version(path, timeout=0):
        return "omp " + Path(path).read_bytes().decode().removeprefix("MZ omp ")

    monkeypatch.setattr(omp_runtime.urllib.request, "urlopen", urlopen)
    monkeypatch.setattr(omp_runtime, "_run_version", run_version)
    monkeypatch.setattr(omp_runtime, "binary_version",
                        lambda path: omp_runtime.parse_version(run_version(path)))
    return {**runtime, "asked": asked, "omp": runtime["dir"] / omp_runtime.executable_name()}


@pytest.mark.parametrize("installed", [None, b"MZ omp 19.8.8", b"MZ omp 19.9.0"],
                         ids=["missing", "older", "newer"])
def test_a_held_machine_gets_exactly_the_approved_version(held, installed):
    if installed:
        _binary(held["omp"], installed)
        shown = omp_runtime.status()
        assert (shown["state"], shown["required"]) == ("outdated", "19.8.9")
        assert "organization approved omp 19.8.9" in shown["error"]
    assert omp_runtime.ensure() == str(held["omp"].resolve())
    assert held["omp"].read_bytes() == b"MZ omp 19.8.9"
    assert held["asked"][0] == f"{omp_runtime.BUILD_SERVICE}/api/products/omp/versions/19.8.9/linux-x86_64"
    assert omp_runtime.status()["state"] == "ready"
    held["asked"].clear()
    omp_runtime.ensure()  # and it stays there, with nothing downloaded
    assert held["asked"] == []


def test_a_users_own_binary_cannot_replace_the_approved_version(held, monkeypatch):
    own = _binary(held["tmp"] / "own" / omp_runtime.executable_name(), b"MZ omp 19.9.0")
    monkeypatch.setenv("CHUDWARE_OMP_BIN", str(own))
    with pytest.raises(omp_runtime.OmpRuntimeError, match="organization approved omp 19.8.9"):
        omp_runtime.ensure()
    assert held["asked"] == []
    own.write_bytes(b"MZ omp 19.8.9")
    assert omp_runtime.ensure() == str(own.resolve())


def test_the_wrong_version_from_the_build_service_is_not_installed(held, monkeypatch):
    monkeypatch.setattr(omp_runtime, "_run_version", lambda path, timeout=0: "omp 19.9.0")
    with pytest.raises(omp_runtime.OmpRuntimeError, match="says it is 19.9.0"):
        omp_runtime.ensure()
    assert not held["omp"].exists()


@pytest.mark.parametrize("policy, message", [
    (lambda: "19.0.0", "has to approve a newer version"),
    (lambda: (_ for _ in ()).throw(ValueError("must be a version")), "policy is not valid"),
])
def test_an_unusable_hold_stops_the_copilot_instead_of_lifting_it(held, monkeypatch, policy, message):
    monkeypatch.setattr(omp_runtime.egress, "copilot_runtime_version", policy)
    _binary(held["omp"], b"MZ omp 19.9.0")
    with pytest.raises(omp_runtime.OmpRuntimeError, match=message):
        omp_runtime.ensure()
    assert omp_runtime.status()["state"] == "failed"
    assert held["asked"] == []
    assert "administrator" in omp_runtime.manual_help()

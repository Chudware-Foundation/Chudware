"""services.file_lock: one lock that excludes other processes on every platform."""
from __future__ import annotations

import os
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor

import pytest

from services import file_lock

_HOLD = """
import sys, time
from services import file_lock
with open(sys.argv[1], "a+") as handle, file_lock.exclusive(handle):
    print("held", flush=True)
    time.sleep(float(sys.argv[2]))
"""


def test_excludes_another_process_until_it_releases(tmp_path):
    path = tmp_path / "shared.lock"
    child = subprocess.Popen([sys.executable, "-c", _HOLD, str(path), "1.0"],
                             stdout=subprocess.PIPE, text=True)
    try:
        assert child.stdout.readline().strip() == "held"
        started = time.monotonic()
        with open(path, "a+") as handle, file_lock.exclusive(handle):
            assert time.monotonic() - started > 0.5
    finally:
        child.wait(timeout=30)
        child.stdout.close()


def test_keeps_the_file_position_and_content(tmp_path):
    path = tmp_path / "state.json"
    path.write_text("{}", encoding="utf-8")
    with open(path, "a+", encoding="utf-8") as handle, file_lock.exclusive(handle):
        handle.seek(0)
        assert handle.read() == "{}"
        handle.seek(0)
        handle.truncate()
        handle.write('{"a": 1}')
        handle.flush()
    assert path.read_text(encoding="utf-8") == '{"a": 1}'


def test_replace_waits_for_a_reader_to_finish(tmp_path):
    target, fresh = tmp_path / "config.json", tmp_path / "config.json.tmp"
    target.write_text("old", encoding="utf-8")
    fresh.write_text("new", encoding="utf-8")
    reader = open(target, encoding="utf-8")
    threading.Timer(0.3, reader.close).start()
    file_lock.replace(fresh, target)
    assert file_lock.read_text(target) == "new"


@pytest.mark.skipif(os.name != "nt", reason="only Windows refuses to replace a held file")
@pytest.mark.parametrize("held, access, share", [
    ("folder", 0x1, 0x1),  # FILE_LIST_DIRECTORY, sharing read only
    ("folder", 0x1, 0x5),
    ("file", 0x80, 0x7),  # FILE_READ_ATTRIBUTES, sharing everything
    ("file", 0x80000000, 0x7),
])
def test_replace_works_while_the_file_or_folder_stays_held(tmp_path, held, access, share):
    import ctypes
    from ctypes import wintypes

    target, fresh = tmp_path / "config.json", tmp_path / "config.json.tmp"
    target.write_text("old", encoding="utf-8")
    fresh.write_text("new", encoding="utf-8")
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateFileW.restype = wintypes.HANDLE
    path = tmp_path if held == "folder" else target
    # OPEN_EXISTING; FILE_FLAG_BACKUP_SEMANTICS, which opening a folder needs.
    handle = wintypes.HANDLE(kernel.CreateFileW(str(path), wintypes.DWORD(access), share, None,
                                                3, 0x02000000, None))
    assert handle.value != ctypes.c_void_p(-1).value
    try:
        with pytest.raises(PermissionError):
            os.replace(fresh, target)
        file_lock.replace(fresh, target)
    finally:
        kernel.CloseHandle(handle)
    assert target.read_text(encoding="utf-8") == "new"
    assert not fresh.exists()


@pytest.mark.skipif(os.name != "nt", reason="only Windows' own LK_LOCK gives up")
def test_every_record_lock_outwaits_a_slow_holder(tmp_path, monkeypatch):
    """LK_LOCK fails after about nine seconds, which lost the waiting process's write."""
    from services.agent import coordination
    from services.agent import subagent_registry as registry
    from services.parts import vendor_parts
    from services.plm import vault

    monkeypatch.setattr(vendor_parts, "INDEX", tmp_path / "index.json")
    monkeypatch.setattr(registry, "_meta_path", lambda sid: tmp_path / f"{sid}.json")
    monkeypatch.setattr(coordination, "_claim_lock_path", lambda run, rd: tmp_path / "claims.lock")
    board = coordination.CoordinationBoard("run", runs_dir=tmp_path)
    locks = {"index.json.lock": vendor_parts._registry_lock,
             "sid.lock": lambda: registry._meta_lock("sid"),
             "claims.lock": board._claims_file_lock,
             "config.lock": lambda: vault._local_config_lock(tmp_path / "config.lock")}
    holders = [subprocess.Popen([sys.executable, "-c", _HOLD, str(tmp_path / name), "11"],
                                stdout=subprocess.PIPE, text=True) for name in locks]

    def waited(lock):
        started = time.monotonic()
        with lock():
            return time.monotonic() - started

    try:
        assert [child.stdout.readline().strip() for child in holders] == ["held"] * len(locks)
        with ThreadPoolExecutor(len(locks)) as pool:
            assert min(pool.map(waited, locks.values())) > 5
    finally:
        for child in holders:
            child.wait(timeout=30)
            child.stdout.close()

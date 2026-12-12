"""services.file_lock: one lock that excludes other processes on every platform."""
from __future__ import annotations

import subprocess
import sys
import threading
import time

from services import file_lock

_HOLD = """
import sys, time
from services import file_lock
with open(sys.argv[1], "a+") as handle, file_lock.exclusive(handle):
    print("held", flush=True)
    time.sleep(1.0)
"""


def test_excludes_another_process_until_it_releases(tmp_path):
    path = tmp_path / "shared.lock"
    child = subprocess.Popen([sys.executable, "-c", _HOLD, str(path)],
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

"""Appdata root rule (services/paths.py active_root) — Chudware unconditional, one-time
copy migration from pre-rename roots.

Contract: new installs use ``Chudware``. A machine whose live data still sits under a
legacy ``Billet``/``AI-CAD`` root (marker: ``config.json``) gets it copied forward once
— copy-if-missing, skipping venvs and re-provisionable payloads (``runtime`` etc.,
which do not survive relocation). The old directory is never moved or deleted. Only a
failed copy keeps the legacy root in use.
"""
from __future__ import annotations

import importlib
import os
import sys
import tempfile
from pathlib import Path

import pytest


@pytest.fixture()
def paths_mod(tmp_path, monkeypatch):
    """Reload services.paths under an isolated APPDATA base; restore afterwards."""
    monkeypatch.setenv("APPDATA", str(tmp_path))
    from services import paths
    importlib.reload(paths)
    yield paths, tmp_path
    monkeypatch.delenv("APPDATA", raising=False)
    importlib.reload(paths)


def test_fresh_install_uses_chudware(paths_mod):
    paths, base = paths_mod
    assert paths.ROOT == base / "Chudware"
    assert paths.active_root().name == "Chudware"


def test_stray_legacy_dir_without_marker_does_not_migrate(paths_mod):
    # A legacy dir with no config.json install marker is ignored entirely.
    paths, base = paths_mod
    (base / "Billet").mkdir()
    importlib.reload(paths)
    assert paths.ROOT == base / "Chudware"
    assert not (base / "Chudware").exists()  # nothing created for a stray dir


def test_legacy_install_is_copied_forward(paths_mod):
    # Live legacy install (marker + data) → migrated into Chudware, legacy untouched.
    paths, base = paths_mod
    (base / "AI-CAD").mkdir()
    (base / "AI-CAD" / "config.json").write_text("{}")
    (base / "AI-CAD" / "chat_history.json").write_text("{}")
    importlib.reload(paths)
    assert paths.ROOT == base / "Chudware"
    assert (base / "Chudware" / "config.json").exists()
    assert (base / "Chudware" / "chat_history.json").exists()
    # The old dir is never moved or deleted.
    assert (base / "AI-CAD" / "config.json").exists()


def test_migration_skips_venvs_and_payloads(paths_mod):
    paths, base = paths_mod
    (base / "Billet" / "runtime").mkdir(parents=True)
    (base / "Billet" / "runtime" / "pyvenv.cfg").write_text("home = /x")
    (base / "Billet" / "config.json").write_text("{}")
    importlib.reload(paths)
    assert paths.ROOT == base / "Chudware"
    assert (base / "Chudware" / "config.json").exists()
    assert not (base / "Chudware" / "runtime").exists()  # venvs cannot relocate


def test_migration_merges_into_existing_stray_new_dir(paths_mod):
    # A stray Chudware dir (no marker) must not block migration: the legacy install
    # is merged into it copy-if-missing, never overwriting existing files.
    paths, base = paths_mod
    (base / "Chudware").mkdir()
    (base / "Chudware" / "keep.txt").write_text("new")
    (base / "AI-CAD").mkdir()
    (base / "AI-CAD" / "config.json").write_text("{}")
    (base / "AI-CAD" / "keep.txt").write_text("old")
    importlib.reload(paths)
    assert paths.ROOT == base / "Chudware"
    assert (base / "Chudware" / "config.json").exists()
    assert (base / "Chudware" / "keep.txt").read_text() == "new"  # target wins


def test_billet_preferred_over_aicad(paths_mod):
    # Both legacy installs present: the newest legacy name (Billet) migrates first.
    paths, base = paths_mod
    (base / "Billet").mkdir()
    (base / "Billet" / "config.json").write_text('{"from": "billet"}')
    (base / "AI-CAD").mkdir()
    (base / "AI-CAD" / "config.json").write_text('{"from": "ai-cad"}')
    importlib.reload(paths)
    assert paths.ROOT == base / "Chudware"
    assert (base / "Chudware" / "config.json").read_text() == '{"from": "billet"}'


def test_new_dir_with_marker_wins(paths_mod):
    # Once Chudware holds a real install marker, no migration runs at all.
    paths, base = paths_mod
    (base / "Chudware").mkdir()
    (base / "Chudware" / "config.json").write_text('{"from": "new"}')
    (base / "Billet").mkdir()
    (base / "Billet" / "config.json").write_text('{"from": "old"}')
    importlib.reload(paths)
    assert paths.ROOT == base / "Chudware"
    assert (base / "Chudware" / "config.json").read_text() == '{"from": "new"}'


def test_data_roots_order_and_legacy_never_deleted(paths_mod):
    paths, base = paths_mod
    (base / "Billet").mkdir()
    (base / "Billet" / "config.json").write_text("{}")
    importlib.reload(paths)
    roots = paths.data_roots()
    assert roots == [base / "Chudware", base / "Billet", base / "AI-CAD"]
    # After the migration the canonical config exists in the Chudware root.
    assert paths.find_config() == base / "Chudware" / "config.json"
    assert (base / "Billet" / "config.json").exists()  # never deleted


def test_constants_derive_from_active_root(paths_mod):
    paths, base = paths_mod
    (base / "Billet").mkdir()
    (base / "Billet" / "config.json").write_text("{}")
    importlib.reload(paths)
    root = base / "Chudware"
    assert paths.CONFIG == root / "config.json"
    assert paths.CACHE == root / "cache"
    assert paths.RUNTIME == root / "runtime"
    assert paths.MODELS == root / "models"


def test_cell_artifact_handles_persist_and_are_actor_private(paths_mod, tmp_path, monkeypatch):
    import hashlib
    from services.agent import request_context as ctx
    paths, _ = paths_mod
    monkeypatch.setenv("XDG_DATA_HOME", str(tmp_path / "state"))
    monkeypatch.setenv("CHUDWARE_PROJECT_DIR", "/ambient-root")

    def principal(actor, workspace="team:shared"):
        return {"cell": True, "workspace_key": workspace, "actor_key": actor,
                "actor_hex": hashlib.sha256(actor.encode()).hexdigest()[:32],
                "right": "editor", "epoch": 1}

    handle = "../../foreign/model"
    with ctx.bind_context(principal("alice")):
        alice_dir = paths.model_dir(handle)
        (alice_dir / "result.json").write_text('{"secret":"alice"}')
        assert alice_dir.is_relative_to(paths.actor_root())
        assert len(alice_dir.name) == 32 and all(c in "0123456789abcdef" for c in alice_dir.name)
        assert paths.data_roots() == [paths.actor_root()]
        assert paths.CONFIG == paths.actor_root() / "config.json"
        assert paths.BROWSER_DOWNLOADS.is_relative_to(paths.actor_root())
        importlib.reload(paths)
        assert paths.artifact_dir(handle) == alice_dir

    with ctx.bind_context(principal("bob")):
        for missing in (handle, "absent"):
            with pytest.raises(KeyError, match="not_found"):
                paths.artifact_dir(missing)
        bob_dir = paths.model_dir(handle)
        assert alice_dir != bob_dir
        assert not (bob_dir / "result.json").exists()
        (bob_dir / "result.json").write_text('{"secret":"bob"}')
        assert paths.artifact_dir(handle) == bob_dir
        assert paths.find_config().is_relative_to(paths.actor_root())

    with ctx.bind_context(principal("alice", "team:other")):
        with pytest.raises(KeyError, match="not_found"):
            paths.artifact_dir(handle)

    with ctx.bind_context(principal("alice")):
        assert (paths.artifact_dir(handle) / "result.json").read_text() == '{"secret":"alice"}'
    assert not (tmp_path / "foreign").exists()


@pytest.mark.skipif(os.name == "nt", reason="/tmp/chudware-<uid> holds the POSIX sockets; "
                    "Windows clients connect to a per-user named pipe and never ask for it")
def test_tmp_socket_directory_is_refused_unless_it_is_ours_and_private(tmp_path, monkeypatch):
    """/tmp is shared: a directory someone else made there must never hold our sockets."""
    from services import paths

    made = tmp_path / "chudware-run"
    real_mkdir, real_lstat = os.mkdir, os.lstat
    target = f"/tmp/chudware-{os.getuid()}"
    monkeypatch.setattr(os, "mkdir", lambda p, mode=0o777: real_mkdir(
        made if p == target else p, mode))
    monkeypatch.setattr(os, "lstat", lambda p: real_lstat(made if p == target else p))

    assert paths.owned_tmp_dir() == target            # created 0700 by us
    made.chmod(0o755)
    assert paths.owned_tmp_dir() is None              # open to others
    made.chmod(0o700)
    made.rmdir()
    made.symlink_to(tmp_path)
    assert paths.owned_tmp_dir() is None              # a planted link


@pytest.mark.skipif(not sys.platform.startswith("linux"), reason="elsewhere it is private already")
def test_temporary_files_go_to_a_folder_only_the_user_can_open(tmp_path, monkeypatch):
    from services import paths

    shared = tmp_path / "shared"
    shared.mkdir()
    shared.chmod(0o777)
    own = shared / f"chudware-{os.getuid()}"

    def use(folder):
        monkeypatch.setenv("TMPDIR", str(folder))
        monkeypatch.setattr(tempfile, "tempdir", None)
        paths.use_private_temp_folder()
        assert os.environ["TMPDIR"] == tempfile.gettempdir()
        assert Path(tempfile.gettempdir()).stat().st_mode & 0o777 == 0o700
        return Path(tempfile.gettempdir())

    assert use(shared) == own
    assert use(own) == own            # a child process stays in it
    import fcntl
    with pytest.raises(BlockingIOError):  # the system's cleaner takes this lock first
        fd = os.open(own, os.O_RDONLY)
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    own.rmdir()
    own.symlink_to(tmp_path)          # someone else was first
    other = use(shared)
    assert other != own and other.parent == shared and not other.is_symlink()


def _windows_access_list(path):
    """[(entry type, trustee)] of a path's discretionary access list, from its SDDL form."""
    import ctypes
    import re
    from ctypes import wintypes as w

    advapi = ctypes.WinDLL("advapi32", use_last_error=True)
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.LocalFree.argtypes = [w.LPVOID]
    advapi.GetNamedSecurityInfoW.argtypes = [
        w.LPCWSTR, ctypes.c_int, w.DWORD, w.LPVOID, w.LPVOID, w.LPVOID, w.LPVOID,
        ctypes.POINTER(w.LPVOID)]
    advapi.GetNamedSecurityInfoW.restype = w.DWORD
    advapi.ConvertSecurityDescriptorToStringSecurityDescriptorW.argtypes = [
        w.LPVOID, w.DWORD, w.DWORD, ctypes.POINTER(w.LPWSTR), w.LPVOID]
    file_object, dacl_information, sddl_revision = 1, 0x4, 1
    descriptor, text = w.LPVOID(), w.LPWSTR()
    assert advapi.GetNamedSecurityInfoW(path, file_object, dacl_information, None, None, None,
                                        None, ctypes.byref(descriptor)) == 0
    try:
        assert advapi.ConvertSecurityDescriptorToStringSecurityDescriptorW(
            descriptor, sddl_revision, dacl_information, ctypes.byref(text), None)
        sddl = text.value
    finally:
        kernel.LocalFree(ctypes.cast(text, w.LPVOID))
        kernel.LocalFree(descriptor)
    listed = re.fullmatch(r"D:[A-Z]*((?:\([^()]*\))+)", sddl)
    assert listed, sddl  # no access list at all would let everyone in
    entries = [entry.split(";") for entry in re.findall(r"\(([^()]*)\)", listed.group(1))]
    return [(entry[0], entry[5]) for entry in entries]


def test_scratch_files_live_in_a_directory_only_this_user_can_enter():
    import stat
    from services import paths

    first, second = paths.scratch_file("a.step"), paths.scratch_file("b.step")
    folder = os.path.dirname(first)
    assert os.path.dirname(second) == folder and first != second
    if os.name == "nt":
        # Windows reports no permission bits for a directory; its access list is the lock.
        # Besides the owner it may name only the system and the machine's administrators.
        from services.ipc.windows_pipe import current_user_sid
        owner = {"OW", current_user_sid()}
        entries = _windows_access_list(folder)
        assert all(kind == "A" for kind, _ in entries), entries
        trustees = {trustee for _, trustee in entries}
        assert trustees & owner and trustees <= owner | {"SY", "BA"}, entries
    else:
        assert stat.S_IMODE(os.stat(folder).st_mode) == 0o700

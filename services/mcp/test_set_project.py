"""set_project sets this session's project folder when the client's root was the wrong one."""
import os

import pytest

from services.mcp import server as srv
from services.mcp import workspace_tools as W


@pytest.fixture(autouse=True)
def _clean_roots(monkeypatch):
    for k in srv._PROJECT_ROOT_VARS:
        monkeypatch.setenv(k, "")
        monkeypatch.delenv(k)
    monkeypatch.setattr(srv, "_roots_checked", False)


def test_set_project_adopts_a_folder_and_stops_root_adoption(tmp_path):
    out = W._set_project_dir(str(tmp_path))
    assert out["ok"] is True and out["project_dir"] == os.path.realpath(tmp_path)
    assert os.environ["CHUDWARE_PROJECT_DIR"] == os.path.realpath(tmp_path)
    assert os.environ["CHUDWARE_PROJECT_SAVE_DIR"] == os.path.realpath(tmp_path)
    assert srv._roots_checked is True
    assert W._turn_project_dir() == os.path.realpath(tmp_path)


def test_set_project_refuses_relative_missing_and_checkout_paths(tmp_path):
    from services.mcp import core_bridge as cb

    assert W._set_project_dir("relative/folder")["code"] == "absolute_path_required"
    assert W._set_project_dir(str(tmp_path / "missing"))["code"] == "not_a_project_folder"
    assert W._set_project_dir(str(cb._repo_root()))["code"] == "not_a_project_folder"
    assert "CHUDWARE_PROJECT_DIR" not in os.environ


def test_set_project_warns_when_an_fs_root_still_jails_elsewhere(monkeypatch, tmp_path):
    other = tmp_path / "other"
    other.mkdir()
    monkeypatch.setenv("CHUDWARE_FS_ROOT", str(other))
    out = W._set_project_dir(str(tmp_path))
    assert out["ok"] is True and "CHUDWARE_FS_ROOT" in out["warning"]


def test_a_reloaded_worker_keeps_the_set_project_choice(monkeypatch, tmp_path):
    import asyncio

    monkeypatch.setenv("CHUDWARE_MCP_WORKER", "1")
    monkeypatch.setenv("XDG_RUNTIME_DIR", str(tmp_path / "run"))
    (tmp_path / "run").mkdir()
    project = tmp_path / "hand"
    project.mkdir()
    assert W._set_project_dir(str(project))["ok"] is True
    # reload_server: a fresh worker process under the same supervisor
    monkeypatch.delenv("CHUDWARE_PROJECT_DIR")
    monkeypatch.delenv("CHUDWARE_PROJECT_SAVE_DIR")
    monkeypatch.setattr(srv, "_roots_checked", False)
    asyncio.run(srv._default_project_dir_from_roots(None))
    assert os.environ["CHUDWARE_PROJECT_DIR"] == os.path.realpath(project)
    # another connection (another supervisor) does not inherit it
    monkeypatch.delenv("CHUDWARE_PROJECT_DIR")
    monkeypatch.setattr(os, "getppid", lambda: 1)
    assert W.restore_set_project() is False

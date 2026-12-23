"""What a live join does to the copy the user already had open, against a real engine.

The live server, the live client and the app each use their own engine connection, as in
the product. ``App`` plays the desktop side (``host/src/ui/plm/plm_state.cpp``): it gives
the shared copy a tab, closes the user's own copy only when that loses nothing, and saves.
"""
from __future__ import annotations

import asyncio
import contextlib
import json
import shutil
import threading
import zipfile
from pathlib import Path

import pytest

from services.mcp import core_bridge, daemon_bridge, private_hostd
from services.plm.live_client import LiveClientManager
from services.plm.server import LivePlmServer
from services.plm.vault import Vault

ME = {"id": "me", "display": "Me"}


def _box(feature_id: str, length: float, height: float = 5) -> dict:
    return {"op": "add_feature", "feature": {
        "id": feature_id, "type": "box",
        "params": {"length": length, "width": 10, "height": height}}}


class App:
    """The desktop app's engine connection."""

    def __init__(self) -> None:
        self.client = daemon_bridge.DaemonClient()
        self.client.client_kind = "gui"  # so that edits count as the user's

    def __call__(self, method: str, **params) -> dict:
        return self.client.call(method, params)

    def edit(self, doc_id: str, *ops: dict) -> None:
        reply = self("doc_apply_ops", doc_id=doc_id, ops=list(ops))
        assert "code" not in reply and "rejected_tree" not in reply, reply

    def new(self, path: Path, length: float) -> str:
        doc_id = self("doc_new", name=path.name.split(".")[0])["doc_id"]
        self.edit(doc_id, _box("b1", length))
        assert self.save(doc_id, path) == "saved"
        return doc_id

    def save(self, doc_id: str, path: Path) -> str:
        reply = self("doc_save", doc_id=doc_id, path=str(path))
        return "saved" if "saved_revision" in reply else reply["code"]

    def row(self, doc_id: str) -> dict | None:
        return next((r for r in self("doc_list")["docs"] if r["doc_id"] == doc_id), None)

    def features(self, doc_id: str) -> int:
        return len(self("doc_tree", doc_id=doc_id)["tree"]["features"])

    def finish_join(self, joined: dict, own: str) -> tuple[str, bool]:
        """(document of the shared design, whether the user's own copy was closed)."""
        shared = joined["local_doc_id"]
        if shared == own:
            return shared, False
        assert self("attach_doc", doc_id=shared, mode="rw")["ok"]
        if (joined.get("replaced") or {}).get("state") != "clean":
            return shared, False
        assert joined["replaced"]["doc_id"] == own
        row = self.row(own)
        assert not row["human_dirty"] and all(
            row[key] == joined["replaced"][key] for key in ("revision", "metadata_revision"))
        closed = self("doc_close", doc_id=own).get("detached") is False
        if not closed:
            assert self("attach_doc", doc_id=own, mode="rw")["ok"]
        return shared, closed


class Workshop:
    """A live server on a teammate's copy of ``Bracket.step+``, and my own copy of it."""

    def __init__(self, tmp_path: Path, monkeypatch) -> None:
        self.app = App()
        self.theirs, self.mine = tmp_path / "server", tmp_path / "mine"
        self.theirs.mkdir()
        self.mine.mkdir()
        self.path = self.mine / "Bracket.step+"
        self.monkeypatch = monkeypatch
        self.manager = LiveClientManager()
        self.loop = asyncio.new_event_loop()
        threading.Thread(target=self.loop.run_forever, daemon=True).start()
        self.server: LivePlmServer | None = None

    def _run(self, awaitable):
        return asyncio.run_coroutine_threadsafe(awaitable, self.loop).result(60)

    def share(self, length: float = 20, name: str = "Bracket.step+") -> None:
        """Put ``name`` on the live server, as made on another computer."""
        source = self.theirs / name
        if not source.exists():
            self.app("doc_close", doc_id=self.app.new(source, length))
        self.host()

    def host(self, name: str = "Bracket.step+") -> None:
        vault = Vault.open(self.theirs)
        try:
            manifest = vault.manifest()
        finally:
            vault.close()
        item = next(i for i in manifest["items"] if Path(i["path"]).name == name)
        self.item_id = item["item_id"]
        self.server = LivePlmServer(self.theirs, "test-token")
        self._run(self.server.start())
        profile = {"identity": {"user_id": ME["id"], "display": ME["display"]}}
        self.monkeypatch.setattr(LiveClientManager, "_profile", staticmethod(
            lambda *_a: (manifest, profile, self.server.url)))

    def join(self, doc_id: str) -> dict:
        joined = self.manager.join(str(self.mine), "origin", self.item_id, ME,
                                   token="test-token", local_doc_id=doc_id)
        assert joined["ok"], joined
        return joined

    def leave(self) -> None:
        self.manager.leave(str(self.mine), "origin", self.item_id, ME)

    def close(self) -> None:
        self.manager.stop()
        if self.server is not None:
            self._run(self.server.stop())
        self.loop.call_soon_threadsafe(self.loop.stop)
        self.app.client.close()


@pytest.fixture(scope="module")
def engine():
    with contextlib.ExitStack() as stack:
        os_env = pytest.MonkeyPatch()
        stack.callback(os_env.undo)
        os_env.setenv("CHUDWARE_ENGINE_DAEMON", "1")
        if not stack.enter_context(private_hostd.private_daemon()):
            pytest.skip(f"no private hostd: {private_hostd.last_failure}")
        yield


@pytest.fixture
def shop(engine, tmp_path, monkeypatch):
    workshop = Workshop(tmp_path, monkeypatch)
    try:
        yield workshop
    finally:
        workshop.close()


def _document(path: Path) -> dict:
    with zipfile.ZipFile(path) as container:
        return json.loads(container.read("document.json"))


def _length(path: Path) -> float:
    value = _document(path)["features"][0]
    value = value.get("params", value)["length"]
    return value.get("value") if isinstance(value, dict) else value


def test_identical_copies_keep_the_open_document(shop) -> None:
    app = shop.app
    own = app.new(shop.path, 20)
    shutil.copy(shop.path, shop.theirs / shop.path.name)
    shop.share()
    joined = shop.join(own)
    assert joined["local_doc_id"] == own and joined["replaced"] is None
    app.edit(own, _box("b2", 3, 9))
    assert app.save(own, shop.path) == "saved"
    shop.leave()
    # The session let go, so closing the tab closes the document and frees its file.
    assert app("doc_close", doc_id=own)["detached"] is False


def test_different_copy_without_unsaved_changes_is_replaced(shop) -> None:
    app = shop.app
    shop.share(20)
    own = app.new(shop.path, 11)
    # The server has the design open in this same engine, so its name is taken.
    name = _document(shop.theirs / shop.path.name)["name"]
    joined = shop.join(own)
    shared, closed = app.finish_join(joined, own)
    assert shared != own and closed and app.row(own) is None
    assert app.row(shared)["path"] is None and app.row(shared)["name"] == name
    assert joined["open_response"]["tree"]["name"] == name
    assert _length(shop.path) == 11  # nothing is written before the user saves
    assert app.save(shared, shop.path) == "saved"
    assert _length(shop.path) == 20 and _document(shop.path)["name"] == name


def test_unsaved_changes_stay_in_the_users_own_document(shop) -> None:
    app = shop.app
    own = app.new(shop.path, 11)
    app.edit(own, _box("b2", 3, 9))
    shop.share(20)
    joined = shop.join(own)
    shared, closed = app.finish_join(joined, own)
    assert shared != own and not closed and joined["replaced"]["state"] == "unsaved"
    assert app.features(own) == 2 and app.features(shared) == 1
    # The file belongs to the user's copy: the shared one cannot be saved over it.
    assert app.save(shared, shop.path) == "path_bound_to_other_doc"
    assert app.save(own, shop.path) == "saved"
    assert app.save(shared, shop.mine / "Shared.step+") == "saved"
    assert _length(shop.path) == 11 and _length(shop.mine / "Shared.step+") == 20
    # Closing the user's own copy later frees its file at once.
    assert app("doc_close", doc_id=own)["detached"] is False


def test_unsaved_changes_made_by_an_agent_count_too(shop) -> None:
    app = shop.app
    own = app.new(shop.path, 11)
    core_bridge.call("doc_apply_ops", {"doc_id": own, "ops": [_box("b2", 3, 9)]})
    core_bridge.call("detach_doc", {"doc_id": own})
    assert app.row(own)["human_dirty"] is False  # the app's own tab shows no asterisk
    shop.share(20)
    joined = shop.join(own)
    assert app.finish_join(joined, own)[1] is False
    assert joined["replaced"]["state"] == "unsaved" and app.features(own) == 2


def test_unsaved_drawing_keeps_its_part_open(shop) -> None:
    app = shop.app
    own = app.new(shop.path, 11)
    drawing = app("drawing_new", source_doc_id=own, name="Sheet")["doc_id"]
    assert app.row(own)["dirty"] is False  # the part itself has nothing to save
    shop.share(20)
    joined = shop.join(own)
    shared, closed = app.finish_join(joined, own)
    assert not closed and joined["replaced"]["state"] == "unsaved"
    assert app.save(own, shop.path) == "saved"
    assert app.save(shared, shop.mine / "Shared.step+") == "saved"
    with zipfile.ZipFile(shop.path) as container:
        assert f"drawings/{drawing}.json" in container.namelist()


@pytest.mark.parametrize("drawing_open", [True, False])
def test_saved_drawing_is_not_dropped_from_the_users_file(shop, drawing_open) -> None:
    """The shared copy has no drawings, so saving it over the file would delete them."""
    app = shop.app
    own = app.new(shop.path, 11)
    drawing = app("drawing_new", source_doc_id=own, name="Sheet")["doc_id"]
    assert app.save(own, shop.path) == "saved"
    if not drawing_open:
        app("drawing_close", doc_id=drawing)
    shop.share(20)
    joined = shop.join(own)
    shared, closed = app.finish_join(joined, own)
    assert not closed and joined["replaced"]["state"] == "extra_content"
    assert app.save(shared, shop.path) == "path_bound_to_other_doc"
    with zipfile.ZipFile(shop.path) as container:
        assert f"drawings/{drawing}.json" in container.namelist()


def test_only_the_document_the_join_started_from_is_released(shop) -> None:
    """The user switches to another tab, and works there, while the join runs."""
    app = shop.app
    own = app.new(shop.path, 11)
    other_path = shop.mine / "Other.step+"
    other = app.new(other_path, 7)
    shop.share(20)
    call = LiveClientManager._core_call
    def core_call(self, method, params):
        if method == "doc_open":
            app("doc_activate", doc_id=other, origin="system")
            app.edit(other, _box("b2", 3, 9))
        return call(self, method, params)
    shop.monkeypatch.setattr(LiveClientManager, "_core_call", core_call)
    joined = shop.join(own)
    shared, closed = app.finish_join(joined, own)
    assert joined["replaced"]["doc_id"] == own and closed
    assert app.row(own) is None and app.row(other)["human_dirty"] is True
    assert app.features(other) == 2
    assert app.save(shared, shop.path) == "saved"
    assert app.save(other, other_path) == "saved"


def test_changes_made_while_the_join_runs_are_seen(shop) -> None:
    app = shop.app
    own = app.new(shop.path, 11)
    shop.share(20)
    call = LiveClientManager._core_call
    def core_call(self, method, params):
        if method == "doc_open":
            app.edit(own, _box("b2", 3, 9))
        return call(self, method, params)
    shop.monkeypatch.setattr(LiveClientManager, "_core_call", core_call)
    joined = shop.join(own)
    assert joined["replaced"]["state"] == "unsaved"
    assert app.finish_join(joined, own)[1] is False and app.features(own) == 2


def test_file_changed_on_disk_is_left_alone(shop) -> None:
    app = shop.app
    own = app.new(shop.path, 11)
    newer = app.new(shop.mine / "Newer.step+", 33)
    app("doc_close", doc_id=newer)
    shutil.copy(shop.mine / "Newer.step+", shop.path)
    shop.share(20)
    joined = shop.join(own)
    shared, closed = app.finish_join(joined, own)
    assert joined["replaced"]["state"] == "file_changed" and not closed
    assert app.save(shared, shop.path) == "path_bound_to_other_doc" and _length(shop.path) == 33


@pytest.mark.parametrize("silent", ["doc_list", "drawing_list", "detach_doc"])
def test_no_answer_from_the_engine_keeps_both_open(shop, silent) -> None:
    app = shop.app
    own = app.new(shop.path, 11)
    shop.share(20)
    call = LiveClientManager._core_call
    def core_call(self, method, params):
        if method == silent:
            raise core_bridge.CoreError("no answer", code="timeout")
        return call(self, method, params)
    shop.monkeypatch.setattr(LiveClientManager, "_core_call", core_call)
    joined = shop.join(own)
    shared, closed = app.finish_join(joined, own)
    assert joined["replaced"]["state"] == "unknown" and not closed
    assert app.row(own) and app.row(shared)
    assert app.save(own, shop.path) == "saved"
    assert app.save(shared, shop.mine / "Shared.step+") == "saved"


def test_copy_that_somebody_else_has_open_survives_the_close(shop) -> None:
    app, agent = shop.app, daemon_bridge.DaemonClient()
    own = app.new(shop.path, 11)
    try:
        assert agent.call("attach_doc", {"doc_id": own, "mode": "rw"})["ok"]
        shop.share(20)
        shared, closed = app.finish_join(shop.join(own), own)
        assert not closed and app.row(own) and app.row(shared)
        assert app.save(shared, shop.path) == "path_bound_to_other_doc"
    finally:
        agent.close()


def test_later_snapshot_judges_the_shared_copy_by_who_changed_it(shop) -> None:
    app = shop.app
    own = app.new(shop.path, 11)
    shop.share(20)
    shared, _ = app.finish_join(shop.join(own), own)
    local = next(iter(shop.manager._local_docs.values()))
    from services.plm.live_client import _own_copy_state
    def state() -> str:
        return shop.manager._submit(
            _own_copy_state(local["engine"], shared, local["synced"]))["state"]
    assert state() == "clean"
    result = shop.manager.propose(str(shop.mine), "origin", shop.item_id, ME, [_box("b2", 3, 9)])
    assert result["ok"] and app.features(shared) == 2
    assert state() == "clean"  # everything in it came from the session
    app.edit(shared, _box("mine", 2, 12))
    assert state() == "unsaved"
    result = shop.manager.propose(str(shop.mine), "origin", shop.item_id, ME, [_box("b3", 1, 15)])
    assert result["ok"] and state() == "unsaved"  # a later commit does not hide it


def test_repeated_join_returns_the_shared_copy_again(shop) -> None:
    app = shop.app
    own = app.new(shop.path, 11)
    shop.share(20)
    first, second = shop.join(own), shop.join(own)  # the app missed the first reply
    assert second["reused"] and second["local_doc_id"] == first["local_doc_id"] != own
    assert second["open_response"]["doc_id"] == second["local_doc_id"]
    shared, closed = app.finish_join(second, own)
    assert closed and app.save(shared, shop.path) == "saved"


def test_shared_assembly_finds_its_parts(shop) -> None:
    app = shop.app
    own = app.new(shop.path, 11)
    docs = []
    for folder in (shop.theirs, shop.mine):
        docs.append(app.new(folder / "Pin.step+", 4))
        assembly = app("doc_new", kind="assembly", name="Stand")["doc_id"]
        app.edit(assembly, {"op": "asm_insert_component",
                            "source": {"path": str(folder / "Pin.step+")}})
        assert app.save(assembly, folder / "Stand.step+") == "saved"
        docs.append(assembly)
    for doc_id in docs:
        app("doc_close", doc_id=doc_id)
    assert _document(shop.theirs / "Stand.step+")["components"][0]["source"]["path"] == "Pin.step+"
    shop.host("Stand.step+")
    joined = shop.join(own)
    source = app("doc_tree", doc_id=joined["local_doc_id"])["tree"]["components"][0]["source"]
    assert Path(source["path"]) == shop.mine / "Pin.step+"
    assert sorted(p.name for p in shop.mine.iterdir()) == [
        "Bracket.step+", "Pin.step+", "Stand.step+"]

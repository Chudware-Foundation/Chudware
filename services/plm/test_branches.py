"""Tests for lightweight PLM branching (wave-2).

Covers:
  * create / list / switch clean round-trip
  * feature-list 3-way merge (clean + conflicting feature edit)
  * ECAD net / component id-based merge
  * binary whole-file conflict
  * branch-scoped AI-VC timeline
  * unsaved work, documents and new files across a switch and a merge
  * choosing a side, previewing a merge, deleting a branch
"""
from __future__ import annotations

import io
import json
import zipfile

import pytest

from services.plm import ai_vc, branches, snapshot
from services.plm.vault import Vault, VaultError


# ---------------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------------

def _container(doc: dict, *, extras: dict[str, bytes] | None = None) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("thumbnail.png", b"\x89PNG\r\n_stub_thumbnail")
        zf.writestr("document.json", json.dumps(doc, indent=2))
        for name, data in (extras or {}).items():
            zf.writestr(name, data)
    return buf.getvalue()


def _part(features=None, *, name: str = "Bracket", wall: float = 3.0) -> dict:
    if features is None:
        features = [
            {"id": "f1", "op": "box", "params": {"wall": wall}},
            {"id": "f2", "op": "fillet", "params": {"r": 1.0}},
        ]
    return {
        "schema": "aicad.part/1",
        "id": "uuid-part-1",
        "name": name,
        "features": features,
    }


def _ecad(nets=None, footprints=None) -> dict:
    return {
        "schema": "aicad.pcb/1",
        "id": "uuid-pcb-1",
        "name": "Controller",
        "nets": nets if nets is not None else [
            {"id": "n1", "name": "GND"},
            {"id": "n2", "name": "VCC"},
        ],
        "footprints": footprints if footprints is not None else [
            {"id": "u1", "ref": "U1"},
            {"id": "r1", "ref": "R1"},
        ],
    }


def _write(project_dir, name, doc, extras=None):
    (project_dir / name).write_bytes(_container(doc, extras=extras))


def _doc_from_container(raw: bytes) -> dict:
    with zipfile.ZipFile(io.BytesIO(raw)) as zf:
        return json.loads(zf.read("document.json"))


def _open_seeded(tmp_path, doc, filename="Bracket.step+"):
    _write(tmp_path, filename, doc)
    v = Vault.open(tmp_path)
    # ensure a real history entry beyond seed
    v.checkpoint("seed")
    return v


# ---------------------------------------------------------------------------
# create / list / switch
# ---------------------------------------------------------------------------

def test_create_list_switch_clean(tmp_path):
    v = _open_seeded(tmp_path, _part())
    try:
        listed = branches.list_branches(v)
        assert listed["ok"]
        assert listed["active"] == "main"
        names = {b["name"] for b in listed["branches"]}
        assert "main" in names

        created = branches.create_branch(v, "feature/fillet")
        assert created["ok"]
        assert created["name"] == "feature/fillet"
        assert created["head"]

        listed2 = branches.list_branches(v)
        names2 = {b["name"] for b in listed2["branches"]}
        assert "feature/fillet" in names2
        assert listed2["active"] == "main"

        sw = branches.switch_branch(v, "feature/fillet")
        assert sw["ok"]
        assert sw["active"] == "feature/fillet"
        assert branches.active_branch(v) == "feature/fillet"

        # switch back
        sw2 = branches.switch_branch(v, "main")
        assert sw2["ok"]
        assert branches.active_branch(v) == "main"
    finally:
        v.close()


def test_create_duplicate_rejected(tmp_path):
    v = _open_seeded(tmp_path, _part())
    try:
        branches.create_branch(v, "alt")
        with pytest.raises(VaultError) as ei:
            branches.create_branch(v, "alt")
        assert ei.value.reason == "already_exists"
    finally:
        v.close()


def test_switch_unknown_rejected(tmp_path):
    v = _open_seeded(tmp_path, _part())
    try:
        with pytest.raises(VaultError) as ei:
            branches.switch_branch(v, "does-not-exist")
        assert ei.value.reason == "not_found"
    finally:
        v.close()


def test_branch_isolates_saves(tmp_path):
    """Edits on a feature branch do not move main's tip."""
    v = _open_seeded(tmp_path, _part(wall=3.0))
    try:
        main_tip = v._bind.head_commit()
        branches.create_branch(v, "work")
        branches.switch_branch(v, "work")

        # edit working file + checkpoint on work
        _write(tmp_path, "Bracket.step+", _part(wall=9.0))
        v.checkpoint("thicker wall")
        work_tip = v._bind.head_commit()
        assert work_tip != main_tip

        # main tip still the old one
        listed = branches.list_branches(v)
        by_name = {b["name"]: b for b in listed["branches"]}
        assert by_name["main"]["head"] == main_tip
        assert by_name["work"]["head"] == work_tip

        # switch to main → working file reverts to original wall
        branches.switch_branch(v, "main")
        doc = _doc_from_container((tmp_path / "Bracket.step+").read_bytes())
        assert doc["features"][0]["params"]["wall"] == 3.0
    finally:
        v.close()


# ---------------------------------------------------------------------------
# feature-list merge
# ---------------------------------------------------------------------------

def test_merge_clean_feature_add(tmp_path):
    """Src adds a feature; dst unchanged → clean merge includes the add."""
    v = _open_seeded(tmp_path, _part())
    try:
        branches.create_branch(v, "add-hole")
        branches.switch_branch(v, "add-hole")
        feats = [
            {"id": "f1", "op": "box", "params": {"wall": 3.0}},
            {"id": "f2", "op": "fillet", "params": {"r": 1.0}},
            {"id": "f3", "op": "hole", "params": {"d": 4.0}},
        ]
        _write(tmp_path, "Bracket.step+", _part(features=feats))
        v.checkpoint("add hole")

        branches.switch_branch(v, "main")
        result = branches.merge_branches(v, "add-hole", "main")
        assert result["ok"]
        assert result["conflict_count"] == 0
        assert result["conflicts"] == []

        # materialize main and inspect
        branches.switch_branch(v, "main")
        doc = _doc_from_container((tmp_path / "Bracket.step+").read_bytes())
        ids = [f["id"] for f in doc["features"]]
        assert ids == ["f1", "f2", "f3"]
    finally:
        v.close()


def test_merge_conflicting_feature_edit(tmp_path):
    """Same feature id modified both sides → structured conflict."""
    v = _open_seeded(tmp_path, _part(wall=3.0))
    try:
        branches.create_branch(v, "side-a")
        branches.create_branch(v, "side-b")

        # side-a: thicken f1
        branches.switch_branch(v, "side-a")
        feats_a = [
            {"id": "f1", "op": "box", "params": {"wall": 5.0}},
            {"id": "f2", "op": "fillet", "params": {"r": 1.0}},
        ]
        _write(tmp_path, "Bracket.step+", _part(features=feats_a))
        v.checkpoint("side-a wall=5")

        # side-b: different wall on f1
        branches.switch_branch(v, "side-b")
        feats_b = [
            {"id": "f1", "op": "box", "params": {"wall": 8.0}},
            {"id": "f2", "op": "fillet", "params": {"r": 1.0}},
        ]
        _write(tmp_path, "Bracket.step+", _part(features=feats_b))
        v.checkpoint("side-b wall=8")

        # merge side-a into side-b
        result = branches.merge_branches(v, "side-a", "side-b")
        assert result["ok"]
        assert result["conflict_count"] >= 1
        kinds = {c.get("kind") for c in result["conflicts"]}
        ids = {c.get("id") for c in result["conflicts"]}
        assert "f1" in ids
        assert any(k in ("feature", "features") or k == "feature" for k in kinds) or "f1" in ids
        # structured, not silent
        for c in result["conflicts"]:
            assert "reason" in c
            assert c["reason"] in (
                "both_modified", "deleted_src_modified_dst", "deleted_dst_modified_src",
            )
            assert "src" in c or "src_hash" in c
            assert "dst" in c or "dst_hash" in c
    finally:
        v.close()


def test_merge_id_list_unit():
    base = [{"id": "a", "v": 1}, {"id": "b", "v": 1}]
    src = [{"id": "a", "v": 2}, {"id": "b", "v": 1}, {"id": "c", "v": 1}]
    dst = [{"id": "a", "v": 1}, {"id": "b", "v": 3}]
    merged, conflicts = branches.merge_id_list(base, src, dst, path="features", kind="feature")
    by_id = {_["id"]: _ for _ in merged}
    assert by_id["a"]["v"] == 2  # only src modified
    assert by_id["b"]["v"] == 3  # only dst modified
    assert by_id["c"]["v"] == 1  # src-only add
    assert conflicts == []

    # both modify a
    src2 = [{"id": "a", "v": 9}]
    dst2 = [{"id": "a", "v": 7}]
    base2 = [{"id": "a", "v": 1}]
    _, c2 = branches.merge_id_list(base2, src2, dst2, path="features", kind="feature")
    assert len(c2) == 1
    assert c2[0]["id"] == "a"
    assert c2[0]["reason"] == "both_modified"


# ---------------------------------------------------------------------------
# ECAD net merge
# ---------------------------------------------------------------------------

def test_ecad_net_merge(tmp_path):
    v = _open_seeded(tmp_path, _ecad(), filename="Board.ecad+")
    try:
        branches.create_branch(v, "nets")
        branches.switch_branch(v, "nets")
        nets = [
            {"id": "n1", "name": "GND"},
            {"id": "n2", "name": "VCC"},
            {"id": "n3", "name": "SPI_CLK"},
        ]
        _write(tmp_path, "Board.ecad+", _ecad(nets=nets))
        v.checkpoint("add SPI_CLK")

        branches.switch_branch(v, "main")
        # main renames a footprint only
        fps = [
            {"id": "u1", "ref": "U1"},
            {"id": "r1", "ref": "R1A"},
        ]
        _write(tmp_path, "Board.ecad+", _ecad(footprints=fps))
        v.checkpoint("rename R1")

        result = branches.merge_branches(v, "nets", "main")
        assert result["ok"]
        assert result["conflict_count"] == 0

        branches.switch_branch(v, "main")
        doc = _doc_from_container((tmp_path / "Board.ecad+").read_bytes())
        net_ids = [n["id"] for n in doc["nets"]]
        assert "n3" in net_ids
        fp_by = {f["id"]: f for f in doc["footprints"]}
        assert fp_by["r1"]["ref"] == "R1A"
    finally:
        v.close()


def test_ecad_net_conflict(tmp_path):
    v = _open_seeded(tmp_path, _ecad(), filename="Board.ecad+")
    try:
        branches.create_branch(v, "a")
        branches.create_branch(v, "b")

        branches.switch_branch(v, "a")
        _write(tmp_path, "Board.ecad+", _ecad(nets=[
            {"id": "n1", "name": "GND_A"},
            {"id": "n2", "name": "VCC"},
        ]))
        v.checkpoint("a renames GND")

        branches.switch_branch(v, "b")
        _write(tmp_path, "Board.ecad+", _ecad(nets=[
            {"id": "n1", "name": "GND_B"},
            {"id": "n2", "name": "VCC"},
        ]))
        v.checkpoint("b renames GND")

        result = branches.merge_branches(v, "a", "b")
        assert result["ok"]
        assert result["conflict_count"] >= 1
        assert any(c.get("id") == "n1" for c in result["conflicts"])
    finally:
        v.close()


# ---------------------------------------------------------------------------
# binary whole-file
# ---------------------------------------------------------------------------

def test_binary_both_modified_conflict():
    base = b"AAA"
    src = b"BBB"
    dst = b"CCC"
    blob, cfl = branches.merge_blob(base, src, dst, path="items/x/thumbnail.png")
    assert blob == dst  # dst-favored
    assert len(cfl) == 1
    assert cfl[0]["kind"] == "binary"
    assert cfl[0]["reason"] == "both_modified"


def test_binary_one_side_modified():
    base = b"AAA"
    src = b"BBB"
    dst = b"AAA"
    blob, cfl = branches.merge_blob(base, src, dst, path="thumb.png")
    assert blob == src
    assert cfl == []


# ---------------------------------------------------------------------------
# branch-scoped AI-VC
# ---------------------------------------------------------------------------

def test_ai_vc_timeline_is_branch_scoped(tmp_path, monkeypatch):
    # The reset below replaces the process-wide store; put the old one back for later tests.
    monkeypatch.setattr(ai_vc, "_STORE", ai_vc._STORE)
    monkeypatch.setattr(ai_vc, "_STORE_ROOT", ai_vc._STORE_ROOT)
    v = _open_seeded(tmp_path, _part())
    try:
        branches.create_branch(v, "ai-work")
        branches.switch_branch(v, "ai-work")

        root_work = branches.bind_ai_vc_to_branch(v, "ai-work")
        store_work = ai_vc.reset_store_for_tests(root_work)
        ai_vc.stamp_authored("doc-1", "agent")
        ai_vc.set_session_context(session_id="s1", turn_id=1)
        r1 = store_work.checkpoint(
            "doc-1",
            _part(wall=4.0),
            turn_id=1,
            op_batch="edit",
            label="thicken",
            kind="tool",
        )
        assert r1["ok"]

        # switch to main — different AI-VC root, empty timeline
        branches.switch_branch(v, "main")
        root_main = branches.bind_ai_vc_to_branch(v, "main")
        assert root_main != root_work
        store_main = ai_vc.get_store(root_main)
        tl_main = store_main.timeline("doc-1")
        assert tl_main["ok"]
        assert tl_main["checkpoints"] == []

        # back to ai-work — checkpoint still there
        branches.switch_branch(v, "ai-work")
        root_work2 = branches.bind_ai_vc_to_branch(v, "ai-work")
        store_work2 = ai_vc.get_store(root_work2)
        tl_work = store_work2.timeline("doc-1")
        assert tl_work["ok"]
        assert len(tl_work["checkpoints"]) == 1
        assert tl_work["checkpoints"][0]["id"] == r1["id"]
    finally:
        v.close()


def test_rpc_registration():
    from services.plm.worker_rpc import PLM_BRANCH_METHODS
    from services.plm.worker_rpc import WORKER_METHODS

    for name in (
        "plm_branch_create",
        "plm_branch_list",
        "plm_branch_switch",
        "plm_branch_merge",
        "plm_branch_delete",
    ):
        assert name in PLM_BRANCH_METHODS
        assert name in WORKER_METHODS
        assert callable(WORKER_METHODS[name])


def test_rpc_create_list_merge_end_to_end(tmp_path):
    from services.plm.worker_rpc import PLM_BRANCH_METHODS

    _write(tmp_path, "Bracket.step+", _part())
    v = Vault.open(tmp_path)
    v.checkpoint("seed")
    v.close()

    path = str(tmp_path)
    emit = lambda *a, **k: None  # noqa: E731

    r = PLM_BRANCH_METHODS["plm_branch_create"](
        {"path": path, "name": "rpc-feat"}, emit)
    assert r["ok"], r

    listed = PLM_BRANCH_METHODS["plm_branch_list"]({"path": path}, emit)
    assert listed["ok"]
    assert any(b["name"] == "rpc-feat" for b in listed["branches"])

    # edit on rpc-feat
    sw = PLM_BRANCH_METHODS["plm_branch_switch"](
        {"path": path, "name": "rpc-feat"}, emit)
    assert sw["ok"]
    _write(tmp_path, "Bracket.step+", _part(wall=11.0))
    v = Vault.open(tmp_path)
    v.checkpoint("rpc edit")
    v.close()

    # merge back to main
    sw2 = PLM_BRANCH_METHODS["plm_branch_switch"](
        {"path": path, "name": "main"}, emit)
    assert sw2["ok"]
    merged = PLM_BRANCH_METHODS["plm_branch_merge"](
        {"path": path, "src": "rpc-feat", "dst": "main"}, emit)
    assert merged["ok"], merged
    assert merged["conflict_count"] == 0


# ---------------------------------------------------------------------------
# switching keeps work and follows every tracked file
# ---------------------------------------------------------------------------

def _wall(path) -> float:
    return _doc_from_container(path.read_bytes())["features"][0]["params"]["wall"]


def test_switch_saves_unsaved_work_where_it_was_done(tmp_path):
    v = _open_seeded(tmp_path, _part(wall=3.0))
    try:
        branches.create_branch(v, "thicker")
        _write(tmp_path, "Bracket.step+", _part(wall=4.0))   # never saved as a version
        assert branches.switch_branch(v, "thicker")["saved"] is True
        assert _wall(tmp_path / "Bracket.step+") == 3.0
        back = branches.switch_branch(v, "main")
        assert back["saved"] is False
        assert _wall(tmp_path / "Bracket.step+") == 4.0
        assert v.status()["dirty"] == []
    finally:
        v.close()


def test_switch_follows_documents_and_new_files(tmp_path):
    notes = tmp_path / "docs" / "notes.md"
    notes.parent.mkdir()
    notes.write_text("one")
    (tmp_path / "scratch.txt").write_text("nobody tracks this")
    v = _open_seeded(tmp_path, _part())
    try:
        v.add_item("docs/notes.md")
        branches.branch_create(tmp_path, "alt", switch=True)
        notes.write_text("two")
        (tmp_path / "parts").mkdir()
        _write(tmp_path / "parts", "Pin.step+", {**_part(name="Pin"), "id": "uuid-pin"})
        branches.switch_branch(v, "main")
        assert notes.read_text() == "one"
        assert not (tmp_path / "parts").exists()
        assert (tmp_path / "scratch.txt").exists()
        branches.switch_branch(v, "alt")
        assert notes.read_text() == "two"
        assert (tmp_path / "parts" / "Pin.step+").is_file()
        assert v.status()["dirty"] == []
    finally:
        v.close()


def test_new_branch_takes_unsaved_work_along(tmp_path):
    v = _open_seeded(tmp_path, _part(wall=3.0))
    try:
        head = v._bind.head_commit()
        _write(tmp_path, "Bracket.step+", _part(wall=4.0))
        made = branches.branch_create(tmp_path, "Lighter arm", switch=True)
        assert (made["name"], made["active"]) == ("Lighter-arm", "Lighter-arm")
        assert v._bind.head_commit() == head
        assert _wall(tmp_path / "Bracket.step+") == 4.0
        # From an older version, the work stays behind, saved.
        v.checkpoint("thicker")
        _write(tmp_path, "Bracket.step+", _part(wall=5.0))
        assert branches.branch_create(tmp_path, "from-old", head, switch=True)["saved"] is True
        assert _wall(tmp_path / "Bracket.step+") == 3.0
    finally:
        v.close()


def test_failed_switch_changes_nothing(tmp_path, monkeypatch):
    v = _open_seeded(tmp_path, _part(wall=3.0))
    try:
        _write(tmp_path, "Other.step+", {**_part(wall=1.0), "id": "uuid-2"})
        v.checkpoint("two parts")
        branches.branch_create(tmp_path, "alt", switch=True)
        _write(tmp_path, "Bracket.step+", _part(wall=8.0))
        _write(tmp_path, "Other.step+", {**_part(wall=8.0), "id": "uuid-2"})
        v.checkpoint("both thicker")
        real, calls = snapshot.reassemble_container, []

        def second_fails(item):
            calls.append(item)
            if len(calls) == 2:
                raise PermissionError(13, "in use", str(tmp_path / "Other.step+"))
            return real(item)

        monkeypatch.setattr(snapshot, "reassemble_container", second_fails)
        with pytest.raises(VaultError) as ei:
            branches.switch_branch(v, "main")
        assert ei.value.reason == "write_failed"
        assert "Other.step+" in ei.value.hint
        assert branches.active_branch(v) == "alt"
        assert _wall(tmp_path / "Bracket.step+") == _wall(tmp_path / "Other.step+") == 8.0
    finally:
        v.close()


# ---------------------------------------------------------------------------
# merging whole projects
# ---------------------------------------------------------------------------

def _item(v, path):
    return next(it for it in v.manifest()["items"] if it["path"] == path)


def test_merge_brings_new_files_and_keeps_both_when_names_clash(tmp_path):
    v = _open_seeded(tmp_path, _part())
    try:
        branches.branch_create(tmp_path, "alt", switch=True)
        _write(tmp_path, "Pin.step+", {**_part(wall=1.0), "id": "pin-alt"})
        _write(tmp_path, "Cap.step+", {**_part(wall=2.0), "id": "cap"})
        v.checkpoint("pin and cap")
        branches.switch_branch(v, "main")
        _write(tmp_path, "Pin.step+", {**_part(wall=9.0), "id": "pin-main"})
        v.checkpoint("another pin")
        out = branches.merge_branches(v, "alt")
        assert out["conflict_count"] == 0
        assert _wall(tmp_path / "Pin.step+") == 9.0
        assert _wall(tmp_path / "Pin (alt).step+") == 1.0
        assert _wall(tmp_path / "Cap.step+") == 2.0
        numbers = [it["part_number"] for it in v.manifest()["items"]]
        assert len(numbers) == len(set(numbers)) == 4
        assert v.status()["dirty"] == []
        assert sorted(c["path"] for c in v.entry_detail(out["commit"])["changes"]) == [
            "Cap.step+", "Pin (alt).step+"]
    finally:
        v.close()


def test_merge_ignores_pictures_and_save_times(tmp_path):
    """Each save redraws the picture; that alone must not read as a clash."""
    def part(wall, r, stamp):
        doc = _part(features=[{"id": "f1", "op": "box", "params": {"wall": wall}},
                              {"id": "f2", "op": "fillet", "params": {"r": r}}])
        (tmp_path / "Bracket.step+").write_bytes(_container(
            doc, extras={"meta.json": json.dumps({"modified": stamp}).encode()}))

    part(1, 1, "a")
    v = Vault.open(tmp_path)
    try:
        v.checkpoint("seed")
        branches.branch_create(tmp_path, "alt", switch=True)
        part(2, 1, "b")
        branches.switch_branch(v, "main")
        part(1, 3, "c")
        out = branches.merge_branches(v, "alt")
        assert (out["conflicts"], out["saved"]) == ([], True)
        features = _doc_from_container((tmp_path / "Bracket.step+").read_bytes())["features"]
        assert features[0]["params"]["wall"] == 2 and features[1]["params"]["r"] == 3
    finally:
        v.close()


@pytest.mark.parametrize("side,wall", [("src", 5.0), ("dst", 8.0)])
def test_choosing_a_side_settles_a_conflict(tmp_path, side, wall):
    v = _open_seeded(tmp_path, _part(wall=3.0))
    try:
        branches.branch_create(tmp_path, "alt", switch=True)
        _write(tmp_path, "Bracket.step+", _part(wall=5.0))
        v.checkpoint("five")
        branches.switch_branch(v, "main")
        _write(tmp_path, "Bracket.step+", _part(wall=8.0))
        head = v.checkpoint("eight")["commit"]

        seen = branches.merge_branches(v, "alt", preview=True)
        assert v._bind.head_commit() == head
        assert [(c["path"], c["parts"], c["choice"]) for c in seen["conflict_items"]] == [
            ("Bracket.step+", ["f1"], "")]
        iid = seen["conflict_items"][0]["item_id"]
        out = branches.merge_branches(v, "alt", choices={iid: side})
        assert out["conflicts"] == []
        assert _wall(tmp_path / "Bracket.step+") == wall
        assert "conflict" not in v.entry_detail(out["commit"])["message"]
        assert branches.merge_branches(v, "alt")["already_up_to_date"] is True
    finally:
        v.close()


def test_merge_never_changes_a_released_design_silently(tmp_path):
    v = _open_seeded(tmp_path, _part(wall=3.0))
    try:
        iid = _item(v, "Bracket.step+")["item_id"]
        branches.branch_create(tmp_path, "alt", switch=True)
        _write(tmp_path, "Bracket.step+", _part(wall=5.0))
        v.checkpoint("five")
        branches.switch_branch(v, "main")
        v.release(iid, "frozen")
        seen = branches.merge_branches(v, "alt", preview=True)
        assert [c["reason"] for c in seen["conflict_items"]] == ["released"]
        branches.merge_branches(v, "alt", choices={iid: "src"})
        item = _item(v, "Bracket.step+")
        assert (item["lifecycle"], item["rev"]) == ("In work", "A")
        assert _wall(tmp_path / "Bracket.step+") == 5.0
    finally:
        v.close()


def test_merge_combines_planning(tmp_path):
    v = _open_seeded(tmp_path, _part())
    try:
        v.plan("create", "task", data={"title": "shared"})
        branches.branch_create(tmp_path, "alt", switch=True)
        v.plan("create", "task", data={"title": "from alt"})
        branches.switch_branch(v, "main")
        v.plan("create", "task", data={"title": "from main"})
        assert branches.merge_branches(v, "alt")["conflicts"] == []
        titles = {t["title"] for t in v.plan("list", "task")["items"]}
        assert titles == {"shared", "from alt", "from main"}
    finally:
        v.close()


def test_delete_only_what_lives_on_elsewhere(tmp_path):
    v = _open_seeded(tmp_path, _part(wall=3.0))
    try:
        branches.branch_create(tmp_path, "alt", switch=True)
        for name in ("alt", "main"):   # the one in use, and the main line
            with pytest.raises(VaultError) as ei:
                branches.delete_branch(v, name)
            assert ei.value.reason == "invalid_mode"
        _write(tmp_path, "Bracket.step+", _part(wall=5.0))
        v.checkpoint("five")
        branches.switch_branch(v, "main")
        with pytest.raises(VaultError) as ei:
            branches.delete_branch(v, "alt")
        assert ei.value.reason == "not_merged"
        branches.merge_branches(v, "alt")
        assert branches.delete_branch(v, "alt")["ok"]
        assert [b["name"] for b in branches.list_branches(v)["branches"]] == ["main"]
        with pytest.raises(VaultError):
            branches.delete_branch(v, "alt")
    finally:
        v.close()


def test_sync_refuses_to_publish_a_branch(tmp_path):
    from services.plm import remote

    project, shared = tmp_path / "project", tmp_path / "shared"
    project.mkdir()
    shared.mkdir()
    v = _open_seeded(project, _part())
    try:
        assert remote.seed_remote(project, shared)["ok"]
        added = remote.add_remote(project, "team", shared)
        assert added["ok"], added
        branches.branch_create(project, "alt", switch=True)
        refused = remote.sync(project, "team")
        assert (refused["ok"], refused["reason"]) == (False, "on_branch")
        branches.switch_branch(v, "main")
        assert remote.sync(project, "team")["ok"]
    finally:
        v.close()


def test_version_diff_names_what_was_added_changed_and_deleted(tmp_path):
    from services.plm.worker_rpc import WORKER_METHODS

    v = _open_seeded(tmp_path, _part(wall=3.0))
    try:
        seed = v._bind.head_commit()
        branches.branch_create(tmp_path, "alt", switch=True)
        _write(tmp_path, "Bracket.step+", _part(wall=5.0))
        _write(tmp_path, "Pin.step+", {**_part(), "id": "pin"})
        new = v.checkpoint("pin")["commit"]
        branches.switch_branch(v, "main")

        def diff(**p):
            r = WORKER_METHODS["plm_version_diff"]({"path": str(tmp_path), **p}, lambda *_: None)
            assert r["ok"], r
            return [(c["path"], c["change"]) for c in r["changes"]]

        assert diff(to=new) == [("Bracket.step+", "M"), ("Pin.step+", "A")]
        assert diff(**{"from": new, "to": seed}) == [("Bracket.step+", "M"), ("Pin.step+", "D")]
        assert diff(**{"from": seed, "to": seed}) == []
    finally:
        v.close()


def test_version_names_are_whatever_a_person_types(tmp_path):
    from services.plm import versions

    v = _open_seeded(tmp_path, _part())
    try:
        names = ["Demo for the fair", "1.0", "50% lighter?", ".hidden", "Größe ~2"]
        for name in names:
            assert v.tag_version(name=name)["name"] == name
        assert {row["name"] for row in versions.list_versions(v)} == set(names)
        with pytest.raises(VaultError):
            v.tag_version(name="Demo for the fair")
    finally:
        v.close()


def test_both_sides_can_add_to_the_same_design():
    def doc(*added):
        return {"id": "doc-1", "features": [{"id": "f1", "type": "box", "params": {}}, *added]}

    base = doc()
    src = {**doc({"id": "f2", "type": "sketch", "params": {}},
                 {"id": "f3", "type": "extrude", "refs": {"sketch": "f2"}}), "id": "doc-7"}
    dst = doc({"id": "f2", "type": "cylinder", "params": {"radius": 4}})
    merged, conflicts = branches.merge_document(base, src, dst)
    assert conflicts == []
    assert [(f["id"], f["type"]) for f in merged["features"]] == [
        ("f1", "box"), ("f2", "cylinder"), ("f4", "sketch"), ("f3", "extrude")]
    assert merged["features"][3]["refs"] == {"sketch": "f4"}
    assert merged["id"] == "doc-1" and src["features"][1]["id"] == "f2"

    # An id inside a longer string could mean anything: leave it alone and ask.
    src["features"][2]["refs"] = {"edge": "f2#3"}
    merged, conflicts = branches.merge_document(base, src, dst)
    assert [c["id"] for c in conflicts] == ["f2"]
    assert merged["features"][1]["type"] == "cylinder"

    # The same addition on both sides is one addition.
    merged, conflicts = branches.merge_document(base, dst, {**dst, "id": "doc-9"})
    assert conflicts == [] and len(merged["features"]) == 2

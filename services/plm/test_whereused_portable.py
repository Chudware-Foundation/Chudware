"""Where-used reads an assembly's references the way any OS wrote them (doc_ops.md §45)."""

from __future__ import annotations

from services.plm import whereused


def _manifest():
    return {"items": [
        {"item_id": "asm", "kind": "assembly", "path": "asm/top.step+"},
        {"item_id": "bolt", "kind": "part", "path": "parts/bolt.step+"},
        {"item_id": "other-bolt", "kind": "part", "path": "spares/bolt.step+"},
        {"item_id": "plate", "kind": "part", "path": "parts/Plate.step+"},
    ]}


def _uses(path: str, project_path: str = "") -> dict:
    source = {"path": path}
    if project_path:
        source["project_path"] = project_path
    return {"components": [{"id": "k1", "source": source}]}


def _consumers(doc: dict) -> dict:
    index = whereused.build_index(_manifest(), {"asm": doc})
    return {item: [c["item_id"] for c in rows] for item, rows in index.items() if rows}


def test_a_relative_reference_resolves_against_the_assembly_folder():
    # Two items share the stem "bolt": the folder decides, not the first stem match.
    assert _consumers(_uses("../spares/bolt.step+")) == {"other-bolt": ["asm"]}


def test_a_windows_reference_resolves_the_same():
    assert _consumers(_uses("..\\spares\\bolt.step+")) == {"other-bolt": ["asm"]}


def test_letter_case_differences_still_match():
    assert _consumers(_uses("../parts/plate.step+")) == {"plate": ["asm"]}


def test_project_path_wins():
    assert _consumers(_uses("../moved/bolt.step+", "spares/bolt.step+")) == {"other-bolt": ["asm"]}


def test_another_computers_absolute_path_matches_its_tail():
    assert _consumers(_uses("C:\\Users\\Someone\\proj\\spares\\bolt.step+")) == {
        "other-bolt": ["asm"]}
    assert _consumers(_uses("/home/someone/proj/parts/bolt.step+")) == {"bolt": ["asm"]}


def test_release_pins_follow_the_assembly_folder():
    from services.plm import release

    m = _manifest()
    m["items"][1]["revs"] = []
    m["items"][2]["revs"] = []
    pins = release.component_pins(m, _uses("..\\spares\\bolt.step+"), "asm/top.step+")
    assert [p["item_id"] for p in pins] == ["other-bolt"]

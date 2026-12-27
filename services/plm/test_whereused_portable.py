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


def test_exact_paths_win_but_ambiguous_case_matches_fall_through():
    m = _manifest()
    m["items"].extend([
        {"item_id": "upper", "kind": "part", "path": "parts/PLATE.step+"},
        {"item_id": "copy", "kind": "part", "path": "parts/Plate.step+"},
    ])
    # A project path that matches only after lowering must be unique. Otherwise
    # the assembly-relative reference decides. Duplicate exact paths use the first.
    doc = {"components": [
        {"source": {"project_path": "parts/plate.step+", "path": "../spares/bolt.step+"}},
        {"source": {"project_path": "parts/PLATE.step+"}},
        {"source": {"project_path": "parts/Plate.step+"}},
    ]}
    index = whereused.build_index(m, {"asm": doc})
    assert {tid for tid, rows in index.items() if rows} == {"other-bolt", "upper", "plate"}


def test_uuid_precedes_absolute_tail_and_longest_tail_wins():
    m = _manifest()
    m["items"].append({"item_id": "nested", "kind": "part", "path": "old/spares/bolt.step+"})
    ref = r"D:\proj\old\SPARES\bolt.step+"
    doc = {"source_doc": {"doc_id": ref}}
    assert whereused.build_index(m, {"asm": doc})["nested"]
    m["items"][1]["doc_uuid"] = m["items"][2]["doc_uuid"] = ref
    assert whereused.build_index(m, {"asm": doc})["bolt"]


def test_deep_absolute_tail_uses_lowercase_lengths_and_manifest_order():
    m = _manifest()
    # Lowercasing the dotted capital I adds a combining character.
    m["items"].extend([
        {"item_id": "first", "kind": "part", "path": "İ/parts/bolt.step+"},
        {"item_id": "second", "kind": "part", "path": "İ/PARTS/BOLT.step+"},
    ])
    doc = _uses("/a" * 10_000 + "/İ/PARTS/BOLT.step+")
    index = whereused.build_index(m, {"asm": doc})
    assert {tid for tid, rows in index.items() if rows} == {"first"}


def test_bare_name_and_stripped_stem_compete_in_manifest_order():
    m = _manifest()
    m["items"][2]["path"] = "spares/bolt.rev.ecad+"
    doc = {"part": "bolt.rev"}
    assert whereused.build_index(m, {"asm": doc})["bolt"]
    m["items"].reverse()
    assert whereused.build_index(m, {"asm": doc})["other-bolt"]


def test_release_pins_follow_the_assembly_folder():
    from services.plm import release

    m = _manifest()
    m["items"][1]["revs"] = []
    m["items"][2]["revs"] = []
    pins = release.component_pins(m, _uses("..\\spares\\bolt.step+"), "asm/top.step+")
    assert [p["item_id"] for p in pins] == ["other-bolt"]


def test_release_pins_stop_after_the_last_requested_id():
    from services.plm import release

    class UnusedItem(dict):
        def __getitem__(self, key):
            raise AssertionError("read past the requested manifest prefix")

    m = _manifest()
    m["items"][-1] = UnusedItem(m["items"][-1])
    m["items"].insert(1, dict(m["items"][1], path="old/bolt.step+", rev="A"))
    doc = {"components": [{"source": "spares/bolt.step+"}, {"source": "parts/bolt.step+"}]}
    pins = release.component_pins(m, doc)
    assert [(p["item_id"], p["rev"]) for p in pins] == [("other-bolt", None), ("bolt", "A")]


def test_repeated_references_keep_counts_and_pin_order():
    from services.plm import release

    m = _manifest()
    m["items"][2].update(rev="B", part_number="P2")
    doc = {"components": [
        {"source": "../spares/bolt.step+"},
        {"source": "../parts/bolt.step+"},
        {"source": "missing.step+"},
        {"source": r"C:\project\spares\bolt.step+"},
    ]}
    index = whereused.build_index(m, {"asm": doc})
    assert [row["count"] for row in index["other-bolt"]] == [2]
    assert [row["count"] for row in index["bolt"]] == [1]
    assert release.component_pins(m, doc, "asm/top.step+") == [
        {"item_id": "other-bolt", "rev": "B", "qty": 2,
         "part_number": "P2", "path": "spares/bolt.step+"},
        {"item_id": "bolt", "rev": None, "qty": 1,
         "part_number": None, "path": "parts/bolt.step+"},
    ]

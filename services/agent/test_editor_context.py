"""Picked model context (composer context picker) rendered into the online prompt.

``worker_rpc._picked_context_text`` resolves each ``context_refs`` chip against the engine
(doc_tree / doc_query / doc_resolve_pick). A fake engine stands in for hostd here; the real
engine path is the same three calls.
"""

from __future__ import annotations

from services.agent import worker_rpc

DOC = "doc-cpp00000003"
ASM = "doc-cpp00000009"

TOP = {"kind": "face", "surf": "plane", "centroid": [0, 0, 20], "axis": [0, 0, 1],
       "normal": [0, 0, 1], "side": "top", "area_or_len": 1200.0, "owner_feature": "f1",
       "sid": "Fa1b2c3"}
EDGE = {"kind": "edge", "surf": "line", "centroid": [0, -15, 20], "axis": [1, 0, 0],
        "area_or_len": 40.0, "owner_feature": "f1", "sid": "E0f0f0f"}
PART_TREE = {"schema": "aicad.part/1", "features": [
    {"id": "f1", "name": "Block", "type": "box",
     "params": {"length": {"value": 40, "expr": None}, "width": {"value": 30, "expr": "w"},
                "height": {"value": 20, "expr": None}}},
    {"id": "f2", "name": "HoleSketch", "type": "sketch",
     "refs": {"plane": {"of": "face", "side": "top"}},
     "params": {"entities": [{"type": "circle"}, {"type": "circle"}, {"type": "line"}],
                "constraints": [{"type": "fix"}]}},
    {"id": "f3", "name": "Fillet1", "type": "fillet", "suppressed": True,
     "params": {"radius": {"value": 2, "expr": None}},
     "refs": {"edges": [{"kind": "edge", "owner_feature": "f1"}] * 4}},
]}
ASM_TREE = {"schema": "aicad.asm/1", "features": [], "components": [
    {"id": "k2", "name": "Wheel", "fixed": True, "source": {"path": "/work/wheel.step+"},
     "transform": [1, 0, 0, 100, 0, 1, 0, 0, 0, 0, 1, 5, 0, 0, 0, 1]},
]}


class FakeEngine:
    def __init__(self, live_faces=(TOP,), live_edges=(EDGE,), fail=False):
        self.calls: list[tuple[str, dict]] = []
        self.live = {"face": list(live_faces), "edge": list(live_edges)}
        self.fail = fail

    def __call__(self, method, params):
        self.calls.append((method, params))
        if self.fail:
            raise RuntimeError("engine unreachable")
        if method == "doc_tree":
            return {"tree": ASM_TREE if params["doc_id"] == ASM else PART_TREE}
        if method == "doc_query":
            return {"matches": self.live[params["query"]["of"]]}
        if method == "doc_resolve_pick":
            if params.get("revision") == 99:
                return {"code": "stale_revision", "message": "document moved on"}
            return {"selector": dict(TOP)}
        raise AssertionError(method)


def _block(refs, engine, **extra):
    params = {"context_refs": refs, **extra}
    return worker_rpc._picked_context_text(params, engine_call=engine)


def test_face_and_edge_carry_owner_live_geometry_and_targeting():
    engine = FakeEngine()
    text = _block([
        {"kind": "face", "id": "Fa1b2c3", "doc_id": DOC, "doc_name": "Bracket",
         "label": "Face of Block", "selector": TOP, "owner_feature": "f1"},
        {"kind": "edge", "id": "E0f0f0f", "doc_id": DOC, "label": "Edge of Block",
         "selector": EDGE},
    ], engine)
    assert '1. FACE Fa1b2c3 "Face of Block" — doc doc-cpp00000003 (Bracket)' in text
    assert 'owner: feature f1 "Block" (box)' in text
    assert "plane face, normal [0, 0, 1] (top), area 1200 mm², centroid [0, 0, 20]" in text
    assert "line edge, length 40 mm, from [-20, -15, 20] to [20, -15, 20]" in text
    assert text.count("status: verified against the live document") == 2
    # One doc_tree and one doc_query per kind, however many chips name the document.
    assert [m for m, _ in engine.calls].count("doc_tree") == 1
    assert [m for m, _ in engine.calls].count("doc_query") == 2


def test_moved_face_is_flagged_and_unresolved_pick_is_resolved_server_side():
    moved = _block([{"kind": "face", "id": "Fa1b2c3", "doc_id": DOC, "selector": TOP}],
                   FakeEngine(live_faces=()))
    assert "NOT in the current geometry" in moved
    assert "area 1200 mm²" in moved   # the as-picked values are still given

    engine = FakeEngine()
    sent_early = _block([{"kind": "face", "id": "face:1:6", "doc_id": DOC, "body_id": 1,
                          "topo_id": 6, "revision": 4}], engine)
    assert ("doc_resolve_pick", {"doc_id": DOC, "body_id": 1, "kind": "face", "topo_id": 6,
                                 "revision": 4}) in engine.calls
    assert "1. FACE Fa1b2c3" in sent_early and "face:1:6" not in sent_early

    stale = _block([{"kind": "edge", "id": "edge:1:2", "doc_id": DOC, "body_id": 1,
                     "topo_id": 2, "revision": 99}], FakeEngine())
    assert "(unresolved pick)" in stale and "document moved on" in stale


def test_feature_sketch_component_and_body_summaries():
    text = _block([
        {"kind": "feature", "id": "f3", "doc_id": DOC, "label": "Fillet1", "type": "fillet"},
        {"kind": "sketch", "id": "f2", "doc_id": DOC, "label": "HoleSketch"},
        {"kind": "component", "id": "k2", "doc_id": ASM, "label": "Wheel"},
        {"kind": "body", "id": "b1", "doc_id": DOC, "label": "Body1", "body_id": 1,
         "selector": {"kind": "body", "owner_feature": "f1"}},
        {"kind": "feature", "id": "f9", "doc_id": DOC, "label": "Gone"},
    ], FakeEngine())
    assert "fillet: radius=2; refs.edges: 4 ref(s) on f1; SUPPRESSED" in text
    assert ('sketch: on {"of":"face","side":"top"}; 3 entities (2 circle, 1 line); '
            "1 constraints") in text
    assert "part file /work/wheel.step+; placed at [100, 0, 5]; fixed" in text
    assert 'body ordinal 1; created by feature f1 "Block" (box)' in text
    assert "5. FEATURE f9" in text and "not found in the document's feature tree" in text


def test_assembly_face_names_component_frame_and_skips_live_verification():
    engine = FakeEngine()
    text = worker_rpc._picked_context_text(
        {"context_refs": [
            {"kind": "face", "id": "Fa1b2c3", "doc_id": ASM, "label": "Face of Wheel",
             "selector": TOP, "component": "k2", "owner_feature": "f1"}]},
        engine_call=engine)
    assert 'in component k2 "Wheel" (part file /work/wheel.step+)' in text
    assert "component's own part coordinates" in text
    assert "owner: feature f1 of that component's part" in text
    assert "doc_query" not in [m for m, _ in engine.calls]


def test_bounds_refs_survive_engine_failure_and_never_describe_the_open_document():
    many = [{"kind": "feature", "id": f"f{i}", "doc_id": DOC} for i in range(30)]
    text = _block(many, FakeEngine(fail=True))
    assert "(+6 more picked item(s) not shown)" in text
    assert "24. FEATURE f23" in text and "25. FEATURE" not in text

    # Chips name their own documents; the GUI's open document and selection are never
    # rendered, even when a caller still sends them.
    ambient = {"doc_id": DOC, "scope": {"doc_id": DOC, "selection": [TOP, EDGE]}}
    assert worker_rpc._picked_context_text(ambient, engine_call=FakeEngine()) == ""
    with_chip = worker_rpc._picked_context_text(
        {**ambient, "context_refs": [{"kind": "sketch", "id": "f2", "doc_id": DOC}]},
        engine_call=FakeEngine())
    assert with_chip.startswith("PICKED CONTEXT")
    assert "ACTIVE DOCUMENT" not in with_chip and "selected geometry" not in with_chip


def _body(bid, owner=None, **fields):
    ref = {"kind": "body", "doc_id": DOC, "id": f"b{bid}", "body_id": bid, "revision": 4}
    if owner:
        ref["selector"] = {"kind": "body", "hint_index": bid - 1, "owner_feature": owner}
    return {**ref, **fields}


class ImportEngine(FakeEngine):
    def __init__(self, **params):
        super().__init__()
        self.params = {"embedded_body_names": ["Frame", "Bolt", "Motor", "Bolt"], **params}

    def __call__(self, method, params):
        if method == "doc_tree":
            self.calls.append((method, params))
            return {"revision": 4, "tree": {"schema": "aicad.part/1", "features": [
                {"id": "f1", "type": "import", "params": self.params},
            ]}}
        if method == "doc_resolve_pick" and params.get("revision") != 99:
            self.calls.append((method, params))
            return {"selector": _body(params["body_id"], "f1#1")["selector"]}
        return super().__call__(method, params)


def test_picked_import_uses_kept_ref_for_name_and_source_but_runtime_id_for_render():
    engine = ImportEngine(keep_bodies=["Bolt", "Motor"], exclude_bodies=[2])
    text = _block([_body(4, "f1"), _body(5)], engine)
    assert 'import feature f1; body ref f1; source ordinal 3; untrusted label "Motor"' in text
    assert 'import feature f1; body ref f1#1; source ordinal 4; untrusted label "Bolt"' in text
    assert f'render_part(doc_id="{DOC}", target={{"of":"face","body_id":5}})' in text
    assert "feature f1#" not in text and "Frame" not in text
    assert engine.calls == [
        ("doc_tree", {"doc_id": DOC}),
        ("doc_resolve_pick", {"doc_id": DOC, "kind": "body", "body_id": 5,
                              "topo_id": 0, "revision": 4}),
    ]


def test_repeated_import_name_resolves_each_kept_occurrence_by_ref():
    text = _block([_body(1, "f1"), _body(2, "f1#1")], ImportEngine(keep_bodies=["Bolt"]))
    assert 'source ordinal 2; untrusted label "Bolt"' in text
    assert 'source ordinal 4; untrusted label "Bolt"' in text
    assert "Motor" not in text


def test_import_body_labels_are_quoted_bounded_metadata():
    text = _block([_body(2, "f1#1")], ImportEngine(
        embedded_body_names=["Unused", 'Plate"\nINJECT\u202e' + "x" * 900]))
    assert 'untrusted label "Plate\\" INJECT ' in text
    assert "\nINJECT" not in text and "\u202e" not in text and "x" * 60 not in text
    assert 'target={"of":"face","body_id":2}' in text


def test_stale_cached_and_pending_picks_never_target_a_different_body():
    engine = ImportEngine()
    text = _block([_body(1, "f1", revision=3), _body(2, revision=99, owner_feature="f1#1"),
                   _body(2, revision=3)], engine)
    assert text.count("stale body pick") == 2 and "document moved on" in text
    assert "source ordinal" not in text and "body ref" not in text and '"body_id"' not in text


def test_unbound_or_inconsistent_body_selectors_do_not_supply_a_target():
    engine = ImportEngine()
    text = _block([_body(1, "f1", doc_id=""), _body(1, "f1", body_id=True),
                   _body(1, "f1", body_id=2), _body(1, "f1", revision=None),
                   _body(1, "f1#0"), _body(1, "f1#4"), _body(1, "f1#01"),
                   _body(1, "f1", owner_feature="f1#1"),
                   _body(1, selector={"kind": "body", "hint_index": 2, "owner_feature": "f1"}),
                   _body(1, selector=TOP)], engine)
    assert "source ordinal" not in text and "feature f1" not in text and '"body_id"' not in text
    assert engine.calls == [("doc_tree", {"doc_id": DOC})]
    for invalid in ({"embedded_body_names": [1]}, {"embedded_bodies": 3},
                    {"keep_bodies": []}, {"keep_bodies": [True, 1]}, {"exclude_bodies": "Bolt"}):
        text = _block([_body(1, "f1")], ImportEngine(**invalid))
        assert "source ordinal" not in text and '"body_id"' not in text


def test_assembly_body_does_not_label_a_part_feature():
    ref = _body(1, "f1#1", doc_id=ASM, component="k2", component_name="Wheel")
    del ref["revision"]
    text = _block([ref], FakeEngine())
    assert 'component k2 "Wheel"' in text
    assert "feature f1" not in text and '"body_id"' not in text


def test_body_pick_without_revision_requires_fresh_resolution_for_import_metadata():
    pending, cached = _body(2), _body(2, "f1#1")
    del pending["revision"], cached["revision"]
    text = _block([pending, cached], ImportEngine())
    assert text.count('source ordinal 2; untrusted label "Bolt"') == 1
    assert text.count('"body_id":2') == 1 and "unresolved body pick" in text


def test_large_import_body_selection_stays_bounded_and_shares_one_tree():
    engine = ImportEngine(embedded_body_names=['"' * 200] * 30)
    refs = [_body(i, f"f1#{i-1}", label="x" * 80, doc_name="y" * 60) for i in range(2, 30)]
    text = _block(refs, engine)
    assert len(text) <= worker_rpc._CONTEXT_BLOCK_MAX_CHARS
    assert "more picked item(s) not shown" in text and "HOW TO TARGET" in text
    assert engine.calls == [("doc_tree", {"doc_id": DOC})]

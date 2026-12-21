"""new_part must never breed duplicate documents.

Live run ~/.local/share/Chudware/cache/runs/run-138660919763973 called, in order,
import_part("Projects/Testing/mudbucket.step+") -> describe_part -> new_part("mudbucket")
-> add_features -> new_part("mudbucket") AGAIN -> add_features, and left THREE documents
in the user's tab strip: mudbucket, mudbucket and mudbucket2. The cause was that new_part
resumed an open part only when EXACTLY ONE open doc carried the name; the moment a
duplicate existed, the next call fell through to doc_new, whose uniquifier minted yet
another document. Duplicates therefore bred.

These pin the resolution rule against a fake doc_list: any number of name matches RESUMES
the best one, a lone file-stem match RESUMES too, a bumped VERSION name is a new document
that names the open earlier version, ambiguous stems are never guessed, and fresh=True is
the only way to force a second document of a taken name. new_assembly answers to the same
contract.

Run:  python3 -m pytest services/mcp/test_new_part_dedup.py -q -p no:randomly
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest

_REPO_ROOT = str(Path(__file__).resolve().parents[2])
if _REPO_ROOT not in sys.path:
    sys.path.insert(0, _REPO_ROOT)

from services.mcp import cad_common as C  # noqa: E402


class _FakeEngine:
    """Minimal core-RPC stand-in driven by a fixed doc_list; records doc_new MINTS.

    `doc_new` MIRRORS the engine's resume contract (core/doc/session.cpp
    resume_open_doc / doc_new): given `resume_if_open` it returns the most-built
    same-name, same-kind document marked `reused`, carrying `feature_count` and any
    `duplicate_doc_ids`; otherwise it mints a uniquified one.

    new_part no longer makes that decision in Python. It used to do an unlocked
    doc_list-then-doc_new pair, which cannot be race-free against the ONE shared
    chudware-hostd every process attaches to — concurrent same-name callers each passed
    the "not found" check and each minted (the live 3x-duplicate-tab bug). The choice
    moved into the engine, under a lock spanning both halves.

    So these tests cover new_part's REPLY plumbing on top of that contract; the RANKING
    is the engine's and is pinned in core/tests/test_document.cpp
    ("doc_new(resume_if_open) resumes the MOST BUILT of several same-name docs").
    `new_calls` records only real MINTS, so "must not mint" stays assertable even though
    doc_new is now always the call that is made.
    """

    def __init__(self, docs):
        self.docs = list(docs)
        self.new_calls: list = []

    def call(self, method, params=None):
        p = params or {}
        if method == "doc_list":
            return {"docs": [dict(e) for e in self.docs]}
        if method == "doc_new":
            want = p.get("name") or "part"
            kind = p.get("kind") or "part"
            hits = [e for e in self.docs
                    if e.get("name") == want and (e.get("kind") or "part") == kind]
            if p.get("resume_if_open"):
                if hits:
                    best = max(hits, key=lambda e: (e.get("feature_count") or 0,
                                                    e.get("revision") or 0))
                    resp = {"doc_id": best["doc_id"], "name": want,
                            "revision": best.get("revision", 0), "reused": True,
                            "feature_count": best.get("feature_count", 0)}
                    others = [e["doc_id"] for e in hits if e["doc_id"] != best["doc_id"]]
                    if others:
                        resp["duplicate_doc_ids"] = others
                    return resp
            self.new_calls.append(want)
            actual = want + "2" if hits else want
            self.docs.append({
                "doc_id": "doc-cppMINTED", "name": actual, "kind": kind,
                "revision": 0, "feature_count": 0,
            })
            return {"doc_id": "doc-cppMINTED", "name": actual, "revision": 0}
        if method == "doc_save":
            return {}
        return {}


_TOOL_CACHE: dict = {}


def _tool(name):
    """Grab the raw tool function registered on the FastMCP server (bypasses transport)."""
    if name not in _TOOL_CACHE:
        from services.agent.agent_turn import _bind_tool
        _TOOL_CACHE[name] = _bind_tool(name)
    return _TOOL_CACHE[name]


@pytest.fixture()
def engine(monkeypatch):
    """Install a fake engine over a caller-supplied doc list."""
    def _install(docs):
        fake = _FakeEngine(docs)
        monkeypatch.setattr(C.cb, "call", fake.call)
        return fake

    monkeypatch.delenv("CHUDWARE_PROJECT_SAVE_DIR", raising=False)
    monkeypatch.setitem(C._CUR, "doc_id", None)
    yield _install


def _new_part(**kw):
    return json.loads(_tool("new_part")(**kw))


def _add_features(ops):
    return json.loads(_tool("add_features")(ops=ops))


def test_two_docs_of_the_same_name_resume_the_built_one(engine):
    """run-138660919763973: two open "mudbucket" docs, and new_part("mudbucket") minted a
    THIRD called mudbucket2. Any number of name matches must resume, never mint, and the
    doc picked must be the most-built one (highest feature_count).

    The resume/mint choice is the ENGINE's now (see _FakeEngine), so what this pins is
    that new_part asks for it and reports the resumed document faithfully — doc_id,
    counts, and a note naming the other claimant. The ranking itself is pinned in
    core/tests/test_document.cpp."""
    fake = engine([
        {"doc_id": "doc-cpp0000001f", "name": "mudbucket", "revision": 3,
         "feature_count": 7},
        {"doc_id": "doc-cpp00000023", "name": "mudbucket", "revision": 9,
         "feature_count": 0},
    ])
    r = _new_part(name="mudbucket")

    assert r["ok"] is True
    assert r["resumed"] is True and r["reused"] is True
    assert fake.new_calls == [], "a duplicate name must never MINT (doc_new resumes)"
    assert r["duplicates"] == 2
    assert r["doc_id"] == "doc-cpp0000001f", "the most-built doc is the one meant"
    # The envelope has to be honest about the collision AND teach the way out.
    assert "doc-cpp00000023" in r["note"]
    assert "doc_id=" in r["note"] and "fresh=True" in r["note"]
    assert C._CUR["doc_id"] == "doc-cpp0000001f"


def test_single_open_doc_still_resumes(engine):
    """Regression guard: the one case that already worked before the run-138660919763973
    fix must be untouched — one name match resumes, with no duplicates key."""
    fake = engine([
        {"doc_id": "doc-cpp00000001", "name": "mudbucket", "revision": 2,
         "feature_count": 4},
    ])
    r = _new_part(name="mudbucket")

    assert r["doc_id"] == "doc-cpp00000001"
    assert r["resumed"] is True and r["reused"] is True
    assert fake.new_calls == []
    assert "duplicates" not in r
    assert r["feature_count"] == 4
    assert "ALREADY CARRIES 4 feature(s)" in r["note"]


def test_imported_file_stem_resumes_the_imported_doc(engine):
    """run-138660919763973 opened Projects/Testing/mudbucket.step+ via import_part; the doc
    can end up named after the file rather than "mudbucket". Asking for the stem must
    resume that import instead of modelling into a brand-new empty part."""
    fake = engine([
        {"doc_id": "doc-cpp00000005", "name": "Part1", "revision": 1,
         "feature_count": 1,
         "path": "/home/user/Projects/Testing/mudbucket.step+"},
    ])
    r = _new_part(name="mudbucket")

    assert fake.new_calls == [], "a stem-identified import must not be duplicated"
    assert r["doc_id"] == "doc-cpp00000005"
    assert r["resumed"] is True
    assert r["resumed_by"] == "path_stem"
    assert "mudbucket.step+" in r["note"]


def test_ambiguous_file_stems_are_not_guessed(engine):
    """Two imports stemming to the same name is a genuine ambiguity. Editing the WRONG
    part is worse than one extra document, so this falls through to the mint path."""
    fake = engine([
        {"doc_id": "doc-cpp00000005", "name": "Part1", "revision": 1,
         "path": "/home/user/Projects/Testing/mudbucket.step+"},
        {"doc_id": "doc-cpp00000006", "name": "Part2", "revision": 1,
         "path": "/home/user/Projects/Archive/mudbucket.stl+"},
    ])
    r = _new_part(name="mudbucket")

    assert fake.new_calls == ["mudbucket"], "ambiguous stems must not be resolved"
    assert r["doc_id"] == "doc-cppMINTED"
    assert r.get("resumed") is not True
    assert "resumed_by" not in r


def test_fresh_true_still_mints_over_a_collision(engine):
    """fresh=True is the deliberate escape hatch and keeps its old behaviour exactly:
    always doc_new, even against a pile of same-named documents."""
    fake = engine([
        {"doc_id": "doc-cpp0000001f", "name": "mudbucket", "revision": 3,
         "feature_count": 7},
        {"doc_id": "doc-cpp00000023", "name": "mudbucket", "revision": 9,
         "feature_count": 0},
    ])
    r = _new_part(name="mudbucket", fresh=True)

    assert fake.new_calls == ["mudbucket"]
    assert r["doc_id"] == "doc-cppMINTED"
    assert r.get("reused") is not True
    assert r["name"] == "mudbucket2", "doc_new's uniquified name is reported, not the ask"


# ---------------------------------------------------------------------------
# Version series — a different name is a different document.
# ---------------------------------------------------------------------------
# Live 2026-12-17: the user asked for a new "quadcopter_3p5in_v2" assembly and
# new_assembly silently resumed the open imported "quadcopter_3p5in" (30 components)
# because the name was "the next version" of it. A name the caller chose is minted as
# given; the reply's `earlier_version` points at the open earlier version so a caller
# that meant to revise it in place can (live 2026-08-05: a model bumping the name every
# iteration left nine holster tabs).


_HOLSTER = [
    {"doc_id": "doc-cpp0000000a", "name": "ruger_lcp_iwb_holster_v3", "revision": 0,
     "feature_count": 2},
    {"doc_id": "doc-cpp00000009", "name": "ruger_lcp_iwb_holster_v4", "revision": 1,
     "feature_count": 6},
    {"doc_id": "doc-cpp00000003", "name": "ruger_lcp_iwb_holster_v10", "revision": 0,
     "feature_count": 6},
]


def test_bumped_version_mints_and_names_the_earlier_version(engine):
    fake = engine(_HOLSTER)
    r = _new_part(name="ruger_lcp_iwb_holster_v11")

    assert fake.new_calls == ["ruger_lcp_iwb_holster_v11"], "the name is used verbatim"
    assert r["name"] == "ruger_lcp_iwb_holster_v11"
    assert r.get("resumed") is not True and "resumed_by" not in r
    # The most-built earlier version; a feature_count tie breaks to the higher revision.
    assert r["earlier_version"] == {"doc_id": "doc-cpp00000009",
                                    "name": "ruger_lcp_iwb_holster_v4", "feature_count": 6}
    assert "NEW, EMPTY part" in r["note"] and "doc-cpp00000009" in r["note"]
    assert "in place" in r["note"]
    assert C._CUR["doc_id"] == "doc-cppMINTED"


def test_unversioned_base_doc_is_named_as_the_earlier_version(engine):
    fake = engine([
        {"doc_id": "doc-cpp00000004", "name": "holster", "revision": 2,
         "feature_count": 5},
    ])
    r = _new_part(name="holster_v2")

    assert fake.new_calls == ["holster_v2"]
    assert r["earlier_version"]["doc_id"] == "doc-cpp00000004"


def test_a_versioned_first_mint_keeps_its_name(engine):
    fake = engine([
        {"doc_id": "doc-cpp00000001", "name": "unrelated_bracket", "feature_count": 8},
    ])
    r = _new_part(name="holster_v1")

    assert fake.new_calls == ["holster_v1"]
    assert r["name"] == "holster_v1"
    assert "earlier_version" not in r and "requested_name" not in r


def test_a_trailing_part_number_is_not_a_version(engine):
    """PN-1235 is a DIFFERENT part from PN-1234: no earlier version is claimed."""
    fake = engine([
        {"doc_id": "doc-cpp00000007", "name": "PN-1234", "revision": 4,
         "feature_count": 11},
    ])
    r = _new_part(name="PN-1235")

    assert fake.new_calls == ["PN-1235"]
    assert "earlier_version" not in r


def test_an_empty_series_sibling_is_not_an_earlier_version(engine):
    fake = engine([
        {"doc_id": "doc-cpp00000011", "name": "holster_v2", "revision": 0,
         "feature_count": 0, "empty": True, "kind": "part"},
        {"doc_id": "doc-cpp00000012", "name": "holster_v3", "revision": 0,
         "feature_count": 4, "kind": "part"},
    ])
    r = _new_part(name="holster_v4")

    assert fake.new_calls == ["holster_v4"]
    assert r["earlier_version"]["doc_id"] == "doc-cpp00000012"


def test_an_assembly_is_never_a_version_of_a_part(engine):
    fake = engine([
        {"doc_id": "doc-cpp00000021", "name": "gearbox_v1", "revision": 3,
         "feature_count": 0, "component_count": 6, "kind": "assembly"},
    ])
    r = _new_part(name="gearbox_v2")

    assert fake.new_calls == ["gearbox_v2"]
    assert "earlier_version" not in r


def test_fresh_true_skips_the_series_lookup(engine):
    fake = engine(_HOLSTER)
    r = _new_part(name="ruger_lcp_iwb_holster_v11", fresh=True)

    assert fake.new_calls == ["ruger_lcp_iwb_holster_v11"]
    assert r["name"] == "ruger_lcp_iwb_holster_v11"
    assert "earlier_version" not in r


def test_fresh_collision_explains_engine_uniquifier_and_plm_alternative(engine):
    base = "ruger_lcp380_iwb_holster"
    fake = engine([
        {"doc_id": "doc-cpp00000041", "name": base, "revision": 6,
         "feature_count": 18},
    ])
    r = _new_part(name=base, fresh=True)

    assert fake.new_calls == [base]
    assert r["name"] == f"{base}2" and r["requested_name"] == base
    assert f'document named "{base}" was already open' in r["note"]
    assert f'numbered this fresh document "{base}2"' in r["note"]
    assert "plm_checkpoint" in r["note"] and "plm_timeline" in r["note"]


def test_exact_name_match_still_goes_through_the_engine_mint_lock(engine):
    """Asking for a name that IS open takes doc_new(resume_if_open) — the unlocked
    check-then-mint pair it replaced produced three tabs for one part
    (run-42508173312214)."""
    fake = engine(_HOLSTER)
    r = _new_part(name="ruger_lcp_iwb_holster_v10")

    assert fake.new_calls == []
    assert r["doc_id"] == "doc-cpp00000003", "the engine's exact-name resume, not a sibling"
    assert "resumed_by" not in r and "earlier_version" not in r


@pytest.mark.parametrize(
    ("requested", "base"),
    [
        ("sixaxis_arm_revD_final5", "sixaxis_arm"),
        ("base_revD", "base"),
        ("arm-rev C", "arm"),
        ("part_revisionB", "part"),
        ("part_final2", "part"),
    ],
)
def test_revision_letter_and_final_requests_name_the_existing_design(engine, requested, base):
    fake = engine([
        {"doc_id": "doc-existing", "name": base, "revision": 6,
         "feature_count": 12, "kind": "part"},
    ])

    r = _new_part(name=requested)

    assert fake.new_calls == [requested]
    assert r["name"] == requested
    assert r["earlier_version"]["doc_id"] == "doc-existing"


@pytest.mark.parametrize(
    "requested",
    ["PN-1235", "part_revisionBracket", "part_finalBracket", "armrevD",
     "base_revD_mount"],
)
def test_unmarked_designators_remain_distinct(engine, requested):
    fake = engine([
        {"doc_id": "doc-base", "name": "base", "feature_count": 3},
        {"doc_id": "doc-part", "name": "part", "feature_count": 3},
    ])

    r = _new_part(name=requested)

    assert fake.new_calls == [requested]
    assert r["name"] == requested
    assert "earlier_version" not in r


# ---------------------------------------------------------------------------
# new_assembly answers to the same contract.
# ---------------------------------------------------------------------------


def _new_assembly(**kw):
    return json.loads(_tool("new_assembly")(**kw))


def test_new_assembly_resumes_an_open_assembly_of_the_same_name(engine):
    """It used to call doc_new with no resume at all, so a retried brief left
    "motor_mount" and "motor_mount2" side by side."""
    fake = engine([
        {"doc_id": "doc-cpp00000031", "name": "motor_mount", "kind": "assembly",
         "revision": 2, "component_count": 3},
    ])
    r = _new_assembly(name="motor_mount")

    assert fake.new_calls == []
    assert r["doc_id"] == "doc-cpp00000031"
    assert r["resumed"] is True and r["kind"] == "assembly"


def test_new_assembly_fresh_mints_alongside_an_open_assembly(engine):
    fake = engine([
        {"doc_id": "doc-cpp00000034", "name": "hinge0", "kind": "assembly",
         "revision": 2, "component_count": 3},
    ])
    resumed = _new_assembly(name="hinge0")
    assert resumed["reused"] is True and resumed["component_count"] == 3
    assert "3 components" in resumed["note"] and "fresh=True" in resumed["note"]

    r = _new_assembly(name="hinge0", fresh=True)
    assert fake.new_calls == ["hinge0"]
    assert r["doc_id"] != "doc-cpp00000034" and not r.get("reused")
    assert r["fresh"] is True


def test_new_assembly_v2_of_an_open_import_is_a_new_document(engine):
    """The reported case: a new "_v2" file was asked for while the imported original
    (30 components) was open, and the original was silently resumed."""
    fake = engine([
        {"doc_id": "doc-cpp00000032", "name": "quadcopter_3p5in", "kind": "assembly",
         "revision": 4, "component_count": 30,
         "path": "/home/user/Projects/quad/quadcopter_3p5in.step+"},
    ])
    r = _new_assembly(name="quadcopter_3p5in_v2")

    assert fake.new_calls == ["quadcopter_3p5in_v2"]
    assert r["doc_id"] == "doc-cppMINTED" and r["name"] == "quadcopter_3p5in_v2"
    assert r.get("resumed") is not True
    assert r["earlier_version"] == {"doc_id": "doc-cpp00000032",
                                    "name": "quadcopter_3p5in", "component_count": 30}
    assert "NEW, EMPTY assembly" in r["note"] and "30 components" in r["note"]
    assert C._CUR["doc_id"] == "doc-cppMINTED"


def test_new_assembly_is_never_steered_into_a_part(engine):
    fake = engine([
        {"doc_id": "doc-cpp00000033", "name": "motor_mount", "kind": "part",
         "revision": 4, "feature_count": 9},
    ])
    r = _new_assembly(name="motor_mount_v2")

    assert fake.new_calls == ["motor_mount_v2"]
    assert "earlier_version" not in r


def test_new_assembly_keeps_a_name_that_is_already_open_verbatim(engine):
    fake = engine([
        {"doc_id": "doc-cpp00000052", "name": "rig_v2", "kind": "assembly",
         "revision": 2, "component_count": 3},
    ])
    r = _new_assembly(name="rig_v2")

    assert fake.new_calls == []
    assert r["doc_id"] == "doc-cpp00000052"
    assert r["reused"] is True
    assert "requested_name" not in r


# ---------------------------------------------------------------------------
# The add_features new_part batch head follows the tool.
# ---------------------------------------------------------------------------


_BOX = {"op": "add_feature", "feature": {
    "type": "box", "name": "Base", "params": {"length": 40, "width": 30, "height": 20}}}


def test_add_features_head_mints_a_versioned_name_verbatim(engine):
    fake = engine([
        {"doc_id": "doc-part", "name": "bracket", "kind": "part", "feature_count": 7},
    ])
    r = _add_features([{"op": "new_part", "name": "bracket_gen3"}, _BOX])

    assert fake.new_calls == ["bracket_gen3"]
    assert r["doc_id"] == "doc-cppMINTED"
    assert "doc-part" in json.dumps(r)


def test_add_features_head_refuses_to_edit_by_name(engine):
    fake = engine([
        {"doc_id": "doc-cpp00000051", "name": "bracket_v2", "revision": 2,
         "feature_count": 4},
    ])
    r = _add_features([{"op": "new_part", "name": "bracket_v2"}, _BOX])

    assert fake.new_calls == []
    assert not r["ok"] and r["code"] == "part_name_taken" and not r["applied"]
    assert r["feature_count"] == 4 and r["revision"] == 2 and "created_doc" not in r
    assert C._CUR["doc_id"] is None
    assert r["doc_id"] == "doc-cpp00000051"


def test_add_features_head_reports_a_resume_as_resumed_not_created(engine):
    """Issue #3: a resumed document was reported as created_doc."""
    engine([{"doc_id": "doc-cpp00000061", "name": "ring_mc", "revision": 3,
             "feature_count": 5}])
    r = _add_features([{"op": "new_part", "name": "ring_mc"}])

    assert r["resumed_doc"] == "doc-cpp00000061" and "created_doc" not in r, r


def test_add_features_head_honours_fresh(engine):
    """Issue #3: fresh:true on the inline op was dropped and the old part resumed."""
    fake = engine([{"doc_id": "doc-cpp00000061", "name": "ring_mc", "revision": 3,
                    "feature_count": 5}])
    r = _add_features([{"op": "new_part", "name": "ring_mc", "fresh": True}])

    assert fake.new_calls == ["ring_mc"]
    assert r["created_doc"] == "doc-cppMINTED" and r["doc_id"] == "doc-cppMINTED", r
    assert any('named this one "ring_mc2"' in note for note in r["interpreted"]), r


@pytest.mark.parametrize("head", [{"op": "new_part", "name": "ring_mc", "replace": True},
                                  {"op": "new_part", "name": "ring_mc", "fresh": "yes"}])
def test_add_features_head_refuses_keys_it_would_ignore(engine, head):
    fake = engine([{"doc_id": "doc-cpp00000061", "name": "ring_mc", "revision": 3,
                    "feature_count": 5}])
    r = _add_features([head])

    assert r["ok"] is False and "new_part op takes only name and fresh" in r["error"], r
    assert fake.new_calls == []

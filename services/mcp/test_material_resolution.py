"""Material names from the HERC rover audit (docs/dev/herc-rover-mcp-audit.md section 8).

Each name below failed to reach an engineering record, so set_material applied only a look
and measure_part weighed the part with an unrelated density. They must now resolve to their
own sourced registry rows, and a visual-only set_material must say density_known: false.

Run:  .venv-mcp/bin/python -X utf8 -m pytest services/mcp/test_material_resolution.py -v
"""
from __future__ import annotations

import asyncio
import json
import sys
from pathlib import Path

_REPO_ROOT = str(Path(__file__).resolve().parents[2])
if _REPO_ROOT not in sys.path:
    sys.path.insert(0, _REPO_ROOT)

import pytest

from services.mcp import cad_common as cc
from services.mcp import core_bridge as cb

_REGISTRY = Path(_REPO_ROOT) / "core" / "data" / "materials" / "registry.json"


# ------------------------------------------------------------ candidates (no engine needed)

@pytest.mark.parametrize("raw,stripped", [
    ("AISI 4140", "4140"), ("SAE 52100", "52100"), ("ASTM A500", "a500"),
    ("AISI-1045", "1045"), ("UNS G41400", "g41400"),
])
def test_designation_prefix_is_stripped_after_exact_spellings(raw, stripped):
    cands = cc._material_candidates(raw)
    assert stripped in cands, cands
    # The exact spelling stays first so a prefixed registry alias still wins.
    assert cands[0] == " ".join(raw.lower().split())
    assert cands.index(stripped) > cands.index(cc._material_norm(raw))


def test_astm_prefix_kept_when_the_alias_spells_it():
    assert cc._material_candidates("ASTM A106 Grade B")[0] == "astm a106 grade b"


@pytest.mark.parametrize("key,expected", [
    ("ud_carbon_epoxy_55", 130000), ("ud_eglass_epoxy_55", 40000), ("ud_aramid_epoxy_55", 73000),
])
def test_directional_lookup_keeps_condition_and_refuses_isotropic_analysis(monkeypatch, key, expected):
    from services.research.material_lookup import material_lookup

    record = json.loads(_REGISTRY.read_text(encoding="utf-8"))["materials"][key]

    def fetch(method, params):
        assert method == "material_get" and params["name"] == key
        return {"result": {**record, "key": key}}

    monkeypatch.setattr(cb, "call", fetch)
    monkeypatch.setattr(cc, "_ensure_materials", lambda: None)
    for name, value in record["mechanical"].items():
        found = material_lookup(key, name.lower())
        assert found["property"] == name and found["value"] == value
        assert found["source_url"].startswith("https://") and "55%" in found["condition"]
    assert material_lookup(key)["properties"]["E1_mpa"] == expected
    assert material_lookup(key, "yield")["ok"] is False
    assert cc._material_registry_density(key) == record["mechanical"]["density_g_cm3"]
    with pytest.raises(ValueError, match="composite_layup"):
        cc._resolve_material(key)


def test_registry_aliases_are_unique_and_sourced():
    """Every alias resolves to one row (the engine's index is last-write-wins), and each new
    row names a real source URL."""
    mats = json.loads(_REGISTRY.read_text(encoding="utf-8"))["materials"]
    owner: dict = {}
    for key, rec in mats.items():
        for alias in [key, rec["name"], *rec.get("aliases", [])]:
            norm = alias.strip().lower()
            assert owner.setdefault(norm, key) == key, (alias, owner[norm], key)
    for key in ("steel_4140_annealed", "steel_4140_normalized", "steel_4140_qt_le100",
                "steel_52100", "steel_astm_a500_grade_b_round",
                "steel_astm_a500_grade_b_shaped", "steel_astm_a500_grade_c_round",
                "steel_astm_a500_grade_c_shaped", "zinc_zamak3_die_cast",
                "hdpe_generic_sheet", "tpu_95a_generic", "asa_generic", "rubber_nr_60a",
                "rubber_neoprene_cr_60a"):
        prov = mats[key]["provenance"]
        assert str(prov.get("url", "")).startswith("https://"), key
        assert prov.get("source") and prov.get("source_type"), key


# ------------------------------------------------------------------ engine-backed resolution

needs_engine = pytest.mark.skipif(
    not cb.available(), reason="libchudware not staged; the materials registry RPCs are unavailable")


def _key(name: str):
    for cand in cc._material_candidates(name):
        rec = cc._material_registry_record(cand)
        if rec:
            return rec.get("key")
    return None


@needs_engine
@pytest.mark.parametrize("name,key,density", [
    ("4140", "steel_4140_annealed", 7.85),
    ("AISI 4140", "steel_4140_annealed", 7.85),
    ("4140 Q&T", "steel_4140_qt_le100", 7.85),
    ("A500", "steel_astm_a500_grade_b_round", 7.85),
    ("ASTM A500 Grade C", "steel_astm_a500_grade_c_round", 7.85),
    ("A500 Grade C shaped", "steel_astm_a500_grade_c_shaped", 7.85),
    ("52100", "steel_52100", 7.81),
    ("AISI 52100", "steel_52100", 7.81),
    ("HDPE", "hdpe_generic_sheet", 0.959),
    ("bronze", "bronze_c93200_b505_m07", 8.91),
    ("gray cast iron", "cast_iron_gray", 7.2),
    ("Zamak 3", "zinc_zamak3_die_cast", 6.6),
    ("TPU", "tpu_95a_generic", 1.15),
    ("ASA", "asa_generic", 1.07),
    ("rubber", "rubber_nr_60a", 1.12),
    ("neoprene", "rubber_neoprene_cr_60a", 1.4),
    ("AISI 1045", "steel_1045", 7.85),
    ("4130", "steel_4130", 7.85),
])
def test_audit_names_resolve_to_their_own_rows(name, key, density):
    assert _key(name) == key
    assert cc._material_registry_density(key) == pytest.approx(density)
    assert cc._resolve_material_density(name) == pytest.approx(density)


@needs_engine
@pytest.mark.parametrize("name,yield_mpa", [
    ("AISI 4140", 415), ("4140 normalized", 655), ("4140 Q&T", 740),
    ("A500", 290), ("A500 Grade B shaped", 315), ("A500 Grade C", 315),
    ("A500 Grade C shaped", 345), ("Zamak 3", 221),
])
def test_isotropic_rows_feed_fea_their_own_minima(name, yield_mpa):
    assert cc._resolve_material(name)["yield_mpa"] == yield_mpa


@needs_engine
@pytest.mark.parametrize("name", ["HDPE", "TPU", "rubber", "52100", "bronze"])
def test_density_only_rows_refuse_isotropic_fea(name):
    with pytest.raises(ValueError, match="constitutive_model"):
        cc._resolve_material(name)


@needs_engine
def test_visual_only_preset_has_no_registry_density():
    assert _key("plastic") is None
    assert cc._material_registry_density(None) is None


# ----------------------------------------------------------------- set_material result

def _call(name: str, args: dict):
    from services.mcp import server

    _content, structured = asyncio.run(server.mcp.call_tool(name, args))
    text = structured.get("result") if isinstance(structured, dict) else None
    return json.loads(text) if isinstance(text, str) else None


@needs_engine
def test_set_material_reports_density_known():
    doc = _call("new_part", {"name": "density_known_probe", "fresh": True})["doc_id"]
    built = _call("add_features", {"doc_id": doc, "ops": [
        {"type": "box", "name": "Solid", "params": {"length": 10, "width": 10, "height": 10}}]})
    assert built["ok"], built
    real = _call("set_material", {"doc_id": doc, "material": "AISI 4140"})
    assert real["ok"] and real["material_key"] == "steel_4140_annealed", real
    assert real["density_known"] is True and real["density_g_cm3"] == 7.85, real
    visual = _call("set_material", {"doc_id": doc, "material": "plastic"})
    assert visual["ok"] and visual["material_key"] is None, visual
    assert visual["density_known"] is False, visual
    assert "density_g_cm3" in visual["warning"], visual


@needs_engine
def test_measure_part_says_when_nobody_set_the_material():
    doc = _call("new_part", {"name": "template_material_probe", "fresh": True})["doc_id"]
    _call("add_features", {"doc_id": doc, "ops": [
        {"type": "box", "name": "Solid", "params": {"length": 10, "width": 10, "height": 10}}]})
    before = _call("measure_part", {"doc_id": doc})
    assert before["mass"]["material"]["density_known"] is False, before
    assert any("no material has been set" in w for w in before["warnings"]), before
    assert _call("set_material", {"doc_id": doc, "material": "ASA"})["density_known"] is True
    after = _call("measure_part", {"doc_id": doc})
    assert after["mass"]["material"]["density_known"] is True, after
    assert after["mass"]["mass_g"] == pytest.approx(1.07, rel=1e-3), after


# --------------------------------------------------- material_unset (placeholder material)

_PLACEHOLDER = {"key": "alu_6061", "default": True}


def test_placeholder_material_is_only_the_untouched_template():
    assert cc._tree_material_placeholder({"material": _PLACEHOLDER})
    assert not cc._tree_material_placeholder({"material": {"key": "alu_6061"}})
    assert not cc._tree_material_placeholder(
        {"material": _PLACEHOLDER, "body_materials": {"b1": {"key": "petg"}}})
    assert not cc._tree_material_placeholder({"material": _PLACEHOLDER, "components": [{}]})
    assert not cc._tree_material_placeholder(None)


def _native(path: Path, document: dict) -> str:
    import zipfile
    with zipfile.ZipFile(path, "w") as archive:
        archive.writestr("document.json", json.dumps(document))
    return str(path)


def test_components_without_material_reads_open_docs_files_and_subassemblies(
        tmp_path, monkeypatch):
    plate = str(tmp_path / "plate.step+")  # open in the engine: its live tree wins
    _native(Path(plate), {"schema": "aicad.part/1", "material": {"key": "petg"}})
    standoff = _native(tmp_path / "standoff.step+",
                       {"schema": "aicad.part/1", "material": {"key": "aluminum_6061_t6"}})
    (tmp_path / "sub").mkdir()
    motor = _native(tmp_path / "sub" / "motor.step+",
                    {"schema": "aicad.part/1", "material": _PLACEHOLDER})
    sub = _native(tmp_path / "arm.step+", {"schema": "aicad.asm/1", "components": [
        {"id": "k1", "name": "motor", "source": {"path": "sub/motor.step+"}}]})
    trees = {
        "asm": {"tree": {"components": [
            {"id": "k1", "name": "plate", "source": {"path": plate}},
            {"id": "k2", "name": "standoff", "source": {"path": "standoff.step+"}},
            {"id": "k3", "name": "standoff", "source": {"path": standoff}},
            {"id": "k4", "name": "arm", "source": {"path": sub}},
            {"id": "k5", "name": "hidden", "suppressed": True, "source": {"path": motor}},
            {"id": "k6", "name": "missing", "source": {"path": str(tmp_path / "nope.step+")}},
        ]}, "component_source_base": str(tmp_path)},
        "live-plate": {"tree": {"material": _PLACEHOLDER}},
    }

    def fake(method, params):
        if method == "doc_list":
            return {"docs": [{"doc_id": "live-plate", "path": plate}]}
        assert method == "doc_tree", method
        return trees[params["doc_id"]]

    monkeypatch.setattr(cb, "call", fake)
    unset = cc._components_without_material("asm")
    assert [u["component"] for u in unset] == ["plate", "motor"], unset
    text = cc._components_without_material_warning(unset)
    assert text.startswith("2 component part(s) have no material set: plate, motor")
    assert "set_material" in text


def test_save_warns_when_no_material_was_chosen(monkeypatch):
    from services.mcp import cad_doc_tools as cdt

    tree = {"material": _PLACEHOLDER}
    monkeypatch.setattr(cb, "call", lambda method, params: {"tree": tree})
    assert cdt._material_save_warnings("d") == [f"material_unset: {cc.MATERIAL_UNSET_HINT}"]
    tree = {"material": {"key": "petg"}}
    assert cdt._material_save_warnings("d") == []
    tree = {"components": [{"id": "k1"}]}
    monkeypatch.setattr(cdt, "_components_without_material",
                        lambda doc: [{"component": "frame", "path": "x"}])
    [warning] = cdt._material_save_warnings("d")
    assert warning.startswith("material_unset: 1 component part(s) have no material set: frame")


def test_materials_rule_reaches_every_agent_lane():
    from services.mcp import server
    from services.mcp.modelling_notes import CONVENTIONS, MATERIALS

    assert MATERIALS in CONVENTIONS
    assert MATERIALS in server._LITE_INSTRUCTIONS and MATERIALS in server._FULL_INSTRUCTIONS


@needs_engine
def test_unset_material_is_reported_until_one_is_chosen(tmp_path):
    doc = _call("new_part", {"name": "material_unset_probe", "fresh": True})["doc_id"]
    built = _call("add_features", {"doc_id": doc, "ops": [
        {"type": "box", "name": "Solid", "params": {"length": 10, "width": 10, "height": 10}}]})
    assert built["material_unset"] == cc.MATERIAL_UNSET_HINT, built
    path = _call("save_part", {"doc_id": doc, "path": str(tmp_path / "probe.step+")})["path"]
    asm = _call("new_assembly", {"name": "material_unset_asm"})["doc_id"]
    assert _call("asm_add_component", {"doc_id": asm, "path": path})["ok"]
    before = _call("measure_part", {"doc_id": asm})
    [row] = before["mass"]["components_without_material"]
    assert row["path"] == path, before
    material = (before["mass"].get("bodies") or [before["mass"]])[0]["material"]
    assert material["template_default"] is True, before
    assert any("have no material set" in w for w in before["warnings"]), before
    assert _call("set_material", {"doc_id": doc, "material": "PETG"})["density_known"]
    edited = _call("add_features", {"doc_id": doc, "ops": [
        {"type": "box", "name": "Tab", "params": {"length": 4, "width": 4, "height": 14}}]})
    assert "material_unset" not in edited, edited
    after = _call("measure_part", {"doc_id": asm})
    assert "components_without_material" not in after["mass"], after


# ------------------------------------------- custom materials (purchased-part stand-ins)

def test_custom_material_spec_parses_stand_ins_and_refuses_guesses():
    assert cc._custom_material_spec({"color": [0.1, 0.2, 0.3]}) is None
    assert cc._custom_material_spec("PETG") is None
    assert cc._custom_material_spec({"name": "anodized", "color": [0.2, 0.2, 0.2]}) is None
    spec = cc._custom_material_spec({"name": "LiPo 4S; 850=mAh", "mass_g": 107,
                                     "color": [0.1, 0.1, 0.11]})
    assert spec["label"] == "LiPo 4S 850 mAh" and spec["mass_g"] == 107
    assert spec["appearance"] == {"color": [0.1, 0.1, 0.11]}
    assert cc._custom_material_key(spec, 1.9512345) == \
        "custom:LiPo 4S 850 mAh;rho=1.95123;mass_g=107"
    solid = cc._custom_material_spec({"name": "G10", "density": 1.89, "e_mpa": 18000,
                                      "nu": 0.13, "yield_mpa": 250})
    assert solid["density_g_cm3"] == 1.89 and solid["E_mpa"] == 18000
    assert cc._custom_material_key(solid, 1.89) == \
        "custom:G10;rho=1.89;E=18000;nu=0.13;yield=250"
    for bad, match in [
        ({"mass_g": 10}, "needs a name"),
        ({"name": "x", "mass_g": 10, "density_g_cm3": 1}, "not both"),
        ({"name": "x", "density_g_cm3": 1, "E_mpa": 1000}, "go together"),
        ({"name": "x", "density_g_cm3": 1, "ultimate_mpa": 5}, "needs E_mpa"),
        ({"name": "x", "density_g_cm3": 1, "hardness": 5}, "unknown custom-material"),
        ({"name": "x", "density_g_cm3": "heavy"}, "finite number"),
    ]:
        with pytest.raises(ValueError, match=match):
            cc._custom_material_spec(bad)


def test_mass_basis_flags_fallback_density_and_catalog_mass_drift():
    from services.mcp.cad_eval_tools import _mass_basis

    mass = {"mass_g": 5.0, "material": {"key": "alu_6061", "template_default": True}}
    assert _mass_basis(mass) == [] and mass["mass_known"] is False
    mass = {"mass_g": 5.0, "material": {"key": "petg", "density_known": True,
                                        "source": "document_material"}}
    assert _mass_basis(mass) == [] and mass["mass_known"] is True
    key = "custom:lipo;rho=1.95;mass_g=107"
    mass = {"material": {"mixed": True}, "bodies": [
        {"mass_g": 107.5, "component": {"id": "k1"}, "material": {"key": key}},
        {"mass_g": 107.0, "component": {"id": "k2"}, "material": {"key": key}},
        {"mass_g": 150.0, "component": {"id": "k3"}, "material": {"key": key}},
        {"mass_g": 3.0, "component": {"id": "k4"}, "material": {"source": "default"}},
    ]}
    [warning] = _mass_basis(mass)
    assert "'lipo' (component k3)" in warning and "107 g" in warning
    assert mass["mass_known"] is False


@pytest.mark.parametrize("name,key,density", [
    ("FR-4", "fr4_bgm301_laminate", 1.89), ("PCB", "fr4_bgm301_laminate", 1.89),
    ("PETG-CF", "petg_cf_bambu", 1.25), ("PA-CF", "paht_cf_bambu", 1.06),
    ("carbon fiber plate", "cfrp_plate_quasi_iso_dragonplate", 1.6),
    ("LiPo", "lipo_pack_tattu_850_4s", 1.95), ("PA12", "nylon_pa12", None),
])
def test_hobby_rows_are_sourced_density_rows(name, key, density):
    mats = json.loads(_REGISTRY.read_text(encoding="utf-8"))["materials"]
    rec = mats[key]
    aliases = {a.strip().lower() for a in [key, rec["name"], *rec.get("aliases", [])]}
    assert name.lower() in aliases
    if density is not None:
        assert rec["mechanical"] == {"density_g_cm3": density}
        assert rec["constitutive_model"].endswith("_incomplete")
        assert rec["provenance"]["url"].startswith("https://") and rec["appearance"]["color"]


def test_unknown_designation_names_the_nearest_rows_and_the_custom_form():
    assert cc._is_look_name("Black") and cc._is_look_name("plywood")
    assert not cc._is_look_name("5754-H22") and not cc._is_look_name("6082-T6")
    assert cc._material_suggestions("5754-H22")[:2] == ["5052", "5083"]
    assert "6061" in cc._material_suggestions("6082-T6")
    msg = cc._unknown_material_error("5754-H22")
    assert "nothing was stored" in msg and "'5052'" in msg and "custom:" in msg, msg


@pytest.mark.parametrize("name,key,yield_mpa", [
    ("5052-H32", "aluminum_5052_h32_sheet", 193), ("5083-H111", "aluminum_5083_h111_sheet", 125),
    ("3003-H14", "aluminum_3003_h14_sheet", 115), ("316 sheet", "stainless_316_sheet_a240", 205),
    ("CRS", "steel_a1008_crs_sheet", 172), ("galvanized steel", "steel_a653_ss33_galvanized", 228),
    ("C260", "brass_c26000_h02", 205), ("6061-T6 sheet", "aluminum_6061_t6", None),
    ("304 sheet", "stainless_304", None), ("C11000", "copper_c110", None),
])
def test_sheet_metal_rows_are_sourced_isotropic_rows(name, key, yield_mpa):
    mats = json.loads(_REGISTRY.read_text(encoding="utf-8"))["materials"]
    rec = mats[key]
    assert name.lower() in {a.strip().lower() for a in [key, rec["name"], *rec["aliases"]]}
    if yield_mpa is not None:
        mech = rec["mechanical"]
        assert mech["yield_mpa"] == yield_mpa and rec["constitutive_model"] == "isotropic"
        assert mech["E_mpa"] > 0 and 0 < mech["nu"] < 0.5 and mech["density_g_cm3"] > 2
        assert rec["provenance"]["url"].startswith("https://")
    # 316L's minimums are lower than 316's: it must not resolve onto the 316 row.
    assert "316l" not in {a.lower() for a in mats["stainless_316_sheet_a240"]["aliases"]}


def test_carbon_plate_refusal_names_the_derived_quasi_isotropic_equivalent():
    # Live: the agent was refused "carbon fiber plate" for FEA and guessed E = 50 GPa.
    with pytest.raises(ValueError) as refused:
        cc._resolve_material("carbon fiber plate")
    assert "quasi-isotropic carbon epoxy" in str(refused.value)
    assert "composite_layup" in str(refused.value)
    # The named equivalent resolves to an isotropic row derived from the sourced lamina,
    # and the plain plate name still carries density only.
    mat = cc._resolve_material("quasi-isotropic carbon epoxy")
    assert mat["E_mpa"] == 50300 and mat["nu"] == 0.31 and mat["yield_mpa"] == 75
    # The note travels with the row, so every isotropic study repeats it to the reader.
    assert "in-plane" in mat["fea_note"] and "delamination" in mat["fea_note"]
    assert cc._resolve_material_density("carbon fibre plate") == 1.6
    rec = json.loads(_REGISTRY.read_text(encoding="utf-8"))["materials"]["cfrp_quasi_iso_ud55_clt"]
    assert rec["constitutive_model"] == "isotropic"
    assert "ud_carbon_epoxy_55" in rec["property_basis"]["E_mpa"]


@needs_engine
@pytest.mark.parametrize("name", ["carbon fiber", "cfrp", "carbon", "carbon_fiber_ud"])
def test_carbon_fiber_without_a_layup_has_mass_but_no_isotropic_strength(name):
    # It used to solve as an isotropic solid with 1500 MPa in every direction; across the
    # fibers a unidirectional ply carries about 40.
    with pytest.raises(ValueError, match="composite_layup"):
        cc._resolve_material(name)
    assert cc._resolve_material_density(name) == 1.6
    doc = _call("new_part", {"name": "carbon_probe", "fresh": True})["doc_id"]
    _call("add_features", {"doc_id": doc, "ops": [
        {"type": "box", "name": "Plate", "params": {"length": 40, "width": 20, "height": 2}}]})
    stored = _call("set_material", {"doc_id": doc, "material": name})
    assert stored["ok"] and stored["density_g_cm3"] == 1.6, stored
    assert _call("measure_part", {"doc_id": doc})["mass"]["mass_g"] == pytest.approx(2.56)
    faces = [{"of": "face", "side": side} for side in ("left", "right")]
    push = {"loads": [{"type": "force", "face": faces[1], "force_n": 50, "direction": [0, 0, -1]}]}
    for tool, extra in (("run_fea_static", push), ("run_fea_modal", {}), ("run_fea_buckling", push),
                        ("run_fea_fatigue", push), ("run_fea_frequency_response", {}),
                        ("run_fea_convergence", {**push, "sizes_mm": [8, 6]}), ("run_fea_adaptive", push),
                        ("run_fea_contact", {"load": push["loads"]})):
        out = _call(tool, {"doc_id": doc, "material": name, "fixtures": [faces[0]], **extra})
        assert out.get("ok") is not True and "composite_layup" in json.dumps(out), (tool, out)


def test_a_study_saved_with_the_old_carbon_numbers_is_refused():
    with pytest.raises(ValueError, match="composite_layup"):
        cc._resolve_material({"name": "Carbon Fiber (UD, iso-equivalent)", "E_mpa": 135000, "nu": 0.3,
                              "density_g_cm3": 1.6, "yield_mpa": 1500})
    # Someone whose metal really has these numbers is told what to change, and it works.
    with pytest.raises(ValueError, match="change yield_mpa slightly, to 1499"):
        cc._resolve_material({"E_mpa": 135000, "nu": 0.3, "yield_mpa": 1500})
    assert cc._resolve_material({"E_mpa": 135000, "nu": 0.3, "yield_mpa": 1499})["yield_mpa"] == 1499
    # Only the two values together identify it: a material of the user's own keeps working.
    for own in ({"E_mpa": 135000, "yield_mpa": 900}, {"E_mpa": 120000, "yield_mpa": 1500}):
        assert cc._resolve_material({"nu": 0.3, **own})["E_mpa"] == own["E_mpa"]


@needs_engine
def test_the_engine_itself_refuses_the_old_carbon_numbers():
    # The app's study panel sends a saved study straight to the engine.
    old = {"E_mpa": 135000, "nu": 0.3, "density_g_cm3": 1.6, "yield_mpa": 1500}
    study = {"step_path": "refused-before-it-is-read.step", "fixtures": [], "loads": []}
    steel = {"E_mpa": 200000, "nu": 0.3}
    for method, material in (("sim_run_static", old), ("sim_run_modal", old), ("sim_run_buckling", old),
                             ("sim_run_static", {"per_body": {"1": old}, "default": steel})):
        out = cb.call(method, {"study": {**study, "material": material}, "n_modes": 1})
        assert out["ok"] is False and "1499" in out["error"], (method, out)
    # A steel-like alloy of the user's own with the same stiffness still solves.
    doc = _call("new_part", {"name": "own_alloy", "fresh": True})["doc_id"]
    _call("add_features", {"doc_id": doc, "ops": [
        {"type": "box", "name": "Bar", "params": {"length": 40, "width": 10, "height": 10}}]})
    own = _call("run_fea_static", {"doc_id": doc, "material": {**old, "yield_mpa": 900}, "mesh_size_mm": 5,
                                   "fixtures": [{"of": "face", "side": "left"}],
                                   "loads": [{"face": {"of": "face", "side": "right"}, "force": [1000, 0, 0]}]})
    assert own["ok"] is True and own["summary"]["max_von_mises_mpa"] == pytest.approx(10, rel=.3), own


@needs_engine
def test_carbon_fiber_heat_flow_asks_for_a_conductivity():
    doc = _call("new_part", {"name": "carbon_heat", "fresh": True})["doc_id"]
    _call("add_features", {"doc_id": doc, "ops": [
        {"type": "box", "name": "Plate", "params": {"length": 40, "width": 20, "height": 2}}]})
    hot, cold = ([{"face": {"of": "face", "side": side}, "temperature": t}]
                 for side, t in (("left", 100), ("right", 20)))
    out = _call("run_fea_thermal", {"doc_id": doc, "material": "carbon fiber", "hot_faces": hot, "cold_faces": cold})
    assert out["ok"] is False and "conductivity_w_mk" in out["error"] and "fibers" in out["error"], out
    out = _call("run_fea_thermal", {"doc_id": doc, "material": "carbon fiber", "conductivity_w_mk": 5,
                                    "mesh_fineness": .1, "hot_faces": hot, "cold_faces": cold})
    assert out["ok"] is True and "every direction" in out["material_assumptions"][0]["note"], out


@needs_engine
def test_set_material_refuses_unknown_designations_but_keeps_look_words():
    doc = _call("new_part", {"name": "unknown_grade_probe", "fresh": True})["doc_id"]
    _call("add_features", {"doc_id": doc, "ops": [
        {"type": "box", "name": "Bracket", "params": {"length": 40, "width": 20, "height": 2}}]})
    sheet = _call("set_material", {"doc_id": doc, "material": "5052-H32"})
    assert sheet["ok"] and sheet["material_key"] == "aluminum_5052_h32_sheet", sheet
    assert sheet["density_g_cm3"] == 2.68, sheet
    # The look comes from the material (doc_ops §40), not a stored colour.
    assert sheet["appearance_source"] == "material", sheet
    assert sheet["appearance"]["color"] == pytest.approx(
        cc._APPEARANCE_PRESETS["aluminum"]["color"], abs=1e-6), sheet
    before = cb.call("doc_tree", {"doc_id": doc})["tree"]
    refused = _call("set_material", {"doc_id": doc, "material": "5754-H22"})
    assert refused.get("ok") is False and "5052" in str(refused), refused
    after = cb.call("doc_tree", {"doc_id": doc})["tree"]
    assert after.get("material") == before.get("material"), (before, after)
    assert after.get("appearances") == before.get("appearances"), (before, after)
    look = _call("set_material", {"doc_id": doc, "material": "black"})
    assert look["ok"] and look["material_key"] is None and look["warning"], look


@needs_engine
def test_custom_stand_in_carries_catalog_mass_into_the_assembly(tmp_path):
    doc = _call("new_part", {"name": "lipo_stand_in", "fresh": True})["doc_id"]
    _call("add_features", {"doc_id": doc, "ops": [
        {"type": "box", "name": "Pack", "params": {"length": 60, "width": 30, "height": 30}}]})
    out = _call("set_material", {"doc_id": doc, "material": {
        "name": "LiPo 4S 850mAh", "mass_g": 107, "color": [0.1, 0.1, 0.11]}})
    assert out["ok"] and out["custom_material"] and out["target_mass_g"] == 107, out
    assert out["material_key"].startswith("custom:lipo 4s 850mah;rho="), out
    part = _call("measure_part", {"doc_id": doc})
    assert part["mass"]["mass_g"] == pytest.approx(107, rel=1e-4), part
    assert part["mass"]["mass_known"] is True and "warnings" not in part, part
    fea = _call("run_fea_static", {"doc_id": doc, "fixtures": ["bottom"],
                                   "loads": [{"face": "top", "force": [0, 0, -10]}]})
    assert fea["ok"] is False, fea
    path = _call("save_part", {"doc_id": doc, "path": str(tmp_path / "lipo.step+")})["path"]
    asm = _call("new_assembly", {"name": "lipo_asm"})["doc_id"]
    for x in (0, 100):
        assert _call("asm_add_component", {"doc_id": asm, "path": path, "at": [x, 0, 0]})["ok"]
    total = _call("measure_part", {"doc_id": asm})
    assert total["mass"]["mass_g"] == pytest.approx(214, rel=1e-4), total
    assert total["mass"]["mass_known"] is True, total
    for name, key in [("FR-4", "fr4_bgm301_laminate"), ("PAHT-CF", "paht_cf_bambu")]:
        assert _key(name) == key


# ------------------------------------- live drone rollup: stand-ins and component materials

def test_unweighed_component_warnings_name_the_component_and_the_fix():
    from services.mcp.cad_eval_tools import _mass_basis, _mass_warnings

    mass = {"mass_g": 21.8, "mass_complete": False,
            "material": {"mixed": True, "source": "per_body"},
            "bodies": [
                {"body_id": 1, "mass_g": 21.8, "component": {"id": "k1", "name": "pcb"},
                 "material": {"key": "fr4_bgm301_laminate", "density_g_cm3": 1.89,
                              "source": "component_material", "density_known": True}},
                {"body_id": 2, "mass_g": None, "weighed": False,
                 "component": {"id": "k3", "name": "lipo"},
                 "material": {"density_g_cm3": None, "source": "none"}},
            ],
            "unweighed": [{"body_id": 2, "volume_mm3": 54900.0,
                           "component": {"id": "k3", "name": "lipo"}}]}
    warnings = _mass_warnings(mass)
    [component] = [w for w in warnings if "component 'lipo' (k3)" in w]
    assert "NOT weighed" in component and "54.9 cm^3" in component
    assert "component='k3'" in component and "7.85" not in " ".join(warnings)
    _mass_basis(mass)
    assert mass["mass_known"] is False


@needs_engine
@pytest.mark.parametrize("name,key", [
    ("FR-4", "fr4_bgm301_laminate"), ("FR4", "fr4_bgm301_laminate"),
    ("fr4 pcb", "fr4_bgm301_laminate"), ("FR-4 PCB", "fr4_bgm301_laminate"),
    ("LiPo", "lipo_pack_tattu_850_4s"), ("lipo battery", "lipo_pack_tattu_850_4s"),
    ("Li-Po", "lipo_pack_tattu_850_4s"), ("lipo battery pack", "lipo_pack_tattu_850_4s"),
    ("lithium polymer", "lipo_pack_tattu_850_4s"),
])
def test_live_material_spellings_resolve(name, key):
    assert _key(name) == key


@needs_engine
def test_drone_rollup_never_weighs_a_stand_in_as_steel(tmp_path):
    """Live demo (image 297d96b0e): the PCB part had FR-4, the LiPo was a plain STEP stand-in.
    measure_part on the assembly weighed the STEP as 7.85 g/cm^3 steel (486 g instead of
    ~240 g) and set_material("LiPo battery") on the assembly answered ok but changed nothing."""
    pcb = _call("new_part", {"name": "pcb", "fresh": True})["doc_id"]
    _call("add_features", {"doc_id": pcb, "ops": [
        {"type": "box", "name": "Board", "params": {"length": 36, "width": 36, "height": 1.6}}]})
    assert _call("set_material", {"doc_id": pcb, "material": "fr4 pcb"})["density_known"]
    pcb_path = _call("save_part", {"doc_id": pcb, "path": str(tmp_path / "pcb.step+")})["path"]
    lipo = _call("new_part", {"name": "lipo", "fresh": True})["doc_id"]
    _call("add_features", {"doc_id": lipo, "ops": [
        {"type": "box", "name": "Pack", "params": {"length": 60, "width": 30, "height": 30.5}}]})
    step = _call("export_part", {"doc_id": lipo, "path": str(tmp_path / "lipo.step")})
    assert step["ok"], step
    asm = _call("new_assembly", {"name": "drone", "fresh": True})["doc_id"]
    assert _call("asm_add_component", {"doc_id": asm, "path": pcb_path})["ok"]
    added = _call("asm_add_component", {"doc_id": asm, "path": step["path"], "at": [0, 0, 20]})
    assert added["ok"], added
    pcb_g = 36 * 36 * 1.6 * 1.89e-3

    before = _call("measure_part", {"doc_id": asm})
    mass = before["mass"]
    assert mass["mass_g"] == pytest.approx(pcb_g, rel=1e-4), before  # no steel invented
    assert mass["mass_known"] is False and mass["mass_complete"] is False, before
    assert any("component 'lipo'" in w and "NOT weighed" in w for w in before["warnings"]), before

    refused = _call("set_material", {"doc_id": asm, "material": "LiPo battery"})
    assert refused["ok"] is False and "component=" in refused["error"], refused
    assert "lipo" in refused["error"], refused

    out = _call("set_material", {"doc_id": asm, "material": "LiPo battery",
                                 "component": "lipo"})
    assert out["ok"] and out["material_key"] == "lipo_pack_tattu_850_4s", out
    assert out["appearance_source"] == "material", out
    after = _call("measure_part", {"doc_id": asm})
    lipo_g = 60 * 30 * 30.5 * 1.95e-3
    assert after["mass"]["mass_g"] == pytest.approx(pcb_g + lipo_g, rel=1e-4), after
    assert after["mass"]["mass_known"] is True and "unweighed" not in after["mass"], after

    # A catalog-mass stand-in on the component weighs exactly that.
    custom = _call("set_material", {"doc_id": asm, "component": "lipo", "material": {
        "name": "Tattu 4S 850", "mass_g": 107}})
    assert custom["ok"] and custom["target_mass_g"] == 107, custom
    total = _call("measure_part", {"doc_id": asm})
    assert total["mass"]["mass_g"] == pytest.approx(pcb_g + 107, rel=1e-4), total


@needs_engine
def test_material_look_follows_the_material_unless_explicit():
    doc = _call("new_part", {"name": "look_probe", "fresh": True})["doc_id"]
    _call("add_features", {"doc_id": doc, "ops": [
        {"type": "box", "name": "Plate", "params": {"length": 40, "width": 40, "height": 2}}]})
    # Live: a "carbon fibre plate" rendered the default steel-blue.
    out = _call("set_material", {"doc_id": doc, "material": "carbon fibre plate"})
    assert out["ok"] and out["appearance_source"] == "material", out
    assert max(out["appearance"]["color"]) < 0.1, out
    tree = cb.call("doc_tree", {"doc_id": doc})["tree"]
    assert not tree.get("appearances"), tree  # derived by the engine, nothing stored
    # A custom stand-in named like a family takes that family's look.
    custom = _call("set_material", {"doc_id": doc, "material": {
        "name": "carbon fibre plate", "density_g_cm3": 1.6}})
    assert custom["ok"] and custom["appearance_source"] == "material", custom
    assert max(custom["appearance"]["color"]) < 0.1, custom
    # A look an older set_material stored for the previous material is not a user choice.
    cb.call("doc_apply_ops", {"doc_id": doc, "ops": [
        {"op": "set_material", "key": "aluminum_6061_t6"},
        {"op": "set_appearance", "id": "b1", **cc._APPEARANCE_PRESETS["aluminum"]}]})
    pla = _call("set_material", {"doc_id": doc, "material": "PLA"})
    assert pla["ok"] and "appearance_kept_explicit" not in pla, pla
    assert not cb.call("doc_tree", {"doc_id": doc})["tree"].get("appearances")
    # An explicit colour is the user's: kept across a material change.
    red = _call("set_material", {"doc_id": doc, "material": {"color": [0.9, 0.1, 0.1]}})
    assert red["ok"] and red["appearance_source"] == "explicit", red
    brass = _call("set_material", {"doc_id": doc, "material": "C360"})
    assert brass["appearance_kept_explicit"] == ["b1"], brass
    stored = cb.call("doc_tree", {"doc_id": doc})["tree"]["appearances"]["b1"]
    stored = stored["color"] if isinstance(stored, dict) else stored
    assert stored == pytest.approx([0.9, 0.1, 0.1]), stored

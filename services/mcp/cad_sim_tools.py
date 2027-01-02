"""CAD simulation MCP tools (split out of cad_tools.py): run_fea_* + run_cfd_*."""

from __future__ import annotations

from mcp.server.fastmcp import FastMCP  # noqa: F401 — register signature
from typing import Optional
from typing import Union
import contextvars
import copy
import inspect
import json
import math
import os
import re
import signal
import time

from . import fea_sensitivity, sim_setup as _setup
from services.sim import loose_elements, part_movement
from .cad_doc_tools import _engine_reply_failure
from .cad_motion_tools import _clone_detached
from .cad_common import (
    CoreError,
    archive_before_write,
    coerce_json_or_repr,
    require_list,
    require_mapping,
    resolve_agent_path,
    _autosave_all_open,
    _canonical_material_keys,
    _material_placeholder,
    material_thermal_props,
    _doc,
    _dumps,
    _err,
    _handoff_doc_name,
    _merge_face_sets,
    _persist_study,
    _resolve_face_points,
    _resolve_material_name,
    _resolve_material,
    _as_face_query,
    _sid_match,
    _start_job,
    collect_durable,
    collect_durable_terminal,
    register_durable_collector,
    register_durable_terminal,
    solve_durable_or_handoff,
    _tmp,
    _SID_RE,
    _inline_budget_s,
    cb,
)
from services.sim import jobs as simjobs
from services.sim import mesh_remedy as _mesh_remedy
from . import cad_common as _cad_jobs


# ------------------------------------------------------- boundary-condition dialect (live fix)
# Measured 2026-07-28, one static-FEA task, claude-sonnet-4-5 — FOUR distinct rejections, every
# one of them a setup the solver fully supports written in a shape the tool didn't read:
#   loads=[{"face": q, "type":"force", "magnitude":200, "direction":[1,0,0]}]
#       -> "load needs 'force':[x,y,z] or 'pressure':<MPa>"   — the SAME vector, polar form.
#   fixtures=[{"faces":["the planar face at Z=0"], ...}], loads=[{"faces":[...], ...}]
#       -> "each load needs a 'face' query"                   — the plural key.
#   loads=[{"face":"Fb7fb00", "force":[0,-2000,0]}]
#       -> "the grammar is TOKENS, not prose"                 — a real face sid it already had.
#   run_fea_static(..., mesh_fineness="coarse")                — run_cfd_accurate's preset word.
# All four are EXACT, lossless conversions, so they are normalized here at the tool boundary,
# before any study payload is built. This is semantic normalization, not argument-NAME aliasing:
# name aliases live only in services/agent/arg_reconciliation.py.

# mesh_fineness keyword <-> number. The words are run_cfd_accurate's / services/sim/foam_case.py
# preset vocabulary (coarse/medium/fine), which is why a model reaches for them here too; 0.5 is
# this file's own default, so "medium" is a no-op rather than a new behaviour.
_FINENESS_WORDS = {
    "coarsest": 0.1,
    "very_coarse": 0.1,
    "verycoarse": 0.1,
    "coarse": 0.25,
    "low": 0.25,
    "draft": 0.25,
    "medium": 0.5,
    "normal": 0.5,
    "default": 0.5,
    "standard": 0.5,
    "moderate": 0.5,
    "fine": 0.75,
    "high": 0.75,
    "finest": 1.0,
    "very_fine": 1.0,
    "veryfine": 1.0,
}

# Signed-axis spellings a model writes instead of a 3-vector `direction`. parse_side's
# convention (core/doc/picks.cpp): Chudware is Z-up, so up=+Z / down=-Z.
_AXIS_DIRS = {
    "+x": (1.0, 0.0, 0.0),
    "x": (1.0, 0.0, 0.0),
    "-x": (-1.0, 0.0, 0.0),
    "+y": (0.0, 1.0, 0.0),
    "y": (0.0, 1.0, 0.0),
    "-y": (0.0, -1.0, 0.0),
    "+z": (0.0, 0.0, 1.0),
    "z": (0.0, 0.0, 1.0),
    "-z": (0.0, 0.0, -1.0),
    "up": (0.0, 0.0, 1.0),
    "down": (0.0, 0.0, -1.0),
}

_BC_SHAPE_HELP = (
    'accepted shapes: {"face": <query>, "force": [fx,fy,fz]} (N, world XYZ), '
    '{"face": <query>, "pressure": <MPa>}, or the polar form '
    '{"face": <query>, "magnitude": <N>, "direction": [dx,dy,dz]}. '
    'A force may add "at": [x,y,z] (mm, the point it acts at when that is off the face) and '
    '"moment": [mx,my,mz] (N*mm). '
    '"faces": [<query>, ...] is accepted as the plural of "face", and the '
    "unit-suffixed spelling of the SAME quantity is read as the canonical key "
    '("face_query"->face, "magnitude_n"/"force_n"->magnitude, '
    '"pressure_mpa"->pressure, "temperature_c"->temperature).'
)

# ------------------------------------------------------- boundary-condition ITEM KEYS (live fix)
# Measured 2026-07-29, sim suite, claude-sonnet-4-5 (general lane). VERBATIM load entry:
#   {"name":"tip_load","face_query":"the opposite end face","type":"force",
#    "magnitude_n":500,"direction":[0,0,-1]}
#       -> "each load needs a 'face' query" ... next to an accepted-shapes list that ALREADY
#          contains the polar magnitude+direction form the model used. The SHAPE was supported
#          (_polar_to_force); only the two KEY SPELLINGS missed.
# Both renames are lossless and stay inside one quantity:
#   face_query  -> face       a face QUERY is exactly what `face` holds; there is one
#                             selection slot in a BC item, so no other reading exists.
#   magnitude_n -> magnitude  the `_n` is the UNIT the accepted shape already documents
#                             ('"magnitude": <N>'), i.e. the SAME scalar in the SAME newtons.
# Aliasing across a quantity/unit BOUNDARY is deliberately NOT done anywhere in this file —
# see services/agent/arg_reconciliation.QUANTITY_MISMATCH for why (a millimetre size is
# never mapped onto the dimensionless mesh_fineness). run_fea_static and run_fea_contact
# answer that mismatch the other way, by taking a REAL `mesh_size_mm` parameter (an exact
# element size, mutually exclusive with the dial); the refusal still stands for every tool
# that only has the dial. Every rename here is echoed in the tool's
# `interpreted` channel, so the model can see what its key was read as.

# A raw geometry query has no `face`/`faces` wrapper key and is passed through unchanged,
# e.g. {"of":"face","side":"bottom"} or {"kind":"face","surf":"plane",...}. Once a dict
# carries a face-reference wrapper, every sibling is a BC field and is checked below.

# The canonical keys a fixtures/loads/hot_faces/cold_faces item may carry, i.e. exactly the
# keys the solver payload builders below and in run_fea_thermal actually READ.
_BC_ITEM_KEYS = frozenset(
    {
        "face",
        "faces",
        "type",
        "force",
        "pressure",
        "magnitude",
        "direction",
        "temperature",
        "flux_w_m2",
        "h_w_m2k",
        "t_amb_c",
        "schedule",
        "dofs",
        "stiffness_n_mm",
        "at",
        "moment",
    }
)

# Purely-cosmetic item labels ("name":"tip_load" in the live payload). They name the load for
# a reader and can never change what the solver computes, so they ride along instead of
# turning an otherwise-correct entry into a refusal. Same closed-list discipline as
# arg_reconciliation.DESCRIPTIVE_ARGS: nothing that could carry geometry, a quantity or a unit.
_BC_ITEM_LABELS = frozenset(
    {"name", "label", "comment", "note", "notes", "description", "title", "caption"}
)

# Normalised (lower, no _ - or space) supplied key -> canonical item key.
_ITEM_KEY_ALIASES: dict[str, str] = {
    # --- the face-reference slot. A BC item has exactly ONE selection slot, so any spelling
    # of "which surface this applies to" is unambiguous HERE.
    "facequery": "face",
    "faceref": "face",
    "facesel": "face",
    "faceselector": "face",
    "facesid": "face",
    "targetface": "face",
    "surface": "face",
    "on": "face",
    "onface": "face",
    "appliedto": "face",
    "facesquery": "faces",
    "facequeries": "faces",
    "facerefs": "faces",
    "faceslist": "faces",
    "surfaces": "faces",
    "targetfaces": "faces",
    # --- the scalar magnitude. `_n` / `newtons` is the unit the accepted shape already
    # states, so these are the SAME quantity, not a conversion.
    "magnituden": "magnitude",
    "magnitudenewtons": "magnitude",
    "forcen": "magnitude",
    "forcenewtons": "magnitude",
    "forcemagnitude": "magnitude",
    "forcemagnituden": "magnitude",
    "loadn": "magnitude",
    "loadmagnitude": "magnitude",
    # --- pressure / temperature / flux / film coefficient: unit-suffixed spellings of the
    # unit this tool already documents (MPa, °C, W/m², W/m²K).
    "pressurempa": "pressure",
    "temperaturec": "temperature",
    "temperaturedegc": "temperature",
    "tempc": "temperature",
    "temp": "temperature",
    "flux": "flux_w_m2",
    "heatflux": "flux_w_m2",
    "heatfluxwm2": "flux_w_m2",
    "h": "h_w_m2k",
    "htc": "h_w_m2k",
    "htcwm2k": "h_w_m2k",
    "filmcoefficient": "h_w_m2k",
    "convectioncoefficient": "h_w_m2k",
    "tamb": "t_amb_c",
    "tambientc": "t_amb_c",
    "ambienttemperature": "t_amb_c",
    "ambienttempc": "t_amb_c",
    # --- direction / kind. DELIBERATELY EXCLUDED: `axis` (an axis is unsigned, a direction is
    # signed) and `load_type` (run_fea_fatigue's top-level load_type names the cyclic SPECTRUM
    # "reversed"/"zero_based", a different thing from a BC kind — so it stays a refusal).
    "directionvector": "direction",
    "dir": "direction",
    "forcedirection": "direction",
    "loaddirection": "direction",
    "kind": "type",
    "bctype": "type",
    "fixturetype": "type",
    "constrainttype": "type",
}

_FACE_REF_NORMS = frozenset(
    {"face", "faces"}
    | {n for n, c in _ITEM_KEY_ALIASES.items() if c in ("face", "faces")}
)

# A dict with no face reference can still plainly be a boundary-condition wrapper: the
# malformed live load carried type/magnitude/direction but omitted only its face. Detect those
# shapes so they receive the face-reference diagnostic instead of being mistaken for a raw
# geometry query. `kind="face"` remains a raw query; kind/type alone is a wrapper only when its
# value names a boundary-condition kind.
_BC_WRAPPER_TYPES = frozenset(
    {
        "fixed",
        "clamped",
        "encastre",
        "roller",
        "force",
        "pressure",
    }
)


def _is_bc_wrapper(entry: dict) -> bool:
    norms = {_norm_key(key) for key in entry}
    if norms & _FACE_REF_NORMS:
        return True
    for norm in norms:
        canon = _ITEM_KEY_ALIASES.get(norm, _CANON_ITEM_BY_NORM.get(norm))
        if canon not in (None, "face", "faces", "type", "at"):
            return True
    for key, value in entry.items():
        norm = _norm_key(key)
        canon = _ITEM_KEY_ALIASES.get(norm, _CANON_ITEM_BY_NORM.get(norm))
        if canon == "type" and str(value).strip().lower() in _BC_WRAPPER_TYPES:
            return True
    return False


# Face-RELATIVE direction words. See _norm_direction: these are REFUSED, not resolved.
_FACE_RELATIVE_DIRS = frozenset(
    {
        "normal",
        "facenormal",
        "normaltoface",
        "surfacenormal",
        "alongnormal",
        "alongthenormal",
        "perpendicular",
        "perpendiculartoface",
        "inward",
        "inwards",
        "outward",
        "outwards",
        "intoface",
        "intotheface",
        "outofface",
    }
)


def _norm_key(name) -> str:
    """Fold a dict key for matching: case / underscore / dash / space are noise."""
    return str(name).lower().replace("_", "").replace("-", "").replace(" ", "")


_CANON_ITEM_BY_NORM = {_norm_key(k): k for k in _BC_ITEM_KEYS}
_CANON_LABEL_BY_NORM = {_norm_key(k): k for k in _BC_ITEM_LABELS}


def _finite_float(value, where: str) -> float:
    """A real finite scalar, with the public argument named in the error."""
    if isinstance(value, bool):
        raise ValueError(f"{where} must be a finite number, got {value!r}.")
    try:
        out = float(value)
    except (TypeError, ValueError):
        raise ValueError(f"{where} must be a finite number, got {value!r}.") from None
    if not math.isfinite(out):
        raise ValueError(f"{where} must be finite, got {value!r}.")
    return out


def _positive_int(value, where: str) -> int:
    """A strictly-positive integer; do not silently truncate 3.7 to 3."""
    if isinstance(value, bool):
        raise ValueError(f"{where} must be a positive integer, got {value!r}.")
    try:
        out = int(value)
    except (TypeError, ValueError, OverflowError):
        raise ValueError(
            f"{where} must be a positive integer, got {value!r}."
        ) from None
    try:
        exact = float(value)
    except (TypeError, ValueError, OverflowError):
        exact = float(out)
    if out <= 0 or not math.isfinite(exact) or exact != out:
        raise ValueError(f"{where} must be a positive integer, got {value!r}.")
    return out


_MATERIAL_INPUT_KEY_NORMS = frozenset(
    {
        "name",
        "e",
        "empa",
        "youngsmodulusmpa",
        "youngmodulusmpa",
        "elasticmodulusmpa",
        "nu",
        "poisson",
        "poissonsratio",
        "poissonratio",
        "yieldmpa",
        "yieldstrengthmpa",
        "sigmaympa",
        "densitygcm3",
        "density",
        "rhogcm3",
        "ultimatempa",
        "endurancempa",
        "conductivitywmk",
        "kwmk",
        "cpjkgk",
        "alphaperk",
    }
)

_THERMAL_MATERIAL_KEYS = {
    "conductivitywmk": "conductivity_w_mk",
    "kwmk": "conductivity_w_mk",
    "cpjkgk": "cp_j_kgk",
}


def _canonical_thermal_material_keys(material: dict) -> dict:
    """Canonicalize the thermal fields without invoking mechanical-property validation."""
    mechanical = _canonical_material_keys(material)
    out: dict = {}
    aliased: dict = {}
    for key, value in mechanical.items():
        canon = _THERMAL_MATERIAL_KEYS.get(_norm_key(key))
        if canon is None:
            out[key] = value
        elif key == canon:
            out[canon] = value
        else:
            aliased[canon] = value
    for canon, value in aliased.items():
        out.setdefault(canon, value)
    return out


def _applied_materials_per_body(doc_id: str, bodies: list, chosen: dict) -> Optional[dict]:
    """{STEP solid ordinal: material} from what is applied to each body, `chosen` first.

    None when nothing is chosen and one material covers every body.
    """
    mass = cb.call("eval_mass", {"doc_id": doc_id})
    if not chosen and not (mass.get("material") or {}).get("mixed"):
        return None
    applied = {row["body_id"]: row for row in mass.get("bodies") or []}
    per_body: dict = dict(chosen)
    unset: list = []
    for body in bodies:
        material = (applied.get(body.get("body_id")) or {}).get("material") or {}
        ordinals = body.get("source_ordinals")
        if not ordinals:
            return None
        ordinals = [str(ordinal) for ordinal in ordinals if str(ordinal) not in chosen]
        if not ordinals:
            continue
        if not material.get("key") or material.get("source") == "default":
            unset.append(str(body.get("name") or body.get("body_id")))
        for ordinal in ordinals:
            per_body[ordinal] = material.get("key")
    if unset:
        raise ValueError(
            f"no material is set on {', '.join(unset)}; set_material(...) on each, or pass "
            'material={"per_body": {"1": ...}, "default": ...}')
    return per_body


def _material_for_doc(material, doc_id: str, notes: list, bodies: Optional[list] = None):
    """Use the applied document material when no explicit material was supplied.

    A study that can hold one material per body passes `bodies` and gets each body's own,
    also for the bodies an explicit per_body without a default leaves out.
    """
    raw = coerce_json_or_repr(material)
    chosen = raw.get("per_body") if isinstance(raw, dict) and set(raw) == {"per_body"} else None
    if material is not None and not (chosen and isinstance(chosen, dict)):
        return material
    chosen = {str(ordinal): value for ordinal, value in (chosen or {}).items()}
    if bodies and len(bodies) > 1:
        per_body = _applied_materials_per_body(doc_id, bodies, chosen)
        if per_body is not None:
            applied = [f"{ordinal} {key!r}" for ordinal, key in per_body.items()
                       if ordinal not in chosen]
            if applied:
                notes.append("material: used the material applied to each body: "
                             + ", ".join(applied))
            return {"per_body": per_body}
    if material is not None:
        return material
    from services.verify.battery import _applied_material_key
    key, why = _applied_material_key(doc_id)
    if why:
        raise ValueError(why)
    if key is None:
        raise ValueError("No material is applied to the document. Assign a material or "
                         "pass material= explicitly before running FEA.")
    if _material_placeholder(doc_id):
        notes.append(f"material: none was set on this part, so the solve used the placeholder "
                     f"{key!r} every new part starts with; set_material(...) on the part (or "
                     f"pass material=) for a result that describes the real part")
    else:
        notes.append(f"material: used the part's applied material {key!r}")
    return key


_DIRECTIONAL_NUMBERS = ("E1_mpa", "E2_mpa", "E3_mpa", "G12_mpa", "G23_mpa", "G13_mpa", "nu12", "nu13", "nu23", "density_g_cm3")


def _directional_material(raw: dict, analysis: str) -> dict:
    """A material that is stiffer in some directions, as run_fea_static and run_fea_modal take it."""
    if analysis not in ("static", "modal"):
        raise ValueError("A material with E1_mpa and so on works in run_fea_static, run_fea_modal and run_fea_frequency_response only.")
    unknown = [k for k in raw if k not in (*_DIRECTIONAL_NUMBERS, "axis1", "axis3", "strength_mpa", "name")]
    missing = [k for k in (*_DIRECTIONAL_NUMBERS, "axis1", "axis3") if raw.get(k) is None]
    if unknown or missing:
        raise ValueError("A material with E1_mpa takes exactly " + ", ".join((*_DIRECTIONAL_NUMBERS, "axis1", "axis3")) + ", a name and strength_mpa."
                         + (f" Missing: {', '.join(missing)}." if missing else "") + (f" Unknown: {', '.join(unknown)}." if unknown else "")
                         + " It has no yield strength, because one number cannot hold in every direction: strength_mpa has one for each.")
    mat = {k: _finite_float(raw[k], f"material.{k}") for k in _DIRECTIONAL_NUMBERS}
    for key in ("axis1", "axis3"):
        axis = raw[key]
        if not isinstance(axis, (list, tuple)) or len(axis) != 3:
            raise ValueError(f"material.{key} must be a direction [x, y, z] of the part.")
        mat[key] = [_finite_float(v, f"material.{key}") for v in axis]
    for key, value in mat.items():
        if key.endswith("_mpa"):
            _setup.check_material_units({"E_mpa": value})
    _setup.check_material_units(mat)
    if raw.get("strength_mpa") is not None:
        strengths = raw["strength_mpa"]
        if not isinstance(strengths, dict) or not strengths or any(k not in ("1", "2", "3", "12", "23", "13") for k in strengths):
            raise ValueError('material.strength_mpa is an object with any of "1", "2", "3", "12", "23" and "13", as in {"13": 2.1, "23": 1.2}.')
        mat["strength_mpa"] = {k: _finite_float(v, f"material.strength_mpa.{k}") for k, v in strengths.items()}
        if min(mat["strength_mpa"].values()) <= 0.0:
            raise ValueError("Each number in material.strength_mpa must be above 0.")
    if raw.get("name"):
        mat["name"] = str(raw["name"])
    return mat


def _resolve_study_material(
    material, analysis: str, *, conductivity_w_mk=None, specific_heat_j_kgk=None,
    assumptions=None,
) -> dict:
    """Resolve a material and enforce only the properties the selected physics consumes."""
    raw = coerce_json_or_repr(material)
    if isinstance(raw, dict):
        # `plasticity` is a LAW, not a property, and only two studies solve it. Naming
        # it here means a caller that put it in the material dict — or aimed it at
        # modal/buckling/thermal/fatigue, where it would be an elastic answer under a
        # plastic label — is told where it belongs instead of reading a generic
        # unsupported-property list.
        if any(_norm_key(k) == "plasticity" for k in raw):
            raise ValueError(
                "material.plasticity is not a material property and is not accepted in "
                "the material dict. Small-strain J2 plasticity is a parameter of the "
                "STATIC and CONTACT solvers only: pass "
                'plasticity={"yield_mpa": 276, "hardening_mpa": 1200} to '
                "run_fea_static or run_fea_contact. It is refused for modal "
                "(eigenvalues linearize about an unstressed state, so they stay "
                "elastic), buckling (a critical multiplier is defined only for a "
                "linear pre-buckling response), thermal (no stress to bound) and "
                "fatigue (its S-N curves are nominal-elastic-stress curves)."
            )
        if analysis in ("static", "modal") and "per_body" in raw:
            unknown = [k for k in raw if k not in ("per_body", "default")]
            if unknown:
                raise ValueError(
                    f"material has unsupported properties {unknown!r}; refusing to ignore them. "
                    "A per-body material accepts only per_body and default."
                )
            per_body = raw["per_body"]
            if not isinstance(per_body, dict):
                raise ValueError(
                    "material.per_body must be an object mapping one-based STEP solid ordinals "
                    "to material names or property objects."
                )
            resolved: dict = {}
            for ordinal, value in per_body.items():
                key = str(ordinal)
                if re.fullmatch(r"[1-9][0-9]*", key) is None:
                    raise ValueError(
                        f"material.per_body key {ordinal!r} must be a one-based STEP solid ordinal."
                    )
                if key in resolved:
                    raise ValueError(f"material.per_body repeats body ordinal {key}.")
                leaf = coerce_json_or_repr(value)
                if isinstance(leaf, dict) and "per_body" in leaf:
                    raise ValueError(
                        f"material.per_body[{key}] must be a material name or property object, "
                        "not another per_body assignment."
                    )
                try:
                    resolved[key] = _resolve_study_material(leaf, analysis)
                except ValueError as exc:
                    raise ValueError(
                        f"body {key}: {exc} For this body alone: "
                        f'material={{"per_body": {{"{key}": {{...}}}}}}; bodies left out keep '
                        "their applied material.") from exc
            out = {"per_body": resolved}
            if "default" in raw:
                leaf = coerce_json_or_repr(raw["default"])
                if isinstance(leaf, dict) and "per_body" in leaf:
                    raise ValueError(
                        "material.default must be a material name or property object, "
                        "not another per_body assignment."
                    )
                out["default"] = _resolve_study_material(leaf, analysis)
            elif not resolved:
                raise ValueError("material.per_body is empty and no default material was supplied.")
            return out
        if "E1_mpa" in raw:
            return _directional_material(raw, analysis)
        unknown = [k for k in raw if _norm_key(k) not in _MATERIAL_INPUT_KEY_NORMS]
        if unknown:
            raise ValueError(
                f"material has unsupported properties {unknown!r}; refusing to ignore them. "
                "Use E_mpa, nu, density_g_cm3, yield_mpa, ultimate_mpa, endurance_mpa, "
                "conductivity_w_mk/k_w_mk, cp_j_kgk, or alpha_per_k."
            )

    thermal = analysis in ("thermal_steady", "thermal_transient")
    explicit = isinstance(raw, dict)
    if thermal:
        resolved = raw if explicit else _resolve_material_name(raw)
        mat = _canonical_thermal_material_keys(resolved)
        props, inferred = material_thermal_props(mat.get("name") or raw) if not explicit else ({}, [])
        used = set()
        if conductivity_w_mk is not None:
            mat["conductivity_w_mk"] = conductivity_w_mk
        elif not explicit and mat.get("conductivity_w_mk") is None:
            mat["conductivity_w_mk"] = props.get("conductivity_w_mk")
            used.add("conductivity_w_mk")
        if analysis == "thermal_transient":
            if specific_heat_j_kgk is not None:
                mat["cp_j_kgk"] = specific_heat_j_kgk
            elif not explicit and mat.get("cp_j_kgk") is None:
                mat["cp_j_kgk"] = props.get("cp_j_kgk")
                used.add("cp_j_kgk")
        if assumptions is not None:
            assumptions.extend(item for item in inferred if item["property"] in used)
        laminate = "laminate" in str(mat.get("constitutive_model", ""))
        if laminate and assumptions is not None and mat.get("conductivity_w_mk") is not None:
            assumptions.append({"property": "conductivity_w_mk", "value": mat["conductivity_w_mk"],
                                "source": "caller",
                                "note": "used as the same in every direction; a laminate's is not"})
        if mat.get("conductivity_w_mk") is None:
            raise ValueError(
                f"Material {mat.get('name') or raw!r} has no recorded thermal conductivity. Pass conductivity_w_mk"
                + (": a laminate conducts far better along its fibers than through its thickness, so use the "
                   "supplier's value for the direction the heat flows." if laminate else "."))
    else:
        mat = _resolve_material(raw)

    required_by_analysis = {
        "static": ("E_mpa", "nu", "yield_mpa"),
        "buckling": ("E_mpa", "nu"),
        "fatigue": ("E_mpa", "nu", "yield_mpa", "ultimate_mpa", "endurance_mpa"),
        "modal": ("E_mpa", "nu", "density_g_cm3"),
        "thermal_steady": ("conductivity_w_mk",),
        "thermal_transient": ("density_g_cm3", "conductivity_w_mk", "cp_j_kgk"),
    }
    for key in required_by_analysis.get(analysis, ()):
        value = _finite_float(mat.get(key), f"material.{key}")
        if key != "nu" and value <= 0.0:
            raise ValueError(
                f"{analysis} requires material.{key} > 0, got {mat.get(key)!r}. "
                "Choose a material carrying that property or pass it explicitly."
            )
        mat[key] = value
    _setup.check_material_units(mat)
    return mat


def _canon_item_keys(e: dict, where: str, notes: Optional[list] = None) -> dict:
    """Rename a boundary-condition wrapper's key spellings onto the canonical ones.

    A wrapper normally carries a face reference, but a malformed wrapper can omit only that
    slot while still carrying unmistakable BC fields such as force, magnitude or temperature.
    Those entries are canonicalized too so the caller receives the missing-face contract.
    Raw geometry query / query-result match dicts are handed to the engine grammar verbatim.

    There is no catch-all: a key that is neither canonical, a known spelling, nor a cosmetic
    label is REFUSED naming the real vocabulary. Silently dropping it would hide a setting the
    caller believed it had applied, which is exactly the failure mode this file exists to
    prevent."""
    if not _is_bc_wrapper(e):
        return e
    out: dict = {}
    renamed: list = []
    for k, v in e.items():
        if k in _BC_ITEM_KEYS or k in _BC_ITEM_LABELS:
            out[k] = v
            continue
        norm = _norm_key(k)
        label = _CANON_LABEL_BY_NORM.get(norm)
        if label is not None:
            if label in out:
                raise ValueError(f"{where}: duplicate descriptive key {k!r}/{label!r}.")
            out[label] = v
            renamed.append(f"{k!r} as {label!r}")
            continue
        canon = _ITEM_KEY_ALIASES.get(norm, _CANON_ITEM_BY_NORM.get(norm))
        if canon is None:
            raise ValueError(
                f"{where}: unknown key {k!r} in this boundary-condition entry — it is not a "
                f"spelling of any accepted key, and guessing would run a load you did not "
                f"ask for. Accepted keys: {sorted(_BC_ITEM_KEYS)} (plus an optional "
                f"descriptive {sorted(_BC_ITEM_LABELS)}). " + _BC_SHAPE_HELP
            )
        if canon in e or canon in out:
            other = e[canon] if canon in e else out[canon]
            raise ValueError(
                f"{where}: {k!r} is another spelling of {canon!r} and BOTH were given "
                f"({v!r} vs {other!r}) — that is ambiguous. Pass exactly one."
            )
        out[canon] = v
        renamed.append(f"{k!r} as {canon!r}")
    if not renamed:
        return e
    if notes is not None:
        notes.append(f"{where}: read " + ", ".join(renamed))
    return out


def _interpreted(out: dict, notes: list) -> dict:
    """Echo BC key renames onto a SUCCESSFUL result under `interpreted`.

    A rename the model cannot see is a rename it keeps re-learning: it wrote `magnitude_n`,
    got a stress number back, and has no way to know the canonical key is `magnitude`. Only
    attached when something was actually rewritten, so a canonical call's payload is
    byte-identical to what it was before."""
    if notes:
        out["interpreted"] = list(notes)
    return out


def _norm_fineness(value, arg_name: str = "mesh_fineness") -> float:
    """mesh_fineness as a finite 0..1 float, accepting documented preset words."""
    if isinstance(value, str):
        key = value.strip().lower().replace("-", "_").replace(" ", "_")
        if key in _FINENESS_WORDS:
            return _FINENESS_WORDS[key]
    try:
        out = _finite_float(value, arg_name)
    except ValueError:
        if isinstance(value, str):
            raise ValueError(
                f"{arg_name} must be a number 0..1 or one of "
                f"{sorted(set(_FINENESS_WORDS))} — got {value!r}."
            ) from None
        raise
    if not 0.0 <= out <= 1.0:
        raise ValueError(f"{arg_name} must be in 0..1, got {value!r}.")
    return out


def _advisor_params(learned_advisor: bool, advisor_max_dof: int) -> dict:
    """Validate the default-off Polyhedral-FEA advisor controls."""
    if not isinstance(learned_advisor, bool):
        raise ValueError("learned_advisor must be true or false")
    if isinstance(advisor_max_dof, bool) or not isinstance(advisor_max_dof, int):
        raise ValueError("advisor_max_dof must be a non-negative integer")
    if advisor_max_dof < 0 or advisor_max_dof > 0xFFFFFFFF:
        raise ValueError("advisor_max_dof must be from 0 through 4294967295")
    return {"learned_advisor": learned_advisor, "advisor_max_dof": advisor_max_dof}


def _shake_directions(given) -> list:
    """`excitation_dir` as one unit vector, or a list of two or three of them."""
    if given is None:
        return [0.0, 0.0, 1.0]
    if isinstance(given, str):
        if given.strip().lower() == "xyz":
            return [[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]]
        given = coerce_json_or_repr(given) if given.strip()[:1] in "[({" else given
    if isinstance(given, (list, tuple)) and given and not all(isinstance(v, (int, float)) for v in given):
        axes = [_norm_direction(d, "excitation_dir") for d in given]
        if len(axes) > 3:
            raise ValueError('excitation_dir takes one direction, or up to three that follow each other, as "xyz".')
        return axes if len(axes) > 1 else axes[0]
    return _norm_direction(given, "excitation_dir")


def _norm_direction(d, where: str) -> list:
    """A `direction` value -> a UNIT 3-vector. Normalizing first is the whole point: a
    non-unit direction must never silently scale the load magnitude. Zero length is an
    error, not a silent no-op force."""
    raw = d
    if isinstance(d, str):
        s = d.strip().lower()
        if s in _AXIS_DIRS:
            return list(_AXIS_DIRS[s])
        if _norm_key(s) in _FACE_RELATIVE_DIRS:
            # DELIBERATE REFUSAL, not a default. Live 2026-07-29 a load arrived as
            # {"face":"right face","force_n":1200,"direction":"normal"}. Two independent
            # reasons this cannot be resolved into a vector here, and neither is fixable by
            # picking an axis: (1) direction is normalized at the tool BOUNDARY, before any
            # face query is resolved, so there is no face normal in hand yet; (2) even with
            # the face resolved, "normal" does not say which SIGN — outward is tension,
            # inward is compression, opposite answers from the same input. Defaulting to an
            # axis would solve a different load and report success, so refuse and name the
            # two shapes that DO express a normal-acting load.
            raise ValueError(
                f"{where}: 'direction' {raw!r} is a FACE-RELATIVE word, not a vector, and it "
                "cannot be resolved here: directions are normalized before any face query is "
                "resolved, and 'normal' does not say which SIGN it means (outward = tension, "
                "inward = compression). Give an explicit vector 'direction': [dx,dy,dz] (any "
                "length; it is normalized) — query_geometry(<your face query>) reports the "
                "face `axis`, so you can copy it and choose the sign. For a load that acts "
                'along the face normal BY DEFINITION, use {"face": <query>, "pressure": '
                "<MPa>} (inward on the face) instead of a force."
            )
        d = coerce_json_or_repr(d)
    if isinstance(d, dict):
        if set(d) != {"x", "y", "z"}:
            raise ValueError(
                f"{where}: direction object must contain exactly x, y, z; got "
                f"{sorted(str(k) for k in d)}."
            )
        d = [d["x"], d["y"], d["z"]]
    if not isinstance(d, (list, tuple)) or len(d) != 3:
        raise ValueError(
            f"{where}: 'direction' must be [dx,dy,dz] (or one of "
            f"{sorted(_AXIS_DIRS)}), got {raw!r}."
        )
    comps = [_finite_float(x, f"{where}.direction[{i}]") for i, x in enumerate(d)]
    n = math.sqrt(sum(c * c for c in comps))
    if not math.isfinite(n) or n <= 1e-12:
        raise ValueError(
            f"{where}: 'direction' {raw!r} has zero length or a non-finite "
            "component — it cannot point anywhere. Give a real direction "
            "[dx,dy,dz] (any length; it is normalized), or drop "
            "magnitude/direction and pass "
            "force:[fx,fy,fz] directly."
        )
    return [c / n for c in comps]


def _split_face_list(e: dict, where: str) -> list:
    """Fan a plural `faces: [q1, q2]` entry out to one entry per face, siblings preserved."""
    if "faces" in e and "face" in e:
        raise ValueError(
            f"{where}: both 'face' and 'faces' were given ({e['face']!r} vs "
            f"{e['faces']!r}) — that is ambiguous. Pass exactly one: 'face' for "
            "a single query, 'faces' for a list."
        )
    key = "faces" if "faces" in e else ("face" if "face" in e else None)
    if key is None:
        return [e]
    v = e[key]
    if isinstance(v, str) and v.strip()[:1] in ("[", "{"):
        v = coerce_json_or_repr(v)
    if isinstance(v, (list, tuple)):
        if not v:
            raise ValueError(
                f"{where}: {key!r} is an empty list — there is nothing to apply "
                "this boundary condition to. Name at least one face query "
                "(query_geometry(...) or describe_part(doc_id) to find one)."
            )
        rest = {k: x for k, x in e.items() if k != key}
        if {"at", "moment", "mass_g"} & set(e):
            # One remote load or attached mass held by several faces (a bolt circle) is one
            # item: a copy per face would multiply it.
            return [{**rest, "face": list(v)}]
        return [{**rest, "face": f} for f in v]
    if key == "faces":
        rest = {k: x for k, x in e.items() if k != key}
        return [{**rest, "face": v}]
    return [e]


def _force_vector(value, where: str) -> list:
    if not isinstance(value, (list, tuple)) or len(value) != 3:
        raise ValueError(
            f"{where}: 'force' must be exactly [fx,fy,fz] in newtons, got {value!r}."
        )
    return [_finite_float(x, f"{where}.force[{i}]") for i, x in enumerate(value)]


def _polar_to_force(e: dict, where: str) -> dict:
    """Normalize one mechanical load without discarding contradictory or unused fields."""
    kind = str(e.get("type") or "").strip().lower().replace("-", "_")
    if kind in ("vector", "vector_force", "load"):
        kind = "force"
    if kind and kind not in ("force", "pressure"):
        raise ValueError(
            f"{where}: unsupported load type {e.get('type')!r}; use 'force' or "
            "'pressure'."
        )
    has_force = "force" in e
    has_pressure = "pressure" in e
    if has_force and has_pressure:
        raise ValueError(
            f"{where}: both 'force' and 'pressure' were supplied; pass exactly "
            "one because they are different load models."
        )
    if "direction" in e and e.get("magnitude") is None:
        raise ValueError(
            f"{where}: 'direction' is only meaningful with 'magnitude'; pass "
            "magnitude + direction or an explicit force vector."
        )

    if has_force:
        given = _force_vector(e["force"], where)
        if kind == "pressure":
            raise ValueError(
                f"{where}: type 'pressure' contradicts the supplied force vector."
            )
        if e.get("magnitude") is not None:
            mag = _finite_float(e["magnitude"], f"{where}.magnitude")
            if mag < 0.0:
                raise ValueError(
                    f"{where}: magnitude must be non-negative; put the sign in "
                    "the direction vector."
                )
            if "direction" in e:
                expected = [c * mag for c in _norm_direction(e["direction"], where)]
                tol = 1e-6 * max(1.0, abs(mag))
                if any(abs(a - b) > tol for a, b in zip(given, expected)):
                    raise ValueError(
                        f"{where}: 'force' {e['force']!r} disagrees with magnitude {mag:g} x "
                        f"direction {e['direction']!r} — pass one representation."
                    )
            else:
                nf = math.sqrt(sum(c * c for c in given))
                if abs(nf - mag) > 1e-6 * max(1.0, abs(mag)):
                    raise ValueError(
                        f"{where}: force magnitude {nf:g} disagrees with "
                        f"'magnitude' {mag:g}; pass one representation."
                    )
        out = {
            k: v
            for k, v in e.items()
            if k not in ("force", "magnitude", "direction", "type")
        }
        out["force"] = given
        return out

    if has_pressure:
        pressure = _finite_float(e["pressure"], f"{where}.pressure")
        if kind == "force":
            raise ValueError(
                f"{where}: type 'force' contradicts the supplied pressure."
            )
        if "direction" in e:
            raise ValueError(
                f"{where}: pressure acts along the face normal and takes no direction."
            )
        if e.get("magnitude") is not None:
            mag = _finite_float(e["magnitude"], f"{where}.magnitude")
            if abs(pressure - mag) > 1e-6 * max(1.0, abs(mag)):
                raise ValueError(
                    f"{where}: pressure {pressure:g} and magnitude {mag:g} "
                    "disagree; pass one representation."
                )
        out = {k: v for k, v in e.items() if k not in ("pressure", "magnitude", "type")}
        out["pressure"] = pressure
        return out

    if e.get("magnitude") is None:
        if kind:
            raise ValueError(
                f"{where}: type {kind!r} was supplied without its load value. "
                + _BC_SHAPE_HELP
            )
        return e
    mag = _finite_float(e["magnitude"], f"{where}.magnitude")
    if kind == "pressure":
        if "direction" in e:
            raise ValueError(
                f"{where}: pressure acts along the face normal and takes no direction."
            )
        out = {k: v for k, v in e.items() if k not in ("magnitude", "type")}
        out["pressure"] = mag
        return out
    if "direction" not in e:
        raise ValueError(
            f"{where}: 'magnitude':{mag:g} was given with no 'direction', so "
            "the load has no orientation. " + _BC_SHAPE_HELP
        )
    if mag < 0.0:
        raise ValueError(
            f"{where}: magnitude must be non-negative; put the sign in the "
            "direction vector."
        )
    unit = _norm_direction(e["direction"], where)
    out = {k: v for k, v in e.items() if k not in ("magnitude", "direction", "type")}
    out["force"] = [c * mag for c in unit]
    return out


def _norm_bc_list(
    entries: list,
    arg_name: str,
    *,
    unwrap_query: bool = False,
    notes: Optional[list] = None,
) -> list:
    """Normalize fixtures, mechanical loads and thermal BCs at the tool boundary.

    Fixture wrappers are validated and unwrapped without ever entering mechanical-load
    normalization. Other wrappers retain their siblings and normalize force representations.
    Raw geometry queries remain byte-identical. A fixture carrying ``dofs`` (a subset of
    [0, 1, 2]) or ``stiffness_n_mm`` stays a dict with its "face": a roller / symmetry support
    that fixes only those world axes, or a support that gives way.
    """
    out: list = []
    for i, raw in enumerate(entries):
        where = f"{arg_name}[{i}]"
        e = raw
        if isinstance(e, str) and e.strip()[:1] == "{":
            e = coerce_json_or_repr(e)
        if not isinstance(e, dict):
            out.append(raw)
            continue
        wrapper = _is_bc_wrapper(e)
        if not wrapper:
            out.append(e)
            continue
        e = _canon_item_keys(e, where, notes)
        if "face" not in e and "faces" not in e:
            if arg_name == "loads":
                raise ValueError(
                    f"each load needs a 'face' query: {e!r}. " + _BC_SHAPE_HELP
                )
            label = "fixture" if unwrap_query else f"{arg_name} entry"
            raise ValueError(
                f"{where}: each {label} needs a 'face' query; pass the target surface "
                "under 'face' (one query) or 'faces' (a list)."
            )
        for one in _split_face_list(e, where):
            if not unwrap_query and (own := {"dofs", "stiffness_n_mm"} & set(one)):
                raise ValueError(
                    f"{where}: {min(own)!r} belongs on a fixture (a roller/symmetry support or one that "
                    f"gives way), not on a {arg_name} entry."
                )
            if unwrap_query:
                extras = set(one) - {"face", "type", "dofs", "stiffness_n_mm"} - _BC_ITEM_LABELS
                if extras:
                    raise ValueError(
                        f"{where}: fixture entries only support a face, dofs, stiffness_n_mm and type; "
                        f"unsupported fields {sorted(extras)!r} would otherwise be ignored."
                    )
            soft = {}
            if unwrap_query and "stiffness_n_mm" in one:
                k = one["stiffness_n_mm"]
                each = list(k) if isinstance(k, (list, tuple)) else [k]
                if (len(each) not in ((3,) if isinstance(k, (list, tuple)) else (1,))
                        or any(isinstance(v, bool) or not isinstance(v, (int, float))
                               or not math.isfinite(v) or v < 0 for v in each) or not any(each)):
                    raise ValueError(
                        f"{where}.stiffness_n_mm must be above 0: the N/mm of the whole support, one "
                        f"number or three for x, y and z, got {k!r}."
                    )
                soft = {"stiffness_n_mm": k}
            if unwrap_query and "dofs" in one:
                dofs = one["dofs"]
                if (not isinstance(dofs, (list, tuple)) or not 1 <= len(dofs) <= 3
                        or any(isinstance(x, bool) or x not in (0, 1, 2) for x in dofs)
                        or len(set(dofs)) != len(dofs)):
                    raise ValueError(
                        f"{where}.dofs must list distinct world axes 0 (x), 1 (y), 2 (z), "
                        f"got {dofs!r}."
                    )
                fixture_type = str(one.get("type") or "roller").strip().lower()
                if fixture_type not in ("roller", "symmetry", "fixed"):
                    raise ValueError(
                        f"{where}: a dofs fixture is a roller/symmetry support; type "
                        f"{one.get('type')!r} contradicts it."
                    )
                out.append({"face": one["face"], "dofs": sorted(int(x) for x in dofs), **soft})
                continue
            if unwrap_query:
                fixture_type = str(one.get("type") or "fixed").strip().lower()
                if fixture_type not in ("fixed", "clamped", "encastre"):
                    raise ValueError(
                        f"{where}: unsupported fixture type {one.get('type')!r}; this solver "
                        "supports only fully fixed/clamped faces."
                    )
                out.append({"face": one["face"], **soft} if soft else one["face"])
            else:
                out.append(_polar_to_force(one, where))
    return out


def _reject_ignored_fields(entry: dict, allowed: set, where: str) -> None:
    unknown = set(entry) - allowed - _BC_ITEM_LABELS
    if unknown:
        raise ValueError(
            f"{where} has unsupported fields {sorted(unknown)!r}; refusing to ignore them. "
            f"Accepted fields: {sorted(allowed)}."
        )


def _validate_thermal_schedule(schedule, where: str) -> bool:
    """Validate one flux schedule and return whether it is ever non-zero."""
    if schedule is None:
        return True
    if not isinstance(schedule, dict):
        raise ValueError(f"{where} must be an object, got {schedule!r}.")
    has_duty = "duty" in schedule
    has_points = "points" in schedule
    if has_duty == has_points:
        raise ValueError(f"{where} needs exactly one of 'duty' or 'points'.")
    _reject_ignored_fields(schedule, {"duty", "points", "period_s"}, where)
    period = None
    if "period_s" in schedule:
        period = _finite_float(schedule["period_s"], f"{where}.period_s")
        if period <= 0.0:
            raise ValueError(f"{where}.period_s must be > 0.")
    if has_duty:
        duty = _finite_float(schedule["duty"], f"{where}.duty")
        if not 0.0 <= duty <= 1.0:
            raise ValueError(f"{where}.duty must be in [0,1].")
        if duty < 1.0 and period is None:
            raise ValueError(f"{where} with duty < 1 needs period_s > 0.")
        return duty > 0.0
    points = schedule["points"]
    if not isinstance(points, (list, tuple)) or not points:
        raise ValueError(
            f"{where}.points must be a non-empty list of [t_s, scale] pairs."
        )
    times: list = []
    scales: list = []
    for i, point in enumerate(points):
        if not isinstance(point, (list, tuple)) or len(point) != 2:
            raise ValueError(f"{where}.points[{i}] must be [t_s, scale].")
        times.append(_finite_float(point[0], f"{where}.points[{i}][0]"))
        scales.append(_finite_float(point[1], f"{where}.points[{i}][1]"))
    if times[0] != 0.0 or any(b <= a for a, b in zip(times, times[1:])):
        raise ValueError(
            f"{where}.points times must start at 0 and be strictly ascending."
        )
    if period is not None and period <= times[-1]:
        raise ValueError(f"{where}.period_s must be greater than the last breakpoint.")
    return any(abs(scale) > 0.0 for scale in scales)


def _picked_face(query):
    """A pasted face RECORD ({"sid": ...}, a query_geometry match) -> its sid.

    A record cut down to keys that only describe a face matches EVERY face, and a fixture
    written that way clamped the whole part without a word.
    """
    if not isinstance(query, dict):
        return query
    if isinstance(query.get("sid"), str) and query["sid"].strip():
        return query["sid"].strip()
    readback = set(query) & {"axis_point", "area_or_len", "hint_index", "topo", "body"}
    if readback and not set(query) & {"side", "surf", "parallel", "perpendicular", "pick",
                                      "near", "index", "count", "body_id", "within",
                                      "owner_feature", "centroid", "normal", "axis", "radius"}:
        raise ValueError(
            f"{query!r} selects nothing by itself: {sorted(readback)} describe a face but do "
            "not narrow a query, so it would match every face. Pass the face's sid "
            '("F58db6d", from query_geometry or describe_part) or a query such as '
            '{"of":"face","near":[x,y,z],"count":1}.')
    return query


def _match_for_sid(doc_id: str, sid: str, body=None):
    """The selector of the face with this sid, on `body` when a record named one."""
    if body is not None:
        # Two parts touching over the same outline share a sid; the record says whose.
        same = [f for f in cb.call("doc_query", {
            "doc_id": doc_id, "query": {"of": "face"}}).get("matches", [])
            if f.get("sid") == sid and f.get("body") == body]
        if len(same) == 1:
            return same[0]
    return _sid_match(doc_id, sid)


def _sim_face_points(doc_id: str, query) -> list:
    """_resolve_face_points, plus the raw face SID handle a model pastes back from an earlier
    describe_part / query_geometry result.

    The ENGINE query grammar (core/doc/picks.h kQueryGrammar) has no sid predicate, so a sid
    string cannot be a query — but a sid IS resolvable to the very selector doc_face_points
    needs, by scanning the live roster (cad_common._sid_match). Live 2026-07-28 a model passed
    the real face id "Fb7fb00" it had just been handed and got "the grammar is TOKENS, not
    prose", which teaches nothing about the id it was holding."""
    body = query.get("body") if isinstance(query, dict) else None
    query = _picked_face(query)
    if isinstance(query, str):
        s = query.strip()
        if _SID_RE.fullmatch(s):
            m = _match_for_sid(doc_id, s, body)
            if m is not None:
                fp = cb.call("doc_face_points", {"doc_id": doc_id, "selector": m})
                if not fp.get("points"):
                    raise ValueError(
                        f"face sid {s!r} resolved but carries no surface points."
                    )
                return [fp]
            raise ValueError(
                f"No face with sid {s!r} in this document (sids change whenever the model "
                "changes). Call describe_part(doc_id) for the current face/edge sid roster, "
                "or query_geometry(...) for a geometry query."
            )
        if re.fullmatch(r"[fF]\d+", s):
            raise ValueError(
                f"{s!r} is a FEATURE id, not a face — a boundary condition needs a face. "
                "Call describe_part(doc_id) for the face sid roster (F58db6d style, which "
                "this tool accepts directly), or query_geometry(...) for a geometry query."
            )
    return _resolve_face_points(doc_id, query)


def _joints_from_faces(doc_id: str, kind: str, rows: list, max_gap_mm: float) -> list:
    """Replace each {"face": query, ...} bolt or weld with the ones the engine finds there."""
    out = []
    for row in rows:
        if not isinstance(row, dict) or "face" not in row:
            out.append(row)
            continue
        placed = {"head", "nut", "path"} & row.keys()
        if placed:
            raise ValueError(f"{kind}: give either face or {'/'.join(sorted(placed))}, not both.")
        given = {k: v for k, v in row.items() if k != "face"}
        body = row["face"].get("body") if isinstance(row["face"], dict) else None
        query = _picked_face(row["face"])
        sid = query.strip() if isinstance(query, str) else ""
        match = _match_for_sid(doc_id, sid, body) if _SID_RE.fullmatch(sid) else None
        faces = [match] if match is not None else [
            m for m in cb.call("doc_query", {"doc_id": doc_id, "query": _as_face_query(query)}).get("matches", [])
            if m.get("kind") == "face"]
        if not faces:
            raise ValueError(f"{kind}: no face matched {query!r} (try query_geometry to explore).")
        for face in faces:
            found = cb.call("doc_joint_at", {"doc_id": doc_id, "kind": kind, "selector": face,
                                             "max_gap_mm": max_gap_mm})
            if not found.get("ok"):
                raise ValueError(f"{kind} at {query!r}: {found.get('error', 'nothing to join there')}")
            for joint in found[f"{kind}s"]:
                joint = {**joint, **given}
                if "leg_mm" in given:
                    joint.pop("depth_mm", None)
                    joint["type"] = "fillet"
                elif "depth_mm" in given:
                    joint.pop("leg_mm", None)
                    joint["type"] = "butt"
                if kind == "bolt" and "size" not in joint:
                    raise ValueError(
                        f"No standard bolt fits the {found['hole_diameter_mm']} mm hole at {query!r}; "
                        'give "size".')
                if joint not in out:
                    out.append(joint)
    return out


def _selector_text(query) -> str:
    """A short, quotable label for the face query one BC faceset came from.

    Stamped onto every resolved faceset as `selector` so an engine refusal can name
    something the caller can act on. A mesh ordinal cannot: one face query expands to
    as many facesets as it matched, so `fixtures[3]` in the study is not fixtures[3]
    in the request.
    """
    text = query.strip() if isinstance(query, str) else repr(query)
    return text[:120]


def _bc_facesets(study: dict):
    """(kind, index, faceset) for every resolved BC faceset of a mechanical study."""
    for i, fs in enumerate(study.get("fixtures") or []):
        if isinstance(fs, dict):
            yield "fixture", i, fs
    for i, spec in enumerate(study.get("loads") or []):
        fs = spec.get("faces") if isinstance(spec, dict) else None
        if isinstance(fs, dict):
            yield "load", i, fs


def _warn_bc_filters_across_clearance(
    study: dict, max_gap_mm: float, notes: list
) -> None:
    """Warn BEFORE a contact solve when a face filter reaches across the clearance.

    A plane or cylinder/quadric faceset carries a TIGHT `perp_tol_mm` (doc_face_points
    emits 1.5 mm) — the distance from the analytic surface within which a mesh node
    counts as ON that face. Across a contact interface that tolerance competes with the
    clearance the study exists to open and close: at perp_tol_mm 1.5 mm over a 0.35 mm
    fit the filter resolves the MATING body's face too, and a fixture that holds BOTH
    sides of an interface grounds the joint instead of loading it — the live keyway
    isolate converged, with a 0% equilibrium error, carrying 9.9 N of a 1500 N load.

    The engine refuses such a selection once it has the mesh (core/sim/fea_selection.h),
    but this comparison needs neither a mesh nor a solve. A contact solve is minutes;
    saying it here costs one float compare, so the caller is not told after the fact.
    """
    loose: list = []
    for kind, index, fs in _bc_facesets(study):
        perp = fs.get("perp_tol_mm")
        if isinstance(perp, bool) or not isinstance(perp, (int, float)):
            continue
        if isinstance(fs.get("surface"), dict):
            shape = "cylinder/quadric"
        elif fs.get("face_normal"):
            shape = "plane"
        else:
            continue  # pure-Euclidean faceset: perp_tol is not consulted at all
        if float(perp) <= max_gap_mm:
            continue
        selector = fs.get("selector") or f"{kind}s[{index}]"
        loose.append(f"{kind} {selector} ({shape} filter, perp_tol_mm {float(perp):g})")
    if not loose:
        return
    notes.append(
        "SELECTION WARNING (pre-solve): "
        + "; ".join(loose)
        + f" — that tolerance is WIDER than max_gap_mm={max_gap_mm:g}, so the filter "
        "reaches across the very interface it is meant to sit on one side of and may "
        "resolve the mating body's face as well. A fixture or load that lands on both "
        "bodies of a contact pair grounds (or loads) the joint through the SELECTION "
        "instead of through the contact: the study then converges, with a 0% "
        "equilibrium error, on a non-answer — the live keyway isolate carried 9.9 N of "
        "a 1500 N load that way. The engine REFUSES that selection naming both bodies "
        "and the count captured on each; to avoid the round trip, select by body/face "
        "id, or pick a face whose own clearance to the mating body exceeds the "
        "tolerance."
    )


def _require_sim_geometry(doc_id: str) -> list:
    """Cheap setup gate shared by public solvers before export/meshing."""
    result = cb.call("asm_world_bodies", {"doc_id": doc_id, "explode": False})
    bodies = result.get("bodies") if isinstance(result, dict) else None
    if not isinstance(bodies, list) or not bodies:
        raise ValueError(
            "simulation needs at least one solid body; the document has no resolvable "
            "geometry. Build/import the part or assembly before creating a study."
        )
    for index, body in enumerate(bodies):
        bbox = body.get("bbox") if isinstance(body, dict) else None
        lo = bbox.get("min") if isinstance(bbox, dict) else None
        hi = bbox.get("max") if isinstance(bbox, dict) else None
        if not (
            isinstance(lo, (list, tuple))
            and isinstance(hi, (list, tuple))
            and len(lo) == 3
            and len(hi) == 3
        ):
            raise ValueError(
                f"simulation body {index} has no finite 3-D bounding box; it cannot be meshed "
                "as a solid."
            )
        spans = [
            _finite_float(hi[i], f"body[{index}].bbox.max[{i}]")
            - _finite_float(lo[i], f"body[{index}].bbox.min[{i}]")
            for i in range(3)
        ]
        if any(span <= 1e-9 for span in spans):
            raise ValueError(
                f"simulation body {index} is degenerate ({spans!r} mm); solid FEA/CFD "
                "requires non-zero span on all three axes."
            )
    return bodies


def _validate_flow_result(res: dict, expected_velocity: float) -> dict:
    """Validate the physical scalar envelope of a successful fast-CFD solve."""
    if not isinstance(res, dict):
        raise ValueError("flow solver returned a non-object result")
    if not isinstance(res.get("converged"), bool):
        raise ValueError("flow solver returned no convergence status")
    required = (
        "drag_n",
        "lift_n",
        "cd",
        "frontal_area_mm2",
        "reynolds",
        "ref_length_mm",
        "velocity_ms",
        "residual",
        "voxel_mm",
    )
    values = {
        key: _finite_float(res.get(key), f"flow result.{key}") for key in required
    }
    for key in (
        "drag_n",
        "cd",
        "frontal_area_mm2",
        "reynolds",
        "ref_length_mm",
        "velocity_ms",
        "voxel_mm",
    ):
        if values[key] <= 0.0:
            raise ValueError(
                f"flow result.{key} must be > 0 under a non-zero freestream; got "
                f"{values[key]:g}. Refusing a degenerate zero-field result."
            )
    if not math.isclose(
        values["velocity_ms"], expected_velocity, rel_tol=1e-9, abs_tol=1e-12
    ):
        raise ValueError(
            f"flow result.velocity_ms={values['velocity_ms']:g} does not match the requested "
            f"{expected_velocity:g} m/s"
        )
    for key in ("min_feature_mm", "min_feature_voxels"):
        if key in res and res[key] is not None:
            value = _finite_float(res[key], f"flow result.{key}")
            if value <= 0.0:
                raise ValueError(f"flow result.{key} must be > 0 when reported")
    if "steps_run" in res:
        _positive_int(res["steps_run"], "flow result.steps_run")
    return values


def _validate_transient_thermal_result(res: dict, t_end: float) -> dict:
    """Validate a complete transient thermal envelope before persistence/reporting."""
    counts = {
        key: _positive_int(res.get(key), f"thermal result.{key}")
        for key in ("n_steps", "n_nodes", "n_elems")
    }
    # Thermal n_dof is the number of free scalar unknowns, not total nodal DOFs. It can be
    # zero for a fully prescribed field and must never exceed n_nodes.
    if res.get("n_dof") is not None:
        exact = _finite_float(res["n_dof"], "thermal result.n_dof")
        n_dof = int(exact)
        if exact != n_dof or n_dof < 0 or n_dof > counts["n_nodes"]:
            raise ValueError("thermal result.n_dof must be an integer in [0,n_nodes]")
        counts["n_dof"] = n_dof
    frames = res.get("frames")
    if not isinstance(frames, list) or not frames:
        raise ValueError("thermal solver reported success but returned no frames")
    frame_summaries: list[dict] = []
    frame_fields: list[list[float]] = []
    times: list[float] = []
    for i, frame in enumerate(frames):
        if not isinstance(frame, dict):
            raise ValueError(f"thermal frame {i} is not an object")
        temps = frame.get("temperature")
        if not isinstance(temps, list) or len(temps) != counts["n_nodes"]:
            got = len(temps) if isinstance(temps, list) else 0
            raise ValueError(
                f"thermal frame {i} contains {got}/{counts['n_nodes']} nodal temperatures"
            )
        clean = [
            _finite_float(value, f"thermal frame {i}.temperature[{j}]")
            for j, value in enumerate(temps)
        ]
        time_s = _finite_float(frame.get("t_s"), f"thermal frame {i}.t_s")
        if time_s < 0.0 or time_s > t_end + 1e-6 * max(1.0, t_end):
            raise ValueError(f"thermal frame {i} time lies outside [0,t_end_s]")
        times.append(time_s)
        frame_fields.append(clean)
        frame_summaries.append({"t_s": time_s, "max_temp_c": round(max(clean), 3)})
    if any(b <= a for a, b in zip(times, times[1:])):
        raise ValueError("thermal result frame times are not strictly ascending")
    if not math.isclose(times[-1], t_end, rel_tol=1e-6, abs_tol=1e-6):
        raise ValueError(
            f"thermal result ends at {times[-1]:g}s instead of requested t_end_s={t_end:g}"
        )

    summary_raw = res.get("summary")
    if not isinstance(summary_raw, dict):
        raise ValueError("thermal solver reported success without a summary")
    summary_keys = ("max_temp_c", "max_temp_time_s", "min_temp_c", "final_max_temp_c")
    summary = {
        key: _finite_float(summary_raw.get(key), f"thermal summary.{key}")
        for key in summary_keys
    }
    if summary["min_temp_c"] > summary["max_temp_c"]:
        raise ValueError("thermal summary minimum exceeds its maximum")
    time_tol = 1e-6 * max(1.0, t_end)
    if not -time_tol <= summary["max_temp_time_s"] <= t_end + time_tol:
        raise ValueError("thermal summary.max_temp_time_s lies outside [0,t_end_s]")

    envelope = res.get("envelope_max")
    if not isinstance(envelope, list) or len(envelope) != counts["n_nodes"]:
        got = len(envelope) if isinstance(envelope, list) else 0
        raise ValueError(
            f"thermal envelope_max contains {got}/{counts['n_nodes']} nodal values"
        )
    envelope = [
        _finite_float(value, f"thermal envelope_max[{i}]")
        for i, value in enumerate(envelope)
    ]
    tol = 1e-3 * max(1.0, abs(summary["max_temp_c"]))
    if abs(max(envelope) - summary["max_temp_c"]) > tol:
        raise ValueError("thermal summary.max_temp_c disagrees with envelope_max")
    if abs(max(frame_fields[-1]) - summary["final_max_temp_c"]) > tol:
        raise ValueError(
            "thermal summary.final_max_temp_c disagrees with the final frame"
        )
    return {
        "counts": counts,
        "frames": frames,
        "frame_summaries": frame_summaries,
        "summary": {**summary_raw, **summary},
        "envelope_max": envelope,
    }


# ------------------------------------------------------- atomised solve pipeline (async jobs)
# Every sim tool used to be one monolithic closure: resolve the doc, build the study, call the
# engine, persist, shape the reply. That shape can only ever run start-to-finish inside one MCP
# call, which is why a long solve could only be waited on. Splitting it into three atomic stages
#
#     SETUP   (parent) — needs the live document: export STEP, resolve face queries -> a study
#                        dict that is pure JSON and references only files on disk
#     SOLVE   (child)  — one engine RPC on that study; killable, restartable, turn-independent
#     COLLECT (parent) — persist the study record + shape the reply envelope
#
# is what lets sim_run/sim_status/sim_cancel/sim_results exist WITHOUT a second implementation
# of the physics: the synchronous tools call the SAME setup and the SAME collect, so an async
# answer is equal to the sync answer by construction, not by a promise in a docstring.


class _StudyRefusal(Exception):
    """A setup-time refusal carrying the EXACT reply envelope its tool already returned."""

    def __init__(self, payload: dict):
        super().__init__(payload.get("error", "refused"))
        self.payload = payload


# ------------------------------------------------------- the zero-input study (live fix)
# Measured 2026-07-30 driving the bracket flow ("will this hold 200 N?") end to end on an
# 80x40x8 plate, left face fixed:
#   run_fea_static(fixtures=["left"], loads=[])
#       -> ok:true, max_von_mises_mpa 0.0, max_disp_mm 0.0, min_fos 15.0
#   run_fea_static(fixtures=["left"], loads=[{"face":"right","force":[0,0,0]}])
#       -> byte-identical
#   run_fea_fatigue(fixtures=["left"], loads=[])
#       -> ok:true, regime "infinite", fos_endurance null   ("this part never fails")
# 15.0 is core/sim/fea_static.cpp's FoS saturation cap (yield/0 clamps to 15), so a study
# with NO LOAD reports the single most reassuring number the surface can produce. There is
# no body load unless body_loads asks for one, so a linear-static solve with no non-zero load is identically zero BY
# CONSTRUCTION: the reply is never an answer to the caller's question, only a well-formed
# lie about it. Refused at SETUP, before a mesh is built, so it costs one call and teaches.


def _load_is_driving(spec: dict) -> bool:
    """Does this solver load spec put any energy into the model?"""
    if spec.get("type") == "pressure":
        return abs(float(spec.get("magnitude") or 0.0)) > 0.0
    return any(abs(float(c)) > 0.0
               for c in (*(spec.get("vector") or ()), *(spec.get("moment") or ())))


def _vec3_mm(value, where: str) -> list:
    if not isinstance(value, (list, tuple)) or len(value) != 3:
        raise ValueError(f"{where} must be [x,y,z], got {value!r}.")
    return [_finite_float(x, f"{where}[{i}]") for i, x in enumerate(value)]


def _faces_told(d: str, query, where: str, notes: Optional[list]) -> list:
    """_sim_face_points. Says so in `notes` when a side ("-x") took only the largest of several level faces: a sandwich panel
    ends in three."""
    faces = _sim_face_points(d, query)
    more = faces[0].pop("passed_over", 0) if faces and isinstance(faces[0], dict) else 0
    if more and notes is not None:
        notes.append(f"{where} {_selector_text(query)}: this is the largest face on that side only. {more} smaller "
                     f"{'face is' if more == 1 else 'faces are'} level with it and left out. Name each face to include it.")
    return faces


def _coupled_faces(d: str, face, where: str, notes: Optional[list]) -> dict:
    """The one face set of a BC item whose `face` may be a list held together."""
    queries = face if isinstance(face, list) else [face]
    merged = _merge_face_sets([fs for q in queries for fs in _faces_told(d, q, where, notes)])
    merged["selector"] = ", ".join(_selector_text(q) for q in queries)
    return merged


def _build_mass_specs(d: str, masses, notes: Optional[list] = None) -> list:
    """run_fea_modal `masses` -> the solver's attached point masses."""
    specs: list = []
    for i, raw in enumerate(require_list(
            masses or [], "masses", '[{"face": <query>, "mass_g": 72, "at": [x,y,z]}]')):
        where = f"masses[{i}]"
        if not isinstance(raw, dict) or ("face" not in raw and "faces" not in raw):
            raise ValueError(f'{where} must be {{"face": <query>, "mass_g": <grams>, '
                             f'"at": [x,y,z]}}, got {raw!r}.')
        item = _split_face_list({"mass_g": None, **raw}, where)[0]
        _reject_ignored_fields(item, {"face", "mass_g", "at", "size_mm"}, where)
        grams = _finite_float(item["mass_g"], f"{where}.mass_g")
        if grams <= 0.0:
            raise ValueError(f"{where}.mass_g must be > 0 grams, got {grams:g}.")
        spec = {"faces": _coupled_faces(d, item["face"], where, notes), "mass_g": grams}
        if item.get("at") is not None:
            spec["at"] = _vec3_mm(item["at"], f"{where}.at")
        if item.get("size_mm") is not None:
            spec["size_mm"] = _vec3_mm(item["size_mm"], f"{where}.size_mm")
        specs.append(spec)
    return specs


_TEMPERATURE_SHAPE = (
    '{"uniform_c": 120, "reference_c": 20}, or the faces and loads of run_fea_thermal: '
    '{"hot_faces": [{"face": <query>, "temperature": 200}], "cold_faces": [...], "loads": [...], "transient": {...}}')


def _build_temperature(d: str, temperature: Any, mat: dict, notes: list) -> tuple[dict, dict, dict]:
    """`temperature` -> (the solver's study key, what the saved study keeps, the material with its expansion)."""
    if temperature is None:
        return {}, {}, mat
    if not isinstance(temperature, dict) or not temperature:
        raise ValueError(f"temperature must be {_TEMPERATURE_SHAPE}, got {temperature!r}.")
    heat_keys = {"hot_faces", "cold_faces", "loads", "transient", "conductivity_w_mk", "specific_heat_j_kgk"}
    _reject_ignored_fields(temperature, {"uniform_c", "reference_c", "alpha_per_k", *heat_keys}, "temperature")
    given = {k: v for k, v in temperature.items() if v is not None}
    if ("uniform_c" in given) == bool(heat_keys & set(given)):
        raise ValueError(f"temperature needs either uniform_c or the faces of a heat study: {_TEMPERATURE_SHAPE}.")
    study: dict = {"reference_c": _finite_float(given.get("reference_c", 20.0), "temperature.reference_c")}

    def with_expansion(leaf: dict) -> dict:
        alpha = given.get("alpha_per_k", leaf.get("alpha_per_k"))
        if alpha is None:
            props, assumed = material_thermal_props(leaf.get("name"), expansion=True)
            alpha = props.get("alpha_per_k")
            if alpha is None:
                raise ValueError(
                    f"No thermal expansion is known for {leaf.get('name') or 'this material'}. Pass alpha_per_k in the "
                    "material or in temperature: about 1.2e-5 for steel and 2.35e-5 for aluminium.")
            for item in assumed:
                notes.append(f"thermal expansion of {leaf.get('name')}: {alpha:g} per K assumed, typical for "
                             f"{item['family']}. The stress is proportional to it: pass alpha_per_k from the data sheet.")
        alpha = _finite_float(alpha, "alpha_per_k")
        if not -1e-4 < alpha < 1e-3:
            raise ValueError(f"alpha_per_k is the expansion per degree, about 1.2e-5 for steel, got {alpha:g}.")
        return {**leaf, "alpha_per_k": alpha}

    if "per_body" in mat:
        if "alpha_per_k" in given:
            raise ValueError("With a material per body, give alpha_per_k in each material and not in temperature.")
        mat = {**mat, "per_body": {k: with_expansion(v) for k, v in mat["per_body"].items()}}
        if "default" in mat:
            mat["default"] = with_expansion(mat["default"])
    else:
        mat = with_expansion(mat)
    if "uniform_c" in given:
        study["uniform_c"] = _finite_float(given["uniform_c"], "temperature.uniform_c")
        if study["uniform_c"] == study["reference_c"]:
            raise ValueError("temperature.uniform_c equals reference_c, so nothing expands.")
        return {"temperature": study}, {"temperature": given}, mat
    faces = {}
    for key in ("hot_faces", "cold_faces", "loads"):
        faces[key] = _norm_bc_list(
            require_list(given.get(key) or [], f"temperature.{key}", "a list as in run_fea_thermal"),
            f"temperature.{key}", notes=notes)
    heating = _norm_transient(given["transient"]) if "transient" in given else None
    fixtures, loads, driving = _thermal_boundaries(
        d, faces["hot_faces"], faces["cold_faces"], faces["loads"], heating["t_init_c"] if heating else None, notes)
    if not driving:
        raise ValueError("temperature has no heat in it: give hot_faces, cold_faces or loads as in run_fea_thermal.")
    leaf = mat.get("default") or next(iter(mat["per_body"].values())) if "per_body" in mat else mat
    if "per_body" in mat and "conductivity_w_mk" not in given:
        raise ValueError("The heat study takes one conductivity for all bodies: pass temperature.conductivity_w_mk, or "
                         "uniform_c when the parts are equally hot.")
    props, assumed = material_thermal_props(leaf.get("name"))
    heat_material = {}
    for key, name in (("conductivity_w_mk", "k_w_mk"), ("specific_heat_j_kgk", "cp_j_kgk")):
        if key == "specific_heat_j_kgk" and heating is None:
            continue
        own = "conductivity_w_mk" if key == "conductivity_w_mk" else "cp_j_kgk"
        value = given.get(key, leaf.get(own, leaf.get(name, props.get(own))))
        if value is None:
            raise ValueError(f"temperature needs {key}: none is known for {leaf.get('name') or 'this material'}.")
        heat_material[name] = _finite_float(value, f"temperature.{key}")
        if heat_material[name] <= 0.0:
            raise ValueError(f"temperature.{key} must be > 0.")
        for item in assumed:
            if item["property"] == own and value == item["value"] and key not in given and own not in leaf:
                notes.append(f"{key} of {leaf.get('name')}: {value:g} assumed, typical for {item['family']}")
    if heating is not None:
        heat_material["density_g_cm3"] = _finite_float(leaf.get("density_g_cm3"), "material.density_g_cm3")
    study["heat"] = {"material": heat_material, "fixtures": fixtures, "loads": loads}
    given = {**given, "conductivity_w_mk": heat_material["k_w_mk"]}
    if heating is not None:
        study["heat"]["transient"] = heating
        given["specific_heat_j_kgk"] = heat_material["cp_j_kgk"]
    return {"temperature": study}, {"temperature": given}, mat


def _norm_transient(transient) -> dict:
    """The `transient` of a heat study, checked: {t_end_s, dt_s, t_init_c, frame_times_s, capacitance}."""
    transient = require_mapping(
        transient, "transient", 'a dict like {"t_end_s": 60, "dt_s": 0.5}'
    )
    unknown = set(transient) - {
        "t_end_s",
        "dt_s",
        "t_init_c",
        "frame_times_s",
        "capacitance",
    }
    if unknown:
        raise ValueError(
            f"transient has unsupported fields {sorted(unknown)!r}; refusing to "
            "ignore them."
        )
    if "t_end_s" not in transient:
        raise ValueError("transient needs t_end_s in seconds.")
    t_end = _finite_float(transient["t_end_s"], "transient.t_end_s")
    if t_end <= 0.0:
        raise ValueError("transient.t_end_s must be > 0.")
    dt = (
        _finite_float(transient["dt_s"], "transient.dt_s")
        if transient.get("dt_s") is not None
        else 0.0
    )
    if dt < 0.0 or dt > t_end:
        raise ValueError(
            "transient.dt_s must be > 0 and <= t_end_s when supplied."
        )
    if "dt_s" in transient and dt == 0.0:
        raise ValueError("transient.dt_s must be > 0 when supplied.")
    t_init = _finite_float(
        transient.get("t_init_c", 20.0), "transient.t_init_c"
    )
    frame_times_raw = transient.get("frame_times_s", [])
    if not isinstance(frame_times_raw, (list, tuple)):
        raise ValueError("transient.frame_times_s must be a list.")
    frame_times = [
        _finite_float(t, f"transient.frame_times_s[{i}]")
        for i, t in enumerate(frame_times_raw)
    ]
    if any(t < 0.0 or t > t_end for t in frame_times):
        raise ValueError("transient.frame_times_s must lie in [0,t_end_s].")
    if any(b <= a for a, b in zip(frame_times, frame_times[1:])):
        raise ValueError(
            "transient.frame_times_s must be strictly ascending."
        )
    capacitance = (
        str(transient.get("capacitance", "consistent")).strip().lower()
    )
    if capacitance not in ("lumped", "consistent"):
        raise ValueError(
            "transient.capacitance must be 'lumped' or 'consistent'."
        )
    return {"t_end_s": t_end, "dt_s": dt, "t_init_c": t_init, "frame_times_s": frame_times,
            "capacitance": capacitance}


def _thermal_boundaries(d: str, hot_faces: list, cold_faces: list, loads: list, t_init: Optional[float],
                        notes: list) -> tuple:
    """The solver's temperature faces and heat loads, and whether they heat anything. `t_init` is None in a steady study."""
    def _faceset(q):
        faces = _faces_told(d, q, "heat", notes)
        # Tighten each planar oracle separately before forming the union:
        # differently oriented planes must never share one normal.
        for face in faces:
            normal = face.get("face_normal")
            points = face.get("points")
            if normal and points:
                norm = math.sqrt(sum(v * v for v in normal))
                if norm > 0.0 and all(
                    abs(sum((p[i] - points[0][i]) * normal[i] for i in range(3)))
                    <= 1e-6 * norm for p in points
                ):
                    face["perp_tol_mm"] = 1e-6
        return _merge_face_sets(faces)

    fixtures = []
    thermal_driving = False
    for i, f in enumerate(list(hot_faces) + list(cold_faces)):
        where = f"temperature_faces[{i}]"
        if (
            not isinstance(f, dict)
            or "temperature" not in f
            or "face" not in f
        ):
            raise ValueError(
                "each hot/cold face needs {'face': <query>, "
                f"'temperature': <°C>}}: {f!r}"
            )
        _reject_ignored_fields(f, {"face", "temperature"}, where)
        temp = _finite_float(f["temperature"], f"{where}.temperature")
        fs = _faceset(f["face"])
        if fs is None:
            raise ValueError(
                f"face query {f['face']!r} resolved to no faces — "
                "use query_geometry() to confirm."
            )
        fs["temp_c"] = temp
        fixtures.append(fs)
        thermal_driving = thermal_driving or t_init is None or abs(temp - t_init) > 0.0

    load_specs = []
    for i, ld in enumerate(loads):
        where = f"loads[{i}]"
        if not isinstance(ld, dict) or "face" not in ld:
            raise ValueError(
                f"each thermal load needs a 'face' query: {ld!r}"
            )
        has_flux = "flux_w_m2" in ld
        has_film = "h_w_m2k" in ld
        if has_flux == has_film:
            raise ValueError(
                f"{where} needs exactly one of flux_w_m2 or h_w_m2k."
            )
        fs = _faceset(ld["face"])
        if fs is None:
            raise ValueError(
                f"load face query {ld['face']!r} resolved to no faces."
            )
        fs["selector"] = _selector_text(ld["face"])
        if has_flux:
            _reject_ignored_fields(
                ld, {"face", "flux_w_m2", "schedule"}, where
            )
            flux = _finite_float(ld["flux_w_m2"], f"{where}.flux_w_m2")
            active = _validate_thermal_schedule(
                ld.get("schedule"), f"{where}.schedule"
            )
            spec = {"faces": fs, "type": "flux", "magnitude": flux}
            if "schedule" in ld and t_init is None:
                raise ValueError("steady thermal loads cannot have a time schedule")
            if "schedule" in ld:
                spec["schedule"] = ld["schedule"]
            thermal_driving = thermal_driving or (
                active and abs(flux) > 0.0
            )
        else:
            _reject_ignored_fields(
                ld, {"face", "h_w_m2k", "t_amb_c"}, where
            )
            htc = _finite_float(ld["h_w_m2k"], f"{where}.h_w_m2k")
            if htc <= 0.0:
                raise ValueError(f"{where}.h_w_m2k must be > 0.")
            ambient = _finite_float(
                ld.get("t_amb_c", 20.0), f"{where}.t_amb_c"
            )
            spec = {
                "faces": fs,
                "type": "convection",
                "h": htc,
                "t_amb_c": ambient,
            }
            thermal_driving = thermal_driving or t_init is None or abs(ambient - t_init) > 0.0
        load_specs.append(spec)
    return fixtures, load_specs, thermal_driving


_BODY_LOADS_SHAPE = (
    '{"gravity_g": [0, 0, -1], "rotation": {"axis": [0, 0, 1], "at": [0, 0, 0], "rpm": 3000, '
    '"alpha_rad_s2": [0, 0, 50]}, '
    '"masses": [{"face": <query>, "mass_g": 72, "at": [x, y, z]}]}, each key optional')


def _build_body_loads(d: str, body_loads: Any, mat: dict, notes: Optional[list] = None) -> tuple[dict, dict]:
    """`body_loads` -> (the solver's study keys, the same keys as the saved study keeps them)."""
    if body_loads is None:
        return {}, {}
    if not isinstance(body_loads, dict) or not body_loads:
        raise ValueError(f"body_loads must be {_BODY_LOADS_SHAPE}, got {body_loads!r}.")
    _reject_ignored_fields(body_loads, {"gravity_g", "rotation", "masses"}, "body_loads")
    saved: dict = {}
    if body_loads.get("gravity_g") is not None:
        saved["gravity_g"] = _vec3_mm(body_loads["gravity_g"], "body_loads.gravity_g")
    if body_loads.get("rotation") is not None:
        turn = body_loads["rotation"]
        alpha = None
        if isinstance(turn, dict) and turn.get("alpha_rad_s2") is not None:
            alpha = _vec3_mm(turn["alpha_rad_s2"], "body_loads.rotation.alpha_rad_s2")
            if any(alpha):  # it can start from rest
                turn = {"axis": alpha, "rpm": 0.0, **turn}
        if not isinstance(turn, dict) or "axis" not in turn or "rpm" not in turn:
            raise ValueError("body_loads.rotation must be axis, rpm and optionally at and alpha_rad_s2: "
                             f"{_BODY_LOADS_SHAPE}.")
        _reject_ignored_fields(turn, {"axis", "at", "rpm", "alpha_rad_s2"}, "body_loads.rotation")
        saved["rotation"] = {
            "axis": _vec3_mm(turn["axis"], "body_loads.rotation.axis"),
            "at": _vec3_mm(turn.get("at") or [0.0, 0.0, 0.0], "body_loads.rotation.at"),
            "rpm": _finite_float(turn["rpm"], "body_loads.rotation.rpm"),
        }
        if any(alpha or ()):
            saved["rotation"]["alpha_rad_s2"] = alpha
        if not any(saved["rotation"]["axis"]):
            raise ValueError("body_loads.rotation.axis must give a direction, got [0, 0, 0].")
        if saved["rotation"]["rpm"] < 0.0 or (saved["rotation"]["rpm"] == 0.0 and not any(alpha or ())):
            raise ValueError("body_loads.rotation.rpm must be > 0.")
    if not any(saved.get("gravity_g") or ()) and "rotation" not in saved:
        raise ValueError("body_loads needs a gravity_g that is not zero, or a rotation: a mass pulls only with one of them.")
    leaves = [*mat["per_body"].values(), *([mat["default"]] if "default" in mat else [])] if "per_body" in mat else [mat]
    for leaf in leaves:
        if not leaf.get("density_g_cm3"):
            raise ValueError(f"body_loads needs the density of every material: {leaf.get('name') or 'the material'} "
                             "has none. Pass density_g_cm3.")
    study = dict(saved)
    if body_loads.get("masses"):
        study["masses"] = _build_mass_specs(d, body_loads["masses"], notes)
        saved["masses"] = body_loads["masses"]
    return study, saved


def _build_load_specs(d: str, loads: list, analysis: str, notes: Optional[list] = None) -> list:
    """Key-normalized `loads` -> the solver's load payload, refusing a study nothing drives.

    Shared by run_fea_static and run_fea_fatigue (whose loops were character-identical) so
    the zero-input guard cannot be added to one solve and forgotten in the other.
    """
    specs: list = []
    for ld in loads:
        if not isinstance(ld, dict) or "face" not in ld:
            raise ValueError(
                f"each load needs a 'face' query: {ld!r}. " + _BC_SHAPE_HELP
            )
        remote = {"at", "moment"} & set(ld)
        if "moment" in ld and "force" not in ld:
            ld = {**ld, "force": [0.0, 0.0, 0.0]}  # a pure moment
        unsupported = (set(ld) - {"face", "force", "pressure"} - _BC_ITEM_LABELS
                       - (remote if "force" in ld else set()))
        if unsupported:
            raise ValueError(
                f"{analysis} load has unsupported fields {sorted(unsupported)!r}; refusing "
                "to ignore them. Mechanical loads accept face + exactly one of force or "
                "pressure; a force also accepts at and moment."
            )
        # Preserve each matched CAD face's complete geometric oracle under one
        # authored load; native union quadrature never multiplies its resultant.
        spec: dict = {"faces": _coupled_faces(d, ld["face"], "loads", notes)}
        if "pressure" in ld:
            spec["type"] = "pressure"
            spec["magnitude"] = _finite_float(
                ld["pressure"], f"{analysis} load pressure"
            )
        elif "force" in ld:
            spec["type"] = "force"
            spec["vector"] = _force_vector(ld["force"], f"{analysis} load")
            for key in sorted(remote):
                spec[key] = _vec3_mm(ld[key], f"{analysis} load '{key}'")
        else:
            raise ValueError(
                f"load needs 'force':[x,y,z] or 'pressure':<MPa>: {ld!r}. "
                + _BC_SHAPE_HELP
            )
        specs.append(spec)
    if not any(_load_is_driving(s) for s in specs):
        raise _StudyRefusal(
            {
                "ok": False,
                "error": (
                    f"{analysis} has no non-zero load, so the solve is identically zero — every "
                    "stress, displacement and factor of safety would come back 0 / saturated, "
                    "which reads as 'infinitely safe' rather than 'never asked'. Supply at least "
                    'one load with a non-zero magnitude, e.g. loads=[{"face":"top","force":'
                    '[0,0,-200]}] (newtons, world XYZ) or [{"face":"top","pressure":0.5}] (MPa). '
                    'For its own weight or rotation pass body_loads={"gravity_g":[0,0,-1]}.'
                ),
            }
        )
    return specs


def _reject_fully_constrained_loads(
    fixture_sets: list, load_specs: list, analysis: str
) -> None:
    """A load entirely on fixed sample points becomes a reaction-only zero field."""
    def sample_points(faceset):
        for leaf in faceset.get("facesets", [faceset]):
            for point in (leaf.get("points") or []):
                if isinstance(point, (list, tuple)) and len(point) == 3:
                    yield tuple(float(c) for c in point)

    # Only fully fixed sets absorb a load whole; a roller (dofs) face or one that gives way still moves.
    fixed = {point for fs in fixture_sets if "dofs" not in fs and "stiffness_n_mm" not in fs
             for point in sample_points(fs)}
    for i, spec in enumerate(load_specs):
        loaded = set(sample_points(spec.get("faces", {})))
        if loaded and loaded.issubset(fixed):
            raise _StudyRefusal(
                {
                    "ok": False,
                    "error": (
                        f"{analysis} load[{i}] is applied entirely on a fully fixed face. Its force "
                        "would be absorbed as a support reaction while the solved displacement/stress "
                        "field stays zero. Apply the load to a distinct free face, or change the "
                        "fixture to match the real support."
                    ),
                }
            )


def _norm_vtu_path(vtu_path) -> Optional[str]:
    """Validate an optional VTU output request before any solve starts.

    The engine creates the parent directories and fails the whole run on a write error
    rather than reporting a partial success. The engine process has its own cwd, so a
    relative path is resolved here against the project root (`resolve_agent_path`, the
    same rule as save_part); with no project root it is refused. The reply then names
    the absolute file that the engine writes.

    Pure: an existing file at that path is protected by `_archive_existing_vtu()`, which
    a caller runs only once the whole setup has passed validation.
    """
    return _norm_abs_out_path(vtu_path, "vtu_path")


def _archive_existing_vtu(vtu_path: Optional[str], notes: Optional[list] = None) -> None:
    """Move any .vtu already at *vtu_path* aside instead of letting the solve truncate it.

    That file is the FIELD an earlier released number came from, and the engine's writer
    would simply overwrite it. It is renamed into `superseded_<YYYY-MM-DD>_<short-hash>/`
    beside itself (free even for a 27 MB file) and the run SAYS so through `notes`. There
    is no in-place option: nothing here can re-derive the old field, so replacing it is a
    deliberate `rm` by the caller.

    Call this only after every setup validation has passed — a run about to be refused
    must not move a file. `_build_static_study` does it beside the STEP export, for the
    same reason.
    """
    archived = archive_before_write([vtu_path]) if vtu_path else None
    if archived and isinstance(notes, list):
        notes.append(
            f"the .vtu already at {vtu_path} was NOT overwritten: it was archived to "
            f"{archived['archived_to']} (sha256 {(archived['sha256'] or '')[:12]}) "
            "before this solve started."
        )


def _norm_abs_out_path(path, arg_name: str) -> Optional[str]:
    """The absolute form of an optional solver output path (relative = project-root)."""
    if path is None:
        return None
    return resolve_agent_path(path, arg_name)


# The `mesh_fineness` default every static-shaped entry point declares. An explicit
# element size and a fineness dial are two answers to the same question, and only one of
# them can be honoured, so the clash has to be detectable — which needs the default to be
# a named constant rather than a literal repeated in five signatures.
_DEFAULT_FINENESS = 0.5


def _norm_mesh_size_mm(mesh_size_mm, mesh_fineness: float) -> Optional[float]:
    """Validate an EXPLICIT characteristic element size (mm) for a static study.

    `mesh_fineness` is a 0..1 dial the mesh-size governor reads as a suggestion; a size in
    mm maps straight to `study.target_size_mm` and is the release-grade spelling (it is
    what every `run_fea_convergence` leg sets, and the only way to RE-SOLVE a released
    ladder leg at the exact size that produced the number being released).

    They are mutually exclusive: a caller who states both has stated two different meshes,
    and silently preferring one would attribute a field to a mesh nobody asked for — the
    exact confusion this argument exists to end. `mesh_fineness` left at its default is
    not a statement, so `mesh_size_mm` alone is never a clash.
    """
    if mesh_size_mm is None:
        return None
    size = _finite_float(mesh_size_mm, "mesh_size_mm")
    if size <= 0.0:
        raise ValueError(
            "mesh_size_mm must be finite and > 0 when given: it is the characteristic "
            "element size in millimetres, e.g. 6.0."
        )
    if mesh_fineness != _DEFAULT_FINENESS:
        raise ValueError(
            f"pass mesh_size_mm ({size:g} mm, an exact element size that maps to "
            f"study.target_size_mm) OR mesh_fineness ({mesh_fineness}, the 0..1 dial the "
            "mesh-size governor clamps against an element budget) — not both. They are "
            "two different meshes, and a result has to name the one it was solved on. "
            "Drop mesh_fineness to solve at the stated size."
        )
    return size


def _norm_min_size_mm(
    min_size_mm, size_mm: Optional[float], size_arg: str = "mesh_size_mm"
) -> Optional[float]:
    """Validate an EXPLICIT size-band FLOOR (mm) — `study.min_size_mm`.

    The mesher answers a feature it cannot resolve by descending polymesh's own
    resolution hints, and that descent stops at the study's element-size band floor
    (core/sim/mesher.cpp, `loaded.band.min_len`), which defaults to HALF the base size
    (core/sim/mesh_size_band.cpp). A feature needing less than that half-size is refused
    with "polymesh needs an element size of X mm ... below this study's element-size band
    floor of Y mm — raise fineness or set min_size_mm to mesh it". This argument is that
    floor, stated: it lowers it so the descent can reach X.

    It may not exceed the stated element size. `min_size_mm > mesh_size_mm` would raise
    the base size itself (mesh_size_band.cpp clamps base up to the floor), so it would
    silently coarsen the mesh the caller just named instead of letting the mesher refine
    below it.
    """
    if min_size_mm is None:
        return None
    floor = _finite_float(min_size_mm, "min_size_mm")
    if floor <= 0.0:
        raise ValueError(
            "min_size_mm must be finite and > 0 when given: it is the smallest element "
            "size in millimetres the mesher may descend to, e.g. 0.5."
        )
    if size_mm is not None and floor > size_mm:
        raise ValueError(
            f"min_size_mm ({floor:g} mm) cannot exceed {size_arg} ({size_mm:g} mm): the "
            "floor would raise the base element size instead of letting the mesher "
            "refine below it, coarsening the very mesh you stated. Pass a floor under "
            "the size polymesh asked for, e.g. min_size_mm=0.5 for a 0.78 mm feature."
        )
    return floor


def _norm_plasticity(plasticity, mat: dict) -> Optional[dict]:
    """Validate and canonicalize the `plasticity=` argument of run_fea_static/contact.

    None / False / {} means "elastic", which is the default every existing caller gets.
    Anything else must be a dict of {yield_mpa, hardening_mpa, max_increments, tol};
    yield_mpa defaults to the resolved material's own yield strength, which is the
    number summary.min_fos is already measured against, so the two cannot disagree.
    """
    if plasticity is None or plasticity is False:
        return None
    raw = coerce_json_or_repr(plasticity)
    if raw is None or raw is False:
        return None
    if raw is True:
        raw = {}
    if not isinstance(raw, dict):
        raise ValueError(
            "plasticity must be a dict, e.g. "
            '{"yield_mpa": 276, "hardening_mpa": 1200, "max_increments": 10}; '
            "omit it (or pass None) for the linear-elastic material."
        )
    canon_by_norm = {
        _norm_key(k): k
        for k in ("yield_mpa", "hardening_mpa", "max_increments", "tol")
    }
    unknown = sorted(k for k in raw if _norm_key(k) not in canon_by_norm)
    if unknown:
        raise ValueError(
            f"plasticity has unsupported keys {unknown!r}; refusing to ignore them. "
            "Supported: yield_mpa (MPa, defaults to material.yield_mpa), "
            "hardening_mpa (rise of stress per plastic strain in MPa, 0 = perfectly "
            "plastic), max_increments (load steps, default 10), tol (relative "
            "residual, default 1e-3)."
        )
    canon = {canon_by_norm[_norm_key(k)]: v for k, v in raw.items()}
    out: dict = {"enabled": True}
    if "per_body" in mat:
        if canon.get("yield_mpa") is not None:
            raise ValueError("plasticity.yield_mpa cannot be combined with a material per body: each body "
                             "yields at its own yield_mpa. Leave it out.")
    else:
        yield_mpa = canon.get("yield_mpa", mat.get("yield_mpa"))
        out["yield_mpa"] = _finite_float(yield_mpa, "plasticity.yield_mpa")
        if out["yield_mpa"] <= 0.0:
            raise ValueError("plasticity.yield_mpa must be > 0")
    hardening = _finite_float(
        canon.get("hardening_mpa", 0.0), "plasticity.hardening_mpa"
    )
    if hardening < 0.0:
        raise ValueError(
            "plasticity.hardening_mpa is the rise of stress per plastic strain in MPa and must "
            "be >= 0; 0 means perfectly plastic (a flat yield plateau). It is not a "
            "ratio of E — for structural steel it is about 1000-2000 MPa."
        )
    out["hardening_mpa"] = hardening
    if "max_increments" in canon:
        inc = canon["max_increments"]
        if isinstance(inc, bool) or not isinstance(inc, int):
            raise ValueError(
                "plasticity.max_increments must be an integer from 1 through 1000"
            )
        if not 1 <= inc <= 1000:
            raise ValueError(
                "plasticity.max_increments must be an integer from 1 through 1000"
            )
        out["max_increments"] = inc
    if "tol" in canon:
        tol = _finite_float(canon["tol"], "plasticity.tol")
        if not 0.0 < tol < 1.0:
            raise ValueError(
                "plasticity.tol is a RELATIVE residual tolerance "
                "(||out-of-balance force|| / ||applied load||) and must be in (0, 1)"
            )
        out["tol"] = tol
    return out


def _solid_ordinals(bodies: list, what: str):
    """A function from a body name (or an ordinal, kept as it is) to its STEP solid ordinal."""
    by_name: dict = {}
    for body in bodies:
        name = body.get("name")
        if isinstance(name, str) and name:
            by_name.setdefault(name, []).append(body)

    def ordinal(ref) -> int:
        if isinstance(ref, int):
            return ref
        matches = by_name.get(ref, [])
        if not matches:
            raise ValueError(f"{what} references unknown body name {ref!r}")
        if len(matches) != 1:
            raise ValueError(
                f"{what} body name {ref!r} is ambiguous; use 1-based STEP solid ordinals"
            )
        values = matches[0].get("source_ordinals")
        if not isinstance(values, list) or not values or any(
            isinstance(value, bool) or not isinstance(value, int) or value <= 0
            for value in values
        ):
            raise ValueError(
                f"{what} body name {ref!r} has no authoritative STEP solid ordinals; "
                "use 1-based STEP solid ordinals or rebuild the engine"
            )
        if len(values) != 1:
            raise ValueError(
                f"{what} body name {ref!r} spans multiple STEP solids {values!r}; "
                "use explicit 1-based STEP solid ordinals to select the intended pair"
            )
        return values[0]

    return ordinal


def _resolve_study_interfaces(interfaces: dict, bodies: list) -> dict:
    """Resolve validated body names using the exporter-authoritative solid ordinals."""
    if not any(
        isinstance(body, str)
        for kind in ("bonded", "contact")
        for pair in interfaces.get(kind, [])
        for body in pair
    ):
        return interfaces
    ordinal = _solid_ordinals(bodies, "interfaces")
    resolved = dict(interfaces)
    for kind in ("bonded", "contact"):
        if kind not in interfaces:
            continue
        resolved[kind] = [[ordinal(a), ordinal(b)] for a, b in interfaces[kind]]
    return resolved


def _build_static_study(
    fixtures,
    loads,
    material,
    mesh_fineness,
    learned_advisor,
    advisor_max_dof,
    doc_id,
    notes: list,
    vtu_path: Optional[str] = None,
    export_system_path: Optional[str] = None,
    target_size_mm: Optional[float] = None,
    min_size_mm: Optional[float] = None,
    plasticity: Optional[dict] = None,
    material_analysis: str = "static",
    interfaces: Optional[dict] = None,
    bond_gap_mm: Optional[float] = None,
    bolts: Optional[list] = None,
    welds: Optional[list] = None,
    joint_gap_mm: float = 0.5,
    body_loads: Optional[dict] = None,
    temperature: Optional[dict] = None,
) -> dict:
    """SETUP stage for run_fea_static / sim_run(analysis="fea_static")."""
    if interfaces is not None:
        simjobs.validate_interfaces(interfaces)
    if bond_gap_mm is not None:
        bond_gap_mm = _finite_float(bond_gap_mm, "bond_gap_mm")
        if bond_gap_mm < 0.0:
            raise ValueError("bond_gap_mm must be finite and >= 0 when given")
    d = _doc(doc_id)
    bodies = _require_sim_geometry(d)
    if interfaces is not None:
        interfaces = _resolve_study_interfaces(interfaces, bodies)
    fixtures = require_list(
        fixtures,
        "fixtures",
        'a list of face queries, e.g. ["bottom"] or '
        '[{"of":"face","side":"bottom","pick":"largest"}]',
    )
    loads = [] if loads is None and (body_loads or temperature) else require_list(
        loads,
        "loads",
        "a list of {face query + force/pressure}, e.g. "
        '[{"face":"top","force":[0,0,-500]}]',
    )
    fixtures = _norm_bc_list(fixtures, "fixtures", unwrap_query=True, notes=notes)
    loads = _norm_bc_list(loads, "loads", notes=notes)
    mesh_fineness = _norm_fineness(mesh_fineness)
    target_size_mm = _norm_mesh_size_mm(target_size_mm, mesh_fineness)
    min_size_mm = _norm_min_size_mm(min_size_mm, target_size_mm)
    vtu_path = _norm_vtu_path(vtu_path)
    export_system_path = _norm_abs_out_path(export_system_path, "export_system_path")
    material = _material_for_doc(material, d, notes,
                                 bodies if material_analysis == "static" else None)
    mat = _resolve_study_material(material, material_analysis)
    plasticity = _norm_plasticity(plasticity, mat)
    if plasticity is not None:
        mat = {**mat, "plasticity": plasticity}
    body_study, body_saved = _build_body_loads(d, body_loads, mat, notes)
    if temperature is not None:
        if bolts:
            raise ValueError("temperature cannot be combined with bolts yet: how far the bolts expand is not modelled.")
        heat_study, heat_saved, mat = _build_temperature(d, coerce_json_or_repr(temperature), mat, notes)
        body_study, body_saved = {**body_study, **heat_study}, {**body_saved, **heat_saved}
    advisor = _advisor_params(learned_advisor, advisor_max_dof)
    # fixtures=[] and "fixtures that resolved to nothing" are DIFFERENT mistakes, and the
    # single old message diagnosed the wrong one — it told a caller who supplied no queries
    # at all to go check its queries with query_geometry(), buying a wasted retry.
    if not fixtures:
        raise _StudyRefusal(
            {
                "ok": False,
                "error": "static FEA needs at least one fixed face — you passed "
                "fixtures=[]. An unconstrained part under load has nothing to "
                "react against (rigid-body motion), so there is no static "
                "solution to report. Pass the mounted face, e.g. fixtures="
                '["bottom"]. fixtures=[] is only meaningful for run_fea_modal, '
                "where it means a free-free modal solve.",
            }
        )
    fixture_sets = _build_fixture_sets(d, fixtures, notes)
    if not fixture_sets:
        raise _StudyRefusal(
            {
                "ok": False,
                "error": "no fixture faces resolved — the face queries you provided "
                "didn't match any surface points. Static FEA requires at least "
                "one fixed face. Use query_geometry() to confirm the face query.",
            }
        )

    # Tightening the bolts is a load case of its own, and so are weight, rotation and heat.
    load_specs = _build_load_specs(d, loads, "static FEA", notes) if loads or not (bolts or body_study) else []
    _reject_fully_constrained_loads(fixture_sets, load_specs, "static FEA")
    check = _setup.setup_check(d, fixture_sets, load_specs)
    # Export only after all setup validation and face resolution succeeds.
    step = _tmp(".step")
    cb.call("doc_export_step", {"doc_id": d, "path": step})
    # Same rule as the export above: the previous .vtu is moved aside only once the
    # setup is known good.
    _archive_existing_vtu(vtu_path, notes)

    study = {
        "step_path": step,
        "material": mat,
        "fixtures": fixture_sets,
        "loads": load_specs,
        "mesh_order": 2,
        "fineness": mesh_fineness,
        **body_study,
    }
    if interfaces is not None:
        study["interfaces"] = interfaces
    if bond_gap_mm is not None:
        study["bond_gap_mm"] = bond_gap_mm
    if target_size_mm is not None:
        # Exactly what a convergence leg sets, so a leg can be re-solved at its own size:
        # `fineness` stays in the payload (the engine reads it only when no explicit size
        # is present) and target_size_mm bypasses the mesh-size governor's band.
        study["target_size_mm"] = target_size_mm
    if min_size_mm is not None:
        # The size-band FLOOR, beside the base size it belongs to: it is what bounds the
        # mesher's feature-resolution descent, so a feature below base/2 is reachable
        # only when this is stated (core/sim/mesher.cpp band.min_len).
        study["min_size_mm"] = min_size_mm
    if bolts:
        study["bolts"] = _joints_from_faces(d, "bolt", bolts, joint_gap_mm)
    if welds is not None:
        study["welds"] = _joints_from_faces(d, "weld", require_list(
            welds, "welds", 'e.g. [{"path":[[0,0,10],[80,0,10]],"leg_mm":5}]'), joint_gap_mm)
    if vtu_path:
        study["vtu_path"] = vtu_path
    if export_system_path:
        study["export_system_path"] = export_system_path
    study.update(advisor)
    return {
        "analysis": "fea_static",
        "doc": d,
        "study": study,
        "material": mat,
        "material_arg": material,
        "fixtures": fixtures,
        "loads": loads,
        "body_loads": body_saved,
        "mesh_fineness": mesh_fineness,
        "target_size_mm": target_size_mm,
        "min_size_mm": min_size_mm,
        "vtu_path": vtu_path,
        "export_system_path": export_system_path,
        "setup_check": check,
        **advisor,
        "step_path": step,
    }


def _build_adaptive_study(
    fixtures,
    loads,
    material,
    mesh_fineness,
    max_passes,
    eta_target,
    learned_advisor,
    advisor_max_dof,
    doc_id,
    notes: list,
    vtu_path: Optional[str] = None,
    body_loads: Optional[dict] = None,
) -> dict:
    """SETUP stage for run_fea_adaptive / sim_run_adaptive."""
    if isinstance(max_passes, bool) or not isinstance(max_passes, int):
        raise ValueError("max_passes must be an integer from 1 through 6")
    if not 1 <= max_passes <= 6:
        raise ValueError("max_passes must be from 1 through 6")
    eta_target = _finite_float(eta_target, "eta_target")
    if eta_target <= 0.0:
        raise ValueError("eta_target must be finite and greater than 0")
    ctx = _build_static_study(
        fixtures,
        loads,
        material,
        mesh_fineness,
        learned_advisor,
        advisor_max_dof,
        doc_id,
        notes,
        vtu_path=vtu_path,
        body_loads=body_loads,
    )
    ctx["study"]["adapt"] = {"max_passes": max_passes, "eta_target": eta_target}
    # _build_static_study supplies its own analysis tag. Override it before _job_meta()
    # serializes this context, or durable collection dispatches the adaptive result through
    # the ordinary static collector after both a synchronous wait and an MCP reconnect.
    ctx["analysis"] = "fea_adaptive"
    ctx["max_passes"] = max_passes
    ctx["eta_target"] = eta_target
    return ctx


def _friction_coefficient(value, name: str) -> float:
    value = _finite_float(value, name)
    if not 0.0 <= value <= 2.0:
        raise ValueError(f"{name} must be a friction coefficient from 0 to 2, got {value}")
    return value


def _friction_pairs(pairs, doc: str) -> list:
    """run_fea_contact's friction_pairs as the engine's [[ordinal, ordinal, coefficient], ...]."""
    out: list = []
    lookup = None
    for row in require_list(pairs, "friction_pairs", 'e.g. [["pin", "bore", 0.2]]'):
        if not isinstance(row, (list, tuple)) or len(row) != 3 or any(
            isinstance(body, bool) or not isinstance(body, (int, str)) for body in row[:2]
        ):
            raise ValueError(
                "friction_pairs rows are [body, body, coefficient]: body names or 1-based STEP "
                f'solid ordinals, e.g. [["pin", "bore", 0.2]]; got {row!r}'
            )
        lookup = lookup or _solid_ordinals(_require_sim_geometry(doc), "friction_pairs")
        a, b = lookup(row[0]), lookup(row[1])
        if a == b or a <= 0 or b <= 0:
            raise ValueError(f"friction_pairs needs two different bodies, got {row!r}")
        if any({a, b} == {x, y} for x, y, _ in out):
            raise ValueError(f"friction_pairs lists bodies {row[0]!r} and {row[1]!r} twice")
        out.append([a, b, _friction_coefficient(row[2], "friction_pairs coefficient")])
    return out


def _build_contact_study(
    fixtures,
    load,
    material,
    max_gap_mm,
    max_iterations,
    mesh_size_mm,
    mesh_order,
    doc_id,
    notes: list,
    vtu_path: Optional[str] = None,
    interface_size_mm: Optional[float] = None,
    min_size_mm: Optional[float] = None,
    plasticity: Optional[dict] = None,
    interfaces: Optional[dict] = None,
    penalty_scale: float = 1.0,
    bond_gap_mm: Optional[float] = None,
    closed_fit: bool = False,
    closed_fit_gap_mm: Optional[float] = None,
    bolts: Optional[list] = None,
    bolt_friction: Optional[float] = None,
    temperature: Optional[dict] = None,
    body_loads: Optional[dict] = None,
    friction: Optional[float] = None,
    friction_pairs: Optional[list] = None,
    welds: Optional[list] = None,
) -> dict:
    """SETUP stage for run_fea_contact.

    Same resolution as a static study — the fixture/load face queries, the STEP export,
    the fully-constrained-load refusal — plus `study.contact`, which switches the engine
    onto the unilateral active-set solve over the mesh's own body interfaces.
    """
    if (
        bond_gap_mm is not None
        and interfaces is None
    ):
        raise ValueError(
            "bond_gap_mm with contact requires interfaces to distinguish bonded "
            "and contact body pairs"
        )
    if not isinstance(closed_fit, bool):
        raise ValueError("closed_fit must be boolean")
    if closed_fit_gap_mm is not None:
        closed_fit_gap_mm = _finite_float(closed_fit_gap_mm, "closed_fit_gap_mm")
        if closed_fit_gap_mm < 0:
            raise ValueError("closed_fit_gap_mm must be non-negative")
        if not closed_fit:
            raise ValueError("closed_fit_gap_mm only applies with closed_fit=True")
    penalty_scale = _finite_float(penalty_scale, "penalty_scale")
    if penalty_scale <= 0.0:
        raise ValueError("penalty_scale must be finite and > 0")
    max_gap_mm = _finite_float(max_gap_mm, "max_gap_mm")
    if max_gap_mm <= 0.0:
        raise ValueError(
            "max_gap_mm must be > 0: it is the widest mesh gap still treated as a "
            "contact candidate. Measure the real clearance (check_interference / "
            "measure) and pass just above it, e.g. 0.2 for a 0.1 mm slip fit."
        )
    max_iterations = _positive_int(max_iterations, "max_iterations")
    if max_iterations > 500:
        raise ValueError("max_iterations must be from 1 through 500")
    if isinstance(mesh_order, bool) or mesh_order not in (1, 2):
        raise ValueError("mesh_order must be 1 (tet4) or 2 (tet10).")
    if mesh_size_mm is not None:
        mesh_size_mm = _finite_float(mesh_size_mm, "mesh_size_mm")
        if mesh_size_mm <= 0.0:
            raise ValueError("mesh_size_mm must be finite and > 0 when given")
    min_size_mm = _norm_min_size_mm(min_size_mm, mesh_size_mm)
    if interface_size_mm is not None:
        interface_size_mm = _finite_float(interface_size_mm, "interface_size_mm")
        if interface_size_mm <= 0.0:
            raise ValueError(
                "interface_size_mm must be finite and > 0 when given: it is the element "
                "size the CONTACT FACES are refined to (locally), so pass a size that "
                "resolves the measured clearance — about a quarter of it."
            )
    if bolts is not None:
        bolts = require_list(
            bolts, "bolts", 'e.g. [{"head":[0,0,20],"nut":[0,0,0],"size":"M8","grade":"8.8"}]')
    if friction is not None:
        friction = _friction_coefficient(friction, "friction")
    if friction_pairs is not None:
        friction_pairs = _friction_pairs(friction_pairs, _doc(doc_id))
    if friction or any(row[2] for row in friction_pairs or []):
        if plasticity is not None:
            raise ValueError("friction cannot be combined with plasticity yet: leave one of them out")
        if bolt_friction is not None:
            raise ValueError(
                "give the friction of a bolted joint once: friction (solved, faces may slide) or "
                "bolt_friction (faces grip, checked afterwards)"
            )
    ctx = _build_static_study(
        fixtures,
        [] if load is None and (bolts or body_loads or temperature) else require_list(
            load,
            "load",
            "a face query plus a force or pressure, e.g. "
            '{"face":"top","force":[0,0,-500]}',
        ),
        material,
        0.5,
        False,
        0,
        doc_id,
        notes,
        vtu_path=vtu_path,
        plasticity=plasticity,
        interfaces=interfaces,
        bond_gap_mm=bond_gap_mm,
        bolts=bolts,
        welds=welds,
        joint_gap_mm=max_gap_mm,
        body_loads=body_loads,
        temperature=temperature,
    )
    if bolt_friction is not None:
        ctx["study"]["bolt_friction"] = _finite_float(bolt_friction, "bolt_friction")
    ctx["study"]["mesh_order"] = mesh_order
    if mesh_size_mm is not None:
        ctx["study"]["target_size_mm"] = mesh_size_mm
    if min_size_mm is not None:
        ctx["study"]["min_size_mm"] = min_size_mm
    ctx["min_size_mm"] = min_size_mm
    ctx["study"]["contact"] = {
        "enabled": True,
        "max_gap_mm": max_gap_mm,
        "max_iterations": max_iterations,
        "penalty_scale": penalty_scale,
        "closed_fit": closed_fit,
    }
    if friction is not None:
        ctx["study"]["contact"]["friction"] = friction
    if friction_pairs:
        ctx["study"]["contact"]["friction_pairs"] = friction_pairs
    if closed_fit_gap_mm is not None:
        ctx["study"]["contact"]["closed_fit_gap_mm"] = closed_fit_gap_mm
    if interface_size_mm is not None:
        ctx["study"]["contact"]["interface_size_mm"] = interface_size_mm
    ctx["interface_size_mm"] = interface_size_mm
    ctx["plasticity"] = ctx["study"]["material"].get("plasticity")
    # A face filter wider than the clearance is a defect the caller can fix from the
    # reply, and the comparison needs neither a mesh nor a solve — so it is said now,
    # not after minutes of meshing and an engine refusal.
    _warn_bc_filters_across_clearance(ctx["study"], max_gap_mm, notes)
    # _build_static_study tags itself "fea_static"; the durable collector dispatches on
    # this tag, so leaving it would collect a contact run through the static collector
    # and drop the contact verdict.
    ctx["analysis"] = "fea_contact"
    ctx["max_gap_mm"] = max_gap_mm
    ctx["max_iterations"] = max_iterations
    ctx["penalty_scale"] = penalty_scale
    ctx["mesh_size_mm"] = mesh_size_mm
    ctx["mesh_order"] = mesh_order
    return ctx


# The settings of run_fea_contact that a fatigue study takes too. Friction is not one of them: with it
# the stress depends on the loads before, so there is no stress range to give a life from.
_FATIGUE_CONTACT_KEYS = ("max_gap_mm", "max_iterations", "mesh_size_mm", "min_size_mm", "interface_size_mm",
                         "interfaces", "bond_gap_mm", "penalty_scale", "closed_fit", "closed_fit_gap_mm")


def _fatigue_contact_settings(contact) -> dict:
    """The contact= argument of run_fea_fatigue as keyword arguments of _build_contact_study."""
    contact = coerce_json_or_repr(contact)
    if contact is None or contact is True:
        return {}
    if not isinstance(contact, dict):
        raise ValueError('contact must be an object such as {"max_gap_mm": 0.2}, or {} for the defaults')
    if any(contact.get(key) for key in ("friction", "friction_pairs", "bolt_friction")):
        raise ValueError(
            "fatigue cannot take friction: it gives the stress of a load applied once, not the stress range "
            "of a repeated load. Leave it out here and check sliding with run_fea_contact.")
    unknown = [key for key in contact if key not in _FATIGUE_CONTACT_KEYS]
    if unknown:
        raise ValueError(f"contact has unknown settings {unknown!r}; it takes {list(_FATIGUE_CONTACT_KEYS)}")
    return {key: value for key, value in contact.items() if value is not None}


def _collect_adaptive(ctx: dict, res: dict, notes: list) -> dict:
    """Collect adaptive FEA without disguising an under-resolved pass as static success."""
    if not res.get("ok"):
        return _collect_static(ctx, res, notes)
    adapt = res.get("adapt")
    if not isinstance(adapt, dict):
        return {
            "ok": False,
            "doc_id": ctx["doc"],
            "error": "adaptive solver reported success without convergence metadata.",
        }
    try:
        global_eta = _finite_float(adapt.get("global_eta"), "adapt.global_eta")
        eta_target = _finite_float(adapt.get("eta_target"), "adapt.eta_target")
        passes_run = _positive_int(adapt.get("passes_run"), "adapt.passes_run")
    except ValueError as exc:
        return {
            "ok": False,
            "doc_id": ctx["doc"],
            "error": f"adaptive solver returned incomplete convergence metadata: {exc}",
        }
    passes = adapt.get("passes")
    eta_target_met = adapt.get("eta_target_met")
    stop_reason = adapt.get("stop_reason")
    if global_eta < 0.0 or eta_target <= 0.0:
        return {
            "ok": False,
            "doc_id": ctx["doc"],
            "error": "adaptive solver returned invalid global_eta or eta_target.",
        }
    if (
        not isinstance(passes, list)
        or len(passes) != passes_run
        or not all(isinstance(item, dict) for item in passes)
    ):
        return {
            "ok": False,
            "doc_id": ctx["doc"],
            "error": "adaptive solver returned missing or inconsistent pass metadata.",
        }
    if (
        not isinstance(eta_target_met, bool)
        or not isinstance(stop_reason, str)
        or not stop_reason
    ):
        return {
            "ok": False,
            "doc_id": ctx["doc"],
            "error": "adaptive solver returned invalid eta_target_met or stop_reason.",
        }

    if eta_target_met:
        resolution_note = (
            "The adaptive error target was met; the reported field is from the final "
            "refined mesh."
        )
    else:
        resolution_note = (
            "The adaptive error target was not met; this result is under-resolved and is "
            "retained for diagnosis, not presented as a converged static result."
        )
    out = _collect_static(
        ctx,
        res,
        notes,
        study_type="fea_adaptive",
        study_name="Adaptive static stress",
        study_extra={
            "adapt": adapt,
            "converged": eta_target_met,
            "resolution_note": resolution_note,
        },
    )
    static_ok = bool(out.get("ok"))
    out.update(
        {
            "global_eta": global_eta,
            "eta_target": eta_target,
            "eta_target_met": eta_target_met,
            "passes_run": passes_run,
            "passes": passes,
            "stop_reason": stop_reason,
            "adapt": adapt,
            "converged": static_ok and eta_target_met,
            "resolution_note": resolution_note,
        }
    )
    if not static_ok:
        return out
    if not eta_target_met:
        out["ok"] = False
        out["error"] = (
            f"adaptive solve stopped without meeting eta_target={eta_target:g} "
            f"(global_eta={global_eta:g}, stop_reason={stop_reason}); the final-pass "
            "diagnostics are retained below but are not a converged result."
        )
    return out


def _fixture_parts(fixture) -> tuple:
    """The face query of a normalized fixture, and how it holds: {dofs?, stiffness_n_mm?}."""
    how = ({k: fixture[k] for k in ("dofs", "stiffness_n_mm") if k in fixture}
           if isinstance(fixture, dict) and "face" in fixture else {})
    return (fixture["face"] if how else fixture), how


def _build_fixture_sets(d: str, fixtures: list, notes: Optional[list] = None) -> list:
    """The facesets of normalized fixtures (see _norm_bc_list), one or more for each query."""
    out: list = []
    for q in fixtures:
        # A roller / symmetry support or one that gives way: {"face": query, "dofs": [axes], "stiffness_n_mm": k}.
        q, how = _fixture_parts(q)
        # One query can match several faces; each resolved faceset keeps the QUERY as
        # its label so an engine refusal names what the caller wrote, not an ordinal
        # into the expanded list.
        label = _selector_text(q)
        for fs in _faces_told(d, q, "fixtures", notes):
            if isinstance(fs, dict):
                fs["selector"] = label
                fs.update(how)
            out.append(fs)
    return out


def _build_modal_study(
    fixtures,
    material,
    mesh_fineness,
    learned_advisor,
    advisor_max_dof,
    doc_id,
    notes: list,
    vtu_path: Optional[str] = None,
    masses: Optional[list] = None,
    mesh_size_mm: Optional[float] = None,
    interfaces: Optional[dict] = None,
    loads: Optional[Union[list, str]] = None,
    body_loads: Optional[dict] = None,
    temperature: Optional[dict] = None,
    bolts: Optional[list] = None,
    welds: Optional[list] = None,
) -> dict:
    """SETUP stage for run_fea_modal / sim_run(analysis="fea_modal")."""
    if bolts is not None:
        bolts = require_list(
            bolts, "bolts", 'e.g. [{"head":[0,0,20],"nut":[0,0,0],"size":"M8","grade":"8.8"}]')
        if bolts and temperature is not None:
            raise ValueError("temperature cannot be combined with bolts yet: how far the bolts expand is not modelled.")
    if welds is not None:
        welds = require_list(welds, "welds", 'e.g. [{"path":[[0,0,10],[80,0,10]],"leg_mm":5}]')
    if isinstance(body_loads, dict) and body_loads.get("masses"):
        raise ValueError("Pass attached masses as masses=[...]. They swing with the part, and with "
                         "body_loads={\"gravity_g\": [...]} they pull on it too.")
    if interfaces is not None:
        simjobs.validate_interfaces(interfaces)
    d = _doc(doc_id)
    bodies = _require_sim_geometry(d)
    if interfaces is not None:
        interfaces = _resolve_study_interfaces(interfaces, bodies)
    fixtures = require_list(
        fixtures, "fixtures", 'a list of face queries held fixed, e.g. ["bottom"]'
    )
    fixtures = _norm_bc_list(fixtures, "fixtures", unwrap_query=True, notes=notes)
    mesh_fineness = _norm_fineness(mesh_fineness)
    mesh_size_mm = _norm_mesh_size_mm(mesh_size_mm, mesh_fineness)
    vtu_path = _norm_vtu_path(vtu_path)
    material = _material_for_doc(material, d, notes, bodies)
    mat = _resolve_study_material(material, "modal")
    if interfaces is None and "per_body" in mat and not (bolts or welds):
        # Bodies of different materials stay separate meshes, so something must join them.
        interfaces = {"default": "bonded"}
        notes.append("interfaces: bodies that touch were bonded; pass interfaces= to leave a "
                     "pair free")
    advisor = _advisor_params(learned_advisor, advisor_max_dof)
    fixture_sets = _build_fixture_sets(d, fixtures, notes)
    # F6 (free-free modal): when fixtures=[] the caller is requesting an unconstrained
    # solve — the C++ fea_modal_solve handles empty fixed_nodes by computing the full
    # 6 rigid-body modes near 0 Hz followed by the elastic modes. Only reject when the
    # caller DID supply fixture queries but NONE of them resolved to real face points
    # (which is almost certainly a geometry-query mistake, not intentional free-free).
    if fixtures and not fixture_sets:
        raise _StudyRefusal(
            {
                "ok": False,
                "error": "no fixture faces resolved — "
                "the face queries you provided didn't match any surface points. "
                "Use query_geometry() to find the right face query, or pass "
                "fixtures=[] for a free-free (unconstrained) solve.",
            }
        )
    mass_specs = _build_mass_specs(d, masses, notes)
    loads = _norm_bc_list(require_list(
        loads, "loads", 'a list of {face query + force/pressure}, e.g. [{"face":"top","force":[0,0,-500]}]'),
        "loads", notes=notes) if loads else []
    body_study, body_saved = _build_body_loads(d, body_loads, mat, notes)
    if temperature is not None:
        heat_study, heat_saved, mat = _build_temperature(d, coerce_json_or_repr(temperature), mat, notes)
        body_study, body_saved = {**body_study, **heat_study}, {**body_saved, **heat_saved}
    if (loads or body_study) and not fixture_sets:
        raise ValueError("A part that carries a load or is heated needs fixtures that hold it.")
    load_specs = _build_load_specs(d, loads, "modal FEA", notes) if loads else []
    _reject_fully_constrained_loads(fixture_sets, load_specs, "modal FEA")
    # Export only after all supplied fixtures have resolved.
    step = _tmp(".step")
    cb.call("doc_export_step", {"doc_id": d, "path": step})
    _archive_existing_vtu(vtu_path, notes)
    # Modal bending accuracy requires the same quadratic discretization as the
    # engine's direct STEP-backed modal path. A first-order graded-tet mesh
    # over-stiffens the first free-free elastic mode by ~40%.
    study = {
        "step_path": step,
        "material": mat,
        "fixtures": fixture_sets,
        "mesh_order": 2,
        "fineness": mesh_fineness,
        **({"loads": load_specs} if load_specs else {}),
        **body_study,
    }
    if vtu_path:
        study["vtu_path"] = vtu_path
    if mesh_size_mm is not None:
        study["target_size_mm"] = mesh_size_mm
    if interfaces is not None:
        study["interfaces"] = interfaces
    if bolts:
        study["bolts"] = _joints_from_faces(d, "bolt", bolts, 0.5)
        study["contact"] = {"max_gap_mm": 0.5}
    if welds:
        study["welds"] = _joints_from_faces(d, "weld", welds, 0.5)
    if mass_specs:
        study["masses"] = mass_specs
        notes.append("attached masses: " + "; ".join(
            f"{m['mass_g']:g} g on {m['faces']['selector']}"
            + (f" at {m['at']} mm" if "at" in m else " at the face centroid")
            for m in mass_specs))
    study.update(advisor)
    return {
        "analysis": "fea_modal",
        **({"masses": masses} if mass_specs else {}),
        **({"loads": loads} if loads else {}),
        **({"body_loads": body_saved} if body_saved else {}),
        **({"interfaces": interfaces} if interfaces is not None else {}),
        **{k: study[k] for k in ("bolts", "welds") if k in study},
        **({"target_size_mm": mesh_size_mm} if mesh_size_mm is not None else {}),
        "doc": d,
        "study": study,
        "material": mat,
        "material_arg": material,
        "fixtures": fixtures,
        "fixture_sets": fixture_sets,
        # Nothing holds it in every direction, so its first modes may be rigid motions.
        "free_free": all(len(f.get("dofs") or (0, 1, 2)) < 3 for f in fixture_sets),
        "mesh_fineness": mesh_fineness,
        "vtu_path": vtu_path,
        **advisor,
        "step_path": step,
    }


# core/sim/fea_static.cpp clamps yield/stress into [0, 15]; 15 therefore means "saturated",
# not "15x margin", and an unloaded study used to report exactly that (see _build_load_specs).
_FOS_CAP = 15.0


# The release-evidence fields the engine attaches BESIDE `summary` (never inside it):
#   mesh_quality  aspect/jacobian extremes, pct_poor, min tet volume, node/elem counts,
#                 order, char_len_mm (the DELIVERED element size in mm — the mesh-size
#                 governor sizes against an element budget, so it is routinely not the
#                 requested target_size_mm; null when the route meshed nothing itself),
#                 connected_components / unfixed_components (the mechanism gate)
#                 and thin_wall_ratio (wall thickness in element sizes)
#   reactions     applied vs reaction force/moment plus equilibrium_error_pct (static family
#                 only — a modal or thermal solve has no applied load to balance)
#   plausibility  max_disp_over_bbox_diag + flag: an "implausible" flag means the peak
#                 displacement exceeded the whole part, so the small-strain assumption the
#                 solve is built on is broken and the number is not a deflection
#   warnings      the engine's own top-level warning strings (displacement_implausible, …)
#   provenance    engine_build_id / polymesh_commit / solver / mesher / timestamp_utc
#   vtu_path      the .vtu the solve wrote, present only when the study requested one
# They are forwarded VERBATIM into the reply and into the persisted study: an evidence packet
# must show what the solver reported, not a value this file re-derived. A key the engine did
# not send stays ABSENT rather than becoming a null the reader has to interpret.
#   ranges        how far the numbers move with the inputs of study.scatter and study.variants
#   contact       the unilateral-contact block of a run_fea_contact solve: candidate vs
#                 active pair counts, iterations, converged, per-body-pair resultant and
#                 peak pressure, held_by_contact_only, and the tangential-stabilizer share
_EVIDENCE_KEYS = (
    "mesh_quality",
    "reactions",
    "body_load",
    "temperature_load",
    "plausibility",
    "warnings",
    "provenance",
    "vtu_path",
    "contact",
    "bolts",
    "joint",
    "welds",
    "plasticity",
    "material",
    "directional",
    "ranges",
)


def _evidence_fields(res: dict) -> dict:
    """The engine's mesh-quality / equilibrium / provenance / VTU record, as sent."""
    if not isinstance(res, dict):
        return {}
    return {k: res[k] for k in _EVIDENCE_KEYS if res.get(k) is not None}


def _solver_warnings(res: dict) -> dict:
    """Only the engine's warnings, for a reply whose numbers are derived from the solve."""
    return {"warnings": res["warnings"]} if res.get("warnings") else {}


def _setup_fields(ctx: dict, res: dict) -> dict:
    """The resolved setup, and what its numbers say about this result."""
    out: dict = {}
    if isinstance(ctx.get("setup_check"), dict):
        out["setup_check"] = ctx["setup_check"]
    warning = _setup.material_warning(ctx.get("material") or {})
    if warning:
        out["material_warning"] = warning
    return out


def _collect_static(
    ctx: dict,
    res: dict,
    notes: list,
    *,
    study_type: str = "fea_static",
    study_name: str = "Static stress",
    study_extra: Optional[dict] = None,
) -> dict:
    """COLLECT stage for a static-shaped solve — the one reply-envelope implementation."""
    d = ctx["doc"]
    mat = ctx.get("material") or {}
    if not res.get("ok"):
        return {"ok": False, "doc_id": d, "error": res.get("error", "solve failed")}
    summary = res.get("summary")
    if not isinstance(summary, dict):
        return {
            "ok": False,
            "doc_id": d,
            "error": "static solver reported success without a result summary.",
        }
    # No safety factor: summary.fos_note says why, or summary.draft for linear elements.
    not_valid = part_movement.not_valid(summary)
    needed = ("max_von_mises_mpa", "max_disp_mm") + (
        () if not_valid or summary.get("draft") else ("min_fos",))
    try:
        values = {k: _finite_float(summary.get(k), f"summary.{k}") for k in needed}
        counts = {
            k: _positive_int(res.get(k), k) for k in ("n_dof", "n_elems", "n_nodes")
        }
    except ValueError as exc:
        return {
            "ok": False,
            "doc_id": d,
            "error": f"static solver returned an incomplete/non-finite result: {exc}",
        }
    if any(values[k] < 0.0 for k in needed):
        return {
            "ok": False,
            "doc_id": d,
            "error": "static solver returned a negative stress, displacement, or factor "
            "of safety; the result is physically invalid.",
        }
    if values["max_von_mises_mpa"] == 0.0 and values["max_disp_mm"] == 0.0:
        return {
            "ok": False,
            "doc_id": d,
            "error": "a non-zero load produced an identically zero stress/displacement "
            "field; refusing false success. Confirm the load is not entirely on "
            "fixed nodes and that its face resolves onto the mesh.",
        }
    if counts["n_dof"] < 3 * counts["n_nodes"]:
        return {
            "ok": False,
            "doc_id": d,
            "error": "static solver returned an inconsistent mesh envelope: n_dof is "
            "smaller than three translational DOFs per node.",
        }
    summary = {**summary, **values}
    advisor = res.get("advisor")
    advisor_record = {"advisor": advisor} if isinstance(advisor, dict) else {}
    evidence = {**_evidence_fields(res), **_setup_fields(ctx, res)}
    wall = ((res.get("mesh_quality") or {}).get("underresolved_wall") or {}).get("min_wall_mm")
    if isinstance(wall, (int, float)) and math.isfinite(wall) and wall > 0:
        evidence["doc_geom"] = {"min_wall_mm": wall}
    spots = copy.deepcopy(res.get("hot_spots") or [])
    low_fos = copy.deepcopy(res.get("low_fos_regions") or [])
    if spots:
        try:
            from .fea_probe import attribute_hot_spots
            combined, edge_data = attribute_hot_spots(
                d, spots + low_fos, res.get("hot_spot_cluster_radius_mm") or 0.0)
            spots, low_fos = combined[:len(spots)], combined[len(spots):]
            if edge_data.get("error") or edge_data.get("truncated"):
                evidence["sharp_edge_assessment_incomplete"] = (
                    edge_data.get("error") or "edge analysis was truncated")
            radii = [b.get("radius_mm") for b in edge_data.get("concave_blends", [])
                     if isinstance(b.get("radius_mm"), (int, float)) and b["radius_mm"] > 0]
            if radii:
                evidence.setdefault("doc_geom", {})["min_fillet_radius_mm"] = min(radii)
        except Exception as exc:  # Geometry attribution is not the solve.
            evidence["hot_spot_attribution_unavailable"] = str(exc)
        summary["hot_spots"] = spots
        summary["hot_spot_cluster_radius_mm"] = res.get("hot_spot_cluster_radius_mm")
        summary["hot_spot_note"] = ("Unmasked nodal peaks separated by one delivered mesh size; "
                                    "FoS may be capped at 15 and peaks may be singular.")
        # "Refine there" is wrong advice at a sharp corner or edge: that mark says what helps.
        at_corner = loose_elements.block_name(summary, "max_von_mises_mpa") in ("inner_corner", "contact_edges")
        unresolved = None if at_corner else _setup.peak_note(spots)
        if unresolved:
            evidence["peak_note"] = unresolved
    if "low_fos_regions" in res:
        summary["low_fos_regions"] = low_fos
        summary["low_fos_note"] = ("Lowest unmasked nodal FoS regions; the solver caps "
                                   "FoS at 15. A missing field is not a pass.")
    if "median_von_mises_mpa" in res:
        summary["median_von_mises_mpa"] = res["median_von_mises_mpa"]
    # Persist setup+results into the doc so they save inside the .step+.
    study_record = {
        "type": study_type,
        "name": f"{study_name} ({mat.get('name', ctx.get('material_arg'))})",
        "engine": "cpp",
        "material": mat,
        "fixtures": ctx.get("fixtures"),
        "loads": ctx.get("loads"),
        **(ctx.get("body_loads") or {}),
        "mesh_fineness": ctx.get("mesh_fineness"),
        # Absent unless the caller stated an exact size: a persisted study whose
        # mesh_fineness is the untouched default must not read as "meshed at 0.5" when
        # target_size_mm is what the mesher actually honoured.
        **({"target_size_mm": ctx["target_size_mm"]}
           if ctx.get("target_size_mm") is not None else {}),
        # Same rule for the band floor: it is only in the record when it was stated, and
        # it is part of the discretization the numbers above belong to.
        **({"min_size_mm": ctx["min_size_mm"]}
           if ctx.get("min_size_mm") is not None else {}),
        "learned_advisor": ctx.get("learned_advisor", False),
        "advisor_max_dof": ctx.get("advisor_max_dof", 0),
        "results": summary,
        "n_dof": counts["n_dof"],
        "n_elems": counts["n_elems"],
        "n_nodes": counts["n_nodes"],
        "mesh": res.get("mesh_type_used"),
        "solver_notes": res.get("solver_notes", []),
        **advisor_record,
        **evidence,
    }
    # Bolts and welds are setup under these keys, so a reopened study runs with them again.
    joints = ctx.get("joints")
    if joints:
        study_record["joint_results"] = {k: evidence[k] for k in ("bolts", "welds") if k in evidence}
        study_record.update(joints)
    if study_extra:
        study_record.update(study_extra)
    sid = _persist_study(d, study_record)
    # The engine's sim_run_static reply also carries n_elems / n_nodes / mesh_type_used /
    # solver_notes; only n_dof was forwarded, so a caller could not see the mesh it just
    # solved on (no way to judge whether a refinement is needed) and any solver WARNING
    # was dropped on the floor. Measured 2026-07-30: engine keys n_elems/n_nodes present,
    # reply had neither.
    out = {
        "ok": True,
        "doc_id": d,
        "material": mat.get("name", ctx.get("material_arg")),
        "summary": summary,
        "n_dof": counts["n_dof"],
        "n_elems": counts["n_elems"],
        "n_nodes": counts["n_nodes"],
        "mesh": res.get("mesh_type_used"),
        "saved_to_study": bool(sid),
        "study_id": sid,
        **evidence,
    }
    if res.get("solver_notes"):
        out["solver_notes"] = res["solver_notes"]
    if advisor_record:
        out.update(advisor_record)
    # min_fos saturates at 15 (core/sim/fea_static.cpp clamp_fos) — say so, otherwise a cap
    # is read as a computed margin.
    if not_valid:
        out["fos_note"] = not_valid
    elif values.get("min_fos", 0.0) >= _FOS_CAP:
        out["fos_note"] = (
            f"min_fos is 15 or more: the solver's saturation cap is {_FOS_CAP:g}, so quote it as "
            '"15 or more", never as exactly 15.'
        )
    if not sid:
        # _persist_study is best-effort and swallows its own errors; reporting a flat True
        # would be a verdict we never checked (and after a background job collected in a
        # LATER agent turn the document is legitimately no longer open here).
        out["study_not_saved_reason"] = (
            f"the results could not be written into document {d} (it is not open in this "
            "process). The numbers above are unaffected."
        )
    return _interpreted(out, notes)


def _collect_contact(ctx: dict, res: dict, notes: list) -> dict:
    """COLLECT stage for a unilateral-contact solve.

    The reply envelope is the static one (summary + mesh_quality + reactions +
    provenance + vtu_path), and `contact` rides beside it through _EVIDENCE_KEYS. What
    this adds is the refusal a static collector cannot make: a contact run whose reply
    carries no contact block was not a contact solve, whatever else it computed.
    """
    if res.get("ok"):
        contact = res.get("contact")
        if not isinstance(contact, dict) or contact.get("candidate_pairs") is None:
            return {
                "ok": False,
                "doc_id": ctx.get("doc"),
                "error": "the solver reported success without a contact block, so there "
                "is no evidence any interface was evaluated. Refusing to present it "
                "as a contact result.",
            }
    out = _collect_static(
        ctx, res, notes, study_type="fea_contact", study_name="Contact"
    )
    if not out.get("ok"):
        # Forward the engine's contact evidence onto the refusal as well.
        if isinstance(res.get("contact"), dict):
            out["contact"] = res["contact"]
        for key in ("provenance", "mesh_quality", "n_elems", "n_nodes", "elapsed_s"):
            if key in res:
                out[key] = res[key]
        # A plastic collapse refusal is only actionable with the load fraction it
        # reached, so the plasticity block rides on the refusal too.
        if isinstance(res.get("plasticity"), dict):
            out["plasticity"] = res["plasticity"]
        for key in ("bolts", "welds"):
            if isinstance(res.get(key), dict):
                out[key] = res[key]
        return out
    contact = out.get("contact") or {}
    active = contact.get("active_pairs")
    if active == 0 and not out.get("welds"):
        out["contact_note"] = (
            "NO contact pair carried load: every candidate separated under this load, so "
            "these numbers are the two bodies solved independently, not a contact result. "
            "Check the load direction (a unilateral contact carries compression only) and "
            "that max_gap_mm covers the real clearance."
        )
    elif not (out.get("bolts") or out.get("welds")) and contact.get("tangential_force_fraction", 0.0) > 0.05:
        out["contact_note"] = (
            "the frictionless tangential stabilizer is carrying "
            f"{contact['tangential_force_fraction'] * 100:.1f}% of the contact resultant, "
            "which means the seated part is only held sideways by that numerical spring. "
            "Add the real tangential restraint (a fixture, or a second contact face) "
            "before trusting the shear-driven stresses."
        )
    return out


def _saved_joints(meta: dict, reply: dict) -> dict:
    """The bolts and welds of a saved study are its input, so what the engine says about the bolts goes beside them."""
    return {**{k: meta[k] for k in ("bolts", "welds") if meta.get(k)},
            **({"joint_results": {"bolts": reply.get("bolts")}} if meta.get("bolts") else {})}


def _collect_modal(
    ctx: dict,
    freqs: list,
    n_modes: int,
    notes: list,
    diagnostics: Optional[dict] = None,
    all_freqs: Optional[list] = None,
) -> dict:
    """COLLECT stage for a modal solve. `all_freqs` is every solved frequency of a part that may move freely."""
    d = ctx["doc"]
    mat = ctx.get("material") or {}
    if len(freqs) < n_modes:
        return {
            "ok": False,
            "doc_id": d,
            "error": f"modal solver returned only {len(freqs)}/{n_modes} requested modes; "
            "refusing a partial mode list.",
        }
    try:
        freqs = [
            _finite_float(f, f"freqs_hz[{i}]") for i, f in enumerate(freqs[:n_modes])
        ]
    except ValueError as exc:
        return {
            "ok": False,
            "doc_id": d,
            "error": f"modal solver returned a non-finite frequency: {exc}",
        }
    if any(f < 0.0 for f in freqs):
        return {
            "ok": False,
            "doc_id": d,
            "error": "modal solver returned a negative frequency; the eigensolution is "
            "not physically reportable.",
        }
    if any(b < a for a, b in zip(freqs, freqs[1:])):
        return {
            "ok": False,
            "doc_id": d,
            "error": "modal solver returned frequencies out of ascending order; refusing "
            "a mode list whose numbering is not the requested lowest-first order.",
        }
    # A free part spends its first six modes on rigid motion, so "the first n" can hold no
    # vibration at all; the solve already over-requests, so report the elastic ones too.
    rigid = int((diagnostics or {}).get("n_rigid_modes") or 0) if all_freqs else 0
    elastic = [float(f) for f in all_freqs[rigid:rigid + n_modes]] if rigid else None
    modal_meta: dict = {}
    if diagnostics is not None:
        try:
            n_nodes = _positive_int(diagnostics.get("n_nodes"), "modal result.n_nodes")
            n_dof = _positive_int(diagnostics.get("n_dof"), "modal result.n_dof")
        except ValueError as exc:
            return {
                "ok": False,
                "doc_id": d,
                "error": f"modal solver returned incomplete mesh diagnostics: {exc}",
            }
        if n_dof < 3 * n_nodes:
            return {
                "ok": False,
                "doc_id": d,
                "error": "modal solver returned an inconsistent mesh envelope: n_dof is "
                "smaller than three translational DOFs per node.",
            }
        modal_meta = {
            "n_nodes": n_nodes,
            "n_dof": n_dof,
            "mesh": diagnostics.get("mesh_type_used"),
            "solver_notes": diagnostics.get("solver_notes", []),
        }
        if isinstance(diagnostics.get("advisor"), dict):
            modal_meta["advisor"] = diagnostics["advisor"]
        for key in ("interfaces", "steady_load", "body_load", "all_modes_counted", "effective_mass",
                    "n_rigid_modes", "up_to_hz", "modes_below", "mass_percent"):
            if diagnostics.get(key) is not None:
                modal_meta[key] = diagnostics[key]
        # The solve of a part that its supports let move goes beyond the modes listed.
        mass = modal_meta.get("effective_mass") or {}
        if all_freqs and mass.get("percent"):
            rows = mass["percent"][:rigid + n_modes]
            modal_meta["effective_mass"] = {
                **mass, "percent": rows, "sum_percent": [round(sum(row[c] for row in rows), 3) for c in range(6)]}
        # mesh_quality / provenance / vtu_path ride the same diagnostics payload; a modal
        # solve carries no `reactions` (there is no applied load to balance).
        modal_meta.update(_evidence_fields(diagnostics))
        if errors := diagnostics.get("mesh_error_percent"):
            modal_meta["mesh_error_percent"] = errors[:n_modes]
            if elastic is not None:
                errors = modal_meta["elastic_mesh_error_percent"] = errors[rigid:rigid + n_modes]
                # The solve went beyond the modes asked for; a warning about only those is left out.
                if "warnings" in modal_meta and all(e is not None and e <= 3.0 for e in errors):
                    modal_meta["warnings"] = [
                        w for w in modal_meta["warnings"] if not w.startswith("mesh_too_coarse:")]
    modal_meta.update(_setup_fields(ctx, {}))
    if elastic is not None:
        modal_meta["elastic_freqs_hz"] = elastic
    sid = _persist_study(
        d,
        {
            "type": "fea_modal",
            "name": "Modal (mixed materials)" if "per_body" in mat
            else f"Modal ({mat.get('name', ctx.get('material_arg'))})",
            "engine": "cpp",
            "material": mat,
            "fixtures": ctx.get("fixtures"),
            **{k: ctx[k] for k in ("masses", "loads", "target_size_mm", "interfaces") if ctx.get(k)},
            **(ctx.get("body_loads") or {}),
            "n_modes": n_modes,
            "mesh_fineness": ctx.get("mesh_fineness"),
            "learned_advisor": ctx.get("learned_advisor", False),
            "advisor_max_dof": ctx.get("advisor_max_dof", 0),
            "results": {"freqs_hz": freqs, "n_modes": len(freqs)},
            **modal_meta,
            **_saved_joints(ctx, modal_meta),
        },
    )
    out = {
        "ok": True,
        "doc_id": d,
        "material": mat.get("name", ctx.get("material_arg")),
        "freqs_hz": freqs,
        "n_modes": len(freqs),
        "saved_to_study": bool(sid),
        **modal_meta,
    }
    if not sid:
        out["study_not_saved_reason"] = (
            f"the results could not be written into document {d} (it is not open in this "
            "process). The frequencies above are unaffected."
        )
    return _interpreted(out, notes)


def _modal_solve_n(n_modes: int, free_free: bool) -> int:
    """How many modes to ask for. The first six of a free part are rigid motions."""
    return n_modes + 6 if free_free else n_modes


def _launch_levels(given: Any) -> tuple:
    """(points, None) for a list, (points, where they come from) for the name of a standard's levels."""
    if isinstance(given, str) and not given.lstrip().startswith(("[", "{")):
        given = {"profile": given.strip()}
    elif isinstance(given, str):
        given = json.loads(given)
    if not isinstance(given, dict):
        return given, None
    if unknown := set(given) - {"profile", "mass_kg"}:
        raise ValueError(f"psd_breakpoints has unsupported keys {sorted(unknown)!r}; use profile and mass_kg.")
    params = {"profile": str(given.get("profile") or "")}
    if given.get("mass_kg") is not None:
        params["mass_kg"] = _finite_float(given["mass_kg"], "psd_breakpoints.mass_kg")
        if params["mass_kg"] <= 0.0:
            raise ValueError("psd_breakpoints.mass_kg must be above 0.")
    levels = cb.call("sim_launch_levels", params)
    if not levels.get("ok"):
        raise ValueError(f"psd_breakpoints: {levels.get('error')}")
    unit = f", for a unit of {params['mass_kg']:g} kg" if "mass_kg" in params else ""
    return levels["psd"], f"{levels['source']}{unit}, {levels['grms']:.3g} g RMS"


def _log_sweep(lo: float, hi: float, count: int = 200) -> list:
    return [lo * (hi / lo) ** (i / (count - 1.0)) for i in range(count)]


# ------------------------------------------------------- durable job wiring
# Every heavy solve below runs its SOLVE stage in a child process tracked by the SQLite
# registry in services/sim/jobs.py. What stays in this process is the SETUP (it needs the
# live document to resolve face queries and export geometry) and the COLLECT (it writes
# the solved study back into that document). The child gets a payload that is pure JSON
# and references only files on disk, so it shares nothing with this process and can be
# killed, polled from a later turn, or collected by a completely different server after a
# restart.
#
# There is exactly ONE collector per job kind and the synchronous tool calls the SAME one,
# so an asynchronous answer equals the synchronous answer by construction.

#: Analyses `sim_run` will start. Every heavy solver is durable now; this list is only the
#: subset `sim_run`'s own argument surface (fixtures/loads/material/n_modes) can express.
_ASYNC_ANALYSES = ("fea_static", "fea_modal")


def _job_notes(st: dict) -> tuple:
    """A finished job's setup context and BC-normalization notes, from its own metadata."""
    meta = st.get("meta") or {}
    return meta, list(meta.get("notes") or [])


def _collect_job_static(st: dict, raw: dict) -> dict:
    meta, notes = _job_notes(st)
    return _collect_static(meta, raw, notes)


def _collect_job_adaptive(st: dict, raw: dict) -> dict:
    meta, notes = _job_notes(st)
    return _collect_adaptive(meta, raw, notes)


def _collect_job_contact(st: dict, raw: dict) -> dict:
    meta, notes = _job_notes(st)
    return _collect_contact(meta, raw, notes)


def _collect_job_modal(st: dict, raw: dict) -> dict:
    meta, notes = _job_notes(st)
    if not raw.get("ok"):
        return {
            "ok": False,
            "doc_id": meta.get("doc"),
            "error": raw.get("error", "modal solve failed"),
        }
    n = int(meta.get("n_modes") or 6)
    freqs = list(raw.get("freqs_hz", []))
    all_freqs = None
    if meta.get("up_to_hz") or meta.get("mass_percent"):
        n = max(n, len(freqs))
    if meta.get("free_free"):
        all_freqs, freqs = freqs, freqs[:n]
    return _collect_modal(meta, freqs, n, notes, raw, all_freqs)


def _no_life_after_yield(life: dict, yield_fos) -> None:
    """An S-N life holds only while the part stays elastic: none for one that yields at once."""
    if yield_fos is None:
        return
    life["yield_fos"] = yield_fos
    if yield_fos < 1.0:
        for row in (life, *life["theories"].values()):
            if row["regime"] != "static_overload":
                row.update(cycles=None, regime="yields_first_cycle")


def _life_with_mesh_error(life: dict, theories: dict, percent) -> None:
    """What the life is when the stress is as much higher as the mesh can hide. A life falls with a high
    power of the stress, so a small error of the stress is a large one of the life."""
    from . import fea_advanced as fa  # noqa: PLC0415

    if percent is None:
        life["mesh_error"] = {"stress_percent": None}
        return
    theory = life["selected_theory"]
    worse = fa.fatigue_summarize(
        {theory: {"sa_eq_mpa": theories[theory]["sa_eq_mpa"] * (1 + percent / 100)}},
        life["se_corrected_mpa"], life["ultimate_mpa"], theory=theory, kf=life["kf"])
    life["mesh_error"] = {"stress_percent": percent, **{k: worse[k] for k in ("cycles", "regime", "fos_endurance")}}
    judged = fa.fatigue_summarize({theory: theories[theory]}, life["se_corrected_mpa"], life["ultimate_mpa"],
                                  theory=theory, kf=life["kf"])
    if judged["regime"] == "infinite" and worse["regime"] != "infinite":
        life["warnings"] = [*(life.get("warnings") or []),
                            "life_within_mesh_error: the life is infinite by less than the mesh can throw the stress "
                            "off, so the part may crack in time. Use smaller elements before you rely on it"]


def _life_with_welds(life: dict, welds: dict | None) -> None:
    """A weld cracks at a fraction of the stress that the plain metal takes, so the shorter life counts."""
    if not welds:
        return
    life["welds"] = welds
    if life["regime"] not in ("finite", "infinite") or "cycles" not in welds:
        return
    limit = life["cycles"] if life["regime"] == "finite" else math.inf
    if welds["cycles"] >= limit or (life["regime"] == "infinite" and welds["endurance_factor"] >= 1.0):
        return
    life["metal"] = {k: life.pop(k) for k in ("cycles", "regime", "fos_endurance", "mesh_error") if k in life}
    life.update(cycles=round(welds["cycles"]), regime="finite", fos_endurance=round(welds["endurance_factor"], 4),
                governed_by=welds["weld"])
    life["warnings"] = [w for w in life.get("warnings") or [] if not str(w).startswith("life_within_mesh_error")]


def _collect_job_fatigue(st: dict, raw: dict) -> dict:
    """COLLECT stage for a fatigue solve: Marin-corrected endurance + Basquin life."""
    from . import fea_advanced as fa  # noqa: PLC0415

    meta, notes = _job_notes(st)
    d = meta.get("doc")
    mat = meta.get("material") or {}
    theory = str(meta.get("theory") or "goodman")
    corr = meta.get("marin") or {}
    if not raw.get("ok"):
        return {
            "ok": False,
            "doc_id": d,
            "error": raw.get("error", "fatigue solve failed"),
        }
    theories = (raw.get("summary") or {}).get("theories")
    if not isinstance(theories, dict) or not theories:
        return {
            "ok": False,
            "doc_id": d,
            "error": "fatigue solver returned no mean-stress theory results; no life or safety "
            "factor can be reported.",
        }
    if theory not in theories:
        return {
            "ok": False,
            "doc_id": d,
            "error": f"fatigue solver did not return the requested {theory!r} theory "
            f"(available: {sorted(theories)}).",
        }
    try:
        se = _finite_float(corr.get("se_corrected_mpa"), "marin.se_corrected_mpa")
        sut = _finite_float(meta.get("ultimate_mpa"), "material.ultimate_mpa")
        kf = _finite_float(meta.get("kf"), "kf")
        if kf < 1.0:
            raise ValueError("kf must be >= 1")
        life = fa.fatigue_summarize(theories, se, sut, theory=theory, kf=kf)
        yield_fos = raw["summary"].get("yield_fos")
        if not loose_elements.affected(raw["summary"], "theories"):
            # Only the highest stress may lie at a marked place. The life then comes from the rest.
            yield_fos = loose_elements.elsewhere(raw["summary"], "yield_fos") or yield_fos
        _no_life_after_yield(life, yield_fos)
        if mark := loose_elements.block_name(raw["summary"], "theories"):
            rest = raw["summary"][mark]["elsewhere"]["theories"]
            life[mark] = {
                "note": "The stress behind this life and safety factor is "
                f"{loose_elements.where(raw['summary'], 'theories')}. `elsewhere` is the same for "
                "the rest of the part."
                + (" A changing load cracks the part at that corner first, so this gives no verdict: "
                   "add the real radius and run again." if mark == "inner_corner" else
                   " A changing load can wear and crack the part at that edge first, so this gives no "
                   "verdict: round the edge and run again." if mark == "contact_edges" else ""),
                "elsewhere": fa.fatigue_summarize(rest, se, sut, theory=theory, kf=kf),
            }
            _no_life_after_yield(life[mark]["elsewhere"], loose_elements.elsewhere(raw["summary"], "yield_fos"))
    except ValueError as exc:
        return {
            "ok": False,
            "doc_id": d,
            "error": f"fatigue setup or post-processing failed: {exc}",
        }
    if no_fos := part_movement.no_safety_factor(raw["summary"]):
        for row in (life, *life["theories"].values()):
            row.update(cycles=None, regime="not_valid", fos_endurance=None)
        for block in loose_elements.BLOCKS:
            life.pop(block, None)
        life["fos_note"] = no_fos
    # Which loads were solved, and the pair behind the worst point, when parts touch.
    cycle = {k: raw["summary"][k] for k in ("cycle_loads", "crit_loads") if k in raw["summary"]}
    life.update(
        {
            "ok": True,
            "doc_id": d,
            "marin": corr,
            "kf": kf,
            "stress_basis": meta.get("stress_basis"),
            "material": mat.get("name", meta.get("material_arg")),
            **_setup_fields(meta, {}),
            **_solver_warnings(raw),
            **cycle,
            **{k: raw[k] for k in ("body_load", "ranges") if raw.get(k)},
        }
    )
    if "peak_stress_mesh_error_percent" in raw["summary"] and life["regime"] not in ("not_valid", "yields_first_cycle"):
        mark = loose_elements.block_name(raw["summary"], "theories")
        _life_with_mesh_error(life, raw["summary"][mark]["elsewhere"]["theories"] if mark else theories,
                              raw["summary"]["peak_stress_mesh_error_percent"])
    _life_with_welds(life, raw.get("welds"))
    sid = _persist_study(
        d,
        {
            "type": "fea_fatigue",
            "name": f"Fatigue ({mat.get('name', meta.get('material_arg'))}, {theory})",
            "engine": "cpp",
            "material": mat,
            "fixtures": meta.get("fixtures"),
            "loads": meta.get("loads"),
            **(meta.get("body_loads") or {}),
            "kf": kf,
            "stress_basis": meta.get("stress_basis"),
            "results": {
                "theories": life["theories"],
                "regime": life["regime"],
                "cycles": life["cycles"],
                "fos_endurance": life["fos_endurance"],
                **({"yield_fos": life["yield_fos"]} if "yield_fos" in life else {}),
                **{k: life[k] for k in ("mesh_error", "welds", "metal", "governed_by") if k in life},
                **({"fos_note": life["fos_note"]} if "fos_note" in life else {}),
                **{k: life[k] for k in loose_elements.BLOCKS if k in life},
                **cycle,
            },
            **({"ranges": raw["ranges"]} if raw.get("ranges") else {}),
            **_solver_warnings(life),
        },
    )
    life["saved_to_study"] = bool(sid)
    if not sid:
        life["study_not_saved_reason"] = (
            f"the results could not be written into document {d} (it is not open in this "
            "process). The life numbers above are unaffected."
        )
    return _interpreted(life, notes)


def _collect_job_frequency_response(st: dict, raw: dict) -> dict:
    """COLLECT stage for a frequency-response solve.

    The child returns the raw eigensolution (frequencies + mode shapes); the modal
    superposition is a pure numpy reduction with no engine in it, so it runs here where the
    document is available to persist the study.
    """
    meta, notes = _job_notes(st)
    d = meta.get("doc")
    mat = meta.get("material") or {}
    if not raw.get("ok"):
        return {
            "ok": False,
            "doc_id": d,
            "error": raw.get("error", "modal solve failed"),
        }
    n_modes = int(meta.get("n_modes") or 6)
    freqs = raw.get("freqs_hz")
    shapes = raw.get("mode_shapes")
    try:
        n_nodes = _positive_int(raw.get("n_nodes"), "modal result.n_nodes")
    except ValueError as exc:
        return {
            "ok": False,
            "doc_id": d,
            "error": f"modal solve returned invalid node diagnostics: {exc}",
        }
    if not isinstance(freqs, list) or len(freqs) < n_modes:
        got = len(freqs) if isinstance(freqs, list) else 0
        return {
            "ok": False,
            "doc_id": d,
            "error": f"modal solve returned only {got}/{n_modes} requested frequencies; "
            "refusing a partial frequency-response basis.",
        }
    try:
        freqs = [
            _finite_float(f, f"modal result.freqs_hz[{i}]") for i, f in enumerate(freqs)
        ]
    except ValueError as exc:
        return {
            "ok": False,
            "doc_id": d,
            "error": f"modal solve returned an invalid frequency: {exc}",
        }
    if any(f < 0.0 for f in freqs):
        return {
            "ok": False,
            "doc_id": d,
            "error": "modal solve returned a negative frequency; refusing an "
            "unphysical frequency-response basis.",
        }
    if not isinstance(shapes, list) or not shapes:
        return {
            "ok": False,
            "doc_id": d,
            "error": "modal solve returned no mode shapes — cannot build the frequency response "
            "(need freqs_hz + mode_shapes + n_nodes)",
        }
    zeta = float(meta.get("zeta") or 0.02)
    psd = [tuple(pair) for pair in (meta.get("psd_breakpoints") or [])] or None
    # Lazy import — keeps server module load independent of numpy availability.
    from services.sim.vibration import (  # noqa: PLC0415
        band_warning,
        damping_note,
        name_places,
        respond_along,
        with_resonances,
    )

    kwargs = {
        "freqs_hz": freqs,
        "mode_shapes_flat": shapes,
        "n_nodes": n_nodes,
        "participation": [x for own in raw.get("force_participation") or [] for x in (own, 0.0, 0.0)] if meta.get("force")
        else raw.get("participation") or [],
        "by_force": bool(meta.get("force")),
        "zeta": zeta,
        "damping_levels": meta.get("damping_levels"),
    }
    # The value at every node is for the app's picture.
    shaking = {
        k: {n: x for n, x in v.items() if n not in ("von_mises", "movement")} if isinstance(v, dict) else v
        for k, v in (raw.get("shaking") or {}).items()
    }
    places = shaking.pop("response_at", None) or []
    axes = [1.0, 0.0, 0.0] if meta.get("force") else meta.get("excitation_dir") or [0.0, 0.0, 1.0]
    harm, found, verdict = respond_along(
        axes if isinstance(axes[0], list) else [axes], [raw.get("steady_shape"), *(raw.get("more_steady_shapes") or [])],
        spec=meta.get("vibration_spec"), shaking=shaking, sweep_hz=with_resonances(meta.get("sweep_hz") or [], freqs),
        base_accel_g=float(meta.get("base_accel_g") or 1.0), sine_levels=meta.get("sine_levels"), psd=psd,
        at_nodes=[p["weights"] for p in places], **kwargs
    )
    name_places(places, harm, found)
    if psd is not None:
        rand: dict = {**(found or {}), "ok": bool(found)}
        if meta.get("psd_source"):
            rand["input"] = meta["psd_source"]
    else:  # honest degrade — NEVER assume a default vibration profile
        rand = {
            "ok": False,
            "reason": "no_psd_provided",
            "hint": "Provide psd_breakpoints=[[f_hz, g2_per_hz], ...] "
            "from the qualification spec, or \"gevs_qualification\" for NASA's general launch levels.",
        }
    sid = _persist_study(
        d,
        {
            "type": "fea_frequency_response",
            "name": f"Frequency response ({mat.get('name', meta.get('material_arg'))})",
            "engine": "cpp+py_modal_superposition",
            "material": mat,
            "fixtures": meta.get("fixtures"),
            **{k: meta[k] for k in ("masses", "loads", "interfaces", "force") if meta.get(k)},
            **(meta.get("body_loads") or {}),
            **({"steady_load": raw["steady_load"]} if raw.get("steady_load") else {}),
            "n_modes": len(freqs),
            "mesh_fineness": meta.get("mesh_fineness"),
            "results": {
                "freqs_hz": freqs,
                "peak_accel_g": harm.get("peak_accel_g"),
                "peak_freq_hz": harm.get("peak_freq_hz"),
                "total_grms": rand.get("total_grms"),
                "shaking": shaking,
                "verdict": verdict,
            },
            **_evidence_fields(raw),
            **_saved_joints(meta, raw),
        },
    )
    out = {
        "ok": True,
        "doc_id": d,
        "material": mat.get("name", meta.get("material_arg")),
        "freqs_hz": freqs,
        "shaking": shaking,
        "harmonic": harm,
        "random": rand,
        "verdict": verdict,
        "damping_assumption": damping_note(zeta, meta.get("damping_levels")),
        **({"swinging_force_n": raw["swinging_force_n"]} if meta.get("force") and raw.get("swinging_force_n") else {}),
        **({"steady_load": raw["steady_load"]} if raw.get("steady_load") else {}),
        "saved_to_study": bool(sid),
        # The response is built on this modal solve, so what it says about its mesh holds here.
        **_evidence_fields(raw),
        **_setup_fields(meta, {}),
    }
    if caution := band_warning(harm, rand):
        out["band_warning"] = caution
    if not sid:
        out["study_not_saved_reason"] = (
            f"the results could not be written into document {d}; the response numbers are "
            "unaffected."
        )
    return _interpreted(out, notes)


#: Engine keys the LBM wind-tunnel reply forwards verbatim.
_FLOW_RESULT_KEYS = (
    "drag_n",
    "lift_n",
    "side_n",
    "cd",
    "drag_error_pct",
    "sampling_error_pct",
    "grid_change_pct",
    "lift_error_n",
    "lift_sampling_n",
    "lift_grid_change_n",
    "side_error_n",
    "side_sampling_n",
    "side_grid_change_n",
    "frontal_area_mm2",
    "reynolds",
    "ref_length_mm",
    "reynolds_width",
    "width_mm",
    "cells_across",
    "drag_pressure_n",
    "moment_nm",
    "drag_rms_n",
    "lift_rms_n",
    "averaged_widths",
    "backend",
    "velocity_ms",
    "aoa_deg",
    "fluid",
    "grid",
    "converged",
    "residual",
    "voxel_mm",
    "min_feature_mm",
    "min_feature_voxels",
    "steps_run",
    "diverged",
    "warning",
)


def _flow_handover(meta: dict) -> dict:
    """Where to take a flow the built-in tunnel refuses: OpenFOAM, or that it is missing."""
    from services.sim.foam_runner import capabilities

    if capabilities().get("openfoam"):
        return {
            "next_actions": [
                f"run_cfd_accurate(velocity={meta.get('velocity')}, aoa={meta.get('aoa')}, "
                f"fluid={meta.get('fluid')!r}, doc_id={meta.get('doc')!r})"
            ]
        }
    from services.installer.tool_setup import not_ready

    return {
        "openfoam_available": False,
        "next_actions": [
            not_ready("OpenFOAM", "OpenFOAM is not available on this machine, so there is no drag "
                      "value to give for this flow.")
        ],
    }


def _collect_unfinished_cfd_flow(st: dict, raw: Optional[dict]) -> dict:
    """Reply of a failed or cancelled tunnel run; a refused flow says where to take it."""
    meta, _notes = _job_notes(st)
    raw = raw or {}
    out = {"ok": False, "job_id": st.get("job_id"), "state": st.get("state"),
           "doc_id": meta.get("doc"),
           "error": raw.get("error") or st.get("error") or "flow sim failed"}
    if raw.get("code") == "outside_proven_range":
        out.update(code=raw["code"], **_flow_handover(meta))
    return out


def _collect_job_cfd_flow(st: dict, raw: dict) -> dict:
    """COLLECT stage for the built-in (LBM) wind tunnel."""
    meta, _notes = _job_notes(st)
    d = meta.get("doc")
    if raw.get("diverged"):
        return {
            "ok": False,
            "doc_id": d,
            "converged": False,
            "diverged": True,
            "error": raw.get("warning")
            or "flow solver diverged; no result is reportable. "
            "Reduce velocity or refine the grid.",
        }
    try:
        _validate_flow_result(raw, float(meta["velocity"]))
    except (ValueError, KeyError, TypeError) as exc:
        return {
            "ok": False,
            "doc_id": d,
            "error": f"flow solver returned an incomplete/non-finite or degenerate "
            f"result: {exc}",
        }
    out = {"ok": True, "doc_id": d}
    for k in _FLOW_RESULT_KEYS:
        if k in raw:
            out[k] = raw[k]
    sid = _persist_study(
        d,
        {
            "type": "cfd_flow",
            "name": (
                f"CFD wind tunnel ({meta.get('fluid')}, {meta.get('velocity')} m/s, "
                f"aoa {meta.get('aoa')})"
            ),
            "engine": "cpp-lbm",
            "params": {
                "velocity": meta.get("velocity"),
                "aoa": meta.get("aoa"),
                "fluid": meta.get("fluid"),
                "cells": meta.get("cells"),
                "n_steps": meta.get("n_steps"),
            },
            "results": {k: out[k] for k in out if k not in ("ok", "doc_id")},
        },
    )
    out["saved_to_study"] = bool(sid)
    return out


def _collect_job_openfoam(st: dict, raw: dict) -> dict:
    """COLLECT stage for the OpenFOAM RANS wind tunnel."""
    meta, _notes = _job_notes(st)
    d = meta.get("doc")
    if not raw.get("ok"):
        return {
            "ok": False,
            "doc_id": d,
            "error": raw.get("error", "OpenFOAM run failed"),
        }
    try:
        values = {
            k: _finite_float(raw.get(k), f"OpenFOAM {k}")
            for k in (
                "cd",
                "cl",
                "ld",
                "drag_n",
                "lift_n",
                "side_n",
                "reynolds",
                "ref_area_mm2",
                "vmax_mps",
                "cd_error",
                "cl_error",
                "cd_mesh_error",
                "cd_model_error",
                "cd_swing",
                "y_plus",
                "layer_coverage",
                "blockage",
                "frontal_area_mm2",
                "side_area_mm2",
            )
        }
        iters = _positive_int(raw.get("steps_run"), "OpenFOAM iterations")
    except ValueError as exc:
        return {
            "ok": False,
            "doc_id": d,
            "converged": False,
            "error": f"OpenFOAM returned an incomplete result: {exc}",
        }
    if (
        values["drag_n"] <= 0.0
        or values["cd"] <= 0.0
        or values["reynolds"] <= 0.0
        or values["ref_area_mm2"] <= 0.0
        or values["vmax_mps"] <= 0.0
    ):
        return {
            "ok": False,
            "doc_id": d,
            "converged": False,
            "error": "OpenFOAM returned a degenerate zero/negative drag, coefficient, "
            "Reynolds number, reference area, or velocity; no aerodynamic "
            "result is reportable.",
        }
    diverged = bool(raw.get("diverged"))
    out = {
        "ok": not diverged,
        "doc_id": d,
        "solver": f"OpenFOAM RANS (k-omega SST, {meta.get('openfoam_kind')})",
        "preset": meta.get("preset"),
        **values,
        "steady": bool(raw.get("steady")),
        "settled": bool(raw.get("settled")),
        "cells": raw.get("cells"),
        "turbulence": raw.get("turbulence"),
        "converged": not diverged and bool(raw.get("settled")),
        "iters": iters,
        "notes": list(raw.get("solver_notes") or []),
        "velocity_ms": meta.get("velocity"),
        "aoa_deg": meta.get("aoa"),
        "fluid": meta.get("fluid"),
    }
    # A job finished by an older version has neither.
    out.update({k: raw[k] for k in ("lift_error_n", "side_error_n") if k in raw})
    if diverged:
        out["error"] = (
            "OpenFOAM diverged; the diagnostic fields are retained but must not "
            "be used as converged coefficients."
        )
        out["next_actions"] = ["retry with preset='medium' or lower velocity"]
        return out
    sid = _persist_study(
        d,
        {
            "type": "cfd_openfoam",
            "name": (
                f"OpenFOAM wind tunnel ({meta.get('fluid')}, {meta.get('velocity')} m/s, "
                f"aoa {meta.get('aoa')})"
            ),
            "engine": "openfoam",
            "params": {
                "velocity": meta.get("velocity"),
                "aoa": meta.get("aoa"),
                "fluid": meta.get("fluid"),
                "preset": meta.get("preset"),
            },
            "results": {k: v for k, v in out.items() if k not in ("ok", "doc_id")},
        },
    )
    out["saved_to_study"] = bool(sid)
    return out


#: job kind -> COLLECT stage. `sim_results` and `get_job` both resolve through this, so a
#: job collected from either surface produces the same envelope and persists its study once.
_JOB_COLLECTORS = {
    "fea_static": _collect_job_static,
    "fea_adaptive": _collect_job_adaptive,
    "fea_contact": _collect_job_contact,
    "fea_modal": _collect_job_modal,
    "fea_fatigue": _collect_job_fatigue,
    "fea_frequency_response": _collect_job_frequency_response,
    "cfd_flow": _collect_job_cfd_flow,
    "cfd_openfoam": _collect_job_openfoam,
}

for _kind, _fn in _JOB_COLLECTORS.items():
    register_durable_collector(_kind, _fn)
register_durable_terminal("cfd_flow", _collect_unfinished_cfd_flow)


def _job_meta(ctx: dict, notes: list, extra: Optional[dict] = None) -> dict:
    """The setup context the COLLECT stage needs, as pure JSON.

    The study is dropped: it is already in the job payload, and its resolved face-point
    sets are the bulkiest thing in a setup — duplicating them into the registry row would
    put megabytes into a SQLite column for no reader.
    """
    meta = {k: v for k, v in ctx.items() if k != "study"}
    # The few numbers of each bolt and weld do go along: the saved study needs them as setup.
    joints = {k: v for k, v in (ctx.get("study") or {}).items()
              if k in ("bolts", "bolt_friction", "welds")}
    if joints:
        meta["joints"] = joints
    meta["notes"] = list(notes)
    if extra:
        meta.update(extra)
    return meta


def _started(job: dict, doc_id) -> dict:
    """The immediate reply for a background solve: a job id that outlives this process."""
    jid = job["job_id"]
    return {
        "ok": True,
        "job_id": jid,
        "status": "running",
        "state": "running",
        "doc_id": doc_id,
        "pid": job.get("pid"),
        "cancel_supported": True,
        "note": (
            "solving in a SEPARATE PROCESS — this call did not wait. The job is "
            "persisted on disk, so it survives an MCP restart and can be collected "
            f"in a later turn. Poll get_job('{jid}') or sim_status('{jid}'); "
            "progress.last_advance_s measures counter/phase inactivity, not heartbeat age; "
            "progress.summary names the solid and mesh fill the counters belong to (each "
            "fill restarts its passes and element count). Cancel for lack of progress only "
            "when progress.stalled is true (running with >120s unchanged counters AND no "
            "solver CPU use), not during a healthy long probe. "
            f"sim_cancel('{jid}') really terminates the solver."
        ),
        "next_actions": [f"get_job('{jid}')"],
    }


def _fill_guard_advice(value):
    """Rephrase the mesher's CLI remedies (-h, --max-elems, --mesher) as MCP parameters.

    Idempotent: services.sim.jobs.status already rewrites a job's error, and a reply that
    passes through here again is left alone."""
    return _mesh_remedy.apply(value)


def _guard_error(exc: Exception) -> str:
    """Apply advice to the structured error, whether the renderer returns JSON or a mapping."""
    payload = _err(exc)
    if isinstance(payload, str):
        try:
            payload = json.loads(payload)
        except (ValueError, TypeError):
            return payload
    return _dumps(_fill_guard_advice(payload))


def _refusal_evidence(job_id: str) -> dict:
    """What a refused study says about the reason, never its unconverged results."""
    refusal = simjobs.refusal_result(job_id) or {}
    return {key: refusal[key] for key in (
        "contact", "plasticity", "mesh_quality", "reason", "notes", "selection_spans_contact",
        "unfixed_islands", "provenance", "n_elems", "n_nodes") if key in refusal}


def _changed_parts(doc_id: str, dimensions, setup: dict, prepare) -> list:
    """study.variants for the dimensions of run_fea_sensitivity: the part at the low and at the high end of each.

    They are built on a copy, so the document of the user never changes.
    """
    def faces() -> list:
        return cb.call("doc_query", {"doc_id": copy_id, "query": {"of": "face"}}).get("matches", [])

    def change(row: dict, value: float) -> dict:
        return cb.call("doc_apply_ops", {"doc_id": copy_id, "with_tess": False, "ops": [row["op"](value)]})

    def study_at(row: dict, value: float) -> dict:
        if refusal := _engine_reply_failure(change(row, value)):
            raise ValueError(refusal["error"])
        return prepare({**fea_sensitivity.with_faces_of(setup, before, faces()), "doc_id": copy_id})

    out: list = []
    copy_id = _clone_detached(doc_id, "run_fea_sensitivity")
    try:
        tree = cb.call("doc_tree", {"doc_id": copy_id}).get("tree") or {}
        if not str(tree.get("schema") or "").startswith("aicad.part"):
            raise ValueError("dimensions can be varied in a part, not in an assembly.")
        before = faces()
        for row in fea_sensitivity.checked_dimensions(dimensions, tree):
            value = row["value"]
            for step in row["steps"]:
                ends = [value - step, value + step]
                try:
                    low, high = (study_at(row, end) for end in ends)
                    break
                except Exception as e:  # noqa: BLE001 — a smaller step may still build
                    refused = f"{row['name']} at {value:g} -/+ {step:g}: {e}"
                finally:
                    change(row, value)
            else:
                raise ValueError(refused)
            out.append({"name": row["name"], "value": value, "tolerance": row["tolerance"], "solved_at": ends,
                        "share": row["tolerance"] / step, "low": low, "high": high})
        return out
    finally:
        cb.call("doc_close", {"doc_id": copy_id})


#: run_fea_sensitivity sets a list here to get the study that a tool has prepared, instead of having it solved.
_PREPARED: contextvars.ContextVar[Optional[list]] = contextvars.ContextVar("prepared_solve", default=None)
#: ... and here what it adds to the study of that tool.
_ALSO_IN_STUDY: contextvars.ContextVar[Optional[dict]] = contextvars.ContextVar("also_in_study", default=None)


def _run_solve(
    kind: str, stage: str, payload: dict, meta: dict, *, background: bool, doc_id
) -> dict:
    """Start one durable solve, and either hand back its id or wait out the sync budget."""
    study = (payload.get("params") or payload)["study"] if _PREPARED.get() is not None or _ALSO_IN_STUDY.get() else {}
    if (prepared := _PREPARED.get()) is not None:
        prepared.append(study)
        return {"ok": True}
    study.update(_ALSO_IN_STUDY.get() or {})
    if background:
        return _started(simjobs.start(kind, stage, payload, meta), doc_id)
    out = solve_durable_or_handoff(kind, stage, payload, meta)
    if out.get("state") == simjobs.FAILED and out.get("job_id"):
        out = {**_refusal_evidence(out["job_id"]), **out}
    return _fill_guard_advice(out)


# ---------------------------------------------- in-process (thread) jobs behind the sim_* tools
#: cad_common._start_job mints ``job-<hex>`` for work that runs as a DRIVER THREAD in this
#: server process rather than as a durable ``sim-*`` child process. Simulation tools hand
#: those ids out too (the convergence ladder driver, the motion->FEA position sweep), so
#: sim_results/sim_status resolve them from the same table get_job reads — an id a sim
#: tool returned must never come back "unknown" from the sim tools.
_THREAD_JOB_PREFIX = "job-"
_THREAD_SIM_KINDS = frozenset({"fea_convergence", "motion_fea_sweep"})
_THREAD_STATES = {"running": simjobs.RUNNING, "done": simjobs.DONE, "error": simjobs.FAILED}


def _thread_job(job_id) -> Optional[dict]:
    """A consistent copy of an in-process job's record (sim states), or None if absent."""
    if not isinstance(job_id, str) or job_id.startswith(_cad_jobs._DURABLE_JOB_PREFIX):
        return None
    with _cad_jobs._JOB_LOCK:
        job = _cad_jobs._JOBS.get(job_id)
        if job is None:
            return None
        snap = dict(job)
        # The ladder driver mutates its progress (and the leg-id list in it) in place.
        progress = copy.deepcopy(job.get("progress") or {})
    started = snap.get("started_at") or time.time()
    end = snap.get("done_at") or time.time()
    out = {
        "job_id": job_id,
        "kind": snap.get("kind"),
        "state": _THREAD_STATES.get(snap.get("status"), str(snap.get("status"))),
        "durable": False,
        "started_at": snap.get("started_at"),
        "done_at": snap.get("done_at"),
        "elapsed_s": round(float(end) - float(started), 3),
        "progress": progress,
        "result": snap.get("result"),
        "error": snap.get("error"),
    }
    out.update({key: snap[key] for key in ("code", "detail", "doc_id") if snap.get(key)})
    return out


def _unknown_thread_job(job_id: str) -> dict:
    """The honest miss for a ``job-*`` id: a lost in-process driver, not a sim registry row."""
    ttl_min = _cad_jobs._JOB_DONE_TTL_S / 60.0
    return {
        "ok": False,
        "job_id": job_id,
        "state": "unknown",
        "error": (
            f"No background job {job_id!r} in this MCP server process. job-* ids are "
            "in-process driver jobs (run_fea_convergence's ladder, "
            "motion_fea_handoff_sweep, background add_features), not rows of the durable "
            "sim registry: they exist only in the server process that started them, and a "
            f"finished one can be dropped once it has been done for {ttl_min:.0f} min. A "
            "restarted server loses the driver but not a ladder's legs — those are durable "
            "sim-* jobs: sim_jobs() lists them and run_fea_convergence(job_ids=[...]) "
            "rebuilds the table from the ones that finished."
        ),
    }


def _thread_job_results(job: dict, partial: bool) -> dict:
    """sim_results for an in-process job: the same refuse/partial/converged contract."""
    job_id, state, progress = job["job_id"], job["state"], job["progress"]
    if partial:
        base = {
            "job_id": job_id,
            "state": state,
            "partial": True,
            "converged": False,
            "elapsed_s": job["elapsed_s"],
        }
        if not progress:
            base.update(
                ok=False,
                error=(
                    f"no partial results exist for {job_id}: the {job['kind']} job "
                    "published no intermediate state. This is NOT an empty result — "
                    "nothing has been computed to report yet."
                ),
            )
            return base
        base.update(
            ok=True,
            progress=progress,
            snapshot={"partial": True, **progress},
            warning=(
                "PARTIAL SNAPSHOT — this is the job's last progress record, NOT a "
                "converged solution. Do not quote it as a result."
            ),
        )
        if state == simjobs.DONE:
            base["note"] = (
                f"the job has since FINISHED — call sim_results('{job_id}') for the "
                "converged result"
            )
        return base
    if state == simjobs.DONE:
        result = job["result"]
        out = dict(result) if isinstance(result, dict) else {"ok": True, "value": result}
        # The ladder reports its own convergence verdict; other kinds converge exactly
        # when they finished ok.
        out.setdefault("converged", bool(out.get("ok")))
        out.update(job_id=job_id, state=simjobs.DONE, elapsed_s=job["elapsed_s"])
        if progress:
            out["progress"] = progress
        return out
    out = {
        "ok": False,
        "job_id": job_id,
        "state": state,
        "elapsed_s": job["elapsed_s"],
        "error": f"job {job_id} is {state} — there are no converged results to return. "
        "Refusing to answer with a partial or absent solution.",
    }
    if progress:
        out["progress"] = progress
    if state == simjobs.FAILED:
        out["solver_error"] = job["error"]
        out["error"] = _failed_solve_error(job["error"])
        out.update({key: job[key] for key in ("code", "detail") if key in job})
        return out
    out["hint"] = (
        f"wait_job('{job_id}') blocks until it finishes; sim_results('{job_id}', "
        "partial=True) returns the progress so far, clearly marked partial"
    )
    current = progress.get("current_job_id")
    if current:
        out["hint"] += (
            f". The leg solving now is the durable job {current} (sim_status/sim_cancel "
            "take that id)"
        )
    return out


def _failed_solve_error(reason) -> str:
    """Why the solve failed, first: `error` is the field every reader looks at."""
    text = str(reason or "the solver gave no reason").strip()
    return text + ("" if text.endswith((".", "!", "?")) else ".") + " The solve failed, so there are no results."


def _thread_job_status(job: dict) -> dict:
    """sim_status for an in-process job: state, elapsed and progress, never the result."""
    job_id, state = job["job_id"], job["state"]
    st = {key: value for key, value in job.items() if key != "result"}
    if st.get("error") is None:
        st.pop("error")
    st["ok"] = state != simjobs.FAILED
    if state == simjobs.DONE:
        st["next_actions"] = [f"sim_results('{job_id}')"]
    elif state == simjobs.RUNNING:
        st["next_actions"] = [f"wait_job('{job_id}')", f"sim_results('{job_id}', partial=True)"]
        st["note"] = (
            "still running in this server process (an in-process driver, not a durable "
            "solver process) — nothing has converged yet."
        )
        current = job["progress"].get("current_job_id")
        if current:
            st["note"] += (
                f" The leg solving now is the durable job {current}: sim_status('{current}') "
                f"shows its solver progress and sim_cancel('{current}') kills it."
            )
    return st


def _document_job_cancel(job_id: str, doc_id: str) -> dict:
    """Stop a document edit: one that still waits its turn never starts, one that is
    rebuilding ends with a failed step and the document as it was before the edit."""
    with _cad_jobs._JOB_LOCK:
        job = _cad_jobs._JOBS.get(job_id) or {}
        if job.get("queued_behind"):
            job["cancelled"] = True
            return {"ok": True, "job_id": job_id, "state": simjobs.CANCELLED,
                    "note": "the edit was still queued and will not be applied"}
    stopped = cb.call("doc_stop_edit", {"doc_id": doc_id}).get("stopped") or []
    if not stopped:
        return {"ok": False, "job_id": job_id, "state": simjobs.RUNNING,
                "error": f"no rebuild of document {doc_id} is running right now, so nothing "
                         "was cancelled. Read get_job for how the edit ended."}
    return {"ok": True, "job_id": job_id, "state": "stopping", "stopped": stopped,
            "note": f"the rebuild was told to stop. wait_job('{job_id}') returns within "
                    "seconds: a refused edit leaves the document unchanged. An edit that had "
                    "already finished rebuilding is applied instead."}


def _thread_job_cancel(job: dict) -> dict:
    """sim_cancel for an in-process job: there is no solver process of its own to kill."""
    job_id, state = job["job_id"], job["state"]
    if state == simjobs.RUNNING and job.get("doc_id"):
        return _document_job_cancel(job_id, job["doc_id"])
    pid = job["progress"].get("solver_pid")
    if state == simjobs.RUNNING and pid:
        # A driver that waits on one outside program: the process is still held by its
        # Popen, so the pid cannot have been reused.
        job["progress"]["cancelled"] = True
        os.kill(pid, signal.SIGTERM)
        return {"ok": True, "job_id": job_id, "state": simjobs.CANCELLED, "pid": pid}
    out = {
        "ok": False,
        "job_id": job_id,
        "state": state,
        "error": (
            f"job {job_id} is an in-process {job['kind']} driver, not a solver process: "
            "sim_cancel has no process of its own to kill, and nothing was cancelled."
        ),
    }
    current = job["progress"].get("current_job_id")
    if state == simjobs.RUNNING and current:
        out["hint"] = (
            f"sim_cancel('{current}') kills the leg solving now; a failed leg stops the "
            "ladder unless it was started with continue_on_fail=True."
        )
    return out


# ------------------------------------------------------------------ mesh convergence (ladder)
# The simulation runbook's release gate: "Mesh at three successively finer characteristic
# sizes. Do not accept a single-mesh peak", then "compare monitored non-singular stress and
# displacement values between meshes. State the convergence metric and tolerance BEFORE
# choosing the final mesh." That is a study of N static solves on ONE setup, so the ladder is
# built here from a single resolved static context: same STEP export, same resolved fixture /
# load point sets, only the discretization changes. Re-running run_fea_static per size would
# re-export and re-resolve every leg, and nothing would guarantee the legs share a setup.

#: Default convergence tolerance, in percent of the previous leg's monitored value. 5% is
#: tighter than the <10% settle rule the sim skill states for a two-mesh check, because a
#: three-point ladder can see the trend and a released number should not sit on the edge.
_CONVERGENCE_TOL_PCT = 5.0

#: The `summary` scalars a caller may monitor. A convergence study is only meaningful on a
#: value that converges: peak-stress family, displacement, or the factor of safety derived
#: from them. Anything else in `summary` (or a typo) is refused rather than tabulated.
_MONITORABLE = (
    "max_von_mises_mpa",
    "max_disp_mm",
    "min_fos",
    "directional_fos",
    "max_tresca_mpa",
    "max_rankine_mpa",
    "max_principal_mpa",
    "min_principal_mpa",
)


#: A ladder leg only means something if its MESH really changed. core/sim/mesh_size_band
#: governs the requested size against an element budget ("auto-coarsened for interactivity"),
#: so on a big part several `fineness` rungs can collapse onto ONE budget-limited mesh: three
#: legs, identical n_dof, delta 0.0% — which the tolerance test then reads as convergence.
#: Observed live on a 2.6 m tube frame: 394,896 DOF three times over, reported converged.
#: Anything under this much DOF growth between consecutive legs is not a finer mesh.
_LADDER_MIN_DOF_GROWTH_PCT = 5.0

#: The substrings the engine's mesh-size governor stamps into its notes when its element
#: budget decides the discretization instead of the requested size
#: (core/sim/mesh_size_band.cpp). BOTH outcomes collapse a `fineness` ladder onto one mesh,
#: so both have to be disclosed: the governor either raises the size ("auto-coarsened ...",
#: for interactivity or by the memory governor) or, since 2026-09-05, refuses to raise it
#: past the geometry floor of four elements across the part's smallest dimension and pins
#: every rung at the same size instead ("element budget exceeded but NOT coarsened: ...").
#: The floor note deliberately does NOT carry the "auto-coarsened" marker — nothing was
#: coarsened — which is exactly why matching that one marker alone left a degenerate ladder
#: with no engine words explaining itself.
_COARSENED_MARKERS = (
    "auto-coarsened",
    "element budget exceeded but NOT coarsened",
)


def _result_note_strings(out: dict, *, include_error: bool = False) -> list:
    """Every free-text note a collected leg envelope carries, flattened into one list.

    The engine's own words live in three different places depending on the solve
    (`solver_notes`, `notes`, `mesh_quality.notes|note`), and a REFUSED solve says what
    happened only in `error` — which is exactly where the resource governor's refusal
    lands, so callers that need it ask for it explicitly.
    """
    pools: list = [out.get("solver_notes"), out.get("notes")]
    quality = out.get("mesh_quality")
    if isinstance(quality, dict):
        pools.extend((quality.get("notes"), quality.get("note")))
    if include_error:
        pools.append(out.get("error"))
    found: list = []
    for pool in pools:
        items = [pool] if isinstance(pool, str) else pool
        if not isinstance(items, (list, tuple)):
            continue
        found.extend(s for s in items if isinstance(s, str) and s)
    return found


def _coarsening_notes(out: dict) -> list:
    """The engine notes saying the size governor, not the request, set the discretization."""
    found: list = []
    for note in _result_note_strings(out):
        if note in found:
            continue
        if any(marker in note for marker in _COARSENED_MARKERS):
            found.append(note)
    return found


# ------------------------------------------------------------------ the MEMORY governor
# A different governor from the mesh-size one above, and the one that killed a live study:
# core/util/resource_governor budgets every solve a fraction of the RAM AVAILABLE at the
# moment it starts (CHUDWARE_MEM_FRAC of TOTAL, then clamped to available minus
# CHUDWARE_HEADROOM_GB, floored at min(3 GB, 40% of total)). It is recomputed per call, so
# parallel solves shrink each other's budget — twelve legs launched at once were all
# refused for want of memory while the same meshes solved fine one at a time. The number
# is therefore evidence about the MACHINE at solve time and belongs on the row.

#: The governor's decision text, as core/util/resource_governor.cpp formats it:
#:   plan/admit report  "governor: plan what=fea_solver workers=6/6 reserve=0.10GB
#:                       budget=9.42GB rss=1.20GB avail=13.60GB total=31.00GB ..."
#:   admission refusal  "static FEA solve needs an estimated 20.5 GB but this machine's
#:                       budget is 9.4 GB (31 GB RAM, 13.6 GB available) — ..."
#: The refusal is the important one: it arrives as the failed leg's `error` and IS the
#: explanation for a leg that solves alone and fails beside its siblings.
_GB_NUM = r"([0-9]+(?:\.[0-9]+)?)"
_GOV_FIELD_RES = {
    "budget_gb": re.compile(r"\bbudget=" + _GB_NUM + "GB"),
    "avail_gb": re.compile(r"\bavail=" + _GB_NUM + "GB"),
    "total_gb": re.compile(r"\btotal=" + _GB_NUM + "GB"),
}
_GOV_WORKERS_RE = re.compile(r"\bworkers=([0-9]+)")
_GOV_REFUSAL_RE = re.compile(
    r"budget is " + _GB_NUM + r" GB \(" + _GB_NUM + r" GB RAM, " + _GB_NUM
    + r" GB available\)"
)
_GOV_ESTIMATE_RE = re.compile(r"estimated " + _GB_NUM + r" GB")


def _memory_budget(out: dict) -> dict:
    """The memory governor's decision for one leg, in the governor's OWN numbers.

    ``{budget_gb, avail_gb, total_gb, workers}`` (plus ``estimate_gb`` when the refusal
    states what the solve wanted), taken from whatever the envelope exposes — the plan
    line when the solver logged it, the refusal prose when the leg was turned away.
    Returns ``{}`` when nothing in the envelope names a budget: an unreported decision
    stays absent rather than becoming a number this file invented.
    """
    found: dict = {}
    for text in _result_note_strings(out, include_error=True):
        if "governor" not in text and "budget" not in text:
            continue
        refusal = _GOV_REFUSAL_RE.search(text)
        if refusal:
            found.setdefault("budget_gb", float(refusal.group(1)))
            found.setdefault("total_gb", float(refusal.group(2)))
            found.setdefault("avail_gb", float(refusal.group(3)))
            estimate = _GOV_ESTIMATE_RE.search(text)
            if estimate:
                found.setdefault("estimate_gb", float(estimate.group(1)))
        for name, pattern in _GOV_FIELD_RES.items():
            hit = pattern.search(text)
            if hit:
                found.setdefault(name, float(hit.group(1)))
        workers = _GOV_WORKERS_RE.search(text)
        if workers:
            found.setdefault("workers", int(workers.group(1)))
    return found


#: Said on every ladder reply, because the agent that starved this study believed the
#: budget was a fixed ~70% of TOTAL RAM while the governor was reporting 9.4-13.6 GB.
_RESOURCES_NOTE = (
    "the engine's memory governor gives each solve a fraction of the RAM AVAILABLE when "
    "that solve starts (CHUDWARE_MEM_FRAC of total, then clamped to available minus "
    "CHUDWARE_HEADROOM_GB) — NOT a fixed share of total RAM. Concurrent studies therefore "
    "shrink each other's budget until the fine meshes are refused outright, so the legs of "
    "this ladder solve ONE AT A TIME and you should run ONE LADDER AT A TIME."
)


def _resources_line(rows: list) -> str:
    """One line on what the machine granted this ladder, plus the rule it follows."""
    for row in reversed(rows):
        budget = row.get("memory_budget")
        if not isinstance(budget, dict) or not budget:
            continue
        parts: list = []
        for key, label in (
            ("budget_gb", "budget"),
            ("avail_gb", "available"),
            ("total_gb", "total"),
        ):
            if key in budget:
                parts.append(f"{label} {budget[key]:.2f} GB")
        if "workers" in budget:
            parts.append(f"workers {budget['workers']}")
        if parts:
            return "governor reported " + ", ".join(parts) + " — " + _RESOURCES_NOTE
        break
    return _RESOURCES_NOTE


def _degenerate_legs(rows: list) -> list:
    """Ladder pairs that are the SAME discretization, so their delta is not a convergence.

    Two shapes count: any two legs with an identical (n_dof, n_elems) mesh — the governor
    handing back one budget-limited mesh for several rungs — and consecutive legs whose DOF
    count barely moved, which is the same failure with rounding on top.
    """
    hits: list = []
    seen: dict = {}
    for i, row in enumerate(rows):
        dof, elems = row.get("n_dof"), row.get("n_elems")
        if not isinstance(dof, (int, float)) or isinstance(dof, bool) or dof <= 0:
            continue
        key = (dof, elems)
        if key in seen:
            hits.append(
                {
                    "legs": [seen[key], i],
                    "n_dof": [dof, dof],
                    "n_elems": [elems, elems],
                    "dof_growth_pct": 0.0,
                    "identical_mesh": True,
                }
            )
        else:
            seen[key] = i
    for i in range(1, len(rows)):
        prev, cur = rows[i - 1], rows[i]
        a, b = prev.get("n_dof"), cur.get("n_dof")
        if any(not isinstance(v, (int, float)) or isinstance(v, bool) for v in (a, b)):
            continue
        if a <= 0:
            continue
        growth = (float(b) - float(a)) / abs(float(a)) * 100.0
        identical = a == b and prev.get("n_elems") == cur.get("n_elems")
        if identical or growth >= _LADDER_MIN_DOF_GROWTH_PCT:
            continue  # identical pairs are already recorded above; healthy growth is fine
        hits.append(
            {
                "legs": [i - 1, i],
                "n_dof": [a, b],
                "n_elems": [prev.get("n_elems"), cur.get("n_elems")],
                "dof_growth_pct": round(growth, 3),
                "identical_mesh": False,
            }
        )
    hits.sort(key=lambda h: (h["legs"][1], h["legs"][0]))
    for hit in hits:
        reasons = [
            (rows[i].get("governor") or {}).get("reason")
            for i in hit["legs"]
        ]
        hit["cause"] = next(
            (reason for reason in reasons if reason in
             ("memory_admission", "size_band_floor", "feature_resolution",
              "probe_time_budget")),
            "feature_resolution",
        )
    return hits


#: A delivered size this far off the request is a different study from the one asked for.
#: Live on 2026-09-06: a ladder requested at 1.6/1.2/0.9 mm was meshed at 5.62/5.43/5.42 mm
#: by the memory governor — ratios of 3.5x, 4.5x and 6.0x — and the only trace was governor
#: prose the reader had to reverse-engineer the size out of.
_SIZE_DELIVERY_MAX_RATIO = 1.25
#: The other direction: a mesh finer than asked for is also not the stated discretization
#: (a band floor or a feature-refine can pull it down), and it changes the cost of the leg.
_SIZE_DELIVERY_MIN_RATIO = 0.8


def _size_delivery(rows: list) -> list:
    """Requested vs DELIVERED element size, one entry per solved leg.

    `size_mm` on a row is what the caller asked for and `delivered_size_mm` is what the
    mesher actually meshed at (engine `mesh_quality.char_len_mm`). They are routinely not
    the same number — the memory governor sizes against an element budget — and until this
    table existed the delivered size appeared nowhere in the reply at all, so a ladder read
    as three fine meshes when it was three coarse ones. A leg that failed or was skipped has
    no mesh and gets no entry; `ratio` is null when either side is unavailable (a `fineness`
    rung states no size in mm, and an inline mesh reports no length).
    """
    out: list = []
    for i, row in enumerate(rows):
        if row.get("error") or row.get("skipped"):
            continue
        requested = row.get("size_mm")
        delivered = row.get("delivered_size_mm")
        usable = [
            v
            for v in (requested, delivered)
            if isinstance(v, (int, float)) and not isinstance(v, bool)
        ]
        ratio = (
            round(float(delivered) / float(requested), 4)
            if len(usable) == 2 and float(requested) > 0.0
            else None
        )
        out.append(
            {
                "leg": i,
                "requested_mm": requested,
                "delivered_mm": delivered,
                "ratio": ratio,
            }
        )
    return out


def _size_delivery_note(delivery: list) -> Optional[str]:
    """One sentence naming the legs whose delivered size missed the request, else None.

    Pure function of the `size_delivery` table so the disclosure can be tested without an
    engine. It is appended to the reply's existing `note` rather than added as a second
    note field: a reader who is being told the ladder is degenerate must be told in the
    same breath that the sizes are not the ones they asked for.
    """
    coarse = [
        e for e in delivery
        if isinstance(e.get("ratio"), (int, float)) and e["ratio"] > _SIZE_DELIVERY_MAX_RATIO
    ]
    fine = [
        e for e in delivery
        if isinstance(e.get("ratio"), (int, float)) and e["ratio"] < _SIZE_DELIVERY_MIN_RATIO
    ]
    if not coarse and not fine:
        return None
    parts = [
        f"leg {e['leg']} asked {e['requested_mm']:g} mm and got {e['delivered_mm']:g} mm "
        f"({e['ratio']:g}x)"
        for e in sorted(coarse + fine, key=lambda e: e["leg"])
    ]
    return (
        "DELIVERED SIZE != REQUESTED SIZE — "
        + "; ".join(parts)
        + f" (tolerance: {_SIZE_DELIVERY_MIN_RATIO}x-{_SIZE_DELIVERY_MAX_RATIO}x of the "
        "request); the mesh-size governor sized these legs against its element budget, so "
        "size_mm is the request and each row's delivered_size_mm is what solved."
    )


def _convergence_ladder(sizes_mm, fineness) -> tuple:
    """The explicit coarse-to-fine discretization ladder: ("target_size_mm"|"fineness", [...]).

    Both spellings are EXPLICIT lists — the point of the study is that the caller states the
    ladder before seeing any result, so there is no implicit default ladder here. Refusing a
    non-monotone list is not pedantry: `delta_pct_vs_prev` is only a convergence statement
    when each leg really is finer than the one before it.
    """
    if sizes_mm is not None and fineness is not None:
        raise ValueError(
            "pass sizes_mm (characteristic element size in mm) OR fineness (the 0..1 "
            "mesh_fineness scale), not both — they are two spellings of one ladder."
        )
    if sizes_mm is not None:
        raw = require_list(
            sizes_mm,
            "sizes_mm",
            "a coarse-to-fine list of at least 2 characteristic element sizes in mm, "
            "e.g. [4, 2, 1]",
        )
        sizes = [_finite_float(v, f"sizes_mm[{i}]") for i, v in enumerate(raw)]
        if any(s <= 0.0 for s in sizes):
            raise ValueError("every sizes_mm entry must be > 0 mm.")
        if len(sizes) < 2:
            raise ValueError(
                "a convergence study needs at least 2 meshes — one mesh has nothing to "
                "converge against. The runbook asks for three successively finer sizes."
            )
        if any(b >= a for a, b in zip(sizes, sizes[1:])):
            raise ValueError(
                "sizes_mm must be strictly DECREASING (coarse first), e.g. [4, 2, 1]: "
                "each leg has to be finer than the previous one."
            )
        return "target_size_mm", sizes
    if fineness is None:
        raise ValueError(
            "run_fea_convergence needs an explicit ladder: sizes_mm=[4,2,1] "
            "(characteristic element size in mm) or fineness=[0.25,0.5,0.75] "
            '(the mesh_fineness scale, preset words accepted).'
        )
    raw = require_list(
        fineness,
        "fineness",
        'a coarse-to-fine list of at least 2 mesh_fineness values, e.g. '
        '[0.25, 0.5, 0.75] or ["coarse","medium","fine"]',
    )
    vals = [_norm_fineness(v, f"fineness[{i}]") for i, v in enumerate(raw)]
    if len(vals) < 2:
        raise ValueError(
            "a convergence study needs at least 2 meshes — one mesh has nothing to "
            "converge against. The runbook asks for three successively finer meshes."
        )
    if any(b <= a for a, b in zip(vals, vals[1:])):
        raise ValueError(
            "fineness must be strictly INCREASING (coarse first), e.g. [0.25,0.5,0.75]: "
            "each leg has to be finer than the previous one."
        )
    return "fineness", vals


def _leg_label(step: dict) -> str:
    """How a ladder rung is named in prose: its stated size, else its fineness."""
    size = step.get("target_size_mm")
    if isinstance(size, (int, float)) and not isinstance(size, bool):
        return f"size {size} mm"
    return f"fineness {step.get('fineness')}"


def _leg_vtu_path(vtu_dir: str, doc_id, index: int, step: dict) -> str:
    """Where leg *index* writes its field: ``<vtu_dir>/<doc>_leg<k>_h<size>_o<order>.vtu``.

    The name has to survive being read months later beside the packet it belongs to, so it
    carries the three things that make a ladder leg what it is — its position, its
    discretization and its element order. A fineness rung has no size in mm, so it is
    named `f<fineness>` instead of `h<size>`; nothing else changes.

    The `h<size>` in the name is the REQUESTED size, fixed before the leg is solved. It is
    NOT necessarily the size that was meshed: the engine's mesh-size governor sizes against
    an element budget, so a file named `_h0.9_` can hold a 5.4 mm field. The row's
    `delivered_size_mm` (engine `mesh_quality.char_len_mm`) is the truth about the mesh
    behind this file; the filename is only a stable label for the rung that asked for it.
    """
    base = (_handoff_doc_name(str(doc_id)) or "").strip() or str(doc_id or "part")
    stem = re.sub(r"[^A-Za-z0-9._-]+", "_", base).strip("._-") or "part"
    size = step.get("target_size_mm")
    rung = (
        f"h{size:g}"
        if isinstance(size, (int, float)) and not isinstance(size, bool)
        else f"f{step.get('fineness')}"
    )
    return os.path.join(
        vtu_dir, f"{stem}_leg{index}_{rung}_o{step.get('mesh_order')}.vtu"
    )


def _convergence_skipped_row(step: dict, reason: str) -> dict:
    """A leg that was never solved because an earlier leg failed and stopped the ladder.

    It keeps its row for the same reason a failed leg does: a table that simply ends at
    the coarse end reads as "converged there".
    """
    return {
        "size_mm": step.get("target_size_mm"),
        "fineness": step.get("fineness"),
        "mesh_order": step.get("mesh_order"),
        # Only when the ladder stated a floor: it is part of the discretization this
        # row's numbers belong to, and it is what let the leg resolve its features.
        **({"min_size_mm": step["min_size_mm"]}
           if step.get("min_size_mm") is not None else {}),
        "skipped": True,
        "error": reason,
        "monitored_value": None,
        "delta_pct_vs_prev": None,
    }


def _convergence_row(step: dict, out: dict, monitor: str, prev: Optional[float]) -> dict:
    """One ladder row from a collected static envelope, plus its delta against the previous.

    A leg that failed keeps its row (with `error`) instead of vanishing: a table missing its
    finest mesh silently reads as "converged at the coarse end".
    """
    row = {
        "size_mm": step.get("target_size_mm"),
        # What the mesher DELIVERED, filled in below from the engine's own
        # mesh_quality.char_len_mm. `size_mm` above stays the REQUESTED size; the two
        # differ whenever the mesh-size governor sizes against its element budget, and
        # without this number on the row that substitution was invisible.
        "delivered_size_mm": None,
        "fineness": step.get("fineness"),
        "mesh_order": step.get("mesh_order"),
        **({"min_size_mm": step["min_size_mm"]}
           if step.get("min_size_mm") is not None else {}),
    }
    if isinstance(out.get("provenance"), dict):
        row["provenance"] = out["provenance"]
        row["governor"] = out["provenance"].get("governor", {})
    budget = _memory_budget(out)
    if budget:
        # Attached BEFORE the failure return: on a refused leg the governor's budget is
        # not a footnote, it is the reason the leg has no result.
        row["memory_budget"] = budget
    if not out.get("ok"):
        row["error"] = out.get("error") or "leg failed"
        row["monitored_value"] = None
        row["delta_pct_vs_prev"] = None
        return row
    summary = out.get("summary") or {}
    row["n_dof"] = out.get("n_dof")
    row["n_nodes"] = out.get("n_nodes")
    row["n_elems"] = out.get("n_elems")
    row["max_von_mises_mpa"] = summary.get("max_von_mises_mpa")
    row["max_disp_mm"] = summary.get("max_disp_mm")
    row["min_fos"] = summary.get("min_fos")
    if no_fos := part_movement.no_safety_factor(summary):
        row["fos_note"] = no_fos
    if summary.get("draft"):
        row["draft"] = summary["draft"]
    if out.get("study_id"):
        row["study_id"] = out["study_id"]
    # The ladder row is what a released packet quotes, and max_von_mises_mpa is a
    # fixture-ring-MASKED reduction: carrying it without its reduction label and its
    # unmasked twin is how a packet came to report 105.98 MPa as "the peak at the
    # keyway bolt-hole edge" while the field peaked at 402.93 MPa there. Pass-through
    # only — nothing is re-derived here.
    for key in ("max_von_mises_reduction", "max_von_mises_masked_mpa", "max_von_mises_raw_mpa",
                "min_fos_raw", "directional_fos", "directional_fos_raw", "underresolved_wall", "resolution_caveat"):
        if key in summary:
            row[key] = summary.get(key)
    row.update(loose_elements.marks(summary))
    if isinstance(out.get("mesh_quality"), dict):
        row["mesh_quality"] = out["mesh_quality"]
        delivered = out["mesh_quality"].get("char_len_mm")
        if isinstance(delivered, (int, float)) and not isinstance(delivered, bool):
            row["delivered_size_mm"] = delivered
    if out.get("warnings"):
        row["warnings"] = out["warnings"]
    if isinstance(out.get("reactions"), dict):
        row["equilibrium_error_pct"] = out["reactions"].get("equilibrium_error_pct")
    # The solve echoes the .vtu it wrote; the step is the fallback for an engine build
    # that writes the file without echoing the path, because a row that names no field
    # cannot be released even when the field is on disk.
    vtu = out.get("vtu_path") or step.get("vtu_path")
    if vtu:
        row["vtu_path"] = vtu
    plausibility = out.get("plausibility")
    if isinstance(plausibility, dict):
        row["plausibility"] = plausibility
        if plausibility.get("flag") == "implausible":
            # A leg whose peak displacement exceeded the whole part did not solve the
            # elastic problem this ladder is refining, so it is neither a reference for
            # the next leg nor evidence of convergence. It keeps its row (and its
            # numbers, for diagnosis) and is excluded from the arithmetic.
            row["implausible"] = True
    governor = _coarsening_notes(out)
    if governor:
        # The engine's own admission that it did not mesh at the size we asked for. Without
        # it on the row, a collapsed ladder looks like a well-behaved one.
        row["mesh_governor_notes"] = governor
    if monitor == "local_von_mises_mpa":
        row["monitor_point_mm"] = step.get("monitor_point_mm")
        row["monitor_face_sid"] = step.get("monitor_face_sid")
        row["monitor_hot_spot_id"] = step.get("monitor_hot_spot_id")
        try:
            from .fea_probe import probe_region, probe_vtu
            if step.get("monitor_face_sid"):
                sample = probe_region(vtu, doc_id=step["doc_id"], face_sid=step["monitor_face_sid"])
                value = sample["fields"]["von_mises_mpa"]["max"]
                row["sampled_nodes"] = sample["n_nodes"]
            else:
                sample = probe_vtu(vtu, step["monitor_point_mm"])
                value = sample["fields"]["von_mises_mpa"]
            value = _finite_float(value, "local von Mises stress")
        except Exception as exc:
            row["error"] = f"local convergence probe failed: {exc}"
            value = None
    else:
        value = summary.get(monitor)
    row["monitored_value"] = value
    # A zero previous value has no percentage change (division by zero is not "0% drift"),
    # so the delta is honestly absent and the tolerance check cannot pass on it. An
    # implausible leg has no comparable value at all.
    if (
        row.get("implausible")
        or prev in (None, 0.0)
        or not isinstance(value, (int, float))
    ):
        row["delta_pct_vs_prev"] = None
    else:
        row["delta_pct_vs_prev"] = round(100.0 * (value - prev) / abs(prev), 3)
    return row


def _released_leg(rows: list) -> Optional[dict]:
    """The leg a release would quote: the FINEST one that actually solved.

    A ladder's purpose is to justify one number, and that number comes from the finest
    usable leg — not from the table as a whole. Naming it (with its .vtu, when the run
    was given a `vtu_dir`) is what lets `sim_evidence_packet` hash the field the released
    scalars came from instead of a packet claiming a convergence table with no field
    behind it. A failed, skipped or implausible leg is not a candidate: it produced no
    releasable number. This is NOT a verdict — `converged` is; a released leg exists even
    on a ladder that has not converged, because the run still has a best available field.
    """
    for i in range(len(rows) - 1, -1, -1):
        row = rows[i]
        if row.get("error") or row.get("skipped") or row.get("implausible"):
            continue
        leg = {
            "index": i,
            "size_mm": row.get("size_mm"),
            "fineness": row.get("fineness"),
            "mesh_order": row.get("mesh_order"),
            "n_dof": row.get("n_dof"),
            "monitored_value": row.get("monitored_value"),
            "delta_pct_vs_prev": row.get("delta_pct_vs_prev"),
        }
        if row.get("vtu_path"):
            leg["vtu_path"] = row["vtu_path"]
        return leg
    return None


def _discretization_uncertainty(rows: list, monitor: str) -> Optional[dict]:
    """Numerical uncertainty of the finest leg: Roache's Grid Convergence Index (GCI).

    A small change between two meshes proves little when the meshes are nearly the same
    size, so the change is scaled by how much finer the last mesh is. With error C*h^p and
    refinement ratio r, the error left on the finest mesh is delta / (r^p - 1). The GCI
    multiplies that by a safety factor: 1.25 when three monotone legs measure p, else 3
    with an assumed p (Roache 1994; Celik et al., J. Fluids Eng. 130, 2008).

    p is capped at the element's theoretical order, because a larger measured value would
    only shrink the estimate, and the assumed p is 1. Returns None when the legs cannot
    support an estimate. Derivation: docs/simulation/SOLVER_VERIFICATION.md.
    """
    legs = [
        (row["n_elems"] ** (-1.0 / 3.0), float(row["monitored_value"]))
        for row in rows
        if isinstance(row.get("n_elems"), (int, float)) and row["n_elems"] > 0
        and isinstance(row.get("monitored_value"), (int, float))
        and not row.get("implausible")
    ][-3:]
    if len(legs) < 2 or legs[-1][1] == 0.0:
        return None
    (h2, f2), (h1, f1) = legs[-2:]
    r21, e21 = h2 / h1, f2 - f1
    if r21 <= 1.0:
        return None
    # Displacement converges one order faster than stress.
    formal = (rows[-1].get("mesh_order") or 1) + (monitor == "max_disp_mm")
    order, factor, basis = 1.0, 3.0, "assumed first order"
    if len(legs) == 3:
        h3, f3 = legs[0]
        r32, e32 = h3 / h2, f3 - f2
        if r32 > 1.0 and e21 * e32 > 0.0:
            # e32/e21 = (r21^p)(r32^p - 1)/(r21^p - 1) increases with p: bisect.
            def ratio(p: float) -> float:
                return r21**p * (r32**p - 1.0) / (r21**p - 1.0)

            target, low, high = e32 / e21, 1e-3, float(formal)
            if target >= ratio(high):
                order, factor, basis = high, 1.25, "measured, capped at the theoretical order"
            elif target > ratio(0.5):
                low = 0.5
                for _ in range(60):
                    mid = 0.5 * (low + high)
                    low, high = (mid, high) if ratio(mid) < target else (low, mid)
                order, factor, basis = low, 1.25, "measured"
            else:
                order, basis = 0.5, "not in the asymptotic range; order floored at 0.5"
        elif e21 * e32 < 0.0:
            basis = "oscillating legs; assumed first order"
    gci = 100.0 * factor * abs(e21 / f1) / (r21**order - 1.0)
    return {
        "gci_pct": round(gci, 3),
        "order_used": round(order, 3),
        "safety_factor": factor,
        "refinement_ratio": round(r21, 4),
        "basis": basis,
    }


def _convergence_envelope(
    doc_id, monitor: str, tol_pct: float, rows: list, notes: list
) -> dict:
    """The convergence verdict over a finished ladder — never a PASS on a partial table."""
    failed = [i for i, r in enumerate(rows) if r.get("error") and not r.get("skipped")]
    skipped = [i for i, r in enumerate(rows) if r.get("skipped")]
    degenerate = _degenerate_legs(rows)
    implausible = [i for i, r in enumerate(rows) if r.get("implausible")]
    delivery = _size_delivery(rows)
    last_delta = rows[-1].get("delta_pct_vs_prev") if rows else None
    uncertainty = (
        None if failed or skipped or degenerate or implausible
        else _discretization_uncertainty(rows, monitor)
    )
    # A value on a loose element or at a sharp inner corner belongs to that mesh, not to the part:
    # it cannot settle.
    marked = [loose_elements.block_name(r, monitor) for r in rows]
    loose_rows = [i for i, name in enumerate(marked) if name == "loose_elements"]
    corner_rows = [i for i, name in enumerate(marked) if name == "inner_corner"]
    converged = (
        not failed
        and not skipped
        and not loose_rows
        and not corner_rows
        and not degenerate
        and not implausible
        and len(rows) >= 2
        and isinstance(last_delta, (int, float))
        and abs(last_delta) < tol_pct
        and uncertainty is not None
        and uncertainty["gci_pct"] < tol_pct
    )
    values = [r.get("monitored_value") for r in rows]
    if converged:
        trend = "stable_at_tolerance"
    elif corner_rows and not loose_rows:
        trend = "growing_at_sharp_inner_corner"
    elif (monitor in ("local_von_mises_mpa", "max_von_mises_mpa")
          and not failed and not skipped and not degenerate and not implausible
          and not loose_rows
          and len(values) >= 3 and all(isinstance(v, (int, float)) for v in values)
          and all(b > a for a, b in zip(values, values[1:]))
          and isinstance(last_delta, (int, float)) and last_delta >= tol_pct):
        trend = "growing_possible_singularity"
    else:
        trend = "unresolved"
    out = {
        "ok": not failed and not skipped,
        "doc_id": doc_id,
        "monitor": monitor,
        "tol_pct": tol_pct,
        "table": rows,
        "n_meshes": len(rows),
        "converged": converged,
        "trend": trend,
        "degenerate_ladder": bool(degenerate),
        # Requested vs delivered element size per solved leg, beside the degeneracy
        # verdict because it is usually the CAUSE of one: legs the governor collapsed
        # onto one budget-limited size are also legs whose delivered size is not the
        # size the caller asked for.
        "size_delivery": delivery,
        "final_delta_pct": last_delta,
        "discretization_uncertainty": uncertainty,
        "resources": _resources_line(rows),
        "note": (
            "converged needs both |delta of the FINEST leg| and the estimated mesh error "
            "(discretization_uncertainty.gci_pct) below tol_pct on the monitored value; "
            "a peak that keeps growing with refinement may indicate a singularity; investigate."
        ),
    }
    released = _released_leg(rows)
    if released:
        out["released_leg"] = released
        # The evidence packet pins the solver and mesh of the result it files, and looks for
        # them where a single solve puts them.
        for key in ("provenance", "mesh_quality", "warnings"):
            if rows[released["index"]].get(key):
                out[key] = rows[released["index"]][key]
    if degenerate:
        out["degenerate_legs"] = degenerate
        governor = {
            str(i): r["mesh_governor_notes"]
            for i, r in enumerate(rows)
            if r.get("mesh_governor_notes")
        }
        pairs = ", ".join(
            f"legs {h['legs'][0]}&{h['legs'][1]} "
            + (
                f"identical ({h['n_dof'][0]} DOF, {h['n_elems'][0]} elems)"
                if h["identical_mesh"]
                else f"only {h['dof_growth_pct']}% DOF apart"
            )
            for h in degenerate
        )
        out["note"] = (
            "DEGENERATE LADDER — this is NOT a convergence statement. The legs did not "
            f"discretize differently: {pairs} (threshold: consecutive legs must differ by "
            f"at least {_LADDER_MIN_DOF_GROWTH_PCT}% in n_dof). A near-zero "
            "delta_pct_vs_prev between two copies of the same mesh says nothing about "
            "mesh sensitivity, so converged is forced false. Cause: the mesh-size "
            "governor (core/sim/mesh_size_band) decides the size against an element "
            "budget rather than honouring the request, so on a large part several "
            "`fineness` rungs land on one budget-limited size — and on a THIN part they "
            "land on one geometry floor instead, because the governor will not coarsen "
            "below four elements across the part's smallest dimension. Remedy: re-run "
            "with explicit sizes_mm=[...] (they map straight to study.target_size_mm and "
            "bypass the fineness governor), e.g. sizes_mm=[8,5,3] for a large frame. If "
            "the governor is still the one choosing — this result's "
            "mesh_governor_notes carries its exact words for every affected leg — then "
            "its element budget is capping the whole ladder and run_fea_adaptive (which "
            "refines against an error indicator instead of a stated size) is the "
            "alternative evidence path."
        )
        if governor:
            out["mesh_governor_notes"] = governor
    if implausible:
        out["implausible_legs"] = implausible
        out["note"] = (
            f"IMPLAUSIBLE LEG(S) {implausible} — this is NOT a convergence statement. "
            "Those legs' peak displacement exceeded the model's own bounding-box "
            "diagonal, so the linear-elastic small-strain assumption the solve is built "
            "on is broken and the number is not a deflection: the usual cause is a "
            "mechanism in the mesh (a thin wall meshed one element thick, or a region "
            "held by too few fixture nodes). They keep their rows for diagnosis but are "
            "excluded from delta_pct_vs_prev and from converged. Read each leg's "
            "plausibility.max_disp_over_bbox_diag and mesh_quality.thin_wall_ratio / "
            "unfixed_components, refine so h <= the wall thickness, and confirm the "
            "fixture faces resolved onto mesh nodes."
        )
    # Appended LAST so it survives whichever verdict claimed `note` above: a ladder that
    # was not meshed at the sizes it stated has to say so in the same sentence a reader
    # takes its verdict from, not in a field they have to know to look for.
    delivery_note = _size_delivery_note(delivery)
    if delivery_note:
        out["note"] = out["note"] + " " + delivery_note
    if skipped:
        out["skipped_legs"] = skipped
    if failed:
        out["error"] = (
            f"{len(failed)} of {len(rows)} convergence legs failed (rows "
            f"{failed})"
            + (
                f" and the {len(skipped)} finer leg(s) after the first failure (rows "
                f"{skipped}) were never solved"
                if skipped
                else ""
            )
            + "; the table is retained for diagnosis and is NOT a convergence "
            "statement."
        )
    elif skipped:
        out["error"] = (
            f"{len(skipped)} of {len(rows)} convergence legs were skipped (rows "
            f"{skipped}); a partial ladder is NOT a convergence statement."
        )
    if loose_rows:
        out["loose_elements_note"] = (
            f"{monitor} lies on loose elements of the mesh in rows {loose_rows}, so the ladder "
            "says nothing about the part: compare loose_elements.elsewhere in each row, or use "
            "sizes whose mesh has none.")
    if corner_rows:
        rest = [loose_elements.elsewhere(rows[i], monitor) for i in corner_rows]
        out["inner_corner_note"] = (
            f"{monitor} lies at a sharp inner corner in rows {corner_rows}. The exact stress there "
            "has no limit, so no mesh settles it and it gives no safety factor. For the rest of "
            f"the part those rows give {rest} (inner_corner.elsewhere): judge the part by them, "
            "and add the real radius to the corner to judge the stress there.")
    if rows and rows[-1].get("study_id"):
        try:
            studies = cb.call("sim_study_list", {"doc_id": doc_id}).get("studies", [])
            study = next(s for s in studies if s.get("id") == rows[-1]["study_id"])
            study["convergence_evidence"] = {
                "monitor": monitor, "tolerance_pct": tol_pct, "table": rows,
                "converged": converged, "degenerate_ladder": bool(degenerate),
                "trend": trend, "discretization_uncertainty": uncertainty,
            }
            if converged and monitor == "max_von_mises_mpa":
                study["mesh_convergence"] = {
                    "values": [rows[-2]["monitored_value"], rows[-1]["monitored_value"]],
                    "tolerance_pct": tol_pct,
                }
            else:
                study.pop("mesh_convergence", None)
            out["saved_to_study"] = bool(_persist_study(doc_id, study))
        except Exception as exc:
            out["saved_to_study"] = False
            out["study_not_saved_reason"] = str(exc)
    return _interpreted(out, notes)


def _convergence_leg_solve(
    payload: dict, meta: dict, deadline: Optional[float], job_id: Optional[str] = None
) -> tuple:
    """Solve ONE ladder leg as a durable job, returning ``(job_id, envelope | None)``.

    Same three primitives `solve_durable_or_handoff` drives (start, status, collect), but
    the JOB ID comes back for EVERY leg and the whole ladder shares ONE transport deadline
    instead of taking the sync budget N times over. Both matter: a collected envelope
    carries no id, and without one a ladder whose tail overran could never be reassembled
    into a single table. `None` means "still running at the deadline" — the leg is left
    solving in its own process, exactly as a handoff does.

    `job_id` re-attaches to a leg that is ALREADY solving (the synchronous call ran out of
    transport budget in the middle of one), and `deadline=None` waits for the leg however
    long it takes — what the background ladder driver does, because the next leg must not
    start until this one is finished.
    """
    jid = job_id or simjobs.start("fea_static", "core_rpc", payload, meta)["job_id"]
    interval = 0.02
    while deadline is None or time.time() < deadline:
        st = simjobs.status(jid)
        state = st.get("state")
        if state == simjobs.DONE:
            return jid, collect_durable(jid, st)
        if state in (simjobs.FAILED, simjobs.CANCELLED):
            return jid, {
                **(simjobs.refusal_result(jid) or {}),
                "ok": False,
                "job_id": jid,
                "state": state,
                "error": st.get("error") or f"solve {state}",
            }
        if state == "unknown":
            # The registry lost the job (pruned, or a spool wiped underneath us). An
            # unbounded wait must never be a wait for something that cannot arrive.
            return jid, {
                "ok": False,
                "job_id": jid,
                "state": state,
                "error": st.get("error") or f"job {jid} is no longer in the job registry",
            }
        time.sleep(interval)
        interval = min(0.4, interval * 1.5)
    return jid, None


class _ConvergenceLadder:
    """The sequential driver for one mesh-convergence ladder.

    The legs of a ladder are N static solves of ONE setup on ever finer meshes, and they
    must NOT run at the same time. core/util/resource_governor grants each solve a
    fraction of the RAM AVAILABLE when it starts, so simultaneous legs shrink each
    other's budget: observed live, three legs times four ladders launched back-to-back
    ran as twelve concurrent child processes and every one of them failed for want of
    memory, while the same meshes solved cleanly one at a time on a quiet machine.

    So exactly one leg is ever in flight, coarse to fine. `pump` is resumable: the
    synchronous call pumps it under the transport budget, and when that budget runs out
    the SAME object keeps pumping (deadline `None`) on the background thread, which is
    why the tail of an overrunning ladder is still sequential.
    """

    def __init__(
        self,
        plan: list,
        doc_id,
        monitor: str,
        tol_pct: float,
        notes: list,
        continue_on_fail: bool,
    ) -> None:
        self.plan = plan
        self.doc_id = doc_id
        self.monitor = monitor
        self.tol_pct = tol_pct
        self.notes = notes
        self.continue_on_fail = continue_on_fail
        self.rows: list = []
        self.job_ids: list = []
        self.prev: Optional[float] = None
        self.index = 0
        self.inflight: Optional[str] = None
        self.stop_reason: Optional[str] = None
        self.governor_probes: list = []
        # Handed to the thread-job table by reference, so get_job() sees the ladder
        # advance leg by leg instead of one opaque "running".
        self.progress: dict = {
            "legs_total": len(plan),
            "legs_done": 0,
            "sequential": True,
            "leg_job_ids": self.job_ids,
        }

    def pump(self, deadline: Optional[float]) -> Optional[dict]:
        """Solve the remaining legs IN ORDER; the envelope, or None at the deadline."""
        while self.index < len(self.plan):
            step, payload, meta = self.plan[self.index]
            if self.stop_reason is not None:
                self._record(_convergence_skipped_row(step, self.stop_reason))
                continue
            if self.inflight is None:
                if self.governor_probes:
                    payload["params"]["study"]["governor_probes"] = self.governor_probes
                self.inflight = simjobs.start(
                    "fea_static", "core_rpc", payload, meta
                )["job_id"]
                self.job_ids.append(self.inflight)
                self.progress["current_leg"] = self.index
                self.progress["current_job_id"] = self.inflight
            _jid, out = _convergence_leg_solve(payload, meta, deadline, self.inflight)
            if out is None:
                return None  # this leg is still solving; the ladder resumes in background
            row = _convergence_row(step, out, self.monitor, self.prev)
            governor = (out.get("provenance") or {}).get("governor") or {}
            probes = governor.get("probes")
            if isinstance(probes, list) and probes:
                self.governor_probes = list(probes)
                # The delivered mesh may not be the last attempted (refused) probe.
                # It, not a rejected finer mesh, anchors the following leg.
                delivered = governor.get("measured_probe")
                if isinstance(delivered, dict):
                    self.governor_probes.append(delivered)
            if row.get("error") and not self.continue_on_fail:
                self.stop_reason = (
                    f"not solved: leg {self.index} ({_leg_label(step)}) failed and stopped "
                    f"the ladder — {row['error']}. A finer leg means nothing without the "
                    "coarser one it is compared against, and its mesh is the more "
                    "expensive of the two. Pass continue_on_fail=True to solve the "
                    "remaining legs anyway."
                )
            # An implausible leg is not a reference either: the next leg's delta has to
            # be measured against the last leg that actually solved the elastic problem.
            if isinstance(row.get("monitored_value"), (int, float)) and not row.get(
                "implausible"
            ):
                self.prev = float(row["monitored_value"])
            self.inflight = None
            self._record(row)
        return self.envelope()

    def _record(self, row: dict) -> None:
        self.rows.append(row)
        self.index += 1
        self.progress["legs_done"] = self.index

    def envelope(self) -> dict:
        """The finished ladder's verdict, with the leg jobs that produced it."""
        out = _convergence_envelope(
            self.doc_id, self.monitor, self.tol_pct, self.rows, self.notes
        )
        out["job_ids"] = list(self.job_ids)
        return out


def _convergence_handoff(run: _ConvergenceLadder) -> dict:
    """Reply for a ladder that finishes in the background: ONE job, legs still in order.

    The legs stay durable child processes (cancellable, restart-surviving), but they are
    STARTED by this one driver job, so at most one of them exists at a time. The old
    shape queued every leg at once and returned N job ids — which is exactly how a
    three-leg study became three simultaneous solves competing for one memory budget.
    """
    # Snapshot what is already finished BEFORE the driver thread exists: once it runs it
    # mutates `rows`/`job_ids` under us, and a reply whose leg list depends on thread
    # timing is a reply the caller cannot reason about. The LIVE view is `progress`,
    # which get_job reads by reference.
    done = len(run.rows)
    leg_ids = list(run.job_ids)
    completed = list(run.rows)
    resources = _resources_line(run.rows)
    jid = _start_job("fea_convergence", lambda: run.pump(None), run.progress)
    lead = (
        f"the first {done} of {len(run.plan)} legs finished inside the call budget; the "
        "rest continue in ONE background job"
        if done
        else f"the whole {len(run.plan)}-leg ladder runs in ONE background job"
    )
    return {
        "ok": True,
        "doc_id": run.doc_id,
        "state": "running",
        "job_id": jid,
        "monitor": run.monitor,
        "tol_pct": run.tol_pct,
        "n_legs": len(run.plan),
        "legs_done": done,
        "sequential": True,
        "leg_job_ids": leg_ids,
        "completed_legs": completed,
        "cancel_supported": True,
        "resources": resources,
        "note": (
            f"{lead}. The legs solve STRICTLY ONE AT A TIME, coarse to fine — each is its "
            "own durable child process, but the next one is not started until the current "
            f"one is done. Poll get_job('{jid}'): while it runs, `progress` carries "
            "legs_done / current_job_id / leg_job_ids; when it is done, `result` is the "
            f"WHOLE convergence table (sim_results('{jid}') returns the same table). "
            "sim_cancel kills a leg, not this driver: pass it the leg id in "
            "progress.current_job_id, and cancelling that leg stops the ladder. If this "
            "server restarts mid-ladder the driver is gone but the legs are not: "
            "sim_jobs() lists them and run_fea_convergence(job_ids=[...]) rebuilds the "
            "table from the ones that finished. Do not start another study while this "
            f"runs: {_RESOURCES_NOTE}"
        ),
        "next_actions": [f"get_job('{jid}')"],
    }


def _convergence_from_jobs(job_ids, monitor: str, tol_pct: float) -> dict:
    """Assemble the table from ladder legs that are already finished.

    The normal path is `get_job(<ladder job id>)`, which returns the table the sequential
    driver assembled. This is the recovery path: the leg ids are durable (they outlive the
    driver, and a restarted server can still collect them), so a ladder whose driver died
    can be reassembled from `progress.leg_job_ids`.

    Each leg is an ordinary durable `fea_static` job, so it collects through exactly the
    same COLLECT stage (and writes exactly one study into the document) as a synchronous
    leg. The ladder position rides in the job's own metadata, so the table cannot be
    mislabelled by the caller re-ordering the ids.
    """
    ids = require_list(
        job_ids, "job_ids", "the list of job ids run_fea_convergence(background=True) returned"
    )
    if len(ids) < 2:
        raise ValueError(
            "a convergence study needs at least 2 legs; pass every job id the "
            "background call returned."
        )
    legs: list = []
    pending: list = []
    doc_id = None
    for jid in ids:
        st = simjobs.status(str(jid))
        meta = st.get("meta") or {}
        step = meta.get("convergence_step")
        if not isinstance(step, dict):
            raise ValueError(
                f"job {jid!r} is not a run_fea_convergence leg (no convergence_step "
                "metadata); it cannot be placed on the ladder."
            )
        doc_id = doc_id or meta.get("doc")
        if st.get("state") not in simjobs.TERMINAL:
            pending.append({"job_id": jid, "state": st.get("state"), **step})
            continue
        if st.get("state") == simjobs.DONE:
            out = collect_durable(str(jid), st)
        else:
            out = {
                **(simjobs.refusal_result(str(jid)) or {}),
                "ok": False,
                "error": st.get("error") or f"solve {st.get('state')}",
            }
        legs.append((step, out))
    if pending:
        return {
            "ok": False,
            "doc_id": doc_id,
            "reason": "convergence_legs_pending",
            "pending": pending,
            "error": (
                f"{len(pending)} of {len(ids)} legs have not finished; a partial ladder is "
                "not a convergence statement. Poll sim_status(job_id) and call again."
            ),
        }
    legs.sort(key=lambda pair: int(pair[0].get("index", 0)))
    rows: list = []
    prev: Optional[float] = None
    for step, out in legs:
        row = _convergence_row(step, out, monitor, prev)
        if isinstance(row.get("monitored_value"), (int, float)) and not row.get(
            "implausible"
        ):
            prev = float(row["monitored_value"])
        rows.append(row)
    return _convergence_envelope(doc_id, monitor, tol_pct, rows, [])


def _backend_missing(exc: Exception, method: str) -> bool:
    """True when a job refused to start because the C++ solver isn't in this build.

    `jobs.start` probes the backend before it queues anything, so an absent solver surfaces
    as a start-time refusal rather than a job that can only fail — but it has to be told
    apart from a genuinely bad study, which is the same exception type.
    """
    msg = str(exc).lower()
    if "backend is unavailable" in msg:
        return True
    return method in msg and ("cannot dispatch" in msg or "unknown method" in msg)


def _composite_skin(doc_id: str, face_sids: list[str], refinements: int, inward: bool,
                    layers_per_ply: int = 1) -> dict:
    """Join selected CAD face triangles across tessellator seams before ply extrusion."""
    import numpy as np
    from .print_tools import load_doc

    mesh, _, _ = load_doc(doc_id)
    selected = set(face_sids)
    faces = [i for i, face in enumerate(mesh.faces) if face.sid in selected]
    if len(selected) != len(face_sids) or len(faces) != len(selected) or not selected:
        raise ValueError("Select distinct unambiguous tool face SIDs from query_geometry")
    if len({mesh.faces[i].body for i in faces}) != 1:
        raise ValueError("Select a tool skin on a single body")
    triangles = mesh.triangles[np.isin(mesh.tri_face, faces)]
    if not len(triangles) or len(triangles) > 33333:
        raise ValueError("Empty or oversized tool surface. Check tessellation and selected faces.")
    vertices = mesh.vertices[triangles.ravel()]
    # A closed cylinder has two parametric edge copies with tiny round-off differences.
    _, ids, indices = np.unique(np.round(vertices, 7), axis=0, return_index=True, return_inverse=True)
    return {"points_mm": vertices[ids].tolist(), "triangles": indices.reshape(-1, 3).tolist(),
            "refinements": refinements, "inward": inward, "layers_per_ply": layers_per_ply}


def _composite_volume(doc_id: str, size: float) -> tuple[dict, dict]:
    """Use the same current-document STEP and graded tet4 mesher as solid FEA."""
    if not math.isfinite(size) or size <= 0:
        raise ValueError("Specify a positive mesh_size_mm for a CAD volume")
    path = _tmp(".step")
    try:
        cb.call("doc_export_step", {"doc_id": doc_id, "path": path})
        result = cb.call("sim_mesh", {"step_path": path, "order": 1, "target_size_mm": size})
    finally:
        if os.path.isfile(path):
            os.unlink(path)
    if not result.get("ok") or result.get("nodes_per_elem") != 4:
        raise ValueError(result.get("error") or "The volume mesher did not return tet4")
    if result["n_elems"] > 100000:
        raise ValueError("More than 100000 tetrahedra. Increase mesh_size_mm.")
    import numpy as np
    return ({"points_mm": np.asarray(result["points"]).reshape(-1, 3).tolist(),
             "tets": np.asarray(result["tets"]).reshape(-1, 4).tolist(),
             "ply_ids": [1] * result["n_elems"]}, result.get("provenance", {}))


def _save_composite_vtu(result: dict, path: str) -> None:
    """Keep discontinuous ply fields on tetrahedra and cohesive samples on vertex cells."""
    import tempfile
    from pathlib import Path

    import numpy as np
    import pyvista as pv

    nodes, solids = result["nodes"], result["elements"]
    samples = result.get("interface_points", [])
    n, m = len(solids), len(samples)
    cells = np.vstack([[len(e["nodes"]), *e["nodes"]] for e in solids]).ravel()
    vertices = np.column_stack((np.ones(m, dtype=int), len(nodes) + np.arange(m))).ravel()
    types = np.repeat([pv.CellType.QUADRATIC_TETRA, pv.CellType.VERTEX], [n, m]).astype(np.uint8)
    points = [v["point_mm"] for v in nodes] + [v["at_mm"] for v in samples]
    grid = pv.UnstructuredGrid(np.concatenate((cells, vertices)), types, np.asarray(points, float))
    grid.point_data["displacement_mm"] = np.asarray([v["displacement_mm"] for v in nodes + samples], float)
    grid.cell_data["ply"] = [e["ply"] for e in solids] + [0] * m
    for name in ("stress_mpa", "damage", "fiber", "normal"):
        values = np.asarray([e[name] for e in solids], float)
        grid.cell_data[name] = np.vstack((values, np.full((m, values.shape[1]), np.nan)))
    if samples:
        for name in ("plies", "damage", "opening_mm", "slip_mm", "traction_mpa"):
            values = np.asarray([s[name] for s in samples], float)
            padding = np.full((n, *values.shape[1:]), np.nan)
            grid.cell_data["interface_" + name] = np.concatenate((padding, values))

    dest = Path(path)
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
        staged = Path(tmp) / "fields.vtu"
        grid.save(staged)
        if not staged.stat().st_size:
            raise OSError("Empty composite field export")
        _archive_existing_vtu(path, result.setdefault("notes", []))
        staged.replace(dest)
    result["vtu_path"] = path


_COMPOSITE_KIND = "fea_composite"


def _collect_job_composite(st: dict, raw: dict) -> dict:
    """COLLECT stage: stamp the CAD source and write the optional VTU in the parent."""
    meta = st.get("meta") or {}
    result = dict(raw)
    result["provenance"] = {**(result.get("provenance") or {}), "geometry": meta.get("geometry")}
    vtu_path = meta.get("vtu_path")
    if vtu_path:
        _save_composite_vtu(result, vtu_path)
        if not meta.get("detail"):
            for field in ("nodes", "elements", "interface_points"):
                result.pop(field, None)
    return result


def _collect_unfinished_composite(st: dict, reply: Optional[dict]) -> dict:
    """Terminal hook: keep the solver's own refusal (code, failed_factor, history)."""
    state = str(st.get("state"))
    if reply is None:
        return {"ok": False, "job_id": st.get("job_id"), "state": state,
                "error": st.get("error") or f"composite solve {state}"}
    return {**reply, "ok": False, "job_id": st.get("job_id"), "state": state,
            "error": reply.get("error") or st.get("error") or f"composite solve {state}"}


register_durable_collector(_COMPOSITE_KIND, _collect_job_composite)
register_durable_terminal(_COMPOSITE_KIND, _collect_unfinished_composite)


def register_cad_sim_tools(mcp: FastMCP) -> None:
    """CAD simulation MCP tools (split out of cad_tools.py): run_fea_* + run_cfd_*."""

    # ---------------------------------------------------------------- simulation

    @mcp.tool()
    def run_fea_composite(
        plies: list[dict],
        reference: list[float],
        constraints: list[dict],
        loads: Optional[list[dict]] = None,
        interfaces: Optional[list[dict]] = None,
        load_factors: Optional[list[float]] = None,
        delta_t_c: float = 0.0,
        stress_free_c: Optional[float] = None,
        service_c: Optional[float] = None,
        custom_cards: Optional[dict] = None,
        doc_id: Optional[str] = None,
        skin_faces: Optional[list[str]] = None,
        refinements: int = 0,
        layers_per_ply: int = 1,
        inward: bool = False,
        mesh_size_mm: Optional[float] = None,
        mesh: Optional[dict] = None,
        detail: bool = False,
        vtu_path: Optional[str] = None,
    ) -> str:
        """Solve 3D orthotropic solids with progressive ply damage and cohesive delamination.

        Choose skin_faces (current CAD face SIDs swept along normals), mesh_size_mm
        (one CAD solid region), or mesh (conforming tetrahedra with ply_ids).
        Each ply needs material, angle_deg and thickness_mm for skins or normal for tets.
        Supply fracture_n_mm and damage_source to evolve intraply damage. Every adjacent
        ply pair requires a sourced interface law. reference defines the zero-degree
        tangent. Constraints and loads use model-frame box_mm. See cad_guide('composite_fea')
        for units, refinement and a complete example. detail adds raw fields. vtu_path
        exports the final ply and interface fields for visualization.
        For a cured laminate give stress_free_c (near the cure temperature) and service_c: the cure
        stress stays fixed while the loads grow. delta_t_c instead scales with load_factors.
        ok=false with code mesh_not_converged names in raise what to increase. Report failure.safety_factor with
        mesh_error_pct and not_checked: below_checked_limits is not a pass.
        The solve runs in its own process. A run longer than the reply budget returns a
        job_id: poll get_job(job_id) and stop it with sim_cancel(job_id).
        """
        try:
            if sum(x is not None for x in (skin_faces, mesh_size_mm, mesh)) != 1:
                raise ValueError("Choose one of skin_faces, mesh_size_mm or mesh")
            vtu_path = _norm_vtu_path(vtu_path)
            if vtu_path and not vtu_path.endswith(".vtu"):
                raise ValueError("vtu_path must end in .vtu")
            if skin_faces is None and (refinements or inward or layers_per_ply != 1):
                raise ValueError("refinements, layers_per_ply and inward require skin_faces")
            if mesh is not None and doc_id is not None:
                raise ValueError("Inline mesh cannot also specify doc_id")
            if mesh is None:
                d = _doc(doc_id)
                source = {"doc_id": d}
                if skin_faces is not None:
                    mesh = _composite_skin(d, skin_faces, refinements, inward, layers_per_ply)
                    source.update(skin_faces=skin_faces, inward=inward, refinements=refinements,
                                  layers_per_ply=layers_per_ply)
                else:
                    if len(plies) != 1:
                        raise ValueError("Use skin_faces or ply-tagged tets for multiple plies")
                    mesh, provenance = _composite_volume(d, mesh_size_mm)
                    source.update(mesh_size_mm=mesh_size_mm, mesher=provenance)
            else:
                source = {"kind": "inline"}
            study = {"mesh": mesh, "plies": plies, "reference": reference, "constraints": constraints,
                     "loads": loads, "interfaces": interfaces, "load_factors": load_factors,
                     "delta_t_c": delta_t_c or None, "stress_free_c": stress_free_c, "service_c": service_c,
                     "custom_cards": custom_cards, "detail": detail or bool(vtu_path)}
            payload = {"method": "sim_run_composite",
                       "params": {"study": {k: v for k, v in study.items() if v is not None}}}
            meta = {"analysis": _COMPOSITE_KIND, "geometry": source, "vtu_path": vtu_path,
                    "detail": detail}
            return _dumps(solve_durable_or_handoff(_COMPOSITE_KIND, "core_rpc", payload, meta))
        except Exception as e:
            return _err(e)

    @mcp.tool()
    def run_fea_static(
        fixtures: Union[list, str],
        loads: Optional[Union[list, str]] = None,
        material: Optional[Union[str, dict]] = None,
        mesh_fineness: Union[float, str] = _DEFAULT_FINENESS,
        mesh_size_mm: Optional[float] = None,
        min_size_mm: Optional[float] = None,
        plasticity: Optional[dict] = None,
        learned_advisor: bool = False,
        advisor_max_dof: int = 0,
        doc_id: Optional[str] = None,
        vtu_path: Optional[str] = None,
        export_system_path: Optional[str] = None,
        background: bool = False,
        interfaces: Optional[dict] = None,
        bond_gap_mm: Optional[float] = None,
        welds: Optional[list] = None,
        body_loads: Optional[dict] = None,
        temperature: Optional[dict] = None,
    ) -> str:
        """Linear-static stress FEA on the current part. Returns max stress, displacement, and FoS.

        fixtures : list of face queries held fixed, e.g. ["bottom"] or
                   [{"of":"face","side":"bottom","pick":"largest"}].
                   {"face": q, "dofs": [0]} holds only world x on that face: a roller or
                   symmetry plane (0 x, 1 y, 2 z). Model a quarter or octant of a vessel
                   with one such plane per cut; a set that leaves the part free to slide
                   or spin is refused.
                   {"face": q, "stiffness_n_mm": 5e4} is a support that gives way (a bracket, a wall, a
                   rubber mount): the N/mm of the whole support, or [kx, ky, kz], spread evenly over the
                   face, so a wide face also resists tilting. Rigid supports read too stiff.
        loads    : list of {face query + a force or pressure}, e.g.
                   [{"face":"top","force":[0,0,-500]}]   # newtons, world XYZ
                   [{"face":"top","pressure":0.5}]       # MPa, inward: +p PUSHES INTO the
                   #   face, so +p on a bore is INTERNAL pressure; use -p for external
                   [{"face":"top","magnitude":500,"direction":[0,0,-1]}]  # polar form of the
                   #   force above — direction is normalized, so its length never scales the load
                   [{"face":"top","force":[0,0,-5],"at":[0,40,60]}]  # acts at a point off the
                   #   face (mm): the weight of a part bolted on, with its lever arm.
                   #   "moment":[mx,my,mz] (N*mm, with or without a force) adds a torque.
                   Plural "faces":[q1,q2] is accepted and applies the SAME load to each face; with
                   `at` or `moment` the faces share ONE load (a bolt circle).
                   A face query is query_geometry vocabulary ("top", {"of":"face",...}) or a face
                   SID from describe_part / query_geometry ("F58db6d") — a FEATURE id is not a face.
        temperature : stress from heat, alone or with loads: a part that warms up and cannot expand
                   freely. {"uniform_c":120,"reference_c":20} is the whole part at 120 °C, free of stress
                   at 20 (the default). Or the faces and loads of run_fea_thermal, solved first on the same
                   mesh: {"hot_faces":[{"face":q,"temperature":200}],"cold_faces":[...],"loads":[...]}, with
                   "transient" for the temperatures at t_end_s. Needs alpha_per_k in the material; a name
                   gives a typical value, listed in notes as assumed. A fixed face does not expand, so it is
                   stressed as if welded to something cold: hold a part that can slide with {"face":q,"dofs":[..]}.
                   Strength and stiffness do not follow the temperature: give the values of the hot metal.
        body_loads : what pulls on every bit of the part, alone or with loads:
                   {"gravity_g":[0,0,-1]} is its own weight with Z up; [0,0,-5] is 5 g, and a part
                   that is accelerated upwards at 4 g and weighs down too also feels [0,0,-5].
                   {"rotation":{"axis":[0,0,1],"at":[0,0,0],"rpm":3000}} is a wheel or rotor.
                   Add "masses":[{"face":q,"mass_g":500,"at":[x,y,z]}] for parts bolted on that are not
                   in the model: they pull at their own centre of gravity. Every material needs its
                   density. body_load in the reply has the mass and the force: check them.
        material : a name ("steel","aluminum","titanium","stainless","brass","abs","pla") or an
                   explicit dict {E_mpa, nu, density_g_cm3, yield_mpa, ...}.
                   Omitted uses the material applied to each body, and so do the bodies that
                   per_body without a default leaves out.
                   Or {per_body: {"1": name_or_dict, ...}, default: name_or_dict} for
                   heterogeneous bodies; ordinals are one-based STEP solid ordinals.
                   default is optional when every body has an explicit assignment.
                   A honeycomb core or a fibre ply is the material with E1_mpa and so on of run_fea_modal, with its
                   strength_mpa: {"13": 2.1, "23": 1.2}. summary.directional_fos is then its safety factor and directional
                   {headline, verdict, governed_by, stresses, not_checked} what decides it. min_fos leaves that body out, so read
                   both. Bond the bodies with interfaces. Not with bolts, welds, contact, temperature or plasticity.
                   Thin flat facings on both sides of a soft core are judged for wrinkling too, whatever their
                   material: directional and directional_fos are there then as well (direction "wrinkling").
        welds    : where a one-piece weldment was welded, as in run_fea_contact. The metal
                   beside each line gets the lower strength of welded metal, so min_fos
                   includes the heat-affected zone. Separate parts: use run_fea_contact.
        interfaces : optional body-pair policy object with exactly these optional keys:
                   {"bonded":[[a,b],...], "contact":[[a,b],...],
                    "default":"contact"|"bonded"|"free"}.
                   Each a/b is a positive 1-based STEP solid ordinal or a body-name string.
                   Explicit pairs override default; omitted default is "free" here.
                   Names resolve through the exported solid roster; unknown, ambiguous,
                   or multi-solid names are refused with an explicit ordinal remedy.
                   The engine validates mesh identity and refuses pairs in both lists.
                   Use bonded pairs for welded/glued or idealized press-fit joints.
                   For mixed press-fit + clearance joints, use run_fea_contact with
                   bonded and contact lists so clearance joints can open and close.
        bond_gap_mm : optional nonnegative finite bonded-search limit in mm. With
                   interfaces, this limits only bonded pairs (zero means touching);
                   when omitted, bonded pairs use the measured gap within max_gap_mm.
                   Without interfaces a positive value enables legacy all-nearby bonding.
        mesh_fineness : 0..1 (default 0.5), or a preset word
                   ("coarse"=0.25, "medium"=0.5, "fine"=0.75, "finest"=1.0).
                   Second-order (tet10) elements are used for accuracy. It is a
                   dimensionless dial, not a size: the engine turns it into an element
                   size in mm from the part's own dimensions and element budget (a
                   chassis at 0.5 can come out near 12 mm), and mesh_quality.char_len_mm
                   reports what was delivered. Pass mesh_size_mm instead when you need a
                   definite size.
                   There is no mesher or element-cap argument: the FEA tools always use
                   the graded-tet mesher, and the element/DOF ceilings come from this
                   machine's memory budget. A refusal naming CLI flags (-h, --max-elems,
                   --mesher) is rephrased in these parameters.
        mesh_size_mm : the EXACT characteristic element size in mm, e.g. 6.0 — mutually
                   exclusive with mesh_fineness (passing both is refused: they are two
                   different meshes). It maps straight to study.target_size_mm and
                   bypasses the mesh-fineness governor, so it is the release-grade
                   spelling and the ONLY way to re-solve one run_fea_convergence leg on
                   the mesh that produced its number — pass the leg's size_mm together
                   with vtu_path to write that leg's field. The direct solver is
                   admitted on a solid-calibrated memory estimate or, when that refuses,
                   on this mesh's own factorization size (thin walls need far less; a
                   solver_notes "memory: admitted on this mesh's symbolic factorization"
                   line says so). When neither fits this machine's (or container's)
                   memory budget at that size, the solve falls back to an iterative
                   solver and says so in provenance.solver and solver_notes. It is as
                   accurate ("CG(two-level)") and takes up to about twice as long. "ICCG"
                   there means that it had to take a much slower way. Large solid parts and large
                   studies with contact or bolts use it from the start, because it is quicker there. When even that
                   would not fit, the refusal names a mesh size that does. A job the
                   out-of-memory killer ends says so and names the memory limit, never
                   a bare missing result.
        min_size_mm : the element-size band FLOOR in mm — the smallest element the
                   mesher may descend to. Raise the resolution of a SMALL FEATURE
                   without restating the global size: when a run is refused with
                   "polymesh needs an element size of X mm ... below this study's
                   element-size band floor of Y mm", pass min_size_mm just under X
                   (0.5 for a 0.78 mm feature) and the mesher's feature-resolution
                   descent can reach it. It may not exceed mesh_size_mm — a floor above
                   the stated size would coarsen the mesh instead of refining it — and
                   it costs elements and memory, so pair it with a COARSE global size.
        plasticity : opt-in SMALL-STRAIN J2 (von Mises) ELASTIC-PLASTIC material, as
                   {yield_mpa, hardening_mpa, max_increments, tol}. Omitted = the
                   linear-elastic solve this tool has always done.
                     yield_mpa      initial yield (MPa); omitted uses material.yield_mpa.
                                    Safety factors are judged by it too. Not with a
                                    material per body: each yields at its own
                     hardening_mpa  rise of stress per PLASTIC strain, in MPa — NOT a ratio of
                                    E. 0 = perfectly plastic (a flat plateau, so the
                                    part has no reserve past its plastic hinge);
                                    structural steel is about 1000-2000 MPa
                     max_increments load steps over [first yield, full load], default
                                    10; a non-converging step is halved automatically
                     tol            relative residual tolerance, default 1e-3
                   WHAT IT IS FOR: a linear-elastic solve cannot redistribute. Where a
                   sharp edge or a small bearing patch takes the load, the elastic
                   answer funnels all of it through however many nodes the mesh put
                   there and reports a stress the material could never carry (the case
                   this exists for: 1446 N through 12 node pairs on a hinge saddle
                   edge, 450 MPa mean against a 276 MPa yield). With the law on, that
                   edge YIELDS, the load spreads until it fits inside the flow stress,
                   and summary.max_von_mises_mpa comes back capped at
                   yield + hardening_mpa * plasticity.max_equivalent_plastic_strain.
                   Reach for it when an elastic peak sits well above yield in a small
                   region and you need to know whether the part survives by yielding
                   locally rather than what the singular peak says.
                   Returns a top-level "plasticity" block: {enabled, yield_mpa,
                   hardening_mpa, tol, requested_increments, increments,
                   newton_iterations_total, converged, load_fraction,
                   collapse_factor, collapse_mesh_error_percent,
                   max_equivalent_plastic_strain, plastic_volume_mm3,
                   plastic_fraction, yielded_nodes, permanent_disp_mm,
                   unloads_elastically}, plus the nodal fields
                   "equivalent_plastic_strain" and "permanent_displacement" (also
                   written into any vtu_path).
                   permanent_disp_mm is the largest movement that is left once the
                   whole load is taken off; with unloads_elastically false the metal
                   yields again on the way back and it is an estimate.
                   collapse_factor is how many times all the loads the part carries
                   before it collapses, whether or not it yields yet. Report these two,
                   not min_fos: yielded metal hardly exceeds its yield strength, so
                   min_fos near 1 says nothing about how close the part is to collapse.
                   The factor needs hardening_mpa=0 and quadratic elements (else it is
                   null) and leaves out buckling. It is found a second time on finer
                   elements where the metal flows, and the lower value is reported.
                   collapse_mesh_error_percent is how much too high it can still be.
                   With a collapse_within_mesh_error warning the part carries the load by
                   less than that: do not call it safe before a smaller mesh_size_mm does.
                   REFUSALS, both of them physics and not preference: a load past the
                   part's COLLAPSE LOAD is refused naming the collapse_factor (there is
                   no equilibrium to report); and a peak plastic
                   strain over 5 % raises a "warnings" entry, because the mesh is never
                   updated and past a few percent the geometry itself has changed.
                   Not accepted by run_fea_modal / run_fea_buckling / run_fea_thermal /
                   the fatigue tools, and not combinable with an adaptive run.
        learned_advisor : opt-in Polyhedral-FEA sizing/order advice; false by default.
        advisor_max_dof : optional non-negative advisor budget; 0 leaves it unset.
        background : if True, return a job_id immediately and solve in a separate process —
                     poll get_job(job_id). Use it for fine meshes that may exceed the call
                     timeout. The job is persisted on disk, so it survives an MCP restart
                     and can be collected in a later turn; sim_cancel(job_id) kills it.
        vtu_path : optional path for a VTK XML UnstructuredGrid (.vtu, ASCII) the
                   solver writes after the solve — point data displacement (mm, 3-vector),
                   von_mises (MPa) and summary_node (the 1/0 mask that selected the
                   reported peak, see below) on the solved tet4/tet10 mesh, for ParaView
                   or an independent cross-check. A relative path is project-root
                   relative. Echoed back as the absolute "vtu_path"; a write
                   failure fails the whole run rather than reporting a partial success.
        export_system_path : optional path for a JSON dump of the RESOLVED
                   system, written immediately before the solve: {points [[x,y,z] mm],
                   elems [[node ids]], nodes_per_elem, fixed_nodes [flat node-index list,
                   each pinning all 3 DOFs], nodal_forces [[fx,fy,fz] N per node],
                   E_mpa, nu, bond_springs (k one number, or 3x3 row by row),
                   contact_springs}. For an independent
                   cross-solve (CalculiX etc.); a write failure fails the run. A relative
                   path is project-root relative.

        Returns {ok, doc_id, material, n_nodes, n_elems, mesh, summary:{...}} — the
        scalars live under "summary", NOT at the top level: summary.min_fos,
        summary.max_von_mises_mpa, summary.max_disp_mm (plus tresca/rankine/principal
        variants). min_fos = yield / max stress; > 1 holds. min_fos saturates at a
        15.0 cap, reported in "fos_note" — a capped value means "at least this", not
        "exactly this".

        summary.buckling_load_factor : at how many times this load a perfect part buckles. min_fos knows nothing of
        buckling. null means far off (100 or more) or never. With contact or
        bolts it holds for the faces that touch under this load, with plasticity for metal that does not yield: then
        the warning gives the load at which yielding and buckling together bring the part down. Not there: not found.
        With friction, buckling_load_factor_without_friction is the factor for parts that slide where they touch. The
        warning held_by_friction means that only friction keeps the part straight: judge it by that lower factor.
        Below 10 the warning near_buckling asks for run_fea_buckling, whose design_load_factor and yield_load_factor
        are what to judge the part by. At 1 or below the part buckles under this load and min_fos is null.

        summary.max_disp_large_movement_mm : only where it differs by more than 2 %, with the warning large_movement: how
        far the part moves once its own movement counts. A cover or sheet held around its edge begins to stretch when it
        sags about half its thickness; max_disp_mm is then too large, and its supports are pulled inwards by
        reactions.supports[].stretch_force_n, which force_n does not contain. Size screws and welds there for both.
        summary.max_von_mises_large_movement_mpa is its real peak stress then, lower than max_von_mises_mpa in a sheet
        that stretches and higher in a bar that is pressed while it bends. min_fos counts the higher of the two;
        min_fos_large_movement is that of the real stress alone. Near buckling it can be
        several times higher. Missing for an arm that bends far.

        summary.loose_elements appears when a scalar lies on or beside mesh elements that
        hang on the part by their corners only, where stress and movement can be false.
        The scalar keeps its value and gets "<key>_note" beside it; loose_elements.elsewhere
        has the same scalar for the rest of the part and elsewhere_at_mm its place. Quote
        both, or solve with a smaller mesh_size_mm; never sign off a marked scalar alone.
        A study whose fixtures all rest only on such elements, or a load that does, is refused.
        When one of several picked faces does, the numbers stay but every min_fos is null, with the
        face and the place in fos_note: give no safety factor and no verdict.

        summary.peak_stress_mesh_error_percent estimates how far the mesh can throw the peak stress
        off, up or down, and min_fos with it. Quote it with them. Above 10 a peak_stress_coarse
        warning asks for smaller elements; null means that the mesh is too coarse to tell, or with the
        warning clamp_beside_bolt that no mesh can: fix the part farther from the bolt. A
        margin_within_mesh_error warning means that the part passes by less than that: do not call
        it safe, solve again with smaller elements.
        summary.inner_corner has the same shape and appears when a scalar lies at a sharp inner
        corner of the CAD part. The exact stress there has no limit, so the scalar rises with
        every finer mesh (rise_per_halving_pct) and never converges. Judge the part by
        inner_corner.elsewhere, which leaves out left_out_mm around the edge, say so, and add the
        real fillet to judge the corner: do not refine there or sign off the marked scalar.

        summary.max_von_mises_mpa IS NOT THE FIELD'S PEAK. Stress beside an ideal fully
        fixed constraint follows the mesh, so every node within two element rings of a
        fixed node is skipped, and the stress AT the fixed face is read from the field
        just outside them instead (within about 5 % of beam and plate theory). The
        larger of the two is reported, and min_fos comes with it. The principal/shear
        extrema only skip the rings:
          summary.max_von_mises_reduction  "node_averaged_excluding_fixture_ring2"
                                           (.._ring2_and_weld_bead with welds), with
                                           "_plus_fixed_face" when the fixed face governs,
                                           or "node_averaged" when nothing was excluded
          summary.fixed_face_at_mm         where, when the fixed face governs
          summary.max_von_mises_masked_mpa / min_fos_masked   away from fixed faces only
          summary.max_von_mises_raw_mpa    the same reduction over ALL nodes; on coarse elements up
                                           to 17 % BELOW a peak read at a fixed face
          summary.min_fos_raw              yield / that raw peak
          summary.summary_nodes_excluded / summary_nodes_total   how many nodes it dropped
          summary.reduction_masked_keys / reduction_unmasked_keys which scalars in this
                                           object share the mask — the Tresca/Rankine
                                           pair does NOT, so max_tresca_mpa can exceed
                                           max_von_mises_mpa by the singular factor
        Judge the part by max_von_mises_mpa and min_fos. The warning "peak excluded near
        fixtures" means the part is too thin behind a fixed face to read the stress
        there: judge that spot by max_von_mises_raw_mpa and min_fos_raw, which follow the
        mesh. Or it names a spot close to the face with more stress than the reported peak: if
        the part has a hole, a notch or a dip there, that number is the one to judge. The requested .vtu carries von_mises with summary_node beside it, so two
        numbers are re-derivable from the file: mask==1 gives max_von_mises_masked_mpa,
        the whole array gives max_von_mises_raw_mpa.

        "setup_check" lists the faces, area and force each fixture and load query resolved
        to, with "warnings" computed from them; read those before quoting a result.
        "peak_note" appears when the reported peak is confined to about one element: refine
        or run_fea_convergence before quoting it.

        Release evidence rides BESIDE "summary": "mesh_quality" (aspect/jacobian extremes,
        pct_poor, node/elem counts, order, char_len_mm — the element size the mesher
        DELIVERED, which is not the size you asked for whenever the memory governor
        resized against its element budget — plus connected_components /
        unfixed_components and thin_wall_ratio — the wall thickness in element sizes,
        under 1 meaning one element spans the wall), "reactions" (applied vs reaction
        force/moment plus equilibrium_error_pct and moment_error_pct — check both before
        trusting a stress; a large moment_error_pct means a joint between bodies loses it;
        reactions.supports has force_n and moment_nmm of each held place on the part, about
        its middle at_mm: size mounting bolts with those),
        "plausibility" ({max_disp_over_bbox_diag, bbox_diag_mm, flag}) and "provenance"
        (engine_build_id, polymesh_commit, solver, mesher, timestamp_utc).
        A mesh whose components do not ALL reach a fixture is REFUSED, not solved: an
        island free to translate and rotate has no unique answer, and the equilibrium
        residual cannot see it (a mechanism carries no load, so the residual is tiny
        BECAUSE the model is broken). A movement above ten times the part's own size is
        refused (code part_not_held: no stress, with the place that moves most). Between one
        and ten times, min_fos and its variants are null with the reason in fos_note: give no
        margin, verdict or life from such a result. When plausibility.flag is "implausible" the peak
        displacement exceeded the part's own bounding-box diagonal — the small-strain
        assumption is broken, "warnings" says so at the top level, and the numbers are
        diagnostics rather than a deflection.
        Tip: query_geometry(...) first to confirm your fixture/load faces resolve.
        """
        try:
            bc_notes: list = []
            ctx = _build_static_study(
                fixtures,
                loads,
                material,
                mesh_fineness,
                learned_advisor,
                advisor_max_dof,
                doc_id,
                bc_notes,
                vtu_path=vtu_path,
                export_system_path=export_system_path,
                target_size_mm=mesh_size_mm,
                min_size_mm=min_size_mm,
                plasticity=plasticity,
                interfaces=interfaces,
                bond_gap_mm=bond_gap_mm,
                welds=welds,
                body_loads=body_loads,
                temperature=temperature,
            )
            _autosave_all_open()
            return _dumps(
                _run_solve(
                    "fea_static",
                    "core_rpc",
                    {"method": "sim_run_static", "params": {"study": ctx["study"]}},
                    _job_meta(ctx, bc_notes),
                    background=background,
                    doc_id=ctx["doc"],
                )
            )
        except _StudyRefusal as r:
            return _dumps(r.payload)
        except Exception as e:  # noqa: BLE001
            return _guard_error(e)

    @mcp.tool()
    def run_fea_adaptive(
        fixtures: Union[list, str],
        loads: Optional[Union[list, str]] = None,
        material: Optional[Union[str, dict]] = None,
        mesh_fineness: Union[float, str] = 0.5,
        max_passes: int = 3,
        eta_target: float = 0.05,
        learned_advisor: bool = False,
        advisor_max_dof: int = 0,
        doc_id: Optional[str] = None,
        vtu_path: Optional[str] = None,
        background: bool = False,
        body_loads: Optional[dict] = None,
    ) -> str:
        """Adaptive linear-static stress FEA for decision-driving peak stresses.

        It re-meshes and re-solves up to max_passes times, so it is several times slower
        than run_fea_static. Prefer it when a peak stress drives a decision, or when a
        coarse result looks mesher-sensitive. Its dimensionless relative error indicator
        is smaller when the discretization is better; it does not bound stress error.

        fixtures : list of face queries held fixed, in the run_fea_static dialect.
        loads : list of face queries plus force (N) or pressure (MPa), as for run_fea_static.
        body_loads : own weight, steady acceleration and rotation, as in run_fea_static.
        material : a registry name or explicit material property dict.
        mesh_fineness : starting fineness from 0..1 or coarse/medium/fine/finest.
        max_passes : maximum remesh-and-solve passes, from 1 through 6.
        eta_target : finite positive target for the dimensionless relative error indicator.
        learned_advisor : opt in to upstream PolyMesh mesh advice; false by default.
        advisor_max_dof : optional non-negative advisor budget; 0 leaves it unset.
        background : if True, return a job_id immediately; poll get_job(job_id). The job
                     runs in its own process and survives an MCP restart.
        vtu_path : optional .vtu path for the FINAL adapted mesh (ASCII VTK XML
                   UnstructuredGrid; point data displacement in mm, von_mises in MPa and
                   the summary_node 1/0 reduction mask). A relative path is project-root
                   relative.
        The reply carries "mesh_quality", "reactions" (with equilibrium_error_pct) and
        "provenance" beside "summary", as run_fea_static does — including the reduction
        disclosure (summary.max_von_mises_reduction / max_von_mises_raw_mpa /
        min_fos_raw): each pass's peak counts the stress at fixed faces, read from
        outside the two element rings beside them.
        """
        try:
            bc_notes: list = []
            ctx = _build_adaptive_study(
                fixtures,
                loads,
                material,
                mesh_fineness,
                max_passes,
                eta_target,
                learned_advisor,
                advisor_max_dof,
                doc_id,
                bc_notes,
                vtu_path=vtu_path,
                body_loads=body_loads,
            )
            _autosave_all_open()
            return _dumps(
                _run_solve(
                    "fea_adaptive",
                    "core_rpc",
                    {"method": "sim_run_adaptive", "params": {"study": ctx["study"]}},
                    _job_meta(ctx, bc_notes),
                    background=background,
                    doc_id=ctx["doc"],
                )
            )
        except _StudyRefusal as r:
            return _dumps(r.payload)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def run_fea_convergence(
        fixtures: Optional[Union[list, str]] = None,
        loads: Optional[Union[list, str]] = None,
        material: Optional[Union[str, dict]] = None,
        sizes_mm: Optional[Union[list, str]] = None,
        fineness: Optional[Union[list, str]] = None,
        min_size_mm: Optional[float] = None,
        mesh_order: int = 2,
        monitor: Optional[str] = None,
        tol_pct: float = _CONVERGENCE_TOL_PCT,
        doc_id: Optional[str] = None,
        vtu_dir: Optional[str] = None,
        background: bool = False,
        continue_on_fail: bool = False,
        job_ids: Optional[Union[list, str]] = None,
        monitor_point_mm: Optional[list] = None,
        monitor_hot_spot_id: Optional[str] = None,
        monitor_face_sid: Optional[str] = None,
        monitor_study: Optional[str] = None,
        body_loads: Optional[dict] = None,
    ) -> str:
        """Mesh-convergence study: ONE static setup solved at N stated discretizations.

        This is the release gate a single mesh cannot pass — a coarse mesh under-reports
        peak stress, which reads as a passing factor of safety. State the ladder BEFORE
        you solve, then report the table.
        monitor_point_mm : fixed world XYZ in mm for local von Mises monitoring.
                   Requires vtu_dir. Each field is interpolated at the same point;
                   local convergence does not establish global peak convergence.
        monitor_hot_spot_id : id from a stored study's hot_spots; resolved to its
                   original location. monitor_study optionally selects that study.
        monitor_face_sid : monitor maximum VTU nodal stress on the tessellated face.
                   Select only one point, hot spot, or face; requires vtu_dir.


        fixtures / loads / material : exactly the run_fea_static dialect. The setup is
                   resolved ONCE (one STEP export, one set of fixture/load point sets) and
                   reused by every leg, so the legs differ only in discretization.
        sizes_mm : coarse-to-fine characteristic element sizes in mm, strictly decreasing,
                   e.g. [4, 2, 1]. This is the runbook spelling (`-h` in the polymesh CLI)
                   and the RELEASE-GRADE one: each entry maps straight to
                   study.target_size_mm and bypasses the mesh-fineness governor.
        fineness : the alternative spelling — a strictly increasing list on the 0..1
                   mesh_fineness scale, e.g. [0.25, 0.5, 0.75] or ["coarse","medium","fine"].
                   A fineness ladder is SUBJECT TO the mesh-size governor
                   (core/sim/mesh_size_band), which clamps the derived size against an
                   element budget for interactivity: on a large part several rungs can
                   collapse onto one identical mesh, and identical meshes cannot converge.
                   Prefer sizes_mm for anything you intend to release.
                   Pass exactly one of sizes_mm / fineness; at least 2 entries either way.
        min_size_mm : the element-size band FLOOR in mm, shared by EVERY leg — the
                   smallest element the mesher may descend to. A leg refused with
                   "polymesh needs an element size of X mm ... below this study's
                   element-size band floor of Y mm" cannot resolve a feature the
                   ladder's own sizes put out of reach (the floor is half the leg's
                   size): pass min_size_mm just under X (0.5 for a 0.78 mm feature) and
                   every leg can reach it. It may not exceed the FINEST sizes_mm entry —
                   a floor above a stated size would coarsen that leg instead of
                   refining it — and it costs elements and memory on every leg, so keep
                   the ladder's sizes coarse.
        mesh_order : 1 (tet4) or 2 (tet10, default). Keep it constant across the ladder —
                   changing element order mid-study is a different discretization family.
        monitor : which `summary` scalar the convergence is judged on; default
                   "max_von_mises_mpa". Also accepted: max_disp_mm, min_fos,
                   max_tresca_mpa, max_rankine_mpa, max_principal_mpa, min_principal_mpa.
                   Monitor a NON-singular location's driver: a re-entrant corner peak
                   diverges by construction and will never settle (inner_corner_note then gives
                   the values for the rest of the part). Note which of these
                   the fixture-ring mask applies to (run_fea_static: masked = the
                   principal pair, and max_von_mises_mpa / min_fos, which also count the
                   stress at fixed faces; UNMASKED = max_disp_mm and the tresca/rankine
                   pair, which follow the mesh at a fixed face). Each leg's summary names
                   its own reduction.
        tol_pct : convergence tolerance in percent of the previous leg's monitored value
                   (default 5).
        background : if True, return immediately with the id of ONE background job that
                   solves the ladder; poll get_job(job_id) and its `result` is the whole
                   table. A synchronous call that overruns the transport budget switches
                   to exactly this shape by itself, so a long ladder is never lost.
        continue_on_fail : by default a failed leg STOPS the ladder and every finer leg is
                   marked skipped ({"skipped": true}) with the reason — a finer leg is
                   meaningless without the coarser one it is compared against, and its
                   mesh is the more expensive of the two. Pass True to solve the rest
                   anyway (e.g. when the coarse leg failed for a setup reason you have
                   already ruled out for the finer ones).
        job_ids : RECOVERY path — assemble the table from legs already finished (ladder
                   positions come from the jobs' own metadata, so the order you pass them
                   in does not matter). The leg ids are in the ladder job's
                   progress.leg_job_ids. fixtures/loads are NOT needed on this call; they
                   are required only when starting a new ladder.
        vtu_dir : optional directory the legs write their FIELDS into (a relative path is
                   project-root relative) — one .vtu
                   per leg, named <doc>_leg<k>_h<size>_o<order>.vtu (a fineness rung is
                   named f<fineness> instead). Each row then carries `vtu_path` and the
                   reply's `released_leg` names the finest solved leg's file, which is the
                   one a release quotes and the one sim_evidence_packet hashes: without
                   this a converged ladder has a table and no field behind it, and the
                   only recovery was a fourth solve. The write happens INSIDE the leg
                   (still strictly one leg at a time, so peak memory is unchanged), and a
                   .vtu already at a leg's path is ARCHIVED into
                   superseded_<date>_<hash>/ rather than overwritten — same rule as
                   run_fea_static's vtu_path. The engine creates the directory.

        THE LEGS ARE SEQUENTIAL and your studies should be too: the engine's memory
        governor grants each solve a fraction of the RAM AVAILABLE when it starts (not a
        fixed share of total RAM), so concurrent studies shrink each other's budget until
        the fine meshes are refused outright. Run ONE ladder at a time; each leg row
        carries the governor's own numbers in `memory_budget` when the engine reported
        them, and the reply's `resources` line states the rule.

        Returns {ok, monitor, tol_pct, converged, degenerate_ladder, size_delivery,
        final_delta_pct, n_meshes, resources, job_ids, table:[{size_mm|fineness,
        delivered_size_mm, mesh_order, n_dof,
        n_nodes, n_elems, max_von_mises_mpa, max_disp_mm, min_fos, monitored_value,
        delta_pct_vs_prev, mesh_quality, equilibrium_error_pct, plausibility,
        implausible, mesh_governor_notes, memory_budget}], discretization_uncertainty}.
        `converged` needs both |the FINEST leg's delta| and
        discretization_uncertainty.gci_pct below tol_pct. gci_pct is the estimated error
        band on the finest leg (Grid Convergence Index): quote it with the result. Two
        nearly equal sizes give a large band, so refine by at least 1.3x per leg and use
        three legs. A failed or skipped leg keeps its row and forces
        ok:false — a table missing its finest mesh would read as "converged at the
        coarse end".
        `released_leg` names the leg a release quotes — the FINEST one that actually
        solved — with its index, size/fineness, mesh_order, n_dof, monitored_value and
        (when `vtu_dir` was given) its `vtu_path`. It is not a verdict: it exists even on
        a ladder that did not converge, and `converged` is still the statement to read.
        Hand the whole reply to sim_evidence_packet, which hashes that leg's field.
        `degenerate_ladder:true` means two legs meshed the same (identical n_dof/n_elems,
        or under 5% DOF growth between consecutive legs); converged is then forced false
        and `note` carries the remedy, because a 0% delta between two copies of one mesh
        is not evidence.
        `size_mm` is the size you REQUESTED and `delivered_size_mm` is the size the mesher
        actually meshed at (engine mesh_quality.char_len_mm) — the memory governor sizes
        against an element budget, so a ladder asked for 1.6/1.2/0.9 mm can be delivered
        at 5.62/5.43/5.42 mm. `size_delivery` is that comparison per solved leg
        ({leg, requested_mm, delivered_mm, ratio}); when any ratio leaves 0.8x-1.25x of the
        request, `note` names those legs. The .vtu filenames carry the REQUESTED size, so
        `delivered_size_mm` is the only truth about what was meshed.
        A leg whose peak displacement exceeded the part's own bounding-box diagonal is
        marked `implausible:true` and listed in `implausible_legs`: it left the
        linear-elastic small-strain regime (usually a mechanism — a thin wall meshed one
        element thick), so it carries no delta, never becomes the reference for the next
        leg, and forces converged false.
        """
        try:
            tol_pct = _finite_float(tol_pct, "tol_pct")
            if tol_pct <= 0.0:
                raise ValueError("tol_pct must be > 0.")
            choices = sum(x is not None for x in (monitor_point_mm, monitor_hot_spot_id, monitor_face_sid))
            if choices > 1:
                raise ValueError("Select only one monitor_point_mm, monitor_hot_spot_id, or monitor_face_sid.")
            if monitor_study is not None and monitor_hot_spot_id is None:
                raise ValueError("monitor_study applies only to monitor_hot_spot_id.")
            if monitor_hot_spot_id is not None:
                d = _doc(doc_id)
                studies = (cb.call("sim_study_list", {"doc_id": d}) or {}).get("studies") or []
                if monitor_study is not None:
                    studies = [s for s in studies if s.get("id") == monitor_study or s.get("name") == monitor_study]
                    if len(studies) != 1:
                        raise ValueError("monitor_study must identify one stored study.")
                matches = [h for s in reversed(studies)
                           for h in ((s.get("results") or {}).get("hot_spots") or [])
                           if h.get("id") == monitor_hot_spot_id]
                if not matches:
                    raise ValueError("Hot spot id not found in the selected stored study; run static FEA first.")
                monitor_point_mm = matches[0].get("location_mm")
                if monitor_point_mm is None:
                    raise ValueError("The selected stored hot spot has no location; run static FEA again.")
            if monitor_point_mm is not None:
                if not isinstance(monitor_point_mm, (list, tuple)) or len(monitor_point_mm) != 3:
                    raise ValueError("monitor_point_mm must contain three coordinates in mm.")
                monitor_point_mm = [_finite_float(x, "monitor_point_mm") for x in monitor_point_mm]
            if choices:
                if monitor not in (None, "local_von_mises_mpa"):
                    raise ValueError("A local selector requires monitor='local_von_mises_mpa'.")
                monitor = "local_von_mises_mpa"
                if not vtu_dir and job_ids is None:
                    raise ValueError("local monitoring requires vtu_dir to write each field.")
            elif monitor is None:
                monitor = "max_von_mises_mpa"
            if monitor not in (*_MONITORABLE, "local_von_mises_mpa"):
                raise ValueError(f"unsupported convergence monitor {monitor!r}.")
            if monitor == "local_von_mises_mpa" and not choices and job_ids is None:
                raise ValueError("local_von_mises_mpa requires a point, hot spot id, or face sid.")
            vtu_dir = _norm_abs_out_path(vtu_dir, "vtu_dir")
            if job_ids is not None:
                if vtu_dir:
                    raise ValueError(
                        "vtu_dir cannot be honoured on the job_ids recovery path: the "
                        "field is written BY the solve, and those legs have already run. "
                        "A leg started with vtu_dir already carries its vtu_path on its "
                        "row; otherwise re-solve just the leg you intend to release with "
                        "run_fea_static(mesh_size_mm=<that row's size_mm>, vtu_path=...)."
                    )
                return _dumps(_convergence_from_jobs(job_ids, monitor, tol_pct))
            if fixtures is None or (loads is None and not body_loads):
                missing = [
                    n for n, v in (("fixtures", fixtures), ("loads", loads or body_loads)) if v is None
                ]
                raise ValueError(
                    f"{' and '.join(missing)} required to START a convergence ladder. "
                    "Pass the run_fea_static dialect, or pass job_ids=[...] to assemble "
                    "the table from legs that are already running."
                )
            if isinstance(mesh_order, bool) or mesh_order not in (1, 2):
                raise ValueError("mesh_order must be 1 (tet4) or 2 (tet10).")
            if mesh_order == 1 and str(monitor).startswith("min_fos"):
                raise ValueError("Linear elements (mesh_order 1) give no safety factor to "
                                 "monitor. Use mesh_order 2.")
            key, ladder = _convergence_ladder(sizes_mm, fineness)
            # The floor is shared by the whole ladder, so it is checked against the
            # FINEST stated leg: a floor above any leg's own size would coarsen that leg.
            min_size_mm = _norm_min_size_mm(
                min_size_mm,
                min(ladder) if key == "target_size_mm" else None,
                "the finest sizes_mm leg",
            )
            bc_notes: list = []
            # The base context resolves the setup; the first leg's own fineness overwrites
            # the placeholder below, so nothing is solved at an unstated discretization.
            ctx = _build_static_study(
                fixtures,
                loads,
                material,
                ladder[0] if key == "fineness" else 0.5,
                False,
                0,
                doc_id,
                bc_notes,
                min_size_mm=min_size_mm,
                body_loads=body_loads,
            )
            _autosave_all_open()
            plan: list = []
            for i, value in enumerate(ladder):
                study = {**ctx["study"], "mesh_order": mesh_order, key: value}
                step = {
                    "index": i,
                    "mesh_order": mesh_order,
                    "target_size_mm": value if key == "target_size_mm" else None,
                    "min_size_mm": min_size_mm,
                    "fineness": study["fineness"],
                    "monitor_point_mm": monitor_point_mm,
                    "monitor_hot_spot_id": monitor_hot_spot_id,
                    "monitor_face_sid": monitor_face_sid,
                    "doc_id": ctx["doc"],
                }
                # The leg's own discretization, so the study this leg persists names the
                # mesh it was solved on rather than the base context's placeholder.
                leg_ctx = {
                    **ctx,
                    "study": study,
                    "target_size_mm": step["target_size_mm"],
                }
                if vtu_dir:
                    # The setup is already validated and exported at this point, so a
                    # field left by an earlier run may now be moved aside. The WRITE
                    # itself happens inside the leg's own solve, which is still the only
                    # thing running: peak memory is unchanged by asking for a field.
                    leg_vtu = _leg_vtu_path(vtu_dir, ctx["doc"], i, step)
                    _archive_existing_vtu(leg_vtu, bc_notes)
                    study["vtu_path"] = leg_vtu
                    step["vtu_path"] = leg_vtu
                    leg_ctx["vtu_path"] = leg_vtu
                plan.append(
                    (
                        step,
                        {"method": "sim_run_static", "params": {"study": study}},
                        _job_meta(leg_ctx, bc_notes, {"convergence_step": step}),
                    )
                )
            run = _ConvergenceLadder(
                plan, ctx["doc"], monitor, tol_pct, bc_notes, bool(continue_on_fail)
            )
            if background:
                return _dumps(_convergence_handoff(run))
            out = run.pump(time.time() + _inline_budget_s())
            if out is None:
                # The ladder outran the transport budget in the middle of a leg. The REST
                # of it still has to run one leg at a time, so the same driver finishes it
                # on a background thread instead of queueing every remaining leg at once.
                return _dumps(_convergence_handoff(run))
            return _dumps(out)
        except _StudyRefusal as r:
            return _dumps(r.payload)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def run_fea_modal(
        fixtures: Union[list, str],
        material: Optional[Union[str, dict]] = None,
        n_modes: int = 6,
        mesh_fineness: Union[float, str] = 0.5,
        learned_advisor: bool = False,
        advisor_max_dof: int = 0,
        doc_id: Optional[str] = None,
        vtu_path: Optional[str] = None,
        background: bool = False,
        masses: Optional[list] = None,
        mesh_size_mm: Optional[float] = None,
        interfaces: Optional[dict] = None,
        loads: Optional[Union[list, str]] = None,
        body_loads: Optional[dict] = None,
        temperature: Optional[dict] = None,
        up_to_hz: Optional[float] = None,
        bolts: Optional[list] = None,
        mass_percent: Optional[float] = None,
        welds: Optional[list] = None,
    ) -> str:
        """Modal FEA — the natural frequencies (Hz) of the held part. Returns the first n_modes.
        all_modes_counted true: it is proven that none is missing up to the last one, equal ones included.
        effective_mass says how much of the part each mode moves when the supports shake: percent has one
        row per mode, for x, y, z and for turning about them through the center of mass, sum_percent adds
        them up. Launch and seismic loads usually need 90 % along each axis: mass_percent=90 solves as many modes
        as that takes. The rows are percent of what can move; at_supports_percent moves with the supports.
        A coarse mesh reads too high. mesh_error_percent estimates by how much for each mode (null for a
        rigid motion). Above 3 % the warning mesh_too_coarse comes: then use a smaller mesh_size_mm.

        fixtures : list of face queries held fixed (e.g. ["bottom"]). An unconstrained part has
                   rigid-body modes near 0 Hz, so fix it like it is mounted. A query is
                   query_geometry vocabulary, a face SID from describe_part ("F58db6d"), or a
                   wrapper {"face": q} / {"faces": [q1, q2]}. {"face": q, "dofs": [1, 2]} holds only
                   world y and z on that face: a bearing that lets a shaft slide along x.
                   {"face": q, "stiffness_n_mm": 5e4} is a support that gives way, as in run_fea_static. No real
                   mount is rigid: rigid fixtures give the highest frequencies the part can have. What the
                   supports let the part do without strain comes first, at 0 Hz: n_rigid_modes says how
                   many, and elastic_freqs_hz holds the first n_modes vibrations after them. A cut through a
                   symmetric part misses the modes in which its halves move unevenly: solve the whole part.
        material : omitted uses the material applied to each body. Else a name or explicit
                   dict (density drives the mode frequencies), or, for an
                   assembly or a part whose bodies differ, {"per_body": {"1": "petg",
                   "2": "6061-T6", "3": {"E_mpa":..., "nu":..., "density_g_cm3":...}},
                   "default": name}. Keys are one-based STEP solid ordinals, as in
                   run_fea_static. A material that is stiffer in some directions, such as a honeycomb core or a
                   fibre ply, is {"E1_mpa", "E2_mpa", "E3_mpa", "G12_mpa", "G23_mpa", "G13_mpa", "nu12", "nu13", "nu23",
                   "density_g_cm3", "axis1": [x,y,z], "axis3": [x,y,z]}, its axes as directions of the part. For a
                   core axis3 goes through the panel and axis1 along the ribbon: E3, G13 (ribbon) and G23 (across)
                   are in its data sheet, and for E1, E2 and G12 give 1. Draw the facings as bodies of their own.
                   Not with bolts, welds or temperature. For run_fea_frequency_response add "strength_mpa": {"13": 2.1, "23": 1.2},
                   any of 1, 2, 3 (the lower of pull and push) and 12, 23, 13 (shear). Give all that are known: the
                   safety factor counts the stress along all of them together.
        interfaces : which bodies are joined, {"bonded": [[a,b],...], "default":
                   "bonded"|"free"}; a and b are ordinals or body names. With per_body and
                   no interfaces, bodies whose faces are within 0.5 mm are bonded. The reply's
                   interfaces.bonded lists the pairs found: check none is missing. A body
                   joined to nothing held is refused. Bonded faces are joined all over, which reads
                   too high for a bolted joint: there leave the pair out and give the bolts.
        bolts    : the bolts between the parts, as in run_fea_contact ({"face": <hole wall>, "grade":
                   "8.8"} finds the rest). They are tightened first, and then the parts swing with the
                   faces joined only where they stay pressed together, mostly a ring around each bolt.
                   joint.pressed_area_mm2 of joint.touching_area_mm2 says how much that is. It holds for
                   small vibrations, in which nothing slips or opens. bolts.verdict is that before any shaking.
                   Real faces also touch outside that ring. joint.joined_hz gives each mode with the faces joined all
                   over: the real joint lies between freqs_hz and that, as in the one measured pair of beams. The warning
                   joint_matters names the modes with more than 3 % between them. Give both numbers for those.
                   Without fixtures the bolted parts float. Not with temperature.
        welds    : the welds between the parts, as in run_fea_contact ({"face": <face that ends at the joint>, "leg_mm": 5}).
                   The parts are then joined only along them and pass through each other elsewhere, so weld or bond every
                   part that has to stay on. The warning weld_hinge names modes that turn about a weld on one side.
        masses   : what the part carries (a camera, motor or battery), so you do not have to
                   fuse a stand-in body into it: [{"face": q, "mass_g": 72, "at": [x,y,z],
                   "size_mm": [40,30,60]}]. Each is tied to the mean motion of its face, which stays
                   free to deform. `at` is its center of mass in mm (default: the face centroid);
                   "faces":[q1,q2] holds ONE mass on several faces. size_mm, its outer size along
                   x, y and z, makes it resist turning like an even box. Without it a unit is a point,
                   and modes that rock or twist it read too high.
        loads    : the steady load the part vibrates under, as in run_fea_static. Tension raises
                   the frequencies and compression lowers them, to zero where the part buckles, so
                   give every load that presses on a slender or thin part. The stress of tightened
                   bolts or of welding does not change the stiffness here.
        temperature : heat, as in run_fea_static. A part that cannot expand is pressed and vibrates slower,
                   down to zero where it buckles. The material keeps the stiffness you give.
        body_loads : {"gravity_g":[0,0,-1]}, its own weight or a steady acceleration, likewise.
                   Attached masses then pull too. {"rotation":{"axis":[0,0,1],"at":[0,0,0],"rpm":3000}} gives
                   the frequencies of the part while it turns at a steady speed, below its first critical
                   speed. They are those that the turning part feels: a force that stands still outside
                   shakes it at the speed in Hz and at multiples of that. Fixtures and loads turn with it.
                   Weight across the axis is refused.
        up_to_hz : every mode below this frequency and the next one, as many as there are (at most 200, fewer of
                   a large model; the warning modes_not_reached says so), and at least n_modes. modes_below is
                   their number, counted without solving for them. For "what lies below 2000 Hz?" use this.
        mass_percent : as many modes as it takes until they together move this much of the part along each of x, y
                   and z, and at least n_modes. It needs fixtures and has the same limit on the number of modes; the
                   warning mass_not_reached then says how far they got. Not with a rotation.
        mesh_fineness : 0..1, or a preset word ("coarse"/"medium"/"fine"/"finest").
        mesh_size_mm : the exact element size in mm instead of mesh_fineness (not both).
        learned_advisor : opt-in Polyhedral-FEA mesh advice. It does not promote the
                          static-trained model as a modal optimizer.
        advisor_max_dof : optional non-negative advisor budget; 0 leaves it unset.
        background : if True, return a job_id and solve in a separate process — poll
                     get_job(job_id). The job survives an MCP restart.
        vtu_path : optional .vtu path (a relative path is project-root relative); the
                   modal write carries the mode shapes as
                   point data. A modal reply has "mesh_quality" and "provenance" but no
                   "reactions". steady_load says which force was counted and how far it moves the part.
        """
        try:
            n_modes = _positive_int(n_modes, "n_modes")
            if up_to_hz is not None and not _finite_float(up_to_hz, "up_to_hz") > 0.0:
                raise ValueError("up_to_hz must be a frequency above 0 Hz.")
            if mass_percent is not None and not 0.0 < _finite_float(mass_percent, "mass_percent") < 100.0:
                raise ValueError("mass_percent must be above 0 and below 100.")
            bc_notes: list = []
            ctx = _build_modal_study(
                fixtures,
                material,
                mesh_fineness,
                learned_advisor,
                advisor_max_dof,
                doc_id,
                bc_notes,
                vtu_path=vtu_path,
                masses=masses,
                mesh_size_mm=mesh_size_mm,
                interfaces=interfaces,
                loads=loads,
                body_loads=body_loads,
                temperature=temperature,
                bolts=bolts,
                welds=welds,
            )
            ctx["n_modes"] = n_modes
            if up_to_hz is not None:
                ctx["study"]["up_to_hz"] = ctx["up_to_hz"] = float(up_to_hz)
            if mass_percent is not None:
                ctx["study"]["mass_percent"] = ctx["mass_percent"] = float(mass_percent)
            _autosave_all_open()
            return _dumps(
                _run_solve(
                    "fea_modal",
                    "modal_rpc",
                    {
                        "study": ctx["study"],
                        "solve_n": _modal_solve_n(n_modes, ctx["free_free"]),
                    },
                    _job_meta(ctx, bc_notes),
                    background=background,
                    doc_id=ctx["doc"],
                )
            )
        except _StudyRefusal as r:
            return _dumps(r.payload)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    # ------------------------------------------------ asynchronous solves (sim_* job family)
    # The synchronous tools above start the SAME durable jobs; these four are the explicit
    # non-blocking contract: start -> poll -> collect, with a cancel that really kills the
    # solver, and results that are never presented as converged unless they are.

    @mcp.tool()
    def sim_run(
        analysis: str = "fea_static",
        fixtures: Optional[Union[list, str]] = None,
        loads: Optional[Union[list, str]] = None,
        material: Optional[Union[str, dict]] = None,
        mesh_fineness: Union[float, str] = 0.5,
        learned_advisor: bool = False,
        advisor_max_dof: int = 0,
        n_modes: int = 6,
        doc_id: Optional[str] = None,
        study: Optional[str] = None,
        label: Optional[str] = None,
        body_loads: Optional[dict] = None,
        masses: Optional[list] = None,
        temperature: Optional[dict] = None,
    ) -> str:
        """Start an FEA solve in a SEPARATE PROCESS and return a job_id immediately.

        Use this instead of run_fea_static/run_fea_modal when you do not want to sit inside
        the solve: the call returns in milliseconds, you keep working, and you collect the
        answer later — including in a LATER TURN, because the job registry is persisted on
        disk (a job outlives the process that started it).

        analysis : "fea_static" (fixtures + loads) or "fea_modal" (fixtures; [] = free-free).
                   `study=` is accepted as the same argument.
        Every other argument means exactly what it means on run_fea_static / run_fea_modal,
        and the study is built by the SAME setup code, so the answer is identical to the
        synchronous one.
        body_loads : own weight, acceleration, rotation and attached masses, for "fea_static". For
                   "fea_modal" gravity_g and rotation, as in run_fea_modal.
        masses : attached masses, for "fea_modal".
        temperature : heat, as in run_fea_static, for both.
        learned_advisor : default-off Polyhedral-FEA sizing/order advice.
        advisor_max_dof : optional non-negative advisor budget; 0 leaves it unset.

        Then: sim_status(job_id) -> queued|running|done|failed|cancelled (+ progress, elapsed)
              sim_results(job_id) -> the full result once done (partial=True while running)
              sim_cancel(job_id)  -> kills the solver process and PROVES it is gone
        """
        try:
            kind = str(study or analysis or "").strip().lower().replace("-", "_")
            if kind in ("static", "stress"):
                kind = "fea_static"
            elif kind in ("modal", "frequency", "frequencies"):
                kind = "fea_modal"
            if kind not in _ASYNC_ANALYSES:
                return _dumps(
                    {
                        "ok": False,
                        "error": f"sim_run(analysis={analysis!r}) is not an analysis sim_run "
                        f"can express. Supported: {list(_ASYNC_ANALYSES)}. Every "
                        "other solver starts the same kind of durable job through "
                        "its own tool with background=True (run_cfd_flow, "
                        "run_fea_frequency_response, run_fea_fatigue) or always "
                        "(run_cfd_accurate); sim_status/sim_results/sim_cancel "
                        "accept those job ids too.",
                    }
                )
            if fixtures is None:
                raise ValueError(
                    "sim_run needs fixtures=[...] — the face queries held fixed, e.g. "
                    '["bottom"]. For an unconstrained modal solve pass fixtures=[].'
                )
            if masses and kind == "fea_static":
                raise ValueError('In fea_static attached masses go in body_loads, next to what pulls on them: '
                                 f'{_BODY_LOADS_SHAPE}.')
            notes: list = []
            if kind == "fea_static":
                ctx = _build_static_study(
                    fixtures,
                    loads,
                    material,
                    mesh_fineness,
                    learned_advisor,
                    advisor_max_dof,
                    doc_id,
                    notes,
                    body_loads=body_loads,
                    temperature=temperature,
                )
                stage = "core_rpc"
                payload = {
                    "method": "sim_run_static",
                    "params": {"study": ctx["study"]},
                }
            else:
                n_modes = _positive_int(n_modes, "n_modes")
                ctx = _build_modal_study(
                    fixtures,
                    material,
                    mesh_fineness,
                    learned_advisor,
                    advisor_max_dof,
                    doc_id,
                    notes,
                    masses=masses,
                    loads=loads,
                    body_loads=body_loads,
                    temperature=temperature,
                )
                ctx["n_modes"] = n_modes
                stage = "modal_rpc"
                payload = {
                    "study": ctx["study"],
                    "solve_n": _modal_solve_n(n_modes, ctx["free_free"]),
                }
            _autosave_all_open()
            meta = _job_meta(ctx, notes, {"label": label} if label else None)
            job = simjobs.start(kind, stage, payload, meta)
            return _dumps(
                {
                    "ok": True,
                    "job_id": job["job_id"],
                    "state": "running",
                    "analysis": kind,
                    "doc_id": ctx["doc"],
                    "pid": job["pid"],
                    "note": "solving in a separate process — this call did NOT wait. "
                    f"Poll sim_status('{job['job_id']}'), then "
                    f"sim_results('{job['job_id']}'). The job is persisted, so "
                    "it can be collected in a later turn.",
                    "next_actions": [f"sim_status('{job['job_id']}')"],
                }
            )
        except _StudyRefusal as r:
            return _dumps(r.payload)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def sim_status(job_id: str) -> str:
        """State of a sim job: queued|running|done|failed|cancelled, elapsed, progress.

        The state is reconciled against the OPERATING SYSTEM, not just a stored flag: a
        worker that died without writing a result is reported as `failed` with its last
        output, never as `running` and never as `done`.
        progress.probe preserves native live fill counters; last_advance_s is time
        since counters/phase advanced, independent of 30-second heartbeats.
        The mesher runs several fills per job (size probes, recovery retries, one per
        separate solid), and each restarts its sub-phase passes and element count:
        progress.fill {index, completed, completed_elements} and progress.summary say
        which fill (and, for multi-solid studies, progress.body {index, total} which
        solid) the counters describe. A probe sub_phase "complete" ends ONE fill; the
        job is finished only when state leaves running.
        stalled means running with >120 seconds without advancement AND without
        solver CPU use (last_cpu_active_s); a long native phase that is computing
        shows stall_note instead. stalled is always false once the job is terminal.
        Cancel for lack of progress only when stalled is true, not for healthy long
        probes.
        A failed/cancelled run of a kind that retains them (topology) is persisted to
        its study once and returned as `detail` under `code` solve_failed|solve_cancelled.
        In-process driver jobs (job-* ids from run_fea_convergence and
        motion_fea_handoff_sweep) resolve too, marked durable:false.
        """
        try:
            thread = _thread_job(job_id)
            if thread is not None:
                return _dumps(_thread_job_status(thread))
            if str(job_id).startswith(_THREAD_JOB_PREFIX):
                return _dumps(_unknown_thread_job(job_id))
            st = simjobs.status(job_id)
            if st.get("state") == "unknown":
                return _dumps(st)
            state = st["state"]
            # Collect a failed/cancelled job of a kind that keeps one (topology) BEFORE the
            # meta goes: its terminal hook reads the run's setup from it.
            terminal = collect_durable_terminal(job_id, st)
            st.pop(
                "meta", None
            )  # the resolved study setup is bulky and not useful here
            if terminal is not None:
                st["code"] = f"solve_{state}"
                st["detail"] = terminal
            if state == "done":
                st["next_actions"] = [f"sim_results('{job_id}')"]
            elif state == "running":
                st["next_actions"] = [
                    f"sim_status('{job_id}')",
                    f"sim_results('{job_id}', partial=True)",
                ]
                if st.get("progress", {}).get("stalled"):
                    st["next_actions"].append(f"sim_cancel('{job_id}')")
                st["note"] = (
                    "still solving — nothing has converged yet; sim_results with "
                    "partial=True returns the last snapshot, clearly marked partial. "
                    "Cancel for lack of progress only when progress.stalled is true, "
                    "not for a healthy long probe."
                )
            return _dumps(_fill_guard_advice(st))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def sim_cancel(job_id: str) -> str:
        """Stop a background job: a simulation's solver process, or a document edit.

        A sim_run job's solver is terminated (SIGTERM, then SIGKILL) and proven dead.
        A document edit job (add_features) that hangs in the kernel is given up: wait_job
        then returns the refused edit and the document is as it was before. Other parts and
        sessions are not touched, so use this before restart_engine.

        The reply carries the evidence — `pid`, the `signals` sent, `pid_alive_after` and
        `group_alive_after` — and only reports state "cancelled" when the process (and its
        whole process group, which catches solver subprocesses) is actually gone. If the
        process survives, this returns ok:false and says the solver is STILL RUNNING rather
        than flipping a flag and letting you believe the CPU was freed.
        For lack of progress, cancel only when progress.stalled is true (>120s
        without counter/phase advancement and without solver CPU use), not merely
        because a probe is long.
        """
        try:
            thread = _thread_job(job_id)
            if thread is not None:
                return _dumps(_thread_job_cancel(thread))
            if str(job_id).startswith(_THREAD_JOB_PREFIX):
                return _dumps(_unknown_thread_job(job_id))
            return _dumps(simjobs.cancel(job_id))
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def sim_results(job_id: str, partial: bool = False) -> str:
        """Collect a simulation job's results — from ANY tool that returned a job_id.

        partial=False (default): the full converged result, in exactly the shape the
        synchronous tool returns. On a job that has NOT finished this REFUSES — it will not
        hand back half a solution dressed as an answer. A failed/cancelled run of a kind
        that retains them (topology) returns its persisted ok:false, converged:false
        envelope with the solver's own evidence. `converged` is the solve's own verdict:
        a finished topology run that hit its iteration limit is ok:true, converged:false.

        partial=True: the last progress or solver-intermediate snapshot, always tagged
        `partial: true, converged: false`. A phase-only record can have no percentage or
        field values: it describes work in flight, not a partial solution. If the stage
        published nothing, this says so instead of inventing a snapshot.
        progress carries live probe counters, last_advance_s and stalled, recomputed
        at polling time even if the worker is silent. Cancel for lack of progress
        only when stalled is true, not for a healthy long probe.

        The collect stage runs exactly ONCE per job however many times it is polled and from
        however many processes, so a solved study is written into the document once.

        In-process driver jobs (job-* ids, e.g. a background run_fea_convergence ladder or
        motion_fea_handoff_sweep) follow the same contract: done -> the result get_job
        reports (the whole convergence table), running -> refused, partial=True -> their
        progress record (legs_done / leg_job_ids / current_job_id).
        """
        try:
            thread = _thread_job(job_id)
            if thread is not None:
                return _dumps(_thread_job_results(thread, partial))
            if str(job_id).startswith(_THREAD_JOB_PREFIX):
                return _dumps(_unknown_thread_job(job_id))
            st = simjobs.status(job_id)
            state = st.get("state")
            if state == "unknown":
                return _dumps(st)
            if partial:
                progress = st.get("progress")
                snap = {"partial": True, **progress} if progress else None
                base = {
                    "job_id": job_id,
                    "state": state,
                    "partial": True,
                    "converged": False,
                    "elapsed_s": st.get("elapsed_s"),
                }
                terminal = collect_durable_terminal(job_id, st)
                if terminal is not None:
                    # The run's terminal outcome is now persisted; its retained (last
                    # iterate) numbers stay out of a partial reply.
                    base["terminal"] = {k: v for k, v in terminal.items() if k != "result"}
                if progress:
                    base["progress"] = progress
                if not snap:
                    base.update(
                        ok=False,
                        error=(
                            f"no partial results exist for {job_id}: the {st.get('kind')} solve "
                            "published no intermediate state (a direct FEA solve has no "
                            "converging iterations to report). This is NOT an empty result — "
                            "nothing has been computed to report yet."
                        ),
                    )
                    return _dumps(base)
                base.update(
                    ok=True,
                    snapshot=snap,
                    warning=(
                        "PARTIAL SNAPSHOT — this is the solver's last intermediate state, NOT a "
                        "converged solution. Do not quote these numbers as results."
                    ),
                )
                if state == "done":
                    base["note"] = (
                        "the job has since FINISHED — call "
                        f"sim_results('{job_id}') for the converged result"
                    )
                return _dumps(base)
            if state in (simjobs.FAILED, simjobs.CANCELLED):
                terminal = collect_durable_terminal(job_id, st)
                if terminal is not None:
                    # The kind keeps its failed/cancelled runs: return that persisted
                    # envelope with its evidence, never as a converged answer.
                    out = dict(terminal)
                    out.update(ok=False, job_id=job_id, state=state, converged=False,
                               elapsed_s=st.get("elapsed_s"))
                    out.setdefault("error", st.get("error") or f"solve {state}")
                    if st.get("progress"):
                        out["progress"] = st["progress"]
                    return _dumps(_fill_guard_advice(out) if st.get("kind") in
                                  ("fea_static", "fea_contact") else out)
            if state != "done":
                out = {
                    "ok": False,
                    "job_id": job_id,
                    "state": state,
                    "elapsed_s": st.get("elapsed_s"),
                    "error": f"job {job_id} is {state} — there are no converged results to "
                    "return. Refusing to answer with a partial or absent solution.",
                }
                if st.get("progress"):
                    out["progress"] = st["progress"]
                if state in ("running", "queued"):
                    out["hint"] = (
                        f"poll sim_status('{job_id}'), or "
                        f"sim_results('{job_id}', partial=True) for the last "
                        "snapshot (clearly marked partial)"
                    )
                elif st.get("error"):
                    out["solver_error"] = st["error"]
                if state == "failed":
                    out.update(_refusal_evidence(job_id))
                    refusal = simjobs.refusal_result(job_id) or {}
                    if refusal.get("error"):
                        out["solver_error"] = refusal["error"]
                    out["error"] = _failed_solve_error(out.get("solver_error"))
                return _dumps(_fill_guard_advice(out) if st.get("kind") in
                              ("fea_static", "fea_contact") else out)
            out = dict(collect_durable(job_id, st))
            # A collector that reports its own convergence (topology: ok yet iteration-
            # limited) keeps it; other kinds converge exactly when they collected ok.
            out.setdefault("converged", bool(out.get("ok")))
            out.update(
                job_id=job_id,
                state="done",
                elapsed_s=st.get("elapsed_s"),
            )
            if st.get("progress"):
                out["progress"] = st["progress"]
            return _dumps(out)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def sim_jobs(limit: int = 20) -> str:
        """List recent sim jobs (newest first) with their reconciled state and elapsed
        time. `jobs` are the durable sim-* registry rows; they persist across agent turns,
        so this also shows solves an earlier turn started. `process_jobs` are this server
        process's in-process simulation drivers (job-* ids: convergence ladders, motion
        sweeps) — they do not survive a server restart, but a ladder's legs do (in `jobs`)."""
        try:
            limit = _positive_int(limit, "limit")
            rows = []
            for j in simjobs.list_jobs(limit):
                meta = j.pop("meta", None) or {}
                j["doc_id"] = meta.get("doc")
                if meta.get("label"):
                    j["label"] = meta["label"]
                rows.append(j)
            with _cad_jobs._JOB_LOCK:
                thread_ids = [
                    jid
                    for jid, job in _cad_jobs._JOBS.items()
                    if job.get("kind") in _THREAD_SIM_KINDS
                ]
            process_jobs = []
            for jid in reversed(thread_ids):  # insertion order is start order
                job = _thread_job(jid)
                if job is not None:
                    job.pop("result")
                    if job.get("error") is None:
                        job.pop("error")
                    process_jobs.append(job)
                if len(process_jobs) >= limit:
                    break
            return _dumps(
                {
                    "ok": True,
                    "jobs": rows,
                    "count": len(rows),
                    "process_jobs": process_jobs,
                    "registry": str(simjobs.jobs_dir()),
                }
            )
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def run_fea_frequency_response(
        fixtures: Union[list, str],
        excitation_dir: Optional[Union[list, str]] = None,
        sweep_hz: Optional[Union[list, str]] = None,
        zeta: float = 0.02,
        base_accel_g: float = 1.0,
        psd_breakpoints: Optional[Union[list, dict, str]] = None,
        vibration_spec: Optional[Union[dict, str]] = None,
        n_modes: Optional[int] = None,
        material: Optional[Union[str, dict]] = None,
        mesh_fineness: Union[float, str] = 0.5,
        doc_id: Optional[str] = None,
        background: bool = False,
        loads: Optional[Union[list, str]] = None,
        body_loads: Optional[dict] = None,
        masses: Optional[list] = None,
        temperature: Optional[dict] = None,
        sine_levels: Optional[Union[list, str]] = None,
        shock_levels: Optional[Union[list, str]] = None,
        shock_q: float = 10.0,
        duration_s: Optional[float] = None,
        sweep_oct_min: Optional[float] = None,
        sweeps: Optional[float] = None,
        bolts: Optional[list] = None,
        interfaces: Optional[dict] = None,
        damping_levels: Optional[Union[list, str]] = None,
        welds: Optional[list] = None,
        life_used: float = 0.0,
        response_at: Optional[list] = None,
        mesh_size_mm: Optional[float] = None,
        force: Optional[Union[list, str]] = None,
    ) -> str:
        """Harmonic + random (PSD) vibration response of the held part vs a base excitation, with stress.

        Extends run_fea_modal into a frequency-response solve by modal superposition:
        the base motion and every mode are added with their phases, at each frequency of a sine
        and over the whole spectrum of a random input.

        fixtures       : face queries held fixed (base/support) — same syntax as run_fea_modal.
        excitation_dir : the direction the supports shake in, [dx,dy,dz]; default [0,0,1] (Z-up axis).
                         "xyz", or a list of two or three directions, shakes the part along each, one
                         after the other, as a vibration test does. That takes one solve. Then
                         shaking.axes has the results of each axis, shaking.sine, random and shock are
                         those of the hardest one (`direction`), shaking.life adds up all of them, and
                         every limit of vibration_spec must hold along each axis.
        force          : a force that swings on the part instead of its supports, as from a motor, an
                         unbalanced wheel or a shaker: a list as `loads`, each with its highest value,
                         all in step. The supports then rest, and excitation_dir, base_accel_g and
                         shock_levels do not go with it. sine_levels are then shares of that force,
                         [[f_hz, share], ...], and psd_breakpoints [[f_hz, share^2 per Hz], ...]. An
                         unbalance grows with the square of the speed: give the force at the highest
                         speed and sine_levels [[f/10, 0.01], [f, 1]]. Its force turns, so run it once
                         along each of the two directions across the shaft; together they do at most the sum. With
                         fixtures=[] the part hangs free, as in a test on soft cords.
        mesh_size_mm   : the exact element size in mm instead of mesh_fineness (not both).
        response_at    : [[x,y,z], ...] in mm, up to 12: what accelerometers there would show, to compare
                         with a test or to give what is mounted there its own levels. harmonic.at[] then
                         has peak_accel_g, peak_freq_hz, xyz_g and accel_g (one number for each frequency
                         of harmonic.sweep_hz), and random.at[] has grms and xyz_grms. The weight of the
                         accelerometers matters on a light part: add it as masses.
        sweep_hz       : [low, high] = a band, swept at 200 log-spaced points (default
                         10–2000 Hz). A longer list is used as given and one value is a
                         dwell. Every solved mode inside the band is added, so its peak is
                         never stepped over.
        n_modes        : leave it out: then every mode up to 1.5 times the highest frequency of the
                         sine and the random input is found, or up to where a shock is strongest.
                         "band_warning" says when the input reaches past the highest solved mode,
                         and a limit in vibration_spec cannot pass then.
        zeta           : modal damping ratio (default 0.02 = 2% — an assumption, echoed back).
        damping_levels : [[f_hz, ratio], ...] instead, when the damping was measured at several
                         frequencies: each mode takes the ratio at its own frequency, straight on
                         log-log paper, the nearest one beyond the ends.
        base_accel_g   : harmonic base input amplitude in g (default 1.0 = unit sweep).
        sine_levels    : [[f_hz, g], ...] instead, when the level of the sine changes with the
                         frequency, as in launcher user guides. Straight on log-log paper, no input
                         outside; give a frequency twice for a step.
        sweep_oct_min, sweeps : how fast the sine sweeps, in octaves a minute (2 and 4 are usual), and how
                         often, each way counted (default 1). Then shaking.sine has life_sweeps, how many
                         sweeps it takes to crack the part, and life_factor, that over sweeps.
        psd_breakpoints: [[f_hz, psd_g2_per_hz], ...] random-vibration input (log-log
                         interpolated, nothing outside). For a part going to space whose launcher's
                         levels are not known: "gevs_qualification" (NASA GSFC-STD-7000, 14.1 g RMS
                         from 20 to 2000 Hz), "gevs_acceptance" or "gevs_workmanship"; for a unit
                         above 22.7 kg {"profile": "gevs_qualification", "mass_kg": 40}, which
                         lowers them. mass_kg is that of the whole unit on the shaker. OMITTED → the
                         random field returns {ok:false, reason:"no_psd_provided"} — no default
                         profile is assumed. Each axis needs a run of its own.
        shock_levels   : [[f_hz, g], ...], the shock response spectrum of a separation, a pyro or
                         another shock (absolute acceleration, log-log, its end levels beyond it).
                         shock_q is the Q it was made with, nearly always 10: use zeta 0.05 with it.
        duration_s     : how long the random vibration lasts along this axis, all tests and the
                         launch together, 120 for the two minutes of a NASA qualification. Then
                         shaking.random has life_factor, life_s over that time.
        life_used      : share of the part's life that its other tests use, 0.1 for a tenth: the sum of
                         shaking.life.used of the runs along the other axes.
        vibration_spec : any of {"max_peak_accel_g": g, "max_grms": g, "min_safety_factor": x,
                         "min_endurance_factor": x, "min_life_factor": x} → pass/fail `verdict`
                         (the DAG verify-node end condition). Omitted → verdict is null.
        loads, body_loads : what stays on the part while it shakes, as in run_fea_modal: forces and
                         pressures, {"gravity_g":[0,0,-1]} for its own weight. Their stress counts in
                         the safety factors. Leave them out only when they are small. No rotation.
        temperature    : heat, as in run_fea_modal. Its stress counts too.
        masses         : what the part carries, as in run_fea_modal. They swing with it.
        bolts, welds, interfaces : how the parts are held together, as in run_fea_modal. The parts move as
                         they do while the bolts keep them pressed and nothing slips, and
                         shaking.*.bolts says whether that lasts.

        Returns {ok, freqs_hz, shaking, harmonic:{sweep_hz, accel_g, peak_accel_g, peak_freq_hz,
        per_mode, citation, limitations}, random:{per_mode, total_grms, input_grms, ...} | degraded,
        verdict, damping_assumption}. `shaking` says whether the part survives: shaking.sine at
        base_accel_g and, with a PSD, shaking.random at three times its root mean square, and with
        shock_levels shaking.shock, where every mode peaks at the same moment, so it is never too low
        (likely_von_mises_mpa is the usual estimate, max_accel_g bounds the acceleration), each
        with max_von_mises_mpa, max_disp_mm (relative to the supports), min_fos (against yield)
        and endurance_fos (against endless life of a machined surface; below 1 it cracks in
        time). shaking.random.life_s says after how many seconds it cracks, 1e9 for never, and
        shaking.sine.life_s the same for a sine that stays at its worst frequency. It is
        cautious: peaks below the endurance limit count too, also where endurance_fos is above 1. It needs
        ultimate_mpa and endurance_mpa. A quarter more stress makes a life three to five times
        shorter, so ask for a life_factor of 4 (NASA) or more. shaking.life adds up what the sweeps, the random
        vibration and life_used take of the life of the part, its welds and its bolts: life_factor of all together,
        `used` of this run, used_by, of (the part, a weld or a bolt). min_life_factor judges it. Give the `used` of
        tests in other studies as life_used. max_von_mises_raw_mpa and the factors ending in _raw also count the elements beside
        a held face: use them where a "peak excluded near fixtures" warning says so. With a steady
        load the stress is of both together, peak_parts_mpa says how much each does at the peak, and
        steady tension lowers the endurance limit (Goodman). max_disp_mm is of the shaking alone.
        With bolts the stress of their preload is in it like a steady load, except what is pressed
        together between head and nut (run_fea_contact judges that). Without bolts, preload is missing. With bolts each
        kind of shaking has its own bolts {verdict, headline, bolts, clamped_faces} at its worst moment:
        the pull in each bolt with preload (used_with_bending: pull and bending; proof_used: pull alone), endurance_fos and life_s or life_sweeps of its thread, clamp_kept and
        slip_safety_factor. On "fail" the joint slips or opens, and the frequencies and stresses, which
        take it as tight, no longer hold: raise the preload or add bolts. The top-level bolts is before
        any shaking. With welds each kind has welds {verdict, headline, welds}: used is the share of its allowed
        strength that a weld needs, base_stress_mpa that of the metal at its edge, and crack says where it cracks
        and after how many cycles or seconds. Welds crack long before plain metal, so min_fos and life_s do not
        cover them. With a honeycomb core or a ply (run_fea_modal, material) each kind has directional {fos, governed_by, headline,
        verdict, all_judged, fos_raw, stresses}: the highest stress along each of its own directions against its strength_mpa, all together (direction "all"), and in thin facings on a soft core the compression against that at which they may wrinkle (direction "wrinkling"). min_fos and life_s
        leave that body out, and its life is not known. A fos_raw far below fos is a peak beside a held face: hold the facings
        there too, or judge the support by it. Each kind also has supports, the loads for mounting bolts and the interface: for
        every held place (each hole of a fixture is its own) force_n and moment_nmm, the largest of each
        component, steady load included, about its middle at_mm, and max_force_n of the whole force.
        Hold every bolt hole by itself to get the load of every bolt. Damping sets the size of
        every resonance, so state where zeta comes from.
        """
        try:
            every_mode = n_modes is None
            n_modes = 6 if every_mode else _positive_int(n_modes, "n_modes")
            zeta = _finite_float(zeta, "zeta")
            if not 0.0 < zeta < 1.0:
                raise ValueError(
                    f"zeta must be a damping ratio in (0,1), got {zeta!r}."
                )
            if damping_levels is not None:
                from services.sim.vibration import checked_damping  # noqa: PLC0415
                damping_levels = checked_damping(
                    require_list(damping_levels, "damping_levels", "a list of [f_hz, ratio] pairs"))
            base_accel_g = _finite_float(base_accel_g, "base_accel_g")
            if base_accel_g <= 0.0:
                raise ValueError(
                    "base_accel_g must be > 0; a zero base excitation produces "
                    "an identically zero response, not an analysis."
                )
            fixtures = require_list(
                fixtures, "fixtures", 'face queries held fixed, e.g. ["bottom"]'
            )
            bc_notes: list = []
            if force is not None:
                clash = [name for name, given in (("excitation_dir", excitation_dir is not None), ("base_accel_g", base_accel_g != 1.0),
                                                  ("shock_levels", shock_levels is not None)) if given]
                if clash:
                    raise ValueError(f"force swings on the part while its supports rest, so {' and '.join(clash)} cannot come with it. "
                                     "The size of the force is in force itself, or in sine_levels as a share of it.")
                force = _norm_bc_list(require_list(
                    force, "force", 'a list of {face query + force}, e.g. [{"face":"top","force":[0,0,5]}]'), "force", notes=bc_notes)
                if not force:
                    raise ValueError("force needs at least one entry, e.g. [{\"face\":\"top\",\"force\":[0,0,5]}].")
            if not fixtures and not force:
                raise ValueError(
                    "frequency response needs at least one fixed support face; base excitation "
                    "of a free-free body is undefined. Use run_fea_modal(fixtures=[]) only "
                    "when free-free natural frequencies are the intended result."
                )
            ex_dir = _shake_directions(excitation_dir)
            if response_at is not None:
                response_at = [_vec3_mm(p, "response_at") for p in require_list(
                    response_at, "response_at", "a list of points [x, y, z] in mm")]
            if sweep_hz is not None:
                sweep_hz = require_list(
                    sweep_hz,
                    "sweep_hz",
                    "a non-empty list of positive frequencies in Hz",
                )
                if not sweep_hz:
                    raise ValueError("sweep_hz must contain at least one frequency.")
                sweep = [
                    _finite_float(f, f"sweep_hz[{i}]") for i, f in enumerate(sweep_hz)
                ]
                if any(f <= 0.0 for f in sweep):
                    raise ValueError("every sweep_hz frequency must be > 0 Hz.")
                if len(sweep) == 2 and sweep[0] < sweep[1]:
                    bc_notes.append(
                        f"sweep_hz: read [{sweep[0]:g}, {sweep[1]:g}] as a BAND: 200 log-spaced "
                        "points plus every solved mode inside it. Two samples would miss the "
                        "resonances between them.")
                    sweep = sorted({sweep[0], sweep[1], *_log_sweep(*sweep)[1:-1]})
            else:
                sweep = _log_sweep(10.0, 2000.0)
            from services.sim.vibration import checked_points  # noqa: PLC0415
            psd = psd_source = None
            if psd_breakpoints is not None:
                psd_breakpoints, psd_source = _launch_levels(psd_breakpoints)
                psd = checked_points(
                    require_list(psd_breakpoints, "psd_breakpoints", "a list of [f_hz, psd_g2_per_hz] pairs"),
                    "psd_breakpoints", "g2_per_hz")
                if psd_source:
                    bc_notes.append(
                        f"psd_breakpoints: {psd_source}. General levels for when the launcher's own are not "
                        "known: use those of the launcher and the place in it once you have them.")
            if sine_levels is not None:
                sine_levels = checked_points(
                    require_list(sine_levels, "sine_levels", "a list of [f_hz, g] pairs"), "sine_levels", "g")
                if sweep_hz is None:
                    sweep = _log_sweep(sine_levels[0][0], sine_levels[-1][0])
            if shock_levels is not None:
                shock_levels = checked_points(
                    require_list(shock_levels, "shock_levels", "a list of [f_hz, g] pairs"), "shock_levels", "g")
                shock_q = _finite_float(shock_q, "shock_q")
                if shock_q < 0.5:
                    raise ValueError("shock_q must be 0.5 or more; it is nearly always 10.")
            if duration_s is not None:
                duration_s = _finite_float(duration_s, "duration_s")
                if duration_s <= 0.0 or psd is None:
                    raise ValueError("duration_s is how many seconds the random vibration of psd_breakpoints lasts.")
            life_used = _finite_float(life_used, "life_used")
            if life_used < 0.0:
                raise ValueError("life_used is the share of its life that other tests use, 0 or more.")
            if sweeps is not None and sweep_oct_min is None:
                raise ValueError("sweeps needs sweep_oct_min, how many octaves a minute the sine runs through.")
            if sweep_oct_min is not None:
                sweep_oct_min = _finite_float(sweep_oct_min, "sweep_oct_min")
                sweeps = _finite_float(1.0 if sweeps is None else sweeps, "sweeps")
                if sweep_oct_min <= 0.0 or sweeps <= 0.0 or len(set(sweep)) < 2:
                    raise ValueError("sweep_oct_min and sweeps must be above 0, with a sine that runs through a band "
                                     "of frequencies (sweep_hz or sine_levels).")
            if vibration_spec is not None:
                vibration_spec = require_mapping(
                    vibration_spec,
                    "vibration_spec",
                    'a dict like {"max_peak_accel_g": g} and/or {"min_safety_factor": x}',
                )
                allowed = ("max_peak_accel_g", "max_grms", "min_safety_factor", "min_endurance_factor", "min_life_factor")
                unknown = set(vibration_spec) - set(allowed)
                if unknown:
                    raise ValueError(
                        f"vibration_spec has unsupported keys {sorted(unknown)!r}; use "
                        + ", ".join(allowed) + "."
                    )
                if not vibration_spec:
                    raise ValueError("vibration_spec cannot be empty when supplied.")
                for key, value in vibration_spec.items():
                    limit = _finite_float(value, f"vibration_spec.{key}")
                    if limit < 0.0:
                        raise ValueError(f"vibration_spec.{key} must be >= 0.")
                    vibration_spec[key] = limit
            ctx = _build_modal_study(fixtures, material, mesh_fineness, False, 0, doc_id, bc_notes,
                                     masses=masses, loads=loads, body_loads=body_loads, mesh_size_mm=mesh_size_mm,
                                     temperature=temperature, bolts=bolts, welds=welds, interfaces=interfaces)
            study = ctx["study"]
            if every_mode:
                study["up_to_hz"] = "input"
            study["base_motion"] = {
                **({"force": _build_load_specs(ctx["doc"], force, "frequency response", bc_notes)} if force
                   else {"axes": ex_dir, "accel_g": base_accel_g} if isinstance(ex_dir[0], list)
                   else {"direction": ex_dir, "accel_g": base_accel_g}),
                "damping": zeta,
                **({"damping_levels": damping_levels} if damping_levels else {}),
                "sweep_hz": sweep,
                **({"sine_levels": sine_levels} if sine_levels else {}),
                **({"psd": psd} if psd else {}),
                **({"duration_s": duration_s} if duration_s else {}),
                **({"sweep_oct_min": sweep_oct_min, "sweeps": sweeps} if sweep_oct_min else {}),
                **({"shock_levels": shock_levels, "shock_q": shock_q} if shock_levels else {}),
                **({"life_used": life_used} if life_used else {}),
                **({"response_at": response_at} if response_at else {}),
            }
            ctx.update({
                "analysis": "fea_frequency_response",
                "n_modes": n_modes,
                "excitation_dir": None if force else ex_dir,
                **({"force": force} if force else {}),
                "sweep_hz": sweep,
                "zeta": zeta,
                "damping_levels": [list(p) for p in damping_levels] if damping_levels else None,
                "base_accel_g": None if force else base_accel_g,
                "sine_levels": [list(p) for p in sine_levels] if sine_levels else None,
                "psd_breakpoints": [list(p) for p in psd] if psd is not None else None,
                "psd_source": psd_source,
                "vibration_spec": vibration_spec,
            })
            _autosave_all_open()
            return _dumps(
                _run_solve(
                    "fea_frequency_response",
                    "core_rpc",
                    {
                        "method": "sim_run_modal",
                        "params": {"study": study, "n_modes": n_modes},
                    },
                    _job_meta(ctx, bc_notes),
                    background=background,
                    doc_id=ctx["doc"],
                )
            )
        except _StudyRefusal as r:
            return _dumps(r.payload)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def run_cfd_flow(
        velocity: float = 10.0,
        aoa: float = 0.0,
        fluid: str = "air",
        cells: int = 96,
        n_steps: int = 2000,
        doc_id: Optional[str] = None,
        background: bool = False,
    ) -> str:
        """Slow, small or viscous external flow over the current part/assembly (built-in LBM).

        PROVEN ONLY UP TO REYNOLDS NUMBER 1000 on the part's width (speed x width / viscosity):
        in air about 15 mm/s on a 1 m part, 0.3 m/s on 50 mm, 15 m/s on 1 mm; in water 15 times
        less. Above that it returns ok:false, code "outside_proven_range" and no force, because
        its measured errors there were up to 31% on blunt bodies, 20% on spheres and far worse on
        wings. Use run_cfd_accurate (OpenFOAM) for those; `next_actions` has the call, or says
        that OpenFOAM is missing. For flow INSIDE a pipe or duct use run_pipe_flow.

        CONVENTIONS (Chudware is Z-up): freestream is along +X; LIFT is the +Z (up) force; SIDE
        and SPAN are Y. +aoa pitches the nose up (rotation about Y). `cd` is on the measured
        frontal area. `width_mm` is the width the solver works with (the narrow side of the
        outline) and `reynolds_width` its Reynolds number; `reynolds` uses the longest span.

        velocity : free-stream speed (m/s).   aoa : angle of attack (degrees).
        fluid    : "air" or "water".          cells : resolution, 5 x the cells across the
                   part's width (raised by itself when the Reynolds number needs more).
        n_steps  : ignored; the run stops when the mean forces are settled.
        background : if True, return a job_id immediately and solve in a separate process, then
                     poll get_job(job_id) for live {pct, step} progress. The job survives an MCP
                     restart; sim_cancel(job_id) really kills the solver.

        ACCURACY: `drag_error_pct` is the expected drag error (at least 15%, from spheres,
        cubes, cylinders, spheroids and rods against published values); `grid_change_pct` is how much the drag moved from a
        1.5 times coarser grid and `sampling_error_pct` the 95% uncertainty of the time average.
        `lift_error_n` and `side_error_n` are this run's own error (N): `*_sampling_n` plus
        `*_grid_change_n`, the difference between the two grids, which does not show how much a
        finer grid would still change. Quote lift as value +/- lift_error_n; when lift is no larger
        than that, say that it cannot be told from zero. Not included: against published solutions
        lift was up to 15% off on the only shapes compared, two spheroids and a round-ended rod.
        Moments have only been checked for sign and symmetry.
        Surface roughness is not modelled.
        """
        try:
            velocity = _finite_float(velocity, "velocity")
            if velocity <= 0.0:
                raise ValueError(
                    "velocity must be > 0 m/s; zero freestream produces a "
                    "zero-field study with undefined coefficients."
                )
            aoa = _finite_float(aoa, "aoa")
            fluid = str(fluid).strip().lower()
            if fluid not in ("air", "water"):
                raise ValueError(
                    f"fluid must be 'air' or 'water', got {fluid!r}; refusing "
                    "to substitute air for an unknown fluid."
                )
            cells = _positive_int(cells, "cells")
            if cells < 16:
                raise ValueError(
                    "cells must be at least 16; a coarser grid cannot "
                    "resolve a useful flow field (the default 96 is recommended)."
                )
            n_steps = _positive_int(n_steps, "n_steps")
            d = _doc(doc_id)
            _require_sim_geometry(d)
            # The solve runs in a child process with its OWN engine and no document table,
            # so the geometry travels as a file: export the solid once here, and the stage
            # re-opens exactly that file (jobs._open_geometry) before the tunnel RPC.
            step = _tmp(".step")
            cb.call("doc_export_step", {"doc_id": d, "path": step})
            ctx = {
                "analysis": "cfd_flow",
                "doc": d,
                "velocity": velocity,
                "aoa": aoa,
                "fluid": fluid,
                "cells": cells,
                "n_steps": n_steps,
                "step_path": step,
            }
            _autosave_all_open()
            return _dumps(
                _run_solve(
                    "cfd_flow",
                    "core_rpc",
                    {
                        "method": "sim_run_flow",
                        "open_step": step,
                        # Live-progress side-channel: the engine writes {pct, step, n_steps} into
                        # the job's own spool as the LBM iterates, and the worker folds it into the
                        # partial snapshot get_job/sim_status report.
                        "progress_file": simjobs.PROGRESS_TOKEN,
                        "params": {
                            "velocity": velocity,
                            "aoa": aoa,
                            "fluid": fluid,
                            "cells": cells,
                            "n_steps": n_steps,
                            "progress_path": simjobs.PROGRESS_TOKEN,
                        },
                    },
                    _job_meta(ctx, []),
                    background=background,
                    doc_id=d,
                )
            )
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def run_cfd_accurate(
        velocity: float = 10.0,
        aoa: float = 0.0,
        fluid: str = "air",
        preset: str = "coarse",
        ref_area_mm2: float = 0.0,
        doc_id: Optional[str] = None,
    ) -> str:
        """Body-fitted external-aero CFD via OpenFOAM (steady RANS, k-omega SST + prism layers).

        Covers the flows run_cfd_flow (the built-in LBM) refuses.
        Solves the part in free air on two meshes, the reported one and one 1.5x coarser. cd_error
        is the total drag error: cd_mesh_error, which the two meshes imply (-1 = could not be
        estimated), plus cd_model_error, which covers the worst comparable case checked against a
        reference. Both are -1 = unchecked for a kind of shape, preset or Reynolds number that was
        not compared (the notes say so); do not present that drag as accurate. cl_error
        is the mesh error of lift alone; lift_error_n (N, -1 = unknown) adds half the lift's
        movement while it was averaged. Lift no larger than lift_error_n cannot be told from zero.
        side_error_n is always -1. Check a decision against test data, above all for long
        blunt shapes across the flow, stall and Re 5e4 to 3e6, where laminar-to-turbulent
        transition matters and is not modelled. Before solving it checks that the installed OpenFOAM reproduces an
        exact flow and refuses one that does not. It takes MINUTES. Chudware's setup installs
        OpenFOAM by itself on Windows and Linux.
        All OpenFOAM invocations are subprocesses (GPL isolation — never linked), and they run
        inside the JOB's process group, so they always run in the background: this returns a
        job_id immediately; poll get_job(job_id) (which reports live meshing/solve progress)
        for the result. The job is persisted on disk — it survives an MCP restart and can be
        collected in a later turn — and sim_cancel(job_id) terminates the mesher and solver
        for real instead of leaving them burning a core.

        CONVENTIONS match run_cfd_flow (Z-up): freestream +X, lift +Z, +aoa pitches nose up.
        velocity : m/s.   aoa : degrees.   fluid : "air" | "water".
        preset   : "coarse" (fastest) | "medium" | "fine" | "xfine" (slowest); each has 1.5x
                   finer cells. Start coarse; refining lowers cd_mesh_error only.
        ref_area_mm2 : area for cd and cl; 0 = the frontal area. Give a wing its planform area.

        Result (via get_job): {cd, cd_error, cd_mesh_error, cd_model_error, cl, cl_error,
        lift_error_n, ld (lift/drag), drag_n, lift_n,
        reynolds, ref_area_mm2, frontal_area_mm2, steady, settled, cd_swing, y_plus, layer_coverage,
        blockage, cells, converged, iters, notes}. steady=false means the flow kept shedding:
        cd is then an average and cd_swing its peak-to-peak range. settled=false means the steady
        solver found no converged answer (converged is false too and every error is -1): do not
        quote its drag. Read notes before quoting.
        """
        try:
            velocity = _finite_float(velocity, "velocity")
            if velocity <= 0.0:
                raise ValueError(
                    "velocity must be > 0 m/s; zero freestream produces no "
                    "aerodynamic study."
                )
            aoa = _finite_float(aoa, "aoa")
            fluid = str(fluid).strip().lower()
            if fluid not in ("air", "water"):
                raise ValueError(
                    f"fluid must be 'air' or 'water', got {fluid!r}; refusing "
                    "to silently use air."
                )
            ref_area_mm2 = _finite_float(ref_area_mm2, "ref_area_mm2")
            if ref_area_mm2 < 0.0:
                raise ValueError("ref_area_mm2 must be >= 0 (0 = the frontal area)")
            preset = str(preset).strip().lower()
            if preset not in simjobs.FOAM_PRESETS:
                return _dumps(
                    {
                        "ok": False,
                        "error": f"unknown preset {preset!r} — use "
                        "coarse|medium|fine|xfine",
                    }
                )
            from services.sim.foam_runner import capabilities

            caps = capabilities()
            if not caps.get("openfoam"):
                from services.installer.tool_setup import not_ready

                return _dumps(
                    {
                        "ok": False,
                        "skipped": True,
                        "reason": "openfoam_not_installed",
                        "error": not_ready("OpenFOAM", "OpenFOAM is not available on this machine. "
                                           "Install the official v2412 package from openfoam.com.")
                        + " The built-in run_cfd_flow only covers Reynolds numbers up to 1000.",
                    }
                )
            d = _doc(doc_id)
            _require_sim_geometry(d)
            # OpenFOAM meshes a watertight STL surface (build_case handles mm -> m).
            stl = _tmp(".stl")
            cb.call("export_file", {"doc_id": d, "path": stl, "format": "stl"})
            fluid_dict = (
                {"nu": 1.0e-6, "rho": 1000.0}
                if fluid == "water"
                else {"nu": 1.5e-5, "rho": 1.225}
            )
            ctx = {
                "analysis": "cfd_openfoam",
                "doc": d,
                "velocity": velocity,
                "aoa": aoa,
                "fluid": fluid,
                "preset": preset,
                "stl_path": stl,
                "openfoam_kind": caps.get("openfoam_kind"),
            }
            _autosave_all_open()
            job = simjobs.start(
                "cfd_openfoam",
                "openfoam_tunnel",
                {
                    "stl_path": stl,
                    "speed_mps": velocity,
                    "aoa_deg": aoa,
                    "preset": preset,
                    "ref_area_mm2": ref_area_mm2,
                    "fluid": fluid_dict,
                },
                _job_meta(ctx, []),
            )
            out = _started(job, d)
            out.update(solver=caps.get("openfoam_version"), preset=preset)
            out["note"] = (
                "OpenFOAM RANS runs for minutes — it solves in a SEPARATE PROCESS "
                f"and reports live meshing/solve progress. Poll get_job('"
                f"{job['job_id']}'); the job is persisted, so it survives an MCP "
                f"restart, and sim_cancel('{job['job_id']}') really stops it."
            )
            return _dumps(out)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    # ================================================================
    # Advanced FEA — fatigue / thermal / buckling / contact FEA
    # These tools solve on the real CAD mesh through the C++ engine.
    # fea_advanced retains fatigue post-processing and the legacy ccx contact
    # worker/V&V helpers, not a thermal or buckling proxy.
    # ================================================================

    def _part_bbox_world_spans(d: str) -> tuple[float, float, float]:
        """Return finite positive world-X/Y/Z union spans for proxy mappings."""
        bodies = _require_sim_geometry(d)
        lo = [float("inf")] * 3
        hi = [float("-inf")] * 3
        for index, body in enumerate(bodies):
            bbox = body["bbox"]
            for axis in range(3):
                lo[axis] = min(
                    lo[axis],
                    _finite_float(bbox["min"][axis], f"body[{index}].bbox.min[{axis}]"),
                )
                hi[axis] = max(
                    hi[axis],
                    _finite_float(bbox["max"][axis], f"body[{index}].bbox.max[{axis}]"),
                )
        spans = tuple(hi[axis] - lo[axis] for axis in range(3))
        if any(not math.isfinite(span) or span <= 0.0 for span in spans):
            raise ValueError(
                f"part bounding box is missing or degenerate ({spans!r}); proxy solvers "
                "require a finite 3-D solid with non-zero span on every axis."
            )
        return spans

    def _part_bbox_dims(d: str) -> tuple:
        """Return longest-to-shortest bounding-box spans for orientation-free proxies."""
        size = sorted(_part_bbox_world_spans(d), reverse=True)
        return size[0], size[1], size[2]

    @mcp.tool()
    def run_fea_fatigue(
        fixtures: Union[list, str],
        loads: Optional[Union[list, str]] = None,
        material: Optional[Union[str, dict]] = None,
        load_type: str = "reversed",
        load_ratio: float = -1.0,
        surface: str = "machined",
        reliability_pct: float = 50.0,
        temperature_c: float = 20.0,
        theory: str = "goodman",
        mesh_fineness: Union[float, str] = 0.5,
        doc_id: Optional[str] = None,
        background: bool = False,
        load_case: str = "bending",
        kf: Optional[float] = None,
        stress_basis: Optional[str] = None,
        hot_spot: Optional[str] = None,
        contact: Optional[dict] = None,
        bolts: Optional[list] = None,
        welds: Optional[list] = None,
        body_loads: Optional[dict] = None,
    ) -> str:
        """High-cycle fatigue life (S-N) on the current part — reuses the linear-static
        stress field, then applies mean-stress theory + Marin correction + Basquin life.

        Runs the SAME static solve as run_fea_static (fixtures/loads/material), then the
        engine (`sim_run_fatigue`) evaluates every mean-stress theory (Goodman/Gerber/
        Soderberg/ASME/Morrow) node-by-node and returns each theory's max equivalent
        fully-reversed amplitude sa_eq. This tool then applies the Marin endurance
        correction + reliability + Kf on alternating stress and the Shigley S-N
        life line to report cycles-to-failure + a factor of safety.

        fixtures/loads : SAME shapes as run_fea_static — including the polar
                         {"magnitude": N, "direction": [dx,dy,dz]} load form, plural
                         "faces": [q1, q2], and a face SID ("F58db6d") as a query.
        body_loads     : as in run_fea_static. It swings with the loads: right for a part that is
                         shaken or started and stopped. Weight that only rests on the part does not
                         swing, so leave it out and say so when it is not small.
        material       : name or dict (needs ultimate_mpa + endurance_mpa); omitted
                         uses the document's applied material; if none is applied,
                         an explicit material is required.
        load_type      : "reversed" (R=-1, default) | "zero_based" (R=0) | "ratio" (use
                         load_ratio) — the cyclic load spectrum on the static result.
                         A mean stress counts where it pulls: the largest tension in any
                         direction, at most its von Mises stress. Where it only presses it
                         brings no penalty and no benefit.
        surface        : "ground"|"machined"|"hot_rolled"|"as_forged" (Marin ka).
        reliability_pct: design reliability for ke (50/90/99/99.9...).
        theory         : which mean-stress theory to report at top level (default goodman).
        load_case      : "bending" (default), "axial", or "torsion" for Marin kb/kc.
                         Rectangular bending/torsion uses d_e=0.808*sqrt(b*h) from the
                         two smaller bounding-box spans; axial uses kb=1.
        kf             : required explicit fatigue stress concentration factor >= 1.
                         It applies to the alternating nominal stress only.
        stress_basis   : "nominal" required for kf > 1: the FEA field must not
                         already resolve the notch represented by Kf. "resolved"
                         may be used with kf=1. Results are global worst-node
                         estimates, not a selected location's fatigue life.
                         For a meshed fillet use the resolved FE peak directly
                         with kf=1; do not apply its notch factor a second time.
                         Optional notch-sensitivity relief requires independent
                         user-supplied analysis and is not applied by this tool.
                         Sharp singular edges have mesh-dependent peak stresses:
                         add a physical fillet and rerun with a suitable mesh.
        hot_spot       : location-specific fatigue is not supported by this engine;
                         a hot spot identifier is refused rather than substituted
                         with the global maximum or an invented Kf.
        contact        : for parts that touch: {} for the defaults, or any of run_fea_contact's
                         max_gap_mm, max_iterations, mesh_size_mm, min_size_mm, interface_size_mm,
                         interfaces, bond_gap_mm, penalty_scale, closed_fit, closed_fit_gap_mm.
                         The stress is then solved at both ends of the cycle and at the loads between
                         them where parts begin or stop touching. All bodies share one material.
                         Friction is refused. Minutes, not seconds: pass background=True.
        bolts          : preloaded bolts as in run_fea_contact. They stay tight through the cycle, so
                         only the change of stress harms the part. Needs no contact=.
        welds          : welds as in run_fea_contact. ALWAYS give them for a welded part: a weld cracks at a
                         fraction of the stress that the plain metal takes, whatever the alloy. Each gets its own
                         life by IIW-1823-07, from the stress range at its edge and through its throat. For
                         steel and aluminum. Needs no contact=. Use elements of at most 0.4 of the plate thickness.

        Returns {ok, regime: infinite|finite|static_overload|yields_first_cycle, cycles, fos_endurance,
        se_corrected_mpa, yield_fos, theories{...}}. regime="infinite" ⇒ >1e6 cycles (runout).
        regime="yields_first_cycle" ⇒ the highest stress of the cycle is above the yield strength
        (yield_fos < 1): the part bends for good on the first load, so it has no fatigue life.
        mesh_error gives {stress_percent, cycles, regime, fos_endurance}: the life when the stress is as much
        higher as the mesh can hide. Quote both lives; a small error of the stress is a large one of the life.
        A life_within_mesh_error warning means: infinite by less than that, so do not call it infinite.
        With welds, `welds` has {headline, cycles, weld, welds: [...], assumptions, not_checked}. When a weld cracks
        first, cycles, regime and fos_endurance are that weld's, governed_by names it, and metal keeps the values of
        the plain metal. fos_endurance is then for 10 million cycles.
        With contact or bolts, or where the part moves so far that its stress does not follow the load
        (warning large_movement), cycle_loads lists the solved shares of the load and crit_loads the two
        that give the worst point its stress range.
        Degrades like run_fea_static when the C++ FEA mesher backend is unavailable.
        """
        try:
            from . import fea_advanced as fa

            d = _doc(doc_id)
            fixtures = require_list(
                fixtures,
                "fixtures",
                "SAME plain-English face queries as run_fea_static",
            )
            loads = [] if loads is None and body_loads else require_list(
                loads, "loads", "SAME {face + force/pressure} shape as run_fea_static"
            )
            bc_notes: list = []
            fixtures = _norm_bc_list(
                fixtures, "fixtures", unwrap_query=True, notes=bc_notes
            )
            loads = _norm_bc_list(loads, "loads", notes=bc_notes)
            mesh_fineness = _norm_fineness(mesh_fineness)
            material = _material_for_doc(material, d, bc_notes)
            mat = _resolve_study_material(material, "fatigue")
            Sut = _finite_float(mat["ultimate_mpa"], "material.ultimate_mpa")
            Se_base = _finite_float(mat["endurance_mpa"], "material.endurance_mpa")
            surface = str(surface).strip().lower().replace("-", "_").replace(" ", "_")
            surf_map = {"ground": 0, "machined": 1, "hot_rolled": 2, "as_forged": 3}
            if surface not in surf_map:
                raise ValueError(
                    f"surface must be one of {sorted(surf_map)}, got {surface!r}."
                )
            load_type = str(load_type).strip().lower().replace("-", "_")
            if load_type not in ("reversed", "zero_based", "ratio"):
                raise ValueError(
                    "load_type must be 'reversed', 'zero_based', or 'ratio'; "
                    f"got {load_type!r}."
                )
            load_ratio = _finite_float(load_ratio, "load_ratio")
            if load_type == "ratio" and load_ratio >= 1.0:
                raise ValueError(
                    "load_ratio must be < 1 for a cyclic ratio study (R=min/max)."
                )
            theory = str(theory).strip().lower()
            valid_theories = {"goodman", "gerber", "soderberg", "asme", "morrow"}
            if theory not in valid_theories:
                raise ValueError(
                    f"theory must be one of {sorted(valid_theories)}, got {theory!r}."
                )
            reliability_pct = _finite_float(reliability_pct, "reliability_pct")
            if not 50.0 <= reliability_pct <= 99.999:
                raise ValueError(
                    "reliability_pct must be in the supported Marin table range "
                    "50..99.999."
                )
            temperature_c = _finite_float(temperature_c, "temperature_c")
            if not 20.0 <= temperature_c <= 550.0:
                raise ValueError(
                    "temperature_c must be in the supported Marin correction "
                    "range 20..550 °C; extrapolation is not supported."
                )
            load_case = str(load_case).strip().lower()
            load_case_map = {"bending": 0, "axial": 1, "torsion": 2}
            if load_case not in load_case_map:
                raise ValueError(
                    f"load_case must be one of {sorted(load_case_map)}, got "
                    f"{load_case!r}."
                )
            fixture_sets = _build_fixture_sets(d, fixtures, bc_notes)
            if not fixture_sets:
                return _dumps(
                    {
                        "ok": False,
                        "error": (
                            "fatigue FEA needs at least one fixed face — you passed fixtures=[]. "
                            "An unconstrained part has nothing to react the cyclic load against."
                            if not fixtures
                            else "no fixture faces resolved — use query_geometry() to confirm the "
                            "face query."
                        ),
                    }
                )
            body_study, body_saved = _build_body_loads(d, body_loads, mat, bc_notes)
            load_specs = _build_load_specs(d, loads, "fatigue", bc_notes) if loads or not body_study else []
            _reject_fully_constrained_loads(fixture_sets, load_specs, "fatigue FEA")
            check = _setup.setup_check(d, fixture_sets, load_specs)
            if hot_spot is not None:
                raise ValueError(
                    "hot_spot fatigue requires a location-specific Kf and stress; "
                    "the current fatigue solver only returns global maxima and static "
                    "hot spots do not provide Kf."
                )
            if kf is None:
                raise ValueError("explicit kf is required; no notch factor is assumed")
            kf = _finite_float(kf, "kf")
            if kf < 1.0:
                raise ValueError("kf must be >= 1")
            if stress_basis is not None:
                stress_basis = str(stress_basis).strip().lower()
                if stress_basis not in ("nominal", "resolved"):
                    raise ValueError("stress_basis must be 'nominal' or 'resolved'")
            if kf > 1.0 and stress_basis != "nominal":
                raise ValueError(
                    "kf > 1 requires stress_basis='nominal' and a notch not resolved "
                    "by the FEA mesh; applying Kf to a resolved notch double-counts it"
                )
            _, b, h = _part_bbox_dims(d)
            diameter_mm = 0.808 * math.sqrt(b * h)
            corr = fa.corrected_endurance(
                Se_base,
                Sut,
                surface=surf_map[surface],
                load_case=load_case_map[load_case],
                diameter_mm=diameter_mm,
                temperature_c=temperature_c,
                reliability_pct=reliability_pct,
            )
            corr["diameter_mm"] = diameter_mm
            corr["load_case"] = load_case
            lt_map = {
                "reversed": {"lmin": -1.0, "lmax": 1.0},
                "zero_based": {"lmin": 0.0, "lmax": 1.0},
                "ratio": {"lmin": load_ratio, "lmax": 1.0},
            }
            fat = {
                "ultimate_mpa": Sut,
                "yield_mpa": float(mat["yield_mpa"]),
                "se_corrected_mpa": corr["se_corrected_mpa"],
                "se_base_mpa": corr["se_base_mpa"],
                "theory": theory,
                "kf": kf,
            }
            fat.update(lt_map[load_type])
            # Export only after all material/BC/fatigue setup checks have passed.
            if contact is not None or bolts or welds:
                settings = {"max_gap_mm": 0.5, "max_iterations": 100, "mesh_size_mm": None,
                            **_fatigue_contact_settings(contact)}
                touching = _build_contact_study(fixtures, loads, material, mesh_order=2, doc_id=d,
                                                notes=bc_notes, bolts=bolts, welds=welds or None,
                                                body_loads=body_loads, **settings)
                study = touching["study"]
                study.update(material=mat, fatigue=fat)
                if settings["mesh_size_mm"] is None:
                    study["fineness"] = mesh_fineness
                step, check = study["step_path"], touching["setup_check"]
            else:
                step = _tmp(".step")
                cb.call("doc_export_step", {"doc_id": d, "path": step})
                study = {
                    "step_path": step,
                    "material": mat,
                    "fixtures": fixture_sets,
                    "loads": load_specs,
                    "mesh_order": 2,
                    "fineness": mesh_fineness,
                    "fatigue": fat,
                    **body_study,
                }

            ctx = {
                "analysis": "fea_fatigue",
                "doc": d,
                "material": mat,
                "material_arg": material,
                "fixtures": fixtures,
                "loads": loads,
                "body_loads": body_saved,
                "mesh_fineness": mesh_fineness,
                "step_path": step,
                "theory": theory,
                "marin": corr,
                "ultimate_mpa": Sut,
                "kf": kf,
                "stress_basis": stress_basis,
                "load_type": load_type,
                "setup_check": check,
            }
            _autosave_all_open()
            try:
                return _dumps(
                    _run_solve(
                        "fea_fatigue",
                        "core_rpc",
                        {"method": "sim_run_fatigue", "params": {"study": study}},
                        _job_meta(ctx, bc_notes),
                        background=background,
                        doc_id=d,
                    )
                )
            except ValueError as ve:
                # The registry probes the solver before it queues anything, so an absent
                # backend refuses the START rather than producing a job that can only fail.
                # Same honest degrade the synchronous path always reported.
                if not _backend_missing(ve, "sim_run_fatigue"):
                    raise
                return _dumps(
                    {
                        "ok": False,
                        "skipped": True,
                        "doc_id": d,
                        "backend": "cpp fea",
                        "reason": "the C++ FEA solver backend (sim_run_fatigue) is not "
                        "available in this build (mesher not compiled). "
                        "Fatigue reuses the static stress field — it needs "
                        "the same FEA backend as run_fea_static.",
                    }
                )
        except _StudyRefusal as r:
            return _dumps(r.payload)
        except CoreError as e:
            # C++ FEA backend absent (mesher not built) → honest degrade, same as static.
            if "unknown method" in str(e):
                return _dumps(
                    {
                        "ok": False,
                        "skipped": True,
                        "reason": "the C++ FEA solver backend (sim_run_fatigue) is not "
                        "available in this build (mesher not compiled). Fatigue "
                        "reuses the static stress field — it needs the same FEA "
                        "backend as run_fea_static.",
                        "backend": "cpp fea",
                    }
                )
            return _err(e)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def run_fea_thermal(
        hot_faces: Optional[Union[list, str]] = None,
        cold_faces: Optional[Union[list, str]] = None,
        material: Optional[Union[str, dict]] = None,
        conductivity_w_mk: Optional[float] = None,
        transient: Optional[Union[dict, str]] = None,
        loads: Optional[Union[list, str]] = None,
        specific_heat_j_kgk: Optional[float] = None,
        mesh_fineness: Union[float, str] = _DEFAULT_FINENESS,
        mesh_size_mm: Optional[float] = None,
        min_size_mm: Optional[float] = None,
        learned_advisor: bool = False,
        advisor_max_dof: int = 0,
        doc_id: Optional[str] = None,
        vtu_path: Optional[str] = None,
    ) -> str:
        """Thermal conduction on the real part tet mesh using the C++ engine.

        STEADY (default, transient=None): solves ∇·(k∇T)=0 with fixed-temperature
        faces, heat-flux faces and convection. A fixed temperature or convection
        boundary anchors the temperature datum, so hot_faces and cold_faces may be
        omitted when `loads` has a convection face. Time schedules require transient.

        TRANSIENT: solves C dT/dt + K T = f(t) with implicit backward Euler.
          transient : {"t_end_s": <s>, "dt_s": <s, optional — defaults to t_end/200, or less for short pulses>,
                       "t_init_c": <°C, default 20>, "frame_times_s": [<s>, ...],
                       "capacitance": "consistent"|"lumped" (default consistent, the more accurate)}
          hot_faces/cold_faces : Dirichlet faces held at their temperature for the whole
                       run, e.g. [{"face": "+x", "temperature": 100}]. May be EMPTY for
                       transient (a flux-only adiabatic heat-up is well-posed) — but then
                       `loads` must supply the flux/convection, or there is no thermal
                       input at all and the study is refused.
          loads     : optional time-varying heat loads, each
                       {"face": <query>, "flux_w_m2": <q>, "schedule": {...}}  or
                       {"face": <query>, "h_w_m2k": <h>, "t_amb_c": <°C>}   (convection)
                      schedule (per load, optional — omitted = always on):
                       {"duty": 0.25, "period_s": 1.0}          duty-cycle shorthand —
                          the direct mapping for an aicad.powerprofile/1 per-rail duty
                          profile (rail duty d, period p)
                       {"points": [[t_s, scale], ...], "period_s": <opt>}  piecewise
                          sample-and-hold (a residency timeline maps verbatim)
          specific_heat_j_kgk : cp override; else material dict, else a typical value.
        hot_faces/cold_faces/loads all accept the plural "faces": [q1, q2] key (fanned out to
        one entry per face, siblings kept) and a face SID ("F58db6d") as a face query.
        Returns frame times, per-frame maxima and the highest nodal temperature across
        the initial condition and all time steps, with its time. The solver averages
        each scheduled heat flux over the step to preserve input energy. A short pulse
        can peak between steps: the warning pulse_between_steps says about how much is
        missing and names a dt_s that finds it. The warning
        heat_layer_thin means that heat has not got through one element yet: use a
        smaller mesh_size_mm. Full nodal
        frames stay in the study result inside the doc.

        conductivity_w_mk : thermal conductivity override (W/m·K); else from material
                            (falls back to a typical value for the named material).
        mesh_fineness : 0..1 dial (default 0.5) or "coarse"/"medium"/"fine"/"finest"; the
                   engine turns it into an element size from the part's size and budget.
        mesh_size_mm : the EXACT element size in mm, as in run_fea_static — mutually
                   exclusive with mesh_fineness. Use it when a mesh refusal names an
                   element size, or for thin fins the dial meshes too coarsely.
        min_size_mm : element-size band floor in mm (<= mesh_size_mm), as in
                   run_fea_static: lets the mesher refine a small feature below half
                   the base size.
        Loaded area: every flux/convection face's mesh area is compared with its CAD
        area (mesh_quality.load_area: cad_area_mm2, mesh_area_mm2, coverage,
        load_scale, reliable). Beyond 2 % the load is rescaled so q·A and h·A match
        the CAD faces and `warnings` names the face and coverage. A rescale past 1.25x
        means the mesh is wrong at that face: reliable is false, the warning comes
        first ("Temperatures near load N ...") and mesh_quality.load_area_unreliable counts them; re-run
        with a smaller mesh_size_mm. Below 25 % or above 200 % coverage the run is
        refused — mesh finer (mesh_size_mm) instead.
        learned_advisor : default-off Polyhedral-FEA mesh advice; not a thermal optimizer.
        advisor_max_dof : optional non-negative advisor budget; 0 leaves it unset.
        vtu_path : optional .vtu path with nodal temperature point data. A relative path
                   is project-root relative.
        Both routes return mesh_quality and provenance beside summary. Steady
        returns temperature_max_c, temperature_min_c and flux_max_w_m2 without
        a time axis; full nodal temperatures are persisted in the doc study.
        """
        try:
            bc_notes: list = []
            hot_faces = require_list(
                [] if hot_faces is None else hot_faces,
                "hot_faces",
                'a list of {"face": <query>, "temperature": <°C>}',
            )
            cold_faces = require_list(
                [] if cold_faces is None else cold_faces,
                "cold_faces",
                'a list of {"face": <query>, "temperature": <°C>}',
            )
            loads = (
                []
                if loads is None
                else require_list(
                    loads,
                    "loads",
                    'a list of {"face": <query>, "flux_w_m2": <q>} or '
                    '{"face": <query>, "h_w_m2k": <h>} entries',
                )
            )
            loads = _norm_bc_list(loads, "loads", notes=bc_notes)
            hot_faces = _norm_bc_list(hot_faces, "hot_faces", notes=bc_notes)
            cold_faces = _norm_bc_list(cold_faces, "cold_faces", notes=bc_notes)
            mesh_fineness = _norm_fineness(mesh_fineness)
            mesh_size_mm = _norm_mesh_size_mm(mesh_size_mm, mesh_fineness)
            min_size_mm = _norm_min_size_mm(min_size_mm, mesh_size_mm)
            advisor = _advisor_params(learned_advisor, advisor_max_dof)
            vtu_path = _norm_vtu_path(vtu_path)
            material = coerce_json_or_repr(material)
            if conductivity_w_mk is not None:
                conductivity_w_mk = _finite_float(
                    conductivity_w_mk, "conductivity_w_mk"
                )
                if conductivity_w_mk <= 0.0:
                    raise ValueError("conductivity_w_mk must be > 0.")
            if specific_heat_j_kgk is not None:
                specific_heat_j_kgk = _finite_float(
                    specific_heat_j_kgk, "specific_heat_j_kgk"
                )
                if specific_heat_j_kgk <= 0.0:
                    raise ValueError("specific_heat_j_kgk must be > 0.")
            if transient is not None:
                heating = _norm_transient(transient)
                t_end, dt, t_init, frame_times, capacitance = (
                    heating[k] for k in ("t_end_s", "dt_s", "t_init_c", "frame_times_s", "capacitance"))

            d = _doc(doc_id)
            _require_sim_geometry(d)
            material = _material_for_doc(material, d, bc_notes)
            thermal_assumptions: list = []
            mat = _resolve_study_material(
                material,
                "thermal_transient" if transient is not None else "thermal_steady",
                conductivity_w_mk=conductivity_w_mk,
                specific_heat_j_kgk=specific_heat_j_kgk,
                assumptions=thermal_assumptions,
            )
            k_cond = mat["conductivity_w_mk"]
            cp = mat.get("cp_j_kgk")

            fixtures, load_specs, thermal_driving = _thermal_boundaries(
                d, hot_faces, cold_faces, loads, t_init if transient is not None else None, bc_notes)

            if transient is not None and not thermal_driving:
                raise _StudyRefusal(
                    {
                        "ok": False,
                        "error": (
                            "the transient study has no thermal input / non-zero excitation: every "
                            "fixed temperature and convection ambient equals t_init_c, and every "
                            "active heat flux is zero. The part would only echo its initial "
                            "temperature. Supply a different face/ambient temperature or a "
                            "non-zero scheduled flux."
                        ),
                    }
                )

            step = _tmp(".step")
            cb.call("doc_export_step", {"doc_id": d, "path": step})
            _archive_existing_vtu(vtu_path, bc_notes)
            study = {
                "step_path": step,
                "material": {**mat, "k_w_mk": k_cond},
                "fixtures": fixtures,
                "loads": load_specs,
                "mesh_order": 2,
                "fineness": mesh_fineness,
            }
            mesh_size_fields = {
                key: value
                for key, value in (("target_size_mm", mesh_size_mm), ("min_size_mm", min_size_mm))
                if value is not None
            }
            study.update(mesh_size_fields)
            if transient is not None:
                study["transient"] = {
                    "t_end_s": t_end, "dt_s": dt, "t_init_c": t_init,
                    "frame_times_s": frame_times, "capacitance": capacitance,
                }
            if vtu_path:
                study["vtu_path"] = vtu_path
            study.update(advisor)
            res = cb.call("sim_run_thermal", {"study": study})
            if not res.get("ok"):
                return _dumps(
                    _fill_guard_advice({
                        "ok": False,
                        "doc_id": d,
                        "error": res.get("error", "thermal solve failed"),
                    })
                )
            if transient is None:
                out = {
                    "ok": True, "doc_id": d, "transient": False,
                    "solver": "C++ core steady conduction",
                    "material": mat.get("name", material),
                    "conductivity_w_mk": k_cond,
                    "material_assumptions": thermal_assumptions,
                    **{key: res[key] for key in (
                        "summary", "temperature_max_c", "temperature_min_c",
                        "flux_max_w_m2", "n_nodes", "n_elems")},
                    "solver_notes": res.get("solver_notes", []),
                    **_evidence_fields(res),
                }
                if isinstance(res.get("advisor"), dict):
                    out["advisor"] = res["advisor"]
                sid = _persist_study(d, {
                    "type": "fea_thermal", "name": f"Thermal ({mat.get('name', material)})",
                    "engine": "cpp", "material": mat, **advisor, **mesh_size_fields,
                    "material_assumptions": thermal_assumptions,
                    **_evidence_fields(res), "results": res,
                })
                out["saved_to_study"] = bool(sid)
                return _dumps(_interpreted(out, bc_notes))
            try:
                checked = _validate_transient_thermal_result(res, t_end)
            except ValueError as exc:
                return _dumps(
                    {
                        "ok": False,
                        "doc_id": d,
                        "error": f"thermal solver returned an incomplete/non-finite "
                        f"or inconsistent result: {exc}",
                    }
                )
            frames = checked["frames"]
            frame_summ = checked["frame_summaries"]
            summary = checked["summary"]
            counts = checked["counts"]
            out = {
                "ok": True,
                "doc_id": d,
                "transient": True,
                "solver": "C++ core transient conduction (backward Euler, "
                f"{capacitance} capacitance)",
                "material": mat.get("name", material),
                "conductivity_w_mk": k_cond,
                "specific_heat_j_kgk": cp,
                "material_assumptions": thermal_assumptions,
                "summary": summary,
                "n_steps": counts["n_steps"],
                "n_nodes": counts["n_nodes"],
                "n_elems": counts["n_elems"],
                "frames": frame_summ,
                "solver_notes": res.get("solver_notes", []),
                "note": "summary.max_temp_c is the PEAK over the whole run "
                "(max-temp envelope), at summary.max_temp_time_s; "
                "per-frame nodal fields persisted in the doc study.",
                **_evidence_fields(res),
            }
            advisor_record = (
                {"advisor": res["advisor"]}
                if isinstance(res.get("advisor"), dict)
                else {}
            )
            out.update(advisor_record)
            sid = _persist_study(
                d,
                {
                    "type": "fea_thermal_transient",
                    "name": f"Transient thermal ({mat.get('name', material)})",
                    "engine": "cpp",
                    "material": {**mat, "k_w_mk": k_cond, "cp_j_kgk": cp},
                    "material_assumptions": thermal_assumptions,
                    "transient": study["transient"],
                    **advisor,
                    **mesh_size_fields,
                    **advisor_record,
                    **_evidence_fields(res),
                    "results": {
                        "summary": summary,
                        "frames": frames,
                        "envelope_max": checked["envelope_max"],
                    },
                },
            )
            out["saved_to_study"] = bool(sid)
            return _dumps(_interpreted(out, bc_notes))
        except CoreError as e:
            return _err(e)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def run_fea_buckling(
        fixtures: Union[list, str],
        load: Optional[Union[list, str]] = None,
        material: Optional[Union[str, dict]] = None,
        n_modes: int = 4,
        doc_id: Optional[str] = None,
        size_mm: Optional[float] = None,
        vtu_path: Optional[str] = None,
        max_load_factor: float = 1e4,
        body_loads: Optional[dict] = None,
        temperature: Optional[dict] = None,
    ) -> str:
        """Linear eigenvalue buckling on the real CAD mesh using the engine solver.

        fixtures : mounted face queries, with the same syntax as run_fea_static. {"face": q, "dofs": [0, 1]}
               guides the end of a column that the load along z must still be able to press down. A cut
               through a symmetric part misses the shapes in which its halves move unevenly, often the
               lowest one: solve the whole part.
        load : reference face forces in N or pressures in MPa, using the static
               load dialect, including magnitude/direction and plural faces. Give "at" for a
               load that stands above or hangs below its face: its height changes the factor a lot.
        body_loads : own weight as in run_fea_static, without rotation. The load factor multiplies
               it together with the loads.
        temperature : heat, as in run_fea_static, alone or with loads. A rail, pipe or plate that is held at both ends
               and warms up buckles from that alone. critical_temperature then says how hot the part is
               when it does. Together with loads the factor multiplies both, the heat as its difference to reference_c.
        material : named material or explicit elastic material dict.
        n_modes : number of positive buckling modes, lowest load factor first.
        size_mm : target quadratic-tetrahedron size in mm. Leave it out and the engine picks one
                  that suits the part, thin walls included.
        vtu_path : optional .vtu path containing normalized mode shapes. A relative path
                   is project-root relative.
        max_load_factor : finite positive search ceiling (default 10000). A critical
                          load above this multiple of the reference load is reported
                          as no buckling mode below the specified ceiling.

        Each modes entry has load_factor and directional participation {x,y,z}
        (normalized squared shape components, not effective mass fractions).
        critical_load_factor scales the reference load; critical_load_n reports
        its critical magnitude. It is null when the loads balance each other, like the pressure
        round a tube. With one pressure as the only load, critical_pressure_mpa is the answer.
        The part is solved with pressure that turns with the wall as it moves, like a fluid's, and
        with pressure that keeps its direction; pressure_direction names the lower one, which is given.
        A factor below one predicts instability below the applied reference load.
        yield_load_factor is the multiple of the load at which the most stressed spot yields, with the part bent by
        that load: bending from a load beside the axis grows faster than the load.
        design_load_factor is the one to judge buckling of a real part by. It is lower than critical_load_factor, that of a
        perfect elastic part, where metal nears yielding, also beside the shapes that are given, and thin curved walls, which are never
        perfectly round, get the lowest share of the load that tests gave. It can lie above yield_load_factor when only a
        small spot yields that early: then check the strength with run_fea_static too. curved_wall then gives the wall, that share
        (factor) and the source (rule). It is an estimate for design, not a prediction. A dent of such a wall above the n_modes shapes is
        looked for too: when it sets the factor, more shapes come back than asked for.
        The engine refuses when no positive mode is below max_load_factor, including
        non-compressive prestress. This is linear elastic buckling, not nonlinear collapse.
        A coarse mesh reads too high, the unsafe side. mesh_error_percent estimates by how much. Above
        3 % the warning mesh_too_coarse comes: then use smaller elements before relying on a margin.
        Read mesh_quality and provenance too.
        """
        try:
            n_modes = _positive_int(n_modes, "n_modes")
            if size_mm is not None:
                size_mm = _finite_float(size_mm, "size_mm")
                if size_mm <= 0.0:
                    raise ValueError("size_mm must be > 0")
            max_load_factor = _finite_float(max_load_factor, "max_load_factor")
            if max_load_factor <= 0.0:
                raise ValueError("max_load_factor must be > 0")
            bc_notes: list = []
            ctx = _build_static_study(
                fixtures, load, material, 0.5, False, 0, doc_id, bc_notes,
                target_size_mm=size_mm, vtu_path=vtu_path,
                material_analysis="buckling",
                body_loads=body_loads,
                temperature=temperature,
            )
            _autosave_all_open()
            out = cb.call(
                "sim_run_buckling", {"study": ctx["study"], "n_modes": n_modes,
                                     "max_load_factor": max_load_factor}
            )
            out["doc_id"] = ctx["doc"]
            out.update(_setup_fields(ctx, {}))
            if out.get("ok"):
                sid = _persist_study(
                    ctx["doc"],
                    {
                        "type": "fea_buckling",
                        "name": f"Buckling ({ctx['material'].get('name', material)})",
                        "engine": "engine",
                        "results": out,
                    },
                )
                out["saved_to_study"] = bool(sid)
            return _dumps(_interpreted(out, bc_notes))
        except _StudyRefusal as e:
            return _dumps(e.payload)
        except CoreError as e:
            return _err(e)
        except Exception as e:  # noqa: BLE001
            return _err(e)

    @mcp.tool()
    def run_fea_contact(
        fixtures: Union[list, str],
        load: Optional[Union[list, str, dict]] = None,
        material: Optional[Union[str, dict]] = None,
        max_gap_mm: float = 0.5,
        max_iterations: int = 100,
        mesh_size_mm: Optional[float] = None,
        interface_size_mm: Optional[float] = None,
        min_size_mm: Optional[float] = None,
        plasticity: Optional[dict] = None,
        mesh_order: int = 2,
        doc_id: Optional[str] = None,
        vtu_path: Optional[str] = None,
        interfaces: Optional[dict] = None,
        penalty_scale: float = 1.0,
        bond_gap_mm: Optional[float] = None,
        closed_fit: bool = False,
        closed_fit_gap_mm: Optional[float] = None,
        bolts: Optional[list] = None,
        bolt_friction: Optional[float] = None,
        friction: Optional[float] = None,
        friction_pairs: Optional[list] = None,
        welds: Optional[list] = None,
        body_loads: Optional[dict] = None,
        temperature: Optional[dict] = None,
    ) -> str:
        """Unilateral CONTACT FEA on the real meshed bodies, with friction, preloaded bolts and welds.

        What it solves: a small-deflection static problem whose contact-classified
        interfaces carry compression only; bonded interfaces also carry tension.
        The mesher meshes every body, and the engine finds facing surface-node pairs
        across at most max_gap_mm (normals from the mesh boundary faces, each keeping its
        initial signed gap), and an ACTIVE-SET loop solves repeatedly: pairs whose gap
        closed press, pairs that went into tension are released, until the set stops
        changing. So a gap really closes, a seated face really lifts off, and load only
        crosses where the parts touch.

        Use it for: a slip-fit pin in a clearance bore (which side of the bore takes the
        load), a bolted joint (pass bolts), a shimmed stack (how the load splits), a part
        merely SEATED in a pocket or on a pad, and any assembly where run_fea_static would
        have to pretend the joint is welded. Mixed press-fit + clearance assemblies use
        interfaces to bond the welded/glued or idealized press-fit body pairs while the
        clearance pairs remain unilateral contact. For an entirely bonded study use
        run_fea_static with interfaces instead.

        FRICTION: touching faces slide freely unless you pass friction. friction is one
        coefficient for every pair of touching bodies (0 to 2, e.g. 0.15 for dry machined
        steel, 0.1 oiled); friction_pairs sets another one for a pair, by body name or 1-based
        STEP solid ordinal: [["pin","bore",0.1]]. The solve finds which points stick and which
        slide. Read contact.pairs[].friction: state (sticks / partly slides: points creep but the
        faces hold / slides: all friction is used up / open),
        slip_safety_factor (how many times this side load the faces hold; null when nothing
        pushes them sideways or their shape stops them), force_n of limit_n, max_slip_mm. Ask
        the user for the coefficient, or say which one you assumed: real values vary by 30 %
        and more, so call a slip_safety_factor under 1.5 tight. A part that slides away, tips
        over or lifts off is REFUSED and named ("Not held: body 2"). So is a solve that does
        not settle. The whole load goes on once, every part of it growing together. Where the
        order matters (a part is clamped first and loaded sideways later) model the clamp with
        bolts, which are always tightened first. friction cannot be combined with plasticity.

        What it does NOT do: large sliding or large deflection (small-strain only: the pairing
        is computed on the UNDEFORMED mesh). Without friction a small tangential stabilizer
        removes the sliding nullspace; its share of the resultant is
        contact.tangential_force_fraction, and more than a few percent means the model needs
        friction or a real tangential restraint.

        BOLTED JOINTS: model the parts with their holes but no bolt bodies, and pass
          bolts=[{"head":[x,y,z], "nut":[x,y,z], "size":"M8", "grade":"8.8"}, ...]
        Easiest: {"face": <the hole's wall, as a face query or SID>, "grade":"8.8"} finds the
        points, the size and whether it is tapped, and bolts the matching holes too.
        Otherwise head and nut are points in mm on the bolt axis: the centre of the hole on
        the outside face under the head, and on the face under the nut. For a tapped hole set
        "tapped":true, make nut the point where the thread starts, and model the hole at
        its tap-drill size ("engagement_mm" is the thread depth used). Preload is 75 % of
        proof load unless you give "preload_n", or "torque_nm" with an optional
        "nut_factor" (0.20). Choose size and torque with bolt_select first.
        The run tightens the bolts, then applies the load with each bolt acting as a short
        beam of its real stiffness, so it finds how the load is shared, how much clamp is left
        and whether the joint opens or slides. Clamped faces grip; the friction that needs
        is compared with bolt_friction (default 0.15) times the clamp. Pass friction instead of
        bolt_friction to let them really slide and see what the bolts carry then. Read bolts.verdict,
        bolts.headline, bolts.bolts[] (bolt_force_n, added_by_load_n is what the load adds, used_with_bending is the share
        of its strength that pull and bending take, proof_used the pull alone; load_share is the most a pull right
        under head and nut would add) and
        bolts.clamped_faces[] (clamp_kept, slip_safety_factor). Omit load to see
        tightening alone. bolts cannot be combined with plasticity. With linear elements a
        joint that would pass reads "draft": solve with mesh_order=2 for a verdict.

        WELDS: model the parts touching, without weld beads, and pass
          welds=[{"path":[[x,y,z],[x,y,z],...], "leg_mm":5}, ...]
        path runs along the line where the parts meet, one entry per weld (a rib welded on
        both sides is two). A plate welded edge to edge is "type":"butt" with "depth_mm".
        Or {"face": <a side face that ends where the parts meet>} finds the line and a size,
        also in the inner corner of a part drawn as one solid.
        Optional: thickness_mm of the metal, process ("mig", "tig", "stick"), filler_mpa,
        haz_yield_mpa. The parts are tied along the welds only. The metal beside them gets the
        lower strength welding leaves: a published value for common aluminum, otherwise an
        estimate (haz_is_estimate; say so). Read welds.verdict, welds.headline and
        welds.welds[] (weld_stress_mpa, used, leg_needed_mm, beside_safety_factor). Size
        welds first with machine_calc('fillet_weld').

        fixtures : list of face queries held fixed, in the run_fea_static dialect
                   (["bottom"], [{"of":"face","side":"bottom","pick":"largest"}], face SIDs).
                   {"face": q, "dofs": [0]} is a roller or symmetry plane as there. A cut
                   through parts that touch needs its face on every part. Load, contact and
                   friction forces are then those of the piece that is modelled. A roller on
                   both faces of a joint is refused. Do not cut through a bolt.
        load     : ONE face query plus a force (N, world XYZ) or pressure (MPa), e.g.
                   {"face":"top","force":[0,0,-500]}; a list is accepted.
        temperature : heat, as in run_fea_static: parts of different metals loosen or press harder.
                   Not with bolts yet, and with a material per body give alpha_per_k in each.
        body_loads : own weight, steady acceleration, rotation and attached masses, as in run_fea_static.
        material : a registry name ("steel","aluminum",...) or an explicit property dict.
                   Or {per_body: {"1": name_or_dict, ...}, default: name_or_dict};
                   STEP solid ordinals are one-based; each body uses its own E_mpa/nu/yield_mpa,
                   and default is optional when every body is explicitly assigned.
        max_gap_mm : widest mesh gap still treated as a contact candidate (default 0.5).
                   Measure the real clearance first and pass just above it: too small finds
                   no pair (refused, with the measured body count), too large pairs surfaces
                   that never touch.
        max_iterations : most steps in the search for the touching points (default 25; without
                   friction or bolts at least 50 are allowed). A search that never settles is
                   REFUSED, not averaged.
        penalty_scale : positive finite multiplier of the contact penalty stiffness
                   (default 1.0). Reduce it if an overly stiff penalty makes pairs chatter;
                   the engine echoes penalty_scale and max_iterations under contact.
        interfaces : optional body-pair policy object with exactly these optional keys:
                   {"bonded":[[a,b],...], "contact":[[a,b],...],
                    "default":"contact"|"bonded"|"free"}.
                   Each a/b is a positive 1-based STEP solid ordinal or a body-name string.
                   Explicit pairs override default; omitted default is "contact" here
                   ("free" on ordinary run_fea_static). Example for a press-fit pin and
                   clearance bore: {"bonded":[["pin","carrier"]],
                   "contact":[["pin","bore"]], "default":"free"}.
                   Names resolve through the exported solid roster; unknown, ambiguous,
                   or multi-solid names are refused with an explicit ordinal remedy.
                   Ordinal-only objects pass unchanged to study.interfaces. The engine
                   validates mesh identity and refuses pairs in both lists. Every declared
                   pair preserves separate bodies through meshing.
        bond_gap_mm : optional nonnegative finite bonded-search limit in mm. It requires
                   interfaces on a contact run and limits only bonded pairs (zero means
                   touching); when omitted, use the measured pair gap within max_gap_mm.
                   It does not widen the clearance-contact search.
        closed_fit : default False: the clearance measured on the CAD faces stays open,
                   so a loose pin moves and tilts in it as the real one does. True starts
                   gaps below closed_fit_gap_mm (default one quarter of the measured
                   interface element size) closed, still compression-only and free
                   tangentially. That leaves out the clearance and the tilt within it:
                   movement and peak stress can both be far too low, even for a tight
                   fit. resolution.mode="closed_fit" says it was used.
        closed_fit_gap_mm : optional non-negative closure threshold in mm. Gaps
                   without an analytic CAD measurement are never idealized.
        mesh_size_mm : explicit BACKGROUND element size in mm; omitted uses the medium
                   fineness band, in which a thin sheet bonded to a thicker body is
                   sized by the stack. Do NOT use this to resolve a clearance — that is what
                   interface_size_mm is for, at a fraction of the element count.
        interface_size_mm : element size the CONTACT FACES are refined to, in mm, applied
                   as LOCAL refinement (fine cells seeded on the candidate faces, the rest
                   of the part left at the background size). It is a HARD CONTRACT, like
                   an explicit mesh_size_mm: no size floor may raise it silently — not the
                   element-count governor, not the fill's own graded lattice (whose finest
                   local cell is background/4), not polymesh's Cartesian grid-cell floor
                   on the background itself. The mesh is bisected AT the interface until
                   it is met, the delivered size is MEASURED, and a study that cannot
                   reach it is REFUSED naming what bound (the element ceiling with its
                   count, or the size that was achievable) instead of solving a coarser
                   interface. Pass about a quarter of the measured clearance: for a
                   0.35 mm keyway clearance, 0.09-0.14 mm. Resolving the same clearance
                   with mesh_size_mm instead means meshing the WHOLE part that fine — the
                   case that motivated this knob needed 1.16M elements that way.
        min_size_mm : the element-size band FLOOR in mm — the smallest element the
                   mesher may descend to anywhere. This is the knob for a small feature
                   AWAY from the interface (interface_size_mm owns the interface): when
                   a run is refused with "polymesh needs an element size of X mm ...
                   below this study's element-size band floor of Y mm", pass
                   min_size_mm just under X (0.5 for a 0.78 mm feature). It may not
                   exceed mesh_size_mm — a floor above the stated background size would
                   coarsen it instead of refining — and it costs elements and memory, so
                   pair it with a coarse mesh_size_mm.
        plasticity : opt-in SMALL-STRAIN J2 elastic-plastic material, same dict as
                   run_fea_static ({yield_mpa, hardening_mpa, max_increments, tol};
                   hardening_mpa is the rise of stress per plastic strain in MPa, 0 =
                   perfectly plastic). permanent_disp_mm is null here: a contact need not
                   open the way it closed.
                   THIS IS THE ANSWER TO A BEARING EDGE. A frictionless linear-elastic
                   contact cannot redistribute: whatever arc the geometry closes takes
                   the whole load at whatever pressure that implies, and on a sharp
                   seat that is a number the steel could never carry (the case this
                   exists for: 1446 N through 12 node pairs on a hinge saddle,
                   450 MPa mean against a 276 MPa yield, with no mechanism in the model
                   by which it could spread). With plasticity on, the ACTIVE-SET LOOP
                   RUNS INSIDE EACH LOAD INCREMENT — contact state and plastic state
                   both advance per increment — so the edge yields and the patch grows
                   within the increment instead of one lagging the other. Measured on
                   the pin-on-edge gate at 16 kN: contact_area_mm2 19.6 -> 70.3 (3.6x)
                   and mean_contact_pressure_mpa 810 -> 226 (3.2x yield -> 0.9x yield).
                   Read contact.contact_area_mm2 and contact.mean_contact_pressure_mpa
                   against the elastic run, and the top-level "plasticity" block
                   (max_equivalent_plastic_strain, plastic_fraction, yielded_nodes,
                   load_fraction, converged) for how much of the part paid for it. A
                   peak plastic strain over 5 % raises a "warnings" entry: the mesh is
                   never updated, so past that the patch the solve spread the load over
                   is not the patch the part has.
        mesh_order : 2 = quadratic elements (default). 1 = linear elements, fast: for trying
                   out the setup only. They read stress far too low (about half beside a
                   24 mm pin), so the reply has summary.draft and no safety factor.
                   Quadratic contact takes minutes, on a slow computer 10 to 20. Tell the
                   user, then keep calling wait_job: progress counts the contact steps
                   (phase solve.contact). Do not cancel it to try linear elements instead.
        vtu_path : optional .vtu path for the solved fields, as for
                   run_fea_static (displacement, von_mises and the summary_node mask).

        THE INTERFACE RESOLUTION REFUSAL. A contact study can converge, balance to 0.0%
        equilibrium error and look plausible while being a point-load artefact: the live
        case was a 0.350 mm keyway meshed at 2.91 mm at the interface, which converged
        with 1 of 848 candidate pairs active, 2902 N through that one node pair and
        13,543 MPa of reported "contact pressure". So the run is REFUSED (ok:false) when
        either
          * the interface is not resolved a priori. WHICH test applies is reported as
            resolution.criterion, because it depends on whether there is a clearance at
            all: "h_over_clearance" (min gap > 0) refuses when the element size AT the
            interface is more than 4x the clearance AND the part within the SEAT LIMIT
            reaches fewer than 6 surface nodes; "elements_across_patch" (TOUCHING or
            coincident faces, min gap <= 0, where h/gap is undefined) refuses when fewer
            than 3 elements span the candidate patch (h_interface > max_h_interface_mm =
            sqrt(candidate_area_mm2)/3) AND fewer than 6 surface nodes seat, or
          * the solved load crossed at fewer than 6 surface nodes, and where the parts touch
            does not settle how far the held part moves (see MOVEMENT ONLY below).
        The refusal carries "contact":{... "resolution":{h_interface_mm, gap_mm,
        criterion, candidate_pairs, seatable_pairs, seatable_nodes, seat_limit_mm,
        initial_penetration_max_mm, active_nodes, min_active_nodes,
        candidate_area_mm2, required_interface_size_mm, resolved, reason, plus
        ratio/max_ratio under h_over_clearance or max_h_interface_mm /
        min_elements_across_patch under elements_across_patch}} and names the
        interface_size_mm that would resolve it. A conformal interface (two flat faces
        across a uniform gap, a concentric pin in a bore) is NOT refused on the ratio
        alone — every pair seats there and the patch pressure is real.

        WHAT SEATS. seat_limit_mm is a LENGTH the interface supplies —
        max(0.5 x h_interface, 0.25 x max_gap_mm, 1e-4) — and seatable_pairs is how many
        candidates start the solve inside it. Half the interface element size is the
        resolution statement: the elements bounding the interface cannot describe a gap
        finer than that, so a candidate below it is not distinguishable from touching and
        the active-set loop begins there; every other candidate seats later if and only
        if the deformation actually closes it, and a seated pair that ends in tension is
        released. The limit used to be twice the CLOSEST APPROACH, which collapses to
        zero the moment one node lands inside the partner face — on a nominally-touching
        fit that made the seated population mesh luck (the same live request seated 8,
        then 12, then 13, then 2 pairs). Initial PENETRATION is never force: a negative
        mesh gap is placement/facet error, it is clamped to a touching gap, and its depth
        is reported as resolution.initial_penetration_max_mm. If a run reports a large
        initial_penetration_max_mm and few active pairs, the bodies were placed
        interfering and what looked like contact pressure before was preload.

        A SELECTION MAY NOT SPAN THE INTERFACE. No fixture and no load may resolve to
        nodes on BOTH bodies of a contact pair. The tolerance that finds the nodes of a
        face is routinely WIDER than the clearance a contact study exists to open and
        close: a plane or cylinder/quadric faceset carries perp_tol_mm = 1.5 mm, so
        aimed at one side of a 0.35 mm fit it reaches straight through and resolves the
        mating body's face too. A fixture that holds both sides of an interface grounds
        the joint through the SELECTION instead of through the contact, and then nothing
        downstream can see it — the mechanism gate is satisfied (both bodies reach a
        fixture), the interface is meshed fine, and the fixtures react everything, so
        the run reports CONVERGED at a 0% equilibrium error while the contact carries
        almost nothing (the live keyway isolate: 9.9 N of a 1500 N load, 6 active
        pairs). So the run is REFUSED (ok:false) naming the offending selector, the two
        bodies it captured, how many of its nodes landed on each, and the remedy:
        "selection_spans_contact":{kind, selector, bodies:[i,j], nodes_captured:[a,b],
        body_nodes:[a,b], median_gap_mm, min_gap_mm}. Fix it by tightening the face
        filter's perp_tol_mm below the clearance, or by selecting by body/face id so
        the selection cannot leave its own body. Two selectors, one per body, are fine
        — that is a properly grounded assembly whose interface still transmits load;
        what is refused is ONE selector holding both sides. When a filter's perp_tol_mm
        is merely WIDER than max_gap_mm the reply carries a "SELECTION WARNING
        (pre-solve)" note before the solve starts, so the mistake does not cost a
        meshing round trip.

        Returns the run_fea_static envelope — summary (max_von_mises_mpa / max_disp_mm /
        min_fos, plus the reduction disclosure max_von_mises_reduction /
        max_von_mises_raw_mpa / min_fos_raw: beside ideal fixtures the peak is read from
        outside the two element rings there), mesh_quality, reactions (check equilibrium_error_pct first),
        plausibility, provenance, vtu_path — PLUS "contact":
          {candidate_pairs, active_pairs, contact_iterations, converged, max_gap_mm,
           interface_size_mm, penalty_scale, penalty_stiffness_range_n_per_mm3, max_iterations,
           tangential_stabilization, tangential_force_fraction, candidate_area_mm2,
           contact_area_mm2, mean_contact_pressure_mpa, contact_pressure_reliable,
           free_motion_mm,
           resolution:{...}, held_by_contact_only:[component ids held ONLY by contact],
           contact_carries_load, load_path:{applied_n, carried_n, fraction,
           unsupported_fraction, unsupported_along_load, note},
           pairs:[{bodies:[i,j], candidate_pairs, active_pairs, contact_force_n,
              force_vector_n:[x,y,z], contact_area_mm2, mean_contact_pressure_mpa,
              max_contact_pressure_mpa, peak_pressure_loss, max_penetration_mm,
              friction:{bodies:[i,j] (solid ordinals), coefficient, state, force_n,
                 force_vector_n, limit_n, used, slip_safety_factor, sticking_pairs,
                 sliding_pairs, max_slip_mm}}],
           friction:{coefficient, pairs, unbalanced_n, unbalanced_allowed_n, load_history}}
        The two friction blocks are there only when a friction coefficient above 0 was given.
        contact.free_motion_mm is how far a part can still slide or turn without straining
        anything (a pin spinning in its bore, a plate swinging on its pin). It is left out of
        the movement shown, and a free_motion warning gives its size when it matters: fix or
        bolt the part if it must not move.
        summary.higher_before {load, max_von_mises_mpa, min_fos} appears when the part was stressed
        most BEFORE the full load, such as an arm just when it meets its stop. load is the share of
        the full load, 0 with the bolts tight and no load. Judge the part by that min_fos and say
        so: every other scalar is of the full load. run_fea_static gives it too.
        A pair is a point inside a face of one body, where a face of the other lies opposite.
        max_contact_pressure_mpa is fitted over 0.75 of an element, so it reads low where the
        contact is small. peak_pressure_loss is about the share that is missing (0.1 = 10 %), and far
        too high where bending makes the pressure rise evenly across a whole face;
        above 0.05 a contact_pressure_coarse warning gives the interface_size_mm to try.
        contact.edge_force_fraction is the share of the contact force on sharp edges. Above
        0.75, or 0.5 where the edges are a small part of the contact (a loose pin tilting in
        its hole), the exact stress at those edges has no limit and follows the mesh. A
        contact_edge_peak warning says that the peak stress lies there: judge the part by
        summary.contact_edges.elsewhere (same shape as inner_corner), the movement and the
        forces, and say what was left out (left_out_mm). A contact_edge_stress warning says that
        the peak lies elsewhere, so it and min_fos stand.
        summary.bolt_squeeze marks values between the head and nut of a tight bolt, where the
        metal may yield because the metal around holds it in: head_pressure_limit_mpa is the limit
        there. Its elsewhere leaves only the squeeze of the bolts out: decide by that min_fos.
        MOVEMENT ONLY: a loose pin tilts until two or three points of the mesh touch. That is
        too few for a pressure, but it settles how far the pin moves. Then the study is ok, with a
        contact_few_points warning and resolution.mode "movement_only". Quote only max_disp_mm,
        good to contact.movement_error_percent (5 at most), the forces and
        summary.max_von_mises_away_from_contact_edges_mpa. The pressures, touching areas and
        safety factors are null. A finer interface_size_mm gives them.
        contact.interfaces reports bonded/contact lists of {a,b,pairs,area_mm2} and
        unmatched declared pairs; inspect these to verify the intended mixed load path. A bonded
        pair that does not meet is refused; a contact pair gets a contact_pair_apart warning.
        contact_area_mm2 is the summed TRIBUTARY area of the pairs that carried load
        (one side of the interface, each node counted once), so
        contact_force_n / contact_area_mm2 is a mean patch pressure — reported as
        mean_contact_pressure_mpa. contact_pressure_reliable says whether that division
        means anything: it is true only when the interface passed the resolution guard
        and at least 6 pairs with real tributary area carried the load. When it is false,
        quote the resultant (contact_force_n) and not a pressure.
        THE PRESSURE IS ALSO ONLY AN ANSWER WHEN THE CONTACT CARRIES THE LOAD.
        load_path reports what the study actually routed through this interface:
        applied_n is the resultant of the applied loads on the components held ONLY
        by contact, carried_n the total contact_force_n across the active pairs, and
        fraction their quotient. contact_carries_load — and therefore
        contact_pressure_reliable — is true only when that fraction reaches 0.5.
        Two ways it fails. If held_by_contact_only is EMPTY, every body is grounded
        on its own, so the interface is a REDUNDANT parallel path: the study is not
        refused, but contact_carries_load is false and force/area is the share this
        stiffness path picked up, not a seat pressure (the usual cause is a fixture
        face set that reached across the clearance onto the mating body — see the
        selection rule above). If a body IS held only by contact and the interface
        still takes less than half of what is applied to it, the study is REFUSED:
        a converged solve that routes the load elsewhere answers a different
        question. It is REFUSED too when the body is free to slide: contact without friction
        pushes along its normals only, and what those pushes leave unbalanced has
        nothing holding it. unsupported_fraction is that share of the load (refused above
        0.10, warned above 0.05) and unsupported_along_load the part along the load itself
        (0.01 and 0.005). The warning starts with contact_unheld and sets
        plausibility.flag "suspect". Press the body onto the faces it rests on, raise
        max_gap_mm to reach the face it moves toward, or model what really holds it:
        bolts, a fixture or a bonded interface. load_path.note carries the diagnosis in both cases and is empty
        exactly when the interface is the load path. Support ends at the edge of the touching
        faces, so a load past the seat is refused before the solve: the part tips over. The
        warning tipping_unchecked means the contact was too large for that check: do it by hand.
        force_vector_n is what the lower-numbered component pushes onto the higher one, so
        its direction says WHICH side is in contact. A load that pulls the bodies apart
        leaves nothing holding them: that is refused as a mechanism, not solved.
        Tip: query_geometry() first to confirm the fixture/load faces resolve, and
        check_interference() to measure the clearance you are passing as max_gap_mm —
        then pass a quarter of it as interface_size_mm.
        """
        try:
            bc_notes: list = []
            ctx = _build_contact_study(
                fixtures,
                load,
                material,
                max_gap_mm,
                max_iterations,
                mesh_size_mm,
                mesh_order,
                doc_id,
                bc_notes,
                vtu_path=vtu_path,
                interface_size_mm=interface_size_mm,
                min_size_mm=min_size_mm,
                plasticity=plasticity,
                interfaces=interfaces,
                penalty_scale=penalty_scale,
                bond_gap_mm=bond_gap_mm,
                closed_fit=closed_fit,
                closed_fit_gap_mm=closed_fit_gap_mm,
                bolts=bolts,
                bolt_friction=bolt_friction,
                friction=friction,
                friction_pairs=friction_pairs,
                welds=welds,
                body_loads=body_loads,
                temperature=temperature,
            )
            _autosave_all_open()
            return _dumps(
                _run_solve(
                    "fea_contact",
                    "core_rpc",
                    {"method": "sim_run_static", "params": {"study": ctx["study"]}},
                    _job_meta(ctx, bc_notes),
                    background=False,
                    doc_id=ctx["doc"],
                )
            )
        except _StudyRefusal as r:
            return _dumps(r.payload)
        except CoreError as e:
            return _guard_error(e)
        except Exception as e:  # noqa: BLE001
            return _guard_error(e)

    @mcp.tool()
    def run_fea_sensitivity(
        analysis: str,
        setup: Union[dict, str],
        scatter: Optional[Union[dict, str]] = None,
        dimensions: Optional[Union[list, str]] = None,
        background: bool = False,
    ) -> str:
        """How far an FEA answer moves when the inputs are not exactly what was entered.

        Solves the setup as given, once with each uncertain input at its low and once at its high end, and
        once with all of scatter off together: 2 + 2 x inputs solves. Use it before a margin or a frequency is
        relied on, and for the uncertainty and sensitivity that a design review or NASA-STD-7009B asks for.

        analysis : "static", "contact", "fatigue", "modal" or "vibration".
        setup    : the arguments of run_fea_static, run_fea_contact, run_fea_fatigue, run_fea_modal or
                   run_fea_frequency_response, e.g. {"fixtures": ["bottom"], "material": "6061-T6"}.
        scatter  : percent above and below, by input, e.g. {"stiffness": 3, "damping": 40}:
                   stiffness (E), density, strength (yield, ultimate, endurance), expansion, loads (forces,
                   pressures, moments), masses, shaking (level in g), damping, friction, preload
                   (of every bolt), supports (stiffness_n_mm of the fixtures that give way, rarely
                   known well without a test). Ask the user or take it from a data sheet, a drawing or a test,
                   and say where it comes from. All of them at the same confidence, e.g. two
                   standard deviations.
        dimensions : sizes of the part and how far each may be off, above and below, in its own unit (mm or
                   degrees): [{"variable": "Thick", "tolerance": 0.1}, {"feature": "Plate", "param": "depth",
                   "tolerance": 0.1}, {"feature": "Outline", "constraint": "c8", "tolerance": 0.05}]. param can be
                   one number of a place: "at[0]". get_part shows them. The part itself is not changed.
                   Name the faces of fixtures, loads and bolts: points stay where they are. A single
                   part, not an assembly. Give scatter, dimensions or both.

        Returns the reply of that analysis, saved as its study, with ranges: {results[], together, scatter_percent,
        dimensions, how, not_varied}. results[] is {result, label, unit, value, percent_at_low_and_high: {input: [low, high]},
        range, range_percent, mesh_error_percent, most_from, percent_together}. result is mode_1_hz..., max_von_mises_mpa, min_fos,
        max_disp_mm, slip_safety_factor, bolt_used or weld_used, for a vibration with "sine.", "random." or "shock." in
        front, there also endurance_fos and life_s. For fatigue it is max_cycle_stress_mpa, yield_fos, endurance_fos,
        weld_endurance_fos, cycles and weld_cycles; a null in the last two means no crack within endless_above cycles. Quote
        the low end of cycles: a small change of the stress is a large one of the life. A factor of 15 or more is left out. range adds the inputs and the
        mesh error as the root of the sum of squares: right for inputs that vary independently. percent_together
        compares that sum with a solve where all of scatter is off at once, in the way that is worst for
        together.worst_for; the warning inputs_act_together says where they disagree, and margin_within_range names the
        margins that hold as entered but not at the bad end of their range. Modes are compared by number: two
        that swap places show as a change of both. A dimension gives another mesh, so it is solved at solved_at,
        farther off than its tolerance, and scaled back: that keeps the mesh out of its effect. Quote the range with
        the result, and not_varied with the range. A long run hands back a job: poll get_job.
        """
        try:
            solvers = {"static": run_fea_static, "contact": run_fea_contact, "fatigue": run_fea_fatigue, "modal": run_fea_modal,
                       "vibration": run_fea_frequency_response}
            if analysis not in solvers:
                raise ValueError(f"analysis must be one of {', '.join(solvers)}, got {analysis!r}.")
            setup = require_mapping(coerce_json_or_repr(setup), "setup", f"the arguments of {solvers[analysis].__name__}")
            if scatter is None and dimensions is None:
                raise ValueError("Give scatter, dimensions or both: what may be off, and how far.")
            known = inspect.signature(solvers[analysis]).parameters
            if unknown := sorted(set(setup) - set(known)):
                raise ValueError(f"{solvers[analysis].__name__} takes no {unknown[0]!r}.")

            def prepare(asked: dict) -> dict:
                prepared: list = []
                token = _PREPARED.set(prepared)
                try:
                    said = solvers[analysis](**{**asked, "background": False})
                finally:
                    _PREPARED.reset(token)
                if not prepared:
                    raise ValueError(str(json.loads(said).get("error")))
                return prepared[0]

            more: dict = {}
            if scatter is not None:
                more["scatter"] = require_mapping(coerce_json_or_repr(scatter), "scatter", '{"stiffness": 3, "loads": 10}')
                if not more["scatter"]:
                    raise ValueError('scatter must be percent by input, e.g. {"stiffness": 3, "loads": 10}.')
            if dimensions is not None:
                files = {"vtu_path", "export_system_path"}
                more["variants"] = _changed_parts(_doc(setup.get("doc_id")), coerce_json_or_repr(dimensions),
                                                  {k: v for k, v in setup.items() if k not in files}, prepare)
            token = _ALSO_IN_STUDY.set(more)
            try:
                return solvers[analysis](**{**setup, "background": background})
            finally:
                _ALSO_IN_STUDY.reset(token)
        except Exception as e:  # noqa: BLE001
            return _err(e)

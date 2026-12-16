"""Stackup advisor — impedance-target-driven layer-stackup + trace-geometry solver.

Given a copper layer count, per-net-class impedance targets (e.g. 50R single-ended, 90R/100R
differential) and a fab-capability profile (min trace/space, dielectric menu), solve:

  * the **stackup**: layer order, prepreg/core heights, reference-plane assignment — taken from
    the fab's published controlled-impedance menu (fab houses build FIXED stackups; we pick from
    the menu rather than invent unbuildable dielectric heights);
  * the **trace geometries** (width, and diff-pair gap) that hit each impedance target on every
    signal layer, by inverting the 2D field solver in :mod:`services.ecad.field2d` over the
    same cross-section :mod:`services.ecad.board_em` checks the routed board with, so a solved
    geometry round-trips through the checker.

Impedance falls strictly with trace width, so the root is unique and bracketed by
[min_trace, max_trace].

Feasibility is honest: when a target cannot be met the solver raises :class:`StackupInfeasible`
naming the BINDING constraint — e.g. ``min_trace`` (the target impedance needs a trace narrower
than the fab can etch), ``max_trace`` (target lower than the widest sane trace can reach), or
``min_space`` (diff pair cannot couple tightly enough). No silent clamping.

Fab profiles live as data files in ``services/ecad/fab/profiles/*.json`` (JLC-style 4/6-layer
menus + a generic 2-layer). Each carries the published stackup layers, copper thicknesses,
min trace/space, and candidate diff-pair gaps.

Output feeds the board document directly (:func:`apply_solution`): the stackup replaces
``board['stackup']`` and each target becomes/updates a ``net_classes`` entry with the solved
``track_width`` (and ``diff_gap`` for pairs), which the native autorouter and DRC in
``core/ecad/autoroute.cpp`` / ``core/ecad/drc.cpp`` honour.

GPL-clean: stdlib + numpy/scipy only.
"""
from __future__ import annotations

import copy
import json
import math
from pathlib import Path
from typing import Any

from services.ecad import schema
from services.ecad.board_em import DEFAULT_ETCH_MM, DEFAULT_MASK, _Board
from services.ecad.field2d import solve

PROFILE_DIR = Path(__file__).resolve().parent / "fab" / "profiles"

# Width solve tolerance (ohm), well inside the field solver's ~1% and any fab's +/-10%.
_Z_TOL = 0.05


class StackupInfeasible(ValueError):
    """An impedance target cannot be met within the fab's capability.

    ``binding`` names the constraint that binds (``min_trace`` / ``max_trace`` / ``min_space``),
    ``detail`` carries the numbers so callers can report honestly."""

    def __init__(self, message: str, binding: str, detail: dict | None = None):
        super().__init__(message)
        self.binding = binding
        self.detail = detail or {}


# --------------------------------------------------------------------------- fab profiles


def list_profiles() -> list[str]:
    """Names of every bundled fab-capability profile (sorted)."""
    return sorted(p.stem for p in PROFILE_DIR.glob("*.json"))


def get_profile(name: str) -> dict:
    """Load a bundled fab profile by name. Raises ``ValueError`` naming the available menu."""
    p = PROFILE_DIR / f"{name}.json"
    if not p.is_file():
        raise ValueError(f"unknown fab profile {name!r}; available: {', '.join(list_profiles())}")
    return json.loads(p.read_text(encoding="utf-8"))


def profiles_for_layers(copper_layers: int) -> list[dict]:
    """All bundled profiles whose menu builds the requested copper-layer count."""
    return [get_profile(n) for n in list_profiles()
            if get_profile(n).get("copper_layers") == int(copper_layers)]


def check_profile(prof: dict) -> dict:
    """A caller's own stackup, validated. Raises ``ValueError`` naming the bad entry.

    Keys as in ``fab/profiles/*.json``: ``copper_layers``, ``board_thickness``,
    ``stackup_layers`` (top to bottom: id, type, thickness, and er + loss_tangent for a
    dielectric), ``layer_roles``; optional ``solder_mask``, ``etch_mm``, ``roughness_um``,
    ``min_trace``, ``min_space``, ``diff_gaps``, ``via``."""
    layers = prof.get("stackup_layers")
    if not isinstance(layers, list) or not layers:
        raise ValueError("stackup needs stackup_layers, top to bottom")
    copper = [l.get("id") for l in layers if isinstance(l, dict) and l.get("type") == "copper"]
    want = schema.copper_layer_ids(int(prof.get("copper_layers") or 0))
    if copper != want:
        raise ValueError(f"copper layers must be {want} in order, got {copper}")
    for layer in layers:
        for key, low in (("thickness", 0.0), ("er", 1.0)):
            if key == "er" and layer.get("type") == "copper":
                continue
            value = layer.get(key)
            if not isinstance(value, (int, float)) or not math.isfinite(value) or \
                    value <= 0 or value < low:
                raise ValueError(f"layer {layer.get('id')!r} needs a numeric {key}"
                                 f"{' in mm' if key == 'thickness' else ' >= 1'}, got {value!r}")
    roles = prof.get("layer_roles")
    if not isinstance(roles, list) or len(roles) != len(want) or \
            not any(str(r).startswith("plane") for r in roles):
        raise ValueError(f"layer_roles needs one of signal | plane_gnd | plane_pwr for each of "
                         f"{want}, with at least one plane")
    return prof


# --------------------------------------------------------------------------- inversion core


def _describe(section: dict) -> tuple[str, float, float]:
    """(kind, height to the nearest plane, its er) of a field2d section, for messages."""
    sides = [s for s in (section["below"], section["above"]) if s]
    near = min(sides, key=lambda s: sum(d[0] for d in s))
    return ("stripline" if len(sides) == 2 else "microstrip",
            sum(d[0] for d in near), near[0][1])


def _forward_se(w: float, section: dict) -> float:
    return solve((round(w, 4),), 0.0, **section)["z0"]


def _forward_diff(w: float, s: float, section: dict) -> float:
    return solve((round(w, 4),) * 2, s, **section)["z0_diff"]


def _bisect_width(z_of_w, target: float, w_lo: float, w_hi: float) -> float | None:
    """Solve ``z_of_w(w) == target`` for the strictly-decreasing ``z_of_w`` on [w_lo, w_hi].

    Returns None when the target is not bracketed (caller names the binding constraint)."""
    z_lo = z_of_w(w_lo)   # narrowest -> HIGHEST impedance
    z_hi = z_of_w(w_hi)   # widest    -> LOWEST impedance
    if target > z_lo + _Z_TOL or target < z_hi - _Z_TOL:
        return None
    while w_hi - w_lo > 2e-4:
        # Impedance is close to linear in log(width): interpolate there, and keep the step off
        # the ends so both sides of the bracket keep closing.
        x = (z_lo - target) / (z_lo - z_hi) if z_lo > z_hi else 0.5
        mid = w_lo * (w_hi / w_lo) ** min(max(x, 0.1), 0.9)
        z = z_of_w(mid)
        if abs(z - target) <= _Z_TOL:
            return mid
        if z > target:
            w_lo, z_lo = mid, z   # too narrow (Z too high) -> widen
        else:
            w_hi, z_hi = mid, z
    return 0.5 * (w_lo + w_hi)


def solve_se_width(target_z0: float, section: dict,
                   min_trace: float, max_trace: float = 5.0) -> float:
    """Trace width (mm) whose single-ended Z0 equals ``target_z0`` on this layer geometry.

    Raises :class:`StackupInfeasible` naming ``min_trace`` / ``max_trace`` when out of range."""
    kind, h, er = _describe(section)
    z_at_min = _forward_se(min_trace, section)
    if target_z0 > z_at_min + _Z_TOL:
        raise StackupInfeasible(
            f"{target_z0:.1f} ohm single-ended needs a trace narrower than the fab minimum: "
            f"even at min_trace={min_trace:.3f} mm this {kind} only reaches "
            f"{z_at_min:.1f} ohm (h={h:.4f} mm, er={er:.2f}). Binding constraint: min_trace.",
            binding="min_trace",
            detail={"target": target_z0, "z_at_min_trace": z_at_min,
                    "min_trace": min_trace, "kind": kind, "h": h, "er": er})
    z_at_max = _forward_se(max_trace, section)
    if target_z0 < z_at_max - _Z_TOL:
        raise StackupInfeasible(
            f"{target_z0:.1f} ohm single-ended is below what even a {max_trace:.1f} mm-wide "
            f"{kind} reaches ({z_at_max:.1f} ohm) on this dielectric (h={h:.4f} mm). "
            f"Binding constraint: max_trace.",
            binding="max_trace",
            detail={"target": target_z0, "z_at_max_trace": z_at_max, "max_trace": max_trace})
    w = _bisect_width(lambda w: _forward_se(w, section), target_z0, min_trace, max_trace)
    assert w is not None  # bracketing checked above
    return w


def solve_diff_geometry(target_zdiff: float, section: dict,
                        min_trace: float, min_space: float,
                        gap_candidates: list[float] | None = None,
                        max_trace: float = 5.0) -> tuple[float, float]:
    """(width, gap) in mm whose differential impedance equals ``target_zdiff``.

    Tries each candidate edge-to-edge gap (fab-preferred order, filtered to >= min_space) and
    solves the width by bisection at that gap; the first gap giving a manufacturable width wins.
    Raises :class:`StackupInfeasible` naming the binding constraint when no gap works."""
    gaps = [g for g in (gap_candidates or []) if g >= min_space - 1e-9]
    if min_space not in gaps:
        gaps.append(min_space)
    last_reason: StackupInfeasible | None = None
    for s in gaps:
        z_at_min = _forward_diff(min_trace, s, section)
        if target_zdiff > z_at_min + _Z_TOL:
            last_reason = StackupInfeasible(
                f"{target_zdiff:.1f} ohm differential needs a trace narrower than "
                f"min_trace={min_trace:.3f} mm at gap {s:.3f} mm (reaches only "
                f"{z_at_min:.1f} ohm). Binding constraint: min_trace.",
                binding="min_trace",
                detail={"target": target_zdiff, "z_at_min_trace": z_at_min, "gap": s})
            continue
        w = _bisect_width(lambda w: _forward_diff(w, s, section),
                          target_zdiff, min_trace, max_trace)
        if w is None:
            last_reason = StackupInfeasible(
                f"{target_zdiff:.1f} ohm differential not reachable at gap {s:.3f} mm within "
                f"[{min_trace:.3f}, {max_trace:.1f}] mm width. Binding constraint: max_trace.",
                binding="max_trace", detail={"target": target_zdiff, "gap": s})
            continue
        return w, s
    if last_reason is not None:
        raise last_reason
    raise StackupInfeasible(
        f"no diff-pair gap >= min_space={min_space:.3f} mm available. "
        f"Binding constraint: min_space.",
        binding="min_space", detail={"min_space": min_space})


# --------------------------------------------------------------------------- target parsing


def _normalize_targets(targets: dict) -> dict[str, dict]:
    """Normalize ``{name: 50}`` / ``{name: {'type':'diff','z0':100,...}}`` into a canonical
    ``{name: {'type','z0'}}`` dict. Unknown types are rejected loudly."""
    out: dict[str, dict] = {}
    for name, spec in (targets or {}).items():
        if isinstance(spec, (int, float)):
            spec = {"type": "se", "z0": float(spec)}
        if not isinstance(spec, dict) or "z0" not in spec:
            raise ValueError(f"target {name!r}: expected a number or {{'type','z0'}} dict")
        kind = str(spec.get("type", "se")).lower()
        if kind in ("se", "single", "single_ended", "single-ended"):
            kind = "se"
        elif kind in ("diff", "differential", "pair", "diff_pair"):
            kind = "diff"
        else:
            raise ValueError(f"target {name!r}: unknown type {spec.get('type')!r} "
                             "(use 'se' or 'diff')")
        out[str(name)] = {"type": kind, "z0": float(spec["z0"])}
    return out


# --------------------------------------------------------------------------- the solver


def solve_stackup(copper_layers: int, targets: dict, profile: str | dict = "auto") -> dict:
    """Solve stackup + trace geometries for the given impedance targets.

    Args:
      copper_layers: requested copper-layer count (must match a fab profile's menu).
      targets: ``{class_name: z0}`` or ``{class_name: {'type':'se'|'diff', 'z0': ohms}}``.
      profile: a profile name (see :func:`list_profiles`), a loaded profile dict, or ``"auto"``
        to pick the first bundled profile with the requested layer count.

    Returns ``{profile, stackup, layer_roles, signal_layers, geometries}`` where ``geometries``
    maps each class name to ``{type, z0_target, layers: {layer_id: {width, gap?, kind, z0}},
    track_width, diff_gap?}`` — ``track_width`` is the solved width on the PRIMARY routing layer
    (outermost signal layer), the value wired into the net class.

    Raises :class:`StackupInfeasible` (with ``.binding``) when any target cannot be met.
    """
    copper_layers = int(copper_layers)
    if isinstance(profile, dict):
        prof = check_profile(profile)
    elif profile in (None, "", "auto"):
        cands = profiles_for_layers(copper_layers)
        if not cands:
            raise ValueError(
                f"no bundled fab profile builds {copper_layers} copper layers; "
                f"available profiles: {', '.join(list_profiles())}")
        prof = cands[0]
    else:
        prof = get_profile(str(profile))
    if int(prof.get("copper_layers", 0)) != copper_layers:
        raise ValueError(
            f"profile {prof.get('name')!r} builds {prof.get('copper_layers')} copper layers, "
            f"not {copper_layers}; pick a matching profile ({', '.join(list_profiles())})")

    norm = _normalize_targets(targets)
    if not norm:
        raise ValueError("no impedance targets given")

    layers = copy.deepcopy(prof["stackup_layers"])
    roles = list(prof.get("layer_roles") or ["signal"] * copper_layers)
    cu_ids = schema.copper_layer_ids(copper_layers)
    signal_layers = [cu for cu, role in zip(cu_ids, roles) if role == "signal"]
    if not signal_layers:
        raise ValueError(f"profile {prof.get('name')!r} has no signal layers")

    min_trace = float(prof.get("min_trace", 0.09))
    min_space = float(prof.get("min_space", 0.09))
    max_trace = float(prof.get("max_trace", 5.0))
    gap_menu = [float(g) for g in prof.get("diff_gaps", [])]

    # A board-shaped dict so the SAME layer classifier the impedance checker uses drives us.
    em_rules = {"layer_roles": dict(zip(cu_ids, roles)),
                "solder_mask": prof.get("solder_mask", DEFAULT_MASK),
                "etch_mm": float(prof.get("etch_mm", DEFAULT_ETCH_MM)),
                "roughness_um": float(prof.get("roughness_um", 0.0))}
    index = _Board({"stackup": {"layers": layers}, "rules": em_rules})

    geometries: dict[str, dict] = {}
    for name, spec in norm.items():
        per_layer: dict[str, dict] = {}
        for cu in signal_layers:
            refs = index.references(cu, None)
            section = index.section(cu, refs)         # the checker's own cross-section
            kind, h, er = _describe(section)
            planes = [refs[s][0] for s in ("above", "below") if s in refs]
            if spec["type"] == "se":
                w = solve_se_width(spec["z0"], section, min_trace, max_trace)
                z = _forward_se(w, section)
                per_layer[cu] = {"width": round(w, 4), "kind": kind, "z0": round(z, 2),
                                 "h": h, "er": er, "ref_planes": len(planes),
                                 "reference_layers": planes}
            else:
                w, s = solve_diff_geometry(spec["z0"], section,
                                           min_trace, min_space, gap_menu, max_trace)
                z = _forward_diff(w, s, section)
                per_layer[cu] = {"width": round(w, 4), "gap": round(s, 4), "kind": kind,
                                 "z0": round(z, 2), "h": h, "er": er,
                                 "ref_planes": len(planes), "reference_layers": planes}
        primary = per_layer[signal_layers[0]]
        entry: dict[str, Any] = {"type": spec["type"], "z0_target": spec["z0"],
                                 "layers": per_layer,
                                 "track_width": primary["width"]}
        if spec["type"] == "diff":
            entry["diff_gap"] = primary["gap"]
        geometries[name] = entry

    return {
        "profile": prof.get("name"),
        "stackup": {"copper_layers": copper_layers,
                    "thickness": float(prof.get("board_thickness", 1.6)),
                    "layers": layers},
        "layer_roles": dict(zip(cu_ids, roles)),
        "em_rules": em_rules,
        "signal_layers": signal_layers,
        "min_trace": min_trace, "min_space": min_space,
        "via": dict(prof.get("via", {})),
        "geometries": geometries,
    }


# --------------------------------------------------------------------------- board wiring


def apply_solution(board: dict, solution: dict, net_map: dict[str, list[str]] | None = None,
                   clearance: float | None = None) -> dict:
    """Write a solved stackup + net classes into a board document dict (mutates ``board``).

    * ``board['stackup']`` is replaced by the solved stackup (layer order + heights).
    * Each geometry becomes/updates a ``board['net_classes']`` entry with the solved
      ``track_width`` (+ ``diff_gap`` for pairs) and the profile's via dims — the exact keys
      ``autoroute._track_width`` / ``_via_dims`` / ``_diff_gap`` and DRC ``_clearance_for`` read,
      so routing and rule checks honour the solve with no further wiring.
    * ``net_map`` optionally assigns existing nets to the new classes:
      ``{'diff_100': ['USB_DP', 'USB_DN'], ...}``.

    Returns ``{classes: [...], assigned: {net: class}}`` for reporting.
    """
    board["stackup"] = copy.deepcopy(solution["stackup"])
    board.setdefault("rules", {}).update(copy.deepcopy(solution["em_rules"]))
    ncs = board.setdefault("net_classes", {})
    via = solution.get("via", {})
    clr = float(clearance) if clearance is not None else max(
        float(solution.get("min_space", 0.09)),
        float(board.get("rules", {}).get("clearance", 0.0)))
    for name, geo in solution["geometries"].items():
        cls = dict(ncs.get(name, {}))
        cls["clearance"] = clr
        cls["track_width"] = float(geo["track_width"])
        if geo["type"] == "diff":
            cls["diff_gap"] = float(geo["diff_gap"])
        if via.get("diameter"):
            cls["via_diameter"] = float(via["diameter"])
        if via.get("drill"):
            cls["via_drill"] = float(via["drill"])
        cls["z0_target"] = float(geo["z0_target"])   # ecad_run_sicheck verifies the routing
        cls["z0_type"] = geo["type"]
        ncs[name] = cls
    assigned: dict[str, str] = {}
    if net_map:
        known = {n.get("name"): n for n in board.get("nets", []) if isinstance(n, dict)}
        for cls_name, nets in net_map.items():
            if cls_name not in ncs:
                raise ValueError(f"net_map references unknown class {cls_name!r}")
            for net in nets or []:
                if net not in known:
                    board.setdefault("nets", []).append({"name": net, "class": cls_name})
                else:
                    known[net]["class"] = cls_name
                assigned[net] = cls_name
    return {"classes": sorted(solution["geometries"]), "assigned": assigned}

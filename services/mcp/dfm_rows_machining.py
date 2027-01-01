"""Machining DfM screens based on authored holes and exact edge-analysis evidence.

The mill screens cover straight concave edges and cylindrical blends parallel to the
selected tool axis only; they are not a tool-accessibility or collision analysis.
"""
from __future__ import annotations

import os
import re
import math

import numpy as np

from services.mcp.dfm_common import (DfmEvidenceError, fix_proposal, make_row,
                                     not_applicable, not_evaluated, num, op_edit_param,
                                     op_fillet, region, unit)
from services.research.machining_reference import machining_ref_get
from services.research.machining import tap_drill

PROCESSES = frozenset(("cnc_mill", "lathe"))
CHECKS = ("sharp_internal_corners", "internal_corner_radius", "hole_depth_diameter",
          "drill_size", "pocket_depth_reach", "pocket_depth_width", "hole_edge_distance",
          "counterbore_fastener", "countersink_fastener", "tap_drill_size",
          "tap_engagement", "tolerance_feasibility", "sealed_cavities")


def _parallel(a, b):
    try:
        x, y = unit(a), unit(b)
    except (TypeError, ValueError):
        return False
    # Floating-point direction comparison, not a manufacturing angular tolerance.
    return abs(abs(sum(p * q for p, q in zip(x, y))) - 1.0) <= 1e-9


def _machines(job_part, part_id):
    """Whether a CAM job's ``part`` is this document. A job opened from a file names its part by path."""
    from services.mcp.cad_asm_tools import _open_docs_by_path
    if not isinstance(job_part, dict):
        return False
    if job_part.get("doc_id"):
        return str(job_part["doc_id"]) == part_id
    path = job_part.get("path")
    return bool(path) and _open_docs_by_path().get(os.path.realpath(path), {}).get("doc_id") == part_id


def _cam_tool(ctx, diameter=None):
    """The smallest flat end mill of the current CAM job, when that job machines the checked part."""
    from services.mcp import cam_tools, core_bridge as cb
    job = cam_tools._CAM.get("doc_id")
    if not job:
        return None
    try:
        tree = (cb.call("cam_tree", {"doc_id": job}) or {}).get("tree") or {}
        if not _machines(tree.get("part"), ctx.part_id):
            return None
        library = tree.get("tools") or []
        if isinstance(library, dict):
            library = library.get("tools") or []
        tools = [t for t in library if isinstance(t, dict) and t.get("type") == "endmill_flat"
                 and num(t.get("diameter")) is not None and num(t["diameter"]) > 0
                 and (diameter is None or math.isclose(num(t["diameter"]), diameter, abs_tol=1e-7))]
        return min(tools, key=lambda t: num(t["diameter"])) if tools else None
    except Exception:
        return None


def _tool(ctx):
    raw = ctx.options.get("tool_diameter_mm")
    if raw is not None:
        diameter = num(raw)
        source = "Caller-specified tool_diameter_mm"
        assumption = "Uses the caller-specified end mill diameter."
    else:
        selected = _cam_tool(ctx)
        if selected:
            diameter = num(selected["diameter"])
            source = f"Current CAM job tool library, tool {selected.get('number')}"
            assumption = "Uses the smallest flat end mill in this part's current CAM job; confirm that it cuts these features."
        else:
            diameter = num(ctx.rule_or_none("min_tool_diameter_mm"))
            source = ctx.rule_source("min_tool_diameter_mm")
            assumption = "Uses the profile's cited smallest assumed end mill, not an actual tool library."
            if not source:
                diameter = None
    if diameter is None or diameter <= 0:
        raise DfmEvidenceError("A positive tool_diameter_mm, CAM flat end mill, or cited profile tool is required")
    return diameter, source, assumption


def _tool_or_none(ctx):
    """``_tool``, or Nones when no cutter is known and the caller named none."""
    try:
        return _tool(ctx)
    except DfmEvidenceError:
        if ctx.options.get("tool_diameter_mm") is not None:
            raise
        return None, None, "No cutter is selected; a sharp corner cannot be milled with any end mill."


def _edge_data(ctx):
    result = ctx.edge_analysis(min_dihedral_dev_deg=0, kinds=("concave",))
    if result.get("truncated") or result.get("blends_truncated") or result.get("complete") is False:
        raise DfmEvidenceError("edge analysis is incomplete or truncated")
    if result.get("unclassified_count"):
        raise DfmEvidenceError("edge analysis includes unclassified edges")
    return result


def _owners(ctx, ids, edge_owner=None):
    owners = [edge_owner]
    for sid in ids:
        face = ctx.face(sid)
        if face:
            owners.append(face.get("owner_feature"))
    return owners


def _verified_corner(ctx, op, point, minimum, target):
    """Accept only a rebuilt clone with a qualifying nearby cylindrical blend."""
    from services.mcp.dfm_common import DfmContext
    from services.mcp.dfm_fix_verify import verify_fix_ops

    def measure(doc_id):
        clone = ctx if doc_id == ctx.doc_id else DfmContext(
            doc_id, ctx.process, ctx.profile, ctx.direction,
            ctx.direction_source, options=ctx.options)
        data = _edge_data(clone)
        candidates = []
        for blend in data.get("concave_blends", []):
            center = blend.get("center")
            radius = num(blend.get("radius_mm"))
            if (blend.get("surf") == "cylinder" and radius is not None
                    and isinstance(center, (list, tuple)) and len(center) == 3
                    and _parallel(blend.get("axis"), ctx.direction)):
                distance = math.dist(point, center)
                if distance <= 2 * target:
                    candidates.append({"radius_mm": radius, "distance_mm": distance,
                                       "face_sid": blend.get("face_sid")})
        return candidates

    evidence = verify_fix_ops(ctx.doc_id, [op], measure, saved=ctx.fix_trials().saved)
    before = evidence.get("before") or []
    after = evidence.get("after") or []
    measured = max((x["radius_mm"] for x in after), default=0)
    previous = max((x["radius_mm"] for x in before), default=0)
    if (not evidence.get("builds") or evidence.get("error")
            or measured + 1e-6 < minimum or measured <= previous + 1e-6):
        return None
    return evidence

def _corners(ctx, name):
    if ctx.process != "cnc_mill":
        return not_applicable(name, "End-mill corner geometry applies to milling, not turning.")
    diameter, tool_source, assumption = _tool_or_none(ctx)
    minimum = target = None
    if diameter is not None:
        ratio = num(ctx.rule("internal_corner_radius_tool_ratio_min"))
        if ratio is None or ratio <= 0:
            raise DfmEvidenceError("internal_corner_radius_tool_ratio_min must be positive")
        minimum = diameter * ratio / 2
        recommended = num(ctx.rule_or_none("internal_corner_radius_tool_ratio_recommended"))
        target = diameter * max(ratio, recommended or ratio) / 2
    source = ctx.rule_source("internal_corner_radius_tool_ratio_min")
    data = _edge_data(ctx)
    findings, radii = [], []
    if name == "sharp_internal_corners":
        for edge in data.get("edges", []):
            if edge.get("kind") != "concave" or edge.get("curve") != "line":
                continue
            try:
                unit(edge.get("dir"))
            except ValueError as exc:
                raise DfmEvidenceError("concave straight edge direction unavailable") from exc
            if not _parallel(edge["dir"], ctx.direction):
                continue
            p, faces = edge.get("mid"), edge.get("faces") or []
            if not isinstance(p, (list, tuple)) or len(p) != 3 or len(faces) != 2:
                raise DfmEvidenceError("concave edge is missing midpoint or adjacent face IDs")
            findings.append((region(faces=faces, built_by=_owners(ctx, faces, edge.get("owner_feature")),
                                    centroid=p, edge_sid=edge.get("sid"), radius_mm=0), p))
    else:
        for blend in data.get("concave_blends", []):
            if blend.get("surf") != "cylinder":
                continue
            try:
                unit(blend.get("axis"))
            except ValueError as exc:
                raise DfmEvidenceError("concave cylindrical blend axis unavailable") from exc
            if not _parallel(blend["axis"], ctx.direction):
                continue
            radius = num(blend.get("radius_mm"))
            if radius is None or radius <= 0:
                raise DfmEvidenceError("concave cylindrical blend is missing its radius")
            radii.append(radius)
            if minimum is None or radius >= minimum:
                continue
            p = blend.get("center")
            faces = [blend.get("face_sid")] + (blend.get("adjacent_faces") or [])
            if not isinstance(p, (list, tuple)) or len(p) != 3 or not blend.get("face_sid"):
                raise DfmEvidenceError("concave blend is missing its center or face ID")
            owner = ctx.feature(blend.get("owner_feature"))
            op = (op_edit_param(owner["id"], radius=target)
                  if owner and owner.get("type") == "fillet"
                  and num((owner.get("params") or {}).get("radius")) is not None else None)
            findings.append((region(faces=faces, built_by=_owners(ctx, faces, blend.get("owner_feature")),
                                    centroid=p, radius_mm=radius), op))
    if minimum is None and radii:
        return not_evaluated(name, f"The smallest vertical corner radius is {min(radii):g} mm, so the finishing cutter may be "
                             f"at most {2 * min(radii):g} mm in diameter. Pass tool_diameter_mm to check a cutter.",
                             metrics={"smallest_radius_mm": min(radii)})
    shown = findings[:ctx.limit]
    proposals = []
    if ctx.options.get("verify_fixes", True) and target is not None:
        for location, value in shown[:5]:
            op = (op_fillet("Mill corner radius", target, [value])
                  if name == "sharp_internal_corners" else value)
            if op is None:
                continue
            evidence = _verified_corner(ctx, op, location["centroid"], minimum, target)
            if evidence:
                proposals.append(fix_proposal(
                    "Increase the corner radius", [op], rule=source or tool_source or "",
                    kind="fillet" if name == "sharp_internal_corners" else "edit_param",
                    effect="Increase the internal corner radius; verify fit and accessibility.",
                    verified=True, verification=evidence))
    if name == "internal_corner_radius" and findings:
        note = "Existing corner blend is smaller than the selected cutter radius; revise its owning fillet or use a smaller cutter."
    else:
        note = (f"{len(findings)} sharp vertical internal corners cannot be made by "
                + ("the selected end mill." if diameter else "an end mill, which leaves at least its own radius.")
                if findings else "No sharp vertical straight concave edges found in the evaluated direction.")
    if name == "internal_corner_radius" and not findings:
        note = "No undersized vertical cylindrical corner blends found."
    return make_row(name, "fail" if findings else "pass", note, basis="C1 exact edge and concave-blend geometry",
                    confidence="measured", assumptions=[assumption, "Only straight edges and cylindrical blends parallel to the selected direction are screened; access is not checked."],
                    metrics={"finding_count": len(findings), **({"tool_diameter_mm": diameter} if diameter else {})},
                    limits={"minimum_radius_mm": minimum, "proposed_radius_mm": target} if diameter else {},
                    regions=[r for r, _ in shown],
                    fix=([("Round the corner with at least the radius of the cutter; pass tool_diameter_mm to get "
                           "verified fillets, or relieve the corner (dogbone) when a square part must fit in.")
                          if name == "sharp_internal_corners" else "Increase the corner radius or select a smaller cutter."]
                         if findings else []),
                    fix_ops=proposals,
                    omitted=max(0, len(findings) - len(shown)), detail=ctx.detail, rule=source)


def _hole_faces(ctx, feature):
    fid = feature.get("id")
    return [f for f in ctx.faces() if fid and f.get("owner_feature") == fid
            and f.get("surf") == "cylinder"]


def _holes(ctx):
    return [f for f in ctx.features() if str(f.get("type", "")).casefold() == "hole"]


def _without_holes(ctx, name, evidence):
    """The row of a part without anything to check: not_applicable once its faces are known."""
    if not ctx.faces():
        raise DfmEvidenceError(evidence)
    return not_applicable(name, evidence)


def _bore_region(bore, **numbers):
    return region(faces=bore["faces"], built_by=[bore["built_by"]], centroid=bore["centroid"],
                  diameter_mm=bore["diameter_mm"], **numbers)


def _hole_depth(ctx):
    name = "hole_depth_diameter"
    limit = num(ctx.rule("hole_max_depth_to_dia_standard"))
    if limit is None or limit <= 0:
        raise DfmEvidenceError("hole_max_depth_to_dia_standard must be positive")
    findings, unknown, authored, checked = [], [], set(), 0
    holes = _holes(ctx)
    for f in holes:
        params = f.get("params") or {}
        diameter, depth = num(params.get("diameter", params.get("dia"))), num(params.get("depth"))
        end = str(params.get("end") or "blind").casefold()
        if end != "blind" or diameter is None or depth is None or diameter <= 0 or depth <= 0:
            continue
        authored.add(f.get("id"))
        checked += 1
        if depth / diameter <= limit:
            continue
        faces = _hole_faces(ctx, f)
        located = [face for face in faces if face.get("sid") and face.get("centroid") is not None]
        if not located:
            unknown.append(str(f.get("id")))
            continue
        r = region(faces=[x.get("sid") for x in faces], built_by=[f.get("id")],
                   centroid=located[0]["centroid"], diameter_mm=diameter, depth_mm=depth,
                   depth_to_diameter=depth / diameter)
        findings.append((r, op_edit_param(f["id"], depth=diameter * limit)))
    # Through holes, and holes made by cuts or imported, state no depth: measure those.
    try:
        bores = ctx.bores()
    except Exception as exc:  # noqa: BLE001 - authored findings stand without it
        bores = []
        unknown.append(f"measured bores ({exc})")
    for f in holes:
        if f.get("id") not in authored and not any(b["built_by"] == f.get("id") for b in bores):
            unknown.append(str(f.get("id")))
    for bore in bores:
        if bore["built_by"] in authored:
            continue
        checked += 1
        ratio = bore["depth_mm"] / bore["diameter_mm"]
        if ratio > limit * (1 + 1e-6):
            findings.append((_bore_region(bore, depth_mm=bore["depth_mm"], depth_to_diameter=ratio), None))
    if not checked and not unknown:
        return _without_holes(ctx, name, "The part has no round holes.")
    if unknown and not findings:
        return not_evaluated(name, "Hole depth, diameter, or located bore geometry unavailable for: " + ", ".join(unknown))
    findings.sort(key=lambda item: -item[0]["depth_to_diameter"])
    shown = findings[:ctx.limit]
    source = ctx.rule_source("hole_max_depth_to_dia_standard")
    fixes = [fix_proposal("Shorten the hole if its function permits", [op], rule=source or "", kind="edit_param",
                          effect="Bring the authored depth within the standard-drill planning ratio; alternatively select deep-hole tooling.")
             for _, op in shown if op]
    return make_row(name, "warn" if findings else "pass",
                    f"{len(findings)} of {checked} holes are deeper than {limit:g} times their diameter (deepest "
                    f"{findings[0][0]['depth_to_diameter']:.1f}); review drill reach and chip evacuation." if findings
                    else f"All {checked} holes are at most {limit:g} times as deep as wide.",
                    basis="Authored blind hole dimensions; other holes measured on the part", confidence="measured",
                    assumptions=["Each hole is drilled from one side."]
                                + (["Not measured: " + ", ".join(unknown)] if unknown else []),
                    limits={"depth_to_diameter_max": limit}, metrics={"holes_checked": checked},
                    regions=[r for r, _ in shown],
                    fix=["Shorten or widen the hole, drill a through hole from both sides, counterbore it from one side, "
                         "or plan deep-hole tooling."] if findings else [],
                    fix_ops=fixes,
                    omitted=max(0, len(findings) - len(shown)), detail=ctx.detail, rule=source)


def _drill_size(ctx):
    name = "drill_size"
    record = machining_ref_get("metric-preferred-drill-series")
    if not record.get("ok"):
        raise DfmEvidenceError("ISO 235 preferred drill series unavailable")
    # ISO 235:2016 Tables 1-3; ranges and increments come from the curated reference.
    series = [(*(float(x) for x in span.split("-")), float(step)) for span, step in record["record"]["table"]["rows"]]
    largest = max(hi for _, hi, _ in series)

    def preferred(d):
        for lo, hi, step in series:
            if lo <= d <= hi:
                return min(hi, max(lo, lo + round((d - lo) / step) * step))
        return None

    holes = _holes(ctx)
    findings, unknown, checked, bored = [], [], 0, 0
    for f in holes:
        d = num((f.get("params") or {}).get("diameter", (f.get("params") or {}).get("dia")))
        if d is not None and d > largest:
            bored += 1
            continue
        nearest = None if d is None else preferred(d)
        if nearest is None:
            unknown.append(str(f.get("id")))
            continue
        checked += 1
        if math.isclose(d, nearest, rel_tol=0, abs_tol=1e-7):
            continue
        faces = _hole_faces(ctx, f)
        located = [face for face in faces if face.get("sid") and face.get("centroid") is not None]
        if not located:
            unknown.append(str(f.get("id")))
            continue
        findings.append((region(faces=[face.get("sid") for face in faces], built_by=[f.get("id")],
                                centroid=located[0]["centroid"], diameter_mm=d, preferred_diameter_mm=nearest),
                         op_edit_param(f["id"], diameter=nearest)))
    owned = {f.get("id") for f in holes}
    for bore in ctx.bores():
        if bore["built_by"] in owned:
            continue
        nearest = preferred(bore["diameter_mm"])
        if nearest is None:
            bored += 1
            continue
        checked += 1
        if not math.isclose(bore["diameter_mm"], nearest, rel_tol=0, abs_tol=1e-4):
            findings.append((_bore_region(bore, preferred_diameter_mm=nearest), None))
    if unknown and not findings:
        return not_evaluated(name, "Preferred drill size or located bore geometry unavailable for: " + ", ".join(unknown))
    if not checked and not unknown:
        return _without_holes(ctx, name, f"All {bored} holes are larger than {largest:g} mm; those are bored or milled, not drilled."
                              if bored else "The part has no round holes.")
    source = "ISO 235:2016 Tables 1-3, preferred metric twist drill diameters"
    shown = findings[:ctx.limit]
    fixes = [fix_proposal("Consider the preferred drill diameter if fit permits", [op], rule=source, kind="edit_param",
                          effect="Select a preferred metric diameter; confirm fit, tolerance and stocked tooling.")
             for _, op in shown if op]
    return make_row(name, "warn" if findings else "pass",
                    f"{len(findings)} of {checked} holes use a non-preferred metric drill size." if findings
                    else "Hole diameters are in the preferred metric series.",
                    basis="Authored hole diameters, other holes as measured, and preferred metric series", confidence="table",
                    assumptions=["Non-preferred sizes may be intentional; tapped, reamed and bored holes may use other tooling."]
                                + (["Not checked: " + ", ".join(unknown)] if unknown else []),
                    metrics={"holes_checked": checked}, regions=[r for r, _ in shown],
                    fix=["Consider a preferred drill diameter if fit permits."] if findings else [],
                    fix_ops=fixes, omitted=max(0, len(findings) - len(shown)), detail=ctx.detail, rule=source)


def _located_feature(ctx, f):
    faces = [x for x in ctx.faces() if x.get("owner_feature") == f.get("id") and x.get("sid")]
    located = next((x for x in faces if x.get("centroid") is not None), None)
    if located is None:
        raise DfmEvidenceError(f"Located surviving faces unavailable for feature {f.get('id')}")
    return faces, located["centroid"]


def _tap_engagement(ctx):
    threads = [f for f in ctx.features() if f.get("type") == "thread"
               and str((f.get("params") or {}).get("style", "external")).casefold()
               in ("internal", "tapped", "bore") and not f.get("suppressed")]
    for hole in _holes(ctx):  # a tapped hole has at most as much thread as it is deep
        params = hole.get("params") or {}
        if str(params.get("style")).casefold() not in ("tap", "tapped") or hole.get("suppressed"):
            continue
        depth = num(params.get("depth")) if str(params.get("end") or "blind").casefold() == "blind" else max(
            (b["depth_mm"] for b in ctx.bores() if b["built_by"] == hole.get("id")), default=None)
        size = next((params.get(k) for k in ("thread", "tap", "size", "standard") if isinstance(params.get(k), str)), None)
        threads.append({"id": hole.get("id"), "params": {"size": size, "length": depth}})
    if not threads:
        return _without_holes(ctx, "tap_engagement", "The part has no tapped holes or internal threads.")
    reference = machining_ref_get("nord-lock-thread-engagement")
    if not reference.get("ok"):
        raise DfmEvidenceError("Cited thread engagement guidance is unavailable")
    key = ctx.material_key()
    if key.startswith("alu"):
        category = "aluminum"
    elif key.startswith(("steel", "stainless")):
        category = "steel"
    else:
        raise DfmEvidenceError(f"Thread engagement guidance covers steel and aluminium, not {key!r}")
    ratio = next((num(row[1]) for row in reference["record"]["table"]["rows"]
                  if row[0] == category), None)
    if ratio is None or ratio <= 0:
        raise DfmEvidenceError("Thread engagement ratio is unavailable")
    findings, missing = [], []
    for feature in threads:
        params = feature.get("params") or {}
        size = params.get("size")
        match = re.fullmatch(r"M(\d+(?:\.\d+)?)(?:x[\d.]+)?", size, re.IGNORECASE) if isinstance(size, str) else None
        major = num(params.get("major_dia")) or (float(match.group(1)) if match else None)
        length = num(params.get("length"))
        if (major is None or major <= 0 or length is None or length <= 0
                or num(params.get("turns")) not in (None, 0)):
            missing.append(str(feature.get("id")))
            continue
        if length < ratio * major:
            try:
                faces, center = _located_feature(ctx, feature)
            except DfmEvidenceError:
                missing.append(str(feature.get("id")))
                continue
            findings.append(region(faces=[f["sid"] for f in faces], built_by=[feature.get("id")],
                                   centroid=center, available_thread_length_mm=length,
                                   nominal_diameter_mm=major, guideline_engagement_mm=ratio * major))
    source = "Nord-Lock, The Experts: Thread engagement in a tapped hole (steel 1d, aluminium 2d)"
    if not findings and missing:
        raise DfmEvidenceError("Thread size or length unavailable for: " + ", ".join(missing))
    if not findings:
        return make_row("tap_engagement", "pass", f"All {len(threads)} internal threads are long enough for the engagement guideline.",
                        basis="authored internal-thread length and material-class planning guideline",
                        confidence="authored_params",
                        assumptions=["The screw reaches the full thread; the screw actually used is not measured here."],
                        metrics={"threads_checked": len(threads)}, limits={"engagement_to_diameter": ratio}, rule=source)
    return make_row("tap_engagement", "warn",
                    f"{len(findings)} of {len(threads)} threads are shorter than {ratio:g} times their diameter, the guideline in {category}.",
                    basis="authored internal-thread length and material-class planning guideline",
                    confidence="authored_params",
                    assumptions=["Authored thread length bounds available engagement; actual screw engagement and joint strength are not measured."]
                                + (["Some threads lack evaluable geometry: " + ", ".join(missing)] if missing else []),
                    metrics={"threads_checked": len(threads) - len(missing)},
                    limits={"engagement_to_diameter": ratio},
                    regions=findings[:ctx.limit], omitted=max(0, len(findings) - ctx.limit),
                    detail=ctx.detail, rule=source,
                    fix=["Increase available thread length if geometry and joint design permit."])


def _feature_findings(ctx, name, findings, source, checked, description):
    shown = findings[:ctx.limit]
    fixes = [fix_proposal(label, [op], rule=source or "", kind="edit_param",
                          effect="Confirm functional dimensions and tooling before applying.")
             for _, op, label in shown if op]
    return make_row(name, "warn" if findings else "pass", description, basis="Authored feature dimensions",
                    confidence="authored_params", metrics={"features_checked": checked},
                    assumptions=["Only the identified features and pockets are screened."],
                    regions=[r for r, _, _ in shown], fix=list(dict.fromkeys(label for _, _, label in shown)),
                    fix_ops=fixes, rule=source,
                    omitted=max(0, len(findings) - len(shown)), detail=ctx.detail)


def _pocket_depth(ctx):
    name = "pocket_depth_reach"
    if ctx.process != "cnc_mill":
        return not_applicable(name, "End-mill pocket reach applies to milling, not turning.")
    cuts = [f for f in ctx.features()
            if f.get("type") == "extrude" and (f.get("params") or {}).get("mode") == "cut"]
    pockets = _pockets(ctx)
    if not cuts and not pockets:
        return _without_holes(ctx, name, "No pocket was found: no cut extrusion and no flat floor between parallel walls.")
    try:
        diameter, _, _ = _tool(ctx)
    except DfmEvidenceError as exc:
        if not pockets:
            raise
        deepest = max(p["depth"] for p in pockets)
        return not_evaluated(name, f"{exc}. The deepest pocket is {deepest:.4g} mm, so the cutter needs at least that much reach.",
                             metrics={"deepest_pocket_mm": deepest})
    tool = _cam_tool(ctx, diameter)
    reach = num(tool.get("flute_length")) if tool else None
    source = (f"Current CAM job tool {tool.get('number')} flute_length" if reach and reach > 0
              else ctx.rule_source("pocket_max_depth_to_tool_dia"))
    if reach is None or reach <= 0:
        limit = num(ctx.rule_or_none("pocket_max_depth_to_tool_dia"))
        if limit is None or limit <= 0 or not source:
            raise DfmEvidenceError("Selected tool flute length or cited pocket reach rule is required")
        reach = diameter * limit
    findings, unknown, judged = [], [], set()
    numbers = {"tool_diameter_mm": diameter, "flute_reach_mm": reach}
    for f in cuts:
        p = f["params"]
        depth = num(p.get("depth"))
        if (p.get("end") or "blind") != "blind" or depth is None or depth <= 0:
            if not any(f.get("id") in q["region"]["built_by"] for q in pockets):
                unknown.append(str(f.get("id")))
            continue
        judged.add(f.get("id"))
        if depth > reach:
            faces, center = _located_feature(ctx, f)
            findings.append((region(faces=[x["sid"] for x in faces], built_by=[f["id"]],
                                    centroid=center, depth_mm=depth,
                                    depth_to_tool_diameter=depth / diameter, **numbers),
                             op_edit_param(f["id"], depth=reach),
                             "Reduce pocket depth if function permits"))
    for pocket in pockets:
        if judged.isdisjoint(pocket["region"]["built_by"]) and pocket["depth"] > reach * (1 + 1e-6):
            findings.append(({**pocket["region"], "depth_mm": round(pocket["depth"], 3),
                              "depth_to_tool_diameter": round(pocket["depth"] / diameter, 3), **numbers}, None,
                             "Reduce the pocket depth, use a longer or larger cutter, or machine it from another side"))
    if unknown and not findings:
        raise DfmEvidenceError("Blind pocket depth unavailable for feature " + ", ".join(unknown))
    checked = len(judged) + sum(judged.isdisjoint(p["region"]["built_by"]) for p in pockets)
    return _feature_findings(ctx, name, findings, source, checked,
                             (f"{len(findings)} of {checked} pockets are deeper than the {reach:g} mm the {diameter:g} mm cutter reaches; "
                              if findings else f"All {checked} pockets are within the {reach:g} mm the {diameter:g} mm cutter reaches; ")
                             + "access is not measured.")


def _fastener_checks(ctx, name):
    holes = _holes(ctx)
    style = "cbore" if name == "counterbore_fastener" else "tap"
    holes = [f for f in holes if (f.get("params") or {}).get("style") == style]
    if not holes:
        return _without_holes(ctx, name, f"No hole feature has style '{style}'; imported or cut holes name no screw or thread to compare with.")
    ref = machining_ref_get("metric-shcs-counterbore") if style == "cbore" else None
    if ref is not None and not ref.get("ok"):
        raise DfmEvidenceError("Metric socket-head counterbore reference unavailable")
    table = ref["record"]["table"]["rows"] if ref else []
    names = {"diameter": "hole" if style == "cbore" else "tap drill", "cbore_d": "counterbore", "cbore_depth": "counterbore depth"}
    source = ("ISO 4762:2004 head dimensions / ISO 273:1979 normal clearance; "
              "metric socket-head counterbore planning table" if ref else
              "Machinery's Handbook 31st ed. tap-drill sizes / ISO 2306 / ASME B94.9")
    findings, changed = [], []
    for f in holes:
        p = f["params"]
        designation = next((p.get(k) for k in ("thread", "tap", "screw", "fastener", "bolt", "size")
                            if isinstance(p.get(k), str) and p.get(k)), None)
        if designation is None:
            raise DfmEvidenceError(f"Fastener/thread designation unavailable for feature {f.get('id')}")
        changes = {}
        if style == "cbore":
            spec = next((r for r in table if r[0].casefold() == designation.casefold()), None)
            shaft, bore, depth = num(p.get("diameter")), num(p.get("cbore_d")), num(p.get("cbore_depth"))
            if spec is None or any(v is None or v <= 0 for v in (shaft, bore, depth)):
                raise DfmEvidenceError(f"Counterbore dimensions or matching fastener table unavailable for {f.get('id')}")
            for key, measured, required in (("diameter", shaft, spec[1]), ("cbore_d", bore, spec[2]),
                                            ("cbore_depth", depth, spec[3])):
                if measured < required:
                    changes[key] = required
        else:
            answer = tap_drill(designation)
            diameter = num(p.get("diameter"))
            target = num((answer.get("answer") or {}).get("tap_drill_mm"))
            if answer.get("ok") is False or target is None or diameter is None or diameter <= 0:
                raise DfmEvidenceError(f"Tap drill size or diameter unavailable for {f.get('id')}")
            if not math.isclose(diameter, target, rel_tol=0, abs_tol=1e-7):
                changes["diameter"] = target
        if changes:
            faces, center = _located_feature(ctx, f)
            changed.append(f"{f['id']} ({designation}): " + ", ".join(
                f"{names[key]} is {num(p.get(key)):g} mm, should be {value:g}" for key, value in changes.items()))
            findings.append((region(faces=[x["sid"] for x in faces], built_by=[f["id"]],
                                    centroid=center, designation=designation, proposed_params=changes),
                             op_edit_param(f["id"], **changes),
                             "Consider the matching fastener or tap-drill dimensions"))
    return _feature_findings(ctx, name, findings, source, len(holes),
                             ("; ".join(changed[:5]) if changed else
                              f"All {len(holes)} holes fit the {'screws' if style == 'cbore' else 'threads'} they name")
                             + ". Check against the hardware you buy.")


def _pockets(ctx):
    """Flat floors between opposed parallel walls: ``[{width, depth, region}]``, measured once per check."""
    return ctx._memo("pockets", lambda: _measured_pockets(ctx))


def _measured_pockets(ctx):
    from services.mcp import core_bridge as cb
    faces = {f.get("sid"): f for f in ctx.faces() if f.get("sid")}
    neighbors = {}
    for edge in _edge_data(ctx).get("edges", []):
        if edge.get("kind") != "concave":
            continue
        pair = edge.get("faces") or []
        if len(pair) == 2:
            # In edge order, so that equally narrow pockets are named the same way each time.
            neighbors.setdefault(pair[0], {})[pair[1]] = None
            neighbors.setdefault(pair[1], {})[pair[0]] = None
    pockets = []

    def extent(wall, normal):
        """``(lowest, highest, whole, height)`` of a wall: its reach across it, along it and along the
        tool axis, whether its triangles cover all of it, as they do between straight edges, and how tall it is."""
        mesh = ctx.mesh()
        own = [i for i, info in enumerate(mesh.faces)
               if info.sid == wall.get("sid") and info.body == (wall.get("body") or 1)]
        corners = mesh.vertices[mesh.triangles[np.isin(mesh.tri_face, own)]]
        if not len(corners):
            raise DfmEvidenceError(f"pocket wall {wall.get('sid')} has no measurable height")
        points, up = corners.reshape(-1, 3), np.asarray(ctx.direction, dtype=float)
        along = (points - mesh.vertices[0]) @ np.array([normal, np.cross(up, normal), up]).T
        area = np.linalg.norm(np.cross(corners[:, 1] - corners[:, 0], corners[:, 2] - corners[:, 0]), axis=1).sum() / 2
        whole = math.isclose(area, num(wall.get("area_or_len")) or 0, rel_tol=1e-4)
        return along.min(axis=0), along.max(axis=0), whole, float(np.ptp(points @ up))

    for floor_sid, sides in neighbors.items():
        floor = faces.get(floor_sid, {})
        if floor.get("surf") not in ("plane", "flat") or not _parallel(floor.get("normal"), ctx.direction):
            continue
        walls = []
        for sid in sides:
            wall = faces.get(sid, {})
            try:
                normal = unit(wall.get("normal"))
                if wall.get("surf") not in ("plane", "flat") or abs(sum(a*b for a, b in zip(normal, ctx.direction))) > 1e-6:
                    continue
                center = [float(v) for v in wall["centroid"]]
            except (ValueError, TypeError, KeyError):
                continue
            walls.append((sid, wall, normal, center))
        pairs = [(i, j) for i, (_, _, na, ca) in enumerate(walls)
                 for j, (_, _, nb, cbp) in enumerate(walls[i + 1:], i + 1)
                 if sum(x*y for x, y in zip(na, nb)) <= -1 + 1e-6
                 and sum((y-x)*n for x, y, n in zip(ca, cbp, na)) > 0]
        if not pairs:
            continue
        # A floor between two pairs of walls is one pocket; its narrow side limits the cutter. A wall can face
        # hundreds of others across a floor, so those that are farther apart than the best pair are not measured.
        extents = {i: extent(walls[i][1], walls[i][2]) for i in sorted({i for pair in pairs for i in pair})}
        # Covers the chords of the mesh and walls up to 1.5 mrad from parallel.
        slack = 0.05 + 2e-3 * float(np.linalg.norm(np.ptp(ctx.mesh().vertices, axis=0)))

        def at_least(i, j):
            """No more than the distance between two walls. The second one faces the other way."""
            (lo, hi, whole, _), (lo_j, hi_j, whole_j, _) = extents[i], extents[j]
            turn = np.array([-1, -1, 1])
            other = np.sort([lo_j * turn, hi_j * turn], axis=0)
            gaps = np.maximum(0, np.maximum(other[0] - hi, lo - other[1]))
            return float(np.linalg.norm(gaps) if whole and whole_j else gaps[0]) - slack

        narrowest = None
        for least, i, j in sorted((at_least(i, j), i, j) for i, j in pairs):
            if narrowest and least > narrowest[0]:
                break
            try:
                # With its body named, the engine looks for a wall only there.
                answer = cb.call("eval_measure", {"doc_id": ctx.doc_id, "refs": [
                    {**wall, "body_id": wall.get("body") or 1} for wall in (walls[i][1], walls[j][1])]}) or {}
                width = num(answer.get("distance"))
            except Exception as exc:
                raise DfmEvidenceError(f"pocket side separation unavailable: {exc}") from exc
            if width is None or width <= 0:
                raise DfmEvidenceError("pocket side separation was not measured")
            narrowest = min(narrowest or (width, i, j), (width, i, j))
        width, i, j = narrowest
        (sid_a, a, _, ca), (sid_b, b, _, cbp) = walls[i], walls[j]
        depth = min(extents[i][3], extents[j][3])
        pockets.append({"floor": floor_sid, "width": width, "depth": depth, "region": region(faces=[floor_sid, sid_a, sid_b],
            built_by=[floor.get("owner_feature"), a.get("owner_feature"), b.get("owner_feature")],
            centroid=[(x+y)/2 for x, y in zip(ca, cbp)], pocket_width_mm=width, pocket_depth_mm=depth)})
    return sorted(pockets, key=lambda p: p["width"])


def _pocket_width(ctx):
    name = "pocket_depth_width"
    if ctx.process != "cnc_mill":
        return not_applicable(name, "Pocket width relative to end mills applies to milling.")
    diameter, source, assumption = _tool_or_none(ctx)
    pockets = _pockets(ctx)
    if not pockets:
        return _without_holes(ctx, name, "No concave pocket floor with opposed parallel planar walls was identified")
    limit = num(ctx.rule_or_none("pocket_max_depth_to_width"))
    if diameter is None and limit is None:
        return not_evaluated(name, f"The narrowest pocket is {min(p['width'] for p in pockets):.4g} mm wide. "
                                   "Pass tool_diameter_mm to check a cutter.")
    narrow = [p for p in pockets if diameter is not None and p["width"] < diameter * (1 - 1e-9)]
    deep = [p for p in pockets if limit and p not in narrow and p["depth"] > limit * p["width"] * (1 + 1e-6)]
    findings = (sorted(narrow, key=lambda p: p["width"])
                + sorted(deep, key=lambda p: p["width"] / p["depth"]))
    parts = ([f"{len(narrow)} pockets are narrower than the {diameter:g} mm cutter"] if narrow else []) + (
        [f"{len(deep)} pockets are deeper than {limit:g} times their width"] if deep else [])
    return make_row(
        name, "fail" if narrow else "warn" if deep else "pass",
        "; ".join(parts) + "." if parts else f"All {len(pockets)} pockets suit the cutter and their depth.",
        basis="concave floor adjacency, exact opposed planar-face separation and wall height",
        confidence="measured", assumptions=([assumption] if diameter else []) + [
            "Only identified opposed parallel planar walls sharing a concave floor are screened."],
        metrics={"pairs_checked": len(pockets), **({"tool_diameter_mm": diameter} if diameter else {})},
        limits={**({"minimum_width_mm": diameter} if diameter else {}), **({"depth_to_width_max": limit} if limit else {})},
        regions=[{**p["region"], **({"tool_diameter_mm": diameter} if diameter else {})} for p in findings[:ctx.limit]],
        omitted=max(0, len(findings) - ctx.limit), detail=ctx.detail,
        fix=(["Widen the pocket or select a smaller cutter."] if narrow else [])
            + (["Make the pocket wider or shallower, or plan a long-reach cutter with lighter cuts."] if deep else []),
        rule="; ".join(x for x in (source if narrow else None, ctx.rule_source("pocket_max_depth_to_width") if limit else None) if x))


def _countersink(ctx):
    holes = [f for f in _holes(ctx) if (f.get("params") or {}).get("style") == "csink"]
    if not holes:
        return _without_holes(ctx, "countersink_fastener", "No hole feature has style 'csink'; imported or cut countersinks name no screw to compare with.")
    reference = machining_ref_get("iso-10642-legacy-head-envelope")
    if not reference.get("ok"):
        raise DfmEvidenceError("Legacy ISO countersunk head table unavailable")
    table = {r[0].upper(): r for r in reference["record"]["table"]["rows"]}
    findings, missing = [], []
    for hole in holes:
        params = hole.get("params") or {}
        designation = next((params.get(k) for k in ("screw", "fastener", "bolt", "size")
                            if isinstance(params.get(k), str) and params.get(k)), "")
        match = re.fullmatch(r"\s*(M\d+)(?:x[\d.]+)?\s*", designation, re.IGNORECASE)
        spec = table.get(match.group(1).upper()) if match else None
        diameter, angle = num(params.get("csink_d")), num(params.get("csink_angle"))
        if spec is None or diameter is None or angle is None or diameter <= 0 or angle <= 0:
            missing.append(str(hole.get("id")))
            continue
        if diameter < spec[1] or not math.isclose(angle, spec[2], abs_tol=1e-6):
            faces, center = _located_feature(ctx, hole)
            findings.append(region(faces=[f["sid"] for f in faces], built_by=[hole["id"]],
                                   centroid=center, designation=spec[0], countersink_diameter_mm=diameter,
                                   minimum_head_diameter_mm=spec[1], countersink_angle_deg=angle,
                                   required_angle_deg=spec[2]))
    if missing and not findings:
        raise DfmEvidenceError("Countersink dimensions or exact supported fastener designation unavailable for: " + ", ".join(missing))
    return make_row(
        "countersink_fastener", "warn" if findings else "pass",
        "Countersink does not match the selected legacy ISO head envelope" if findings
        else "Authored countersinks match the selected legacy ISO head envelope",
        basis="authored countersink dimensions and cited fastener head envelope", confidence="table",
        assumptions=["Historical ISO 10642:1998 head sizes are planning data, not current acceptance limits.",
                     "Confirm purchased head diameter, fit clearance and seating depth."]
                    + (["Some countersinks lack matching evidence: " + ", ".join(missing)] if missing else []),
        metrics={"holes_checked": len(holes) - len(missing)}, regions=findings[:ctx.limit],
        omitted=max(0, len(findings) - ctx.limit), detail=ctx.detail,
        fix=["Use the selected screw's head diameter and included angle."] if findings else [],
        rule="RoyMech ISO 10642 legacy head diameter table; ISO 10642 metric 90-degree head")


def _sealed_cavities(ctx):
    """Shells inside the material: faces not connected to the outside, wound inward."""
    from services.mcp import core_bridge as cb
    name = "sealed_cavities"
    faces = [f for f in ctx.faces() if f.get("sid")]
    if not faces:
        raise DfmEvidenceError("The part has no faces to measure.")
    group = {f["sid"]: f["sid"] for f in faces}

    def root(sid):
        while group[sid] != sid:
            sid = group[sid]
        return sid

    for edge in (cb.call("doc_adjacency", {"doc_id": ctx.doc_id}) or {}).get("edges") or []:
        pair = [s for s in edge.get("between_sids") or [] if s in group]
        for other in pair[1:]:
            group[root(other)] = root(pair[0])
    shells = {}
    for f in faces:
        shells.setdefault(root(f["sid"]), []).append(f)
    findings = []
    if len(shells) > 1:
        mesh = ctx.mesh()
        index = {info.sid: i for i, info in enumerate(mesh.faces)}
        for shell in shells.values():
            corners = mesh.vertices[mesh.triangles[np.isin(mesh.tri_face, [index[f["sid"]] for f in shell if f["sid"] in index])]]
            if not len(corners):
                raise DfmEvidenceError("a shell of the part has no measurable faces")
            origin = corners[0, 0]
            volume = float(np.einsum("ij,ij->i", corners[:, 0] - origin,
                                     np.cross(corners[:, 1] - origin, corners[:, 2] - origin)).sum() / 6)
            if volume < 0:
                points = corners.reshape(-1, 3)
                findings.append(region(faces=[f["sid"] for f in shell], built_by=[f.get("owner_feature") for f in shell],
                                       centroid=((points.min(axis=0) + points.max(axis=0)) / 2).tolist(), volume_mm3=-volume))
    findings.sort(key=lambda r: -r["volume_mm3"])
    return make_row(name, "fail" if findings else "pass",
                    f"{len(findings)} closed cavities inside the part cannot be reached by any tool." if findings
                    else "No closed cavity inside the part.",
                    basis="face connectivity and shell orientation", confidence="measured",
                    metrics={"shells": len(shells)}, regions=findings[:ctx.limit],
                    omitted=max(0, len(findings) - ctx.limit), detail=ctx.detail,
                    fix=["Open the cavity to the outside, fill it, or split the part and join the halves."] if findings else [])


def rows(ctx, names):
    out = []
    for name in names:
        try:
            if name in ("sharp_internal_corners", "internal_corner_radius"):
                result = _corners(ctx, name)
            elif name == "hole_depth_diameter":
                result = _hole_depth(ctx)
            elif name == "sealed_cavities":
                result = _sealed_cavities(ctx)
            elif name == "drill_size":
                result = _drill_size(ctx)
            elif name == "pocket_depth_reach":
                result = _pocket_depth(ctx)
            elif name in ("counterbore_fastener", "tap_drill_size"):
                result = _fastener_checks(ctx, name)
            elif name == "pocket_depth_width":
                result = _pocket_width(ctx)
            elif name == "hole_edge_distance":
                from services.mcp.dfm_rows_sheetmetal import _hole_to_edge
                try:
                    result = _hole_to_edge(ctx)
                except DfmEvidenceError:
                    raise
                except Exception as exc:
                    raise DfmEvidenceError(f"hole-edge geometry unavailable: {exc}") from exc
            elif name == "countersink_fastener":
                result = _countersink(ctx)
            elif name == "tap_engagement":
                result = _tap_engagement(ctx)
            elif name == "tolerance_feasibility":
                result = not_applicable(name, "Not part of this verdict: feature-specific drawing tolerances and machining operations are not available in the part feature tree; ISO capability tables cannot be applied without them.")
            else:
                raise ValueError(f"unknown machining check: {name}")
        except DfmEvidenceError as exc:
            result = not_evaluated(name, str(exc))
        if name not in ("sharp_internal_corners", "internal_corner_radius") and result.get("fix_ops"):
            if ctx.options.get("verify_fixes", True):
                from services.mcp.dfm_fix_verify import verify_row_fixes
                result = verify_row_fixes(ctx, result, lambda fresh: rows(fresh, [name])[0])
            else:
                result["fix_ops"] = []
        out.append(result)
    return out

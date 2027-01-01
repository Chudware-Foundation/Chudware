"""CAD render + close-up inspection MCP tools (split out of cad_tools.py): render_part, contact_sheet, render_views, inspect_part, look_around, inspect_feature."""
from __future__ import annotations

from mcp.server.fastmcp import FastMCP  # noqa: F401 — register signature
from mcp.server.fastmcp import Image
from typing import Callable, Literal, Optional
from typing import Union
from contextlib import contextmanager
import difflib
import hashlib
import json
import os
import math
import re

from services.agent.request_context import root_value

from . import cad_viewpoint as _vp
from . import shot_planner as _sp
from . import sim_setup as _setup
from .point_view import nearest_surface, plan_point_view
from .cad_common import (
    _err,
    _section_vector,
    render_failure_reason,
    coerce_json_or_repr,
    COMPONENT_KEY_RE,
    component_key_refusal,
    _CLOSEUP_H,
    _CLOSEUP_MARGIN,
    _CLOSEUP_W,
    _RENDER_H,
    _RENDER_W,
    _CONTEXT_DESAT,
    _EMPHASIS_GLOW,
    _HIGHLIGHT_PALETTE,
    _SID_RE,
    _as_face_query,
    _annotate_render,
    _bbox_dimensions_mm,
    _build_emphasis_palette,
    _camera_dir_for_target,
    _clip_mesh_halfspace,
    _mesh_topo_index,
    _target_mesh_tris,
    _captioned_render,
    _component_label,
    _component_names,
    _cut_words,
    _describe_part_excerpt,
    _doc,
    _doc_mesh,
    _doc_topo_maps,
    _orbit_view_dirs,
    _frame_from_rpc,
    _handoff_doc_name,
    _inspect_caption,
    _match_point_cloud,
    _normalize_view_list,
    _palette_caption_block,
    _render_annotation_caption,
    _FOCUSED_TOPO,
    _activate_tess,
    _component_face_map,
    _RENDER_SELECTION,
    _render_selection,
    _render_bbox,
    _render_view_png,
    _resolve_inspect_target,
    _screen_xyz,
    _sanitize_output_path,
    _target_bbox,
    _tile_pngs_grid,
    _tmp,
    _vnorm,
    _vcross,
    _vdot,
    _view_words,
    cb,
    render_background,
    render_output_path,
    require_list,
    resolve_agent_path,
)
# The FEA setup resolver stack, reused verbatim by render_study_setup so a study FIGURE
# and the study run_fea_static would solve can never diverge (no second interpretation of
# the same face words, and the same refusals).
from .cad_sim_tools import (
    _BC_SHAPE_HELP,
    _StudyRefusal,
    _build_body_loads,
    _build_load_specs,
    _norm_bc_list,
    _picked_face,
    _fixture_parts,
    _reject_fully_constrained_loads,
    _selector_text,
    _sim_face_points,
)
from .core_bridge import CoreError
from .tool_registry import RISK_WRITE, is_risk_denied

def _study_face_refs(study: dict):
    """The persisted MCP queries and GUI selectors, not solver node/point sets."""
    for key in ("fixtures", "loads", "hot_faces", "cold_faces"):
        for item in study.get(key) or ():
            if isinstance(item, dict) and "face" in item:
                yield item["face"]
            elif isinstance(item, dict) and "faces" in item:
                faces = item["faces"]
                yield from faces if isinstance(faces, list) else [faces]
            elif key == "fixtures":
                yield item


def _mate_face_matches(ref: dict, components: dict, topo: dict, *,
                       metrics: Optional[dict] = None,
                       body_components: Optional[dict] = None) -> list:
    """Join mate picks by component-local topology, independent of solved placement.

    Native assembly tessellation preserves each component's local topology indices. Its
    body/component table disambiguates coincident faces, even when their SIDs coincide.
    Without this table only an unambiguous exact geometric selector can be joined.
    """
    component = components.get(ref.get("component"))
    sel = ref.get("selector") or {}
    if component is None or component.get("suppressed") or not isinstance(sel, dict):
        return []
    kind = sel.get("kind")
    if kind not in ("face", "edge") or not sel.get("centroid"):
        return []
    if metrics is not None and body_components is not None:
        local = sel.get("hint_index")
        if not isinstance(local, int):
            return []
        table = metrics["faces" if kind == "face" else "edges"]
        id_key = "face_id" if kind == "face" else "edge_id"
        for row in table:
            if (body_components.get(row.get("body")) == ref.get("component")
                    and row.get(id_key) == local + 1 and row.get("ordinal") is not None):
                match = topo[kind][int(row["ordinal"])]
                if (match.get("surf") == sel.get("surf")
                        and math.isclose(float(match.get("area_or_len") or 0),
                                         float(sel.get("area_or_len") or 0),
                                         rel_tol=1e-5, abs_tol=1e-4)):
                    return [match]
        return []
    transform = component.get("transform") or [1, 0, 0, 0, 0, 1, 0, 0,
                                               0, 0, 1, 0, 0, 0, 0, 1]
    if len(transform) != 16:
        return []
    c = sel["centroid"]
    world = [sum(float(transform[4 * i + j]) * float(c[j]) for j in range(3))
             + float(transform[4 * i + 3]) for i in range(3)]
    direction = sel.get("axis") if sel.get("surf") == "cylinder" else sel.get("normal")
    world_direction = (_vnorm([sum(float(transform[4 * i + j]) * float(direction[j])
                                  for j in range(3)) for i in range(3)])
                       if direction else None)
    candidates = []
    for match in topo[kind]:
        mc = match.get("centroid")
        if not mc or match.get("surf") != sel.get("surf"):
            continue
        if math.dist(world, mc) > 1e-4:
            continue
        md = match.get("axis") if sel.get("surf") == "cylinder" else match.get("normal")
        if world_direction and md:
            alignment = sum(a * b for a, b in zip(world_direction, _vnorm(md)))
            if (abs(alignment) if sel.get("surf") == "cylinder" else alignment) < .99999:
                continue
        area = sel.get("area_or_len")
        if area is not None and not math.isclose(
                float(area), float(match.get("area_or_len") or 0), rel_tol=1e-5, abs_tol=1e-4):
            continue
        candidates.append(match)
    return candidates if len(candidates) == 1 else []

def _planning_face_ordinals(metrics: dict, matches: list) -> list:
    """Resolve live query ordinals, not SID-only joins (assembly SIDs can coincide)."""
    faces = metrics.get("faces") or []
    edges = metrics.get("edges") or []
    adjacency = metrics.get("edge_faces") or []
    out = set()
    for match in matches:
        kind = match.get("kind")
        table = edges if kind == "edge" else faces
        if match.get("component") and match.get("topo") is not None:
            rows = [(i, row) for i, row in enumerate(table)
                    if row.get("component") == match["component"]
                    and row.get("component_topo") == match["topo"]
                    and row.get("sid") == match.get("sid")]
        else:
            # A filtered query may renumber hint_index. Trust it only when
            # its SID agrees, otherwise require a unique SID.
            ordinal = match.get("hint_index")
            rows = [(i, row) for i, row in enumerate(table)
                    if row.get("ordinal") == ordinal and row.get("sid") == match.get("sid")]
            if not rows:
                rows = [(i, row) for i, row in enumerate(table)
                        if row.get("sid") == match.get("sid")]
        if len(rows) != 1:
            continue
        i, row = rows[0]
        if kind == "edge" and i < len(adjacency):
            out.update(int(faces[fi]["ordinal"]) for fi in adjacency[i]
                       if faces[fi].get("ordinal") is not None)
        elif kind != "edge" and row.get("ordinal") is not None:
            out.add(int(row["ordinal"]))
    return sorted(out)



def _planning_roles(doc_id: str, matches: Optional[list] = None) -> dict:
    """Use one tree read for studies/mates and the planner's existing topology/adjacency.

    SID/GUI-selector BCs join locally. Legacy query BCs use the canonical engine resolver
    once per distinct query (the engine has no batch geometry-query RPC). Missing setup or
    stale references must never prevent a geometry render.
    """
    matches = matches or []
    try:
        tree = (cb.call("doc_tree", {"doc_id": doc_id}) or {}).get("tree") or {}
    except Exception:  # noqa: BLE001 — a document without setup is still renderable
        tree = {}
    studies = [s for s in tree.get("studies") or () if isinstance(s, dict)]
    mates = [m for m in tree.get("mates") or ()
             if isinstance(m, dict) and not m.get("suppressed")]
    if not matches and not studies and not mates:
        return {"bc": []}
    topo = _doc_topo_maps(doc_id)
    mesh = _doc_mesh(doc_id)
    metrics = {"faces": [dict(f) for f in (mesh or {}).get("faces") or ()],
               "edges": [dict(e) for e in (mesh or {}).get("edges") or ()]}
    if mesh is not None:
        _sp._join_topology(doc_id, metrics, topo=topo)
        metrics["edge_faces"] = _sp._edge_faces(doc_id, metrics, mesh=mesh)
    else:
        metrics["faces"] = [dict(f, ordinal=i) for i, f in enumerate(topo["face"])]
    roles = _sp._roles(metrics, [], {"target": _planning_face_ordinals(metrics, matches)})
    bc_matches = []
    resolved = {}
    for study in studies:
        if study.get("suppressed"):
            continue
        for ref in _study_face_refs(study):
            try:
                key = json.dumps(ref, sort_keys=True)
                if key not in resolved:
                    sid = ref.get("sid") if isinstance(ref, dict) else ref
                    if isinstance(sid, str) and sid in topo["face_sid"]:
                        resolved[key] = [topo["face"][topo["face_sid"][sid] - 1]]
                    elif isinstance(ref, dict) and ref.get("kind") == "face":
                        # GUI pick selectors can predate SID stamping; join their exact
                        # geometry, never treat a readback selector as an all-face query.
                        resolved[key] = ([] if sid else _mate_face_matches(
                            {"component": "document", "selector": ref},
                            {"document": {}}, topo))
                    elif isinstance(sid, str) and _SID_RE.fullmatch(sid):
                        resolved[key] = []
                    else:
                        result = cb.call("doc_query", {"doc_id": doc_id,
                                                       "query": _as_face_query(ref)}) or {}
                        resolved[key] = [m for m in result.get("matches") or ()
                                         if m.get("kind") == "face"]
                bc_matches.extend(resolved[key])
            except Exception:  # noqa: BLE001 — old/stale studies are best effort
                continue
    components = {c.get("id"): c for c in tree.get("components") or ()
                  if isinstance(c, dict)}
    target_bodies = {f.get("body") for f in metrics["faces"]
                     if f.get("ordinal") in roles["target"]}
    for mate in mates:
        try:
            refs = [_mate_face_matches(r, components, topo, metrics=metrics,
                                       body_components=(mesh or {}).get("body_components"))
                    for r in mate.get("refs") or () if isinstance(r, dict)]
            mate_matches = [m for group in refs for m in group]
            mate_roles = _planning_face_ordinals(metrics, mate_matches)
            if not target_bodies or any(f.get("body") in target_bodies
                                       and f.get("ordinal") in mate_roles
                                       for f in metrics["faces"]):
                bc_matches.extend(mate_matches)
        except Exception:  # noqa: BLE001 — an unresolved mate cannot break rendering
            continue
    roles["bc"] = _planning_face_ordinals(metrics, bc_matches)
    return roles if matches else {"bc": roles["bc"]}



def _render_stem(doc_id: str, label: str = "") -> str:
    """Filename stem naming what a render is OF: the resolved document name (else the doc
    id) joined with the view / target label, so a file lands as
    ``renders/2026-07-28/mudbucket-iso-3f2a9c11.png`` and is self-describing both on disk
    and in the GUI's Artifacts panel."""
    base = (_handoff_doc_name(doc_id) or "").strip() or str(doc_id or "part")
    label = str(label or "").strip()
    return f"{base}-{label}" if label else base


# ------------------------------------------------------------------ view / section vocabulary
_NAMED_VIEWS = ("front", "back", "left", "right", "top", "bottom", "iso")
_CAMERA_DICT_HELP = ('a camera dict {"azimuth": deg, "elevation": deg} (az 0 = front, 90 = right) '
                     'or {"dir": [x, y, z]} (scene -> camera)')

# look_around renders one engine-framed close-up per angle into a 2-column sheet. Past eight the
# sheet is four 512x384 rows of angles that no longer differ, so over the cap is an error the
# caller has to read, not a quiet clamp to some other N.
_LOOK_AROUND_MAX_VIEWS = 8

# The three reserved datum planes, same names and normals as inspect_section (Z-up):
# plane name -> (axes, normal). The half on the +normal side is the one a section removes.
_SECTION_PLANES = {"top": ("XY", (0.0, 0.0, 1.0)),
                   "front": ("XZ", (0.0, -1.0, 0.0)),
                   "right": ("YZ", (1.0, 0.0, 0.0))}
_SECTION_PLANE_NAMES = {"top": "top", "xy": "top", "front": "front", "xz": "front",
                        "right": "right", "yz": "right"}
_SECTION_KEYS = ("plane", "offset", "origin", "normal", "flip")
_SECTION_HELP = (
    'section= takes a datum plane name — "top" (XY, normal +Z), "front" (XZ, normal -Y) or '
    '"right" (YZ, normal +X); XY/XZ/YZ spell the same planes — or a dict: {"plane": name, '
    '"offset": mm along the plane normal} or {"origin": [x, y, z], "normal": [nx, ny, nz]}, '
    'each with an optional "flip": true that keeps the other half. The half on the +normal side '
    'is removed and the cut face is hatched; a datum plane passes '
    'through the WORLD ORIGIN unless offset moves it, exactly like inspect_section.')


def _check_views(tool: str, view_list: list, matches: Optional[list] = None) -> list:
    """The camera direction of every entry of an explicit view list, or a teaching ValueError
    naming the first entry that is not a view. A bad name never degrades to some other camera:
    that tile would carry the requested label over a picture of something else. "auto" (the
    mean normal of the target's faces) needs a target with faces to mean anything."""
    dirs = []
    for v in view_list:
        key = v.strip().lower() if isinstance(v, str) else v
        if isinstance(key, str) and key == "auto" and not matches:
            raise ValueError(
                f"{tool}: view 'auto' aims at the target's faces and there is no such target "
                f"here — name a view instead: {', '.join(_NAMED_VIEWS)}, or {_CAMERA_DICT_HELP}.")
        try:
            dirs.append(_camera_dir_for_target(matches or [], key))
        except (ValueError, TypeError, KeyError) as e:
            near = difflib.get_close_matches(key, _NAMED_VIEWS, n=1) if isinstance(key, str) else []
            raise ValueError(
                f"{tool}: {v!r} is not a view ({e}). "
                + (f"Did you mean {near[0]!r}? " if near else "")
                + f"Named views: {', '.join(_NAMED_VIEWS)}; or {_CAMERA_DICT_HELP}.") from None
    return dirs


def _failed_note(failures: list, total: int, noun: str = "views") -> str:
    """Caption sentence for tiles that did not render, so a sheet never silently shows fewer
    pictures than were asked for. `failures` is [(label, reason)]."""
    if not failures:
        return ""
    return (f" {len(failures)} of {total} {noun} FAILED to render and are missing from the "
            f"image — " + "; ".join(f"{name}: {str(why)[:160]}" for name, why in failures) + ".")


def _all_failed(tool: str, failures: list, total: int, noun: str = "views") -> ValueError:
    """The error for a call where no tile rendered: every reason, not a generic refusal."""
    return ValueError(
        f"{tool}: all {total} {noun} failed to render — "
        + ("; ".join(f"{name}: {str(why)[:200]}" for name, why in failures)
           or "the engine returned no image") + ".")


def _finite3(tool: str, key: str, value) -> tuple:
    if (not isinstance(value, (list, tuple)) or len(value) != 3
            or any(isinstance(c, bool) or not isinstance(c, (int, float)) or not math.isfinite(c)
                   for c in value)):
        raise ValueError(f"{tool}: section {key}={value!r} must be three finite numbers "
                         f"[x, y, z] in mm.")
    return tuple(float(c) for c in value)


def _parse_section(section, *, tool: str) -> tuple:
    """(section, description) for render_part / inspect_part / contact_sheet `section=`, or
    (None, "") when none was given. `section` is {"point", "normal"} — the shape
    _render_view_png / the engine's view.section take: the half-space dot(p - point, normal) <= 0
    is kept. Accepts the inspect_section plane vocabulary in compact form; anything that is not
    exactly one plane is refused with the vocabulary, never guessed."""
    section = _normalize_target(section)
    if section is None:
        return None, ""
    if isinstance(section, str):
        section = {"plane": section}
    if not isinstance(section, dict):
        raise ValueError(f"{tool}: section={section!r} is not a plane. {_SECTION_HELP}")
    extra = sorted(str(k) for k in set(section) - set(_SECTION_KEYS))
    if extra:
        raise ValueError(f"{tool}: section has unknown key(s) {extra}; it takes only "
                         f"{', '.join(_SECTION_KEYS)}. {_SECTION_HELP}")
    plane, origin, normal = section.get("plane"), section.get("origin"), section.get("normal")
    offset, flip = section.get("offset"), section.get("flip", False)
    if not isinstance(flip, bool):
        raise ValueError(f"{tool}: section flip={flip!r} must be true or false.")
    if offset is not None and (isinstance(offset, bool) or not isinstance(offset, (int, float))
                               or not math.isfinite(offset)):
        raise ValueError(f"{tool}: section offset={offset!r} must be a finite number of mm "
                         f"along the plane normal.")
    if plane is not None and (origin is not None or normal is not None):
        raise ValueError(f"{tool}: section gives both plane={plane!r} and origin/normal — pass "
                         f"a datum plane name (optionally with offset) OR origin+normal, not "
                         f"both. {_SECTION_HELP}")
    if plane is not None:
        key = _SECTION_PLANE_NAMES.get(re.sub(r"^plane[._ ]", "", str(plane).strip().lower()))
        if key is None:
            raise ValueError(f"{tool}: section plane {plane!r} is not a reserved datum plane. "
                             f"{_SECTION_HELP}")
        axes, n = _SECTION_PLANES[key]
        point = tuple((offset or 0.0) * c for c in n)
        what = (f"datum plane {key!r} ({axes})"
                + (f" shifted {offset:g} mm along its normal" if offset
                   else " through the world origin"))
    else:
        if origin is None or normal is None:
            raise ValueError(f"{tool}: a custom section needs BOTH origin=[x, y, z] and "
                             f"normal=[nx, ny, nz] (or a datum plane name). {_SECTION_HELP}")
        point = _finite3(tool, "origin", origin)
        raw_n = _finite3(tool, "normal", normal)
        mag = math.sqrt(sum(c * c for c in raw_n))
        if mag < 1e-9:
            raise ValueError(f"{tool}: section normal {list(normal)!r} has zero length.")
        n = tuple(c / mag for c in raw_n)
        if offset:
            point = tuple(p + offset * c for p, c in zip(point, n))
        what = f"custom plane through {_section_vector(point)}" + (
            f" (moved {offset:g} mm along its normal)" if offset else "")
    if flip:
        n = tuple(-c for c in n)
        what += ", flipped"
    desc = (f"SECTION by {what}: the half on the +normal side {_section_vector(n)} is removed, "
            f"the cut face is hatched")
    return {"point": [float(c) for c in point], "normal": [float(c) for c in n]}, desc


def _section_cameras(section: dict) -> list:
    """Four directions that LOOK AT a section's cut face: on the removed (+normal) side, 45 deg
    off the plane normal, at four azimuths around it — the pose the shot planner gives its own
    section cameras, so the hatched cap is in view and the ghosted half is behind the lens."""
    n = _vnorm(section["normal"])
    ref = (0.0, 1.0, 0.0) if abs(n[2]) > 0.985 else (0.0, 0.0, 1.0)
    t0 = _vnorm(_vcross(ref, n))
    t1 = _vcross(n, t0)
    c = s = math.sqrt(0.5)
    return [_vnorm(tuple(c * n[i] + s * sign * t[i] for i in range(3)))
            for t, sign in ((t0, 1.0), (t1, 1.0), (t0, -1.0), (t1, -1.0))]


def _section_view_dir(section: dict) -> tuple:
    """The one camera for a cut: nearly square to the cut face so its outline is not
    foreshortened, turned 25 deg off the normal so the walls behind it still read."""
    n = _vnorm(section["normal"])
    side = (1.0, 0.0, 0.0) if abs(n[2]) > 0.7 else _vnorm(_vcross((0.0, 0.0, 1.0), n))
    up = _vcross(n, side)
    up = tuple(-c for c in up) if up[2] < -1e-9 or (abs(up[2]) <= 1e-9 and up[1] > 0) else up
    c, s = math.cos(math.radians(25.0)), math.sin(math.radians(25.0)) * math.sqrt(0.5)
    return _vnorm(tuple(c * n[i] + s * (side[i] + up[i]) for i in range(3)))


def _section_pins(section: dict) -> list:
    """The four cut-face cameras as shot_planner `pinned` views, every one carrying the
    caller's section — the planner grid with the cut applied to every tile."""
    plane = {"point": list(section["point"]), "normal": list(section["normal"])}
    return [{"dir": list(d), "label": f"section cut {i + 1}", "section": dict(plane)}
            for i, d in enumerate(_section_cameras(section))]


def _section_numbers(d: str, section: dict) -> str:
    """Cross-section numbers for EXACTLY the plane that was rendered (same origin + normal as
    the engine's view.section), so a caption never describes a different cut than the image."""
    plane = {"origin": [float(c) for c in section["point"]],
             "normal": [float(c) for c in section["normal"]]}
    where = (f"plane through {_section_vector(plane['origin'])} "
             f"normal {_section_vector(plane['normal'])}")
    try:
        res = cb.call("eval_section_props", {"doc_id": d, "plane": plane}) or {}
    except Exception as e:  # noqa: BLE001 — the image stands; the caption says why no numbers
        return f"unavailable for the {where} ({e})"
    area = res.get("area_mm2") or 0.0
    if area > 0:
        return f"area {area:.4g} mm² on the {where}"
    return f"the {where} cuts no material (area 0)"


def _section_caption(d: str, section: dict, desc: str, view_dir=None) -> str:
    """The caption block for an explicit section= render: which plane was cut, the numbers on
    that same plane, and a warning when the camera cannot see the cut face."""
    if _render_selection(d):
        out = f" {desc}. Section area omitted because physical evaluation includes hidden bodies."
    else:
        out = f" {desc}. Section numbers (same plane as the image): {_section_numbers(d, section)}."
    if view_dir is not None and _vdot(_vnorm(view_dir), _vnorm(section["normal"])) < 0.05:
        out += (" WARNING: this camera is on the kept side of the cut (or edge-on to it), so the "
                "hatched cut face is hidden — pass section with \"flip\": true, or a view from "
                "the +normal side.")
    return out


def _annotated_view_tiles(d: str, view_list: list, highlight=None, annotate: bool = True,
                          part_bb: Optional[dict] = None, target_bb: Optional[dict] = None,
                          matches: Optional[list] = None,
                          emphasis_mode: Optional[str] = None,
                          margin: float = _CLOSEUP_MARGIN,
                          background: Optional[list] = None,
                          *, tool: str,
                          section: Optional[dict] = None,
                          sections: Optional[list] = None) -> tuple:
    """Render each view on its own, overlay the mesh annotation, return
    (tiles, labels, infos, failures).

    The native doc_render_contact_sheet RPC tiles inside the engine, so there is no per-tile
    image to draw B-rep edges or a highlight onto. Rendering view-by-view costs ~11 ms of
    engine time per tile and buys every tile the same annotation a single render_part gets.

    With `target_bb` every tile is FRAMED on the target by the engine (doc_render_view's
    `focus`), not cropped out of a whole-part shot — the difference between a 32x32 patch
    upscaled 16x and a real close-up — and the overlay reprojects through the camera the
    engine reports, so the emphasis mask lands on the actual target pixels. `section`
    ({"point","normal"}) cuts every tile on the same plane (ghost + hatch); `sections` gives
    each view its own cut or None (shot_planner.sections_for_views).

    Every view is validated BEFORE any render (a bad name raises, see _check_views). A tile
    whose render the engine refuses is not dropped silently: it comes back in `failures`
    as [(label, reason)] for the caller to put in the caption."""
    focused = bool(target_bb)
    emphasis = ({"matches": list(matches or []), "mode": emphasis_mode or "emphasis",
                 "label": None} if focused and emphasis_mode and matches else None)
    dirs = _check_views(tool, view_list, matches)
    ghost = not focused and _sp._doc_kind_word(d) != "assembly"
    tiles, labels, infos, failures = [], [], [], []
    for v, vd, section in zip(view_list, dirs, sections or [section] * len(dirs)):
        cut = None if section is None else dict(section, ghost=ghost)
        name = v.strip().lower() if isinstance(v, str) else "custom"
        # Internal plumbing: every tile is composed into ONE sheet by the caller
        # (_tile_pngs_grid) and is never handed to the model, so tiles stay on the scratch
        # prefix — only the finished sheet gets a durable render_output_path.
        png_tile = _tmp(".png")
        try:
            png_tile, frame, _r = _render_view_png(
                d, vd, png_tile, name="",
                focus=target_bb if focused else None, margin=margin,
                W=_CLOSEUP_W if focused else 512, H=_CLOSEUP_H if focused else 400,
                annotate=False, background=background, section=cut)
        except ValueError as e:
            failures.append((name, str(e)))
            continue
        info = None
        if annotate or highlight is not None or emphasis is not None:
            png_tile, info = _annotate_render(
                png_tile, d, vd, highlight=highlight,
                edges=bool(annotate) and not (cut or {}).get("ghost"),
                callouts=bool(annotate) and not focused,
                scale=bool(annotate), frame=frame, emphasis=emphasis,
                tint=bool(annotate) and not focused,
                title=([f"Seen {_view_words(vd)}"]
                       + (["C" + _cut_words(section)[1:]] if section else [])
                       if annotate else None))
        tiles.append(png_tile)
        labels.append(name)
        infos.append(info)
    return tiles, labels, infos, failures


# Close-ups are what the verify loop looks at after nearly every mutation, so their size is
# a token budget: 512x384 is ~260 image tokens against ~590 for the old 768x576, and at
# close-up framing the feature still spans hundreds of real pixels.
_CLOSEUP_TOKEN_W, _CLOSEUP_TOKEN_H = 512, 384


# Perspective close-ups fit the target's own surface points; 0.22 per side puts it at ~70 %
# of the frame, leaving enough context to locate it on the part.
_PERSP_MARGIN = 0.22


def _closeup(d: str, matches: list, target_bb: dict, view_dir, *, label: str,
             stem: str, emphasis_mode: Optional[str] = "emphasis",
             margin: Optional[float] = None,
             annotate: bool = True, W: int = _CLOSEUP_TOKEN_W, H: int = _CLOSEUP_TOKEN_H,
             highlight=None, background: Optional[list] = None,
             projection: str = "perspective", fov_deg: Optional[float] = None,
             distance: Optional[float] = None, scene_bbox: Optional[dict] = None,
             point: Optional[tuple] = None, defect: Optional[dict] = None,
             section: Optional[dict] = None, depth: Optional[str] = None,
             component_colors: bool = False, xray: bool = False) -> tuple:
    """ONE idealized close-up: engine-framed render + exact-mask emphasis overlay.

    This is the single close-up implementation every inspect/render tool goes through.
    `projection="perspective"` (default) renders through an exact pinhole camera
    (cad_viewpoint.perspective_camera) from `view_dir`, fitted to the target's own
    tessellation vertices (plus a `defect`'s evidence points) so the feature fills ~70 % of
    the frame. The engine's direction words / tint are off in a close-up (they cluttered the
    target); the strip below the picture carries the target, viewpoint, axes and scale.
    `distance` / `fov_deg` override the fit; inside `scene_bbox` the camera moves out and
    narrows its lens. "ortho" keeps the engine's focused orthographic frame. The overlay
    reprojects through the engine's echoed frame; an x-ray draws the occluded target pixels.
    `defect` (an eval_feature_attachment entry) paints its evidence: the unsupported base
    patch hatched orange, or the gap to the part as a cyan dimension.
    `section` ({"point", "normal"}) renders the engine's cut without the ghost of the removed
    half, which would lie across the target; the camera fits the half that is left.
    `xray` draws the target through a translucent shell of everything in front of it.
    Returns (png_path, info) — `info["emphasis"]` carries the palette and the MEASURED
    coverage/occlusion, `info["camera"]` the pose used. The palette is always reported, even
    when the tessellation is missing and the mask could not be painted."""
    png = render_output_path(stem, ".png")
    camera = None
    persp = projection == "perspective"
    if margin is None:
        margin = 0.06 if point is not None else _PERSP_MARGIN if persp else _CLOSEUP_MARGIN
    if persp:
        fit_pts = (_disc_points(target_bb, view_dir) if point is not None else
                   _sp.target_points(d, matches))
        if section and fit_pts is not None and point is None:
            fit_pts = _kept_points(d, matches, section) or fit_pts
        if fit_pts is not None:
            for key in ("nearest_point", "nearest_point_on_part", "location"):
                if defect and defect.get(key):
                    fit_pts.append(list(defect[key]))
        camera = _vp.perspective_camera(
            target_bb, view_dir, W, H,
            fov_deg=fov_deg if fov_deg is not None else _vp.PERSPECTIVE_FOV_DEG,
            margin=margin, distance=distance, scene_bbox=scene_bbox,
            points=fit_pts)
    png, frame, _r = _render_view_png(d, view_dir, png, name="",
                                      focus=target_bb, margin=margin,
                                      W=W, H=H, annotate=False, background=background,
                                      camera=camera,
                                      section=dict(section, ghost=False) if section else None)
    palette = (_build_emphasis_palette(matches or [], mode=emphasis_mode)
               if emphasis_mode and matches else None)
    emphasis = ({"matches": list(matches or []), "mode": emphasis_mode, "label": label,
                 "palette": palette, "draw_label": False, "xray": xray}
                if palette is not None else None)
    png, info = _annotate_render(png, d, view_dir, highlight=highlight,
                                 edges=bool(annotate), callouts=False,
                                 scale=bool(annotate), frame=frame, emphasis=emphasis, depth=depth,
                                 component_colors=component_colors,
                                 title=(_closeup_title(label, target_bb, view_dir, section,
                                                       xray, point, defect)
                                        if annotate else None),
                                 out_png=render_output_path(stem, ".png"))
    info["crop"] = True
    if palette is not None and not (info.get("emphasis") or {}).get("palette"):
        info["emphasis"] = dict(info.get("emphasis") or {},
                                palette=palette, mode=palette.get("mode"), label=label,
                                target_px=0, coverage=0.0,
                                note=(info.get("note")
                                      or "no tessellation — emphasis mask not painted"))
    info["camera"] = ({k: camera[k] for k in ("position", "target", "vertical_fov_deg",
                                              "distance", "fit_distance")}
                      if camera else {"projection": "ortho"})
    if defect:
        _paint_defect(png, frame, defect)
    return png, info


def _disc_points(target_bb: dict, view_dir) -> list:
    """The outline of a point target's sphere as this camera sees it: the caller's radius is
    what the picture shows, where fitting the corners of its box showed twice as much."""
    c, r = target_bb["center"], target_bb["size"][0] * 0.5
    n = _vnorm(view_dir)
    u = _vnorm(_vcross((0.0, 0.0, 1.0) if abs(n[2]) < 0.9 else (1.0, 0.0, 0.0), n))
    v = _vcross(n, u)
    return [[c[i] + r * (math.cos(a) * u[i] + math.sin(a) * v[i]) for i in range(3)]
            for a in (math.tau * k / 16 for k in range(16))]


def _kept_points(d: str, matches: list, section: dict) -> Optional[list]:
    """Surface points of the target on the side of the cut that is still drawn."""
    try:
        import numpy as np  # noqa: PLC0415
        mesh = _doc_mesh(d)
        sel = _target_mesh_tris(mesh, d, matches)
        if sel is None:
            return None
        pos, idx, _f = _clip_mesh_halfspace(mesh["pos"], mesh["idx"][sel], mesh["tri_face"][sel],
                                            section["point"], section["normal"])
        return pos[np.unique(idx)].tolist() if len(idx) else None
    except Exception:  # noqa: BLE001 - the uncut target still frames the picture
        return None


def _closeup_title(label: str, target_bb: dict, view_dir, section: Optional[dict], xray: bool,
                   point: Optional[tuple], defect: Optional[dict]) -> list:
    """The strip under a close-up: what it shows, its real size, where the camera stands and
    how the part was opened. Lens numbers and the size of the whole document say nothing about
    the picture and are left out."""
    span = target_bb.get("sampled", target_bb)
    where = _view_words(view_dir)
    digits = 4 if "sampled" in target_bb else 6
    rows = [label[:64], where if point is not None else
            f"{_bbox_dimensions_mm(span.get('size') or (0, 0, 0), digits)}, seen {where}"]
    if point is not None:
        rows[1] = "Seen " + rows[1]
    if section:
        rows.append("C" + _cut_words(section)[1:])
    elif xray:
        rows.append("X-ray: material in front is drawn translucent")
    return rows + [text for text, _rgb in _defect_lines(defect)]


def _attachment_defect(d: str, resolved: dict) -> Optional[dict]:
    """The eval_feature_attachment finding for a FEATURE target, if it has one."""
    fid = resolved.get("feature_id")
    if not fid:
        return None
    try:
        r = cb.call("eval_feature_attachment",
                    {"doc_id": d, "features": [fid], "budget_s": 3.0}) or {}
    except Exception:  # noqa: BLE001
        return None
    return next(iter(r.get("features") or []), None)


def _defect_view_dir(defect: dict, part_bb: dict, d: Optional[str] = None) -> tuple:
    """The camera that SHOWS an attachment defect.

    overhang: from outside and BELOW, across the unsupported edge, so the bare underside is
    in view against the support's rim. floating: near-level, perpendicular to the gap vector
    and slightly below its middle, on the bearing whose sight line through the gap crosses the
    least other geometry (a clear gap, not a rib behind it). barely_touching: outside, above."""
    c = part_bb.get("center") or (0.0, 0.0, 0.0)
    loc = defect.get("location") or c
    h = (float(loc[0]) - float(c[0]), float(loc[1]) - float(c[1]), 0.0)
    if math.hypot(h[0], h[1]) < 1e-6:
        h = (0.0, -1.0, 0.0)
    h = _vnorm(h)
    verdict = defect.get("verdict")
    a, b = defect.get("nearest_point"), defect.get("nearest_point_on_part")
    if verdict == "floating" and a and b:
        g = _vnorm(tuple(float(x) - float(y) for x, y in zip(a, b)))
        h = _clearest_bearing(d, h, g, a, b)
        el = -8.0
    elif verdict == "overhang":
        el = -28.0
    else:
        el = 15.0
    ce, se = math.cos(math.radians(el)), math.sin(math.radians(el))
    return _vnorm((h[0] * ce, h[1] * ce, h[2] * ce + se))


def _clearest_bearing(d: Optional[str], h: tuple, g: tuple, a, b) -> tuple:
    """Of 12 bearings perpendicular to the gap `g`, the one whose sight line through the gap
    slab (strictly between the two nearest points) meets the fewest mesh vertices; ties go to
    the one facing out of the part along `h`."""
    try:
        import numpy as np  # noqa: PLC0415
        mesh = _doc_mesh(d) if d else None
    except Exception:  # noqa: BLE001
        mesh = None
    ref = (0.0, 0.0, 1.0) if abs(g[2]) < 0.9 else (1.0, 0.0, 0.0)
    p0 = _vnorm((ref[1] * g[2] - ref[2] * g[1], ref[2] * g[0] - ref[0] * g[2],
                 ref[0] * g[1] - ref[1] * g[0]))
    p1 = (g[1] * p0[2] - g[2] * p0[1], g[2] * p0[0] - g[0] * p0[2],
          g[0] * p0[1] - g[1] * p0[0])
    best, best_key = h, None
    for k in range(12):
        t = math.radians(30 * k)
        cand = tuple(math.cos(t) * p0[i] + math.sin(t) * p1[i] for i in range(3))
        hits = 0
        if mesh is not None:
            gv = np.asarray(g, dtype=float)
            mid = (np.asarray(a, float) + np.asarray(b, float)) * 0.5
            half = float(np.linalg.norm(np.asarray(a, float) - np.asarray(b, float))) * 0.5
            rel = mesh["pos"] - mid
            along = (rel @ gv)[mesh["idx"]]                      # per-triangle, 3 corners
            lat = (rel @ np.cross(np.asarray(cand), gv))[mesh["idx"]]
            # Triangles that cross the gap slab AND the vertical plane of this sight line
            # (vertices alone miss a wall whose corners sit exactly on the slab faces).
            hits = int(np.count_nonzero(
                (along.min(axis=1) < half * 0.9) & (along.max(axis=1) > -half * 0.9)
                & (lat.min(axis=1) < 3.0 * half) & (lat.max(axis=1) > -3.0 * half)))
        key = (hits, -sum(cand[i] * h[i] for i in range(3)))
        if best_key is None or key < best_key:
            best, best_key = cand, key
    return _vnorm(best)


def _auto_view(d: str, resolved: dict, matches: list, target_bb: dict, part_bb: dict,
               point: Optional[tuple]) -> tuple:
    """(view_dir, label, defect, section, xray) for an explicit view="auto" single shot: a
    defect-showing camera when the target feature fails eval_feature_attachment, else the
    planner's single best view of the target (shot_planner.plan_shots, k=1) — which is a
    section or an x-ray through the target when no exterior camera shows it well. A point gets
    a camera with a clear line of sight to it, or a cut through it when it is enclosed."""
    defect = _attachment_defect(d, resolved)
    if defect:
        return (_defect_view_dir(defect, part_bb, d), f"shows-{defect.get('verdict')}",
                defect, None, False)
    if matches:
        best = _sp.plan_shots(d, target={"matches": matches, "bbox": target_bb,
                                         "label": resolved.get("label") or "target",
                                         "kind": resolved.get("kind")},
                              roles=_planning_roles(d, matches), k=1)["views"][0]
        return (tuple(best["dir"]), best.get("label") or "auto", None, best.get("section"),
                bool(best.get("xray")))
    if point is not None:
        prefer = _point_view_dir(point, part_bb)
        plan = plan_point_view(_doc_mesh(d), point, target_bb["size"][0] * 0.5, prefer,
                               [prefer, *_sp.icosphere_dirs(42)])
        if plan and plan["section"]:
            return _section_view_dir(plan["section"]), "section", None, plan["section"], False
        return (plan["dir"] if plan else prefer), "outside-in", None, None, False
    return _vnorm((1.0, 1.0, 0.8)), "iso", None, None, False


def _defect_lines(defect: Optional[dict]) -> list:
    if not defect:
        return []
    v = defect.get("verdict")
    if v == "overhang":
        return [(f"OVERHANG {100 * (defect.get('overhang_frac') or 0):.0f}% of base unsupported, "
                 f"{defect.get('overhang_mm') or 0:.2g} mm past support (hatched)",
                 (255, 150, 40))]
    if v == "floating":
        return [(f"FLOATING: {defect.get('gap_mm') or 0:.3g} mm gap to the part (cyan)",
                 (60, 220, 255))]
    return [("TOUCHES ONLY AT AN EDGE/POINT (cyan marker)", (60, 220, 255))]


def _draw_defect(im, draw, frame: dict, defect: dict) -> None:
    """Paint an attachment defect's evidence through the render's own camera."""
    import numpy as np  # noqa: PLC0415
    from PIL import Image as PILImage, ImageDraw  # noqa: PLC0415
    W, H = im.size
    pts = defect.get("unsupported_points") or []
    if defect.get("verdict") == "overhang" and pts:
        S = _screen_xyz(pts, frame)
        ok = np.isfinite(S[:, 0]) & np.isfinite(S[:, 1])
        pitch = float(defect.get("sample_pitch_mm") or 1.0)
        if frame.get("projection") == "perspective":
            px = pitch * float(frame["focal"]) * np.where(ok, S[:, 2], 0.0)
        else:
            px = np.full(len(S), pitch * float(frame["scale"]))
        mask = PILImage.new("L", (W, H), 0)
        md = ImageDraw.Draw(mask)
        for (x, y, _z), r, good in zip(S, px, ok):
            if good:
                rr = max(2.0, 0.8 * float(r))
                md.ellipse([x - rr, y - rr, x + rr, y + rr], fill=255)
        m = np.asarray(mask) > 0
        arr = np.asarray(im, dtype=np.float64)
        yy, xx = np.mgrid[0:H, 0:W]
        hatch = m & (((xx + yy) % 8) < 3)
        arr[m] = arr[m] * 0.35 + np.asarray((255, 150, 40)) * 0.65
        arr[hatch] = (120, 50, 0)
        im.paste(PILImage.fromarray(arr.clip(0, 255).astype(np.uint8), "RGB"))
        edge = m & ~(np.roll(m, 1, 0) & np.roll(m, -1, 0) & np.roll(m, 1, 1) & np.roll(m, -1, 1))
        ys, xs = np.nonzero(edge)
        for x, y in zip(xs.tolist(), ys.tolist()):
            draw.point((x, y), fill=(255, 235, 200))
        return
    a, b = defect.get("nearest_point"), defect.get("nearest_point_on_part")
    cyan = (60, 220, 255)
    if a and b:
        S = _screen_xyz([a, b], frame)
        if np.all(np.isfinite(S[:, :2])):
            (x0, y0), (x1, y1) = S[0, :2], S[1, :2]
            dx, dy = x1 - x0, y1 - y0
            n = math.hypot(dx, dy) or 1.0
            ux, uy, wx, wy = dx / n, dy / n, -dy / n * 14, dx / n * 14
            band = [(x0 + wx, y0 + wy), (x1 + wx, y1 + wy), (x1 - wx, y1 - wy),
                    (x0 - wx, y0 - wy)]
            draw.polygon(band, outline=cyan)
            for t in range(0, int(n) + 1, 6):
                cx, cy = x0 + ux * t, y0 + uy * t
                draw.line([(cx - wx, cy - wy), (cx + wx, cy + wy)], fill=(20, 110, 140))
            draw.line([(x0, y0), (x1, y1)], fill=cyan, width=3)
            for (px_, py_), sgn in (((x0, y0), 1), ((x1, y1), -1)):
                draw.polygon([(px_, py_), (px_ + sgn * (ux * 9 - uy * 5), py_ + sgn * (uy * 9 + ux * 5)),
                              (px_ + sgn * (ux * 9 + uy * 5), py_ + sgn * (uy * 9 - ux * 5))],
                             fill=cyan)
            return
    loc = defect.get("location")
    if loc:
        S = _screen_xyz([loc], frame)[0]
        if math.isfinite(float(S[0])) and math.isfinite(float(S[1])):
            x, y = float(S[0]), float(S[1])
            draw.ellipse([x - 10, y - 10, x + 10, y + 10], outline=cyan, width=3)


def _paint_defect(png: str, frame: Optional[dict], defect: dict) -> None:
    """Paint an attachment defect's evidence on the geometry of a finished picture."""
    if frame is None:
        return
    try:
        from PIL import Image as PILImage, ImageDraw  # noqa: PLC0415
        with PILImage.open(png) as im0:
            im = im0.convert("RGB")
        _draw_defect(im, ImageDraw.Draw(im), frame, defect)
        im.save(png, format="PNG")
    except Exception:  # noqa: BLE001 - evidence paint must never cost the render
        pass


def _split_view(view) -> tuple:
    """Split a render `view` into (direction spec, camera options).

    Direction: "auto"/None, a named view, {"azimuth","elevation"} or {"dir"}. Camera options
    ride in the same dict so no new tool argument is needed: "distance" (mm from the target
    centre), "fov" (vertical degrees) and "projection" ("perspective" | "ortho")."""
    opts = {"projection": None, "distance": None, "fov": None}
    if not isinstance(view, dict):
        return (view if view is not None else "auto"), opts
    rest = dict(view)
    for key in ("projection", "distance", "fov"):
        if key in rest:
            opts[key] = rest.pop(key)
    if "fov_deg" in rest:
        opts["fov"] = rest.pop("fov_deg")
    if opts["projection"] is not None:
        proj = str(opts["projection"]).strip().lower()
        if proj in ("orthographic", "ortho"):
            opts["projection"] = "ortho"
        elif proj in ("perspective", "persp"):
            opts["projection"] = "perspective"
        else:
            raise ValueError(f"view.projection must be 'perspective' or 'ortho', got {proj!r}")
    for key in ("distance", "fov"):
        if opts[key] is not None:
            try:
                opts[key] = float(opts[key])
            except (TypeError, ValueError):
                raise ValueError(f"view.{key} must be a number (got {opts[key]!r})") from None
            if key == "distance" and opts[key] == 0:
                opts[key] = None
                continue
            if not math.isfinite(opts[key]) or opts[key] <= 0:
                raise ValueError(f"view.{key} must be a positive number")
    direction = rest if any(k in rest for k in ("dir", "azimuth", "elevation")) else "auto"
    return direction, opts


def _union_bbox(boxes: list) -> dict:
    """Axis-aligned union of target boxes ({"min","max"} dicts)."""
    lo = tuple(min(float(b["min"][k]) for b in boxes) for k in range(3))
    hi = tuple(max(float(b["max"][k]) for b in boxes) for k in range(3))
    return {"min": lo, "max": hi, "size": tuple(hi[k] - lo[k] for k in range(3)),
            "center": tuple((hi[k] + lo[k]) * 0.5 for k in range(3))}


@contextmanager
def _assembly_display(d: str, target=None, highlight=None):
    """Expose requested components without bringing unrelated hidden ones back into view."""
    targets = target if isinstance(target, list) else [] if target is None else [target]
    # General queries and highlights resolve on the complete topology. Only exact
    # component keys identify all requested bodies before the camera is planned.
    by_id = all(isinstance(t, str) and COMPONENT_KEY_RE.fullmatch(t) for t in targets)
    selection = None
    if highlight is None and by_id and _sp._doc_kind_word(d) == "assembly":
        snapshot = cb.call("doc_tree", {"doc_id": d, "keys": ["components"]})
        hidden = {c["id"] for c in snapshot["tree"].get("components", [])
                  if c.get("hidden") and not c.get("suppressed")}
        hidden.difference_update(targets)
        if hidden:
            rows = cb.call("asm_world_bodies", {"doc_id": d})["bodies"]
            # Synthetic pattern instances have independent IDs such as k2#1.
            visible = [b for b in rows if b["component"] not in hidden]
            if rows and not visible:
                raise ValueError("All assembly components are hidden. Show a component "
                                 f"or inspect one with render_part(target={rows[0]['component']!r}).")
            if len(visible) < len(rows):
                selection = dict(doc_id=d, revision=snapshot["revision"],
                                 ids=tuple(b["body_id"] for b in visible),
                                 query_ids={b.get("query_body_id", b["body_id"]) for b in visible},
                                 bbox=_union_bbox([b["bbox"] for b in visible]))
    token = _RENDER_SELECTION.set(selection)
    try:
        yield
    finally:
        _RENDER_SELECTION.reset(token)


def _normalize_target(value):
    """Decode structured JSON targets without changing ordinary selector strings."""
    if isinstance(value, str):
        try:
            decoded = json.loads(value)
        except (ValueError, TypeError):
            return value
        if isinstance(decoded, (dict, list)):
            return decoded
    return value


def _point_of(target) -> Optional[tuple]:
    """A world-point target: [x, y, z] or {"point"|"xyz"|"at": [x, y, z], "radius"?}."""
    raw = target
    if isinstance(target, dict):
        raw = next((target[k] for k in ("point", "xyz", "at") if k in target), None)
    if isinstance(raw, (list, tuple)) and len(raw) == 3:
        try:
            p = tuple(float(v) for v in raw)
        except (TypeError, ValueError):
            return None
        return p if all(math.isfinite(v) for v in p) else None
    return None


def _resolved_bounds(d: str, resolved: dict, part_bb: Optional[dict]) -> dict:
    """Skip per-face sampling only for an unfiltered document or body query."""
    q = resolved.get("query") or {}
    if q == {"of": "face"} and part_bb and part_bb.get("size"):
        return part_bb
    if set(q) == {"of", "body_id"} and q["of"] == "face" and type(q["body_id"]) is int:
        body = cb.call("doc_bbox", {"doc_id": d, "body_id": q["body_id"]})
        # An older daemon ignores body_id and returns the document bounds.
        if body.get("body_id") == q["body_id"]:
            return body
    return _target_bbox(d, resolved["matches"])


@contextmanager
def _closeup_topology(d: str, resolved: dict, highlight):
    """Use the already resolved component faces for a single camera and its overlay."""
    focused = None
    if resolved.get("kind") == "component" and highlight is None:
        # Study and mate roles may point outside the target component.
        tree = cb.call("doc_tree", {"doc_id": d})["tree"]
        if not (tree.get("studies") or tree.get("mates")):
            revision, _ = _activate_tess(d)
            mesh = _doc_mesh(d) if revision else None
            if mesh and mesh.get("body_components"):
                topo = _component_face_map(mesh, resolved["key"], resolved["matches"])
                if topo:
                    focused = (d, revision, topo)
    token = _FOCUSED_TOPO.set(focused)
    try:
        yield
    finally:
        _FOCUSED_TOPO.reset(token)


def _resolve_camera_target(d: str, target, part_bb: Optional[dict]) -> tuple:
    """(resolved, target_bb, point) for any close-up target: a feature / face / edge / sid
    through _resolve_inspect_target, or a bare world point framed as a cube of `radius`
    (default 8 % of the part diagonal, at least 2 mm)."""
    if isinstance(target, str) and COMPONENT_KEY_RE.fullmatch(target):
        bodies = (cb.call("asm_world_bodies", {"doc_id": d, "explode": False}) or {}).get("bodies", [])
        # doc_query's body_id is the 1-based POSITION in this list (the engine's world-body
        # order) — NOT AsmBodyOut.body_id and NOT a source_ordinals STEP solid ordinal, which
        # count every solid of every component and run past the body count (k23 -> "body_id
        # 1051 out of range (doc has 55 bodies)") or, worse, land on another component.
        selected = [(pos, b) for pos, b in enumerate(bodies, 1) if b.get("component") == target]
        if selected:
            matches = []
            for pos, _body in selected:
                result = cb.call("doc_query", {"doc_id": d,
                                               "query": {"of": "face", "body_id": pos}})
                matches.extend(result.get("matches") or [])
            bbox = _union_bbox([b["bbox"] for _pos, b in selected])
            return {"matches": matches, "label": _component_label(_component_names(d), target),
                    "key": target, "kind": "component"}, bbox, None
        refusal = component_key_refusal(d, target, "render_part")
        if refusal:
            raise ValueError(refusal)
    p = _point_of(target)
    if p is None:
        resolved = _resolve_inspect_target(d, target)
        return resolved, _resolved_bounds(d, resolved, part_bb), None
    radius = target.get("radius") if isinstance(target, dict) else None
    if radius is None:
        diag = math.sqrt(sum(float(s) ** 2 for s in (part_bb or {}).get("size") or (20, 20, 20)))
        radius = max(2.0, 0.08 * diag)
    r = float(radius)
    bb = {"min": tuple(v - r for v in p), "max": tuple(v + r for v in p),
          "size": (2 * r,) * 3, "center": p}
    label = f"point [{p[0]:.4g}, {p[1]:.4g}, {p[2]:.4g}]"
    return {"matches": [], "label": label, "kind": "point"}, bb, p


def _render_target(d: str, spec, part_bb: dict) -> tuple:
    """(resolved, target_bb, point) for render_part's target/emphasize argument. A list of
    feature/face specs is a union target (AABB union, kind "emphasis"); a 3-number list is a
    point. A single spec keeps its resolver record (feature_id feeds the defect lookup)."""
    specs = spec if isinstance(spec, list) and _point_of(spec) is None else [spec]
    parts = [_resolve_camera_target(d, sp, part_bb) for sp in specs]
    if len(parts) == 1:
        return dict(parts[0][0]), parts[0][1], parts[0][2]
    matches = [m for rs, _bb, _p in parts for m in (rs.get("matches") or [])]
    resolved = {"matches": matches,
                "label": ", ".join(str(rs.get("label") or sp)
                                   for (rs, _bb, _p), sp in zip(parts, specs)),
                "kind": "emphasis"}
    boxes = [bb for _rs, bb, _p in parts]
    bounds = _union_bbox(boxes)
    if any("sampled" in b for b in boxes):
        bounds["sampled"] = _union_bbox([b.get("sampled", b) for b in boxes])
    return resolved, bounds, None


def _point_view_dir(point: tuple, part_bb: Optional[dict]) -> tuple:
    """Default camera for a point: from outside the part, looking back at the point from
    above — the direction from the part centre through the point, lifted toward +Z."""
    c = (part_bb or {}).get("center") or (0.0, 0.0, 0.0)
    out = (point[0] - c[0], point[1] - c[1], point[2] - c[2])
    n = math.sqrt(sum(v * v for v in out))
    if n < 1e-9:
        return _vnorm((1.0, 1.0, 0.8))
    return _vnorm((out[0] / n, out[1] / n, out[2] / n + 0.8))


def _visibility_note(info: Optional[dict]) -> str:
    """What the camera ACTUALLY saw of the emphasized target, in words.

    A close-up that frames a face the camera cannot see is worse than no picture at all,
    because the model reads the empty frame as evidence. Say it instead."""
    emp = (info or {}).get("emphasis") or {}
    if not emp:
        return ""
    if emp.get("note"):
        return f" Target visibility unverified ({emp['note']})."
    seen, hidden = emp.get("visible_sids") or [], emp.get("hidden_sids") or []
    edges = emp.get("edge_sids") or []
    occ = emp.get("occluded_frac")
    if occ and occ >= 0.95 and not emp.get("xray"):
        # A few pixels through a crack are not a view of the target.
        return (f" The target is NOT visible from this camera ({occ * 100:.0f}% of it is behind "
                "other material or faces away); view=\"auto\" picks one that shows it.")
    bits = []
    if seen:
        bits.append(f"{len(seen)} of {len(seen) + len(hidden) + len(edges)} target subshape"
                    f"{'s' if len(seen) + len(hidden) + len(edges) != 1 else ''} visible from "
                    f"this camera ({emp.get('coverage', 0) * 100:.1f}% of the frame) "
                    + ", ".join(seen[:6]) + (f" and {len(seen) - 6} more" if len(seen) > 6 else ""))
    if edges:
        bits.append("emphasized edge(s) " + ", ".join(edges[:4]) + " stroked in target colour")
    if hidden:
        bits.append("NOT visible from here: " + ", ".join(hidden[:6])
                    + (f" and {len(hidden) - 6} more" if len(hidden) > 6 else "")
                    + " — call inspect_section or look_around for another angle")
    if occ and occ >= 0.02:
        bits.append(f"{occ * 100:.0f}% of the target's silhouette is behind other material "
                    + ("(drawn through it, x-ray)" if emp.get("xray") else "and hidden here"))
    if not seen and not edges:
        bits.append("the target is NOT visible from this camera; view=\"auto\" picks one that "
                    "shows it")
    return (" " + "; ".join(bits) + ".") if bits else ""


def _merge_annotation_infos(infos: list) -> Optional[dict]:
    """Fold per-tile annotation info into ONE record for a sheet caption: a feature is
    "visible" if any tile saw it, and only a feature no tile could see is reported hidden."""
    live = [i for i in infos if i and i.get("available")]
    if not live:
        return None
    out = dict(live[0])
    out["callouts"] = sorted({c for i in live for c in (i.get("callouts") or [])})
    out["callouts_omitted"] = sorted({c for i in live for c in (i.get("callouts_omitted") or [])
                                      if c not in out["callouts"]})
    seen = set(out["callouts"])
    out["hidden_features"] = sorted({h for i in live for h in (i.get("hidden_features") or [])
                                     if h not in seen})
    out["hidden_faces"] = min(int(i.get("hidden_faces") or 0) for i in live)
    out["hidden_face_list"] = []
    merged_hl = []
    for k, h in enumerate(live[0].get("highlights") or []):
        h = dict(h)
        h["visible"] = any((i.get("highlights") or [{}] * (k + 1))[k].get("visible")
                           for i in live if len(i.get("highlights") or []) > k)
        merged_hl.append(h)
    out["highlights"] = merged_hl
    return out


# --------------------------------------------------------------------------- save_path
# O-16: a render the model can SEE is not yet a figure it can PUT IN a document. The
# tools keep returning the image inline (that is what the vision loop reads) and, when
# `save_path` is given, ALSO write those exact bytes to the caller's own file so a report
# can reference the PNG by path. The write is byte-identical to the inline image — the
# caption carries the length and a sha256 prefix so a reader can prove it.
_RENDER_SAVE_ANYWHERE = "CHUDWARE_RENDER_SAVE_ANYWHERE"
# The workspace/project roots a figure may be written into, in the order project_context
# resolves them for every plm_* tool. A render is a deliverable of the CURRENT project;
# writing one into an arbitrary directory is how an agent scatters files a user never
# finds (and is a path-traversal surface when the doc_id came from a remote client).
# With NO root configured (a standalone MCP client, which cannot set server environment
# variables) there is no project to contain the file in, so an absolute path is accepted
# under the same rule save_part and export_part apply: `_sanitize_output_path`.
_RENDER_SAVE_ROOT_VARS = ("CHUDWARE_PROJECT_SAVE_DIR", "CHUDWARE_PROJECT_DIR",
                          "CHUDWARE_FS_ROOT")


class RenderSaveRefused(CoreError, ValueError):
    """A save_path / frames_dir the render tools refuse; every render tool reports it as
    the same ``{ok: false, code: "save_path_refused"}`` reply, before any engine work."""

    def __init__(self, message: str):
        super().__init__(message, code="save_path_refused")


def _render_save_roots() -> list:
    """[(root variable, real root)] for the current request's workspace/project."""
    out: list = []
    for var in _RENDER_SAVE_ROOT_VARS:
        raw = root_value(var).strip()
        if raw:
            out.append((var, os.path.realpath(os.path.expanduser(raw))))
    return out


def _render_save_target(save_path, *, directory: bool = False,
                        film: bool = False) -> Optional[str]:
    """Validate a file or frame directory before rendering and resolve its destination.

    A relative path is project-root relative (`resolve_agent_path`, the same rule as
    save_part and asm_add_component); with no project root it is refused and an absolute
    path is needed. A supplied path needs write permission under the active tool policy.
    When a project/workspace root is configured the destination (resolved through
    symlinks) must lie inside it; with none configured any absolute path that
    `_sanitize_output_path` accepts is used, exactly as save_part/export_part do. PNG
    files gain a .png suffix when omitted; films and directories retain theirs.
    Refusals raise RenderSaveRefused.
    """
    if save_path is None:
        return None
    if not isinstance(save_path, str) or not save_path.strip():
        raise RenderSaveRefused(
            "save_path must be a non-empty path, absolute or relative to the project root, "
            "e.g. 'figures/fixture-setup.png'")
    if is_risk_denied(RISK_WRITE):
        raise RenderSaveRefused("save_path is denied by the active write-risk policy")
    try:
        expanded = resolve_agent_path(save_path, "save_path")
        if not directory and not film and not expanded.lower().endswith(".png"):
            expanded += ".png"
        out = _sanitize_output_path(expanded)
    except RenderSaveRefused:
        raise
    except ValueError as exc:
        raise RenderSaveRefused(str(exc)) from exc
    if (os.environ.get(_RENDER_SAVE_ANYWHERE) or "").strip().lower() in (
            "1", "true", "yes", "on"):
        return out
    roots = _render_save_roots()
    if not roots:
        return out
    for _var, root in roots:
        try:
            if os.path.commonpath((out, root)) == root:
                return out
        except ValueError:  # different drives on Windows
            continue
    raise RenderSaveRefused(
        f"save_path {out!r} is outside this session's project/workspace directory "
        f"({', '.join(r for _v, r in roots)}). Save the figure under the project root so it "
        f"ships with the deliverable, or set {_RENDER_SAVE_ANYWHERE}=1 to override.")


def _render_save_note(png: str, target: Optional[str]) -> str:
    """Copy the render at `png` to `target` and return the caption clause proving it.

    Byte-for-byte: the saved file IS the inline image, so a figure embedded from the path
    and the picture the model looked at can never diverge. Parent directories are created.
    Returns "" when there is nothing to save."""
    if not target:
        return ""
    parent = os.path.dirname(target)
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(png, "rb") as fh:
        data = fh.read()
    with open(target, "wb") as fh:
        fh.write(data)
    return (f"saved: {target} ({len(data)} B, "
            f"sha256 {hashlib.sha256(data).hexdigest()[:12]})")


def _board_render_session(doc_id):
    """The ECAD board ``render_part`` should draw, or None when it addresses a part.

    An explicit board doc id (an engine ``ecad-…`` id, an id or alias this server opened, or
    a ``.kicad_pcb`` path) is a board. With no doc_id, the current board is drawn only when no
    part document can be resolved. A schematic is refused with the tools that draw one."""
    from .ecad_common import _ECAD, _resolve_ecad_session, ecad_session  # noqa: PLC0415
    from .cad_common import _CUR  # noqa: PLC0415

    def _sch_refusal(ref):
        return ValueError(
            f"render_part: {ref!r} is a schematic, which render_part does not draw. Use "
            "ecad_plot(fmt='svg'|'pdf') for a vector plot or render_schematic_ascii() to "
            "read it; render_part(doc_id=<board>) draws a board.")

    if doc_id:
        raw = str(doc_id).strip()
        lower = raw.lower()
        if lower.endswith(".kicad_sch"):
            raise _sch_refusal(raw)
        known = getattr(ecad_session, "_by_id", {})
        resolved = ecad_session._resolve(raw) if hasattr(ecad_session, "_resolve") else raw
        is_ecad = (lower.endswith(".kicad_pcb") or raw.startswith("ecad-")
                   or resolved in known
                   or raw in (_ECAD.get("current_pcb"), _ECAD.get("current_sch")))
        if not is_ecad:
            return None
        session = _resolve_ecad_session(raw)
        if session.kind != "pcb":
            raise _sch_refusal(raw)
        return session
    if _CUR.get("doc_id") or not _ECAD.get("current_pcb"):
        return None
    try:
        _doc(None)
        return None  # a part is open (e.g. in the GUI): render_part keeps meaning the part
    except Exception:  # noqa: BLE001
        return _resolve_ecad_session(_ECAD["current_pcb"], "pcb")


def _render_board(session, view, save_to, unsupported: dict, target=None) -> list:
    """render_part on a board: the 2x2 board grid, or one named board view."""
    from services.ecad import board_render  # noqa: PLC0415
    bad = [k for k, v in unsupported.items() if v is not None]
    if bad:
        raise ValueError(
            f"render_part: {', '.join(bad)} apply to 3D parts, not to a board. A board takes "
            f"view= one of {', '.join(board_render.VIEWS)} (or none for all four); call "
            "ecad_to_3d() and render_part on the part it creates for a 3D model view.")
    name = None
    if view is not None:
        name = str(coerce_json_or_repr(view)).strip().lower()
        if name in ("", "auto", "grid"):
            name = None
        elif name not in board_render.VIEWS:
            raise ValueError(
                f"render_part: unknown board view {view!r}. Board views: "
                f"{', '.join(board_render.VIEWS)} (omit view for the 2x2 grid of all four).")
    img, caption = board_render.render_board(session.doc, name, target=target)
    stem = "".join(ch if ch.isalnum() or ch in "-_" else "_"
                   for ch in str(session.doc.get("name") or "board"))
    png = render_output_path(f"{stem}-board-{name or 'grid'}", ".png")
    img.save(png)
    return _with_save_note([Image(path=png), caption], _render_save_note(png, save_to))


def _with_save_note(result, note: str):
    """Append the save clause to a [image, caption] pair (or pair a bare Image with it)."""
    if not note:
        return result
    if isinstance(result, list):
        if len(result) >= 2:
            cap = str(result[1] or "").strip()
            return [result[0], (cap + " " + note).strip() if cap else note]
        if len(result) == 1:
            return [result[0], note]
        return [note]
    return [result, note]


# ------------------------------------------------------------------- planner shot grids
def _decorate_tile(png: str, frame: Optional[dict], view: dict) -> None:
    """Per-tile evidence for render_shot_grid: an attachment defect painted on the tile aimed
    at it (the pinned view carries "defect")."""
    if view.get("defect"):
        _paint_defect(png, frame, view["defect"])


def _shot_grid(d: str, plan: dict, *, stem: str, highlight=None,
               emphasis_mode: Optional[str] = "emphasis", annotate: bool = True,
               background: Optional[list] = None, component_colors: bool = False) -> tuple:
    """(png, caption) for a plan: the lettered grid and its self-sufficient caption, plus the
    emphasis palette block when a target is painted."""
    png, info = _sp.render_shot_grid(d, plan, highlight=highlight, emphasis_mode=emphasis_mode,
                                     annotate=annotate, background=background,
                                     decorate=_decorate_tile, stem=stem,
                                     component_colors=component_colors)
    if component_colors:
        for tile in info["annotations"]:
            _require_component_colors(tile)
    return png, info["caption"] + _palette_caption_block(info.get("palette"))


# ------------------------------------------------------------------- study-setup figure
# The FIXTURE/LOAD figure an evidence document needs. Every face selection goes through
# cad_sim_tools' own resolver stack — _norm_bc_list, _sim_face_points, _build_load_specs,
# _reject_fully_constrained_loads — i.e. exactly the calls run_fea_static makes, so this
# figure is a picture of the study that WOULD solve rather than a second reading of the
# same words, and a setup the solver refuses is refused here too. The painted faces are
# additionally PROVEN to carry the solver's own node sets (_bc_group), because a figure
# showing the wrong face is worse than no figure: it is false evidence.
_FIXTURE_RGB, _FIXTURE_COLOUR = _HIGHLIGHT_PALETTE[0]   # magenta
_LOAD_RGB, _LOAD_COLOUR = _HIGHLIGHT_PALETTE[1]         # violet


def _bc_group(d: str, query, solver_sets: list, label: str) -> dict:
    """Pair ONE boundary-condition query's SOLVER node sets with the faces to paint.

    `solver_sets` are the doc_face_points sets cad_sim_tools already resolved for this
    query — the authority on which nodes the solve drives. The paint and the legend need
    sids and areas, which only the query MATCHES carry, so the two are cross-checked here:
    every sampled solver node must lie on a face this figure will colour. A mismatch means
    the picture and the study disagree, and we refuse instead of shipping it.
    Returns {query, matches, sids, n_points}."""
    solver_pts = {tuple(round(float(c), 6) for c in p[:3])
                  for s in solver_sets for p in (s.get("points") or [])
                  if isinstance(p, (list, tuple)) and len(p) >= 3}
    rsl = _resolve_inspect_target(d, _picked_face(query))
    matches = [m for m in (rsl.get("matches") or []) if m.get("kind") != "edge"]
    if not matches:
        raise ValueError(
            f"{label} query {query!r} resolved to solver nodes but to no renderable FACE "
            "— a study-setup figure can only colour faces. Name the face itself (a sid from "
            "describe_part, or a query_geometry face query).")
    painted_pts = {tuple(round(float(c), 6) for c in p[:3])
                   for m in matches for p in _match_point_cloud(d, m)}
    if not solver_pts <= painted_pts:
        raise ValueError(
            f"{label} query {query!r} does not colour what it solves: "
            f"{len(solver_pts - painted_pts)} of {len(solver_pts)} solver sample points are "
            f"not on the {len(matches)} face(s) this figure would colour "
            f"({', '.join(str(m.get('sid')) for m in matches)}). Pass the face SID from "
            "describe_part() so the figure and the study cannot disagree.")
    return {
        "query": query,
        "matches": matches,
        "sids": [str(m.get("sid")) for m in matches if m.get("sid")],
        "n_points": len(solver_pts),
    }


def _sids_areas_text(groups: list) -> str:
    """``Ftop 1200 mm2, Fbot 800 mm2`` across every group of one BC role."""
    bits: list = []
    for g in groups:
        for m in g["matches"]:
            sid = str(m.get("sid") or "unnamed face")
            try:
                area = float(m.get("area_or_len"))
            except (TypeError, ValueError):
                bits.append(sid)
                continue
            bits.append(f"{sid} {area:.4g} mm2")
    return ", ".join(bits) if bits else "no sid"


def _held_text(groups: list, held: list) -> str:
    """What the fixtures hold: all DOF, the world axes of each roller/symmetry face, or how far it gives way."""
    if not any(held):
        return "fully fixed, all DOF"
    def gives(k):
        each = k if isinstance(k, (list, tuple)) else [k]
        return f" by springs of {'/'.join(f'{v:.4g}' for v in each)} N/mm" + (" (x/y/z)" if len(each) > 1 else "")
    return "; ".join(
        f"{', '.join(g['sids']) or 'face'} held "
        + (f"in {'/'.join('xyz'[a] for a in how['dofs'])} only (roller/symmetry)" if "dofs" in how
           else "in all DOF")
        + (gives(how["stiffness_n_mm"]) if "stiffness_n_mm" in how else "")
        for g, how in zip(groups, held))


def _entry_anchor(group: dict) -> Optional[list]:
    """Area-weighted centroid of ONE load entry's faces — where its arrow lands.

    Weighted, not plain-mean: an entry naming a big barrel and a sliver chamfer must anchor
    on the barrel. Falls back to a plain mean when no face reports an area, and to None when
    no match carries a centroid at all (nothing to point at)."""
    num = [0.0, 0.0, 0.0]
    wsum = 0.0
    for m in group["matches"]:
        c = m.get("centroid")
        if not isinstance(c, (list, tuple)) or len(c) < 3:
            continue
        try:
            w = float(m.get("area_or_len"))
        except (TypeError, ValueError):
            w = 0.0
        w = w if w > 0.0 else 1.0
        wsum += w
        for i in range(3):
            num[i] += w * float(c[i])
    return [c / wsum for c in num] if wsum > 0.0 else None


def _body_loads_text(pulls: dict) -> str:
    """What pulls on every bit of the part, in words; "" without a body load."""
    def vec(v):
        return "[" + ", ".join(f"{c:.4g}" for c in v) + "]"
    bits = []
    if any(pulls.get("gravity_g") or ()):
        bits.append(f"pulled by {vec(pulls['gravity_g'])} g")
    if turn := pulls.get("rotation"):
        bits.append(f"turning at {turn['rpm']:.4g} rpm about the axis {vec(turn['axis'])} through "
                    f"{vec(turn['at'])} mm")
        if turn.get("alpha_rad_s2"):
            bits.append(f"that speed changing by {vec(turn['alpha_rad_s2'])} rad/s2")
    for spec in pulls.get("masses", []):
        bits.append(f"{spec['mass_g']:.4g} g attached"
                    + (f" at {vec(spec['at'])} mm" if spec.get("at") else "")
                    + (f", {vec(spec['size_mm'])} mm large" if spec.get("size_mm") else ""))
    return "; ".join(bits)


def _load_resultant(d: str, load_specs: list, groups: list) -> tuple:
    """(resultant [Fx,Fy,Fz] N, per-load description, per-entry records) for the solver's own
    load payload.

    A force load contributes its vector as given. A pressure load contributes
    p[MPa] * area[mm2] = N along the INWARD face normal — what {"face": q, "pressure": p}
    means to the solver. On a curved face the normal turns, so the net force is integrated
    over the face's own triangles: a full bore balances to zero, a half bore pushes with
    p * diameter * length.

    The per-entry records ({vector, mag, anchor, sids, curved}) are what the figure DRAWS: the
    resultant alone is not the load — four tangential tractions summing to zero are a couple,
    and a figure showing nothing for them is false evidence."""
    total = [0.0, 0.0, 0.0]
    terms: list = []
    entries: list = []

    def _entry(vec: list, g: dict) -> None:
        entries.append({"vector": [float(c) for c in vec],
                        "mag": math.sqrt(sum(float(c) * float(c) for c in vec)),
                        "anchor": _entry_anchor(g), "sids": list(g["sids"]), "curved": []})

    for spec, g in zip(load_specs, groups):
        if spec.get("type") == "force":
            f = [float(c) for c in spec["vector"]]
            for i in range(3):
                total[i] += f[i]
            terms.append(f"force [{f[0]:.4g}, {f[1]:.4g}, {f[2]:.4g}] N on "
                         f"{', '.join(g['sids']) or 'the resolved face(s)'}")
            _entry(f, g)
            continue
        p = float(spec.get("magnitude") or 0.0)
        net = _setup.pressure_net(d, g["matches"], p)
        area, vec = net["area_mm2"], net["net_n"]
        for i in range(3):
            total[i] += vec[i]
        where = ", ".join(g["sids"]) or "the resolved face(s)"
        curved = [m for m in g["matches"] if not _setup.is_flat(m)]
        size = math.sqrt(sum(c * c for c in vec))
        if not curved:
            terms.append(f"pressure {p:.4g} MPa over {area:.4g} mm2 = {size:.4g} N "
                         f"{'inward' if p > 0 else 'outward'} along the face normal of {where}")
        else:
            push = "into the surface" if p > 0 else "away from the surface"
            text = (f"pressure {p:.4g} MPa over {area:.4g} mm2 of {where}, pushing {push} "
                    f"at every point (p*A = {abs(p) * area:.4g} N)")
            if net["unresolved"]:
                text += (f"; net force NOT computed: {', '.join(net['unresolved'])} has no "
                         "tessellation, so the resultant leaves it out")
            elif net["balanced"]:
                text += "; net force about 0 N because it balances around the face"
            else:
                text += f"; net force {size:.4g} N"
            terms.append(text)
        _entry(vec, g)
        entries[-1]["curved"] = curved
        entries[-1]["pressure"] = p
    return total, terms, entries



@contextmanager
def _exploded_view(doc_id: str, tool: str):
    """Render the assembly's exploded view for the duration of the block.

    The explode offsets (authored asm_explode_step steps, else the automatic plan) apply on
    top of the solved poses; mates, the document and the app's explode toggle are untouched."""
    try:
        state = cb.call("doc_set_render_explode", {"doc_id": doc_id, "on": True}) or {}
    except Exception as e:  # noqa: BLE001 — a part is refused by name, anything else re-raised
        if "not an assembly" not in str(e):
            raise
        raise ValueError(f"{tool}(exploded=True): this document is not an assembly; only an "
                         "assembly has an exploded view.") from e
    try:
        if not state.get("components"):
            raise ValueError(
                f"{tool}(exploded=True): nothing moves in the exploded view. Author steps with "
                "add_features asm_explode_step / asm_explode_auto; the automatic plan needs two "
                "or more components and one that is not grounded.")
        yield state
    finally:
        cb.call("doc_set_render_explode", {"doc_id": doc_id, "on": False})


def _require_component_colors(info: dict) -> None:
    if not info.get("available") or not info.get("component_legend"):
        reason = info.get("note") or "no visible component faces"
        raise ValueError(f"render_part: component colors unavailable ({reason}). "
                         "Retry without component_colors.")


def _view_title(d: str, view_dir, section: Optional[dict], bbox: Optional[dict]) -> list:
    """The strip under a view of the whole document: its name and overall size, where the
    camera stands and any cut."""
    name = (_handoff_doc_name(d) or "").strip()[:40]
    size = _bbox_dimensions_mm(bbox["size"]) + " overall" if (bbox or {}).get("size") else ""
    rows = [", ".join(t for t in (name, size) if t), f"Seen {_view_words(view_dir)}"]
    if section:
        rows.append("C" + _cut_words(section)[1:])
    return [r for r in rows if r]


def _closeup_size(view_dir, target_bb: dict, point: Optional[tuple], depth) -> dict:
    """A long target gets a long picture. A point has no shape of its own, and a depth pair
    keeps its two panels at the standard size."""
    if point is not None or depth:
        return {}
    return _fit_size(view_dir, target_bb, area=_CLOSEUP_TOKEN_W * _CLOSEUP_TOKEN_H,
                     lo=0.7, hi=2.2)


def _point_note(d: str, point: tuple) -> tuple:
    """What is at a point target: (short text for the picture, sentence for the caption)."""
    mesh = _doc_mesh(d)
    found = nearest_surface(mesh, point)
    if found is None:
        return "", ""
    dist, face, _at = found
    topo = _doc_topo_maps(d)
    t = next((t for t, i in _mesh_topo_index(mesh)[0].items() if i == face), None)
    sid = topo["face"][t - 1].get("sid") if t and t <= len(topo["face"]) else None
    owner = (mesh.get("body_components") or {}).get(mesh["faces"][face]["body"])
    name = _component_label(_component_names(d), owner) if owner else ""
    what = (f"face {sid}" if sid else "a surface") + (f" of {name}" if name else "")
    where = "on" if dist < 0.01 else f"{dist:.3g} mm from"
    return (f", {where} {name or what}",
            f"The point, at the centre of the picture, is {where} {what}. ")


def _fit_size(view_dir, bbox, *, area: int = _RENDER_W * _RENDER_H, lo: float = 0.55,
              hi: float = 2.6, keep: tuple = (0.75, 1.7)) -> dict:
    """{"W", "H"} shaped to the subject at the usual pixel budget, or {} while its outline
    (width / height) is within `keep` of the standard frame: a rifle in a 5:4 picture is a
    thin stripe between two empty bands."""
    dimensions = (bbox or {}).get("size")
    if not dimensions or len(dimensions) != 3:
        return {}
    d = _vnorm(view_dir)
    up = (0, 1, 0) if abs(d[2]) > 0.985 else (0, 0, 1)
    right = _vnorm(_vcross(up, d))

    def span(axis):
        return sum(abs(t) * length for t, length in zip(axis, dimensions))

    ratio = span(right) / max(span(_vcross(d, right)), 1e-6)
    if keep[0] <= ratio <= keep[1]:
        return {}
    ratio = min(max(ratio, lo), hi)
    width = int(math.sqrt(area * ratio))
    return {"W": width, "H": math.ceil(width / ratio)}


def _section_depth_size(view_dir, bbox):
    """Spend the normal pixel budget on the long axis of a wide elevation."""
    size = _fit_size(view_dir, bbox, lo=1.0, hi=math.inf, keep=(0.0, 2.0))
    if size:
        # Keep the standard image area up to a readable width and height.
        ratio = size["W"] / size["H"]
        size["W"] = min(960, size["W"])
        size["H"] = max(152, math.ceil(size["W"] / ratio))
    return size


def _depth_caption(info: dict) -> str:
    if not info.get("available") or not info.get("depth_caption"):
        reason = info.get("note") or "no usable surface depth"
        raise ValueError(f"render_part: depth unavailable ({reason}). Retry without depth.")
    return " " + info["depth_caption"]


def register_cad_render_tools(mcp: FastMCP) -> None:
    """CAD render + close-up inspection MCP tools (split out of cad_tools.py): render_part, contact_sheet, render_views, inspect_part, look_around, inspect_feature."""


    @mcp.tool()
    def render_part(doc_id: Optional[str] = None,
                    view: Optional[Union[str, dict]] = None,
                    target: Optional[Union[str, dict, list]] = None,
                    emphasize: Optional[Union[str, dict, list]] = None,
                    emphasis_mode: str = "emphasis",
                    highlight: Optional[Union[str, dict, list]] = None,
                    annotate: Optional[bool] = None,
                    display_quality: Optional[str] = None,
                    background: Optional[Union[list, str]] = None,
                    save_path: Optional[str] = None,
                    section: Optional[Union[str, dict]] = None,
                    exploded: bool = False,
                    depth: Optional[Literal["color", "gray"]] = None,
                    component_colors: bool = False,
                    measure_page: int = 1) -> list:
        """Render one plain isometric image and caption by default. Use view="grid" for four views.

        view="measure" draws an isometric wireframe including back edges. Each wire
        shows its 3D length in mm, with a nearby pointer if the number won't fit.
        Curves show arc length. Counts group equal parallel edges and matching rims.
        Teal dimensions show selected center distances and tangent gaps around circles.
        Dense parts split across sheets. Repeat with measure_page=2, 3, ... as indicated.
        Use this view alone, optionally with save_path, background or display_quality.

        Assembly previews omit hidden components. A component target such as "k2"
        reveals that component. For touching faces that share an SID, target one
        component at a time. General queries and highlights inspect the full assembly.
        A PCB board doc_id (or the active board when no part is open) renders top, bottom,
        3D iso and all-copper views; view="top"|"bottom"|"iso"|"copper" gives one. Unfilled
        pours are hatched (ecad_fill_zones computes them). Crowded labels are omitted.
        Use target="U1" with view omitted for that exact reference's pad map, board
        location and pad nets. No KiCad needed.

        In grid mode the planner picks complementary views A–D with face IDs and world axes. Read the
        caption for sections, X-rays, target visibility, the face legend and unseen faces.
        Verify critical dimensions with measure_between. Confirm ambiguous IDs with query_geometry.

        target frames and paints a feature ID/name, component ID, face/edge SID, geometry query,
        [x,y,z] or {"point":[x,y,z],"radius":mm}. A list frames several targets.
        highlight paints without reframing. Structured targets
        also accept JSON strings. To frame a solid use target={"of":"face","body_id":2}
        with a current list_world_bodies ID. Red marks the selection by default.
        Use emphasis_mode="per_face" for individual colours (ten before repeating).

        For a single camera use "auto", "front", "back", "top", "bottom", "left",
        "right", "iso", {"azimuth":deg,"elevation":deg} (0 front, 90 right), or
        {"dir":[x,y,z]} (scene to camera). Optional camera keys are distance in mm
        (0/null auto-fits; the camera always stays outside the part), fov in degrees
        (default 30) and projection ("ortho" or "perspective").

        component_colors=True distinguishes assembly instances or separate solid bodies in
        a multibody part (including STEP), on one view or on view="grid". The caption gives
        instance IDs for assemblies and current body_id values for parts. Tags point to
        visible instances where space permits. Check the caption for incomplete ID coverage.
        For counts use an annotated face-on view.
        Clean axis views (e.g. view="top", annotate=False) outline visible height
        steps. target or section alone chooses a single camera automatically.
        depth="color" or "gray" pairs one shaded view (default iso) with a
        visible-surface depth map in mm. Use a face-on view for steps and recesses.
        Combine section and depth to compare pocket floors behind the cut. The
        depth map then measures perpendicular to the cut plane, with cut material
        hatched at zero and thin lines between adjacent cut bodies.
        The automatic camera looks straight into the cut. Wide
        sections stack above their depth maps. Use wall_thickness for thickness.

        section cuts every requested view. Use "top"/"front"/"right" (XY/XZ/YZ through
        world origin), {"plane":name,"offset":mm} or {"origin":[x,y,z],"normal":[nx,ny,nz]}.
        The positive side is removed (a pale outline of it stays on a whole single part) and
        the cut hatched. Add "flip":true to reverse.
        The caption includes the plane and section area.

        The strip below an annotated image gives the target, its size in mm, the viewpoint, any
        cut plane, the world axes and the scale. Nothing is written over the geometry except
        ID tags on leaders. Assembly captions list the components in frame and where they are.
        A point target picks a camera that can see the point, or cuts through it when it is
        enclosed, and the caption names the nearest surface. radius is what the image shows.
        Plain iso defaults to annotate=False. Other views and overlays default to True.
        annotate=False suppresses edges, tags, scale, tile letters and axis triads, and the
        planner picks only uncut exterior views (an explicit section= still cuts). background accepts [r,g,b] or "#rrggbb".
        display_quality ("draft"/"standard"/"fine") changes the saved document setting.
        save_path writes the PNG: inside the project (relative paths from its root) when one
        is configured, else any absolute path as for save_part. A refused path returns
        {ok:false, code:"save_path_refused"} before rendering.
        Returns [image, caption]. Eval gets {ok, caption, images:[{path,mime,width,height}],
        saved_path?}.
        exploded=True (assemblies) renders the exploded view: the authored explode steps
        (asm_explode_step / asm_explode_auto), else the automatic plan, on top of the solved
        poses. Mates and the document are unchanged."""
        view = coerce_json_or_repr(view)
        grid = isinstance(view, str) and view.strip().lower() == "grid"
        measure = isinstance(view, str) and view.strip().lower() == "measure"
        if measure_page < 1 or (measure_page != 1 and not measure):
            raise ValueError("render_part: measure_page starts at 1 and requires view='measure'.")
        if measure and (annotate is False or component_colors or exploded or any(
                x is not None for x in (target, emphasize, highlight, section, depth))):
            raise ValueError("render_part: view='measure' requires an annotated wireframe "
                             "without other overlays, targets or explosions.")
        if component_colors:
            clash = [name for name, value in (
                ("target", target), ("emphasize", emphasize), ("highlight", highlight),
                ("section", section), ("depth", depth), ("exploded", exploded or None))
                if value is not None]
            if clash:
                raise ValueError(
                    f"render_part: component_colors shades whole components on exterior views, so "
                    f"it cannot combine with {' or '.join(clash)}. Drop component_colors to keep "
                    f"{' and '.join(clash)}, or drop {' and '.join(clash)} to keep the colors "
                    "(any single view or view='grid').")
        if depth is not None:
            if grid:
                raise ValueError("render_part: depth requires one view, e.g. view='top'.")
            if depth not in ("color", "gray"):
                raise ValueError("render_part: depth must be 'color' or 'gray'.")
            if view is None and section is None:
                view = "iso"
        if exploded:
            d = _doc(doc_id)
            with _exploded_view(d, "render_part"):
                return render_part(doc_id=d, view=view, target=target, emphasize=emphasize,
                                   emphasis_mode=emphasis_mode, highlight=highlight,
                                   annotate=annotate, display_quality=display_quality,
                                   background=background, save_path=save_path,
                                   section=section, depth=depth)
        # Validate the destination BEFORE any engine work: a refused path must not cost a
        # render (and must be reported as the argument error it is, not as a render failure).
        try:
            save_to = _render_save_target(save_path)
        except RenderSaveRefused as e:
            return [_err(e)]
        board = _board_render_session(doc_id)
        if board is not None:
            return _render_board(board, view, save_to,
                                 {"emphasize": emphasize,
                                  "highlight": highlight, "section": section,
                                  "display_quality": display_quality, "depth": depth,
                                  "component_colors": component_colors or None}, target=target)
        target, emphasize, highlight = map(_normalize_target, (target, emphasize, highlight))
        if target is not None and emphasize is not None:
            raise ValueError(
                "render_part: pass target= OR emphasize=, not both — emphasize is only an alias "
                "of target (the thing to frame AND paint), so two values leave the framing "
                "ambiguous. To frame and paint several things give target a list, e.g. "
                "target=[\"f2\", \"f5\"]; to paint something WITHOUT reframing use highlight=.")
        sec, sec_desc = _parse_section(section, tool="render_part")
        bg = render_background(background)
        d = _doc(doc_id)
        if display_quality is not None:
            # Persists on the document (view setting, no revision bump) — nothing to restore.
            # Let a bad tier name surface: the engine refuses instead of guessing. A
            # JSON-quoted tier ('"fine"') is the tier, as it is for a named view.
            cb.call("doc_set_display_quality",
                    {"doc_id": d,
                     "quality": str(coerce_json_or_repr(display_quality)).strip().lower()})
        emp_spec = emphasize if emphasize is not None else target
        with _assembly_display(d, emp_spec, highlight):
            if measure:
                from .measure_view import measure_view
                png = render_output_path(_render_stem(d, "measure"), ".png")
                caption = measure_view(d, png, _check_views("render_part", ["iso"])[0],
                                       bg, measure_page)
                return _with_save_note(_captioned_render(png, d, ["measure"], caption=caption),
                                       _render_save_note(png, save_to))
            return _part_view(d, view, grid, emp_spec, emphasis_mode, highlight, annotate, bg,
                              save_to, sec, sec_desc, depth, component_colors)

    def _part_view(d, view, grid, emp_spec, emphasis_mode, highlight, annotate, bg,
                   save_to, sec, sec_desc, depth, component_colors):
        part_bb = None
        if view is None or grid:
            part_bb = _render_bbox(d)
            if not part_bb.get("size"):
                if component_colors:
                    raise ValueError("render_part: component colors require an assembly or multibody part.")
                if sec is not None:
                    raise ValueError("render_part: section= cuts a 3D part, and this document "
                                     "has no solid to cut (it is a drawing or empty).")
                # A drawing document has no solid to plan cameras around; its sheet is the
                # picture.
                png = render_output_path(_render_stem(d, "drawing"), ".png")
                try:
                    rd = cb.call("drawing_render_png", {"doc_id": d, "out_path": png})
                except Exception:  # noqa: BLE001
                    rd = {"ok": False}
                if rd.get("ok") and os.path.exists(png):
                    return _with_save_note(_captioned_render(png, d, ["drawing"]),
                                           _render_save_note(png, save_to))
                raise ValueError(f"Render failed: {render_failure_reason(d, {'reason': 'no bodies to render'})}")
        if view is None:
            view = "auto" if emp_spec is not None or sec is not None else "iso"
        if annotate is None:
            plain_iso = isinstance(view, str) and view.strip().lower() == "iso"
            annotate = not plain_iso or component_colors or any(
                x is not None for x in (emp_spec, highlight, sec, depth))

        if grid:
            sec_pins = _section_pins(sec) if sec is not None else None
            if emp_spec is None:
                plan = _sp.plan_shots(d, k=4, part_bbox=part_bb, roles=_planning_roles(d),
                                      pinned=sec_pins,
                                      sections=bool(annotate) and not component_colors)
                png, caption = _shot_grid(d, plan, stem=_render_stem(d, "shots"),
                                          highlight=highlight, emphasis_mode=None,
                                          annotate=bool(annotate), background=bg,
                                          component_colors=component_colors)
                if sec is not None:
                    caption += _section_caption(d, sec, sec_desc)
                return _with_save_note([Image(path=png), caption],
                                       _render_save_note(png, save_to))
            _sp.prime_face_clouds(d)
            resolved, target_bb, point = _render_target(d, emp_spec, part_bb)
            label = str(resolved.get("label") or "target")
            # An explicit section is the caller's chosen cut: the defect camera would compete
            # with it for tile A, so it only runs on the planner's own choice of views.
            defect = None if sec is not None else _attachment_defect(d, resolved)
            pinned = sec_pins
            if defect:
                pinned = [{"dir": list(_defect_view_dir(defect, part_bb, d)),
                           "label": f"shows-{defect.get('verdict')}", "defect": defect,
                           "fit_points": [defect[k] for k in ("nearest_point",
                                                              "nearest_point_on_part",
                                                              "location") if defect.get(k)]}]
            plan = _sp.plan_shots(d, target={"matches": resolved["matches"], "label": label,
                                             "bbox": target_bb, "kind": resolved.get("kind")},
                                  k=4, pinned=pinned, part_bbox=part_bb,
                                  roles=_planning_roles(d, resolved["matches"]),
                                  sections=bool(annotate))
            png, caption = _shot_grid(d, plan, stem=_render_stem(d, f"shots-{label}"),
                                      highlight=highlight,
                                      emphasis_mode=emphasis_mode or "emphasis",
                                      annotate=bool(annotate), background=bg)
            if defect:
                caption += (f" ATTACHMENT DEFECT ({defect.get('verdict')}): "
                            f"{defect.get('detail')} — tile A is aimed to show it, with the "
                            f"evidence painted.")
            if sec is not None:
                caption += _section_caption(d, sec, sec_desc)
            return _with_save_note([Image(path=png), caption], _render_save_note(png, save_to))

        view_spec, cam_opts = _split_view(view)
        view_name = view if isinstance(view, str) else "custom"
        auto_view = isinstance(view_spec, str) and view_spec.strip().lower() == "auto"
        whole_persp = emp_spec is None and isinstance(view, dict) and (
            cam_opts["projection"] == "perspective" or cam_opts["distance"] is not None)
        if emp_spec is not None or whole_persp:
            part_bb = _render_bbox(d)
            if not part_bb.get("size"):
                raise ValueError("render_part: the part has no geometry to frame yet")
            point = None
            if whole_persp:
                resolved = {"matches": [], "label": "whole part", "kind": "part"}
                target_bb = part_bb
            else:
                resolved, target_bb, point = _render_target(d, emp_spec, part_bb)
            matches = resolved["matches"]
            xray = False
            with _closeup_topology(d, resolved, highlight):
                section = sec
                if auto_view:
                    if sec is not None:
                        view_dir, view_label, defect = _section_view_dir(sec), "section", None
                    else:
                        view_dir, view_label, defect, section, xray = _auto_view(
                            d, resolved if not whole_persp else {}, matches, target_bb, part_bb,
                            point)
                else:
                    view_dir = _check_views("render_part", [view_spec], matches)[0]
                    view_label = view_spec if isinstance(view_spec, str) else "custom"
                    defect = None if sec is not None else _attachment_defect(d, resolved)
                    if sec is None:
                        section = _sp.sections_for_views(
                            d, matches, target_bb, [view_dir], part_bb)[0]
                projection = cam_opts["projection"] or "perspective"
                label = str(resolved.get("label") or "target")
                at_point = _point_note(d, point) if point is not None else ("", "")
                png, ann_info = _closeup(
                    d, matches, target_bb, view_dir, label=label + at_point[0],
                    stem=_render_stem(d, f"closeup-{view_label}"),
                    emphasis_mode=emphasis_mode or "emphasis",
                    annotate=bool(annotate), highlight=highlight,
                    background=bg, projection=projection, fov_deg=cam_opts["fov"],
                    distance=cam_opts["distance"], scene_bbox=part_bb, point=point,
                    defect=defect, section=section, depth=depth, component_colors=component_colors,
                    xray=xray, **_closeup_size(view_dir, target_bb, point, depth))
            if component_colors:
                _require_component_colors(ann_info)
            cam = ann_info.get("camera") or {}
            span = target_bb.get("sampled", target_bb)
            digits = 6 if "sampled" not in target_bb and point is None else 4
            basis = "sampled extent" if "sampled" in target_bb else "frame" if point is not None else "target extent"
            if point is not None:
                caption_extra = at_point[1]
                if section is not None and sec is None:
                    caption_extra += ("The point is enclosed, so no outside camera sees it; the "
                                      f"view is {_cut_words(section)}. ")
            else:
                caption_extra = ""
            caption_extra += (
                f"CLOSE-UP of {label!r}"
                + (f" ({len(matches)} subshape{'s' if len(matches) != 1 else ''})"
                   if matches else "")
                + f", {basis} {_bbox_dimensions_mm(span['size'], digits)}, z "
                f"{span['min'][2]:.{digits}g}..{span['max'][2]:.{digits}g}. Seen {_view_words(view_dir)}, camera "
                f"dir [{view_dir[0]:.2f}, {view_dir[1]:.2f}, {view_dir[2]:.2f}]"
                + (", perspective" if cam.get("distance") else ", orthographic")
                + (("" if auto_view else ", the target is hidden from this camera so the part "
                    "is opened") + ", SECTION through the target (cut face hatched)"
                   if section is not None and sec is None else "") + "."
            ) + _visibility_note(ann_info)
            if defect:
                caption_extra += (f" ATTACHMENT DEFECT ({defect.get('verdict')}, camera chosen to "
                                  f"show it): {defect.get('detail')}")
            if sec is not None:
                caption_extra += _section_caption(d, sec, sec_desc, view_dir)
            elif section is not None:
                caption_extra += (" Section numbers (same plane as the image): "
                                  f"{_section_numbers(d, section)}.")
            caption_extra += _palette_caption_block(
                ((ann_info.get("emphasis") or {}).get("palette")) if ann_info else None)
            if depth:
                caption_extra += _depth_caption(ann_info)
            result = _captioned_render(png, d, [f"closeup-{view_label}"],
                                       annotations=ann_info, extra=caption_extra.strip(),
                                       caption="" if section is not None else None)
            return _with_save_note(result, _render_save_note(png, save_to))

        # Durable, not scratch: this exact path is returned when annotate=False with nothing
        # emphasized, and by the drawing-render fallback below.
        png = render_output_path(_render_stem(d, view_name), ".png")
        ann_info = None
        view_dir = cut = None
        auto_note = ""
        if auto_view:
            # view="auto" is the planner's best single camera for the whole part (or, with a
            # section=, the camera that looks at its cut face). A document with no solid is a
            # drawing: view_dir stays None and the engine's own render / drawing sheet answers.
            part_bb = part_bb or _render_bbox(d)
            if part_bb.get("size"):
                if sec is not None:
                    # A depth pair compares distances along the normal. Look down that
                    # axis to avoid foreshortening holes or hiding steps behind a wall.
                    view_dir = tuple(sec["normal"]) if depth else _section_view_dir(sec)
                    auto_note = " Auto view: looking at the cut face."
                else:
                    best = _sp.plan_shots(d, k=1, part_bbox=part_bb, roles=_planning_roles(d),
                                          sections=bool(annotate))["views"][0]
                    view_dir = _vnorm(tuple(best["dir"]))
                    auto_note = (f" Auto view: the shot planner's best single camera "
                                 f"({best.get('label') or 'auto'}), dir "
                                 f"[{view_dir[0]:.2f}, {view_dir[1]:.2f}, {view_dir[2]:.2f}].")
            elif depth or component_colors:
                raise ValueError("render_part: depth and component colors require a 3D model.")
            elif sec is not None:
                raise ValueError("render_part: section= cuts a 3D part, and this document has "
                                 "no solid to cut (it is a drawing or empty).")
        else:
            view_dir = _check_views("render_part", [view_spec])[0]
        if view_dir is not None:
            part_bb = part_bb or _render_bbox(d)
            size = {}
            if depth and sec is not None:
                size = _section_depth_size(view_dir, part_bb)
            elif not depth:
                size = _fit_size(view_dir, part_bb)
            cut = sec
            if sec is not None:
                cut = dict(sec, ghost=_sp._doc_kind_word(d) != "assembly")
            # Depth, labels and ID overlays must sample the very same native pixels.
            smooth = not (annotate or sec or depth or component_colors or highlight is not None)
            # Parallel flats at different heights otherwise have identical shading
            # head-on. The ordinary isometric view retains its material-only shading.
            relief = smooth and sum(abs(c) > 1e-9 for c in view_dir) == 1
            png, frame, _r = _render_view_png(d, view_dir, png, name="",
                                              annotate=False, background=bg,
                                              section=cut, supersample=smooth,
                                              relief_edges=relief, **size)
        else:
            frame = None
            params = {"doc_id": d, "out_path": png, "annotate": bool(annotate),
                      "direction_labels": False}
            if bg is not None:
                params["background"] = bg
            r = cb.call("doc_render_png", params)
            if not r.get("ok") or not os.path.exists(png):
                try:
                    rd = cb.call("drawing_render_png", {"doc_id": d, "out_path": png})
                except Exception:  # noqa: BLE001
                    rd = {"ok": False}
                if rd.get("ok") and os.path.exists(png):
                    return _with_save_note(_captioned_render(png, d, [view_name]),
                                           _render_save_note(png, save_to))
                raise ValueError(f"Render failed: {render_failure_reason(d, r)}")
        # Mesh-accurate overlay: B-rep edges (hidden-line removed), explicit `highlight`
        # targets, feature callouts and a scale bar, reprojected through the SAME camera the
        # engine just rendered — its own echoed frame when it gave us one. Degrades to a
        # no-op if the tessellation or numpy is unavailable. A section skips the Python edge
        # overlay: the engine already draws the ghost's edges.
        if annotate or highlight is not None or depth or component_colors:
            render_dir = view_dir if view_dir is not None else _vnorm((1.0, 1.0, 0.8))
            png, ann_info = _annotate_render(
                png, d, render_dir, highlight=highlight, frame=frame,
                edges=bool(annotate) and not (cut or {}).get("ghost"), callouts=bool(annotate),
                scale=bool(annotate), depth=depth, component_colors=component_colors,
                tint=bool(annotate) and not (depth or component_colors),
                title=_view_title(d, render_dir, sec, part_bb) if annotate else None,
                part_bbox=part_bb, out_png=render_output_path(_render_stem(d, view_name), ".png"))

        extra = auto_note + (_section_caption(d, sec, sec_desc, view_dir)
                             if sec is not None else "")
        if component_colors:
            _require_component_colors(ann_info)
        if depth:
            extra += _depth_caption(ann_info)
        caption = "" if sec is not None else None
        if not annotate and ann_info is None and sec is None and not _render_selection(d):
            # A clean image labels no faces. Normals alone include occluded surfaces
            # and querying every face costs far more than the preview on large models.
            from .gsl_tools import _bbox_str

            size = (part_bb or _render_bbox(d)).get("size")
            caption = f"{view_name} view. Bounds {_bbox_str(size)}."
        result = _captioned_render(png, d, [view_name], annotations=ann_info,
                                   extra=extra.strip(), caption=caption)
        return _with_save_note(result, _render_save_note(png, save_to))



    @mcp.tool()
    def contact_sheet(doc_id: Optional[str] = None,
                      views: Optional[list] = None,
                      highlight: Optional[Union[str, dict, list]] = None,
                      annotate: bool = True,
                      background: Optional[Union[list, str]] = None,
                      save_path: Optional[str] = None,
                      section: Optional[Union[str, dict]] = None) -> list:
        """Render SEVERAL labelled views tiled into ONE image — the fastest multi-angle self-check.

        Assembly overviews omit components saved as hidden. A highlight uses the full assembly.
        Default (no `views`): the planner's 4 most useful complementary views of the whole part
        — the same measured, SID-tagged 2x2 grid render_part(view="grid") returns, with its
        per-tile caption, union coverage and the faces no tile sees (by sid).

        views: a list of view specs instead, each either a named view ("front"/"back"/"top"/
        "bottom"/"left"/"right"/"iso") or a custom-camera dict ({"azimuth","elevation"} or
        {"dir":[x,y,z]} — see render_part). Each such tile is headed with its view name and
        (with annotate=True) carries the B-rep EDGE outline with hidden lines removed, feature
        CALLOUTS and a SCALE BAR.

        An unknown view name is an error that lists the valid ones — it never renders some
        other camera under that label. If some tiles fail to render the caption says "N of M
        views failed" with each reason; if every tile fails the call errors with the reasons.

        section: cut EVERY tile on one plane (hatched cut face; a single part also shows the
        removed half as a pale outline) — "top"/"front"/"right" (also XY/XZ/YZ) or
        {"plane": name, "offset": mm} or
        {"origin": [x, y, z], "normal": [nx, ny, nz]}, optional "flip": true. The half on the
        +normal side is removed; a datum plane passes through the WORLD ORIGIN unless offset
        moves it (as in inspect_section). Without `views` the 4 tiles are cameras looking at
        the cut face from four sides. The caption names the plane and gives the section area
        on that same plane. A bad plane is an error.

        highlight: same target vocabulary as render_part — a feature NAME ("Boss"), a feature id
        ("f2"), a sid ("F58db6d"), a geometry-query dict, or a list of those. The target is
        painted in a reserved emphasis colour and labelled IN EVERY TILE, which is the fastest
        way to see which views actually show it.

        annotate=False with explicit `views` falls back to the engine's own tiled sheet with no
        overlay; without `views` it gives the planner grid with no edges, tags or scale bar.

        background (optional): [r, g, b] 0-255 or "#rrggbb" — the clear colour every tile is
        rendered onto (see render_part). The inter-tile gutters are already dark.

        save_path (optional): ALSO write the finished SHEET to this .png path —
        the tiled multi-view image with its per-tile labels and overlays, byte-identical to
        the image returned inline (one flat RGB PNG, not one file per tile). Same rules as
        render_part (absolute, or project-root relative; inside the project/workspace dir
        when one is configured), and the caption gains
        `saved: <absolute path> (<bytes> B, sha256 <first 12>)`.

        Returns [image, caption]: the tiled PNG followed by a SELF-SUFFICIENT text caption —
        what each tile shows, part name and bbox, what is highlighted and in what colour, and
        what no tile could see.
        """
        try:
            save_to = _render_save_target(save_path)
        except RenderSaveRefused as e:
            return [_err(e)]
        highlight = _normalize_target(highlight)
        sec, sec_desc = _parse_section(section, tool="contact_sheet")
        bg = render_background(background)
        d = _doc(doc_id)
        with _assembly_display(d, highlight=highlight):
            return _sheet(d, views, highlight, annotate, bg, save_to, sec, sec_desc)

    def _sheet(d, views, highlight, annotate, bg, save_to, sec, sec_desc):
        if not views:
            plan = _sp.plan_shots(d, k=4,
                                  pinned=_section_pins(sec) if sec is not None else None)
            png, caption = _shot_grid(d, plan, stem=_render_stem(d, "contact-sheet"),
                                      highlight=highlight, emphasis_mode=None,
                                      annotate=bool(annotate), background=bg)
            if sec is not None:
                caption += _section_caption(d, sec, sec_desc)
            return _with_save_note([Image(path=png), caption], _render_save_note(png, save_to))
        view_list = _normalize_view_list(views)
        _check_views("contact_sheet", view_list)
        # The engine's own sheet has no per-tile image to cut, paint or annotate: it is only
        # used when there is nothing to overlay and no section to apply.
        if not annotate and highlight is None and sec is None and not _render_selection(d):
            png = render_output_path(_render_stem(d, "contact-sheet"), ".png")
            params = {"doc_id": d, "out_path": png, "views": view_list, "annotate": False}
            if bg is not None:
                params["background"] = bg
            r = cb.call("doc_render_contact_sheet", params)
            if not r.get("ok") or not os.path.exists(png):
                raise ValueError(
                    f"Contact sheet failed: {render_failure_reason(d, r)}")
            return _with_save_note(_captioned_render(png, d, view_list),
                                   _render_save_note(png, save_to))

        tiles, labels, infos, failures = _annotated_view_tiles(
            d, view_list, highlight=highlight, annotate=annotate, background=bg,
            tool="contact_sheet", section=sec)
        if not tiles:
            raise _all_failed("contact_sheet", failures, len(view_list))
        out = render_output_path(_render_stem(d, "contact-sheet"), ".png")
        _tile_pngs_grid(tiles, out, labels=labels,
                        cols=max(1, int(math.ceil(math.sqrt(len(tiles))))))
        extra = (f"Contact sheet, {len(tiles)} tiles: " + ", ".join(labels) + "."
                 + _failed_note(failures, len(view_list)))
        if sec is not None:
            extra += _section_caption(d, sec, sec_desc)
        return _with_save_note(
            _captioned_render(out, d, labels,
                              annotations=_merge_annotation_infos(infos), extra=extra),
            _render_save_note(out, save_to))



    @mcp.tool()
    def render_views(doc_id: Optional[str] = None,
                     views: Optional[list] = None,
                     target: Optional[Union[str, dict, list]] = None,
                     highlight: Optional[Union[str, dict, list]] = None,
                     annotate: bool = True,
                     background: Optional[Union[list, str]] = None,
                     save_path: Optional[str] = None,
                     exploded: bool = False) -> list:
        """Multi-view sheet — by default the planner's 7 most useful complementary views.

        Assembly overviews omit hidden components. Component targets reveal the named
        components. General queries and highlights inspect the full assembly.
        Default (no `views`): the shot planner measures ~200 candidate cameras in the engine
        and picks the 7-view SET that together shows the most of the part (or of `target`) —
        the angular coverage for manufacturing feature recognition (holes, bosses, undercuts
        on back/bottom faces), without the flat, redundant tiles of a fixed ortho set. Tiles
        are 512x384 perspective shots lettered A-G, SID-tagged, with a caption per tile (camera
        direction, section or not, target visible %, best-seen faces), union coverage, the
        faces no tile sees (by sid), the tag legend and the ranking model.
        views=[...]: exactly those views instead (named views and/or custom
        {"azimuth","elevation"} / {"dir":[x,y,z]} specs — same vocabulary as render_part), e.g.
        ["front","back","left","right","top","bottom","iso"] for the 6-ortho+iso drawing set.
        An unknown view name is an error that lists the valid ones; tiles that fail to render
        are reported in the caption ("N of M views failed"), and the call errors if all fail.

        target (optional): frame every tile on a feature id "f2", sid, geometry query,
        or world point [x,y,z] / {"point":[x,y,z],"radius":mm}, as in render_part.
        Geometry is emphasized; a point only sets the framing, it selects no face.

        highlight (optional): same target vocabulary as render_part — a feature NAME ("Boss"),
        a feature id ("f2"), a sid ("F58db6d"), a query dict, or a list of those. Painted in a
        reserved emphasis colour and labelled in EVERY tile, so you can see at a glance which
        views actually show it. Unlike `target` it does not change the framing.

        annotate (default True): B-rep edge outline (hidden lines removed), SID tags or
        feature callouts, and a scale bar on every tile. annotate=False with explicit `views`
        gives the engine's plain tiled sheet.

        Heavier than render_part(view="grid"): use it when four views leave a face unseen.

        background (optional): [r, g, b] 0-255 or "#rrggbb" — the clear colour every tile is
        rendered onto (see render_part).

        save_path (optional): ALSO write the finished GRID to this .png path —
        byte-identical to the image returned inline (one flat RGB PNG, not one file per
        view). Same rules as render_part (absolute, or project-root relative; inside the
        project/workspace dir when one is configured), and the caption gains `saved: <absolute path> (<bytes> B, sha256 <first 12>)`.

        exploded=True (assemblies): every tile shows the exploded view, as in render_part.

        Returns [image, caption]. The caption is self-sufficient: what each tile shows, what
        is highlighted and in what colour, and what no view could see plus the tool for it.
        """
        if exploded:
            d = _doc(doc_id)
            with _exploded_view(d, "render_views"):
                return render_views(doc_id=d, views=views, target=target, highlight=highlight,
                                    annotate=annotate, background=background,
                                    save_path=save_path)
        try:
            save_to = _render_save_target(save_path)
        except RenderSaveRefused as e:
            return [_err(e)]
        target, highlight = map(_normalize_target, (target, highlight))
        bg = render_background(background)
        d = _doc(doc_id)
        with _assembly_display(d, target, highlight):
            return _views(d, views, target, highlight, annotate, bg, save_to)

    def _views(d, views, target, highlight, annotate, bg, save_to):
        if not views:
            plan_target = None
            label = "views"
            if target is not None:
                part_bb = cb.call("doc_bbox", {"doc_id": d}) or {}
                if not part_bb.get("size"):
                    raise ValueError("render_views: " + render_failure_reason(
                        d, {"reason": "no bodies to render"}))
                resolved, target_bb, _point = _render_target(d, target, part_bb)
                label = str(resolved.get("label") or "target")
                plan_target = {"matches": resolved["matches"], "label": label,
                               "bbox": target_bb, "kind": resolved.get("kind")}
            plan = _sp.plan_shots(d, target=plan_target, k=7)
            png, caption = _shot_grid(
                d, plan, stem=_render_stem(d, f"{label}-views" if plan_target else "views"),
                highlight=highlight, emphasis_mode="emphasis" if plan_target else None,
                annotate=bool(annotate), background=bg)
            return _with_save_note([Image(path=png), f"render_views grid. {caption}"],
                                   _render_save_note(png, save_to))

        view_list = _normalize_view_list(views)
        if target is None:
            # Native engine sheet only when there is nothing to overlay (it tiles internally,
            # so there is no per-tile image to draw edges or a highlight onto).
            if not annotate and highlight is None and not _render_selection(d):
                _check_views("render_views", view_list)
                png = render_output_path(_render_stem(d, "views"), ".png")
                params = {"doc_id": d, "out_path": png, "views": view_list, "annotate": False}
                if bg is not None:
                    params["background"] = bg
                r = cb.call("doc_render_contact_sheet", params)
                if not r.get("ok") or not os.path.exists(png):
                    raise ValueError(
                        f"render_views failed: {render_failure_reason(d, r)}")
                names = r.get("views") or [
                    (v if isinstance(v, str) else "custom") for v in view_list
                ]
                return _with_save_note(
                    _captioned_render(png, d, list(names),
                                      extra=f"render_views grid ({len(names)} tiles: "
                                            + ", ".join(str(n) for n in names) + ")."),
                    _render_save_note(png, save_to))
            tiles, labels, infos, failures = _annotated_view_tiles(
                d, view_list, highlight=highlight, annotate=annotate, background=bg,
                tool="render_views")
            if not tiles:
                raise _all_failed("render_views", failures, len(view_list))
            out = render_output_path(_render_stem(d, "views"), ".png")
            _tile_pngs_grid(tiles, out, labels=labels, cols=3)
            return _with_save_note(
                _captioned_render(out, d, labels,
                                  annotations=_merge_annotation_infos(infos),
                                  extra=f"render_views grid ({len(tiles)} tiles: "
                                        + ", ".join(labels) + ")."
                                        + _failed_note(failures, len(view_list))),
                _render_save_note(out, save_to))

        # Target-framed explicit views: the ENGINE frames each tile on the target AABB (a real
        # close-up per view), and every tile carries the exact-mask emphasis so you can tell at
        # a glance which of the requested cameras actually sees the feature.
        part_bb = cb.call("doc_bbox", {"doc_id": d})
        if not part_bb or not part_bb.get("size"):
            raise ValueError("no part bounding box — build geometry first")
        resolved, target_bb, point = _render_target(d, target, part_bb)
        matches = resolved["matches"]

        tile_paths, labels, infos, failures = _annotated_view_tiles(
            d, view_list, highlight=highlight, annotate=annotate,
            part_bb=part_bb, target_bb=target_bb, matches=matches,
            emphasis_mode="emphasis",
            sections=_sp.sections_for_views(
                d, matches, target_bb, _check_views("render_views", view_list, matches), part_bb),
            background=bg, tool="render_views")
        if not tile_paths:
            raise _all_failed("render_views", failures, len(view_list))
        out = render_output_path(
            _render_stem(d, f"{resolved.get('label') or 'target'}-views"), ".png")
        # 3-column grid reads better for 6–7 views than the 2-col look_around default.
        _tile_pngs_grid(tile_paths, out, labels=labels, cols=3)
        seen = [labels[i] for i, inf in enumerate(infos)
                if ((inf or {}).get("emphasis") or {}).get("target_px")]
        first_dir = _camera_dir_for_target(matches, view_list[0])
        caption = (
            f"render_views of {resolved.get('label')!r}: {len(tile_paths)} labelled tiles "
            f"({', '.join(labels)}), each FRAMED on the target by the engine. "
            + ("The point only sets the framing; no face is selected. "
               if point is not None else
               f"Views that actually show the target: "
               f"{', '.join(seen) if seen else 'none — try inspect_section'}. ")
            + _inspect_caption(d, resolved, target_bb, first_dir,
                               method="focus", n_matches=len(matches))
        )
        ann = _merge_annotation_infos(infos)
        if ann:
            caption += " " + _render_annotation_caption("target-framed grid", ann)
        caption += _failed_note(failures, len(view_list))
        return _with_save_note([Image(path=out), caption],
                               _render_save_note(out, save_to))


    @mcp.tool()
    def render_study_setup(fixtures: list,
                           load: Optional[Union[list, dict, str]] = None,
                           view: Optional[Union[str, dict]] = None,
                           doc_id: Optional[str] = None,
                           save_path: Optional[str] = None,
                           body_loads: Optional[dict] = None) -> list:
        """The FIXTURE/LOAD figure for an FEA evidence document — what is held, what pushes.

        Renders the whole part with the study's boundary conditions painted on the actual
        faces the solver would use: every FIXTURE face in ONE reserved colour (magenta),
        every LOAD face in another (violet), the rest of the part desaturated so the two
        groups read at a glance, plus ONE ARROW PER LOAD ENTRY — tip on that entry's face
        centroid, aimed along that entry's own force vector, length scaled to its magnitude
        against the largest entry — and the resultant burned into a band at the bottom of
        the frame. This is the figure a report needs beside a stress plot: it shows the
        reader which faces the numbers assumed were bolted down and WHAT was pushed on them,
        so an axial and a radial case on the same faces are different pictures. Pressure on a
        CURVED face is drawn as short arrows spread over it: in a bore they start inside the
        hole and end on the wall, pointing outward (+p pushes into the wall all round), and the
        caption says when the net force is about zero because it balances.

        fixtures / load: EXACTLY the run_fea_static dialect, resolved by the same code —
          fixtures = list of face queries held fully fixed, e.g. ["bottom"] or
            [{"of":"face","side":"bottom","pick":"largest"}] or a face SID ("F58db6d"), or
            {"face": q, "dofs": [0]} for a roller/symmetry face, or with "stiffness_n_mm" one that gives way;
          load = the mechanical load(s): [{"face":"top","force":[0,0,-500]}] (newtons, world
            XYZ), the polar form [{"face":"top","magnitude":500,"direction":[0,0,-1]}], or
            [{"face":"top","pressure":0.5}] (MPa, inward along the face normal). A single
            dict is accepted as a one-item list.
          Because the resolution, the key normalization and the setup gates are the SAME
          ones run_fea_static runs, a setup this tool draws is a setup that solves: an
          unresolvable query, a zero load, or a load applied entirely on a fixed face is
          refused here with the solver's own message. Draw the figure first, then run the
          study with the identical arguments.

        body_loads (optional): weight, acceleration, rotation and attached masses as in
          run_fea_static, with or without load. Weight or acceleration is an arrow at the centre
          of mass, rotation a white arrow along its axis (right-hand rule), and the faces an
          attached mass sits on are violet with its pull drawn where it acts.

        view (optional): a named view ("front"/"top"/"iso"/...) or a custom camera dict
          ({"azimuth","elevation"} or {"dir":[x,y,z]}) — same vocabulary as render_part.
          Omit it and the shot planner picks the whole-part camera that shows the most of the
          fixture + load faces legibly (measured in the engine, BC faces weighted).

        save_path (optional): ALSO write this figure to your own .png path. The
          file contains exactly the bytes returned inline — one flat RGB PNG of the shaded
          part with the fixture/load paint, glow outlines, per-face labels, the load arrows,
          the burned-in resultant band, the B-rep edge outline, feature callouts and scale
          bar already burned in (no layers, no alpha, no metadata), ready to embed in a
          report. Same rules as render_part (absolute, or project-root relative; inside the
          project/workspace dir when one is configured).

        Returns [image, caption]. The caption carries the legend in words —
        `FIXTURE (magenta): <sids + areas>` and `LOAD (violet): <resultant N, direction,
        sids + areas>` — plus SETUP WARNINGS that follow from the numbers (most of the part
        held, a pin force spread all round its hole) and which faces this camera can see, so a
        non-vision reader (and the document itself) can quote the setup without the picture.
        """
        try:
            save_to = _render_save_target(save_path)
        except RenderSaveRefused as e:
            return [_err(e)]
        d = _doc(doc_id)
        notes: list = []
        fix_queries = _norm_bc_list(
            require_list(fixtures, "fixtures",
                         'a list of face queries held fixed, e.g. ["bottom"]'),
            "fixtures", unwrap_query=True, notes=notes)
        held = [_fixture_parts(q)[1] for q in fix_queries]
        fix_queries = [_fixture_parts(q)[0] for q in fix_queries]
        load_entries = [] if load is None and body_loads else _norm_bc_list(
            require_list(load, "load",
                         'a list of {face query + force or pressure}, e.g. '
                         '[{"face":"top","force":[0,0,-500]}]'),
            "load", notes=notes)
        if not fix_queries:
            raise ValueError(
                "render_study_setup needs at least one fixture face query — a study figure "
                "with nothing held shows a part in free flight. Pass the mounted face, e.g. "
                'fixtures=["bottom"].')
        if not load_entries and not body_loads:
            raise ValueError(
                "render_study_setup needs the load — pass load=[{\"face\":\"top\","
                "\"force\":[0,0,-500]}] (newtons) or [{\"face\":\"top\",\"pressure\":0.5}] "
                "(MPa), or its own weight as body_loads={\"gravity_g\":[0,0,-1]}. "
                + _BC_SHAPE_HELP)
        # The solver's own resolution + gates. _sim_face_points is the fixture loop of
        # _build_static_study verbatim; _build_load_specs is the load side (it rejects a
        # zero load); _reject_fully_constrained_loads rejects a load that sits entirely on a
        # fixed face. A refusal is re-raised as the argument error it is.
        try:
            fixture_sets = [_sim_face_points(d, q) for q in fix_queries]
            for sets, how in zip(fixture_sets, held):
                for one in sets:
                    one.update(how)
            load_specs = _build_load_specs(d, load_entries, "study setup") if load_entries else []
            # The figure shows no weight in newtons, so it needs no material: the run checks the density.
            pulls, _ = _build_body_loads(d, body_loads, {"density_g_cm3": 1.0})
            masses = pulls.get("masses", [])
            _reject_fully_constrained_loads([s for sets in fixture_sets for s in sets],
                                            load_specs + masses, "study setup")
            for q, sets in zip(fix_queries, fixture_sets):
                for one in sets:
                    one["selector"] = _selector_text(q)
            check = _setup.setup_check(d, [s for sets in fixture_sets for s in sets], load_specs)
        except _StudyRefusal as refusal:
            raise ValueError(refusal.payload.get("error", str(refusal))) from None
        fix_groups = [_bc_group(d, q, sets, "fixture")
                      for q, sets in zip(fix_queries, fixture_sets)]
        load_groups = [_bc_group(d, e["face"], [spec["faces"]], "load")
                       for e, spec in zip(load_entries, load_specs)]
        mass_groups = [_bc_group(d, e.get("face", e.get("faces")), [spec["faces"]], "mass")
                       for e, spec in zip((body_loads or {}).get("masses") or [], masses)]
        resultant, terms, entries = _load_resultant(d, load_specs, load_groups)
        loaded_groups = load_groups + mass_groups

        fix_matches = [m for g in fix_groups for m in g["matches"]]
        load_matches = [m for g in loaded_groups for m in g["matches"]]
        both = ({s for g in fix_groups for s in g["sids"]}
                & {s for g in loaded_groups for s in g["sids"]})
        if both:
            raise ValueError(
                f"face(s) {', '.join(sorted(both))} are in BOTH the fixture and the load "
                "set, so one colour would paint over the other and the figure would lie "
                "about the setup. A fully fixed face cannot also carry a load — fix the "
                "study, then draw it.")
        all_matches = fix_matches + load_matches
        # One palette entry per match, in the SAME order _annotate_render walks them, so a
        # group's faces all land on that group's reserved colour.
        palette = {
            "mode": "study_setup",
            "entries": [{"key": str(m.get("sid") or f"fixture{i}"), "sid": m.get("sid"),
                         "rgb": list(_FIXTURE_RGB), "role": "fixture"}
                        for i, m in enumerate(fix_matches)]
                       + [{"key": str(m.get("sid") or f"load{i}"), "sid": m.get("sid"),
                           "rgb": list(_LOAD_RGB), "role": "load"}
                          for i, m in enumerate(load_matches)],
            "legend": (f"FIXTURE={_FIXTURE_COLOUR} "
                       f"#{_FIXTURE_RGB[0]:02X}{_FIXTURE_RGB[1]:02X}{_FIXTURE_RGB[2]:02X}, "
                       f"LOAD={_LOAD_COLOUR} "
                       f"#{_LOAD_RGB[0]:02X}{_LOAD_RGB[1]:02X}{_LOAD_RGB[2]:02X}"),
            "context_desat": _CONTEXT_DESAT,
            "glow_rgb": list(_EMPHASIS_GLOW),
        }

        if view is None:
            face_sid = _doc_topo_maps(d)["face_sid"]
            bc = sorted({face_sid[s] - 1 for g in fix_groups + loaded_groups
                         for s in g["sids"] if s in face_sid})
            pick = _sp.plan_shots(d, roles={"bc": bc}, k=1)["views"][0]
            view_dir = tuple(pick["dir"])
            view_name = f"study-{pick.get('label') or 'auto'}"
        else:
            view_dir = _camera_dir_for_target(all_matches, view)
            view_name = view if isinstance(view, str) else "custom"
        # Whole part, NOT framed on the BCs: a setup figure has to show what is being held
        # and pushed IN the part, otherwise the reader cannot tell which end is which.
        stem = _render_stem(d, "study-setup")
        png = render_output_path(stem, ".png")
        png, frame, _r = _render_view_png(d, view_dir, png,
                                          annotate=False)

        # The load VECTOR, not just the loaded faces. One arrow per entry, tip on that
        # entry's own face centroid, aimed along its own force and scaled to its magnitude
        # against the largest entry — so an axial 136 N and a radial 980 N on the SAME face
        # pair are different pictures, and a couple that sums to zero still draws its four
        # tractions. The resultant is burned into the frame as well: a PNG lifted out of the
        # tool response into a report carries its own numbers.
        mag = math.sqrt(sum(c * c for c in resultant))
        direction = (f"[{resultant[0] / mag:.3f}, {resultant[1] / mag:.3f}, "
                     f"{resultant[2] / mag:.3f}]" if mag > 1e-12
                     else "none (the load entries cancel to a zero resultant)")
        gravity = pulls.get("gravity_g") or [0.0, 0.0, 0.0]
        weights = [{"at": spec.get("at") or _entry_anchor(g), "vec": gravity,
                    "mag": 9.80665e-3 * spec["mass_g"] * math.sqrt(sum(c * c for c in gravity))}
                   for spec, g in zip(masses, mass_groups)]
        mag_max = max([e["mag"] for e in entries + weights] or [0.0])
        arrows = []
        for k, e in enumerate(entries):
            spread = [a for m in e["curved"]
                      for a in _setup.pressure_arrows(d, m, e["pressure"], view_dir)]
            if spread:
                # A pressure on a curved face has no one direction: show it over the face, in
                # white because the face under the arrows is painted in the load colour.
                arrows += [{**a, "mag": abs(e["pressure"]), "rgb": [255, 255, 255], "entry": k,
                            "label": f"{e['pressure']:.4g} MPa" if i == 0 else None}
                           for i, a in enumerate(spread)]
            elif e["anchor"] and e["mag"] > 1e-12:
                arrows.append({"at": e["anchor"], "vec": e["vector"], "mag": e["mag"],
                               "rel": (e["mag"] / mag_max) if mag_max > 1e-12 else 1.0,
                               "rgb": list(_LOAD_RGB), "label": f"{e['mag']:.4g} N",
                               "entry": k})
        arrows += [{**w, "rel": w["mag"] / mag_max, "rgb": list(_LOAD_RGB),
                    "label": f"{w['mag']:.4g} N", "entry": None}
                   for w in weights if w["mag"] > 0.0 and w["at"]]
        body_text = _body_loads_text(pulls)
        if body_text:
            centre = cb.call("eval_mass", {"doc_id": d, "density_g_cm3": 1.0})["com"]
            if any(gravity):
                arrows.append({"at": centre, "vec": gravity, "mag": None, "rel": 1.0,
                               "rgb": list(_LOAD_RGB), "entry": None,
                               "label": f"{math.sqrt(sum(c * c for c in gravity)):.4g} g"})
            if "rotation" in pulls:
                turn = pulls["rotation"]
                axis = _vnorm(turn["axis"])
                along = sum((centre[i] - turn["at"][i]) * axis[i] for i in range(3))
                arrows.append({"at": [turn["at"][i] + along * axis[i] for i in range(3)], "vec": axis,
                               "mag": None, "rel": 1.0, "rgb": [255, 255, 255], "entry": None,
                               "label": f"{turn['rpm']:.4g} rpm"})
        per_entry = "; ".join(
            f"{', '.join(e['sids']) or 'face'} {e['mag']:.4g} N "
            f"[{e['vector'][0]:.4g}, {e['vector'][1]:.4g}, {e['vector'][2]:.4g}]"
            + (f" from {e['pressure']:.4g} MPa" if e["curved"] else "")
            for e in entries[:3])
        banner = [f"LOAD resultant {mag:.4g} N   direction {direction}",
                  f"{len(entries)} entry(ies): {per_entry}"
                  + (f"; +{len(entries) - 3} more" if len(entries) > 3 else "")] if entries else []
        if body_text:
            banner.append("ON THE WHOLE PART: " + body_text)

        png, ann_info = _annotate_render(
            png, d, view_dir, edges=True, callouts=True, scale=True, frame=frame,
            emphasis={"matches": all_matches, "mode": "study_setup",
                      "label": "FIXTURE+LOAD", "palette": palette},
            arrows=arrows, banner=banner,
            out_png=render_output_path(stem, ".png"))

        emp = (ann_info or {}).get("emphasis") or {}
        visible = set(emp.get("visible_sids") or [])
        fix_nodes = sum(g["n_points"] for g in fix_groups)
        load_nodes = sum(g["n_points"] for g in load_groups)
        shown = ann_info.get("arrows") or []
        own = [entries[a["entry"]] for a in shown if a["entry"] is not None]
        on_face = sum(1 for e in own if e["curved"])
        shown_single = len(own) - on_face
        legend = (
            f"Study setup figure. FIXTURE ({_FIXTURE_COLOUR}): {_sids_areas_text(fix_groups)}"
            f" — {_held_text(fix_groups, held)}, {fix_nodes} solver sample node(s) across "
            f"{len(fix_matches)} face(s). "
        )
        if entries:
            legend += (
                f"LOAD ({_LOAD_COLOUR}): resultant {mag:.4g} N, direction {direction}, "
                f"vector [{resultant[0]:.4g}, {resultant[1]:.4g}, {resultant[2]:.4g}] N "
                f"({'; '.join(terms)}); {_sids_areas_text(load_groups)}"
                f" — {load_nodes} solver sample node(s) across {sum(len(g['matches']) for g in load_groups)} face(s). "
        )
        if body_text:
            legend += (
                f"ON THE WHOLE PART: {body_text}. Weight or acceleration is the {_LOAD_COLOUR} arrow at "
                "the centre of mass, rotation the white arrow along its axis (right-hand rule). ")
        if mass_groups:
            legend += f"Attached masses sit on ({_LOAD_COLOUR}): {_sids_areas_text(mass_groups)}. "
        if entries and (shown_single or not on_face):
            legend += (
                f"{shown_single} of {len(entries)} load entry(ies) are "
                f"drawn as a {_LOAD_COLOUR} arrow whose tip sits on that entry's face centroid, "
                f"aimed along that entry's own force vector and scaled to its magnitude (a "
                f"vector pointing at the camera becomes a ringed dot/cross). ")
        if on_face:
            legend += (
                f"Pressure on a curved face is drawn as {on_face} short white arrow(s) "
                "spread over it, each along the push at that point: positive pressure runs from "
                "the open side onto the wall, negative pressure away from it. ")
        legend += ("The resultant is" if entries else "This is") + " burned into the bottom band."
        if not emp.get("target_px"):
            # Name the REAL cause. "no tessellation" was printed for every empty mask,
            # including the ordinary case of a camera that simply faces none of the BC
            # faces — which reads as an engine failure and sends the caller nowhere.
            why = emp.get("note") or (ann_info or {}).get("note")
            if not why and emp.get("hidden_sids"):
                why = ("this camera faces none of them: "
                       + ", ".join(emp["hidden_sids"]) + " — re-call with view= a direction "
                       "that sees them")
            legend += (" WARNING: the colour overlay could NOT be painted ("
                       + str(why or "no tessellation")
                       + ") — the load arrows and the resultant band are still drawn, but "
                         "read the sids above rather than the painted pixels.")
        else:
            hidden = [s for g in (fix_groups + loaded_groups) for s in g["sids"]
                      if s not in visible]
            legend += (f" Visible from this camera: {', '.join(sorted(visible)) or 'none'}."
                       + (f" NOT visible from here: {', '.join(hidden)} — re-call with"
                          f" view= another direction for a figure that shows them."
                          if hidden else ""))
        if check["warnings"]:
            legend += " SETUP WARNINGS: " + " ".join(
                f"({i}) {w}" for i, w in enumerate(check["warnings"], 1))
        if notes:
            legend += " Input normalization: " + " ".join(str(n) for n in notes)
        return _with_save_note(
            _captioned_render(png, d, [view_name], annotations=ann_info, extra=legend),
            _render_save_note(png, save_to))



    @mcp.tool()
    def inspect_part(target: Union[str, dict, list],
                     doc_id: Optional[str] = None,
                     view: Optional[Union[str, dict]] = "auto",
                     zoom_factor: float = 1.0,
                     margin: Optional[float] = None,
                     annotate: bool = True,
                     emphasize: bool = True,
                     emphasis_mode: str = "emphasis",
                     cutaway: Optional[bool] = None,
                     section: Optional[Union[str, dict]] = None) -> list:
        """CLOSE-UP of one face/edge/feature/point with framing controls — render_part(target=,
        view="auto") plus zoom_factor (>1 tighter), margin (context padding per side, default
        0.22), cutaway (None = auto: the planner's best single view, which is a SECTION through
        the target when no exterior camera shows it well, or a view you name, opened by a
        section only when the target is hidden from it; True always opens the part, False
        never does) and emphasize=False (no paint). Same target and view
        vocabulary as render_part, including "distance", "fov" and "projection" in a view dict;
        perspective by default. An unknown view name is an error that lists the valid ones.

        section: cut on ONE plane you name instead of the planner's choice — "top"/"front"/
        "right" (also XY/XZ/YZ), {"plane": name, "offset": mm} or {"origin": [x, y, z],
        "normal": [nx, ny, nz]}, each with an optional "flip": true. The half on the +normal
        side is removed and the cut face is hatched. A datum plane
        passes through the WORLD ORIGIN unless offset moves it (as in inspect_section), so for
        a feature away from the origin give origin+normal through it. view="auto" then looks
        at the cut face; a view you name is used as given. Not combinable with cutaway. A bad
        plane is an error.

        Returns [image, caption] with what is framed, key dims, how much of the target the
        camera saw, the camera, and — for any section — the plane that was cut with its area
        computed on that same plane.
        """
        target = _normalize_target(target)
        sec, sec_desc = _parse_section(section, tool="inspect_part")
        if sec is not None and cutaway is not None:
            raise ValueError(
                "inspect_part: section= and cutaway= are two ways of opening the part — pass "
                "only one. section= cuts on the plane you name; cutaway= picks the "
                "plane that best shows the target.")
        d = _doc(doc_id)
        try:
            part_bb = cb.call("doc_bbox", {"doc_id": d})
        except Exception as e:  # noqa: BLE001
            raise ValueError(f"doc_bbox failed: {e}") from e
        if not part_bb or not part_bb.get("size"):
            raise ValueError("no part bounding box — build geometry first")
        resolved, target_bb, point = _resolve_camera_target(d, target, part_bb)
        matches = resolved["matches"]
        view_spec, cam_opts = _split_view(view)

        section, xray = sec, False
        auto_view = view_spec is None or (
            isinstance(view_spec, str) and view_spec.lower() == "auto")
        if auto_view and sec is not None:
            view_dir, view_label, defect = _section_view_dir(sec), "section", None
        elif auto_view:
            view_dir, view_label, defect, section, xray = _auto_view(
                d, resolved, matches, target_bb, part_bb, point)
            if cutaway is False:
                section, xray = None, False
        else:
            view_dir = _check_views("inspect_part", [view_spec], matches)[0]
            view_label = view_spec if isinstance(view_spec, str) else "custom"
            defect = None if sec is not None else _attachment_defect(d, resolved)
        if section is None and (cutaway or (cutaway is None and not auto_view)):
            section = _sp.sections_for_views(d, matches, target_bb, [view_dir], part_bb,
                                             force=bool(cutaway))[0]
            xray = xray and section is None

        label = str(resolved.get("label") or "target")
        at_point = _point_note(d, point) if point is not None else ("", "")
        png_out, info = _closeup(
            d, matches, target_bb, view_dir, label=label + at_point[0],
            stem=_render_stem(d, label),
            emphasis_mode=(emphasis_mode or "emphasis") if emphasize else None,
            margin=(None if margin is None and float(zoom_factor) == 1.0 else
                    float(_PERSP_MARGIN if margin is None else margin)
                    / max(float(zoom_factor), 0.25)),
            annotate=bool(annotate),
            projection=cam_opts["projection"] or "perspective", fov_deg=cam_opts["fov"],
            distance=cam_opts["distance"], scene_bbox=part_bb, point=point, defect=defect,
            section=section, xray=xray, **_closeup_size(view_dir, target_bb, point, None))

        caption = _inspect_caption(d, resolved, target_bb, view_dir,
                                   method="focus", n_matches=len(matches))
        caption = at_point[1] + caption
        cam = info.get("camera") or {}
        caption += f" Camera: {view_label}" + (
            ", perspective" if cam.get("distance") else ", orthographic") + "."
        if sec is not None:
            caption += _section_caption(d, sec, sec_desc, view_dir)
        elif section:
            caption += (("" if auto_view or cutaway else
                         " The target is hidden from this camera, so the part is opened:")
                        + " SECTION through the target: the cut face is hatched. Section "
                        f"numbers (same plane as the image): {_section_numbers(d, section)}.")
        caption += _visibility_note(info)
        palette = ((info.get("emphasis") or {}).get("palette")) if info else None
        if palette:
            caption += _palette_caption_block(palette)
        return [Image(path=png_out), caption]



    @mcp.tool()
    def look_around(target: Union[str, dict],
                    doc_id: Optional[str] = None,
                    n_views: int = 4,
                    zoom_factor: float = 1.0,
                    margin: float = _CLOSEUP_MARGIN,
                    annotate: bool = True,
                    emphasize: bool = True,
                    ranked: bool = True) -> list:
        """Multi-angle close-ups of ONE target, tiled — 'walk around' the feature.

        Resolves `target` like inspect_part, then renders N close-ups of it. Every tile is
        FRAMED on the target by the engine (real close-up pixels, not a magnified crop) and
        carries the exact-mask emphasis, so you can see at a glance which angles show the
        feature and which do not.

        ranked=True (default): the angles are the planner's best complementary SET of N
          cameras — measured in the engine (visible target area, legibility, edge contrast)
          and chosen greedily on marginal utility, so N tiles carry N different pieces of
          information; an internal target may get a SECTION tile (cut face hatched, removed
          half left out).
        ranked=False: a plain 360°/N orbit around the planner's best direction (a
          section in the tiles the target is hidden from) — use when you specifically want even
          angular coverage rather than the best views.

        n_views: how many angles, 1 to 8 (default 4). More than 8 is an error, not a clamp —
        past eight the tiles repeat angles; for broader coverage use inspect_feature or
        render_views(target=...). Tiles that fail to render are listed in the caption ("N of M
        close-ups failed"); the call errors if all fail.

        Use when render_part(view="grid") leaves the shape ambiguous; check numbers first.

        Returns [image, caption]. The caption ranks the angles by measured target visibility.
        """
        if (isinstance(n_views, bool) or not isinstance(n_views, int)
                or not 1 <= n_views <= _LOOK_AROUND_MAX_VIEWS):
            raise ValueError(
                f"look_around: n_views={n_views!r} is out of range — pass a whole number from 1 "
                f"to {_LOOK_AROUND_MAX_VIEWS} (default 4). Beyond {_LOOK_AROUND_MAX_VIEWS} the "
                f"tiles repeat angles; for broader coverage use inspect_feature(target) or "
                f"render_views(target=..., views=[...]).")
        target = _normalize_target(target)
        d = _doc(doc_id)
        resolved = _resolve_inspect_target(d, target)
        matches = resolved["matches"]
        part_bb = cb.call("doc_bbox", {"doc_id": d})
        target_bb = _resolved_bounds(d, resolved, part_bb)
        if not part_bb or not part_bb.get("size"):
            raise ValueError("no part bounding box — build geometry first")

        n = n_views
        label = str(resolved.get("label") or "target")
        plan_target = {"matches": matches, "label": label, "bbox": target_bb,
                       "kind": resolved.get("kind")}
        if ranked:
            picks = [{"dir": v["dir"], "label": _view_words(v["dir"]),
                      "section": v.get("section"), "xray": bool(v.get("xray"))}
                     for v in _sp.plan_shots(d, target=plan_target, k=n)["views"]]
        else:
            base = _sp.plan_shots(d, target=plan_target, k=1)["views"][0]["dir"]
            step = 360 // n
            orbit = _orbit_view_dirs(tuple(base), n=n)
            cuts = _sp.sections_for_views(d, matches, target_bb, orbit, part_bb)
            picks = [{"dir": vd, "label": f"orbit {i * step}deg", "section": cut}
                     for i, (vd, cut) in enumerate(zip(orbit, cuts))]

        tiles, labels, infos, dirs, failures = [], [], [], [], []
        for i, p in enumerate(picks):
            try:
                png, info = _closeup(
                    d, matches, target_bb, p["dir"], label=label,
                    stem=_render_stem(d, f"{label}-view{i + 1}"),
                    emphasis_mode="emphasis" if emphasize else None,
                    margin=float(margin) / max(float(zoom_factor), 0.25),
                    scene_bbox=part_bb, annotate=bool(annotate), section=p.get("section"),
                    xray=bool(p.get("xray")) and bool(emphasize))
            except ValueError as e:
                failures.append((str(p.get("label") or f"view {i + 1}"), str(e)))
                continue
            vis = ((info or {}).get("emphasis") or {}).get("coverage")
            tiles.append(png)
            labels.append(f"{p.get('label') or f'view {i + 1}'}"
                          + (", section" if p.get("section") else
                             ", x-ray" if p.get("xray") else "")
                          + ("" if vis else ", target hidden"))
            infos.append(info)
            dirs.append(p["dir"])
        if not tiles:
            raise _all_failed("look_around", failures, len(picks), "close-ups")
        out = render_output_path(_render_stem(d, f"{label}-look-around"), ".png")
        _tile_pngs_grid(tiles, out, labels=labels, cols=2 if len(tiles) > 1 else 1)
        best = max(range(len(infos)),
                   key=lambda i: ((infos[i] or {}).get("emphasis") or {}).get("coverage") or 0)
        caption = (
            f"Look-around of {label!r}: {len(tiles)} engine-framed close-ups"
            f"{' (planner set, ranked)' if ranked else ' (even orbit)'} — "
            + "; ".join(labels) + f". Best angle: {labels[best]}. "
            + _inspect_caption(d, resolved, target_bb, dirs[best],
                               method="focus", n_matches=len(matches))
        )
        caption += _failed_note(failures, len(picks), "close-ups")
        return [Image(path=out), caption]



    @mcp.tool()
    def inspect_feature(target: Union[str, dict],
                        doc_id: Optional[str] = None,
                        view: Optional[Union[str, dict]] = "auto",
                        emphasis_mode: str = "emphasis",
                        annotate: bool = True,
                        panels: int = 4) -> list:
        """One-call feature inspection: a multi-panel EMPHASIS sheet + describe excerpt + dims.

        This is the tool to reach for when you want to KNOW what a feature looks like. It
        resolves `target` (plain-word face/edge query or feature id "f2") and returns ONE image
        built from measured, complementary panels, so a single call answers "what is it, what
        does it look like from useful angles, and where is it on the part":

          1-3. HERO / ALT / ALT2 — the shot planner's best complementary SET of close-ups of
                         the target: the engine measures ~200 candidate cameras (exact visible
                         target area, legibility, edge contrast) and the set is chosen greedily
                         on marginal utility, so each panel shows something the others do not.
                         For an INTERNAL target (bore, pocket, counterbore) — or one no exterior
                         camera sees well — a panel may be a SECTION through the target: cut face
                         hatched, the removed half left out.
          4. CONTEXT   — the WHOLE part from the planner's best camera for seeing the target,
                         target highlighted and labelled, so the close-ups are placeable.

        In every close-up panel the target's exact visible faces are painted in the emphasis
        palette (shading preserved, so curvature still reads), everything else is desaturated,
        and the boundary is outlined. `emphasis_mode="per_face"` gives each face its own colour.
        `panels` trims the sheet (1 = hero only, 2 = hero+alt, 3 = +alt2, 4 = +context).
        `view` pins the HERO camera; the planner fills the other panels around it.
        A panel whose render fails is listed in the caption ("N of M panels failed" with the
        reason); the call errors only if every panel fails. For a SECTION panel the caption
        gives the section area computed on the very plane that panel shows. An unknown `view`
        name is an error that lists the valid ones.

        The caption already carries: key dims of the target (area/length/radius), a describe_part
        outline EXCERPT, the emphasis palette metadata, and — per panel — how much of the target
        that camera could actually see. A panel that shows nothing SAYS it shows nothing.

        Use it when render_part(view="grid") leaves a feature's shape ambiguous; check numbers first.

        Returns [image, caption].
        """
        target = _normalize_target(target)
        d = _doc(doc_id)
        resolved = _resolve_inspect_target(d, target)
        matches = resolved["matches"]
        part_bb = cb.call("doc_bbox", {"doc_id": d})
        target_bb = _resolved_bounds(d, resolved, part_bb)
        if not part_bb or not part_bb.get("size"):
            raise ValueError("no part bounding box — build geometry first")

        want = max(1, min(int(panels), 4))
        label = str(resolved.get("label") or "target")
        mode = emphasis_mode or "emphasis"

        hint = None if (view is None or (isinstance(view, str) and view.lower() == "auto")) else view
        pinned = ([{"dir": list(_check_views("inspect_feature", [hint], matches)[0]),
                    "label": hint if isinstance(hint, str) else "custom"}]
                  if hint is not None else None)
        plan = _sp.plan_shots(d, target={"matches": matches, "label": label, "bbox": target_bb,
                                         "kind": resolved.get("kind")},
                              k=min(want, 3), pinned=pinned, part_bbox=part_bb)
        panels_spec = list(zip(("HERO", "ALT", "ALT2"), plan["views"][:min(want, 3)]))

        tiles, labels, infos, failures, cuts = [], [], [], [], []
        for tag, pick in panels_spec:
            try:
                png, info = _closeup(
                    d, matches, target_bb, pick["dir"], label=label,
                    stem=_render_stem(d, f"{label}-{tag.lower()}"),
                    emphasis_mode=mode, scene_bbox=part_bb, annotate=bool(annotate),
                    section=pick.get("section"),
                    xray=bool(pick.get("xray")))
            except ValueError as e:
                failures.append((tag, str(e)))
                continue
            tiles.append(png)
            labels.append(f"{tag}  {_view_words(pick['dir'])}"
                          + (", section" if pick.get("section") else
                             ", x-ray" if pick.get("xray") else ""))
            infos.append(info)
            if pick.get("section"):
                cuts.append((tag, pick["section"]))

        # CONTEXT: the whole part from the camera that best shows the target within it.
        if want >= 4:
            try:
                ctx_view = _sp.plan_shots(d, roles={"target": plan["roles"]["target"],
                                                    "context": plan["roles"]["context"]},
                                          k=1)["views"][0]
                cam = dict(ctx_view["camera"], width=_CLOSEUP_TOKEN_W, height=_CLOSEUP_TOKEN_H)
                ctx = _tmp(".png")
                ctx, ctx_frame, _r = _render_view_png(
                    d, ctx_view["dir"], ctx, name="CONTEXT", annotate=False, camera=cam)
                ctx, ctx_info = _annotate_render(
                    ctx, d, tuple(ctx_view["dir"]), highlight=target, frame=ctx_frame,
                    edges=True, callouts=False, scale=True,
                    out_png=render_output_path(_render_stem(d, f"{label}-context"), ".png"))
                tiles.append(ctx)
                labels.append(f"CONTEXT  whole part, {label} highlighted")
                infos.append(ctx_info)
            except ValueError as e:
                failures.append(("CONTEXT", str(e)))

        total = len(panels_spec) + (1 if want >= 4 else 0)
        if not tiles:
            err = _all_failed("inspect_feature", failures, total, "panels")
            raise ValueError(f"{err} Call render_part(doc_id={d!r}) to check the part renders "
                             f"at all.")
        out = (tiles[0] if len(tiles) == 1 else
               _tile_pngs_grid(tiles,
                               render_output_path(_render_stem(d, f"{label}-inspect"), ".png"),
                               labels=labels, cols=2))

        caption = _inspect_caption(d, resolved, target_bb, panels_spec[0][1]["dir"],
                                   method="focus", n_matches=len(matches))
        caption += (f" Sheet: {len(tiles)} panel{'s' if len(tiles) != 1 else ''} — "
                    + "; ".join(labels) + f". Panels ranked by {_sp._ranking_label(plan['model'])}"
                    + (f" ({plan['model_note']})" if plan.get("model_note") else "") + ".")
        caption += _visibility_note(infos[0] if infos else None)
        caption += f" describe_part excerpt: {_describe_part_excerpt(d)}"
        caption += _failed_note(failures, total, "panels")
        if cuts:
            # The numbers of the planes the panels actually show — never a different plane.
            caption += (" Section numbers (same planes as the images): "
                        + "; ".join(f"{tag}: {_section_numbers(d, sec)}" for tag, sec in cuts)
                        + ".")
        palette = ((infos[0].get("emphasis") or {}).get("palette")) if infos and infos[0] else None
        caption += _palette_caption_block(palette)
        return [Image(path=out), caption]

"""Post-route PCB trace optimization (corner rounding, teardrops, impedance width).

Public entry point::

    optimize_traces(doc: dict, opts: dict | None = None) -> dict

Returns ``{"doc": <deep-copied board>, "report": {...}}``. Pure: never mutates the
input. Every geometry/width change is DRC-guarded and reverted on a new clearance
(or other error-severity) violation. Designed to be deterministic and idempotent —
a second call on the result reports zero changes.

Track dict shapes match :mod:`services.ecad.schema` and ``core/ecad/ops.cpp``::

    segment: {id, net, layer, width, kind:'segment', p1, p2}
    arc:     {id, net, layer, width, kind:'arc', p1, p2, center, a0, a1, radius?}
"""
from __future__ import annotations

import copy
import math
from typing import Any

import numpy as np

from services.ecad import drc
from services.ecad import schema, si_rules
from services.ecad.board_em import _Board, _points, net_impedance
from services.ecad.stackup import StackupInfeasible, solve_se_width

# --------------------------------------------------------------------------- constants

_EPS = 1e-9
_END_EPS = 1e-4  # endpoint match tolerance (mm)
_ANGLE_90_TOL_DEG = 15.0  # "about 90°" window for corner detection
_DEFAULT_CORNER_MULT = 3.0  # radius = mult * track width
_DEFAULT_TEARDROP_LEN_MULT = 1.5
_DEFAULT_TEARDROP_WIDTH_MULT = 1.6
_DEFAULT_Z0_TOL = 0.10  # ±10%
_MIN_LEG_FOR_FILLET = 1e-3


# --------------------------------------------------------------------------- helpers


def _pt(p: Any) -> tuple[float, float]:
    return (float(p[0]), float(p[1]))


def _dist(a: tuple[float, float], b: tuple[float, float]) -> float:
    return math.hypot(a[0] - b[0], a[1] - b[1])


def _near(a: tuple[float, float], b: tuple[float, float], eps: float = _END_EPS) -> bool:
    return _dist(a, b) <= eps


def _unit(dx: float, dy: float) -> tuple[float, float] | None:
    L = math.hypot(dx, dy)
    if L < _EPS:
        return None
    return (dx / L, dy / L)


def _ang_deg(dx: float, dy: float) -> float:
    """atan2 degrees in (-180, 180]."""
    return math.degrees(math.atan2(dy, dx))


def _norm_angle(a: float) -> float:
    """Normalize degrees to (-180, 180]."""
    a = (a + 180.0) % 360.0 - 180.0
    if a <= -180.0:
        a += 360.0
    return a


def _clearance_errors(board: dict) -> list[dict]:
    """Error-severity DRC hits (clearance + size rules). Unrouted airwires are warnings."""
    return [v for v in drc.run_drc(board, unrouted=False) if v.get("severity") == "error"]


def _box_array(boxes: list) -> np.ndarray:
    return np.array(boxes, dtype=float).reshape(-1, 4)


class _Guard:
    """Whether changing a few tracks adds an error. A track's errors involve only itself, the
    board edge and copper within the largest clearance, so only that part is checked.

    The bounds of all copper are kept in arrays, so a change is compared with the whole board at
    once. The guard has its own list of the tracks: a change that stays is told to ``keep``."""

    def __init__(self, board: dict) -> None:
        self.board = board
        self.reach = drc.max_clearance(board) + 1e-6
        n_cu = int(board.get("stackup", {}).get("copper_layers", 2))
        self.pads = []  # (index of the footprint, pad); pads and vias never change here
        boxes = []
        for i, fp in enumerate(board.get("footprints", [])):
            for pad in fp.get("pads", []):
                shape = drc._pad_shape(fp, pad, n_cu)
                if shape is not None:
                    self.pads.append((i, pad))
                    boxes.append(drc.shape_box(shape))
        self.pad_boxes = _box_array(boxes)
        self.vias = board.get("vias", [])
        self.via_boxes = _box_array([drc.shape_box(drc._via_shape(v, n_cu)) for v in self.vias])
        self.tracks: list[dict] = []
        self.track_boxes = _box_array([])
        self.rows: dict[int, int] = {}  # by id of the track, which is in the list
        self.keep([], board.get("tracks", []))

    def new_errors(self, before: list[dict], after: list[dict]) -> bool:
        """``before`` and ``after`` are the changed tracks, in the old and the new state."""
        r = self.reach
        areas = [(box[0] - r, box[1] - r, box[2] + r, box[3] + r)
                 for box in map(self._measure, before + after) if box]

        def near(boxes):
            hit = np.zeros(len(boxes), dtype=bool)
            for x0, y0, x1, y1 in areas:
                hit |= ((boxes[:, 0] <= x1) & (boxes[:, 2] >= x0)
                        & (boxes[:, 1] <= y1) & (boxes[:, 3] >= y0))
            return np.flatnonzero(hit).tolist()

        changed = {id(t) for t in before + after}
        around = [t for t in (self.tracks[k] for k in near(self.track_boxes[:len(self.tracks)]))
                  if id(t) not in changed]
        pads: dict[int, list] = {}
        for k in near(self.pad_boxes):
            i, pad = self.pads[k]
            pads.setdefault(i, []).append(pad)
        part = dict(self.board)
        part["footprints"] = [{**self.board["footprints"][i], "pads": p} for i, p in pads.items()]
        part["vias"] = [self.vias[k] for k in near(self.via_boxes)]

        def errors(tracks):
            part["tracks"] = around + tracks
            return {_viol_key(v) for v in _clearance_errors(part)}

        return bool(errors(after) - errors(before))

    def keep(self, before: list[dict], after: list[dict]) -> None:
        """The tracks ``before`` are now the first ones of ``after``; the rest of it is new."""
        for k, t in enumerate(after):
            row = self.rows.pop(id(before[k])) if k < len(before) else len(self.tracks)
            if row == len(self.tracks):
                self.tracks.append(t)
                if row == len(self.track_boxes):
                    self.track_boxes = np.resize(self.track_boxes, (2 * row + 64, 4))
            self.tracks[row] = t
            self.rows[id(t)] = row
            self.track_boxes[row] = self._measure(t) or (math.nan,) * 4  # never near anything

    @staticmethod
    def _measure(t: dict):
        if t.get("kind", "segment") != "segment":
            return None  # arcs are not measured
        (ax, ay), (bx, by) = _pt(t.get("p1", [0, 0])), _pt(t.get("p2", [0, 0]))
        m = float(t.get("width", 0.0)) / 2.0
        return (min(ax, bx) - m, min(ay, by) - m, max(ax, bx) + m, max(ay, by) + m)


def _next_track_number(board: dict) -> int:
    return int(schema.next_id(board, "t")[1:])


def _seg_endpoints(t: dict) -> tuple[tuple[float, float], tuple[float, float]] | None:
    if t.get("kind", "segment") != "segment":
        return None
    return _pt(t.get("p1", [0, 0])), _pt(t.get("p2", [0, 0]))


def _is_teardrop(t: dict) -> bool:
    if t.get("role") == "teardrop":
        return True
    meta = t.get("meta") or {}
    return bool(meta.get("teardrop"))


def _is_corner_arc(t: dict) -> bool:
    if t.get("kind") != "arc":
        return False
    meta = t.get("meta") or {}
    return bool(meta.get("corner_round")) or t.get("role") == "corner_round"


def _mark(t: dict, **flags: Any) -> dict:
    meta = dict(t.get("meta") or {})
    meta.update(flags)
    t = dict(t)
    t["meta"] = meta
    return t


# --------------------------------------------------------------------------- public


def optimize_traces(doc: dict, opts: dict | None = None) -> dict:
    """Post-route optimization pass: corner rounding, teardrops, impedance width.

    Parameters
    ----------
    doc:
        ``aicad.pcb/1`` board document. Never mutated.
    opts:
        Optional knobs::

            organic: bool = False            # tangent bends, no widened stubs
            corner_radius_mult: float = 3.0   # arc radius = mult * track width
            corner_radius: float | None       # absolute radius override (mm)
            teardrop_length_mult: float = 1.5
            teardrop_width_mult: float = 1.6
            targets: {net_name: z0_ohm}       # impedance targets
            z0_tolerance: float = 0.10        # relative band (±)
            min_trace: float | None           # floor for solved widths
            skip_corners / skip_teardrops / skip_impedance: bool

    Returns
    -------
    dict
        ``{"doc": <new board>, "report": {"corners_rounded", "teardrops",
        "nets_tuned", "drc_ok", "reverted", ...}}``
    """
    opts = dict(opts or {})
    if not schema.is_board(doc):
        return {
            "doc": copy.deepcopy(doc),
            "report": {
                "corners_rounded": 0,
                "teardrops": 0,
                "nets_tuned": 0,
                "drc_ok": False,
                "reverted": 0,
                "error": "not a board document",
            },
        }

    board = copy.deepcopy(doc)
    organic = opts.get("organic", False)
    if not isinstance(organic, bool):
        raise ValueError("organic must be a boolean")
    report = {
        "organic": organic,
        "corners_rounded": 0,
        "teardrops": 0,
        "nets_tuned": 0,
        "drc_ok": True,
        "reverted": 0,
        "z0": {},
        "skipped": [],
    }

    if organic:
        opts["eligible"] = _organic_nets(board, opts, report)

    guard = _Guard(board)
    # Impedance first so later corner radii use the final widths.
    if not opts.get("skip_impedance", False):
        _pass_impedance(board, opts, report, guard)

    if not opts.get("skip_corners", False):
        _pass_corner_rounding(board, opts, report, guard)

    if not organic and not opts.get("skip_teardrops", False):
        _pass_teardrops(board, opts, report, guard)

    if organic:
        # Re-sample the actual arcs and return paths, after all geometry has changed.
        for net, entry in report["z0"].items():
            try:
                solved = net_impedance(board, net, target=entry["target"],
                                       tol_pct=100 * opts.get("z0_tolerance", _DEFAULT_Z0_TOL))
                entry.update(after=solved["z0"], complete=solved["complete"],
                             within_tolerance=solved["within_tolerance"] if solved["complete"] else None,
                             problems=solved["problems"])
            except ValueError as exc:
                entry.update(after=None, complete=False, within_tolerance=None, problems=[str(exc)])
    errs = _clearance_errors(board)
    report["drc_ok"] = len(errs) == 0
    report["drc_errors"] = len(errs)
    return {"doc": board, "report": report}


# --------------------------------------------------------------------------- impedance


def _target_map(board: dict, opts: dict) -> dict[str, float]:
    """Resolve per-net target Z0 from opts['targets'] and net / net-class fields."""
    out: dict[str, float] = {}
    raw = opts.get("targets") or {}
    for name, spec in raw.items():
        if isinstance(spec, (int, float)):
            out[str(name)] = float(spec)
        elif isinstance(spec, dict) and "z0" in spec:
            out[str(name)] = float(spec["z0"])

    classes = board.get("net_classes", {}) or {}
    for n in board.get("nets", []):
        if not isinstance(n, dict):
            continue
        name = n.get("name")
        if not name or name in out:
            continue
        if n.get("target_z0") is not None:
            out[str(name)] = float(n["target_z0"])
            continue
        if n.get("z0") is not None:
            out[str(name)] = float(n["z0"])
            continue
        cls = classes.get(n.get("class") or "default") or {}
        if opts.get("organic") and cls.get("z0_target") is not None:
            out[str(name)] = float(cls["z0_target"])
        elif cls.get("target_z0") is not None:
            out[str(name)] = float(cls["target_z0"])
        elif cls.get("z0") is not None:
            out[str(name)] = float(cls["z0"])
    return out


def _organic_nets(board: dict, opts: dict, report: dict) -> set[str]:
    """A single-ended bend pass cannot maintain differential gap or matched delay."""
    nets = {t["net"] for t in board.get("tracks", []) if t.get("net")}
    targets = opts.get("targets")
    if targets is not None:
        if not isinstance(targets, dict) or not targets:
            raise ValueError("Supply a non-empty map of routed net names to positive ohms")
        for net, z in targets.items():
            if net not in nets:
                raise ValueError(f"No routed tracks for {net!r}")
            if type(z) not in (float, int) or not math.isfinite(z) or z <= 0:
                raise ValueError(f"Invalid single-ended target for {net!r}: expected positive ohms")
    selected = set(targets) if targets else nets.copy()
    declared = {n["name"] for n in board.get("nets", []) if n.get("name")}
    protected = {net for pair in si_rules.infer_pairs(list(nets | declared)) for net in pair}
    for n in board.get("nets", []):
        cls = board.get("net_classes", {}).get(n.get("class") or "default") or {}
        if (cls.get("match_tolerance_mm") is not None or cls.get("pair_skew_mm") is not None
                or cls.get("z0_type") == "diff"):
            protected.add(n.get("name"))
    protected.update(t.get("net") for t in board.get("tracks", []) if t.get("locked"))
    for net in sorted(selected & protected):
        report["skipped"].append(f"organic:{net}:locked_or_matched")
    return selected - protected


def _pass_impedance(board: dict, opts: dict, report: dict, guard: _Guard) -> None:
    tol = float(opts.get("z0_tolerance", _DEFAULT_Z0_TOL))
    targets = _target_map(board, opts)
    if not targets:
        return

    min_trace = opts.get("min_trace")
    if min_trace is None:
        min_trace = float(board.get("rules", {}).get("track_width_min", 0.1) or 0.1)
    min_trace = float(min_trace)

    for net in sorted(targets):
        if opts.get("organic") and net not in opts["eligible"]:
            continue
        target = float(targets[net])
        if not math.isfinite(target) or target <= 0:
            report["skipped"].append(f"impedance:{net}:invalid_target")
            continue
        tracks = [t for t in board.get("tracks", []) if t.get("net") == net]
        if not tracks:
            report["skipped"].append(f"impedance:{net}:no_tracks")
            continue
        if opts.get("organic") and (len({t.get("width") for t in tracks}) != 1
                                    or any(_is_teardrop(t) for t in tracks)):
            report["skipped"].append(f"impedance:{net}:width_transitions")
            continue
        try:
            cur = net_impedance(board, net)
        except ValueError as exc:
            if opts.get("organic"):
                report["z0"][net] = {"target": target, "before": None, "after": None,
                                     "complete": False, "tuned": False, "problems": [str(exc)]}
            report["skipped"].append(f"impedance:{net}:no_geometry")
            continue
        z0 = float(cur["z0"])
        report["z0"][net] = {"before": z0, "target": target}
        if abs(z0 - target) / target <= tol + 1e-12:
            report["z0"][net]["after"] = z0
            report["z0"][net]["tuned"] = False
            continue

        # Solve on the cross-section most of the net runs over.
        main = max(cur["segments"], key=lambda g: g["length_mm"])
        index = _Board(board)
        section = _main_section(index, tracks, main["layer"])
        section["coplanar"] = tuple(g or 0.0 for g in main["ground_gap_mm"])
        try:
            new_w = solve_se_width(
                target, section, min_trace=min_trace, max_trace=float(opts.get("max_trace", 5.0)),
            )
        except StackupInfeasible as e:
            report["skipped"].append(f"impedance:{net}:infeasible:{e.binding}")
            report["z0"][net]["after"] = z0
            report["z0"][net]["tuned"] = False
            continue

        # Round for determinism / stable re-runs.
        new_w = round(float(new_w), 6)
        # Skip if already at the solved width (idempotent).
        if all(abs(float(t.get("width", 0)) - new_w) <= 1e-6 for t in tracks):
            report["z0"][net]["after"] = z0
            report["z0"][net]["tuned"] = False
            continue

        before_tracks = board["tracks"]
        board["tracks"] = [{**t, "width": new_w} if t.get("net") == net else t
                           for t in before_tracks]
        tuned = [t for t in board["tracks"] if t.get("net") == net]
        if guard.new_errors(tracks, tuned):
            board["tracks"] = before_tracks
            report["reverted"] += 1
            report["skipped"].append(f"impedance:{net}:drc_revert")
            report["z0"][net]["after"] = z0
            report["z0"][net]["tuned"] = False
            continue

        try:
            z_after = float(net_impedance(board, net)["z0"])
        except ValueError:
            z_after = z0
        if opts.get("organic") and abs(z_after - target) >= abs(z0 - target):
            board["tracks"] = before_tracks
            report["skipped"].append(f"impedance:{net}:no_improvement")
            report["z0"][net].update(after=z0, tuned=False)
            report["reverted"] += 1
            continue
        guard.keep(tracks, tuned)
        report["z0"][net]["after"] = z_after
        report["z0"][net]["width"] = new_w
        report["z0"][net]["tuned"] = True
        report["nets_tuned"] += 1


def _main_section(index: _Board, tracks: list[dict], layer: str) -> dict:
    """The cross-section under the first track on ``layer`` that has a reference plane: a net
    may start where there is none."""
    problem = None
    for t in tracks:
        if t.get("layer") != layer:
            continue
        points = _points(t)[0]
        try:
            refs = index.references(layer, points) if len(points) else None
            if refs:
                return index.section(layer, refs)
        except ValueError as exc:
            problem = exc
    raise problem or ValueError(f"no reference plane on {layer}")


def _viol_key(v: dict) -> tuple:
    return (v.get("rule"), tuple(v.get("items") or []), v.get("message"))


# --------------------------------------------------------------------------- corner rounding


def _pass_corner_rounding(board: dict, opts: dict, report: dict, guard: _Guard) -> None:
    organic = opts.get("organic")
    # Every organic bend consumes at most 45% of either leg. Plan once so both
    # ends of a short diagonal get the same budget, independent of traversal order.
    obstacles = drc._copper_shapes(board) if organic else []
    if organic:
        for track in board.get("tracks", []):
            if track.get("kind") == "arc":
                obstacles.extend(_arc_capsules(track))
    edges = drc._outline_segments(board) if organic else []
    shortened = {}
    number = _next_track_number(board)
    for joint in _corners(board, opts):
        tracks = board["tracks"]
        i, j = joint["i"], joint["j"]
        ti, tj = tracks[i], tracks[j]
        arc = _fillet(joint)
        if organic:
            if not _bend_clear(board, arc, joint, obstacles, edges):
                report["reverted"] += 1
                report["skipped"].append(f"organic:{ti['id']}:{tj['id']}:blocked")
                continue
        else:
            # A previous corner may have shortened the opposite end.
            if any(_dist(*_seg_endpoints(t)) <= joint["trim"] + _MIN_LEG_FOR_FILLET
                   for t in (ti, tj)):
                continue
        tracks[i] = {**ti, joint["ei"]: arc["p1"]}
        tracks[j] = {**tj, joint["ej"]: arc["p2"]}
        arc["id"] = f"t{number}"
        tracks.append(arc)
        if not organic and guard.new_errors([ti, tj], [tracks[i], tracks[j], arc]):
            tracks.pop()
            tracks[i], tracks[j] = ti, tj
            report["reverted"] += 1
            continue
        guard.keep([ti, tj], [tracks[i], tracks[j], arc])
        number += 1
        report["corners_rounded"] += 1
        if organic:
            obstacles.extend(_arc_capsules(arc))
            delta = 2 * joint["trim"] - joint["turn"] * joint["r"]
            shortened[arc["net"]] = shortened.get(arc["net"], 0) + delta
    if organic:
        report["shortened_mm"] = {net: round(d, 6) for net, d in shortened.items()}


def _corner_radius(width: float, opts: dict) -> float:
    if opts.get("corner_radius") is not None:
        return max(float(opts["corner_radius"]), _MIN_LEG_FOR_FILLET)
    mult = float(opts.get("corner_radius_mult", _DEFAULT_CORNER_MULT))
    return max(mult * float(width), _MIN_LEG_FOR_FILLET)


def _corners(board: dict, opts: dict) -> list[dict]:
    """Find eligible segment pairs in deterministic order."""
    organic = opts.get("organic")
    tracks = board.get("tracks", [])
    # Index segment endpoints by (net, layer, rounded xy) -> list of (idx, end 'p1'|'p2')
    buckets: dict[tuple, list[tuple[int, str]]] = {}
    for i, t in enumerate(tracks):
        if t.get("kind", "segment") != "segment":
            continue
        if _is_teardrop(t):
            continue
        if organic and t.get("net") not in opts["eligible"]:
            continue
        ep = _seg_endpoints(t)
        if ep is None:
            continue
        net = t.get("net")
        layer = t.get("layer")
        for end_name, p in (("p1", ep[0]), ("p2", ep[1])):
            key = (net, layer, round(p[0], 4), round(p[1], 4))
            buckets.setdefault(key, []).append((i, end_name))

    candidates: list[dict] = []
    for key, items in buckets.items():
        if len(items) != 2:
            continue
        (i, ei), (j, ej) = items[0], items[1]
        if i == j:
            continue
        # Stable order by track id.
        if str(tracks[i].get("id", "")) > str(tracks[j].get("id", "")):
            i, ei, j, ej = j, ej, i, ei
        ti, tj = tracks[i], tracks[j]
        pi = _seg_endpoints(ti)
        pj = _seg_endpoints(tj)
        if pi is None or pj is None:
            continue
        # Corner point C and the two far endpoints A, D.
        C = pi[0] if ei == "p1" else pi[1]
        A = pi[1] if ei == "p1" else pi[0]
        D = pj[1] if ej == "p1" else pj[0]
        # Incoming direction A->C, outgoing C->D (or treat as undirected path A-C-D).
        u1 = _unit(C[0] - A[0], C[1] - A[1])
        u2 = _unit(D[0] - C[0], D[1] - C[1])
        if u1 is None or u2 is None:
            continue
        # Angle between -u1 (approach) and u2 (leave) ... use u1 and u2 along path A->C->D.
        # Turning angle from direction u1 to u2:
        dot = u1[0] * u2[0] + u1[1] * u2[1]
        # clamp for acos
        dot = max(-1.0, min(1.0, dot))
        turn_deg = math.degrees(math.acos(dot))  # 0 = straight, 90 = right angle
        if organic:
            if not 10 - _EPS <= turn_deg <= 135 + _EPS or ti["width"] != tj["width"]:
                continue
            if C != _pt(tj[ej]):
                continue
        elif abs(turn_deg - 90.0) > _ANGLE_90_TOL_DEG:
            continue
        w = min(float(ti.get("width", 0.25)), float(tj.get("width", 0.25)))
        turn = math.radians(turn_deg)
        tangent = math.tan(turn / 2)
        leg = min(_dist(A, C), _dist(C, D))
        r = _corner_radius(w, opts)
        if organic:
            # Leave one trace width between neighbouring fillets so the next
            # bend cannot trim into copper belonging to the previous one.
            r = min(r, 0.45 * (leg - w) / tangent)
            if r < w:
                continue
        trim = r * tangent
        if leg <= trim + _MIN_LEG_FOR_FILLET:
            continue
        cross = u1[0] * u2[1] - u1[1] * u2[0]
        candidates.append({
            "i": i, "j": j, "ei": ei, "ej": ej,
            "C": C, "u1": u1, "u2": u2, "trim": trim, "turn": turn,
            "cross": cross, "r": r, "width": w,
            "net": ti.get("net"), "layer": ti.get("layer"),
            "key": (ti.get("id"), tj.get("id"), round(C[0], 4), round(C[1], 4)),
        })

    return sorted(candidates, key=lambda c: (str(c["net"]), str(c["layer"]), c["key"]))


def _fillet(joint: dict) -> dict:
    """The tangent length is r*tan(turn/2), equal to the radius only at 90 degrees."""
    c, u, v = joint["C"], joint["u1"], joint["u2"]
    trim, r = joint["trim"], joint["r"]
    sign = 1 if joint["cross"] > 0 else -1
    start = [c[k] - u[k] * trim for k in (0, 1)]
    end = [c[k] + v[k] * trim for k in (0, 1)]
    center = [start[0] - sign*r*u[1], start[1] + sign*r*u[0]]
    a0 = _ang_deg(start[0] - center[0], start[1] - center[1])
    a1 = a0 + sign * math.degrees(joint["turn"])
    mid = math.radians((a0 + a1) / 2)
    return {
        "net": joint["net"], "layer": joint["layer"], "width": joint["width"],
        "kind": "arc", "p1": start, "p2": end, "center": center,
        "mid": [center[0] + r * math.cos(mid), center[1] + r * math.sin(mid)],
        "a0": a0, "a1": a1, "radius": r,
        "role": "corner_round", "meta": {"corner_round": True},
    }


def _arc_capsules(arc: dict):
    """Bound curved copper with chords grown by the maximum chord error."""
    cx, cy = arc["center"]
    r = arc.get("radius") or _dist(arc["p1"], arc["center"])
    sweep = math.radians(arc["a1"] - arc["a0"])
    n = max(1, math.ceil(abs(sweep) / math.radians(10)))
    margin = arc["width"] / 2 + r * (1 - math.cos(sweep / (2*n)))
    p = arc["p1"]
    for k in range(1, n+1):
        a = math.radians(arc["a0"]) + k * sweep / n
        q = (cx + r * math.cos(a), cy + r * math.sin(a))
        yield drc._Shape("seg", arc["net"], [arc["layer"]], arc.get("id"),
                         pts=(p, q), margin=margin)
        p = q


def _bend_clear(board, arc, joint, obstacles, edges):
    # Preserve all same-net contacts on the copper being trimmed, including
    # mid-segment branches, pads, vias and third tracks ending in an arc.
    ids = {board["tracks"][joint[k]]["id"] for k in ("i", "j")}
    cuts = [drc._Shape("seg", arc["net"], [arc["layer"]], None,
                       pts=(joint["C"], p), margin=arc["width"]/2) for p in (arc["p1"], arc["p2"])]
    pieces = list(_arc_capsules(arc))
    # Both trimmed pieces and the arc lie within the trim distance of C.
    # Reject remote shapes cheaply before testing individual arc chords.
    x, y = joint["C"]
    clearance = board.get("rules", {}).get("clearance", 0.0)
    for cls in board.get("net_classes", {}).values():
        clearance = max(clearance, cls.get("clearance", 0.0))
    extent = joint["trim"] + arc["width"]/2 + clearance
    for obstacle in obstacles:
        if arc["layer"] not in obstacle.layers or obstacle.item_id in ids:
            continue
        if obstacle.kind == "seg":
            (x0, y0), (x1, y1) = obstacle.pts
            reach = extent + obstacle.margin
            if (min(x0, x1) > x + reach or max(x0, x1) < x - reach or
                    min(y0, y1) > y + reach or max(y0, y1) < y - reach):
                continue
        else:
            hx, hy = obstacle.half or (obstacle.margin, obstacle.margin)
            if abs(obstacle.center[0] - x) > extent + hx or abs(obstacle.center[1] - y) > extent + hy:
                continue
        if obstacle.net == arc["net"]:
            if any(drc.edge_distance(cut, obstacle) <= _EPS for cut in cuts):
                return False
        else:
            gap = drc._clearance_for(board, pieces[0], obstacle)
            if any(drc.edge_distance(piece, obstacle) < gap - _EPS for piece in pieces):
                return False
    clearance = board.get("rules", {}).get("edge_clearance", 0.0)
    return all(drc.seg_seg_dist(*piece.pts, *edge) >= clearance + piece.margin - _EPS
               for piece in pieces for edge in edges)


# --------------------------------------------------------------------------- teardrops


def _pad_terminals(board: dict) -> list[dict]:
    """World-position pad terminals: {id, net, at, layers, size}."""
    out: list[dict] = []
    n_cu = int(board.get("stackup", {}).get("copper_layers", 2))
    all_cu = set(schema.copper_layer_ids(n_cu))
    for fp in board.get("footprints", []):
        for pad in fp.get("pads", []):
            net = pad.get("net")
            if not net:
                continue
            at = schema.pad_world(fp, pad)
            layers = drc._pad_layers(pad, n_cu) or {"F.Cu"}
            size = pad.get("size") or [1.0, 1.0]
            out.append({
                "id": pad.get("id") or f"{fp.get('id')}:{pad.get('number')}",
                "net": net,
                "at": (float(at[0]), float(at[1])),
                "layers": layers,
                "size": (float(size[0]), float(size[1])),
            })
    for v in board.get("vias", []):
        net = v.get("net")
        if not net:
            continue
        at = _pt(v.get("at", [0, 0]))
        layers = set(schema.via_copper_layers(v, all_cu))
        dia = float(v.get("diameter", 0.8))
        out.append({
            "id": v.get("id", "via"),
            "net": net,
            "at": at,
            "layers": layers,
            "size": (dia, dia),
        })
    out.sort(key=lambda t: (str(t["net"]), str(t["id"])))
    return out


def _pass_teardrops(board: dict, opts: dict, report: dict, guard: _Guard) -> None:
    len_mult = float(opts.get("teardrop_length_mult", _DEFAULT_TEARDROP_LEN_MULT))
    w_mult = float(opts.get("teardrop_width_mult", _DEFAULT_TEARDROP_WIDTH_MULT))

    terminals: dict[str, list[dict]] = {}  # by net
    for term in _pad_terminals(board):
        terminals.setdefault(term["net"], []).append(term)
    # Existing teardrop stubs — skip those pad+layer combos (idempotent).
    existing: set[tuple] = set()
    for t in board.get("tracks", []):
        if not _is_teardrop(t):
            continue
        ep = _seg_endpoints(t)
        if ep is None:
            continue
        for p in ep:
            existing.add((t.get("net"), t.get("layer"), round(p[0], 3), round(p[1], 3)))

    # Collect candidate (terminal, track, end) junctions.
    candidates: list[dict] = []
    tracks = board.get("tracks", [])
    for t in tracks:
        if t.get("kind", "segment") != "segment":
            continue
        if _is_teardrop(t):
            continue
        ep = _seg_endpoints(t)
        if ep is None:
            continue
        net = t.get("net")
        layer = t.get("layer")
        for end_name, p in (("p1", ep[0]), ("p2", ep[1])):
            for term in terminals.get(net, ()):
                if layer not in term["layers"]:
                    continue
                if not _near(p, term["at"], eps=max(_END_EPS, 0.05)):
                    continue
                # Direction from pad into the track.
                other = ep[1] if end_name == "p1" else ep[0]
                u = _unit(other[0] - p[0], other[1] - p[1])
                if u is None:
                    continue
                key = (net, layer, round(term["at"][0], 3), round(term["at"][1], 3))
                if key in existing:
                    continue
                candidates.append({
                    "track": t, "end": end_name, "term": term, "p": p, "u": u,
                    "width": float(t.get("width", 0.25)),
                    "net": net, "layer": layer, "key": key,
                    "track_id": t.get("id"),
                })

    # Unique per pad junction (one teardrop per pad+layer+net).
    seen: set[tuple] = set()
    uniq: list[dict] = []
    candidates.sort(key=lambda c: (str(c["net"]), str(c["layer"]), str(c["term"]["id"]),
                                   str(c["track_id"])))
    for c in candidates:
        if c["key"] in seen:
            continue
        seen.add(c["key"])
        uniq.append(c)

    number = _next_track_number(board)
    added = []
    for c in uniq:
        tear = _teardrop(c, len_mult, w_mult, f"t{number}")
        if tear is None:
            continue
        if guard.new_errors([], [tear]):
            report["reverted"] += 1
            continue
        guard.keep([], [tear])
        number += 1
        added.append(tear)
    if added:
        report["teardrops"] += len(added)
        board["tracks"] = sorted(board["tracks"] + added, key=lambda t: str(t.get("id", "")))


def _teardrop(c: dict, len_mult: float, w_mult: float, tid: str) -> dict | None:
    """The short widening segment for a pad/via junction, or None when it is wide enough."""
    term = c["term"]
    pad_r = 0.5 * max(term["size"][0], term["size"][1])
    track_w = float(c["width"])
    length = max(len_mult * track_w, 0.5 * pad_r, 0.2)
    # Don't overshoot a short track: cap at half the track length.
    ep = _seg_endpoints(c["track"])
    if ep is None:
        return None
    track_len = _dist(ep[0], ep[1])
    length = min(length, max(track_len * 0.45, 0.05))
    tear_w = max(track_w * w_mult, track_w + 0.05)
    # Cap teardrop width near pad size so we don't balloon past the pad.
    tear_w = min(tear_w, max(term["size"][0], term["size"][1]) * 1.05, track_w * 2.5)

    # If already as wide as target, skip (idempotent for re-tuned nets).
    if tear_w <= track_w + 1e-6:
        return None

    p0 = c["p"]
    u = c["u"]
    p1 = (p0[0], p0[1])
    p2 = (p0[0] + u[0] * length, p0[1] + u[1] * length)

    return {
        "id": tid,
        "net": c["net"],
        "layer": c["layer"],
        "width": float(round(tear_w, 6)),
        "kind": "segment",
        "p1": [float(round(p1[0], 6)), float(round(p1[1], 6))],
        "p2": [float(round(p2[0], 6)), float(round(p2[1], 6))],
        "role": "teardrop",
        "meta": {"teardrop": True, "pad": term["id"]},
    }

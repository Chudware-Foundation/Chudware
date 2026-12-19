"""Impedance, return path and crosstalk of the copper actually routed on a board.

Every routed segment of a net is grouped by layer, width and neighbouring ground copper and
solved with :mod:`services.ecad.field2d`; nothing is judged from one representative segment.
The reference plane is looked up, not assumed: a layer whose role is a plane, or that carries a
zone under the trace. Where there is none the result says so and cannot pass.

Board inputs (all optional, kept in ``board['rules']`` so they survive a KiCad save):
  ``layer_roles``   {layer: "signal" | "plane_gnd" | "plane_pwr"}
  ``solder_mask``   {"thickness", "over_copper", "er", "loss_tangent"} or False for none
  ``etch_mm``       how much narrower a trace is at its top than its base
  ``roughness_um``  RMS copper roughness
Net-class inputs: ``z0_target`` (ohm), ``z0_type`` ("se" | "diff"), ``z0_tol_pct`` (10),
``rise_time_ps``, ``max_crosstalk`` (0.05).

Not modelled: bends, vias, plane resonance, dispersion, glass weave, a connector's own path.
"""
from __future__ import annotations

import copy
import math

import numpy as np

from services.ecad.field2d import loss_db_per_mm, solve

#: JLCPCB's impedance-calculator inputs (https://jlcpcb.com/help/article/
#: user-guide-to-the-jlcpcb-impedance-calculator): mask 1.2 mil over laminate, 0.6 mil over
#: copper, er 3.8; trace top 0.7 mil narrower than its base. The loss tangent is a typical value.
DEFAULT_MASK = {"thickness": 0.0305, "over_copper": 0.0152, "er": 3.8, "loss_tangent": 0.02}
DEFAULT_ETCH_MM = 0.0178
DEFAULT_LOSS_TANGENT = 0.02
#: Off-target copper this short (pin escapes, neck-downs) is reported but not failed when the
#: class gives no rise time; with one, the limit is a one-way delay of rise/6.
SHORT_MM = 2.5
_STEP = 0.25            # sample pitch along a trace, mm
_REACH = 3.0            # how far to look for ground copper beside a trace, mm


class NoReference(ValueError):
    """The stackup cannot give this layer a cross-section."""


# ------------------------------------------------------------------ geometry helpers


def _points(track: dict, step: float = _STEP) -> tuple[np.ndarray, np.ndarray, float]:
    """(sample points, unit tangents, length each sample stands for)."""
    if track.get("kind", "segment") == "arc":
        cx, cy = (float(v) for v in track["center"])
        radius = float(track.get("radius") or math.hypot(float(track["p1"][0]) - cx,
                                                         float(track["p1"][1]) - cy))
        a0, a1 = math.radians(float(track["a0"])), math.radians(float(track["a1"]))
        length = abs(a1 - a0) * radius
        n = max(1, math.ceil(length / step))
        a = a0 + (np.arange(n) + 0.5) / n * (a1 - a0)
        return (np.c_[cx + radius * np.cos(a), cy + radius * np.sin(a)],
                np.c_[-np.sin(a), np.cos(a)], length / n)
    p1, p2 = np.asarray(track["p1"][:2], float), np.asarray(track["p2"][:2], float)
    length = float(np.hypot(*(p2 - p1)))
    if length <= 1e-9:
        return np.empty((0, 2)), np.empty((0, 2)), 0.0
    n = max(1, math.ceil(length / step))
    tangent = (p2 - p1) / length
    return (p1 + np.outer((np.arange(n) + 0.5) / n, p2 - p1),
            np.repeat(tangent[None], n, axis=0), length / n)


def _edges(polygons: list) -> np.ndarray:
    """Every polygon edge as rows (ax, ay, bx, by)."""
    rows = [np.c_[p, np.roll(p, -1, axis=0)] for p in
            (np.asarray(poly, float)[:, :2] for poly in polygons if len(poly) >= 3)]
    return np.vstack(rows) if rows else np.empty((0, 4))


def _inside(points: np.ndarray, polygons: list) -> np.ndarray:
    """Whether each point is in any of the (possibly overlapping) polygons."""
    hit = np.zeros(len(points), bool)
    for poly in polygons:
        if len(poly) < 3:
            continue
        e = _edges([poly])
        px, py = points[:, 0:1], points[:, 1:2]
        spans = (e[:, 1] > py) != (e[:, 3] > py)
        with np.errstate(divide="ignore", invalid="ignore"):
            at = e[:, 0] + (py - e[:, 1]) * (e[:, 2] - e[:, 0]) / (e[:, 3] - e[:, 1])
        hit |= (np.count_nonzero(spans & (px < at), axis=1) % 2).astype(bool)
    return hit


def _side_gap(points: np.ndarray, normals: np.ndarray, edges: np.ndarray) -> np.ndarray:
    """Distance along each normal to the first polygon edge (inf beyond ``_REACH``)."""
    if not len(edges):
        return np.full(len(points), np.inf)
    ex, ey = edges[:, 2] - edges[:, 0], edges[:, 3] - edges[:, 1]
    nx, ny = normals[:, 0:1], normals[:, 1:2]
    qx, qy = edges[:, 0] - points[:, 0:1], edges[:, 1] - points[:, 1:2]
    det = nx * ey - ny * ex
    with np.errstate(divide="ignore", invalid="ignore"):
        along = (qx * ey - qy * ex) / det
        across = (qx * ny - qy * nx) / det
    along = np.where((np.abs(det) > 1e-12) & (along > 0) & (along <= _REACH) &
                     (across >= 0) & (across <= 1), along, np.inf)
    return along.min(axis=1)


def _snap(gap: float) -> float:
    """Gap rounded well inside the solver's error, so nearly equal sections share one solve."""
    step = 0.005 if gap < 0.3 else 0.02 if gap < 1.0 else 0.1
    return max(round(gap / step) * step, 0.005)


class _Board:
    """Read-only indexes over a board document, shared by every check."""

    def __init__(self, board: dict):
        self.board = board
        self.rules = board.get("rules") or {}
        self.layers = [l for l in (board.get("stackup") or {}).get("layers") or []
                       if isinstance(l, dict)]
        self.index = {l.get("id"): i for i, l in enumerate(self.layers)
                      if l.get("type") == "copper"}
        self.roles = self.rules.get("layer_roles") or {}
        self.zones: dict[str, list] = {}
        self.unfilled: set[str] = set()
        self.zone_nets: dict[str, list] = {}
        for zone in board.get("zones") or []:
            layer, polys = str(zone.get("layer")), zone.get("filled_polys")
            if not polys:
                self.unfilled.add(layer)
                polys = [zone.get("polygon") or []]
            self.zones.setdefault(layer, []).extend(polys)
            self.zone_nets.setdefault(layer, []).extend([(zone.get("net"), p) for p in polys])
        self.tracks: dict[str, list] = {}
        for track in board.get("tracks") or []:
            if track.get("net"):
                self.tracks.setdefault(track["net"], []).append(track)
        self.net_class = {n.get("name"): (board.get("net_classes") or {}).get(n.get("class")) or {}
                          for n in board.get("nets") or []}
        holes = [(float(v["at"][0]), float(v["at"][1]), float(v.get("diameter") or 0.6) / 2)
                 for v in board.get("vias") or [] if v.get("at")]
        from services.ecad.fab_check import _pad_world
        for fp in board.get("footprints") or []:
            for pad in fp.get("pads") or []:
                if pad.get("drill"):
                    size = pad.get("size") or [1.0, 1.0]
                    holes.append((*_pad_world(fp, pad), max(float(s) for s in size[:2]) / 2))
        self.holes = np.asarray(holes, float).reshape(-1, 3)

    # -------------------------------------------------------------- references

    def is_plane(self, layer: str, points: np.ndarray) -> bool:
        role = str(self.roles.get(layer, ""))
        if role:
            return role.startswith("plane")
        polys = self.zones.get(layer)
        return bool(polys) and float(_inside(points, polys).mean()) >= 0.5

    def references(self, layer: str, points: np.ndarray) -> dict:
        """``{"below"/"above": (layer, verified)}`` of the nearest plane on each side.

        A board that says nothing about its planes gets the nearest copper, unverified."""
        order = sorted(self.index, key=self.index.get)
        if layer not in order:
            raise NoReference(f"{layer!r} is not a copper layer of the stackup")
        at = order.index(layer)
        silent = not self.roles and not self.zones
        found = {}
        for side, others in (("above", order[:at][::-1]), ("below", order[at + 1:])):
            for other in others:
                if silent or self.is_plane(other, points):
                    found[side] = (other, not silent and bool(self.zones.get(other)))
                    break
        return found

    def section(self, layer: str, refs: dict) -> dict:
        """field2d's dielectric arguments for a trace on ``layer`` over ``refs``."""
        at = self.index[layer]

        def stack(to: str) -> tuple:
            end, step = self.index[to], 1 if self.index[to] > at else -1
            out, er, loss = [], None, DEFAULT_LOSS_TANGENT
            for i in range(at + step, end, step):
                item = self.layers[i]
                if item.get("type") != "copper":
                    er = float(item.get("er") or 0)
                    if er < 1 or float(item.get("thickness") or 0) <= 0:
                        raise NoReference(f"dielectric {item.get('id')!r} needs thickness and er")
                    loss = float(item.get("loss_tangent") or DEFAULT_LOSS_TANGENT)
                elif er is None:
                    raise NoReference(f"no dielectric between {layer} and {to}")
                # An unused copper layer in between is laminate here.
                out.append((float(item.get("thickness") or 0), er, loss))
            if not out or er is None:
                raise NoReference(f"no dielectric between {layer} and {to}")
            return tuple(out)

        t = float(self.layers[at].get("thickness") or 0.035)
        etch = self.rules.get("etch_mm")
        outer = at in (min(self.index.values()), max(self.index.values()))
        sides = [stack(refs[s][0]) for s in ("below", "above") if s in refs]
        mask = None
        spec = self.rules.get("solder_mask", DEFAULT_MASK)
        if outer and spec:
            m = {**DEFAULT_MASK, **(spec if isinstance(spec, dict) else {})}
            mask = (float(m["thickness"]), float(m["over_copper"]), float(m["er"]),
                    float(m["loss_tangent"]))
        if not outer and len(sides) == 1:
            raise NoReference(f"{layer} has a reference plane on one side only; give the other "
                              "side's role or zone")
        return {"t": t, "below": sides[0], "above": sides[1] if len(sides) > 1 else (),
                "mask": mask, "etch": DEFAULT_ETCH_MM if etch is None else float(etch)}

    def ground_gaps(self, layer: str, points, tangents, half: float, height: float) -> tuple:
        """Edge gaps to pour copper left and right of a trace, 0 where there is none.

        Copper further off than four times the ``height`` over the plane changes nothing."""
        polys = [p for net, p in self.zone_nets.get(layer, [])]
        if not polys or str(self.roles.get(layer, "")).startswith("plane"):
            return 0.0, 0.0
        edges = _edges(polys)
        normal = np.c_[-tangents[:, 1], tangents[:, 0]]
        out = []
        for n in (normal, -normal):
            gap = float(np.median(_side_gap(points, n, edges))) - half
            out.append(_snap(gap) if 0 < gap < min(4 * height, _REACH) else 0.0)
        return tuple(out)


def _short_limit(entry: dict, delay: float, length: float) -> float:
    rise = entry.get("rise_time_ps")
    limit = float(rise) / 6.0 / delay if rise else SHORT_MM
    return min(limit, 0.25 * length)


def _summary(groups: list[dict], target: float | None, tol_pct: float, entry: dict) -> dict:
    """Totals over solved groups, and the pass verdict against ``target``."""
    length = sum(g["length_mm"] for g in groups)
    main = max(groups, key=lambda g: g["length_mm"])
    out = {"z0": main["z0"], "z0_min": min(g["z0"] for g in groups),
           "z0_max": max(g["z0"] for g in groups), "length_mm": length,
           "delay_ps": sum(g["delay_ps_per_mm"] * g["length_mm"] for g in groups),
           "delay_ps_per_mm": main["delay_ps_per_mm"], "eeff": main["eeff"], "segments": groups}
    if target is not None:
        for g in groups:
            g["pct_error"] = 100.0 * (g["z0"] - target) / target
            g["ok"] = abs(g["pct_error"]) <= tol_pct
        bad = sum(g["length_mm"] for g in groups if not g["ok"])
        allowed = _short_limit(entry, main["delay_ps_per_mm"], length)
        out.update({"target": target, "tol_pct": tol_pct, "off_target_mm": bad,
                    "off_target_allowed_mm": allowed, "within_tolerance": bad <= allowed + 1e-9,
                    "pct_error": max((g["pct_error"] for g in groups if not g["ok"]),
                                     key=abs, default=main["pct_error"])})
    return out


def net_impedance(board: dict, net: str, target: float | None = None, tol_pct: float = 10.0,
                  track_id: str | None = None, _index: "_Board | None" = None) -> dict:
    """Single-ended impedance of every routed segment of ``net``.

    ``within_tolerance`` judges the routed copper; ``complete`` is False when any of it could
    not be solved or its reference plane is not proven by copper on the board."""
    b = _index or _Board(board)
    tracks = [t for t in b.tracks.get(net, []) if track_id in (None, t.get("id"))]
    if not tracks:
        raise ValueError(f"net {net!r} has no routed tracks")
    groups: dict[tuple, dict] = {}
    problems: list[str] = []
    for track in tracks:
        points, tangents, each = _points(track)
        if not len(points):
            continue
        layer, width = str(track.get("layer")), float(track.get("width") or 0)
        try:
            refs = b.references(layer, points)
            if not refs:
                raise NoReference(f"no reference plane for {net!r} on {layer}: no other layer has "
                                  "a plane role or a zone under it")
            section = b.section(layer, refs)
            gaps = b.ground_gaps(layer, points, tangents, width / 2,
                                 sum(d[0] for d in section["below"]))
            key = (layer, width, gaps, tuple(sorted(refs.items())))
            if key not in groups:
                r = solve((width,), 0.0, coplanar=gaps, **section)
                groups[key] = {"layer": layer, "width": width, "length_mm": 0.0,
                               "reference_layers": [refs[s][0] for s in ("above", "below") if s in refs],
                               "reference_verified": all(v for _, v in refs.values()),
                               "ground_gap_mm": [g or None for g in gaps], **r}
            groups[key]["length_mm"] += each * len(points)
        except ValueError as e:
            if str(e) not in problems:
                problems.append(str(e))
    if not groups:
        raise NoReference("; ".join(problems) or f"net {net!r} has no routed length")
    out = _summary(list(groups.values()), target, tol_pct, b.net_class.get(net, {}))
    unverified = sorted({r for g in groups.values() if not g["reference_verified"]
                         for r in g["reference_layers"]})
    if unverified:
        problems.append(f"no copper zone on {', '.join(unverified)} proves the reference plane")
    return {"net": net, **out, "problems": problems, "complete": not problems}


def pair_impedance(board: dict, net_p: str, net_n: str, target: float | None = None,
                   tol_pct: float = 10.0, _index: "_Board | None" = None) -> dict:
    """Differential impedance along the whole of ``net_p``, each point against ``net_n``.

    Where the mate is not beside it the pair is uncoupled and counts as twice one trace."""
    b = _index or _Board(board)
    for net in (net_p, net_n):
        if not b.tracks.get(net):
            raise ValueError(f"net {net!r} has no routed tracks")
    mates: dict[str, list] = {}
    for track in b.tracks[net_n]:
        points, tangents, _ = _points(track, 0.1)
        if len(points):
            mates.setdefault(str(track.get("layer")), []).append(
                (points, tangents, float(track.get("width") or 0)))
    groups: dict[tuple, dict] = {}
    problems: list[str] = []
    for track in b.tracks[net_p]:
        points, tangents, each = _points(track)
        if not len(points):
            continue
        layer, width = str(track.get("layer")), float(track.get("width") or 0)
        try:
            refs = b.references(layer, points)
            if not refs:
                raise NoReference(f"no reference plane for {net_p}/{net_n} on {layer}")
            section = b.section(layer, refs)
        except ValueError as e:
            if str(e) not in problems:
                problems.append(str(e))
            continue
        reach = 4 * (sum(d[0] for d in section["below"]) + width)
        near = [(float("inf"), 0.0)] * len(points)
        for other, direction, other_width in mates.get(layer, []):
            delta = points[:, None, :] - other[None]
            dist = np.hypot(delta[..., 0], delta[..., 1])
            j = dist.argmin(axis=1)
            for i, k in enumerate(j):
                parallel = abs(float(tangents[i] @ direction[k])) > 0.97
                # Perpendicular offset, so the mate's own sample pitch does not widen the gap.
                offset = abs(float(delta[i, k] @ np.array([-tangents[i, 1], tangents[i, 0]])))
                ahead = math.sqrt(max(dist[i, k] ** 2 - offset ** 2, 0.0))
                gap = offset - width / 2 - other_width / 2
                if parallel and ahead <= 0.15 and 0 < gap < min(near[i][0], reach):
                    near[i] = (gap, other_width)
        for gap, other_width in near:
            coupled = math.isfinite(gap)
            gap = _snap(gap) if coupled else 0.0
            key = (layer, width, other_width, gap, tuple(sorted(refs.items())))
            if key not in groups:
                if coupled:
                    r = solve((width, other_width), gap, **section)
                    z0 = r["z0_diff"]
                else:
                    r = solve((width,), 0.0, **section)
                    r, z0 = {**r, "z0_se": r["z0"]}, 2 * r["z0"]
                groups[key] = {**r, "layer": layer, "width": width, "gap_mm": gap or None,
                               "coupled": coupled, "length_mm": 0.0, "z0": z0,
                               "reference_layers": [refs[s][0] for s in ("above", "below") if s in refs],
                               "reference_verified": all(v for _, v in refs.values())}
            groups[key]["length_mm"] += each
    if not groups:
        raise NoReference("; ".join(problems) or "the pair has no routed length")
    out = _summary(list(groups.values()), target, tol_pct, b.net_class.get(net_p, {}))
    if any(not g["reference_verified"] for g in groups.values()):
        problems.append("no copper zone proves the reference plane")
    length_p = sum(len(p) * e for p, _, e in map(_points, b.tracks[net_p]))
    length_n = sum(len(p) * e for p, _, e in map(_points, b.tracks[net_n]))
    return {"net_p": net_p, "net_n": net_n, **out,
            "uncoupled_mm": sum(g["length_mm"] for g in groups.values() if not g["coupled"]),
            "length_p_mm": length_p, "length_n_mm": length_n,
            "skew_mm": abs(length_p - length_n), "problems": problems, "complete": not problems}


def net_loss(result: dict, freq_ghz: float, roughness_um: float = 0.0) -> dict:
    """Insertion loss of a :func:`net_impedance` / :func:`pair_impedance` result."""
    total = {"dielectric_db": 0.0, "conductor_db": 0.0}
    for g in result["segments"]:
        # One leg of a pair: its odd-mode impedance carries its own current.
        z0 = g["z0"] / 2 if "coupled" in g else g["z0"]
        per = loss_db_per_mm(z0, g["width"], g["delay_ps_per_mm"], g["loss_tangent"],
                             freq_ghz, roughness_um)
        total["dielectric_db"] += per["dielectric_db_per_mm"] * g["length_mm"]
        total["conductor_db"] += per["conductor_db_per_mm"] * g["length_mm"]
    return {"freq_ghz": freq_ghz, **total, "total_db": sum(total.values())}


def match_stackup(board: dict, house: str | None = None) -> str | None:
    """Give a board whose stackup lists fewer copper layers than it has the stackup of a bundled
    fab profile with that count (mutates ``board``). Returns what was done, or None.

    pcbnew's API can raise the copper count without rewriting the file's stackup: such a board
    read as 4 copper layers over F.Cu / one 1.53 mm core / B.Cu, and every In*.Cu role or figure
    was refused (#374). The house's own profile is preferred (jlcpcb -> jlc_4layer_7628)."""
    from services.ecad import stackup as stackup_mod

    stack = board.setdefault("stackup", {})
    count = int(stack.get("copper_layers") or 2)
    listed = [l for l in stack.get("layers") or [] if isinstance(l, dict)
              and l.get("type") == "copper"]
    if len(listed) == count:
        return None
    profiles = stackup_mod.profiles_for_layers(count)
    if not profiles:
        raise ValueError(f"the board has {count} copper layers but its stackup lists "
                         f"{len(listed)}, and no bundled fab profile builds {count}: enter the "
                         "layers with ecad_stackup_solve(profile={...})")
    prefix = (house or "").lower()[:3]
    profile = next((p for p in profiles if prefix and p["name"].startswith(prefix)), profiles[0])
    stack["layers"] = copy.deepcopy(profile["stackup_layers"])
    stack["thickness"] = round(sum(float(l.get("thickness") or 0) for l in stack["layers"]), 4)
    return (f"the stackup listed {len(listed)} copper layers for a {count}-layer board; it is "
            f"now {profile['name']}'s ({stack['thickness']:g} mm): correct its figures with "
            "layers={...} if your house's differ")


def set_specs(board: dict, layers: dict | None = None, layer_roles: dict | None = None,
              solder_mask: dict | bool | None = None, etch_mm: float | None = None,
              roughness_um: float | None = None) -> None:
    """Enter the fab's own material figures (mutates ``board``); ``ValueError`` on bad input."""
    stackup = board.get("stackup") or {}
    by_id = {l.get("id"): l for l in stackup.get("layers") or [] if isinstance(l, dict)}
    copper = [i for i, l in by_id.items() if l.get("type") == "copper"]

    def number(value, what, low=0.0, strict=True):
        if isinstance(value, bool) or not isinstance(value, (int, float)) or \
                not math.isfinite(value) or value < low or (strict and value == low):
            raise ValueError(f"{what} must be a number {'>' if strict else '>='} {low:g}, "
                             f"got {value!r}")
        return float(value)

    for name, values in (layers or {}).items():
        if name not in by_id:
            raise ValueError(f"no stackup layer {name!r}; this board has {list(by_id)}")
        allowed = {"thickness", "material"} | (set() if name in copper else {"er", "loss_tangent"})
        if not isinstance(values, dict) or set(values) - allowed:
            raise ValueError(f"layer {name!r} takes {sorted(allowed)}, got {values!r}")
        for key, value in values.items():
            by_id[name][key] = (str(value) if key == "material" else
                                number(value, f"{name} {key}", 1.0, False) if key == "er" else
                                number(value, f"{name} {key}", 0.0, key == "thickness"))
    if layers:
        stackup["thickness"] = round(sum(float(l.get("thickness") or 0) for l in by_id.values()), 4)
    rules = board.setdefault("rules", {})
    if layer_roles is not None:
        roles = {**(rules.get("layer_roles") or {}), **layer_roles}
        bad = {k: v for k, v in roles.items()
               if k not in copper or v not in ("signal", "plane_gnd", "plane_pwr")}
        if bad:
            raise ValueError(f"layer_roles maps {copper} to signal | plane_gnd | plane_pwr; "
                             f"bad: {bad}")
        rules["layer_roles"] = roles
    if solder_mask is not None:
        if isinstance(solder_mask, dict):
            if set(solder_mask) - set(DEFAULT_MASK):
                raise ValueError(f"solder_mask takes {sorted(DEFAULT_MASK)}, got {solder_mask!r}")
            for key, value in solder_mask.items():
                number(value, f"solder_mask {key}", 1.0 if key == "er" else 0.0,
                       key in ("thickness", "over_copper"))
        rules["solder_mask"] = ({**DEFAULT_MASK, **solder_mask} if isinstance(solder_mask, dict)
                                else dict(DEFAULT_MASK) if solder_mask else False)
    for key, value in (("etch_mm", etch_mm), ("roughness_um", roughness_um)):
        if value is not None:
            rules[key] = number(value, key, 0.0, False)


# ------------------------------------------------------------------ board-wide checks


def _v(rule, severity, locs, items, message) -> dict:
    return {"rule": rule, "severity": severity,
            "locs": [[float(x), float(y), str(layer)] for x, y, layer in locs],
            "items": sorted(str(i) for i in items), "message": message}


def check_targets(board: dict, pairs: list[tuple[str, str]]) -> tuple[list[dict], list[str], list[dict]]:
    """Impedance of every net whose class sets ``z0_target``: (violations, unchecked, rows)."""
    b, out, unchecked, rows = _Board(board), [], [], []
    mate = {n: pair for pair in pairs for n in pair}
    done: set = set()
    for net in sorted(b.net_class, key=str):
        entry = b.net_class[net]
        target = entry.get("z0_target")
        if target is None:
            rise = entry.get("rise_time_ps")
            if rise and b.tracks.get(net):
                length = sum(len(p) * e for p, _, e in map(_points, b.tracks[net]))
                if length * 6.5 > float(rise) / 6:       # ~6.5 ps/mm on FR-4
                    out.append(_v("si_uncontrolled", "warning", [], [net],
                                  f"net {net!r} is {length:.1f} mm long, electrically long for a "
                                  f"{float(rise):g} ps edge, but its class sets no z0_target"))
            continue
        diff = entry.get("z0_type") == "diff" or (entry.get("z0_type") is None
                                                  and entry.get("diff_gap") is not None)
        names = mate.get(net) if diff else (net,)
        if not names:
            unchecked.append(f"{net}: differential target but no _P/_N, +/- or P/N mate")
            continue
        if names in done:
            continue
        done.add(names)
        if any(not b.tracks.get(n) for n in names):
            unchecked.append(f"{'/'.join(names)}: impedance target set but not routed")
            continue
        tol = float(entry.get("z0_tol_pct") or 10.0)
        try:
            r = (pair_impedance(board, *names, float(target), tol, b) if diff else
                 net_impedance(board, net, float(target), tol, _index=b))
        except ValueError as e:
            unchecked.append(f"{'/'.join(names)}: {e}")
            continue
        unchecked += [f"{'/'.join(names)}: {p}" for p in r["problems"]]
        rows.append({"nets": list(names), "target": target, "z0": round(r["z0"], 1),
                     "z0_min": round(r["z0_min"], 1), "z0_max": round(r["z0_max"], 1),
                     "off_target_mm": round(r["off_target_mm"], 2),
                     "length_mm": round(r["length_mm"], 2), "ok": r["within_tolerance"]})
        if not r["within_tolerance"]:
            worst = max((g for g in r["segments"] if not g["ok"]), key=lambda g: abs(g["pct_error"]))
            out.append(_v("si_impedance", "warning", [], names,
                          f"{'/'.join(names)}: {r['off_target_mm']:.1f} of {r['length_mm']:.1f} mm "
                          f"misses {float(target):g} ohm +/-{tol:g}%; worst {worst['z0']:.1f} ohm on "
                          f"{worst['layer']} at {worst['width']:.3f} mm wide"))
    return out, unchecked, rows


def check_return_path(board: dict) -> tuple[list[dict], list[str]]:
    """Plane copper under every controlled or fast net, and a ground via beside layer changes."""
    b, out, unchecked = _Board(board), [], []
    if not b.zones:
        return out, (["return path: the board has no copper zones, so no reference plane exists "
                      "to check"] if any(e.get("z0_target") or e.get("rise_time_ps")
                                         for n, e in b.net_class.items() if b.tracks.get(n)) else [])
    ground_vias = np.asarray([v["at"][:2] for v in board.get("vias") or []
                              if str(v.get("net", "")).upper().lstrip("/") in
                              ("GND", "VSS", "AGND", "DGND", "PGND", "GNDA", "GNDD")],
                             float).reshape(-1, 2)
    for net in sorted(b.tracks):
        entry = b.net_class.get(net, {})
        if not (entry.get("z0_target") or entry.get("rise_time_ps")):
            continue
        used: dict[str, set] = {}
        for track in b.tracks[net]:
            points, _, each = _points(track, 0.1)
            if not len(points):
                continue
            layer = str(track.get("layer"))
            try:
                refs = b.references(layer, points)
            except NoReference as e:
                unchecked.append(f"return path {net}: {e}")
                continue
            # The nearest plane carries most of the return current.
            near = min(refs.values(), default=None,
                       key=lambda r: abs(b.index[r[0]] - b.index[layer]))
            if near is None or not b.zones.get(near[0]):
                unchecked.append(f"return path {net}: no zone under {layer}")
                continue
            used.setdefault(layer, set()).add(near[0])
            if near[0] in b.unfilled:
                unchecked.append(f"return path {net}: zones on {near[0]} are not filled "
                                 "(ecad_fill_zones)")
                continue
            missing = ~_inside(points, b.zones[near[0]])
            if len(b.holes):       # a via's own clearance hole is not a split
                d = np.hypot(*(points[:, None, :] - b.holes[None, :, :2]).transpose(2, 0, 1))
                missing &= ~(d < b.holes[:, 2] + 0.5).any(axis=1)
            runs = np.flatnonzero(np.diff(np.r_[0, missing.astype(int), 0]))
            for start, stop in zip(runs[::2], runs[1::2]):
                if (stop - start) * each < 0.2:
                    continue
                x, y = points[(start + stop) // 2]
                out.append(_v("si_return_path", "warning", [(x, y, layer)], [net, track.get("id")],
                              f"net {net!r} on {layer} runs {(stop - start) * each:.1f} mm with no "
                              f"copper under it on {near[0]}: the return current has to detour. "
                              "Route around the gap or close it"))
        if len({p for planes in used.values() for p in planes}) > 1:
            for via in board.get("vias") or []:
                if via.get("net") != net:
                    continue
                at = np.asarray(via["at"][:2], float)
                # 200 mil: TI SPRAAR7, high-speed interface layout guidelines.
                if not len(ground_vias) or np.hypot(*(ground_vias - at).T).min() > 5.08:
                    out.append(_v("si_return_via", "warning", [(at[0], at[1], "F.Cu")],
                                  [net, via.get("id")], f"net {net!r} changes reference plane at "
                                  f"via {via.get('id')} with no ground via within 5.08 mm"))
    return out, sorted(set(unchecked))


def check_crosstalk(board: dict, pairs: list[tuple[str, str]]) -> tuple[list[dict], list[str]]:
    """Near- and far-end noise each fast net puts on a parallel neighbour, for one aggressor."""
    b, out, unchecked = _Board(board), [], []
    mate = {a: c for p, n in pairs for a, c in ((p, n), (n, p))}
    samples: dict[str, list] = {}
    for net, tracks in b.tracks.items():
        for track in tracks:
            points, tangents, _ = _points(track)
            if len(points):
                samples.setdefault(str(track.get("layer")), []).append(
                    (net, float(track.get("width") or 0), points, tangents,
                     points.min(axis=0), points.max(axis=0)))
    for aggressor in sorted(b.tracks):
        entry = b.net_class.get(aggressor, {})
        rise = entry.get("rise_time_ps")
        if not rise:
            continue
        limit = float(entry.get("max_crosstalk") or 0.05)
        noise: dict[str, list] = {}
        for track in b.tracks[aggressor]:
            points, tangents, each = _points(track)
            if not len(points):
                continue
            layer, width = str(track.get("layer")), float(track.get("width") or 0)
            try:
                refs = b.references(layer, points)
                section = b.section(layer, refs) if refs else None
            except ValueError:
                section = None
            if section is None:
                unchecked.append(f"crosstalk from {aggressor}: no reference plane for {layer}")
                continue
            reach = 5 * sum(d[0] for d in section["below"]) + width
            low, high = points.min(axis=0) - reach, points.max(axis=0) + reach
            for net, other_width, other, _, lo, hi in samples.get(layer, []):
                if net in (aggressor, mate.get(aggressor)) or (hi < low).any() or (lo > high).any():
                    continue
                delta = other[None] - points[:, None]
                across = np.abs(delta[..., 0] * -tangents[:, 1:2] + delta[..., 1] * tangents[:, 0:1])
                along = np.abs(delta[..., 0] * tangents[:, 0:1] + delta[..., 1] * tangents[:, 1:2])
                across = np.where(along <= _STEP, across, np.inf).min(axis=1)
                gaps = across - (width + other_width) / 2
                beside = (gaps > 0) & (gaps < reach)
                if beside.any():
                    gap = _snap(float(np.median(gaps[beside])))
                    r = solve((width, other_width), gap, **section)
                    noise.setdefault(net, []).append((beside.sum() * each, gap, r, layer))
        for victim, runs in sorted(noise.items()):
            near = far = 0.0
            for length, _, r, _ in runs:
                delay = length * r["delay_ps_per_mm"]
                near = max(near, abs(r["kb"]) * min(1.0, 2 * delay / float(rise)))
                far += r["kf"] * delay / float(rise)
            worst = max(near, min(abs(far), 1.0))
            if worst > limit:
                length = sum(run[0] for run in runs)
                gap = min(run[1] for run in runs)
                out.append(_v("si_crosstalk", "warning", [], [aggressor, victim],
                              f"{aggressor!r} puts about {100 * near:.1f}% near-end and "
                              f"{100 * min(abs(far), 1.0):.1f}% far-end noise on {victim!r} "
                              f"({length:.1f} mm in parallel, {gap:.2f} mm apart, {float(rise):g} ps "
                              f"edge); limit {100 * limit:g}%. Space them out or shorten the run"))
    return out, sorted(set(unchecked))

"""Display geometry plan for a routed harness: jackets, breakout leads and connector housings.

``plan_geometry`` turns a routed harness (``services.harness.model``) into a list of bodies
that ``harness_build_geometry`` sweeps or extrudes in the document:

* ``jacket``: one tube per routed segment at its bundle OD. A segment that carries several
  wires is a jacketed bundle; a single-wire segment is that wire, in its colour.
* ``lead``: at every connector end of a segment the bundle stops ``breakout_mm`` short of
  the connector and each wire fans out to its own cavity in its own colour.
* ``housing``: a nominal connector housing envelope, drawn only when the connector has a
  pitch. Its size follows the pitch (see ``housing_envelope``); it is not a datasheet body.

Cavity positions follow one convention (contract ``aicad.harness/1`` amendment
2026-12-21): pins run along ``row = unit(up x normal)``, centred on the frame origin, at the
connector pitch; with ``rows`` > 1 cavity ``k`` (0-based) sits in column ``k // rows`` and
row ``k % rows``, rows offset along ``up``. Everything is world mm. Pure Python: no engine.
"""
from __future__ import annotations

import math
import re
from typing import Any, Optional

from services.harness import model as M

#: IEC 60757 colour codes and common names, as display RGB (0..1). Approximate swatches for
#: rendering only; they say nothing about the insulation pigment.
WIRE_COLORS: "dict[str, tuple]" = {
    "black": (0.08, 0.08, 0.09), "brown": (0.45, 0.26, 0.12), "red": (0.80, 0.10, 0.10),
    "orange": (0.95, 0.50, 0.08), "yellow": (0.95, 0.82, 0.10), "green": (0.10, 0.60, 0.20),
    "blue": (0.10, 0.32, 0.85), "violet": (0.52, 0.22, 0.72), "grey": (0.55, 0.55, 0.57),
    "white": (0.93, 0.93, 0.92), "pink": (0.97, 0.55, 0.70), "turquoise": (0.10, 0.72, 0.72),
    "gold": (0.83, 0.66, 0.22), "silver": (0.75, 0.75, 0.78),
    "green_yellow": (0.55, 0.75, 0.12), "natural": (0.90, 0.86, 0.76),
}
_COLOR_ALIASES = {
    "bk": "black", "blk": "black", "bn": "brown", "brn": "brown", "rd": "red", "og": "orange",
    "org": "orange", "ye": "yellow", "yel": "yellow", "gn": "green", "grn": "green", "bu": "blue",
    "blu": "blue", "vt": "violet", "purple": "violet", "pu": "violet", "gy": "grey",
    "gray": "grey", "wh": "white", "wht": "white", "pk": "pink", "tq": "turquoise",
    "gd": "gold", "sr": "silver", "gnye": "green_yellow", "green_yellow": "green_yellow",
    "greenyellow": "green_yellow", "yellow_green": "green_yellow", "nat": "natural",
}
DEFAULT_JACKET = "black"
HOUSING_COLOR = WIRE_COLORS["natural"]
UNKNOWN_WIRE_COLOR = (0.62, 0.62, 0.64)


def wire_rgb(color: Any) -> "Optional[tuple]":
    """Display RGB for a wire colour: an IEC 60757 code or name, ``#rrggbb``, or ``[r,g,b]``.

    A striped colour (``"WH/RD"``, ``"white-red"``) renders as its base colour. ``None`` when
    the colour is missing or unrecognised.
    """
    if color is None:
        return None
    if isinstance(color, (list, tuple)) and len(color) == 3:
        try:
            rgb = tuple(float(c) for c in color)
        except (TypeError, ValueError):
            return None
        return rgb if all(0.0 <= c <= 1.0 for c in rgb) else None
    text = str(color).strip().lower()
    hexed = re.fullmatch(r"#([0-9a-f]{6})", text)
    if hexed:
        v = hexed.group(1)
        return tuple(int(v[i:i + 2], 16) / 255.0 for i in (0, 2, 4))
    key = re.sub(r"[^a-z]+", "_", text).strip("_")
    for candidate in (key, key.replace("_", "")):
        name = _COLOR_ALIASES.get(candidate, candidate)
        if name in WIRE_COLORS:
            return WIRE_COLORS[name]
    base = re.split(r"[/\-_\s,+]+", text)[0]
    name = _COLOR_ALIASES.get(base, base)
    return WIRE_COLORS.get(name)


def _row_axis(conn: dict) -> list:
    f = conn["frame"]
    return M.vunit(M.vcross(f["up"], f["normal"]), "connector row axis")


def _grid(conn: dict) -> "tuple[int, int]":
    rows = max(1, int(conn.get("rows") or 1))
    return rows, max(1, math.ceil(int(conn["pins"]) / rows))


def cavity_points(conn: dict) -> "dict[str, list]":
    """World position of every cavity; all at the frame origin when the pitch is unknown."""
    origin, up = conn["frame"]["origin"], conn["frame"]["up"]
    pitch = conn.get("pitch_mm")
    if not pitch:
        return {c["pin"]: list(origin) for c in conn["cavities"]}
    row = _row_axis(conn)
    rows, cols = _grid(conn)
    out = {}
    for k, cav in enumerate(conn["cavities"]):
        col, r = divmod(k, rows)
        du, dv = (col - (cols - 1) / 2) * pitch, (r - (rows - 1) / 2) * pitch
        out[cav["pin"]] = M.vadd(origin, M.vadd(M.vscale(row, du), M.vscale(up, dv)))
    return out


def housing_envelope(conn: dict) -> "Optional[dict]":
    """Nominal housing box behind the exit face, or None without a pitch.

    Width (along the pin row) is ``(columns + 1) * pitch``, height (along ``up``)
    ``(rows + 1) * pitch`` and depth (along ``-normal`` from the origin) ``3 * pitch``: for a
    six-way 1.5 mm JST ZH that is 10.5 x 3.0 x 4.5 mm, close to the catalogue housing, but for
    other families it is only an envelope of the right scale. A connector placed on a board
    footprint is at least as deep as its height above the board.
    """
    pitch = conn.get("pitch_mm")
    if not pitch:
        return None
    rows, cols = _grid(conn)
    # A connector placed on a board footprint fills the space down to the board.
    mount = float((conn.get("footprint") or {}).get("height_mm") or 0.0)
    return {"origin": list(conn["frame"]["origin"]), "normal": list(conn["frame"]["normal"]),
            "x_dir": _row_axis(conn), "width_mm": (cols + 1) * pitch,
            "height_mm": (rows + 1) * pitch, "depth_mm": max(3 * pitch, mount)}


def _trim(path: list, start: float, end: float) -> list:
    """``path`` without its first ``start`` and last ``end`` mm."""
    total = M.polyline_length(path)
    a, ia = M.point_at_distance(path, start)
    b, ib = M.point_at_distance(path, total - end)
    return M.dedupe_path([a] + [list(p) for p in path[ia + 1:ib + 1]] + [b], 1e-6)


def _perp_basis(t: list) -> "tuple[list, list]":
    ref = [1.0, 0.0, 0.0] if abs(t[0]) < 0.9 else [0.0, 1.0, 0.0]
    u = M.vunit(M.vsub(ref, M.vscale(t, M.vdot(ref, t))))
    return u, M.vcross(t, u)


def _slots(n: int, wire_od: float, bundle_od: float) -> "list[tuple[float, float]]":
    """(radius, angle) packing slots for n wires inside a bundle cross-section."""
    if n == 1:
        return [(0.0, 0.0)]
    if n <= 6:
        r = wire_od / (2 * math.sin(math.pi / n))
        slots = [(r, 2 * math.pi * k / n) for k in range(n)]
    else:
        slots, ring = [(0.0, 0.0)], 1
        while len(slots) < n:
            count = 6 * ring
            slots += [(ring * wire_od, 2 * math.pi * k / count) for k in range(count)]
            ring += 1
        slots = slots[:n]
    outer = max(r for r, _ in slots)
    room = max(0.0, (bundle_od - wire_od) / 2)
    scale = min(1.0, room / outer) if outer > 0 else 1.0
    return [(r * scale, a) for r, a in slots]


def _bezier(p0: list, d0: list, p3: list, d3: list, samples: int = 12) -> list:
    k = 0.45 * M.vdist(p0, p3)
    p1, p2 = M.vadd(p0, M.vscale(d0, k)), M.vsub(p3, M.vscale(d3, k))
    pts = []
    for i in range(samples + 1):
        s = i / samples
        a, b, c, d = (1 - s) ** 3, 3 * s * (1 - s) ** 2, 3 * s * s * (1 - s), s ** 3
        pts.append([a * p0[j] + b * p1[j] + c * p2[j] + d * p3[j] for j in range(3)])
    return pts


def plan_geometry(h: dict, breakout_mm: Optional[float] = None,
                  jacket_color: Any = DEFAULT_JACKET) -> dict:
    """Bodies to build for a routed harness (after ``model.recompute_derived``).

    ``breakout_mm`` is how far the jacket stops short of each connector; by default
    ``max(6, 3 x bundle OD)``, capped at 40 % of the segment so a jacket always remains.
    Returns ``{"bodies": [...], "warnings": [...], "options": {...}}``; each body has
    ``kind`` (``jacket`` | ``lead`` | ``housing``), ``name``, ``color`` (RGB) and either
    ``path`` + ``od_mm`` or ``box``.
    """
    if breakout_mm is not None and (not math.isfinite(float(breakout_mm)) or float(breakout_mm) < 0):
        raise M.HarnessError("bad_breakout", f"breakout_mm must be >= 0; got {breakout_mm!r}")
    jacket_rgb = wire_rgb(jacket_color)
    if jacket_rgb is None:
        raise M.HarnessError("bad_color", f"unrecognised jacket_color {jacket_color!r}",
                             hint="use an IEC 60757 code or name (BK, black), #rrggbb or [r,g,b]")
    wires = {w["id"]: w for w in h["wires"]}
    conns = {c["id"]: c for c in h["connectors"]}
    cavities = {cid: cavity_points(c) for cid, c in conns.items()}
    bodies: list = []
    warnings: list = []
    unknown = sorted({w["id"] for w in h["wires"] if wire_rgb(w.get("color")) is None})
    if unknown:
        warnings.append(f"wires without a recognised colour render grey: {', '.join(unknown)}")
    pitchless = sorted(c["ref"] for c in conns.values() if not c.get("pitch_mm"))
    if pitchless:
        warnings.append("no pitch, so no housing is drawn and the leads meet at the frame "
                        f"origin: {', '.join(pitchless)}")
    drawn = [c for c in conns.values() if c.get("pitch_mm")]
    if drawn:
        warnings.append("connector housings are nominal envelopes sized from the pitch, not "
                        "datasheet bodies")
    for s in h["segments"]:
        members = [wires[w] for w in s.get("wires") or [] if w in wires]
        if not members:
            continue
        path, od = [list(p) for p in s["path"]], float(s["od_mm"])
        length = M.polyline_length(path)
        want = float(breakout_mm) if breakout_mm is not None else max(6.0, 3.0 * od)
        ends = {}
        for side, node_id in (("a", s["a"]), ("b", s["b"])):
            if node_id in conns:
                ends[side] = min(want, 0.4 * length)
        jacket = _trim(path, ends.get("a", 0.0), ends.get("b", 0.0))
        single = len(members) == 1
        rgb = (wire_rgb(members[0].get("color")) or UNKNOWN_WIRE_COLOR) if single else jacket_rgb
        bodies.append({"kind": "jacket", "name": s["id"], "segment": s["id"], "path": jacket,
                       "od_mm": od, "wires": [w["id"] for w in members], "color": list(rgb)})
        for side, cut in ends.items():
            node_id = s[side]
            conn = conns[node_id]
            exit_dir = M.vunit(M.connector_exit_dir(conn))
            end = jacket[0] if side == "a" else jacket[-1]
            inward = M.vunit(M.vsub(jacket[1], jacket[0]) if side == "a"
                             else M.vsub(jacket[-2], jacket[-1]))
            u, v = _perp_basis(inward)
            # Wires take packing slots in the angular order of their cavities, so leads from
            # neighbouring pins stay neighbours in the bundle.
            pins = []
            for w in members:
                ep = w["from"] if w["from"]["connector"] == node_id else w["to"]
                if ep["connector"] != node_id:
                    continue
                c = cavities[node_id][ep["pin"]]
                rel = M.vsub(c, end)
                pins.append((math.atan2(M.vdot(rel, v), M.vdot(rel, u)), w, c))
            pins.sort(key=lambda item: item[0])
            wire_od = max(float(w["insulation_od_mm"]) for w in members)
            slots = _slots(len(pins), wire_od, od)
            phase = pins[0][0] if pins else 0.0
            for (angle, w, c), (radius, slot) in zip(pins, slots):
                q = M.vadd(end, M.vadd(M.vscale(u, radius * math.cos(phase + slot)),
                                       M.vscale(v, radius * math.sin(phase + slot))))
                start = M.vsub(c, M.vscale(exit_dir, 0.5))
                lead = _bezier(start, exit_dir, q, inward) + [M.vadd(q, M.vscale(inward, 0.5 * od))]
                bodies.append({"kind": "lead", "name": f"{w['id']}_{conn['ref']}",
                               "wire": w["id"], "connector": node_id, "segment": s["id"],
                               "path": M.dedupe_path(lead, 1e-6),
                               "od_mm": float(w["insulation_od_mm"]),
                               "color": list(wire_rgb(w.get("color")) or UNKNOWN_WIRE_COLOR)})
            if cut < want - 1e-9:
                warnings.append(f"segment {s['id']} is short: breakout at {conn['ref']} "
                                f"reduced to {cut:.2f} mm")
    for conn in drawn:
        bodies.append({"kind": "housing", "name": conn["ref"], "connector": conn["id"],
                       "box": housing_envelope(conn), "color": list(HOUSING_COLOR)})
    return {"bodies": bodies, "warnings": warnings,
            "options": {"breakout_mm": breakout_mm, "jacket_color": list(jacket_rgb)}}

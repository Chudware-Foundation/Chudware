"""Raster views of a board document (aicad.pcb/1) for the agent and the user.

Pure Python over the board JSON (Pillow), so it works wherever the services run,
with or without KiCad. Views:

  top     F.Cu under the solder mask, exposed pads, drills, F.SilkS and reference designators
  bottom  the same for B.Cu / B.SilkS, mirrored as seen from below the board
  copper  every copper layer overlaid in its own colour, with a legend, to check routing
  iso     a pseudo-3D view: the top rendering on the board's top face, the board edge at the
          stackup thickness and extruded component envelopes (courtyard box, heuristic height)

``render_board(doc)`` gives the 2x2 grid (A top, B bottom, C iso, D copper); ``view=`` gives one.
Every footprint/pad frame goes through ``schema.pad_world`` (contracts/ecad/pcb_schema.md v4).
Drawing is supersampled and downscaled; canvases are capped, so a large board costs the same
memory as a small one.
"""
from __future__ import annotations

import functools
import threading
import math
import os
from dataclasses import dataclass, field
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw, ImageFont

from services.ecad import schema

VIEWS = ("top", "bottom", "iso", "copper")
VIEW_TITLES = {
    "top": "Top: F.Cu + F.SilkS",
    "bottom": "Bottom: B.Cu + B.SilkS (seen from below)",
    "iso": "3D iso (component envelopes)",
    "copper": "Copper layers overlaid",
}

TILE = (640, 480)          # grid tile; a single view is twice this
BASE_SS = 2                # supersampling factor
SS = BASE_SS               # the factor of the render in progress (render_view sets it)
_RENDER_LOCK = threading.Lock()
_MAX_SS_PIXELS = 5_000_000  # cap on one supersampled canvas

_BG = (30, 31, 34)
_SUBSTRATE = (24, 84, 46)
_MASKED_CU = (46, 128, 70)
_PAD = (214, 172, 70)
_SILK = (238, 238, 232)
_EDGE = (226, 200, 90)
_HOLE = (18, 18, 20)
_FR4_EDGE = (150, 140, 96)
_TEXT = (230, 230, 230)
_LAYER_COLOURS = {"F.Cu": (220, 60, 60), "B.Cu": (70, 110, 235)}
_INNER_COLOURS = [(210, 200, 40), (60, 200, 120), (200, 90, 210), (60, 200, 210),
                  (230, 140, 40), (150, 150, 150)]


# ---------------------------------------------------------------- geometry helpers


def _f(v, default=0.0) -> float:
    try:
        return float(v)
    except (TypeError, ValueError):
        return default


def _xy(p) -> tuple[float, float] | None:
    if isinstance(p, (list, tuple)) and len(p) >= 2:
        return (_f(p[0]), _f(p[1]))
    return None


def _arc_points(g: dict, n_per_rad: float = 8.0) -> list[tuple[float, float]]:
    """Points of an arc given as center/radius/a0/a1 (degrees) or as p1/mid/p2."""
    center = _xy(g.get("center"))
    p1, mid, p2 = _xy(g.get("p1")), _xy(g.get("mid")), _xy(g.get("p2"))
    if center is None and p1 and mid and p2:
        (x1, y1), (x2, y2), (x3, y3) = p1, mid, p2
        d = 2.0 * (x1 * (y2 - y3) + x2 * (y3 - y1) + x3 * (y1 - y2))
        if abs(d) < 1e-12:
            return [p1, mid, p2]
        q1, q2, q3 = x1 * x1 + y1 * y1, x2 * x2 + y2 * y2, x3 * x3 + y3 * y3
        cx = (q1 * (y2 - y3) + q2 * (y3 - y1) + q3 * (y1 - y2)) / d
        cy = (q1 * (x3 - x2) + q2 * (x1 - x3) + q3 * (x2 - x1)) / d
        a0 = math.atan2(y1 - cy, x1 - cx)
        am = math.atan2(y2 - cy, x2 - cx)
        a1 = math.atan2(y3 - cy, x3 - cx)
        # sweep through the middle point
        sweep = (a1 - a0) % (2 * math.pi)
        if (am - a0) % (2 * math.pi) > sweep:
            sweep -= 2 * math.pi
        r = math.hypot(x1 - cx, y1 - cy)
        steps = max(4, int(abs(sweep) * n_per_rad))
        return [(cx + r * math.cos(a0 + sweep * i / steps),
                 cy + r * math.sin(a0 + sweep * i / steps)) for i in range(steps + 1)]
    if center is None:
        return [p for p in (p1, p2) if p]
    cx, cy = center
    r = _f(g.get("radius"))
    if r <= 0 and p1:
        r = math.hypot(p1[0] - cx, p1[1] - cy)
    if "a0" in g and "a1" in g:
        a0, a1 = math.radians(_f(g["a0"])), math.radians(_f(g["a1"]))
    elif p1 and p2:
        a0 = math.atan2(p1[1] - cy, p1[0] - cx)
        a1 = math.atan2(p2[1] - cy, p2[0] - cx)
    else:
        return []
    steps = max(4, int(abs(a1 - a0) * n_per_rad))
    return [(cx + r * math.cos(a0 + (a1 - a0) * i / steps),
             cy + r * math.sin(a0 + (a1 - a0) * i / steps)) for i in range(steps + 1)]


def _circle_points(c, r, n=48):
    return [(c[0] + r * math.cos(2 * math.pi * i / n), c[1] + r * math.sin(2 * math.pi * i / n))
            for i in range(n)]


def _shape_polyline(g: dict) -> tuple[list[tuple[float, float]], bool]:
    """(points, closed) of an outline/graphic shape in its own frame."""
    t = g.get("type") or g.get("kind")
    if t == "line":
        pts = [p for p in (_xy(g.get("p1")), _xy(g.get("p2"))) if p]
        return pts, False
    if t == "rect":
        a, b = _xy(g.get("p1")), _xy(g.get("p2"))
        if not (a and b):
            return [], False
        return [a, (b[0], a[1]), b, (a[0], b[1])], True
    if t == "circle":
        c = _xy(g.get("center"))
        return (_circle_points(c, _f(g.get("radius"))), True) if c else ([], False)
    if t == "arc":
        return _arc_points(g), False
    if t in ("polygon", "poly", "polyline"):
        pts = [p for p in (_xy(q) for q in g.get("pts") or g.get("points") or []) if p]
        return pts, t != "polyline"
    return [], False


def _outline_loops(board: dict) -> list[list[tuple[float, float]]]:
    """Closed loops of the Edge.Cuts outline: chained lines/arcs, plus closed shapes."""
    shapes = ((board.get("outline") or {}).get("shapes")) or []
    loops: list[list[tuple[float, float]]] = []
    open_parts: list[list[tuple[float, float]]] = []
    for g in shapes:
        pts, closed = _shape_polyline(g)
        if len(pts) < 2:
            continue
        (loops if closed else open_parts).append(list(pts))
    tol = 0.02
    def near(a, b):
        return abs(a[0] - b[0]) <= tol and abs(a[1] - b[1]) <= tol
    while open_parts:
        chain = open_parts.pop(0)
        grown = True
        while grown and not near(chain[0], chain[-1]):
            grown = False
            for i, part in enumerate(open_parts):
                if near(chain[-1], part[0]):
                    chain += part[1:]
                elif near(chain[-1], part[-1]):
                    chain += part[-2::-1]
                elif near(chain[0], part[-1]):
                    chain = part[:-1] + chain
                elif near(chain[0], part[0]):
                    chain = part[:0:-1] + chain
                else:
                    continue
                open_parts.pop(i)
                grown = True
                break
        if len(chain) >= 3:
            loops.append(chain)
    return loops


def _fp_world(fp: dict, p) -> tuple[float, float]:
    """Footprint-local point -> board, through the schema's footprint frame."""
    return schema.pad_world(fp, {"pos": [float(p[0]), float(p[1])]})


def _pad_polygon(fp: dict, pad: dict, grow: float = 0.0) -> list[tuple[float, float]]:
    """Pad outline in board coordinates (rounded shapes as polygons)."""
    size = [_f(v) for v in (pad.get("size") or [0.5])]
    w = size[0] + 2 * grow
    h = (size[1] if len(size) > 1 else size[0]) + 2 * grow
    shape = pad.get("shape") or "rect"
    if shape == "circle":
        w = h = max(w, h)
    hw, hh = w / 2.0, h / 2.0
    if shape in ("circle", "oval"):
        r = min(hw, hh)
        local = _rounded_rect(hw, hh, r)
    elif shape == "roundrect":
        ratio = _f(pad.get("roundrect_ratio"), 0.25)
        local = _rounded_rect(hw, hh, min(hw, hh) * 2 * min(max(ratio, 0.0), 0.5))
    else:
        local = [(-hw, -hh), (hw, -hh), (hw, hh), (-hw, hh)]
    pa = math.radians(_f(pad.get("angle")))
    c, s = math.cos(pa), math.sin(pa)
    px, py = _f(pad["pos"][0]), _f(pad["pos"][1])
    return [_fp_world(fp, (px + x * c - y * s, py + x * s + y * c)) for x, y in local]


def _rounded_rect(hw: float, hh: float, r: float, n: int = 6) -> list[tuple[float, float]]:
    if r <= 1e-9:
        return [(-hw, -hh), (hw, -hh), (hw, hh), (-hw, hh)]
    pts = []
    for cx, cy, a0 in ((hw - r, -hh + r, -90), (hw - r, hh - r, 0),
                       (-hw + r, hh - r, 90), (-hw + r, -hh + r, 180)):
        for i in range(n + 1):
            a = math.radians(a0 + 90.0 * i / n)
            pts.append((cx + r * math.cos(a), cy + r * math.sin(a)))
    return pts


def copper_ids(board: dict) -> list[str]:
    n = int(_f((board.get("stackup") or {}).get("copper_layers"), 2) or 2)
    return schema.copper_layer_ids(n)


def _pad_copper(pad: dict, cu: list[str]) -> list[str]:
    if pad.get("type") == "np_tht":
        return []
    layers = [str(x) for x in pad.get("layers") or []]
    if "*.Cu" in layers:
        return list(cu)
    out = [x for x in cu if x in layers]
    if "F&B.Cu" in layers:
        out = sorted(set(out) | {cu[0], cu[-1]}, key=cu.index)
    if not out and pad.get("type") in ("tht", "connector") and pad.get("drill"):
        out = list(cu)
    return out


def _side_of(layer: str) -> str:
    return "B" if str(layer).startswith("B.") else "F"


# ---------------------------------------------------------------- canvas


@dataclass
class _Frame:
    """Board mm -> canvas pixel mapping for a 2D view."""
    x0: float
    y1: float
    scale: float
    mirror: bool
    width: int
    height: int
    ox: float = 0.0
    oy: float = 0.0
    xspan: float = 0.0

    def px(self, p) -> tuple[float, float]:
        x = (self.xspan - (p[0] - self.x0)) if self.mirror else (p[0] - self.x0)
        return (self.ox + x * self.scale, self.oy + (self.y1 - p[1]) * self.scale)

    def pts(self, pts) -> list[tuple[float, float]]:
        return [self.px(p) for p in pts]


def board_bounds(board: dict) -> tuple[float, float, float, float]:
    xs: list[float] = []
    ys: list[float] = []
    for loop in _outline_loops(board):
        for x, y in loop:
            xs.append(x)
            ys.append(y)
    if not xs:
        for fp in board.get("footprints") or []:
            for pad in fp.get("pads") or []:
                for x, y in _pad_polygon(fp, pad):
                    xs.append(x)
                    ys.append(y)
        for t in board.get("tracks") or []:
            for k in ("p1", "p2"):
                p = _xy(t.get(k))
                if p:
                    xs.append(p[0])
                    ys.append(p[1])
        for z in board.get("zones") or []:
            for p in z.get("polygon") or []:
                q = _xy(p)
                if q:
                    xs.append(q[0])
                    ys.append(q[1])
    if not xs:
        return (0.0, 0.0, 10.0, 10.0)
    return (min(xs), min(ys), max(xs), max(ys))


def _fit_frame(bounds, size, mirror: bool, margin_px: tuple[int, int, int, int]) -> _Frame:
    """margin_px = (left, top, right, bottom) in canvas pixels."""
    x0, y0, x1, y1 = bounds
    w, h = size
    span_x, span_y = max(x1 - x0, 1e-3), max(y1 - y0, 1e-3)
    avail_w = w - margin_px[0] - margin_px[2]
    avail_h = h - margin_px[1] - margin_px[3]
    scale = min(avail_w / span_x, avail_h / span_y)
    ox = margin_px[0] + (avail_w - span_x * scale) / 2.0
    oy = margin_px[1] + (avail_h - span_y * scale) / 2.0
    return _Frame(x0=x0, y1=y1, scale=scale, mirror=mirror, width=w, height=h, ox=ox, oy=oy,
                  xspan=span_x)


@functools.lru_cache(maxsize=64)
def _font(size: int, weight="Regular"):
    paths = ["/usr/share/fonts/liberation-sans-fonts/LiberationSans-Regular.ttf",
             "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
             "/usr/share/fonts/dejavu/DejaVuSans.ttf",
             "/usr/share/fonts/google-noto/NotoSans-Regular.ttf",
             "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf"]
    if os.name == "nt":
        paths.insert(0, str(Path(os.environ.get("WINDIR", r"C:\Windows")) / "Fonts" / "arial.ttf"))
    # Prefer the same type used in the desktop application, also in headless previews.
    paths.insert(0, str(Path(__file__).resolve().parents[2] / "assets" / "fonts" / f"Rubik-{weight}.ttf"))
    for p in paths:
        try:
            return ImageFont.truetype(p, size)
        except Exception:  # noqa: BLE001
            continue
    try:
        return ImageFont.load_default(size=size)
    except Exception:  # noqa: BLE001
        return ImageFont.load_default()


def _stroke(draw: ImageDraw.ImageDraw, pts, width_px: float, fill) -> None:
    """A polyline with round caps and joins."""
    if not pts:
        return
    w = max(1, int(round(width_px)))
    if len(pts) >= 2:
        draw.line(pts, fill=fill, width=w, joint="curve")
    r = width_px / 2.0
    if r >= 1.0:
        for x, y in (pts[0], pts[-1]):
            draw.ellipse((x - r, y - r, x + r, y + r), fill=fill)


def _disc(draw, c, r_px: float, fill) -> None:
    r = max(r_px, 0.5)
    draw.ellipse((c[0] - r, c[1] - r, c[0] + r, c[1] + r), fill=fill)


# ---------------------------------------------------------------- layer painting


def _paint_copper(draw: ImageDraw.ImageDraw, board: dict, fr: _Frame, layer: str,
                  cu: list[str], *, zones: bool = True, fill=255, pads_only=False) -> None:
    """Copper on one layer into a mask (or colour) image."""
    s = fr.scale
    if zones and not pads_only:
        for z in board.get("zones") or []:
            if z.get("layer") != layer:
                continue
            for poly in z.get("filled_polys") or []:
                pts = [p for p in (_xy(q) for q in poly) if p]
                if len(pts) >= 3:
                    draw.polygon(fr.pts(pts), fill=fill)
    if not pads_only:
        for t in board.get("tracks") or []:
            if t.get("layer") != layer:
                continue
            w = _f(t.get("width"), 0.25) * s
            if t.get("kind") == "arc":
                pts = _arc_points(t)
            else:
                pts = [p for p in (_xy(t.get("p1")), _xy(t.get("p2"))) if p]
            _stroke(draw, fr.pts(pts), w, fill)
        for v in board.get("vias") or []:
            at = _xy(v.get("at"))
            if at and layer in schema.via_copper_layers(v, cu):
                _disc(draw, fr.px(at), _f(v.get("diameter"), 0.6) * s / 2.0, fill)
    for fp in board.get("footprints") or []:
        for pad in fp.get("pads") or []:
            if layer in _pad_copper(pad, cu) and pad.get("pos") is not None:
                draw.polygon(fr.pts(_pad_polygon(fp, pad)), fill=fill)


def _paint_holes(draw, board: dict, fr: _Frame, fill) -> None:
    s = fr.scale
    for fp in board.get("footprints") or []:
        for pad in fp.get("pads") or []:
            d = pad.get("drill")
            if not isinstance(d, dict) or pad.get("pos") is None:
                continue
            dia = _f(d.get("diameter"))
            if dia <= 0:
                continue
            off = d.get("offset") or [0, 0]
            px, py = _f(pad["pos"][0]) + _f(off[0]), _f(pad["pos"][1]) + _f(off[1])
            if d.get("shape") == "oval" and _f(d.get("width")) > 0:
                slot = {"pos": [px, py], "angle": pad.get("angle"),
                        "size": [dia, _f(d.get("width"))], "shape": "oval"}
                draw.polygon(fr.pts(_pad_polygon(fp, slot)), fill=fill)
            else:
                _disc(draw, fr.px(_fp_world(fp, (px, py))), dia * s / 2.0, fill)
    for v in board.get("vias") or []:
        at = _xy(v.get("at"))
        if at:
            _disc(draw, fr.px(at), _f(v.get("drill"), 0.3) * s / 2.0, fill)


def _graphics_on(board: dict, layer: str):
    """(points_in_board_frame, closed, graphic, footprint|None) on `layer`."""
    for g in board.get("graphics") or []:
        if g.get("layer") == layer:
            pts, closed = _shape_polyline(g)
            yield pts, closed, g, None
    for fp in board.get("footprints") or []:
        for g in fp.get("graphics") or []:
            if g.get("layer") != layer:
                continue
            pts, closed = _shape_polyline(g)
            yield [_fp_world(fp, p) for p in pts], closed, g, fp


def _paint_silk(img: Image.Image, board: dict, fr: _Frame, side: str) -> None:
    draw = ImageDraw.Draw(img)
    layer = f"{side}.SilkS"
    s = fr.scale
    for pts, closed, g, fp in _graphics_on(board, layer):
        if (g.get("type") or g.get("kind")) == "text":
            continue
        if len(pts) < 2:
            continue
        w = max(_f(g.get("width"), 0.12), 0.1) * s
        if closed and g.get("fill") in (True, "solid", "yes"):
            draw.polygon(fr.pts(pts), fill=_SILK)
        _stroke(draw, fr.pts(pts + ([pts[0]] if closed else [])), w, _SILK)


def _box(points):
    xs, ys = zip(*points)
    return min(xs), min(ys), max(xs), max(ys)


def _on_side(board, side):
    for fp in board.get("footprints") or []:
        ref = str(fp.get("ref") or "")
        if ref and not ref.startswith("#") and (fp.get("side") or "top") == side:
            yield fp


def _repeat_groups(board, side):
    """Identical numbered pad patterns in the same orientation, irrespective of nets."""
    groups = {}
    for fp in _on_side(board, side):
        pads = fp.get("pads") or []
        if not pads or not all(_xy(p.get("pos")) for p in pads):
            continue
        signature = tuple((str(p.get("number")), tuple(p["pos"]), tuple(p.get("size") or []),
                           p.get("shape"), _f(p.get("angle")), p.get("roundrect_ratio"),
                           str(p.get("drill")), tuple(p.get("layers") or [])) for p in pads)
        key = (fp.get("fpid"), str(fp["ref"]).rstrip("0123456789"), _f(fp.get("angle")) % 360,
               signature)
        groups.setdefault(key, []).append(fp)
    # Rank by the number of repeated pads, capping the weight of large packages.
    return sorted((g for g in groups.values() if len(g) >= 3),
                  key=lambda g: (-len(g) * min(16, len(g[0]["pads"])), str(g[0]["ref"])))


def _board_frame(board, view, canvas, ss):
    """Reserve only unused letterbox space. Keep the overview's full scale."""
    w, h = canvas
    fr = _fit_frame(board_bounds(board), canvas, view == "bottom",
                    (12 * ss, 34 * ss, 12 * ss, 30 * ss))
    if view not in ("top", "bottom") or w < 900 * ss or h < 600 * ss:
        return fr, []
    below = int(2 * (fr.oy - 34 * ss)) - 54 * ss
    right = int(2 * (fr.ox - 12 * ss)) - 54 * ss
    if below < 180 * ss and right < 300 * ss:
        return fr, []
    groups = _repeat_groups(board, view)[:3]
    if not groups:
        return fr, []
    cards = []
    if below >= 180 * ss:
        height = min(300 * ss, below)
        fr.oy -= height / 2
        width = (w - 24 * ss) // len(groups)
        for i, group in enumerate(groups):
            cards.append((group, (12 * ss + i * width, h - 40 * ss - height, width - 8 * ss, height)))
    else:
        width = min(400 * ss, right)
        fr.ox -= width / 2
        height = (h - 80 * ss) // len(groups)
        for i, group in enumerate(groups):
            cards.append((group, (w - 12 * ss - width, 36 * ss + i * height, width, height - 8 * ss)))
    return fr, cards


def _place_label(ink, owner, font, text, gap, *, outward=False):
    """Reserve measured ink and a short straight leader, or defer until a closer view."""
    x0, y0, x1, y1 = owner
    if x0 < 0 or y0 < 0 or x1 >= ink.width or y1 >= ink.height:
        return None
    cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
    l, t, r, b = font.getbbox(text)
    w, h = r - l + 8 * SS, b - t + 6 * SS
    positions = [(cx - w/2, y0 - gap - h, cx, y0), (cx - w/2, y1 + gap, cx, y1),
                 (x1 + gap, cy - h/2, x1, cy), (x0 - gap - w, cy - h/2, x0, cy)]
    if outward:
        # Point away from the package centre along the pad's long axis.
        vertical = positions[:2] if cy < ink.height/2 else positions[1::-1]
        horizontal = positions[2:] if cx > ink.width/2 else positions[3:1:-1]
        positions = vertical + horizontal if y1-y0 >= x1-x0 else horizontal + vertical
    for x, y, ax, ay in positions:
        x, y = round(x), round(y)
        if x < SS or y < SS or x + w >= ink.width - SS or y + h >= ink.height - SS:
            continue
        box = (x, y, x + w, y + h)
        if ink.crop((x - SS, y - SS, x + w + SS, y + h + SS)).getbbox():
            continue
        end = (min(max(ax, x), x + w), min(max(ay, y), y + h))
        if any(ink.getpixel((round(ax + (end[0]-ax)*f), round(ay + (end[1]-ay)*f)))
               for f in (0.5, 0.8)):
            continue
        mask = ImageDraw.Draw(ink)
        mask.rectangle(box, fill=255)
        mask.line([(ax, ay), end], fill=255, width=2 * SS)
        return box, [(ax, ay), end], (x + 4 * SS - l, y + 3 * SS - t)
    return None


_ACCENT = (103, 227, 236)
_DETAIL_COLORS = (_ACCENT, (255, 166, 123), (200, 176, 255))
_MUTED = (172, 186, 199)
_PANEL = (36, 43, 47)


def _paint_references(img, board, fr, side, cards, *, focus=None, accent=_ACCENT):
    draw = ImageDraw.Draw(img)
    ink = Image.new("L", img.size)
    mask = ImageDraw.Draw(ink)
    examples = {}
    if focus:
        examples[id(focus)] = accent
    else:
        mask.rectangle((0, 0, 8 * SS, fr.height), fill=255)
        mask.rectangle((fr.width - 8 * SS, 0, fr.width, fr.height), fill=255)
        mask.rectangle((0, 0, fr.width, 40 * SS), fill=255)
        mask.rectangle((0, fr.height - 36 * SS, fr.width, fr.height), fill=255)
    for i, (group, (x, y, w, h)) in enumerate(cards):
        examples[id(group[0])] = _DETAIL_COLORS[i]
        mask.rectangle((x, y, x+w, y+h), fill=255)
    # Use the actual visible copper, including arcs and vias. Pours form the
    # background and must not suppress every label on a filled board.
    cu = copper_ids(board)
    _paint_copper(mask, board, fr, cu[-1] if fr.mirror else cu[0], cu, zones=False)
    _paint_holes(mask, board, fr, 255)
    owners = []
    for fp in _on_side(board, side):
        env = component_envelope(fp)
        if not env:
            continue
        box = _box(fr.pts(env))
        mask.rectangle(box, fill=255)
        x0, y0, x1, y1 = box
        owners.append((id(fp) in examples, max(x1-x0, y1-y0), box, str(fp["ref"]),
                       examples.get(id(fp), _SILK)))
    font = _font((15 if fr.width >= 900 * SS else 13) * SS, "Medium")
    seen = set()
    for example, span, box, ref, color in sorted(owners, reverse=True):
        if example:
            draw.rectangle(box, outline=color, width=2 * SS)
        if ref in seen or (span < 10 * SS and not example):
            continue
        result = _place_label(ink, box, font, ref, 5 * SS)
        if result:
            label, leader, origin = result
            draw.line(leader, fill=color, width=SS)
            draw.rounded_rectangle(label, 3 * SS, fill=color if example else (10, 40, 30))
            draw.text(origin, ref, font=font, fill=_HOLE if example else color)
            seen.add(ref)


def _pad_map(fp, size, *, nets=False):
    """Isolated footprint at board orientation. Use the very same pad and drill painters."""
    board = {"footprints": [fp]}
    bottom = fp.get("side") == "bottom"
    margin = (95, 52) if nets else (38, 30)
    fr = _fit_frame(board_bounds(board), size, bottom, tuple(v*SS for v in margin*2))
    img = Image.new("RGB", size, _PANEL)
    draw = ImageDraw.Draw(img)
    ink = Image.new("L", size)
    mask = ImageDraw.Draw(ink)
    pads = []
    for pad in fp["pads"]:
        if not _xy(pad.get("pos")):
            continue
        poly = fr.pts(_pad_polygon(fp, pad))
        if pad.get("type") != "np_tht":
            draw.polygon(poly, fill=_PAD)
        mask.polygon(poly, fill=255)
        pads.append((str(pad.get("number") or ""), _box(poly), pad))
    _paint_holes(draw, board, fr, _HOLE)
    font = _font((19 if nets else 15) * SS, "Medium")
    for number, box, pad in pads:
        if not number:
            continue
        net = str(pad.get("net") or "")
        labels = [number]
        if nets and net:
            labels.insert(0, f"{number}  {net}")
        for text in labels:
            result = _place_label(ink, box, font, text, 6*SS, outward=True)
            if result:
                _, leader, origin = result
                draw.line(leader, fill=_MUTED, width=SS)
                draw.text(origin, text, font=font, fill=_TEXT)
                break
        else:
            # Inner pads of a grid can be surrounded. In an isolated map only,
            # permit a number inside a sufficiently large solid pad. Never hide a hole.
            x0, y0, x1, y1 = box
            if (not pad.get("drill") and _f(pad.get("angle")) % 90 == 0 and
                    _f(fp.get("angle")) % 90 == 0 and
                    x1-x0 > font.getlength(number) + 5*SS and y1-y0 > font.size + 4*SS):
                draw.text(((x0+x1)/2, (y0+y1)/2), number, font=font, anchor="mm", fill=_HOLE)
    return img, fr


def _neighbourhood(board, fp, size, cu):
    """Render nearby board geometry at a new scale, never enlarge the overview raster."""
    env = component_envelope(fp)
    x0, y0, x1, y1 = _box(env)
    cx, cy = (x0+x1)/2, (y0+y1)/2
    span = max(x1-x0, y1-y0, 1.0)
    scale = min(size[0] / (span*4.4), size[1] / (span*2.5))
    left, top = cx - size[0]/(2*scale), cy + size[1]/(2*scale)
    bottom = fp.get("side") == "bottom"
    fr = _Frame(left, top, scale, bottom, *size, xspan=size[0]/scale)
    img = _paint_side_view(board, fr, "B" if bottom else "F", cu)
    return img, fr


def _paint_cards(img, board, cards, scale, cu):
    draw = ImageDraw.Draw(img)
    font = _font(15*SS, "Medium")
    for i, (group, (x, y, w, h)) in enumerate(cards):
        fp, color = group[0], _DETAIL_COLORS[i]
        size = (w, h - 46*SS)
        if len(fp["pads"]) <= 2 and component_envelope(fp):
            detail, fr = _neighbourhood(board, fp, size, cu)
            _paint_references(detail, board, fr, fp.get("side") or "top", [], focus=fp, accent=color)
            kind = "Area"
        else:
            detail, fr = _pad_map(fp, size)
            kind = "Pads"
        img.paste(detail, (x, y + 46*SS))
        draw.rectangle((x, y, x+w-1, y+46*SS-1), fill=_PANEL)
        draw.rectangle((x, y, x+w-1, y+2*SS), fill=color)
        title = f"{fp['ref']}   /   {kind}   {fr.scale/scale:.1f}x"
        count = f"{len(group)} matching layouts"
        mid = y+24*SS
        if font.getlength(title + count) > w - 42*SS:
            title = str(fp["ref"])
        if font.getlength(title + count) > w - 42*SS:
            count = f"x{len(group)}"
        if font.getlength(title + count) <= w - 42*SS:
            draw.text((x+12*SS, mid), title, font=font, anchor="lm", fill=color)
            draw.text((x+w-12*SS, mid), count, font=font, anchor="rm", fill=_TEXT)


def _board_mask(board: dict, fr: _Frame) -> Image.Image:
    """Even-odd fill of the Edge.Cuts loops ("L" image, 255 inside)."""
    loops = _outline_loops(board)
    if not loops:
        x0, y0, x1, y1 = board_bounds(board)
        loops = [[(x0, y0), (x1, y0), (x1, y1), (x0, y1)]]
    mask = Image.new("L", (fr.width, fr.height), 0)
    for loop in loops:
        m = Image.new("L", (fr.width, fr.height), 0)
        ImageDraw.Draw(m).polygon(fr.pts(loop), fill=255)
        mask = ImageChops.difference(mask, m)
    return mask


def _mask(fr: _Frame, paint) -> Image.Image:
    m = Image.new("L", (fr.width, fr.height), 0)
    paint(ImageDraw.Draw(m))
    return m


def _unfilled_zone_mask(board: dict, fr: _Frame, layer: str) -> Image.Image | None:
    zm = None
    for z in board.get("zones") or []:
        if z.get("layer") != layer or z.get("filled_polys"):
            continue
        pts = [p for p in (_xy(q) for q in z.get("polygon") or []) if p]
        if len(pts) < 3:
            continue
        if zm is None:
            zm = Image.new("L", (fr.width, fr.height), 0)
        ImageDraw.Draw(zm).polygon(fr.pts(pts), fill=255, outline=255)
    return zm


def _stripes(size: tuple[int, int], period: int) -> Image.Image:
    w, h = size
    st = Image.new("L", size, 0)
    d = ImageDraw.Draw(st)
    for k in range(-h, w, period * 2):
        d.line([(k, h), (k + h, 0)], fill=255, width=max(1, period // 2))
    return st


def _paint_side_view(board: dict, fr: _Frame, side: str, cu: list[str],
                     transparent_outside: bool = False) -> Image.Image:
    """Realistic mask-over-copper view of one side, RGB or RGBA."""
    layer = cu[0] if side == "F" else cu[-1]
    size = (fr.width, fr.height)
    img = Image.new("RGB", size, _BG)
    board_m = _board_mask(board, fr)
    img.paste(_SUBSTRATE, mask=board_m)
    img.paste(_MASKED_CU, mask=_mask(fr, lambda d: _paint_copper(d, board, fr, layer, cu)))
    # An unfilled pour is hatched over its outline so the intent shows.
    zm = _unfilled_zone_mask(board, fr, layer)
    if zm is not None:
        img.paste(_MASKED_CU, mask=ImageChops.multiply(zm, _stripes(size, 6 * SS)))
    img.paste(_PAD, mask=_mask(fr, lambda d: _paint_copper(d, board, fr, layer, cu,
                                                           pads_only=True)))
    holes = _mask(fr, lambda d: _paint_holes(d, board, fr, 255))
    img.paste(_HOLE, mask=holes)
    _paint_silk(img, board, fr, side)
    draw = ImageDraw.Draw(img)
    for loop in _outline_loops(board):
        draw.line(fr.pts(loop + [loop[0]]), fill=_EDGE, width=max(1, SS))
    if transparent_outside:
        img = img.convert("RGBA")
        img.putalpha(ImageChops.subtract(board_m, holes))
    return img


def _paint_copper_view(board: dict, fr: _Frame, cu: list[str]) -> Image.Image:
    size = (fr.width, fr.height)
    img = Image.new("RGB", size, _BG)
    img.paste((40, 42, 46), mask=_board_mask(board, fr))
    for layer in reversed(cu):  # bottom first, top last
        layer_img = Image.new("RGB", size, _layer_colour(layer, cu))
        traces = _mask(fr, lambda d: _paint_copper(d, board, fr, layer, cu, zones=False))
        pours = ImageChops.subtract(
            _mask(fr, lambda d: _paint_copper(d, board, fr, layer, cu)), traces)
        alpha = 200 if layer == cu[0] else 178
        img.paste(layer_img, mask=pours.point(lambda v: 97 if v else 0))
        img.paste(layer_img, mask=traces.point(lambda v, a=alpha: a if v else 0))
        zm = _unfilled_zone_mask(board, fr, layer)
        if zm is not None:
            img.paste(layer_img, mask=ImageChops.multiply(zm, _stripes(size, 6 * SS))
                      .point(lambda v: 90 if v else 0))
    img.paste(_HOLE, mask=_mask(fr, lambda d: _paint_holes(d, board, fr, 255)))
    draw = ImageDraw.Draw(img)
    for loop in _outline_loops(board):
        draw.line(fr.pts(loop + [loop[0]]), fill=_EDGE, width=max(1, SS))
    font = _font(11 * SS)
    x, y = 10 * SS, fr.height - 14 * SS
    for layer in cu:
        draw.rectangle((x, y - 5 * SS, x + 10 * SS, y + 5 * SS), fill=_layer_colour(layer, cu))
        draw.text((x + 14 * SS, y), layer, fill=_TEXT, font=font, anchor="lm")
        x += int(draw.textlength(layer, font=font)) + 30 * SS
    return img


def _layer_colour(layer: str, cu: list[str]) -> tuple[int, int, int]:
    if layer in _LAYER_COLOURS:
        return _LAYER_COLOURS[layer]
    idx = cu.index(layer) - 1 if layer in cu else 0
    return _INNER_COLOURS[idx % len(_INNER_COLOURS)]


# ---------------------------------------------------------------- iso view

_HEIGHTS = (  # (substring of fpid, upper-cased) -> body height mm
    ("ESP32", 3.2), ("WROOM", 3.2), ("RP2040", 0.9), ("USB_C", 3.3), ("USB-C", 3.3),
    ("USB", 3.0), ("PINHEADER", 8.5), ("PINSOCKET", 8.5), ("JST", 6.0), ("TERMINALBLOCK", 10.0),
    ("CP_ELEC", 5.5), ("TO-220", 9.0), ("TO-252", 2.3), ("SOT-223", 1.8), ("SOT-23", 1.1),
    ("SOT-5", 0.6), ("SOD-123", 1.2), ("SOD-323", 0.9), ("SOIC", 1.7), ("SOP", 1.7),
    ("TSSOP", 1.1), ("MSOP", 1.1), ("QFN", 0.9), ("DFN", 0.9), ("LQFP", 1.6), ("TQFP", 1.2),
    ("QFP", 1.6), ("BGA", 1.2), ("CRYSTAL", 1.0), ("XTAL", 1.0), ("LED_RGB", 1.6),
    ("SW_", 3.5), ("BUTTON", 3.5), ("INDUCTOR", 2.0), ("L_", 1.2),
    ("0201", 0.25), ("0402", 0.35), ("0603", 0.5), ("0805", 0.6), ("1206", 0.7),
    ("1210", 0.9), ("2512", 0.7),
)
_REF_BODY = {"C": (196, 160, 104), "R": (36, 36, 38), "L": (70, 70, 74), "D": (214, 214, 206),
             "LED": (236, 236, 228), "Y": (190, 192, 196), "J": (226, 226, 220),
             "P": (226, 226, 220), "SW": (90, 90, 96), "U": (34, 34, 36), "Q": (34, 34, 36)}


def component_height(fp: dict) -> float:
    for key in ("height", "body_height"):
        if _f(fp.get(key)) > 0:
            return _f(fp.get(key))
    props = fp.get("properties") or {}
    if isinstance(props, dict):
        for key in ("Height", "height"):
            if _f(props.get(key)) > 0:
                return _f(props.get(key))
    name = str(fp.get("fpid") or "").upper()
    for key, h in _HEIGHTS:
        if key in name:
            return h
    return 1.0 if any(p.get("type") == "smd" for p in fp.get("pads") or []) else 3.0


def _body_colour(fp: dict) -> tuple[int, int, int]:
    ref = str(fp.get("ref") or "")
    prefix = "".join(ch for ch in ref if ch.isalpha()).upper()
    if prefix in _REF_BODY:
        return _REF_BODY[prefix]
    return _REF_BODY.get(prefix[:1], (52, 52, 56))


def component_envelope(fp: dict) -> list[tuple[float, float]] | None:
    """Courtyard (else pads) bounding box in the footprint frame, as board points."""
    side = "B" if fp.get("side") == "bottom" else "F"
    xs: list[float] = []
    ys: list[float] = []
    for layer in (f"{side}.CrtYd", f"{side}.Fab"):
        for g in fp.get("graphics") or []:
            if g.get("layer") == layer:
                pts, _closed = _shape_polyline(g)
                for x, y in pts:
                    xs.append(x)
                    ys.append(y)
        if xs:
            break
    if not xs:
        for pad in fp.get("pads") or []:
            if pad.get("pos") is None:
                continue
            hx, hy = schema.pad_local_half(pad)
            px, py = _f(pad["pos"][0]), _f(pad["pos"][1])
            xs += [px - hx - 0.15, px + hx + 0.15]
            ys += [py - hy - 0.15, py + hy + 0.15]
    if not xs:
        return None
    x0, x1, y0, y1 = min(xs), max(xs), min(ys), max(ys)
    if x1 - x0 < 1e-3 or y1 - y0 < 1e-3:
        return None
    return [_fp_world(fp, p) for p in ((x0, y0), (x1, y0), (x1, y1), (x0, y1))]


@dataclass
class _Iso:
    cos_a: float
    sin_a: float
    sin_e: float
    cos_e: float
    scale: float = 1.0
    ox: float = 0.0
    oy: float = 0.0

    def raw(self, x, y, z):
        xr = x * self.cos_a - y * self.sin_a
        yr = x * self.sin_a + y * self.cos_a
        return xr, yr * self.sin_e + z * self.cos_e, yr  # u, v (up), depth (bigger = further)

    def px(self, x, y, z):
        u, v, _d = self.raw(x, y, z)
        return (self.ox + u * self.scale, self.oy - v * self.scale)


def _shade(c, k):
    return tuple(int(max(0, min(255, ch * k))) for ch in c)


def _paint_iso(board: dict, size: tuple[int, int], cu: list[str]) -> Image.Image:
    w, h = size
    thick = _f((board.get("stackup") or {}).get("thickness"), 1.6) or 1.6
    iso = _Iso(math.cos(math.radians(-28)), math.sin(math.radians(-28)),
               math.sin(math.radians(38)), math.cos(math.radians(38)))
    x0, y0, x1, y1 = board_bounds(board)
    loops = _outline_loops(board) or [[(x0, y0), (x1, y0), (x1, y1), (x0, y1)]]
    comps = []
    for fp in board.get("footprints") or []:
        if fp.get("attr") == "virtual":
            continue
        env = component_envelope(fp)
        if env is None:
            continue
        hgt = component_height(fp)
        z0, z1 = (thick, thick + hgt) if fp.get("side") != "bottom" else (-hgt, 0.0)
        comps.append((fp, env, z0, z1))
    # fit
    us, vs = [], []
    for loop in loops:
        for x, y in loop:
            for z in (0.0, thick):
                u, v, _ = iso.raw(x, y, z)
                us.append(u)
                vs.append(v)
    for _fp, env, z0, z1 in comps:
        for x, y in env:
            for z in (z0, z1):
                u, v, _ = iso.raw(x, y, z)
                us.append(u)
                vs.append(v)
    mx, my = 0.07 * w, 0.1 * h
    iso.scale = min((w - 2 * mx) / max(max(us) - min(us), 1e-3),
                    (h - 2 * my) / max(max(vs) - min(vs), 1e-3))
    iso.ox = mx + ((w - 2 * mx) - (max(us) - min(us)) * iso.scale) / 2 - min(us) * iso.scale
    iso.oy = my + ((h - 2 * my) - (max(vs) - min(vs)) * iso.scale) / 2 + max(vs) * iso.scale

    canvas = Image.new("RGBA", (w, h), _BG + (255,))
    draw = ImageDraw.Draw(canvas)
    # board edge: side quads, far first
    edges = []
    for loop in loops:
        for i in range(len(loop)):
            a, b = loop[i], loop[(i + 1) % len(loop)]
            depth = (iso.raw(*a, 0)[2] + iso.raw(*b, 0)[2]) / 2
            edges.append((depth, a, b))
    for _d, a, b in sorted(edges, key=lambda e: -e[0]):
        quad = [iso.px(*a, 0), iso.px(*b, 0), iso.px(*b, thick), iso.px(*a, thick)]
        draw.polygon(quad, fill=_FR4_EDGE)
        draw.line([iso.px(*a, 0), iso.px(*b, 0)], fill=_shade(_FR4_EDGE, 0.6), width=SS)
    # top face: the realistic top rendering, affinely mapped onto z = thick
    span = max(x1 - x0, y1 - y0, 1e-3)
    tex_px = min(1800, max(400, int(span / 0.02)))  # ~20 um/px, capped
    tw = max(16, int(tex_px * (x1 - x0) / span))
    th = max(16, int(tex_px * (y1 - y0) / span))
    tfr = _Frame(x0=x0, y1=y1, scale=tw / max(x1 - x0, 1e-3), mirror=False, width=tw,
                 height=th, xspan=x1 - x0)
    top = _paint_side_view(board, tfr, "F", cu, transparent_outside=True)
    # texture pixel (i, j) -> board (x0 + i/s, y1 - j/s) -> canvas
    def tex_to_canvas(i, j):
        return iso.px(x0 + i / tfr.scale, y1 - j / tfr.scale, thick)
    o = tex_to_canvas(0, 0)
    ex = tex_to_canvas(1, 0)
    ey = tex_to_canvas(0, 1)
    a11, a21 = ex[0] - o[0], ex[1] - o[1]
    a12, a22 = ey[0] - o[0], ey[1] - o[1]
    det = a11 * a22 - a12 * a21
    inv = (a22 / det, -a12 / det, -a21 / det, a11 / det)
    coeffs = (inv[0], inv[1], -(inv[0] * o[0] + inv[1] * o[1]),
              inv[2], inv[3], -(inv[2] * o[0] + inv[3] * o[1]))
    warped = top.transform((w, h), Image.Transform.AFFINE, coeffs,
                           resample=Image.Resampling.BILINEAR)
    canvas.alpha_composite(warped)
    # components, far first
    font = None
    items = []
    for fp, env, z0, z1 in comps:
        if z1 <= 0.0:
            continue  # bottom parts are hidden under the board from this camera
        depth = sum(iso.raw(x, y, z1)[2] for x, y in env) / len(env)
        items.append((depth, fp, env, z0, z1))
    for _d, fp, env, z0, z1 in sorted(items, key=lambda it: -it[0]):
        col = _body_colour(fp)
        sides = []
        for i in range(4):
            a, b = env[i], env[(i + 1) % 4]
            d = (iso.raw(*a, z0)[2] + iso.raw(*b, z0)[2]) / 2
            # brightness by face normal direction in screen space
            nx, ny = b[1] - a[1], -(b[0] - a[0])
            k = 0.55 + 0.25 * (1 if (nx * iso.sin_a + ny * iso.cos_a) < 0 else 0)
            sides.append((d, a, b, k))
        for _sd, a, b, k in sorted(sides, key=lambda s: -s[0]):
            draw.polygon([iso.px(*a, z0), iso.px(*b, z0), iso.px(*b, z1), iso.px(*a, z1)],
                         fill=_shade(col, k), outline=_shade(col, 0.35))
        top_q = [iso.px(x, y, z1) for x, y in env]
        draw.polygon(top_q, fill=col, outline=_shade(col, 0.5))
        ref = str(fp.get("ref") or "")
        xs = [p[0] for p in top_q]
        ys = [p[1] for p in top_q]
        span_px = min(max(xs) - min(xs), (max(ys) - min(ys)) * 1.6)
        if ref and span_px > 26 * SS:
            size_px = int(min(max(span_px / max(len(ref), 2) * 0.9, 9 * SS), 15 * SS))
            font = _font(size_px)
            lum = sum(col) / 3
            draw.text((sum(xs) / 4, sum(ys) / 4), ref, font=font, anchor="mm",
                      fill=(20, 20, 20) if lum > 140 else (225, 225, 225))
    return canvas.convert("RGB")


# ---------------------------------------------------------------- composition


def _nice_length(target: float) -> float:
    if target <= 0:
        return 1.0
    base = 10 ** math.floor(math.log10(target))
    for m in (1, 2, 5, 10):
        if base * m >= target:
            return base * m
    return base * 10


def _annotate(img: Image.Image, title: str, letter: str | None, fr: _Frame | None) -> None:
    draw = ImageDraw.Draw(img)
    font = _font(14 * SS)
    x = 10 * SS
    if letter:
        bold = _font(20 * SS)
        draw.text((x, 8 * SS), letter, fill=(255, 210, 80), font=bold)
        x += int(draw.textlength(letter, font=bold)) + 10 * SS
    draw.text((x, 11 * SS), title, fill=_TEXT, font=font)
    if fr is not None and fr.scale > 0:
        mm = _nice_length(0.18 * fr.width / fr.scale)
        bar = mm * fr.scale
        bx, by = fr.width - 14 * SS - bar, fr.height - 16 * SS
        draw.rectangle((bx, by, bx + bar, by + 3 * SS), fill=_TEXT)
        for xx in (bx, bx + bar):
            draw.rectangle((xx - SS, by - 4 * SS, xx + SS, by + 3 * SS), fill=_TEXT)
        label = f"{mm:g} mm"
        draw.text((bx + bar / 2, by - 8 * SS), label, fill=_TEXT, font=_font(12 * SS),
                  anchor="ms")


def _canvas_size(size: tuple[int, int]) -> tuple[int, int, int]:
    """Supersampled canvas size and its factor, capped in pixels."""
    w, h = size
    ss = BASE_SS
    while ss > 1 and (w * ss) * (h * ss) > _MAX_SS_PIXELS:
        ss -= 1
    return w * ss, h * ss, ss


def render_view(board: dict, view: str, size: tuple[int, int] = TILE,
                letter: str | None = None) -> Image.Image:
    """One view at `size` (final pixels)."""
    global SS
    if view not in VIEWS:
        raise ValueError(f"unknown board view {view!r}; valid: {', '.join(VIEWS)}")
    cw, ch, ss = _canvas_size(size)
    with _RENDER_LOCK:  # SS is module state read by every painter
        SS = ss
        try:
            img = _render_canvas(board, view, (cw, ch), ss, letter)
        finally:
            SS = BASE_SS
    out = img.reduce(ss) if ss > 1 else img
    return out if out.size == size else out.resize(size, Image.Resampling.LANCZOS)


def _render_canvas(board: dict, view: str, canvas: tuple[int, int], ss: int,
                   letter: str | None) -> Image.Image:
    cu = copper_ids(board)
    fr = None
    if view == "iso":
        img = _paint_iso(board, canvas, cu)
    else:
        fr, cards = _board_frame(board, view, canvas, ss)
        if view == "copper":
            img = _paint_copper_view(board, fr, cu)
        else:
            img = _paint_side_view(board, fr, "B" if view == "bottom" else "F", cu)
            _paint_references(img, board, fr, view, cards)
            _paint_cards(img, board, cards, fr.scale, cu)
    _annotate(img, VIEW_TITLES[view], letter, fr)
    if view in ("top", "bottom") and fr.width >= 900*SS:
        draw = ImageDraw.Draw(img)
        summary = board_summary(board)
        w, h = summary["size_mm"]
        line = (f"{w:g} x {h:g} mm     /     {summary['copper_layers']} layers     /     "
                f"{summary['footprints']} components")
        draw.text((fr.width-14*SS, 20*SS), line, fill=_MUTED, font=_font(15*SS), anchor="rm")
    return img


def board_summary(board: dict) -> dict:
    x0, y0, x1, y1 = board_bounds(board)
    zones = board.get("zones") or []
    unfilled = [z.get("id") for z in zones if not z.get("filled_polys")]
    return {
        "size_mm": [round(x1 - x0, 3), round(y1 - y0, 3)],
        "copper_layers": len(copper_ids(board)),
        "thickness_mm": _f((board.get("stackup") or {}).get("thickness"), 1.6) or 1.6,
        "footprints": len(board.get("footprints") or []),
        "tracks": len(board.get("tracks") or []),
        "vias": len(board.get("vias") or []),
        "zones": len(zones),
        "unfilled_zones": unfilled,
        "outline": bool(_outline_loops(board)),
    }


def _component_view(board, view, target):
    if not isinstance(target, str) or not target.strip():
        raise ValueError("Board target must be one exact footprint reference, e.g. U1.")
    matches = [fp for fp in board.get("footprints") or [] if fp.get("ref") == target]
    if len(matches) != 1:
        raise ValueError(f"Expected one board footprint for {target!r}, found {len(matches)}.")
    fp = matches[0]
    side = fp.get("side") or "top"
    if view and view != side:
        raise ValueError(f"{target} is on the {side}. Omit view or request view={side!r}.")
    pads = fp.get("pads") or []
    if not pads or not all(_xy(p.get("pos")) for p in pads):
        raise ValueError(f"{target} has no complete pad geometry.")
    # The same side transform as the overview, with a separate whole-board locator.
    with _RENDER_LOCK:
        img = Image.new("RGB", (1280*SS, 960*SS), _BG)
        detail, fr = _pad_map(fp, (864*SS, 846*SS), nets=True)
        img.paste(detail, (16*SS, 60*SS))
        draw = ImageDraw.Draw(img)
        loc = _fit_frame(board_bounds(board), (356*SS, 248*SS), side == "bottom", (8*SS,)*4)
        thumb = _paint_side_view(board, loc, "B" if loc.mirror else "F", copper_ids(board))
        img.paste(thumb, (904*SS, 60*SS))
        env = component_envelope(fp)
        x, y = loc.px(_xy(fp.get("pos")) or schema.pad_world(fp, pads[0]))
        x += 904*SS
        y += 60*SS
        draw.ellipse((x-10*SS, y-10*SS, x+10*SS, y+10*SS), outline=_BG, width=4*SS)
        draw.ellipse((x-9*SS, y-9*SS, x+9*SS, y+9*SS), outline=_ACCENT, width=2*SS)
        font = _font(17*SS)
        title = f"{target}    /    {side} pad map    /    {len(pads)} pads"
        title_font = _font(22*SS, "Medium")
        heading = title
        if title_font.getlength(title) > 850*SS:
            heading = f"{target[:24]}...    /    {side} pad map"
        draw.text((18*SS, 15*SS), heading, font=title_font, fill=_ACCENT)
        draw.text((904*SS, 18*SS), "Location on board", font=font, fill=_TEXT)
        y = 324
        if len(pads) <= 10 and env:
            draw.text((904*SS, y*SS), "Nearby components", font=font, fill=_TEXT)
            area, area_fr = _neighbourhood(board, fp, (356*SS, 212*SS), copper_ids(board))
            _paint_references(area, board, area_fr, side, [], focus=fp)
            img.paste(area, (904*SS, (y+32)*SS))
            y += 264
        draw.rectangle((904*SS, y*SS, 1260*SS, (y+31)*SS), fill=(33, 62, 67))
        draw.text((916*SS, (y+5)*SS), "Pad", font=font, fill=_ACCENT)
        draw.text((998*SS, (y+5)*SS), "Net", font=font, fill=_ACCENT)
        y += 32
        for i, pad in enumerate(pads[:20]):
            if i % 2 == 0:
                draw.rectangle((904*SS, y*SS, 1260*SS, (y+26)*SS), fill=_PANEL)
            for x, width, text in ((916, 76, str(pad.get("number") or "-")),
                                   (998, 256, str(pad.get("net") or "(no net)"))):
                if font.getlength(text) > width*SS:
                    text = text[:24]
                    while text and font.getlength(text + "...") > width*SS:
                        text = text[:-1]
                    text += "..."
                draw.text((x*SS, (y+3)*SS), text, font=font, fill=_TEXT)
            y += 27
        if len(pads) > 20:
            draw.text((904*SS, 910*SS), f"+ {len(pads)-20} more pads", font=font, fill=_TEXT)
        footer = f"{fp.get('value') or ''}    /    {fp.get('fpid') or 'Isolated footprint'}"
        if font.getlength(footer) <= 630*SS:
            draw.text((18*SS, 919*SS), footer, font=font, fill=_MUTED)
        draw.text((880*SS, 919*SS), f"{fr.scale/SS:.2f} px per mm", anchor="rt",
                  font=font, fill=_MUTED)
        img = img.reduce(SS)
    nets = ", ".join(f"{p.get('number') or '-'}={p.get('net') or '(no net)'}" for p in pads[:128])
    if len(pads) > 128:
        nets += f", {len(pads)-128} more pads omitted"
    facing = "seen from below" if side == "bottom" else "seen from above"
    return img, (f"{title}, {facing}. {fp.get('value') or ''} {fp.get('fpid') or ''}. "
                 f"Pad nets for {target}: {nets}.")


def render_board(board: dict, view: str | None = None, *, target: str | None = None) -> tuple[Image.Image, str]:
    """(image, caption). No view: 2x2 grid A top / B bottom / C iso / D copper."""
    if target is not None:
        return _component_view(board, view, target)
    if view is None:
        tiles = [("A", "top"), ("B", "bottom"), ("C", "iso"), ("D", "copper")]
        grid = Image.new("RGB", (TILE[0] * 2, TILE[1] * 2), _BG)
        for i, (letter, v) in enumerate(tiles):
            grid.paste(render_view(board, v, TILE, letter),
                       ((i % 2) * TILE[0], (i // 2) * TILE[1]))
        d = ImageDraw.Draw(grid)
        d.line([(TILE[0], 0), (TILE[0], 2 * TILE[1])], fill=(70, 70, 76), width=2)
        d.line([(0, TILE[1]), (2 * TILE[0], TILE[1])], fill=(70, 70, 76), width=2)
        img = grid
        shown = "; ".join(f"{letter} {VIEW_TITLES[v]}" for letter, v in tiles)
    else:
        img = render_view(board, view, (TILE[0] * 2, TILE[1] * 2))
        shown = VIEW_TITLES[view]
    note = caption(board, shown)
    if view in (None, "top", "bottom"):
        note += (" Crowded references are omitted. Use render_part with target set to an exact "
                 "reference for an isolated pad map and net list.")
    if view in ("top", "bottom"):
        _, cards = _board_frame(board, view, img.size, 1)
        if cards:
            note += " Colored outlines locate examples. Matching pad layouts do not imply equal nets."
            for group, _ in cards:
                refs = ", ".join(str(fp["ref"]) for fp in group[:24])
                if len(group) > 24:
                    refs += f", +{len(group)-24} more"
                note += f" {len(group)} matching layouts ({refs})."
    return img, note


def caption(board: dict, shown: str) -> str:
    s = board_summary(board)
    parts = [f"Board {board.get('name') or ''!s}".strip() + f": {s['size_mm'][0]:g} x "
             f"{s['size_mm'][1]:g} mm, {s['copper_layers']} copper layers, "
             f"{s['thickness_mm']:g} mm thick; {s['footprints']} footprints, {s['tracks']} "
             f"track segments, {s['vias']} vias, {s['zones']} copper pours."]
    if s["unfilled_zones"]:
        parts.append(f"Pour not filled ({', '.join(str(z) for z in s['unfilled_zones'])}): its "
                     "outline is drawn hatched; run ecad_fill_zones to compute the copper.")
    if not s["outline"]:
        parts.append("No closed Edge.Cuts outline: the view is framed on the copper.")
    parts.append(f"Shown: {shown}. Gold = exposed pads, light green = copper under solder "
                 "mask, dark = drills. The iso view uses courtyard boxes with estimated "
                 "heights, not 3D models; ecad_to_3d builds the CAD model.")
    return " ".join(parts)


def board_to_pixel(board: dict, view: str, size: tuple[int, int], point) -> tuple[float, float]:
    """Where board point `point` (mm) lands in a 2D view rendered at `size` final pixels."""
    if view not in ("top", "bottom", "copper"):
        raise ValueError("board_to_pixel maps the 2D views only")
    cw, ch, ss = _canvas_size(size)
    fr, _ = _board_frame(board, view, (cw, ch), ss)
    x, y = fr.px(point)
    return (x / ss, y / ss)

"""Dimensioned isometric wireframe for render_part(view="measure")."""
from __future__ import annotations

from dataclasses import dataclass
import math

import numpy as np
from PIL import Image, ImageDraw

from . import cad_common as cc


@dataclass
class _Edge:
    wire: list
    length: float
    front: list
    span: float
    row: dict | None = None
    ends: tuple | None = None
    spacing: str = ""


def _wire_edges(mesh, topology, frame):
    # A depth pass only controls line weight. Back edges are still measured.
    buffers = cc._mesh_depth_buffer(mesh, frame)
    if buffers is not None:
        depth = buffers[0]
        ref = cc._edge_depth_ref(depth)
        covered = depth[depth > -1e29]
        eps = max(1e-9, float(np.ptp(covered)) * .004) if covered.size else 1e-9
    # Join by body and local topology ID so an undisplayed seam can't shift
    # measurements onto the next body. Assembly display IDs can be sparse.
    mesh_ids = sorted({f["body"] for f in mesh["faces"]})
    query_ids = sorted({m["body"] for m in topology if "body" in m})
    if len(mesh_ids) != len(query_ids):
        raise ValueError("Measure view cannot match displayed bodies to their edge lengths.")
    body_map = dict(zip(mesh_ids, query_ids))
    rows = {(m.get("body"), m.get("topo")): m for m in topology}
    edges = []
    for edge in mesh["edges"]:
        pts = edge["pts"]
        projected = cc._screen_xyz(pts, frame)[:, :2]
        span = float(np.ptp(projected, axis=0).max())
        if span < .01:  # End-on, projects to a point.
            continue
        row = rows.get((body_map[edge["body"]], edge["edge_id"]), {})
        length = row.get("area_or_len")
        if length is None or not math.isfinite(length) or length <= 0:
            raise ValueError("Measure view requires a 3D length for every wire.")
        wire = list(map(tuple, projected.tolist()))
        front = cc._visible_runs(pts, frame, ref, eps) if buffers is not None else [wire]
        edges.append(_Edge(wire, length, front, span, row, (pts[0], pts[-1])))
    if not edges:
        raise ValueError("Measure view requires model edges.")
    return sorted(edges, key=lambda e: -e.span)


def _groups(edges):
    """Count parallel straight edges and complete rims of the same size per body."""
    groups = {}
    for i, edge in enumerate(edges, 1):
        row = edge.row
        key = i
        if row and row.get("axis") and (row["surf"] == "line" or _circle(row)):
            axis = np.asarray(row["axis"])
            if axis[np.argmax(abs(axis))] < 0:
                axis = -axis
            key = (row["body"], row["surf"], tuple(axis), edge.length)
        groups.setdefault(key, []).append((i, edge))
    for group in groups.values():
        group.sort(key=lambda item: -sum(map(len, item[1].front)))
    return list(groups.values())


def _circle(row):
    return (row.get("surf") == "circle" and row.get("radius") and row.get("axis")
            and row.get("centroid") and math.isclose(row["area_or_len"],
                math.tau * row["radius"], abs_tol=5e-6))


def _clean_gap(mm):
    # Compare the unformatted distance with the 0.05 mm grid. The kernel
    # reports positions and radii to six decimals.
    return mm > 0 and abs(mm - round(mm * 20) / 20) < 2e-6


def _spacing(edges, frame):
    """A few local dimensions between coplanar circles and straight boundaries."""
    circles = [e.row for e in edges if e.row and _circle(e.row)]
    if not circles:
        return []
    circles.sort(key=lambda c: -np.dot(c["centroid"], frame["d"]))
    lines = [e for e in edges if e.row and e.row["surf"] == "line"]
    choices = {}
    # Bound neighbourhood searches on assemblies and dense patterns.
    for circle in circles[:16]:
        center = np.array(circle["centroid"], float)
        normal = np.array(circle["axis"])
        radius = circle["radius"]
        for other in circles:
            if other["body"] != circle["body"] or abs(np.dot(normal, other["axis"])) < .999999:
                continue
            point = np.asarray(other["centroid"])
            delta = point - center
            if abs(delta @ normal) > 1e-5:
                continue
            distance = np.linalg.norm(delta)
            if distance <= radius + other["radius"]:
                continue
            gap = distance - radius - other["radius"]
            if not _clean_gap(distance) and _clean_gap(gap):
                unit = delta / distance
                choices.setdefault("GAP", []).append(
                    (gap, center+radius*unit, point-other["radius"]*unit))
            else:
                choices.setdefault("C-C", []).append((distance, center, point))
        for edge in lines:
            if edge.row["body"] != circle["body"]:
                continue
            a, b = edge.ends
            v = b - a
            # Mesh endpoints can lose precision far from the origin. Use
            # the kernel's midpoint and direction for the actual projection.
            if edge.row.get("axis") and edge.row.get("centroid"):
                v = edge.length * np.asarray(edge.row["axis"])
                a = np.asarray(edge.row["centroid"]) - v/2
            if abs(v @ normal) > 1e-5 or abs((a-center) @ normal) > 1e-5:
                continue
            t = ((center-a) @ v) / (v @ v)
            if not 0 <= t <= 1:
                continue
            point = a + t*v
            distance = np.linalg.norm(point-center)
            if distance <= radius:
                continue
            gap = distance - radius
            if _clean_gap(gap):
                choices.setdefault("GAP", []).append((gap, center+(point-center)*radius/distance, point))
            else:
                choices.setdefault("C-E", []).append((distance, center, point))
    result = []
    for kind, options in choices.items():
        directions = []
        for mm, start, end in sorted(options, key=lambda item: item[0]):
            unit = (end-start) / mm
            if any(abs(unit @ axis) > .01 for axis in directions):
                continue
            wire = list(map(tuple, cc._screen_xyz([start, end], frame)[:, :2]))
            span = math.dist(*wire)
            if span < .01:
                continue
            result.append(_Edge(wire, mm, [], span, spacing=kind))
            directions.append(unit)
            if len(directions) == 2:
                break
    return result[:4]


def _number(mm):
    return f"{mm:.3f}".rstrip("0").rstrip(".") if mm >= .01 else f"{mm:.3g}"


@dataclass
class _Label:
    edge: _Edge
    text: str
    rect: tuple
    angle: float
    size: tuple
    leader: tuple | None = None
    group: tuple = ()


def _placements(run):
    """Try the midpoint and nearby positions, following the projected tangent."""
    points = np.asarray(run)
    dist = np.r_[0, np.cumsum(np.linalg.norm(np.diff(points, axis=0), axis=1))]
    length = dist[-1]
    if math.dist(run[0], run[-1]) < .01:
        # A closed rim's seam is arbitrary. Use a consistent tangent for like holes.
        for i in (np.argmax(points[:, 1]), np.argmin(points[:, 1])):
            yield points[i, 0], points[i, 1], 0.
    for fraction in (.5, .4, .6, .3, .7, .2, .8):
        s = fraction * length
        a, x, b = np.interp([s-8, s, s+8], dist, points[:, 0])
        c, y, d = np.interp([s-8, s, s+8], dist, points[:, 1])
        angle = math.degrees(math.atan2(c-d, b-a)) % 180
        yield x, y, angle - 180 if angle > 90 else angle


def _place(edge, font, ink, lines, wire_id, count=1, *, outside=False):
    text = _number(edge.length)
    if count > 1:
        text = f"{count}× {text}"
    if edge.spacing:
        text = f"{edge.spacing} {text}"
    l, t, r, b = font.getbbox(text)
    # Text is drawn at double resolution for crisp oblique strokes.
    width, height = r - l + 32, b - t + 14
    w, h = ink.size
    candidates = list(_placements(edge.wire))
    if edge.span >= width / 2:
        for x, y, angle in candidates:
            rad = math.radians(angle)
            u, v = abs(math.cos(rad)), abs(math.sin(rad))
            dx = math.ceil((width*u + height*v) / 4) + 3
            dy = math.ceil((height*u + width*v) / 4) + 3
            x, y = round(x), round(y)
            rect = (x-dx, y-dy, x+dx, y+dy)
            if (x-dx < 0 or y-dy < 0 or x+dx >= w or y+dy >= h
                    or ink.crop(rect).getbbox()):
                continue
            # Avoid ambiguous numbers at projected crossings. A gap should
            # interrupt only the wire whose length it gives.
            region = lines[y-dy:y+dy+1, x-dx:x+dx+1]
            if not ((region != 0) & (region != wire_id)).any():
                return _Label(edge, text, rect, angle, (width, height))

    if not outside:
        return None
    # A short wire must remain visible. Find nearby blank space and a clear
    # pointer without crossing other numbers or previously placed pointers.
    for x, y, _ in candidates[:3]:
        x, y = round(x), round(y)
        left, top = max(0, x-170), max(0, y-120)
        right, bottom = min(w, x+170), min(h, y+120)
        blocked = np.asarray(ink.crop((left, top, right, bottom))) != 0
        route = cc._label_route((x-left, y-top), math.ceil(width/2)+4, math.ceil(height/2)+4,
                                lines[top:bottom, left:right] != 0, blocked, None)
        if route:
            (x0, y0, x1, y1), (ex, ey) = route
            rect = (left+x0, top+y0, left+x1, top+y1)
            leader = ((x, y), (ex+left, ey+top))
            return _Label(edge, text, rect, 0, (width, height), leader)
    # Tiny wires buried in a dense pattern may have no clear space nearby.
    # On an empty sheet allow the pointer to reach the outer margin.
    if not ink.getbbox() and not edge.spacing:
        x, y = map(round, candidates[0][:2])
        route = cc._label_route((x, y), math.ceil(width/2)+4, math.ceil(height/2)+4,
                                lines != 0, np.asarray(ink) != 0, None)
        if route:
            rect, end = route
            return _Label(edge, text, rect, 0, (width, height), ((x, y), end))
    return None


def _layout(edges, size, font, page, spacing=()):
    outlines = Image.new("I", size)
    pen = ImageDraw.Draw(outlines)
    remaining = _groups(edges)
    for wire_id, edge in enumerate(edges, 1):
        pen.line(edge.wire, fill=wire_id, width=5)
    lines = np.asarray(outlines)
    for sheet in range(1, page + 1):
        if not remaining:
            raise ValueError(f"Measure view ends at sheet {sheet - 1}.")
        labels, pending = [], []
        # Balance the sheets so the last one has a similar number of labels.
        limit = math.ceil(len(remaining) / math.ceil(len(remaining) / 24))
        ink = Image.new("L", size)
        pen = ImageDraw.Draw(ink)
        for i, group in enumerate(remaining):
            if len(labels) >= limit:
                pending.extend(remaining[i:])
                break
            # Try a clear stretch of each equivalent wire before a leader.
            label = None
            for outside in (False, True):
                for wire_id, edge in group[:24]:
                    label = _place(edge, font, ink, lines, wire_id, len(group), outside=outside)
                    if label:
                        break
                if label:
                    break
            if not label:
                pending.append(group)
                continue
            label.group = tuple(id(e) for _, e in group)
            labels.append(label)
            pen.rectangle(label.rect, fill=255)
            if label.leader:
                pen.line(label.leader, fill=255, width=10)
        if not labels:
            raise ValueError("Cannot place a length label in this view.")
        remaining = pending
    if page == 1:
        for dimension in spacing:
            label = _place(dimension, font, ink, lines, -1, outside=True)
            if label:
                labels.append(label)
                pen.rectangle(label.rect, fill=255)
                pen.line(dimension.wire, fill=255, width=8)
                if label.leader:
                    pen.line(label.leader, fill=255, width=10)
    return labels, sum(map(len, remaining))


def _draw(image, edges, labels, font, page, remaining):
    w, h = image.size
    layer = Image.new("RGBA", (2*w, 2*h))
    pen = ImageDraw.Draw(layer)
    bg = image.getpixel((0, 0))
    dark = sum(bg) < 384
    ink = "#eff7ff" if dark else "#132d43"
    back = "#a0b4c4" if dark else "#627c91"
    quiet = "#536474" if dark else "#bbc9d3"

    def line(run, color, width):
        pen.line([(2*x, 2*y) for x, y in run], fill=color, width=width)

    teal = "#89ebdb" if dark else "#006e70"
    active = {key for label in labels for key in label.group}
    for edge in edges:
        selected = id(edge) in active
        line(edge.wire, back if selected else quiet, 4 if selected else 3)
    for edge in edges:
        if id(edge) in active:
            for run in edge.front:
                line(run, ink, 6)
    for label in labels:
        color = teal if label.edge.spacing else ink
        if label.edge.spacing:
            line(label.edge.wire, teal, 4)
            for x, y in label.edge.wire if label.edge.span >= 8 else ():
                line([(x-6, y), (x+6, y)], teal, 4)
                line([(x, y-6), (x, y+6)], teal, 4)
        if label.leader:
            line(label.leader, color, 3)
            x, y = label.leader[0]
            pen.ellipse((2*x-7, 2*y-7, 2*x+7, 2*y+7), fill=color)
    for label in labels:
        tile = Image.new("RGBA", label.size)
        l, t, _, _ = font.getbbox(label.text)
        ImageDraw.Draw(tile).text((16-l, 7-t), label.text, font=font,
                                  fill=teal if label.edge.spacing else ink)
        tile = tile.rotate(label.angle, resample=Image.Resampling.BICUBIC, expand=True)
        gap = Image.new("L", label.size, 255).rotate(label.angle, expand=True)
        left, top, right, bottom = label.rect
        at = (left + right - tile.width // 2, top + bottom - tile.height // 2)
        layer.paste((0, 0, 0, 0), at, gap)
        layer.alpha_composite(tile, at)
    layer = layer.resize(image.size, Image.Resampling.LANCZOS)
    image.paste(layer, mask=layer)
    sheet = Image.new("RGB", (w, h + 74), bg)
    sheet.paste(image, (0, 74))
    draw = ImageDraw.Draw(sheet)
    draw.line((0, 73, w, 73), fill=quiet, width=2)
    draw.text((28, 36), "3D edge lengths", font=cc._annot_font(29), fill=ink, anchor="lm")
    detail = "Isometric   /   mm   /   × counts matching edges   /   Curves show arc length"
    kinds = {label.edge.spacing for label in labels}
    legend = "     ".join(text for code, text in (
        ("C-C", "C-C   Center to center"), ("C-E", "C-E   Center to edge"),
        ("GAP", "GAP   Tangent clearance")) if code in kinds)
    draw.text((320, 23 if legend else 36), detail, font=cc._annot_font(20), fill=ink, anchor="lm")
    if legend:
        draw.text((320, 51), legend, font=cc._annot_font(18), fill=teal, anchor="lm")
    count = "1 edge" if len(active) == 1 else f"{len(active)} edges"
    if page > 1 or remaining:
        count = f"Sheet {page}    /    {len(active)} of {len(edges)} edges"
    draw.text((w-28, 36), count, font=cc._annot_font(21), fill=ink, anchor="rm")
    return sheet


def measure_view(doc_id, png, direction, background, page):
    mesh = cc._doc_mesh(doc_id)
    if mesh is None:
        raise ValueError("Measure view requires a tessellated model.")
    size = (1600, 1200)
    frame = cc._mesh_render_frame(mesh, direction, *size)
    edges = _wire_edges(mesh, cc._doc_topo_maps(doc_id)["edge"], frame)
    font = cc._annot_font(48)
    labels, remaining = _layout(edges, size, font, page, _spacing(edges, frame) if page == 1 else ())
    measured = sum(len(label.group) for label in labels)
    image = Image.new("RGB", size, tuple(background or (255, 255, 255)))
    _draw(image, edges, labels, font, page, remaining).save(png)
    caption = (f"Isometric wireframe sheet {page}. Labelled {measured} of {len(edges)} edges. "
               "Full 3D lengths in mm, including back edges. Counts refer to matching edges. "
               "Curves show arc length. A through hole has two circular rims.")
    if remaining:
        caption += (f" {remaining} more edges. Continue with "
                    f"render_part(view='measure', measure_page={page + 1}).")
    return caption

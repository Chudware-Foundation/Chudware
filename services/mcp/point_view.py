"""Which camera shows a world point: a clear line of sight to it, else a cut through it.

A point target has no faces of its own to measure, so the shot planner cannot rank cameras for
it. Rays are cast through the document's tessellation instead (parallel to each candidate
direction, back faces included, so a point inside solid material counts as hidden)."""
from __future__ import annotations

import math
from typing import Optional

_MAX_TRIS = 1_500_000     # past this the ray casts cost more than the render
_SAMPLES = 12             # surface points near the target that should be in sight as well


def nearest_surface(mesh: dict, point) -> Optional[tuple]:
    """(distance mm, face index, closest surface point) for the tessellation, or None."""
    import numpy as np  # noqa: PLC0415
    if mesh is None or not len(mesh["idx"]):
        return None
    p = np.asarray(point, dtype=np.float64)
    a, b, c = (mesh["pos"][mesh["idx"][:, k]].astype(np.float64) for k in range(3))
    # Closest point on each of the three sides, then on the plane where p projects inside.
    best = np.full(len(a), np.inf)
    near = np.zeros_like(a)
    for s, e in ((a, b), (b, c), (c, a)):
        d = e - s
        t = np.clip(((p - s) * d).sum(axis=1) / np.maximum((d * d).sum(axis=1), 1e-18), 0.0, 1.0)
        q = s + d * t[:, None]
        dist = ((q - p) ** 2).sum(axis=1)
        better = dist < best
        best[better], near[better] = dist[better], q[better]
    n = np.cross(b - a, c - a)
    nn = (n * n).sum(axis=1)
    inside = nn > 1e-18
    for s, e in ((a, b), (b, c), (c, a)):
        inside &= (np.cross(e - s, p - s) * n).sum(axis=1) >= 0.0
    off = ((p - a) * n).sum(axis=1) / np.maximum(nn, 1e-18)
    best[inside] = (off[inside] ** 2) * nn[inside]
    near[inside] = p - n[inside] * off[inside, None]
    i = int(np.argmin(best))
    return math.sqrt(float(best[i])), int(mesh["tri_face"][i]), tuple(near[i].tolist())


def _in_sight(mesh: dict, points, direction, eps: float):
    """Per point, whether the ray from it toward `direction` leaves the scene unobstructed."""
    import numpy as np  # noqa: PLC0415
    d = np.asarray(direction, dtype=np.float64)
    r = np.cross((0.0, 0.0, 1.0) if abs(d[2]) < 0.9 else (1.0, 0.0, 0.0), d)
    r /= np.linalg.norm(r)
    basis = np.stack((r, np.cross(d, r), d), axis=1)
    tri = (mesh["pos"] @ basis)[mesh["idx"]]
    lo, hi = tri[..., :2].min(axis=1), tri[..., :2].max(axis=1)
    top = tri[..., 2].max(axis=1)
    out = np.ones(len(points), dtype=bool)
    for k, (x, y, z) in enumerate(np.asarray(points, dtype=np.float64) @ basis):
        hit = np.flatnonzero((lo[:, 0] <= x) & (hi[:, 0] >= x) & (lo[:, 1] <= y)
                             & (hi[:, 1] >= y) & (top > z + eps))
        if not len(hit):
            continue
        a, b, c = tri[hit, 0], tri[hit, 1], tri[hit, 2]
        det = (b[:, 0] - a[:, 0]) * (c[:, 1] - a[:, 1]) - (c[:, 0] - a[:, 0]) * (b[:, 1] - a[:, 1])
        ok = np.abs(det) > 1e-12
        det = np.where(ok, det, 1.0)
        v = ((x - a[:, 0]) * (c[:, 1] - a[:, 1]) - (c[:, 0] - a[:, 0]) * (y - a[:, 1])) / det
        w = ((b[:, 0] - a[:, 0]) * (y - a[:, 1]) - (x - a[:, 0]) * (b[:, 1] - a[:, 1])) / det
        depth = a[:, 2] + v * (b[:, 2] - a[:, 2]) + w * (c[:, 2] - a[:, 2])
        out[k] = not (ok & (v >= 0) & (w >= 0) & (v + w <= 1) & (depth > z + eps)).any()
    return out


def _cut_normal(mesh: dict, point, radius: float, prefer) -> tuple:
    """The principal plane through `point` that shows the most cut outline, and the most
    separate bodies, within `radius` of it; the viewer's side of the plane is removed."""
    import numpy as np  # noqa: PLC0415
    p = np.asarray(point, dtype=np.float64)
    tri = mesh["pos"][mesh["idx"]].astype(np.float64) - p
    body = np.asarray([f["body"] for f in mesh["faces"]])[mesh["tri_face"]]
    scores = []
    for k in range(3):
        s = tri[..., k]
        cut = np.flatnonzero((s.min(axis=1) < 0) & (s.max(axis=1) > 0))
        length, bodies = 0.0, 0
        if len(cut):
            ends = []
            for i, j in ((0, 1), (1, 2), (2, 0)):
                a, b, sa, sb = tri[cut, i], tri[cut, j], s[cut, i], s[cut, j]
                crosses = (sa < 0) != (sb < 0)
                t = np.where(crosses, sa / np.where(crosses, sa - sb, 1.0), 0.0)
                ends.append(np.where(crosses[:, None], a + (b - a) * t[:, None], np.nan))
            ends = np.stack(ends)
            first, last = np.nanmin(ends, axis=0), np.nanmax(ends, axis=0)
            near = np.linalg.norm((first + last) * 0.5, axis=1) <= radius
            length = float(np.minimum(np.linalg.norm(last - first, axis=1)[near], radius).sum())
            bodies = len(set(body[cut][near].tolist()))
        scores.append(length + 2.0 * radius * bodies)
    # Nearly equal cuts go to the plane that faces the preferred camera.
    top = max(scores)
    k = max((k for k in range(3) if scores[k] >= 0.8 * top), key=lambda k: abs(prefer[k]))
    n = [0.0, 0.0, 0.0]
    n[k] = 1.0 if prefer[k] >= 0 else -1.0
    return tuple(n)


def plan_point_view(mesh: dict, point, radius: float, prefer, directions) -> Optional[dict]:
    """{"dir", "section"} for a point: the direction that sees it and most of what surrounds
    it, leaning toward `prefer` and away from looking up from below. When no direction sees
    it, "section" cuts through it and "dir" is None (the caller aims at the cut face).
    None when there is no usable tessellation."""
    import numpy as np  # noqa: PLC0415
    if mesh is None or not 0 < len(mesh["idx"]) <= _MAX_TRIS:
        return None
    p = np.asarray(point, dtype=np.float64)
    centroids = mesh["pos"][mesh["idx"]].mean(axis=1)
    close = np.flatnonzero(((centroids - p) ** 2).sum(axis=1) <= radius * radius)
    if len(close) > _SAMPLES:
        close = close[np.linspace(0, len(close) - 1, _SAMPLES).astype(int)]
    points = np.concatenate((p[None], centroids[close]))
    best = None
    for d in directions:
        seen = _in_sight(mesh, points, d, 1e-3 * radius)
        if not seen[0]:
            continue
        score = (float(seen[1:].mean()) if len(seen) > 1 else 0.0) + 0.35 * float(
            np.dot(d, prefer)) - (0.4 if d[2] < -0.1 else 0.0)
        if best is None or score > best[0]:
            best = (score, tuple(float(c) for c in d))
    if best is not None:
        return {"dir": best[1], "section": None}
    return {"dir": None, "section": {"point": [float(c) for c in p],
                                     "normal": list(_cut_normal(mesh, p, radius, prefer))}}


def unblocked(mesh: dict, target_tris, directions, samples: int = 24) -> list:
    """Per direction, how much of the target's own near side is clear of everything else in the
    scene (1 = no neighbour in front of it). `target_tris` masks mesh["idx"]."""
    import numpy as np  # noqa: PLC0415
    tri = mesh["pos"][mesh["idx"][target_tris]].astype(np.float64)
    area = np.linalg.norm(np.cross(tri[:, 1] - tri[:, 0], tri[:, 2] - tri[:, 0]), axis=1)
    if not area.sum() > 0 or len(mesh["idx"]) > _MAX_TRIS:
        return [1.0] * len(directions)
    # Equal steps of accumulated area, so one large face counts for more than many slivers.
    steps = (np.arange(samples) + 0.5) / samples * area.sum()
    points = tri[np.searchsorted(np.cumsum(area), steps)].mean(axis=1)
    eps = 1e-3 * float(np.linalg.norm(np.ptp(tri.reshape(-1, 3), axis=0)))
    alone = {"pos": mesh["pos"], "idx": mesh["idx"][target_tris]}
    out = []
    for d in directions:
        own = _in_sight(alone, points, d, eps)
        out.append(float(_in_sight(mesh, points[own], d, eps).mean()) if own.any() else 0.0)
    return out

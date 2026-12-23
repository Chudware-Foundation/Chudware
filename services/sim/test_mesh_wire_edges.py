"""Edge lines of a result surface: real edges only, however the surface is cut into pieces."""

import numpy as np
import pytest

from services.formats.mesh_body import MeshBody
from services.sim.tessellate import tessellate_mesh_body


def _box(n=6, size=(100.0, 20.0, 25.0)):
    """A box with n x n squares per face, every vertex shared: 12 edges of n segments each."""
    points, tris = {}, []

    def vertex(p):
        return points.setdefault(tuple(p), len(points))

    for axis in range(3):
        u, v = (axis + 1) % 3, (axis + 2) % 3
        for side in (0, n):
            for i in range(n):
                for j in range(n):
                    quad = []
                    for a, b in ((i, j), (i + 1, j), (i + 1, j + 1), (i, j + 1)):
                        p = [0, 0, 0]
                        p[axis], p[u], p[v] = side, a, b
                        quad.append(vertex(p))
                    if side == 0:
                        quad.reverse()
                    tris += [[quad[0], quad[1], quad[2]], [quad[0], quad[2], quad[3]]]
    return np.array(list(points), dtype=np.float64) * np.array(size) / n, np.array(tris)


def _pieces(verts, tris, owner, shift):
    """The same surface as separate pieces, each with its own copy of its points."""
    out_v, out_t, start = [], [], 0
    for k in np.unique(owner):
        used, local = np.unique(tris[owner == k], return_inverse=True)
        out_v.append(verts[used] + (k % 2) * shift)  # one rounding step apart
        out_t.append(local.reshape(-1, 3) + start)
        start += len(used)
    return np.concatenate(out_v), np.concatenate(out_t)


def _lines(verts, tris):
    body = tessellate_mesh_body(MeshBody(verts=verts, tris=tris), 1, "p", (0.5, 0.5, 0.5))
    ends = np.asarray(body.edge_pts, dtype=np.float64).reshape(-1, 2, 3)
    return {tuple(sorted(tuple(np.round(p, 2)) for p in line)) for line in ends}


@pytest.mark.parametrize("shift", [0.0, 5e-5], ids=["equal", "rounded"])
@pytest.mark.parametrize("parts", [1, 2, 5, "every triangle"])
def test_seams_between_pieces_are_not_edges(parts, shift):
    verts, tris = _box()
    whole = _lines(verts, tris)
    assert len(whole) == 12 * 6
    owner = np.arange(len(tris)) if parts == "every triangle" else \
        np.random.default_rng(3).integers(0, parts, len(tris))
    assert _lines(*_pieces(verts, tris, owner, 0.0 if parts == "every triangle" else shift)) == whole


def test_a_real_hole_stays_and_a_sliver_draws_nothing():
    verts, tris = _box()
    whole = _lines(verts, tris)
    at_side = (verts == 0) | (verts == verts.max(axis=0))
    inside = at_side.sum(axis=1)[tris].max(axis=1) == 1  # no corner on a box edge
    hole = int(np.flatnonzero(inside)[0])
    assert len(_lines(verts, np.delete(tris, hole, axis=0)) - whole) == 3
    # A triangle whose corners coincide has no edge of its own.
    assert _lines(verts, np.vstack([tris, [tris[0][0]] * 3])) == whole

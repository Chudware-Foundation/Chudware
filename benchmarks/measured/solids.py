"""Quadratic tetrahedra for the bodies of these tests, laid out by hand so that only the solver is judged."""
from __future__ import annotations

import numpy as np


def tetrahedra(cells):
    """Connectivity of a block of `cells`, six tetrahedra each, and the numbers of its nodes, an array of 2 * cells + 1.

    Positive volume when the three directions of the block are right-handed.
    """
    n = [2 * c for c in cells]
    grid = np.arange((n[0] + 1) * (n[1] + 1) * (n[2] + 1)).reshape(n[0] + 1, n[1] + 1, n[2] + 1)
    cell = np.stack(np.meshgrid(*(2 * np.arange(c) for c in cells), indexing="ij"), axis=-1).reshape(-1, 3)
    step = 2 * np.eye(3, dtype=int)
    tets = []
    for a, b, c in ((0, 1, 2), (1, 2, 0), (2, 0, 1), (0, 2, 1), (2, 1, 0), (1, 0, 2)):
        corners = [cell, cell + step[a], cell + step[a] + step[b], cell + 2]
        if np.linalg.det([step[a], step[b], step[c]]) < 0:
            corners[1], corners[2] = corners[2], corners[1]
        nodes = corners + [(corners[p] + corners[q]) // 2 for p, q in ((0, 1), (1, 2), (2, 0), (3, 0), (3, 2), (3, 1))]
        tets.append(np.stack([grid[tuple(v.T)] for v in nodes], axis=1))
    return np.concatenate(tets), grid

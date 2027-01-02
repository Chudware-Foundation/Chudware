"""Bounded, deterministic triangle geometry in millimetres, without spatial extras.

Build coordinates use a proper rotation and a bed translation only. Triangle
indices and input winding are preserved, including normals facing cavity air.
Peels are centre-sampled Z crossings, sorted by XY cell then height; a half-open
projected-edge rule avoids double counting tessellation seams. Coincident sheets
share one public hit/provenance, while private signed multiplicity preserves
union winding for overlapping solids. Voxels are centre occupancy (not surface
coverage), with at least one full air cell around every side. Raster workspaces
are capped without constructing a triangle-by-sample matrix.
"""
from __future__ import annotations

from dataclasses import dataclass, field
from functools import cached_property
import math
import os
import tempfile
import numpy as np
from numpy.typing import ArrayLike

from services.mcp import core_bridge

from .mesh import PrintMesh, blocks, row_lengths
from .params import frame_for_build_dir

_PAIR_LIMIT = 32768  # small enough for the working arrays of a batch to stay in cache
_HIT_EPS = 1e-6


class BuildGeometry:
    def __init__(self, mesh: PrintMesh, build_dir: ArrayLike = (0, 0, 1), yaw_deg: float = 0.0) -> None:
        self.mesh = mesh
        self.rotation = frame_for_build_dir(build_dir, yaw_deg)
        self.vertices = mesh.vertices @ self.rotation.T
        self.z_min = float(self.vertices[:, 2].min())
        self.vertices[:, 2] -= self.z_min
        # Corners and normals of a triangle are worked out from its vertices where a check needs
        # them. Kept for all triangles they would take more memory than everything else together.
        self.areas = np.empty(len(mesh.triangles))
        self.normal_z = np.empty(len(mesh.triangles))
        for part in blocks(len(mesh.triangles)):
            normals, lengths = self._normals(part)
            self.areas[part] = lengths * 0.5
            self.normal_z[part] = normals[:, 2]
        self.bounds = np.array([[column.min() for column in self.vertices.T],
                                [column.max() for column in self.vertices.T]])

    @property
    def size(self) -> np.ndarray:
        return self.bounds[1] - self.bounds[0]

    def corners_of(self, tids) -> np.ndarray:
        """The three corners of each triangle in `tids`, which is a slice or an array of ids."""
        return self.vertices.take(self.mesh.triangles[tids], axis=0)  # faster than an index

    def _normals(self, tids) -> tuple[np.ndarray, np.ndarray]:
        """(outward unit normals, twice the areas)"""
        t = self.corners_of(tids)
        cross = np.cross(t[..., 1, :] - t[..., 0, :], t[..., 2, :] - t[..., 0, :])
        lengths = np.sqrt(sum(cross[..., i] * cross[..., i] for i in range(3)))
        return np.divide(cross, lengths[..., None], out=np.zeros_like(cross), where=lengths[..., None] > 0), lengths

    def normals_of(self, tids) -> np.ndarray:
        return self._normals(tids)[0]

    def centroids_of(self, tids, count: int = 3) -> np.ndarray:
        """The sum of the corners over `count`: 3 for the triangle, 4 for the solid up to the origin."""
        # One corner after the other: many times faster than a reduction over the three.
        a, b, c = np.moveaxis(self.corners_of(tids), 1, 0)
        return (a + b + c) / count

    def summed(self, rows) -> np.ndarray:
        """The sum of `rows(part)` over all triangles, added up one triangle after the other."""
        total = np.zeros((1, 3))
        for part in blocks(len(self.areas)):
            total[0] = np.concatenate((total, rows(part))).sum(axis=0)
        return total[0]

    def centred_in(self, low, high) -> np.ndarray:
        """The triangles with their centroid in this box."""
        found = []
        for part in blocks(len(self.areas)):
            centres = self.centroids_of(part)
            found.append(part.start + np.flatnonzero(np.all(centres >= low, axis=1) & np.all(centres <= high, axis=1)))
        return np.concatenate(found)

    def model_points(self, points: ArrayLike) -> np.ndarray:
        return (np.asarray(points, dtype=float) + [0., 0., self.z_min]) @ self.rotation

    def on_bed(self, height: float) -> np.ndarray:
        """Whether the highest corner of every triangle is at most this high."""
        below = self.vertices[:, 2] <= height
        a, b, c = (below[self.mesh.triangles[:, i]] for i in range(3))
        return a & b & c

    @cached_property
    def triangle_bounds(self) -> tuple[np.ndarray, np.ndarray]:
        """(lowest, highest) corner of every triangle, one row per axis."""
        lowest, highest = (np.empty((3, len(self.mesh.triangles))) for _ in range(2))
        for part in blocks(len(self.mesh.triangles)):
            a, b, c = np.moveaxis(self.corners_of(part), 1, 0).transpose(0, 2, 1)
            np.minimum(np.minimum(a, b), c, out=lowest[:, part])
            np.maximum(np.maximum(a, b), c, out=highest[:, part])
        return lowest, highest

    def triple_products_of(self, tids) -> np.ndarray:
        """Six times the signed volume between each triangle and the origin; together, of the part."""
        a, b, c = np.moveaxis(self.corners_of(tids), 1, 0)
        return np.einsum("ij,ij->i", a, np.cross(b, c))

    @cached_property
    def signed_volumes(self) -> tuple[float, float]:
        """The sum of the triple products of all triangles, and the sum of a sixth of each."""
        products = np.empty(len(self.mesh.triangles))
        for part in blocks(len(products)):
            products[part] = self.triple_products_of(part)
        total = products.sum()
        products /= 6
        return total, products.sum()

    @cached_property
    def welded_vertices(self) -> np.ndarray:
        """Vertex IDs in lexicographic position order for raw-mesh adjacency."""
        # Weld the rotated vertices once. The smooth-group and axial-patch
        # passes can share IDs even when they visit different triangle subsets.
        xyz = np.round(self.vertices / 1e-4).astype(np.int64)
        order = np.lexsort((xyz[:, 2], xyz[:, 1], xyz[:, 0]))
        ordered = xyz[order]
        changed = np.any(ordered[1:] != ordered[:-1], axis=1)
        ids = np.empty(len(order), dtype=np.intp)
        ids[order[0]] = 0
        ids[order[1:]] = np.cumsum(changed, dtype=np.intp)
        return ids


def _pitch_shape(extent, cell, max_cells, padding=0):
    if not math.isfinite(cell) or cell <= 0:
        raise ValueError("cell must be positive and finite")
    if int(max_cells) != max_cells or max_cells < (1 + padding) ** len(extent):
        raise ValueError("max_cells is too small for the padded grid")
    # A bounded grid cannot need more than max_cells cells along one axis.
    # Clamp before float-to-int conversion, including subnormal requested pitches.
    cell = max(float(cell), float(np.max(extent)) / max_cells)

    def shape_at(pitch):
        return np.maximum(1, np.ceil(extent / pitch).astype(np.int64)) + padding

    shape = shape_at(cell)
    if math.prod(map(int, shape)) <= max_cells:
        return float(cell), shape
    lower, upper = cell, max(cell, float(np.max(extent)))
    while math.prod(map(int, shape_at(upper))) > max_cells:
        upper *= 2
    for _ in range(50):
        middle = (lower + upper) * .5
        if math.prod(map(int, shape_at(middle))) > max_cells:
            lower = middle
        else:
            upper = middle
    return upper, shape_at(upper)


def _expand(counts):
    """Yield bounded ``(item, local)`` batches: item i repeated counts[i] times, local from 0."""
    ends = np.cumsum(counts)
    starts = ends - counts
    first, last = 0, len(counts)
    while first < last:
        stop = max(first + 1, int(np.searchsorted(ends, starts[first] + _PAIR_LIMIT, side="right")))
        item = np.repeat(np.arange(first, stop), counts[first:stop])
        yield item, np.arange(starts[first], ends[stop - 1]) - starts[item]
        first = stop


def _covered_cells(projected, lower, upper, cell, origin):
    """Yield ``(triangle, x index, y index)`` batches holding every cell centre a projected
    counterclockwise triangle covers. Each x column of a triangle contributes only the y span the
    triangle has there, so a long thin diagonal triangle does not visit its whole bounding box."""
    # An edge towards +x lies below the triangle, one towards -x above it. Its height, in cells,
    # is start + slope * local in the column `local` steps after the triangle's first.
    x = origin[0] + (lower[:, 0] + .5) * cell
    below, above = [], []
    for a, b in ((1, 2), (2, 0), (0, 1)):
        ax, ay = projected[:, a, 0], projected[:, a, 1]
        run = projected[:, b, 0] - ax
        level = np.abs(run) > 1e-9 * cell  # the bounding box holds the others
        slope = np.divide(projected[:, b, 1] - ay, run, out=np.zeros_like(run), where=level)
        start = (ay + slope * (x - ax) - origin[1]) / cell - .5
        slack = 1e-6 * (1 + np.abs(slope))  # far beyond the edge test's tolerance; the caller decides exactly
        under, over = level & (run > 0), level & (run < 0)
        below.append((np.where(under, start - slack, -np.inf), np.where(under, slope, 0.)))
        above.append((np.where(over, start + slack, np.inf), np.where(over, slope, 0.)))
    for item, local in _expand(upper[:, 0] - lower[:, 0] + 1):
        low, high = lower[item, 1].astype(float), upper[item, 1].astype(float)
        for start, slope in below:
            np.maximum(low, start[item] + slope[item] * local, out=low)
        for start, slope in above:
            np.minimum(high, start[item] + slope[item] * local, out=high)
        first, count = np.ceil(low), np.floor(high) - np.ceil(low) + 1
        some = np.flatnonzero(count > 0)
        item, ix = item[some], lower[item[some], 0] + local[some]
        first = first[some].astype(np.int64)
        for column, step in _expand(count[some].astype(np.int64)):
            yield item[column], ix[column], first[column] + step


@dataclass
class DepthPeel:
    """Public outward signs; private multiplicity is entering-positive.

    ``_active_surface`` marks zero/positive union-winding transitions, allowing
    support consumers to ignore surfaces buried inside overlapping solid bodies.
    """
    cell: float
    shape: tuple[int, int]
    origin: np.ndarray
    cells: np.ndarray
    z: np.ndarray
    tri: np.ndarray
    sign: np.ndarray
    _crossing_winding: np.ndarray = field(repr=False)
    _active_surface: np.ndarray = field(repr=False)

    def xy_for_cells(self, ids: ArrayLike) -> np.ndarray:
        ids = np.asarray(ids, dtype=np.int64)
        return self.origin + (np.stack((ids // self.shape[1], ids % self.shape[1]), axis=-1) + .5) * self.cell


def _crossings(geom, part, cell, shape, origin):
    """(cells, heights, triangles) batches where the triangles in the slice ``part`` cross the grid."""
    triangles, normal_z = geom.corners_of(part), geom.normal_z[part]
    active = np.abs(normal_z) > 1e-12
    lower, upper = [], []
    for axis in range(2):
        a, b, c = (triangles[:, i, axis] for i in range(3))
        low, high = np.minimum(np.minimum(a, b), c), np.maximum(np.maximum(a, b), c)
        lower.append(np.maximum(np.ceil((low - origin[axis]) / cell - .5).astype(np.int64), 0))
        upper.append(np.minimum(np.floor((high - origin[axis]) / cell - .5).astype(np.int64), int(shape[axis]) - 1))
        active &= lower[axis] <= upper[axis]
    # Most triangles of a fine mesh lie between the cell centres.
    active = np.flatnonzero(active)
    if not len(active):
        return
    lower, upper = (np.stack([side[active] for side in sides], axis=1) for sides in (lower, upper))
    # Make the projected triangles CCW, independently of the outward Z sign.
    projected = triangles[active]
    flip = normal_z[active] < 0
    projected[flip] = projected[flip][:, [0, 2, 1]]
    edges = []
    for a, b in ((1, 2), (2, 0), (0, 1)):
        edge = projected[:, b, :2] - projected[:, a, :2]
        edges.append((edge[:, 0], edge[:, 1], projected[:, a, 0], projected[:, a, 1],
                      1e-12 * np.maximum(1., row_lengths(edge) * cell),
                      (edge[:, 1] > 0) | ((edge[:, 1] == 0) & (edge[:, 0] < 0))))
    active += part.start
    for item, ix, iy in _covered_cells(projected, lower, upper, cell, origin):
        x, y = origin[0] + (ix + .5) * cell, origin[1] + (iy + .5) * cell
        inside = np.ones(len(item), dtype=bool)
        edge_values = []
        for ex, ey, px, py, tolerance, top_left in edges:
            value = ex[item] * (y - py[item]) - ey[item] * (x - px[item])
            limit = tolerance[item]
            inside &= (value > limit) | ((np.abs(value) <= limit) & top_left[item])
            edge_values.append(value)
        if not inside.any():
            continue
        item = item[inside]
        weights = [value[inside] for value in edge_values]
        yield (ix[inside] * int(shape[1]) + iy[inside],
               sum(weights[a] * projected[item, a, 2] for a in range(3)) / sum(weights), active[item])


def _peel(geom, cell, shape, origin):
    found = []
    for part in blocks(len(geom.areas)):  # one list of all crossings, sorted below
        found.extend(_crossings(geom, part, cell, shape, origin))
    if not found:
        empty = np.empty(0, dtype=np.int64)
        return DepthPeel(cell, tuple(map(int, shape)), np.asarray(origin), empty,
                         np.empty(0), empty.copy(), np.empty(0, dtype=np.int8), empty.copy(),
                         np.empty(0, dtype=bool))
    cells, z, tri = map(np.concatenate, zip(*found))
    order = np.lexsort((tri, z, cells))
    cells, z, tri = cells[order], z[order], tri[order]
    signs = np.sign(geom.normal_z[tri]).astype(np.int32)
    new = np.r_[True, (cells[1:] != cells[:-1]) | (np.diff(z) > _HIT_EPS)]
    starts = np.flatnonzero(new)
    winding = np.add.reduceat(signs, starts)
    # Pick the lowest triangle id among sheets with the surviving outward sign.
    group = np.cumsum(new) - 1
    eligible = signs == np.sign(winding[group])
    representatives = np.minimum.reduceat(np.where(eligible, tri, len(geom.areas)), starts)
    keep = winding != 0
    crossing_cells = cells[starts][keep]
    entering = -winding[keep]
    column_starts = np.flatnonzero(np.r_[True, np.diff(crossing_cells) != 0]) if len(entering) else np.empty(0, dtype=np.int64)
    cumulative = np.cumsum(entering)
    lengths = np.diff(np.r_[column_starts, len(entering)])
    baseline = np.repeat(cumulative[column_starts] - entering[column_starts], lengths)
    after = cumulative - baseline
    active_surface = (after > 0) != (after - entering > 0)
    return DepthPeel(cell, tuple(map(int, shape)), np.asarray(origin), crossing_cells,
                     z[starts][keep], representatives[keep], np.sign(winding[keep]).astype(np.int8),
                     entering, active_surface)


def depth_peel(geom: BuildGeometry, cell: float = .5, max_cells: int = 1500000) -> DepthPeel:
    cell, shape = _pitch_shape(geom.bounds[1, :2] - geom.bounds[0, :2], cell, max_cells)
    return _peel(geom, cell, shape, geom.bounds[0, :2])


@dataclass
class Voxels:
    solid: np.ndarray
    cell: float
    origin: np.ndarray

    def centers(self, indices: ArrayLike) -> np.ndarray:
        return self.origin + (np.asarray(indices, dtype=float) + .5) * self.cell


def voxelize(geom: BuildGeometry, cell: float | None = None, max_cells: int = 3000000) -> Voxels:
    extent = geom.bounds[1] - geom.bounds[0]
    if cell is None:
        cell = max(.5, (float(np.prod(extent)) / 3000000) ** (1 / 3))
    cell, shape = _pitch_shape(extent, cell, max_cells, padding=2)
    origin = geom.bounds[0] - cell
    peel = _peel(geom, cell, shape[:2], origin[:2])
    nz = int(shape[2])
    changes = np.zeros((int(shape[0]) * int(shape[1]), nz + 1), dtype=np.int32)
    # An event affects the first centre at or above its height.
    iz = np.clip(np.ceil((peel.z - origin[2]) / cell - .5).astype(np.int64), 0, nz)
    np.add.at(changes.ravel(), peel.cells * (nz + 1) + iz, peel._crossing_winding)
    solid = (np.cumsum(changes[:, :nz], axis=1, dtype=np.int32) > 0).reshape(tuple(shape))
    # Occupancy cannot extend beyond the known mesh bounding box, even if an
    # open/inconsistently wound column fails to return to zero winding.
    solid[0, :, :] = solid[-1, :, :] = False
    solid[:, 0, :] = solid[:, -1, :] = False
    solid[:, :, 0] = solid[:, :, -1] = False
    return Voxels(solid, cell, origin)


def wall_thickness(vertices, triangles, points, normals) -> dict:
    """The engine's inscribed-sphere wall measurement at `points` of a raw mesh.

    The mesh goes over in a file: as JSON, a large assembly takes longer to pass than to measure."""
    fd, path = tempfile.mkstemp(suffix=".mesh", prefix="chudware_dfam_")
    try:
        with os.fdopen(fd, "wb") as f:
            for values, dtype in ((vertices, "<f4"), (triangles, "<u4"), (points, "<f4"), (normals, "<f4")):
                for part in blocks(len(values)):
                    f.write(np.ascontiguousarray(values[part], dtype=dtype))
        return core_bridge.call("mesh_wall_thickness", {
            "data_path": path, "counts": [len(vertices), len(triangles), len(points)]})
    finally:
        os.remove(path)


def fit_cylinder(points: ArrayLike, normals: ArrayLike) -> dict | None:
    """Fit a cylindrical side patch; reject planes, cones and ill-conditioned arcs.

    Residual is RMS radial distance in mm. Cylinder axis sign is canonical and
    centre is the fitted axis point at the samples' mean axial coordinate.
    """
    points, normals = np.asarray(points, dtype=float), np.asarray(normals, dtype=float)
    if points.ndim != 2 or points.shape[1:] != (3,) or normals.shape != points.shape or len(points) < 6:
        return None
    return _fit_cylinders(points[None], normals[None])[0]


def fit_cylinder_patches(geom: BuildGeometry, patches: list) -> list:
    """`fit_cylinder` of the corners of every patch of triangle ids.

    Patches of one size are fitted together: an assembly repeats its parts, and a call per
    face takes far longer than the arithmetic."""
    fits: list = [None] * len(patches)
    by_size: dict = {}
    for index, tids in enumerate(patches):
        by_size.setdefault(len(tids), []).append(index)
    for size, members in by_size.items():
        if size * 3 < 6:
            continue
        step = max(1, _PAIR_LIMIT // (size * 3))
        for start in range(0, len(members), step):
            some = members[start:start + step]
            tids = np.stack([patches[index] for index in some])
            for index, fit in zip(some, _fit_cylinders(geom.corners_of(tids).reshape(len(some), -1, 3),
                                                       np.repeat(geom.normals_of(tids), 3, axis=1))):
                fits[index] = fit
    return fits


def _fit_cylinders(points: np.ndarray, normals: np.ndarray) -> list:
    """`fit_cylinder` of each of the (patch, sample, 3) stacks."""
    fits: list = [None] * len(points)
    lengths = np.linalg.norm(normals, axis=2)
    left = np.flatnonzero(np.isfinite(points).all(axis=(1, 2)) & np.isfinite(normals).all(axis=(1, 2)) &
                          (lengths >= 1e-12).all(axis=1))
    points, normals = points[left], normals[left] / lengths[left][:, :, None]
    values, vectors = np.linalg.eigh(normals.transpose(0, 2, 1) @ normals / points.shape[1])
    good = (values[:, 1] >= .005) & (values[:, 0] <= .0025)
    left, points, normals, axis = left[good], points[good], normals[good], vectors[good, :, 0]
    if not len(left):
        return fits
    row = np.arange(len(left))
    axis = np.where(axis[row, np.argmax(np.abs(axis), axis=1)][:, None] < 0, -axis, axis)
    u = np.cross(axis, np.eye(3)[np.argmin(np.abs(axis), axis=1)])
    u /= np.linalg.norm(u, axis=1)[:, None]
    v = np.cross(axis, u)
    mean = points.mean(axis=1)
    offset = points - mean[:, None]
    xy = offset @ np.stack((u, v), axis=2)
    # Least squares for the centre and the squared radius less the centre's.
    matrix = np.concatenate((2 * xy, np.ones((*xy.shape[:2], 1))), axis=2)
    base, singular, turn = np.linalg.svd(matrix, full_matrices=False)
    sound = singular[:, 2] >= singular[:, 0] * 1e-6
    along = np.einsum("pij,pi->pj", base, np.sum(xy * xy, axis=2))
    along = np.divide(along, singular, out=np.zeros_like(along), where=sound[:, None])
    centre = np.einsum("pji,pj->pi", turn, along)[:, :2]
    radial = xy - centre[:, None]
    radii = np.linalg.norm(radial, axis=2)
    radius = radii.mean(axis=1)
    spread = radii - radius[:, None]
    residual = np.sqrt(np.mean(spread ** 2, axis=1))
    sound &= (radius >= 1e-8) & (residual <= np.maximum(1e-5, radius * .02))
    outward = np.divide(radial, radii[:, :, None], out=np.zeros_like(radial), where=radii[:, :, None] > 0)
    alignment = np.einsum("pij,pij->pi", outward @ np.stack((u, v), axis=1), normals)
    sound &= (np.abs(alignment).mean(axis=1) >= .98) & (np.abs(alignment).min(axis=1) >= .9)
    axial = np.einsum("pij,pj->pi", offset, axis)
    length = np.ptp(axial, axis=1)
    slope = np.einsum("pi,pi->p", axial, spread) / np.maximum(np.einsum("pi,pi->p", axial, axial), 1e-30)
    sound &= (length <= radius * .05) | (np.abs(slope) * length <= np.maximum(1e-5, radius * .01))
    place = mean + centre[:, :1] * u + centre[:, 1:] * v
    for k in np.flatnonzero(sound):
        fits[left[k]] = {"axis": axis[k], "center": place[k], "radius": float(radius[k]),
                         "residual": float(residual[k]), "concave": bool(alignment[k].mean() < 0)}
    return fits


def surface_samples(geom: BuildGeometry, max_samples: int = 20000) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Area-stratified deterministic barycentric samples with area quadrature weights.

    When the budget permits, every nondegenerate triangle receives its centroid;
    remaining samples follow largest-remainder area allocation. Below that budget
    systematic area bins carry their exact bin area, without mesh-size bias.
    Points and outward normals are in the build frame; these query samples are
    independent of the native inscribed-sphere blocker's refinement spacing.
    """
    if int(max_samples) != max_samples or max_samples < 1:
        raise ValueError("max_samples must be a positive integer")
    ids = np.flatnonzero(geom.areas > 0)
    total_area = float(geom.areas[ids].sum())
    if len(ids) > max_samples:
        ends = np.cumsum(geom.areas[ids])
        tri = ids[np.searchsorted(ends, (np.arange(max_samples) + .5) * total_area / max_samples)]
        counts = np.bincount(tri, minlength=len(geom.areas))
        weights = np.full(max_samples, total_area / max_samples)
    else:
        quota = geom.areas[ids] / total_area * (max_samples - len(ids))
        counts = np.zeros(len(geom.areas), dtype=np.int64)
        allocation = np.floor(quota).astype(np.int64) + 1
        remainder = max_samples - int(allocation.sum())
        order = np.lexsort((ids, -(quota - np.floor(quota))))
        allocation[order[:remainder]] += 1
        counts[ids] = allocation
        tri = np.repeat(ids, allocation)
        weights = geom.areas[tri] / counts[tri]
    starts = np.r_[0, np.flatnonzero(np.diff(tri)) + 1]
    local = np.arange(len(tri)) - np.repeat(starts, np.diff(np.r_[starts, len(tri)]))
    # Centroid first, then a low-discrepancy interior sequence (no random state).
    s = np.sqrt(np.mod((local + 1) * .7548776662466927, 1.))
    t = np.mod((local + 1) * .5698402909980532, 1.)
    bary = np.column_stack((1 - s, s * (1 - t), s * t))
    bary[local == 0] = 1 / 3
    points = np.einsum("ij,ijk->ik", bary, geom.corners_of(tri))
    return points, geom.normals_of(tri), tri, weights

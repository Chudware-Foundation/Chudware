"""Deterministic mesh DFAM checks; geometric measurements are not slicer output.

Surface checks retain exact normals and areas. Grid checks report their pitch
and use signed depth crossings (union material, inward cavity surfaces). All
reported locations are transformed back into the original model frame.
"""
from __future__ import annotations

from dataclasses import dataclass
from functools import cached_property
import math
import numpy as np
from scipy import ndimage
from scipy.spatial import ConvexHull, QhullError
from scipy.sparse import csr_matrix
from scipy.sparse.csgraph import connected_components

from .mesh import PrintMesh, blocks
from .params import PrintParams
from .geometry import BuildGeometry, depth_peel, fit_cylinder_patches, surface_samples, voxelize, wall_thickness

CHECK_NAMES = ("min_wall", "overhang", "bridges", "support", "small_holes", "internal_voids",
               "bed_adhesion", "build_volume")


def row(check: str, status: str, note: str, metrics=None, limits=None, regions=None, fix=None,
        omitted: int = 0, detail: bool = False) -> dict:
    if omitted:
        note += f" {omitted} more regions are not shown."
        if not detail:
            note += " To show up to 50 regions, set detail=true."
    return {"check": check, "status": status,
            "ok": False if status == "fail" else True if status in ("pass", "warn") else None,
            "note": note, "metrics": metrics or {}, "limits": limits or {},
            "basis": "native inscribed-sphere mesh samples" if check == "min_wall" else
                     "sampled tessellation and build-frame geometry",
            "confidence": "geometry_heuristic",
            "assumptions": ["Mesh sampling and process parameters limit this screening; verify against the selected manufacturing setup."],
            "regions": regions or [], "regions_omitted": int(omitted), "fix": fix or [],
            "fix_ops": []}


_STATUS_RANK = {"fail": 0, "warn": 1}


def _ranked(regions: list, limit: int, severity) -> tuple[list, int]:
    """(shown, omitted): failing regions first, then warnings, then the rest.

    Inside one status the most severe region (lowest `severity(region)`) comes first, so a
    failing region is never cut off by warnings that measure worse (a knife edge thinner
    than the failing wall). The sort is stable, so equal regions keep their order."""
    order = sorted(regions, key=lambda r: (_STATUS_RANK.get(r.get("status"), 2), severity(r)))
    return order[:limit], max(len(order) - limit, 0)


def rounded(value):
    """Normalize numpy results to finite, deterministic JSON-compatible values."""
    if isinstance(value, dict):
        return {k: (round(float(v), 1) if k.endswith("_mm2") and
                    isinstance(v, (float, np.floating)) and np.isfinite(v) else rounded(v))
                for k, v in value.items()}
    if isinstance(value, (list, tuple, np.ndarray)):
        return [rounded(v) for v in value]
    if isinstance(value, (np.bool_, bool)):
        return bool(value)
    if isinstance(value, (np.integer, int)):
        return int(value)
    if isinstance(value, (np.floating, float)):
        return round(float(value), 3) if np.isfinite(value) else None
    return value


def _edge_pairs(g, tids):
    """Adjacent indices into tids, and the first corner on the left triangle."""
    # Keep corner-major order so equal edges (including non-manifold
    # junctions) retain the same neighbours and winding after the stable sort.
    count = len(tids)
    a = g.welded_vertices[g.mesh.triangles[tids]].T.ravel()
    b = np.roll(a, -count)
    lo, hi = np.minimum(a, b), np.maximum(a, b)
    order = np.lexsort((hi, lo))
    lo, hi = lo[order], hi[order]
    adjacent = (lo[1:] == lo[:-1]) & (hi[1:] == hi[:-1])
    first = order[:-1][adjacent]
    return first % count, order[1:][adjacent] % count, first // count


def _labels(count: int, left, right) -> np.ndarray:
    """Connected-component label per node of the undirected (left, right) graph."""
    graph = csr_matrix((np.ones(len(left), dtype=np.int8), (left, right)), shape=(count, count))
    return connected_components(graph, directed=False)[1]


def _components(tids, labels) -> list:
    """Groups of `tids` (6+ triangles) sharing a label."""
    order = np.argsort(labels, kind="stable")
    offsets = np.searchsorted(labels[order], np.arange(labels.max(initial=-1)+2))
    return [tids[order[a:b]] for a, b in zip(offsets[:-1], offsets[1:]) if b-a >= 6]


def _smooth_groups(g, tids):
    """Weld display vertices by position, then split at sharp normal creases."""
    if len(tids) < 6:
        return []
    left, right, _ = _edge_pairs(g, tids)
    normals = g.normals_of(tids)
    smooth = np.einsum("ij,ij->i", normals[left], normals[right]) > math.cos(math.radians(20))
    return _components(tids, _labels(len(tids), left[smooth], right[smooth]))


_PARALLEL_COS = math.cos(math.radians(1))


def _axial_patches(g, tids):
    """Cylinder patches inside one smooth raw-mesh group that is not a cylinder as a whole.

    A crease-angle smooth group welds a bore to the countersink, fillet or wall it meets
    tangentially (6-axis wrist STL: two 1.8 mm bores, their countersinks and every filleted
    face were one 5599-triangle group), so the group never fits a cylinder and the hole goes
    unseen. Every facet crease of a tessellated cylinder runs parallel to its axis, and that
    axial edge is each facet's longest crease. Triangles are joined only across a crease that
    is the longest crease of both, or across a flat edge (the other half of a facet quad)
    when both longest creases are parallel; a patch whose internal creases are not all
    parallel is not a cylinder and is dropped (torus and cone bands)."""
    left, right, corner = _edge_pairs(g, tids)
    normals = g.normals_of(tids)
    dot = np.einsum("ij,ij->i", normals[left], normals[right])
    flat = dot >= math.cos(math.radians(.5))
    crease = ~flat & (dot > math.cos(math.radians(20)))
    if crease.sum() < 3:
        return []
    # Only this pass needs vectors. Use original (unwelded) coordinates.
    ends = (g.vertices[g.mesh.triangles[tids[left], which]] for which in ((corner + 1) % 3, corner))
    vectors = next(ends) - next(ends)
    lengths = np.linalg.norm(vectors, axis=1)
    direction = vectors / np.maximum(lengths, 1e-30)[:, None]
    # Longest crease edge per triangle; a triangle without a crease joins no patch.
    edge = np.tile(np.flatnonzero(crease), 2)
    owner = np.concatenate([left[crease], right[crease]])
    order = np.lexsort((-lengths[edge], owner))
    owner, edge = owner[order], edge[order]
    first = np.flatnonzero(np.r_[True, owner[1:] != owner[:-1]])
    longest = np.full(len(tids), -1)
    longest[owner[first]] = edge[first]
    defined = longest >= 0
    axis = np.zeros((len(tids), 3))
    axis[defined] = direction[longest[defined]]
    index = np.arange(len(left))
    join = ((crease & (longest[left] == index) & (longest[right] == index)) |
            (flat & defined[left] & defined[right] &
             (np.abs(np.einsum("ij,ij->i", axis[left], axis[right])) >= _PARALLEL_COS)))
    labels = _labels(len(tids), left[join], right[join])
    labels[~defined] = -1
    # Every crease inside one patch must run along that patch's axis.
    inside = crease & (labels[left] == labels[right]) & (labels[left] >= 0)
    skew = inside & (np.abs(np.einsum("ij,ij->i", direction, axis[left])) < _PARALLEL_COS)
    labels[np.isin(labels, labels[left[skew]])] = -1
    keep = labels >= 0
    return _components(tids[keep], labels[keep])


@dataclass
class CheckContext:
    geom: BuildGeometry
    params: PrintParams
    detail: bool = False
    _peel: object | None = None
    _vox: object | None = None
    _support: dict | None = None
    _holes: list | None = None
    _bridges: dict | None = None
    _enclosed: tuple[float, float] | None = None
    _inaccessible: dict | None = None
    _walls: tuple | None = None

    @property
    def limit(self) -> int:
        return 50 if self.detail else 5

    @property
    def peel(self):
        if self._peel is None:
            diag = np.linalg.norm(self.geom.bounds[1, :2] - self.geom.bounds[0, :2])
            self._peel = depth_peel(self.geom, cell=max(0.25, diag / 400))
        return self._peel

    @property
    def walls(self):
        """(points, normals, triangle ids, area weights, native wall measurement)."""
        if self._walls is None:
            points, normals, tids, weights = surface_samples(self.geom)
            self._walls = (points, normals, tids, weights, wall_thickness(
                self.geom.vertices, self.geom.mesh.triangles, points, normals))
        return self._walls

    @property
    def vox(self):
        if self._vox is None:
            self._vox = voxelize(self.geom)
        return self._vox

    def region(self, tids, **numbers) -> dict:
        tids = np.asarray(tids, dtype=int)
        faces, owners = set(), set()
        for fid in np.unique(self.geom.mesh.tri_face[tids]):
            if fid >= 0:
                info = self.geom.mesh.faces[fid]
                if info.sid:
                    faces.add(info.sid)
                if info.owner_feature:
                    owners.add(info.owner_feature)
        center = numbers.pop("center", None)
        if center is None:
            center = np.average(self.geom.centroids_of(tids), axis=0, weights=self.geom.areas[tids])
        return {"faces": sorted(faces), "built_by": sorted(owners),
                "centroid": self.geom.model_points(np.asarray(center).reshape(1, 3))[0], **numbers}

    def groups(self, tids):
        tids = np.asarray(tids, dtype=int)
        if not len(tids):
            return
        faces = self.geom.mesh.tri_face[tids]
        if np.any(faces[1:] < faces[:-1]):
            order = np.argsort(faces, kind="stable")
            tids, faces = tids[order], faces[order]
        start = 0
        for end in np.flatnonzero(faces[1:] != faces[:-1]) + 1:
            yield tids[start:end]
            start = end
        yield tids[start:]

    def samples(self, tids, selected):
        """The selected positions in *tids*, one ascending array per face that they lie on."""
        ids = np.flatnonzero(selected)
        if not len(ids):
            return []
        faces = self.geom.mesh.tri_face[tids[ids]]
        order = np.argsort(faces, kind="stable")
        return np.split(ids[order], np.flatnonzero(np.diff(faces[order])) + 1)

    def angles_of(self, tids):
        """How far each of these triangles faces down, in degrees; 0 for one that faces up."""
        return np.degrees(np.arcsin(np.clip(-self.geom.normal_z[tids], 0, 1)))

    @cached_property
    def bed_contact(self):
        return (self.geom.normal_z < -0.99) & self.geom.on_bed(0.05)

    @property
    def holes(self):
        if self._holes is not None:
            return self._holes
        candidates = []
        g = self.geom
        groups = []  # (triangle ids, raw smooth group that may hide cylinders)
        for tids in self.groups(np.flatnonzero(g.mesh.tri_face >= 0)):
            info = g.mesh.faces[g.mesh.tri_face[tids[0]]]
            if info.surf_type in (1, 4, 5) and len(tids) >= 6:
                groups.append((tids, False))
            elif info.surf_type == 6:
                groups.extend((group, True) for group in _smooth_groups(g, tids))
        groups.extend((group, True) for group in _smooth_groups(g, np.flatnonzero(g.mesh.tri_face < 0)))
        fitted = fit_cylinder_patches(g, [tids for tids, _ in groups])
        # A raw group that is no cylinder as a whole may still hold some.
        split = [_axial_patches(g, tids) if raw and fit is None else []
                 for (tids, raw), fit in zip(groups, fitted)]
        parts = iter(fit_cylinder_patches(g, [patch for patches in split for patch in patches]))
        fits = []
        for (tids, _), fit, patches in zip(groups, fitted, split):
            fits.append((tids, fit))
            fits.extend((patch, next(parts)) for patch in patches)
        fits = [(tids, fit) for tids, fit in fits if fit is not None and fit["concave"]]
        if fits:
            axes = np.array([fit["axis"] for _, fit in fits])
            centers = np.array([fit["center"] for _, fit in fits])
            radii = np.array([fit["radius"] for _, fit in fits])
            # Of the fit that each candidate started from.
            kept_axes, kept_centers, kept_radii = np.empty_like(axes), np.empty_like(centers), np.empty_like(radii)
            for index, (tids, fit) in enumerate(fits):
                fit = dict(fit, tids=tids)
                # CAD kernels can split a single cylindrical wall into multiple faces.
                duplicate = None
                axis = fit["axis"]
                # Slightly wider limits than below, which decides.
                count = len(candidates)
                near = np.flatnonzero(np.abs(kept_radii[:count] - radii[index]) < 0.06)
                near = near[np.abs(kept_axes[near] @ axis) > 0.998]
                if len(near):
                    delta = centers[index] - kept_centers[near]
                    radial = delta - (delta @ axis)[:, None] * axis
                    near = near[np.linalg.norm(radial, axis=1) < 0.06]
                for old in (candidates[i] for i in near):
                    delta = fit["center"] - old["center"]
                    radial = delta - np.dot(delta, axis) * axis
                    if (abs(np.dot(axis, old["axis"])) > 0.999 and
                            abs(fit["radius"] - old["radius"]) < 0.05 and np.linalg.norm(radial) < 0.05):
                        duplicate = old
                        break
                if duplicate is None:
                    candidates.append(fit)
                    kept_axes[count], kept_centers[count], kept_radii[count] = axis, centers[index], radii[index]
                else:
                    duplicate["tids"] = np.concatenate([duplicate["tids"], tids])
        # A concave fillet can fit the same cylinder as a bore.  Combine split
        # faces first, then require the mesh to cover the entire circumference.
        # The 20-degree smooth-facet limit above permits a little tessellation
        # tolerance while rejecting open cylindrical patches.
        closed = []
        for fit in candidates:
            axis = fit["axis"]
            basis = np.cross(axis, np.eye(3)[np.argmin(np.abs(axis))])
            basis /= np.linalg.norm(basis)
            other = np.cross(axis, basis)
            points = g.corners_of(fit["tids"]).reshape(-1, 3) - fit["center"]
            angles = np.sort(np.mod(np.arctan2(points @ other, points @ basis), 2 * math.pi))
            gaps = np.diff(np.r_[angles, angles[0] + 2 * math.pi])
            if np.max(gaps) <= math.radians(25):
                closed.append(fit)
        self._holes = closed
        return closed

    @cached_property
    def small_horizontal(self):
        tids = []
        for h in self.holes:
            if abs(h["axis"][2]) < math.sin(math.radians(15)) and 2 * h["radius"] <= self.params.teardrop_hole_mm:
                tids.extend(h["tids"])
        return np.asarray(tids, dtype=int)


def min_wall(ctx: CheckContext) -> dict:
    g, p = ctx.geom, ctx.params
    points, normals, tids, weights, measured = ctx.walls
    thickness = np.asarray(measured["thickness"], dtype=float)
    opposing = np.asarray(measured["opposing_cos"], dtype=float)
    finite = np.isfinite(thickness)
    # Orientation follows the measured thickness direction, not the sample's own normal:
    # the side face of a thin horizontal skin is covered by the skin's vertical span.
    z = np.fromiter((d[2] if d is not None else n for d, n in
                     zip(measured["wall_direction"], normals[:, 2])), dtype=float, count=len(normals))
    vertical = np.abs(z) < 0.5
    fdm = p.process == "fdm"
    required = max(p.min_wall_mm, p.nozzle_mm, p.walls * p.line_width_mm) if fdm else p.min_wall_mm
    # A wall has near-parallel opposing faces. Where they converge at more than ~25°
    # (a fillet or arc running out into a flat), the thin strip is a knife edge: the
    # slicer drops or feathers it, which is a cosmetic warning, not a wall that fails.
    # The sphere's controlling wall pair also supplies taper classification when
    # coverage transfers a rib-side measurement onto its top face.
    wedge = finite & (opposing > -0.9)
    thin = finite & (thickness < required - 1e-6)
    failing = thin & ~wedge
    knife = thin & wedge
    warning = (fdm & finite & ~thin & (((vertical & (thickness < 2 * p.line_width_mm)) |
                                       (~vertical & (thickness < 3 * p.layer_height_mm))))) | knife
    gap = fdm & finite & vertical & (thickness >= 2 * p.line_width_mm) & (thickness <= 6 * p.line_width_mm)
    perimeter_count = thickness[finite] / p.line_width_mm
    gap[finite] &= np.abs(perimeter_count - np.round(perimeter_count)) > 0.25
    regions = []
    for mask in ctx.samples(tids, failing | warning):
        group = tids[mask]
        # The worst real wall names the region; knife-edge slivers only when nothing fails.
        pick = mask[failing[mask]] if failing[mask].any() else mask
        index = pick[np.argmin(thickness[pick])]
        t = float(thickness[index])
        regions.append(ctx.region(group, center=np.average(points[mask], axis=0, weights=weights[mask]),
                                  thickness_mm=t, thin_area_mm2=float(weights[mask].sum()),
                                  classification=("knife_edge" if knife[index] else
                                                  "vertical_wall" if vertical[index] else
                                                  "horizontal_skin"),
                                  perimeters=t / p.line_width_mm if vertical[index] else None,
                                  layers=t / p.layer_height_mm if not vertical[index] else None,
                                  status="fail" if failing[mask].any() else "warn"))
    shown, omitted = _ranked(regions, ctx.limit, lambda r: r["thickness_mm"])
    walls = finite & ~wedge
    value = float(thickness[walls].min()) if walls.any() else (
        float(thickness[finite].min()) if finite.any() else None)
    status = ("not_evaluated" if not finite.any() else "fail" if failing.any() else
              "warn" if warning.any() else "pass")
    target = required
    remedy = (f"thicken to >= {target:g} mm ({math.ceil(target / p.line_width_mm)} perimeters at {p.line_width_mm:g} mm)"
              if fdm else f"thicken to >= {target:g} mm")
    result = row("min_wall", status,
                 f"Minimum measured wall {value:.3f} mm; required {required:g} mm." if value is not None else
                 f"No opposing wall measured by inscribed spheres; required {required:g} mm.",
                 {"min_thickness_mm": value,
                  "measurement_basis": {"method": "inscribed_sphere",
                                        "spacing_mm": measured["spacing_mm"],
                                        "n_blockers": measured["n_blockers"],
                                        "wall_separation_deg": 120,
                                        "query_sampling": "area_stratified",
                                        "n_unmeasured": int((~finite).sum())},
                  "thin_area_mm2": float(weights[failing | warning].sum()),
                  "knife_edge_area_mm2": float(weights[knife].sum()), "samples": len(points),
                  "gap_fill": {"status": "warn" if gap.any() else "pass",
                               "area_mm2": float(weights[gap].sum()),
                               "note": "Walls between 2 and 6 line widths far from an integer perimeter count require gap fill."}},
                 {"min_wall_mm": p.min_wall_mm, "nozzle_mm": p.nozzle_mm,
                  "line_width_mm": p.line_width_mm, "perimeters": p.walls, "minimum_skin_layers": 3}, shown,
                 [remedy] if status in ("fail", "warn") else [], omitted, ctx.detail)
    result.update(value_mm=value, limit_mm=required)
    return result


def _material_below(peel, below: np.ndarray, cells: np.ndarray) -> np.ndarray:
    """Whether the column of each cell is inside material just below its height in `below`."""
    # Down-facing crossings enter material; up-facing crossings leave it.
    winding = np.r_[0, np.cumsum(getattr(peel, "_crossing_winding", -peel.sign), dtype=np.int64)]
    first = np.searchsorted(peel.cells, cells, side="left")
    low, high = first.copy(), np.searchsorted(peel.cells, cells, side="right")
    # Crossings of a column come in ascending height: bisect every column at once.
    for _ in range(int((high - low).max(initial=0)).bit_length()):
        middle = (low + high) // 2
        lower = (low < high) & (peel.z[np.minimum(middle, len(peel.z) - 1)] < below)
        low = np.where(lower, middle + 1, low)
        high = np.where(lower, high, middle)
    return winding[low] > winding[first]


def _reached(cells: np.ndarray, steps: np.ndarray) -> np.ndarray:
    """``np.unique(cells[:, None] + steps)`` for ascending cells: a stable sort only has to
    merge the ascending copies."""
    reached = np.sort(np.concatenate([cells + step for step in steps]), kind="stable")
    return reached[np.r_[True, reached[1:] != reached[:-1]]]


def _ceiling_spans(peel, levels: np.ndarray, below: np.ndarray, cells: np.ndarray,
                   reach: float) -> tuple[np.ndarray, np.ndarray]:
    """(span, far) of each ceiling cell: `below[levels]` is the height that anchors lie under.

    The span is the shortest run of free ceiling cells between two anchors through the cell,
    along X/Y and both diagonals, and infinite for a cantilever or a cell that is an anchor. `far`
    is True without an anchor within `reach`. A slightly tilted ceiling crosses hundreds of
    levels, so only its own cells are visited and never the whole grid."""
    nx, ny = peel.shape
    free, index = np.unique(levels * (nx * ny) + cells, return_inverse=True)
    level, ix, iy = free // (nx * ny), free % (nx * ny) // ny, free % ny
    # Look up every cell of the surroundings once. A margin keeps the neighbours of a border
    # cell apart from the next row's.
    size = max(1, math.ceil(reach / peel.cell))
    rows, columns = nx + 2 * size, ny + 2 * size
    here = (level * rows + ix + size) * columns + iy + size
    steps = np.arange(-size, size + 1)
    around = _reached(_reached(here, steps), steps * columns)
    x, y = around // columns % rows - size, around % columns - size
    solid = (x >= 0) & (x < nx) & (y >= 0) & (y < ny)
    solid[solid] = _material_below(peel, below[around[solid] // (rows * columns)], x[solid] * ny + y[solid])

    def anchored(which, dx=0, dy=0):
        return solid[np.searchsorted(around, here[which] + dx * columns + dy)]

    spans, far = np.full(len(free), np.inf), np.ones(len(free), dtype=bool)
    # From the anchors outward: few of the surroundings are anchors.
    anchors = around[solid]
    for dx in steps:
        for dy in steps:
            if not math.sqrt(dx * dx + dy * dy) * peel.cell > reach:
                cell = anchors + dx * columns + dy
                at = np.minimum(np.searchsorted(here, cell), len(here) - 1)
                far[at[here[at] == cell]] = False
    open_ = np.flatnonzero(~anchored(slice(None)))
    if len(open_):
        stride = nx + ny + 1  # no line is that long, so two lines never look like one run
        for dx, dy, line, step in ((1, 0, iy, 1.), (0, 1, ix, 1.), (1, 1, ix - iy + ny, math.sqrt(2)),
                                   (1, -1, ix + iy, math.sqrt(2))):
            key = ((level * stride + line) * stride + (ix if dx else iy))[open_]
            order = np.argsort(key)
            run, key = open_[order], key[order]
            starts = np.flatnonzero(np.r_[True, np.diff(key) != 1])
            lengths = np.diff(np.r_[starts, len(key)])
            held = anchored(run[starts], -dx, -dy) & anchored(run[starts + lengths - 1], dx, dy)
            span = np.where(held, lengths * step * peel.cell, np.inf)
            spans[run] = np.minimum(spans[run], np.repeat(span, lengths))
    return spans[index], far[index]


def bridge_data(ctx: CheckContext) -> dict:
    if ctx._bridges is not None:
        return ctx._bridges
    peel, p = ctx.peel, ctx.params
    accepted = np.zeros(len(peel.z), dtype=bool)
    spans = np.full(len(peel.z), np.inf)
    cantilever = np.zeros(len(peel.z), dtype=bool)
    active = getattr(peel, "_active_surface", np.ones(len(peel.z), dtype=bool))
    ceiling_idx = np.flatnonzero((ctx.angles_of(peel.tri) >= 80) & ~ctx.bed_contact[peel.tri] & active)
    if len(ceiling_idx):
        heights = np.round(peel.z[ceiling_idx] / max(p.layer_height_mm / 2, 0.05)).astype(int)
        order = np.argsort(heights, kind="stable")
        cuts = np.flatnonzero(np.diff(heights[order])) + 1
        tops = np.array([np.median(z) for z in np.split(peel.z[ceiling_idx[order]], cuts)])
        levels = np.empty(len(order), dtype=np.int64)
        levels[order] = np.repeat(np.arange(len(tops)), np.diff(np.r_[0, cuts, len(order)]))
        spans[ceiling_idx], cantilever[ceiling_idx] = _ceiling_spans(
            peel, levels, tops - max(p.layer_height_mm, 0.05) - 1e-6, peel.cells[ceiling_idx],
            2 * p.line_width_mm)
        # A plastic bridge sags before it fails; a metal one has one published limit.
        accepted[ceiling_idx] = spans[ceiling_idx] <= (2 if p.process == "fdm" else 1) * p.max_bridge_mm + 1e-6
    ctx._bridges = {"accepted": accepted, "bridge": np.isfinite(spans), "spans": spans,
                    "cantilever": cantilever}
    return ctx._bridges


def bridges(ctx: CheckContext) -> dict:
    data, p, peel = bridge_data(ctx), ctx.params, ctx.peel
    indexes = np.flatnonzero(data["bridge"])
    value = float(data["spans"][indexes].max()) if len(indexes) else 0.0
    def tier(span: float) -> str:
        return "fail" if span > 2 * p.max_bridge_mm + 1e-6 else "warn" if span > p.max_bridge_mm + 1e-6 else "pass"
    status = tier(value)
    regions = []
    for ids in ctx.samples(peel.tri, data["bridge"]):
        group = peel.tri[ids]
        span = float(data["spans"][ids].max())
        regions.append(ctx.region(group, span_mm=span, status=tier(span),
                                  area_mm2=len(np.unique(peel.cells[ids])) * peel.cell ** 2))
    shown, omitted = _ranked(regions, ctx.limit, lambda r: -r["span_mm"])
    return row("bridges", status, f"Largest two-sided bridge span {value:.3f} mm; clean bridge limit {p.max_bridge_mm:g} mm, fail above {2*p.max_bridge_mm:g} mm.",
               {"max_span_mm": value, "bridge_area_mm2": len(indexes) * peel.cell ** 2,
                "grid_mm": peel.cell}, {"max_bridge_mm": p.max_bridge_mm, "fail_span_mm": 2*p.max_bridge_mm},
               shown, ["slicer bridges it but expect sag; add support/sacrificial layer or shorten"] if status == "warn" else
               ["shorten bridge span or add accessible supports"] if status == "fail" else [],
               omitted, ctx.detail)


def support_data(ctx: CheckContext) -> dict:
    if ctx._support is not None:
        return ctx._support
    peel, g, p = ctx.peel, ctx.geom, ctx.params
    active = getattr(peel, "_active_surface", np.ones(len(peel.z), dtype=bool))
    needed = ((ctx.angles_of(peel.tri) > p.overhang_limit_deg) & ~ctx.bed_contact[peel.tri] & active)
    if p.process in ("fdm", "dmls"):
        needed &= ~bridge_data(ctx)["accepted"]
        needed &= ~np.isin(peel.tri, ctx.small_horizontal)
    scale = float(g.bounds[1, 2] + 1)
    keys = peel.cells * scale
    up = np.where((peel.sign > 0) & active, keys + peel.z, -np.inf)
    running = np.maximum.accumulate(up)
    below = np.maximum(running - keys, 0)
    below = np.minimum(below, peel.z)
    heights = np.where(needed, np.maximum(peel.z - below, 0), 0)
    needed &= heights > 1e-5
    ids = np.flatnonzero(needed)
    # Union overlapping support intervals per column, rather than double-count stacks.
    cells, low, high = peel.cells[ids], below[ids], peel.z[ids]
    # Crossings of a column come in ascending height, so the last one ends the union so far.
    end = np.zeros(len(ids))
    end[1:] = np.where(cells[1:] == cells[:-1], np.maximum(high[:-1], 0), 0)
    volume = float(np.sum(np.maximum(high - np.maximum(low, end), 0))) * peel.cell ** 2
    ctx._support = {"needed": needed, "below": below, "heights": heights,
                    "volume": volume, "on_model_area": int(np.sum(low > 0.05)) * peel.cell ** 2}
    return ctx._support


def overhang(ctx: CheckContext) -> dict:
    g, p = ctx.geom, ctx.params
    data = support_data(ctx)
    peel = ctx.peel
    fraction = np.bincount(peel.tri[data["needed"]], minlength=len(g.areas)).astype(float)
    unseen = np.ones(len(g.areas), dtype=bool)
    unseen[peel.tri] = False
    unseen[ctx.small_horizontal] = False
    for part in blocks(len(fraction)):
        projected = g.areas[part] * np.abs(g.normal_z[part])
        share = np.divide(fraction[part] * peel.cell**2, projected, out=np.zeros_like(projected), where=projected > 1e-12)
        fraction[part] = np.minimum(share, 1.)
        # Sub-grid sloped surfaces still have exact normal evidence.
        fraction[part][unseen[part] & (projected <= 2*peel.cell**2) &
                       (ctx.angles_of(part) > p.overhang_limit_deg) & ~ctx.bed_contact[part]] = 1
    tids = np.flatnonzero(fraction > 0)
    area = float(np.sum(g.areas * fraction))
    ceiling_fail = False
    cannot_bridge = np.zeros(len(g.areas), dtype=bool)
    if p.process == "fdm":
        bridge_info = bridge_data(ctx)
        unbridged = data["needed"] & (bridge_info["cantilever"] |
                                      (bridge_info["bridge"] & ~bridge_info["accepted"]))
        ceiling_fail = bool(np.any(unbridged))
        cannot_bridge[peel.tri[unbridged]] = True
    in_hole = np.zeros(len(g.areas), dtype=bool)
    for h in ctx.holes:
        in_hole[h["tids"]] = True
    regions, hints = [], []
    for group in ctx.groups(tids):
        heights = g.vertices[g.mesh.triangles[group], 2]
        z = float(heights.min())
        infos = [g.mesh.faces[f] for f in np.unique(g.mesh.tri_face[group]) if f >= 0]
        angle = float(ctx.angles_of(group).max())
        region_area = float(np.sum(g.areas[group] * fraction[group]))
        # Same rule as the row status, applied to this region alone.
        region_status = ("warn" if p.process == "dmls" else
                         "fail" if region_area > 1.0 or cannot_bridge[group].any() else
                         "warn" if region_area > 1e-5 else "pass")
        regions.append(ctx.region(group, area_mm2=region_area, max_angle_deg=angle, z_mm=z,
                                  status=region_status))
        if any(info.surf_type in (1, 4) for info in infos) and z <= np.ptp(heights):
            hints.append("replace bed-edge fillet with a 45 deg chamfer")
        elif in_hole[group].any():
            hints.append("replace large horizontal hole crown with teardrop/diamond geometry")
        elif angle >= 80:
            hints.append("shorten ceiling to a bridgeable span or reorient")
        else:
            hints.append("add 45 deg chamfers or reorient")
    shown, omitted = _ranked(regions, ctx.limit, lambda r: -r["area_mm2"])
    small = [ctx.region(h["tids"], diameter_mm=2*h["radius"], classification="self_supporting_horizontal_hole")
             for h in ctx.holes if abs(h["axis"][2]) < math.sin(math.radians(15)) and 2*h["radius"] <= p.teardrop_hole_mm]
    # Any downward area above 1 mm² that needs support is a design failure (dfm_check's
    # long-standing contract); slivers below it are advice. Ceilings and cantilevers that
    # cannot even bridge fail regardless of area.
    # Metal parts are normally printed on supports that the supplier removes: a cost and a
    # rough face, not a defect. The support check fails the ones no tool can reach.
    status = ("warn" if p.process == "dmls" and area > 1e-5 else
              "fail" if ceiling_fail or area > 1.0 else "warn" if area > 1e-5 else "pass")
    return row("overhang", status,
               f"{area:.1f} mm2 needs support above {p.overhang_max_deg:g} deg from vertical (bridges and bed contact excluded).",
               {"area_mm2": area, "face_count": len(regions),
                "max_angle_deg": float(ctx.angles_of(tids).max()) if len(tids) else 0.,
                "self_supporting_holes": small[:ctx.limit]}, {"overhang_max_deg": p.overhang_max_deg},
               shown, sorted(set(hints)), omitted, ctx.detail)


def _air_components(vox):
    labels, count = ndimage.label(~vox.solid)
    boundary = np.unique(np.concatenate([labels[0].ravel(), labels[-1].ravel(), labels[:, 0].ravel(),
                                          labels[:, -1].ravel(), labels[:, :, 0].ravel(), labels[:, :, -1].ravel()]))
    sealed = np.setdiff1d(np.arange(1, count+1), boundary)
    return labels, sealed


def _grown(mask: np.ndarray, reach2: int) -> np.ndarray:
    """The cells within a squared distance `reach2`, in cells, of a set cell of the 3D `mask`.

    What a Euclidean distance transform compared with a small radius gives, in a tenth of the time."""
    nx, ny, nz = mask.shape
    grown = mask.copy()
    columns = [np.packbits(grown, axis=2)]  # by reach along Z, eight cells to a byte
    for step in range(1, min(math.isqrt(reach2), nz - 1) + 1):
        grown[:, :, step:] |= mask[:, :, :-step]
        grown[:, :, :-step] |= mask[:, :, step:]
        columns.append(np.packbits(grown, axis=2))
    out = np.zeros_like(columns[0])
    rx, ry = (min(math.isqrt(reach2), n - 1) for n in (nx, ny))
    for dx in range(-rx, rx + 1):
        for dy in range(-ry, ry + 1):
            left = reach2 - dx * dx - dy * dy
            if left >= 0:
                out[max(dx, 0):nx + min(dx, 0), max(dy, 0):ny + min(dy, 0)] |= (
                    columns[min(math.isqrt(left), nz - 1)][max(-dx, 0):nx - max(dx, 0),
                                                           max(-dy, 0):ny - max(dy, 0)])
    return np.unpackbits(out, axis=2, count=nz).view(bool)


def _enclosed_support(ctx: CheckContext) -> tuple[float, float]:
    if ctx._enclosed is not None:
        return ctx._enclosed
    data, vox, peel = support_data(ctx), ctx.vox, ctx.peel
    ids = np.flatnonzero(data["needed"])
    if not len(ids):
        return 0., 0.
    # Map voxel XY centers to depth columns. Intervals remain exact in Z.
    nx, ny, nz = vox.solid.shape
    xx = vox.origin[0] + (np.arange(nx) + .5) * vox.cell
    yy = vox.origin[1] + (np.arange(ny) + .5) * vox.cell
    ix = np.floor((xx - peel.origin[0]) / peel.cell).astype(int)
    iy = np.floor((yy - peel.origin[1]) / peel.cell).astype(int)
    goodx, goody = (ix >= 0) & (ix < peel.shape[0]), (iy >= 0) & (iy < peel.shape[1])
    cid = np.clip(ix, 0, peel.shape[0]-1)[:, None] * peel.shape[1] + np.clip(iy, 0, peel.shape[1]-1)[None, :]
    zz = vox.origin[2] + (np.arange(nz) + .5) * vox.cell
    mask = np.zeros_like(vox.solid)
    # Vectorized column buckets: at most 3M voxels, bounded per support crossing.
    starts = np.searchsorted(peel.cells, cid.ravel(), side="left")
    ends = np.searchsorted(peel.cells, cid.ravel(), side="right")
    flat = mask.reshape(-1, nz)
    validxy = (goodx[:, None] & goody[None, :]).ravel()
    for slot in range(int((ends-starts).max(initial=0))):
        indexes = starts + slot
        valid = (indexes < ends) & validxy
        dest = np.flatnonzero(valid)
        indexes = indexes[valid]
        active = data["needed"][indexes]
        dest, indexes = dest[active], indexes[active]
        if len(dest):
            flat[dest] |= ((zz[None, :] >= data["below"][indexes, None]) &
                           (zz[None, :] < peel.z[indexes, None]))
    mask &= ~vox.solid
    air = ~vox.solid
    # A tool centre stays its radius away from every solid cell; outside the grid is air.
    radius = ctx.params.access_mm / 2
    squares = np.arange((math.ceil(radius / vox.cell) + 1) ** 2)
    too_close = int(squares[np.sqrt(squares) * vox.cell < radius][-1])
    accessible_core = ~_grown(vox.solid, too_close)
    labels, _ = ndimage.label(accessible_core)
    exterior_ids = np.unique(np.concatenate([labels[0].ravel(), labels[-1].ravel(), labels[:, 0].ravel(),
                                             labels[:, -1].ravel(), labels[:, :, 0].ravel(), labels[:, :, -1].ravel()]))
    exterior_ids = exterior_ids[exterior_ids != 0]
    exterior = np.isin(labels, exterior_ids)
    del labels, accessible_core  # a number for every cell of the grid
    if exterior.any():
        # The tool reaches every air cell within one tool radius plus one voxel of an
        # exterior centre, through air. A Euclidean ball, not an iterated 6-neighbour
        # dilation: that is an octahedron reaching only 2/sqrt(3) mm along a 3D diagonal,
        # so every concave wall/ceiling corner of the support envelope read as unreachable
        # (6-axis upper arm: all 84 inaccessible voxels sat 1.5-1.73 mm from a tool centre,
        # 0.5 mm from a wall). Components keep the reach from jumping through a wall.
        steps = math.ceil(ctx.params.access_mm / (2 * vox.cell)) + 1
        near = air & _grown(exterior, steps ** 2)
        near_labels, _ = ndimage.label(near)
        touched = np.unique(near_labels[exterior])
        reachable = np.isin(near_labels, touched[touched != 0])
        del near_labels
    else:
        reachable = np.zeros_like(air)
    inaccessible = mask & ~reachable
    # Sealed air never becomes reachable by dilation through a thin solid wall.
    air_labels, sealed = _air_components(vox)
    in_sealed = mask & np.isin(air_labels, sealed)
    inaccessible |= in_sealed
    ctx._inaccessible = {"mask": inaccessible, "sealed": in_sealed}
    ctx._enclosed = (float(inaccessible.sum() * vox.cell**3), float(mask.sum() * vox.cell**3))
    return ctx._enclosed


def _voxel_region(ctx: CheckContext, indexes: np.ndarray, **numbers) -> dict:
    """Region for one voxel cluster: centre, model-frame bbox, volume and the faces around it."""
    vox, g = ctx.vox, ctx.geom
    corners = np.array([vox.origin + indexes.min(axis=0)*vox.cell,
                        vox.origin + (indexes.max(axis=0)+1)*vox.cell])
    # Bbox is axis-aligned in MODEL frame, not two rotated opposite corners.
    allcorners = np.array([[x,y,z] for x in corners[:,0] for y in corners[:,1] for z in corners[:,2]])
    model = g.model_points(allcorners)
    lowest, highest = ctx.geom.triangle_bounds
    near = np.ones(len(g.areas), dtype=bool)
    for axis in range(3):
        near &= highest[axis] >= corners[0, axis] - vox.cell
        near &= lowest[axis] <= corners[1, axis] + vox.cell
    tids = np.flatnonzero(near)
    return ctx.region(tids, center=vox.centers(indexes).mean(axis=0), volume_mm3=len(indexes)*vox.cell**3,
                      bbox_mm=[model.min(axis=0), model.max(axis=0)], **numbers)


def _inaccessible_regions(ctx: CheckContext) -> tuple[list, int, bool]:
    """(regions, cluster count, any cluster trapped) for the support that no tool can reach.

    One region per connected cluster of inaccessible support voxels, so the row says WHERE
    the trapped support is, not only how much support the part needs. Only the ctx.limit
    most severe clusters (trapped first, then by volume) become regions."""
    state, vox = ctx._inaccessible, ctx.vox
    if state is None or not state["mask"].any():
        return [], 0, False
    labels, count = ndimage.label(state["mask"], structure=np.ones((3, 3, 3), dtype=bool))
    sizes = np.bincount(labels.ravel(), minlength=count+1)
    sealed = np.bincount(labels[state["sealed"]], minlength=count+1)

    def trapped(label: int) -> bool:
        return _trapped(float(sizes[label] * vox.cell**3), vox.cell)

    selected = sorted(range(1, count+1), key=lambda label: (not trapped(label), -sizes[label], label))
    boxes = ndimage.find_objects(labels)
    regions = []
    for label in selected[:ctx.limit]:
        bounds = boxes[label-1]
        indexes = np.argwhere(labels[bounds] == label) + np.array([s.start for s in bounds])
        regions.append(_voxel_region(ctx, indexes, classification="inaccessible_support",
                                     cause="sealed_cavity" if sealed[label] else "narrow_opening",
                                     status="fail" if trapped(label) else "warn"))
    return regions, count, bool(selected) and trapped(selected[0])


def _trapped(enclosed: float, voxel_mm: float) -> bool:
    """One connected body of enclosed support worth failing a part for: at least 8 voxels
    and 10 mm³ (a ~2 mm cube of support no tool can reach). Smaller islands are raster
    noise at a cavity mouth or a crumb that falls out; they stay a warning, and separate
    crumbs do not add up to a trapped body (6-axis turntable: 50 wall-corner crumbs of at
    most 1.125 mm³, every region a warning, summed to a 12.4 mm³ row failure)."""
    return enclosed >= max(8 * voxel_mm ** 3, 10.0)


def support(ctx: CheckContext) -> dict:
    data, p, peel = support_data(ctx), ctx.params, ctx.peel
    volume = data["volume"]
    enclosed, voxel_volume = _enclosed_support(ctx) if volume > 0 else (0., 0.)
    clusters, cluster_count, trapped = _inaccessible_regions(ctx) if enclosed > 0 else ([], 0, False)
    status = "fail" if trapped else "warn" if data["on_model_area"] > 0 or enclosed > 0 else "pass"
    regions = []
    for ids in ctx.samples(peel.tri, data["needed"]):
        regions.append(ctx.region(np.unique(peel.tri[ids]), volume_mm3=float(np.sum(data["heights"][ids]) * peel.cell**2),
                                  z_mm=float(peel.z[ids].max()), classification="support_demand"))
    # Trapped clusters lead; demand regions only say where support is needed.
    shown, omitted = _ranked(clusters + regions, ctx.limit, lambda r: -r["volume_mm3"])
    omitted += cluster_count - len(clusters)
    fix = []
    if volume > 0:
        fix = ["reorient with optimize_print_orientation; add 45 deg chamfers or split part"]
    if trapped:
        fix.append(f"add an access opening >= {p.access_mm:g} mm for support removal")
    if data["on_model_area"] > 0:
        fix.append("avoid support landing on model surfaces (scars and harder removal)")
    return row("support", status,
               f"Support envelope {volume:.1f} mm3; {data['on_model_area']:.1f} mm2 lands on model; {enclosed:.1f} mm3 enclosed/unremovable.",
               {"support_volume_mm3": volume, "support_material_mm3": volume*p.support_density,
                "landing_on_model_mm2": data["on_model_area"], "enclosed_support_mm3": enclosed,
                "voxel_support_mm3": voxel_volume, "grid_mm": peel.cell, "voxel_mm": ctx.vox.cell if volume > 0 else None},
               {"support_density": p.support_density, "access_mm": p.access_mm}, shown, fix,
               omitted, ctx.detail)


def small_holes(ctx: CheckContext) -> dict:
    p, g = ctx.params, ctx.geom
    if all(face.surf_type == 6 for face in g.mesh.faces):
        return row("small_holes", "not_evaluated", "Raw mesh has no CAD cylinder attribution; hole sizing is not reliably evaluated.")
    regions = []
    supported = np.zeros(len(g.areas), dtype=bool)
    if any(2*h["radius"] > p.teardrop_hole_mm for h in ctx.holes):
        supported[ctx.peel.tri[support_data(ctx)["needed"]]] = True
    for h in ctx.holes:
        d = 2*h["radius"]
        vertical = abs(h["axis"][2]) >= math.cos(math.radians(15))
        horizontal = abs(h["axis"][2]) <= math.sin(math.radians(15))
        status = "fail" if (vertical or p.process == "dmls") and d < p.min_hole_mm - 1e-6 else "warn" if vertical and d < p.small_hole_warn_mm else "pass"
        if horizontal and d > p.teardrop_hole_mm:
            # Overhang row already owns the crown warning, avoid duplicate design alarms.
            if not supported[h["tids"]].any():
                status = "warn"
        if status != "pass":
            regions.append(ctx.region(h["tids"], diameter_mm=d, axis=h["axis"],
                                      classification="vertical_hole" if vertical else "horizontal_hole", status=status))
    shown, omitted = _ranked(regions, ctx.limit, lambda r: r["diameter_mm"])
    status = "fail" if any(r["status"] == "fail" for r in regions) else "warn" if regions else "pass"
    fixes = []
    if regions:
        fixes = ["enlarge the hole, or leave it out of the print and drill it afterwards" if p.process == "dmls" else
                 "vertical holes print ~0.1-0.2 mm undersize; size +0.2 mm or drill",
                 "use teardrop/diamond profiles for large horizontal holes"]
    return row("small_holes", status, f"{len(ctx.holes)} cylindrical holes evaluated; {len(regions)} below printability thresholds.",
               {"holes": len(ctx.holes), "problem_holes": len(regions)},
               {"min_hole_mm": p.min_hole_mm, "small_hole_warn_mm": p.small_hole_warn_mm,
                "teardrop_hole_mm": p.teardrop_hole_mm}, shown, fixes, omitted, ctx.detail)


def internal_voids(ctx: CheckContext) -> dict:
    vox, p, g = ctx.vox, ctx.params, ctx.geom
    labels, sealed = _air_components(vox)
    sizes = np.bincount(labels.ravel())
    void_volume = float(sizes[sealed].sum() * vox.cell**3)
    enclosed = _enclosed_support(ctx)[0] if len(sealed) and p.process == "fdm" else 0.
    # SLA/SLS trap resin or powder in every sealed cavity. FDM fails a cavity only when the
    # support inside it cannot be removed.
    trapped_in = np.zeros(len(sizes))
    if p.process == "fdm" and ctx._inaccessible is not None:
        trapped_in = np.bincount(labels[ctx._inaccessible["mask"]], minlength=len(sizes)) * vox.cell**3

    def cavity_status(label: int) -> str:
        return "fail" if p.process in ("sla", "sls", "mjf", "dmls") or _trapped(float(trapped_in[label]), vox.cell) else "warn"

    # The row fails on a cavity that traps support, not on crumbs summed across the part.
    trapped = any(cavity_status(label) == "fail" for label in sealed)
    cavities = ndimage.find_objects(labels)
    selected = sorted(sealed, key=lambda label: (cavity_status(label) != "fail", -sizes[label], label))
    regions = []
    for label in selected[:ctx.limit]:
        bounds = cavities[label-1]
        indexes = np.argwhere(labels[bounds] == label) + np.array([s.start for s in bounds])
        regions.append(_voxel_region(ctx, indexes, classification="sealed_cavity", status=cavity_status(label)))
    # Voxel components are welded by position, unlike display CAD tessellation vertices.
    bodies, _ = ndimage.label(vox.solid)
    floating = []
    slices = ndimage.find_objects(bodies)
    peel, data = ctx.peel, support_data(ctx)
    support_ids = np.flatnonzero(data["needed"])
    xy, z = peel.xy_for_cells(peel.cells[support_ids]), peel.z[support_ids]
    order = np.argsort(xy[:,0])  # so that each body only looks at the columns in its own strip
    xy, z = xy[order], z[order]
    for label, bounds in enumerate(slices, 1):
        if bounds is None or p.process in ("sls", "mjf"):
            continue
        lowest = vox.origin[2] + bounds[2].start * vox.cell
        if lowest <= vox.cell + .05:
            continue
        # A modeled support path is present when a requested support column reaches
        # this component's XY footprint and its lowest material surface.
        indexes = np.argwhere(bodies[bounds] == label) + np.array([s.start for s in bounds])
        points = vox.centers(indexes)
        low = points.min(axis=0)
        high = points.max(axis=0)
        strip = slice(np.searchsorted(xy[:,0], low[0]-vox.cell, side="left"),
                      np.searchsorted(xy[:,0], high[0]+vox.cell, side="right"))
        supported = ((xy[strip,1] >= low[1]-vox.cell) & (xy[strip,1] <= high[1]+vox.cell) &
                     (z[strip] <= lowest+2*vox.cell)).any()
        if not supported:
            tids = g.centred_in(low-vox.cell, high+vox.cell)
            floating.append(ctx.region(tids, center=points.mean(axis=0),
                                       volume_mm3=len(indexes)*vox.cell**3, z_mm=lowest,
                                       classification="floating_body", status="fail"))
    shown, omitted = _ranked(floating + regions, ctx.limit, lambda r: -r["volume_mm3"])
    omitted += len(sealed) - len(regions)
    status = ("fail" if floating or (len(sealed) and p.process in ("sla", "sls", "mjf", "dmls")) or trapped
              else "warn" if len(sealed) else "pass")
    fix = ["Add appropriately sized escape openings for trapped resin or powder; consult the process provider."] if len(sealed) and p.process in ("sla", "sls", "mjf", "dmls") else []
    if len(sealed) and p.process == "fdm":
        fix.append("sealed cavity: make ceiling bridgeable, split part, or add a support-removal access opening")
    if floating:
        fix.append("join floating bodies to material reaching the bed or add a support path")
    return row("internal_voids", status,
               f"{len(sealed)} sealed cavities ({void_volume:.1f} mm3); {len(floating)} floating bodies without a support path.",
               {"sealed_cavities": len(sealed), "void_volume_mm3": void_volume,
                "floating_bodies": len(floating), "enclosed_support_mm3": enclosed, "voxel_mm": vox.cell},
               {"access_mm": p.access_mm},
               shown, fix, omitted, ctx.detail)


def bed_adhesion(ctx: CheckContext) -> dict:
    g, p = ctx.geom, ctx.params
    contact = (g.normal_z < -.99) & g.on_bed(p.layer_height_mm+1e-6)
    area = float(g.areas[contact].sum())
    height = float(g.bounds[1,2])
    tip = height/math.sqrt(area) if area > 0 else math.inf
    volume = g.signed_volumes[1]
    if abs(volume) > 1e-9:
        com = g.summed(lambda part: g.centroids_of(part, 4)*(g.triple_products_of(part)/6)[:,None])/volume
    else:
        com = g.summed(g.centroids_of)/len(g.areas)
    inside, footprint_diag = False, 0.
    if contact.any():
        xy = np.unique(g.corners_of(contact)[:,:,:2].reshape(-1,2),axis=0)
        footprint_diag = float(np.linalg.norm(np.ptp(xy,axis=0)))
        try:
            hull = ConvexHull(xy)
            inside = bool(np.all(hull.equations[:,:2] @ com[:2] + hull.equations[:,2] <= 1e-6))
        except QhullError:
            inside = False
    warp = p.process == "fdm" and p.material.upper() in ("ABS","ASA","PC","NYLON","PA","PA6","PA12") and footprint_diag > 150
    status = "warn" if area < 50 or tip > 4 or not inside or warp else "pass"
    return row("bed_adhesion",status,
               f"First-layer contact {area:.1f} mm2; height {height:.3f} mm; tip ratio {tip:.3f}; COM {'inside' if inside else 'outside'} contact hull.",
               {"contact_area_mm2":area,"height_mm":height,"tip_ratio":tip,"com_inside_contact_hull":inside,
                "center_of_mass":g.model_points(com.reshape(1,3))[0],"footprint_diagonal_mm":footprint_diag,"warp_risk":warp},
               {"minimum_contact_area_mm2":50,"maximum_tip_ratio":4,"warp_diagonal_mm":150},
               fix=(["brim 5 mm; reorient onto a larger stable face"] if status == "warn" else []) +
               (["use enclosure and brim for warp-prone material"] if warp else []))


def build_volume(ctx: CheckContext) -> dict:
    from .orient import best_bed_yaw
    p,g = ctx.params,ctx.geom
    if p.bed_size_mm is None:
        return row("build_volume","not_applicable","No printable bed size supplied.")
    if p.process == "dmls":
        # The supplier picks the print orientation, so any way up that fits will do.
        size, limit = np.sort(g.bounds[1]-g.bounds[0]), np.sort(p.bed_size_mm)
        fits = bool(np.all(size <= limit+1e-6))
        return row("build_volume", "pass" if fits else "fail",
                   f"Part {size[2]:.1f} x {size[1]:.1f} x {size[0]:.1f} mm; build envelope {limit[2]:g} x {limit[1]:g} x {limit[0]:g} mm.",
                   {"fits_bed": fits, "size_mm": size, "overflow_mm": np.maximum(size-limit, 0)},
                   {"bed_size_mm": p.bed_size_mm},
                   fix=[] if fits else ["split the part into bolted or welded pieces, or choose a supplier with a larger machine"])
    yaw,footprint,fits = best_bed_yaw(g,p)
    height = float(g.bounds[1,2])
    overflow = np.maximum(np.array([*footprint,height])-np.array(p.bed_size_mm),0)
    return row("build_volume","pass" if fits else "fail",
               f"Best yaw adjustment {yaw:.3f} deg: {footprint[0]:.3f} x {footprint[1]:.3f} x {height:.3f} mm; overflow {overflow[0]:.3f}, {overflow[1]:.3f}, {overflow[2]:.3f} mm.",
               {"fits_bed":fits,"yaw_adjustment_deg":yaw,"footprint_mm":footprint,"height_mm":height,
                "overflow_mm":overflow,"fits_at_current_yaw":bool(np.all(g.bounds[1]-g.bounds[0] <= np.array(p.bed_size_mm)+1e-6))},
               {"bed_size_mm":p.bed_size_mm},fix=[] if fits else ["split part, scale down, or choose another build orientation"])


def estimate(ctx: CheckContext, support_volume: float = 0.) -> dict:
    """Ranking estimate: finite-volume shells/infill, flow time and 2 s/layer overhead.

    Does not account for acceleration, travel, cooling, raft, or slicer-specific
    toolpath decisions. It must never be presented as measured slicer truth.
    """
    g,p = ctx.geom,ctx.params
    volume = abs(float(g.signed_volumes[0]/6))
    side = float(g.areas[np.abs(g.normal_z) < .5].sum())
    horizontal = float(g.areas[np.abs(g.normal_z) >= .5].sum())
    shell = min(volume, side*p.walls*p.line_width_mm + horizontal*p.top_bottom_mm)
    material = shell+p.infill_fraction*max(volume-shell,0)
    support_mat = support_volume*p.support_density
    layers = math.ceil(float(g.bounds[1,2])/p.layer_height_mm)
    total = material+support_mat
    return {"part_volume_mm3":volume,"support_volume_mm3":support_volume,
            "material_g":total*p.filament_density_g_cm3/1000,
            "support_g":support_mat*p.filament_density_g_cm3/1000,
            "time_h":(total/p.volumetric_speed_mm3_s+layers*2)/3600,"layers":layers,
            "support_share":support_mat/total if total>0 else 0.,
            "method":"deterministic shell/infill/flow ranking estimate, not slicer output"}

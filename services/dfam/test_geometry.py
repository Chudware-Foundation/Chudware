"""Hermetic numerical geometry fixtures; no engine or files."""
import tracemalloc

import numpy as np
import pytest

from . import geometry
from .geometry import (BuildGeometry, depth_peel, fit_cylinder, fit_cylinder_patches, surface_samples,
                       voxelize)
from .mesh import PrintMesh, blocks


def box(lower=(0, 0, 0), upper=(10, 10, 10), inverted=False):
    vertices = np.array([[0, 0, 0], [1, 0, 0], [1, 1, 0], [0, 1, 0],
                         [0, 0, 1], [1, 0, 1], [1, 1, 1], [0, 1, 1]], dtype=float)
    vertices = np.asarray(lower) + vertices * (np.asarray(upper) - lower)
    triangles = np.array([[0, 2, 1], [0, 3, 2], [4, 5, 6], [4, 6, 7],
                          [0, 1, 5], [0, 5, 4], [1, 2, 6], [1, 6, 5],
                          [2, 3, 7], [2, 7, 6], [3, 0, 4], [3, 4, 7]])
    return PrintMesh.from_arrays(vertices, triangles[:, ::-1] if inverted else triangles)


def joined(*meshes):
    triangles, vertices, offset = [], [], 0
    for mesh in meshes:
        vertices.append(mesh.vertices)
        triangles.append(mesh.triangles + offset)
        offset += len(mesh.vertices)
    return PrintMesh.from_arrays(np.concatenate(vertices), np.concatenate(triangles))


def test_translated_rotated_build_frame_round_trip_and_winding():
    mesh = box((7, -3, 20), (11, 4, 23))
    geom = BuildGeometry(mesh, (1, 2, -3), yaw_deg=37)
    direction = np.array([1., 2., -3.]) / np.sqrt(14)
    np.testing.assert_allclose(geom.rotation @ direction, [0, 0, 1], atol=1e-14)
    np.testing.assert_allclose(geom.rotation.T @ geom.rotation, np.eye(3), atol=1e-14)
    np.testing.assert_allclose(geom.model_points(geom.vertices), mesh.vertices, atol=1e-13)
    assert geom.bounds[0, 2] == 0
    assert geom.z_min == pytest.approx((mesh.vertices @ geom.rotation.T)[:, 2].min())
    original = BuildGeometry(mesh)
    np.testing.assert_allclose(geom.normals_of(slice(None)), original.normals_of(slice(None)) @ geom.rotation.T, atol=1e-14)
    np.testing.assert_allclose(geom.areas, original.areas)
    antiparallel = BuildGeometry(mesh, (0, 0, -1))
    np.testing.assert_array_equal(antiparallel.rotation, np.diag([1, -1, -1]))


def test_cube_peel_deduplicates_seams_and_retains_triangle_provenance():
    geom = BuildGeometry(box())
    peel = depth_peel(geom, cell=1)
    assert peel.shape == (10, 10)
    np.testing.assert_array_equal(peel.cells, np.repeat(np.arange(100), 2))
    np.testing.assert_allclose(peel.z, np.tile([0, 10], 100))
    np.testing.assert_array_equal(peel.sign, np.tile([-1, 1], 100))
    np.testing.assert_array_equal(peel.sign, np.sign(geom.normal_z[peel.tri]))
    xy = peel.xy_for_cells(peel.cells)
    t = geom.corners_of(peel.tri)
    assert np.all(xy >= t[:, :, :2].min(axis=1) - 1e-12)
    assert np.all(xy <= t[:, :, :2].max(axis=1) + 1e-12)
    repeated = depth_peel(geom, cell=1)
    np.testing.assert_array_equal(peel.tri, repeated.tri)
    voxels = voxelize(geom, cell=1)
    assert voxels.solid.sum() == 1000
    assert voxels.solid.shape == (12, 12, 12)
    np.testing.assert_array_equal(voxels.solid[1:-1, 1:-1, 1:-1], True)
    for axis in range(3):
        assert not np.take(voxels.solid, [0, -1], axis=axis).any()
    np.testing.assert_allclose(voxels.centers([[1, 1, 1], [10, 10, 10]]), [[.5, .5, .5], [9.5, 9.5, 9.5]])


def test_inverted_inner_cube_is_a_cavity_with_correct_normals():
    geom = BuildGeometry(joined(box(), box((3, 3, 3), (7, 7, 7), inverted=True)))
    peel = depth_peel(geom, cell=1)
    column = 4 * peel.shape[1] + 4
    selected = peel.cells == column
    np.testing.assert_allclose(peel.z[selected], [0, 3, 7, 10])
    np.testing.assert_array_equal(peel.sign[selected], [-1, 1, -1, 1])
    voxels = voxelize(geom, cell=1)
    assert voxels.solid.sum() == 1000 - 64
    assert not voxels.solid[4:8, 4:8, 4:8].any()


@pytest.mark.parametrize("second", [box((5, 0, 0), (15, 10, 10)),
                                   box((0, 0, 0), (10, 10, 15)),
                                   box((0, 0, 10), (10, 10, 20))])
def test_overlapping_and_touching_boxes_are_union_not_parity(second):
    geom = BuildGeometry(joined(box(), second))
    voxels = voxelize(geom, cell=1)
    centers = voxels.centers(np.indices(voxels.solid.shape).reshape(3, -1).T)
    in_first = np.all((centers >= 0) & (centers < 10), axis=1)
    bounds = np.stack((second.vertices.min(axis=0), second.vertices.max(axis=0)))
    in_second = np.all((centers >= bounds[0]) & (centers < bounds[1]), axis=1)
    np.testing.assert_array_equal(voxels.solid.ravel(), in_first | in_second)
    peel = depth_peel(geom, cell=1)
    duplicate = (peel.cells[1:] == peel.cells[:-1]) & (np.diff(peel.z) <= 1e-6)
    assert not duplicate.any()


def test_union_surface_flags_exclude_buried_faces_and_keep_cavity_boundaries():
    geom = BuildGeometry(joined(box(), box((0, 0, 5), (10, 10, 15))))
    peel = depth_peel(geom, cell=1)
    column = peel.cells == 44
    np.testing.assert_allclose(peel.z[column], [0, 5, 10, 15])
    np.testing.assert_array_equal(peel._crossing_winding[column], [1, 1, -1, -1])
    np.testing.assert_array_equal(peel._active_surface[column], [True, False, False, True])
    shared_bottom = depth_peel(BuildGeometry(joined(box(), box((0, 0, 0), (10, 10, 15)))), 1)
    column = shared_bottom.cells == 44
    np.testing.assert_array_equal(shared_bottom._crossing_winding[column], [2, -1, -1])
    np.testing.assert_array_equal(shared_bottom._active_surface[column], [True, False, True])
    cavity = depth_peel(BuildGeometry(joined(box(), box((3, 3, 3), (7, 7, 7), True))), 1)
    np.testing.assert_array_equal(cavity._active_surface[cavity.cells == 44], True)
    contact = depth_peel(BuildGeometry(joined(box(), box((0, 0, 10), (10, 10, 20)))), 1)
    np.testing.assert_allclose(contact.z[contact.cells == 44], [0, 20])


def test_sloped_triangle_raster_returns_all_and_only_covered_centers():
    mesh = PrintMesh.from_arrays([[0, 0, 0], [4, 0, 4], [0, 4, 8]], [[0, 1, 2]])
    peel = depth_peel(BuildGeometry(mesh), 1)
    xy = peel.xy_for_cells(peel.cells)
    np.testing.assert_allclose(peel.z, xy[:, 0] + 2 * xy[:, 1])
    assert np.all(xy.sum(axis=1) <= 4)
    # Four rows of 4,3,2,1 centres, including the owned hypotenuse.
    np.testing.assert_array_equal(peel.cells, [0, 1, 2, 3, 4, 5, 6, 8, 9, 12])


def test_unwelded_triangle_soup_voxel_occupancy_matches_welded_cube():
    mesh = box()
    soup = PrintMesh.from_arrays(mesh.vertices[mesh.triangles].reshape(-1, 3), np.arange(36).reshape(-1, 3))
    np.testing.assert_array_equal(voxelize(BuildGeometry(mesh), 1).solid,
                                  voxelize(BuildGeometry(soup), 1).solid)


@pytest.mark.parametrize("requested_pitch", [.01, 1e-300])
def test_grid_limits_include_padding_and_anisotropic_shapes(requested_pitch):
    geom = BuildGeometry(box((0, 0, 0), (100, 2, 1)))
    peel = depth_peel(geom, cell=requested_pitch, max_cells=75)
    assert np.prod(peel.shape) <= 75
    assert peel.cell > .01
    voxels = voxelize(geom, cell=requested_pitch, max_cells=120)
    assert voxels.solid.size <= 120
    for axis in range(3):
        assert not np.take(voxels.solid, [0, -1], axis=axis).any()
    assert np.all(voxels.origin <= geom.bounds[0] - voxels.cell)
    assert np.all(voxels.origin + np.array(voxels.solid.shape) * voxels.cell >= geom.bounds[1] + voxels.cell - 1e-10)
    with pytest.raises(ValueError):
        voxelize(geom, cell=1, max_cells=26)


def cylinder_samples(concave=False, taper=0):
    theta = np.tile(np.linspace(0, 2 * np.pi, 64, endpoint=False), 5)
    z = np.repeat(np.linspace(-8, 8, 5), 64)
    radius = 4 + taper * z
    points = np.column_stack((radius * np.cos(theta), radius * np.sin(theta), z))
    normals = np.column_stack((np.cos(theta), np.sin(theta), np.full(len(theta), -taper)))
    normals /= np.linalg.norm(normals, axis=1)[:, None]
    rotation = BuildGeometry(box(), (2, -3, 5), 23).rotation
    return points @ rotation.T + [30, -15, 7], (-normals if concave else normals) @ rotation.T, rotation[:, 2]


@pytest.mark.parametrize("concave", [False, True])
def test_cylinder_fit_recovers_axis_radius_center_and_concavity(concave):
    points, normals, axis = cylinder_samples(concave)
    fit = fit_cylinder(points, normals)
    assert fit is not None
    assert abs(np.dot(fit["axis"], axis)) == pytest.approx(1)
    np.testing.assert_allclose(fit["center"], [30, -15, 7], atol=1e-12)
    assert fit["radius"] == pytest.approx(4)
    assert fit["residual"] < 1e-12
    assert fit["concave"] == concave


def test_cylinder_fit_rejects_planes_cones_and_non_circular_sides():
    x, y = np.meshgrid(np.arange(5), np.arange(5))
    points = np.column_stack((x.ravel(), y.ravel(), np.zeros(25)))
    assert fit_cylinder(points, np.tile([0, 0, 1], (25, 1))) is None
    points, normals, _ = cylinder_samples(taper=.2)
    assert fit_cylinder(points, normals) is None
    points, normals, _ = cylinder_samples()
    points[:, 0] *= 1.6
    assert fit_cylinder(points, normals) is None


def test_surface_samples_preserve_area_and_cavity_normal_provenance():
    geom = BuildGeometry(joined(box(), box((3, 3, 3), (7, 7, 7), inverted=True)))
    points, normals, triangle, weights = surface_samples(geom, max_samples=101)
    assert weights.sum() == pytest.approx(600 + 96)
    np.testing.assert_allclose(np.bincount(triangle, weights=weights), geom.areas)
    np.testing.assert_allclose(normals, geom.normals_of(triangle))
    # Barycentric coordinates lie on their associated triangle, not in its box.
    t = geom.corners_of(triangle)
    np.testing.assert_allclose(np.einsum("ij,ij->i", points - t[:, 0], normals), 0, atol=1e-12)
    for tri in range(len(geom.areas)):
        np.testing.assert_allclose(points[np.flatnonzero(triangle == tri)[0]], geom.centroids_of([tri])[0])
    again = surface_samples(geom, max_samples=101)
    for actual, expected in zip(again, (points, normals, triangle, weights)):
        np.testing.assert_array_equal(actual, expected)
    _, _, triangle, weights = surface_samples(geom, max_samples=7)
    assert weights.sum() == pytest.approx(696)
    assert np.all((triangle >= 0) & (triangle < len(geom.areas)))


def test_patches_fitted_together_match_one_at_a_time():
    # Bores and pins of two facet counts, a cone and a flat, in one mesh.
    corners, patches = [], []
    for k, (count, radius, taper, sign) in enumerate(
            [(24, 4, 0, 1), (24, 2.5, 0, -1), (24, 3, .3, 1), (36, 6, 0, -1), (36, 1, 0, 1), (24, 9, 0, 1)]):
        turn = np.linspace(0, 2 * np.pi, count + 1)
        low = np.column_stack((radius * np.cos(turn), radius * np.sin(turn), 0 * turn))
        high = low * [1 + taper, 1 + taper, 1] + [0, 0, 5]
        a, b, c, d = low[:-1], low[1:], high[1:], high[:-1]
        side = np.concatenate((np.stack((a, b, c), axis=1), np.stack((a, c, d), axis=1)))[:, ::sign]
        first = sum(map(len, corners))
        corners.append(side @ BuildGeometry(box(), (k + 1, -3, 5), 23).rotation.T + [30 * k, -15, 7])
        patches.append(np.arange(first, first + 2 * count))
    flat = np.arange(12)[:, None, None] + np.array([[0, 0, 0], [1, 0, 0], [0, 1, 0]], dtype=float)
    patches.append(np.arange(sum(map(len, corners)), sum(map(len, corners)) + 12))
    corners.append(flat * [1, 1, 0])
    patches.append(patches[0][:1])
    corners = np.concatenate(corners)
    geom = BuildGeometry(PrintMesh.from_arrays(corners.reshape(-1, 3), np.arange(corners.size // 3).reshape(-1, 3)))
    together = fit_cylinder_patches(geom, patches)
    assert [fit and (round(fit["radius"], 6), fit["concave"]) for fit in together] == [
        (4, False), (2.5, True), None, (6, True), (1, False), (9, False), None, None]
    for tids, fit in zip(patches, together):
        alone = fit_cylinder(geom.corners_of(tids).reshape(-1, 3), np.repeat(geom.normals_of(tids), 3, axis=0))
        assert (fit is None) == (alone is None)
        if fit:
            np.testing.assert_allclose(fit["axis"], alone["axis"], atol=1e-12)
            np.testing.assert_allclose(fit["center"], alone["center"], atol=1e-10)


def test_peel_is_the_same_in_smaller_batches(monkeypatch):
    rng = np.random.default_rng(5)
    corners = rng.uniform(0, 40, (400, 1, 3)) + rng.normal(size=(400, 3, 3)) * rng.choice([.1, 2, 15], (400, 1, 1))
    geom = BuildGeometry(PrintMesh.from_arrays(corners.reshape(-1, 3), np.arange(1200).reshape(-1, 3)))
    whole = depth_peel(geom, cell=.4)
    monkeypatch.setattr(geometry, "_PAIR_LIMIT", 500)
    batches = depth_peel(geom, cell=.4)
    assert len(whole.z) > 5000
    for name in ("cells", "z", "tri", "sign", "_crossing_winding", "_active_surface"):
        np.testing.assert_array_equal(getattr(batches, name), getattr(whole, name))


def test_geometry_is_the_same_in_smaller_blocks(monkeypatch):
    rng = np.random.default_rng(6)
    corners = rng.uniform(0, 40, (400, 1, 3)) + rng.normal(size=(400, 3, 3)) * rng.choice([.1, 2, 15], (400, 1, 1))
    mesh = PrintMesh.from_arrays(corners.reshape(-1, 3), np.arange(1200).reshape(-1, 3))
    whole = BuildGeometry(mesh, (1, 2, 3))
    monkeypatch.setattr(geometry, "blocks", lambda count: blocks(count, 7))
    parts = BuildGeometry(mesh, (1, 2, 3))
    for name in ("areas", "normal_z", "triangle_bounds", "signed_volumes"):
        np.testing.assert_array_equal(getattr(parts, name), getattr(whole, name))
    monkeypatch.undo()
    peel = depth_peel(whole, cell=.4)
    monkeypatch.setattr(geometry, "blocks", lambda count: blocks(count, 7))
    for name in ("cells", "z", "tri", "sign", "_crossing_winding", "_active_surface"):
        np.testing.assert_array_equal(getattr(depth_peel(whole, cell=.4), name), getattr(peel, name))


def test_a_fine_mesh_takes_little_more_than_its_own_arrays():
    """The triangles of a large assembly lie between the rays; nothing but the answer may grow with them."""
    step = np.arange(401) / 10
    x, y = np.meshgrid(step, step, indexing="ij")
    first = (np.arange(400)[:, None] * 401 + np.arange(400)).ravel()
    triangles = np.concatenate([np.stack([first, first + 401, first + 402], axis=1),
                                np.stack([first, first + 402, first + 1], axis=1)])
    mesh = PrintMesh.from_arrays(np.stack([x.ravel(), y.ravel(), np.sin(x + y).ravel()], axis=1), triangles)
    tracemalloc.start()
    try:
        geom = BuildGeometry(mesh)
        depth_peel(geom, cell=1)
        peak = tracemalloc.get_traced_memory()[1]
    finally:
        tracemalloc.stop()
    kept = sum(values.nbytes for values in (geom.vertices, geom.areas, geom.normal_z))
    assert peak < 1.5 * kept


def test_covered_cells_miss_none_of_a_triangle():
    """Slivers, edges along the grid and nearly vertical edges, against every cell of the grid."""
    rng = np.random.default_rng(8)
    corners = rng.uniform(0, 12, (240, 3, 2))
    corners[:60, 1] = corners[:60, 0] + rng.normal(size=(60, 2)) * 10. ** rng.uniform(-9, 0, (60, 1))
    corners[60:120, 1, 0] = corners[60:120, 0, 0] + rng.choice([0, 1e-13, 1e-10, 1e-7], 60)
    corners[120:180] = np.round(corners[120:180] * 4) / 4
    a, b, c = corners[:, 0], corners[:, 1], corners[:, 2]
    turn = (b - a)[:, 0] * (c - a)[:, 1] - (b - a)[:, 1] * (c - a)[:, 0]
    corners[turn < 0] = corners[turn < 0][:, [0, 2, 1]]
    corners = corners[turn != 0]
    cell, shape = .5, 24
    lower = np.maximum(np.ceil(corners.min(axis=1) / cell - .5).astype(np.int64), 0)
    upper = np.minimum(np.floor(corners.max(axis=1) / cell - .5).astype(np.int64), shape - 1)
    visited = np.zeros((len(corners), shape, shape), dtype=int)
    inside_box = (lower <= upper).all(axis=1)
    ids = np.flatnonzero(inside_box)
    for item, ix, iy in geometry._covered_cells(corners[ids], lower[ids], upper[ids], cell, np.zeros(2)):
        np.add.at(visited, (ids[item], ix, iy), 1)
    centre = (np.arange(shape) + .5) * cell
    x, y = centre[None, :, None], centre[None, None, :]
    covered = np.ones(visited.shape, dtype=bool)
    for i, j in ((0, 1), (1, 2), (2, 0)):
        p, q = corners[:, i, :, None, None], corners[:, j, :, None, None]
        covered &= (q[:, 0] - p[:, 0]) * (y - p[:, 1]) - (q[:, 1] - p[:, 1]) * (x - p[:, 0]) >= 0
    assert visited.max() == 1
    assert covered.sum() > 5000 and visited[covered].all()
    assert visited.sum() < 1.02 * covered.sum()  # and hardly any that it does not cover

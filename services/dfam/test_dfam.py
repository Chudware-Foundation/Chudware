"""Consumer-visible DFAM thresholds; wall integration uses the native engine."""
from __future__ import annotations
from dataclasses import replace
import time
from types import SimpleNamespace
import numpy as np
import pytest
import trimesh
from services.mcp import core_bridge

from . import FaceInfo, PrintMesh, PrintParams, analyze_printability, frame_for_build_dir, load_mesh_file
from . import checks as dfam_checks
from .geometry import BuildGeometry


def box(size, center=(0,0,0)):
    mesh = trimesh.creation.box(extents=size)
    mesh.apply_translation(center)
    return mesh


def mesh_of(*parts, attributed=False):
    joined = trimesh.util.concatenate(parts)
    mesh = PrintMesh.from_arrays(joined.vertices, joined.faces)
    if attributed:
        mesh.faces = [FaceInfo("plane:1",1,0,"extrude:1")]
    return mesh


def check(mesh, name, params=None, **kwargs):
    result = analyze_printability(mesh, params or PrintParams(), checks=[name], **kwargs)
    return result["checks"][0]


def slot(width):
    return mesh_of(box((2,10,10),(-width/2-1,0,5)),
                   box((2,10,10),(width/2+1,0,5)),
                   box((width+4,10,2),(0,0,11)), attributed=True)


def annulus_hole(diameter, horizontal=False):
    tube = trimesh.creation.annulus(r_min=diameter/2, r_max=5, height=10, sections=64)
    normals = tube.face_normals
    triangles = tube.triangles_center
    inner = (np.abs(normals[:,2]) < .1) & (np.einsum("ij,ij->i", normals[:,:2], triangles[:,:2]) < 0)
    if horizontal:
        tube.apply_transform(trimesh.transformations.rotation_matrix(np.pi/2,[1,0,0]))
    return PrintMesh(tube.vertices, tube.faces, np.where(inner,1,0),
                     [FaceInfo("outer",1,0,"base"),FaceInfo("hole",1,1,"bore")])


def test_open_concave_fillet_is_not_a_hole():
    tube = trimesh.creation.annulus(r_min=.6, r_max=5, height=10, sections=64)
    normals, centers = tube.face_normals, tube.triangles_center
    inner = ((np.abs(normals[:, 2]) < .1) &
             (np.einsum("ij,ij->i", normals[:, :2], centers[:, :2]) < 0))
    # Four distinct pocket corners, each a quarter of a concave cylinder.
    quarter = inner & (centers[:, 0] > 0) & (centers[:, 1] > 0)
    pieces = []
    for x, y in ((0, 0), (10, 0), (0, 10), (10, 10)):
        part = tube.submesh([np.flatnonzero(quarter)], append=True, repair=False)
        part.apply_translation([x, y, 0])
        pieces.append(part)
    joined = trimesh.util.concatenate(pieces)
    ids = np.repeat(np.arange(4), [len(p.faces) for p in pieces])
    corners = PrintMesh(joined.vertices, joined.faces, ids,
                        [FaceInfo(f"corner:{i}", 1, 1, "pocket") for i in range(4)])
    result = check(corners, "small_holes")
    assert result["metrics"]["holes"] == 0
    assert result["regions"] == []

    # A real bore split across two CAD faces must be combined before closure.
    split_ids = np.where(inner, np.where(centers[:, 0] >= 0, 1, 2), 0)
    split = PrintMesh(tube.vertices, tube.faces, split_ids,
                      [FaceInfo("outer", 1, 0, "base"),
                       FaceInfo("bore:a", 1, 1, "bore"),
                       FaceInfo("bore:b", 1, 1, "bore")])
    result = check(split, "small_holes")
    assert result["metrics"]["holes"] == 1
    assert result["regions"][0]["diameter_mm"] == pytest.approx(1.2, abs=.03)
    assert result["status"] == check(annulus_hole(1.2), "small_holes")["status"]


def test_thin_vertical_plate_fails_and_reports_model_location():
    m = mesh_of(box((.6,20,20),(10,30,40)), attributed=True)
    result = check(m,"min_wall")
    assert result["status"] == "fail"
    assert result["value_mm"] == pytest.approx(.6, abs=.05)
    assert result["limit_mm"] == pytest.approx(1.35)  # three 0.45 mm perimeters
    assert result["regions"][0]["classification"] == "vertical_wall"
    center = result["regions"][0]["centroid"]
    assert np.allclose(center,[10,30,40], atol=1)
    assert result["regions"][0]["faces"] == ["plane:1"]
    assert result["regions"][0]["built_by"] == ["extrude:1"]


def test_thin_rib_top_uses_width_instead_of_normal_ray_height():
    rib = box((.6, 6, 20), (10, 30, 40))
    top = rib.face_normals[:, 2] > .99
    mesh = PrintMesh(rib.vertices, rib.faces, top.astype(int),
                     [FaceInfo("rib_sides", 1, 0, "rib"),
                      FaceInfo("rib_top", 1, 0, "rib")])
    result = check(mesh, "min_wall")
    assert result["status"] == "fail"
    # A downward normal ray from this top reads the 20 mm height. Coverage by
    # the side's inscribed spheres must expose the 0.6 mm width on the top too,
    # measured across the rib: the top is part of a vertical wall, not a skin.
    region = next(r for r in result["regions"] if r["faces"] == ["rib_top"])
    assert region["status"] == "fail"
    assert region["classification"] == "vertical_wall"
    assert region["thickness_mm"] == pytest.approx(.6, abs=.1)
    assert region["thin_area_mm2"] > 0
    assert region["centroid"][2] == pytest.approx(50)
    assert result["metrics"]["measurement_basis"]["method"] == "inscribed_sphere"


def test_min_wall_mocked_unmeasured_is_not_an_adequate_wall(monkeypatch):
    def measure(method, params):
        assert method == "mesh_wall_thickness"
        count = params["counts"][2]
        return {"ok": True, "thickness": [None] * count, "opposing_cos": [None] * count,
                "wall_direction": [None] * count, "spacing_mm": .2, "n_blockers": 30}

    monkeypatch.setattr(core_bridge, "call", measure)
    result = check(mesh_of(box((20, 20, 20))), "min_wall")
    assert result["status"] == "not_evaluated"
    assert result["ok"] is None
    assert result["value_mm"] is None
    assert result["metrics"]["min_thickness_mm"] is None
    assert result["metrics"]["thin_area_mm2"] == 0
    assert result["metrics"]["knife_edge_area_mm2"] == 0
    assert result["metrics"]["gap_fill"]["area_mm2"] == 0
    assert result["metrics"]["measurement_basis"]["n_unmeasured"] == result["metrics"]["samples"]
    assert result["regions"] == [] and result["fix"] == []
    assert "No opposing wall measured" in result["note"]
    assert "search" not in result["note"].lower()


def test_min_wall_mocked_null_samples_do_not_become_thin_regions(monkeypatch):
    mesh = mesh_of(box((20, 20, 20)), attributed=True)
    geom = BuildGeometry(mesh)
    tids = np.flatnonzero(np.abs(geom.normals[:, 2]) < .5)[:2]
    samples = (geom.centroids[tids], geom.normals[tids], tids, np.array([7., 3.]))
    monkeypatch.setattr(dfam_checks, "surface_samples", lambda _: samples)
    monkeypatch.setattr(core_bridge, "call", lambda *_: {
        "ok": True, "thickness": [None, .6], "opposing_cos": [None, -1.],
        "wall_direction": [None, (-samples[1][1]).tolist()], "spacing_mm": .2, "n_blockers": 30})
    result = check(mesh, "min_wall")
    assert result["status"] == "fail"
    assert result["value_mm"] == pytest.approx(.6)
    assert result["metrics"]["thin_area_mm2"] == 3
    assert result["metrics"]["measurement_basis"]["n_unmeasured"] == 1
    assert len(result["regions"]) == 1
    assert result["regions"][0]["thin_area_mm2"] == 3
    np.testing.assert_allclose(result["regions"][0]["centroid"],
                               geom.model_points(samples[0][1:])[0], atol=.001)


@pytest.mark.parametrize("thickness,opposing,horizontal,params,status,classification,gap", [
    (.6, -1., False, PrintParams(), "fail", "vertical_wall", "pass"),
    (.2, -.8, False, PrintParams(), "warn", "knife_edge", "pass"),
    (.2, -.9, False, PrintParams(), "fail", "vertical_wall", "pass"),
    (.5, -1., True, PrintParams(min_wall_mm=.4, nozzle_mm=.3), "fail", "horizontal_skin", "pass"),
    (.8, -1., False, PrintParams(min_wall_mm=.4), "fail", "vertical_wall", "pass"),
    (1.6, -1., False, PrintParams(), "pass", None, "warn"),
    (1.8, -1., False, PrintParams(), "pass", None, "pass"),
    (.3, -1., False, PrintParams(min_wall_mm=.2), "fail", "vertical_wall", "pass"),
    (.3, -1., False, PrintParams(process="sla", min_wall_mm=.2), "pass", None, "pass"),
    (.3, -1., False, PrintParams(process="sls", min_wall_mm=.2), "pass", None, "pass"),
    (.3, -1., False, PrintParams(process="mjf", min_wall_mm=.2), "pass", None, "pass"),
])
def test_min_wall_mocked_print_semantics(monkeypatch, thickness, opposing, horizontal,
                                        params, status, classification, gap):
    mesh = mesh_of(box((20, 20, 20)), attributed=True)
    geom = BuildGeometry(mesh)
    tids = np.flatnonzero((np.abs(geom.normals[:, 2]) > .99) if horizontal else
                         (np.abs(geom.normals[:, 2]) < .5))[:1]
    samples = (geom.centroids[tids], geom.normals[tids], tids, np.array([5.]))
    monkeypatch.setattr(dfam_checks, "surface_samples", lambda _: samples)
    monkeypatch.setattr(core_bridge, "call", lambda *_: {
        "ok": True, "thickness": [thickness], "opposing_cos": [opposing],
        "wall_direction": [(-samples[1][0]).tolist()], "spacing_mm": .1, "n_blockers": 100})
    result = check(mesh, "min_wall", params)
    assert result["status"] == status
    assert result["value_mm"] == pytest.approx(thickness)
    assert result["metrics"]["gap_fill"]["status"] == gap
    assert result["metrics"]["knife_edge_area_mm2"] == (5 if classification == "knife_edge" else 0)
    if classification is None:
        assert result["regions"] == []
    else:
        region = result["regions"][0]
        assert region["classification"] == classification
        assert region["thin_area_mm2"] == 5
        if horizontal:
            assert region["layers"] == pytest.approx(thickness / params.layer_height_mm, abs=.001)
            assert region["perimeters"] is None
        else:
            assert region["perimeters"] == pytest.approx(thickness / params.line_width_mm, abs=.001)
            assert region["layers"] is None


def test_min_wall_mocked_engine_failure_propagates_without_fallback(monkeypatch):
    calls = []

    def unavailable(method, _params):
        calls.append(method)
        raise RuntimeError("native thickness unavailable")

    monkeypatch.setattr(core_bridge, "call", unavailable)
    with pytest.raises(RuntimeError, match="native thickness unavailable"):
        check(mesh_of(box((20, 20, 20))), "min_wall")
    assert calls == ["mesh_wall_thickness"]


def knife_wedge(x=0.):
    """A 30 mm tall prism whose 40° tip (at `x`) runs to zero thickness."""
    half = np.tan(np.radians(20)) * 30
    profile = [(x, 0), (x + 30, -half), (x + 30, half)]
    vertices = np.array([[px, py, z] for z in (0, 30) for px, py in profile], dtype=float)
    faces = np.array([[0, 2, 1], [3, 4, 5], [0, 1, 4], [0, 4, 3], [1, 2, 5], [1, 5, 4],
                      [2, 0, 3], [2, 3, 5]])
    wedge = trimesh.Trimesh(vertices, faces, process=False)
    wedge.fix_normals()
    return wedge


def one_face_per_part(*parts):
    """Each part is one CAD face built by its own feature, so each part is its own region."""
    joined = trimesh.util.concatenate(parts)
    tri_face = np.repeat(np.arange(len(parts)), [len(p.faces) for p in parts])
    return PrintMesh(joined.vertices, joined.faces, tri_face,
                     [FaceInfo(f"plane:{i}", 1, 0, f"extrude:{i}") for i in range(len(parts))])


def test_knife_edge_wedge_warns_instead_of_failing_as_a_wall():
    # The slicer feathers the last fraction of a millimetre of the tip, which is not a wall
    # that is too thin to print.
    result = check(mesh_of(knife_wedge(), attributed=True), "min_wall")
    assert result["status"] == "warn", result["note"]
    assert result["metrics"]["knife_edge_area_mm2"] > 0
    assert {r["classification"] for r in result["regions"]} == {"knife_edge"}


def test_failing_wall_is_never_cut_off_by_thinner_knife_edge_warnings():
    # 6-axis trace (2026-10-10): six knife edges (thinner, warn) sorted ahead of the one failing
    # 0.6 mm wall, and the 5-region limit dropped the wall, so the failing row had no location.
    wedges = [knife_wedge(40. * i) for i in range(6)]
    m = one_face_per_part(box((.6, 20, 20), (-20, 0, 10)), *wedges)
    result = check(m, "min_wall")
    assert result["status"] == "fail", result["note"]
    assert len(result["regions"]) == 5
    wall = result["regions"][0]
    assert wall["status"] == "fail" and wall["classification"] == "vertical_wall"
    assert wall["thickness_mm"] == pytest.approx(.6, abs=.05)
    assert wall["faces"] == ["plane:0"] and np.allclose(wall["centroid"], [-20, 0, 10], atol=1)
    assert all(r["classification"] == "knife_edge" for r in result["regions"][1:])
    assert result["regions_omitted"] == 2
    assert "2 more regions are not shown" in result["note"]
    full = check(m, "min_wall", detail=True)
    assert len(full["regions"]) == 7 and full["regions_omitted"] == 0
    assert [r["status"] for r in full["regions"]] == ["fail"] + ["warn"] * 6
    assert "not shown" not in full["note"]


def test_cube_passes_and_is_deterministic():
    m = mesh_of(box((20,20,20)), attributed=True)
    p = PrintParams(bed_size_mm=(220,220,250))
    a=analyze_printability(m,p)
    b=analyze_printability(m,p)
    assert a == b
    assert a["status"] == "pass"
    assert all(r["status"] == "pass" for r in a["checks"])
    assert a["estimate"]["part_volume_mm3"] == pytest.approx(8000)
    assert a["estimate"]["support_volume_mm3"] == 0


def test_cantilever_is_not_a_bridge_and_support_envelope():
    m=mesh_of(box((2,10,10),(0,0,5)),box((12,10,2),(5,0,11)),attributed=True)
    p=PrintParams(max_bridge_mm=10)
    result=analyze_printability(m,p,checks=["bridges","support","overhang"])
    rows={r["check"]:r for r in result["checks"]}
    assert rows["bridges"]["metrics"]["bridge_area_mm2"] == 0
    assert rows["support"]["metrics"]["support_volume_mm3"] == pytest.approx(1000,rel=.1)
    assert rows["overhang"]["metrics"]["area_mm2"] == pytest.approx(100,rel=.1)
    assert rows["support"]["metrics"]["enclosed_support_mm3"] == 0


@pytest.mark.parametrize("angle,needs_support", [(45, False), (46, True)])
@pytest.mark.parametrize("turn_deg", [0, 30, 45, 101])
def test_a_slope_at_the_limit_needs_no_support(angle, needs_support, turn_deg):
    """Meshes store rounded points, so a 45 degree face can measure 45.0001."""
    reach = 10 * np.tan(np.radians(angle))
    wedge = trimesh.convex.convex_hull([[x, y, z] for y in (0, 20) for x, z in
                                        ((0, 0), (5, 0), (5 + reach, 10), (0, 10))])
    wedge.apply_transform(trimesh.transformations.rotation_matrix(np.radians(turn_deg), [0, 0, 1]))
    points = np.asarray(wedge.vertices + [27.047, 38.007, 0], dtype=np.float32)
    area = check(PrintMesh.from_arrays(points, wedge.faces), "overhang")["metrics"]["area_mm2"]
    assert (area > 100) == needs_support
    assert needs_support or area == 0


def test_bridge_clean_sag_warning_and_failure_tiers():
    m=slot(6)
    clean=check(m,"bridges",PrintParams(max_bridge_mm=10))
    sag=check(m,"bridges",PrintParams(max_bridge_mm=4))
    fail=check(m,"bridges",PrintParams(max_bridge_mm=2))
    assert clean["status"] == "pass"
    assert clean["metrics"]["max_span_mm"] == pytest.approx(6,abs=.3)
    assert sag["status"] == "warn"
    assert fail["status"] == "fail"
    assert check(m,"overhang",PrintParams(max_bridge_mm=10))["metrics"]["area_mm2"] == 0
    assert check(m,"overhang",PrintParams(max_bridge_mm=2))["metrics"]["area_mm2"] > 40


def test_sealed_void_and_unremovable_ceiling_support():
    outer=box((20,20,20))
    inner=box((10,10,10))
    inner.invert()
    m=mesh_of(outer,inner,attributed=True)
    result=check(m,"internal_voids",PrintParams(max_bridge_mm=4))
    assert result["metrics"]["sealed_cavities"] == 1
    assert result["metrics"]["void_volume_mm3"] == pytest.approx(1000,rel=.1)
    assert result["status"] == "fail"
    sla=check(m,"internal_voids",PrintParams(process="sla"))
    assert sla["status"] == "fail"
    assert sla["metrics"]["sealed_cavities"] == 1
    assert check(m,"internal_voids",PrintParams(process="mjf"))["status"] == "fail"
    bridgeable=check(m,"internal_voids",PrintParams(max_bridge_mm=12))
    assert bridgeable["status"] == "warn"


def test_vertical_hole_thresholds_and_raw_mesh_reason():
    assert check(annulus_hole(.8),"small_holes")["status"] == "fail"
    warning=check(annulus_hole(2.5),"small_holes")
    assert warning["status"] == "warn"
    assert warning["regions"][0]["diameter_mm"] == pytest.approx(2.5,abs=.03)
    assert check(annulus_hole(4),"small_holes")["status"] == "pass"
    raw=check(mesh_of(box((20,20,20))),"small_holes")
    assert raw["status"] == "not_evaluated"
    assert "Raw mesh" in raw["note"]


def test_small_horizontal_hole_excluded_from_support():
    tube=annulus_hole(4,horizontal=True)
    row=check(tube,"overhang")
    assert row["metrics"]["self_supporting_holes"][0]["diameter_mm"] == pytest.approx(4,abs=.03)
    raw=PrintMesh.from_arrays(tube.vertices,tube.triangles)
    fitted=check(raw,"overhang")
    assert fitted["metrics"]["self_supporting_holes"][0]["diameter_mm"] == pytest.approx(4,abs=.03)
    assert check(raw,"small_holes")["status"] == "not_evaluated"


def test_pillar_and_warp_adhesion_warnings():
    result=check(mesh_of(box((5,5,60))),"bed_adhesion")
    assert result["status"] == "warn"
    assert result["metrics"]["contact_area_mm2"] == 25
    assert result["metrics"]["tip_ratio"] == 12
    assert check(mesh_of(box((160,20,10))),"bed_adhesion",PrintParams(material="ABS"))["metrics"]["warp_risk"]
    assert not check(mesh_of(box((160,20,10))),"bed_adhesion",PrintParams(material="ABS",process="sla"))["metrics"]["warp_risk"]


def test_build_volume_uses_diagonal_yaw_and_height_limit():
    p=PrintParams(bed_size_mm=(220,220,250))
    assert check(mesh_of(box((300,20,10))),"build_volume",p)["status"] == "fail"
    fitted=check(mesh_of(box((280,5,10))),"build_volume",p)
    assert fitted["status"] == "pass"
    assert not fitted["metrics"]["fits_at_current_yaw"]
    assert abs(fitted["metrics"]["yaw_adjustment_deg"]) > 10
    assert check(mesh_of(box((20,20,260))),"build_volume",p)["status"] == "fail"


def test_process_semantics_and_check_validation():
    m=mesh_of(box((20,20,20)),attributed=True)
    sls=analyze_printability(m,PrintParams(process="sls"))
    rows={r["check"]:r for r in sls["checks"]}
    assert all(rows[k]["status"] == "not_applicable" for k in ("overhang","support","bridges"))
    other=analyze_printability(m,PrintParams(process="cnc"))
    assert all(r["status"] == "not_applicable" for r in other["checks"])
    thin=mesh_of(box((.3,20,20)),attributed=True)
    p=PrintParams(min_wall_mm=.2,nozzle_mm=.4)
    assert check(thin,"min_wall",p)["status"] == "fail"
    for process in ("sla","sls"):
        assert check(thin,"min_wall",replace(p,process=process))["status"] == "pass"
    with pytest.raises(ValueError,match="unknown print checks"):
        analyze_printability(m,PrintParams(),checks=["unknown"])


def test_mesh_loading_and_doc_face_join(tmp_path):
    original=box((20,20,20))
    path=tmp_path/"cube.stl"
    original.export(path)
    loaded=load_mesh_file(path)
    assert check(loaded,"bed_adhesion")["metrics"]["contact_area_mm2"] == 400
    doc={"pos":original.vertices,"idx":original.faces,"faces":[{"body":3,"face_id":7,"first_tri":0,"tri_count":12,"surf_type":0}]}
    m=PrintMesh.from_doc_mesh(doc,[{"kind":"face","sid":"f7","body":3,"topo":7,"owner_feature":"base"}])
    assert m.faces[0].sid == "f7"
    assert m.tri_face.tolist() == [0]*12
    assert PrintMesh.from_doc_mesh(doc,[]).faces[0].sid is None


def test_rotation_is_model_to_build_and_antiparallel_stable():
    for d in ([0,0,1],[0,0,-1],[1,2,3]):
        r=frame_for_build_dir(d,30)
        assert np.allclose(r@ (np.array(d)/np.linalg.norm(d)),[0,0,1])
        assert np.allclose(r@r.T,np.eye(3))
        assert np.linalg.det(r) == pytest.approx(1)


def test_fifty_thousand_triangles_bounded_runtime():
    parts=[]
    for x in (-25,0,25):
        sphere=trimesh.creation.icosphere(subdivisions=5,radius=10)
        sphere.apply_translation([x,0,0])
        parts.append(sphere)
    m=mesh_of(*parts)
    assert len(m.triangles) >= 50000
    start=time.perf_counter()
    result=analyze_printability(m,PrintParams())
    elapsed=time.perf_counter()-start
    assert elapsed < 15
    assert result["estimate"]["part_volume_mm3"] == pytest.approx(3*4/3*np.pi*1000,rel=.01)


def test_welded_edges_keep_subset_order_direction_and_nonmanifold_seams():
    # Three separate pairs of STL vertices describe one edge. The fourth
    # triangle misses the welding tolerance and must stay separate.
    corners = np.array([
        [[0, 0, 0], [2, 0, 0], [0, 1, 0]],
        [[0, 0, 1], [2, 0, 0], [0, 0, 0]],
        [[2, 0, 0], [0, 0, 2], [0.00001, 0, 0]],
        [[0.0002, 0, 0], [2, 0, 0], [1, 1, 1]],
    ])
    mesh = PrintMesh.from_arrays(corners.reshape(-1, 3), np.arange(12).reshape(-1, 3))
    g = BuildGeometry(mesh, (0, 0, 1))
    left, right, corner = dfam_checks._edge_pairs(g, np.array([2, 0, 3, 1]))
    assert list(zip(left, right, corner)) == [(1, 3, 0), (3, 0, 1)]
    left, right, corner = dfam_checks._edge_pairs(g, np.array([1, 2]))
    assert list(zip(left, right, corner)) == [(0, 1, 1)]


def test_face_groups_keep_repeated_samples_in_order_including_unattributed_faces():
    mesh = mesh_of(box((5, 5, 5)))
    mesh.faces = [FaceInfo(str(i), 0, 0, None) for i in range(3)]
    mesh.tri_face[:6] = [1, -1, 0, 2, 1, -1]
    ctx = dfam_checks.CheckContext(BuildGeometry(mesh, (0, 0, 1)), PrintParams())
    assert list(ctx.groups([])) == []
    assert [g.tolist() for g in ctx.groups([4, 3, 1, 4, 5, 2, 0])] == [
        [1, 5], [2], [4, 4, 0], [3]]
    assert [g.tolist() for g in ctx.groups([5, 1, 2, 0, 4])] == [[5, 1], [2], [0, 4]]


def test_diagonal_bridge_reports_short_direction_span():
    m=slot(6)
    rotation=frame_for_build_dir([0,0,1],45)
    m.vertices=m.vertices @ rotation.T
    result=check(m,"bridges",PrintParams(max_bridge_mm=7))
    assert result["status"] == "pass"
    assert result["metrics"]["max_span_mm"] == pytest.approx(6,abs=.5)


def chamber(opening):
    """A 10 mm cube of air under a 2 mm ceiling; the only way in is a front slot `opening` wide."""
    width=(14-opening)/2
    center=(14+opening)/4
    return mesh_of(box((14,14,2),(0,0,1)), box((14,14,2),(0,0,13)),
                   box((2,10,10),(-6,0,7)),box((2,10,10),(6,0,7)),
                   box((14,2,10),(0,6,7)),
                   box((width,2,10),(-center,-6,7)),
                   box((width,2,10),(center,-6,7)),attributed=True)


def test_grown_cells_match_the_distance_transform():
    from scipy import ndimage
    from services.dfam.checks import _grown
    rng=np.random.default_rng(1)
    for shape in ((1,1,1),(1,9,20),(12,1,7),(17,13,1),(11,14,23)):
        for reach2 in (0,2,3,9,26,900):
            mask=rng.random(shape) < .02
            mask.flat[rng.integers(mask.size)]=True
            squares=np.rint(ndimage.distance_transform_edt(~mask)**2)
            assert np.array_equal(_grown(mask,reach2),squares <= reach2), (shape,reach2)
    assert not _grown(np.zeros((4,5,6),dtype=bool),9).any()


def test_support_removal_access_width_and_model_landing():
    p=PrintParams(max_bridge_mm=4,access_mm=3)
    narrow=check(chamber(1),"support",p)
    accessible=check(chamber(4),"support",p)
    assert narrow["status"] == "fail"
    assert narrow["metrics"]["enclosed_support_mm3"] > 100
    assert accessible["metrics"]["enclosed_support_mm3"] == 0
    assert accessible["status"] == "warn"
    assert accessible["metrics"]["landing_on_model_mm2"] > 50


def test_inaccessible_support_regions_locate_the_trapped_clusters():
    # 6-axis trace (2026-10-10): "79.75 mm3 inaccessible support" came with regions that only
    # described overall support demand, not where the support that no tool can reach is.
    p=PrintParams(max_bridge_mm=4,access_mm=3)
    narrow=check(chamber(1),"support",p)
    trapped=[r for r in narrow["regions"] if r["classification"] == "inaccessible_support"]
    assert trapped and narrow["regions"][0] is trapped[0], narrow["regions"]
    first=trapped[0]
    assert first["status"] == "fail" and first["cause"] == "narrow_opening"
    # The trapped support fills the chamber air: x and y in -5..5, z in 2..12 (model frame).
    lo,hi=np.array(first["bbox_mm"][0]),np.array(first["bbox_mm"][1])
    assert np.all(lo >= [-5.6,-7.6,1.4]) and np.all(hi <= [5.6,5.6,12.6]), first
    assert hi[2]-lo[2] > 8 and hi[0]-lo[0] > 6, first
    assert np.allclose(first["centroid"],[0,0,7],atol=1.5), first
    total=sum(r["volume_mm3"] for r in trapped)
    assert total == pytest.approx(narrow["metrics"]["enclosed_support_mm3"],rel=.01)
    assert "plane:1" in first["faces"]
    demand=[r for r in narrow["regions"] if r["classification"] == "support_demand"]
    assert demand and "status" not in demand[0]
    accessible=check(chamber(4),"support",p)
    assert not [r for r in accessible["regions"] if r["classification"] == "inaccessible_support"]
    # A sealed cavity: the support under its ceiling has no way out at all.
    inner=box((10,10,10))
    inner.invert()
    sealed=check(mesh_of(box((20,20,20)),inner,attributed=True),"support",p)
    cavity=sealed["regions"][0]
    assert cavity["classification"] == "inaccessible_support" and cavity["cause"] == "sealed_cavity"
    assert cavity["status"] == "fail"
    assert np.allclose(cavity["centroid"],[0,0,0],atol=1.5), cavity


def countersunk_bore():
    """Raw mesh: a 12 mm round block lying on its side with a 1.8 mm blind bore whose mouth
    flares through a tangent 1 mm round into the end face, so the bore, the flare and the end
    face are one crease-free surface (the 6-axis wrist STL's screw bores)."""
    arc=[(1.9+np.cos(a),8+np.sin(a)) for a in np.radians(np.linspace(90,180,10))]
    profile=np.array([(0,0),(6,0),(6,9)]+arc+[(.9,1),(0,1)])
    solid=trimesh.creation.revolve(profile,sections=48)
    if solid.volume < 0:
        solid.invert()
    solid.apply_transform(trimesh.transformations.rotation_matrix(np.pi/2,[1,0,0]))
    return PrintMesh.from_arrays(solid.vertices,solid.faces)


def test_raw_mesh_bore_behind_a_tangent_flare_is_a_self_supporting_hole():
    # 6-axis wrist (2026-10-12): the raw-STL route reported 35.8 mm3 of inaccessible support
    # (fail) inside two 1.8 mm horizontal screw bores. The smooth group welded each bore to
    # its countersink and the filleted faces, never fit a cylinder, so the bore crown was
    # counted as support demand; the CAD-document route saw the cylinder face (5.1 mm3, warn)
    # and PrusaSlicer emitted support only at the bore mouths.
    m=countersunk_bore()
    assert all(face.surf_type == 6 for face in m.faces)
    p=PrintParams(max_bridge_mm=4,access_mm=3)
    holes=check(m,"overhang",p)["metrics"]["self_supporting_holes"]
    assert [round(h["diameter_mm"],1) for h in holes] == [1.8], holes
    row=check(m,"support",p,detail=True)
    assert row["status"] != "fail", row["note"]
    # The straight bore runs along -Y from -1 to -8; its flared mouth is -8..-9.
    trapped=[r for r in row["regions"] if r["classification"] == "inaccessible_support"]
    inside=[r for r in trapped if -8 < r["centroid"][1] < -1
            and abs(r["centroid"][0]) < .9 and abs(r["centroid"][2]) < .9]
    assert not inside, inside
    assert trapped and all(r["status"] == "warn" for r in trapped), trapped


def test_tool_reach_is_a_ball_into_off_grid_ceiling_corners():
    # 6-axis upper arm (2026-10-12): every inaccessible support voxel sat 0.5 mm from a wall
    # and 1.5-1.73 mm from a tool centre. The 6-neighbour dilation reaches only 2/sqrt(3) mm
    # along a 3D diagonal, so wall/ceiling corners of a wide-open support region read as
    # enclosed (this open corner turned 45 deg to the grid reported 13.25 mm3 and failed).
    table=mesh_of(box((2,20,10),(1,10,5)),box((20,2,10),(10,1,5)),box((20,20,2),(10,10,11)))
    p=PrintParams(max_bridge_mm=4,access_mm=3)
    for yaw in (0,30,45):
        row=check(table,"support",p,yaw_deg=yaw)
        assert row["metrics"]["support_volume_mm3"] > 1000
        assert row["metrics"]["enclosed_support_mm3"] == 0, (yaw,row["note"])
        assert row["status"] != "fail"
    # A ball still does not pass a slot narrower than the tool, in any yaw.
    for opening in (1,2):
        for yaw in (0,45):
            narrow=check(chamber(opening),"support",p,yaw_deg=yaw)
            assert narrow["status"] == "fail" and narrow["metrics"]["enclosed_support_mm3"] > 300
    assert check(chamber(4),"support",p,yaw_deg=45)["metrics"]["enclosed_support_mm3"] == 0


def pocketed_ceiling(width):
    """A ceiling carried by two end walls; its underside has eight isolated `width` square
    blind pockets 3 mm deep."""
    parts=[box((30,20,2),(15,10,13)),box((2,20,14),(1,10,7)),box((2,20,14),(29,10,7))]
    xs=[0]+[v for x in (5,11,17,23) for v in (x,x+width)]+[30]
    ys=[0]+[v for y in (6,13) for v in (y,y+width)]+[20]
    parts += [box((b-a,20,3),((a+b)/2,10,10.5)) for a,b in zip(xs[::2],xs[1::2])]
    parts += [box((30,b-a,3),(15,(a+b)/2,10.5)) for a,b in zip(ys[::2],ys[1::2])]
    return mesh_of(*parts)


def test_separate_support_crumbs_do_not_add_up_to_a_trapped_body():
    # 6-axis turntable (2026-10-12): 50 separate crumbs of at most 1.125 mm3, every region a
    # warning, summed to 12.4 mm3 and failed the row. One body of 10 mm3 still fails.
    p=PrintParams(max_bridge_mm=.5,access_mm=3)
    row=check(pocketed_ceiling(1.5),"support",p,detail=True)
    crumbs=[r for r in row["regions"] if r["classification"] == "inaccessible_support"]
    assert len(crumbs) == 8 and all(r["status"] == "warn" and r["volume_mm3"] < 10 for r in crumbs), crumbs
    assert row["metrics"]["enclosed_support_mm3"] > 10
    assert row["status"] == "warn", row["note"]
    assert check(chamber(1),"support",PrintParams(max_bridge_mm=4,access_mm=3))["status"] == "fail"
    # Sealed cavities keep failing both rows.
    inner=box((10,10,10))
    inner.invert()
    sealed=mesh_of(box((20,20,20)),inner,attributed=True)
    assert check(sealed,"support",PrintParams(max_bridge_mm=4))["status"] == "fail"
    assert check(sealed,"internal_voids",PrintParams(max_bridge_mm=4))["status"] == "fail"


def test_horizontal_skin_layers_and_informational_gap_fill():
    skin=check(mesh_of(box((20,20,.5))),"min_wall",
               PrintParams(min_wall_mm=.4,nozzle_mm=.3,layer_height_mm=.2))
    assert skin["status"] == "fail"
    assert skin["regions"][0]["layers"] == pytest.approx(2.5,abs=.01)
    gap=check(mesh_of(box((1.6,20,20))),"min_wall")
    assert gap["status"] == "pass"
    assert gap["metrics"]["gap_fill"]["status"] == "warn"


def test_samples_are_grouped_by_the_face_they_lie_on():
    from types import SimpleNamespace

    tri_face = np.array([2, 0, 2, -1, 0, 1, -1])
    ctx = dfam_checks.CheckContext(SimpleNamespace(mesh=SimpleNamespace(tri_face=tri_face)), PrintParams())
    tids = np.array([5, 0, 1, 1, 3, 2, 6, 4, 0])  # the triangle under each sample
    selected = np.array([1, 1, 1, 0, 1, 1, 1, 1, 1], dtype=bool)
    groups = [ids.tolist() for ids in ctx.samples(tids, selected)]
    assert groups == [[4, 6], [2, 7], [0], [1, 5, 8]]
    assert groups == [np.flatnonzero(selected & np.isin(tids, group)).tolist()
                      for group in ctx.groups(np.unique(tids[selected]))]
    assert ctx.samples(tids, np.zeros(len(tids), dtype=bool)) == []


def test_ceiling_spans_match_a_walk_from_every_cell():
    """Runs, borders, stacked ceilings and tilted levels against the plain definition."""
    rng = np.random.default_rng(11)
    nx, ny, cell = 14, 11, .3
    counts = rng.choice([0, 2, 4], nx * ny)
    counts.reshape(nx, ny)[:, 5:] = 0  # an open side, far from any anchor
    counts.reshape(nx, ny)[3:, 9] = 2
    cells = np.repeat(np.arange(nx * ny), counts)
    z = np.concatenate([np.sort(rng.integers(0, 12, n) + rng.uniform(0, .5, n)) for n in counts])
    winding = np.concatenate([np.tile([1, -1], n // 2) for n in counts])
    peel = SimpleNamespace(shape=(nx, ny), cell=cell, cells=cells, z=z, sign=-winding, _crossing_winding=winding)
    below = np.array([2.1, 5.3, 9.7])
    picked = np.array([(level, c) for level in range(3) for c in range(nx * ny) if rng.random() < .6])
    picked = np.concatenate((picked, picked[:40]))  # two crossings of one cell in one level
    reach = .75
    spans, far = dfam_checks._ceiling_spans(peel, picked[:, 0], below, picked[:, 1], reach)

    material = np.array([[winding[(cells == c) & (z < height)].sum() > 0 for c in range(nx * ny)]
                         for height in below]).reshape(3, nx, ny)
    ceiling = np.zeros_like(material)
    ceiling.reshape(3, -1)[picked[:, 0], picked[:, 1]] = True

    def walk(level, x, y, dx, dy):
        count = 0
        while 0 <= x < nx and 0 <= y < ny:
            if material[level, x, y]:
                return count
            if not ceiling[level, x, y]:
                return np.inf
            x, y, count = x + dx, y + dy, count + 1
        return np.inf

    for (level, c), span, away in zip(picked, spans, far):
        x, y = divmod(int(c), ny)
        solid = np.argwhere(material[level])
        assert away == (np.min(np.hypot(*(solid - [x, y]).T)) * cell > reach)
        want = np.inf
        if not material[level, x, y]:
            for dx, dy in ((1, 0), (0, 1), (1, 1), (1, -1)):
                run = walk(level, x, y, dx, dy) + walk(level, x, y, -dx, -dy) - 1
                want = min(want, run * np.hypot(dx, dy) * cell)
        assert span == pytest.approx(want)
    assert np.isfinite(spans).sum() > 60 and 20 < far.sum() < len(far) - 60

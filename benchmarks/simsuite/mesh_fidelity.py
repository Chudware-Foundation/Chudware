"""How closely does the simulation mesh match the CAD part it was made from?

    CHUDWARE_ENGINE_DAEMON=0 python benchmarks/simsuite/mesh_fidelity.py
    ... mesh_fidelity.py --parts notch_plate_2mm,l_section --settings f0,f0.5,h4.5 --json out.json

Every measurement is made here, from the STEP file read by Open CASCADE and the
mesh the engine returns; nothing the mesher says about itself is used.

  corner   largest distance from a CAD corner to the nearest mesh boundary node
  edge     largest distance from a straight sharp CAD edge to the nearest edge of
           the mesh boundary (0 = the edge is reproduced, not stepped)
  curved   the same for curved sharp edges; chords leave a sag here
  cad>msh  largest distance from the CAD surface to the mesh boundary (filled notch)
  msh>cad  largest distance from the mesh boundary to the CAD surface
  flat     worst area error of one planar CAD face, over the mesh faces lying on it
  tilt     share of the boundary that sits by a planar CAD face but is not on it
  wrong    volume between the two boundaries, as a share of the part
"""
from __future__ import annotations

import argparse
import json
import math
import os
import sys
import time
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))

SHARP_DEG = 15.0


# ── Parts ──────────────────────────────────────────────────────────────────
def _parts() -> dict:
    import build123d as b

    def extrude(points, height, cut=None):
        with b.BuildPart() as p:
            with b.BuildSketch():
                with b.BuildLine():
                    b.Polyline(*points, close=True)
                b.make_face()
                if cut:
                    cut()
            b.extrude(amount=height)
        return p.part

    def notch_plate(t):
        s = 30 / 543
        px = [(320, 215), (650, 112), (630, 285), (675, 237), (823, 299), (656, 391),
              (633, 569), (338, 549), (280, 381)]
        a, c, r = (193 * s, 272 * s), (117 * s, 131 * s), 47 * s

        def slot():
            with b.Locations(((a[0] + c[0]) / 2, (a[1] + c[1]) / 2)):
                b.SlotCenterToCenter(math.dist(a, c), 2 * r,
                                     rotation=math.degrees(math.atan2(a[1] - c[1], a[0] - c[0])),
                                     mode=b.Mode.SUBTRACT)
        return extrude([((x - 280) * s, (569 - y) * s) for x, y in px], t, slot)

    def l_section():
        return extrude([(0, 0), (40, 0), (40, 5), (5, 5), (5, 40), (0, 40)], 60)

    def t_section():
        return extrude([(0, 0), (40, 0), (40, 6), (23, 6), (23, 35), (17, 35), (17, 6), (0, 6)], 50)

    def bracket():
        base = b.Pos(30, 20, 4) * b.Box(60, 40, 8)
        wall = b.Pos(4, 20, 25) * b.Box(8, 40, 50)
        part = base + wall
        for y in (10, 30):
            part -= b.Pos(45, y, 4) * b.Cylinder(3.3, 20)
        part -= b.Pos(4, 20, 35) * b.Rot(0, 90, 0) * b.Cylinder(8, 20)
        inner = [e for e in part.edges() if abs(e.center().X - 8) < 1e-6 and abs(e.center().Z - 8) < 1e-6
                 and e.length > 39]
        return b.fillet(inner, 4)

    def gusset():
        part = b.Pos(25, 15, 2.5) * b.Box(50, 30, 5) + b.Pos(2.5, 15, 22.5) * b.Box(5, 30, 45)
        rib = extrude([(5, 5), (45, 5), (5, 40)], 4)
        return part + b.Pos(0, 17, 0) * b.Rot(90, 0, 0) * rib

    def enclosure():
        return b.Pos(0, 0, 15) * b.Box(80, 50, 30) - b.Pos(0, 0, 17) * b.Box(77, 47, 30)

    def small_features():
        part = b.Pos(0, 0, 10) * b.Box(100, 60, 20)
        part += b.Pos(20, 10, 20.75) * b.Box(3, 3, 1.5)
        part -= b.Pos(-25, 0, 20) * b.Box(20, 1.5, 3)
        part -= b.Pos(30, -30, 10) * b.Rot(0, 0, 45) * b.Box(2, 2, 20)
        return part - b.Pos(-10, 18, 10) * b.Cylinder(1, 20)

    def dome():
        return (b.Sphere(20) & b.Pos(0, 0, 15) * b.Box(60, 60, 30)) - b.Cylinder(6, 60)

    def shaft():
        part = b.Pos(0, 0, 15) * b.Cylinder(10, 30) + b.Pos(0, 0, 45) * b.Cylinder(6, 30)
        edge = [e for e in part.edges() if e.geom_type == b.GeomType.CIRCLE
                and abs(e.radius - 6) < 1e-6 and abs(e.center().Z - 30) < 1e-6]
        return b.fillet(edge, 1.5)

    def tilted_l():
        return b.Rot(20, 35, 50) * l_section()

    def cone_hole():
        return b.Cone(20, 8, 30) - b.Pos(0, 0, -3) * b.Rot(90, 0, 0) * b.Cylinder(3, 60)

    def v_notch_bar():
        return extrude([(0, 0), (60, 0), (60, 15), (31.5, 15), (30, 11), (28.5, 15), (0, 15)], 8)

    def wedge():
        return extrude([(0, 0), (40, 0), (40, 12)], 20)

    def chamfered_block():
        block = b.Pos(20, 15, 10) * b.Box(40, 30, 20)
        return b.chamfer([e for e in block.edges() if abs(e.center().Z - 20) < 1e-6], 3)

    def stepped_block():
        # Inner corners where two and three walls meet, none on a round number.
        part = b.Pos(25, 20, 7.5) * b.Box(50, 40, 15) + b.Pos(11.3, 20, 19) * b.Box(22.6, 40, 8)
        part += b.Pos(11.3, 7.85, 28) * b.Box(22.6, 15.7, 10)
        return part - b.Pos(43.35, 33.15, 11) * b.Box(13.3, 13.7, 8.1)

    def hole_plate():
        part = b.Pos(40, 25, 4) * b.Box(80, 50, 8)
        for x, y, r in ((12, 12, 3), (68, 12, 3), (12, 38, 3), (68, 38, 3), (40, 25, 9)):
            part -= b.Pos(x, y, 4) * b.Cylinder(r, 20)
        return part

    def tube():
        return b.Pos(0, 0, 25) * (b.Cylinder(15, 50) - b.Cylinder(12, 60))

    def thick_tube():
        return b.Pos(0, 0, 15) * (b.Cylinder(40, 30) - b.Cylinder(20, 40))

    def quarter_tube():
        return thick_tube() & b.Pos(50, 50, 15) * b.Box(100, 100, 100)

    # Parts that touch themselves or carry details far below the element size.
    def hole_on_edge():
        return b.Box(40, 20, 8) - b.Pos(0, 6, 0) * b.Cylinder(4, 20)

    def engraved_plate():
        return b.Box(60, 20, 4) - b.Pos(0, 0, 1.5) * b.extrude(b.Text("CAD", 12), 1)

    def vented_cover():
        part = b.fillet(b.Box(70, 50, 12).edges().filter_by(b.Axis.Z), 5)
        part = b.fillet(part.faces().sort_by(b.Axis.Z)[-1].edges(), 3)
        part = b.offset(part, -1.5, openings=part.faces().sort_by(b.Axis.Z)[0])
        for i in range(6):
            part -= b.Pos(-18.5 + 8 * i, 13, 15) * b.Box(3, 26, 20)
        return part

    def ramped_channel():
        return b.Box(40, 30, 10) - b.Pos(0, 0, 5) * b.Rot(0, 7, 0) * b.Box(60, 10, 3)

    def pin_in_bore():
        return b.Compound([b.Box(40, 40, 10) - b.Cylinder(8, 30), b.Pos(0, -1, 0) * b.Cylinder(7, 24)])

    def tilted(part):
        return lambda: b.Rot(20, 35, 50) * part()

    def fixture(name):
        return lambda: b.import_brep(str(ROOT / "core/tests/fixtures" / f"{name}.brep"))

    return {"notch_plate_1mm": lambda: notch_plate(1), "notch_plate_2mm": lambda: notch_plate(2),
            "l_section": l_section, "t_section": t_section, "tilted_l": tilted_l, "bracket": bracket,
            "gusset": gusset, "enclosure": enclosure, "small_features": small_features,
            "v_notch_bar": v_notch_bar, "wedge": wedge, "dome": dome, "shaft": shaft,
            "chamfered_block": chamfered_block, "stepped_block": stepped_block,
            "hole_plate": hole_plate, "tube": tube, "thick_tube": thick_tube,
            "quarter_tube": quarter_tube, "tilted_step": tilted(stepped_block),
            "tilted_notch_plate": tilted(lambda: notch_plate(2)), "tilted_holes": tilted(hole_plate),
            "hole_on_edge": hole_on_edge, "engraved_plate": engraved_plate,
            "vented_cover": vented_cover, "ramped_channel": ramped_channel, "pin_in_bore": pin_in_bore,
            "cone_hole": cone_hole, "prop_guard": fixture("prop_guard_ring"),
            "camera_cradle": fixture("camera_cradle_gap")}


PARTS = ["notch_plate_1mm", "notch_plate_2mm", "l_section", "t_section", "tilted_l", "bracket",
         "gusset", "enclosure", "small_features", "v_notch_bar", "wedge", "dome", "shaft",
         "cone_hole", "chamfered_block", "stepped_block", "hole_plate", "tube", "thick_tube",
         "quarter_tube", "tilted_step", "tilted_notch_plate", "tilted_holes", "prop_guard", "camera_cradle",
         "hole_on_edge", "engraved_plate", "vented_cover", "ramped_channel", "pin_in_bore"]


def part_file(name: str, folder: Path) -> Path:
    from build123d import export_step
    path = folder / f"{name}.step"
    if not path.exists():
        export_step(_parts()[name](), str(path))
    return path


# ── Geometry ───────────────────────────────────────────────────────────────
class Cad:
    """The exact part: fine triangles tagged by face, sharp-edge samples, corners."""

    def __init__(self, path: Path):
        from OCP.BRep import BRep_Tool
        from OCP.BRepAdaptor import BRepAdaptor_Curve, BRepAdaptor_Surface
        from OCP.BRepBndLib import BRepBndLib
        from OCP.BRepGProp import BRepGProp
        from OCP.BRepMesh import BRepMesh_IncrementalMesh
        from OCP.Bnd import Bnd_Box
        from OCP.GCPnts import GCPnts_QuasiUniformAbscissa
        from OCP.GProp import GProp_GProps
        from OCP.GeomAbs import GeomAbs_Line, GeomAbs_Plane
        from OCP.GeomLProp import GeomLProp_SLProps
        from OCP.STEPControl import STEPControl_Reader
        from OCP.TopAbs import TopAbs_EDGE, TopAbs_FACE, TopAbs_REVERSED, TopAbs_SOLID
        from OCP.TopExp import TopExp, TopExp_Explorer
        from OCP.TopLoc import TopLoc_Location
        from OCP.TopTools import TopTools_IndexedDataMapOfShapeListOfShape, TopTools_IndexedMapOfShape
        from OCP.TopoDS import TopoDS

        reader = STEPControl_Reader()
        reader.ReadFile(str(path))
        reader.TransferRoots()
        shape = reader.OneShape()
        self.solids = 0
        it = TopExp_Explorer(shape, TopAbs_SOLID)
        while it.More():
            self.solids += 1
            it.Next()
        box = Bnd_Box()
        BRepBndLib.AddOptimal_s(shape, box, False, False)
        lo, hi = box.CornerMin(), box.CornerMax()
        self.diag = lo.Distance(hi)
        props = GProp_GProps()
        BRepGProp.VolumeProperties_s(shape, props)
        self.volume = props.Mass()
        props = GProp_GProps()
        BRepGProp.SurfaceProperties_s(shape, props)
        self.area = props.Mass()

        BRepMesh_IncrementalMesh(shape, 1e-4 * self.diag, False, 0.05, False)
        faces = TopTools_IndexedMapOfShape()
        TopExp.MapShapes_s(shape, TopAbs_FACE, faces)
        pts, tris, tag = [], [], []
        self.planar, self.face_area, self.normal = [], [], []
        for i in range(1, faces.Extent() + 1):
            face = TopoDS.Face_s(faces.FindKey(i))
            surface = BRepAdaptor_Surface(face)
            plane = surface.GetType() == GeomAbs_Plane
            self.planar.append(plane)
            n = surface.Plane().Axis().Direction() if plane else None
            self.normal.append([n.X(), n.Y(), n.Z()] if plane else [0, 0, 0])
            props = GProp_GProps()
            BRepGProp.SurfaceProperties_s(face, props)
            self.face_area.append(props.Mass())
            loc = TopLoc_Location()
            tri = BRep_Tool.Triangulation_s(face, loc)
            if tri is None:
                continue
            base, move = len(pts), loc.Transformation()
            for k in range(1, tri.NbNodes() + 1):
                p = tri.Node(k).Transformed(move)
                pts.append((p.X(), p.Y(), p.Z()))
            for k in range(1, tri.NbTriangles() + 1):
                tris.append([base + v - 1 for v in tri.Triangle(k).Get()])
                tag.append(i - 1)
        self.pts, self.tris, self.tag = np.array(pts), np.array(tris), np.array(tag)
        self.planar, self.face_area = np.array(self.planar), np.array(self.face_area)
        self.normal = np.array(self.normal, float)

        owners = TopTools_IndexedDataMapOfShapeListOfShape()
        TopExp.MapShapesAndAncestors_s(shape, TopAbs_EDGE, TopAbs_FACE, owners)
        self.edges, ends = [], {}
        for i in range(1, owners.Extent() + 1):
            edge = TopoDS.Edge_s(owners.FindKey(i))
            around = list(owners.FindFromIndex(i))
            if BRep_Tool.Degenerated_s(edge) or len({f.TShape() for f in around}) < 2:
                continue
            curve = BRepAdaptor_Curve(edge)
            mid = 0.5 * (curve.FirstParameter() + curve.LastParameter())
            normals = []
            for f in around[:2]:
                face = TopoDS.Face_s(f)
                c2d = BRep_Tool.CurveOnSurface_s(edge, face, 0.0, 1.0)
                uv = c2d.Value(mid)
                sl = GeomLProp_SLProps(BRep_Tool.Surface_s(face), uv.X(), uv.Y(), 1, 1e-9)
                if not sl.IsNormalDefined():
                    break
                n = np.array([sl.Normal().X(), sl.Normal().Y(), sl.Normal().Z()])
                normals.append(-n if face.Orientation() == TopAbs_REVERSED else n)
            if len(normals) == 2 and normals[0] @ normals[1] > math.cos(math.radians(SHARP_DEG)):
                continue
            try:
                sample = GCPnts_QuasiUniformAbscissa(curve, 41)
                stops = [sample.Parameter(k) for k in range(1, 42)]
            except Exception:  # noqa: BLE001 - Open CASCADE gives up on some tiny splines
                stops = np.linspace(curve.FirstParameter(), curve.LastParameter(), 41)
            at = np.array([[p.X(), p.Y(), p.Z()] for p in (curve.Value(float(u)) for u in stops)])
            self.edges.append((curve.GetType() == GeomAbs_Line, at))
            for here, there in ((at[0], at[1]), (at[-1], at[-2])):
                key = tuple(np.round(here / (1e-6 * self.diag)).astype(int))
                d = there - here
                ends.setdefault(key, (here, []))[1].append(d / max(np.linalg.norm(d), 1e-30))
        self.corners = np.array([p for p, d in ends.values()
                                 if len(d) > 2 or (len(d) == 2 and d[0] @ d[1] > -0.985)]).reshape(-1, 3)


def boundary(tets: np.ndarray):
    """Boundary triangles; a quadratic face becomes its four corner triangles."""
    corners = tets[:, :4]
    # Mid-edge slots of the engine's tet10: 01 12 20 30 32 31.
    slot = {(0, 1): 4, (1, 2): 5, (0, 2): 6, (0, 3): 7, (2, 3): 8, (1, 3): 9}
    local = [(0, 1, 2), (0, 1, 3), (0, 2, 3), (1, 2, 3)]
    tri = np.concatenate([corners[:, f] for f in local])
    key = np.sort(tri, axis=1)
    _, first, count = np.unique(key, axis=0, return_index=True, return_counts=True)
    keep = first[count == 1]
    if tets.shape[1] == 4:
        return tri[keep], tri[keep]
    mids = np.concatenate([tets[:, [slot[(f[0], f[1])], slot[(f[1], f[2])], slot[(f[0], f[2])]]]
                           for f in local])[keep]
    a, b, c = tri[keep].T
    ab, bc, ca = mids.T
    return tri[keep], np.concatenate([np.stack(t, 1) for t in
                                      ((a, ab, ca), (ab, b, bc), (ca, bc, c), (ab, bc, ca))])


def nearest(points: np.ndarray, target) -> tuple[np.ndarray, np.ndarray]:
    cells, at = target.find_closest_cell(points, return_closest_point=True)
    return np.linalg.norm(points - at, axis=1), np.atleast_1d(cells)


def polydata(pts, tris=None, lines=None):
    import pyvista as pv
    k = {}
    if tris is not None:
        k["faces"] = np.hstack([np.full((len(tris), 1), 3), tris]).ravel()
    if lines is not None:
        k["lines"] = np.hstack([np.full((len(lines), 1), 2), lines]).ravel()
    return pv.PolyData(pts, **k)


def spread(pts: np.ndarray, tris: np.ndarray, apart: float, most: int = 250_000) -> np.ndarray:
    """The nodes and points spread over every triangle, about `apart` from each other.
    Dividing the triangles instead takes VTK minutes on the long thin ones of a round face."""
    p = pts[tris]
    side = np.linalg.norm(p - np.roll(p, 1, 1), axis=2).max(1)
    area = 0.5 * np.linalg.norm(np.cross(p[:, 1] - p[:, 0], p[:, 2] - p[:, 0]), axis=1)
    count = np.clip(np.ceil(4 * area / apart**2 + side / apart).astype(int), 1, 4000)
    count = np.maximum(1, (count * min(1.0, most / count.sum())).astype(int))
    rng = np.random.default_rng(0)
    q = np.repeat(p, count, axis=0)
    u, v = np.sqrt(rng.random(len(q)))[:, None], rng.random(len(q))[:, None]
    return np.vstack([pts, q[:, 0] * (1 - u) + q[:, 1] * u * (1 - v) + q[:, 2] * u * v])


def measure(cad: Cad, pts: np.ndarray, tets: np.ndarray) -> dict:
    corner_tris, tris = boundary(tets)
    skin = polydata(pts, tris)
    segs = np.unique(np.sort(np.concatenate([tris[:, [0, 1]], tris[:, [1, 2]], tris[:, [0, 2]]]), 1), axis=0)
    wires = polydata(pts, lines=segs)
    exact = polydata(cad.pts, cad.tris)
    p = pts[tris]
    cross = np.cross(p[:, 1] - p[:, 0], p[:, 2] - p[:, 0])
    area = 0.5 * np.linalg.norm(cross, axis=1)
    unit = cross / np.maximum(2 * area, 1e-300)[:, None]
    centre = p.mean(1)

    out = {"corner": 0.0, "edge": 0.0, "curved": 0.0}
    if len(cad.corners):
        from scipy.spatial import cKDTree
        out["corner"] = float(cKDTree(pts[np.unique(corner_tris)]).query(cad.corners)[0].max())
    for straight, at in cad.edges:
        key = "edge" if straight else "curved"
        out[key] = max(out[key], float(nearest(at, wires)[0].max()))

    out["cad_to_mesh"] = float(nearest(spread(cad.pts, cad.tris, cad.diag / 150), skin)[0].max())
    d_node = nearest(pts[np.unique(tris)], exact)[0]
    d_face, cell = nearest(centre, exact)
    out["mesh_to_cad"] = float(max(d_node.max(), d_face.max()))
    face = cad.tag[cell]

    tol = 2e-5 * cad.diag
    flat = cad.planar[face]
    # On the plane, not only near it: the facet's three nodes and its normal agree.
    aligned = np.abs((unit * cad.normal[face]).sum(1)) > math.cos(math.radians(1.0))
    on = flat & aligned & (d_face < tol)
    got = np.bincount(face[on], area[on], len(cad.face_area))
    want = cad.face_area
    planar = cad.planar & (want > 1e-6 * cad.area)
    out["flat_pct"] = float(100 * np.max(np.abs(got - want)[planar] / want[planar])) if planar.any() else 0.0
    out["tilt_pct"] = float(100 * area[flat & ~on].sum() / area.sum())
    out["wrong_pct"] = float(100 * (area * d_face).sum() / cad.volume)
    out["area_pct"] = float(100 * (area.sum() / cad.area - 1))
    # Volume by the divergence theorem over the outward-facing boundary.
    x = pts[tets[:, :4]]
    det = np.einsum("ij,ij->i", np.cross(x[:, 1] - x[:, 0], x[:, 2] - x[:, 0]), x[:, 3] - x[:, 0])
    out["vol_pct"] = float(100 * (np.abs(det).sum() / 6 / cad.volume - 1))
    # Mean-ratio shape quality, 1 for a regular tet; and the smallest dihedral angle.
    e2 = sum(((x[:, i] - x[:, j]) ** 2).sum(1) for i in range(4) for j in range(i))
    q = 12 * (3 * np.abs(det) / 6) ** (2 / 3) / e2
    out["q_min"], out["q_mean"], out["q_low_pct"] = float(q.min()), float(q.mean()), float(100 * (q < 0.2).mean())
    return out


def engine_mesh(path: Path, setting: str, order: int) -> tuple[dict, float]:
    from services.mcp import core_bridge
    params = {"step_path": str(path), "order": order}
    params["fineness" if setting[0] == "f" else "target_size_mm"] = float(setting[1:])
    t = time.time()
    try:
        reply = core_bridge.call("sim_mesh", params)
    except Exception as e:  # noqa: BLE001 - a refusal is a result of this study
        reply = {"ok": False, "error": str(e)}
    return reply, time.time() - t


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--parts", default=",".join(PARTS))
    ap.add_argument("--settings", default="f0,f0.5,f1", help="f<fineness> or h<element size in mm>")
    ap.add_argument("--order", type=int, default=1)
    ap.add_argument("--folder", default=os.environ.get("TMPDIR", "/tmp") + "/mesh_fidelity")
    ap.add_argument("--json")
    ap.add_argument("--save", action="store_true", help="keep each mesh as <part>.<setting>.npz")
    a = ap.parse_args()
    folder = Path(a.folder)
    folder.mkdir(parents=True, exist_ok=True)
    rows = []
    print(f"{'part':16}{'set':>6}{'h':>7}{'elems':>8}{'corner':>8}{'edge':>8}{'curved':>8}{'cad>msh':>8}"
          f"{'msh>cad':>8}{'flat%':>8}{'tilt%':>7}{'wrong%':>7}{'vol%':>7}{'area%':>7}{'qmin':>6}{'q<.2%':>6}{'s':>7}  engine says")
    for name in a.parts.split(","):
        path = part_file(name, folder)
        cad = Cad(path)
        for setting in a.settings.split(","):
            r, took = engine_mesh(path, setting, a.order)
            if not r.get("ok"):
                rows.append({"part": name, "setting": setting, "error": r.get("error"), "seconds": took})
                print(f"{name:16}{setting:>6}  refused after {took:.1f} s: {str(r.get('error'))[:150]}", flush=True)
                continue
            pts = np.array(r["points"], float).reshape(-1, 3)
            tets = np.array(r["tets"], int).reshape(-1, r["nodes_per_elem"])
            if a.save:
                np.savez_compressed(folder / f"{name}.{setting}.npz", pts=pts, tets=tets)
            m = measure(cad, pts, tets)
            m |= {"part": name, "setting": setting, "h": r["char_len_mm"], "elems": len(tets), "seconds": took,
                  "note": r.get("note"), "shape": (r.get("mesh_quality") or {}).get("shape")}
            rows.append(m)
            shape = m["shape"] or {}
            verdict = (f"{'ok' if shape['matches_cad'] else 'OFF'} {shape['max_departure_mm']:.3f} "
                       f"{shape['what']}" if "matches_cad" in shape else "not measured")
            print(f"{name:16}{setting:>6}{m['h']:7.3g}{len(tets):8d}{m['corner']:8.3f}{m['edge']:8.3f}"
                  f"{m['curved']:8.3f}{m['cad_to_mesh']:8.3f}{m['mesh_to_cad']:8.3f}{m['flat_pct']:8.2f}"
                  f"{m['tilt_pct']:7.2f}{m['wrong_pct']:7.2f}{m['vol_pct']:7.2f}{m['area_pct']:7.2f}"
                  f"{m['q_min']:6.3f}{m['q_low_pct']:6.2f}{took:7.1f}  {verdict}", flush=True)
    if a.json:
        Path(a.json).write_text(json.dumps(rows, indent=1))


if __name__ == "__main__":
    main()

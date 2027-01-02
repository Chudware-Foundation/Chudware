#include "geom/tessellate.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <utility>
#include <unordered_map>
#include <vector>

#include <BRepAdaptor_Curve.hxx>
#include <BRepBndLib.hxx>
#include <Bnd_Box.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepLib_ToolTriangulatedShape.hxx>
#include <BRepMesh_BoundaryParamsRangeSplitter.hxx>
#include <BRepMesh_ConeRangeSplitter.hxx>
#include <BRepMesh_Context.hxx>
#include <BRepMesh_CustomBaseMeshAlgo.hxx>
#include <BRepMesh_CustomDelaunayBaseMeshAlgo.hxx>
#include <BRepMesh_CylinderRangeSplitter.hxx>
#include <BRepMesh_DataStructureOfDelaun.hxx>
#include <BRepMesh_DelaunayBaseMeshAlgo.hxx>
#include <BRepMesh_DelaunayDeflectionControlMeshAlgo.hxx>
#include <BRepMesh_DelaunayNodeInsertionMeshAlgo.hxx>
#include <BRepMesh_EdgeDiscret.hxx>
#include <BRepMesh_ExtrusionRangeSplitter.hxx>
#include <BRepMesh_FaceDiscret.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRepMesh_MeshAlgoFactory.hxx>
#include <BRepMesh_MeshTool.hxx>
#include <BRepMesh_NURBSRangeSplitter.hxx>
#include <BRepMesh_SphereRangeSplitter.hxx>
#include <BRepMesh_TorusRangeSplitter.hxx>
#include <BRepTools.hxx>
#include <BRepTools_WireExplorer.hxx>
#include <BRep_Builder.hxx>
#include <BRep_CurveRepresentation.hxx>
#include <BRep_ListIteratorOfListOfCurveRepresentation.hxx>
#include <BRep_TEdge.hxx>
#include <BRep_Tool.hxx>
#include <ElSLib.hxx>
#include <GCPnts_TangentialDeflection.hxx>
#include <GeomAbs_CurveType.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <IMeshTools_Parameters.hxx>
#include <Message_ProgressIndicator.hxx>
#include <NCollection_DataMap.hxx>
#include <OSD_Parallel.hxx>
#include <Poly_MeshPurpose.hxx>
#include <Poly_PolygonOnTriangulation.hxx>
#include <Poly_Triangle.hxx>
#include <Poly_Triangulation.hxx>
#include <Poly_TriangulationParameters.hxx>
#include <Precision.hxx>
#include <TColStd_Array1OfInteger.hxx>
#include <TColStd_Array1OfReal.hxx>
#include <TopAbs.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopTools_MapOfShape.hxx>
#include <TopTools_ShapeMapHasher.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Iterator.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_TShape.hxx>
#include <TopoDS_Vertex.hxx>
#include <TopoDS_Wire.hxx>
#include <gp_Circ.hxx>
#include <gp_Dir.hxx>
#include <gp_Elips.hxx>
#include <gp_Pln.hxx>
#include <gp_Pnt.hxx>
#include <gp_Pnt2d.hxx>
#include <gp_Trsf.hxx>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <time.h>
#endif

#include "../../extern/mapbox/earcut.hpp"
#include "geom/delabella.h"
#include "geom/sweep_triangulate.h"
#include "util/thread_pool.h"

namespace geom {

// The document's tessellation phase runs on its compiling thread; different
// documents can compile concurrently on different threads.
namespace {
thread_local long long g_tess_mesh_ns = 0;
thread_local long long g_tess_extract_ns = 0;
thread_local long g_tess_bodies = 0;
thread_local long g_tess_faces = 0;
}  // namespace

void tess_timing_reset() {
    g_tess_mesh_ns = 0;
    g_tess_extract_ns = 0;
    g_tess_bodies = 0;
    g_tess_faces = 0;
}

TessTiming tess_timing_read() {
    TessTiming t;
    t.mesh_ms = g_tess_mesh_ns / 1e6;
    t.extract_ms = g_tess_extract_ns / 1e6;
    t.bodies = g_tess_bodies;
    t.faces = g_tess_faces;
    return t;
}

void tess_timing_add(const TessTiming& other) {
    g_tess_mesh_ns += static_cast<long long>(other.mesh_ms * 1e6);
    g_tess_extract_ns += static_cast<long long>(other.extract_ms * 1e6);
    g_tess_bodies += other.bodies;
    g_tess_faces += other.faces;
}

namespace {

// Display-quality ceiling on BRepMesh's angular deflection (max normal deviation between
// adjacent facets, radians). The historical render default fed straight through was 0.35 rad
// (~20deg), which leaves curved faces — cylinders especially — visibly faceted in the viewport.
// Clamping the angular term to ~0.20 rad (~11.5deg) roughly +75% facets around a curve (smooth)
// while staying BOUNDED: it is INERT on planar faces (no extra triangles there) and never lets
// a coarse caller value coarsen the display. A FINER (smaller) request is always honoured.
constexpr double kDisplayMaxAngularDeflection = 0.20;

// Surface/curve GeomAbs enum -> AICM code (mesh_format.md §2). Anything else -> "other".
uint8_t surf_code(GeomAbs_SurfaceType t) {
    switch (t) {
        case GeomAbs_Plane: return 0;
        case GeomAbs_Cylinder: return 1;
        case GeomAbs_Cone: return 2;
        case GeomAbs_Sphere: return 3;
        case GeomAbs_Torus: return 4;
        case GeomAbs_BSplineSurface: return 5;
        default: return 6;
    }
}

uint8_t curve_code(GeomAbs_CurveType t) {
    switch (t) {
        case GeomAbs_Line: return 0;
        case GeomAbs_Circle: return 1;
        case GeomAbs_Ellipse: return 2;
        case GeomAbs_BSplineCurve: return 3;
        default: return 4;
    }
}

// Seam (closed-on-a-face) or degenerate (zero-length, e.g. cone apex) edges are
// real B-rep topology but not visible model edges — same rule as _is_hidden_edge in
// services/sim/tessellate.py.
bool is_hidden_edge(const TopoDS_Edge& edge,
                    const TopTools_IndexedDataMapOfShapeListOfShape& anc_map) {
    if (BRep_Tool::Degenerated(edge)) return true;
    if (!anc_map.Contains(edge)) return false;
    const TopTools_ListOfShape& faces = anc_map.FindFromKey(edge);
    for (TopTools_ListIteratorOfListOfShape it(faces); it.More(); it.Next()) {
        TopoDS_Face f = TopoDS::Face(it.Value());
        if (BRep_Tool::IsClosed(edge, f)) return true;
    }
    return false;
}

// clamp(bbox_diag * rel, floor, ceil), falling back to `fallback` when the shape
// has no measurable bbox. Shared by auto_linear_deflection and every display
// quality tier, which differ only in the four constants.
double bbox_relative_deflection(const TopoDS_Shape& shape, double rel, double floor_mm,
                                double ceil_mm, double fallback) {
    try {
        Bnd_Box bb;
        BRepBndLib::Add(shape, bb);
        if (!bb.IsVoid()) {
            double x0, y0, z0, x1, y1, z1;
            bb.Get(x0, y0, z0, x1, y1, z1);
            const double dx = x1 - x0, dy = y1 - y0, dz = z1 - z0;
            const double diag = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (std::isfinite(diag) && diag > 0.0)
                return std::min(ceil_mm, std::max(floor_mm, diag * rel));
        }
    } catch (...) { /* fall through to the fallback */ }
    return fallback;
}

// OCCT's default minimum edge size is one tenth of the linear deflection.
// Highly segmented spline surfaces can make angular refinement repeatedly
// split near-coincident nodes until Delaunay insertion dominates the entire
// build. A quarter of the same deflection is still below the requested chord
// tolerance, but avoids most of that runaway refinement.
//
// Leave analytic-only shapes exactly as before. On mixed/spline shapes, cap
// the minimum to half the angular step of any circular or elliptical edge;
// otherwise a coarse chord tolerance could visibly facet a small round detail.
// AdjustMinSize below also lets OCCT lower it for short edges.
double spline_mesh_min_size(const TopoDS_Shape& shape, double lin, double ang) {
    try {
        bool has_spline = false;
        for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next()) {
            if (BRepAdaptor_Surface(TopoDS::Face(ex.Current())).GetType() ==
                GeomAbs_BSplineSurface) {
                has_spline = true;
                break;
            }
        }
        if (!has_spline) return 0.0;

        double min_size = 0.25 * lin;
        const double default_min = 0.1 * lin;
        for (TopExp_Explorer ex(shape, TopAbs_EDGE); ex.More(); ex.Next()) {
            const TopoDS_Edge edge = TopoDS::Edge(ex.Current());
            if (BRep_Tool::Degenerated(edge)) continue;
            const BRepAdaptor_Curve curve(edge);
            const auto type = curve.GetType();
            if (type == GeomAbs_Circle)
                min_size = std::min(min_size, 0.5 * ang * curve.Circle().Radius());
            else if (type == GeomAbs_Ellipse)
                min_size = std::min(min_size, 0.5 * ang * curve.Ellipse().MinorRadius());
            if (min_size <= default_min) return 0.0;
        }
        return min_size;
    } catch (...) {
        // Preserve the original mesher behavior for malformed/unsupported edges.
        return 0.0;
    }
}

// ---- planar fast path ---------------------------------------------------------
// BRepMesh's Delaunay degrades badly on a planar face bounded by thousands of nodes
// (a plate with a few hundred holes: seconds per face, superlinear in the hole count),
// and every edit that touches such a face re-meshes it from scratch. A plane needs no
// interior nodes, so those faces are ear-clipped here over exactly the boundary nodes
// their edges carry on the neighbouring faces, and attached the way BRepMesh attaches
// its own result: node and triangle counts are what BRepMesh produces, shared edges stay
// watertight, and BRepMesh treats the face as already meshed.

// Below this many estimated boundary nodes BRepMesh is fast and its output is kept.
constexpr int kPlanarFastPathMinNodes = 256;

// Marks the fast path's own display meshes: FlatMesh can make those again.
constexpr Poly_MeshPurpose kFlatDisplayMesh = Poly_MeshPurpose_USER;

struct EdgeNodes {
    std::vector<gp_Pnt> pts;  // world frame, in the edge's forward parameter order
    std::vector<double> prm;
};
using EdgeNodeCache = NCollection_DataMap<TopoDS_Shape, EdgeNodes, TopTools_ShapeMapHasher>;

// One planar face between gathering its boundary and attaching its triangulation.
struct PlanarFace {
    struct LoopEdge {
        TopoDS_Edge edge;
        std::vector<int> nodes;  // node index per polygon point, forward parameter order
        std::vector<double> prm;
    };
    TopoDS_Face face;
    gp_Pln plane;
    gp_Trsf to_local;                    // world -> the frame the face's TShape is meshed in
    std::vector<gp_Pnt> nodes;           // world frame
    std::vector<std::vector<int>> loops; // node indices per wire
    std::vector<LoopEdge> edges;
    Handle(Poly_Triangulation) tri;
};

// Was `tri` produced by this request? Such a face needs no second look. The recorded
// deflection is never the requested one to the last digit: BRepMesh records a per-face
// value derived from it, and the size-relative request itself moves in the fourth digit
// once a body's bounding box is measured off its mesh.
bool meshed_as_requested(const Handle(Poly_Triangulation)& tri, const IMeshTools_Parameters& params) {
    if (tri.IsNull()) return false;
    const Handle(Poly_TriangulationParameters)& made = tri->Parameters();
    return !made.IsNull() &&
           std::abs(made->Deflection() - params.Deflection) <= 0.01 * params.Deflection &&
           std::abs(made->Angle() - params.Angle) <= 1.0e-9;
}

// Does the face carry the triangles of the mesh it was imported from? Those have normals and a
// deflection of zero, which fits any request, and its edges have no nodes on them. BRepMesh
// keeps such a face as it is, and learns so from a model of the face that takes ten kilobytes
// for a single triangle.
bool keeps_imported_mesh(const TopoDS_Face& face) {
    TopLoc_Location loc;
    const Handle(Poly_Triangulation)& tri = BRep_Tool::Triangulation(face, loc);
    if (tri.IsNull() || !tri->HasNormals() || tri->Deflection() != 0.0 ||
        !tri->Parameters().IsNull() || tri->NbTriangles() == 0)
        return false;
    for (TopExp_Explorer ex(face, TopAbs_EDGE); ex.More(); ex.Next())
        if (!BRep_Tool::PolygonOnTriangulation(TopoDS::Edge(ex.Current()), tri, loc).IsNull())
            return false;
    return true;
}

// Boundary-node estimate of a face, without discretizing anything. BRepMesh steps a
// circular edge by half the angular deflection.
int estimate_boundary_nodes(const TopoDS_Face& face, double ang) {
    int n = 0;
    for (TopExp_Explorer ex(face, TopAbs_EDGE); ex.More(); ex.Next()) {
        const BRepAdaptor_Curve c(TopoDS::Edge(ex.Current()));
        switch (c.GetType()) {
            case GeomAbs_Line: n += 1; break;
            case GeomAbs_Circle:
            case GeomAbs_Ellipse:
                n += static_cast<int>(std::abs(c.LastParameter() - c.FirstParameter()) /
                                      (0.5 * ang)) + 1;
                break;
            default: n += 16; break;
        }
    }
    return n;
}

enum class Attached { None, Found, Unusable };

// The nodes a meshed neighbouring face already gave `edge`. Unusable: a neighbour is
// meshed but its nodes for this edge cannot be read back, so this face could not be
// made to share them. `pending` are the fast-path faces themselves, whose current
// triangulation (if any) is about to be replaced.
Attached attached_edge_nodes(const TopoDS_Edge& edge,
                             const TopTools_IndexedDataMapOfShapeListOfShape& edge_faces,
                             const TopTools_MapOfShape& pending, EdgeNodes& out) {
    if (!edge_faces.Contains(edge)) return Attached::None;
    bool meshed_neighbour = false;
    for (TopTools_ListIteratorOfListOfShape it(edge_faces.FindFromKey(edge)); it.More(); it.Next()) {
        if (pending.Contains(it.Value())) continue;
        TopLoc_Location loc;
        const Handle(Poly_Triangulation) tri =
            BRep_Tool::Triangulation(TopoDS::Face(it.Value()), loc);
        if (tri.IsNull()) continue;
        meshed_neighbour = true;
        const Handle(Poly_PolygonOnTriangulation) poly =
            BRep_Tool::PolygonOnTriangulation(edge, tri, loc);
        if (poly.IsNull() || !poly->HasParameters() || poly->NbNodes() < 2) continue;
        const gp_Trsf trsf = loc.Transformation();
        out.pts.clear();
        out.prm.clear();
        for (int i = 1; i <= poly->NbNodes(); ++i) {
            out.pts.push_back(tri->Node(poly->Node(i)).Transformed(trsf));
            out.prm.push_back(poly->Parameters()->Value(i));
        }
        return Attached::Found;
    }
    return meshed_neighbour ? Attached::Unusable : Attached::None;
}

// Collect a planar face's boundary as closed loops of shared nodes. False leaves the
// face to BRepMesh: anything but simple closed wires of once-used edges. `nodes_of` gives
// the nodes an edge already has. `fresh` holds the edges discretized here, so two
// fast-path faces sharing one agree on its nodes.
bool gather_planar_face(const TopoDS_Face& face,
                        const std::function<Attached(const TopoDS_Edge&, EdgeNodes&)>& nodes_of,
                        EdgeNodeCache& fresh, const IMeshTools_Parameters& params,
                        PlanarFace& out) {
    const gp_Trsf to_world = face.Location().Transformation();
    if (to_world.IsNegative() || std::abs(std::abs(to_world.ScaleFactor()) - 1.0) > 1.0e-12)
        return false;
    const BRepAdaptor_Surface surf(face, Standard_False);
    if (surf.GetType() != GeomAbs_Plane) return false;
    out.face = face;
    out.plane = surf.Plane();
    out.to_local = to_world.Inverted();

    TopTools_MapOfShape seen;
    NCollection_DataMap<TopoDS_Shape, int, TopTools_ShapeMapHasher> at_vertex;
    std::vector<std::pair<int, int>> shared;  // a node, and the one its vertex already had
    for (TopoDS_Iterator wi(face); wi.More(); wi.Next()) {
        if (wi.Value().ShapeType() != TopAbs_WIRE) return false;
        const TopAbs_Orientation wo = wi.Value().Orientation();
        if (wo != TopAbs_FORWARD && wo != TopAbs_REVERSED) return false;
        const TopoDS_Wire wire = TopoDS::Wire(wi.Value());
        int n_edges = 0;
        for (TopoDS_Iterator ei(wire); ei.More(); ei.Next()) ++n_edges;

        std::vector<int> loop;
        const std::size_t first_edge = out.edges.size();
        int walked = 0;
        for (BRepTools_WireExplorer we(wire, face); we.More(); we.Next(), ++walked) {
            const TopoDS_Edge edge = we.Current();
            if (BRep_Tool::Degenerated(edge)) return false;
            const TopoDS_Shape key = edge.Oriented(TopAbs_FORWARD);
            if (!seen.Add(key)) return false;  // seam or slit: both sides in one face
            EdgeNodes en;
            const Attached attached = nodes_of(edge, en);
            if (attached == Attached::Unusable) return false;
            if (attached == Attached::None) {
                if (const EdgeNodes* known = fresh.Seek(key)) {
                    en = *known;
                } else {
                    const BRepAdaptor_Curve curve(edge);
                    const GCPnts_TangentialDeflection disc(
                        curve, 0.5 * params.Angle, params.Deflection, 2, Precision::PConfusion(),
                        params.MinSize > 0.0 ? params.MinSize : 1.0e-7);
                    if (disc.NbPoints() < 2) return false;
                    for (int i = 1; i <= disc.NbPoints(); ++i) {
                        en.pts.push_back(disc.Value(i));
                        en.prm.push_back(disc.Parameter(i));
                    }
                    // End nodes sit on the vertices, as BRepMesh places them.
                    TopoDS_Vertex vf, vl;
                    TopExp::Vertices(TopoDS::Edge(key), vf, vl);
                    if (vf.IsNull() || vl.IsNull()) return false;
                    en.pts.front() = BRep_Tool::Pnt(vf);
                    en.pts.back() = BRep_Tool::Pnt(vl);
                    fresh.Bind(key, en);
                }
            }
            const bool reversed = edge.Orientation() == TopAbs_REVERSED;
            const std::size_t m = en.pts.size();
            PlanarFace::LoopEdge le;
            le.edge = edge;
            le.nodes.assign(m, 0);
            le.prm = en.prm;
            const TopoDS_Vertex start = we.CurrentVertex();
            // Walk the edge in wire direction; its first node is the previous edge's last.
            for (std::size_t k = 0; k < m; ++k) {
                const std::size_t src = reversed ? m - 1 - k : k;
                int idx = 0;
                if (k == 0 && !loop.empty()) {
                    idx = loop.back();
                    const double tol =
                        BRep_Tool::Tolerance(start) + Precision::Confusion();
                    if (out.nodes[static_cast<std::size_t>(idx)].Distance(en.pts[src]) > 2.0 * tol)
                        return false;
                } else {
                    out.nodes.push_back(en.pts[src]);
                    idx = static_cast<int>(out.nodes.size()) - 1;
                    loop.push_back(idx);
                }
                le.nodes[src] = idx;
                if (k > 0) continue;
                if (const int* node = at_vertex.Seek(start)) shared.emplace_back(idx, *node);
                else at_vertex.Bind(start, idx);
            }
            out.edges.push_back(std::move(le));
        }
        if (walked != n_edges || loop.size() < 4) return false;
        // Close the wire: its last node, the one appended last, repeats its first.
        const int last = loop.back(), first = loop.front();
        if (out.nodes[static_cast<std::size_t>(last)].Distance(
                out.nodes[static_cast<std::size_t>(first)]) >
            2.0 * (BRep_Tool::Tolerance(face) + Precision::Confusion()))
            return false;
        loop.pop_back();
        out.nodes.pop_back();
        for (std::size_t k = first_edge; k < out.edges.size(); ++k)
            for (int& idx : out.edges[k].nodes)
                if (idx == last) idx = first;
        out.loops.push_back(std::move(loop));
    }
    if (!shared.empty()) {  // wires that touch have one node there, as in the kernel's meshes
        std::vector<int> number(out.nodes.size(), 0);
        for (const auto& [node, first] : shared) number[static_cast<std::size_t>(node)] = -1;
        std::vector<gp_Pnt> kept;
        for (std::size_t i = 0; i < number.size(); ++i) {
            if (number[i] < 0) continue;
            number[i] = static_cast<int>(kept.size());
            kept.push_back(out.nodes[i]);
        }
        for (const auto& [node, first] : shared)
            number[static_cast<std::size_t>(node)] = number[static_cast<std::size_t>(first)];
        out.nodes = std::move(kept);
        for (std::vector<int>& loop : out.loops)
            for (int& idx : loop) idx = number[static_cast<std::size_t>(idx)];
        for (PlanarFace::LoopEdge& le : out.edges)
            for (int& idx : le.nodes) idx = number[static_cast<std::size_t>(idx)];
    }
    return !out.loops.empty();
}

std::vector<gp_Pnt2d> planar_uv(const PlanarFace& pf) {
    std::vector<gp_Pnt2d> uv(pf.nodes.size());
    for (std::size_t i = 0; i < uv.size(); ++i) {
        double u = 0.0, v = 0.0;
        ElSLib::Parameters(pf.plane, pf.nodes[i], u, v);
        uv[i].SetCoord(u, v);
    }
    return uv;
}

// Everything of `pf.tri` but its triangles.
void fill_planar_nodes(PlanarFace& pf, const std::vector<gp_Pnt2d>& uv,
                       const IMeshTools_Parameters& params) {
    const Handle(Poly_Triangulation)& tri = pf.tri;
    const std::size_t n = uv.size();
    // Nodes and normals in the TShape's frame; the normal is the surface's own
    // (u x v), which extraction flips for a reversed face.
    const gp_Dir normal = pf.plane.Position().XDirection()
                              .Crossed(pf.plane.Position().YDirection())
                              .Transformed(pf.to_local);
    tri->AddNormals();
    for (std::size_t i = 0; i < n; ++i) {
        const int at = static_cast<int>(i) + 1;
        tri->SetNode(at, pf.nodes[i].Transformed(pf.to_local));
        tri->SetUVNode(at, uv[i]);
        tri->SetNormal(at, normal);
    }
    tri->Deflection(params.Deflection);
    tri->Parameters(new Poly_TriangulationParameters(params.Deflection, params.Angle,
                                                     params.MinSize));
}

// Give the face these triangles (numbers into ring_node). False when they do not cover the
// area `expected`, out of an outline of area `scale`, exactly.
bool fill_planar_face(PlanarFace& pf, const std::vector<gp_Pnt2d>& uv,
                      const std::vector<int>& ring_node, const std::vector<uint32_t>& corners,
                      double expected, double scale, const IMeshTools_Parameters& params) {
    const std::size_t n = uv.size(), n_tris = corners.size() / 3;
    Handle(Poly_Triangulation) tri =
        new Poly_Triangulation(static_cast<int>(n), static_cast<int>(n_tris), Standard_True);
    double covered = 0.0;
    for (std::size_t t = 0; t < n_tris; ++t) {
        const int a = ring_node[corners[3 * t]];
        int b = ring_node[corners[3 * t + 1]], c = ring_node[corners[3 * t + 2]];
        const gp_Pnt2d& pa = uv[static_cast<std::size_t>(a)];
        const gp_Pnt2d& pb = uv[static_cast<std::size_t>(b)];
        const gp_Pnt2d& pc = uv[static_cast<std::size_t>(c)];
        const double area2 = (pb.X() - pa.X()) * (pc.Y() - pa.Y()) -
                             (pc.X() - pa.X()) * (pb.Y() - pa.Y());
        if (area2 < 0.0) std::swap(b, c);  // counter-clockwise in the surface's (u, v)
        covered += 0.5 * std::abs(area2);
        tri->SetTriangle(static_cast<int>(t) + 1, Poly_Triangle(a + 1, b + 1, c + 1));
    }
    if (std::abs(covered - expected) > 1.0e-9 * scale) return false;
    pf.tri = tri;
    fill_planar_nodes(pf, uv, params);
    return true;
}

// Swap the diagonal of two neighbouring triangles wherever that leaves better ones, as in the
// kernel's own (Delaunay) meshes. Clipping ears also makes needles, such as between three nodes
// of different holes that are almost in line.
void even_out(std::vector<uint32_t>& corners, const std::vector<int>& ring_node,
              const std::vector<gp_Pnt2d>& uv) {
    const auto at = [&](uint32_t i) { return uv[static_cast<std::size_t>(ring_node[i])].XY(); };
    const auto key = [](uint32_t a, uint32_t b) { return (static_cast<uint64_t>(a) << 32) | b; };
    std::unordered_map<uint64_t, std::size_t> owner;  // the triangle left of each directed edge
    owner.reserve(corners.size());
    std::vector<std::pair<uint32_t, uint32_t>> check;
    const auto own = [&](std::size_t t) {
        for (std::size_t k = 0; k < 3; ++k) {
            const uint32_t a = corners[3 * t + k], b = corners[3 * t + (k + 1) % 3];
            owner[key(a, b)] = t;
            check.emplace_back(a, b);
        }
    };
    for (std::size_t t = 0; t < corners.size() / 3; ++t) {
        uint32_t* c = &corners[3 * t];
        if ((at(c[1]) - at(c[0])).Crossed(at(c[2]) - at(c[0])) < 0.0) std::swap(c[1], c[2]);
        own(t);
    }
    const auto opposite = [&](std::size_t t, uint32_t a, uint32_t b) {
        for (std::size_t k = 0; k < 2; ++k)
            if (corners[3 * t + k] != a && corners[3 * t + k] != b) return corners[3 * t + k];
        return corners[3 * t + 2];
    };
    // Swapping ends by itself; the limit is for rounding.
    for (std::size_t left = 20 * corners.size(); left > 0 && !check.empty(); --left) {
        const auto [a, b] = check.back();
        check.pop_back();
        const auto l = owner.find(key(a, b)), r = owner.find(key(b, a));
        if (l == owner.end() || r == owner.end()) continue;
        const std::size_t tl = l->second, tr = r->second;
        const uint32_t c = opposite(tl, a, b), d = opposite(tr, a, b);
        const gp_XY ca = at(a) - at(c), cb = at(b) - at(c), da = at(a) - at(d), db = at(b) - at(d);
        // The angles at c and d together exceed 180 degrees, and not by rounding: the nodes
        // around a hole lie on one circle, where both diagonals are equally good.
        const double size = ca.Modulus() * cb.Modulus() * da.Modulus() * db.Modulus();
        if (ca.Crossed(cb) * db.Dot(da) + ca.Dot(cb) * db.Crossed(da) >= -1.0e-9 * size) continue;
        const gp_XY cd = at(d) - at(c);
        if (ca.Crossed(cd) <= 0.0 || cd.Crossed(cb) <= 0.0) continue;  // not convex
        owner.erase(l);
        owner.erase(key(b, a));
        const uint32_t swapped[2][3] = {{c, a, d}, {d, b, c}};
        std::copy_n(swapped[0], 3, &corners[3 * tl]);
        std::copy_n(swapped[1], 3, &corners[3 * tr]);
        own(tl);
        own(tr);
    }
}

// Triangulate the gathered boundary, with well-shaped triangles if `even`. False (no triangulation) when the result does not
// cover the face exactly with every node used: BRepMesh then meshes the face.
bool triangulate_planar_face(PlanarFace& pf, const IMeshTools_Parameters& params, bool even) {
    const std::vector<gp_Pnt2d> uv = planar_uv(pf);
    // The wire enclosing the largest area is the outer boundary.
    std::vector<double> areas(pf.loops.size());
    std::size_t outer = 0;
    for (std::size_t k = 0; k < pf.loops.size(); ++k) {
        const std::vector<int>& loop = pf.loops[k];
        double a = 0.0;
        for (std::size_t j = 0; j < loop.size(); ++j) {
            const gp_Pnt2d& p = uv[static_cast<std::size_t>(loop[j])];
            const gp_Pnt2d& q = uv[static_cast<std::size_t>(loop[(j + 1) % loop.size()])];
            a += p.X() * q.Y() - q.X() * p.Y();
        }
        areas[k] = std::abs(0.5 * a);
        if (areas[k] > areas[outer]) outer = k;
    }
    double expected = areas[outer];
    for (std::size_t k = 0; k < pf.loops.size(); ++k)
        if (k != outer) expected -= areas[k];
    if (!(expected > 0.0)) return false;

    // earcut numbers the rings' points consecutively, outer ring first.
    std::vector<std::vector<std::array<double, 2>>> rings;
    std::vector<int> ring_node;
    ring_node.reserve(uv.size());
    std::vector<char> used(uv.size(), 0);
    std::size_t touching = 0;  // holes meeting another wire at a node
    auto add_ring = [&](const std::vector<int>& loop) {
        std::vector<std::array<double, 2>> ring;
        ring.reserve(loop.size());
        for (const int idx : loop) {
            const gp_Pnt2d& p = uv[static_cast<std::size_t>(idx)];
            ring.push_back({p.X(), p.Y()});
            ring_node.push_back(idx);
            if (used[static_cast<std::size_t>(idx)] && !rings.empty()) ++touching;
            used[static_cast<std::size_t>(idx)] = 1;
        }
        rings.push_back(std::move(ring));
    };
    add_ring(pf.loops[outer]);
    for (std::size_t k = 0; k < pf.loops.size(); ++k)
        if (k != outer) add_ring(pf.loops[k]);
    // A polygon with h holes has exactly n - 2 + 2h triangles over all of its n corners, and two
    // fewer for every corner at which a hole touches.
    const std::size_t n_tris = ring_node.size() - 2 + 2 * (pf.loops.size() - 1) - 2 * touching;
    // Ear clipping took seconds on a circuit board's thousand drill holes.
    constexpr std::size_t kManyLoops = 65;
    if (pf.loops.size() >= kManyLoops || touching > 0) {
        std::vector<uint32_t> swept = sweep_triangulate(rings);
        if (even) even_out(swept, ring_node, uv);
        if (swept.size() == 3 * n_tris &&
            fill_planar_face(pf, uv, ring_node, swept, expected, areas[outer], params))
            return true;
    }
    std::vector<uint32_t> ears = mapbox::earcut<uint32_t>(rings);
    if (even) even_out(ears, ring_node, uv);
    return ears.size() == 3 * n_tris &&
           fill_planar_face(pf, uv, ring_node, ears, expected, areas[outer], params);
}

// Replace the face's triangulation and give its edges their polygons on it.
void attach_planar_face(const PlanarFace& pf, double lin) {
    BRep_Builder builder;
    TopLoc_Location loc;
    const Handle(Poly_Triangulation) old = BRep_Tool::Triangulation(pf.face, loc);
    if (!old.IsNull())
        for (const PlanarFace::LoopEdge& le : pf.edges)
            builder.UpdateEdge(le.edge, Handle(Poly_PolygonOnTriangulation)(), old, loc);
    builder.UpdateFace(pf.face, pf.tri);
    for (const PlanarFace::LoopEdge& le : pf.edges) {
        const int m = static_cast<int>(le.nodes.size());
        TColStd_Array1OfInteger idx(1, m);
        TColStd_Array1OfReal prm(1, m);
        for (int k = 0; k < m; ++k) {
            idx.SetValue(k + 1, le.nodes[static_cast<std::size_t>(k)] + 1);
            prm.SetValue(k + 1, le.prm[static_cast<std::size_t>(k)]);
        }
        Handle(Poly_PolygonOnTriangulation) poly = new Poly_PolygonOnTriangulation(idx, prm);
        poly->Deflection(lin);
        builder.UpdateEdge(le.edge, poly, pf.tri, pf.face.Location());
    }
}

// BRepMesh triangulates a face in its (u, v) plane, scaled so that a unit is a unit of length
// both ways, and splits a triangle while its normals differ too much. On a wing skin that is
// tightly curved around the nose and straight along the span this never pays off: a triangle
// short enough around the nose is also short along the span, and two skins took 390,000
// triangles where 5,000 are closer to the surface. So measure how long a step each direction
// allows and shrink the direction that allows the longer one.

// How the surface bends along its u (or v) lines: on kLines of them, the length of each short
// piece and how much the normal turns per unit of length there. Sampling fails where one scale
// per direction cannot describe the surface: its lines meet at a flat angle or run together, as
// on a fillet's corner patch.
constexpr int kLines = 9;
struct Bends {
    struct Piece {
        double length, rate;
    };
    std::vector<Piece> lines[kLines];
    double longest = 0.0;
};
bool measure_bends(const BRepAdaptor_Surface& surface, bool along_u, const double (&along)[2],
                   const double (&across)[2], Bends& bends) {
    constexpr double kMinSine = 0.5, kMinSpacing = 0.2;
    const int spans = along_u ? surface.NbUIntervals(GeomAbs_CN) : surface.NbVIntervals(GeomAbs_CN);
    // A multiple of kLines, so that each part of a line faces one line of the other direction.
    const int samples = kLines * std::clamp((4 * spans + kLines - 1) / kLines, 2, 24);
    for (int line = 0; line < kLines; ++line) {
        const double fixed = across[0] + (across[1] - across[0]) * (line + 0.5) / kLines;
        double narrowest = Precision::Infinite(), widest = 0.0, length = 0.0;
        gp_Pnt last_point;
        gp_Vec last_normal;
        for (int i = 0; i <= samples; ++i) {
            const double t = along[0] + (along[1] - along[0]) * i / samples;
            gp_Pnt point;
            gp_Vec du, dv;
            surface.D1(along_u ? t : fixed, along_u ? fixed : t, point, du, dv);
            gp_Vec normal = du ^ dv;
            if (normal.Magnitude() <= kMinSine * du.Magnitude() * dv.Magnitude()) return false;
            normal.Normalize();
            const double spacing = (along_u ? dv : du).Magnitude();
            narrowest = std::min(narrowest, spacing);
            widest = std::max(widest, spacing);
            if (i) {
                const double moved = point.Distance(last_point);
                length += moved;
                bends.lines[line].push_back(
                    {moved, moved > 1.0e-6 ? normal.Angle(last_normal) / moved : 0.0});
            }
            last_point = point;
            last_normal = normal;
        }
        if (narrowest < kMinSpacing * widest) return false;
        bends.longest = std::max(bends.longest, length);
    }
    return true;
}

// What to multiply the length of a (u, v) unit by, each way; {1, 1} leaves the face alone.
// Of all fixed proportions, take the one that needs the fewest triangles over the whole face.
// The tightest bend alone does not tell: one kink along a swept tube says nothing about the
// rest of it, and stretching the way around the tube for it multiplied the triangles without end.
std::pair<double, double> stretch(const IMeshData::IFaceHandle& face, const IMeshTools_Parameters& params) {
    // Stay as near to square as this many times the fewest triangles allows: it keeps them well
    // shaped and leaves mildly uneven surfaces as they were.
    constexpr double kMargin = 1.5;
    constexpr int kSteps = 15;  // proportions sqrt(2)^k, up to 181 either way
    double u[2], v[2];
    BRepTools::UVBounds(face->GetFace(), u[0], u[1], v[0], v[1]);
    Bends bends_u, bends_v;
    const BRepAdaptor_Surface& surface = *face->GetSurface();
    if (!measure_bends(surface, true, u, v, bends_u) || !measure_bends(surface, false, v, u, bends_v))
        return {1.0, 1.0};
    // The longest step that keeps both the angular and the chord tolerance.
    const auto step = [&](double rate, double longest) {
        if (rate < 1.0e-12) return longest;
        return std::max(params.MinSize,
                        std::min({longest, 2.0 * params.Angle / rate,
                                  std::sqrt(8.0 * params.Deflection / rate)}));
    };
    double count[2 * kSteps + 1] = {}, ratios[2 * kSteps + 1];
    for (int k = -kSteps; k <= kSteps; ++k) ratios[k + kSteps] = std::pow(2.0, 0.5 * k);
    const std::size_t part_u = bends_u.lines[0].size() / kLines;
    const std::size_t part_v = bends_v.lines[0].size() / kLines;
    for (int i = 0; i < kLines; ++i)
        for (int j = 0; j < kLines; ++j)
            for (std::size_t a = i * part_u; a < (i + 1) * part_u; ++a)
                for (std::size_t b = j * part_v; b < (j + 1) * part_v; ++b) {
                    const Bends::Piece& pu = bends_u.lines[j][a];
                    const Bends::Piece& pv = bends_v.lines[i][b];
                    const double area = pu.length * pv.length;
                    const double step_u = step(pu.rate, bends_u.longest);
                    const double step_v = step(pv.rate, bends_v.longest);
                    for (std::size_t k = 0; k < std::size(count); ++k) {
                        // Here a triangle is ratios[k] times as long along v as along u.
                        const double along_u = std::min(step_u, step_v / ratios[k]);
                        count[k] += area / (ratios[k] * along_u * along_u);
                    }
                }
    const double fewest = *std::min_element(std::begin(count), std::end(count));
    if (!(fewest > 0.0) || !std::isfinite(fewest)) return {1.0, 1.0};
    for (int k = 0; k <= kSteps; ++k) {
        const double by = ratios[kSteps + k];
        const double along_v = count[kSteps + k], along_u = count[kSteps - k];
        if (std::min(along_u, along_v) > kMargin * fewest) continue;
        return along_v <= along_u ? std::pair{1.0, by} : std::pair{by, 1.0};
    }
    return {1.0, 1.0};
}

template <class Base>
class StretchedSplitter : public Base {
public:
    // Set by the owning algorithm, which only sees its splitter as const.
    mutable std::pair<double, double> by{1.0, 1.0};

protected:
    void computeDelta(const Standard_Real length_u, const Standard_Real length_v) override {
        Base::computeDelta(length_u, length_v);
        this->myDelta.first *= by.first;
        this->myDelta.second *= by.second;
    }
};

// A face that folds over itself never gets close enough to its own triangles, so BRepMesh keeps
// splitting them: one crumpled loft face held the document for an hour. Refinement of a face stops
// here; the triangles it has by then cover the face and share the nodes of its edges.
// Only the thread's own work counts, or a face would get fewer triangles on a busy computer.
constexpr auto kFaceMeshBudget = std::chrono::seconds(20);

std::chrono::nanoseconds thread_work() {
#ifdef _WIN32
    FILETIME created, exited, kernel, user;
    if (GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
        const auto ticks = [](const FILETIME& t) {
            return (static_cast<std::int64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
        };
        return std::chrono::nanoseconds(100 * (ticks(kernel) + ticks(user)));
    }
#elif defined(CLOCK_THREAD_CPUTIME_ID)
    timespec t{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0)
        return std::chrono::seconds(t.tv_sec) + std::chrono::nanoseconds(t.tv_nsec);
#endif
    return std::chrono::steady_clock::now().time_since_epoch();
}

class FaceMeshDeadline : public Message_ProgressIndicator {
protected:
    Standard_Boolean UserBreak() override {
        return thread_work() >= deadline_ ? Standard_True : Standard_False;
    }
    void Show(const Message_ProgressScope&, const Standard_Boolean) override {}

private:
    const std::chrono::nanoseconds deadline_ = thread_work() + kFaceMeshBudget;
};

template <class Splitter, class Mesher>
class DirectionalMeshAlgo
    : public BRepMesh_DelaunayDeflectionControlMeshAlgo<StretchedSplitter<Splitter>, Mesher> {
    using Base = BRepMesh_DelaunayDeflectionControlMeshAlgo<StretchedSplitter<Splitter>, Mesher>;

public:
    void Perform(const IMeshData::IFaceHandle& face, const IMeshTools_Parameters& params,
                 const Message_ProgressRange& /*range*/) override {
        IMeshTools_Parameters own = params;
        const auto by = stretch(face, params);
        this->getRangeSplitter().by = by;
        // OCCT lets the inside of a face turn twice as far per triangle as its edges. The excess
        // triangles used to hide that; without them a swept tube would be measurably thinner
        // than a cylinder, so follow the edges. The count grows with the square of the angle, so
        // tighten it no further than the triangles saved: a coil spring saves only a few.
        own.AngleInterior = std::max(params.Angle,
                                     params.AngleInterior / std::sqrt(by.first * by.second));
        Handle(FaceMeshDeadline) deadline = new FaceMeshDeadline;
        Base::Perform(face, own, deadline->Start());
    }
};

// Meshes faces whose outline is a rectangle in (u, v): bores, conical chamfers, the rounded rims
// of holes. OCCT places the nodes as ever. When they form a full grid, its cells are cut in two
// here, which takes a fraction of the time OCCT needs to find such triangles; else OCCT does it.
template <class Splitter, class Mesher>
class GridMeshAlgo : public BRepMesh_DelaunayNodeInsertionMeshAlgo<Splitter, Mesher> {
    using Base = BRepMesh_DelaunayNodeInsertionMeshAlgo<Splitter, Mesher>;

public:
    // `nodes_first`: whether OCCT places the nodes inside the face before it makes triangles.
    explicit GridMeshAlgo(bool nodes_first) : nodes_first_(nodes_first) {}

protected:
    void generateMesh(const Message_ProgressRange& range) override {
        std::vector<gp_Pnt2d> inside;
        const auto nodes = this->getRangeSplitter().GenerateSurfaceNodes(this->getParameters());
        if (!nodes.IsNull()) inside.assign(nodes->begin(), nodes->end());
        if (fill_grid(inside)) return;
        if (nodes_first_) {
            for (const gp_Pnt2d& at : inside)
                if (this->getClassifier()->Perform(at) == TopAbs_IN) add_node(at);
            this->SetPreProcessSurfaceNodes(Standard_True);
        }
        Base::generateMesh(range);
    }

private:
    // The distinct values of a coordinate, in order.
    struct Lines {
        std::vector<double> at;
        double same = 0.0;

        explicit Lines(std::vector<double> all) {
            std::sort(all.begin(), all.end());
            same = 1e-9 * (all.back() - all.front());
            for (const double x : all)
                if (at.empty() || x - at.back() > same) at.push_back(x);
        }
        // The line `x` is on, or -1.
        int find(double x) const {
            const auto it = std::lower_bound(at.begin(), at.end(), x - same);
            return it != at.end() && *it - x <= same ? static_cast<int>(it - at.begin()) : -1;
        }
    };

    int add_node(const gp_Pnt2d& at) {
        return this->registerNode(this->getRangeSplitter().Point(at), at, BRepMesh_Free,
                                  Standard_False);
    }

    bool fill_grid(const std::vector<gp_Pnt2d>& inside) {
        // So far the mesh has the nodes and links of the outline only.
        const Handle(BRepMesh_DataStructureOfDelaun)& mesh = this->getStructure();
        const int count = mesh->NbNodes();
        if (count < 4 || mesh->NbLinks() != count) return false;
        std::vector<double> all_u, all_v;
        for (int n = 1; n <= count; ++n) {
            all_u.push_back(mesh->GetNode(n).Coord().X());
            all_v.push_back(mesh->GetNode(n).Coord().Y());
        }
        const Lines us(all_u), vs(all_v);
        const int nu = static_cast<int>(us.at.size()), nv = static_cast<int>(vs.at.size());
        if (nu < 2 || nv < 2 || count != 2 * (nu - 1 + nv - 1)) return false;
        const auto on_border = [&](int u, int v) {
            return u == 0 || v == 0 || u == nu - 1 || v == nv - 1;
        };
        std::vector<int> grid(static_cast<std::size_t>(nu) * nv, 0);
        const auto node = [&](int u, int v) -> int& {
            return grid[static_cast<std::size_t>(u) * nv + v];
        };
        std::vector<std::pair<int, int>> place;
        for (int n = 1; n <= count; ++n) {
            const auto [u, v] =
                place.emplace_back(us.find(all_u[n - 1]), vs.find(all_v[n - 1]));
            if (u < 0 || v < 0 || !on_border(u, v) || node(u, v)) return false;
            node(u, v) = n;
        }
        for (int l = 1; l <= count; ++l) {
            const auto [u0, v0] = place[mesh->GetLink(l).FirstNode() - 1];
            const auto [u1, v1] = place[mesh->GetLink(l).LastNode() - 1];
            const bool along_u = v0 == v1 && std::abs(u1 - u0) == 1 && (v0 == 0 || v0 == nv - 1);
            const bool along_v = u0 == u1 && std::abs(v1 - v0) == 1 && (u0 == 0 || u0 == nu - 1);
            if (!along_u && !along_v) return false;
        }
        std::vector<std::pair<const gp_Pnt2d*, int*>> added;
        for (const gp_Pnt2d& at : inside) {
            const gp_Pnt2d scaled = this->getRangeSplitter().Scale(at, Standard_True);
            const int u = us.find(scaled.X()), v = vs.find(scaled.Y());
            if (u < 0 || v < 0) return false;
            if (on_border(u, v)) continue;
            if (node(u, v)) return false;
            node(u, v) = -1;
            added.emplace_back(&at, &node(u, v));
        }
        if (static_cast<int>(added.size()) != (nu - 2) * (nv - 2)) return false;
        for (const auto& [at, index] : added) *index = add_node(*at);

        const auto triangle = [&](const std::array<int, 3>& nodes) {
            int links[3];
            Standard_Boolean forward[3];
            for (int k = 0; k < 3; ++k) {
                const int link =
                    mesh->AddLink(BRepMesh_Edge(nodes[k], nodes[(k + 1) % 3], BRepMesh_Free));
                links[k] = std::abs(link);
                forward[k] = link > 0;
            }
            mesh->AddElement(BRepMesh_Triangle(links, forward, BRepMesh_Free));
        };
        for (int u = 0; u + 1 < nu; ++u)
            for (int v = 0; v + 1 < nv; ++v) {
                triangle({node(u, v), node(u + 1, v), node(u + 1, v + 1)});
                triangle({node(u, v), node(u + 1, v + 1), node(u, v + 1)});
            }
        return true;
    }

    bool nodes_first_;
};

// Delabella is chosen only where long double is wider than double (see mesh_body). Elsewhere it
// must not even be compiled: BRepMesh_CustomDelaunayBaseMeshAlgo calls BRepMesh_Delaun members
// OCCT's DLL does not export.
#if LDBL_MANT_DIG > DBL_MANT_DIG
// OCCT's BRepMesh_DelabellaBaseMeshAlgo with a way out. Rounding can break Delabella's hull, for
// one on the corner a hole leaves when it touches two sides of a block: its points are on one
// circle. In OCCT the face then got no triangles, or the mesher never came back. Here the points
// go to Watson instead.
class DelabellaMeshAlgo : public BRepMesh_CustomBaseMeshAlgo {
protected:
    void generateMesh(const Message_ProgressRange& range) override {
        if (find_triangles()) {
            BRepMesh_CustomBaseMeshAlgo::generateMesh(range);
            return;
        }
        // As in BRepMesh_DelaunayBaseMeshAlgo.
        const Handle(BRepMesh_DataStructureOfDelaun)& mesh = this->getStructure();
        const int count = mesh->NbNodes();
        IMeshData::VectorOfInteger order(count, this->getAllocator());
        for (int n = 1; n <= count; ++n) order.Append(n);
        const std::pair<int, int> cells = this->getCellsCount(count);
        BRepMesh_Delaun watson(mesh, order, cells.first, cells.second);
        BRepMesh_MeshTool(mesh).EraseFreeLinks();
        if (range.More()) this->postProcessMesh(watson, range);
    }

    void buildBaseTriangulation() override {
        const Handle(BRepMesh_DataStructureOfDelaun)& mesh = this->getStructure();
        for (const gp_XY& corner : corners_)
            mesh->AddNode(BRepMesh_Vertex(corner.X(), corner.Y(), BRepMesh_Free));
        for (const std::array<int, 3>& nodes : triangles_) {
            int links[3];
            Standard_Boolean forward[3];
            for (int k = 0; k < 3; ++k) {
                const int link =
                    mesh->AddLink(BRepMesh_Edge(nodes[k], nodes[(k + 1) % 3], BRepMesh_Free));
                links[k] = std::abs(link);
                forward[k] = link > 0;
            }
            mesh->AddElement(BRepMesh_Triangle(links, forward, BRepMesh_Free));
        }
        triangles_ = {};
    }

private:
    // The triangles of the nodes and of four corners around them.
    bool find_triangles() {
        const Handle(BRepMesh_DataStructureOfDelaun)& mesh = this->getStructure();
        const int count = mesh->NbNodes();
        std::vector<double> xy;
        xy.reserve(2 * (static_cast<std::size_t>(count) + corners_.size()));
        Bnd_B2d box;
        for (int n = 1; n <= count; ++n) {
            const gp_XY& at = mesh->GetNode(n).Coord();
            xy.insert(xy.end(), {at.X(), at.Y()});
            box.Add(gp_Pnt2d(at));
        }
        box.Enlarge(0.1 * (box.CornerMax() - box.CornerMin()).Modulus());
        const gp_XY low = box.CornerMin(), high = box.CornerMax();
        corners_ = {low, gp_XY(high.X(), low.Y()), high, gp_XY(low.X(), high.Y())};
        for (const gp_XY& corner : corners_) xy.insert(xy.end(), {corner.X(), corner.Y()});
        const double wide = high.X() - low.X(), tall = high.Y() - low.Y();
        for (std::size_t k = 0; k < xy.size(); k += 2) {
            xy[k] = (xy[k] - low.X()) / wide - 0.5;
            xy[k + 1] = (xy[k + 1] - low.Y()) / tall - 0.5;
        }
        triangles_.clear();
        return geom::delaunay_triangles(xy, [this](int a, int b, int c) {
            triangles_.push_back({a + 1, c + 1, b + 1});
        });
    }

    std::array<gp_XY, 4> corners_;
    std::vector<std::array<int, 3>> triangles_;
};

// BRepMesh_DelabellaMeshAlgoFactory with the mesher above.
class DelabellaMeshFactory : public IMeshTools_MeshAlgoFactory {
public:
    Handle(IMeshTools_MeshAlgo) GetAlgo(const GeomAbs_SurfaceType type,
                                        const IMeshTools_Parameters& params) const override {
        using Mesher = BRepMesh_CustomDelaunayBaseMeshAlgo<DelabellaMeshAlgo>;
        switch (type) {
            case GeomAbs_Plane:
                if (!params.InternalVerticesMode) return new DelabellaMeshAlgo;
                return new BRepMesh_DelaunayNodeInsertionMeshAlgo<BRepMesh_DefaultRangeSplitter, Mesher>;
            case GeomAbs_Sphere:
                return nodes_first(
                    new BRepMesh_DelaunayNodeInsertionMeshAlgo<BRepMesh_SphereRangeSplitter, Mesher>);
            case GeomAbs_SurfaceOfRevolution:
                return nodes_first(
                    new BRepMesh_DelaunayDeflectionControlMeshAlgo<BRepMesh_BoundaryParamsRangeSplitter, Mesher>);
            default:
                return nodes_first(
                    new BRepMesh_DelaunayDeflectionControlMeshAlgo<BRepMesh_NURBSRangeSplitter, Mesher>);
        }
    }

private:
    template <class Algo>
    static Handle(IMeshTools_MeshAlgo) nodes_first(Algo* made) {
        made->SetPreProcessSurfaceNodes(Standard_True);
        return made;
    }
};
#endif

// The mesh algorithms of `Factory` for every surface but the ones named here.
template <class Factory, class Mesher, bool kDelabella>
class DisplayMeshFactory : public Factory {
public:
    Handle(IMeshTools_MeshAlgo) GetAlgo(const GeomAbs_SurfaceType type,
                                        const IMeshTools_Parameters& params) const override {
        switch (type) {
            case GeomAbs_BSplineSurface:
            case GeomAbs_BezierSurface:
                return algo<BRepMesh_NURBSRangeSplitter>();
            // OCCT 7.9.3's Delabella factory hands these the splitter above. It asks for the
            // surface's own bounds, which are infinite along the extrusion, finds no nodes and
            // leaves the face without a triangle: a hole in the picture.
            case GeomAbs_SurfaceOfExtrusion:
                return algo<BRepMesh_ExtrusionRangeSplitter>();
            case GeomAbs_Cylinder:
                return new GridMeshAlgo<BRepMesh_CylinderRangeSplitter, Mesher>(kDelabella);
            case GeomAbs_Cone:
                return new GridMeshAlgo<BRepMesh_ConeRangeSplitter, Mesher>(kDelabella);
            case GeomAbs_Torus:
                return new GridMeshAlgo<BRepMesh_TorusRangeSplitter, Mesher>(kDelabella);
            default:
                return Factory::GetAlgo(type, params);
        }
    }

private:
    template <class Splitter>
    static Handle(IMeshTools_MeshAlgo) algo() {
        auto* made = new DirectionalMeshAlgo<Splitter, Mesher>;
        if constexpr (kDelabella)
            made->SetPreProcessSurfaceNodes(Standard_True);
        return made;
    }
};

// Places the points on the edges on one thread. OCCT's threads all take them from one allocator
// behind one lock, and on Windows waiting for it took up to half the time of a whole mesh.
class EdgeDiscretOnOneThread : public BRepMesh_EdgeDiscret {
protected:
    Standard_Boolean performInternal(const Handle(IMeshData_Model)& model,
                                     const IMeshTools_Parameters& params,
                                     const Message_ProgressRange& range) override {
        IMeshTools_Parameters alone = params;
        alone.InParallel = Standard_False;
        return BRepMesh_EdgeDiscret::performInternal(model, alone, range);
    }
};

void run_mesher(const TopoDS_Shape& shape, const IMeshTools_Parameters& params) {
    Handle(IMeshTools_MeshAlgoFactory) factory;
#if LDBL_MANT_DIG > DBL_MANT_DIG
    if (params.MeshAlgo == IMeshTools_MeshAlgoType_Delabella)
        factory = new DisplayMeshFactory<DelabellaMeshFactory,
                                         BRepMesh_CustomDelaunayBaseMeshAlgo<DelabellaMeshAlgo>, true>;
    else
#endif
        factory = new DisplayMeshFactory<BRepMesh_MeshAlgoFactory, BRepMesh_DelaunayBaseMeshAlgo, false>;
    Handle(BRepMesh_Context) context = new BRepMesh_Context(params.MeshAlgo);
    context->SetEdgeDiscret(new EdgeDiscretOnOneThread);
    context->SetFaceDiscret(new BRepMesh_FaceDiscret(factory));
    BRepMesh_IncrementalMesh mesher;
    mesher.SetShape(shape);
    mesher.ChangeParameters() = params;
    mesher.Perform(context);
}

// Mesh `shape` for display, doing work only for the faces that need it. BRepMesh keeps
// a triangulation that already matches, but still rebuilds its model of every face and
// edge to find that out; on a body with hundreds of faces that walk alone costs as much
// as an edit. So faces meshed by this exact request are left alone, the heavy planar
// ones take the fast path, and BRepMesh gets the rest together with the already-meshed
// faces they share an edge with (whose edge nodes it then reuses).
void mesh_changed_faces(const TopoDS_Shape& shape, IMeshTools_Parameters params,
                        const Mesher& mesher, bool even) {
    std::vector<TopoDS_Face> heavy, rest;
    TopTools_MapOfShape visited, current;
    bool all_planar = true;
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next()) {
        if (!visited.Add(ex.Current())) continue;
        const TopoDS_Face face = TopoDS::Face(ex.Current());
        TopLoc_Location loc;
        if (meshed_as_requested(BRep_Tool::Triangulation(face, loc), params)) {
            current.Add(face);
            continue;
        }
        const bool planar = BRepAdaptor_Surface(face, Standard_False).GetType() == GeomAbs_Plane;
        all_planar &= planar;
        if (planar && estimate_boundary_nodes(face, params.Angle) >= kPlanarFastPathMinNodes)
            heavy.push_back(face);
        else if (keeps_imported_mesh(face))
            current.Add(face);
        else
            rest.push_back(face);
    }
    if (heavy.empty() && current.IsEmpty()) {
        // A batch of small flat parts already has parallelism across bodies.
        // Launching another pool for the faces of each box wastes CPU time.
        if (params.InParallel && all_planar && rest.size() <= 6 &&
            chudware::pool::shared().in_worker())
            params.InParallel = Standard_False;
        mesher(shape, params);
        return;
    }

    TopTools_IndexedDataMapOfShapeListOfShape edge_faces;
    TopExp::MapShapesAndAncestors(shape, TopAbs_EDGE, TopAbs_FACE, edge_faces);
    auto brepmesh = [&](const std::vector<TopoDS_Face>& faces, bool free_edges) {
        BRep_Builder builder;
        TopoDS_Compound part;
        builder.MakeCompound(part);
        bool any = false;
        TopTools_MapOfShape neighbours;
        for (const TopoDS_Face& face : faces) {
            builder.Add(part, face);
            any = true;
            for (TopExp_Explorer ex(face, TopAbs_EDGE); ex.More(); ex.Next()) {
                if (!edge_faces.Contains(ex.Current())) continue;
                for (TopTools_ListIteratorOfListOfShape it(edge_faces.FindFromKey(ex.Current()));
                     it.More(); it.Next())
                    if (current.Contains(it.Value()) && neighbours.Add(it.Value()))
                        builder.Add(part, it.Value());
            }
        }
        // Edges outside any face (imported reference curves) carry their own polygon.
        for (TopExp_Explorer ex(shape, TopAbs_EDGE, TopAbs_FACE); free_edges && ex.More(); ex.Next()) {
            TopLoc_Location loc;
            if (!BRep_Tool::Polygon3D(TopoDS::Edge(ex.Current()), loc).IsNull()) continue;
            builder.Add(part, ex.Current());
            any = true;
        }
        if (any) mesher(part, params);
    };
    // The other faces first: they fix the nodes of the edges the planar faces share.
    brepmesh(rest, true);
    if (heavy.empty()) return;

    std::vector<PlanarFace> planar(heavy.size());
    std::vector<char> ready(heavy.size(), 0);
    EdgeNodeCache fresh;
    TopTools_MapOfShape pending;
    for (const TopoDS_Face& face : heavy) pending.Add(face);
    const auto attached = [&](const TopoDS_Edge& edge, EdgeNodes& out) {
        return attached_edge_nodes(edge, edge_faces, pending, out);
    };
    for (std::size_t i = 0; i < heavy.size(); ++i) {
        try {
            ready[i] = gather_planar_face(heavy[i], attached, fresh, params, planar[i]);
        } catch (const Standard_Failure&) {
        }
    }
    OSD_Parallel::For(0, static_cast<int>(heavy.size()), [&](int i) {
        const std::size_t at = static_cast<std::size_t>(i);
        if (!ready[at]) return;
        try {
            ready[at] = triangulate_planar_face(planar[at], params, even);
        } catch (...) {
            ready[at] = 0;
        }
    }, heavy.size() < 2 || !params.InParallel);
    std::vector<TopoDS_Face> declined;
    for (std::size_t i = 0; i < heavy.size(); ++i) {
        if (ready[i]) {
            attach_planar_face(planar[i], params.Deflection);
            if (!even) planar[i].tri->SetMeshPurpose(planar[i].tri->MeshPurpose() | kFlatDisplayMesh);
            current.Add(heavy[i]);
        } else if (!keeps_imported_mesh(heavy[i])) {
            declined.push_back(heavy[i]);
        }
    }
    brepmesh(declined, false);
}

// The nodes of `edge` on the face with the mesh `tri`; nothing when they are not there.
bool nodes_on(const TopoDS_Edge& edge, const Handle(Poly_Triangulation)& tri, EdgeNodes& out) {
    TopLoc_Location loc;
    const Handle(Poly_PolygonOnTriangulation) poly = BRep_Tool::PolygonOnTriangulation(edge, tri, loc);
    if (poly.IsNull() || !poly->HasParameters() || poly->NbNodes() < 2) return false;
    for (int i = 1; i <= poly->NbNodes(); ++i) {
        out.pts.push_back(tri->Node(poly->Node(i)));
        out.prm.push_back(poly->Parameters()->Value(i));
    }
    return true;
}

bool same_point(const gp_Pnt& a, const gp_Pnt& b) {
    return a.X() == b.X() && a.Y() == b.Y() && a.Z() == b.Z();
}

// Meshing marks a shape as changed since it was last checked, which its geometry is not.
class KeepFlags {
public:
    explicit KeepFlags(const TopoDS_Shape& shape)
        : shape_(shape.TShape()), modified_(shape_->Modified()), checked_(shape_->Checked()) {}
    ~KeepFlags() {
        shape_->Modified(modified_);
        shape_->Checked(checked_);
    }
    KeepFlags(const KeepFlags&) = delete;
    KeepFlags& operator=(const KeepFlags&) = delete;

private:
    Handle(TopoDS_TShape) shape_;
    bool modified_, checked_;
};

}  // namespace

struct FlatMesh::Recipe {
    // One edge's nodes, in the order the boundary is walked: where a smaller mesh that stays
    // has the same ones, or else a copy.
    struct Edge {
        Handle(Poly_Triangulation) mesh;
        Handle(Poly_PolygonOnTriangulation) polygon;
        std::unique_ptr<EdgeNodes> copy;
    };
    TopoDS_Face face;
    IMeshTools_Parameters params;
    std::shared_ptr<const std::vector<Edge>> edges;
    std::shared_ptr<const std::vector<Poly_Triangle>> triangles;  // null: to be found again
    Handle(Poly_Triangulation) mesh;  // the face's own, while it is on
};

std::size_t FlatMesh::bytes(const TopoDS_Face& face) {
    TopLoc_Location loc;
    const Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
    if (tri.IsNull() || !(tri->MeshPurpose() & kFlatDisplayMesh) || !loc.IsIdentity() ||
        tri->Parameters().IsNull()) return 0;
    // Position, (u, v) and normal; then an index and a parameter in the edge's polygon.
    constexpr std::size_t kNode = 3 * sizeof(double) + 2 * sizeof(double) + 3 * sizeof(float) +
                                  sizeof(int) + sizeof(double);
    return static_cast<std::size_t>(tri->NbNodes()) * kNode +
           static_cast<std::size_t>(tri->NbTriangles()) * sizeof(Poly_Triangle);
}

std::optional<FlatMesh> FlatMesh::describe(const TopoDS_Face& face) {
    const std::size_t size = bytes(face);
    if (!size) return std::nullopt;
    TopLoc_Location loc;
    const Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
    auto recipe = std::make_shared<Recipe>();
    recipe->face = face;
    recipe->mesh = tri;
    recipe->params.Deflection = tri->Parameters()->Deflection();
    recipe->params.Angle = tri->Parameters()->Angle();
    recipe->params.MinSize = tri->Parameters()->MinSize();
    std::vector<Recipe::Edge> edges;
    std::size_t copied = 0;
    const auto nodes_of = [&](const TopoDS_Edge& edge, EdgeNodes& out) {
        if (!edge.Location().IsIdentity() || !nodes_on(edge, tri, out)) return Attached::Unusable;
        Recipe::Edge from;
        const auto& curves = Handle(BRep_TEdge)::DownCast(edge.TShape())->Curves();
        for (BRep_ListIteratorOfListOfCurveRepresentation it(curves); it.More(); it.Next()) {
            const Handle(BRep_CurveRepresentation)& rep = it.Value();
            if (!rep->IsPolygonOnTriangulation() || rep->IsPolygonOnClosedTriangulation() ||
                !rep->Location().IsIdentity()) continue;
            // Another large flat mesh may be taken off too, and must not be kept for this one.
            const Handle(Poly_Triangulation)& other = rep->Triangulation();
            if (other.IsNull() || (other->MeshPurpose() & kFlatDisplayMesh) ||
                (!from.mesh.IsNull() && from.mesh->NbNodes() <= other->NbNodes())) continue;
            EdgeNodes theirs;
            if (!nodes_on(edge, other, theirs) || theirs.prm != out.prm ||
                !std::equal(theirs.pts.begin(), theirs.pts.end(), out.pts.begin(), same_point))
                continue;
            from.mesh = other;
            from.polygon = rep->PolygonOnTriangulation();
        }
        if (from.mesh.IsNull()) {
            copied += out.pts.size() * (sizeof(gp_Pnt) + sizeof(double));
            from.copy = std::make_unique<EdgeNodes>(out);
        }
        edges.push_back(std::move(from));
        return Attached::Found;
    };
    PlanarFace made;
    EdgeNodeCache fresh;
    try {
        if (!gather_planar_face(face, nodes_of, fresh, recipe->params, made)) return std::nullopt;
    } catch (const Standard_Failure&) {
        return std::nullopt;
    }
    // Everything else about the mesh follows from these.
    bool same = copied < size / 4 && static_cast<int>(made.nodes.size()) == tri->NbNodes();
    for (int i = 0; same && i < tri->NbNodes(); ++i)
        same = same_point(made.nodes[static_cast<std::size_t>(i)], tri->Node(i + 1));
    if (!same) return std::nullopt;
    recipe->edges = std::make_shared<const std::vector<Recipe::Edge>>(std::move(edges));
    FlatMesh out;
    out.recipe_ = std::move(recipe);
    return out;
}

bool FlatMesh::on() const {
    TopLoc_Location loc;
    return !recipe_->mesh.IsNull() &&
           recipe_->mesh == BRep_Tool::Triangulation(recipe_->face, loc);
}

void FlatMesh::take_off() {
    if (!on()) return;
    auto next = std::make_shared<Recipe>(*recipe_);
    const Handle(Poly_Triangulation) tri = next->mesh;
    next->mesh.Nullify();
    auto triangles = std::make_shared<std::vector<Poly_Triangle>>();
    triangles->reserve(static_cast<std::size_t>(tri->NbTriangles()));
    for (int i = 1; i <= tri->NbTriangles(); ++i) triangles->push_back(tri->Triangle(i));
    next->triangles = std::move(triangles);

    BRep_Builder builder;
    for (TopExp_Explorer ex(next->face, TopAbs_EDGE); ex.More(); ex.Next()) {
        const TopoDS_Edge& edge = TopoDS::Edge(ex.Current());
        const KeepFlags keep(edge);
        builder.UpdateEdge(edge, Handle(Poly_PolygonOnTriangulation)(), tri, TopLoc_Location());
    }
    const KeepFlags keep(next->face);
    builder.UpdateFace(next->face, Handle(Poly_Triangulation)());
    recipe_ = std::move(next);
}

std::size_t FlatMesh::triangle_bytes() const {
    return recipe_->triangles ? recipe_->triangles->size() * sizeof(Poly_Triangle) : 0;
}

void FlatMesh::drop_triangles() {
    auto next = std::make_shared<Recipe>(*recipe_);
    next->triangles.reset();
    recipe_ = std::move(next);
}

void FlatMesh::put_back(const std::vector<FlatMesh*>& meshes) {
    std::vector<PlanarFace> made(meshes.size());
    std::vector<char> ready(meshes.size(), 0);
    EdgeNodeCache fresh;
    for (std::size_t i = 0; i < meshes.size(); ++i) {
        const Recipe& recipe = *meshes[i]->recipe_;
        TopLoc_Location loc;
        if (!BRep_Tool::Triangulation(recipe.face, loc).IsNull()) continue;  // meshed again since
        std::size_t next = 0;
        const auto nodes_of = [&](const TopoDS_Edge&, EdgeNodes& out) {
            if (next == recipe.edges->size()) return Attached::Unusable;
            const Recipe::Edge& from = (*recipe.edges)[next++];
            if (from.copy) {
                out = *from.copy;
                return Attached::Found;
            }
            for (int k = 1; k <= from.polygon->NbNodes(); ++k) {
                out.pts.push_back(from.mesh->Node(from.polygon->Node(k)));
                out.prm.push_back(from.polygon->Parameters()->Value(k));
            }
            return Attached::Found;
        };
        try {
            ready[i] = gather_planar_face(recipe.face, nodes_of, fresh, recipe.params, made[i]);
        } catch (const Standard_Failure&) {
        }
    }
    OSD_Parallel::For(0, static_cast<int>(meshes.size()), [&](int i) {
        const std::size_t at = static_cast<std::size_t>(i);
        if (!ready[at]) return;
        const Recipe& recipe = *meshes[at]->recipe_;
        PlanarFace& face = made[at];
        try {
            if (!recipe.triangles) {
                ready[at] = triangulate_planar_face(face, recipe.params, false);
                return;
            }
            face.tri = new Poly_Triangulation(static_cast<int>(face.nodes.size()),
                                              static_cast<int>(recipe.triangles->size()),
                                              Standard_True);
            for (std::size_t t = 0; t < recipe.triangles->size(); ++t)
                face.tri->SetTriangle(static_cast<int>(t) + 1, (*recipe.triangles)[t]);
            fill_planar_nodes(face, planar_uv(face), recipe.params);
        } catch (...) {
            ready[at] = 0;
        }
    }, meshes.size() < 2 || chudware::pool::in_forked_child() ||
       chudware::pool::shared().max_workers() <= 1);
    for (std::size_t i = 0; i < meshes.size(); ++i) {
        if (!ready[i]) continue;  // the next display of the body meshes it
        std::vector<std::unique_ptr<KeepFlags>> keep;
        keep.push_back(std::make_unique<KeepFlags>(made[i].face));
        for (const PlanarFace::LoopEdge& le : made[i].edges)
            keep.push_back(std::make_unique<KeepFlags>(le.edge));
        auto next = std::make_shared<Recipe>(*meshes[i]->recipe_);
        attach_planar_face(made[i], next->params.Deflection);
        made[i].tri->SetMeshPurpose(made[i].tri->MeshPurpose() | kFlatDisplayMesh);
        next->mesh = made[i].tri;
        next->triangles.reset();
        meshes[i]->recipe_ = std::move(next);
    }
}

void mesh_with_flat_faces_apart(const TopoDS_Shape& shape, const IMeshTools_Parameters& params,
                                const Mesher& mesher) {
    mesh_changed_faces(shape, params, mesher, true);
}

// Size-relative default linear deflection. A fixed
// absolute 0.05 mm meshed multi-metre imports at millions of triangles; scale the
// chord tolerance with the part instead:
//   lin = clamp(bbox_diag * kAutoRel, kAutoFloor, kAutoCeil)
//     kAutoRel   = 6e-4  — a ~50 mm part (diag ~86.6 mm) yields ~0.052 mm, i.e.
//                          essentially the historical 0.05 mm default, so small
//                          and medium parts keep their prior visual quality
//     kAutoFloor = 0.02 mm — bounds the density gain on tiny parts
//     kAutoCeil  = 1.0 mm  — caps facet chord error on huge parts (a 2 m part
//                            meshes at 1.0 mm, ~20x fewer curved-face tris)
// Falls back to the historical 0.05 mm when the bbox is void/degenerate.
double auto_linear_deflection(const TopoDS_Shape& shape) {
    return bbox_relative_deflection(shape, 6e-4, 0.02, 1.0, 0.05);
}

// ---- display quality tiers (see tessellate.h) ---------------------------------
DisplayDeflections display_deflections(DisplayQuality q, const TopoDS_Shape& shape) {
    switch (q) {
        case DisplayQuality::Draft:
            return {bbox_relative_deflection(shape, 6.0e-4, 0.02, 1.0, 0.05), 0.35};
        case DisplayQuality::Standard:
            return {bbox_relative_deflection(shape, 3.0e-4, 0.01, 0.5, 0.025), 0.20};
        case DisplayQuality::Fine:
        default:
            return {bbox_relative_deflection(shape, 1.5e-4, 0.005, 0.25, 0.0125), 0.10};
    }
}

const char* display_quality_name(DisplayQuality q) {
    switch (q) {
        case DisplayQuality::Draft: return "draft";
        case DisplayQuality::Standard: return "standard";
        case DisplayQuality::Fine:
        default: return "fine";
    }
}

bool display_quality_parse(const std::string& name, DisplayQuality& out) {
    if (name == "draft") { out = DisplayQuality::Draft; return true; }
    if (name == "standard") { out = DisplayQuality::Standard; return true; }
    if (name == "fine" || name == "high") { out = DisplayQuality::Fine; return true; }
    return false;
}

DisplayQuality default_display_quality() {
    // Read once: every document in this process (headless render, hostd, GUI) must
    // agree on the default, and the env cannot change under a running engine.
    static const DisplayQuality q = []() {
        DisplayQuality parsed = DisplayQuality::Fine;
        const char* v = std::getenv("CHUDWARE_DISPLAY_QUALITY");
        if (v && *v) {
            std::string s(v);
            for (char& c : s) c = static_cast<char>(std::tolower((unsigned char)c));
            display_quality_parse(s, parsed);  // invalid name -> Fine
        }
        return parsed;
    }();
    return q;
}

namespace {
// OCCT 7.9.3's Delabella path can commit a face's triangulation with nodes it never wrote
// (the Poly_Triangulation::ResizeNodes in BRepMesh_BaseMeshAlgo::collectTriangles; valgrind
// traces the uninitialised reads to it). The triangulation stays on the shape, and the next
// boolean sizes its bounding boxes from it (BOPDS_DS::Init): a 98-boss palm came out as one
// solid in three replays and two in the fourth, and reported volumes of -nan and 5.7e139.
// A node outside the face's geometric box, or not finite, marks such a face; its mesh is
// dropped and the face meshed again with Watson. Returns the number of faces re-meshed.
// Only faces whose triangulation this call replaced are checked: `before` maps each face
// to the triangulation it had when meshing started.
using FaceMeshes = NCollection_DataMap<TopoDS_Shape, const Poly_Triangulation*, TopTools_ShapeMapHasher>;

FaceMeshes face_meshes(const TopoDS_Shape& shape) {
    FaceMeshes out;
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next()) {
        TopLoc_Location loc;
        out.Bind(ex.Current(), BRep_Tool::Triangulation(TopoDS::Face(ex.Current()), loc).get());
    }
    return out;
}

int remesh_unwritten_nodes(const TopoDS_Shape& shape, IMeshTools_Parameters params,
                           const FaceMeshes& before) {
    if (params.MeshAlgo != IMeshTools_MeshAlgoType_Delabella) return 0;
    std::vector<TopoDS_Face> bad;
    TopTools_MapOfShape seen;
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next()) {
        if (!seen.Add(ex.Current())) continue;
        const TopoDS_Face face = TopoDS::Face(ex.Current());
        TopLoc_Location loc;
        const Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
        if (tri.IsNull() || tri->NbNodes() == 0) continue;
        const Poly_Triangulation* const* had = before.Seek(face);
        if (had && *had == tri.get()) continue;  // not re-meshed by this call
        Bnd_Box box;
        BRepBndLib::Add(face, box, /*useTriangulation=*/Standard_False);
        if (box.IsVoid()) continue;
        box.SetGap(0.0);
        box.Enlarge(std::max(params.Deflection, 1e-4) + BRep_Tool::Tolerance(face));
        const gp_Trsf to_world = loc.Transformation();
        for (int i = 1; i <= tri->NbNodes(); ++i) {
            const gp_Pnt p = tri->Node(i).Transformed(to_world);
            if (!std::isfinite(p.X()) || !std::isfinite(p.Y()) || !std::isfinite(p.Z()) ||
                box.IsOut(p)) {
                bad.push_back(face);
                break;
            }
        }
    }
    if (bad.empty()) return 0;
    BRep_Builder builder;
    TopoDS_Compound part;
    builder.MakeCompound(part);
    for (const TopoDS_Face& face : bad) {
        TopLoc_Location loc;
        const Handle(Poly_Triangulation) old = BRep_Tool::Triangulation(face, loc);
        for (TopExp_Explorer ex(face, TopAbs_EDGE); ex.More(); ex.Next())
            builder.UpdateEdge(TopoDS::Edge(ex.Current()), Handle(Poly_PolygonOnTriangulation)(),
                               old, loc);
        builder.UpdateFace(face, Handle(Poly_Triangulation)());
        builder.Add(part, face);
    }
    params.MeshAlgo = IMeshTools_MeshAlgoType_Watson;
    run_mesher(part, params);
    return static_cast<int>(bad.size());
}
}  // namespace

DisplayDeflections mesh_body(const TopoDS_Shape& shape, double lin_deflection, double ang_deflection) {
    // Use exactly the display mesher settings for both standalone parts and
    // assembly components. In particular, retain the smooth-render angular clamp.
    const double eff_ang = (ang_deflection > 0.0)
                               ? std::min(ang_deflection, kDisplayMaxAngularDeflection)
                               : kDisplayMaxAngularDeflection;
    const double eff_lin =
        (lin_deflection > 0.0) ? lin_deflection : auto_linear_deflection(shape);
    IMeshTools_Parameters params;
    params.Deflection = eff_lin;
    params.Angle = eff_ang;
    // Delabella instead of the default Watson insertion: the same triangles (counts agree
    // to 0.1%) with about half the peak memory. Curved faces of up to ~100k triangles mesh
    // 25-60% faster, where Watson's circumcircle grid (BRepMesh_CircleTool) dominates;
    // at 1M triangles the two take about the same time. Prismatic parts are unchanged.
    // Delabella's hull predicates are long double, and need it wider than double: where
    // long double is double (MSVC, so OCCT's Windows build) a near-degenerate face, such
    // as the collapsed ledge of a fillet, breaks its hull. There Watson meshes the body.
    // With the wider type that is rare, and Watson then meshes only that face.
    if constexpr (LDBL_MANT_DIG > DBL_MANT_DIG)
        params.MeshAlgo = IMeshTools_MeshAlgoType_Delabella;
    params.InParallel = !chudware::pool::in_forked_child() &&
                        chudware::pool::shared().max_workers() > 1;
    const double min_size = spline_mesh_min_size(shape, eff_lin, eff_ang);
    if (min_size > 0.0) {
        params.MinSize = min_size;
        params.AdjustMinSize = Standard_True;
    }
    const auto start = std::chrono::steady_clock::now();
    const FaceMeshes before = face_meshes(shape);
    mesh_changed_faces(shape, params, run_mesher, false);
    remesh_unwritten_nodes(shape, params, before);
    g_tess_mesh_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count();
    ++g_tess_bodies;
    return {eff_lin, eff_ang};
}

aicm::AicmBody tessellate_body(const TopoDS_Shape& shape, uint32_t body_id,
                               const std::string& name, const float color[3],
                               double lin_deflection, double ang_deflection,
                               float metallic, float roughness) {
    aicm::AicmBody body;
    body.body_id = body_id;
    body.name = name;
    body.color[0] = color[0];
    body.color[1] = color[1];
    body.color[2] = color[2];
    body.metallic = metallic;
    body.roughness = roughness;

    const auto deflections = mesh_body(shape, lin_deflection, ang_deflection);

    // Everything past meshing — the topology index maps + the triangle/edge/vertex
    // extraction — is the "extract" cost (distinct from BRepMesh above).
    const auto _extract_t0 = std::chrono::steady_clock::now();

    // Stable 1-based index maps.
    TopTools_IndexedMapOfShape face_map, edge_map, vert_map;
    TopExp::MapShapes(shape, TopAbs_FACE, face_map);
    TopExp::MapShapes(shape, TopAbs_EDGE, edge_map);
    TopExp::MapShapes(shape, TopAbs_VERTEX, vert_map);

    TopTools_IndexedDataMapOfShapeListOfShape anc_map;
    TopExp::MapShapesAndAncestors(shape, TopAbs_EDGE, TopAbs_FACE, anc_map);

    g_tess_faces += face_map.Extent();

    // The triangulations already know the final array lengths. Avoid growing
    // multi-megabyte buffers a few coordinates at a time and retaining spare
    // capacity in each cached mesh.
    size_t nodes = 0, triangles = 0;
    for (int fi = 1; fi <= face_map.Extent(); ++fi) {
        TopLoc_Location loc;
        const auto& tri = BRep_Tool::Triangulation(TopoDS::Face(face_map(fi)), loc);
        if (tri.IsNull()) continue;
        nodes += tri->NbNodes();
        triangles += tri->NbTriangles();
    }
    std::vector<float> pos, nrm;
    std::vector<uint32_t> idx;
    pos.reserve(3 * nodes);
    nrm.reserve(3 * nodes);
    idx.reserve(3 * triangles);
    body.faces.reserve(face_map.Extent());
    body.edges.reserve(edge_map.Extent());
    body.verts.reserve(vert_map.Extent());

    // ----- Per-face geometry: triangles grouped per face (contiguous ranges) -----
    for (int fi = 1; fi <= face_map.Extent(); ++fi) {
        TopoDS_Face face = TopoDS::Face(face_map.FindKey(fi));
        TopLoc_Location loc;
        Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);

        const uint32_t first_tri = static_cast<uint32_t>(idx.size() / 3);
        if (tri.IsNull()) {
            body.faces.push_back({static_cast<uint32_t>(fi), first_tri, 0, 0});
            continue;
        }

        // Authored per-vertex normals win. A face whose triangulation already carries
        // normals came from a reader that recovered them (the SolidWorks saved-display
        // lane, one planar face per triangle); ComputeNormals would overwrite them with the
        // face's single flat normal and render the part as discrete facets. BRepMesh above
        // is face-incremental, so an untouched face still has them here.
        if (!tri->HasNormals()) BRepLib_ToolTriangulatedShape::ComputeNormals(face, tri);
        const bool is_reversed = (face.Orientation() == TopAbs_REVERSED);
        const gp_Trsf trsf = loc.Transformation();
        const bool is_identity = loc.IsIdentity();

        const uint32_t base_vert = static_cast<uint32_t>(pos.size() / 3);
        for (int ni = 1; ni <= tri->NbNodes(); ++ni) {
            gp_Pnt nd = tri->Node(ni);
            if (!is_identity) nd.Transform(trsf);
            pos.push_back(static_cast<float>(nd.X()));
            pos.push_back(static_cast<float>(nd.Y()));
            pos.push_back(static_cast<float>(nd.Z()));

            gp_Dir nv = tri->Normal(ni);
            // Normals live in the triangulation's (i.e. the face location's) frame, exactly
            // like the nodes above — rotate them into the body frame for a located face.
            if (!is_identity) nv.Transform(trsf);
            const double s = is_reversed ? -1.0 : 1.0;
            nrm.push_back(static_cast<float>(s * nv.X()));
            nrm.push_back(static_cast<float>(s * nv.Y()));
            nrm.push_back(static_cast<float>(s * nv.Z()));
        }

        for (int ti = 1; ti <= tri->NbTriangles(); ++ti) {
            int n1, n2, n3;
            tri->Triangle(ti).Get(n1, n2, n3);
            // OCCT triangle node indices are 1-based; rebase to our global buffer.
            const uint32_t a = base_vert + static_cast<uint32_t>(n1 - 1);
            const uint32_t b = base_vert + static_cast<uint32_t>(n2 - 1);
            const uint32_t c = base_vert + static_cast<uint32_t>(n3 - 1);
            idx.push_back(a);
            idx.push_back(is_reversed ? c : b);
            idx.push_back(is_reversed ? b : c);
        }

        const uint32_t tri_count = static_cast<uint32_t>(idx.size() / 3) - first_tri;
        const uint8_t st = surf_code(BRepAdaptor_Surface(face).GetType());
        body.faces.push_back(
            {static_cast<uint32_t>(fi), first_tri, tri_count, st});
    }

    body.pos = std::move(pos);
    body.nrm = std::move(nrm);
    body.idx = std::move(idx);

    // ----- Edge polylines: PolygonOnTriangulation preferred, GCPnts fallback -----
    std::vector<float> pts;  // reuse storage for each edge's flat xyz triples
    for (int ei = 1; ei <= edge_map.Extent(); ++ei) {
        TopoDS_Edge edge = TopoDS::Edge(edge_map.FindKey(ei));
        const uint32_t first_pt = body.total_edge_pts();

        if (is_hidden_edge(edge, anc_map)) {
            body.edges.push_back({static_cast<uint32_t>(ei), first_pt, 0, 4});
            continue;
        }

        pts.clear();

        // Try PolygonOnTriangulation against an adjacent face's triangulation.
        if (anc_map.Contains(edge)) {
            const TopTools_ListOfShape& faces = anc_map.FindFromKey(edge);
            if (!faces.IsEmpty()) {
                TopoDS_Face adj_face = TopoDS::Face(faces.First());
                TopLoc_Location loc_e;
                Handle(Poly_Triangulation) adj_tri =
                    BRep_Tool::Triangulation(adj_face, loc_e);
                if (!adj_tri.IsNull()) {
                    const Handle(Poly_PolygonOnTriangulation)& poly =
                        BRep_Tool::PolygonOnTriangulation(edge, adj_tri, loc_e);
                    if (!poly.IsNull()) {
                        const gp_Trsf trsf_e = loc_e.Transformation();
                        const bool is_id_e = loc_e.IsIdentity();
                        for (int ni = 1; ni <= poly->NbNodes(); ++ni) {
                            const int node_idx = poly->Node(ni);
                            gp_Pnt nd = adj_tri->Node(node_idx);
                            if (!is_id_e) nd.Transform(trsf_e);
                            pts.push_back(static_cast<float>(nd.X()));
                            pts.push_back(static_cast<float>(nd.Y()));
                            pts.push_back(static_cast<float>(nd.Z()));
                        }
                    }
                }
            }
        }

        // Fallback: tangential-deflection discretization of the 3D curve.
        if (pts.empty()) {
            try {
                BRepAdaptor_Curve crv(edge);
                GCPnts_TangentialDeflection disc(crv, deflections.lin, deflections.ang);
                for (int ni = 1; ni <= disc.NbPoints(); ++ni) {
                    gp_Pnt p = disc.Value(ni);
                    pts.push_back(static_cast<float>(p.X()));
                    pts.push_back(static_cast<float>(p.Y()));
                    pts.push_back(static_cast<float>(p.Z()));
                }
            } catch (const Standard_Failure&) {
                // leave pts empty -> zero-point edge record below
            }
        }

        if (!pts.empty()) {
            const uint8_t ct = curve_code(BRepAdaptor_Curve(edge).GetType());
            const uint32_t pt_count = static_cast<uint32_t>(pts.size() / 3);
            body.edges.push_back({static_cast<uint32_t>(ei), first_pt, pt_count, ct});
            body.edge_pts.insert_end(pts.begin(), pts.end());
        } else {
            body.edges.push_back({static_cast<uint32_t>(ei), first_pt, 0, 4});
        }
    }

    // ----- B-rep vertices -----
    for (int vi = 1; vi <= vert_map.Extent(); ++vi) {
        TopoDS_Vertex v = TopoDS::Vertex(vert_map.FindKey(vi));
        gp_Pnt p = BRep_Tool::Pnt(v);
        aicm::VertRec vr;
        vr.vertex_id = static_cast<uint32_t>(vi);
        vr.xyz[0] = static_cast<float>(p.X());
        vr.xyz[1] = static_cast<float>(p.Y());
        vr.xyz[2] = static_cast<float>(p.Z());
        body.verts.push_back(vr);
    }

    g_tess_extract_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - _extract_t0).count();
    return body;
}

void transform_body_rigid(aicm::AicmBody& body, const gp_Trsf& t) {
    // 3x4 row-major from gp_Trsf (Value is 1-based: rows 1..3, cols 1..4).
    double m[3][4];
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 4; ++c) m[r][c] = t.Value(r + 1, c + 1);
    // Detach a shared component mesh once per buffer. Indexing the mutable
    // CowVec directly would recheck the owner count for every coordinate.
    auto xform_points = [&](aicm::CowVec<float>& points) {
        const std::size_t n = points.size();
        if (n < 3) return;
        const auto a = points.begin();
        for (std::size_t i = 0; i + 2 < n; i += 3) {
            const double x = a[i], y = a[i + 1], z = a[i + 2];
            a[i]     = static_cast<float>(m[0][0] * x + m[0][1] * y + m[0][2] * z + m[0][3]);
            a[i + 1] = static_cast<float>(m[1][0] * x + m[1][1] * y + m[1][2] * z + m[1][3]);
            a[i + 2] = static_cast<float>(m[2][0] * x + m[2][1] * y + m[2][2] * z + m[2][3]);
        }
    };
    xform_points(body.pos);
    xform_points(body.edge_pts);
    // Normals: rotation only (rigid => inverse-transpose == rotation).
    if (body.nrm.size() >= 3) {
        const auto a = body.nrm.begin();
        const std::size_t n = body.nrm.size();
        for (std::size_t i = 0; i + 2 < n; i += 3) {
            const double x = a[i], y = a[i + 1], z = a[i + 2];
            a[i]     = static_cast<float>(m[0][0] * x + m[0][1] * y + m[0][2] * z);
            a[i + 1] = static_cast<float>(m[1][0] * x + m[1][1] * y + m[1][2] * z);
            a[i + 2] = static_cast<float>(m[2][0] * x + m[2][1] * y + m[2][2] * z);
        }
    }
    for (aicm::VertRec& vr : body.verts) {
        const double x = vr.xyz[0], y = vr.xyz[1], z = vr.xyz[2];
        vr.xyz[0] = static_cast<float>(m[0][0] * x + m[0][1] * y + m[0][2] * z + m[0][3]);
        vr.xyz[1] = static_cast<float>(m[1][0] * x + m[1][1] * y + m[1][2] * z + m[1][3]);
        vr.xyz[2] = static_cast<float>(m[2][0] * x + m[2][1] * y + m[2][2] * z + m[2][3]);
    }
}

}  // namespace geom

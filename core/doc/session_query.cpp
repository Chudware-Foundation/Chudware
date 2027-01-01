// Geometry queries. See session.h for the public interface.

#include "doc/session.h"
#include "doc/session_internal.h"
#include "doc/session_analysis_internal.h"

#include "doc/recon.h"
#include "geom/aicm.h"
#include "geom/airfoil.h"
#include "geom/dress.h"
#include "geom/edge_analysis.h"
#include "geom/face_normal.h"
#include "geom/tessellate.h"
#include "geom/fit.h"
#include "geom/joint_finder.h"
#include "geom/optimal_box.h"
#include "geom/wall_thickness.h"
#include "materials/materials.h"
#include "util/aicm_handoff.h"
#include "util/resource_governor.h"
#include "util/thread_pool.h"

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRepExtrema_DistShapeShape.hxx>
#include <BRepGProp.hxx>
#include <BRepLProp_SLProps.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRepTools.hxx>
#include <BRepTopAdaptor_FClass2d.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <Eigen/Eigenvalues>
#include <GCPnts_AbscissaPoint.hxx>
#include <GProp_GProps.hxx>
#include <GeomAPI_ProjectPointOnCurve.hxx>
#include <GeomAbs_CurveType.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <Geom2dAdaptor_Curve.hxx>
#include <Geom2d_Curve.hxx>
#include <Geom_Surface.hxx>
#include <IMeshData_Status.hxx>
#include <Poly_Triangulation.hxx>
#include <ShapeAnalysis_Surface.hxx>
#include <Standard_Failure.hxx>
#include <TopAbs.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListIteratorOfListOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Iterator.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Vertex.hxx>
#include <TopoDS_Wire.hxx>
#include <gp_Ax3.hxx>
#include <gp_Cylinder.hxx>
#include <gp_Dir.hxx>
#include <gp_Lin.hxx>
#include <gp_Mat.hxx>
#include <gp_Pln.hxx>
#include <gp_Pnt.hxx>
#include <gp_Pnt2d.hxx>
#include <gp_Sphere.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace chudware::doc {

using nlohmann::json;
using namespace session_detail;

namespace session_detail {

// Call only after refreshing geometry under DocLock. A source refresh or a
// rebuild can replace a solve without changing the document's revision.
Measurements& measurements_for_solve(Session& s) {
    if (!s.measurements_current()) {
        s.measurements = std::make_unique<Measurements>();
        if (s.is_assembly()) s.measurements->assembly = s.asm_result;
        else s.measurements->part = s.compiled;
    }
    return *s.measurements;
}

// Never infer a dimension from display triangles. Filling a single close-up must not
// measure every other body, and a later roster only needs the remaining shapes.
const std::vector<Bnd_Box>& body_bounds_for_solve(
    Session& s, const std::vector<TopoDS_Shape>& shapes, int body_id) {
    auto& boxes = s.is_assembly() ? measurements_for_solve(s).assembly_body_bounds
                                  : s.compiled->exact_body_bounds;
    fill_exact_bounds(shapes, boxes, body_id);
    return boxes;
}

}  // namespace session_detail

// component_pick_owners of a body of the current solve, looked up once per element of a part.
static std::vector<std::string> owners_for_solve(Session& s, std::size_t body,
                                                 const std::string& kind,
                                                 const std::vector<int>& topo_ids) {
    const AsmBodyOut& placed = s.asm_result->bodies[body];
    auto& known = measurements_for_solve(s).component_owners[{
        placed.shape_local.TShape().get(),
        placed.mesh_key.empty() ? std::to_string(body) : placed.mesh_key, kind}];
    std::vector<int> missing;
    for (int id : topo_ids)
        if (!known.count(id)) missing.push_back(id);
    if (!missing.empty()) {
        const auto found = component_pick_owners(s.doc, component_source_base(s),
                                                 placed, kind, missing);
        for (std::size_t i = 0; i < missing.size(); ++i) known.emplace(missing[i], found[i]);
    }
    std::vector<std::string> out;
    out.reserve(topo_ids.size());
    for (int id : topo_ids) out.push_back(known.at(id));
    return out;
}

static int face_count(const TopoDS_Shape& shape) {
    int n = 0;
    if (!shape.IsNull())
        for (TopExp_Explorer exp(shape, TopAbs_FACE); exp.More(); exp.Next()) ++n;
    return n;
}

// The selector as doc_query and doc_face_points read it: in the placed frame, with a
// hint_index that counts across every body. Two touching bodies share a face centroid and
// area, and only that index tells their faces apart.
static json document_face_selector(json selector, const std::vector<TopoDS_Shape>& before) {
    int offset = 0;
    for (const TopoDS_Shape& body : before) offset += face_count(body);
    selector["hint_index"] = selector.at("hint_index").get<int>() + offset;
    return selector;
}

// Resolve against the exact AICM body identity and UNIQUE topology enumeration.
// Assembly selectors stay local for mate/PM consumers; Measure world-places only
// after binding the selector to this same body.
json resolve_pick_assembly(Session& s, int body_id, const std::string& kind, int topo_id) {
    ensure_assembly_current(s);
    const AssemblyResult* ares = s.asm_result.get();
    const auto body = ares ? std::find_if(ares->bodies.begin(), ares->bodies.end(),
        [body_id](const AsmBodyOut& b) { return b.body_id == body_id; })
        : std::vector<AsmBodyOut>::const_iterator{};
    if (!ares || body_id < 1 || body == ares->bodies.end())
        throw OpError("invalid_op",
                      "body_id " + std::to_string(body_id) + " out of range for assembly",
                      {{"reason", "bad body_id"}});
    const AsmBodyOut& abody = *body;
    const TopoDS_Shape& shape_local = abody.shape_local;

    if (kind == "body") {
        return json{{"selector", {{"kind", "body"}, {"owner_feature", ""}}},
                    {"component", abody.component_id}};
    }

    if (kind != "face" && kind != "edge" && kind != "vertex")
        throw OpError("invalid_op", "kind '" + kind + "' must be face|edge|vertex|body",
                      {{"reason", "bad kind"}});
    json selector = make_pick_selector(shape_local, kind, topo_id, std::nullopt,
                                       &measurements_for_solve(s).picks);
    if (!selector.is_object())
        throw OpError("invalid_op", "topo_id " + std::to_string(topo_id) +
                      " is not a live " + kind + " on body " + std::to_string(body_id),
                      {{"reason", "bad topo_id"}, {"body_id", body_id}, {"topo_id", topo_id}});
    json reply{{"selector", std::move(selector)}, {"component", abody.component_id}};
    if (kind == "face") {
        json placed = make_pick_selector(placed_world_shape(abody, std::nullopt), kind, topo_id,
                                         std::nullopt, nullptr);
        if (placed.is_object()) {
            std::vector<TopoDS_Shape> before;
            for (auto it = ares->bodies.begin(); it != body; ++it) before.push_back(it->shape_local);
            reply["document_selector"] = document_face_selector(std::move(placed), before);
        }
    }
    // The feature inside the component's own part that owns the picked face/edge, so the
    // host can highlight it in the component's nested feature list. The selector stays
    // component-local and owner-free (mate/PM consumers resolve it as before).
    const auto index = static_cast<std::size_t>(body - ares->bodies.begin());
    const std::string owner = owners_for_solve(s, index, kind, {topo_id}).front();
    if (!owner.empty()) reply["owner_feature"] = owner;
    return reply;
}

json doc_resolve_pick(const std::string& doc_id, int body_id, const std::string& kind,
                      int topo_id, long revision) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (revision >= 0 && revision != s.revision)
        throw OpError("stale_revision",
                      "revision " + std::to_string(revision) + " != current " +
                          std::to_string(s.revision),
                      {{"current_revision", s.revision}});
    if (s.is_assembly())
        return resolve_pick_assembly(s, body_id, kind, topo_id);
    const auto& displayed = displayed_compiled(s);
    PickCache* picks = &displayed == s.compiled.get() ? &measurements_for_solve(s).picks : nullptr;
    json sel = resolve_pick(displayed, body_id, kind, topo_id, picks);
    if (!sel.is_object())
        throw OpError("invalid_op", "No live " + kind + " " + std::to_string(topo_id) +
                      " on body " + std::to_string(body_id) + "; select the geometry again.",
                      {{"reason", "invalid pick"}, {"body_id", body_id}, {"topo_id", topo_id}});
    json reply{{"selector", sel}};
    if (kind == "face" && body_id > 1)
        reply["document_selector"] = document_face_selector(
            std::move(sel), {displayed.shapes.begin(), displayed.shapes.begin() + (body_id - 1)});
    return reply;
}

// SolidWorks "fillet a whole face": the host expands a face pick into the face's edge ids, then
// resolves each to an edge selector. Returns {"edges": [topo_id, ...]} in the host's edge id space.
json doc_face_edges(const std::string& doc_id, int body_id, int face_topo_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (s.is_assembly()) return json{{"edges", json::array()}};  // not supported for assemblies
    std::vector<int> e = face_edges(displayed_compiled(s), body_id, face_topo_id);
    return json{{"edges", e}};
}

// The edges a fillet/chamfer selects, resolved where the feature resolved them: on the body it
// received. The displayed result no longer has those edges (the feature rounded them away), so
// a host cannot find them by picking; this lets it draw and edit them one by one.
json doc_feature_edges(const std::string& doc_id, const std::string& feature_id, long revision) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (revision >= 0 && revision != s.revision)
        throw OpError("stale_revision",
                      "revision " + std::to_string(revision) + " != current " +
                          std::to_string(s.revision),
                      {{"current_revision", s.revision}});
    if (s.is_assembly())
        throw OpError("invalid_op", "doc_feature_edges: document is not a part",
                      {{"reason", "not a part"}});
    const json* feature = nullptr;
    if (s.doc.contains("features") && s.doc["features"].is_array())
        for (const json& f : s.doc["features"])
            if (f.is_object() && f.value("id", std::string()) == feature_id) { feature = &f; break; }
    if (!feature)
        throw OpError("invalid_op", "doc_feature_edges: no feature '" + feature_id + "'",
                      {{"reason", "unknown feature"}, {"feature", feature_id}});
    const std::string type = feature->value("type", std::string());
    if (type != "fillet" && type != "chamfer")
        throw OpError("invalid_op",
                      "doc_feature_edges: '" + feature_id + "' is a " + type +
                          ", not a fillet or chamfer",
                      {{"reason", "not a blend"}, {"feature", feature_id}});
    json edges_ref;
    if (feature->contains("refs") && (*feature)["refs"].is_object() &&
        (*feature)["refs"].contains("edges"))
        edges_ref = (*feature)["refs"]["edges"];
    json rows = json::array();
    std::string body_id;
    if (!edges_ref.is_null()) {
        const FeatureInput input = compile_feature_input(
            s.doc, env_from_doc(s.doc), s.compile_cache.get(), s.display_quality, feature_id);
        if (input.body.IsNull())
            throw OpError("invalid_op", "doc_feature_edges: " + input.error,
                          {{"reason", "no input body"}, {"feature", feature_id}});
        body_id = input.body_id;
        TopTools_IndexedMapOfShape edge_map;
        TopExp::MapShapes(input.body, TopAbs_EDGE, edge_map);  // the host's edge id order
        TopTools_IndexedDataMapOfShapeListOfShape edge_faces;
        TopExp::MapShapesAndAncestors(input.body, TopAbs_EDGE, TopAbs_FACE, edge_faces);
        const std::vector<chudware::doc::EdgeRefElement> elements =
            chudware::doc::resolve_edge_ref_elements(input.body, edges_ref);
        for (std::size_t i = 0; i < elements.size(); ++i) {
            json edges = json::array();
            for (const TopoDS_Edge& edge : elements[i].edges) {
                const int topo = edge_map.FindIndex(edge);
                const chudware::doc::EdgePolyline line = chudware::doc::sample_edge_polyline(edge);
                // edge_map already has the exact unique order used for picking.
                json selector = topo > 0
                    ? make_selector(edge_info(TopoDS::Edge(edge_map(topo)), topo - 1))
                    : json(nullptr);
                if (!selector.is_object() || line.points.size() < 2) continue;
                json row = {{"selector", std::move(selector)}, {"points", line.points},
                            {"closed", line.closed}};
                // Where a size handle sits on this edge and which way it pulls (the face the
                // blend makes moves along `grow` as the size increases).
                if (const auto frame = chudware::geom::edge_blend_frame(edge, edge_faces)) {
                    row["mid"] = frame->mid;
                    if (frame->grow) row["grow"] = *frame->grow;
                }
                edges.push_back(std::move(row));
            }
            rows.push_back({{"index", i}, {"edges", std::move(edges)},
                            {"error", elements[i].error.empty() ? json(nullptr)
                                                                 : json(elements[i].error)}});
        }
    }
    return json{{"feature", feature_id}, {"revision", s.revision}, {"body", body_id},
                {"refs", std::move(rows)}};
}

// ----------------------------------------------------------------- C19 sim bridge
// Port of engine/sim/bridge.py (the doc-side sim-input producers). doc_export_step
// writes the session's surviving solid bodies to a STEP (or STL) file for the FEA
// mesher / CFD voxeliser; doc_face_points resolves a face selector against the LAST
// body and samples that face's triangulation nodes in WORLD space. Both rebuild the
// document on demand (compile_document is the C++ equivalent of session.last_result /
// _ensure_built — a fresh compile yields the same surviving bodies).

namespace session_detail {

// bbox diagonal of `shape`, floored at 1e-3, matching engine/sim/bridge.py::_bbox_diag.
// AddOptimal without triangulation computes precise bounds without cleaning shared
// TShapes (compile checkpoints and display meshes retain these same shapes).
double sim_bbox_diag(const TopoDS_Shape& shape) {
    try {
        const Bnd_Box box = ::geom::optimal_box(shape, true);
        if (box.IsVoid()) return 100.0;
        double xmin, ymin, zmin, xmax, ymax, zmax;
        box.Get(xmin, ymin, zmin, xmax, ymax, zmax);
        double dx = xmax - xmin, dy = ymax - ymin, dz = zmax - zmin;
        double d = std::sqrt(dx * dx + dy * dy + dz * dz);
        return std::max(d, 1e-3);
    } catch (const Standard_Failure&) {
        return 100.0;
    }
}

// Same quantity as sim_bbox_diag from BRepBndLib::Add on the analytic geometry (no mesh).
// AddOptimal runs a particle-swarm search on every swept/revolved/B-spline face, which cost
// ~22 s once per revision on a 44-sweep harness; this diagonal only scales face-resolve
// tolerances, so the slightly looser (never smaller) box is fine.
static double sim_coarse_bbox_diag(const TopoDS_Shape& shape) {
    try {
        Bnd_Box box;
        BRepBndLib::Add(shape, box, Standard_False);
        if (box.IsVoid()) return 100.0;
        double xmin, ymin, zmin, xmax, ymax, zmax;
        box.Get(xmin, ymin, zmin, xmax, ymax, zmax);
        const double dx = xmax - xmin, dy = ymax - ymin, dz = zmax - zmin;
        return std::max(std::sqrt(dx * dx + dy * dy + dz * dz), 1e-3);
    } catch (const Standard_Failure&) {
        return 100.0;
    }
}

// The outline of a cylinder, cone, ball or torus face, unrolled, for the solver to tell which
// part of `surface` the face covers (curved_trim in sim/fea_run.cpp has the coordinates).
// Null when an edge carries no curve on the face.
static json curved_outline(const TopoDS_Face& face, const BRepAdaptor_Surface& on, const json& surface,
                           double u0, double v0) {
    const GeomAbs_SurfaceType type = on.GetType();
    const gp_Ax3 frame = type == GeomAbs_Cylinder ? on.Cylinder().Position()
                         : type == GeomAbs_Cone   ? on.Cone().Position()
                         : type == GeomAbs_Sphere ? on.Sphere().Position()
                                                  : on.Torus().Position();
    const bool straight = type == GeomAbs_Cylinder || type == GeomAbs_Cone;
    const auto vec = [](const gp_Dir& d) { return json{d.X(), d.Y(), d.Z()}; };
    gp_Dir axis = frame.Direction();
    gp_Pnt origin;
    if (straight) {  // heights count along the axis that the descriptor gives
        axis = gp_Dir(surface["axis"][0], surface["axis"][1], surface["axis"][2]);
        origin = gp_Pnt(surface["origin"][0], surface["origin"][1], surface["origin"][2]);
    }
    const auto place = [&](double v) {
        return straight ? gp_Vec(origin, on.Value(u0, v)).Dot(axis) : v;
    };
    json edges = json::array();
    double least = straight ? 0.0 : v0;
    for (TopExp_Explorer ex(face, TopAbs_EDGE); ex.More(); ex.Next()) {
        const TopoDS_Edge& edge = TopoDS::Edge(ex.Current());
        if (edge.Orientation() == TopAbs_INTERNAL || edge.Orientation() == TopAbs_EXTERNAL) continue;
        double first, last;
        const Handle(Geom2d_Curve) curve = BRep_Tool::CurveOnSurface(edge, face, first, last);
        if (curve.IsNull()) return nullptr;
        // Even steps, until the curve leaves no chord by more than a micrometre or so.
        std::vector<gp_Pnt2d> line;
        for (int steps = Geom2dAdaptor_Curve(curve).GetType() == GeomAbs_Line ? 1 : 16;; steps *= 2) {
            line.clear();
            double off = 0.0;
            for (int i = 0; i <= steps; ++i) {
                line.push_back(curve->Value(first + (last - first) * i / steps));
                if (i == 0 || steps == 1) continue;
                const gp_Pnt2d mid = curve->Value(first + (last - first) * (i - 0.5) / steps);
                const gp_Pnt2d chord((line[i].XY() + line[i - 1].XY()) * 0.5);
                off = std::max(off, on.Value(mid.X(), mid.Y()).Distance(on.Value(chord.X(), chord.Y())));
            }
            if (off <= 0.002 || steps >= 1024) break;
        }
        json points = json::array();
        for (const gp_Pnt2d& p : line) points.push_back({p.X(), place(p.Y())});
        edges.push_back(std::move(points));
    }
    return {{"x", vec(frame.XDirection())}, {"y", vec(frame.YDirection())}, {"z", vec(axis)},
            {"from", {u0, least}}, {"edges", std::move(edges)}};
}

// The shape constructor runs Perform(). Only retry an incomplete mesh.
void mesh_for_analysis(const TopoDS_Shape& shape, double deflection) {
    BRepMesh_IncrementalMesh mesher(shape, deflection, Standard_False, 0.5, Standard_True);
    if (!mesher.IsDone() || (mesher.GetStatusFlags() & IMeshData_Failure)) mesher.Perform();
}

void mesh_new_faces_for_analysis(const TopoDS_Shape& shape, double deflection) {
    IMeshTools_Parameters params;
    params.Deflection = deflection;
    params.Angle = 0.5;
    params.InParallel = Standard_True;
    ::geom::mesh_with_flat_faces_apart(
        shape, params, [](const TopoDS_Shape& part, const IMeshTools_Parameters& asked) {
            BRepMesh_IncrementalMesh mesher;
            mesher.SetShape(part);
            mesher.ChangeParameters() = asked;
            mesher.Perform();
            if (!mesher.IsDone() || (mesher.GetStatusFlags() & IMeshData_Failure)) mesher.Perform();
        });
}

// Sample a face's triangulation nodes in WORLD space — port of bridge.py::
// _sample_face_nodes. BRepMesh_IncrementalMesh(shape, 0.5, false, 0.5, true) ensures a
// triangulation; BRep_Tool::Triangulation yields the Poly_Triangulation; nodes are
// transformed by the location when it is not the identity. Returns an empty vector when
// there is no triangulation.
static std::vector<std::array<double, 3>> sample_face_nodes(const TopoDS_Face& face) {
    mesh_for_analysis(face, 0.5);

    TopLoc_Location loc;
    Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
    std::vector<std::array<double, 3>> out;
    if (tri.IsNull()) return out;

    const gp_Trsf trsf = loc.Transformation();
    const bool is_identity = loc.IsIdentity();
    out.reserve(static_cast<std::size_t>(tri->NbNodes()));
    for (int ni = 1; ni <= tri->NbNodes(); ++ni) {
        gp_Pnt nd = tri->Node(ni);
        if (!is_identity) nd.Transform(trsf);
        out.push_back({nd.X(), nd.Y(), nd.Z()});
    }
    return out;
}

// engine/doc/evaluate.py::_is_surface_shape — true when `shape` has no enclosed volume:
// an open SHELL / lone FACE / WIRE, or a SOLID/COMPSOLID whose VolumeProperties mass is
// ≈0 while its SurfaceProperties area is positive (a degenerate sheet). A COMPOUND that
// wraps any SOLID is NOT a surface. Defaults to the solid path (false) on OCCT errors.
// out_vp (optional): receives the VolumeProperties of a SOLID/COMPSOLID so a caller (eval_mass)
// can REUSE it instead of recomputing the same volume integral. *out_vp_computed reports whether
// it was filled (only the SOLID/COMPSOLID branch computes it).
static bool eval_is_surface_shape(const TopoDS_Shape& shape, GProp_GProps* out_vp = nullptr,
                           bool* out_vp_computed = nullptr) {
    if (out_vp_computed) *out_vp_computed = false;
    try {
        const TopAbs_ShapeEnum st = shape.ShapeType();
        if (st == TopAbs_SOLID || st == TopAbs_COMPSOLID) {
            GProp_GProps vp;
            BRepGProp::VolumeProperties(shape, vp);
            if (out_vp) { *out_vp = vp; if (out_vp_computed) *out_vp_computed = true; }
            // PERF: a degenerate sheet is only possible when the ENCLOSED VOLUME is ~0. A normal
            // solid (the overwhelming common case, hit per-body on every rebuild) has real volume,
            // so short-circuit BEFORE the expensive SurfaceProperties Gauss area integration over
            // every face — its result is discarded once vp.Mass() is non-zero anyway.
            if (std::fabs(vp.Mass()) >= 1e-9) return false;
            GProp_GProps sp;
            BRepGProp::SurfaceProperties(shape, sp);
            return sp.Mass() > 1e-9;
        }
        if (st == TopAbs_COMPOUND) {
            TopTools_IndexedMapOfShape solids;
            TopExp::MapShapes(shape, TopAbs_SOLID, solids);
            if (solids.Extent() > 0) return false;
        }
        return true;  // FACE / SHELL / WIRE / solid-free compound -> surface report
    } catch (const Standard_Failure&) {
        return false;
    }
}

// engine/doc/evaluate.py::_surface_props — area report for a surface body (zero
// volume/mass/inertia; "mass" of a unit-density surface == its area in mm²).
static json eval_surface_props(const TopoDS_Shape& shape, double density_g_cm3) {
    GProp_GProps sp;
    BRepGProp::SurfaceProperties(shape, sp);
    gp_Pnt com = sp.CentreOfMass();
    return json{
        {"is_surface", true},
        {"area_mm2", sp.Mass()},
        {"volume_mm3", 0.0},
        {"mass_g", 0.0},
        {"com", {com.X(), com.Y(), com.Z()}},
        {"inertia", {0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}},
        {"material", {{"density_g_cm3", density_g_cm3}}},
    };
}

}  // namespace session_detail

// A document can compile to ZERO surviving bodies for two very different reasons: the
// feature tree is genuinely empty, OR a feature FAILED to rebuild (e.g. an `import` whose
// source file is gone and that carries no embedded geometry, a degenerate sweep/loft, a
// boolean that consumed its only body). The latter used to surface as the generic
// "document has no bodies …" — indistinguishable from an empty doc, and easy to misread as
// a phantom "eval lost the body right after open" bug. Build a message that NAMES the
// culprit feature(s) + their rebuild error so the failure is self-explaining. Returns ""
// when nothing failed (genuinely empty document).
static std::string rebuild_failure_detail(const CompileResult& r) {
    std::string out;
    int n = 0;
    for (const FeatureStatus& st : r.statuses) {
        if (st.ok) continue;
        out += n++ ? "; " : "";
        out += "feature '" + st.id + "'";
        if (!st.type.empty()) out += " (" + st.type + ")";
        out += " failed to rebuild";
        if (!st.error.empty()) out += ": " + st.error;
    }
    return out;
}

// Throw the right "no bodies to <action>" OpError for an empty compile: a rebuild-failure-
// aware message (naming the broken feature) when a feature errored, else the plain message.
// Centralises the pattern shared by eval_mass / doc_query / doc_bbox / face_points / …
[[noreturn]] void session_detail::throw_no_bodies(const std::string& doc_id, const CompileResult& r,
                                         const char* action) {
    const std::string detail = rebuild_failure_detail(r);
    const std::string base = std::string("document has no bodies to ") + action;
    if (!detail.empty())
        throw OpError("invalid_op", base + " — " + detail,
                      {{"doc_id", doc_id}, {"reason", "feature rebuild failed"}});
    throw OpError("invalid_op", base, {{"doc_id", doc_id}});
}

// (asm-fea) The whole document as ONE resolvable shape: every surviving body — assembly
// components world-placed via gather_export_shapes — wrapped in a compound (a single body
// passes through unwrapped, so part docs are bit-identical to the old path). doc_query and
// doc_face_points used to resolve against bodies[-1] ONLY (bridge.py's single-body-era
// policy), so on a multi-body/assembly doc a fixture or load query could never address any
// face of the other bodies — "side":"bottom" on a 40-body vehicle landed on whichever
// sliver compiled last instead of the wheels. Null shape = no bodies (caller throws).
static TopoDS_Shape whole_doc_shape(Session& s) {
    std::vector<TopoDS_Shape> bodies = gather_export_shapes(s);
    if (bodies.empty()) return TopoDS_Shape();
    if (bodies.size() == 1) return bodies.front();
    TopoDS_Compound comp;
    BRep_Builder bld;
    bld.MakeCompound(comp);
    for (const TopoDS_Shape& b : bodies)
        if (!b.IsNull()) bld.Add(comp, b);
    return comp;
}

// Where each body's faces and edges begin when the bodies' own numberings are laid end to end.
struct TopologyStarts {
    std::vector<int> faces{0}, edges{0};

    explicit TopologyStarts(const std::vector<std::pair<int, int>>& sizes) {
        for (const auto& [n_faces, n_edges] : sizes) {
            faces.push_back(faces.back() + n_faces);
            edges.push_back(edges.back() + n_edges);
        }
    }
    // The body that holds this element, whose index becomes its index in that body. The
    // number of bodies when none does.
    std::size_t body_of(bool face, int& index) const {
        const std::vector<int>& starts = face ? faces : edges;
        const auto next = std::upper_bound(starts.begin(), starts.end(), index);
        const auto body = static_cast<std::size_t>(next - starts.begin()) - 1;
        index -= starts[body];
        return body;
    }
};

// `placed`: the document's bodies when the caller has them already, `measured`: the queried
// body's measurements.
static json query_session(Session& s, const std::string& doc_id, const json& query_in,
                          const std::vector<TopoDS_Shape>* placed = nullptr,
                          QueryCache* measured = nullptr) {
    const std::vector<std::string> unknown = chudware::doc::unknown_query_keys(query_in);
    if (!unknown.empty())
        throw OpError("invalid_op",
                      chudware::doc::unknown_query_keys_error("doc_query", unknown));
    json query = query_in;
    // A WRITTEN query (no sid / centroid naming one element) that carries owner_feature
    // means "the faces/edges that feature made": the same element set query_geometry(owner=…)
    // sends as `within`. A readback echoes owner_feature as description beside its sid and
    // keeps it that way. Before this, a written owner_feature narrowed nothing, so an FEA
    // pressure load on {"of":"face","owner_feature":"f3"} landed on EVERY face of the part.
    if (query.is_object() && query.contains("owner_feature") &&
        !query["owner_feature"].is_null() && !query.contains("sid") &&
        !query.contains("centroid")) {
        if (!query["owner_feature"].is_string())
            throw OpError("invalid_op", "owner_feature must be a feature id string such as "
                                        "\"f3\"", {{"reason", "bad owner_feature"}});
        if (query.contains("within"))
            throw OpError("invalid_op", "pass owner_feature or within, not both",
                          {{"reason", "bad owner_feature"}});
        if (s.is_assembly())
            throw OpError("invalid_op",
                          "owner_feature filtering is for part documents; an assembly's "
                          "elements are addressed per component",
                          {{"reason", "bad owner_feature"}});
        const std::string fid = query["owner_feature"].get<std::string>();
        const json& owner_map = ensure_compiled(s).owner_map;
        if (!owner_map.is_object() || !owner_map.contains(fid)) {
            std::string known;
            if (owner_map.is_object())
                for (auto it = owner_map.begin(); it != owner_map.end(); ++it)
                    known += (known.empty() ? "" : ", ") + it.key();
            throw OpError("invalid_op",
                          "owner_feature '" + fid + "' owns no faces or edges in this "
                          "document" + (known.empty() ? std::string() : " (features that do: " +
                                                                            known + ")"),
                          {{"reason", "bad owner_feature"}});
        }
        std::string of = query.value("of", std::string("face"));
        std::transform(of.begin(), of.end(), of.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const json& owned = owner_map[fid];
        const char* slot = of == "edge" ? "edges" : "faces";
        query["within"] = owned.contains(slot) && owned[slot].is_array() ? owned[slot]
                                                                         : json::array();
        query.erase("owner_feature");
    }
    // Default: query the WHOLE document — every body of a multi-body/assembly doc (see
    // whole_doc_shape). An optional 1-based "body_id" in the query dict still selects a
    // SPECIFIC surviving solid — the same per-body selection eval_measure/eval_mass/
    // eval_check already expose via eval_active_shape (interface_check).
    int body_id = query.is_object() && query.contains("body_id") && query["body_id"].is_number()
                      ? query["body_id"].get<int>() : 0;
    TopoDS_Shape shape;
    if (body_id >= 1) {
        CompileResult assembly_result;
        const CompileResult* compiled;
        if (s.is_assembly()) {
            assembly_result.shapes = placed ? *placed : gather_export_shapes(s);
            compiled = &assembly_result;
        } else {
            compiled = &ensure_compiled(s);
        }
        const CompileResult& r = *compiled;
        if (r.shapes.empty())
            throw_no_bodies(doc_id, r, "query");
        if (body_id > static_cast<int>(r.shapes.size()))
            throw OpError("invalid_op",
                          "body_id " + std::to_string(body_id) + " out of range (doc has " +
                              std::to_string(r.shapes.size()) + " bodies)",
                          {{"reason", "bad body_id"}});
        shape = r.shapes[static_cast<std::size_t>(body_id - 1)];
    } else {
        shape = whole_doc_shape(s);
        if (shape.IsNull()) {
            const CompileResult& r = ensure_compiled(s);
            throw_no_bodies(doc_id, r, "query");
        }
    }
    // Per-body topology sizes: (faces, edges) of each body's own TopExp unique map. Owner-map
    // join keys address topology as [body ordinal, per-body 1-based TopExp index], while
    // hint_index / the resolver's candidate index count across the WHOLE document — this table
    // converts between the two (and resolves `within`).
    std::vector<std::pair<int, int>> counts;
    if (!s.is_assembly()) {
        const auto& part = ensure_compiled(s);
        // The compiler already records these exact TopExp unique counts.
        // Keep the traversal for results without full display statistics.
        auto sizes = [&](std::size_t index) -> std::pair<int, int> {
            if (part.bodies_info.size() == part.shapes.size()) {
                const BodyInfo& info = part.bodies_info[index];
                if (info.n_faces > 0 && info.n_edges > 0)
                    return {info.n_faces, info.n_edges};
            }
            TopTools_IndexedMapOfShape fm, em;
            TopExp::MapShapes(part.shapes[index], TopAbs_FACE, fm);
            TopExp::MapShapes(part.shapes[index], TopAbs_EDGE, em);
            return {fm.Extent(), em.Extent()};
        };
        if (body_id >= 1) {
            counts.assign(static_cast<std::size_t>(body_id), {0, 0});
            counts.back() = sizes(body_id - 1);
        } else {
            counts.reserve(part.shapes.size());
            for (std::size_t i = 0; i < part.shapes.size(); ++i) counts.push_back(sizes(i));
        }
    }
    // `within`: [[body, topo], ...] — restrict the candidates to exactly those elements (the
    // join key every match carries; query_geometry(owner=…) sends a feature's owned elements).
    // Positional predicates (side/pick/near/count/index) then act INSIDE that set. A pair that
    // names no element of the live document (the tree moved) simply admits nothing.
    std::set<int> admitted_set;
    const std::set<int>* admitted = nullptr;
    if (query.is_object() && query.contains("within")) {
        if (s.is_assembly())
            throw OpError("invalid_op",
                          "within is not supported on assembly documents (their elements are "
                          "addressed per component)", {{"reason", "bad within"}});
        const json& within = query["within"];
        if (!within.is_array())
            throw OpError("invalid_op",
                          "within must be a list of [body, topo] pairs (the `body`/`topo` every "
                          "query match carries)", {{"reason", "bad within"}});
        std::string of = query.value("of", std::string("face"));
        std::transform(of.begin(), of.end(), of.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const bool want_edges = (of == "edge");
        std::vector<int> offset(counts.size() + 1, 0);
        for (std::size_t b = 0; b < counts.size(); ++b)
            offset[b + 1] = offset[b] + (want_edges ? counts[b].second : counts[b].first);
        for (const json& pair : within) {
            if (!pair.is_array() || pair.size() != 2 || !pair[0].is_number_integer() ||
                !pair[1].is_number_integer())
                throw OpError("invalid_op",
                              "within must be a list of [body, topo] integer pairs",
                              {{"reason", "bad within"}});
            const int b = pair[0].get<int>(), t = pair[1].get<int>();
            if (b < 1 || b > static_cast<int>(counts.size()) || t < 1) continue;
            const int n = want_edges ? counts[b - 1].second : counts[b - 1].first;
            if (t > n) continue;
            admitted_set.insert(offset[b - 1] + t - 1);
        }
        admitted = &admitted_set;
    }
    QueryCache& cache = measured ? *measured : measurements_for_solve(s).queries;
    try {
        resolve_near_exprs(query, env_from_doc(s.doc));
    } catch (const std::exception& e) {
        throw OpError("invalid_op", e.what());
    }
    QueryPicks qp = resolve_geom_query(shape, query, admitted, true, &cache);
    if (!qp.error.empty())
        throw OpError("invalid_op", qp.error);
    if (query.contains("fastener_geometry")) {
        if (!query["fastener_geometry"].is_boolean())
            throw OpError("invalid_op", "fastener_geometry must be a boolean");
        if (query["fastener_geometry"].get<bool>())
            chudware::doc::add_fastener_geometry(shape, qp, &measurements_for_solve(s).bore_ends);
    }
    // Assembly matches carry the same per-body topology numbering as the geometry evidence
    // above, plus the component that owns the element and, for a native part, the feature
    // of that component's own part: coaxial bores of different components at one spot are
    // told apart without comparing coordinates.
    if (s.is_assembly() && qp.selectors.is_array() && s.asm_result) {
        const std::vector<AsmBodyOut>& bodies = s.asm_result->bodies;
        std::vector<std::pair<int, int>> sizes;  // (faces, edges) per placed body
        if (body_id < 1) {
            std::map<const TopoDS_TShape*, std::pair<int, int>> counted;  // placed copies of a part
            for (const AsmBodyOut& body : bodies) {
                const auto [known, added] = counted.try_emplace(body.shape_local.TShape().get());
                if (added) {
                    TopTools_IndexedMapOfShape fm, em;
                    TopExp::MapShapes(body.shape_local, TopAbs_FACE, fm);
                    TopExp::MapShapes(body.shape_local, TopAbs_EDGE, em);
                    known->second = {fm.Extent(), em.Extent()};
                }
                sizes.push_back(known->second);
            }
        }
        const TopologyStarts starts(sizes);
        // The whole-document numbering is the bodies' numbering laid end to end unless
        // two bodies share placed topology; then no join is claimed.
        TopTools_IndexedMapOfShape whole_faces, whole_edges;
        if (body_id < 1) {
            TopExp::MapShapes(shape, TopAbs_FACE, whole_faces);
            TopExp::MapShapes(shape, TopAbs_EDGE, whole_edges);
        }
        const bool joinable =
            body_id >= 1 ? body_id <= static_cast<int>(bodies.size())
                         : whole_faces.Extent() == starts.faces.back() &&
                               whole_edges.Extent() == starts.edges.back();
        // A roster can contain thousands of matches for one native part. Group
        // by placement and kind without changing selector order or query numbering.
        std::map<std::pair<std::size_t, std::string>, std::vector<json*>> groups;
        for (json& m : qp.selectors) {
            if (!joinable || !m.is_object() || !m.contains("hint_index") ||
                !m["hint_index"].is_number_integer())
                continue;
            const std::string kind = m.value("kind", std::string());
            if (kind != "face" && kind != "edge") continue;
            int h = m["hint_index"].get<int>();
            if (h < 0) continue;
            const std::size_t b = body_id >= 1 ? static_cast<std::size_t>(body_id - 1)
                                               : starts.body_of(kind == "face", h);
            if (b >= bodies.size()) continue;
            m["body"] = static_cast<int>(b) + 1;
            m["topo"] = h + 1;
            m["component"] = bodies[b].component_id;
            m["component_name"] = bodies[b].name;
            groups[{b, kind}].push_back(&m);
        }
        for (const auto& [key, rows] : groups) {
            std::vector<int> ids;
            ids.reserve(rows.size());
            for (const auto* row : rows) ids.push_back(row->at("topo").get<int>());
            const auto owners = owners_for_solve(s, key.first, key.second, ids);
            for (std::size_t i = 0; i < rows.size(); ++i)
                if (!owners[i].empty()) (*rows[i])["owner_feature"] = owners[i];
        }
    }
    // Stamp both join keys on every face/edge match so a caller joins exactly on a multi-body
    // part instead of assuming one body (every feature on body 1 used to read as "consumed"
    // as soon as a floating rib made a body 2).
    if (qp.selectors.is_array() && !s.is_assembly()) {
        std::map<std::pair<int, int>, const std::string*> owners;
        bool owners_loaded = false;
        const TopologyStarts starts(counts);
        for (json& m : qp.selectors) {
            if (!m.is_object() || !m.contains("hint_index") || !m["hint_index"].is_number_integer())
                continue;
            const std::string kind = m.value("kind", std::string());
            if (kind != "face" && kind != "edge") continue;
            if (!owners_loaded) {
                const json& owner_map = ensure_compiled(s).owner_map;
                if (owner_map.is_object()) {
                    for (auto it = owner_map.begin(); it != owner_map.end(); ++it) {
                        auto elements = it.value().find(kind == "face" ? "faces" : "edges");
                        if (elements == it.value().end() || !elements->is_array()) continue;
                        for (const json& pair : *elements) {
                            if (pair.is_array() && pair.size() == 2 &&
                                pair[0].is_number_integer() && pair[1].is_number_integer())
                                owners.emplace(std::make_pair(pair[0].get<int>(), pair[1].get<int>()),
                                               &it.key());
                        }
                    }
                }
                owners_loaded = true;
            }
            int h = m["hint_index"].get<int>();
            if (h < 0) continue;
            const std::size_t b = starts.body_of(kind == "face", h);
            if (b >= counts.size()) continue;
            m["body"] = static_cast<int>(b) + 1;
            m["topo"] = h + 1;
            auto owner = owners.find({static_cast<int>(b) + 1, h + 1});
            if (owner != owners.end()) m["owner_feature"] = *owner->second;
        }
    }
    // A pasted record names its element by sid, or by centroid when it has no sid; without
    // this it matched every face of the document. Beside a written condition both are only
    // readback, as they are for a feature's refs.
    const auto written = [&] {
        for (const char* key : {"side", "parallel", "perpendicular", "pick", "near", "index", "count"})
            if (query.contains(key)) return true;
        return false;
    };
    if (query.is_object() && qp.selectors.is_array() && !written()) {
        const json sid = query.value("sid", json());
        const json at = query.value("centroid", json());
        const auto keep = [&](const auto& named) {
            json kept = json::array();
            for (const json& m : qp.selectors)
                if (named(m)) kept.push_back(m);
            return kept;
        };
        if (sid.is_string()) {
            qp.selectors = keep([&](const json& m) { return m.value("sid", json()) == sid; });
            // Touching parts can share a sid; a record's body tells them apart.
            if (query.contains("body")) {
                json same = keep([&](const json& m) { return m.value("body", json()) == query["body"]; });
                if (!same.empty()) qp.selectors = std::move(same);
            }
        } else if (at.is_array() && at.size() == 3 && at[0].is_number() && at[1].is_number() &&
                   at[2].is_number()) {
            constexpr double kSamePointMm = 0.01;  // records round their coordinates
            qp.selectors = keep([&](const json& m) {
                const json c = m.value("centroid", json());
                return c.is_array() && c.size() == 3 &&
                       std::hypot(c[0].get<double>() - at[0].get<double>(),
                                  c[1].get<double>() - at[1].get<double>(),
                                  c[2].get<double>() - at[2].get<double>()) <= kSamePointMm;
            });
        }
    }
    int count = qp.selectors.is_array() ? static_cast<int>(qp.selectors.size()) : 0;
    json reply{{"count", count}};
    reply["matches"] = std::move(qp.selectors);
    // A sid is a 24-bit geometry hash: identical instances and rare collisions share one. Name
    // every shared sid among the matches (sid -> how many elements carry it) so the caller
    // cannot bind "the" element with it unknowingly.
    if (!qp.shared_sids.empty()) {
        json shared = json::object();
        for (const auto& [sid, n] : qp.shared_sids) shared[sid] = n;
        reply["ambiguous_sids"] = std::move(shared);
    }
    if (qp.passed_over > 0) reply["passed_over"] = qp.passed_over;
    return reply;
}

json doc_query(const std::string& doc_id, const json& query) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (!query.is_object() || !query.contains("body_ids")) return query_session(s, doc_id, query);
    // Checking that an assembly's sources are current and placing its bodies takes longer than
    // one body's faces, so several bodies share it.
    const json& ids = query["body_ids"];
    if (query.contains("body_id") || !ids.is_array() ||
        !std::all_of(ids.begin(), ids.end(), [](const json& id) {
            return id.is_number_integer() && id.get<long long>() >= 1 &&
                   id.get<long long>() <= std::numeric_limits<int>::max();
        }))
        throw OpError("invalid_op", "body_ids must be a list of 1-based body numbers, without body_id",
                      {{"reason", "bad body_ids"}});
    json one = query;
    one.erase("body_ids");
    std::vector<TopoDS_Shape> placed;
    if (s.is_assembly()) placed = gather_export_shapes(s);
    std::vector<QueryCache> measured;
    if (s.is_assembly()) {
        std::vector<TopoDS_Shape> shapes;
        for (const json& id : ids)
            shapes.push_back(id.get<std::size_t>() <= placed.size() ? placed[id.get<std::size_t>() - 1]
                                                                    : TopoDS_Shape());
        std::string of;
        if (query.contains("of") && query["of"].is_string()) of = query["of"].get<std::string>();
        std::transform(of.begin(), of.end(), of.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        measured = measure_query_shapes(shapes, of != "edge");
    }
    json bodies = json::array();
    for (const json& id : ids) {
        one["body_id"] = id;
        json row;
        try {
            row = query_session(s, doc_id, one, s.is_assembly() ? &placed : nullptr,
                                s.is_assembly() ? &measured[bodies.size()] : nullptr);
        } catch (const std::exception& e) {
            row = json{{"error", e.what()}};
        } catch (const Standard_Failure& e) {
            row = json{{"error", e.GetMessageString() ? e.GetMessageString() : "kernel_failure"}};
        }
        row["body_id"] = id;
        bodies.push_back(std::move(row));
    }
    return json{{"bodies", std::move(bodies)}};
}

// doc_adjacency (GSL W3) — the face-adjacency graph the flat read-back never exposed. For each
// manifold edge (shared by exactly two faces) we record which two faces it joins and whether the
// join is convex (an outside corner) or concave (an inside corner/pocket), plus each face's
// neighbour set. `ord` is the describe_faces enumeration index == the query-match position, so
// the LLM can finally say "the edge between the top and front face" and verify it.
json doc_adjacency(const std::string& doc_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    const CompileResult& r = ensure_compiled(s);
    if (r.shapes.empty())
        throw_no_bodies(doc_id, r, "adjacency");
    const TopoDS_Shape& shape = r.shapes.back();
    std::vector<chudware::doc::TopoInfo> faces = chudware::doc::describe_faces(shape);

    // Face ordinals MUST follow describe_faces (TopExp_Explorer), not MapShapes — query
    // matches and doc_resolve_pick face ids use that enumeration.
    TopTools_IndexedMapOfShape face_ord;
    for (TopExp_Explorer fexp(shape, TopAbs_FACE); fexp.More(); fexp.Next())
        face_ord.Add(fexp.Current());
    TopTools_IndexedDataMapOfShapeListOfShape e2f;
    TopExp::MapShapesAndAncestors(shape, TopAbs_EDGE, TopAbs_FACE, e2f);

    std::vector<std::set<int>> nbr(faces.size());
    json edges = json::array();
    auto round6 = [](double x) {
        if (std::abs(x) < 1e-9) return 0.0;
        return std::round(x * 1e6) / 1e6;
    };
    for (int i = 1; i <= e2f.Extent(); ++i) {
        const TopoDS_Edge& e = TopoDS::Edge(e2f.FindKey(i));
        const TopTools_ListOfShape& fl = e2f.FindFromIndex(i);
        if (fl.Extent() != 2) continue;  // only manifold shared edges have a defined dihedral
        TopTools_ListIteratorOfListOfShape lit(fl);
        TopoDS_Face fa = TopoDS::Face(lit.Value());
        lit.Next();
        TopoDS_Face fb = TopoDS::Face(lit.Value());
        int ia = face_ord.FindIndex(fa) - 1, ib = face_ord.FindIndex(fb) - 1;
        if (ia < 0 || ib < 0 || ia >= (int)faces.size() || ib >= (int)faces.size()) continue;
        nbr[ia].insert(ib);
        nbr[ib].insert(ia);
        GProp_GProps gp;
        BRepGProp::LinearProperties(e, gp);
        gp_Pnt cm = gp.CentreOfMass();
        Eigen::Vector3d M(cm.X(), cm.Y(), cm.Z());
        // Convex (outside corner) when each face's outward normal points AWAY from the other
        // face's interior; concave (inside corner/valley) when they point toward each other.
        bool convex = true;
        if (faces[ia].rep_dir && faces[ib].rep_dir) {
            const Eigen::Vector3d& nA = *faces[ia].rep_dir;
            const Eigen::Vector3d& nB = *faces[ib].rep_dir;
            double sgn = nA.dot(faces[ib].centroid - M) + nB.dot(faces[ia].centroid - M);
            convex = (sgn < 0.0);
        }
        std::string edge_surf = "other";
        try {
            BRepAdaptor_Curve ec(e);
            switch (ec.GetType()) {
                case GeomAbs_Line:         edge_surf = "line"; break;
                case GeomAbs_Circle:       edge_surf = "circle"; break;
                case GeomAbs_Ellipse:      edge_surf = "ellipse"; break;
                case GeomAbs_BSplineCurve: edge_surf = "bspline"; break;
                default:                   break;
            }
        } catch (const Standard_Failure&) {}
        edges.push_back({{"between", json::array({ia, ib})},
                         {"between_sids", json::array({chudware::doc::selector_sid(faces[ia]),
                                                       chudware::doc::selector_sid(faces[ib])})},
                         {"convex", convex},
                         {"surf", edge_surf},
                         {"length", round6(gp.Mass())}});
    }

    json jfaces = json::array();
    for (size_t i = 0; i < faces.size(); ++i) {
        json sel = chudware::doc::make_selector(faces[i]);  // reuse Stage-0 side/surf
        json nb = json::array();
        for (int n : nbr[i]) nb.push_back(n);
        // `ord` is only meaningful inside THIS reply; `sid` is the handle every other
        // geometry tool (query_geometry, hover, measure_between) speaks, so the graph can be
        // joined to them. A shared sid (identical instances / hash collision) is not unique.
        jfaces.push_back({{"ord", (int)i},
                          {"sid", sel["sid"]},
                          {"surf", sel["surf"]},
                          {"side", sel["side"]},
                          {"concavity", sel["concavity"]},
                          {"neighbors", nb}});
    }
    return json{{"faces", jfaces}, {"edges", edges}};
}

// The face a selector names, in the whole document's shape. `index` is its place in
// TopExp_Explorer(TopAbs_FACE) order.
static TopoDS_Face document_face(Session& s, const TopoDS_Shape& shape, const json& selector, int& index) {
    // Resolve against the WHOLE document (asm-fea) — every body of a multi-body/assembly
    // doc, not bodies[-1]. Selector centroid/area scoring pins the exact face, so a GUI
    // pick or doc_query match on ANY component (a wheel, a seat) resolves here instead of
    // dangling against whichever body compiled last. Single-body docs are unchanged.
    if (s.face_info_revision != s.revision || s.face_info_shape.IsNull() ||
        !same_query_shape(s.face_info_shape, shape)) {
        auto infos = describe_faces(shape);
        const double diag = sim_coarse_bbox_diag(shape);
        s.face_infos = std::move(infos);
        s.face_info_diag = diag;
        s.face_info_shape = shape;
        s.face_info_revision = s.revision;
    }
    ResolveResult rr = resolve(selector, s.face_infos, s.face_info_diag);
    if (!rr.index.has_value())
        throw OpError("invalid_op",
                      "face selector dangling: " +
                          rr.dangling_reason.value_or(std::string("unresolved")));

    // elems[index]: the index'th face in TopExp_Explorer(TopAbs_FACE) order — the SAME
    // enumeration describe_faces uses, so rr.index maps directly (build123d's
    // shape.faces() likewise enumerates faces in TopExp_Explorer order).
    int idx = 0;
    for (TopExp_Explorer exp(shape, TopAbs_FACE); exp.More(); exp.Next(), ++idx)
        if (idx == *rr.index) {
            index = idx;
            return TopoDS::Face(exp.Current());
        }
    throw OpError("invalid_op", "face selector dangling: index out of range");
}

json doc_face_points(const std::string& doc_id, const json& selector, int max_n) {
    DocLock lk;
    Session& s = require_session(doc_id);

    if (!selector.is_object() || selector.value("kind", std::string()) != "face")
        throw OpError("invalid_op", "face_points requires a face selector");
    if (max_n <= 0) throw OpError("invalid_op", "face_points requires a positive max_n");

    const TopoDS_Shape shape = whole_doc_shape(s);
    if (shape.IsNull()) throw_no_bodies(doc_id, ensure_compiled(s), "evaluate");
    int face_index = 0;
    const TopoDS_Face face = document_face(s, shape, selector, face_index);
    const double diag = s.face_info_diag;

    std::vector<std::array<double, 3>> pts = sample_face_nodes(face);

    if (pts.empty()) {
        // Fall back to the selector's centroid (a 3-list) so the solver has one anchor.
        const json& c = selector.contains("centroid") ? selector.at("centroid") : json();
        if (c.is_array() && c.size() == 3 && c[0].is_number() && c[1].is_number() &&
            c[2].is_number()) {
            pts.push_back({c[0].get<double>(), c[1].get<double>(), c[2].get<double>()});
        } else {
            throw OpError("invalid_op", "face has no triangulation nodes to sample");
        }
    }

    // Planar triangulations can contain hundreds of points, all on the rim.
    // Pass the plane independently of sample count and keep its trims so a
    // broad in-plane reach cannot include a different coplanar patch.
    json plane_edges = json::array();
    std::optional<std::array<double, 3>> face_normal;
    json surface_desc;  // analytic surface for CURVED faces (C2 fix — see fea_run.h)
    double outward = 0.0;  // 1 where the outside is away from the axis or centre, -1 where not
    double tol_mm = std::max(0.5, diag * 0.02);  // default: old formula for curved faces
    {
        BRepAdaptor_Surface ad_face(face);
        const GeomAbs_SurfaceType stype = ad_face.GetType();
        // C2 FIX (curved analogue of Z1 below): triangulation vertices only appear where
        // CURVATURE demands them, so a long cylinder barrel samples as two end rings — every
        // mesh node in between is > tol away and gets DROPPED by nodes_in_faceset (loads /
        // fixtures on curved faces under-resolved, mesh-fineness dependent). For the quadric
        // types the fix exports the analytic surface itself: the solver keeps a node iff its
        // exact distance-to-surface < perp_tol (tight) AND it is near ANY sample (large
        // tol = trimmed-extent delimiter). Samples are densified with a UV grid filtered to
        // the trimmed face so the extent test has no axial gaps.
        if (stype == GeomAbs_Cylinder || stype == GeomAbs_Cone || stype == GeomAbs_Sphere ||
            stype == GeomAbs_Torus) {
            if (stype == GeomAbs_Cylinder) {
                const gp_Cylinder cyl = ad_face.Cylinder();
                const gp_Pnt o = cyl.Axis().Location();
                const gp_Dir a = cyl.Axis().Direction();
                surface_desc = {{"type", "cylinder"},
                                {"origin", {o.X(), o.Y(), o.Z()}},
                                {"axis", {a.X(), a.Y(), a.Z()}},
                                {"radius", cyl.Radius()}};
            } else if (stype == GeomAbs_Cone) {
                const gp_Cone cone = ad_face.Cone();
                const gp_Pnt apex = cone.Apex();
                gp_Dir a = cone.Axis().Direction();
                if (cone.SemiAngle() < 0.0) a.Reverse();  // from the tip towards the wide end
                surface_desc = {{"type", "cone"},
                                {"origin", {apex.X(), apex.Y(), apex.Z()}},
                                {"axis", {a.X(), a.Y(), a.Z()}},
                                {"semi_angle_rad", std::fabs(cone.SemiAngle())}};
            } else if (stype == GeomAbs_Sphere) {
                const gp_Sphere sph = ad_face.Sphere();
                const gp_Pnt c = sph.Location();
                surface_desc = {{"type", "sphere"},
                                {"origin", {c.X(), c.Y(), c.Z()}},
                                {"radius", sph.Radius()}};
            } else {
                const gp_Torus tor = ad_face.Torus();
                const gp_Pnt c = tor.Axis().Location();
                const gp_Dir a = tor.Axis().Direction();
                surface_desc = {{"type", "torus"},
                                {"origin", {c.X(), c.Y(), c.Z()}},
                                {"axis", {a.X(), a.Y(), a.Z()}},
                                {"major_radius", tor.MajorRadius()},
                                {"minor_radius", tor.MinorRadius()}};
            }
            // Trim-extent samples: a UV grid classified against the trimmed face (keeps the
            // grid off holes/slots and outside-trim regions), added to the triangulation
            // vertices. 16×16 caps the work and stays under the max_n=400 downsample line.
            double u0, u1, v0, v1;
            BRepTools::UVBounds(face, u0, u1, v0, v1);
            // On a short barrel the angular gaps in a sample grid can be much
            // wider than the axial spacing. Use the exact interval and sector
            // when the face fills its unrolled rectangle. A slot, an oblique
            // end or an inner wire must retain the actual trimmed samples.
            if (stype == GeomAbs_Cylinder && u1 > u0 && v1 > v0) {
                const gp_Cylinder cyl = ad_face.Cylinder();
                const double area = cyl.Radius() * (u1 - u0) * (v1 - v0);
                GProp_GProps props;
                BRepGProp::SurfaceProperties(face, props);
                TopExp_Explorer wires(face, TopAbs_WIRE);
                if (wires.More()) wires.Next();
                if (!wires.More() && std::abs(props.Mass() - area) <= 1e-10 * area) {
                    const double u = 0.5 * (u0 + u1);
                    const gp_Vec mid = gp_Vec(cyl.XAxis().Direction()) * std::cos(u) +
                                       gp_Vec(cyl.YAxis().Direction()) * std::sin(u);
                    surface_desc["cylinder_trim"] = {
                        {"axial_mm", {v0, v1}}, {"mid_radial", {mid.X(), mid.Y(), mid.Z()}},
                        {"half_angle_rad", 0.5 * (u1 - u0)}};
                }
            }
            if (!surface_desc.contains("cylinder_trim")) {
                json outline = curved_outline(face, ad_face, surface_desc, u0, v0);
                if (!outline.is_null()) surface_desc["trim"] = std::move(outline);
            }
            Handle(Geom_Surface) surf = BRep_Tool::Surface(face);
            const int N = 16;
            // Built once per face: BRepClass_FaceClassifier rebuilt the wire/edge maps for each
            // of the 256 samples, which dominated doc_face_points on faces of a big import.
            BRepTopAdaptor_FClass2d trim_classifier(face, 1e-7);
            {
                gp_Pnt p;
                gp_Vec du, dv;
                ad_face.D1(0.5 * (u0 + u1), v0 + 0.46875 * (v1 - v0), p, du, dv);
                gp_Vec normal = du.Crossed(dv);
                if (face.Orientation() == TopAbs_REVERSED) normal.Reverse();
                const gp_Pnt middle(surface_desc["origin"][0], surface_desc["origin"][1],
                                    surface_desc["origin"][2]);
                gp_Vec away(middle, p);
                if (surface_desc.contains("axis")) {
                    const gp_Vec axis(surface_desc["axis"][0], surface_desc["axis"][1],
                                      surface_desc["axis"][2]);
                    gp_Vec across = away - axis * away.Dot(axis);
                    if (stype == GeomAbs_Torus)
                        away -= across.Normalized() * surface_desc["major_radius"].get<double>();
                    else
                        away = across;
                }
                const double along = normal.Dot(away);
                if (along != 0.0) outward = along > 0.0 ? 1.0 : -1.0;
            }
            double max_step = 0.0;  // max world-space distance between adjacent kept samples
            std::array<double, 3> prev{};
            bool have_prev = false;
            for (int ii = 0; ii < N; ++ii) {
                have_prev = false;  // spacing is measured along each u-row only
                const double u = u0 + (u1 - u0) * (ii + 0.5) / N;
                for (int jj = 0; jj < N; ++jj) {
                    const double v = v0 + (v1 - v0) * (jj + 0.5) / N;
                    const TopAbs_State st = trim_classifier.Perform(gp_Pnt2d(u, v));
                    if (st != TopAbs_IN && st != TopAbs_ON) { have_prev = false; continue; }
                    gp_Pnt p = surf->Value(u, v);
                    pts.push_back({p.X(), p.Y(), p.Z()});
                    if (have_prev) {
                        const double dx = p.X() - prev[0], dy = p.Y() - prev[1],
                                     dz = p.Z() - prev[2];
                        max_step = std::max(max_step, std::sqrt(dx * dx + dy * dy + dz * dz));
                    }
                    prev = {p.X(), p.Y(), p.Z()};
                    have_prev = true;
                }
            }
            // Lateral tol: enough to bridge between adjacent samples (nodes mid-gap must
            // still hit one) but NOT the planar half-diagonal — on a periodic surface (a
            // hole split into two half-cylinder faces at the seam) a huge lateral tol would
            // bleed deep into the sibling face. The tight analytic perp test carries the
            // off-surface rejection either way.
            tol_mm = std::max(tol_mm, 1.25 * max_step);
        } else if (stype == GeomAbs_Plane) {
            // Include interior samples for point-cloud consumers. A UV bounding
            // box may also contain holes or lie partly outside the face.
            double u0, u1, v0, v1;
            BRepTools::UVBounds(face, u0, u1, v0, v1);
            Handle(Geom_Surface) surf = BRep_Tool::Surface(face);
            BRepTopAdaptor_FClass2d trim_classifier(face, 1e-7);
            const int N = 7;
            const double du = (u1 - u0) / (N + 1);
            const double dv = (v1 - v0) / (N + 1);
            for (int ii = 1; ii <= N; ++ii) {
                for (int jj = 1; jj <= N; ++jj) {
                    const double u = u0 + ii * du, v = v0 + jj * dv;
                    const TopAbs_State state = trim_classifier.Perform(gp_Pnt2d(u, v));
                    if (state != TopAbs_IN && state != TopAbs_ON) continue;
                    const gp_Pnt p = surf->Value(u, v);
                    pts.push_back({p.X(), p.Y(), p.Z()});
                }
            }
            // Each polyline belongs to one edge. The even-odd rule in the
            // solver works for either orientation and for inner wires too.
            for (TopExp_Explorer ex(face, TopAbs_EDGE); ex.More(); ex.Next()) {
                const auto edge = TopoDS::Edge(ex.Current());
                if (BRep_Tool::Degenerated(edge)) continue;
                auto line = sample_edge_polyline(edge, 0.001);
                if (line.points.size() < 2)
                    throw OpError("invalid_op", "cannot sample planar face boundary");
                if (line.closed) line.points.push_back(line.points.front());
                plane_edges.push_back(std::move(line.points));
            }
            gp_Pnt p_corner0 = surf->Value(u0, v0);
            gp_Pnt p_corner1 = surf->Value(u1, v1);
            const double face_diag_2d = p_corner0.Distance(p_corner1);
            tol_mm = std::max(0.5, face_diag_2d * 0.5);
            // Outward face normal (plane-frame handedness + REVERSED orientation).
            const gp_Dir dir = ::chudware::geom::plane_outward_normal(face, ad_face.Plane());
            face_normal = {dir.X(), dir.Y(), dir.Z()};
        }
    }

    // Down-sample to <= max_n with a uniform stride: stride = (n + max_n - 1) // max_n;
    // pts = pts[::stride][:max_n].
    if (static_cast<int>(pts.size()) > max_n) {
        const int n = static_cast<int>(pts.size());
        const int stride = (n + max_n - 1) / max_n;
        std::vector<std::array<double, 3>> ds;
        for (int i = 0; i < n && static_cast<int>(ds.size()) < max_n; i += stride)
            ds.push_back(pts[static_cast<std::size_t>(i)]);
        pts = std::move(ds);
        // A stride-k downsample multiplies the worst-case gap between surviving samples by
        // ~k. For a curved face the samples ARE the trimmed-extent test, so scale the
        // lateral tol to keep the coverage invariant (every on-face node within tol of a
        // survivor). Planar faces already carry a face-diagonal tol — no scaling needed.
        if (!surface_desc.is_null()) tol_mm *= stride;
    }

    json points = json::array();
    for (const auto& p : pts) points.push_back({p[0], p[1], p[2]});
    json result = json{{"points", points}, {"tol_mm", tol_mm}};
    // The resolved face in doc_resolve_pick's numbering, for a viewer to highlight. A stored
    // study holds the numbers of the original click, and a rebuild can renumber the faces.
    {
        const std::vector<TopoDS_Shape> bodies = gather_export_shapes(s);
        int topo = face_index + 1;
        for (std::size_t i = 0; i < bodies.size(); ++i) {
            const int faces = face_count(bodies[i]);
            if (topo <= faces) {
                const int body = s.is_assembly() ? s.asm_result->bodies[i].body_id : int(i) + 1;
                result["pick"] = {{"body", body}, {"topo", topo}};
                break;
            }
            topo -= faces;
        }
    }
    // Exact BRep area of the face: a thermal study compares it with the mesh boundary
    // its flux or film is integrated over (fea_run.cpp, loaded-area check). A force on the
    // face acts through its exact centre.
    {
        GProp_GProps area_props;
        BRepGProp::SurfaceProperties(face, area_props);
        const double cad_area = area_props.Mass();
        if (std::isfinite(cad_area) && cad_area > 0.0) {
            result["cad_area_mm2"] = cad_area;
            const gp_Pnt middle = area_props.CentreOfMass();
            result["cad_centroid_mm"] = {middle.X(), middle.Y(), middle.Z()};
        }
    }
    if (!surface_desc.is_null()) {
        result["surface"] = surface_desc;
        if (outward != 0.0) result["outward"] = outward;
        // Same tight ON-face threshold as the planar path: the analytic distance replaces
        // the plane-normal dot, so 1.5mm rejects interior/adjacent-face nodes identically.
        result["perp_tol_mm"] = 1.5;
    }
    if (face_normal) {
        result["face_normal"] = {(*face_normal)[0], (*face_normal)[1], (*face_normal)[2]};
        result["outward"] = 1.0;
        if (!plane_edges.empty()) result["plane_edges"] = std::move(plane_edges);
        // perp_tol: how far a mesh that missed the CAD plane may sit from it. It is not what
        // keeps the sides beside the face, or the far side of a thin sheet, out of the
        // selection: the solver requires facets that lie on the face (facet_fit in
        // fea_run.cpp) and falls back to this reach only when there are none.
        result["perp_tol_mm"] = 1.5;
    }
    return result;
}

// Precise world axis-aligned bounding box of the whole document (all bodies), via
// BRepBndLib::AddOptimal over the ANALYTIC surfaces. Returns {min,max,size,center} in mm.
// Used to hand callers (e.g. make_standard_part) the extents + a placement datum so they
// can position a part without a measure round-trip (Bug A-1).
//
// useTriangulation MUST stay false. AddOptimal defaults it to TRUE, which bounds the
// shape's CACHED DISPLAY MESH and pads by its deflection, so every curved face inflated
// the box while the solid itself was exact. Measured 2026-08-04: a plain box reported
// [40.0000002]^3, but a r=5 h=40 cylinder (volume exact to 1e-11) reported
// [10.0062156, 10.0093228, 40.012431] — note x != y, the giveaway that this is a facet
// artifact and not geometry. A 40 mm cube with a 10 mm through hole reported z = 40.012431
// and a live agent handed the user "bbox_mm: [40.0, 40.0, 40.012]" as the part's size.
// sim_bbox_diag solves the same problem with BRepTools::Clean, but that MUTATES the shape
// by dropping the render mesh — not allowed here: doc_bbox is on hostd's read-only RPC
// allowlist (doc/../hostd/doc_registry.cpp). Ignoring the mesh needs no mutation, and for
// planes/cylinders/cones/spheres/tori the analytic bound is exact.
// SetGap(0) removes the residual safety margin (the 2e-7 above) so a reported dimension
// is the real one; AddOptimal is already called with useShapeTolerance=false.
json doc_bbox(const std::string& doc_id, int body_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    auto shapes = gather_export_shapes(s);
    if (shapes.empty())
        throw_no_bodies(doc_id, ensure_compiled(s), "bound");
    if (body_id < 0 || static_cast<std::size_t>(body_id) > shapes.size())
        throw OpError("invalid_op", "doc_bbox: body_id out of range",
                      {{"body_id", body_id}, {"body_count", shapes.size()}});
    auto& bounds = measurements_for_solve(s).bounds;
    if (!body_id && !bounds.is_null()) return bounds;
    // A part whose compile already carries exact_stats (doc_activate computed it) holds this
    // very box: AddOptimal's particle-swarm bound on swept/revolved faces took ~20 s per pass
    // on a 44-sweep harness, so reuse it instead of repeating it.
    if (!body_id && !s.is_assembly()) {
        const CompileResult& compiled = ensure_compiled(s);
        if (!compiled.exact_stats.is_null() && compiled.exact_stats.contains("bbox") &&
            compiled.exact_stats["bbox"].is_object()) {
            const json& b = compiled.exact_stats["bbox"];
            const json& lo = b["min"];
            const json& hi = b["max"];
            return bounds = json{{"min", lo}, {"max", hi}, {"size", b["size"]},
                        {"center", {(lo[0].get<double>() + hi[0].get<double>()) / 2.0,
                                    (lo[1].get<double>() + hi[1].get<double>()) / 2.0,
                                    (lo[2].get<double>() + hi[2].get<double>()) / 2.0}}};
        }
    }
    Bnd_Box box;
    bool complete = true;
    const auto& boxes = body_bounds_for_solve(s, shapes, body_id);
    if (body_id) {
        box = boxes[static_cast<std::size_t>(body_id - 1)];
    } else {
        for (const auto& part : boxes) {
            if (part.IsVoid()) complete = false;
            else box.Add(part);
        }
    }
    box.SetGap(0.0);
    if (box.IsVoid())
        throw OpError("invalid_op", "bounding box is empty", {{"doc_id", doc_id}});
    Standard_Real xmin, ymin, zmin, xmax, ymax, zmax;
    box.Get(xmin, ymin, zmin, xmax, ymax, zmax);
    json result{
        {"min", {xmin, ymin, zmin}},
        {"max", {xmax, ymax, zmax}},
        {"size", {xmax - xmin, ymax - ymin, zmax - zmin}},
        {"center", {(xmin + xmax) / 2.0, (ymin + ymax) / 2.0, (zmin + zmax) / 2.0}},
    };
    if (body_id) result["body_id"] = body_id;
    else if (complete) bounds = result;
    return result;
}

// Port of engine/doc/evaluate.py::mass_props (via engine/worker.py::_eval_mass). Computes
// volume/mass/centre-of-mass/inertia of the active body, plus principal moments+axes. A
// surface body (open shell / degenerate solid) returns the _surface_props area report.
// body_id is 1-based; <= 0 selects the LAST body (the _eval_active_shape default).
//
// Density: an explicit `density_g_cm3` applies to every body. Otherwise each body uses the
// material applied to it (part: body_materials override, else the document material;
// assembly: each component body's source-part material) at its registry density, and only a
// body with no material, or a key the registry has no density for, falls back to 7.85 g/cm^3
// steel. Every result names its density's `source` (explicit | body_material |
// document_material | component_material | default); mixed densities weight the combined
// mass, centre of mass and inertia per body. An assembly body also names the component that
// placed it (`component`: {id, name}), so callers can roll mass up per component.
//
// weigh_unknown=false (RPC unknown_density:"exclude") never invents that steel: such a body
// gets `material.source: "none"`, `weighed: false` and a null mass/inertia; the totals cover
// only weighed bodies (volume_mm3 still counts all), `mass_complete: false` and `unweighed`
// lists each body (with its component). mass_g is null when no body could be weighed.
json doc_eval_mass(const std::string& doc_id, int body_id,
                   std::optional<double> density_g_cm3, bool weigh_unknown) {
    DocLock lk;
    Session& s = require_session(doc_id);
    constexpr double kDefaultDensity = 7.85;
    // An explicit density is g/cm^3. Osmium, the densest element, is 22.6, so anything past 25
    // is a unit slip (7850 is steel in kg/m^3 and would make the mass 1000x too large).
    constexpr double kMaxDensityGcm3 = 25.0;
    if (density_g_cm3 &&
        (!std::isfinite(*density_g_cm3) || *density_g_cm3 <= 0.0 || *density_g_cm3 > kMaxDensityGcm3))
        throw OpError("invalid_op",
                      "density_g_cm3=" + std::to_string(*density_g_cm3) +
                          " is not a physical density in g/cm^3 (0 < rho <= 25; steel 7.85, "
                          "aluminium 2.70, ABS 1.04, osmium 22.6). A value in the thousands is "
                          "kg/m^3 — divide by 1000.",
                      {{"reason", "density unit"}, {"density_g_cm3", *density_g_cm3},
                       {"max_density_g_cm3", kMaxDensityGcm3}});
    std::map<std::string, std::optional<double>> registry_density;
    auto material_for = [&](const std::string& key, const char* assigned_source) -> json {
        if (density_g_cm3) return json{{"density_g_cm3", *density_g_cm3}, {"source", "explicit"}};
        if (key.empty())
            return weigh_unknown ? json{{"density_g_cm3", kDefaultDensity}, {"source", "default"}}
                                 : json{{"density_g_cm3", nullptr}, {"source", "none"}};
        auto it = registry_density.find(key);
        if (it == registry_density.end()) {
            const json d = ::chudware::materials::density(key);
            std::optional<double> v;
            if (d.is_number() && std::isfinite(d.get<double>()) && d.get<double>() > 0.0)
                v = d.get<double>();
            it = registry_density.emplace(key, v).first;
        }
        if (it->second)
            return json{{"density_g_cm3", *it->second}, {"key", key}, {"source", assigned_source}};
        if (!weigh_unknown)
            return json{{"density_g_cm3", nullptr}, {"key", key}, {"source", "none"},
                        {"unresolved_key", true}};
        return json{{"density_g_cm3", kDefaultDensity}, {"key", key}, {"source", "default"},
                    {"unresolved_key", true}};
    };

    // Only compiled shapes are physical bodies; mesh_references are display and
    // measurement overlays and never contribute mass, volume, or body counts.
    // Flatten the surviving bodies into their individual CONNECTED solids. An in-document
    // boolean fuse / boss-merge of two DISJOINT solids (e.g. two cylinders placed far
    // apart) yields a single TopoDS_Compound holding multiple TopAbs_SOLIDs — OCCT does
    // NOT weld non-touching solids — which the compile pipeline tracks as ONE body. For
    // mass properties we want the PHYSICAL body count, so explode each surviving shape
    // into its sub-solids and report each separately (count + per-body breakdown). A
    // surface / non-solid body (no SOLID inside) stays as a single entry. A shape that IS
    // a single solid maps to exactly one entry, so single-solid docs are unchanged.
    struct MassSolid {
        TopoDS_Shape shape;
        json material;
        json component;
    };
    std::vector<MassSolid> solids;
    auto add_exploded = [&](const TopoDS_Shape& sh, const json& material,
                            const json& component = nullptr) {
        TopTools_IndexedMapOfShape smap;
        TopExp::MapShapes(sh, TopAbs_SOLID, smap);
        if (smap.Extent() == 0) {
            solids.push_back({sh, material, component});  // surface / degenerate body — one
            return;
        }
        for (int i = 1; i <= smap.Extent(); ++i)
            solids.push_back({smap.FindKey(i), material, component});
    };

    CompileResult r;
    if (s.is_assembly()) {
        // gather_export_shapes yields one world shape per asm_result body, in order.
        r.shapes = gather_export_shapes(s);
        if (r.shapes.empty()) throw_no_bodies(doc_id, r, "evaluate");
        const AssemblyResult& ar = *s.asm_result;
        for (std::size_t i = 0; i < r.shapes.size(); ++i) {
            const TopoDS_Shape& world = r.shapes[i];
            const std::vector<std::string> keys =
                i < ar.bodies.size() ? ar.bodies[i].body_material_keys : std::vector<std::string>();
            const json component = i < ar.bodies.size()
                ? json{{"id", ar.bodies[i].component_id}, {"name", ar.bodies[i].name}}
                : json(nullptr);
            std::vector<TopoDS_Shape> parts;
            if (keys.size() > 1)
                for (TopoDS_Iterator it(world); it.More(); it.Next()) parts.push_back(it.Value());
            if (keys.size() > 1 && parts.size() == keys.size()) {
                for (std::size_t j = 0; j < parts.size(); ++j)
                    add_exploded(parts[j], material_for(keys[j], "component_material"), component);
            } else {
                // One shared key weighs the whole component; mixed keys that cannot be paired
                // with its solids have no single material.
                const bool shared = !keys.empty() &&
                    std::all_of(keys.begin(), keys.end(),
                                [&](const std::string& k) { return k == keys.front(); });
                add_exploded(world, material_for(shared ? keys.front() : std::string(),
                                                 "component_material"),
                             component);
            }
        }
    } else {
        const CompileResult& part = ensure_compiled(s);
        if (part.shapes.empty()) throw_no_bodies(doc_id, part, "evaluate");
        const json body_materials = s.doc.value("body_materials", json::object());
        for (std::size_t i = 0; i < part.shapes.size(); ++i) {
            const uint32_t body_num = static_cast<uint32_t>(i + 1);
            const bool overridden =
                body_materials.is_object() && body_materials.contains("b" + std::to_string(body_num));
            json material = material_for(doc_body_material_key(s.doc, body_num),
                                         overridden ? "body_material" : "document_material");
            const json doc_material = s.doc.value("material", json());
            if (!overridden && material.at("source") == "document_material" &&
                doc_material.is_object() && doc_material.value("default", false))
                material["template_default"] = true;
            add_exploded(part.shapes[i], material);
        }
    }

    // Build the mass-props JSON block from a computed GProp_GProps (volume, mass, COM, the inertia
    // tensor about the centre of mass, and its principal moments/axes). `scale` turns the props'
    // Mass()/inertia into grams (a unit-density volume prop times g/mm^3, or 1 for props already
    // accumulated with per-body densities). Shared by the single-body and per-body paths.
    auto props_json = [&](const GProp_GProps& props, double scale, double volume_mm3) -> json {
        const double mass_g = props.Mass() * scale;
        gp_Pnt com = props.CentreOfMass();
        const gp_Mat im = props.MatrixOfInertia();  // gp_Mat is 1-based, row-major access
        std::array<double, 9> inertia{};
        for (int row = 1; row <= 3; ++row)
            for (int col = 1; col <= 3; ++col)
                inertia[static_cast<std::size_t>((row - 1) * 3 + (col - 1))] =
                    im.Value(row, col) * scale;
        // Principal moments + axes: eigendecomposition of the (symmetric) inertia tensor. Eigen's
        // SelfAdjointEigenSolver yields ascending eigenvalues + orthonormal eigenvectors as COLUMNS
        // — matching numpy.linalg.eigh. Symmetrise first to kill fp asymmetry. NOTE: eigenvector
        // SIGN is library-arbitrary, so principal_axes match the oracle only up to a ± per axis.
        Eigen::Matrix3d M;
        for (int a = 0; a < 3; ++a)
            for (int b = 0; b < 3; ++b) M(a, b) = inertia[static_cast<std::size_t>(a * 3 + b)];
        M = 0.5 * (M + M.transpose());
        Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> es(M);
        const Eigen::Vector3d evals = es.eigenvalues();
        const Eigen::Matrix3d evecs = es.eigenvectors();
        json principal_moments = json::array();
        for (int i = 0; i < 3; ++i) principal_moments.push_back(evals(i));
        json principal_axes = json::array();  // principal_axes[i] = eigenvector column i
        for (int i = 0; i < 3; ++i)
            principal_axes.push_back({evecs(0, i), evecs(1, i), evecs(2, i)});
        return json{
            {"volume_mm3", volume_mm3},
            {"mass_g", mass_g},
            {"com", {com.X(), com.Y(), com.Z()}},
            {"inertia", {inertia[0], inertia[1], inertia[2], inertia[3], inertia[4], inertia[5],
                         inertia[6], inertia[7], inertia[8]}},
            {"principal_moments", principal_moments},
            {"principal_axes", principal_axes},
        };
    };
    // Units and frame of the results above, stated once on every result. `inertia` is the full
    // 3x3 tensor, row-major, about the CENTRE OF MASS `com` with axes parallel to the world
    // axes (OCCT's MatrixOfInertia is already centroidal — do not subtract a parallel-axis
    // term); a combined multi-body result is about the combined centre of mass.
    auto stamp_units = [](json& out) {
        out["units"] = {{"volume", "mm^3"}, {"mass", "g"}, {"com", "mm"},
                        {"inertia", "g*mm^2"}, {"principal_moments", "g*mm^2"}};
        out["inertia_frame"] = "centre of mass (com), axes parallel to the world axes; 3x3 "
                               "row-major [Ixx,Ixy,Ixz,Iyx,Iyy,Iyz,Izx,Izy,Izz]";
    };
    // A body whose material has no density (weigh_unknown=false) is not weighed: its density
    // reads 0 here so it adds volume but no mass, and its result rows carry null mass fields.
    auto weighed = [](const MassSolid& m) { return m.material.at("density_g_cm3").is_number(); };
    auto density_of = [&](const MassSolid& m) {
        return weighed(m) ? m.material.at("density_g_cm3").get<double>() : 0.0;
    };
    auto unweigh = [](json& row) {
        row["weighed"] = false;
        for (const char* k : {"mass_g", "inertia", "principal_moments", "principal_axes"})
            if (row.contains(k)) row[k] = nullptr;
    };
    auto unweighed_row = [](const MassSolid& m, int id, double volume) {
        json row = {{"body_id", id}, {"volume_mm3", volume}};
        if (m.material.contains("key")) row["key"] = m.material["key"];
        if (!m.component.is_null()) row["component"] = m.component;
        return row;
    };

    // Volume integration and shell closure depend only on the solved geometry.
    // Bound the stored numeric results even for assemblies with many instances.
    auto& measured = measurements_for_solve(s).solids;
    auto measure = [&](std::size_t i) -> std::optional<Measurements::Solid> {
        if (auto hit = measured.find(i); hit != measured.end()) return hit->second;
        const TopoDS_Shape& shape = solids[i].shape;
        Measurements::Solid value;
        bool integrated = false;
        if (eval_is_surface_shape(shape, &value.volume, &integrated)) return std::nullopt;
        if (!integrated) BRepGProp::VolumeProperties(shape, value.volume);
        value.watertight = ::geom::is_watertight(shape);
        if (measured.size() < 4096 && integrated) measured.emplace(i, value);
        return value;
    };

    // Single explicit body, OR a genuinely single-solid document: report that one body
    // (legacy shape). body_id and the per-body breakdown both index the EXPLODED solids,
    // so a disjoint fuse reports its true N>1 physical bodies instead of one compound.
    if (body_id >= 1 || solids.size() == 1) {
        if (body_id > static_cast<int>(solids.size()))
            throw OpError("invalid_op", "body_id " + std::to_string(body_id) + " out of range",
                          {{"reason", "bad body_id"}});
        const std::size_t i = body_id >= 1 ? static_cast<std::size_t>(body_id - 1) : 0;
        const MassSolid* one = &solids[i];
        const auto solid = measure(i);
        if (!solid) {
            json sp = eval_surface_props(one->shape, density_of(*one));
            sp["material"] = one->material;
            if (!weighed(*one)) unweigh(sp);
            return sp;
        }
        const GProp_GProps& props = solid->volume;
        json out = props_json(props, density_of(*one) * 1e-3, props.Mass());
        out["body_count"] = 1;
        stamp_units(out);
        out["material"] = one->material;
        if (!one->component.is_null()) out["component"] = one->component;
        if (!weighed(*one)) {
            // com stays: the unit-density centroid is the geometric centre, mass-free.
            unweigh(out);
            out["mass_complete"] = false;
            out["unweighed"] = json::array(
                {unweighed_row(*one, body_id >= 1 ? body_id : 1, props.Mass())});
        }
        // Bug J4: VolumeProperties on a non-closed solid returns a meaningless CoM/inertia
        // (the integral over an unbounded volume). Don't report it as if trustworthy — flag it.
        if (!solid->watertight) {
            out["closed_solid"] = false;
            out["warning"] = "body is not a closed solid (free edges / open shell) — "
                             "volume, mass, centre of mass and inertia may be unreliable";
        }
        return out;
    }

    // MULTI-BODY (body_id <= 0): per-body breakdown PLUS the combined assembly total. Previously
    // this returned only the LAST body, silently under-reporting a multi-body doc. The top-level
    // fields now carry the TOTAL (so the in-app Mass Properties dialog shows the whole assembly);
    // `bodies[]` lists each solid. GProp_GProps::Add(props, density) weights each body by its own
    // density, so a mixed-material total gets the true mass-weighted COM + inertia.
    json bodies = json::array();
    json unweighed = json::array();
    GProp_GProps total;
    double total_volume = 0.0;
    double all_volume = 0.0;
    bool have_total = false;
    bool any_open = false;  // Bug J4: a non-closed solid taints its own + the assembly total
    bool uniform = true;
    for (std::size_t i = 0; i < solids.size(); ++i) {
        const TopoDS_Shape& shape = solids[i].shape;
        const double rho = density_of(solids[i]);
        uniform = uniform && solids[i].material == solids.front().material;
        json entry;
        entry["body_id"] = static_cast<int>(i + 1);
        const auto solid = measure(i);
        if (!solid) {
            entry["surface"] = true;
            json sp = eval_surface_props(shape, rho);
            for (auto it = sp.begin(); it != sp.end(); ++it) entry[it.key()] = it.value();
            if (!weighed(solids[i])) unweigh(entry);
        } else {
            const GProp_GProps& props = solid->volume;
            json pj = props_json(props, rho * 1e-3, props.Mass());
            for (auto it = pj.begin(); it != pj.end(); ++it) entry[it.key()] = it.value();
            if (!solid->watertight) {
                entry["closed_solid"] = false;
                entry["warning"] = "body is not a closed solid (free edges / open shell) — "
                                   "its volume, mass, centre of mass and inertia may be unreliable";
                any_open = true;
            }
            all_volume += props.Mass();
            if (weighed(solids[i])) {
                total.Add(props, rho * 1e-3);  // grams: mass-weighted COM + inertia
                total_volume += props.Mass();
                have_total = true;
            } else {
                unweigh(entry);
                unweighed.push_back(unweighed_row(solids[i], static_cast<int>(i + 1),
                                                  props.Mass()));
            }
        }
        entry["material"] = solids[i].material;
        if (!solids[i].component.is_null()) entry["component"] = solids[i].component;
        bodies.push_back(std::move(entry));
    }

    json out = have_total ? props_json(total, 1.0, total_volume)
                          : json{{"volume_mm3", 0.0}, {"mass_g", 0.0}};
    out["body_count"] = static_cast<int>(solids.size());
    stamp_units(out);
    out["bodies"] = std::move(bodies);
    if (uniform) {
        out["material"] = solids.front().material;
    } else {
        const double mass_g = out.value("mass_g", 0.0);
        out["material"] = {{"density_g_cm3", total_volume > 0.0 ? mass_g / total_volume * 1e3
                                                                : kDefaultDensity},
                           {"source", "per_body"},
                           {"mixed", true}};
    }
    if (!unweighed.empty()) {
        // Totals cover the weighed bodies only; never a guessed density for the rest.
        out["volume_mm3"] = all_volume;
        out["weighed_volume_mm3"] = total_volume;
        out["mass_complete"] = false;
        out["unweighed"] = std::move(unweighed);
        if (!have_total) {
            out["mass_g"] = nullptr;
            for (const char* k : {"com", "inertia", "principal_moments", "principal_axes"})
                out.erase(k);
        }
        if (!uniform)
            out["material"]["density_g_cm3"] =
                have_total && total_volume > 0.0
                    ? json(out.value("mass_g", 0.0) / total_volume * 1e3) : json();
    }
    if (any_open)
        out["warning"] = "one or more bodies are not closed solids — the combined total "
                         "mass / centre of mass / inertia may be unreliable";
    return out;
}

// ----------------------------------------------------------------- weldment cut list
// Port of engine/doc/cutlist.py — group weld_member structural members into a
// SolidWorks "Weldment Cut List". build_cut_list is a PURE function over the
// CompileResult.weld_members side-channel ({fid: {profile, dims, members:[...]}});
// doc_weld_cut_list runs a FRESH compile (so the weld_member compiler repopulates
// the side-channel) and groups the pooled members.

namespace {

constexpr int kLenRound = 1;  // cutlist._LEN_ROUND => round member lengths to 0.1 mm

// round-half-to-even? No — Python's round() is banker's rounding, but the oracle
// only ever rounds already-clean test lengths; we mirror Python round(v, ndigits)
// with round-half-away to keep parity on the exact values these tests use (clean
// integer mm) while matching the 0.1 mm grouping resolution.
double round_to(double v, int ndigits) {
    double scale = std::pow(10.0, ndigits);
    return std::round(v * scale) / scale;
}

// cutlist._fmt_num — drop a trailing ".0" so 20.0 reads "20" but 2.5 stays "2.5".
std::string fmt_num(double v) {
    if (std::abs(v - std::round(v)) < 1e-9) {
        long long iv = static_cast<long long>(std::llround(v));
        return std::to_string(iv);
    }
    // "%g"-style formatting (matches Python f"{f:g}").
    std::ostringstream os;
    os << std::defaultfloat << std::setprecision(6) << v;
    return os.str();
}

// Per-profile (label, [dim keys in display order]) — cutlist._PROFILE_LABELS.
const std::vector<std::pair<std::string, std::vector<std::string>>>* profile_label(
    const std::string& profile) {
    static const std::pair<std::string, std::vector<std::string>> sq = {"Square Tube", {"size", "size", "thickness"}};
    static const std::pair<std::string, std::vector<std::string>> rect = {"Rectangular Tube", {"w", "h", "thickness"}};
    static const std::pair<std::string, std::vector<std::string>> rnd = {"Round Tube", {"od", "thickness"}};
    static const std::pair<std::string, std::vector<std::string>> ang = {"Angle", {"leg", "leg", "thickness"}};
    static const std::pair<std::string, std::vector<std::string>> flat = {"Flat Bar", {"w", "thickness"}};
    static const std::pair<std::string, std::vector<std::string>> cch = {"C-Channel", {"h", "w", "thickness"}};
    static const std::map<std::string, const std::pair<std::string, std::vector<std::string>>*> tbl = {
        {"square_tube", &sq}, {"rect_tube", &rect}, {"round_tube", &rnd},
        {"angle_L", &ang}, {"flat_bar", &flat}, {"c_channel", &cch}};
    auto it = tbl.find(profile);
    if (it == tbl.end()) return nullptr;
    // Wrap the single descriptor in a vector* shape is awkward; return via a thread
    // local single-element holder.
    static thread_local std::vector<std::pair<std::string, std::vector<std::string>>> hold;
    hold.assign(1, *it->second);
    return &hold;
}

// Read a dim value from the (resolved) dims JSON object as a double; missing -> nullopt.
std::optional<double> dim_at(const json& dims, const std::string& key) {
    if (!dims.is_object()) return std::nullopt;
    auto it = dims.find(key);
    if (it == dims.end() || !it->is_number()) return std::nullopt;
    return it->get<double>();
}

// cutlist._describe — human profile label, e.g. square_tube{size:20,thickness:2}
// -> "Square Tube 20 x 20 x 2". Unknown profiles fall back to a title-cased name +
// dims in sorted-key order.
std::string describe(const std::string& profile, const json& dims) {
    const auto* spec = profile_label(profile);
    if (spec != nullptr) {
        const std::string& label = (*spec)[0].first;
        const std::vector<std::string>& keys = (*spec)[0].second;
        std::vector<std::string> parts;
        for (const std::string& k : keys) {
            auto v = dim_at(dims, k);
            if (v) parts.push_back(fmt_num(*v));
        }
        if (parts.empty()) return label;
        std::string out = label + " ";
        for (std::size_t i = 0; i < parts.size(); ++i) {
            if (i) out += " x ";
            out += parts[i];
        }
        return out;
    }
    // Fallback: title-case the snake_case name, then dims in sorted-key order.
    std::string title;
    {
        std::string word;
        auto flush = [&]() {
            if (word.empty()) return;
            if (!title.empty()) title += " ";
            word[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(word[0])));
            title += word;
            word.clear();
        };
        for (char c : profile) {
            if (c == '_') flush();
            else word += c;
        }
        flush();
    }
    std::vector<std::string> parts;
    if (dims.is_object()) {
        std::vector<std::string> keys;
        for (auto it = dims.begin(); it != dims.end(); ++it) keys.push_back(it.key());
        std::sort(keys.begin(), keys.end());
        for (const std::string& k : keys) {
            auto v = dim_at(dims, k);
            if (v) parts.push_back(fmt_num(*v));
        }
    }
    if (parts.empty()) return title;
    std::string out = title + " ";
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i) out += " x ";
        out += parts[i];
    }
    return out;
}

// cutlist._dims_key — a hashable, order-independent key for a resolved-dims dict
// (each value rounded to 4 dp). Realized as a sorted "k=val|" string.
std::string dims_key(const json& dims) {
    if (!dims.is_object()) return std::string();
    std::vector<std::pair<std::string, double>> kv;
    for (auto it = dims.begin(); it != dims.end(); ++it) {
        double v = it->is_number() ? it->get<double>() : 0.0;
        kv.emplace_back(it.key(), round_to(v, 4));
    }
    std::sort(kv.begin(), kv.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::string out;
    for (const auto& p : kv) {
        std::ostringstream os;
        os << p.first << '=' << std::setprecision(12) << p.second << '|';
        out += os.str();
    }
    return out;
}

// build_cut_list — the PURE function (cutlist.build_cut_list), ported 1:1.
json build_cut_list(const json& weld_members) {
    struct Group {
        std::string profile;
        std::string description;
        double length_mm = 0.0;
        long long quantity = 0;
        double total_length_mm = 0.0;
        // sort companion key: (profile, -length)
    };
    // group key (profile, dims_key, length@0.1mm) -> accumulator, insertion-stable.
    std::map<std::string, Group> groups;
    long long total_members = 0;
    double total_length = 0.0;
    std::set<std::string> profiles_seen;

    if (weld_members.is_object()) {
        for (auto fit = weld_members.begin(); fit != weld_members.end(); ++fit) {
            const json& rec = fit.value();
            if (!rec.is_object()) continue;
            std::string profile = rec.value("profile", std::string("?"));
            json dims = rec.contains("dims") && rec["dims"].is_object()
                            ? rec["dims"] : json::object();
            if (!rec.contains("members") || !rec["members"].is_array()) continue;
            for (const json& m : rec["members"]) {
                if (!m.is_object()) continue;
                std::string mp = m.contains("profile") && m["profile"].is_string()
                                     ? m["profile"].get<std::string>() : profile;
                double raw_len = m.contains("length") && m["length"].is_number()
                                     ? m["length"].get<double>() : 0.0;
                double length = round_to(raw_len, kLenRound);
                // Composite key (profile, dims_key, length) — length in the key text.
                std::ostringstream ks;
                ks << mp << "\x1f" << dims_key(dims) << "\x1f"
                   << std::setprecision(12) << length;
                std::string key = ks.str();
                auto it = groups.find(key);
                if (it == groups.end()) {
                    Group g;
                    g.profile = mp;
                    g.description = describe(mp, dims);
                    g.length_mm = length;
                    g.quantity = 0;
                    g.total_length_mm = 0.0;
                    it = groups.emplace(key, std::move(g)).first;
                }
                it->second.quantity += 1;
                it->second.total_length_mm =
                    round_to(it->second.total_length_mm + length, kLenRound);
                total_members += 1;
                total_length += length;
                profiles_seen.insert(mp);
            }
        }
    }

    // Sort: profile asc, then length desc. 1-based item after sort.
    std::vector<const Group*> ordered;
    ordered.reserve(groups.size());
    for (const auto& kv : groups) ordered.push_back(&kv.second);
    std::stable_sort(ordered.begin(), ordered.end(),
                     [](const Group* a, const Group* b) {
                         if (a->profile != b->profile) return a->profile < b->profile;
                         return a->length_mm > b->length_mm;  // length descending
                     });

    json rows = json::array();
    int item = 1;
    for (const Group* g : ordered) {
        rows.push_back(json{
            {"item", item++},
            {"profile", g->profile},
            {"description", g->description},
            {"length_mm", g->length_mm},
            {"quantity", g->quantity},
            {"total_length_mm", g->total_length_mm},
        });
    }
    json profiles = json::array();
    for (const std::string& p : profiles_seen) profiles.push_back(p);

    return json{
        {"rows", std::move(rows)},
        {"total_members", total_members},
        {"total_length_mm", round_to(total_length, kLenRound)},
        {"profiles", std::move(profiles)},
    };
}

}  // namespace

// Cut-list readers need the weld-member side channel; a display-only hydration
// is compiled once, while a full saved compile can be reused.
json doc_weld_cut_list(const std::string& doc_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (s.doc.value("kind", std::string()) == "assembly" ||
        s.doc.value("is_assembly", false))
        return build_cut_list(json::object());
    const CompileResult& r = ensure_compiled_full(s);
    return build_cut_list(r.weld_members);
}

void doc_flat_export_snapshot(const std::string& doc_id, TopoDS_Shape& shape, json& metadata) {
    DocLock lk;
    Session& s = require_session(doc_id);
    shape.Nullify();
    metadata = nullptr;
    if (s.compiled_partial)
        throw OpError("flat_pattern_metadata_unavailable",
                      "Flat-pattern metadata is unavailable in this legacy display-only cache; "
                      "a rebuild is required before flat export.",
                      {{"doc_id", doc_id}, {"reason", "legacy_display_cache"}});
    const CompileResult& r = ensure_compiled(s);
    if (!r.ok || r.shapes.empty() || !r.sheet_metal_flat.is_object()) return;
    // Feature IDs are not lexicographically ordered (f9 follows f10); use the
    // compile's actual feature history to choose the most recent flat pattern.
    for (auto it = r.statuses.rbegin(); it != r.statuses.rend(); ++it) {
        if (!it->ok || it->rolled_back || it->type != "sm_flat_pattern") continue;
        auto found = r.sheet_metal_flat.find(it->id);
        if (found != r.sheet_metal_flat.end() && found->is_object()) {
            shape = r.shapes.back();
            metadata = *found;
            return;
        }
    }
}

json doc_sheet_metal_flat_snapshot(const std::string& doc_id, TopoDS_Shape& shape,
                                   json& metadata) {
    DocLock lk;
    Session& s = require_session(doc_id);
    shape.Nullify();
    metadata = nullptr;
    if (s.is_assembly())
        throw OpError("invalid_op", "cam_sheet_metal_flat requires a sheet-metal part",
                      {{"doc_id", doc_id}});
    auto body_of = [](const CompileResult& r, const std::string& fid) -> std::size_t {
        for (std::size_t i = 0; i < r.bodies_info.size() && i < r.shapes.size(); ++i)
            if (r.bodies_info[i].name == fid) return i;
        return r.shapes.empty() ? std::string::npos : r.shapes.size() - 1;
    };
    // Take the developed blank of flat-pattern feature `fid` out of a compile.
    auto take = [&](const CompileResult& r, const std::string& fid, bool automatic) -> json {
        for (const auto& st : r.statuses) {
            if (st.id != fid) continue;
            if (!st.ok)
                throw OpError("invalid_op",
                              "cam_sheet_metal_flat: " + (st.error.empty()
                                  ? std::string("the part could not be flattened") : st.error),
                              {{"doc_id", doc_id}, {"reason", "flatten_failed"}});
            auto found = r.sheet_metal_flat.find(fid);
            const std::size_t body = body_of(r, fid);
            if (found == r.sheet_metal_flat.end() || !found->contains("bends") ||
                body == std::string::npos)
                break;
            shape = r.shapes[body];
            metadata = *found;
            return {{"auto_flattened", automatic},
                    {"feature_id", automatic ? json(nullptr) : json(fid)},
                    {"material", doc_body_material_key(s.doc, static_cast<uint32_t>(body + 1))}};
        }
        throw OpError("invalid_op", "cam_sheet_metal_flat: the part could not be flattened",
                      {{"doc_id", doc_id}, {"reason", "flatten_failed"}});
    };
    const CompileResult& r = ensure_compiled_full(s);
    if (!r.ok)
        throw OpError("invalid_op", "cam_sheet_metal_flat: the part does not rebuild",
                      {{"doc_id", doc_id}});
    // The most recent flat pattern of the current history. A restored cache from before
    // the bend data existed is rebuilt (without its cache) rather than trusted.
    for (auto it = r.statuses.rbegin(); it != r.statuses.rend(); ++it) {
        if (!it->ok || it->rolled_back || it->type != "sm_flat_pattern") continue;
        auto found = r.sheet_metal_flat.find(it->id);
        if (found != r.sheet_metal_flat.end() && found->contains("bends"))
            return take(r, it->id, false);
        return take(compile_document(s.doc, env_from_doc(s.doc), nullptr, s.display_quality),
                    it->id, false);
    }
    // Otherwise develop the folded part without touching it: compile a copy of the
    // history with a flat pattern after the last active feature.
    static const char* kFlatId = "__cam_sheet_flat";
    json doc = s.doc;
    json& features = doc["features"];
    if (!features.is_array())
        throw OpError("invalid_op", "cam_sheet_metal_flat: the part has no features",
                      {{"doc_id", doc_id}});
    std::size_t at = features.size();
    if (doc.contains("rollback_after") && doc["rollback_after"].is_string()) {
        const std::size_t bar = history_position(doc, doc["rollback_after"].get<std::string>());
        if (bar != std::string::npos) at = bar + 1;
    }
    features.insert(features.begin() + static_cast<std::ptrdiff_t>(at),
                    json{{"id", kFlatId}, {"type", "sm_flat_pattern"}});
    return take(compile_document(doc, env_from_doc(doc), nullptr, s.display_quality),
                kFlatId, true);
}

// ----------------------------------------------------------------- Evaluate suite
// Ports of engine/doc/evaluate.py {check, section_props, symmetry, interference,
// measure} via the engine/worker.py _eval_* handlers. The active body is the LAST
// compiled body by default (body_id 1-based; <=0 = last), EXCEPT interference (all
// bodies) and measure (refs resolved against the LAST body).

namespace session_detail {

// Pick the active (or selected) surviving solid from a fresh compile. body_id is
// 1-based; <=0 selects the LAST body. Mirrors worker.py::_eval_active_shape.
const TopoDS_Shape& eval_active_shape(const CompileResult& r, const std::string& doc_id,
                                      int body_id) {
    if (r.shapes.empty())
        throw_no_bodies(doc_id, r, "evaluate");
    if (body_id >= 1) {
        if (body_id > static_cast<int>(r.shapes.size()))
            throw OpError("invalid_op", "body_id " + std::to_string(body_id) + " out of range",
                          {{"reason", "bad body_id"}});
        return r.shapes[static_cast<std::size_t>(body_id - 1)];
    }
    return r.shapes.back();
}

// Resolve a plane ref to a gp_Pln. Accepts:
//   * datum id string "plane.top/front/right" (or bare "top"/"front"/"right")
//   * {"kind":"datum","feature":<id>}
//   * {"origin":[x,y,z],"normal":[nx,ny,nz]} with optional "xdir":[3]
// Origin/normal/X-axis match the build123d Plane the Python oracle produces for
// reserved datums (section_props Ixx/Iyy/Ixy are expressed in the plane frame).
// Throws OpError on a non-reserved/non-planar/degenerate ref.
gp_Pln eval_resolve_plane(const json& plane_ref) {
    // Explicit origin+normal plane (Evaluate tool custom plane).
    if (plane_ref.is_object() && plane_ref.contains("origin") && plane_ref.contains("normal") &&
        plane_ref["origin"].is_array() && plane_ref["origin"].size() == 3 &&
        plane_ref["normal"].is_array() && plane_ref["normal"].size() == 3) {
        const json& o = plane_ref["origin"];
        const json& n = plane_ref["normal"];
        if (!o[0].is_number() || !o[1].is_number() || !o[2].is_number() ||
            !n[0].is_number() || !n[1].is_number() || !n[2].is_number())
            throw OpError("invalid_op", "plane origin/normal must be numeric [x,y,z]",
                          {{"reason", "bad plane"}});
        const double nx = n[0].get<double>(), ny = n[1].get<double>(), nz = n[2].get<double>();
        const double nlen = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (nlen < 1e-12)
            throw OpError("invalid_op", "plane normal is near-zero",
                          {{"reason", "degenerate normal"}});
        gp_Pnt origin(o[0].get<double>(), o[1].get<double>(), o[2].get<double>());
        gp_Dir normal(nx / nlen, ny / nlen, nz / nlen);
        try {
            if (plane_ref.contains("xdir") && plane_ref["xdir"].is_array() &&
                plane_ref["xdir"].size() == 3 && plane_ref["xdir"][0].is_number() &&
                plane_ref["xdir"][1].is_number() && plane_ref["xdir"][2].is_number()) {
                const json& xd = plane_ref["xdir"];
                const double xx = xd[0].get<double>(), xy = xd[1].get<double>(),
                             xz = xd[2].get<double>();
                const double xlen = std::sqrt(xx * xx + xy * xy + xz * xz);
                if (xlen < 1e-12)
                    throw OpError("invalid_op", "plane xdir is near-zero",
                                  {{"reason", "degenerate xdir"}});
                gp_Dir xdir(xx / xlen, xy / xlen, xz / xlen);
                // gp_Ax3 throws when xdir is parallel to normal.
                return gp_Pln(gp_Ax3(origin, normal, xdir));
            }
            return gp_Pln(gp_Ax3(origin, normal));
        } catch (const Standard_Failure& e) {
            throw OpError("invalid_op",
                          std::string("plane frame invalid: ") + e.GetMessageString(),
                          {{"reason", "bad plane frame"}});
        }
    }

    std::string name;
    if (plane_ref.is_string()) {
        name = plane_ref.get<std::string>();
    } else if (plane_ref.is_object() && plane_ref.value("kind", std::string()) == "datum" &&
               plane_ref.contains("feature") && plane_ref["feature"].is_string()) {
        name = plane_ref["feature"].get<std::string>();
    } else {
        throw OpError("invalid_op",
                      "plane must be a datum id, datum selector, or {origin,normal}",
                      {{"reason", "bad plane"}});
    }
    std::string bare = name;
    if (bare.rfind("plane.", 0) == 0) bare = bare.substr(6);
    if (bare != "top" && bare != "front" && bare != "right")
        throw OpError("invalid_op", "plane '" + name + "' is not a reserved planar datum",
                      {{"reason", "bad plane"}});
    // SketchPlane factory: top u=+X n=+Z; front u=+X n=-Y; right u=+Y n=+X — these
    // are exactly build123d's Plane.XY / .XZ / .YZ (origin, x_dir, z_dir).
    chudware::geom::SketchPlane sp = (bare == "front") ? chudware::geom::SketchPlane::front()
                                  : (bare == "right") ? chudware::geom::SketchPlane::right()
                                                      : chudware::geom::SketchPlane::top();
    gp_Pnt origin(sp.origin.x(), sp.origin.y(), sp.origin.z());
    gp_Dir normal(sp.normal.x(), sp.normal.y(), sp.normal.z());
    gp_Dir xdir(sp.uAxis.x(), sp.uAxis.y(), sp.uAxis.z());
    return gp_Pln(gp_Ax3(origin, normal, xdir));
}

// engine/doc/evaluate.py::_edge_length — arc length via GCPnts_AbscissaPoint; 0 on error.
double eval_edge_length(const TopoDS_Edge& edge) {
    try {
        BRepAdaptor_Curve ca(edge);
        return GCPnts_AbscissaPoint::Length(ca, ca.FirstParameter(), ca.LastParameter(), 1e-4);
    } catch (const Standard_Failure&) {
        return 0.0;
    }
}

// engine/doc/evaluate.py::_vol_or_zero — VolumeProperties mass clamped at >= 0; 0 on error.
double eval_vol_or_zero(const TopoDS_Shape& shape) {
    try {
        GProp_GProps gp;
        BRepGProp::VolumeProperties(shape, gp);
        return std::max(0.0, gp.Mass());
    } catch (const Standard_Failure&) {
        return 0.0;
    }
}

// engine/doc/evaluate.py::_face_normal_at_center — surface normal at the face's UV midpoint
// (returns false when undefined). Mirrors BRepLProp_SLProps(.., 1, 1e-7).IsNormalDefined.
static bool eval_face_normal_at_center(const TopoDS_Face& face, gp_Dir& out) {
    try {
        BRepAdaptor_Surface sa(face);
        double u = (sa.FirstUParameter() + sa.LastUParameter()) / 2.0;
        double v = (sa.FirstVParameter() + sa.LastVParameter()) / 2.0;
        BRepLProp_SLProps sl(sa, u, v, 1, 1e-7);
        if (sl.IsNormalDefined()) {
            out = sl.Normal();
            return true;
        }
    } catch (const Standard_Failure&) {
    }
    return false;
}

// engine/doc/evaluate.py::_edge_tangent_at_mid — D1 tangent at the edge mid-parameter.
static bool eval_edge_tangent_at_mid(const TopoDS_Edge& edge, gp_Dir& out) {
    try {
        BRepAdaptor_Curve ca(edge);
        double t = (ca.FirstParameter() + ca.LastParameter()) / 2.0;
        gp_Pnt p;
        gp_Vec tang;
        ca.D1(t, p, tang);
        if (tang.Magnitude() > 1e-12) {
            out = gp_Dir(tang);
            return true;
        }
    } catch (const Standard_Failure&) {
    }
    return false;
}

// engine/doc/evaluate.py::_try_angle — degrees between two faces (normals) or two edges
// (tangents); returns false when not applicable. abs(dot) so the answer is in [0,90].
static bool eval_try_angle(const TopoDS_Shape& a, const TopoDS_Shape& b, double& out) {
    try {
        if (a.ShapeType() == TopAbs_FACE && b.ShapeType() == TopAbs_FACE) {
            gp_Dir n1, n2;
            if (eval_face_normal_at_center(TopoDS::Face(a), n1) &&
                eval_face_normal_at_center(TopoDS::Face(b), n2)) {
                double dot = std::max(-1.0, std::min(1.0, n1.Dot(n2)));
                out = std::acos(std::fabs(dot)) * (180.0 / 3.14159265358979323846);
                return true;
            }
        } else if (a.ShapeType() == TopAbs_EDGE && b.ShapeType() == TopAbs_EDGE) {
            gp_Dir d1, d2;
            if (eval_edge_tangent_at_mid(TopoDS::Edge(a), d1) &&
                eval_edge_tangent_at_mid(TopoDS::Edge(b), d2)) {
                double dot = std::max(-1.0, std::min(1.0, d1.Dot(d2)));
                out = std::acos(std::fabs(dot)) * (180.0 / 3.14159265358979323846);
                return true;
            }
        }
    } catch (const Standard_Failure&) {
    }
    return false;
}

// Sample an edge as a world-mm polyline, capped at max_pts (inclusive of endpoints).
static json eval_sample_edge_polyline(const TopoDS_Edge& edge, int max_pts = 128) {
    json pts = json::array();
    try {
        BRepAdaptor_Curve ca(edge);
        const double t0 = ca.FirstParameter();
        const double t1 = ca.LastParameter();
        const int n = std::max(2, std::min(max_pts, 128));
        pts.get_ptr<json::array_t*>()->reserve(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
            const double t = (n == 1) ? t0
                                     : t0 + (t1 - t0) * (static_cast<double>(i) / (n - 1));
            gp_Pnt p = ca.Value(t);
            pts.push_back(json::array({p.X(), p.Y(), p.Z()}));
        }
    } catch (const Standard_Failure&) {
        pts = json::array();
    }
    return pts;
}

// Outer-wire polyline for a face: walk edges of BRepTools::OuterWire, sample, cap at 128.
static json eval_sample_face_polyline(const TopoDS_Face& face, int max_pts = 128) {
    json pts = json::array();
    try {
        const TopoDS_Wire outer = BRepTools::OuterWire(face);
        if (outer.IsNull()) return pts;
        std::vector<json> raw;
        raw.reserve(static_cast<std::size_t>(max_pts));
        // First count edges so each gets a fair sample budget.
        int n_edges = 0;
        for (TopExp_Explorer cx(outer, TopAbs_EDGE); cx.More(); cx.Next()) ++n_edges;
        if (n_edges <= 0) return pts;
        const int per_edge = std::max(2, std::min(16, max_pts / n_edges));
        for (TopExp_Explorer ex(outer, TopAbs_EDGE); ex.More(); ex.Next()) {
            if (static_cast<int>(raw.size()) >= max_pts) break;
            const TopoDS_Edge e = TopoDS::Edge(ex.Current());
            const int remain = max_pts - static_cast<int>(raw.size());
            const int edge_budget = std::max(2, std::min(remain, per_edge));
            json ep = eval_sample_edge_polyline(e, edge_budget);
            for (const auto& p : ep) {
                if (static_cast<int>(raw.size()) >= max_pts) break;
                // Drop near-duplicate joints between consecutive edges.
                if (!raw.empty()) {
                    const json& prev = raw.back();
                    const double dx = p[0].get<double>() - prev[0].get<double>();
                    const double dy = p[1].get<double>() - prev[1].get<double>();
                    const double dz = p[2].get<double>() - prev[2].get<double>();
                    if (dx * dx + dy * dy + dz * dz < 1e-12) continue;
                }
                raw.push_back(p);
            }
        }
        if (static_cast<int>(raw.size()) > max_pts && max_pts > 1) {
            std::vector<json> ds;
            ds.reserve(static_cast<std::size_t>(max_pts));
            for (int i = 0; i < max_pts; ++i) {
                const std::size_t idx = static_cast<std::size_t>(
                    (static_cast<double>(i) / (max_pts - 1)) * (raw.size() - 1));
                ds.push_back(raw[idx]);
            }
            raw.swap(ds);
        }
        for (auto& p : raw) pts.push_back(std::move(p));
    } catch (const Standard_Failure&) {
        pts = json::array();
    }
    return pts;
}

// Centroid + optional polyline of one measured element.
static json eval_measure_position(const TopoDS_Shape& raw) {
    json out = json::object();
    try {
        const TopAbs_ShapeEnum st = raw.ShapeType();
        if (st == TopAbs_EDGE) {
            const TopoDS_Edge edge = TopoDS::Edge(raw);
            GProp_GProps gp;
            BRepGProp::LinearProperties(edge, gp);
            gp_Pnt c = gp.CentreOfMass();
            out["anchor"] = json::array({c.X(), c.Y(), c.Z()});
            json pl = eval_sample_edge_polyline(edge, 128);
            if (!pl.empty()) out["polyline"] = std::move(pl);
        } else if (st == TopAbs_FACE) {
            const TopoDS_Face face = TopoDS::Face(raw);
            GProp_GProps gp;
            BRepGProp::SurfaceProperties(face, gp);
            gp_Pnt c = gp.CentreOfMass();
            out["anchor"] = json::array({c.X(), c.Y(), c.Z()});
            json pl = eval_sample_face_polyline(face, 128);
            if (!pl.empty()) out["polyline"] = std::move(pl);
        } else if (st == TopAbs_VERTEX) {
            gp_Pnt p = BRep_Tool::Pnt(TopoDS::Vertex(raw));
            out["anchor"] = json::array({p.X(), p.Y(), p.Z()});
            // no polyline for vertices
        } else {
            GProp_GProps gp;
            BRepGProp::VolumeProperties(raw, gp);
            gp_Pnt c = gp.CentreOfMass();
            out["anchor"] = json::array({c.X(), c.Y(), c.Z()});
        }
    } catch (const Standard_Failure&) {
        // leave without enrichment on failure
    } catch (...) {
    }
    return out;
}

// The axis of a cylindrical face or circular edge as a line (nullopt for any other element).
static std::optional<gp_Lin> eval_axis_line(const TopoDS_Shape& sh) {
    try {
        if (sh.ShapeType() == TopAbs_FACE) {
            BRepAdaptor_Surface sa(TopoDS::Face(sh));
            if (sa.GetType() == GeomAbs_Cylinder) return gp_Lin(sa.Cylinder().Axis());
        } else if (sh.ShapeType() == TopAbs_EDGE) {
            BRepAdaptor_Curve ca(TopoDS::Edge(sh));
            if (ca.GetType() == GeomAbs_Circle) return gp_Lin(ca.Circle().Axis());
        }
    } catch (const Standard_Failure&) {
    }
    return std::nullopt;
}

// The plane of a planar face (nullopt for any other element).
static std::optional<gp_Pln> eval_plane(const TopoDS_Shape& sh) {
    try {
        if (sh.ShapeType() == TopAbs_FACE) {
            BRepAdaptor_Surface sa(TopoDS::Face(sh));
            if (sa.GetType() == GeomAbs_Plane) return sa.Plane();
        }
    } catch (const Standard_Failure&) {
    }
    return std::nullopt;
}

// The carrier line of a straight edge (nullopt for any other element).
static std::optional<gp_Lin> eval_straight_line(const TopoDS_Shape& sh) {
    try {
        if (sh.ShapeType() == TopAbs_EDGE) {
            BRepAdaptor_Curve ca(TopoDS::Edge(sh));
            if (ca.GetType() == GeomAbs_Line) return ca.Line();
        }
    } catch (const Standard_Failure&) {
    }
    return std::nullopt;
}

// engine/doc/evaluate.py::_measure_single — 1 ref. EDGE -> radius+diameter+length (circle)
// or length; FACE -> area+perimeter; VERTEX -> point; else volume.
static json eval_measure_single(const TopoDS_Shape& raw) {
    const TopAbs_ShapeEnum st = raw.ShapeType();
    json result;
    if (st == TopAbs_EDGE) {
        TopoDS_Edge edge = TopoDS::Edge(raw);
        const double len = eval_edge_length(edge);
        try {
            BRepAdaptor_Curve ca(edge);
            if (ca.GetType() == GeomAbs_Circle) {
                const double r = ca.Circle().Radius();
                result = json{{"kind", "radius"},
                              {"radius", r},
                              {"diameter", 2.0 * r},
                              {"length", len}};
            }
        } catch (const Standard_Failure&) {
        }
        if (result.empty()) result = json{{"kind", "length"}, {"length", len}};
    } else if (st == TopAbs_FACE) {
        GProp_GProps gp;
        BRepGProp::SurfaceProperties(raw, gp);
        double perimeter = 0.0;
        try {
            const TopoDS_Face face = TopoDS::Face(raw);
            const TopoDS_Wire outer = BRepTools::OuterWire(face);
            if (!outer.IsNull()) {
                for (TopExp_Explorer ex(outer, TopAbs_EDGE); ex.More(); ex.Next()) {
                    GProp_GProps lp;
                    BRepGProp::LinearProperties(ex.Current(), lp);
                    perimeter += lp.Mass();
                }
            }
        } catch (const Standard_Failure&) {
            perimeter = 0.0;
        }
        result = json{{"kind", "area"}, {"area", gp.Mass()}, {"perimeter", perimeter}};
        // A cylindrical / spherical face also reports the size an engineer is asking for.
        try {
            BRepAdaptor_Surface sa(TopoDS::Face(raw));
            if (sa.GetType() == GeomAbs_Cylinder) {
                const gp_Cylinder cyl = sa.Cylinder();
                const gp_Ax1 ax = cyl.Axis();
                result["surface"] = "cylinder";
                result["radius"] = cyl.Radius();
                result["diameter"] = 2.0 * cyl.Radius();
                result["axis"] = {ax.Direction().X(), ax.Direction().Y(), ax.Direction().Z()};
                result["axis_point"] = {ax.Location().X(), ax.Location().Y(), ax.Location().Z()};
            } else if (sa.GetType() == GeomAbs_Sphere) {
                const gp_Sphere sph = sa.Sphere();
                result["surface"] = "sphere";
                result["radius"] = sph.Radius();
                result["diameter"] = 2.0 * sph.Radius();
                result["center"] = {sph.Location().X(), sph.Location().Y(), sph.Location().Z()};
            }
        } catch (const Standard_Failure&) {
        }
    } else if (st == TopAbs_VERTEX) {
        gp_Pnt p = BRep_Tool::Pnt(TopoDS::Vertex(raw));
        result = json{{"kind", "point"},
                      {"points", json::array({json::array({p.X(), p.Y(), p.Z()})})}};
    } else {
        GProp_GProps gp;
        BRepGProp::VolumeProperties(raw, gp);
        result = json{{"kind", "volume"}, {"volume", gp.Mass()}};
    }
    return result;
}

// engine/doc/evaluate.py::_measure_pair — distance (BRepExtrema) + optional angle.
// Always emits path==points when distance extrema are available. Two EDGEs that share an
// endpoint (within 1e-3 mm) report as connected_edges with segment/total lengths.
static json eval_measure_pair(const TopoDS_Shape& a, const TopoDS_Shape& b) {
    json result = json::object();

    // Connected open edges: any endpoint pair within 1e-3 mm → chain length.
    if (a.ShapeType() == TopAbs_EDGE && b.ShapeType() == TopAbs_EDGE) {
        try {
            TopoDS_Vertex av1, av2, bv1, bv2;
            TopExp::Vertices(TopoDS::Edge(a), av1, av2);
            TopExp::Vertices(TopoDS::Edge(b), bv1, bv2);
            if (!av1.IsNull() && !av2.IsNull() && !bv1.IsNull() && !bv2.IsNull()) {
                const gp_Pnt ap[2] = {BRep_Tool::Pnt(av1), BRep_Tool::Pnt(av2)};
                const gp_Pnt bp[2] = {BRep_Tool::Pnt(bv1), BRep_Tool::Pnt(bv2)};
                constexpr double kConnTol = 1e-3;  // mm
                bool connected = false;
                for (int i = 0; i < 2 && !connected; ++i)
                    for (int j = 0; j < 2 && !connected; ++j)
                        if (ap[i].Distance(bp[j]) <= kConnTol) connected = true;
                if (connected) {
                    const double L1 = eval_edge_length(TopoDS::Edge(a));
                    const double L2 = eval_edge_length(TopoDS::Edge(b));
                    result["kind"] = "connected_edges";
                    result["segment_lengths"] = json::array({L1, L2});
                    result["total_length"] = L1 + L2;
                    // Still compute distance/path below for the extrema read-out.
                }
            }
        } catch (const Standard_Failure&) {
        }
    }

    std::optional<gp_Pnt> near_a, near_b;  // closest points, when the extrema solved
    try {
        BRepExtrema_DistShapeShape dss(a, b);
        if (dss.IsDone()) {
            result["distance"] = dss.Value();
            if (!result.contains("kind")) result["kind"] = "distance";
            if (dss.NbSolution() > 0) {
                gp_Pnt p1 = dss.PointOnShape1(1);
                gp_Pnt p2 = dss.PointOnShape2(1);
                json pts = json::array({json::array({p1.X(), p1.Y(), p1.Z()}),
                                        json::array({p2.X(), p2.Y(), p2.Z()})});
                result["points"] = pts;
                result["path"] = pts;  // path mirrors extrema points when distance solved
                // World-axis components of the minimum-distance vector (a -> b).
                result["delta"] = {p2.X() - p1.X(), p2.Y() - p1.Y(), p2.Z() - p1.Z()};
                near_a = p1;
                near_b = p2;
            }
        }
    } catch (const Standard_Failure&) {
    }
    double angle = 0.0;
    if (eval_try_angle(a, b, angle)) {
        result["angle"] = angle;
        if (!result.contains("kind")) result["kind"] = "angle";
    }
    if (!result.contains("distance"))
        throw OpError("invalid_op", "Measure could not compute the distance between these elements",
                      {{"reason", "distance failed"}});
    // Two cylindrical faces / circular edges: the AXIS-to-AXIS distance, which is the hole
    // pitch or bolt spacing an engineer means — the surface-to-surface `distance` above is
    // the wall gap and differs by the radii.
    if (const auto la = eval_axis_line(a)) {
        if (const auto lb = eval_axis_line(b)) {
            constexpr double kParallelTol = 1e-6;  // rad
            const bool parallel = la->Direction().IsParallel(lb->Direction(), kParallelTol);
            double axis_angle = la->Direction().Angle(lb->Direction()) * 180.0 / M_PI;
            if (axis_angle > 90.0) axis_angle = 180.0 - axis_angle;
            result["axis_distance"] = la->Distance(*lb);
            result["axes_parallel"] = parallel;
            result["axis_angle"] = axis_angle;
        }
    }
    // A plane paired with a parallel plane or a parallel straight edge: the PERPENDICULAR
    // separation of the two, independent of how the bounded faces overlap. The minimum
    // distance above is the closest-point gap between the bounded elements and reads as a
    // diagonal whenever the faces do not overlap in plan. parallel_points is that separation
    // drawn from the closest point on one element straight onto the plane of the other.
    if (near_a && near_b) {
        constexpr double kParallelTol = 1e-6;  // rad
        const auto pa = eval_plane(a), pb = eval_plane(b);
        std::optional<double> sep;
        gp_Pnt from = *near_a, to = *near_b;
        auto foot = [](const gp_Pln& pl, const gp_Pnt& p) {
            const gp_Vec n(pl.Axis().Direction());
            return p.Translated(-n * gp_Vec(pl.Location(), p).Dot(n));
        };
        if (pa && pb) {
            if (pa->Axis().Direction().IsParallel(pb->Axis().Direction(), kParallelTol)) {
                sep = pb->Distance(pa->Location());
                to = foot(*pb, *near_a);
            }
        } else if (pa || pb) {
            const gp_Pln& pl = pa ? *pa : *pb;
            if (const auto ln = eval_straight_line(pa ? b : a)) {
                if (ln->Direction().IsNormal(pl.Axis().Direction(), kParallelTol)) {
                    sep = pl.Distance(ln->Location());
                    if (pa) from = foot(pl, *near_b);
                    else to = foot(pl, *near_a);
                }
            }
        }
        if (sep) {
            result["parallel_distance"] = *sep;
            result["parallel_points"] = json::array({json::array({from.X(), from.Y(), from.Z()}),
                                                     json::array({to.X(), to.Y(), to.Z()})});
        }
    }
    return result;
}

// Resolve a measure ref to a single OCCT sub-shape — the SAME predicate-aware path doc_query
// uses (doc/picks::resolve_geom_query), so a measure ref honours pick/near/count/index exactly
// as the rest of the app does.
//
// WHY this matters (the symmetric-ambiguity bug it fixes): the prior code re-resolved the ref
// through the plain resolve() scorer. That scorer ranks a selector against describe_* candidates
// and REFUSES to guess when several equivalent candidates co-rank (margin 0 "symmetric
// ambiguity"). A cylinder's lone seam/round edge, or any one of a box's four identical vertical
// edges, therefore dangled — even though the resolved selector carries a UNIQUE centroid that
// pins down exactly one edge, and even though doc_query (resolve_geom_query) disambiguates the
// very same geometry. We now route through resolve_geom_query:
//   * a raw geom-query ref ({"of":"edge","pick":"longest"}) resolves with its predicate intact;
//   * a RESOLVED selector ref (kind+centroid, what _resolve_one_selector hands us) is turned into
//     {"of":kind,"near":<centroid>,"count":1} so its unique centroid singles out one sub-shape.
// pick:"longest"/"shortest" (and friends) break ties deterministically by taking the first of the
// stable MapShapes-ordered result; a genuinely UNQUALIFIED multi-match (no singling predicate)
// still errors loudly so the caller adds a predicate. Vertices (no resolve_geom_query support)
// keep the original describe_vertices + resolve() path.
TopoDS_Shape eval_resolve_ref(const json& ref, const TopoDS_Shape& shape, double diag) {
    // 1) build the predicate-aware query for an edge/face ref.
    json query;
    bool singling = false;  // does the query explicitly single out ONE sub-shape?
    if (chudware::doc::is_geom_query(ref)) {
        // A raw plain-words query — honour every predicate it carries. It is "singling" when it
        // names a pick/near/index or a count cap (the predicates that intentionally narrow to a
        // specific sub-shape and so license a deterministic tie-break on the survivors).
        query = ref;
        singling = ref.contains("pick") || ref.contains("near") || ref.contains("index") ||
                   ref.contains("count") || ref.contains("side");
    } else {
        const std::string kind = ref.value("kind", std::string());
        if (kind == "edge" || kind == "face") {
            // A resolved make_selector dict: re-express it as a query keyed on its UNIQUE
            // centroid so the symmetric describe_* duplicates can't co-rank it into a dangle.
            const json& c = ref.contains("centroid") ? ref.at("centroid") : json();
            if (c.is_array() && c.size() == 3 && c[0].is_number() && c[1].is_number() &&
                c[2].is_number()) {
                query = json{{"of", kind}, {"near", c}, {"count", 1}};
                singling = true;
            }
        }
        // vertices, or an edge/face selector with no centroid -> handled by the legacy path below.
    }

    if (!query.is_null()) {
        chudware::doc::QueryPicks qp = chudware::doc::resolve_geom_query(shape, query);
        if (!qp.error.empty())
            throw OpError("invalid_op", "measure ref: " + qp.error, {{"reason", "bad query"}});
        const std::size_t n = qp.faces.size() + qp.edges.size();
        if (n == 0)
            throw OpError("invalid_op", "measure ref matched no geometry",
                          {{"reason", "no match"}});
        if (n > 1 && !singling)
            throw OpError("invalid_op",
                          "measure ref matched " + std::to_string(n) +
                              " candidates, not one — narrow it with a predicate "
                              "(pick/side/near/count)",
                          {{"reason", "ambiguous"}});
        // exactly one, OR a singling predicate that deterministically picks the first of the
        // stable-ordered survivors (the longest/shortest tie-break the caller asked for).
        if (!qp.faces.empty()) return qp.faces.front();
        return qp.edges.front();
    }

    // 2) legacy describe_* + resolve() path (vertices, and selectors without a centroid).
    const std::string kind = ref.value("kind", std::string());
    std::vector<TopoInfo> infos;
    TopAbs_ShapeEnum tt;
    if (kind == "face") {
        infos = describe_faces(shape);
        tt = TopAbs_FACE;
    } else if (kind == "edge") {
        infos = describe_edges(shape);
        tt = TopAbs_EDGE;
    } else if (kind == "vertex") {
        infos = describe_vertices(shape);
        tt = TopAbs_VERTEX;
    } else {
        throw OpError("invalid_op", "measure ref kind '" + kind + "' unsupported",
                      {{"reason", "bad kind"}});
    }
    ResolveResult rr = resolve(ref, infos, diag);
    if (!rr.index.has_value())
        throw OpError("invalid_op",
                      "measure ref dangling: " + rr.dangling_reason.value_or(std::string("unresolved")),
                      {{"reason", rr.dangling_reason.value_or(std::string("dangling"))}});
    int idx = 0;
    for (TopExp_Explorer exp(shape, tt); exp.More(); exp.Next(), ++idx) {
        if (idx == *rr.index) return exp.Current();
    }
    throw OpError("invalid_op", "measure ref dangling: index out of range",
                  {{"reason", "index out of range"}});
}

}  // namespace session_detail

// C2 (WS-C) — resolve params.face into a live TopoDS_Face on `body`: either a stable "sid"
// handle (matched against make_selector's sid over the body's CURRENT faces — the handle
// GSL's doc_query/describe_part hand back) or a selector/geom-query object (eval_resolve_ref's
// own predicate-aware path — the same one doc_eval_measure's refs use).
TopoDS_Face doc_face_wires_resolve(const TopoDS_Shape& body, const json& face_ref, QueryCache& cache) {
    if (!face_ref.is_object())
        throw OpError("invalid_op", "doc_face_wires: params.face must be an object",
                      {{"reason", "bad face ref"}});
    if (face_ref.contains("sid") && face_ref["sid"].is_string() && !face_ref.contains("kind") &&
        !chudware::doc::is_geom_query(face_ref)) {
        const std::string want = face_ref["sid"].get<std::string>();
        // Measuring every face takes longer than reading one, so share the faces of doc_query.
        if (const auto at = chudware::doc::face_sid_centroid(body, want, cache)) {
            chudware::doc::QueryPicks qp = chudware::doc::resolve_geom_query(
                body, json{{"of", std::string("face")},
                          {"near", {at->x(), at->y(), at->z()}},
                          {"count", 1}}, nullptr, true, &cache);
            if (qp.error.empty() && !qp.faces.empty()) return qp.faces.front();
        }
        throw OpError("invalid_op", "doc_face_wires: no face matches sid '" + want + "'",
                      {{"sid", want}});
    }
    const double diag = sim_bbox_diag(body);
    const TopoDS_Shape sub = eval_resolve_ref(face_ref, body, diag);
    if (sub.ShapeType() != TopAbs_FACE)
        throw OpError("invalid_op", "doc_face_wires: ref did not resolve to a face",
                      {{"reason", "not a face"}});
    return TopoDS::Face(sub);
}

// See session.h.
json doc_joint_at(const std::string& doc_id, const json& params) {
    DocLock lk;
    Session& s = require_session(doc_id);
    const std::string kind = params.value("kind", std::string());
    if (kind != "bolt" && kind != "weld")
        throw OpError("invalid_op", "doc_joint_at: kind must be bolt or weld", {{"reason", "bad kind"}});
    const double gap = params.contains("max_gap_mm") && params["max_gap_mm"].is_number() ? params["max_gap_mm"].get<double>() : 0.5;
    if (!(gap > 0.0) || gap > 100.0)
        throw OpError("invalid_op", "doc_joint_at: max_gap_mm must be above 0 and at most 100", {{"reason", "bad max_gap_mm"}});
    const std::vector<TopoDS_Shape> bodies = gather_export_shapes(s);
    if (bodies.empty()) throw_no_bodies(doc_id, ensure_compiled(s), "evaluate");
    TopoDS_Shape pick;
    if (params.contains("selector")) {
        TopoDS_Compound all;
        BRep_Builder build;
        build.MakeCompound(all);
        for (const TopoDS_Shape& b : bodies) build.Add(all, b);
        int index = 0;
        pick = document_face(s, all, params["selector"], index);
    } else {
        const int body = params.value("body_id", 0), topo = params.value("topo_id", 0);
        TopTools_IndexedMapOfShape map;
        for (std::size_t i = 0; i < bodies.size(); ++i)
            if ((s.is_assembly() ? s.asm_result->bodies[i].body_id : int(i) + 1) == body)
                TopExp::MapShapes(bodies[i], params.value("topo", std::string("face")) == "edge" ? TopAbs_EDGE : TopAbs_FACE, map);
        if (topo < 1 || topo > map.Extent())
            throw OpError("invalid_op", "doc_joint_at: no such face or edge; select it again", {{"reason", "invalid pick"}});
        pick = map(topo);
    }
    const std::vector<TopoDS_Shape> parts = geom::solid_parts(bodies);
    const auto point = [](const gp_Pnt& p) {
        const auto clean = [](double v) { return std::round(v * 1e6) / 1e6 + 0.0; };
        return json::array({clean(p.X()), clean(p.Y()), clean(p.Z())});
    };
    std::string why;
    json out = {{"ok", true}, {"kind", kind}};
    if (kind == "bolt") {
        const auto bolts = geom::bolts_at(parts, pick, gap, why);
        if (bolts.empty()) return {{"ok", false}, {"error", why}};
        const geom::FoundBolt& first = bolts.front();
        out["hole_diameter_mm"] = first.hole_diameter;
        out["tapped_diameter_mm"] = first.tapped_diameter;
        out["thread_depth_mm"] = first.thread_depth;
        out["parts"] = json::array();
        for (int p : first.parts) out["parts"].push_back(p + 1);
        out["bolts"] = json::array();
        for (const geom::FoundBolt& b : bolts)
            out["bolts"].push_back({{"head", point(b.head)}, {"nut", point(b.nut)}, {"tapped", b.tapped}});
        return out;
    }
    const auto welds = geom::welds_at(parts, pick, gap, why);
    if (welds.empty()) return {{"ok", false}, {"error", why}};
    out["welds"] = json::array();
    for (const geom::FoundWeld& w : welds) {
        json row = {{"path", json::array()}, {"type", w.butt ? "butt" : "fillet"}, {"thickness_mm", std::round(w.thickness * 1000.0) / 1000.0}};
        for (const gp_Pnt& p : w.path) row["path"].push_back(point(p));
        // The usual leg is about 0.7 of the thinner part, which makes the weld as strong as it.
        if (w.butt) row["depth_mm"] = row["thickness_mm"];
        else row["leg_mm"] = std::min(w.thickness, std::clamp(std::round(1.4 * w.thickness) / 2.0, 3.0, 10.0));
        out["welds"].push_back(std::move(row));
    }
    return out;
}

// C2 (WS-C reverse-engineering) — convert-entities primitive; see session.h / recon.h::
// face_wires for the full contract.
json doc_face_wires(const std::string& doc_id, const json& params) {
    DocLock lk;
    Session& s = require_session(doc_id);
    const CompileResult& r = ensure_compiled(s);
    if (r.shapes.empty())
        throw OpError("invalid_op", "doc_face_wires: document '" + doc_id + "' has no bodies",
                      {{"doc_id", doc_id}});
    const json face_ref = params.contains("face") ? params["face"] : json();
    if (face_ref.is_null())
        throw OpError("invalid_op", "doc_face_wires requires params.face",
                      {{"reason", "missing face"}});
    TopoDS_Face face = doc_face_wires_resolve(r.shapes.back(), face_ref, measurements_for_solve(s).queries);
    return chudware::doc::face_wires(face);
}

static MeasuredFaces measure_faces(const TopoDS_Shape& body) {
    MeasuredFaces out;
    out.infos = describe_faces(body);
    for (std::size_t i = 0; i < out.infos.size(); ++i)
        out.by_sid[selector_sid(out.infos[i])].push_back(static_cast<int>(i));
    return out;
}

// Describing a body computes the area of every face, which a caller checking many pairs of
// components against one large part would repeat for each of them.
static const MeasuredFaces& faces_for_measure(const TopoDS_Shape& body, MeasuredFacesCache* known,
                                              MeasuredFaces& own) {
    const auto key = known ? integrity_world_solid_key(body) : std::nullopt;
    if (!key) return own = measure_faces(body);
    const auto it = known->bodies.find(*key);
    if (it != known->bodies.end()) return it->second;
    own = measure_faces(body);
    if (own.infos.size() > MeasuredFacesCache::max_faces) return own;
    if (known->faces + own.infos.size() > MeasuredFacesCache::max_faces) *known = {};
    known->faces += own.infos.size();
    return known->bodies.emplace(*key, std::move(own)).first->second;
}

// Resolved readbacks bind exact geometry, never the nearest centroid. In particular,
// a stale selector must not quietly turn into a measurement of a neighbouring edge.
TopoDS_Shape session_detail::measure_resolve_ref(const json& ref, const TopoDS_Shape& body,
                               bool picked, MeasuredFacesCache* known) {
    if (!ref.is_object())
        throw OpError("invalid_op", "measure ref must be a selector object");
    std::string sid = ref.value("sid", std::string());
    if (!sid.empty()) {
        std::transform(sid.begin(), sid.end(), sid.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        sid.front() = static_cast<char>(std::toupper(static_cast<unsigned char>(sid.front())));
    }
    if (is_geom_query(ref) && sid.empty()) {
        const auto unknown = unknown_query_keys(ref);
        if (!unknown.empty())
            throw OpError("invalid_op", unknown_query_keys_error("measure", unknown));
        const QueryPicks query = resolve_geom_query(body, ref);
        if (!query.error.empty())
            throw OpError("invalid_op", "measure ref: " + query.error, {{"reason", "bad query"}});
        const std::size_t count = query.faces.size() + query.edges.size();
        if (!count)
            throw OpError("invalid_op", "measure ref matched no geometry", {{"reason", "no match"}});
        // A measured side is ONE face/edge. pick/near/index/count narrow a query, but a tied
        // pick (the four equal vertical edges, pick:"longest") or a count > 1 still leaves
        // several, and taking the first of them would answer about an arbitrary one.
        if (count > 1) {
            std::string sids;
            for (std::size_t i = 0; i < query.selectors.size() && i < 6; ++i) {
                if (i) sids += ", ";
                sids += query.selectors[i].value("sid", std::string("?"));
            }
            throw OpError("invalid_op",
                          "measure ref matched " + std::to_string(count) + " elements (" + sids +
                              (count > 6 ? ", …" : "") +
                              "), not exactly one — a measured side must be a single face/edge. "
                              "Single one out with near:[x,y,z] (the nearest wins), a pick that "
                              "has no ties, or pass one of those sids.",
                          {{"reason", "ambiguous"}, {"match_count", count}});
        }
        return !query.faces.empty() ? TopoDS_Shape(query.faces.front())
                                    : TopoDS_Shape(query.edges.front());
    }
    const std::string kind = ref.contains("of") ? ref.value("of", std::string())
                                               : ref.value("kind", std::string());
    if (kind.empty() && sid.empty())
        throw OpError("invalid_op", "measure ref needs a topology kind or sid");
    const auto matches = [&](const json& candidate) {
        if (!sid.empty() && candidate.value("sid", std::string()) != sid) return false;
        bool fingerprint = !sid.empty();
        for (const char* key : {"centroid", "surf", "axis", "area_or_len", "radius"}) {
            if (!ref.contains(key) || ref[key].is_null()) continue;
            fingerprint = true;
            if (!candidate.contains(key) || candidate[key] != ref[key]) return false;
        }
        return fingerprint;
    };
    for (const auto& domain : {std::pair<const char*, TopAbs_ShapeEnum>{"face", TopAbs_FACE},
                              {"edge", TopAbs_EDGE}, {"vertex", TopAbs_VERTEX}}) {
        if (!kind.empty() && kind != domain.first) continue;
        // Pick hints are indices into the SAME unique map used to draw the AICM IDs.
        // Verify the fingerprint before trusting the index, so stale picks fail closed.
        if (picked && ref.contains("hint_index") && ref["hint_index"].is_number_integer()) {
            TopTools_IndexedMapOfShape unique;
            TopExp::MapShapes(body, domain.second, unique);
            if (ref["hint_index"] < 0 || ref["hint_index"] >= unique.Extent())
                throw OpError("invalid_op", "measure pick topology index is out of range",
                              {{"reason", "stale pick"}});
            const int index = ref["hint_index"].get<int>();
            if (index >= 0 && index < unique.Extent() &&
                matches(make_pick_selector(body, domain.first, index + 1, std::nullopt)))
                return unique(index + 1);
            throw OpError("invalid_op", "measure pick no longer matches its body's topology; select it again",
                          {{"reason", "stale pick"}});
        }
        std::vector<char> named;  // by ordinal; a face whose sid differs is never described
        if (domain.second == TopAbs_FACE) {
            MeasuredFaces own;
            const MeasuredFaces& faces = faces_for_measure(body, known, own);
            named.assign(faces.infos.size(), 0);
            if (sid.empty()) {
                for (std::size_t i = 0; i < named.size(); ++i)
                    named[i] = matches(make_selector(faces.infos[i]));
            } else if (const auto it = faces.by_sid.find(sid); it != faces.by_sid.end()) {
                for (int i : it->second) named[i] = matches(make_selector(faces.infos[i]));
            }
        } else {
            const auto infos = domain.second == TopAbs_EDGE ? describe_edges(body)
                                                            : describe_vertices(body);
            for (const TopoInfo& info : infos) named.push_back(matches(make_selector(info)));
        }
        TopoDS_Shape found;
        std::size_t index = 0;
        for (TopExp_Explorer ex(body, domain.second); ex.More(); ex.Next(), ++index) {
            if (index >= named.size() || !named[index]) continue;
            if (!found.IsNull() && !found.IsSame(ex.Current()))
                throw OpError("invalid_op", "measure selector matches multiple elements; supply body_id and an exact pick",
                              {{"reason", "ambiguous"}});
            found = ex.Current();
        }
        if (!found.IsNull()) return found;
        // Query readbacks include analytic face concavity in their SID. Match that
        // native descriptor too; do not turn a SID lookup into a nearest-face query.
        if (domain.second != TopAbs_VERTEX) {
            const QueryPicks query = resolve_geom_query(body, json{{"of", domain.first}});
            for (std::size_t i = 0; i < query.selectors.size(); ++i) {
                if (!matches(query.selectors[i])) continue;
                const TopoDS_Shape candidate = domain.second == TopAbs_FACE
                    ? TopoDS_Shape(query.faces.at(i)) : TopoDS_Shape(query.edges.at(i));
                if (!found.IsNull() && !found.IsSame(candidate))
                    throw OpError("invalid_op", "measure selector matches multiple elements; supply body_id",
                                  {{"reason", "ambiguous"}});
                found = candidate;
            }
            if (!found.IsNull()) return found;
        }
    }
    // A SID hashes a geometry fingerprint, not a persistent face identity. Never
    // substitute a nearby face after a rebuild; give the caller live choices instead.
    std::string wanted_kind = kind;
    if (wanted_kind.empty() && !sid.empty())
        wanted_kind = sid.front() == 'F' ? "face" : sid.front() == 'E' ? "edge" : "vertex";
    const bool located = ref.contains("centroid") && ref["centroid"].is_array() &&
                         ref["centroid"].size() == 3 &&
                         std::all_of(ref["centroid"].begin(), ref["centroid"].end(),
                                     [](const json& v) { return v.is_number(); });
    std::vector<std::pair<double, json>> candidates;
    for (const char* domain : {"face", "edge", "vertex"}) {
        if (!wanted_kind.empty() && wanted_kind != domain) continue;
        std::vector<json> selectors;
        if (std::string(domain) == "vertex") {
            for (const auto& info : describe_vertices(body)) selectors.push_back(make_selector(info));
        } else {
            selectors = resolve_geom_query(body, json{{"of", domain}}).selectors;
        }
        for (auto& selector : selectors) {
            double distance = 0.0;
            if (located) {
                for (int axis = 0; axis < 3; ++axis) {
                    const double delta = selector["centroid"][axis].get<double>() -
                                         ref["centroid"][axis].get<double>();
                    distance += delta * delta;
                }
            }
            candidates.emplace_back(distance, std::move(selector));
        }
    }
    if (located)
        std::stable_sort(candidates.begin(), candidates.end(),
                         [](const auto& a, const auto& b) { return a.first < b.first; });
    json choices = json::array();
    std::string names;
    for (std::size_t i = 0; i < std::min<std::size_t>(8, candidates.size()); ++i) {
        choices.push_back(candidates[i].second);
        if (!names.empty()) names += ", ";
        names += candidates[i].second.value("sid", std::string());
    }
    throw OpError("invalid_op", "measure selector " + ref.dump() +
                  " does not match live geometry on the requested owner. " +
                  (located ? "Nearest live selectors by centroid: " : "Live selector examples: ") +
                  names + ". Geometry edits can retire SIDs; re-run query_geometry and select "
                  "from its current reply. A SID alone contains no location to find a nearest face.",
                  {{"reason", "dangling selector"}, {"requested_selector", ref},
                   {"live_selectors", choices},
                   {"candidate_basis", located ? "centroid_distance" : "live_examples"}});
}

static MeasuredFacesCache::Reply measured_reply(const TopoDS_Shape& shape) {
    MeasuredFacesCache::Reply out{eval_measure_position(shape), {}};
    if (shape.ShapeType() == TopAbs_FACE) {
        const QueryPicks query = resolve_geom_query(shape, json{{"of", "face"}});
        if (!query.error.empty() || query.selectors.size() != 1)
            throw OpError("invalid_op", "Could not describe the measured face");
        out.selector = query.selectors.front();
    } else {
        out.selector = make_pick_selector(
            shape, shape.ShapeType() == TopAbs_EDGE ? "edge" : "vertex", 1, std::nullopt);
    }
    out.selector.erase("hint_index");  // subshape-local ordinal is not a body pick ID
    return out;
}

// Both parts of the reply integrate over the face, which takes long on one with many holes.
// Only planes are kept: the normal of a sphere or spline comes from bounds that change once the
// face has a display mesh.
static MeasuredFacesCache::Reply measured_reply(const TopoDS_Shape& shape, MeasuredFacesCache& known) {
    const bool plane = shape.ShapeType() == TopAbs_FACE &&
        BRepAdaptor_Surface(TopoDS::Face(shape), Standard_False).GetType() == GeomAbs_Plane;
    const auto key = plane ? integrity_world_solid_key(shape) : std::nullopt;
    if (!key) return measured_reply(shape);
    const auto it = known.replies.find(*key);
    if (it != known.replies.end()) return it->second;
    auto reply = measured_reply(shape);
    if (known.replies.size() >= MeasuredFacesCache::max_replies) known.replies.clear();
    return known.replies.emplace(*key, std::move(reply)).first->second;
}

// Pick refs are {body_id: AICM identity, selector: local selector}. Legacy plain
// refs are world-space queries/readbacks over the whole document, never the last body.
json doc_eval_measure(const std::string& doc_id, const json& refs) {
    DocLock lk;
    Session& s = require_session(doc_id);
    const CompileResult* part = nullptr;
    const AssemblyResult* assembly = nullptr;
    if (s.is_assembly()) {
        ensure_assembly_current(s);
        assembly = s.asm_result.get();
    } else {
        part = &ensure_compiled(s);
    }
    if ((!assembly || assembly->bodies.empty()) && (!part || part->shapes.empty()))
        throw OpError("invalid_op", "no bodies for measure", {{"reason", "no bodies"}});
    if (!refs.is_array() || refs.empty() || refs.size() > 8)
        throw OpError("invalid_op",
                      "measure() takes 1..8 refs, got " +
                          std::to_string(refs.is_array() ? refs.size() : 0));

    std::vector<TopoDS_Shape> shapes;
    shapes.reserve(refs.size());
    TopoDS_Shape whole;
    MeasuredFacesCache& known = measurements_for_solve(s).measured_faces;
    for (const auto& ref : refs) {
        if (!ref.is_object())
            throw OpError("invalid_op", "measure ref must be an object");
        const bool scoped = ref.contains("selector");
        const bool has_owner = ref.contains("body_id");
        if (scoped && !has_owner)
            throw OpError("invalid_op", "measure selector envelope requires body_id");
        if (has_owner) {
            if (!ref["body_id"].is_number_integer() || ref["body_id"] < 1 ||
                ref["body_id"] > std::numeric_limits<int>::max())
                throw OpError("invalid_op", "measure body_id must be a positive AICM body identity",
                              {{"reason", "bad body_id"}});
            const int body_id = ref["body_id"].get<int>();
            if (assembly) {
                const auto it = std::find_if(assembly->bodies.begin(), assembly->bodies.end(),
                    [body_id](const AsmBodyOut& b) { return b.body_id == body_id; });
                if (it == assembly->bodies.end())
                    throw OpError("invalid_op", "measure body_id " + std::to_string(body_id) +
                                  " is not a live assembly body", {{"reason", "bad body_id"}});
                if (scoped) {
                    AsmBodyOut selected;
                    selected.shape_local = measure_resolve_ref(ref["selector"], it->shape_local, true, &known);
                    selected.transform = it->transform;
                    shapes.push_back(placed_world_shape(selected));
                } else {
                    shapes.push_back(measure_resolve_ref(ref, placed_world_shape(*it), false, &known));
                }
            } else {
                if (body_id > static_cast<int>(part->shapes.size()))
                    throw OpError("invalid_op", "measure body_id " + std::to_string(body_id) +
                                  " is not a live part body", {{"reason", "bad body_id"}});
                shapes.push_back(measure_resolve_ref(scoped ? ref["selector"] : ref,
                    part->shapes[body_id - 1], scoped, &known));
            }
        } else {
            if (whole.IsNull()) {
                TopoDS_Compound compound;
                BRep_Builder builder;
                builder.MakeCompound(compound);
                if (assembly) {
                    for (const auto& body : assembly->bodies)
                        builder.Add(compound, placed_world_shape(body));
                } else {
                    for (const auto& body : part->shapes) builder.Add(compound, body);
                }
                whole = compound;
            }
            shapes.push_back(measure_resolve_ref(ref, whole, false));
        }
    }

    // World-space readbacks let non-GUI consumers annotate the measured geometry,
    // including local selectors picked on rotated instances.
    std::vector<json> positions;
    const auto describe = [&](json& result) {
        json resolved = json::array();
        for (const auto& shape : shapes) {
            auto reply = measured_reply(shape, known);
            positions.push_back(std::move(reply.position));
            resolved.push_back(std::move(reply.selector));
        }
        result["resolved_refs"] = std::move(resolved);
    };
    if (shapes.size() == 1) {
        json result = eval_measure_single(shapes[0]);
        describe(result);
        result.update(positions[0]);
        return result;
    }
    if (shapes.size() == 2) {
        json result = eval_measure_pair(shapes[0], shapes[1]);
        describe(result);
        if (!positions[0].empty()) result["a"] = std::move(positions[0]);
        if (!positions[1].empty()) result["b"] = std::move(positions[1]);
        return result;
    }

    // 3+ refs: successive pairwise distances along the given order (v1 multi — no wire
    // topology). points = chain of extrema midpoints when each pair solves.
    json distances = json::array();
    json points = json::array();
    double total = 0.0;
    for (std::size_t i = 0; i + 1 < shapes.size(); ++i) {
        const json pair = eval_measure_pair(shapes[i], shapes[i + 1]);
        const double d = pair.at("distance").get<double>();
        distances.push_back(d);
        total += d;
        if (pair.contains("points") && pair["points"].is_array() &&
            pair["points"].size() == 2) {
            const json& p0 = pair["points"][0];
            const json& p1 = pair["points"][1];
            if (p0.is_array() && p0.size() == 3 && p1.is_array() && p1.size() == 3 &&
                p0[0].is_number() && p0[1].is_number() && p0[2].is_number() &&
                p1[0].is_number() && p1[1].is_number() && p1[2].is_number()) {
                points.push_back(json::array({
                    0.5 * (p0[0].get<double>() + p1[0].get<double>()),
                    0.5 * (p0[1].get<double>() + p1[1].get<double>()),
                    0.5 * (p0[2].get<double>() + p1[2].get<double>()),
                }));
            }
        }
    }
    json out = json{{"kind", "multi_distance"},
                    {"distances", distances},
                    {"total_distance", total}};
    if (!points.empty()) out["points"] = points;
    describe(out);
    out["elements"] = std::move(positions);
    return out;
}

// ----------------------------------------------------------- Evaluate field methods
// Ports of engine/doc/evaluate.py {draft_field, curvature_field} via the worker.py
// _eval_draft/_eval_curvature handlers, plus the wall-thickness study (thickness_study above).
// Unlike the analytic eval methods these tessellate the active body, compute a per-vertex
// SCALAR field, write it to a temp .aicm file (a SCLR chunk on the tessellated body) and return
// {"aicm_path": <path>}. Mirrors worker.py::_eval_write_field_aicm: tessellate (body_id=1) ->
// chunk_fn(tess,shape) -> write_aicm_file(tmp, [tess], extra_chunks=[chunk]).

namespace {

// Pick the active (or selected) body shape (mirrors eval_active_shape, but the field
// handlers always go through _eval_active_shape with the same body_id semantics).
const TopoDS_Shape& field_active_shape(const CompileResult& r, const std::string& doc_id,
                                       int body_id) {
    return eval_active_shape(r, doc_id, body_id);
}

// A change of pull direction needs new scalar values only.
// Keep at most one modest mesh, at the original field analysis deflections.
aicm::AicmBody field_tessellate(Session& s, const CompileResult& r, int body_id) {
    const TopoDS_Shape& shape = field_active_shape(r, s.doc_id, body_id);
    const int index = body_id >= 1 ? body_id : static_cast<int>(r.shapes.size());
    auto& memo = measurements_for_solve(s);
    if (memo.field_mesh && memo.field_index == index) return *memo.field_mesh;
    memo.field_mesh.reset();
    const std::string name = (body_id >= 1 && body_id <= static_cast<int>(r.bodies_info.size()))
                                 ? r.bodies_info[static_cast<std::size_t>(body_id - 1)].name
                             : (!r.bodies_info.empty() ? r.bodies_info.back().name : std::string());
    const float color[3] = {0.71f, 0.76f, 0.82f};
    auto body = ::geom::tessellate_body(shape, 1, name.empty() ? "Body1" : name, color);
    if (mesh_buffer_bytes(body) <= 16 * 1024 * 1024) {
        memo.field_index = index;
        memo.field_mesh = body;
    }
    return body;
}

// Write the tessellated body + a single SCLR chunk via aicm-shm handoff (file fallback).
std::string field_write_temp_aicm(Session& s, const aicm::AicmBody& body,
                                  std::vector<uint8_t> chunk) {
    std::vector<std::vector<uint8_t>> extras;
    extras.push_back(std::move(chunk));
    auto blob = std::make_shared<const std::vector<uint8_t>>(aicm::write_aicm({body}, extras));
    if (blob->empty())
        throw OpError("invalid_op", "failed to encode field aicm",
                      {{"reason", "aicm encode failed"}});
    static std::atomic<unsigned long long> seq{1};
    unsigned long long n = seq.fetch_add(1);
    std::string key = "field_" + std::to_string(n);
    const auto size = blob->size();
    const auto study_budget = chudware::governor::budget_bytes();
    const auto budget = analysis_cache_budget(study_budget);
    std::string uri = chudware::aicm_handoff::publish_shared(
        key, std::move(blob), study_budget / 8);
    if (uri.empty())
        throw OpError("invalid_op", "failed to publish field aicm",
                      {{"reason", "aicm publish failed"}});
    // Keep the current publication even if it alone exceeds the history budget.
    auto& history = s.fields;
    if (!history.back().key.empty()) chudware::aicm_handoff::release(history.back().key);
    std::rotate(history.rbegin(), history.rbegin() + 1, history.rend());
    history.front() = {std::move(key), size};
    uint64_t retained = size;
    for (std::size_t i = 1; i < history.size() && !history[i].key.empty(); ++i) {
        retained += history[i].bytes;
        if (retained <= budget) continue;
        chudware::aicm_handoff::release(history[i].key);
        history[i] = {};
    }
    return uri;
}

// Per-vertex unit normal from the body's flat nrm buffer (3*i..3*i+2), normalized like the
// oracle (nrm / max(|nrm|, eps)). vi is 0-based.
inline void field_vertex_normal(const aicm::AicmBody& body, std::size_t vi, double out[3]) {
    double x = body.nrm[3 * vi + 0];
    double y = body.nrm[3 * vi + 1];
    double z = body.nrm[3 * vi + 2];
    double len = std::sqrt(x * x + y * y + z * z);
    double inv = (len > 1e-12) ? 1.0 / len : 1.0;
    out[0] = x * inv;
    out[1] = y * inv;
    out[2] = z * inv;
}

// Sample the TRUE surface of every face whose triangulation touches the sphere
// (`near`, `radius`), appending world-space points to `out`. Vertex-only sampling is not
// enough: a cylindrical B-rep face tessellates as a strip of long triangles whose nodes
// all sit on the two cap rings, so a sphere aimed at the mid-wall (exactly where the
// docstring tells the agent to aim) contains ZERO nodes. Here each triangle is walked on a
// barycentric grid of spacing <= radius/4, so any patch larger than the search sphere is
// covered densely; and when the face carries UV nodes the barycentric weights are applied
// to the (u,v) parameters and the point comes from Geom_Surface::Value — exact on an
// analytic cylinder, not the chord of its tessellation. Faces without UV nodes (imported
// SW/STL meshes) fall back to the planar barycentric point on the triangle itself.
// Always contributes the 3 vertices + the centroid of a touching triangle, so a sparse
// mesh still yields its own nodes. Stops at `cap` samples.
void fit_sample_faces(const TopoDS_Shape& shape, const std::array<double, 3>& near_pt,
                      double radius, std::size_t cap, std::vector<Eigen::Vector3d>& out) {
    const double rad2 = radius * radius;
    const double step = radius * 0.25;  // grid spacing <= search_radius/4

    auto keep = [&](double x, double y, double z) {
        const double dx = x - near_pt[0], dy = y - near_pt[1], dz = z - near_pt[2];
        if (dx * dx + dy * dy + dz * dz <= rad2) out.emplace_back(x, y, z);
    };

    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More() && out.size() < cap; ex.Next()) {
        const TopoDS_Face face = TopoDS::Face(ex.Current());
        TopLoc_Location loc;
        Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
        if (tri.IsNull()) {
            try {
                mesh_for_analysis(face, 0.5);
            } catch (const Standard_Failure&) {
            }
            tri = BRep_Tool::Triangulation(face, loc);
            if (tri.IsNull()) continue;
        }
        const gp_Trsf trsf = loc.Transformation();
        const bool identity = loc.IsIdentity();

        // Parametric surface (same location as the triangulation, so one trsf serves both).
        TopLoc_Location sloc;
        Handle(Geom_Surface) surf;
        bool use_uv = tri->HasUVNodes();
        if (use_uv) {
            surf = BRep_Tool::Surface(face, sloc);
            use_uv = !surf.IsNull();
        }

        for (int t = 1; t <= tri->NbTriangles() && out.size() < cap; ++t) {
            int i1 = 0, i2 = 0, i3 = 0;
            tri->Triangle(t).Get(i1, i2, i3);
            gp_Pnt p[3] = {tri->Node(i1), tri->Node(i2), tri->Node(i3)};
            if (!identity)
                for (gp_Pnt& q : p) q.Transform(trsf);

            // Cheap reject: the whole triangle is out of reach when its nearest vertex is
            // farther than radius + its own extent.
            double vd[3], maxe = 0.0, mind = std::numeric_limits<double>::infinity();
            for (int k = 0; k < 3; ++k) {
                vd[k] = p[k].Distance(gp_Pnt(near_pt[0], near_pt[1], near_pt[2]));
                mind = std::min(mind, vd[k]);
                maxe = std::max(maxe, p[k].Distance(p[(k + 1) % 3]));
            }
            if (mind > radius + maxe) continue;

            // Vertices + centroid always (sparse-mesh floor).
            for (int k = 0; k < 3; ++k) keep(p[k].X(), p[k].Y(), p[k].Z());
            keep((p[0].X() + p[1].X() + p[2].X()) / 3.0, (p[0].Y() + p[1].Y() + p[2].Y()) / 3.0,
                 (p[0].Z() + p[1].Z() + p[2].Z()) / 3.0);

            // Barycentric grid: n edge subdivisions gives (n+1)(n+2)/2 nodes at spacing
            // maxe/n <= step.
            int n = (step > 0.0) ? static_cast<int>(std::ceil(maxe / step)) : 1;
            n = std::max(1, std::min(n, 48));
            if (n < 2) continue;

            gp_Pnt2d uv[3];
            if (use_uv) {
                uv[0] = tri->UVNode(i1);
                uv[1] = tri->UVNode(i2);
                uv[2] = tri->UVNode(i3);
            }
            const double inv_n = 1.0 / static_cast<double>(n);
            for (int i = 0; i <= n && out.size() < cap; ++i) {
                for (int j = 0; i + j <= n; ++j) {
                    const double b1 = i * inv_n, b2 = j * inv_n, b0 = 1.0 - b1 - b2;
                    if (use_uv) {
                        const double u = b0 * uv[0].X() + b1 * uv[1].X() + b2 * uv[2].X();
                        const double v = b0 * uv[0].Y() + b1 * uv[1].Y() + b2 * uv[2].Y();
                        gp_Pnt sp;
                        try {
                            sp = surf->Value(u, v);
                        } catch (const Standard_Failure&) {
                            continue;
                        }
                        if (!identity) sp.Transform(trsf);
                        keep(sp.X(), sp.Y(), sp.Z());
                    } else {
                        keep(b0 * p[0].X() + b1 * p[1].X() + b2 * p[2].X(),
                             b0 * p[0].Y() + b1 * p[1].Y() + b2 * p[2].Y(),
                             b0 * p[0].Z() + b1 * p[1].Z() + b2 * p[2].Z());
                    }
                }
            }
        }
    }
}

}  // namespace

// Evaluate — recover the AXIS of a cylindrical feature (a bore, a shaft, a hub) from the
// body's own surface geometry, by least-squares fit. This is the mating primitive for
// merging INDEPENDENTLY SOURCED CAD: an imported body has no parametric feature whose
// axis could be read, so the axis has to be measured, and a measured axis is only usable
// as evidence if it comes with a residual. `near` is a world point on/near the wanted
// surface and `search_radius_mm` the cull radius around it; every surface SAMPLE (see
// fit_sample_faces — a barycentric grid on the true surface, not just mesh vertices)
// inside that sphere feeds geom::fit_cylinder.
//
// body_id is 1-based; <= 0 selects the LAST body (the eval_active_shape convention).
// Returns {axis_point[3], axis_dir[3] (unit), radius_mm, rms_residual_mm, n_points_used}.
// A cull that catches too few points, or a patch that is not a cylinder, is an OpError
// rather than a plausible-looking fit — silently returning the best plane-through-noise is
// exactly how a wheel ends up welded 3 mm off a hub.
json doc_fit_cylinder_axis(const std::string& doc_id, int body_id,
                           const std::array<double, 3>& near_pt, double search_radius_mm) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (!(search_radius_mm > 0.0))
        throw OpError("invalid_op",
                      "search_radius_mm must be > 0 (it is the cull radius around `near`)",
                      {{"reason", "bad search_radius_mm"}});
    const CompileResult& r = ensure_compiled(s);
    const TopoDS_Shape& shape = field_active_shape(r, doc_id, body_id);
    try {
        mesh_for_analysis(shape, 0.1);
    } catch (const Standard_Failure&) {
    }

    std::vector<Eigen::Vector3d> pts;
    fit_sample_faces(shape, near_pt, search_radius_mm, 20000, pts);
    if (pts.size() < 6)
        throw OpError("invalid_op",
                      "only " + std::to_string(pts.size()) + " surface samples lie within " +
                          "search_radius_mm=" + std::to_string(search_radius_mm) + " mm of [" +
                          std::to_string(near_pt[0]) + "," + std::to_string(near_pt[1]) + "," +
                          std::to_string(near_pt[2]) + "] — a cylinder fit needs at least 6. "
                          "Grow search_radius_mm, or check that `near` is on the surface "
                          "(use eval_measure / face_points to get a point on it).",
                      {{"reason", "too few points in search radius"},
                       {"n_points", static_cast<int>(pts.size())}});

    const ::chudware::geom::FitCylinderResult fit = ::chudware::geom::fit_cylinder(pts);
    if (!fit.ok)
        throw OpError("invalid_op", "cylinder fit failed: " + fit.message,
                      {{"reason", "cylinder fit failed"},
                       {"n_points", static_cast<int>(pts.size())}});

    return json{
        {"axis_point", {fit.axis_point.x(), fit.axis_point.y(), fit.axis_point.z()}},
        {"axis_dir", {fit.axis_dir.x(), fit.axis_dir.y(), fit.axis_dir.z()}},
        {"radius_mm", fit.radius},
        {"rms_residual_mm", fit.rms_residual},
        {"n_points_used", static_cast<int>(fit.n_points)},
    };
}

// engine/doc/evaluate.py::draft_field. Per-vertex draft angle = degrees(arcsin(clip(n·pull,
// -1,1))) for the normalized vertex normal n and normalized pull. chunk name "draft". Beyond
// the field, returns the moldability summary: min/max draft over the body, and (using
// angle_deg as the minimum-draft threshold, default 3°) the count + list of FACES whose
// worst-case |draft| is below it — the walls that would drag on the mold during ejection.
json doc_eval_draft(const std::string& doc_id, int body_id, const std::array<double, 3>& pull_in,
                    double angle_deg) {
    DocLock lk;
    Session& s = require_session(doc_id);
    const CompileResult& r = ensure_compiled(s);
    const aicm::AicmBody body = field_tessellate(s, r, body_id);

    double pull[3] = {pull_in[0], pull_in[1], pull_in[2]};
    double plen = std::sqrt(pull[0] * pull[0] + pull[1] * pull[1] + pull[2] * pull[2]);
    double pinv = 1.0 / (plen + 1e-12);  // oracle: pull / (norm + 1e-12)
    pull[0] *= pinv;
    pull[1] *= pinv;
    pull[2] *= pinv;

    const std::size_t n = body.n_verts();
    std::vector<float> values(n, 0.0f);
    float vmin = std::numeric_limits<float>::infinity();
    float vmax = -std::numeric_limits<float>::infinity();
    bool any_finite = false;
    for (std::size_t i = 0; i < n; ++i) {
        double nrm[3];
        field_vertex_normal(body, i, nrm);
        double cos_t = nrm[0] * pull[0] + nrm[1] * pull[1] + nrm[2] * pull[2];
        if (cos_t < -1.0) cos_t = -1.0;
        if (cos_t > 1.0) cos_t = 1.0;
        float draft = static_cast<float>(std::asin(cos_t) * (180.0 / 3.14159265358979323846));
        values[i] = draft;
        if (std::isfinite(draft)) {
            any_finite = true;
            vmin = std::min(vmin, draft);
            vmax = std::max(vmax, draft);
        }
    }
    if (!any_finite) {
        vmin = -90.0f;
        vmax = 90.0f;
    }

    // Per-FACE moldability classification. For each B-rep face, take its worst-case (minimum
    // over the face's vertices) absolute draft, and its area + area-weighted centroid. A face
    // is "below threshold" iff its worst |draft| < threshold (the shallowest point governs
    // whether it drags on the mold). threshold = angle_deg when given, else the common 3°
    // injection-molding minimum.
    const double threshold = (angle_deg > 0.0) ? angle_deg : 3.0;
    json below = json::array();
    int n_below = 0;
    for (const aicm::FaceRec& fr : body.faces) {
        if (fr.tri_count == 0) continue;
        std::size_t lo = static_cast<std::size_t>(fr.first_tri) * 3;
        std::size_t hi = static_cast<std::size_t>(fr.first_tri + fr.tri_count) * 3;
        if (hi > body.idx.size()) hi = body.idx.size();

        double face_area = 0.0;
        double cw[3] = {0.0, 0.0, 0.0};  // area-weighted centroid accumulator
        double min_abs_draft = std::numeric_limits<double>::infinity();
        bool have_draft = false;
        for (std::size_t k = lo; k + 2 < hi; k += 3) {
            uint32_t a = body.idx[k], b = body.idx[k + 1], c = body.idx[k + 2];
            if (a >= n || b >= n || c >= n) continue;
            const float* pa = &body.pos[3 * a];
            const float* pb = &body.pos[3 * b];
            const float* pc = &body.pos[3 * c];
            double e1[3] = {pb[0] - pa[0], pb[1] - pa[1], pb[2] - pa[2]};
            double e2[3] = {pc[0] - pa[0], pc[1] - pa[1], pc[2] - pa[2]};
            double cx_ = e1[1] * e2[2] - e1[2] * e2[1];
            double cy_ = e1[2] * e2[0] - e1[0] * e2[2];
            double cz_ = e1[0] * e2[1] - e1[1] * e2[0];
            double tri_area = 0.5 * std::sqrt(cx_ * cx_ + cy_ * cy_ + cz_ * cz_);
            face_area += tri_area;
            double tcx = (pa[0] + pb[0] + pc[0]) / 3.0;
            double tcy = (pa[1] + pb[1] + pc[1]) / 3.0;
            double tcz = (pa[2] + pb[2] + pc[2]) / 3.0;
            cw[0] += tcx * tri_area;
            cw[1] += tcy * tri_area;
            cw[2] += tcz * tri_area;
            for (uint32_t vi : {a, b, c}) {
                double dr = std::abs(static_cast<double>(values[vi]));
                if (std::isfinite(dr)) {
                    min_abs_draft = std::min(min_abs_draft, dr);
                    have_draft = true;
                }
            }
        }
        if (!have_draft || face_area <= 0.0) continue;
        if (min_abs_draft < threshold) {
            ++n_below;
            below.push_back(json{
                {"face_id", fr.face_id},
                {"min_draft_deg", min_abs_draft},
                {"area_mm2", face_area},
                {"centroid", {cw[0] / face_area, cw[1] / face_area, cw[2] / face_area}},
            });
        }
    }

    auto chunk = aicm::scalar_chunk(body.body_id, "draft", values, vmin, vmax);
    return json{
        {"aicm_path", field_write_temp_aicm(s, body, std::move(chunk))},
        {"min_draft_deg", any_finite ? json(static_cast<double>(vmin)) : json(nullptr)},
        {"max_draft_deg", any_finite ? json(static_cast<double>(vmax)) : json(nullptr)},
        {"threshold_deg", threshold},
        {"n_faces_below_threshold", n_below},
        {"faces_below_threshold", below},
    };
}

// engine/doc/evaluate.py::curvature_field: per-vertex principal curvatures via BRepLProp_SLProps at the vertex's UV
// (projected via ShapeAnalysis_Surface::ValueOfUV). kind: mean=(k1+k2)/2, gaussian=k1*k2,
// max=max(|k1|,|k2|). chunk name "curvature_<kind>". Verts with no defined curvature stay NaN.
json doc_eval_curvature(const std::string& doc_id, int body_id, const std::string& kind) {
    DocLock lk;
    Session& s = require_session(doc_id);
    const CompileResult& r = ensure_compiled(s);
    const TopoDS_Shape& shape = field_active_shape(r, doc_id, body_id);
    const aicm::AicmBody body = field_tessellate(s, r, body_id);

    const std::size_t n_verts = body.n_verts();
    const float NaNf = std::numeric_limits<float>::quiet_NaN();
    std::vector<float> values(n_verts, NaNf);

    TopTools_IndexedMapOfShape face_map;
    TopExp::MapShapes(shape, TopAbs_FACE, face_map);
    std::vector<uint32_t> seen(n_verts, 0);

    for (const aicm::FaceRec& fr : body.faces) {
        const int fi = static_cast<int>(fr.face_id);  // 1-based into face_map
        if (fi < 1 || fi > face_map.Extent() || fr.tri_count == 0) continue;
        TopoDS_Face face = TopoDS::Face(face_map.FindKey(fi));
        BRepAdaptor_Surface sa(face);

        // Vertex set of this face = unique indices over its triangle range in the flat idx
        // buffer ([first_tri*3 .. (first_tri+tri_count)*3)). Matches the oracle's
        // np.unique(tess.idx[tri_start:tri_end]).
        std::size_t lo = static_cast<std::size_t>(fr.first_tri) * 3;
        std::size_t hi = static_cast<std::size_t>(fr.first_tri + fr.tri_count) * 3;
        if (hi > body.idx.size()) hi = body.idx.size();

        TopLoc_Location loc;
        Handle(Geom_Surface) occ_surf = BRep_Tool::Surface(face, loc);
        if (occ_surf.IsNull()) continue;
        ShapeAnalysis_Surface sas(occ_surf);

        double u_first = sa.FirstUParameter(), u_last = sa.LastUParameter();
        double v_first = sa.FirstVParameter(), v_last = sa.LastVParameter();

        for (std::size_t k = lo; k < hi; ++k) {
            uint32_t vi = body.idx[k];
            if (vi >= n_verts || seen[vi] == fr.face_id) continue;
            seen[vi] = fr.face_id;
            gp_Pnt p3d(body.pos[3 * vi + 0], body.pos[3 * vi + 1], body.pos[3 * vi + 2]);
            gp_Pnt2d uv = sas.ValueOfUV(p3d, 1e-3);
            double u = std::max(u_first, std::min(u_last, uv.X()));
            double v = std::max(v_first, std::min(v_last, uv.Y()));
            try {
                BRepLProp_SLProps sl(sa, u, v, 2, 1e-7);
                if (sl.IsCurvatureDefined()) {
                    double k1 = sl.MinCurvature();
                    double k2 = sl.MaxCurvature();
                    double val;
                    if (kind == "gaussian")
                        val = k1 * k2;
                    else if (kind == "max")
                        val = std::max(std::abs(k1), std::abs(k2));
                    else
                        val = (k1 + k2) / 2.0;
                    values[vi] = static_cast<float>(val);
                }
            } catch (const Standard_Failure&) {
            }
        }
    }

    float vmin = 0.0f, vmax = 0.0f;
    bool any = false;
    for (float v : values) {
        if (std::isfinite(v)) {
            if (!any) {
                vmin = vmax = v;
                any = true;
            } else {
                vmin = std::min(vmin, v);
                vmax = std::max(vmax, v);
            }
        }
    }

    auto chunk = aicm::scalar_chunk(body.body_id, "curvature_" + kind, values, vmin, vmax);
    json out{{"aicm_path", field_write_temp_aicm(s, body, std::move(chunk))}};
    out["min_curvature"] = any ? json(static_cast<double>(vmin)) : json(nullptr);
    out["max_curvature"] = any ? json(static_cast<double>(vmax)) : json(nullptr);
    out["kind"] = kind;
    return out;
}

// Sample the existing field on a specified adjacent face, a small, reported distance
// from an edge. A blend identifies its edge by its unique shared boundary with the
// requested face; ambiguous boundaries are deliberately not guessed.
json doc_eval_local_thickness(const std::string& doc_id, const json& params) {
    DocLock lk;
    Session& s = require_session(doc_id);
    const auto bad = [](const std::string& message) {
        return OpError("invalid_op", "eval_local_thickness: " + message);
    };
    const auto positive_id = [&](const char* key) {
        if (!params.contains(key) || !params[key].is_number_integer() ||
            params[key].get<int>() < 1)
            throw bad(std::string(key) + " must be a positive integer");
        return params[key].get<int>();
    };
    const int body_id = positive_id("body");
    const int face_id = positive_id("face_topo");
    const bool has_edge = params.contains("edge_topo") && !params["edge_topo"].is_null();
    const bool has_blend = params.contains("blend_topo") && !params["blend_topo"].is_null();
    if (has_edge == has_blend) throw bad("specify exactly one of edge_topo or blend_topo");
    const int source_id = positive_id(has_edge ? "edge_topo" : "blend_topo");
    double resolution = 0.0;
    if (params.contains("resolution") && !params["resolution"].is_null()) {
        if (!params["resolution"].is_number()) throw bad("resolution must be a nonnegative number");
        resolution = params["resolution"].get<double>();
        if (!std::isfinite(resolution) || resolution < 0.0)
            throw bad("resolution must be a finite nonnegative number");
    }
    const CompileResult& r = ensure_compiled(s);
    const TopoDS_Shape& shape = eval_active_shape(r, doc_id, body_id);
    TopTools_IndexedMapOfShape faces, edges;
    TopExp::MapShapes(shape, TopAbs_FACE, faces);
    TopExp::MapShapes(shape, TopAbs_EDGE, edges);
    if (face_id > faces.Extent()) throw bad("face_topo is not a face of the selected body");
    TopTools_IndexedMapOfShape face_edges;
    TopExp::MapShapes(faces.FindKey(face_id), TopAbs_EDGE, face_edges);
    int edge_id = 0;
    if (has_edge) {
        if (source_id > edges.Extent() || !face_edges.Contains(edges.FindKey(source_id)))
            throw bad("edge_topo is not a boundary of face_topo");
        edge_id = source_id;
    } else {
        if (source_id > faces.Extent() || source_id == face_id)
            throw bad("blend_topo must identify another face of the selected body");
        TopTools_IndexedMapOfShape blend_edges;
        TopExp::MapShapes(faces.FindKey(source_id), TopAbs_EDGE, blend_edges);
        for (int i = 1; i <= face_edges.Extent(); ++i) {
            if (!blend_edges.Contains(face_edges.FindKey(i))) continue;
            if (edge_id != 0)
                return {{"body", body_id}, {"face_topo", face_id}, {"revision", s.revision},
                        {"samples", json::array()}, {"unavailable_reason", "ambiguous_shared_boundary"}};
            edge_id = edges.FindIndex(face_edges.FindKey(i));
        }
        if (!edge_id)
            return {{"body", body_id}, {"face_topo", face_id}, {"revision", s.revision},
                    {"samples", json::array()}, {"unavailable_reason", "no_shared_boundary"}};
    }
    const auto study = thickness_study(s, r, body_id, resolution);
    const double h = study->spacing_mm;
    json out{{"body", body_id}, {"face_topo", face_id}, {"edge_topo", edge_id},
             {"revision", s.revision}, {"samples", json::array()},
             {"measurement_basis", {{"method", "inscribed_sphere"},
                                    {"spacing_mm", h},
                                    {"requested_spacing_mm", resolution > 0 ? json(resolution) : json(nullptr)},
                                    {"budget_limited", study->budget_limited},
                                    {"offset_target_mm", 2.0 * h},
                                    {"offset_range_mm", {0.4 * h, 3.0 * h}},
                                    {"edge_projection", "closest_point_on_brep_curve"}}}};
    const auto infos = describe_faces(shape);
    if (static_cast<std::size_t>(face_id) <= infos.size())
        out["face_sid"] = make_selector(infos[static_cast<std::size_t>(face_id - 1)])
                              .value("sid", std::string());
    Standard_Real first = 0, last = 0;
    const Handle(Geom_Curve) curve = BRep_Tool::Curve(TopoDS::Edge(edges.FindKey(edge_id)), first, last);
    if (curve.IsNull() || !std::isfinite(first) || !std::isfinite(last) || first >= last || !(h > 0)) {
        out["unavailable_reason"] = "edge_curve_unavailable";
        return out;
    }
    std::vector<uint32_t> vertices;
    std::vector<bool> seen(study->field.thickness.size(), false);
    for (const auto& fr : study->body.faces) {
        if (fr.face_id != static_cast<uint32_t>(face_id)) continue;
        const std::size_t end = std::min<std::size_t>(3 * (std::size_t{fr.first_tri} + fr.tri_count),
                                                      study->body.idx.size());
        for (std::size_t k = 3 * std::size_t{fr.first_tri}; k < end; ++k) {
            const uint32_t v = study->body.idx[k];
            if (v < seen.size() && !seen[v]) { seen[v] = true; vertices.push_back(v); }
        }
    }
    std::set<uint32_t> used;
    for (double fraction : {0.25, 0.5, 0.75}) {
        const gp_Pnt anchor = curve->Value(first + fraction * (last - first));
        double best = std::numeric_limits<double>::infinity();
        uint32_t best_v = 0;
        gp_Pnt best_edge;
        double best_offset = 0;
        for (uint32_t v : vertices) {
            if (used.count(v) || !std::isfinite(study->field.thickness[v]) ||
                study->field.thickness[v] <= 0) continue;
            const auto& p = study->body.pos;
            const gp_Pnt sample(p[3 * v], p[3 * v + 1], p[3 * v + 2]);
            const double to_anchor = sample.Distance(anchor);
            if (to_anchor > 4.0 * h) continue;
            try {
                GeomAPI_ProjectPointOnCurve projection(sample, curve, first, last);
                if (!projection.NbPoints()) continue;
                const double offset = projection.LowerDistance();
                if (!std::isfinite(offset) || offset < 0.4 * h || offset > 3.0 * h) continue;
                const double score = std::abs(offset - 2.0 * h) + 0.25 * to_anchor;
                if (score < best) {
                    best = score;
                    best_v = v;
                    best_edge = projection.NearestPoint();
                    best_offset = offset;
                }
            } catch (const Standard_Failure&) {
                continue;
            }
        }
        if (!std::isfinite(best)) continue;
        used.insert(best_v);
        const auto& p = study->body.pos;
        out["samples"].push_back({{"at", {p[3 * best_v], p[3 * best_v + 1], p[3 * best_v + 2]}},
                                  {"edge_at", {best_edge.X(), best_edge.Y(), best_edge.Z()}},
                                  {"edge_topo", edge_id}, {"offset_mm", best_offset},
                                  {"thickness_mm", study->field.thickness[best_v]}});
    }
    out["unavailable_reason"] = out["samples"].empty() ? json("no_local_measured_samples") : json(nullptr);
    return out;
}

// Wall-thickness study of one body: the inscribed-sphere field (geom/wall_thickness.h) on a
// refined copy of the display tessellation (thickness_study), published as a SCLR
// "thickness" chunk on that refined body. `resolution_mm` is the sample spacing (<= 0 picks
// ~120k samples); `min_wall_mm` > 0 also extracts the connected regions thinner than it.
// A solid block reads its full span (a 40 mm cube -> ~40 mm); NaN = no opposing wall
// (an open sheet).
json doc_eval_thickness(const std::string& doc_id, int body_id, double resolution_mm,
                        double min_wall_mm) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (!std::isfinite(resolution_mm) || resolution_mm < 0.0)
        throw OpError("invalid_op", "resolution must be a non-negative number of mm",
                      {{"reason", "bad resolution"}});
    if (!std::isfinite(min_wall_mm) || min_wall_mm < 0.0)
        throw OpError("invalid_op", "min_wall_mm must be a non-negative number of mm",
                      {{"reason", "bad min_wall_mm"}});
    const CompileResult& r = ensure_compiled(s);
    const auto study = thickness_study(s, r, body_id, resolution_mm);
    const chudware::geom::ThicknessResult& f = study->field;
    const std::vector<float>& values = f.thickness;
    const std::size_t n = values.size();

    // Vertex -> B-rep face id (1-based TopExp index, the doc_query `topo` key).
    std::vector<uint32_t> face_of(n, 0u);
    for (const aicm::FaceRec& fr : study->body.faces)
        for (std::size_t t = fr.first_tri; t < std::size_t{fr.first_tri} + fr.tri_count; ++t)
            for (int k = 0; k < 3; ++k) face_of[study->body.idx[3 * t + k]] = fr.face_id;

    float vmin = 0.0f, vmax = 0.0f;
    double weighted = 0.0, weight = 0.0;
    std::size_t n_sampled = 0, min_vertex = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const float v = values[i];
        if (!std::isfinite(v)) continue;
        if (n_sampled == 0 || v < vmin) {
            vmin = v;
            min_vertex = i;
        }
        vmax = n_sampled == 0 ? v : std::max(vmax, v);
        weighted += study->areas[i] * v;
        weight += study->areas[i];
        ++n_sampled;
    }

    const auto vec3 = [](const float* p) { return json::array({p[0], p[1], p[2]}); };
    const auto wall_direction = [&](std::size_t i) { return wall_direction_json(f, i); };
    // Knife edge / taper: the two sides converge (> ~25 deg apart) instead of running parallel.
    const auto kind = [&](std::size_t i) { return f.opposing_cos[i] > -0.9f ? "taper" : "wall"; };

    auto chunk = aicm::scalar_chunk(study->body.body_id, "thickness", values, vmin, vmax);
    json out{{"aicm_path", field_write_temp_aicm(s, study->body, std::move(chunk))}};
    if (n_sampled > 0) {
        out["min_thickness_mm"] = static_cast<double>(vmin);
        out["max_thickness_mm"] = static_cast<double>(vmax);
        out["mean_thickness_mm"] = weight > 0.0 ? weighted / weight : static_cast<double>(vmin);
        const std::size_t i = min_vertex;
        out["minimum_sample"] = {{"vertex_index", i},
                                 {"at", vec3(&study->body.pos[3 * i])},
                                 {"opposite_at", vec3(&f.opposite[3 * i])},
                                 {"ball_center", vec3(&f.center[3 * i])},
                                 {"wall_direction", wall_direction(i)},
                                 {"face_id", face_of[i]},
                                 {"opposing_cos", f.opposing_cos[i]},
                                 {"kind", kind(i)}};
    } else {
        out["min_thickness_mm"] = nullptr;
        out["max_thickness_mm"] = nullptr;
        out["mean_thickness_mm"] = nullptr;
        out["minimum_sample"] = nullptr;
    }
    out["n_sampled"] = n_sampled;
    out["measurement_basis"] = {
        {"method", "inscribed_sphere"},
        {"spacing_mm", study->spacing_mm},
        {"requested_spacing_mm", resolution_mm > 0.0 ? json(resolution_mm) : json(nullptr)},
        {"budget_limited", study->budget_limited},
        {"n_vertices", n},
        {"n_unmeasured", n - n_sampled},
        {"wall_separation_deg", chudware::geom::ThicknessOptions{}.wall_separation_deg}};

    if (min_wall_mm > 0.0) {
        const auto regions = chudware::geom::thin_regions(
            study->body.pos.vec(), study->body.idx.vec(), study->tri_group,
            values, study->areas, min_wall_mm, 1.5 * study->spacing_mm);
        constexpr std::size_t kMaxRegions = 24;
        json rows = json::array();
        double thin_area = 0.0;
        for (const auto& reg : regions) {
            thin_area += reg.area;
            if (rows.size() >= kMaxRegions) continue;
            const std::size_t i = reg.min_vertex;
            json faces = json::array();
            for (const uint32_t g : reg.groups)
                if (g < study->body.faces.size()) faces.push_back(study->body.faces[g].face_id);
            rows.push_back({{"min_thickness_mm", reg.min_thickness},
                            {"at", vec3(&study->body.pos[3 * i])},
                            {"opposite_at", vec3(&f.opposite[3 * i])},
                            {"wall_direction", wall_direction(i)},
                            {"centroid", reg.centroid},
                            {"bbox", {{"min", reg.lo}, {"max", reg.hi}}},
                            {"area_mm2", reg.area},
                            {"face_ids", faces},
                            {"kind", kind(i)},
                            {"opposing_cos", f.opposing_cos[i]}});
        }
        out["min_wall_mm"] = min_wall_mm;
        out["thin_area_mm2"] = thin_area;
        out["n_thin_regions"] = regions.size();
        out["thin_regions"] = std::move(rows);
    }
    return out;
}

// Thickness at caller-supplied samples of a raw triangle mesh (services/dfam min_wall): the
// blockers are the mesh refined to `resolution` with per-triangle normals (a raw mesh shares
// vertices across creases, so its vertex normals would be wrong at every sharp edge).
json doc_mesh_wall_thickness(const json& params) {
    const auto floats = [&](const char* key) {
        std::vector<float> out;
        const auto it = params.find(key);
        if (it == params.end() || !it->is_array() || it->size() % 3 != 0)
            throw OpError("invalid_op", std::string(key) + " must be a flat [x,y,z,...] array",
                          {{"reason", std::string("bad ") + key}});
        out.reserve(it->size());
        for (const json& v : *it) {
            const double value = v.is_number() ? v.get<double>() : std::numeric_limits<double>::quiet_NaN();
            if (!std::isfinite(value) || std::abs(value) > std::numeric_limits<float>::max())
                throw OpError("invalid_op", std::string(key) + " must hold finite mesh coordinates",
                              {{"reason", std::string("bad ") + key}});
            out.push_back(static_cast<float>(value));
        }
        return out;
    };
    std::vector<float> vertices, points, normals;
    std::vector<uint32_t> triangles;
    if (const auto path = params.find("data_path"); path != params.end()) {
        // Little-endian: float vertices, uint32 triangles, float points, float normals.
        const auto counts = params.value("counts", std::vector<uint64_t>());
        std::error_code ec;
        const auto file = std::filesystem::u8path(path->get<std::string>());
        const uint64_t bytes = std::filesystem::file_size(file, ec);
        if (ec || counts.size() != 3 || counts[0] > bytes || counts[1] > bytes ||
            counts[2] > bytes || 12 * (counts[0] + counts[1] + 2 * counts[2]) != bytes)
            throw OpError("invalid_op", "data_path must hold the arrays that counts describes",
                          {{"reason", "bad data_path"}});
        std::ifstream in(file, std::ios::binary);
        const auto take = [&](auto& out, uint64_t n) {
            out.resize(3 * n);
            in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(12 * n));
        };
        take(vertices, counts[0]);
        take(triangles, counts[1]);
        take(points, counts[2]);
        take(normals, counts[2]);
        for (const auto* values : {&vertices, &points, &normals})
            if (!in || !std::all_of(values->begin(), values->end(),
                                    [](float v) { return std::isfinite(v); }))
                throw OpError("invalid_op", "data_path must hold finite mesh coordinates",
                              {{"reason", "bad data_path"}});
    } else {
        vertices = floats("vertices");
        points = floats("points");
        normals = floats("normals");
        const auto it = params.find("triangles");
        if (it == params.end() || !it->is_array() || it->size() % 3 != 0)
            throw OpError("invalid_op", "triangles must be a flat [a,b,c,...] index array",
                          {{"reason", "bad triangles"}});
        triangles.reserve(it->size());
        for (const json& j : *it) {
            // An index no mesh can have stands for anything that is not an index.
            const bool valid = j.is_number_integer() && j.get<long long>() >= 0 &&
                               j.get<long long>() < std::numeric_limits<uint32_t>::max();
            triangles.push_back(valid ? j.get<uint32_t>() : std::numeric_limits<uint32_t>::max());
        }
    }
    if (points.size() != normals.size())
        throw OpError("invalid_op", "points and normals must have the same length",
                      {{"reason", "points/normals mismatch"}});
    const double resolution = params.value("resolution", 0.0);
    if (!std::isfinite(resolution) || resolution < 0.0)
        throw OpError("invalid_op", "resolution must be a non-negative number of mm",
                      {{"reason", "bad resolution"}});

    // One vertex triple per triangle, carrying the triangle's own normal.
    const std::size_t nv = vertices.size() / 3;
    const std::size_t nt = triangles.size() / 3;
    for (std::size_t i = 0; i < 3 * nt; ++i)
        if (triangles[i] >= nv)
            throw OpError("invalid_op", "triangle index out of range",
                          {{"reason", "bad triangles"}, {"triangle", i / 3}});
    chudware::geom::ThicknessMesh mesh;
    mesh.pos.resize(9 * nt);
    mesh.nrm.resize(9 * nt);
    std::vector<uint8_t> degenerate(nt);  // no wall to offer
    constexpr std::size_t kBlock = 4096;
    chudware::pool::shared().parallel_for(static_cast<int>((nt + kBlock - 1) / kBlock), [&](int block) {
        const std::size_t first = static_cast<std::size_t>(block) * kBlock;
        for (std::size_t t = first; t < std::min(nt, first + kBlock); ++t) {
            const float* v[3];
            for (int k = 0; k < 3; ++k) v[k] = &vertices[3 * static_cast<std::size_t>(triangles[3 * t + k])];
            double e1[3], e2[3];
            for (int k = 0; k < 3; ++k) {
                e1[k] = static_cast<double>(v[1][k]) - v[0][k];
                e2[k] = static_cast<double>(v[2][k]) - v[0][k];
            }
            const double c[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2],
                                 e1[0] * e2[1] - e1[1] * e2[0]};
            const double len = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
            degenerate[t] = !(len > 0.0);
            for (int k = 0; k < 3; ++k)
                for (int a = 0; a < 3; ++a) {
                    mesh.pos[9 * t + 3 * k + a] = v[k][a];
                    mesh.nrm[9 * t + 3 * k + a] = static_cast<float>(c[a] / len);
                }
        }
    });
    // A vertex with the normal it had in the last triangle blocks nothing new.
    std::vector<uint32_t> last(nv, std::numeric_limits<uint32_t>::max());
    std::vector<bool> repeated;
    repeated.reserve(3 * nt);
    mesh.idx.reserve(3 * nt);
    mesh.tri_group.reserve(nt);
    for (std::size_t t = 0; t < nt; ++t) {
        if (degenerate[t]) continue;
        const std::size_t at = 3 * mesh.idx.size();
        if (at != 9 * t)
            for (std::vector<float>* values : {&mesh.pos, &mesh.nrm})
                std::copy_n(values->begin() + 9 * t, 9, values->begin() + at);
        const float* n = &mesh.nrm[at];
        for (int k = 0; k < 3; ++k) {
            uint32_t& before = last[triangles[3 * t + k]];
            const float* m = before < mesh.idx.size() ? &mesh.nrm[3 * static_cast<std::size_t>(before)] : nullptr;
            repeated.push_back(m && m[0] == n[0] && m[1] == n[1] && m[2] == n[2]);
            before = static_cast<uint32_t>(mesh.idx.size());
            mesh.idx.push_back(before);
        }
        mesh.tri_group.push_back(static_cast<uint32_t>(t));
    }
    mesh.pos.resize(3 * mesh.idx.size());
    mesh.nrm.resize(3 * mesh.idx.size());
    std::vector<uint32_t>().swap(last);
    std::vector<float>().swap(vertices);
    const double area = chudware::geom::mesh_area(mesh);
    double h = 0.0;
    auto blockers = chudware::geom::refine_to_budget(std::move(mesh), resolution, h);
    // Query samples need only the coordinates and normals. Release connectivity
    // before allocating the spatial indexes.
    std::vector<uint32_t>().swap(blockers.idx);
    std::vector<uint32_t>().swap(blockers.tri_group);
    // Refinement appends its vertices, so the first ones are still those of the triangles.
    // The others keep their order, which decides between equally near blockers.
    const std::size_t n_blockers = blockers.n_verts();
    std::size_t kept = 0;
    for (std::size_t i = 0; i < n_blockers; ++i) {
        if (i < repeated.size() && repeated[i]) continue;
        for (std::vector<float>* values : {&blockers.pos, &blockers.nrm})
            std::copy_n(values->begin() + 3 * i, 3, values->begin() + 3 * kept);
        ++kept;
    }
    blockers.pos.resize(3 * kept);
    blockers.nrm.resize(3 * kept);

    double lo[3] = {1e300, 1e300, 1e300}, hi[3] = {-1e300, -1e300, -1e300};
    for (std::size_t i = 0; i + 2 < blockers.pos.size(); i += 3)
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], static_cast<double>(blockers.pos[i + k]));
            hi[k] = std::max(hi[k], static_cast<double>(blockers.pos[i + k]));
        }
    const double diag = blockers.pos.empty()
                            ? 0.0
                            : std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) +
                                        (hi[1] - lo[1]) * (hi[1] - lo[1]) +
                                        (hi[2] - lo[2]) * (hi[2] - lo[2]));
    // Coverage runs among the query samples, so its reach and tolerance follow their spacing.
    const std::size_t nq = points.size() / 3;
    const double query_spacing = nq ? std::sqrt(area / static_cast<double>(nq)) : h;
    chudware::geom::ThicknessOptions opt;
    opt.coverage_radius_mm = std::max(10.0 * query_spacing, 0.1 * diag);
    opt.coverage_tolerance_mm = 0.1 * std::max(h, query_spacing);
    const chudware::geom::ThicknessResult f =
        chudware::geom::measure_wall_thickness(blockers.pos, blockers.nrm, points, normals, opt);

    json thickness = json::array(), opposing = json::array(), direction = json::array();
    for (json* values : {&thickness, &opposing, &direction})
        values->get_ref<json::array_t&>().reserve(nq);
    for (std::size_t i = 0; i < nq; ++i) {
        thickness.push_back(std::isfinite(f.thickness[i]) ? json(f.thickness[i]) : json(nullptr));
        opposing.push_back(std::isfinite(f.opposing_cos[i]) ? json(f.opposing_cos[i])
                                                             : json(nullptr));
        direction.push_back(wall_direction_json(f, i));
    }
    return json{{"ok", true},
                {"thickness", std::move(thickness)},
                {"opposing_cos", std::move(opposing)},
                {"wall_direction", std::move(direction)},
                {"spacing_mm", h},
                {"n_blockers", n_blockers}};
}

json doc_push_pull(const std::string& doc_id, int body_id, int topo_id, double distance,
                   bool commit, long expect_revision) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (expect_revision >= 0 && expect_revision != s.revision)
        throw OpError("stale_revision",
                      "expect_revision " + std::to_string(expect_revision) +
                          " != current " + std::to_string(s.revision),
                      {{"current_revision", s.revision}});
    // plan_push_pull compiles + resolves the face owner (throws OpError on a bad
    // body_id/topo_id), never mutating the doc.
    PushPullPlan plan = plan_push_pull(s.doc, env_from_doc(s.doc), body_id, topo_id, distance);

    // The draggable plan fields (axis is JSON null when not axis-aligned).
    auto add_plan_fields = [&](json& out) {
        out["feature_id"] = plan.owner_fid;
        out["feature_type"] = plan.ftype;
        out["param"] = plan.param;
        out["axis"] = plan.has_axis ? json(plan.axis) : json(nullptr);
        out["old_value"] = plan.old_value;
        out["new_value"] = plan.new_value;
        out["distance"] = distance;
        out["clamped"] = plan.clamped;
    };
    auto merge = [](json& out, const json& resp) {
        for (auto it = resp.begin(); it != resp.end(); ++it) out[it.key()] = it.value();
    };

    if (!plan.draggable) {
        json out = {{"ok", true}, {"draggable", false}, {"reason", plan.reason}};
        if (!plan.owner_fid.empty()) out["feature_id"] = plan.owner_fid;
        if (!plan.ftype.empty()) out["feature_type"] = plan.ftype;
        return out;
    }

    // A zero-distance drag is a no-op preview: report the plan + a fresh rebuild, no
    // mutation / no revision bump.
    if (std::abs(plan.new_value - plan.old_value) < 1e-12) {
        CompileResult r = compile_session(s);
        json out = {{"ok", true}, {"draggable", true}};
        add_plan_fields(out);
        merge(out, ops_response(s, r, json::object(), /*with_tess=*/true));
        return out;
    }

    // Apply the param delta on a working copy (transactional — a throw leaves the
    // session untouched). Keep a dim object's shape; clear any stale expr.
    json working = s.doc;
    json* nf = find_feature(working, plan.owner_fid);
    if (!nf) {  // owner came from the owner map, so this should not happen
        json out = {{"ok", true}, {"draggable", false},
                    {"reason", "owner feature '" + plan.owner_fid + "' vanished before edit"},
                    {"feature_id", plan.owner_fid}, {"feature_type", plan.ftype}};
        return out;
    }
    if (!nf->contains("params") || !(*nf)["params"].is_object()) (*nf)["params"] = json::object();
    json& p = (*nf)["params"];
    if (p.contains(plan.param) && p[plan.param].is_object()) {
        p[plan.param]["value"] = plan.new_value;
        p[plan.param]["expr"] = nullptr;
    } else {
        p[plan.param] = {{"value", plan.new_value}, {"expr", nullptr}};
    }

    // The working copy can hold the original through a rejected drag.
    // Preview samples need no serialized undo snapshot.
    if (commit) push_undo(s);
    s.doc.swap(working);
    s.revision += 1;
    s.dirty = true;

    CompileResult r = compile_session(s);

    // A value that collapses the body (no surviving solid) rolls back fully — the body
    // stays at its last valid size (instant3d.py _result_is_degenerate / _rollback_edit).
    if (r.body_count == 0) {
        s.doc.swap(working);
        s.revision += 1;  // the rollback is itself a revision step (Python contract)
        if (commit) s.undo_stack.pop_back();
        CompileResult rb = compile_session(s);
        json out = {{"ok", true}, {"draggable", false},
                    {"reason", "the new value removes all material (the body would vanish) — "
                               "drag limited to the last valid size"},
                    {"feature_id", plan.owner_fid}, {"feature_type", plan.ftype}};
        merge(out, ops_response(s, rb, json::object(), /*with_tess=*/true));
        return out;
    }

    json out = {{"ok", true}, {"draggable", true}};
    add_plan_fields(out);
    out["committed"] = commit;
    merge(out, ops_response(s, r, json::object(), /*with_tess=*/true));
    return out;
}

}  // namespace chudware::doc

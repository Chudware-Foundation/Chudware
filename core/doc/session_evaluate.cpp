// Geometry evaluation. See session.h for the public interface.

#include "doc/session.h"
#include "doc/session_internal.h"
#include "doc/session_analysis_internal.h"

#include "geom/airfoil.h"
#include "geom/booleans.h"
#include "geom/common_check.h"
#include "geom/dress.h"
#include "geom/edge_analysis.h"
#include "geom/geometry_analysis.h"
#include "geom/minimum_distance.h"
#include "geom/line_volumes.h"
#include "geom/self_check.h"
#include "util/thread_pool.h"

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepAlgoAPI_Common.hxx>
#include <BRepAlgoAPI_Section.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepCheck_ListOfStatus.hxx>
#include <BRepCheck_Result.hxx>
#include <BRepCheck_Shell.hxx>
#include <BRepCheck_Status.hxx>
#include <BRepClass3d_SolidClassifier.hxx>
#include <BRepExtrema_DistShapeShape.hxx>
#include <BRepGProp.hxx>
#include <BRepLProp_SLProps.hxx>
#include <BRepTools.hxx>
#include <BRepTopAdaptor_FClass2d.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <GProp_GProps.hxx>
#include <GeomAbs_CurveType.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <IntCurvesFace_Intersector.hxx>
#include <ShapeFix_Solid.hxx>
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
#include <TopoDS_Shell.hxx>
#include <TopoDS_Solid.hxx>
#include <gp_Ax2.hxx>
#include <gp_Ax3.hxx>
#include <gp_Dir.hxx>
#include <gp_Mat.hxx>
#include <gp_Lin.hxx>
#include <gp_Pln.hxx>
#include <gp_Pnt.hxx>
#include <gp_Pnt2d.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <exception>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace chudware::doc {

using nlohmann::json;
using namespace session_detail;

namespace session_detail {

static std::optional<IntegrityWorldSolidKey> integrity_world_solid_key(const TopoDS_Shape& shape) {
    IntegrityWorldSolidKey key{shape, {}};
    const gp_Trsf& placement = shape.Location().Transformation();
    for (int row = 1; row <= 3; ++row)
        for (int col = 1; col <= 4; ++col) {
            const double value = placement.Value(row, col);
            if (!std::isfinite(value)) return std::nullopt;
            key.placement[(row - 1) * 4 + col - 1] = value;
        }
    // Exact numeric world placement, NOT TopLoc chain identity, quantization, a
    // bbox/volume signature, document revision, or relative placement of a pair.
    return key;
}

}  // namespace session_detail

// Evaluation must inspect surviving geometry, not apply the export acceptance gate.
// Assembly body IDs are public identities (patterns are sparse), never vector ordinals.
struct EvalShapeSet {
    CompileResult compiled;
    std::vector<int> body_ids;
    json source_failures = json::array();
    bool complete = true;
};

static EvalShapeSet gather_eval_shapes(Session& s) {
    EvalShapeSet result;
    auto failure = [&](json row, const std::string& reason) {
        row["reason"] = reason;
        result.source_failures.push_back(std::move(row));
        result.complete = false;
    };
    if (!s.is_assembly()) {
        result.compiled = compile_session(s);
        for (const auto& status : result.compiled.statuses)
            if (!status.ok) failure({{"feature_id", status.id}}, status.error);
        for (std::size_t i = 0; i < result.compiled.shapes.size(); ++i)
            result.body_ids.push_back(static_cast<int>(i + 1));
        return result;
    }
    ensure_assembly_current(s);
    const AssemblyResult& ar = *s.asm_result;
    if (!ar.converged) failure(json::object(), "assembly_not_converged");
    for (const auto& status : ar.component_status)
        if (!status.ok)
            failure({{"component_id", status.id}},
                    status.error.value_or("component_source_incomplete"));
    for (const auto& status : ar.feature_status)
        if (!status.ok) failure({{"feature_id", status.id}}, status.error);
    for (const auto& mate : ar.mate_status)
        if (mate.status == "unresolved" || mate.status == "conflicting" ||
            mate.status == "unsatisfied")
            failure({{"mate_id", mate.id}, {"status", mate.status}}, mate.reason);
    for (const auto& body : ar.bodies) {
        const json provenance{{"body_id", body.body_id}, {"component_id", body.component_id}};
        try {
            TopoDS_Shape shape = placed_world_shape(body, std::nullopt);
            if (shape.IsNull()) {
                failure(provenance, "null_source_shape");
                continue;
            }
            result.compiled.shapes.push_back(std::move(shape));
            result.body_ids.push_back(body.body_id);
        } catch (const Standard_Failure& e) {
            failure(provenance, e.GetMessageString() ? e.GetMessageString() : "world_placement_failed");
        } catch (const std::exception& e) {
            failure(provenance, e.what());
        }
    }
    return result;
}

static std::size_t eval_shape_index(const EvalShapeSet& shapes, const std::string& doc_id,
                                    int body_id) {
    if (shapes.compiled.shapes.empty())
        throw_no_bodies(doc_id, shapes.compiled, "evaluate");
    if (body_id <= 0) return shapes.body_ids.size() - 1;
    const auto it = std::find(shapes.body_ids.begin(), shapes.body_ids.end(), body_id);
    if (it == shapes.body_ids.end())
        throw OpError("invalid_op", "body_id " + std::to_string(body_id) +
                      " is not a surviving body in the document",
                      {{"body_ids", shapes.body_ids}});
    return static_cast<std::size_t>(it - shapes.body_ids.begin());
}

// engine/doc/evaluate.py::check via worker.py::_eval_check. BRepCheck_Analyzer +
// free-edge / tiny-edge / sliver-face census. Returns {"issues":[{kind,severity,text}]}.
json doc_eval_check(const std::string& doc_id, int body_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    const EvalShapeSet shapes = gather_eval_shapes(s);
    const std::size_t index = eval_shape_index(shapes, doc_id, body_id);
    const TopoDS_Shape& shape = shapes.compiled.shapes[index];

    json issues = json::array();

    // BRepCheck: walk the analyzer result tree, emit one "brep_check" error per non-OK
    // sub-result status (mirrors _collect_brep_issues).
    const bool valid = (s.compiled && checked_valid(*s.compiled, shape)) || ::geom::brep_valid(shape);
    if (!valid) {
        const BRepCheck_Analyzer analyzer(shape);
        try {
            const Handle(BRepCheck_Result)& res = analyzer.Result(shape);
            if (!res.IsNull()) {
                for (res->InitContextIterator(); res->MoreShapeInContext();
                     res->NextShapeInContext()) {
                    const TopoDS_Shape& sub = res->ContextualShape();
                    try {
                        const Handle(BRepCheck_Result)& res2 = analyzer.Result(sub);
                        if (!res2.IsNull()) {
                            const BRepCheck_ListOfStatus& sts =
                                res2->IsStatusOnShape(sub) ? res2->StatusOnShape(sub) : res2->Status();
                            for (BRepCheck_ListOfStatus::Iterator it(sts); it.More(); it.Next()) {
                                if (it.Value() != BRepCheck_NoError) {
                                    issues.push_back(json{
                                        {"kind", "brep_check"},
                                        {"severity", "error"},
                                        {"text", "BRepCheck status " +
                                                     std::to_string(static_cast<int>(it.Value()))}});
                                }
                            }
                        }
                    } catch (const Standard_Failure&) {
                    }
                }
            }
        } catch (const Standard_Failure&) {
        }
        if (issues.empty())
            issues.push_back(json{{"kind", "brep_check"}, {"severity", "error"},
                                  {"text", "BRepCheck analyzer reported invalid topology"}});
    }

    // INTERNAL/EXTERNAL imprints do not bound the skin. Count boundary occurrences
    // so embedded edges cannot hide a genuine single-use edge on another face.
    TopTools_IndexedMapOfShape edge_map;
    TopExp::MapShapes(shape, TopAbs_EDGE, edge_map);
    const auto boundary_uses = ::geom::edge_boundary_uses(shape, edge_map);
    int free_edges = 0;
    for (int ei = 1; ei <= edge_map.Extent(); ++ei) {
        const TopoDS_Edge& edge = TopoDS::Edge(edge_map.FindKey(ei));
        if (!BRep_Tool::Degenerated(edge) && boundary_uses[ei].is_free())
            ++free_edges;
    }
    if (free_edges > 0)
        issues.push_back(json{{"kind", "free_edges"},
                              {"severity", "warning"},
                              {"text", std::to_string(free_edges) +
                                           " free edge(s) detected (open shell)"}});

    // Tiny-edge census (< 0.01 mm).
    constexpr double TINY_EDGE_MM = 0.01;
    int tiny_edges = 0;
    for (int ei = 1; ei <= edge_map.Extent(); ++ei) {
        const TopoDS_Edge& edge = TopoDS::Edge(edge_map.FindKey(ei));
        if (!BRep_Tool::Degenerated(edge) && eval_edge_length(edge) < TINY_EDGE_MM) ++tiny_edges;
    }
    if (tiny_edges > 0) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%d tiny edge(s) shorter than %g mm", tiny_edges,
                      TINY_EDGE_MM);
        issues.push_back(json{{"kind", "tiny_edges"}, {"severity", "warning"}, {"text", buf}});
    }

    // Sliver-face census (< 0.01 mm^2).
    constexpr double SLIVER_AREA_MM2 = 0.01;
    TopTools_IndexedMapOfShape face_map;
    TopExp::MapShapes(shape, TopAbs_FACE, face_map);
    int sliver_faces = 0;
    for (int fi = 1; fi <= face_map.Extent(); ++fi) {
        GProp_GProps gp;
        BRepGProp::SurfaceProperties(face_map.FindKey(fi), gp);
        if (gp.Mass() < SLIVER_AREA_MM2) ++sliver_faces;
    }
    if (sliver_faces > 0) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%d sliver face(s) smaller than %g mm\xc2\xb2",
                      sliver_faces, SLIVER_AREA_MM2);
        issues.push_back(json{{"kind", "sliver_faces"}, {"severity", "warning"}, {"text", buf}});
    }

    return json{{"issues", issues}, {"body_id", shapes.body_ids[index]},
                {"complete", shapes.complete}, {"source_failures", shapes.source_failures}};
}

json doc_eval_geometry_analysis(const std::string& doc_id, const json& options) {
    DocLock lk;
    Session& s = require_session(doc_id);
    const EvalShapeSet shapes = gather_eval_shapes(s);
    if (shapes.compiled.shapes.empty())
        throw_no_bodies(doc_id, shapes.compiled, "geometry analysis");
    try {
        // Bodies measured before (doc_bbox, mass) need no second search for their extents.
        const std::vector<TopoDS_Shape>& bodies = shapes.compiled.shapes;
        std::vector<Bnd_Box> bounds(bodies.size());
        if (s.compiled && s.compiled->shapes.size() == bodies.size() &&
            s.compiled->exact_body_bounds.size() == bodies.size())
            for (std::size_t i = 0; i < bodies.size(); ++i)
                if (bodies[i].IsSame(s.compiled->shapes[i]))
                    bounds[i] = s.compiled->exact_body_bounds[i];
        fill_exact_bounds(bodies, bounds);
        json result = chudware::geom::geometry_analysis(bodies, shapes.body_ids, bounds, options);
        result["complete"] = shapes.complete;
        result["source_failures"] = shapes.source_failures;
        result["doc_id"] = doc_id;
        result["revision"] = s.revision;
        return result;
    } catch (const std::invalid_argument& e) {
        throw OpError("invalid_op", e.what());
    }
}

json doc_eval_sheet_metal_bends(const std::string& doc_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (s.is_assembly())
        throw OpError("invalid_op", "eval_sheet_metal_bends requires a part", json::object());
    // Hydrated display caches do not contain this side channel. Do not discard
    // the saved solve state or force a potentially long rebuild for a read.
    if (s.compiled_partial)
        throw OpError("invalid_op", "eval_sheet_metal_bends: bend records unavailable in saved display cache",
                      json::object());
    const CompileResult& r = ensure_compiled(s);
    if (!r.ok)
        throw OpError("invalid_op", "eval_sheet_metal_bends: part compilation failed", json::object());
    json records = json::array();
    for (const auto& b : r.sheet_metal_bends) {
        records.push_back({
            {"feature_id", b.feature_id}, {"angle_deg", b.angle},
            {"radius_mm", b.radius}, {"thickness_mm", b.thickness},
            {"bend_allowance_mm", b.bend_allowance},
            {"wall_length_mm", b.wall_length}, {"position", b.position},
            {"start", {b.p_start.x(), b.p_start.y(), b.p_start.z()}},
            {"end", {b.p_end.x(), b.p_end.y(), b.p_end.z()}},
            {"axis", {b.e_dir.x(), b.e_dir.y(), b.e_dir.z()}},
            {"length_dir", {b.length_dir.x(), b.length_dir.y(), b.length_dir.z()}},
            {"fold_dir", {b.fold_dir.x(), b.fold_dir.y(), b.fold_dir.z()}},
            {"parent_index", b.parent_index}});
    }
    return {{"doc_id", doc_id}, {"revision", s.revision}, {"records", std::move(records)}};
}

// ── eval_edge_analysis ───────────────────────────────────────────────────────────────────
// The signed, exact edge-by-edge answer to "where is this part's geometry a stress riser /
// a missing fillet?": per manifold edge the interior dihedral in the material (90 = outside
// corner, 180 = tangent, 270 = sharp inside corner) from outward face normals on the edges'
// own pcurves (geom/edge_analysis.cpp), plus every concave blend face with its radius.
// doc_adjacency answers a coarser question (a centroid-dot convex test, last body only, no
// angle, no location). Every row names its topology by body + 1-based topo id AND by the same
// stable sid describe_part / query_geometry hand back, and carries the owning feature from the
// compile's owner map, so an agent can go straight from a finding to an add_features fillet.
// Contract: contracts/worker_rpc.md "eval_edge_analysis".
json doc_eval_edge_analysis(const std::string& doc_id, const json& params) {
    DocLock lk;
    Session& s = require_session(doc_id);
    const auto bad = [](const std::string& why, json detail = json::object()) {
        return OpError("invalid_op", "eval_edge_analysis: " + why, std::move(detail));
    };

    int want_body = 0;
    if (params.contains("body") && !params["body"].is_null()) {
        if (!params["body"].is_number_integer() || params["body"].get<int>() < 1)
            throw bad("body must be a positive integer body id");
        want_body = params["body"].get<int>();
    }
    double min_dev = 5.0;
    if (params.contains("min_dihedral_dev_deg") && !params["min_dihedral_dev_deg"].is_null()) {
        if (!params["min_dihedral_dev_deg"].is_number()) throw bad("min_dihedral_dev_deg must be numeric");
        min_dev = params["min_dihedral_dev_deg"].get<double>();
        if (!std::isfinite(min_dev) || min_dev < 0.0 || min_dev >= 90.0)
            throw bad("min_dihedral_dev_deg must be in [0, 90)");
    }
    long long limit = 200, cursor = 0;
    if (params.contains("limit") && !params["limit"].is_null()) {
        if (!params["limit"].is_number_integer() || params["limit"].get<long long>() < 1 ||
            params["limit"].get<long long>() > 2000)
            throw bad("limit must be an integer in [1, 2000]");
        limit = params["limit"].get<long long>();
    }
    if (params.contains("cursor") && !params["cursor"].is_null()) {
        if (!params["cursor"].is_number_integer() || params["cursor"].get<long long>() < 0)
            throw bad("cursor must be a nonnegative integer (the previous page's next_cursor)");
        cursor = params["cursor"].get<long long>();
    }
    if (params.contains("include_ligaments") && !params["include_ligaments"].is_boolean())
        throw bad("include_ligaments must be boolean");
    const bool include_ligaments = params.value("include_ligaments", false);
    std::set<std::string> kinds = {"concave", "convex"};
    if (params.contains("kinds") && !params["kinds"].is_null()) {
        if (!params["kinds"].is_array() || params["kinds"].empty())
            throw bad("kinds must be a nonempty array of concave|convex|smooth");
        kinds.clear();
        for (const json& k : params["kinds"]) {
            const std::string name = k.is_string() ? k.get<std::string>() : std::string();
            if (name != "concave" && name != "convex" && name != "smooth")
                throw bad("kinds entries must be concave, convex or smooth", {{"got", k}});
            kinds.insert(name);
        }
    }

    const EvalShapeSet shapes = gather_eval_shapes(s);
    if (shapes.compiled.shapes.empty())
        throw_no_bodies(doc_id, shapes.compiled, "edge analysis");
    std::vector<std::size_t> selected;
    for (std::size_t k = 0; k < shapes.body_ids.size(); ++k)
        if (want_body == 0 || shapes.body_ids[k] == want_body) selected.push_back(k);
    if (selected.empty())
        throw bad("body " + std::to_string(want_body) + " is not a surviving body in the document",
                  {{"body_ids", shapes.body_ids}});

    // (body ordinal, 1-based topo id) -> owning feature id, from the compile's owner map.
    // Assemblies carry no part owner map: owner_feature is null there.
    std::map<std::pair<int, int>, std::string> face_owner, edge_owner;
    if (!s.is_assembly() && shapes.compiled.owner_map.is_object()) {
        for (auto it = shapes.compiled.owner_map.begin(); it != shapes.compiled.owner_map.end(); ++it) {
            for (const char* key : {"faces", "edges"}) {
                const auto rows = it.value().find(key);
                if (rows == it.value().end() || !rows->is_array()) continue;
                auto& dst = key[0] == 'f' ? face_owner : edge_owner;
                for (const json& pr : *rows)
                    if (pr.is_array() && pr.size() == 2 && pr[0].is_number_integer() &&
                        pr[1].is_number_integer())
                        dst.emplace(std::make_pair(pr[0].get<int>(), pr[1].get<int>()), it.key());
            }
        }
    }

    struct Candidate { int rank; double deviation; int body_id; int edge_id; std::size_t shape_index; json row; };
    std::vector<Candidate> candidates;
    struct BlendCandidate { double radius; int body_id; int face_id; std::size_t shape_index; json row; };
    std::vector<BlendCandidate> blend_candidates;
    struct LigamentBody { int body_id; std::size_t shape_index; json report; };
    std::vector<LigamentBody> ligament_bodies;
    json bodies = json::array();
    json unclassified = json::array();
    long long unclassified_count = 0;
    const auto rank_of = [](const std::string& kind) { return kind == "concave" ? 0 : kind == "convex" ? 1 : 2; };

    // Copies of a part share their geometry: measure the ligaments of the first and move its
    // points. That measurement uses all threads by itself; the other bodies are shared out.
    const bool ligaments = include_ligaments && cursor == 0;
    struct Analysis { std::size_t original; json result; std::exception_ptr error; };
    std::vector<Analysis> analyses(selected.size());
    const auto analyze = [&](std::size_t i, bool with_ligaments) {
        try {
            analyses[i].result = chudware::geom::edge_analysis(shapes.compiled.shapes[selected[i]],
                {{"min_dihedral_dev_deg", min_dev}, {"include_ligaments", with_ligaments}});
        } catch (...) { analyses[i].error = std::current_exception(); }
    };
    std::vector<std::size_t> originals, others;
    for (std::size_t i = 0; i < selected.size(); ++i) {
        const TopoDS_Shape& shape = shapes.compiled.shapes[selected[i]];
        const auto original = !ligaments ? originals.end()
            : std::find_if(originals.begin(), originals.end(), [&](std::size_t o) {
                  const TopoDS_Shape& first = shapes.compiled.shapes[selected[o]];
                  return first.IsPartner(shape) && first.Orientation() == shape.Orientation();
              });
        analyses[i].original = original == originals.end() ? i : *original;
        (ligaments && original == originals.end() ? originals : others).push_back(i);
    }
    for (const std::size_t i : originals) analyze(i, true);
    pool::shared().parallel_for(static_cast<int>(others.size()), [&](int i) { analyze(others[i], false); });
    std::vector<json> measured(ligaments ? selected.size() : 0);
    for (const std::size_t i : originals)
        if (!analyses[i].error) measured[i] = analyses[i].result["ligaments"];

    for (std::size_t i = 0; i < selected.size(); ++i) {
        const std::size_t k = selected[i];
        const int body_id = shapes.body_ids[k];
        const TopoDS_Shape& shape = shapes.compiled.shapes[k];
        json& analysis = analyses[i].result;
        try {
            if (analyses[i].error) std::rethrow_exception(analyses[i].error);
            if (const std::size_t original = analyses[i].original; ligaments && original != i) {
                const TopLoc_Location& at_original = shapes.compiled.shapes[selected[original]].Location();
                const gp_Trsf move = (shape.Location() * at_original.Inverted()).Transformation();
                json report = measured[original];
                for (json& row : report["rows"])
                    for (const char* key : {"point", "other_point"}) {
                        json& at = row[key];
                        const gp_Pnt p = gp_Pnt(at[0], at[1], at[2]).Transformed(move);
                        at = json::array({p.X(), p.Y(), p.Z()});
                    }
                analysis["ligaments"] = std::move(report);
            }
        } catch (const std::invalid_argument& e) {
            throw bad(e.what());
        } catch (const Standard_Failure& e) {
            throw bad(std::string("kernel failure on body ") + std::to_string(body_id) + ": " +
                      (e.GetMessageString() ? e.GetMessageString() : "unknown"),
                      {{"reason", "kernel_failure"}, {"body", body_id}});
        }
        int n_concave = 0, n_convex = 0, n_smooth = 0;
        for (json& row : analysis["edges"]) {
            const std::string kind = row.value("kind", std::string());
            (kind == "concave" ? n_concave : kind == "convex" ? n_convex : n_smooth)++;
            if (!kinds.count(kind)) continue;
            candidates.push_back({rank_of(kind), row.value("deviation_deg", 0.0), body_id,
                                  row.value("edge_id", 0), k, std::move(row)});
        }
        for (json& row : analysis["concave_blends"])
            blend_candidates.push_back({row.value("radius_mm", 0.0), body_id, row.value("face_id", 0),
                                        k, std::move(row)});
        if (cursor == 0 && analysis.contains("ligaments"))
            ligament_bodies.push_back({body_id, k, std::move(analysis["ligaments"])});
        for (const json& u : analysis["unclassified_edges"]) {
            ++unclassified_count;
            if (unclassified.size() < 50)
                unclassified.push_back({{"body", body_id}, {"topo", u.value("edge_id", 0)},
                                        {"reason", u.value("reason", std::string())}});
        }
        bodies.push_back({{"body_id", body_id},
                          {"face_count", analysis.value("face_count", 0)},
                          {"edge_count", analysis.value("edge_count", 0)},
                          {"concave_edges", n_concave},
                          {"convex_edges", n_convex},
                          {"smooth_edges", n_smooth},
                          {"concave_blends", static_cast<int>(analysis["concave_blends"].size())},
                          {"unclassified_edges", static_cast<int>(analysis["unclassified_edges"].size())}});
    }

    // Most stress-relevant first: concave, then by how sharp (largest deviation), stable on ids.
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        if (a.rank != b.rank) return a.rank < b.rank;
        if (a.deviation != b.deviation) return a.deviation > b.deviation;
        if (a.body_id != b.body_id) return a.body_id < b.body_id;
        return a.edge_id < b.edge_id;
    });
    const std::size_t total = candidates.size();
    const std::size_t first = static_cast<std::size_t>(std::min<long long>(cursor, static_cast<long long>(total)));
    const std::size_t last = static_cast<std::size_t>(std::min<long long>(
        static_cast<long long>(first) + limit, static_cast<long long>(total)));

    // Per-body lazy sid tables: faces share describe_faces' ordering with TopExp::MapShapes
    // (one occurrence per face in a solid), edges use the unique MapShapes order.
    std::map<std::size_t, std::vector<std::string>> face_sids;
    std::map<std::size_t, TopTools_IndexedMapOfShape> edge_maps;
    const auto name_faces = [&](std::size_t k, std::vector<std::string>& sids) {
        try {
            for (const TopoInfo& info : describe_faces(shapes.compiled.shapes[k]))
                sids.push_back(selector_sid(info));
        } catch (const Standard_Failure&) {}
    };
    // The bodies of this page's edges and of the measured ligaments, together.
    for (std::size_t i = first; i < last; ++i) face_sids[candidates[i].shape_index];
    std::size_t ligament_rows = 0;
    for (const auto& body : ligament_bodies) {
        const auto rows = body.report.find("rows");
        if (rows == body.report.end() || rows->empty()) continue;
        if (ligament_rows >= 2000) break;
        ligament_rows += rows->size();
        face_sids[body.shape_index];
    }
    std::vector<std::pair<const std::size_t, std::vector<std::string>>*> unnamed;
    for (auto& entry : face_sids) unnamed.push_back(&entry);
    pool::shared().parallel_for(static_cast<int>(unnamed.size()),
                                [&](int i) { name_faces(unnamed[i]->first, unnamed[i]->second); });
    const auto face_sid_of = [&](std::size_t k, int face_id) -> std::string {
        const auto [it, fresh] = face_sids.try_emplace(k);
        if (fresh) name_faces(k, it->second);
        return face_id >= 1 && static_cast<std::size_t>(face_id) <= it->second.size()
                   ? it->second[static_cast<std::size_t>(face_id) - 1] : std::string();
    };
    const auto edge_sid_of = [&](std::size_t k, int edge_id) -> std::string {
        auto it = edge_maps.find(k);
        if (it == edge_maps.end()) {
            it = edge_maps.try_emplace(k).first;
            TopExp::MapShapes(shapes.compiled.shapes[k], TopAbs_EDGE, it->second);
        }
        if (edge_id < 1 || edge_id > it->second.Extent()) return {};
        try {
            return make_selector(edge_info(TopoDS::Edge(it->second.FindKey(edge_id)), edge_id - 1))
                .value("sid", std::string());
        } catch (const Standard_Failure&) { return {}; }
    };
    const auto owner_or_null = [](const std::map<std::pair<int, int>, std::string>& table, int body_id,
                                  int topo) -> json {
        const auto it = table.find({body_id, topo});
        return it == table.end() ? json(nullptr) : json(it->second);
    };

    json edges_out = json::array();
    for (std::size_t i = first; i < last; ++i) {
        Candidate& c = candidates[i];
        json row = std::move(c.row);
        const json face_ids = row["face_ids"];
        row.erase("face_ids");
        row.erase("edge_id");
        row["body"] = c.body_id;
        row["topo"] = c.edge_id;
        row["sid"] = edge_sid_of(c.shape_index, c.edge_id);
        row["faces"] = json::array({face_sid_of(c.shape_index, face_ids[0].get<int>()),
                                    face_sid_of(c.shape_index, face_ids[1].get<int>())});
        row["face_topo"] = face_ids;
        json owner = owner_or_null(edge_owner, c.body_id, c.edge_id);
        for (int f = 0; f < 2 && owner.is_null(); ++f)
            owner = owner_or_null(face_owner, c.body_id, face_ids[f].get<int>());
        row["owner_feature"] = owner;
        edges_out.push_back(std::move(row));
    }

    // Concave blends ride on the first page only; the smallest radius (the worst) first.
    json blends_out = json::array();
    bool blends_truncated = false;
    if (cursor == 0) {
        std::sort(blend_candidates.begin(), blend_candidates.end(),
                  [](const BlendCandidate& a, const BlendCandidate& b) {
                      if (a.radius != b.radius) return a.radius < b.radius;
                      if (a.body_id != b.body_id) return a.body_id < b.body_id;
                      return a.face_id < b.face_id;
                  });
        constexpr std::size_t kMaxBlends = 500;
        blends_truncated = blend_candidates.size() > kMaxBlends;
        for (std::size_t i = 0; i < blend_candidates.size() && i < kMaxBlends; ++i) {
            BlendCandidate& b = blend_candidates[i];
            json row = std::move(b.row);
            const json adjacent = row["adjacent_face_ids"], tangent = row["tangent_face_ids"];
            row.erase("adjacent_face_ids");
            row.erase("tangent_face_ids");
            row.erase("face_id");
            row["body"] = b.body_id;
            row["topo"] = b.face_id;
            row["face_sid"] = face_sid_of(b.shape_index, b.face_id);
            row["owner_feature"] = owner_or_null(face_owner, b.body_id, b.face_id);
            row["adjacent_faces"] = json::array();
            for (const json& id : adjacent) row["adjacent_faces"].push_back(face_sid_of(b.shape_index, id.get<int>()));
            row["tangent_faces"] = json::array();
            for (const json& id : tangent) row["tangent_faces"].push_back(face_sid_of(b.shape_index, id.get<int>()));
            row["adjacent_face_topo"] = adjacent;
            blends_out.push_back(std::move(row));
        }
    }
    // Ligaments are finite-face distances, not certified through-material paths.
    // Keep each body's completeness/budget diagnostics and cap the combined output.
    json ligament_out = {{"rows", json::array()}, {"bodies", json::array()},
                         {"truncated", false}};
    for (auto& body : ligament_bodies) {
        json report = std::move(body.report);
        json rows = report.value("rows", json::array());
        report.erase("rows");
        report["body"] = body.body_id;
        ligament_out["bodies"].push_back(std::move(report));
        for (json& row : rows) {
            if (ligament_out["rows"].size() >= 2000) {
                ligament_out["truncated"] = true;
                break;
            }
            const int face = row.value("face_id", 0);
            const int other = row.value("other_face_id", 0);
            row["body"] = body.body_id;
            row["face_sid"] = face_sid_of(body.shape_index, face);
            row["other_face_sid"] = face_sid_of(body.shape_index, other);
            row["owner_feature"] = owner_or_null(face_owner, body.body_id, face);
            row["other_owner_feature"] = owner_or_null(face_owner, body.body_id, other);
            ligament_out["rows"].push_back(std::move(row));
        }
    }

    return json{{"ok", true},
                {"doc_id", doc_id},
                {"revision", s.revision},
                {"complete", shapes.complete},
                {"source_failures", shapes.source_failures},
                {"min_dihedral_dev_deg", min_dev},
                {"kinds", json(kinds)},
                {"bodies", std::move(bodies)},
                {"total_edges", total},
                {"edges", std::move(edges_out)},
                {"truncated", last < total},
                {"next_cursor", last < total ? json(last) : json(nullptr)},
                {"concave_blends", std::move(blends_out)},
                {"blends_truncated", blends_truncated},
                {"ligaments", std::move(ligament_out)},
                {"unclassified_count", unclassified_count},
                {"unclassified_edges", std::move(unclassified)}};
}

// ── eval_solid_health ────────────────────────────────────────────────────────────────────
// "Is this body actually a sound closed solid?" — the question every downstream consumer
// (an FEA mesher, a CAM toolpath, a STEP/STL export) silently assumes the answer to, and
// which nothing in the API could answer. doc_eval_check returns a bare issue LIST: no
// counts, no offending sids, no shell/solid census, no volume. This returns the census that
// JUSTIFIES the verdict, per body, naming every offender by its stable sid so the agent can
// hover/measure it instead of being handed an unactionable number.
//
// The watertight rule is the oriented-skin-use one the kernel trusts everywhere
// (geom::edge_boundary_uses / geom::is_watertight in geom/dress.h): a seam has two uses on
// one face, a boolean imprint INTERNAL to its face has none and does not open the skin, and
// a degenerate edge (cone apex / sphere pole) is ignored. The per-edge walk below also
// yields each offending edge for its sid.
//
// body_id is the public world-body ID (1..n for parts, sparse for assembly patterns).
// <= 0 reports EVERY surviving body, deliberately unlike eval_check's last-body default.
// Completeness and source failures cover the whole document even when selecting one body.
static const char* health_status_text(BRepCheck_Status st) {
    switch (st) {
        case BRepCheck_NoError:                    return "no_error";
        case BRepCheck_NotClosed:                  return "not_closed";
        case BRepCheck_RedundantEdge:              return "redundant_edge";
        case BRepCheck_InvalidMultiConnexity:      return "invalid_multi_connexity";
        case BRepCheck_BadOrientation:             return "bad_orientation";
        case BRepCheck_BadOrientationOfSubshape:   return "bad_orientation_of_subshape";
        case BRepCheck_UnorientableShape:          return "unorientable_shape";
        default:                                   return nullptr;
    }
}

// Interference kinds are named the way OCCT names its own interference tables (V/V, V/E,
// E/E, V/F, E/F, F/F, V/S, E/S, F/S, S/S) so a reader can map a reported kind straight onto
// the algorithm's vocabulary. Lower dimension first.
const char* session_detail::si_shape_kind(TopAbs_ShapeEnum t) {
    switch (t) {
        case TopAbs_VERTEX: return "vertex";
        case TopAbs_EDGE:   return "edge";
        case TopAbs_WIRE:   return "wire";
        case TopAbs_FACE:   return "face";
        case TopAbs_SHELL:  return "shell";
        case TopAbs_SOLID:  return "solid";
        default:            return "shape";
    }
}

// DumpErrors writes one alert per line; a JSON reason wants one line.
static std::string si_one_line(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        if (c == '\n' || c == '\r' || c == '\t') {
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// A census of individual solids, not component compounds. The graph records geometry,
// never fastening intent; even a complete report is not a manufacturing verdict.
// What the integrity census measures of one solid. After a `fault`, what came before it is set.
struct IntegrityMeasure {
    std::optional<bool> valid;
    std::optional<GProp_GProps> volume;
    Bnd_Box box;
    std::exception_ptr fault;
};

// Measure the solids on the pool; a null one is left out. A placed copy of a solid is as valid
// as the first one. Its volume and centroid are integrated where it is, to the same last digit.
static std::vector<IntegrityMeasure> measure_integrity_solids(const std::vector<TopoDS_Shape>& solids) {
    std::map<std::pair<const TopoDS_TShape*, TopAbs_Orientation>, std::size_t> first;
    std::vector<std::size_t> same_as(solids.size()), distinct, wanted;
    for (std::size_t k = 0; k < solids.size(); ++k) {
        same_as[k] = k;
        if (solids[k].IsNull()) continue;
        wanted.push_back(k);
        const gp_Trsf& at = solids[k].Location().Transformation();
        if (at.ScaleFactor() == 1.0 && !at.IsNegative())
            same_as[k] = first.try_emplace({solids[k].TShape().get(), solids[k].Orientation()}, k)
                             .first->second;
        if (same_as[k] == k) distinct.push_back(k);
    }
    std::vector<IntegrityMeasure> out(solids.size());
    pool::shared().parallel_for(static_cast<int>(distinct.size()), [&](int i) {
        IntegrityMeasure& own = out[distinct[i]];
        try {
            own.valid = BRepCheck_Analyzer(solids[distinct[i]]).IsValid();
        } catch (...) {
            own.fault = std::current_exception();
        }
    });
    for (const std::size_t k : wanted) {
        out[k].valid = out[same_as[k]].valid;
        out[k].fault = out[same_as[k]].fault;
    }
    pool::shared().parallel_for(static_cast<int>(wanted.size()), [&](int i) {
        const TopoDS_Shape& solid = solids[wanted[i]];
        IntegrityMeasure& own = out[wanted[i]];
        if (own.fault) return;
        try {
            GProp_GProps volume;
            BRepGProp::VolumeProperties(solid, volume);
            own.volume = volume;
            // Analytic geometry, no tessellation; retain tolerances for
            // conservative broadphase lower bounds.
            BRepBndLib::Add(solid, own.box, Standard_False);
        } catch (...) {
            own.fault = std::current_exception();
        }
    });
    return out;
}

// The distance of two solids and, if asked for, the volume they share. `phase` says how far it
// got. Throws when that fails or takes longer than `budget_s`, which `expired` then tells.
class IntegrityPairMeasure {
public:
    explicit IntegrityPairMeasure(double budget_s)
        : budget_s_(budget_s), budget_(new SelfIntersectBudget(budget_s)) {}

    bool expired() const {
        return budget_->broke() ||
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count() >= budget_s_;
    }
    void run(const ::geom::DistanceOperand& a, const ::geom::DistanceOperand& b, bool check_overlap) {
        distance = ::geom::minimum_distance(a, b, false, [&] {
            if (expired()) throw std::runtime_error("pair_timeout");
        });
        if (expired()) throw std::runtime_error("pair_timeout");
        if (!std::isfinite(distance) || distance < 0.0)
            throw std::runtime_error("invalid_distance");
        distance_ok = true;
        if (!check_overlap) return;
        phase = "overlap";
        TopTools_ListOfShape args, tools;
        args.Append(a.shape);
        tools.Append(b.shape);
        BRepAlgoAPI_Common common;
        common.SetArguments(args);
        common.SetTools(tools);
        common.SetRunParallel(Standard_False);
        common.SetNonDestructive(Standard_True);  // preserve immutable cached TShapes
        common.Build(budget_->Start());
        if (expired()) throw std::runtime_error("pair_timeout");
        if (!common.IsDone() || common.HasErrors() || common.Shape().IsNull())
            throw std::runtime_error("common_not_done");
        GProp_GProps properties;
        BRepGProp::VolumeProperties(common.Shape(), properties);
        overlap = std::abs(properties.Mass());
        if (!std::isfinite(overlap)) throw std::runtime_error("invalid_overlap_volume");
        if (const auto lines = chudware::geom::corrected_common_volume(a.shape, b.shape, common.Shape())) {
            overlap = *lines;
            approximate = true;
        }
    }

    double distance = 0.0, overlap = 0.0;
    bool distance_ok = false, approximate = false;
    const char* phase = "distance";

private:
    const double budget_s_;
    const std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
    Handle(SelfIntersectBudget) budget_;
};

json doc_eval_model_integrity(const std::string& doc_id, const json& params) {
    DocLock lk;
    Session& s = require_session(doc_id);
    // Consume before argument validation: a failed call must not bridge back to
    // evidence from an older successful call. Publish only at the successful end.
    auto previous = std::move(s.integrity_memo);
    auto next = std::make_unique<IntegrityMemo>();
    constexpr std::size_t no_memo = std::numeric_limits<std::size_t>::max();
    std::size_t reused_solids = 0;
    auto number = [&](const char* key, double fallback, double maximum, bool positive) {
        if (params.contains(key) && !params[key].is_number())
            throw OpError("invalid_op", std::string(key) + " must be numeric");
        const double v = params.value(key, fallback);
        if (!std::isfinite(v) || v > maximum || (positive ? v <= 0 : v < 0))
            throw OpError("invalid_op", std::string(key) + " is outside the supported range");
        return v;
    };
    const double proximity = number("proximity_mm", 0.05, 1000.0, false);
    const double budget_s = number("pair_budget_s", 2.0, 60.0, true);
    if (params.contains("include_nearest") && !params["include_nearest"].is_boolean())
        throw OpError("invalid_op", "include_nearest must be boolean");
    const bool include_nearest = params.value("include_nearest", true);
    json out{{"ok", true}, {"complete", true}, {"doc_id", doc_id},
             {"revision", s.revision},
             {"proximity_mm", proximity}, {"solids", json::array()},
             {"non_solids", json::array()}, {"pairs", json::array()},
             {"pair_failures", json::array()}, {"source_failures", json::array()},
             {"islands", json::array()}, {"isolated_solids", json::array()},
             {"nearest", json::array()},
             {"assembly", {{"components", json::array()}, {"mates", json::array()},
                           {"converged", nullptr}}},
             {"limitations", json::array({
                 "Solid IDs are scoped to the current document revision, not persistent across edits.",
                 "Islands and isolation describe the geometric proximity graph, not attachment or load paths.",
                 "Measured gaps above the kernel tolerance (1e-7 mm) are proximity, never contact; smaller ones are reported as 0. Booleans use kernel tolerances.",
                 "BRep validity is not a self-intersection, manufacturability, or structural safety proof.",
                 "Pair distances and the proximity graph assess solids only; non-solid remnants are listed separately.",
                 "Pair time budgets use cooperative OCCT cancellation, not a hard process deadline.",
                 "Assembly provenance names the owning top-level component/source; nested leaf body identity is unavailable."
             })}};
    struct Solid {
        TopoDS_Shape shape;
        Bnd_Box box;
        std::string id;
        bool usable = false;
        std::size_t previous_index = std::numeric_limits<std::size_t>::max();
        std::size_t next_index = std::numeric_limits<std::size_t>::max();
    };
    std::vector<Solid> solids;
    std::vector<IntegrityMeasure> measured;  // for each solid, unless the memo has it
    auto measure = [&](const std::vector<TopoDS_Shape>& sources) {
        std::vector<TopoDS_Shape> found;
        for (const TopoDS_Shape& source : sources) {
            if (source.IsNull()) continue;
            TopTools_IndexedMapOfShape map;
            TopExp::MapShapes(source, TopAbs_SOLID, map);
            for (int k = 1; k <= map.Extent(); ++k) {
                TopoDS_Shape solid = map.FindKey(k);
                if (previous && found.size() < IntegrityMemo::max_solids) {
                    const auto key = integrity_world_solid_key(solid);
                    if (key && previous->indices.count(*key)) solid.Nullify();
                }
                found.push_back(std::move(solid));
            }
        }
        measured = measure_integrity_solids(found);
    };
    auto source_failure = [&](json provenance, const std::string& reason) {
        provenance["reason"] = reason;
        out["source_failures"].push_back(std::move(provenance));
        out["complete"] = false;
    };
    auto collect = [&](const TopoDS_Shape& shape, int bid, const std::string& component,
                       const std::string& name, const std::string& path, int ordinal) {
        json provenance{{"body_id", bid}, {"component_id", component.empty() ? json(nullptr) : json(component)},
                        {"component_name", name.empty() ? json(nullptr) : json(name)},
                        {"source_path", path.empty() ? json(nullptr) : json(path)},
                        {"source_ordinal", ordinal}};
        if (shape.IsNull()) {
            source_failure(provenance, "null_source_shape");
            return;
        }
        TopTools_IndexedMapOfShape map;
        TopExp::MapShapes(shape, TopAbs_SOLID, map);
        for (int k = 1; k <= map.Extent(); ++k) {
            if (solids.size() >= IntegrityMemo::max_solids) {
                previous.reset();
                next.reset();
            }
            Solid solid;
            solid.shape = map.FindKey(k);
            solid.id = "b" + std::to_string(bid) + "/s" + std::to_string(k);
            json row = provenance;
            row.update({{"id", solid.id}, {"solid_index", k}, {"bbox", nullptr},
                        {"volume_mm3", nullptr}, {"centroid_mm", nullptr}, {"brep_valid", nullptr}});
            try {
                const auto key = integrity_world_solid_key(solid.shape);
                IntegritySolidMetrics metrics;
                bool valid = true;
                if (previous && key) {
                    const auto found = previous->indices.find(*key);
                    if (found != previous->indices.end()) {
                        solid.previous_index = found->second;
                        metrics = previous->solids[found->second];
                    }
                }
                if (solid.previous_index != no_memo) {
                    solid.box = metrics.box;
                    row["brep_valid"] = true;
                    row["volume_mm3"] = metrics.volume;
                    row["centroid_mm"] = {metrics.centroid.X(), metrics.centroid.Y(), metrics.centroid.Z()};
                    ++reused_solids;
                } else {
                    const IntegrityMeasure& own = measured.at(solids.size());
                    if (own.valid) row["brep_valid"] = valid = *own.valid;
                    if (!own.volume) std::rethrow_exception(own.fault);
                    metrics.centroid = own.volume->CentreOfMass();
                    metrics.volume = own.volume->Mass();
                    const gp_Pnt& c = metrics.centroid;
                    const double volume = metrics.volume;
                    if (!std::isfinite(volume) || !std::isfinite(c.X()) ||
                        !std::isfinite(c.Y()) || !std::isfinite(c.Z()))
                        throw std::runtime_error("nonfinite_mass_properties");
                    row["volume_mm3"] = volume;
                    row["centroid_mm"] = {c.X(), c.Y(), c.Z()};
                    if (own.fault) std::rethrow_exception(own.fault);
                    solid.box = own.box;
                    if (solid.box.IsVoid() || solid.box.IsOpen())
                        throw std::runtime_error("unbounded_or_empty_solid_bbox");
                    metrics.box = solid.box;
                }
                double x0, y0, z0, x1, y1, z1;
                solid.box.Get(x0, y0, z0, x1, y1, z1);
                if (!std::isfinite(x0) || !std::isfinite(y0) || !std::isfinite(z0) ||
                    !std::isfinite(x1) || !std::isfinite(y1) || !std::isfinite(z1))
                    throw std::runtime_error("nonfinite_solid_bbox");
                row["bbox"] = {{"min", {x0, y0, z0}}, {"max", {x1, y1, z1}}};
                solid.usable = valid && metrics.volume > 0.0;
                if (!solid.usable)
                    source_failure(row, valid ? "nonpositive_solid_volume" : "invalid_brep");
                else if (next && key) {
                    const auto inserted = next->indices.emplace(*key, next->solids.size());
                    solid.next_index = inserted.first->second;
                    if (inserted.second) next->solids.push_back(metrics);
                }
            } catch (const Standard_Failure& e) {
                source_failure(row, e.GetMessageString() ? e.GetMessageString() : "solid_census_failed");
            } catch (const std::exception& e) {
                source_failure(row, e.what());
            }
            out["solids"].push_back(std::move(row));
            solids.push_back(std::move(solid));
        }
        // Maximal non-solid remnants only: don't misreport the skin of a solid as
        // an independent shell, or a shell's faces as independent loose faces.
        TopTools_IndexedMapOfShape remnants;
        std::function<void(const TopoDS_Shape&)> walk = [&](const TopoDS_Shape& node) {
            if (node.ShapeType() == TopAbs_SOLID) return;
            if (node.ShapeType() == TopAbs_COMPOUND || node.ShapeType() == TopAbs_COMPSOLID) {
                for (TopoDS_Iterator it(node); it.More(); it.Next()) walk(it.Value());
            } else {
                remnants.Add(node);
            }
        };
        walk(shape);
        for (int k = 1; k <= remnants.Extent(); ++k) {
            json row = provenance;
            row["kind"] = si_shape_kind(remnants.FindKey(k).ShapeType());
            row["remnant_index"] = k;
            out["non_solids"].push_back(std::move(row));
        }
        if (map.IsEmpty()) source_failure(provenance, "source_has_no_solids");
    };
    if (s.is_assembly()) {
        ensure_assembly_current(s);
        const AssemblyResult& ar = *s.asm_result;
        out["assembly"]["converged"] = ar.converged;
        if (!ar.converged) out["complete"] = false;
        for (const FeatureStatus& status : ar.feature_status)
            if (!status.ok) source_failure({{"feature_id", status.id}}, status.error);
        std::map<std::string, std::string> paths;
        int ordinal = 0;
        std::map<std::string, int> ordinals;
        for (const json& component : s.doc.value("components", json::array())) {
            const std::string id = component.value("id", std::string());
            const json source = component.value("source", json::object());
            paths[id] = source.value("path", source.value("embedded", std::string()));
            ordinals[id] = ++ordinal;
            const bool suppressed = component.value("suppressed", false);
            json row{{"id", id}, {"name", component.value("name", id)},
                     {"source_path", paths[id]}, {"suppressed", suppressed},
                     {"status", suppressed ? "suppressed" : "missing"}, {"reason", nullptr}};
            bool contributed = false;
            for (const auto& body : ar.bodies)
                if (body.component_id == id && !body.shape_local.IsNull()) contributed = true;
            for (const auto& status : ar.component_status)
                if (status.id == id && !suppressed) {
                    row["status"] = status.ok && contributed ? "ok" : "failed";
                    row["reason"] = status.error ? json(*status.error) : json(nullptr);
                }
            if (!suppressed && row["status"] != "ok") source_failure(row, "component_source_incomplete");
            out["assembly"]["components"].push_back(std::move(row));
        }
        for (const auto& mate : ar.mate_status) {
            out["assembly"]["mates"].push_back({{"id", mate.id}, {"type", mate.type},
                {"status", mate.status}, {"reason", mate.reason},
                {"residual", mate.residual}, {"dangling_refs", mate.dangling_refs}});
            if (mate.status == "unresolved" || mate.status == "conflicting" ||
                mate.status == "unsatisfied") out["complete"] = false;
        }
        std::vector<TopoDS_Shape> placed(ar.bodies.size());
        std::vector<std::optional<std::string>> misplaced(ar.bodies.size());
        for (std::size_t i = 0; i < ar.bodies.size(); ++i) {
            try {
                placed[i] = placed_world_shape(ar.bodies[i], std::nullopt);
            } catch (const Standard_Failure& e) {
                misplaced[i] = e.GetMessageString() ? e.GetMessageString() : "world_placement_failed";
            }
        }
        measure(placed);
        for (std::size_t i = 0; i < ar.bodies.size(); ++i) {
            const auto& body = ar.bodies[i];
            if (misplaced[i]) {
                source_failure({{"component_id", body.component_id}}, *misplaced[i]);
                continue;
            }
            // Authored IDs may themselves contain '#': prefer the exact component,
            // then strip only the synthetic instance suffix to find its authored seed.
            std::string source_id = body.component_id;
            if (!paths.count(source_id)) {
                const auto suffix = source_id.rfind('#');
                if (suffix != std::string::npos) source_id.resize(suffix);
            }
            const auto path = paths.find(source_id);
            const auto ordinal = ordinals.find(source_id);
            try {
                collect(placed[i], body.body_id, body.component_id,
                        body.name, path == paths.end() ? "" : path->second,
                        ordinal == ordinals.end() ? 0 : ordinal->second);
            } catch (const Standard_Failure& e) {
                source_failure({{"component_id", body.component_id}},
                               e.GetMessageString() ? e.GetMessageString() : "world_placement_failed");
            }
        }
    } else {
        CompileResult r = compile_session(s);
        for (const auto& status : r.statuses)
            if (!status.ok) source_failure({{"feature_id", status.id}}, status.error);
        measure(r.shapes);
        for (std::size_t i = 0; i < r.shapes.size(); ++i)
            collect(r.shapes[i], static_cast<int>(i + 1), "", "", s.path, static_cast<int>(i + 1));
    }
    const std::size_t n = solids.size();
    if (n == 0) {
        out["ok"] = false;
        out["complete"] = false;
        out["reason"] = "no_solids";
    }
    struct PairEvidence {
        bool distance_ok = false;
        double distance = 0.0;
    };
    std::map<std::pair<std::size_t, std::size_t>, PairEvidence> distances;
    std::size_t candidates = 0, exact_pairs = 0, failed_pairs = 0, nearest_attempts = 0;
    std::size_t computed_exact_pairs = 0, reused_exact_pairs = 0;
    auto lower_bound = [&](std::size_t a, std::size_t b) {
        if (!solids[a].usable || !solids[b].usable) return 0.0;
        return solids[a].box.Distance(solids[b].box);
    };
    std::vector<std::unique_ptr<::geom::DistanceOperand>> operands(n);
    auto operand = [&](std::size_t i) -> const ::geom::DistanceOperand& {
        if (!operands[i]) operands[i] = std::make_unique<::geom::DistanceOperand>(solids[i].shape);
        return *operands[i];
    };
    auto known_pair = [&](std::size_t a, std::size_t b) -> std::optional<IntegrityPairMetrics> {
        if (!previous || solids[a].previous_index == no_memo || solids[b].previous_index == no_memo)
            return std::nullopt;
        const auto found =
            previous->pairs.find(std::minmax(solids[a].previous_index, solids[b].previous_index));
        if (found == previous->pairs.end()) return std::nullopt;
        return found->second;
    };
    std::map<std::pair<std::size_t, std::size_t>, IntegrityPairMetrics> measured_pairs;
    auto evaluate = [&](std::size_t a, std::size_t b, bool check_overlap) -> PairEvidence {
        const auto key = std::minmax(a, b);
        auto cached = distances.find(key);
        if (cached != distances.end()) return cached->second;
        PairEvidence evidence;
        IntegrityPairMeasure measure(budget_s);
        try {
            if (!solids[a].usable || !solids[b].usable)
                throw std::runtime_error("invalid_solid_source");
            const std::optional<IntegrityPairMetrics> reused = known_pair(a, b);
            double overlap = 0.0;
            bool approximate = false;
            if (reused) {
                evidence.distance = reused->distance;
                overlap = reused->overlap;
                approximate = reused->approximate;
            } else if (const auto made = measured_pairs.find(key);
                       check_overlap && made != measured_pairs.end()) {
                evidence.distance = made->second.distance;
                overlap = made->second.overlap;
                approximate = made->second.approximate;
            } else {
                measure.run(operand(a), operand(b), check_overlap);
                evidence.distance = measure.distance;
                overlap = measure.overlap;
                approximate = measure.approximate;
            }
            evidence.distance_ok = true;
            if (check_overlap) {
                if (reused) ++reused_exact_pairs;
                else ++computed_exact_pairs;
                ++exact_pairs;
                if (evidence.distance <= proximity || overlap > 0.0) {
                    // minimum_distance reports a gap within the kernel tolerance as 0. Every
                    // larger one remains proximity.
                    const char* relation = evidence.distance > 0.0 ? "proximity" :
                                           overlap > 0.0 ? "overlap" : "touching";
                    out["pairs"].push_back({{"a", solids[a].id}, {"b", solids[b].id},
                        {"distance_mm", evidence.distance}, {"overlap_volume_mm3", overlap},
                        {"relation", relation}});
                    if (approximate) out["pairs"].back()["volume_approximate"] = true;
                }
            }
            // A nearest-only distance is NOT full pair evidence. In particular it
            // cannot skip Common when a larger proximity makes this a candidate
            // on the next call. Failed/partial evidence never reaches this point.
            if ((check_overlap || reused) && next &&
                solids[a].next_index != no_memo && solids[b].next_index != no_memo) {
                const auto new_key = std::minmax(solids[a].next_index, solids[b].next_index);
                if (next->pairs.size() < IntegrityMemo::max_pairs || next->pairs.count(new_key)) {
                    next->pairs.emplace(new_key, IntegrityPairMetrics{evidence.distance, overlap, approximate});
                } else {
                    previous.reset();
                    next.reset();
                }
            }
        } catch (const Standard_Failure& e) {
            ++failed_pairs;
            out["complete"] = false;
            out["pair_failures"].push_back({{"a", solids[a].id}, {"b", solids[b].id},
                {"phase", measure.phase}, {"reason", measure.expired() ? "pair_timeout" :
                    (e.GetMessageString() ? e.GetMessageString() : "occt_failure")}});
            evidence = {measure.distance_ok, measure.distance};
        } catch (const std::exception& e) {
            ++failed_pairs;
            out["complete"] = false;
            out["pair_failures"].push_back({{"a", solids[a].id}, {"b", solids[b].id},
                {"phase", measure.phase}, {"reason", e.what()}});
            evidence = {measure.distance_ok, measure.distance};
        }
        distances.emplace(key, evidence);
        return evidence;
    };
    // The pairs do not depend on each other, so they are measured side by side. The report is
    // still made in order. A pair that fails here, or runs out of time beside the others, is
    // measured again on its own, so that only its own faults are reported.
    auto measure_pairs = [&](const std::vector<std::pair<std::size_t, std::size_t>>& wanted) {
        std::vector<std::pair<std::size_t, std::size_t>> pairs;
        std::vector<std::size_t> members;
        for (const auto& [a, b] : wanted) {
            if (!solids[a].usable || !solids[b].usable || known_pair(a, b)) continue;
            pairs.emplace_back(a, b);
            members.push_back(a);
            members.push_back(b);
        }
        if (pairs.size() < 2) return;
        std::sort(members.begin(), members.end());
        members.erase(std::unique(members.begin(), members.end()), members.end());
        std::vector<std::optional<IntegrityPairMetrics>> made(pairs.size());
        auto& pool = chudware::pool::shared();
        try {
            pool.parallel_for(static_cast<int>(members.size()), [&](int i) {
                try {
                    operand(members[static_cast<std::size_t>(i)]);
                } catch (...) {
                }
            });
            pool.parallel_for(static_cast<int>(pairs.size()), [&](int i) {
                const auto [a, b] = pairs[static_cast<std::size_t>(i)];
                if (!operands[a] || !operands[b]) return;
                try {
                    IntegrityPairMeasure measure(budget_s);
                    measure.run(*operands[a], *operands[b], true);
                    made[static_cast<std::size_t>(i)] = {measure.distance, measure.overlap, measure.approximate};
                } catch (...) {
                }
            });
        } catch (...) {
        }
        for (std::size_t i = 0; i < pairs.size(); ++i)
            if (made[i]) measured_pairs.emplace(pairs[i], *made[i]);
    };
    std::vector<std::pair<std::size_t, std::size_t>> close;
    for (std::size_t a = 0; a < n; ++a)
        for (std::size_t b = a + 1; b < n; ++b)
            if (lower_bound(a, b) <= proximity) close.emplace_back(a, b);
    candidates = close.size();
    measure_pairs(close);
    for (const auto& [a, b] : close) evaluate(a, b, true);
    std::map<std::string, std::size_t> indices;
    std::vector<std::vector<std::size_t>> adjacency(n);
    for (std::size_t i = 0; i < n; ++i) indices[solids[i].id] = i;
    for (const json& pair : out["pairs"]) {
        const auto a = indices.at(pair["a"].get<std::string>());
        const auto b = indices.at(pair["b"].get<std::string>());
        adjacency[a].push_back(b);
        adjacency[b].push_back(a);
    }
    std::vector<bool> seen(n, false);
    for (std::size_t i = 0; i < n; ++i) {
        if (adjacency[i].empty()) out["isolated_solids"].push_back(solids[i].id);
        if (seen[i]) continue;
        std::vector<std::size_t> stack{i};
        seen[i] = true;
        json members = json::array();
        while (!stack.empty()) {
            const auto a = stack.back();
            stack.pop_back();
            members.push_back(solids[a].id);
            for (auto b : adjacency[a]) if (!seen[b]) {
                seen[b] = true;
                stack.push_back(b);
            }
        }
        out["islands"].push_back({{"id", out["islands"].size() + 1}, {"solids", std::move(members)}});
    }
    if (include_nearest) for (std::size_t i = 0; i < n; ++i) {
        if (!adjacency[i].empty()) continue;
        json row{{"solid_id", solids[i].id}, {"nearest_id", nullptr}, {"distance_mm", nullptr},
                 {"status", n == 1 ? "no_other_solids" : "unknown"}};
        std::vector<std::pair<double, std::size_t>> order;
        order.reserve(n - 1);
        for (std::size_t j = 0; j < n; ++j)
            if (i != j) order.emplace_back(lower_bound(i, j), j);
        std::sort(order.begin(), order.end());
        double best = std::numeric_limits<double>::infinity();
        double unknown_bound = std::numeric_limits<double>::infinity();
        std::size_t best_id = n;
        for (const auto& candidate : order) {
            if (candidate.first > best) break;
            const auto key = std::minmax(i, candidate.second);
            if (!distances.count(key)) ++nearest_attempts;
            PairEvidence evidence = evaluate(i, candidate.second, false);
            if (!evidence.distance_ok) {
                unknown_bound = std::min(unknown_bound, candidate.first);
                continue;
            }
            if (evidence.distance < best) {
                best = evidence.distance;
                best_id = candidate.second;
            }
        }
        if (best_id != n) {
            if (unknown_bound > best) {
                row["status"] = "exact";
                row["nearest_id"] = solids[best_id].id;
                row["distance_mm"] = best;
            } else {
                row["candidate_best_id"] = solids[best_id].id;
                row["candidate_best_distance_mm"] = best;
            }
        }
        out["nearest"].push_back(std::move(row));
    }
    if (n == 1) out["limitations"].push_back("A single-solid census provides no inter-solid connectivity proof.");
    if (!out["complete"].get<bool>())
        out["limitations"].push_back("Incomplete geometry or pair work: reported islands/isolation may change when failures are resolved.");
    out["summary"] = {{"solid_count", n}, {"non_solid_count", out["non_solids"].size()},
        {"theoretical_pairs", n > 0 ? n * (n - 1) / 2 : 0}, {"candidate_pairs", candidates},
        {"exact_pairs", exact_pairs}, {"failed_pairs", failed_pairs},
        {"computed_exact_pairs", computed_exact_pairs}, {"reused_exact_pairs", reused_exact_pairs},
        {"reused_solids", reused_solids},
        {"nearest_distance_attempts", nearest_attempts}, {"island_count", out["islands"].size()},
        {"isolated_solid_count", out["isolated_solids"].size()}};
    // No success can be seeded by a failed source, mate, pair, or timeout. Even
    // cache hits are transplanted into THIS call's inventory, never merged with
    // older unvisited solids/pairs. Dropping the memo does not affect the report.
    if (out["complete"].get<bool>()) s.integrity_memo = std::move(next);
    return out;
}

json doc_eval_solid_health(const std::string& doc_id, int body_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    const EvalShapeSet shapes = gather_eval_shapes(s);
    if (shapes.compiled.shapes.empty())
        throw_no_bodies(doc_id, shapes.compiled, "solid health check");

    const int nbodies = static_cast<int>(shapes.body_ids.size());
    std::vector<std::size_t> want;
    if (body_id > 0) {
        want.push_back(eval_shape_index(shapes, doc_id, body_id));
    } else {
        for (std::size_t i = 0; i < shapes.body_ids.size(); ++i) want.push_back(i);
    }

    constexpr double TINY_EDGE_MM = 0.01;
    constexpr double SLIVER_AREA_MM2 = 0.01;
    constexpr double SI_BUDGET_S = 20.0;  // wall-clock cap per body on the CheckerSI run
    auto round6 = [](double x) { return std::abs(x) < 1e-9 ? 0.0 : std::round(x * 1e6) / 1e6; };

    // Forget the solids that only the memo still holds.
    TopTools_ListOfShape unused;
    for (decltype(s.self_checks)::Iterator it(s.self_checks); it.More(); it.Next())
        if (it.Key().TShape()->GetRefCount() == 1) unused.Append(it.Key());
    for (const TopoDS_Shape& solid : unused) s.self_checks.UnBind(solid);

    // A placed copy of a body is as healthy as the first one. Only faults are reported by
    // where they are, so copies of a body with a fault are checked for themselves.
    std::map<std::pair<const TopoDS_TShape*, TopAbs_Orientation>, std::size_t> faultless;
    const auto placed_only = [](const TopoDS_Shape& shape) {
        const gp_Trsf& at = shape.Location().Transformation();
        return at.ScaleFactor() == 1.0 && !at.IsNegative();
    };

    json bodies = json::array();
    bool all_watertight = shapes.complete;
    bool all_sound = shapes.complete;
    for (std::size_t index : want) {
        const int bid = shapes.body_ids[index];
        const TopoDS_Shape& shape = shapes.compiled.shapes[index];
        const auto same = std::make_pair(shape.TShape().get(), shape.Orientation());
        if (const auto known = faultless.find(same);
            known != faultless.end() && placed_only(shape)) {
            json copy = bodies[known->second];
            copy["body_id"] = bid;
            json& self = copy["self_intersection"];
            self["reused_solids"] = self["constituents_checked"];
            self["elapsed_ms"] = 0.0;
            all_watertight = all_watertight && copy["watertight"].get<bool>();
            all_sound = all_sound && copy["sound"].get<bool>();
            bodies.push_back(std::move(copy));
            continue;
        }
        json b = json::object();
        b["body_id"] = bid;

        TopTools_IndexedMapOfShape emap, fmap, vmap, shmap, somap;
        TopExp::MapShapes(shape, TopAbs_EDGE, emap);
        TopExp::MapShapes(shape, TopAbs_FACE, fmap);
        TopExp::MapShapes(shape, TopAbs_VERTEX, vmap);
        TopExp::MapShapes(shape, TopAbs_SHELL, shmap);
        TopExp::MapShapes(shape, TopAbs_SOLID, somap);
        b["faces"] = fmap.Extent();
        b["edges"] = emap.Extent();
        b["vertices"] = vmap.Extent();
        b["shells"] = shmap.Extent();
        b["solids"] = somap.Extent();

        TopTools_IndexedDataMapOfShapeListOfShape anc;
        TopExp::MapShapesAndAncestors(shape, TopAbs_EDGE, TopAbs_FACE, anc);
        const auto boundary_uses = ::geom::edge_boundary_uses(shape, emap);

        json free_sids = json::array();
        json nm_sids = json::array();
        json tiny_sids = json::array();
        int seam_edges = 0, degenerate_edges = 0;
        for (int ei = 1; ei <= emap.Extent(); ++ei) {
            const TopoDS_Shape& esh = emap.FindKey(ei);
            const TopoDS_Edge& edge = TopoDS::Edge(esh);
            std::string sid;
            try {
                sid = make_selector(chudware::doc::edge_info(edge, ei - 1))
                          .value("sid", std::string());
            } catch (const Standard_Failure&) {}
            const bool degenerate = BRep_Tool::Degenerated(edge);
            // Seam-ness is a property of the EDGE, not of how many times the ancestor map
            // happened to list its parent face (OCCT lists a seam's face twice as often as
            // not), so classify it BEFORE the incidence branches — otherwise a cylinder
            // reports "0 seam edges" while relying on the seam exception.
            bool is_seam = false;
            if (anc.Contains(esh)) {
                const TopTools_ListOfShape& fl = anc.FindFromKey(esh);
                for (TopTools_ListIteratorOfListOfShape it(fl); it.More(); it.Next()) {
                    if (BRep_Tool::IsClosed(edge, TopoDS::Face(it.Value()))) { is_seam = true; break; }
                }
            }
            if (is_seam) ++seam_edges;
            if (degenerate) ++degenerate_edges;
            if (!degenerate && eval_edge_length(edge) < TINY_EDGE_MM) tiny_sids.push_back(sid);
            if (boundary_uses[ei].boundary > 2) { nm_sids.push_back(sid); continue; }
            if (degenerate || !boundary_uses[ei].is_free()) continue;
            free_sids.push_back(sid);
        }
        b["free_edges"] = json{{"count", (int)free_sids.size()}, {"sids", free_sids}};
        b["non_manifold_edges"] = json{{"count", (int)nm_sids.size()}, {"sids", nm_sids}};
        b["tiny_edges"] = json{{"count", (int)tiny_sids.size()}, {"sids", tiny_sids}};
        b["seam_edges"] = seam_edges;
        b["degenerate_edges"] = degenerate_edges;

        json sliver_sids = json::array();
        try {
            for (const TopoInfo& fi : describe_faces(shape)) {
                if (fi.measure && *fi.measure < SLIVER_AREA_MM2)
                    sliver_sids.push_back(make_selector(fi).value("sid", std::string()));
            }
        } catch (const Standard_Failure&) {}
        b["sliver_faces"] = json{{"count", (int)sliver_sids.size()}, {"sids", sliver_sids}};

        // Face-normal / shell-orientation consistency. Only a SHELL can be oriented, so a
        // body that produced none is reported as not-checked rather than as consistent.
        bool orient_checked = false, orient_ok = true;
        json orient_problems = json::array();
        for (int si = 1; si <= shmap.Extent(); ++si) {
            try {
                BRepCheck_Shell chk(TopoDS::Shell(shmap.FindKey(si)));
                const BRepCheck_Status st = chk.Orientation(Standard_False);
                orient_checked = true;
                if (st != BRepCheck_NoError) {
                    orient_ok = false;
                    const char* t = health_status_text(st);
                    orient_problems.push_back(
                        json{{"shell", si},
                             {"status", t ? std::string(t)
                                          : ("brep_check_status_" + std::to_string((int)st))}});
                }
            } catch (const Standard_Failure&) {}
        }
        b["orientation"] = orient_checked
            ? json{{"checked", true}, {"consistent", orient_ok}, {"problems", orient_problems}}
            : json{{"checked", false}, {"consistent", nullptr},
                   {"reason", "not checked — this body produced no SHELL, and shell "
                              "orientation is the only normal-consistency test the kernel "
                              "exposes"}};

        bool brep_valid = true;
        bool brep_checked = true;
        try { brep_valid = BRepCheck_Analyzer(shape).IsValid() == Standard_True; }
        catch (const Standard_Failure&) { brep_checked = false; brep_valid = false; }
        b["brep_valid"] = brep_checked ? json(brep_valid) : json(nullptr);
        if (!brep_checked)
            b["brep_valid_reason"] = "not checked — BRepCheck_Analyzer raised on this shape";

        // Volume is only meaningful for a body that HAS an inside. Reporting a number for a
        // bare shell/face would be worse than useless: BRepGProp happily integrates the
        // divergence over an open skin and returns a confident, meaningless figure.
        double vol = 0.0, area = 0.0;
        const bool has_solid = somap.Extent() >= 1;
        try {
            if (has_solid) {
                GProp_GProps vp;
                BRepGProp::VolumeProperties(shape, vp);
                vol = vp.Mass();
            }
            GProp_GProps sp;
            BRepGProp::SurfaceProperties(shape, sp);
            area = sp.Mass();
        } catch (const Standard_Failure&) {}
        b["volume_mm3"] = has_solid ? json(round6(vol)) : json(nullptr);
        b["volume_positive"] = has_solid && vol > 1e-9;
        if (!has_solid)
            b["volume_reason"] = "not computed — this body contains no SOLID, so it encloses "
                                 "no volume; an open shell has no inside to measure";
        b["area_mm2"] = round6(area);

        // Check each solid's own skin. An assembly component can contain independently
        // authored solids: their mating faces touch without either skin self-intersecting.
        // Running CheckerSI on their compound mislabels those interfaces as defects.
        // Inter-solid contacts and overlaps belong to eval_model_integrity's exact pairs.
        // Surface-only bodies retain the whole-shape check. All constituent checks share
        // one per-body budget; an interrupted census never claims a checked result.
        bool si_checked = false;
        bool si_self_intersecting = false;
        {
            const auto si_t0 = std::chrono::steady_clock::now();
            const auto si_deadline =
                si_t0 + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                            std::chrono::duration<double>(SI_BUDGET_S));
            std::string si_reason;
            int si_count = 0;
            int si_completed = 0, si_reused = 0;
            int si_faces_checked = 0, si_faces_total = 0;
            const int si_units = has_solid ? somap.Extent() : 1;
            std::set<std::string> si_kinds;
            try {
                for (int unit = 1; unit <= si_units; ++unit) {
                    const TopoDS_Shape& constituent = has_solid ? somap.FindKey(unit) : shape;
                    // Self-intersection is invariant under a proper rigid motion of the
                    // whole constituent. Check it in the authoring frame of its first face
                    // (else edge): the composed location includes the root and nested
                    // compound locations, e.g. an import compound wrapping a placed skin.
                    // Moving the whole shape by that inverse keeps the identical TShapes
                    // and every relative location, but avoids asking OCCT to re-solve
                    // adjacent analytic fillet intersections in a numerically perturbed
                    // world frame. This is a fresh full check, not a substituted source
                    // verdict. Scaled or reflected locations are not removed; baked
                    // scaled/sheared surfaces remain in the TShape. Every metric and
                    // selector above still uses the world-placed shape.
                    TopLoc_Location frame;
                    for (TopAbs_ShapeEnum kind : {TopAbs_FACE, TopAbs_EDGE}) {
                        TopExp_Explorer first(constituent, kind);
                        if (!first.More()) continue;
                        frame = first.Current().Location();
                        break;
                    }
                    const gp_Trsf& placement = frame.Transformation();
                    const TopoDS_Shape checked =
                        placement.ScaleFactor() == 1.0 && !placement.IsNegative()
                            ? constituent.Moved(frame.Inverted())
                            : constituent;
                    const auto record = [&](const ::geom::SelfCheckResult& check) {
                        for (const ::geom::SelfInterference& pair : check.found) {
                            TopAbs_ShapeEnum t1 = pair.first, t2 = pair.second;
                            if (t1 < t2) std::swap(t1, t2);
                            si_kinds.insert(std::string(si_shape_kind(t1)) + "_" +
                                            si_shape_kind(t2));
                            ++si_count;
                        }
                    };
                    if (const ::geom::SelfCheckResult* known = s.self_checks.Seek(checked)) {
                        record(*known);
                        ++si_reused;
                        ++si_completed;
                        continue;
                    }
                    // The whole check gets most of what is left of the budget. If it cannot
                    // finish, the rest goes to checking the faces in batches against the whole
                    // constituent, so a slow body still reports which of its faces were checked
                    // and any interference found among them.
                    const auto si_now = std::chrono::steady_clock::now();
                    const ::geom::SelfCheckResult check = ::geom::check_self_intersection(
                        checked, si_now + (si_deadline - si_now) * 7 / 10);
                    if (check.status == ::geom::SelfCheckStatus::incomplete) {
                        TopTools_IndexedMapOfShape faces;
                        TopExp::MapShapes(checked, TopAbs_FACE, faces);
                        const int n = faces.Extent();
                        const int batch = std::max(1, (n + 7) / 8);
                        int done = 0;
                        while (done < n && std::chrono::steady_clock::now() < si_deadline) {
                            ::geom::FaceFocus focus(static_cast<std::size_t>(n), 0);
                            for (int f = done; f < std::min(n, done + batch); ++f) focus[f] = 1;
                            const ::geom::SelfCheckResult part =
                                ::geom::check_self_intersection(checked, si_deadline, focus);
                            if (part.status == ::geom::SelfCheckStatus::incomplete ||
                                part.status == ::geom::SelfCheckStatus::failed)
                                break;
                            record(part);
                            done = std::min(n, done + batch);
                        }
                        si_faces_checked += done;
                        si_faces_total += n;
                        si_reason = "partly checked — the whole-body self-intersection check "
                                    "did not finish within the " +
                                    std::to_string(static_cast<int>(SI_BUDGET_S)) +
                                    " s per-body budget; " + std::to_string(done) + " of " +
                                    std::to_string(n) + " faces of constituent " +
                                    std::to_string(unit) +
                                    " were checked against the whole constituent" +
                                    (unit < si_units ? "; later constituents were not checked"
                                                     : "");
                        break;
                    }
                    if (check.status == ::geom::SelfCheckStatus::failed) {
                        si_reason = "not checked — BOPAlgo_CheckerSI failed: " +
                                    si_one_line(check.error);
                        break;
                    }
                    record(check);
                    s.self_checks.Bind(checked, check);
                    ++si_completed;
                }
                si_checked = si_completed == si_units;
            } catch (const Standard_Failure& f) {
                const char* m = f.GetMessageString();
                si_reason = std::string("not checked — BOPAlgo_CheckerSI raised on this "
                                        "body: ") +
                            (m && *m ? m : f.DynamicType()->Name());
            }
            si_self_intersecting = si_count > 0;
            const double si_ms = std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now() - si_t0).count();
            if (si_checked) {
                json kinds = json::array();
                for (const std::string& k : si_kinds) kinds.push_back(k);
                b["self_intersection"] = json{{"checked", true},
                                              {"self_intersecting", si_self_intersecting},
                                              {"interference_count", si_count},
                                              {"kinds", std::move(kinds)},
                                              {"reused_solids", si_reused},
                                              {"elapsed_ms", std::round(si_ms * 10.0) / 10.0}};
            } else {
                // An interference found by a partial check is real; finding none proves
                // nothing about the faces that were not checked.
                b["self_intersection"] = json{{"checked", false},
                                              {"self_intersecting", si_self_intersecting
                                                                        ? json(true)
                                                                        : json(nullptr)},
                                              {"reason", si_reason},
                                              {"elapsed_ms", std::round(si_ms * 10.0) / 10.0}};
                if (si_faces_total > 0) {
                    json kinds = json::array();
                    for (const std::string& k : si_kinds) kinds.push_back(k);
                    b["self_intersection"]["partial"] =
                        json{{"faces_checked", si_faces_checked},
                             {"faces", si_faces_total},
                             {"interference_count", si_count},
                             {"kinds", std::move(kinds)}};
                }
            }
            b["self_intersection"]["scope"] = has_solid ? "within_each_solid" : "surface_body";
            b["self_intersection"]["constituents_checked"] = si_completed;
            b["self_intersection"]["inter_solid_interactions_checked"] = false;
        }

        const bool watertight =
            somap.Extent() >= 1 && free_sids.empty() && nm_sids.empty();
        // A self-intersecting body is NOT sound: it will mesh, boolean and export wrong.
        // A check that did not run cannot make a body unsound — that stays in not_checked —
        // but an interference that a partial check did find is real.
        const bool sound = watertight && vol > 1e-9 && brep_checked && brep_valid &&
                           (!orient_checked || orient_ok) && !si_self_intersecting;
        b["watertight"] = watertight;
        b["is_watertight"] = watertight;  // trimesh spelling — the one models actually write
        b["sound"] = sound;
        all_watertight = all_watertight && watertight;
        all_sound = all_sound && sound;
        if (has_solid && brep_checked && si_checked && free_sids.empty() && nm_sids.empty() &&
            tiny_sids.empty() && sliver_sids.empty() && placed_only(shape))
            faultless.emplace(same, bodies.size());
        bodies.push_back(std::move(b));
    }

    return json{{"bodies", bodies},
                {"body_count", nbodies},
                {"complete", shapes.complete},
                {"source_failures", shapes.source_failures},
                {"all_watertight", all_watertight},
                {"all_sound", all_sound}};
}

// Section each world-placed body independently so an unrelated nested body never becomes
// another body's hole. Only a closed body has a section area. A closed solid is cut with
// Common(plane face, solid), so OCCT classifies coplanar/tangent boundaries and holes. A
// closed skin without a SOLID wrapper becomes one first (ShapeFix_Solid orients it and nests
// void shells); chaining its raw section edges branched at coplanar faces. A body with free
// edges has no inside: Common returns plausible wrong areas and chained loops guess material,
// so a plane that cuts it is refused by body id; a plane that misses it adds nothing.
// Areas are additive, with area-weighted centroid and parallel-axis inertia.
// An empty intersection is zero; failed section/face construction is an OpError,
// never a plausible-looking zero or a partial document result.
// The operations are non-destructive: they would otherwise add their curves to the edges of
// the open part, a few more with every section.
json doc_eval_section_props(const std::string& doc_id, const json& plane_ref) {
    DocLock lk;
    Session& s = require_session(doc_id);
    const auto bodies = gather_export_shapes(s);
    if (bodies.empty())
        throw_no_bodies(doc_id, ensure_compiled(s), "evaluate");
    const gp_Pln pln = eval_resolve_plane(plane_ref);
    const gp_Ax3& pos = pln.Position();
    const gp_Pnt o3 = pos.Location();
    const gp_Vec plane_normal(pos.Direction());

    TopoDS_Compound sec_comp;
    BRep_Builder cb;
    cb.MakeCompound(sec_comp);
    bool any_face = false;
    auto add_material = [&](const TopoDS_Shape& solid) {
        BRepBuilderAPI_MakeFace plane_face(pln);
        TopTools_ListOfShape args, tools;
        args.Append(solid);
        tools.Append(plane_face.Face());
        BRepAlgoAPI_Common common;
        common.SetArguments(args);
        common.SetTools(tools);
        common.SetNonDestructive(Standard_True);
        common.Build();
        if (!common.IsDone())
            throw OpError("section_failed", "cutting-plane material intersection failed",
                          {{"doc_id", doc_id}});
        for (TopExp_Explorer face(common.Shape(), TopAbs_FACE); face.More(); face.Next()) {
            if (!BRepCheck_Analyzer(face.Current()).IsValid())
                throw OpError("section_failed", "section material face construction failed",
                              {{"doc_id", doc_id}});
            cb.Add(sec_comp, face.Current());
            any_face = true;
        }
    };
    auto section_body = [&](const TopoDS_Shape& body, std::size_t index) {
        // Same free-edge rule as check_geometry_health, so its report names these edges.
        TopTools_IndexedMapOfShape edges;
        TopExp::MapShapes(body, TopAbs_EDGE, edges);
        const auto uses = ::geom::edge_boundary_uses(body, edges);
        std::vector<int> free_edges;
        for (int ei = 1; ei <= edges.Extent(); ++ei)
            if (!BRep_Tool::Degenerated(TopoDS::Edge(edges(ei))) && uses[ei].is_free())
                free_edges.push_back(ei);

        if (free_edges.empty()) {
            TopTools_IndexedMapOfShape solids;
            TopExp::MapShapes(body, TopAbs_SOLID, solids);
            if (!solids.IsEmpty()) {
                for (int si = 1; si <= solids.Extent(); ++si) add_material(solids(si));
                return;
            }
            TopoDS_Shell skin;
            cb.MakeShell(skin);
            bool any_skin_face = false;
            for (TopExp_Explorer face(body, TopAbs_FACE); face.More(); face.Next()) {
                cb.Add(skin, face.Current());
                any_skin_face = true;
            }
            if (!any_skin_face) return;  // no faces and no free edges: nothing to cut
            TopoDS_Solid wrapper;
            cb.MakeSolid(wrapper);
            cb.Add(wrapper, skin);
            ShapeFix_Solid fix(wrapper);
            fix.Perform();
            bool any_solid = false;
            for (TopExp_Explorer solid(fix.Solid(), TopAbs_SOLID); solid.More(); solid.Next()) {
                add_material(solid.Current());
                any_solid = true;
            }
            if (!any_solid)
                throw OpError("section_failed", "closed body skin could not form a solid",
                              {{"doc_id", doc_id}});
            return;
        }

        BRepAlgoAPI_Section section(body, pln, Standard_False);
        section.SetNonDestructive(Standard_True);
        section.Build();
        if (!section.IsDone())
            throw OpError("section_failed", "cutting-plane intersection failed",
                          {{"doc_id", doc_id}});
        if (!TopExp_Explorer(section.Shape(), TopAbs_EDGE).More())
            return;  // the plane misses this open body, so it adds no area

        const int body_id = s.is_assembly() ? s.asm_result->bodies[index].body_id
                                            : static_cast<int>(index + 1);
        constexpr std::size_t MAX_SIDS = 16;
        json crossing = json::array(), other = json::array();
        int crossing_count = 0;
        for (int ei : free_edges) {
            const TopoDS_Edge& edge = TopoDS::Edge(edges(ei));
            std::string sid;
            try {
                sid = make_selector(chudware::doc::edge_info(edge, ei - 1))
                          .value("sid", std::string());
            } catch (const Standard_Failure&) {}
            // Sampled signed distances: an edge with samples on both sides crosses the plane.
            BRepAdaptor_Curve curve(edge);
            const double t0 = curve.FirstParameter(), t1 = curve.LastParameter();
            const double tol = BRep_Tool::Tolerance(edge);
            double lo = std::numeric_limits<double>::infinity();
            double hi = -lo;
            constexpr int N = 16;
            for (int k = 0; k <= N; ++k) {
                const double d = gp_Vec(o3, curve.Value(t0 + (t1 - t0) * k / N)).Dot(plane_normal);
                lo = std::min(lo, d);
                hi = std::max(hi, d);
            }
            const bool crosses = lo <= tol && hi >= -tol;
            crossing_count += crosses;
            json& bucket = crosses ? crossing : other;
            if (!sid.empty() && bucket.size() < MAX_SIDS) bucket.push_back(sid);
        }
        json sids = crossing;
        for (const auto& sid : other)
            if (sids.size() < MAX_SIDS) sids.push_back(sid);
        json detail{{"doc_id", doc_id},
                    {"reason", "body_not_closed_solid"},
                    {"body_id", body_id},
                    {"free_edges", {{"count", static_cast<int>(free_edges.size())},
                                    {"crossing_plane", crossing_count},
                                    {"sids", sids}}}};
        std::string who = "body " + std::to_string(body_id);
        if (s.is_assembly()) {
            const AsmBodyOut& placed = s.asm_result->bodies[index];
            detail["component_id"] = placed.component_id;
            detail["component_name"] = placed.name;
            who += " (component '" + placed.name + "')";
        }
        throw OpError("section_failed",
                      who + " is not a closed solid. It has " +
                          std::to_string(free_edges.size()) +
                          " free edge(s), and the plane cuts it. An open body has no inside, so "
                          "its section area is not defined. Run check_geometry_health(body_id=" +
                          std::to_string(body_id) +
                          ") to find the free edges. Then repair the feature that opened the "
                          "body, or run heal_body on an imported body.",
                      std::move(detail));
    };

    double area = 0.0, cx = 0.0, cy = 0.0, cz = 0.0, Ixx = 0.0, Iyy = 0.0, Ixy = 0.0;
    try {
        for (std::size_t bi = 0; bi < bodies.size(); ++bi)
            section_body(bodies[bi], bi);
        if (any_face) {
            GProp_GProps fp;
            BRepGProp::SurfaceProperties(sec_comp, fp);
            area = std::abs(fp.Mass());
            const gp_Pnt com = fp.CentreOfMass();
            cx = com.X();
            cy = com.Y();
            cz = com.Z();

            // Express every material face in the cutting plane's centroidal (u,v)
            // frame. The compound integrates parallel-axis terms across bodies:
            // Ixx = integral(v²), Iyy = integral(u²), Ixy = -integral(uv).
            gp_Trsf to_local;
            to_local.SetTransformation(gp_Ax3(com, pos.Direction(), pos.XDirection()));
            const TopoDS_Shape local =
                BRepBuilderAPI_Transform(sec_comp, to_local, true).Shape();
            GProp_GProps lp;
            BRepGProp::SurfaceProperties(local, lp);
            const gp_Mat& mat = lp.MatrixOfInertia();
            Ixx = mat.Value(1, 1);
            Iyy = mat.Value(2, 2);
            Ixy = mat.Value(1, 2);
        }
    } catch (const Standard_Failure& ex) {
        throw OpError("section_failed",
                      std::string("section calculation failed: ") +
                          (ex.GetMessageString() ? ex.GetMessageString() : "OCCT failure"),
                      {{"doc_id", doc_id}});
    }
    if (!std::isfinite(area) || !std::isfinite(cx) || !std::isfinite(cy) ||
        !std::isfinite(cz) || !std::isfinite(Ixx) || !std::isfinite(Iyy) ||
        !std::isfinite(Ixy) || (any_face && area <= 0.0))
        throw OpError("section_failed", "section properties are not finite positive-area values",
                      {{"doc_id", doc_id}});
    return json{
        {"area_mm2", area},
        {"centroid", {cx, cy, cz}},
        {"Ixx", Ixx},
        {"Iyy", Iyy},
        {"Ixy", Ixy},
    };
}

// engine/doc/evaluate.py::symmetry via worker.py::_eval_symmetry. Mirror the active body
// across the plane and measure the symmetric-difference volume. symmetric iff deviation
// <= 1e-3 * vol. `plane_ref` is a reserved datum name or {origin, normal[, xdir]}; body_id
// is 1-based, <= 0 = the last body. Returns {"symmetric", "deviation_mm3", "volume_mm3",
// "tolerance_mm3", "body_id", "plane": {"origin", "normal"}}.
// A Boolean or mirror that cannot complete, or a body with no volume, is an OpError: a
// failed measurement must never read as an asymmetry (it used to return deviation -1).
json doc_eval_symmetry(const std::string& doc_id, int body_id, const json& plane_ref) {
    DocLock lk;
    Session& s = require_session(doc_id);
    const CompileResult& r = ensure_compiled(s);
    const TopoDS_Shape& shape = eval_active_shape(r, doc_id, body_id);
    gp_Pln pln = eval_resolve_plane(plane_ref);
    const int used_body = body_id >= 1 ? body_id : static_cast<int>(r.shapes.size());

    const double vol_a = eval_vol_or_zero(shape);
    if (vol_a <= 1e-9)
        throw OpError("symmetry_failed",
                      "body " + std::to_string(used_body) +
                          " has no measurable volume (surface body or failed solid), so a "
                          "mirror-symmetry check has nothing to compare",
                      {{"doc_id", doc_id}, {"body_id", used_body}});
    try {
        // Mirror about the plane: SetMirror(gp_Ax2) is planar symmetry. gp_Pln.Position()
        // is a gp_Ax3; build the gp_Ax2 from its location + Z + X (matches _to_gp_plane ->
        // gp_Ax2(location, direction, xdirection)).
        const gp_Ax3& pos = pln.Position();
        gp_Ax2 ax2(pos.Location(), pos.Direction(), pos.XDirection());
        const double tolerance = 1e-3 * vol_a;
        const bool parallel = !chudware::pool::in_forked_child();
        const auto reply = [&](double deviation, const char* method) {
            return json{{"symmetric", deviation <= tolerance},
                        {"deviation_mm3", deviation},
                        {"deviation_method", method},
                        {"volume_mm3", vol_a},
                        {"tolerance_mm3", tolerance},
                        {"body_id", used_body},
                        {"plane",
                         {{"origin", {pos.Location().X(), pos.Location().Y(), pos.Location().Z()}},
                          {"normal", {pos.Direction().X(), pos.Direction().Y(), pos.Direction().Z()}}}}};
        };
        const auto failed = [&](const std::string& why) {
            return OpError("symmetry_failed",
                           why + ", so the symmetric-difference volume is unknown (this is "
                                 "NOT an asymmetry verdict) — run check_geometry_health on the body",
                           {{"doc_id", doc_id}, {"body_id", used_body}});
        };

        // The common of a body with its own image has many near-coincident faces. It can run
        // for minutes, or lose most of the volume and still report success. So measure along
        // lines first, and do the Boolean only for a small body or a close call.
        TopTools_IndexedMapOfShape faces;
        TopExp::MapShapes(shape, TopAbs_FACE, faces);
        const bool small = faces.Extent() <= 150;
        std::optional<geom::MirrorLines> lines;
        bool sound = false;
        const auto clear_by_lines = [&](int count, double deflection) {
            try {
                lines = geom::mirror_lines(shape, ax2, count, deflection, parallel);
            } catch (const Standard_Failure&) {
                return false;
            } catch (const std::runtime_error&) {
                return false;
            }
            sound = lines->bad <= 0.005 && std::abs(lines->volume - vol_a) <= 0.01 * vol_a;
            return sound && (lines->deviation - lines->error > 3 * tolerance ||
                             lines->deviation + lines->error < tolerance);
        };
        if (small) {
            clear_by_lines(200, 1e-3);  // only to check the Boolean
        } else {
            if (clear_by_lines(1000, 1e-4)) return reply(lines->deviation, "lines");
            // The error shrinks with the mesh. Refine once if that should settle it.
            const double target = 0.3 * tolerance;
            if (sound && lines->error > target && lines->error < 20 * target &&
                (lines->deviation + target < tolerance || lines->deviation - target > 3 * tolerance) &&
                clear_by_lines(1000, lines->deflection * target / lines->error))
                return reply(lines->deviation, "lines");
        }

        gp_Trsf mirror;
        mirror.SetMirror(ax2);
        BRepBuilderAPI_Transform xf(shape, mirror, Standard_True);
        if (!xf.IsDone()) throw failed("mirroring the body across the plane failed");
        const TopoDS_Shape mirrored = xf.Shape();
        const double vol_mirror = eval_vol_or_zero(mirrored);
        TopTools_ListOfShape args, tools;
        args.Append(shape);
        tools.Append(mirrored);
        BRepAlgoAPI_Common common;
        common.SetArguments(args);
        common.SetTools(tools);
        common.SetRunParallel(parallel);
        common.SetNonDestructive(Standard_True);  // preserve immutable cached TShapes
        common.Build();
        if (!common.IsDone() || common.HasErrors() || common.Shape().IsNull()) {
            if (small && clear_by_lines(1000, 1e-4)) return reply(lines->deviation, "lines");
            throw failed("the Boolean common of the body with its mirror image did not complete");
        }
        const double vol_common = eval_vol_or_zero(common.Shape());
        const double deviation = std::max(0.0, (vol_a - vol_common) + (vol_mirror - vol_common));
        if (!lines) return reply(deviation, "boolean");
        // Lines that miss part of the body can only tell a gross error.
        const double slack = sound ? 0.02 * std::max(deviation, lines->deviation)
                                   : 0.05 * std::max(deviation, lines->deviation) +
                                         5 * (std::abs(lines->volume - vol_a) + lines->bad * vol_a);
        if (std::abs(deviation - lines->deviation) <= std::max(slack, tolerance) + lines->error)
            return reply(deviation, "boolean");
        if (small && clear_by_lines(1000, 1e-4)) return reply(lines->deviation, "lines");
        throw failed("the Boolean common of the body with its mirror image does not agree with "
                     "the same volume measured along lines");
    } catch (const Standard_Failure& ex) {
        throw OpError("symmetry_failed",
                      std::string("the mirror/Boolean computation raised: ") +
                          (ex.GetMessageString() ? ex.GetMessageString() : "unknown") +
                          " — this is NOT an asymmetry verdict",
                      {{"doc_id", doc_id}, {"body_id", used_body}});
    }
}

// Intersections of recorded pre-boolean feature tools. These are tool-space
// volumes, not evidence of material added or removed by either feature.
json doc_eval_feature_overlap(const std::string& doc_id, const json& params) {
    DocLock lk;
    Session& s = require_session(doc_id);
    const CompileResult& r = ensure_compiled_full(s);  // reads tool_recs

    bool has_filter = false;
    std::set<std::string> filter;
    if (params.contains("features") && params["features"].is_array()) {
        has_filter = true;
        for (const json& v : params["features"])
            if (v.is_string()) filter.insert(v.get<std::string>());
    }
    const double min_volume_mm3 = params.contains("min_volume_mm3") &&
                                          params["min_volume_mm3"].is_number()
                                      ? params["min_volume_mm3"].get<double>() : 1e-3;

    auto feature_name = [&](const std::string& fid) -> std::string {
        const json* f = find_feature_c(s.doc, fid);
        return (f && f->contains("name") && (*f)["name"].is_string())
                   ? (*f)["name"].get<std::string>() : fid;
    };

    std::vector<json> pair_vec;
    json failed_pairs = json::array();
    std::set<std::string> unavailable;
    for (const ToolRec& tr : r.tool_recs)
        if (tr.role != "add" && tr.role != "cut") unavailable.insert(tr.feature_id);
    const std::size_t n = r.tool_recs.size();
    std::vector<double> tool_volumes(n, -1.0);
    const auto tool_volume = [&](std::size_t k) {
        if (tool_volumes[k] < 0.0) tool_volumes[k] = eval_vol_or_zero(r.tool_recs[k].tool);
        return tool_volumes[k];
    };
    // Tools whose boxes are apart cannot overlap, so the pair needs no boolean. Every pair
    // was intersected before: a 489-feature batch made 119k BRepAlgoAPI_Common calls, 71 s.
    // The boxes come from the exact geometry (not a mesh) and include the tolerances, so
    // they can only be larger than the tool.
    std::vector<Bnd_Box> tool_boxes(n);
    for (std::size_t k = 0; k < n; ++k)
        if (!r.tool_recs[k].tool.IsNull())
            BRepBndLib::Add(r.tool_recs[k].tool, tool_boxes[k], /*useTriangulation=*/false);
    // The pairs to intersect, in the order they are reported.
    std::vector<std::pair<std::size_t, std::size_t>> candidates;
    for (std::size_t i = 0; i < n; ++i) {
        const ToolRec& a = r.tool_recs[i];
        for (std::size_t j = i + 1; j < n; ++j) {
            const ToolRec& b = r.tool_recs[j];
            if (a.feature_id == b.feature_id) continue;  // same feature's own tool records
            if (has_filter && !filter.count(a.feature_id) && !filter.count(b.feature_id)) continue;
            if ((a.role != "add" && a.role != "cut") ||
                (b.role != "add" && b.role != "cut")) continue;
            if (!tool_boxes[i].IsVoid() && !tool_boxes[j].IsVoid() &&
                tool_boxes[i].IsOut(tool_boxes[j])) continue;
            candidates.emplace_back(i, j);
        }
    }
    // The pairs are independent, so their booleans run on the pool. NonDestructive keeps
    // each one from editing the tools (shared by every pair and by the compile cache).
    std::vector<double> common_volumes(candidates.size(), -1.0);  // -1: the boolean failed
    std::vector<char> by_lines(candidates.size(), 0);
    chudware::pool::shared().parallel_for(static_cast<int>(candidates.size()), [&](int k) {
        try {
            BRepAlgoAPI_Common common;
            TopTools_ListOfShape args, tools;
            const TopoDS_Shape& first = r.tool_recs[candidates[k].first].tool;
            const TopoDS_Shape& second = r.tool_recs[candidates[k].second].tool;
            args.Append(first);
            tools.Append(second);
            common.SetArguments(args);
            common.SetTools(tools);
            common.SetNonDestructive(Standard_True);
            common.SetRunParallel(Standard_False);
            // Tools that nearly coincide can keep the boolean busy for minutes.
            Handle(SelfIntersectBudget) budget = new SelfIntersectBudget(60.0);
            common.Build(budget->Start());
            const bool done = common.IsDone() && !budget->broke();
            if (done) common_volumes[k] = eval_vol_or_zero(common.Shape());
            if (const auto lines = done ? chudware::geom::corrected_common_volume(first, second, common.Shape())
                                        : chudware::geom::shared_volume_by_lines(first, second)) {
                common_volumes[k] = *lines;
                by_lines[k] = 1;
            }
        } catch (const Standard_Failure&) {
        }
    });
    for (std::size_t k = 0; k < candidates.size(); ++k) {
        const std::size_t i = candidates[k].first, j = candidates[k].second;
        const ToolRec& a = r.tool_recs[i];
        const ToolRec& b = r.tool_recs[j];
        {
            const bool ov_ok = common_volumes[k] >= 0.0;
            const double vol = ov_ok ? common_volumes[k] : 0.0;
            if (!ov_ok) {
                failed_pairs.push_back({{"a", a.feature_id}, {"b", b.feature_id},
                                        {"reason", "tool_intersection_failed"}});
                continue;
            }
            if (vol < min_volume_mm3) continue;
            const double a_vol = tool_volume(i), b_vol = tool_volume(j);
            const std::string tool_kind = a.role == "add" && b.role == "add" ? "add_tool_overlap" :
                                          a.role == "cut" && b.role == "cut" ? "cut_tool_overlap" :
                                                                               "add_cut_tool_overlap";
            // Preserve the published kind/ok contract for existing RPC clients.
            // These historical names describe only tool geometry, not actual
            // incremental material change.
            std::string kind;
            if (tool_kind == "add_tool_overlap") kind = "boss_overlap";
            else if (tool_kind == "cut_tool_overlap") kind = "cut_overlap";
            else {
                const ToolRec& add_rec = a.role == "add" ? a : b;
                const double add_volume = eval_vol_or_zero(add_rec.tool);
                kind = add_volume > 1e-12 && vol >= 0.99 * add_volume
                           ? "boss_swallowed" : "cut_into_boss";
            }
            json pair{
                {"a", a.feature_id},
                {"b", b.feature_id},
                {"a_name", feature_name(a.feature_id)},
                {"b_name", feature_name(b.feature_id)},
                {"kind", kind},
                {"tool_kind", tool_kind},
                {"volume_mm3", vol},
                {"volume_basis", "pre_boolean_tool_intersection"},
            };
            // Overlapping tools are how bosses fuse and holes cut, so an overlap alone is not
            // a finding. `concern` marks the pairs where one tool lies (almost) wholly inside
            // the other, so one of the two features does nothing in the final part. `a` is
            // the earlier tool (tool_recs are in tree order).
            const auto inside = [&](double part_vol) {
                return part_vol > 1e-12 && vol >= 0.99 * part_vol;
            };
            const char* concern = nullptr;
            if (a.role == "add" && b.role == "add") {
                if (inside(a_vol) || inside(b_vol)) concern = "boss_redundant";
            } else if (a.role == "cut" && b.role == "cut") {
                if (inside(a_vol) || inside(b_vol)) concern = "cut_redundant";
            } else if (a.role == "add") {
                if (inside(a_vol)) concern = "boss_removed";  // a later cut takes the whole boss
            } else if (inside(a_vol)) {
                concern = "cut_filled";  // a later boss fills the whole earlier cut
            }
            if (concern) pair["concern"] = concern;
            if (by_lines[k]) pair["volume_approximate"] = true;
            pair_vec.push_back(std::move(pair));
        }
    }
    std::sort(pair_vec.begin(), pair_vec.end(), [](const json& x, const json& y) {
        return x["volume_mm3"].get<double>() > y["volume_mm3"].get<double>();
    });

    // dead_features: any feature that contributed a tool_rec but owns no surviving
    // face/edge (fully consumed downstream) and did not itself error.
    std::set<std::string> toolmakers;
    for (const ToolRec& tr : r.tool_recs)
        if (tr.role == "add" || tr.role == "cut") toolmakers.insert(tr.feature_id);
    json dead_features = json::array();
    for (const std::string& fid : toolmakers) {
        bool feature_ok = false;
        for (const FeatureStatus& st : r.statuses)
            if (st.id == fid) { feature_ok = st.ok; break; }
        if (!feature_ok) continue;
        const bool has_faces = r.owner_map.is_object() && r.owner_map.contains(fid) &&
                               r.owner_map[fid].contains("faces") &&
                               r.owner_map[fid]["faces"].is_array() &&
                               !r.owner_map[fid]["faces"].empty();
        if (!has_faces) dead_features.push_back(fid);
    }

    const bool complete = unavailable.empty() && failed_pairs.empty();
    std::string summary;
    if (!complete) {
        summary = "Feature tool overlap check incomplete.";
    } else if (pair_vec.empty() && dead_features.empty()) {
        summary = "No feature tool overlap detected.";
    } else {
        char buf[224];
        std::snprintf(buf, sizeof(buf),
            "%zu overlapping tool pair(s); %zu feature(s) without surviving owned faces",
            pair_vec.size(), dead_features.size());
        summary = buf;
        if (!pair_vec.empty()) {
            const json& big = pair_vec.front();  // sorted volume desc
            char vbuf[192];
            std::snprintf(vbuf, sizeof(vbuf), "; largest %s<->%s (%s) = %.1f mm^3",
                          big["a_name"].get<std::string>().c_str(),
                          big["b_name"].get<std::string>().c_str(),
                          big["tool_kind"].get<std::string>().c_str(),
                          big["volume_mm3"].get<double>());
            summary += vbuf;
        }
    }

    bool legacy_swallowed = false;
    json pairs = json::array();
    for (json& p : pair_vec) {
        if (p.value("kind", std::string()) == "boss_swallowed") legacy_swallowed = true;
        pairs.push_back(std::move(p));
    }

    return json{
        {"ok", complete && !legacy_swallowed},
        {"complete", complete},
        {"basis", "pre_boolean_tool_intersection"},
        {"note", "Volumes are intersections of raw boolean tools, not measured material removal; through-all tools may overshoot. Legacy kind names and ok:false for boss_swallowed describe tool inclusion only, not proof that material was swallowed."},
        {"unavailable_features", json(std::vector<std::string>(unavailable.begin(), unavailable.end()))},
        {"failed_pairs", std::move(failed_pairs)},
        {"summary", summary},
        {"pairs", pairs},
        {"dead_features", dead_features},
    };
}

namespace {

// A solid and what decides quickly that a straight segment does not cross its boundary.
struct SolidFaces {
    struct Face {
        Bnd_Box box;
        double margin;  // a point this close to the surface may be on the boundary
        GeomAbs_SurfaceType type;
        gp_Pln plane;
        gp_Cylinder cylinder;
        TopoDS_Face face;
    };
    TopoDS_Shape solid;
    Bnd_Box box;
    std::vector<Face> faces;
};

std::vector<SolidFaces> faces_of_solids(const std::vector<TopoDS_Shape>& solids) {
    std::vector<SolidFaces> out;
    for (const TopoDS_Shape& solid : solids) {
        SolidFaces entry;
        entry.solid = solid;
        for (TopExp_Explorer ex(solid, TopAbs_FACE); ex.More(); ex.Next()) {
            const TopoDS_Face& f = TopoDS::Face(ex.Current());
            SolidFaces::Face face;
            face.face = f;
            face.margin = BRep_Tool::MaxTolerance(f, TopAbs_FACE);
            face.margin = std::max(face.margin, BRep_Tool::MaxTolerance(f, TopAbs_EDGE));
            face.margin = std::max(face.margin, BRep_Tool::MaxTolerance(f, TopAbs_VERTEX)) + 1e-6;
            BRepBndLib::Add(f, face.box, Standard_False);
            face.box.Enlarge(face.margin);
            entry.box.Add(face.box);
            const BRepAdaptor_Surface surface(f, Standard_False);
            face.type = surface.GetType();
            if (face.type == GeomAbs_Plane) face.plane = surface.Plane();
            else if (face.type == GeomAbs_Cylinder) face.cylinder = surface.Cylinder();
            entry.faces.push_back(std::move(face));
        }
        out.push_back(std::move(entry));
    }
    return out;
}

// Whether the segment a-b certainly keeps clear of the face.
bool segment_misses(const SolidFaces::Face& face, const gp_Pnt& a, const gp_Pnt& b,
                    const Bnd_Box& segment) {
    if (face.box.IsOut(segment)) return true;
    if (face.type == GeomAbs_Plane) {
        const gp_Vec normal(face.plane.Axis().Direction());
        const double da = gp_Vec(face.plane.Location(), a).Dot(normal);
        const double db = gp_Vec(face.plane.Location(), b).Dot(normal);
        return std::min(da, db) > face.margin || std::max(da, db) < -face.margin;
    }
    if (face.type == GeomAbs_Cylinder) {
        const gp_Vec axis(face.cylinder.Axis().Direction());
        const auto across = [&](const gp_Pnt& p) {
            const gp_Vec v(face.cylinder.Location(), p);
            return v - axis * v.Dot(axis);
        };
        const gp_Vec ra = across(a), rb = across(b), along = rb - ra;
        const double radius = face.cylinder.Radius();
        if (std::max(ra.Magnitude(), rb.Magnitude()) < radius - face.margin) return true;
        const double length2 = along.SquareMagnitude();
        const double at = length2 > 0 ? std::clamp(-ra.Dot(along) / length2, 0.0, 1.0) : 0.0;
        return (ra + along * at).Magnitude() > radius + face.margin;
    }
    return false;
}

// Classifies many points against the same solids. The state of a point follows from that of
// one classified before and the number of faces on the segment between them, which is far
// cheaper than the kernel's ray casting past every edge of the solid. The kernel can be
// wrong for a single point: a state is passed on only after two points agreed on it.
class PointLocator {
public:
    PointLocator() = default;
    explicit PointLocator(const std::vector<SolidFaces>& solids) {
        for (const SolidFaces& solid : solids) solids_.push_back({&solid, nullptr, {}, {}});
    }

    // IN when inside any of the solids, ON when on the boundary of one, else OUT.
    TopAbs_State state(const gp_Pnt& q) {
        TopAbs_State result = TopAbs_OUT;
        for (Solid& solid : solids_) {
            const TopAbs_State one = state(solid, q);
            if (one == TopAbs_IN) return one;
            if (one != TopAbs_OUT) result = TopAbs_ON;
        }
        return result;
    }

private:
    struct Known {
        gp_Pnt point;
        TopAbs_State state;
        bool confirmed;
    };
    struct Solid {
        const SolidFaces* faces;
        std::unique_ptr<BRepClass3d_SolidClassifier> classifier;  // building one is slow
        std::map<std::size_t, std::unique_ptr<IntCurvesFace_Intersector>> intersectors;
        std::vector<Known> known;  // latest used last
    };

    // Whether the segment crosses the boundary an odd number of times; nothing when it
    // touches a face, meets an edge or ends too close to a face to be sure.
    static std::optional<bool> crosses(Solid& solid, const gp_Pnt& a, const gp_Pnt& b) {
        Bnd_Box segment;
        segment.Add(a);
        segment.Add(b);
        const double length = a.Distance(b);
        bool odd = false;
        for (std::size_t i = 0; i < solid.faces->faces.size(); ++i) {
            const SolidFaces::Face& face = solid.faces->faces[i];
            if (segment_misses(face, a, b, segment)) continue;
            if (length < face.margin) return std::nullopt;
            auto& hits = solid.intersectors[i];
            if (!hits)
                hits = std::make_unique<IntCurvesFace_Intersector>(face.face, face.margin);
            hits->Perform(gp_Lin(a, gp_Vec(a, b)), -face.margin, length + face.margin);
            if (!hits->IsDone() || hits->IsParallel()) return std::nullopt;
            for (int k = 1; k <= hits->NbPnt(); ++k) {
                const double at = hits->WParameter(k);
                if (hits->State(k) != TopAbs_IN || at < face.margin ||
                    at > length - face.margin ||
                    hits->Transition(k) == IntCurveSurface_Tangent)
                    return std::nullopt;
                odd = !odd;
            }
        }
        return odd;
    }

    static TopAbs_State state(Solid& solid, const gp_Pnt& q) {
        if (solid.faces->box.IsOut(q)) return TopAbs_OUT;
        std::vector<Known>& known = solid.known;
        std::size_t k = known.size();
        std::optional<bool> odd;
        while (!odd && k > 0) odd = crosses(solid, known[--k].point, q);
        TopAbs_State expected = TopAbs_UNKNOWN;
        if (odd) {
            std::rotate(known.begin() + k, known.begin() + k + 1, known.end());
            const Known& from = known.back();
            expected = (from.state == TopAbs_IN) != *odd ? TopAbs_IN : TopAbs_OUT;
            if (from.confirmed) {
                if (*odd) remember(known, {q, expected, true});
                else known.back().point = q;
                return expected;
            }
        }
        if (!solid.classifier)
            solid.classifier = std::make_unique<BRepClass3d_SolidClassifier>(solid.faces->solid);
        solid.classifier->Perform(q, 1e-7);
        const TopAbs_State state = solid.classifier->State();
        if (odd && expected == state) {
            known.back().confirmed = true;
        } else if (odd) {
            known.pop_back();
        } else if (state == TopAbs_IN || state == TopAbs_OUT) {
            remember(known, {q, state, false});
        }
        return state;
    }

    static void remember(std::vector<Known>& known, const Known& point) {
        constexpr std::size_t kMostKnown = 8;
        if (known.size() == kMostKnown) known.erase(known.begin());
        known.push_back(point);
    }

    std::vector<Solid> solids_;
};

}  // namespace

// Feature ATTACHMENT (2026-09-27) — does each additive feature's material actually hang on
// the rest of the part? A boss sketched on the wrong plane lands in the air as a second
// solid; a rib whose profile runs past the plate rim fuses fine and still overhangs it; a
// wall that meets the body only along an edge "fuses" into a non-manifold hinge. Each of
// these compiles ok, so nothing else in the tree reports them (seen live: arc ribs floating
// off a servo-mount disc). Per additive ToolRec solid `t` (patterns/mirrors: one entry per
// instance solid) against the FINAL part compound B:
//   X = B ∩ t (what the feature still contributes), Y = B − t (the rest of the part).
//   floating        dist(X, Y) > gap tolerance — the feature is its own island.
//   barely_touching X meets Y but the best-supported face of t has (near) zero contact
//                   area: an edge or point contact.
//   overhang        the foot of t is only partly backed: its points probed a hair outward
//                   along the face normal land outside Y. The foot is the face with the
//                   largest SUPPORTED SHARE (not area), so a proud boss's partly buried side
//                   wall never stands in for its seated foot; near-ties resolve by supported
//                   area, then by a mirror-invariant face key (mirrored twins agree).
// The faces are sampled on a UV grid and p + eps*n_out is probed against Y with a solid
// classifier — deterministic, no tessellation. Tool solids are as built: an in-place
// `transform` re-places the tools of the body it moves (DocumentCompiler::build_transform). The
// first solid-producing feature (the base body) and explicit mode:"new"/merge:false bodies
// are not attachment candidates; the latter are listed under `independent`.
json doc_eval_feature_attachment(const std::string& doc_id, const json& params) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (s.is_assembly())
        return json{{"ok", true}, {"skipped", true},
                    {"skip_reason", "assembly document — feature attachment is checked per part"},
                    {"summary", "Skipped: assembly document (check each part)."},
                    {"features", json::array()}, {"flagged", json::array()}};
    const CompileResult& r = ensure_compiled_full(s);  // reads tool_recs
    const auto t_start = std::chrono::steady_clock::now();

    bool has_filter = false;
    std::set<std::string> filter;
    if (params.contains("features") && params["features"].is_array()) {
        has_filter = true;
        for (const json& v : params["features"])
            if (v.is_string()) filter.insert(v.get<std::string>());
    }
    auto num_param = [&](const char* key, double fallback, double lo, double hi) {
        double v = (params.contains(key) && params[key].is_number())
                       ? params[key].get<double>() : fallback;
        if (!std::isfinite(v)) v = fallback;
        return std::max(lo, std::min(v, hi));
    };
    const double overhang_tol = num_param("overhang_frac", 0.05, 0.0, 1.0);
    const double min_contact_frac = num_param("min_contact_frac", 0.02, 0.0, 1.0);
    const double budget_s = num_param("budget_s", 10.0, 0.1, 120.0);
    const auto seconds_left = [&] {
        return budget_s - std::chrono::duration<double>(
            std::chrono::steady_clock::now() - t_start).count();
    };
    // Set when face sampling stopped before it finished: nothing may be concluded from its
    // points. A stage that finished counts even if the time ran out meanwhile.
    std::atomic<bool> cut_short{false};

    // Most faces of the rest of the part are the part's own, whichever feature is split off.
    NCollection_DataMap<TopoDS_Shape, double, TopTools_ShapeMapHasher> face_areas;
    auto area_of = [&](const TopoDS_Shape& shape) {
        try {
            double total = 0.0;
            for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next()) {
                const double* area = face_areas.Seek(ex.Current());
                if (!area) {
                    GProp_GProps gp;
                    BRepGProp::SurfaceProperties(ex.Current(), gp);
                    area = face_areas.Bound(ex.Current(), gp.Mass());
                }
                total += *area;
            }
            return std::max(0.0, total);
        } catch (const Standard_Failure&) {
            return 0.0;
        }
    };
    auto centroid_of = [](const TopoDS_Shape& shape) -> json {
        try {
            GProp_GProps gp;
            BRepGProp::VolumeProperties(shape, gp);
            const gp_Pnt c = gp.CentreOfMass();
            return json::array({c.X(), c.Y(), c.Z()});
        } catch (const Standard_Failure&) {
            return nullptr;
        }
    };
    auto pt_json = [](const gp_Pnt& p) { return json::array({p.X(), p.Y(), p.Z()}); };
    auto solids_of = [](const TopoDS_Shape& shape) {
        std::vector<TopoDS_Shape> out;
        for (TopExp_Explorer ex(shape, TopAbs_SOLID); ex.More(); ex.Next())
            out.push_back(ex.Current());
        return out;
    };
    auto compound_of = [](const std::vector<TopoDS_Shape>& shapes) {
        TopoDS_Compound c;
        BRep_Builder b;
        b.MakeCompound(c);
        for (const TopoDS_Shape& sh : shapes) b.Add(c, sh);
        return c;
    };
    auto feature_name = [&](const std::string& fid) -> std::string {
        const json* f = find_feature_c(s.doc, fid);
        return (f && f->contains("name") && (*f)["name"].is_string())
                   ? (*f)["name"].get<std::string>() : fid;
    };
    // The mode a feature was AUTHORED with ("new" also when merge:false).
    auto authored_new = [&](const std::string& fid) {
        const json* f = find_feature_c(s.doc, fid);
        if (!f) return false;
        for (const json* src : {f, f->contains("params") ? &(*f)["params"] : nullptr}) {
            if (!src || !src->is_object()) continue;
            if (src->contains("merge") && (*src)["merge"].is_boolean() &&
                !(*src)["merge"].get<bool>())
                return true;
            if (src->contains("mode") && (*src)["mode"].is_string() &&
                (*src)["mode"].get<std::string>() == "new")
                return true;
        }
        return false;
    };

    std::vector<TopoDS_Shape> part_solids;
    for (const TopoDS_Shape& sh : r.shapes)
        for (const TopoDS_Shape& so : solids_of(sh)) part_solids.push_back(so);
    json out{{"ok", true}, {"solid_count", part_solids.size()}, {"features", json::array()},
             {"attached", json::array()}, {"independent", json::array()},
             {"not_checked", json::array()},
             {"thresholds", {{"overhang_frac", overhang_tol},
                             {"min_contact_frac", min_contact_frac}}}};
    std::set<std::string> unavailable_patterns;
    for (const ToolRec& tr : r.tool_recs)
        if ((tr.role == "legacy_pattern_add" || tr.role == "unavailable_pattern_add") &&
            (!has_filter || filter.count(tr.feature_id)))
            unavailable_patterns.insert(tr.feature_id);
    for (const std::string& fid : unavailable_patterns) out["not_checked"].push_back(fid);
    out["unavailable_features"] = json(std::vector<std::string>(unavailable_patterns.begin(),
                                                                 unavailable_patterns.end()));
    if (part_solids.empty()) {
        out["complete"] = unavailable_patterns.empty();
        out["ok"] = unavailable_patterns.empty();
        out["summary"] = unavailable_patterns.empty()
            ? "No solid bodies — nothing to check for attachment."
            : "Attachment check incomplete; pattern tools are unavailable.";
        return out;
    }
    const TopoDS_Compound part = compound_of(part_solids);
    Bnd_Box part_box;
    BRepBndLib::Add(part, part_box, Standard_False);
    const double diag = part_box.IsVoid() ? 1.0 : std::sqrt(part_box.SquareExtent());
    const double gap_tol = std::max(1e-3, 1e-6 * diag);
    const double probe = std::max(0.01, 1e-4 * diag);
    const double part_area = area_of(part);
    const double part_vol = eval_vol_or_zero(part);

    // The base body: the first feature (tree order) that produced solid material.
    std::set<std::string> add_fids;
    for (const ToolRec& tr : r.tool_recs)
        if (tr.role == "add") add_fids.insert(tr.feature_id);
    std::string base_fid;
    for (const FeatureStatus& st : r.statuses) {
        if (!st.ok) continue;
        const bool has_bodies = r.owner_map.is_object() && r.owner_map.contains(st.id) &&
                                r.owner_map[st.id].contains("bodies") &&
                                r.owner_map[st.id]["bodies"].is_array() &&
                                !r.owner_map[st.id]["bodies"].empty();
        if (add_fids.count(st.id) || has_bodies) { base_fid = st.id; break; }
    }

    // Box/cylinder/sphere/cone/torus: a solid placed by at/axis, with no sketch or foot face.
    const auto is_primitive = [](const json& entry) {
        const std::string type = entry.value("type", std::string());
        return type == "box" || type == "cylinder" || type == "sphere" || type == "cone" ||
               type == "torus";
    };
    struct Sample { gp_Pnt p; bool supported; gp_Dir n; };
    // Sample face `f` on an n x n UV grid; `supported` = p + probe * outward normal lies
    // INSIDE one of the rest-of-part solids. A point whose inner side (p - probe * normal) is
    // not in the feature's KEPT material is skipped: a later cut or shell removed the
    // feature there, so nothing has to hold it up (a collar over a shelled duct's bore).
    // Probe points are classified against the finished part and the feature's own tool:
    // X is where a point is inside both, Y where it is inside the part and outside the tool.
    const std::vector<SolidFaces> part_faces = faces_of_solids(part_solids);
    // Sampling state of one pool thread: locators for the part and the current feature
    // instance, and the adaptors of the face it is sampling. All are stateful, so no two
    // threads share one.
    struct ThreadSampler {
        PointLocator part, tool;
        std::size_t instance = 0;
        TopoDS_Face face;
        std::unique_ptr<BRepAdaptor_Surface> sa;
        std::unique_ptr<BRepTopAdaptor_FClass2d> inside;
        explicit ThreadSampler(const std::vector<SolidFaces>& p) : part(p) {}
        void bind(const TopoDS_Face& f) {
            if (sa && face.IsEqual(f)) return;
            sa.reset();
            inside.reset();
            face = f;
            sa = std::make_unique<BRepAdaptor_Surface>(f);
            inside = std::make_unique<BRepTopAdaptor_FClass2d>(f, 1e-7);
        }
        bool in_kept(const gp_Pnt& q) {
            return tool.state(q) == TopAbs_IN && part.state(q) == TopAbs_IN;
        }
        bool in_rest(const gp_Pnt& q) {
            return tool.state(q) == TopAbs_OUT && part.state(q) == TopAbs_IN;
        }
    };
    struct Samplers {
        const std::vector<SolidFaces>& part;
        std::vector<SolidFaces> tool;
        std::size_t instance = 0;
        std::mutex mu;
        std::map<std::thread::id, std::unique_ptr<ThreadSampler>> by_thread;
        explicit Samplers(const std::vector<SolidFaces>& p) : part(p) {}
        void set_tool(const TopoDS_Shape& t) {
            tool = faces_of_solids({t});
            ++instance;
        }
        ThreadSampler& mine() {
            ThreadSampler* ts;
            {
                std::lock_guard<std::mutex> lock(mu);
                auto& slot = by_thread[std::this_thread::get_id()];
                if (!slot) slot = std::make_unique<ThreadSampler>(part);
                ts = slot.get();
            }
            if (ts->instance != instance) {
                ts->tool = PointLocator(tool);
                ts->instance = instance;
            }
            return *ts;
        }
    };
    Samplers samplers(part_faces);
    auto sample_face = [&](const TopoDS_Face& f, int n, int* in_face) {
        // Per grid index: -1 outside the face or without a normal, 0 no kept material
        // behind it, 1 kept, 2 kept and supported. Rows are classified in parallel;
        // collecting in grid order up to the first kernel failure reproduces the serial
        // walk exactly.
        std::vector<Sample> pts;
        *in_face = 0;
        double u0, u1, v0, v1;
        try {
            BRepTools::UVBounds(f, u0, u1, v0, v1);
        } catch (const Standard_Failure&) {
            return pts;
        }
        const int count = n * n;
        std::vector<signed char> state(count, -1);
        std::vector<gp_Pnt> where(count);
        std::vector<gp_Dir> normal(count);
        std::atomic<int> first_failure{count};
        const bool reversed = f.Orientation() == TopAbs_REVERSED;
        chudware::pool::shared().parallel_for(n, [&](int i) {
            int index = i * n;
            try {
                ThreadSampler& ts = samplers.mine();
                ts.bind(f);
                for (int j = 0; j < n; ++j, ++index) {
                    if (cut_short || seconds_left() <= 0.0) {
                        cut_short = true;
                        return;
                    }
                    const double u = u0 + (i + 0.5) / n * (u1 - u0);
                    const double v = v0 + (j + 0.5) / n * (v1 - v0);
                    if (ts.inside->Perform(gp_Pnt2d(u, v)) != TopAbs_IN) continue;
                    BRepLProp_SLProps props(*ts.sa, u, v, 1, 1e-7);
                    if (!props.IsNormalDefined()) continue;
                    gp_Dir nrm = props.Normal();
                    if (reversed) nrm.Reverse();
                    const gp_Pnt p = props.Value();
                    const gp_Vec step = gp_Vec(nrm) * probe;
                    state[index] = 0;
                    if (!ts.in_kept(p.Translated(-step))) continue;
                    where[index] = p;
                    normal[index] = nrm;
                    state[index] = ts.in_rest(p.Translated(step)) ? 2 : 1;
                }
            } catch (const Standard_Failure&) {
                // The serial walk had already counted a sample whose normal was defined
                // when its classification raised; it never recorded it as kept.
                const int stop = (index < count && state[index] == 0) ? index + 1 : index;
                int seen = first_failure.load();
                while (stop < seen && !first_failure.compare_exchange_weak(seen, stop)) {
                }
            }
        });
        const int stop = first_failure.load();
        for (int k = 0; k < stop; ++k) {
            if (state[k] < 0) continue;
            ++*in_face;
            if (state[k] > 0) pts.push_back({where[k], state[k] == 2, normal[k]});
        }
        return pts;
    };

    std::size_t n_float = 0, n_over = 0, n_touch = 0;
    std::set<std::string> flagged, seen_independent, attached;
    // `not_checked` names every additive feature whose attachment could NOT be judged, once
    // each, with the reason in `not_checked_reasons`. A feature that is skipped is never
    // reported as attached.
    std::set<std::string> not_checked_ids(unavailable_patterns.begin(), unavailable_patterns.end());
    auto mark_not_checked = [&](const std::string& fid, const std::string& why) {
        if (not_checked_ids.insert(fid).second) out["not_checked"].push_back(fid);
        out["not_checked_reasons"][fid] = why;
    };
    const char* const kOutOfTime = "the check's time budget was exhausted";
    // The splits are independent and take nearly all of the time, so they run on the pool, one
    // batch ahead of the loop that judges them in tree order.
    struct Split {
        TopoDS_Shape tool, common, rest;
        double tool_vol = 0.0, kept = 0.0;
        bool out_of_time = false;
        std::string raised;
    };
    std::vector<Split> splits;
    std::map<const ToolRec*, std::size_t> first_split;
    for (const ToolRec& tr : r.tool_recs) {
        if (tr.role != "add" || (has_filter && !filter.count(tr.feature_id)) ||
            tr.feature_id == base_fid || authored_new(tr.feature_id))
            continue;
        first_split[&tr] = splits.size();
        for (const TopoDS_Shape& t : solids_of(tr.tool)) {
            splits.emplace_back();
            splits.back().tool = t;
        }
    }
    const auto run_split = [&](Split& job) {
        try {
            Handle(SelfIntersectBudget) limit = new SelfIntersectBudget(seconds_left());
            ::geom::PairSplit split = ::geom::split_pair(
                part, job.tool, /*fuzzy=*/0.0, /*want_b_minus_a=*/false, limit->Start());
            job.out_of_time = limit->broke();
            if (job.out_of_time || split.common.IsNull() || split.a_minus_b.IsNull()) return;
            job.tool_vol = eval_vol_or_zero(job.tool);
            job.kept = eval_vol_or_zero(split.common);
            job.common = std::move(split.common);
            job.rest = std::move(split.a_minus_b);
        } catch (const Standard_Failure& ex) {
            job.raised = std::string("the boolean common/cut raised: ") +
                         (ex.GetMessageString() ? ex.GetMessageString() : "unknown");
        }
    };
    std::size_t split_end = 0;
    const auto split_of = [&](std::size_t index) {
        if (index >= split_end) {
            const std::size_t begin = index;
            split_end = std::min(splits.size(),
                begin + std::max(1, chudware::pool::shared().max_workers()));
            chudware::pool::shared().parallel_for(static_cast<int>(split_end - begin),
                                                  [&](int k) { run_split(splits[begin + k]); });
        }
        return std::move(splits[index]);
    };
    for (const ToolRec& tr : r.tool_recs) {
        if (tr.role != "add") continue;
        if (has_filter && !filter.count(tr.feature_id)) continue;
        if (tr.feature_id == base_fid) continue;
        if (authored_new(tr.feature_id)) {
            if (seen_independent.insert(tr.feature_id).second)
                out["independent"].push_back(tr.feature_id);
            continue;
        }
        const std::vector<TopoDS_Shape> instances = solids_of(tr.tool);
        for (std::size_t inst = 0; inst < instances.size(); ++inst) {
            if (cut_short || seconds_left() <= 0.0) {
                mark_not_checked(tr.feature_id, kOutOfTime);
                break;
            }
            const TopoDS_Shape& t = instances[inst];
            const Split split = split_of(first_split.at(&tr) + inst);
            if (split.out_of_time) {
                mark_not_checked(tr.feature_id, kOutOfTime);
                break;
            }
            if (!split.raised.empty()) {
                mark_not_checked(tr.feature_id, split.raised);
                continue;
            }
            const TopoDS_Shape &X = split.common, &Y = split.rest;
            if (X.IsNull() || Y.IsNull()) {
                mark_not_checked(tr.feature_id,
                                 "the boolean common/cut of the part with this feature's "
                                 "tool did not complete");
                continue;
            }
            const double tool_vol = split.tool_vol, kept = split.kept;
            // Fully consumed downstream (eval_feature_overlap's dead/swallowed case) or the
            // feature IS the whole remaining part: attachment is not the question.
            if (kept < std::max(1e-3, 1e-4 * tool_vol)) continue;
            const std::vector<TopoDS_Shape> rest = solids_of(Y);
            // What the split removed is known, so only a nearly empty rest needs measuring.
            if (rest.empty() || (part_vol - kept < 1.0 && eval_vol_or_zero(Y) < 1e-3)) continue;

            json e{{"feature_id", tr.feature_id}, {"name", feature_name(tr.feature_id)},
                   {"tool_volume_mm3", tool_vol}, {"kept_volume_mm3", kept}};
            if (const json* f = find_feature_c(s.doc, tr.feature_id))
                if (f->contains("type")) e["type"] = (*f)["type"];
            if (instances.size() > 1) e["instance"] = inst;

            // X and Y come from one PaveFiller, so where they meet they share its vertices:
            // a shared vertex means they touch, and the exact distance (every face of X
            // against every face of the rest of the part, half of this check's time on a
            // 950-face palm) is only needed when they share none.
            bool touching = false;
            gp_Pnt touch_point;
            {
                TopTools_IndexedMapOfShape x_vertices;
                TopExp::MapShapes(X, TopAbs_VERTEX, x_vertices);
                for (TopExp_Explorer ex(Y, TopAbs_VERTEX); ex.More() && !touching; ex.Next())
                    if (x_vertices.Contains(ex.Current())) {
                        touching = true;
                        touch_point = BRep_Tool::Pnt(TopoDS::Vertex(ex.Current()));
                    }
            }
            std::optional<BRepExtrema_DistShapeShape> dss;
            if (!touching) {
                Handle(SelfIntersectBudget) limit = new SelfIntersectBudget(seconds_left());
                dss.emplace(X, Y, Extrema_ExtFlag_MINMAX, Extrema_ExtAlgo_Grad, limit->Start());
                if (limit->broke()) {
                    mark_not_checked(tr.feature_id, kOutOfTime);
                    break;
                }
            }
            const bool dist_ok = touching || (dss->IsDone() && dss->NbSolution() > 0);
            const double gap = touching ? 0.0 : dist_ok ? dss->Value() : 0.0;
            char buf[512];
            const std::string who = tr.feature_id + " \"" + e["name"].get<std::string>() + "\"";
            if (dist_ok && gap > gap_tol) {
                const gp_Pnt a = dss->PointOnShape1(1), b = dss->PointOnShape2(1);
                e["verdict"] = "floating";
                e["gap_mm"] = gap;
                e["location"] = centroid_of(X);
                e["nearest_point"] = pt_json(a);
                e["nearest_point_on_part"] = pt_json(b);
                std::snprintf(buf, sizeof(buf),
                    "%s is NOT attached: its material is a separate solid %.3g mm from the "
                    "rest of the part (nearest [%.2f, %.2f, %.2f] -> [%.2f, %.2f, %.2f]). "
                    "Check its %s.",
                    who.c_str(), gap, a.X(), a.Y(), a.Z(), b.X(), b.Y(), b.Z(),
                    is_primitive(e) ? "at/axis placement and size" : "sketch plane / start offset");
                e["detail"] = buf;
                ++n_float;
                flagged.insert(tr.feature_id);
                out["features"].push_back(e);
                continue;
            }
            e["gap_mm"] = gap;
            e["contact_area_mm2"] =
                std::max(0.0, 0.5 * (area_of(X) + area_of(Y) - part_area));

            samplers.set_tool(t);
            // The base is the feature's FOOT: the face that sits on the part. Rank the faces
            // by the SHARE of their kept area that has material behind it, not by the
            // supported area. A proud boss's side wall is only partly buried, and that
            // buried band can equal or exceed the fully seated foot (tool_flange f24: wall
            // 2*pi*3.6*1.6 = annulus foot 36.19 mm^2, so the wall read as a 39 % overhang).
            // A coarse 8x8 pass sizes every face; the near-best faces get the 36x36 pass and
            // the best fine share wins. Near-ties go to the larger supported area, then to a
            // key that depends on neither the face order nor the sign of a coordinate, so a
            // mirrored pair of features always gets the same verdict.
            struct FaceSupport {
                TopoDS_Face face;
                double area = 0.0;      // whole face
                double sup_area = 0.0;  // coarse supported area
                double frac = 0.0;      // coarse supported share of the kept samples
                int surf_type = 0;
                double centre_dist = 0.0;  // face centroid to tool centroid (mirror-invariant)
                gp_Pnt centre;
                std::vector<Sample> fine;  // fine pass (chosen candidates only)
                int fine_in_face = 0;
                double fine_frac = 0.0, fine_sup_area = 0.0;
            };
            gp_Pnt tool_centre;
            try {
                GProp_GProps tgp;
                BRepGProp::VolumeProperties(t, tgp);
                tool_centre = tgp.CentreOfMass();
            } catch (const Standard_Failure&) {
            }
            std::vector<FaceSupport> faces;
            double base_sup = 0.0, max_face_area = 0.0;
            constexpr int fine_grid = 36;
            auto measure_support = [&](int grid) {
                faces.clear();
                base_sup = 0.0;
                for (TopExp_Explorer fx(t, TopAbs_FACE); fx.More() && !cut_short; fx.Next()) {
                    FaceSupport fs;
                    fs.face = TopoDS::Face(fx.Current());
                    try {
                        GProp_GProps fgp;
                        BRepGProp::SurfaceProperties(fs.face, fgp);
                        fs.area = std::max(0.0, fgp.Mass());
                        fs.centre = fgp.CentreOfMass();
                        fs.centre_dist = fs.centre.Distance(tool_centre);
                        fs.surf_type = int(BRepAdaptor_Surface(fs.face).GetType());
                    } catch (const Standard_Failure&) {
                        continue;
                    }
                    max_face_area = std::max(max_face_area, fs.area);
                    int in_face = 0;
                    auto pts = sample_face(fs.face, grid, &in_face);
                    if (pts.empty()) continue;
                    std::size_t sup = 0;
                    for (const Sample& sm : pts) sup += sm.supported ? 1 : 0;
                    fs.sup_area = fs.area * double(sup) / double(in_face);
                    fs.frac = double(sup) / double(pts.size());
                    base_sup = std::max(base_sup, fs.sup_area);
                    if (grid == fine_grid && sup > 0) {
                        fs.fine = std::move(pts);
                        fs.fine_in_face = in_face;
                    }
                    faces.push_back(std::move(fs));
                }
            };
            measure_support(8);
            const double min_contact = std::max(0.25, min_contact_frac * max_face_area);
            // A later pocket may leave a rim narrower than the coarse grid spacing.
            // A split reporting substantial contact warrants a finer search, never a
            // pass by itself. Retain the same support and overhang thresholds.
            const bool retry = base_sup < min_contact &&
                               e["contact_area_mm2"].get<double>() >= min_contact;
            if (retry) measure_support(fine_grid);
            if (cut_short) {
                mark_not_checked(tr.feature_id, kOutOfTime);
                break;
            }
            // A near-tie on the fine pass: within the grid's sampling noise (0.02 of the
            // share), then within 1 % of the supported area.
            constexpr double kFracTie = 0.02, kAreaTie = 0.01;
            auto ranks_above = [&](const FaceSupport& a, const FaceSupport& b) {
                if (std::abs(a.fine_frac - b.fine_frac) > kFracTie)
                    return a.fine_frac > b.fine_frac;
                const double sa = a.fine_sup_area, sb = b.fine_sup_area;
                if (std::abs(sa - sb) > kAreaTie * std::max({sa, sb, 1e-9})) return sa > sb;
                if (a.surf_type != b.surf_type) return a.surf_type < b.surf_type;
                if (std::abs(a.centre_dist - b.centre_dist) > 1e-6)
                    return a.centre_dist < b.centre_dist;
                return false;
            };
            std::vector<FaceSupport*> cands;
            for (FaceSupport& fs : faces)
                if (fs.sup_area >= min_contact) cands.push_back(&fs);
            if (cands.empty()) {
                const gp_Pnt a = touching ? touch_point
                                 : dist_ok ? dss->PointOnShape1(1) : gp_Pnt();
                e["verdict"] = "barely_touching";
                e["supported_area_mm2"] = base_sup;
                e["location"] = pt_json(a);
                std::snprintf(buf, sizeof(buf),
                    "%s only TOUCHES the part (edge/point contact near [%.2f, %.2f, %.2f], "
                    "%.3g mm^2 of face contact): it is not seated on a supporting face.",
                    who.c_str(), a.X(), a.Y(), a.Z(), base_sup);
                e["detail"] = buf;
                ++n_touch;
                flagged.insert(tr.feature_id);
                out["features"].push_back(e);
                continue;
            }
            // Exact keys here (a strict order for the sort); the tolerances apply only to
            // the fine-pass choice below.
            std::stable_sort(cands.begin(), cands.end(),
                             [](const FaceSupport* a, const FaceSupport* b) {
                                 if (a->frac != b->frac) return a->frac > b->frac;
                                 if (a->sup_area != b->sup_area) return a->sup_area > b->sup_area;
                                 if (a->surf_type != b->surf_type)
                                     return a->surf_type < b->surf_type;
                                 return a->centre_dist < b->centre_dist;
                             });
            // The coarse grid has 64 samples, so its share is noisy: fine-pass every
            // candidate within 0.15 of the best coarse share (at most 6 faces).
            const double coarse_floor = cands.front()->frac - 0.15;
            FaceSupport* chosen = nullptr;
            for (std::size_t c = 0; c < cands.size() && c < 6; ++c) {
                FaceSupport& fs = *cands[c];
                if (c > 0 && fs.frac < coarse_floor) break;
                if (fs.fine.empty())
                    fs.fine = sample_face(fs.face, fine_grid, &fs.fine_in_face);
                if (fs.fine.empty() || fs.fine_in_face <= 0) continue;
                std::size_t sup = 0;
                for (const Sample& sm : fs.fine) sup += sm.supported ? 1 : 0;
                fs.fine_frac = double(sup) / double(fs.fine.size());
                fs.fine_sup_area = fs.area * double(sup) / double(fs.fine_in_face);
                if (!chosen || ranks_above(fs, *chosen)) chosen = &fs;
            }
            if (cut_short) {
                mark_not_checked(tr.feature_id, kOutOfTime);
                break;
            }
            if (!chosen) {
                // The fine grid found no kept sample on any candidate: use the best
                // coarse face as it is.
                chosen = cands.front();
                chosen->fine_frac = chosen->frac;
                chosen->fine_sup_area = chosen->sup_area;
            }
            // Only the base face's surviving share counts (a later shell or cut can remove
            // most of it).
            const TopoDS_Face& base = chosen->face;
            const int in_face = chosen->fine_in_face;
            const std::vector<Sample>& pts = chosen->fine;
            const double base_area =
                chosen->area * (in_face > 0 ? double(pts.size()) / double(in_face) : 1.0);
            std::vector<gp_Pnt> sup_pts, un_pts;
            for (const Sample& sm : pts) (sm.supported ? sup_pts : un_pts).push_back(sm.p);
            const double frac = pts.empty() ? chosen->fine_frac
                                            : double(sup_pts.size()) / pts.size();
            const double over_area = base_area * (1.0 - frac);
            e["base_face_area_mm2"] = base_area;
            e["base_face_center"] = pt_json(chosen->centre);
            try {
                double u0, u1, v0, v1;
                BRepTools::UVBounds(base, u0, u1, v0, v1);
                BRepAdaptor_Surface bsa(base);
                BRepLProp_SLProps bp(bsa, 0.5 * (u0 + u1), 0.5 * (v0 + v1), 1, 1e-7);
                if (bp.IsNormalDefined()) {
                    gp_Dir bn = bp.Normal();
                    if (base.Orientation() == TopAbs_REVERSED) bn.Reverse();
                    e["base_face_normal"] = json::array({bn.X(), bn.Y(), bn.Z()});
                }
            } catch (const Standard_Failure&) {
            }
            e["supported_area_mm2"] = base_area * frac;
            e["supported_frac"] = frac;
            e["overhang_frac"] = 1.0 - frac;
            // A feature sunk INTO the part (a post set through a plate and flush with its far
            // side) has no seated foot: its best-backed face is a side wall, of which only
            // the buried band is backed. It is held all round, not hanging.
            // A feature that continues the part in its own plane (a motor pad on an arm plate,
            // a clevis cheek on a web, each as thick as what it joins) has no foot either: it
            // is joined along a side wall over its whole length along that wall, and the part
            // ends flush with both of its caps there. A rib resting on a plate is joined over
            // its whole width too, but the plate runs on past its ends.
            const auto embedded = [&] {
                struct Side { int kind; gp_Dir dir; const FaceSupport* fs; };  // 0 plane, 1 cylinder
                std::vector<Side> sides;
                std::vector<gp_Dir> axes;
                std::map<const FaceSupport*, std::vector<Sample>> fine;
                for (const FaceSupport& fs : faces) {
                    BRepAdaptor_Surface sa(fs.face);
                    if (sa.GetType() == GeomAbs_Plane)
                        sides.push_back({0, sa.Plane().Axis().Direction(), &fs});
                    else if (sa.GetType() == GeomAbs_Cylinder)
                        sides.push_back({1, sa.Cylinder().Axis().Direction(), &fs});
                    else return false;
                    const gp_Dir& d = sides.back().dir;
                    if (std::none_of(axes.begin(), axes.end(),
                                     [&](const gp_Dir& a) { return a.IsParallel(d, 1e-3); }))
                        axes.push_back(d);
                }
                for (const gp_Dir& axis : axes) {
                    std::vector<const FaceSupport*> walls;
                    bool prism = true;
                    for (const Side& side : sides) {
                        const double c = std::abs(side.dir.Dot(axis));
                        if (side.kind == 1 ? c > 1.0 - 1e-6 : c < 1e-6) walls.push_back(side.fs);
                        else if (side.kind == 1 || c < 1.0 - 1e-6) { prism = false; break; }
                    }
                    if (!prism || walls.empty()) continue;
                    double lo = 1e300, hi = -1e300;
                    std::vector<std::vector<std::pair<double, bool>>> stations;
                    for (const FaceSupport* wall : walls) {
                        auto it = fine.find(wall);
                        if (it == fine.end()) {
                            int sampled = 0;
                            it = fine.emplace(wall, sample_face(wall->face, 36,
                                                                &sampled)).first;
                        }
                        stations.emplace_back();
                        for (const Sample& sm : it->second) {
                            const double h = gp_Vec(sm.p.XYZ()).Dot(gp_Vec(axis));
                            stations.back().push_back({h, sm.supported});
                            lo = std::min(lo, h);
                            hi = std::max(hi, h);
                        }
                    }
                    if (!(hi > lo)) continue;
                    // A slice of the prism every wall of which is backed by the part.
                    constexpr int kSlices = 36;
                    // Joined in plane: every slice holds joined wall, and the part behind
                    // the joint ends flush with the feature's caps at both ends.
                    std::vector<char> joined(kSlices, 0);
                    std::size_t joint = 0, flush = 0;
                    try {
                        ThreadSampler& here = samplers.mine();
                        const gp_Vec along(axis);
                        const double margin = (hi - lo) / kSlices + 2.0 * probe;
                        for (const FaceSupport* wall : walls)
                            for (const Sample& sm : fine.at(wall)) {
                                if (!sm.supported) continue;
                                const double h = gp_Vec(sm.p.XYZ()).Dot(along);
                                joined[std::min(kSlices - 1,
                                                int((h - lo) / (hi - lo) * kSlices))] = 1;
                                ++joint;
                                const gp_Pnt behind = sm.p.Translated(gp_Vec(sm.n) * probe);
                                if (!here.in_rest(behind.Translated(along * (hi - h + margin))) &&
                                    !here.in_rest(behind.Translated(along * (lo - h - margin))))
                                    ++flush;
                            }
                    } catch (const Standard_Failure&) {
                        joint = 0;
                    }
                    if (joint > 0 && 2 * flush >= joint &&
                        std::all_of(joined.begin(), joined.end(), [](char f) { return f != 0; }))
                        return true;
                    for (int k = 0; k < kSlices; ++k) {
                        const bool held = std::all_of(stations.begin(), stations.end(),
                            [&](const auto& wall) {
                                int in_slice = 0;
                                for (const auto& [h, supported] : wall) {
                                    if (std::min(kSlices - 1,
                                                 int((h - lo) / (hi - lo) * kSlices)) != k)
                                        continue;
                                    if (!supported) return false;
                                    ++in_slice;
                                }
                                return in_slice > 0;
                            });
                        if (held) return true;
                    }
                }
                return false;
            };
            // A foot that straddles its support, running past it on OPPOSITE sides along some
            // direction and off one edge along at most one other, is a head or a span: a cap
            // wider than the shaft end it sits on, a pad centred over a narrower post, a
            // knuckle across a link end that is longer than the link is wide (its round half
            // necessarily hangs past the end). That is the shape asked for. An overhang runs
            // off the support's edge on one side only (a rib past a plate's rim), or off
            // edges in two directions (a post centred on the rim, held through part of its
            // length).
            const auto straddles = [&] {
                Bnd_Box sb, ub;
                for (const gp_Pnt& p : sup_pts) sb.Add(p);
                for (const gp_Pnt& p : un_pts) ub.Add(p);
                if (sb.IsVoid() || ub.IsVoid()) return false;
                double s0[3], s1[3], u0[3], u1[3];
                sb.Get(s0[0], s0[1], s0[2], s1[0], s1[1], s1[2]);
                ub.Get(u0[0], u0[1], u0[2], u1[0], u1[1], u1[2]);
                int one_sided = 0, two_sided = 0;
                for (int k = 0; k < 3; ++k) {
                    const double tol = std::max(probe, 0.02 * (std::max(s1[k], u1[k]) -
                                                                std::min(s0[k], u0[k])));
                    const bool below = u0[k] < s0[k] - tol, above = u1[k] > s1[k] + tol;
                    if (below && above) ++two_sided;
                    else if (below || above) ++one_sided;
                }
                return two_sided > 0 && one_sided <= 1;
            };
            const bool overhangs =
                1.0 - frac > overhang_tol && over_area > std::max(0.25, 1e-6 * diag * diag) &&
                // If the coarse grid missed the joint, require actual backing. A thin
                // rim with a missing side can otherwise resemble a flush side joint.
                !sup_pts.empty() && (retry || (!straddles() && !embedded()));
            if (cut_short) {
                mark_not_checked(tr.feature_id, kOutOfTime);
                break;
            }
            if (overhangs) {
                double cx = 0, cy = 0, cz = 0, reach = 0.0;
                Bnd_Box region;
                for (const gp_Pnt& p : un_pts) {
                    cx += p.X(); cy += p.Y(); cz += p.Z();
                    region.Add(p);
                    double best = 1e300;
                    for (const gp_Pnt& q : sup_pts) best = std::min(best, p.SquareDistance(q));
                    reach = std::max(reach, std::sqrt(best));
                }
                const double k = 1.0 / double(un_pts.size());
                double x0, y0, z0, x1, y1, z1;
                region.Get(x0, y0, z0, x1, y1, z1);
                e["verdict"] = "overhang";
                e["overhang_area_mm2"] = over_area;
                e["overhang_mm"] = reach;
                e["location"] = json::array({cx * k, cy * k, cz * k});
                e["region"] = {{"min", json::array({x0, y0, z0})},
                               {"max", json::array({x1, y1, z1})}};
                // The unsupported patch itself (subsampled to <= 400 points, with the grid
                // pitch) so a close-up can paint exactly where nothing is underneath.
                json patch = json::array();
                const std::size_t stride = std::max<std::size_t>(1, (un_pts.size() + 399) / 400);
                for (std::size_t q = 0; q < un_pts.size(); q += stride)
                    patch.push_back(json::array({std::round(un_pts[q].X() * 1e3) / 1e3,
                                                 std::round(un_pts[q].Y() * 1e3) / 1e3,
                                                 std::round(un_pts[q].Z() * 1e3) / 1e3}));
                e["unsupported_points"] = std::move(patch);
                e["sample_pitch_mm"] =
                    std::sqrt(base_area / std::max<double>(1.0, double(pts.size()))) *
                    std::sqrt(double(stride));
                std::snprintf(buf, sizeof(buf),
                    "%s OVERHANGS its support. %.0f%% (%.3g of %.3g mm^2) of its foot face has "
                    "no material behind it. The free area goes %.3g mm past the supported edge, "
                    "near [%.2f, %.2f, %.2f]. The foot face is the face with the largest "
                    "supported share. If the overhang is not intended, move the feature onto "
                    "the part or extend the support.",
                    who.c_str(), 100.0 * (1.0 - frac), over_area, base_area, reach,
                    cx * k, cy * k, cz * k);
                e["detail"] = buf;
                ++n_over;
                flagged.insert(tr.feature_id);
                out["features"].push_back(e);
                continue;
            }
            attached.insert(tr.feature_id);
        }
    }
    for (const std::string& fid : attached)
        if (!flagged.count(fid) && !not_checked_ids.count(fid)) out["attached"].push_back(fid);
    out["complete"] = out["not_checked"].empty();
    out["ok"] = flagged.empty() && out["complete"].get<bool>();
    out["flagged"] = json(std::vector<std::string>(flagged.begin(), flagged.end()));
    char sbuf[256];
    if (!out["complete"].get<bool>())
        std::snprintf(sbuf, sizeof(sbuf),
                      "Attachment check incomplete; see not_checked and flagged features.");
    else if (flagged.empty())
        std::snprintf(sbuf, sizeof(sbuf),
                      "Every additive feature is seated on the part (%zu solid%s).",
                      part_solids.size(), part_solids.size() == 1 ? "" : "s");
    else
        std::snprintf(sbuf, sizeof(sbuf),
                      "%zu feature(s) not properly attached: %zu floating, %zu overhanging, "
                      "%zu barely touching (%zu solid%s).",
                      flagged.size(), n_float, n_over, n_touch, part_solids.size(),
                      part_solids.size() == 1 ? "" : "s");
    out["summary"] = sbuf;
    out["attached_count"] = out["attached"].size();
    return out;
}

}  // namespace chudware::doc

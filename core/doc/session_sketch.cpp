// Active sketch and associative references. See session.h for the public interface.

#include "doc/session.h"
#include "doc/session_internal.h"
#include "doc/session_ops_internal.h"
#include "doc/session_analysis_internal.h"

#include "doc/recon.h"
#include "geom/airfoil.h"
#include "geom/dress.h"
#include "geom/face_normal.h"
#include "geom/profile.h"
#include "geom/profile3d.h"
#include "sketch/sketch3d.h"
#include "sketch/sketch_define.h"
#include "util/expr.h"

#include <BRepAdaptor_Surface.hxx>
#include <BRepGProp.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <GProp_GProps.hxx>
#include <GeomAbs_CurveType.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <Poly_Triangulation.hxx>
#include <TopAbs.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Wire.hxx>
#include <gp_Dir.hxx>
#include <gp_Pln.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace chudware::doc {

using nlohmann::json;
using namespace session_detail;

namespace session_detail {

static std::atomic<std::uint64_t> g_sketch_session_seq{1};

// ============================================================ C18 sketch helpers
// C++ port of the active-sketch interaction core in engine/doc/session.py.

// session.py::_find_sketch_feature — locate a "sketch" feature by id (throws on a
// missing id / non-sketch). Returns a reference into s.doc["features"].
static json& find_sketch_feature(Session& s, const std::string& fid) {
    if (s.doc.contains("features") && s.doc["features"].is_array())
        for (json& f : s.doc["features"])
            if (f.is_object() && f.value("id", std::string()) == fid) {
                if (f.value("type", std::string()) != "sketch")
                    throw OpError("invalid_op", "feature '" + fid + "' is not a sketch",
                                  {{"reason", "not a sketch"}});
                return f;
            }
    throw OpError("invalid_op", "no sketch feature '" + fid + "'", {{"reason", "unknown sketch"}});
}

// The sketch feature's params dict ({entities, constraints}). Host canonical shape
// stores them under "params"; a flat fallback reads them off the feature directly.
static const json& sketch_params(const json& feat) {
    const auto params = feat.find("params");
    return params != feat.end() && params->is_object() ? *params : feat;
}

// Resolve a plane against the compile at the sketch's position in history.
// Never replace a missing or unresolvable reference with the world-top plane.
static chudware::geom::SketchPlane resolve_sketch_plane_base(const json& doc, const json& feat,
                                                             const CompileResult* pre) {
    json plane_ref;
    if (feat.contains("refs") && feat["refs"].is_object() && feat["refs"].contains("plane"))
        plane_ref = feat["refs"]["plane"];
    else if (feat.contains("plane"))
        plane_ref = feat["plane"];
    if (plane_ref.is_null())
        throw OpError("invalid_op", "sketch has no refs.plane", {{"reason", "no plane"}});
    std::string name;
    if (plane_ref.is_string()) name = plane_ref.get<std::string>();
    else if (plane_ref.is_object() && plane_ref.value("kind", std::string()) == "datum" &&
             plane_ref.contains("feature") && plane_ref["feature"].is_string())
        name = plane_ref["feature"].get<std::string>();
    std::string bare = name;
    if (bare.rfind("plane.", 0) == 0) bare = bare.substr(6);
    if (bare == "top")   return chudware::geom::SketchPlane::top();
    if (bare == "front") return chudware::geom::SketchPlane::front();
    if (bare == "right") return chudware::geom::SketchPlane::right();

    // Non-reserved ref: a created datum-plane feature (offset/midplane/angle/three_point/
    // …). Recompile and read its resolved frame from the datums side-channel so the sketch
    // lands ON that plane (origin + offset) instead of silently falling back to TOP — which
    // was the long-standing "offset plane sketches on the base plane" bug.
    if (!name.empty()) {
        // Serve from the caller's already-compiled result when it has one (the warm
        // read-cache / refresh_sketch_external_refs' `pre`) — datums are part of every
        // CompileResult, so this lookup needs no recompile of its own.
        const CompileResult& r = *pre;
        if (r.datums.is_array()) {
            auto v3 = [](const json& a, const Eigen::Vector3d& dflt) -> Eigen::Vector3d {
                if (a.is_array() && a.size() == 3 && a[0].is_number())
                    return Eigen::Vector3d(a[0].get<double>(), a[1].get<double>(),
                                           a[2].get<double>());
                return dflt;
            };
            for (const json& d : r.datums) {
                if (!d.is_object() || d.value("id", std::string()) != name) continue;
                const std::string k = d.value("kind", std::string());
                if (k != "plane" && k != "csys") break;  // axis/point/curve aren't sketchable
                chudware::geom::SketchPlane p;
                p.origin = v3(d.value("origin", json()), Eigen::Vector3d(0, 0, 0));
                p.uAxis  = v3(d.value("x_dir",  json()), Eigen::Vector3d(1, 0, 0));
                p.vAxis  = v3(d.value("y_dir",  json()), Eigen::Vector3d(0, 1, 0));
                p.normal = v3(d.value("normal", json()), Eigen::Vector3d(0, 0, 1));
                return p;
            }
        }
    }
    // Queries and fingerprint selectors use the compiler's face-pick path.
    if (plane_ref.is_object() && pre && !pre->shapes.empty()) {
        const TopoDS_Shape& body = pre->shapes.back();
        TopoDS_Face face;
        if (chudware::doc::is_geom_query(plane_ref)) {
            const auto picks = chudware::doc::resolve_geom_query(body, plane_ref);
            if (!picks.error.empty())
                throw OpError("sketch_plane_unavailable", "sketch plane: " + picks.error);
            if (!picks.faces.empty()) face = picks.faces.front();
        } else {
            const auto picks = chudware::doc::resolve_face_picks(body, plane_ref, "sketch plane");
            if (!picks.faces.empty()) face = picks.faces.front();
        }
        if (!face.IsNull()) {
            BRepAdaptor_Surface ad(face);
            if (ad.GetType() != GeomAbs_Plane)
                throw OpError("sketch_plane_unavailable", "sketch plane face is not planar");
            const gp_Dir nd = ::chudware::geom::plane_outward_normal(face, ad.Plane());
            GProp_GProps props;
            BRepGProp::SurfaceProperties(face, props);
            const gp_Pnt cm = props.CentreOfMass();
            return chudware::geom::SketchPlane::from(
                Eigen::Vector3d(cm.X(), cm.Y(), cm.Z()),
                Eigen::Vector3d(nd.X(), nd.Y(), nd.Z()));
        }
    }
    throw OpError("sketch_plane_unavailable", "sketch plane could not be resolved",
                  {{"plane", plane_ref}});
}

// The sketch's optional `offset` (params.offset, or a top-level offset), evaluated against
// the doc's global equations like every other dimension. 0 when absent or unevaluable.
static double sketch_plane_offset(const json& doc, const json& feat) {
    const json* v = nullptr;
    if (feat.contains("params") && feat["params"].is_object() && feat["params"].contains("offset"))
        v = &feat["params"]["offset"];
    else if (feat.contains("offset"))
        v = &feat["offset"];
    if (v == nullptr || v->is_null()) return 0.0;
    try {
        if (v->is_number()) return v->get<double>();
        std::string expr;
        if (v->is_string()) {
            expr = v->get<std::string>();
        } else if (v->is_object()) {
            auto e = v->find("expr");
            if (e != v->end() && e->is_string() && !e->get<std::string>().empty()) {
                expr = e->get<std::string>();
            } else {
                auto val = v->find("value");
                return (val != v->end() && val->is_number()) ? val->get<double>() : 0.0;
            }
        } else {
            return 0.0;
        }
        std::map<std::string, double> env;
        const json globals = env_from_doc(doc);  // items() only refers to it: keep it alive
        for (const auto& [name, value] : globals.items())
            if (value.is_number()) env[name] = value.get<double>();
        return chudware::util::evaluate(expr, env);
    } catch (...) {
        return 0.0;
    }
}

// The plane a sketch actually lies on: its resolved reference plane shifted along the normal
// by the sketch's `offset` — exactly what compile_document builds its profile on
// (DocumentCompiler::build_sketch). Without the shift every session-side consumer (the ghost /
// sketch-overview frame, the live sketch overlay, convert/project) drew an offset sketch on
// the unshifted plane: an agent's raised emblem sketched 3.5 mm up on plane.top ghosted at
// z = 0, through the bottom of its own extrusion (2026-09-29).
chudware::geom::SketchPlane resolve_sketch_plane_doc(const json& doc, const json& feat,
                                                  const CompileResult* pre) {
    chudware::geom::SketchPlane plane = resolve_sketch_plane_base(doc, feat, pre);
    const double offset = sketch_plane_offset(doc, feat);
    if (offset != 0.0) plane.origin += plane.normal * offset;
    return plane;
}

// Session convenience wrapper (the original entry point, predating the cached-compile overload).
// PERF: a valid read-cache compile (compiled_rev == revision, never stale — every
// geometry-changing op bumps revision) already carries the datums side-channel and the
// surviving shapes this resolution reads, so serve it instead of recompiling the tree
// per plane lookup.
static chudware::geom::SketchPlane resolve_sketch_plane(Session& s, const json& feat) {
    return cached_external_sketch_plane(s.doc, feat,
                                        sketch_session_compiled(s, feat.value("id", std::string())),
                                        s.external_projection_cache);
}

// session.py::_plane_frame — 16-float row-major matrix mapping sketch (u,v,0,1) ->
// world. Columns are x_dir(uAxis), y_dir(vAxis), z_dir(normal), origin; rows 0..2
// are the affine rows, row 3 is [0,0,0,1].
static std::vector<double> plane_frame(const chudware::geom::SketchPlane& p) {
    std::vector<double> out;
    out.reserve(16);
    for (int i = 0; i < 3; ++i) {
        out.push_back(p.uAxis[i]);
        out.push_back(p.vAxis[i]);
        out.push_back(p.normal[i]);
        out.push_back(p.origin[i]);
    }
    out.insert(out.end(), {0.0, 0.0, 0.0, 1.0});
    return out;
}

// session.py::_DIM_TYPES — a redundant DRIVING dim over-defines; geometric relations
// don't (see _redundant_overdefines for the SW-parity rationale).
static bool is_dim_type(const std::string& t) {
    return t == "distance" || t == "angle" || t == "radius" || t == "diameter" || t == "length" ||
           t == "arc_length" || t == "rotate_point" || t == "signed_distance";
}

// session.py::_redundant_overdefines — true iff the redundant set contains a redundant
// driving dimension (a redundant geometric relation deliberately does NOT over-define).
static bool redundant_overdefines(const std::vector<std::string>& redundant,
                           const json& constraints_by_id) {
    if (redundant.empty() || !constraints_by_id.is_object()) return false;
    for (const std::string& cid : redundant) {
        if (!constraints_by_id.contains(cid)) continue;
        const json& c = constraints_by_id[cid];
        if (c.is_object() && is_dim_type(c.value("type", std::string())) &&
            !c.value("driven", false) && !c.contains("angle_ref"))
            return true;
    }
    return false;
}

// session.py::_overall_status — under|full|over classification.
static std::string overall_status(const json& statuses, int dof,
                           const std::vector<std::string>& conflicting,
                           const std::vector<std::string>& redundant,
                           const json& constraints_by_id) {
    bool any_over = false;
    if (statuses.is_object())
        for (auto it = statuses.begin(); it != statuses.end(); ++it)
            if (it.value().is_string() && it.value().get<std::string>() == "over") any_over = true;
    if (!conflicting.empty() || redundant_overdefines(redundant, constraints_by_id) || any_over)
        return "over";
    if (dof <= 0) return "full";
    return "under";
}

// session.py::_doc_entity_coords — freeze map: entity id -> stored coords (same key
// shape solve_sketch returns), stripping id/construction bookkeeping.
static json doc_entity_coords(const json& params) {
    json out = json::object();
    if (params.contains("entities") && params["entities"].is_array())
        for (const json& e : params["entities"]) {
            if (!e.is_object() || !e.contains("id")) continue;
            json rec = json::object();
            for (auto it = e.begin(); it != e.end(); ++it)
                if (it.key() != "id" && it.key() != "construction") rec[it.key()] = it.value();
            out[e["id"].get<std::string>()] = rec;
        }
    return out;
}

// Convert the solver's id-keyed coordinates to the array used by both sketch
// editors. Frozen coordinates on a rejected drag may lack construction flags.
// Index the authored flags once instead of searching the sketch for every id.
static json sketch_entity_array(const json& coords, const json& params) {
    json out = json::array();
    if (!coords.is_object() || coords.empty()) return out;
    std::unordered_set<std::string> construction;
    if (params.contains("entities") && params["entities"].is_array()) {
        for (const json& e : params["entities"]) {
            if (e.is_object() && e.value("construction", false) && e.contains("id") &&
                e["id"].is_string())
                construction.insert(e["id"].get_ref<const std::string&>());
        }
    }
    out.get_ref<json::array_t&>().reserve(coords.size());
    for (auto it = coords.begin(); it != coords.end(); ++it) {
        json rec = it.value();
        rec["id"] = it.key();
        rec["construction"] = construction.count(it.key()) != 0;
        out.push_back(std::move(rec));
    }
    return out;
}

// session.py::_sketch_constraints — pack every constraint for the host's dimension
// annotations: {id, type, refs, value, expr, driven, placement, measured, [axis], [cond]}.
static json sketch_constraints(const json& feat, const json& entity_coords) {
    json out = json::array();
    const json& params = sketch_params(feat);
    if (!params.contains("constraints") || !params["constraints"].is_array()) return out;
    for (const json& c : params["constraints"]) {
        if (!c.is_object()) continue;
        const json* val_obj = (c.contains("value") && c["value"].is_object()) ? &c["value"] : nullptr;
        json rec;
        rec["id"] = c.contains("id") ? c["id"] : json(nullptr);
        rec["type"] = c.contains("type") ? c["type"] : json(nullptr);
        rec["refs"] = (c.contains("refs") && c["refs"].is_array()) ? c["refs"] : json::array();
        rec["value"] = val_obj && val_obj->contains("value") ? (*val_obj)["value"] : json(nullptr);
        rec["expr"] = val_obj && val_obj->contains("expr") ? (*val_obj)["expr"] : json(nullptr);
        rec["driven"] = c.value("driven", false);
        if (c.contains("auto")) rec["auto"] = c["auto"];
        if (c.contains("angle_ref")) rec["angle_ref"] = c["angle_ref"];
        rec["placement"] = c.contains("placement") ? c["placement"] : json(nullptr);
        rec["measured"] = nullptr;
        if (c.contains("axis") && c["axis"].is_string() && !c["axis"].get<std::string>().empty())
            rec["axis"] = c["axis"];
        if (c.contains("cond") && c["cond"].is_array()) rec["cond"] = c["cond"];
        auto m = chudware::sketch::measure_constraint(c, entity_coords);
        if (m) rec["measured"] = *m;
        out.push_back(std::move(rec));
    }
    return out;
}

// Packed result of session.py::_solve_active (minus plane_frame). `warm` is the
// active-sketch warm state (nullopt for a cold solve). On a REJECTED solve
// (conflicting non-empty OR not converged) geometry is frozen at the doc's current
// coords and warm state is cleared.
static json skipped_constraints_json(const std::vector<std::pair<std::string, std::string>>& skipped,
                              const json& constraints) {
    json out = json::array();
    for (const auto& [id, reason] : skipped) {
        std::string type;
        if (constraints.is_array())
            for (const json& constraint : constraints)
                if (constraint.value("id", std::string()) == id) {
                    type = constraint.value("type", std::string());
                    break;
                }
        out.push_back(json{{"id", id}, {"type", type}, {"reason", reason}});
    }
    return out;
}

namespace {
struct SolveActive {
    std::optional<chudware::sketch::SolveState> state;  // nullopt when rejected
    json entities;          // list of coord dicts carrying id + construction
    json entity_map;        // id -> coord dict
    json statuses;          // id -> "under"|"full"|"over"
    int dof = 0;
    std::vector<std::string> conflicting;
    std::vector<std::string> redundant;
    json constraints_by_id;
    json skipped_constraints = json::array();
    bool rejected = false;
};

SolveActive solve_active(Session& s, const json& feat,
                         const std::optional<chudware::sketch::SolveState>& warm) {
    json env = env_from_doc(s.doc);
    const json& params = sketch_params(feat);
    json sk;
    sk["entities"] = params.contains("entities") ? params["entities"] : json::array();
    sk["constraints"] = params.contains("constraints") ? params["constraints"] : json::array();

    // Interactive solve (LDLT + connected-component decomposition). Exact/oracle
    // callers hit solve_sketch without interactive; this path is the live sketcher.
    chudware::sketch::SketchSolution sol =
        chudware::sketch::solve_sketch(sk, env, warm, /*time_budget_ms=*/std::nullopt,
                                    /*interactive=*/true);

    SolveActive out;
    out.rejected = !sol.conflicting.empty() || !sol.converged;
    out.conflicting = sol.conflicting;
    out.redundant = sol.redundant;
    out.dof = sol.dof;
    out.statuses = json::object();
    for (const auto& kv : sol.statuses) out.statuses[kv.first] = kv.second;

    out.entity_map = out.rejected ? doc_entity_coords(params) : std::move(sol.entities);
    out.entities = sketch_entity_array(out.entity_map, params);

    out.constraints_by_id = json::object();
    if (params.contains("constraints") && params["constraints"].is_array())
        for (const json& c : params["constraints"])
            if (c.is_object() && c.contains("id"))
                out.constraints_by_id[c["id"].get<std::string>()] = c;

    out.skipped_constraints = skipped_constraints_json(sol.skipped, sk["constraints"]);

    if (!out.rejected) out.state = std::move(sol.state);
    return out;
}

// std::vector<std::string> -> json array helper.
json strvec_json(const std::vector<std::string>& v) {
    json a = json::array();
    for (const std::string& s : v) a.push_back(s);
    return a;
}

// External-ref ownership map (eid -> {ref, stale}) so the host can style
// converted entities distinctly (and dash/warn the stale ones). Absent key = a normal
// user-drawn entity. Shared by sketch_result (enter/solve) and doc_sketch_drag.
json sketch_external_map(const json& feat) {
    json ext = json::object();
    const json& params = sketch_params(feat);
    if (params.contains("external_refs") && params["external_refs"].is_array())
        for (const json& xr : params["external_refs"]) {
            if (!xr.is_object()) continue;
            const bool stale = xr.value("stale", false);
            const std::string xid = xr.value("id", std::string());
            if (xr.contains("entity_ids") && xr["entity_ids"].is_array())
                for (const json& eid : xr["entity_ids"])
                    if (eid.is_string())
                        ext[eid.get<std::string>()] = json{{"ref", xid}, {"stale", stale},
                            {"source", xr.value("source", json::object())}};
        }
    return ext;
}

// Build the sketch_enter/sketch_solve result dict from a packed SolveActive +
// plane_frame + overall status (session.py sketch_enter/sketch_solve shape).
json sketch_result(const json& feat, const SolveActive& packed,
                   const std::vector<double>& frame, const std::string& status) {
    json r;
    r["entities"] = packed.entities;
    r["statuses"] = packed.statuses;
    r["dof"] = packed.dof;
    r["plane_frame"] = frame;
    r["status"] = status;
    r["conflicting"] = strvec_json(packed.conflicting);
    r["redundant"] = strvec_json(packed.redundant);
    r["skipped_constraints"] = packed.skipped_constraints;
    r["solve_rejected"] = packed.rejected;
    r["constraints"] = sketch_constraints(feat, packed.entity_map);
    r["external"] = sketch_external_map(feat);
    return r;
}
}  // namespace

}  // namespace session_detail

// ============================================================ C18 sketch RPCs
// Port of engine/doc/session.py sketch_enter/solve/drag/drag_commit/exit/overview/
// regions/probe/project_ref. doc_id-keyed; operate on the per-session active_sketch.

static void require_sketch_session(const Session& s, const std::string& sketch_fid,
                                   std::uint64_t session_id) {
    if (session_id && (!s.active_sketch || s.active_sketch->sketch_fid != sketch_fid ||
                       s.active_sketch->session_id != session_id))
        throw OpError("sketch_session_changed", "the active sketch session has changed",
                      {{"sketch", sketch_fid}});
}

static void require_sketch_revision(const Session& s, long expect_revision,
                                    std::uint64_t session_id) {
    if ((expect_revision >= 0 && expect_revision != s.revision) ||
        (session_id && s.active_sketch && s.active_sketch->state_revision != s.revision))
        throw OpError("stale_revision",
                      "sketch state or expect_revision does not match the current revision",
                      {{"current_revision", s.revision}});
}

json doc_sketch_enter(const std::string& doc_id, const std::string& sketch_fid) {
    DocLock lk;
    Session& s = require_session(doc_id);
    s.sketch_prefix.reset();  // a view left by an abandoned session must not outlive it
    json& feat = find_sketch_feature(s, sketch_fid);
    chudware::geom::SketchPlane plane = resolve_sketch_plane(s, feat);
    std::vector<double> frame = plane_frame(plane);

    SolveActive packed = solve_active(s, feat, std::nullopt);
    SketchState st;
    st.sketch_fid = sketch_fid;
    st.session_id = g_sketch_session_seq.fetch_add(1);
    st.state_revision = s.revision;
    st.solve_state = packed.state;
    st.last_entities = packed.entity_map;
    st.last_statuses = packed.statuses;
    st.last_overall_status = overall_status(packed.statuses, packed.dof, packed.conflicting,
                                            packed.redundant, packed.constraints_by_id);
    st.plane_frame = frame;
    s.active_sketch = std::move(st);

    json result = sketch_result(feat, packed, frame, s.active_sketch->last_overall_status);
    result["session_id"] = s.active_sketch->session_id;
    result["revision"] = s.revision;
    return result;
}

json doc_sketch_solve(const std::string& doc_id, const std::string& sketch_fid,
                      std::uint64_t session_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    require_sketch_session(s, sketch_fid, session_id);
    json& feat = find_sketch_feature(s, sketch_fid);
    std::optional<chudware::sketch::SolveState> warm;
    if (s.active_sketch && s.active_sketch->sketch_fid == sketch_fid &&
        s.active_sketch->state_revision == s.revision)
        warm = s.active_sketch->solve_state;
    SolveActive packed = solve_active(s, feat, warm);
    if (!s.active_sketch || s.active_sketch->sketch_fid != sketch_fid) {
        chudware::geom::SketchPlane plane = resolve_sketch_plane(s, feat);
        SketchState st;
        st.sketch_fid = sketch_fid;
        st.session_id = g_sketch_session_seq.fetch_add(1);
        st.plane_frame = plane_frame(plane);
        s.active_sketch = std::move(st);
    }
    s.active_sketch->solve_state = packed.state;
    s.active_sketch->state_revision = s.revision;
    s.active_sketch->last_entities = packed.entity_map;
    s.active_sketch->last_statuses = packed.statuses;
    s.active_sketch->last_overall_status =
        overall_status(packed.statuses, packed.dof, packed.conflicting, packed.redundant,
                       packed.constraints_by_id);
    json result = sketch_result(feat, packed, s.active_sketch->plane_frame,
                                s.active_sketch->last_overall_status);
    result["session_id"] = s.active_sketch->session_id;
    result["revision"] = s.revision;
    return result;
}

json doc_sketch_overview(const std::string& doc_id, const std::string& sketch_fid) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json& feat = find_sketch_feature(s, sketch_fid);
    chudware::geom::SketchPlane plane = resolve_sketch_plane(s, feat);
    SolveActive packed = solve_active(s, feat, std::nullopt);  // never touches active_sketch
    json r;
    r["entities"] = std::move(packed.entities);
    r["statuses"] = packed.statuses;
    r["dof"] = packed.dof;
    r["plane_frame"] = plane_frame(plane);
    r["status"] = overall_status(packed.statuses, packed.dof, packed.conflicting,
                                 packed.redundant, packed.constraints_by_id);
    r["skipped_constraints"] = packed.skipped_constraints;
    // Per-constraint rows carry the solver's measured value (null for relations). When the
    // solve was rejected the entities above are the AUTHORED seeds, not a solved shape, and
    // `measured` is taken from those seeds.
    r["constraints"] = sketch_constraints(feat, packed.entity_map);
    r["solve_rejected"] = packed.rejected;
    r["conflicting"] = strvec_json(packed.conflicting);
    r["redundant"] = strvec_json(packed.redundant);
    return r;
}

json doc_sketch_drag(const std::string& doc_id, const std::string& sketch_fid,
                     const std::string& handle, const json& xy, const json& targets,
                     std::uint64_t session_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    require_sketch_session(s, sketch_fid, session_id);
    json& feat = find_sketch_feature(s, sketch_fid);
    // Re-solve from the current document when another edit invalidated the warm state.
    if (!s.active_sketch || s.active_sketch->sketch_fid != sketch_fid ||
        !s.active_sketch->solve_state || s.active_sketch->state_revision != s.revision) {
        chudware::geom::SketchPlane plane = resolve_sketch_plane(s, feat);
        std::vector<double> frame = plane_frame(plane);
        SolveActive packed = solve_active(s, feat, std::nullopt);
        SketchState st;
        st.sketch_fid = sketch_fid;
        st.session_id = s.active_sketch && s.active_sketch->sketch_fid == sketch_fid
                            ? s.active_sketch->session_id : g_sketch_session_seq.fetch_add(1);
        st.state_revision = s.revision;
        st.solve_state = packed.state;
        st.last_entities = packed.entity_map;
        st.last_statuses = packed.statuses;
        st.last_overall_status = overall_status(packed.statuses, packed.dof, packed.conflicting,
                                                packed.redundant, packed.constraints_by_id);
        st.plane_frame = frame;
        s.active_sketch = std::move(st);
    }
    if (!s.active_sketch->solve_state)
        throw OpError("invalid_op", "sketch could not be solved for drag",
                      {{"reason", "no solve state"}});

    // Drag-path solve cache: reuse ONE built System across the mouse-move frames of a
    // drag. Keyed by the session revision — every committed op batch (and undo/redo)
    // bumps it monotonically, so a stale revision forces a rebuild against the fresh
    // doc. Only the ctx-BUILD frame needs the sketch json + env (the cached System
    // already embeds both); later frames skip that re-extraction entirely.
    SketchState& st = *s.active_sketch;
    if (st.drag_ctx && st.drag_ctx_revision != s.revision) st.drag_ctx.reset();
    const json& params = sketch_params(feat);
    json env, sk;
    if (!st.drag_ctx) {
        env = env_from_doc(s.doc);
        sk["entities"] = params.contains("entities") ? params["entities"] : json::array();
        sk["constraints"] =
            params.contains("constraints") ? params["constraints"] : json::array();
    }

    std::pair<double, double> target_xy{0.0, 0.0};
    if (xy.is_array() && xy.size() == 2)
        target_xy = {xy[0].get<double>(), xy[1].get<double>()};
    json res = chudware::sketch::drag(*st.solve_state, handle, target_xy, sk, env,
                                   targets.is_null() ? json() : targets, &st.drag_ctx);
    st.drag_ctx_revision = s.revision;

    // Build the entity-coord array from the drag result REGARDLESS of ok/fail. drag() always
    // returns `entities` (live coords on success, frozen coords on a rejected/empty drag), so
    // including them on EVERY return keeps the host overlay alive — a failed drag must never
    // wipe the on-screen sketch (the "sketch disappears while dragging" bug).
    json res_entities = res.contains("entities") ? std::move(res["entities"]) : json::object();
    json entities = sketch_entity_array(res_entities, params);

    if (res.is_object() && res.contains("ok") && !res["ok"].get<bool>()) {
        // Failed/empty drag: keep the frozen entities so the host overlay is preserved.
        json err;
        err["ok"] = false;
        err["error"] = res.contains("error") && !res["error"].is_null()
                           ? res["error"] : json("drag target did not resolve");
        err["rejected_handles"] = res.contains("rejected_handles") ? res["rejected_handles"]
                                                                    : json::array();
        err["entities"] = std::move(entities);
        err["statuses"] = res.contains("statuses") ? res["statuses"] : json::object();
        err["solve_rejected"] = false;
        err["constraints"] = sketch_constraints(feat, res_entities);
        err["revision"] = s.revision;
        err["session_id"] = st.session_id;
        return err;
    }

    // Remember dragged coords so commit can persist them (transient; no warm churn).
    st.last_entities = std::move(res_entities);
    // Statuses are DIAGNOSTICS: the cached drag fast path no longer recomputes them
    // per frame (topology cannot change mid-drag), so keep serving the drag-start
    // snapshot already in st.last_statuses (set by enter/solve/previous commit).
    // Full diagnostics run once in doc_sketch_drag_commit's post-apply re-solve.

    json out;
    out["entities"] = std::move(entities);
    out["statuses"] = st.last_statuses;
    out["solve_rejected"] = false;
    out["constraints"] = sketch_constraints(feat, st.last_entities);
    out["revision"] = s.revision;
    out["session_id"] = st.session_id;
    out["external"] = sketch_external_map(feat);  // keep converted-entity styling alive mid-drag
    return out;
}

json doc_sketch_drag_commit(const std::string& doc_id, const std::string& sketch_fid,
                            long expect_revision, std::uint64_t session_id) {
    DocLock lk;
    Session& s = require_session(doc_id);
    require_sketch_session(s, sketch_fid, session_id);
    require_sketch_revision(s, expect_revision, session_id);
    json& feat = find_sketch_feature(s, sketch_fid);

    json coords;
    if (s.active_sketch && s.active_sketch->sketch_fid == sketch_fid &&
        s.active_sketch->last_entities.is_object() && !s.active_sketch->last_entities.empty())
        coords = s.active_sketch->last_entities;
    else {
        // Nothing dragged — re-solve and persist solved positions (idempotent commit).
        std::optional<chudware::sketch::SolveState> warm =
            s.active_sketch ? s.active_sketch->solve_state : std::nullopt;
        SolveActive packed = solve_active(s, feat, warm);
        coords = packed.entity_map;
    }

    // Build one sketch_edit_entity op per entity (patch minus "type").
    json ops = json::array();
    for (auto it = coords.begin(); it != coords.end(); ++it) {
        // Equation curves have no movable coordinates. Their display samples
        // are derived and are never fields of a sketch_edit_entity patch.
        if (it.value().value("type", std::string()) == "eq_curve") continue;
        json patch = json::object();
        for (auto kit = it.value().begin(); kit != it.value().end(); ++kit)
            if (kit.key() != "type") patch[kit.key()] = kit.value();
        ops.push_back({{"op", "sketch_edit_entity"}, {"sketch", sketch_fid},
                       {"id", it.key()}, {"params", patch}});
    }

    // A drag inside an interactive sketch session rebuilds only up to its sketch, like any other
    // edit of it; the GUI never reads the `exact` statistics.
    json resp = apply_ops_locked(s, -1, ops, /*coalesce=*/false, /*with_tess=*/true,
                                 /*reject_unknown=*/false, session_id, /*with_exact=*/false);

    // The drag is over: release the cached drag solve context now (the revision bump
    // above already invalidates it — this just frees the built System promptly). The
    // re-solve below is where the FULL diagnostics (analyze + per-entity statuses)
    // run once for the whole drag, so post-release state matches a per-frame solve.
    if (s.active_sketch) s.active_sketch->drag_ctx.reset();

    // Re-solve so warm state matches the freshly persisted doc + refresh constraints.
    if (s.active_sketch && s.active_sketch->sketch_fid == sketch_fid) {
        try {
            json& feat2 = find_sketch_feature(s, sketch_fid);
            std::optional<chudware::sketch::SolveState> warm = s.active_sketch->solve_state;
            SolveActive packed = solve_active(s, feat2, warm);
            s.active_sketch->solve_state = packed.state;
            s.active_sketch->state_revision = s.revision;
            s.active_sketch->last_entities = packed.entity_map;
            s.active_sketch->last_statuses = packed.statuses;
            s.active_sketch->last_overall_status =
                overall_status(packed.statuses, packed.dof, packed.conflicting,
                               packed.redundant, packed.constraints_by_id);
            // Refresh the doc_status.active_sketch now the status is up to date.
            if (resp.contains("rebuild") && resp["rebuild"].is_object())
                resp["rebuild"]["doc_status"]["active_sketch"] =
                    s.active_sketch->last_overall_status;
            resp["constraints"] = sketch_constraints(feat2, packed.entity_map);
        } catch (...) { /* fall through to the fallback below */ }
    }
    if (!resp.contains("constraints")) {
        json& feat2 = find_sketch_feature(s, sketch_fid);
        json ec = s.active_sketch ? s.active_sketch->last_entities : json::object();
        resp["constraints"] = sketch_constraints(feat2, ec);
    }
    return resp;
}

// Rebuild the history an interactive sketch session left unbuilt (compile_through) and reply.
// The rolled-back view was published under this revision, so the complete build takes a new
// one (the document is unchanged, so no undo step). A feature the edits broke leaves the bar
// before it, as an edit that breaks later features does (apply_ops_locked).
json roll_forward_after_sketch(Session& s) {
    const bool deferred = static_cast<bool>(s.sketch_prefix);
    if (deferred) {
        // Sketches after the edited one resolved their references against the history the
        // session left unbuilt; refresh them against the complete model before compiling it.
        try {
            refresh_sketch_external_refs(s.doc, inc_rebuild_enabled() ? s.compile_cache.get() : nullptr,
                                         s.display_quality, &s.external_projection_cache);
        } catch (...) { /* keep last-good projections */ }
    }
    CompileResult r = compile_session(s);
    json auto_rollback;
    if (!r.ok && deferred) {
        const json& features = s.doc["features"];
        std::size_t first_failure = features.size();
        for (std::size_t i = 0; i < r.statuses.size() && i < features.size(); ++i)
            if (!r.statuses[i].ok) { first_failure = i; break; }
        if (first_failure < features.size()) {
            json broken = json::array();
            for (std::size_t i = first_failure; i < r.statuses.size() && i < features.size(); ++i)
                if (!r.statuses[i].ok)
                    broken.push_back({{"id", r.statuses[i].id},
                                      {"name", features[i].value("name", std::string())},
                                      {"type", r.statuses[i].type}, {"error", r.statuses[i].error}});
            const std::string after =
                first_failure == 0 ? "start" : features[first_failure - 1].value("id", std::string());
            const json before = s.doc;
            s.doc["rollback_after"] = after;
            CompileResult failed = std::move(r);
            r = compile_session(s);
            if (r.ok) {
                push_undo_document(s, before);
                s.revision += 1;
                auto_rollback = rollback_suffix(s.doc);
                auto_rollback["broken"] = std::move(broken);
            } else {
                s.doc = before;
                r = std::move(failed);
            }
        }
    }
    json response = warm_and_respond(s, std::move(r), json::object(), /*with_tess=*/true,
                                     /*restoring_cache=*/false, /*with_exact=*/false);
    if (!auto_rollback.is_null()) report_auto_rollback(response, std::move(auto_rollback));
    return response;
}

json doc_sketch_exit(const std::string& doc_id, const std::string& sketch_fid,
                     long expect_revision, std::uint64_t session_id, bool discard_active) {
    DocLock lk;
    Session& s = require_session(doc_id);
    if (discard_active) {
        const bool matches = session_id && s.active_sketch &&
                             s.active_sketch->sketch_fid == sketch_fid &&
                             s.active_sketch->session_id == session_id;
        if (matches) {
            s.active_sketch.reset();
            s.sketch_prefix.reset();
        }
        return json{{"ok", true}, {"discarded", matches}};
    }
    require_sketch_session(s, sketch_fid, session_id);
    require_sketch_revision(s, expect_revision, session_id);
    json& feat = find_sketch_feature(s, sketch_fid);

    if (s.active_sketch && s.active_sketch->sketch_fid == sketch_fid &&
        s.active_sketch->last_entities.is_object() && !s.active_sketch->last_entities.empty()) {
        const json& coords = s.active_sketch->last_entities;
        // Persist last-solved coords IN PLACE; bump revision only if anything changed.
        push_undo(s);
        bool changed = false;
        // Write back into the feature's entities array (canonical params or flat).
        json* entities_ptr = nullptr;
        if (feat.contains("params") && feat["params"].is_object() &&
            feat["params"].contains("entities") && feat["params"]["entities"].is_array())
            entities_ptr = &feat["params"]["entities"];
        else if (feat.contains("entities") && feat["entities"].is_array())
            entities_ptr = &feat["entities"];
        if (entities_ptr)
            for (json& ent : *entities_ptr) {
                if (!ent.is_object() || !ent.contains("id")) continue;
                std::string eid = ent["id"].get<std::string>();
                if (!coords.contains(eid)) continue;
                const json& c = coords[eid];
                // Finishing an unmodified equation must not store its samples
                // or create a spurious revision and undo step.
                if (c.value("type", std::string()) == "eq_curve") continue;
                for (auto kit = c.begin(); kit != c.end(); ++kit) {
                    if (kit.key() == "type") continue;
                    if (!ent.contains(kit.key()) || ent[kit.key()] != kit.value()) {
                        ent[kit.key()] = kit.value();
                        changed = true;
                    }
                }
            }
        if (changed) {
            s.revision += 1;
            s.dirty = true;
        } else {
            s.undo_stack.pop_back();  // nothing changed — no phantom undo step
        }
    }
    if (s.active_sketch && s.active_sketch->sketch_fid == sketch_fid)
        s.active_sketch.reset();
    return roll_forward_after_sketch(s);
}

namespace {

// (area_or_len, centroid[u,v]) from a face's surface properties, centroid projected
// into the plane's local frame (sketch.py _region_descriptor).
void reg_face_descriptor(const TopoDS_Face& face, const chudware::geom::SketchPlane& pl,
                         double& area, double& cu, double& cv) {
    area = 0.0; cu = 0.0; cv = 0.0;
    try {
        GProp_GProps props;
        BRepGProp::SurfaceProperties(face, props);
        area = props.Mass();
        gp_Pnt cm = props.CentreOfMass();
        Eigen::Vector3d diff(cm.X() - pl.origin.x(), cm.Y() - pl.origin.y(),
                             cm.Z() - pl.origin.z());
        cu = diff.dot(pl.uAxis);
        cv = diff.dot(pl.vAxis);
    } catch (...) {}
}

// Hole-aware 2D triangulation of a region face in sketch-local (u,v) coords
// (sketch.py region_triangles_2d).
json reg_region_triangles_2d(const TopoDS_Face& face, const chudware::geom::SketchPlane& pl) {
    json out = json::array();
    try {
        mesh_new_faces_for_analysis(face, 0.25);
        TopLoc_Location loc;
        Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
        if (tri.IsNull()) return out;
        gp_Trsf trsf = loc.Transformation();
        bool ident = loc.IsIdentity();
        auto uv = [&](int i) -> std::array<double, 2> {
            gp_Pnt nd = tri->Node(i);
            if (!ident) nd.Transform(trsf);
            Eigen::Vector3d d(nd.X() - pl.origin.x(), nd.Y() - pl.origin.y(),
                              nd.Z() - pl.origin.z());
            return {d.dot(pl.uAxis), d.dot(pl.vAxis)};
        };
        std::vector<std::array<double, 2>> nodes;
        nodes.reserve(tri->NbNodes());
        for (int i = 1; i <= tri->NbNodes(); ++i) nodes.push_back(uv(i));
        for (int ti = 1; ti <= tri->NbTriangles(); ++ti) {
            int a, b, c;
            tri->Triangle(ti).Get(a, b, c);
            out.push_back(json::array({json::array({nodes[a - 1][0], nodes[a - 1][1]}),
                                       json::array({nodes[b - 1][0], nodes[b - 1][1]}),
                                       json::array({nodes[c - 1][0], nodes[c - 1][1]})}));
        }
    } catch (...) {}
    return out;
}

json poly_to_json(const std::vector<Eigen::Vector2d>& p) {
    json a = json::array();
    for (const auto& q : p) a.push_back(json::array({q.x(), q.y()}));
    return a;
}

}  // namespace

// Region enumeration on an ALREADY-LOCKED session (no DocLock). The public RPC is a
// thin locking wrapper; internal callers (auto-constrain closure delta) that
// already hold the DocLock call this directly to avoid re-entering the non-recursive
// g_mtx (which would deadlock).
json sketch_regions_locked(Session& s, const std::string& sketch_fid) {
    json& feat = find_sketch_feature(s, sketch_fid);
    chudware::geom::SketchPlane plane = resolve_sketch_plane(s, feat);

    // Solve the sketch to get current entity coords (regions are computed on the
    // SOLVED geometry, same as session.py sketch_regions builds edges off entities).
    SolveActive packed = solve_active(s, feat, std::nullopt);
    const json& solved = packed.entity_map;  // id -> coord dict

    // Use the same loops, holes and faces that resolve_profile_faces extrudes.
    // Sampling a second set of edges here used to hide slots and change splines.
    std::vector<chudware::geom::SketchRegionContours> contours;
    const auto faces = chudware::geom::all_region_faces_from_solved_sketch(solved, plane, &contours);
    json regions = json::array();
    for (size_t i = 0; i < faces.size(); ++i) {
        const auto& outline = contours[i];
        double area, cu, cv;
        reg_face_descriptor(faces[i], plane, area, cu, cv);
        json holes = json::array();
        for (const auto& hole : outline.holes) holes.push_back(poly_to_json(hole));
        json desc;
        desc["centroid"] = json::array({cu, cv});
        desc["area"] = area;
        desc["depth"] = outline.depth;
        desc["is_material"] = (outline.depth % 2 == 0);
        desc["outer"] = poly_to_json(outline.outer);
        desc["holes"] = std::move(holes);
        desc["tris"] = reg_region_triangles_2d(faces[i], plane);
        regions.push_back(std::move(desc));
    }

    // Match the profile selector's area tie-break for concentric loops.
    std::sort(regions.begin(), regions.end(), [](const json& a, const json& b) {
        if (a["centroid"] != b["centroid"]) return a["centroid"] < b["centroid"];
        return a["area"] < b["area"];
    });
    for (size_t i = 0; i < regions.size(); ++i) regions[i]["index"] = (int)i;

    // bbox_diag: span of all outer coords * sqrt(2), floored (session.py sketch_regions).
    std::vector<double> coords;
    for (const json& r : regions)
        for (const json& pt : r["outer"]) { coords.push_back(pt[0]); coords.push_back(pt[1]); }
    double span = 100.0;
    if (!coords.empty()) {
        double mn = coords[0], mx = coords[0];
        for (double c : coords) { mn = std::min(mn, c); mx = std::max(mx, c); }
        span = mx - mn;
    }
    double diag = std::max(span * std::sqrt(2.0), 1e-3);

    json out;
    out["plane_frame"] = plane_frame(plane);
    out["bbox_diag"] = diag;
    out["regions"] = std::move(regions);
    return out;
}

json doc_sketch_regions(const std::string& doc_id, const std::string& sketch_fid) {
    DocLock lk;
    Session& s = require_session(doc_id);
    return sketch_regions_locked(s, sketch_fid);
}

json doc_sketch_probe(const std::string& doc_id, const std::string& sketch_fid,
                      const json& action) {
    DocLock lk;
    Session& s = require_session(doc_id);
    // The probe works on a COPY of the sketch feature found by id: it needs no active sketch
    // session and never touches the user's (active_sketch is neither read nor written).
    json* featp = nullptr;
    try {
        featp = &find_sketch_feature(s, sketch_fid);
    } catch (const OpError&) {
        return json{{"ok", false}, {"error", "no sketch feature '" + sketch_fid + "'"}};
    }
    json& feat = *featp;
    if (!action.is_object() || action.size() != 1)
        return json{{"ok", false}, {"error", "action must be exactly one of "
                    "add_constraint / set_dim / delete_constraint"}};

    json env = env_from_doc(s.doc);
    json base_params = sketch_params(feat);
    json base_sk;
    base_sk["entities"] = base_params.contains("entities") ? base_params["entities"] : json::array();
    base_sk["constraints"] =
        base_params.contains("constraints") ? base_params["constraints"] : json::array();

    // COLD baseline solve of the unmodified copy for dof_before.
    chudware::sketch::SketchSolution before = chudware::sketch::solve_sketch(base_sk, env, std::nullopt);
    int dof_before = before.dof;

    // Deep-copy and mutate the COPY only.
    json params = base_sk;
    if (!params.contains("entities") || !params["entities"].is_array())
        params["entities"] = json::array();
    if (!params.contains("constraints") || !params["constraints"].is_array())
        params["constraints"] = json::array();
    json& cons = params["constraints"];

    static const std::string kProbeCid = "__probe__";
    bool probe_is_dim = false;
    json deleted_constraints = json::array();
    const bool has_auto = std::any_of(cons.begin(), cons.end(),
        [](const json& c) { return c.value("auto", false); });

    if (action.contains("add_constraint")) {
        const json& con = action["add_constraint"];
        if (!con.is_object())
            return json{{"ok", false}, {"error", "add_constraint requires a constraint object"}};
        json c = con;
        c["id"] = kProbeCid;
        c.erase("auto");
        probe_is_dim = is_dim_type(c.value("type", std::string())) && !c.contains("angle_ref");
        cons.push_back(std::move(c));
    } else if (action.contains("set_dim")) {
        const json& sd = action["set_dim"];
        if (!sd.is_object() || !sd.contains("id") || !sd["id"].is_string())
            return json{{"ok", false}, {"error", "set_dim requires an 'id' (a constraint id string)"}};
        std::string cid = sd["id"].get<std::string>();
        json* target = nullptr;
        for (json& c : cons)
            if (c.is_object() && c.value("id", std::string()) == cid) { target = &c; break; }
        if (!target)
            return json{{"ok", false}, {"error", "set_dim: constraint '" + cid + "' not found"}};
        if (target->contains("angle_ref") &&
            ((sd.contains("value") && !sd["value"].is_null()) ||
             (sd.contains("expr") && !sd["expr"].is_null()) ||
             (sd.contains("driven") && !sd["driven"].is_null())))
            return json{{"ok", false}, {"error", "set_dim: linked rotation follows " +
                        (*target)["angle_ref"].get<std::string>() + "; edit the master dimension"}};
        if (sd.contains("driven") && sd["driven"] == true)
            for (const json& follower : cons)
                if (follower.value("angle_ref", std::string()) == cid)
                    return json{{"ok", false}, {"error", "set_dim: a rotation master with followers must stay driving"}};
        bool touched = false;
        if (sd.contains("expr") && !sd["expr"].is_null()) {
            double cur = (target->contains("value") && (*target)["value"].is_object() &&
                          (*target)["value"].contains("value"))
                             ? (*target)["value"]["value"].get<double>() : 0.0;
            (*target)["value"] = {{"value", cur}, {"expr", sd["expr"]}};
            target->erase("auto");
            touched = true;
        } else if (sd.contains("value") && !sd["value"].is_null()) {
            if (!sd["value"].is_number())
                return json{{"ok", false}, {"error", "set_dim.value must be a number (use 'expr' for an expression)"}};
            (*target)["value"] = {{"value", sd["value"].get<double>()}, {"expr", nullptr}};
            target->erase("auto");
            touched = true;
        }
        if (sd.contains("placement")) {
            if (sd["placement"].is_null()) {
                target->erase("placement");
            } else if (sd["placement"].is_array() && sd["placement"].size() == 2) {
                (*target)["placement"] = {sd["placement"][0].get<double>(),
                                          sd["placement"][1].get<double>()};
            } else {
                return json{{"ok", false}, {"error", "set_dim.placement must be [u, v] or null"}};
            }
            touched = true;
        }
        if (sd.contains("driven") && !sd["driven"].is_null()) {
            if (!sd["driven"].is_boolean())
                return json{{"ok", false}, {"error", "set_dim.driven must be a bool"}};
            (*target)["driven"] = sd["driven"].get<bool>();
            touched = true;
        }
        if (!touched)
            return json{{"ok", false},
                        {"error", "set_dim requires 'value', 'expr', 'placement', or 'driven'"}};
        if (target->contains("value")) {
            const json value = (*target)["value"];
            for (json& follower : cons)
                if (follower.value("angle_ref", std::string()) == cid)
                    follower["value"] = value;
        }
    } else if (action.contains("delete_constraint")) {
        const json& dc = action["delete_constraint"];
        if (!dc.is_object() || !dc.contains("id") || !dc["id"].is_string())
            return json{{"ok", false}, {"error", "delete_constraint requires an 'id' (a constraint id string)"}};
        std::string cid = dc["id"].get<std::string>();
        bool found = false;
        json kept = json::array();
        for (const json& c : cons) {
            if (c.is_object() && c.value("id", std::string()) == cid) {
                found = true;
                deleted_constraints.push_back(cid);
            } else if (c.is_object() && c.value("angle_ref", std::string()) == cid) {
                deleted_constraints.push_back(c.value("id", std::string()));
            } else kept.push_back(c);
        }
        if (!found)
            return json{{"ok", false}, {"error", "delete_constraint: '" + cid + "' not found"}};
        params["constraints"] = kept;
    } else {
        return json{{"ok", false}, {"error", "unknown action; expected add_constraint / "
                    "set_dim / delete_constraint"}};
    }

    json settle_notes = json::array();
    if (has_auto && !action.contains("delete_constraint")) {
        auto settled = chudware::sketch::settle_auto_constraints(params, env);
        std::size_t next = 0;
        for (auto& c : settled.sketch["constraints"])
            if (!c.contains("id")) c["id"] = "__probe_auto_" + std::to_string(next++);
        params = std::move(settled.sketch);
        for (const std::string& note : settled.notes) settle_notes.push_back(note);
    }
    chudware::sketch::SketchSolution after = chudware::sketch::solve_sketch(params, env, std::nullopt);
    int dof_after = after.dof;
    const std::vector<std::string>& conflicting = after.conflicting;
    const std::vector<std::string>& redundant = after.redundant;

    json cons_by_id = json::object();
    for (const json& c : params["constraints"])
        if (c.is_object() && c.contains("id"))
            cons_by_id[c["id"].get<std::string>()] = c;

    auto in = [](const std::vector<std::string>& v, const std::string& x) {
        for (const std::string& s : v) if (s == x) return true;
        return false;
    };
    bool would = in(conflicting, kProbeCid) ||
                 (probe_is_dim && in(redundant, kProbeCid)) ||
                 (probe_is_dim && !has_auto && dof_after >= dof_before) ||
                 redundant_overdefines(redundant, cons_by_id) ||
                 !after.converged || !conflicting.empty();

    json statuses = json::object();
    for (const auto& kv : after.statuses) statuses[kv.first] = kv.second;

    // A proposed constraint the solver cannot even register (bad ref, unknown entity, an
    // expression that does not evaluate) is reported as such, not as "no conflict".
    if (action.contains("add_constraint"))
        for (const auto& skipped : after.skipped)
            if (skipped.first == kProbeCid)
                return json{{"ok", false},
                            {"error", "the proposed constraint would be skipped by the solver: " +
                                      skipped.second}};

    // For every conflicting/redundant constraint: the constraints it duplicates or contradicts.
    json conflicts_with = json::object();
    for (const std::vector<std::string>* ids : {&conflicting, &redundant})
        for (const std::string& id : *ids) {
            json partners = json::array();
            for (const auto& entry : after.dependency_partners)
                if (entry.first == id)
                    for (const std::string& partner : entry.second) partners.push_back(partner);
            conflicts_with[id] = std::move(partners);
        }
    json skipped_rows = json::array();
    for (const auto& skipped : after.skipped)
        skipped_rows.push_back({{"id", skipped.first}, {"reason", skipped.second}});

    json out;
    out["ok"] = true;
    out["status"] = overall_status(statuses, dof_after, conflicting, redundant, cons_by_id);
    out["dof_before"] = dof_before;
    out["dof_after"] = dof_after;
    out["dof_delta"] = dof_after - dof_before;
    out["converged"] = after.converged;
    out["conflicting"] = strvec_json(conflicting);
    out["redundant"] = strvec_json(redundant);
    out["skipped"] = std::move(skipped_rows);
    out["conflicts_with"] = std::move(conflicts_with);
    out["would_over_define"] = would;
    out["probe_id"] = kProbeCid;
    if (!deleted_constraints.empty()) out["deleted_constraints"] = std::move(deleted_constraints);
    if (!settle_notes.empty()) out["notes"] = std::move(settle_notes);
    return out;
}

// ------------------------------------------------------- sketch completion
namespace session_detail {

namespace {
// Is `sketch.auto_coincident` enabled for this doc? Stored in doc["meta"] (the
// doc_meta_set/get key-value store); DEFAULT ON — absent or
// non-bool reads as true. Only an explicit `false` disables the on-edit auto pass.
bool sketch_auto_coincident_enabled(const json& doc) {
    if (doc.contains("meta") && doc["meta"].is_object() &&
        doc["meta"].contains("sketch.auto_coincident")) {
        const json& v = doc["meta"]["sketch.auto_coincident"];
        if (v.is_boolean()) return v.get<bool>();
    }
    return true;
}

// Entity id of a handle ("L4.p2" -> "L4"; bare "P3" -> "P3").
std::string handle_eid(const std::string& h) { return h.substr(0, h.find('.')); }

// Existing point links, normalized to the handles used by entity_endpoints, grouped
// transitively: two handles already joined through a chain (both arc centers coincident
// to the origin, say) are linked. Pairwise-only checking re-added a redundant
// center-to-center coincident on every edit of a concentric profile, and deleting it
// only brought it back under a new id (live 2026-12-17, prop guard BridgeProfile).
// Concentricity of bare round entities links their centers, not their arc ends.
struct CoincidentGroups {
    std::unordered_map<std::string, std::string> parent;
    std::string find(const std::string& h) {
        auto it = parent.find(h);
        if (it == parent.end()) return h;
        std::string root = h;
        while (true) {
            auto next = parent.find(root);
            if (next == parent.end() || next->second == root) break;
            root = next->second;
        }
        for (std::string at = h; at != root;) {  // path compression
            std::string next = parent[at];
            parent[at] = root;
            at = next;
        }
        return root;
    }
    void join(const std::string& a, const std::string& b) {
        const std::string ra = find(a), rb = find(b);
        if (ra != rb) parent[ra] = rb;
    }
    bool linked(const std::string& a, const std::string& b) { return find(a) == find(b); }
};

CoincidentGroups coincident_groups(const json& constraints, const json& solved_coords) {
    CoincidentGroups groups;
    if (!constraints.is_array()) return groups;
    auto handle = [&](const std::string& ref) {
        if (ref.find('.') != std::string::npos || !solved_coords.contains(ref)) return ref;
        const std::string type = solved_coords[ref].value("type", std::string());
        if (type == "circle" || type == "arc" || type == "ellipse" ||
            type == "ellipse_arc" || type == "arc_slot") return ref + ".center";
        return ref;
    };
    for (const json& c : constraints) {
        if (!c.is_object()) continue;
        const auto type = c.value("type", std::string());
        if (type != "coincident" && type != "concentric") continue;
        if (!c.contains("refs") || !c["refs"].is_array()) continue;
        std::vector<std::string> hs;
        for (const json& r : c["refs"])
            if (r.is_string()) hs.push_back(handle(r.get<std::string>()));
        for (size_t a = 1; a < hs.size(); ++a) groups.join(hs[0], hs[a]);
    }
    return groups;
}

// Proximity scan: pairs of coincidence-eligible endpoints within tol_mm that are NOT
// already coincident-constrained. Read-only over the SOLVED coords. Each endpoint joins
// at most one NEW proposal (a greedy union so a shared corner emits one edge, not a
// clique). Endpoints on the SAME entity are never paired (self-coincidence is noise).
//
// When `touched_eids` is non-empty, only pairs where at least ONE endpoint
// belongs to a touched entity are considered — O(E·T) instead of O(E²) on edit of a
// single entity in a large sketch. Empty set = full scan (explicit auto-constrain RPC).
// Returns [{a:{handle}, b:{handle}, gap_mm}], nearest-first.
json coincident_proposals(const json& solved_coords, const json& constraints,
                          double tol_mm,
                          const std::unordered_set<std::string>& touched_eids = {}) {
    std::vector<chudware::sketch::Endpoint> eps =
        chudware::sketch::entity_endpoints(solved_coords);
    CoincidentGroups linked = coincident_groups(constraints, solved_coords);
    const bool scope = !touched_eids.empty();
    struct Cand { int i, j; double gap; };
    std::vector<Cand> cands;
    for (size_t i = 0; i < eps.size(); ++i)
        for (size_t j = i + 1; j < eps.size(); ++j) {
            const std::string ei = handle_eid(eps[i].handle);
            const std::string ej = handle_eid(eps[j].handle);
            if (ei == ej) continue;
            if (scope && !touched_eids.count(ei) && !touched_eids.count(ej)) continue;
            double dx = eps[i].x - eps[j].x, dy = eps[i].y - eps[j].y;
            double gap = std::sqrt(dx * dx + dy * dy);
            if (gap > tol_mm) continue;
            const std::string& ha = eps[i].handle;
            const std::string& hb = eps[j].handle;
            if (linked.linked(ha, hb)) continue;
            cands.push_back({(int)i, (int)j, gap});
        }
    std::sort(cands.begin(), cands.end(),
              [](const Cand& a, const Cand& b) { return a.gap < b.gap; });
    std::vector<bool> used(eps.size(), false);
    json out = json::array();
    for (const Cand& c : cands) {
        if (used[c.i] || used[c.j]) continue;  // greedy: one new pin per endpoint
        used[c.i] = used[c.j] = true;
        out.push_back({{"a", {{"handle", eps[c.i].handle}}},
                       {"b", {{"handle", eps[c.j].handle}}},
                       {"gap_mm", c.gap}});
    }
    return out;
}
}  // namespace

// Entity ids a sketch-mutating op batch touched (for scoped auto-coincide). Covers
// sketch_add_entity / sketch_edit_entity / sketch_delete_entity entity refs, plus every
// entity in a newly-created sketch feature (add_feature of type sketch).
std::unordered_set<std::string> touched_entity_ids(const json& ops, const json& id_map) {
    std::unordered_set<std::string> out;
    if (!ops.is_array()) return out;
    auto add_eid = [&](json e) {
        resolve_placeholders_deep(e, id_map);
        if (e.is_string()) out.insert(e.get<std::string>());
    };
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const json& op = ops[i];
        if (!op.is_object()) continue;
        const std::string k = op.value("op", std::string());
        if (k == "add_feature" && op.contains("feature") && op["feature"].is_object() &&
            op["feature"].value("type", std::string()) == "sketch") {
            // New sketch: every entity is "touched".
            const json* ents = nullptr;
            if (op["feature"].contains("params") && op["feature"]["params"].is_object() &&
                op["feature"]["params"].contains("entities"))
                ents = &op["feature"]["params"]["entities"];
            else if (op["feature"].contains("entities"))
                ents = &op["feature"]["entities"];
            if (ents && ents->is_array())
                for (const json& e : *ents)
                    if (e.is_object() && e.contains("id") && e["id"].is_string())
                        out.insert(e["id"].get<std::string>());
            continue;
        }
        if (k == "sketch_add_entity") {
            if (op.contains("entity") && op["entity"].is_object() &&
                op["entity"].contains("id") && op["entity"]["id"].is_string())
                out.insert(op["entity"]["id"].get<std::string>());
            // Placeholder $N may also map the minted id.
            const std::string ph = "$" + std::to_string(i);
            if (id_map.contains(ph) && id_map[ph].is_string())
                out.insert(id_map[ph].get<std::string>());
            if (op.contains("id")) add_eid(op["id"]);
            continue;
        }
        if (k == "sketch_edit_entity") {
            // The id lives on op.id or, in the agent form, on entity.id.
            if (op.contains("entity") && op["entity"].is_object() && op["entity"].contains("id"))
                add_eid(op["entity"]["id"]);
            if (op.contains("params") && op["params"].is_object() && op["params"].contains("id"))
                add_eid(op["params"]["id"]);
            if (op.contains("id")) add_eid(op["id"]);
            continue;
        }
        if (k == "sketch_delete_entity") {
            if (op.contains("entity")) add_eid(op["entity"]);
            if (op.contains("id")) add_eid(op["id"]);
            continue;
        }
    }
    return out;
}

// Count closed material regions of a solved sketch WITHOUT the OCCT region machinery
// (health/auto-constrain report closure via loop chains, cheaper than doc_sketch_regions
// and available in the non-OCCT build). A "closed chain" = every open-curve endpoint
// (line/arc/slot/spline p1/p2/start/end) shares its position (within eps) with exactly
// one other endpoint; we report the count of endpoints still dangling (unmatched).
// Returns {closed_chains_ok, open_endpoints:[handles]} — the narration source.
static json closure_summary(const json& solved_coords) {
    std::vector<chudware::sketch::Endpoint> eps =
        chudware::sketch::entity_endpoints(solved_coords);
    // circle/point centers are not chain endpoints; keep only p1/p2/start/end handles.
    std::vector<chudware::sketch::Endpoint> chain;
    for (const auto& e : eps) {
        auto dot = e.handle.find('.');
        if (dot == std::string::npos) continue;  // bare point / circle center handled below
        std::string sub = e.handle.substr(dot + 1);
        if (sub == "p1" || sub == "p2" || sub == "start" || sub == "end")
            chain.push_back(e);
    }
    const double eps_mm = 1e-4;
    std::vector<bool> matched(chain.size(), false);
    for (size_t i = 0; i < chain.size(); ++i)
        for (size_t j = i + 1; j < chain.size(); ++j) {
            if (matched[i] && matched[j]) continue;
            double dx = chain[i].x - chain[j].x, dy = chain[i].y - chain[j].y;
            if (std::sqrt(dx * dx + dy * dy) <= eps_mm) { matched[i] = matched[j] = true; }
        }
    json open_eps = json::array();
    for (size_t i = 0; i < chain.size(); ++i)
        if (!matched[i]) open_eps.push_back(chain[i].handle);
    json out;
    out["open_endpoints"] = open_eps;
    out["closed_chains_ok"] = open_eps.empty();
    return out;
}

// The number of CONNECTED MATERIAL REGIONS of the feature's solved sketch — the
// number the agent-facing readback narrates as "CLOSED (N material regions)" and the
// number a profile `hint_index` can address (document_geometry.cpp::resolve_profile_faces).
// Caller MUST already hold the DocLock (no re-lock). Returns -1 if regions can't be
// computed (e.g. non-OCCT build); callers fall back to closure_summary.
//
// This used to count doc_sketch_regions' per-LOOP material regions, which is a
// DIFFERENT number: doc_sketch_regions deliberately emits one region per closed loop
// (the GUI region picker needs that granularity, e.g. a washer's void inner disc),
// while extrusion fuses overlapping/touching loops into one solid. Live run
// run-42508173312214 ("lexus_f_keychain"): three OVERLAPPING rectangles narrated as
// "3 material regions", the model asked for regions 1 and 2, and the extruder — which
// had already unioned all three into region 0 — rejected both. The readback was the
// wrong side of that disagreement, so it now counts what extrusion can actually
// address. doc_sketch_regions itself is untouched (GUI index parity).
static int material_region_count(Session& s, const std::string& sketch_fid) {
    try {
        json& feat = find_sketch_feature(s, sketch_fid);
        chudware::geom::SketchPlane plane = resolve_sketch_plane(s, feat);
        SolveActive packed = solve_active(s, feat, std::nullopt);
        return static_cast<int>(chudware::geom::connected_material_regions(
            packed.entity_map, plane).size());
    } catch (...) {
        return -1;
    }
}

// Solve `feat` cold and hand back the SketchSolution (for auto-constrain add/analyze).
static chudware::sketch::SketchSolution solve_feat_cold(Session& s, const json& feat) {
    json env = env_from_doc(s.doc);
    json params = sketch_params(feat);
    json sk;
    sk["entities"] = params.contains("entities") ? params["entities"] : json::array();
    sk["constraints"] = params.contains("constraints") ? params["constraints"] : json::array();
    return chudware::sketch::solve_sketch(sk, env, std::nullopt);
}

// Add each proposal as a `coincident` constraint into `entities_ref`/`constraints_ref`
// (a mutable params object) with per-proposal add->analyze->rollback-on-CONFLICT safety:
// a proposal that turns the system conflicting is dropped; a proposal that is merely
// REDUNDANT (the loop is already pinned) is KEPT — redundant coincidents are harmless
// and are exactly what closes a touching-corner profile. `gen` mints constraint ids.
// Returns {applied:[cids], skipped_conflicting:int}. Mutates params IN PLACE on success.
// `solve_budget_ms` (optional) caps each trial solve's wall clock — set ONLY by the
// apply_ops edit path (see kInteractiveSolveBudgetMs below); the explicit
// doc_sketch_auto_constrain RPC keeps the unbudgeted default.
static json apply_coincident_proposals(json& params, const json& proposals, const json& env,
                                IdGen& gen,
                                std::optional<double> solve_budget_ms = std::nullopt) {
    if (!params.contains("constraints") || !params["constraints"].is_array())
        params["constraints"] = json::array();
    json candidates = json::array();
    for (const json& p : proposals) {
        if (!p.is_object() || !p.contains("a") || !p.contains("b")) continue;
        std::string ha = p["a"].value("handle", std::string());
        std::string hb = p["b"].value("handle", std::string());
        if (ha.empty() || hb.empty()) continue;
        candidates.push_back(json{{"id", gen.next("c")}, {"type", "coincident"},
                                  {"refs", json::array({ha, hb})}});
    }
    // Preserve the exact/interactive choice and its solve budget for every trial.
    const auto solve_trial = [&](const json& constraints) {
        return chudware::sketch::solve_sketch(
            json{{"entities", params["entities"]}, {"constraints", constraints}},
            env, std::nullopt, solve_budget_ms, solve_budget_ms.has_value());
    };
    json applied = json::array();
    if (candidates.size() > 1) {
        // Imported/generated profiles commonly have many already-touching corners.
        // Validate their complete constraint set once, not one dense solve per corner.
        json constraints = params["constraints"];
        constraints.insert(constraints.end(), candidates.begin(), candidates.end());
        const auto sol = solve_trial(constraints);
        if (sol.converged && sol.conflicting.empty()) {
            params["constraints"] = std::move(constraints);
            for (const json& c : candidates) applied.push_back(c["id"]);
            return json{{"applied", applied}, {"skipped_conflicting", 0}};
        }
    }
    // A failed batch must not discard valid proposals. Retain the original ordered
    // trial/rollback behavior, using the same generated IDs.
    int skipped = 0;
    for (json& c : candidates) {
        const std::string cid = c["id"];
        json constraints = params["constraints"];
        constraints.push_back(c);
        const auto sol = solve_trial(constraints);
        bool conflicts = false;
        for (const std::string& t : sol.conflicting)
            if (t == cid) conflicts = true;
        if (conflicts || !sol.converged) { ++skipped; continue; }
        params["constraints"].push_back(std::move(c));
        applied.push_back(cid);
    }
    return json{{"applied", applied}, {"skipped_conflicting", skipped}};
}

// Run the auto-coincident pass on every sketch feature `working` touched, IN PLACE,
// before the enclosing apply_ops_locked compiles/persists the batch. Gated on the
// doc's sketch.auto_coincident meta flag (default ON). `sketch_fids` are the sketch
// feature ids sketch-mutating ops in this batch referenced. Silent + best-effort: any
// failure on a feature leaves it untouched (never blocks the user's edit). This is the
// "touching endpoints are already coincident before the model sees a not-closed error"
// path — it adds constraints, so touching-corner profiles close automatically.
// `touched_eids` scopes the O(E²) proximity scan to entities this batch
// created/edited; empty = full scan (e.g. brand-new multi-entity sketch).
void maybe_auto_constrain(json& working, const std::vector<std::string>& sketch_fids,
                          IdGen& gen,
                          const std::unordered_set<std::string>& touched_eids) {
    if (!sketch_auto_coincident_enabled(working)) return;
    if (!working.contains("features") || !working["features"].is_array()) return;
    const double tol_mm = 1e-4;
    // Wall-clock budget for the solves this pass runs: it executes INSIDE every
    // sketch-mutating apply_ops batch under the per-doc lock (the drag path has had
    // a 10 ms budget since day one — see sketch.cpp drag). A pathological sketch now
    // degrades to "no auto pins this edit" (best-effort, like every other failure here)
    // instead of stalling this doc's RPC traffic. Parity/oracle-facing solves
    // (check_sketch, doc_sketch_health, the compile pipeline) remain unbudgeted.
    const double kInteractiveSolveBudgetMs = 100.0;
    json env = env_from_doc(working);
    for (const std::string& fid : sketch_fids) {
        for (json& feat : working["features"]) {
            if (!feat.is_object() || feat.value("id", std::string()) != fid) continue;
            if (feat.value("type", std::string()) != "sketch") continue;
            if (!feat.contains("params") || !feat["params"].is_object()) continue;
            try {
                json params = feat["params"];
                json sk;
                sk["entities"] = params.value("entities", json::array());
                sk["constraints"] = params.value("constraints", json::array());
                chudware::sketch::SketchSolution sol =
                    chudware::sketch::solve_sketch(sk, env, std::nullopt,
                                                kInteractiveSolveBudgetMs,
                                                /*interactive=*/true);
                if (!sol.converged) break;  // don't auto-touch a broken sketch
                json proposals = coincident_proposals(sol.entities, sk["constraints"],
                                                      tol_mm, touched_eids);
                if (proposals.empty()) break;
                json res = apply_coincident_proposals(params, proposals, env, gen,
                                                      kInteractiveSolveBudgetMs);
                if (res["applied"].is_array() && !res["applied"].empty())
                    feat["params"] = params;  // write the pinned constraints back
            } catch (...) { /* best-effort: leave the feature untouched */ }
            break;
        }
    }
}

}  // namespace session_detail

json doc_sketch_auto_constrain(const std::string& doc_id, const std::string& sketch_fid,
                               const json& opts) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json& feat = find_sketch_feature(s, sketch_fid);
    json env = env_from_doc(s.doc);

    double tol_mm = 1e-4;
    bool apply = true;
    if (opts.is_object()) {
        if (opts.contains("tol_mm") && opts["tol_mm"].is_number())
            tol_mm = opts["tol_mm"].get<double>();
        if (opts.contains("apply") && opts["apply"].is_boolean())
            apply = opts["apply"].get<bool>();
    }

    // Solve current geometry, gather the coincident proposals (read-only either way).
    chudware::sketch::SketchSolution sol = solve_feat_cold(s, feat);
    json params = sketch_params(feat);
    json cons = params.contains("constraints") ? params["constraints"] : json::array();
    json proposals = coincident_proposals(sol.entities, cons, tol_mm);

    json out;
    out["proposals"] = proposals;

    if (!apply) {
        out["applied"] = json::array();
        out["skipped_conflicting"] = 0;
        out["converged"] = sol.converged;
        return out;
    }

    int regions_before = material_region_count(s, sketch_fid);

    // Trial-apply each proposal with rollback-on-conflict into a working params copy.
    json work_params = params;
    if (!work_params.contains("entities")) work_params["entities"] = json::array();
    if (!work_params.contains("constraints")) work_params["constraints"] = json::array();
    IdGen gen(s.doc);
    json applied_res = apply_coincident_proposals(work_params, proposals, env, gen);

    out["applied"] = applied_res["applied"];
    out["skipped_conflicting"] = applied_res["skipped_conflicting"];

    // Persist the accepted constraints as ONE undoable batch (only if any landed).
    if (applied_res["applied"].is_array() && !applied_res["applied"].empty()) {
        push_undo(s);
        // Write the augmented constraints array back into the live feature params.
        json& live = find_sketch_feature(s, sketch_fid);
        if (live.contains("params") && live["params"].is_object())
            live["params"]["constraints"] = work_params["constraints"];
        else
            live["constraints"] = work_params["constraints"];
        s.revision += 1;
        s.dirty = true;
        if (s.active_sketch) s.active_sketch->solve_state.reset();
        try {
            CompileResult r = compile_session(s);
            (void)r;
        } catch (...) { /* closure count below still reflects the constraints */ }
    }

    int regions_after = material_region_count(s, sketch_fid);
    out["regions_before"] = regions_before;
    out["regions_after"] = regions_after;
    out["converged"] = sol.converged;
    return out;
}

json doc_sketch_health(const std::string& doc_id, const std::string& sketch_fid) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json& feat = find_sketch_feature(s, sketch_fid);
    json env = env_from_doc(s.doc);

    json params = sketch_params(feat);
    json sk;
    sk["entities"] = params.contains("entities") ? params["entities"] : json::array();
    sk["constraints"] = params.contains("constraints") ? params["constraints"] : json::array();

    chudware::sketch::SketchSolution sol = chudware::sketch::solve_sketch(sk, env, std::nullopt);

    // ---- closure ------------------------------------------------------------
    json closure = closure_summary(sol.entities);
    int mregions = material_region_count(s, sketch_fid);
    if (mregions >= 0) closure["material_regions"] = mregions;
    // Determine closure requirements only from actual authored consumers. A rib
    // profile or sweep path may intentionally be open; an unused sketch has no
    // established future use.
    std::function<bool(const json&)> refers_to_sketch = [&](const json& ref) {
        if (ref.is_string()) return ref.get<std::string>() == sketch_fid;
        if (ref.is_array()) {
            for (const json& item : ref) if (refers_to_sketch(item)) return true;
        } else if (ref.is_object()) {
            auto it = ref.find("sketch");
            if (it != ref.end() && it->is_string() && it->get<std::string>() == sketch_fid)
                return true;
        }
        return false;
    };
    bool needs_closed = false, open_path = false;
    for (const json& f : s.doc.value("features", json::array())) {
        if (!f.is_object() || f.value("suppressed", false)) continue;
        const std::string type = f.value("type", std::string());
        const json refs = f.value("refs", json::object());
        auto has_ref = [&](const char* slot) {
            return (refs.is_object() && refs.contains(slot) && refers_to_sketch(refs[slot])) ||
                   (f.contains(slot) && refers_to_sketch(f[slot]));
        };
        // Revolve can auto-close an open profile to its axis, so it does not
        // establish a closed-sketch requirement.
        if ((type == "extrude" || type == "sm_base_flange" || type == "sweep" ||
             type == "loft" || type == "surf_planar" || type == "surf_extrude" ||
             type == "surf_revolve" || type == "surf_sweep") && has_ref("profile"))
            needs_closed = true;
        if ((type == "loft" || type == "surf_loft") && has_ref("sections")) needs_closed = true;
        if ((type == "rib" && has_ref("profile")) ||
            ((type == "sweep" || type == "surf_sweep") &&
             (has_ref("path") || has_ref("guides")))) open_path = true;
    }
    closure["usage"] = needs_closed ? (open_path ? "mixed" : "closed_profile") :
                       open_path ? "open_path" : "unknown";

    // ---- free-variable narration -------------------------------------------
    // Reuse the cold solve above (sol.x) — free_variables rebuilds the identical
    // system, so handing it the solved vector skips its redundant second cold solve.
    std::vector<chudware::sketch::FreeVar> fvs = chudware::sketch::free_variables(sk, env, sol.x);
    json free_vars = json::array();
    // Group per entity for a readable phrase ("line L4: end x, end y").
    std::map<std::string, std::vector<std::string>> by_ent;
    std::vector<std::string> ent_order;
    for (const auto& fv : fvs) {
        if (!by_ent.count(fv.entity)) ent_order.push_back(fv.entity);
        by_ent[fv.entity].push_back(fv.param);
        free_vars.push_back({{"entity", fv.entity}, {"param", fv.param}, {"var", fv.var}});
    }
    std::string dof_narration;
    for (const std::string& eid : ent_order) {
        if (!dof_narration.empty()) dof_narration += "; ";
        std::string et;
        for (const json& e : sk["entities"])
            if (e.value("id", std::string()) == eid) { et = e.value("type", std::string()); break; }
        dof_narration += et + " " + eid + " ";
        const auto& ps = by_ent[eid];
        for (size_t i = 0; i < ps.size(); ++i) {
            if (i) dof_narration += ", ";
            dof_narration += ps[i];
        }
    }
    if (dof_narration.empty())
        dof_narration = (sol.dof <= 0) ? "fully constrained (no free variables)"
                                       : "unconstrained rigid-body freedom";

    // ---- per-entity status --------------------------------------------------
    json statuses = json::object();
    for (const auto& kv : sol.statuses) statuses[kv.first] = kv.second;

    // ---- redundant / conflicting with removal suggestions -------------------
    json cons_by_id = json::object();
    for (const json& c : sk["constraints"])
        if (c.is_object() && c.contains("id"))
            cons_by_id[c["id"].get<std::string>()] = c;
    // Test removal as a whole, from the solved state. A rank dependency alone
    // is not evidence that deleting a complete multi-row relation is safe.
    std::map<std::string, std::pair<int, bool>> trials;
    auto removal_trial = [&](const std::string& cid) {
        auto found = trials.find(cid);
        if (found != trials.end()) return found->second;
        std::pair<int, bool> result{-1, false};
        if (sol.converged && sol.conflicting.empty()) {
            json trial = sk;
            trial["constraints"] = json::array();
            for (const json& c : sk["constraints"])
                if (c.value("id", std::string()) != cid) trial["constraints"].push_back(c);
            try {
                const auto after = chudware::sketch::solve_sketch(trial, env, sol.state);
                const bool same_geometry = after.x.size() == sol.x.size() &&
                    (after.x.size() == 0 || (after.x - sol.x).cwiseAbs().maxCoeff() <= 1e-7);
                result = {after.dof - sol.dof, after.converged && after.conflicting.empty() &&
                          after.skipped == sol.skipped && same_geometry};
            } catch (...) { /* unavailable trial is never a deletion recommendation */ }
        }
        trials.emplace(cid, result);
        return result;
    };
    // "c3 (distance 40)": id, type and the driving value or expression when it has one.
    auto constraint_label = [&](const std::string& cid) {
        if (!cons_by_id.contains(cid)) return cid + " (?)";
        const json& c = cons_by_id[cid];
        std::string text = cid + " (" + c.value("type", std::string("?"));
        if (c.contains("value") && c["value"].is_object()) {
            const json& v = c["value"];
            if (v.contains("value") && v["value"].is_number()) {
                char buf[32];
                std::snprintf(buf, sizeof buf, "%.4g", v["value"].get<double>());
                text += std::string(" ") + buf;
            }
            if (v.contains("expr") && v["expr"].is_string() && !v["expr"].get<std::string>().empty())
                text += " = " + v["expr"].get<std::string>();
        }
        return text + ")";
    };
    // The other constraints this one duplicates or contradicts (minimal dependent set from the
    // exact solve's Jacobian row dependency; the constraint itself is excluded).
    auto partner_ids = [&](const std::string& cid) {
        json ids = json::array();
        for (const auto& entry : sol.dependency_partners)
            if (entry.first == cid)
                for (const std::string& partner : entry.second) ids.push_back(partner);
        return ids;
    };
    auto constraint_brief = [&](const std::string& cid) -> json {
        json row = {{"id", cid}, {"type", "?"}};
        if (!cons_by_id.contains(cid)) return row;
        const json& c = cons_by_id[cid];
        row["type"] = c.value("type", std::string("?"));
        if (c.contains("value") && c["value"].is_object()) {
            const json& v = c["value"];
            if (v.contains("value") && v["value"].is_number()) row["value"] = v["value"];
            if (v.contains("expr") && v["expr"].is_string()) row["expr"] = v["expr"];
        }
        if (c.value("driven", false)) row["driven"] = true;
        if (c.value("auto", false)) row["auto"] = true;
        if (c.contains("angle_ref")) row["angle_ref"] = c["angle_ref"];
        return row;
    };
    auto tag_finding = [&](const std::string& cid, const char* kind) -> json {
        const std::string ctype = cons_by_id.contains(cid)
                                      ? cons_by_id[cid].value("type", std::string("?"))
                                      : std::string("?");
        const auto trial = removal_trial(cid);
        const bool redundant_kind = std::string(kind) == "redundant";
        const bool safe = redundant_kind && trial.second && trial.first == 0;
        const json partners = partner_ids(cid);
        std::string partner_text;
        for (const json& partner : partners)
            partner_text += (partner_text.empty() ? "" : ", ") + constraint_label(partner.get<std::string>());
        std::string suggestion;
        if (safe) suggestion = "remove redundant constraint " + cid + " (" + ctype + ")";
        else if (!partners.empty())
            suggestion = std::string(redundant_kind ? "duplicates " : "cannot hold together with ") +
                         partner_text + "; keep one: delete or change " + constraint_label(cid) +
                         " or the partner(s)";
        else suggestion = "inspect constraint " + cid + " (" + ctype + ")";
        json row = {{"id", cid}, {"type", ctype}, {"removal_checked", trial.second},
                    {"removal_preserves_dof_and_geometry", safe}, {"suggestion", suggestion}};
        if (redundant_kind) {
            row["redundant_with"] = partners;
        } else {
            row["conflicts_with"] = partners;
            json set = json::array({constraint_brief(cid)});
            for (const json& partner : partners) set.push_back(constraint_brief(partner.get<std::string>()));
            row["conflict_set"] = std::move(set);
        }
        return row;
    };
    json redundant = json::array();
    for (const std::string& cid : sol.redundant) redundant.push_back(tag_finding(cid, "redundant"));
    json conflicting = json::array();
    for (const std::string& cid : sol.conflicting) conflicting.push_back(tag_finding(cid, "conflicting"));
    json partial_dependencies = json::array();
    if (sol.converged && sol.conflicting.empty()) {
        for (const auto& [cid, rank_lost] : sol.partial_dependencies) {
            if (!cons_by_id.contains(cid)) continue;
            partial_dependencies.push_back({
                {"id", cid}, {"type", cons_by_id[cid].value("type", std::string("?"))},
                {"dof_added_by_removal", rank_lost},
                {"finding", "partially dependent at the solved geometry; deleting the whole constraint adds DOF"}});
        }
    }

    // ---- overall verdict ----------------------------------------------------
    std::string status = overall_status(statuses, sol.dof, sol.conflicting, sol.redundant,
                                        cons_by_id);

    // ---- hints (suggestions, not an ordered plan) -----------------------------
    // One suggestion per open chain and per under-constrained entity: relations that would
    // close the chain, and the entities whose free parameters need a relation or a driving
    // dimension. Nothing here is a computed constraint; the order is only the order found.
    json hints = json::array();
    // Step group 1: close open chains via coincident (from the closure gap endpoints).
    if (needs_closed && closure.contains("open_endpoints") && closure["open_endpoints"].is_array() &&
        !closure["open_endpoints"].empty()) {
        json step;
        step["order"] = 1;
        step["kind"] = "geometric";
        step["action"] = "coincident";
        step["why"] = "close the open profile chain at the dangling endpoints";
        step["handles"] = closure["open_endpoints"];
        hints.push_back(step);
    }
    // Step group 2: pin remaining geometric freedoms (per free variable, grouped).
    int order = 2;
    for (const std::string& eid : ent_order) {
        json step;
        step["order"] = order++;
        step["kind"] = "dimension";
        step["action"] = "add driving dimension / geometric relation";
        std::string why = eid + " is under-constrained in ";
        const auto& ps = by_ent[eid];
        for (size_t i = 0; i < ps.size(); ++i) { if (i) why += ", "; why += ps[i]; }
        step["why"] = why;
        step["entity"] = eid;
        hints.push_back(step);
    }

    // ---- advisory/1 emittable items -----------------------------------------
    // Frozen aicad.advisory/1 shape (contracts/advisor.md §3): each finding carries
    // severity / check / finding / refs / candidate_fixes / source. Conflicts are
    // blockers, open profiles + under-constrained DOF are actions, a clean full sketch
    // is info. candidate_fixes is non-empty except for the info verdict.
    json advisory = json::array();
    int adv = 0;
    auto adv_id = [&]() { return std::string("adv_skh_") + std::to_string(adv++); };
    for (const json& cf : conflicting) {
        const std::string cid = cf.value("id", "?");
        std::string finding = "constraint " + constraint_label(cid);
        if (!cf["conflicts_with"].empty()) {
            finding += " conflicts with ";
            for (std::size_t k = 0; k < cf["conflicts_with"].size(); ++k)
                finding += std::string(k ? ", " : "") + constraint_label(cf["conflicts_with"][k].get<std::string>());
        } else {
            finding += " conflicts";
        }
        finding += " — the sketch cannot solve";
        advisory.push_back({
            {"schema", "aicad.advisory/1"}, {"id", adv_id()}, {"stage", "sketch"},
            {"severity", "blocker"}, {"check", "sketch_conflict"},
            {"finding", finding},
            {"refs", {{"doc_id", doc_id}, {"sketch", sketch_fid},
                      {"constraints", cf["conflict_set"].empty() ? json::array({cid}) : [&] {
                          json ids = json::array();
                          for (const json& row : cf["conflict_set"]) ids.push_back(row["id"]);
                          return ids;
                      }()}}},
            {"candidate_fixes", json::array({{
                {"action", "inspect_constraint"},
                {"params", {{"id", cid}, {"conflicts_with", cf["conflicts_with"]}}},
                {"basis", "the solver reported a conflicting residual; the listed constraints are the minimal dependent set"},
                {"predicted_effect", "delete or change ONE constraint of the set to resolve the conflict"},
                {"confidence", cf["conflicts_with"].empty() ? "heuristic" : "kernel"}}})},
            {"source", {{"kind", "kernel"}, {"detail", "System::analyze conflicting_tags + dependency_partners"}}}});
    }
    if (closure.contains("open_endpoints") && closure["open_endpoints"].is_array() &&
        !closure["open_endpoints"].empty()) {
        json fixes = json::array();
        if (needs_closed) fixes.push_back({
            {"action", "sketch_auto_constrain"},
            {"params", {{"sketch", sketch_fid}, {"apply", true}}},
            {"basis", "touching endpoints within tolerance can be auto-coincident"},
            {"predicted_effect", "nearby endpoints may be joined; inspect remaining gaps"},
            {"confidence", "heuristic"}});
        const std::string explanation = needs_closed
            ? " — an authored consumer requires a closed profile"
            : open_path ? " — an open path is valid for its authored consumer"
                        : " — closure is required only if a future consumer needs a closed profile";
        advisory.push_back({
            {"schema", "aicad.advisory/1"}, {"id", adv_id()}, {"stage", "sketch"},
            {"severity", needs_closed ? "action" : "info"}, {"check", "sketch_open_profile"},
            {"finding", std::to_string(closure["open_endpoints"].size()) +
                        " endpoint(s) not joined" + explanation},
            {"refs", {{"doc_id", doc_id}, {"sketch", sketch_fid},
                      {"handles", closure["open_endpoints"]}}},
            {"candidate_fixes", std::move(fixes)},
            {"source", {{"kind", "kernel"}, {"detail", "closure_summary loop endpoints"}}}});
    }
    if (sol.dof > 0 && !free_vars.empty()) {
        advisory.push_back({
            {"schema", "aicad.advisory/1"}, {"id", adv_id()}, {"stage", "sketch"},
            {"severity", "action"}, {"check", "sketch_underconstrained"},
            {"finding", std::string("under-constrained: dof ") + std::to_string(sol.dof) +
                        " — free: " + dof_narration},
            {"refs", {{"doc_id", doc_id}, {"sketch", sketch_fid}}},
            {"numbers", {{"dof", sol.dof}}},
            {"candidate_fixes", json::array({{
                {"action", "add_relations_then_dimensions"},
                {"params", {{"hints", hints}}},
                {"basis", "geometric relations first, then critical driving dimensions, per DOF"},
                {"predicted_effect", "dof -> 0 (fully constrained)"},
                {"confidence", "heuristic"}}})},
            {"source", {{"kind", "kernel"}, {"detail", "System::analyze dof + SVD null-space"}}}});
    }
    for (const json& rf : redundant) {
        const bool safe = rf.value("removal_preserves_dof_and_geometry", false);
        json fixes = json::array();
        if (safe) fixes.push_back({
            {"action", "delete_constraint"}, {"params", {{"id", rf.value("id", "?")}}},
            {"basis", "whole-relation removal preserved rank, DOF and solved geometry in a trial"},
            {"predicted_effect", "same DOF and geometry at the tested solution"},
            {"confidence", "kernel"}});
        advisory.push_back({
            {"schema", "aicad.advisory/1"}, {"id", adv_id()}, {"stage", "sketch"},
            {"severity", safe ? "hint" : "info"}, {"check", "sketch_redundant"},
            {"finding", std::string("constraint ") + rf.value("id", "?") +
                        (safe ? " is redundant at the solved geometry"
                              : " has dependent rows; whole-removal safety is unconfirmed")},
            {"refs", {{"doc_id", doc_id}, {"sketch", sketch_fid},
                      {"constraints", json::array({rf.value("id", "?")})}}},
            {"candidate_fixes", std::move(fixes)},
            {"source", {{"kind", "kernel"}, {"detail", "whole-constraint rank and removal trial"}}}});
    }
    for (const json& partial : partial_dependencies) {
        advisory.push_back({
            {"schema", "aicad.advisory/1"}, {"id", adv_id()}, {"stage", "sketch"},
            {"severity", "info"}, {"check", "sketch_partial_dependency"},
            {"finding", partial["finding"]},
            {"refs", {{"doc_id", doc_id}, {"sketch", sketch_fid},
                      {"constraints", json::array({partial["id"]})}}},
            {"candidate_fixes", json::array()},
            {"source", {{"kind", "kernel"}, {"detail", "whole-constraint Jacobian rank removal"}}}});
    }
    if (!sol.skipped.empty()) {
        json ids = json::array();
        for (const auto& skipped : sol.skipped) ids.push_back(skipped.first);
        advisory.push_back({
            {"schema", "aicad.advisory/1"}, {"id", adv_id()}, {"stage", "sketch"},
            {"severity", "action"}, {"check", "sketch_skipped_constraints"},
            {"finding", std::to_string(sol.skipped.size()) +
                        " constraint(s) are skipped and do NOT constrain the sketch (first: " +
                        sol.skipped.front().first + " — " + sol.skipped.front().second + ")"},
            {"refs", {{"doc_id", doc_id}, {"sketch", sketch_fid}, {"constraints", ids}}},
            {"candidate_fixes", json::array({{
                {"action", "fix_or_delete_constraint"},
                {"params", {{"ids", ids}}},
                {"basis", "the solver could not register these constraints (see skipped_constraints[].reason)"},
                {"predicted_effect", "dof then reflects every constraint you intended"},
                {"confidence", "kernel"}}})},
            {"source", {{"kind", "kernel"}, {"detail", "solve_sketch skipped constraints"}}}});
    }
    if (!sol.converged && sol.conflicting.empty()) {
        advisory.push_back({
            {"schema", "aicad.advisory/1"}, {"id", adv_id()}, {"stage", "sketch"},
            {"severity", "blocker"}, {"check", "sketch_not_converged"},
            {"finding", "the solver did not converge: no position satisfies every constraint"},
            {"refs", {{"doc_id", doc_id}, {"sketch", sketch_fid}}},
            {"candidate_fixes", json::array({{
                {"action", "probe_constraints"},
                {"params", {{"sketch", sketch_fid}}},
                {"basis", "use sketch_probe to test deleting suspect dimensions one at a time"},
                {"predicted_effect", "identifies the constraint whose removal restores convergence"},
                {"confidence", "heuristic"}}})},
            {"source", {{"kind", "kernel"}, {"detail", "solve_sketch converged=false"}}}});
    }
    if (advisory.empty()) {
        // The "fully constrained" claim needs a converged solve, no skipped constraint and at
        // least one entity; an empty sketch or an unconverged one has nothing to certify.
        const bool clean = sol.converged && sol.skipped.empty() && !sk["entities"].empty() &&
                           status == "full";
        advisory.push_back({
            {"schema", "aicad.advisory/1"}, {"id", adv_id()}, {"stage", "sketch"},
            {"severity", "info"}, {"check", "sketch_health"},
            {"finding", clean ? std::string("sketch is fully constrained and closed")
                              : sk["entities"].empty()
                                    ? std::string("sketch has no entities")
                                    : "no finding to report; status=" + status + ", dof=" +
                                          std::to_string(sol.dof)},
            {"refs", {{"doc_id", doc_id}, {"sketch", sketch_fid}}},
            {"candidate_fixes", json::array()},
            {"source", {{"kind", "kernel"}, {"detail", "System::analyze"}}}});
    }

    json out;
    out["ok"] = true;
    out["sketch"] = sketch_fid;
    out["revision"] = s.revision;
    out["status"] = status;
    out["dof"] = sol.dof;
    out["converged"] = sol.converged;
    if (!sol.converged)
        out["nonconvergence_reason"] = chudware::sketch::nonconvergence_reason(sk, sol);
    out["skipped_constraints"] = skipped_constraints_json(sol.skipped, sk["constraints"]);
    out["angle_links"] = json::array();
    for (const json& c : sk["constraints"])
        if (c.contains("angle_ref"))
            out["angle_links"].push_back({{"id", c.value("id", std::string())}, {"angle_ref", c["angle_ref"]}});
    out["closure"] = closure;
    out["dof_narration"] = dof_narration;
    out["free_variables"] = free_vars;
    out["statuses"] = statuses;
    out["redundant"] = redundant;
    out["partial_dependencies"] = partial_dependencies;
    out["conflicting"] = conflicting;
    out["hints"] = hints;
    out["advisory"] = advisory;
    // Associative Convert Entities status: one row per external ref, so a driver
    // (or the PM panel) sees which converted geometry is live vs stale (source no longer
    // resolves; last-good geometry kept). Empty array when the sketch has no external refs.
    {
        json xrs = json::array();
        if (params.contains("external_refs") && params["external_refs"].is_array())
            for (const json& xr : params["external_refs"]) {
                if (!xr.is_object()) continue;
                json row;
                row["id"] = xr.value("id", std::string());
                row["stale"] = xr.value("stale", false);
                row["entity_ids"] = xr.contains("entity_ids") ? xr["entity_ids"] : json::array();
                const json src = xr.contains("source") ? xr["source"] : json();
                row["kind"] = src.is_object()
                                  ? (src.contains("datum") ? std::string("datum")
                                                           : src.value("kind", std::string()))
                                  : std::string();
                xrs.push_back(std::move(row));
            }
        out["external_refs"] = std::move(xrs);
    }
    return out;
}

namespace session_detail {

// Intersection of plane (O2,n2) with the sketch plane (O1,u,v,n1) in sketch (u,v)
// coords. Returns (p_near, t): line point nearest the sketch origin + unit direction.
// Throws unsupported_ref when the planes are parallel (session.py::_plane_plane_line_uv).
static std::pair<Eigen::Vector2d, Eigen::Vector2d> plane_plane_line_uv(
    const Eigen::Vector3d& O1, const Eigen::Vector3d& u, const Eigen::Vector3d& v,
    const Eigen::Vector3d& n1, const Eigen::Vector3d& O2, Eigen::Vector3d n2) {
    n2 = n2 / std::max(n2.norm(), 1e-30);
    Eigen::Vector3d d3 = n1.cross(n2);
    double L = d3.norm();
    if (L < 1e-9)
        throw OpError("unsupported_ref", "plane is parallel to the sketch plane",
                      {{"reason", "parallel planes"}});
    double c1 = n1.dot(O1), c2 = n2.dot(O2), k = n1.dot(n2);
    double denom = 1.0 - k * k;
    Eigen::Vector3d P0 = ((c1 - c2 * k) * n1 + (c2 - c1 * k) * n2) / denom;
    Eigen::Vector2d p0((P0 - O1).dot(u), (P0 - O1).dot(v));
    Eigen::Vector3d t3 = d3 / L;
    Eigen::Vector2d t(t3.dot(u), t3.dot(v));
    t = t / std::max(t.norm(), 1e-30);
    Eigen::Vector2d p_near = p0 - p0.dot(t) * t;
    return {p_near, t};
}

// Shared Convert Entities projection core — used by BOTH the sketch_convert op (mutating, ops path)
// and the doc_sketch_project_entities RPC (read-only preview). Compiles `doc`, resolves each
// external ref (datum plane / face / model edge), and projects it orthographically onto
// `plane` via recon.cpp's GeomProjLib kernel. A face contributes ALL its boundary wires;
// a datum plane contributes its intersection LINE with the sketch plane (a plane has no
// boundary to convert). Every emitted entity is construction:true (callers may override).
// Returns {entities:[...(no ids)...], approx:bool, sources:[...]}; throws OpError on a bad
// ref shape, no solid bodies (for face/edge refs), or a datum parallel to the sketch plane.
static void prepare_external_projection_cache(ExternalProjectionCache& context,
                                       const CompileResult& compiled) {
    bool same = context.shapes.size() == compiled.shapes.size() &&
                context.owner_map == compiled.owner_map;
    for (std::size_t i = 0; same && i < compiled.shapes.size(); ++i)
        same = context.shapes[i].IsEqual(compiled.shapes[i]);
    if (same) return;
    context = ExternalProjectionCache{};
    context.shapes = compiled.shapes;
    context.owner_map = compiled.owner_map;
}

// The owner map uses per-body, 1-based unique topology indices, whereas projection
// resolves on a compound. Join by shape identity rather than assuming those enumerations
// have the same offsets (in particular, edges occur more than once in an explorer).
static std::vector<std::optional<std::string>> external_projection_owners(
    const CompileResult& compiled, TopAbs_ShapeEnum kind,
    const TopTools_IndexedMapOfShape& combined) {
    std::vector<std::optional<std::string>> owners(combined.Extent() + 1);
    std::vector<bool> conflicting(combined.Extent() + 1, false);
    if (!compiled.owner_map.is_object()) return owners;
    std::vector<TopTools_IndexedMapOfShape> per_body(compiled.shapes.size());
    for (std::size_t i = 0; i < compiled.shapes.size(); ++i)
        TopExp::MapShapes(compiled.shapes[i], kind, per_body[i]);
    const char* key = kind == TopAbs_FACE ? "faces" : "edges";
    for (auto it = compiled.owner_map.begin(); it != compiled.owner_map.end(); ++it) {
        const auto rows = it.value().find(key);
        if (rows == it.value().end() || !rows->is_array()) continue;
        for (const json& pair : *rows) {
            if (!pair.is_array() || pair.size() != 2 ||
                !pair[0].is_number_integer() || !pair[1].is_number_integer()) continue;
            const int body = pair[0].get<int>(), topo = pair[1].get<int>();
            if (body < 1 || static_cast<std::size_t>(body) > per_body.size() ||
                topo < 1 || topo > per_body[body - 1].Extent()) continue;
            const int index = combined.FindIndex(per_body[body - 1].FindKey(topo));
            if (!index || conflicting[index]) continue;
            if (owners[index] && *owners[index] != it.key()) {
                owners[index].reset();
                conflicting[index] = true;
            } else {
                owners[index] = it.key();
            }
        }
    }
    return owners;
}

chudware::geom::SketchPlane cached_external_sketch_plane(
    const json& doc, const json& feature, const CompileResult& compiled,
    ExternalProjectionCache& context) {
    prepare_external_projection_cache(context, compiled);
    const std::string fid = feature.value("id", std::string());
    json saved_frame;
    for (const FeatureStatus& status : compiled.statuses) {
        if (status.id != fid) continue;
        if (!status.ok)
            throw OpError("sketch_plane_unavailable", "sketch did not compile: " + status.error,
                          {{"sketch", fid}});
        if (status.data.is_object() && status.data.contains("sketch_plane"))
            saved_frame = status.data["sketch_plane"];
        break;
    }
    json key{{"refs", feature.value("refs", json::object())},
             {"plane", feature.value("plane", json())},
             {"offset", sketch_plane_offset(doc, feature)}, {"datums", compiled.datums},
             {"saved_frame", saved_frame}};
    // Old persisted checkpoints lack a frame. Include the authored history in
    // the memo key so a changed upstream plane cannot reuse a stale result.
    if (saved_frame.is_null()) key["history"] = doc.value("features", json::array());
    auto found = context.planes.find(fid);
    if (found != context.planes.end() && found->second.first == key) return found->second.second;
    chudware::geom::SketchPlane plane;
    if (saved_frame.is_object()) {
        auto v3 = [&](const char* k) {
            const json& v = saved_frame.at(k);
            if (!v.is_array() || v.size() != 3 || !v[0].is_number() ||
                !v[1].is_number() || !v[2].is_number())
                throw OpError("sketch_plane_unavailable", "cached sketch frame is malformed");
            return Eigen::Vector3d(v[0].get<double>(), v[1].get<double>(), v[2].get<double>());
        };
        plane.origin = v3("origin");
        plane.uAxis = v3("x_dir");
        plane.vAxis = v3("y_dir");
        plane.normal = v3("normal");
    } else {
        json prefix = doc;
        json before = json::array();
        bool found_feature = false;
        for (const json& f : doc.value("features", json::array())) {
            if (f.value("id", std::string()) == fid) { found_feature = true; break; }
            before.push_back(f);
        }
        if (!found_feature)
            throw OpError("sketch_plane_unavailable", "sketch is not present in feature history");
        prefix["features"] = std::move(before);
        prefix.erase("rollback_after");
        const CompileResult pre = compile_document(prefix, env_from_doc(prefix));
        if (!pre.ok)
            throw OpError("sketch_plane_unavailable", "features before sketch did not compile");
        plane = resolve_sketch_plane_doc(doc, feature, &pre);
    }
    context.planes.insert_or_assign(fid, std::make_pair(std::move(key), plane));
    return plane;
}

static const TopoDS_Shape& external_projection_body(ExternalProjectionCache& context) {
    if (context.body.IsNull() && !context.shapes.empty()) {
        if (context.shapes.size() == 1) context.body = context.shapes.front();
        else {
            TopoDS_Compound compound;
            BRep_Builder builder;
            builder.MakeCompound(compound);
            for (const TopoDS_Shape& shape : context.shapes)
                if (!shape.IsNull()) builder.Add(compound, shape);
            context.body = compound;
        }
    }
    return context.body;
}

static double external_projection_diag(ExternalProjectionCache& context) {
    if (!context.diag)
        context.diag = context.shapes.empty() ? 0.0
            : sim_bbox_diag(external_projection_body(context));
    return *context.diag;
}

json project_external_refs(const json& doc, const chudware::geom::SketchPlane& plane,
                           const json& refs, const CompileResult* pre, bool strict,
                           ExternalProjectionCache* context_in) {
    const Eigen::Vector3d O1 = plane.origin, u = plane.uAxis, v = plane.vAxis,
                          n1 = plane.normal;
    const CompileResult& r = *pre;

    json all_entities = json::array();
    json sources = json::array();
    bool any_approx = false;
    ExternalProjectionCache local;
    ExternalProjectionCache& context = context_in ? *context_in : local;
    prepare_external_projection_cache(context, r);

    auto append_entities = [&](const std::vector<chudware::doc::ProjectedEntity>& pes) {
        for (const chudware::doc::ProjectedEntity& pe : pes) all_entities.push_back(pe.entity);
    };
    auto point_entity = [&](const Eigen::Vector3d& world) {
        const Eigen::Vector3d delta = world - O1;
        return json{{"type", "point"}, {"construction", true},
                    {"p", {delta.dot(u), delta.dot(v)}}};
    };

    auto project_datum = [&](const std::string& name_in) {
        std::string name = name_in;
        if (name == "origin" || name == "axis.x" || name == "axis.y" || name == "axis.z") {
            const json origin = point_entity(Eigen::Vector3d::Zero());
            if (name == "origin") all_entities.push_back(origin);
            else {
                Eigen::Vector3d axis = name == "axis.x" ? Eigen::Vector3d::UnitX()
                    : name == "axis.y" ? Eigen::Vector3d::UnitY() : Eigen::Vector3d::UnitZ();
                const Eigen::Vector2d direction(axis.dot(u), axis.dot(v));
                if (direction.norm() < 1e-9) all_entities.push_back(origin);
                else {
                    const double half = std::max(2.0 * external_projection_diag(context), 100.0);
                    const Eigen::Vector2d center(origin["p"][0].get<double>(), origin["p"][1].get<double>());
                    const Eigen::Vector2d a = center - half * direction.normalized();
                    const Eigen::Vector2d b = center + half * direction.normalized();
                    all_entities.push_back(json{{"type", "line"}, {"construction", true},
                        {"p1", {a.x(), a.y()}}, {"p2", {b.x(), b.y()}}});
                }
            }
            sources.push_back(json{{"kind", "datum"}, {"name", name}});
            return;
        }
        if (name.rfind("plane.", 0) != 0) name = "plane." + name;
        gp_Pln pln = eval_resolve_plane(name);
        Eigen::Vector3d O2(pln.Location().X(), pln.Location().Y(), pln.Location().Z());
        gp_Dir nd = pln.Axis().Direction();
        Eigen::Vector3d n2(nd.X(), nd.Y(), nd.Z());
        auto [p_near, t] = plane_plane_line_uv(O1, u, v, n1, O2, n2);
        double half = std::max(2.0 * external_projection_diag(context), 100.0);
        Eigen::Vector2d p1 = p_near - half * t, p2 = p_near + half * t;
        all_entities.push_back(json{{"type", "line"}, {"construction", true},
                                    {"p1", json::array({p1.x(), p1.y()})},
                                    {"p2", json::array({p2.x(), p2.y()})}});
        sources.push_back(json{{"kind", "datum"}, {"name", name}});
    };

    for (const json& ref : refs) {
        if (!ref.is_object() || (!ref.contains("datum") && !ref.contains("kind")))
            throw OpError("invalid_op",
                          "sketch projection: each ref needs 'datum' or 'kind'+'selector'",
                          {{"reason", "bad ref"}});
        // Per-source entity count (sources[i].count) — lets op_sketch_convert slice the
        // flat entity list back into per-ref groups for associative external_refs records.
        const std::size_t ents_before = all_entities.size();
        auto stamp_count = [&]() {
            if (!sources.empty())
                sources.back()["count"] = static_cast<int>(all_entities.size() - ents_before);
        };
        if (ref.contains("datum")) {
            project_datum(ref["datum"].get<std::string>());
            stamp_count();
            continue;
        }
        if (ref.value("kind", std::string()) == "sketch_entity") {
            const std::string fid = ref.value("sketch", std::string());
            const std::string eid = ref.value("entity", std::string());
            const json* source = nullptr;
            for (const json& feature : doc.at("features"))
                if (feature.value("id", std::string()) == fid) { source = &feature; break; }
            if (!source || source->value("type", std::string()) != "sketch" ||
                source->value("suppressed", false))
                throw OpError("dangling_ref", "sketch projection: source sketch no longer exists");
            const auto solved = chudware::sketch::solve_sketch(source->at("params"), env_from_doc(doc));
            if (!solved.converged || !solved.conflicting.empty() || !solved.entities.contains(eid))
                throw OpError("dangling_ref", "sketch projection: source sketch entity no longer resolves");
            const auto source_plane = resolve_sketch_plane_doc(doc, *source, pre);
            bool approx = false;
            append_entities(project_sketch_entity_to_plane(solved.entities.at(eid), source_plane, plane, approx));
            any_approx = any_approx || approx;
            sources.push_back(ref);
            stamp_count();
            continue;
        }

        if (r.shapes.empty())
            throw OpError("invalid_op", "sketch projection: no solid bodies",
                          {{"reason", "no solid bodies"}});
        const TopoDS_Shape& body = external_projection_body(context);
        const double diag = external_projection_diag(context);
        json sel = ref.contains("selector") ? ref["selector"] : json(nullptr);
        std::string kind = ref.value("kind", std::string());
        if (!sel.is_object())
            throw OpError("invalid_op", "sketch projection: '" + kind +
                "' ref requires a selector object (use a query_geometry SID or selector)");
        if (!sel.contains("kind") && !is_geom_query(sel)) sel["kind"] = kind;

        // STRICT (associative refresh) resolution: the scored best-match with the
        // contracts/selectors.md accept thresholds (best < 0.35, margin > 0.05), so a
        // DELETED/DRASTICALLY-MOVED source dangles -> the caller marks the ref stale
        // instead of silently re-projecting the nearest unrelated geometry. Creation-time
        // resolution (strict=false) keeps eval_resolve_ref's forgiving centroid-near pick
        // (the selector was minted seconds ago from live geometry).
        auto resolve_sub = [&](const json& s, const std::string& k) -> TopoDS_Shape {
            if (!strict) {
                // A SID-only conversion is an exact readback, not a centroid-near query.
                if (s.contains("sid")) return measure_resolve_ref(s, body, false);
                if (k != "vertex") return eval_resolve_ref(s, body, diag);
            }
            if (s.contains("sid") && !s.contains("centroid"))
                return measure_resolve_ref(s, body, false);
            auto dangle = [&](const ResolveResult& rr) -> OpError {
                return OpError("dangling_ref",
                               "external ref no longer resolves" +
                                   (rr.dangling_reason ? " (" + *rr.dangling_reason + ")"
                                                       : std::string()),
                               {{"reason", "dangling external ref"}});
            };
            if (k == "face") {
                if (!context.faces) {
                    context.faces = describe_faces(body);
                    TopTools_IndexedMapOfShape face_map;
                    TopExp::MapShapes(body, TopAbs_FACE, face_map);
                    const auto owners = external_projection_owners(r, TopAbs_FACE, face_map);
                    int idx = 0;
                    for (TopExp_Explorer ex(body, TopAbs_FACE); ex.More(); ex.Next(), ++idx) {
                        const int mapped = face_map.FindIndex(ex.Current());
                        if (mapped) (*context.faces)[idx].owner = owners[mapped];
                    }
                }
                ResolveResult rr = resolve(s, *context.faces, diag);
                if (!rr.index.has_value()) throw dangle(rr);
                int idx = 0;
                for (TopExp_Explorer ex(body, TopAbs_FACE); ex.More(); ex.Next(), ++idx)
                    if (idx == *rr.index) return ex.Current();
            } else if (k == "vertex") {
                if (!context.vertices) {
                    TopExp::MapShapes(body, TopAbs_VERTEX, context.vertex_map);
                    context.vertices.emplace();
                    for (int i = 1; i <= context.vertex_map.Extent(); ++i) {
                        const gp_Pnt p = BRep_Tool::Pnt(TopoDS::Vertex(context.vertex_map.FindKey(i)));
                        TopoInfo info;
                        info.kind = "vertex";
                        info.index = info.hint_index = i - 1;
                        info.centroid = Eigen::Vector3d(p.X(), p.Y(), p.Z());
                        context.vertices->push_back(std::move(info));
                    }
                }
                ResolveResult rr = resolve(s, *context.vertices, diag);
                if (!rr.index.has_value()) throw dangle(rr);
                if (*rr.index >= 0 && *rr.index < context.vertex_map.Extent())
                    return context.vertex_map.FindKey(*rr.index + 1);
            } else {
                if (!context.edges) {
                    TopExp::MapShapes(body, TopAbs_EDGE, context.edge_map);
                    context.edges.emplace();
                    context.edges->reserve(context.edge_map.Extent());
                    const auto owners = external_projection_owners(r, TopAbs_EDGE, context.edge_map);
                    for (int i = 1; i <= context.edge_map.Extent(); ++i) {
                        TopoInfo info = edge_info(TopoDS::Edge(context.edge_map.FindKey(i)), i - 1);
                        info.owner = owners[i];
                        context.edges->push_back(std::move(info));
                    }
                }
                ResolveResult rr = resolve(s, *context.edges, diag);
                // A fixed absolute score margin can misclassify a clearly nearest
                // parallel edge as symmetric when the body diagonal is large. For
                // this unique-edge enumeration, allow its stable topology hint to
                // corroborate (never override) a substantially better same-owner
                // candidate. Equal or near-equal scores remain dangling.
                if (!rr.index && !rr.owner_fallback && rr.score < 0.35 &&
                    rr.second_score - rr.score > 0.01 &&
                    rr.second_score > rr.score * 1.25 &&
                    s.contains("owner_feature") && s["owner_feature"].is_string() &&
                    s.contains("hint_index") && s["hint_index"].is_number_integer()) {
                    const int hint = s["hint_index"].get<int>();
                    if (hint >= 0 && hint < static_cast<int>(context.edges->size())) {
                        const TopoInfo& candidate = (*context.edges)[hint];
                        if (candidate.owner && *candidate.owner == s["owner_feature"].get<std::string>() &&
                            std::abs(score_candidate(s, candidate, diag) - rr.score) < 1e-9) {
                            rr.index = candidate.index;
                            record_rebind(s, candidate, rr.score, rr.second_score, false);
                        }
                    }
                }
                if (!rr.index.has_value()) throw dangle(rr);
                if (*rr.index >= 0 && *rr.index < context.edge_map.Extent())
                    return context.edge_map.FindKey(*rr.index + 1);
            }
            throw OpError("dangling_ref", "external ref resolved out of range",
                          {{"reason", "dangling external ref"}});
        };

        if (kind == "face") {
            TopoDS_Shape sub = resolve_sub(sel, "face");
            TopoDS_Face face = TopoDS::Face(sub);
            std::vector<TopoDS_Edge> edges = chudware::doc::face_boundary_edges(face);
            bool approx = false;
            append_entities(chudware::doc::project_edges_to_plane(edges, plane, approx));
            any_approx = any_approx || approx;
            sources.push_back(json{{"kind", "face"}, {"selector", sel},
                                   {"edges", static_cast<int>(edges.size())}});
            stamp_count();
        } else if (kind == "edge") {
            TopoDS_Shape sub = resolve_sub(sel, "edge");
            TopoDS_Edge edge = TopoDS::Edge(sub);
            if (ref.value("mode", std::string()) == "pierce") {
                std::optional<Eigen::Vector2d> preferred_point;
                if (ref.contains("near") && ref["near"].is_array() && ref["near"].size() == 2)
                    preferred_point = Eigen::Vector2d(ref["near"][0].get<double>(), ref["near"][1].get<double>());
                const auto point = pierce_edge_to_plane(edge, plane, preferred_point);
                if (!point)
                    throw OpError("convert_failed", "no_pierce: edge has no plane crossing",
                                  {{"reason", "no plane crossing"}});
                all_entities.push_back(*point);
            } else {
                bool approx = false;
                append_entities(project_edges_to_plane({edge}, plane, approx));
                any_approx = any_approx || approx;
            }
            sources.push_back(ref);
            stamp_count();
        } else if (kind == "vertex") {
            const gp_Pnt vertex = BRep_Tool::Pnt(TopoDS::Vertex(resolve_sub(sel, "vertex")));
            all_entities.push_back(point_entity(Eigen::Vector3d(vertex.X(), vertex.Y(), vertex.Z())));
            sources.push_back(ref);
            stamp_count();
        } else {
            throw OpError("invalid_op",
                          "sketch projection: ref kind '" + kind + "' must be face|edge|vertex|sketch_entity",
                          {{"reason", "bad kind"}});
        }
    }

    return json{{"entities", all_entities}, {"approx", any_approx}, {"sources", sources}};
}

// ---------------------------------------------------------------- associative refresh

// Remove one sketch entity + every constraint whose refs touch it (same cascade as
// op_sketch_delete_entity, but callable on a params object during the refresh walk).
static void erase_entity_and_constraints(json& params, const std::string& eid) {
    json kept = json::array();
    for (const json& e : params["entities"])
        if (e.value("id", std::string()) != eid) kept.push_back(e);
    params["entities"] = kept;
    json kc = json::array();
    for (const json& c : params["constraints"]) {
        bool touches = false;
        if (c.contains("refs") && c["refs"].is_array())
            for (const json& rref : c["refs"])
                if (rref.is_string()) {
                    const std::string s = rref.get<std::string>();
                    if (s == eid || s.rfind(eid + ".", 0) == 0) { touches = true; break; }
                }
        if (!touches) kc.push_back(c);
    }
    params["constraints"] = kc;
}

// Write a fresh projection back into the entities one external_ref owns, KEEPING STABLE
// ENTITY IDS so user constraints/dims attached to converted geometry survive a rebuild:
//   * index k of the new projection maps onto entity_ids[k] — its geometry (and type, if
//     the projected classification changed, e.g. circle -> ellipse after a plane tilt) is
//     overwritten in place under the SAME id; a user-toggled construction flag survives.
//   * extra projected curves (the source face gained an edge) append under new ids
//     (+ a fix pin when the ref was created with fix).
//   * leftover old entities (the source lost an edge) are deleted, cascading any
//     constraints that touched them (same rule as sketch_delete_entity).
static void reconcile_external_ref_entities(json& params, json& xr, const json& new_ents, IdGen& gen) {
    if (!params.contains("entities") || !params["entities"].is_array())
        params["entities"] = json::array();
    if (!params.contains("constraints") || !params["constraints"].is_array())
        params["constraints"] = json::array();
    const bool constr = xr.value("construction", false);
    const bool fix = xr.value("fix", true);
    const json old_ids = xr.contains("entity_ids") && xr["entity_ids"].is_array()
                             ? xr["entity_ids"] : json::array();
    auto find_ent = [&](const std::string& id) -> json* {
        for (json& e : params["entities"])
            if (e.is_object() && e.value("id", std::string()) == id) return &e;
        return nullptr;
    };
    auto append_new = [&](json ne) -> std::string {
        const std::string eid = gen.next("e");
        ne["id"] = eid;
        ne["construction"] = constr;
        params["entities"].push_back(std::move(ne));
        if (fix)
            params["constraints"].push_back(
                json{{"type", "fix"}, {"refs", json::array({eid})}, {"id", gen.next("c")}});
        return eid;
    };

    json kept_ids = json::array();
    std::size_t k = 0;
    for (; k < new_ents.size(); ++k) {
        json ne = new_ents[k];
        if (k < old_ids.size() && old_ids[k].is_string()) {
            const std::string eid = old_ids[k].get<std::string>();
            if (json* e = find_ent(eid)) {
                // TYPE CHANGE (e.g. a line collapsed to a point because the re-resolved
                // plane tilted, or a circle became an ellipse): constraints holding
                // sub-handles of the OLD type ("e5.p1" on what is now a point) would fail
                // document validation and reject the whole edit batch. Drop the touched
                // constraints first (the honest cascade — those relations no longer have a
                // referent), then re-pin with a fresh fix so the entity stays solver-fixed.
                const bool type_changed =
                    e->value("type", std::string()) != ne.value("type", std::string());
                const bool keep_construction = e->value("construction", constr);
                if (type_changed) {
                    erase_entity_and_constraints(params, eid);
                    ne["id"] = eid;
                    ne["construction"] = keep_construction;
                    params["entities"].push_back(std::move(ne));
                    if (fix)
                        params["constraints"].push_back(
                            json{{"type", "fix"}, {"refs", json::array({eid})},
                                 {"id", gen.next("c")}});
                } else {
                    ne["id"] = eid;
                    // A user may have flipped the converted entity to construction; honor it.
                    ne["construction"] = keep_construction;
                    *e = std::move(ne);
                }
                kept_ids.push_back(eid);
                continue;
            }
        }
        kept_ids.push_back(append_new(std::move(ne)));  // grew, or user deleted the old one
    }
    for (; k < old_ids.size(); ++k)  // source shrank — drop the orphaned tail
        if (old_ids[k].is_string())
            erase_entity_and_constraints(params, old_ids[k].get<std::string>());
    xr["entity_ids"] = std::move(kept_ids);
}

// Re-resolve + re-project every sketch's params.external_refs against the current model
// (the associative half of Convert Entities). Semantics:
//   * runs on every mutating doc_apply_ops batch and on doc_rebuild, BEFORE the compile,
//     so the compile already sees converted geometry that follows its source;
//   * selectors resolve exactly like any other geometric reference (contracts/selectors.md
//     scored best-match over the compiled body) — no persistent topological naming;
//   * a ref whose source no longer resolves (owner feature deleted, geometry moved past the
//     score threshold, sketch plane itself dangling) is marked stale:true and its LAST-GOOD
//     entities are left untouched — the rebuild never fails because of a stale ref (the
//     sketch compiles with a feature-status warning; see build_sketch and sketch_health).
// The projection target is the doc compiled ONCE as-of the previous entity state (converted
// geometry only feeds downstream features, so one refresh pass converges in a single step
// for the supported upstream-source cases; a pathological self-referential loop simply
// settles on the next rebuild).
void refresh_sketch_external_refs(json& doc, CompileCache* cache,
                                  ::geom::DisplayQuality quality,
                                  ExternalProjectionCache* context,
                                  const std::string& through) {
    if (!doc.contains("features") || !doc["features"].is_array()) return;
    // Sketches after `through` are neither refreshed nor marked stale: the history they resolve
    // against is not built until the session that asked for this limit ends.
    const std::size_t limit = through.empty() ? doc["features"].size()
                                               : history_position(doc, through) + 1;
    std::size_t position = 0;
    bool any = false;
    for (const json& f : doc["features"]) {
        if (position++ >= limit) break;
        if (!f.is_object() || f.value("type", std::string()) != "sketch") continue;
        if (f.value("suppressed", false)) continue;
        if (f.contains("params") && f["params"].is_object() &&
            f["params"].contains("external_refs") && f["params"]["external_refs"].is_array() &&
            !f["params"]["external_refs"].empty()) { any = true; break; }
    }
    if (!any) return;

    // One compile of the whole doc serves every ref and per-sketch plane resolution
    // (passed as `&pre`). Projection resolves over all surviving bodies, matching
    // doc_query's selector domain. Use the session's incremental cache when supplied.
    json rolled_back_doc;
    if (!through.empty()) {
        rolled_back_doc = doc;
        rolled_back_doc["rollback_after"] = through;
    }
    const json& compiled_doc = through.empty() ? doc : rolled_back_doc;
    CompileResult pre = compile_document(compiled_doc, env_from_doc(compiled_doc), cache, quality);
    if (!pre.ok) return;  // never re-project onto incomplete intermediate tool solids
    ExternalProjectionCache local;
    if (!context) context = &local;
    prepare_external_projection_cache(*context, pre);
    std::map<std::string, json> used_projections;
    IdGen gen(doc);
    position = 0;
    for (json& f : doc["features"]) {
        if (position++ >= limit) break;
        if (!f.is_object() || f.value("type", std::string()) != "sketch") continue;
        if (f.value("suppressed", false)) continue;
        if (!f.contains("params") || !f["params"].is_object()) continue;
        json& params = f["params"];
        if (!params.contains("external_refs") || !params["external_refs"].is_array() ||
            params["external_refs"].empty()) continue;

        std::optional<chudware::geom::SketchPlane> plane;
        try {
            plane = cached_external_sketch_plane(doc, f, pre, *context);
        } catch (...) { /* dangling plane -> every ref of this sketch goes stale below */ }

        for (json& xr : params["external_refs"]) {
            if (!xr.is_object() || !xr.contains("source")) continue;
            if (!plane) { xr["stale"] = true; continue; }
            json key{{"source", xr["source"]}, {"plane", plane_frame(*plane)}};
            if (xr["source"].value("kind", std::string()) == "sketch_entity") {
                const std::string source_sketch = xr["source"].value("sketch", std::string());
                if (const json* source = find_feature(doc, source_sketch)) {
                    key["sketch"] = *source;
                    try { key["source_plane"] = plane_frame(cached_external_sketch_plane(doc, *source, pre, *context)); }
                    catch (...) { key["source_plane"] = nullptr; }
                }
                key["env"] = env_from_doc(doc);
            }
            const std::string memo_key = key.dump();
            auto memo = used_projections.find(memo_key);
            if (memo == used_projections.end()) {
                auto previous = context->projections.extract(memo_key);
                if (!previous.empty())
                    memo = used_projections.insert(std::move(previous)).position;
                else {
                    json projected;
                    try {
                        projected = project_external_refs(doc, *plane, json::array({xr["source"]}),
                            &pre, /*strict=*/true, context)["entities"];
                    } catch (...) { /* dangling source: memoize failure, keep last-good entities */ }
                    memo = used_projections.emplace(memo_key, std::move(projected)).first;
                }
            }
            const json& new_ents = memo->second;
            if (!new_ents.is_array() || new_ents.empty()) { xr["stale"] = true; continue; }
            if (std::getenv("CHUDWARE_XREF_DEBUG"))
                std::fprintf(stderr, "[xref] sketch=%s ref=%s plane_o=(%g,%g,%g) n=(%g,%g,%g) new=%s\n",
                             f.value("id", std::string()).c_str(),
                             xr.value("id", std::string()).c_str(),
                             plane->origin.x(), plane->origin.y(), plane->origin.z(),
                             plane->normal.x(), plane->normal.y(), plane->normal.z(),
                             new_ents.dump().c_str());
            reconcile_external_ref_entities(params, xr, new_ents, gen);
            xr["stale"] = false;
        }
    }
    context->projections = std::move(used_projections);
}

// sketch3d external model references: re-resolve every sketch3d feature's
// params.external_refs against the current model and write back last_point/stale.
// v1 targets: vertex -> fixed 3D point (REQUIRED, implemented below). edge/face
// targets are NOT resolved here (gated — see contracts/doc_schema.md §3B); an
// external_ref whose source.kind isn't "vertex" is left stale:true untouched so
// callers get an honest signal instead of a silent no-op.
//
// Resolution target: the FINAL compiled body/bodies of the document (one compile
// serves every ref, mirroring refresh_sketch_external_refs's `pre` convention) —
// NOT the body-as-of-the-sketch3d-feature's position in history. This is a
// documented v1 simplification: a sketch3d authored early in the tree that
// references a vertex from a LATER feature will still resolve (arguably even more
// useful for "chase the final corner"), but it means a self-referential loop
// (sketch3d -> its own downstream sweep -> vertex back on the same sketch3d) is
// not meaningful and isn't guarded against beyond the existing rebuild recursion
// guards elsewhere in this file.
// A sketch3d feature stores its authored fields under "params" (the canonical
// on-disk shape — see add_feature/edit_feature) but may also appear flattened
// (top-level "external_refs") from callers that already normalized it. Return a
// pointer to whichever json array is live, or nullptr if neither is present —
// mirrors sketch_params' params/flat duality without a value-copy (we need to
// MUTATE the array in place).
static json* sketch3d_external_refs_slot(json& f) {
    if (f.contains("params") && f["params"].is_object()) {
        json& p = f["params"];
        if (p.contains("external_refs") && p["external_refs"].is_array())
            return &p["external_refs"];
        return nullptr;
    }
    if (f.contains("external_refs") && f["external_refs"].is_array())
        return &f["external_refs"];
    return nullptr;
}

void refresh_sketch3d_external_refs(json& doc, CompileCache* cache,
                                    ::geom::DisplayQuality quality) {
    if (!doc.contains("features") || !doc["features"].is_array()) return;
    bool any = false;
    for (json& f : doc["features"]) {
        if (!f.is_object() || f.value("type", std::string()) != "sketch3d") continue;
        if (f.value("suppressed", false)) continue;
        json* refs = sketch3d_external_refs_slot(f);
        if (refs && !refs->empty()) { any = true; break; }
    }
    if (!any) return;

    CompileResult pre = compile_document(doc, env_from_doc(doc), cache, quality);
    if (!pre.ok) return;  // retain the last-good external points on a failed history
    if (pre.shapes.empty()) {
        // No body yet (e.g. sketch3d is the very first feature) — every vertex ref
        // goes stale, kept at its last-good point.
        for (json& f : doc["features"]) {
            if (!f.is_object() || f.value("type", std::string()) != "sketch3d") continue;
            json* refs = sketch3d_external_refs_slot(f);
            if (!refs) continue;
            for (json& xr : *refs)
                if (xr.is_object()) xr["stale"] = true;
        }
        return;
    }

    // Concatenate vertex descriptors across every body (a multi-body doc), tagging
    // each with which shape it came from so the resolved centroid always comes back
    // from the right body.
    std::vector<TopoInfo> infos;
    std::vector<int> shape_of;
    double diag = 0.0;
    for (size_t si = 0; si < pre.shapes.size(); ++si) {
        diag = std::max(diag, bbox_diag(pre.shapes[si]));
        std::vector<TopoInfo> vi = describe_vertices(pre.shapes[si]);
        for (TopoInfo& ti : vi) {
            shape_of.push_back(static_cast<int>(si));
            infos.push_back(std::move(ti));
        }
    }
    if (diag <= 0.0) diag = 1.0;

    for (json& f : doc["features"]) {
        if (!f.is_object() || f.value("type", std::string()) != "sketch3d") continue;
        if (f.value("suppressed", false)) continue;
        json* refs = sketch3d_external_refs_slot(f);
        if (!refs) continue;
        for (json& xr : *refs) {
            if (!xr.is_object() || !xr.contains("source") || !xr["source"].is_object()) continue;
            const json& src = xr["source"];
            if (src.value("kind", std::string()) != "vertex" || !src.contains("selector")) {
                xr["stale"] = true;  // edge/face refs: not yet resolved (v1 gap)
                continue;
            }
            std::optional<int> idx = resolve_with_hint_fallback(src["selector"], infos, diag);
            if (!idx) { xr["stale"] = true; continue; }
            const Eigen::Vector3d& c = infos[*idx].centroid;
            xr["last_point"] = json::array({c.x(), c.y(), c.z()});
            xr["stale"] = false;
        }
    }
}

}  // namespace session_detail

// session.py::sketch_project_ref — project a datum plane / planar face / model edge
// into a sketch's (u,v) plane. READ-ONLY (no mutation, no rev bump, no rebuild).
// `ref` is {"datum":"front|top|right"} or {"kind":"face|edge","selector":{...}}.
json doc_sketch_project_ref(const std::string& doc_id, const std::string& sketch_fid,
                            const json& ref) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json& feat = find_sketch_feature(s, sketch_fid);
    chudware::geom::SketchPlane plane = resolve_sketch_plane(s, feat);
    json projected = project_external_refs(s.doc, plane, json::array({ref}),
                                           &sketch_session_compiled(s, sketch_fid));
    if (projected["entities"].empty())
        throw OpError("convert_failed", "sketch_project_ref: nothing projectable",
                      {{"reason", "no entities"}});
    json entity = projected["entities"].front();
    entity.erase("construction");
    return json{{"entity", std::move(entity)},
                {"source", ref.contains("datum") ? ref["datum"].get<std::string>()
                                                 : ref.value("kind", std::string())}};
}

// Read-only batch preview of the shared whole-document external-reference projector.
// Returns all projected entities and per-source counts; sketch_project_ref previews the
// first entity, while sketch_convert inserts the same output with associative ownership.
json doc_sketch_project_entities(const std::string& doc_id, const std::string& sketch_fid,
                                 const json& refs) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json& feat = find_sketch_feature(s, sketch_fid);
    chudware::geom::SketchPlane plane = resolve_sketch_plane(s, feat);

    if (!refs.is_array() || refs.empty())
        throw OpError("invalid_op",
                      "sketch_project_entities: 'refs' must be a non-empty list of ref objects",
                      {{"reason", "bad refs"}});

    json res = project_external_refs(s.doc, plane, refs, &sketch_session_compiled(s, sketch_fid));
    res["ok"] = true;
    res["plane_frame"] = plane_frame(plane);
    return res;
}

// ============================================================ sketch3d RPCs
// 3D free-space sketch (feature type "sketch3d", doc_schema §3B). Both RPCs are
// STATELESS — they solve from the persisted feature params on every call (no
// active-sketch session state; sketch3d has no plane/region machinery). The GUI
// commits a drag by sending doc_apply_ops edit_feature with the full solved
// entities array (contract: contracts/sketch3d_gui_contract.md).

namespace {

// Locate a "sketch3d" feature by id (throws on missing / wrong type).
json& find_sketch3d_feature(Session& s, const std::string& fid) {
    if (s.doc.contains("features") && s.doc["features"].is_array())
        for (json& f : s.doc["features"])
            if (f.is_object() && f.value("id", std::string()) == fid) {
                if (f.value("type", std::string()) != "sketch3d")
                    throw OpError("invalid_op", "feature '" + fid + "' is not a sketch3d",
                                  {{"reason", "not a sketch3d"}});
                return f;
            }
    throw OpError("invalid_op", "no sketch3d feature '" + fid + "'",
                  {{"reason", "unknown sketch3d"}});
}

// The {entities, constraints} dict solve_sketch3d takes, from either the host
// canonical shape (params.entities) or the flat fallback. Also grounds resolved
// external_refs as fixed construction points + implicit fix constraints
// — same injection compile_document's sketch3d branch does, kept in sync here so
// sketch3d_health/sketch3d_drag see the exact same solve.
json sketch3d_solver_input(const json& feat) {
    const json& p = sketch_params(feat);  // same params/flat duality as 2D
    json sk;
    sk["entities"] = p.contains("entities") ? p["entities"] : json::array();
    sk["constraints"] = p.contains("constraints") ? p["constraints"] : json::array();
    const json& refs = p.contains("external_refs") ? p["external_refs"] : json();
    if (refs.is_array())
        for (const json& xr : refs) {
            if (!xr.is_object()) continue;
            const std::string rid = xr.value("id", std::string());
            if (rid.empty() || !xr.contains("last_point") || !xr["last_point"].is_array() ||
                xr["last_point"].size() < 3)
                continue;
            sk["entities"].push_back(json{{"id", rid}, {"type", "point"},
                                          {"p", xr["last_point"]}, {"construction", true}});
            sk["constraints"].push_back(json{{"id", "__extref_fix_" + rid},
                                             {"type", "fix"}, {"refs", json::array({rid})}});
        }
    return sk;
}

}  // namespace

json doc_sketch3d_health(const std::string& doc_id, const std::string& sketch_fid) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json& feat = find_sketch3d_feature(s, sketch_fid);
    json env = env_from_doc(s.doc);
    json sk = sketch3d_solver_input(feat);

    chudware::sketch3d::Sketch3DSolution sol = chudware::sketch3d::solve_sketch3d(sk, env);

    json statuses = json::object();
    for (const auto& kv : sol.statuses) statuses[kv.first] = kv.second;
    json redundant = json::array(), conflicting = json::array();
    for (const auto& t : sol.redundant) redundant.push_back(t);
    for (const auto& t : sol.conflicting) conflicting.push_back(t);

    json free_vars = json::array();
    for (const auto& fv : chudware::sketch3d::free_variables3(sk, env))
        free_vars.push_back({{"entity", fv.entity}, {"param", fv.param}, {"var", fv.var}});

    // Wire-chain report: how the solved entities connect (the same chains the
    // compiler hands a sweep as spine/guide, in the same deterministic order).
    json wires = json::array();
    for (const TopoDS_Wire& w : chudware::geom::wires_from_sketch3d(sol.entities)) {
        int n_edges = 0;
        for (TopExp_Explorer ex(w, TopAbs_EDGE); ex.More(); ex.Next()) ++n_edges;
        wires.push_back({{"closed", static_cast<bool>(w.Closed())}, {"n_edges", n_edges}});
    }

    std::string status = "under";
    if (!sol.conflicting.empty() || !sol.converged) status = "over";
    else if (sol.dof == 0) status = "full";

    // Which independent constraints each conflicting constraint contradicts.
    json conflicts_with = json::object();
    for (const auto& entry : sol.dependency_partners) {
        if (std::find(sol.conflicting.begin(), sol.conflicting.end(), entry.first) ==
            sol.conflicting.end())
            continue;
        conflicts_with[entry.first] = entry.second;
    }

    json out = json{{"ok", true},
                    {"status", status},
                    {"dof", sol.dof},
                    {"converged", sol.converged},
                    {"skipped_constraints", skipped_constraints_json(sol.skipped, sk["constraints"])},
                    {"statuses", statuses},
                    {"redundant", redundant},
                    {"conflicting", conflicting},
                    {"conflicts_with", conflicts_with},
                    {"free", free_vars},
                    {"entities", sketch_entity_array(sol.entities, sk)},
                    {"wires", wires}};
    // The same text the compile error carries; present only when the solve failed.
    if (!sol.converged) out["nonconvergence_reason"] = chudware::sketch3d::nonconvergence_reason(sk, sol);
    return out;
}

json doc_sketch3d_drag(const std::string& doc_id, const std::string& sketch_fid,
                       const std::string& handle, const json& xyz, const json& targets) {
    DocLock lk;
    Session& s = require_session(doc_id);
    json& feat = find_sketch3d_feature(s, sketch_fid);
    json env = env_from_doc(s.doc);
    json sk = sketch3d_solver_input(feat);

    // Stateless: a cold solve supplies the warm-start state for this drag step.
    // (Authored coords ARE the last committed positions — doc_schema §3.4 —
    // so the cold solve is already at/near the on-screen configuration.)
    chudware::sketch3d::Sketch3DSolution base = chudware::sketch3d::solve_sketch3d(sk, env);

    Eigen::Vector3d target(0, 0, 0);
    if (xyz.is_array() && xyz.size() >= 3)
        target = Eigen::Vector3d(xyz[0].get<double>(), xyz[1].get<double>(),
                                 xyz[2].get<double>());
    json res = chudware::sketch3d::drag3(base.state, handle, target, sk, env,
                                      targets.is_null() ? json() : targets);

    json entities = res.contains("entities") ? sketch_entity_array(res["entities"], sk)
                                             : json::array();

    if (res.is_object() && res.contains("ok") && !res["ok"].get<bool>()) {
        // Failed/empty drag: keep the frozen entities so the host overlay is
        // preserved (same never-wipe rule as the 2D sketch_drag).
        return json{{"ok", false},
                    {"error", res.contains("error") && !res["error"].is_null()
                                  ? res["error"] : json("drag target did not resolve")},
                    {"rejected_handles", res.contains("rejected_handles")
                                             ? res["rejected_handles"] : json::array()},
                    {"entities", entities},
                    {"skipped_constraints", skipped_constraints_json(base.skipped, sk["constraints"])},
                    {"statuses", res.contains("statuses") ? res["statuses"] : json::object()}};
    }

    return json{{"ok", true},
                {"entities", entities},
                {"skipped_constraints", skipped_constraints_json(base.skipped, sk["constraints"])},
                {"statuses", res.contains("statuses") ? res["statuses"] : json::object()},
                {"rejected_handles", res.contains("rejected_handles")
                                         ? res["rejected_handles"] : json::array()},
                {"converged", res.value("converged", true)},
                {"budget_exceeded", res.value("budget_exceeded", false)}};
}

}  // namespace chudware::doc

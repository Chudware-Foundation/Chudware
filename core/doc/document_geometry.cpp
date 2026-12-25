// Sketch and datum features, profile resolution and selectors.

#include "doc/document.h"
#include "doc/document_internal.h"

#include "doc/formats.h"
#include "doc/picks.h"
#include "doc/scad.h"
#include "doc/selectors.h"
#include "geom/booleans.h"
#include "geom/curves.h"
#include "geom/face_normal.h"
#include "geom/profile.h"
#include "geom/profile3d.h"
#include "geom/transform.h"
#include "sketch/sketch.h"
#include "util/expr.h"

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepClass_FaceClassifier.hxx>
#include <BRepExtrema_DistShapeShape.hxx>
#include <BRepGProp.hxx>
#include <BRepTools_WireExplorer.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <Eigen/Dense>
#include <GProp_GProps.hxx>
#include <GeomAPI_ProjectPointOnCurve.hxx>
#include <GeomAPI_ProjectPointOnSurf.hxx>
#include <GeomAbs_CurveType.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <GeomLProp_SLProps.hxx>
#include <Geom_Curve.hxx>
#include <Geom_Surface.hxx>
#include <Precision.hxx>
#include <TopAbs.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Vertex.hxx>
#include <gp_Ax1.hxx>
#include <gp_Dir.hxx>
#include <gp_Pln.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace chudware::doc::document_detail {

// A closed sweep path has no natural start: SolidWorks sweeps from wherever the profile sits
// on the loop. The path wire starts at its first sketch vertex, so a profile on the loop
// elsewhere is moved to the start by restarting the loop at the point nearest to it,
// splitting that edge there. Returns the wire unchanged when it is open, the profile is
// off the loop, or the profile already sits at the start.
TopoDS_Wire start_closed_path_at(const TopoDS_Wire& wire, const gp_Pnt& p, double tol) {
    std::vector<TopoDS_Edge> edges;
    for (BRepTools_WireExplorer ex(wire); ex.More(); ex.Next()) edges.push_back(ex.Current());
    if (edges.size() < 1) return wire;
    TopoDS_Vertex v0, v1;
    TopExp::Vertices(wire, v0, v1);
    if (v0.IsNull() || v1.IsNull() ||
        BRep_Tool::Pnt(v0).Distance(BRep_Tool::Pnt(v1)) > tol)
        return wire;  // open path
    size_t best = edges.size();
    double best_d = tol, best_u = 0.0;
    for (size_t i = 0; i < edges.size(); ++i) {
        double f = 0.0, l = 0.0;
        Handle(Geom_Curve) c = BRep_Tool::Curve(edges[i], f, l);
        if (c.IsNull()) continue;
        GeomAPI_ProjectPointOnCurve proj(p, c, f, l);
        if (proj.NbPoints() > 0 && proj.LowerDistance() <= best_d) {
            best_d = proj.LowerDistance();
            best_u = proj.LowerDistanceParameter();
            best = i;
        }
    }
    if (best == edges.size()) return wire;  // the profile is not on the loop
    double f = 0.0, l = 0.0;
    Handle(Geom_Curve) c = BRep_Tool::Curve(edges[best], f, l);
    const bool fwd = edges[best].Orientation() != TopAbs_REVERSED;
    const double span = std::abs(l - f);
    // Already at a vertex: start the loop at the edge leaving it.
    const bool at_first = std::abs(best_u - (fwd ? f : l)) < 1e-9 * (1.0 + span);
    const bool at_last = std::abs(best_u - (fwd ? l : f)) < 1e-9 * (1.0 + span);
    std::vector<TopoDS_Edge> order;
    auto piece = [&](double a, double b) {
        TopoDS_Edge e = BRepBuilderAPI_MakeEdge(c, a, b).Edge();
        if (!fwd) e.Reverse();
        return e;
    };
    const size_t n = edges.size();
    if (at_first || at_last) {
        const size_t s0 = at_first ? best : (best + 1) % n;
        if (s0 == 0) return wire;
        for (size_t k = 0; k < n; ++k) order.push_back(edges[(s0 + k) % n]);
    } else {
        // In travel order the edge runs from (fwd ? f : l) to (fwd ? l : f).
        order.push_back(fwd ? piece(best_u, l) : piece(f, best_u));
        for (size_t k = 1; k < n; ++k) order.push_back(edges[(best + k) % n]);
        order.push_back(fwd ? piece(f, best_u) : piece(best_u, l));
    }
    BRepBuilderAPI_MakeWire mw;
    for (const TopoDS_Edge& e : order) {
        mw.Add(e);
        if (!mw.IsDone()) return wire;
    }
    return mw.Wire();
}

// A numeric param that may be (a) a raw number, (b) a string expression, or (c) the
// CANONICAL dim object {"value": <num>, "expr": <string|null>} the host sends for
// every dimensioned param (radius/length/diameter/angle/depth/count/spacing...).
// Mirrors the Python ctx.dim resolve contract: prefer a non-empty expr (evaluated
// against env), else the numeric value. Throws on a bad expression / wrong shape —
// the per-feature try/catch turns that into an error status.
double num_or_expr(const json& v, const EnvMap& env) {
    if (v.is_number()) return v.get<double>();
    if (v.is_string()) return chudware::util::evaluate(v.get<std::string>(), env);
    if (v.is_object()) {
        auto e = v.find("expr");
        if (e != v.end() && e->is_string() && !e->get<std::string>().empty())
            return chudware::util::evaluate(e->get<std::string>(), env);
        auto val = v.find("value");
        if (val != v.end() && val->is_number()) return val->get<double>();
        throw std::runtime_error("dim object has neither a usable 'expr' nor numeric 'value'");
    }
    throw std::runtime_error("param is neither a number, expression, nor a dim object");
}

// Replace expressions in every geometry query's `near` point with their values, so a
// position pick follows the variables that move the geometry it names.
void resolve_near_exprs(json& value, const EnvMap& env) {
    if (value.is_array()) {
        for (json& item : value) resolve_near_exprs(item, env);
        return;
    }
    if (!value.is_object()) return;
    const bool query = is_geom_query(value);
    for (auto it = value.begin(); it != value.end(); ++it) {
        if (!query || it.key() != "near" || !it->is_array()) {
            resolve_near_exprs(*it, env);
            continue;
        }
        for (json& coord : *it) {
            if (coord.is_number()) continue;
            try {
                coord = num_or_expr(coord, env);
            } catch (const std::exception& e) {
                throw std::runtime_error("geom query: 'near' coordinate " + coord.dump() + ": " +
                                         e.what());
            }
        }
    }
}

// Optional [x,y,z] -> Eigen::Vector3d. Returns nullopt when the key is absent or
// not a 3-array (caller supplies a default direction).
std::optional<Eigen::Vector3d> opt_vec3(const json& feat, const char* key) {
    auto it = feat.find(key);
    if (it == feat.end() || !it->is_array() || it->size() != 3) return std::nullopt;
    return Eigen::Vector3d((*it)[0].get<double>(), (*it)[1].get<double>(),
                           (*it)[2].get<double>());
}

// The same, where each component may also be an expression or a dim object.
std::optional<Eigen::Vector3d> opt_vec3(const json& feat, const char* key, const EnvMap& env) {
    auto it = feat.find(key);
    if (it == feat.end() || !it->is_array() || it->size() != 3) return std::nullopt;
    return Eigen::Vector3d(num_or_expr((*it)[0], env), num_or_expr((*it)[1], env),
                           num_or_expr((*it)[2], env));
}

// Required [x,y,z] -> Eigen::Vector3d. Throws (-> error status) when missing/malformed.
Eigen::Vector3d req_vec3(const json& feat, const char* key) {
    auto v = opt_vec3(feat, key);
    if (!v) throw std::runtime_error(std::string("missing/invalid vec3 param '") + key + "'");
    return *v;
}

// Map a plane name to a SketchPlane factory. Defaults to top() for an unknown/absent
// name (forward-tolerant), matching the most natural work plane.
chudware::geom::SketchPlane plane_from_name(const std::string& name) {
    if (name == "front") return chudware::geom::SketchPlane::front();
    if (name == "right") return chudware::geom::SketchPlane::right();
    return chudware::geom::SketchPlane::top();  // "top" or anything else
}

// Look up a referenced feature result by id, requiring it be a SOLID body. Throws a
// descriptive error (consumed by the per-feature try/catch) when the id is missing
// or refers to a sketch rather than a body.
const TopoDS_Shape& require_solid(const FeatureResultMap& results, const std::string& ref_id,
                                  const char* slot) {
    auto it = results.find(ref_id);
    if (it == results.end())
        throw std::runtime_error(std::string("ref '") + slot + "' -> '" + ref_id +
                                 "' not found");
    if (!std::holds_alternative<SolidResult>(*it->second))
        throw std::runtime_error(std::string("ref '") + slot + "' -> '" + ref_id +
                                 "' is a sketch, not a solid body");
    const TopoDS_Shape& s = std::get<SolidResult>(*it->second).shape;
    // Bug N1 (defensive) — a body that compiled to a NULL shape must not be handed to a
    // downstream kernel op (face/edge resolvers and OCCT booleans dereference the
    // TShape; a null one is a likely access-violation source). Fail loudly instead.
    if (s.IsNull())
        throw std::runtime_error(std::string("ref '") + slot + "' -> '" + ref_id +
                                 "' is an empty (null) body");
    return s;
}

// Look up a referenced SKETCH result by id (for extrude/revolve profiles). Throws
// when missing or it refers to a solid body rather than a sketch.
const SketchResult& require_sketch(const FeatureResultMap& results, const std::string& ref_id,
                                   const char* slot) {
    auto it = results.find(ref_id);
    if (it == results.end())
        throw std::runtime_error(std::string("profile '") + slot + "' -> '" + ref_id +
                                 "' not found");
    if (!std::holds_alternative<SketchResult>(*it->second))
        throw std::runtime_error(std::string("profile '") + slot + "' -> '" + ref_id +
                                 "' is a solid body, not a sketch");
    return std::get<SketchResult>(*it->second);
}

// Pick ONE wire chain out of a Sketch3DResult for a sweep path/guide ref. A plain
// feature-id ref takes the single chain (and rejects an ambiguous multi-chain
// sketch loudly); {"feature":fid,"wire":k} selects chain k explicitly. `what` is
// "path"/"guide" for the error text.
static TopoDS_Wire sketch3d_ref_wire(const Sketch3DResult& s3, const json& ref,
                              const char* what) {
    if (s3.wires.empty())
        throw std::runtime_error(std::string("sweep: ") + what +
                                 " sketch3d produced no wire — its non-construction "
                                 "entities do not form any connected chain");
    int widx = -1;
    if (ref.is_object() && ref.contains("wire") && ref["wire"].is_number_integer())
        widx = ref["wire"].get<int>();
    if (widx < 0) {
        if (s3.wires.size() == 1) return s3.wires.front();
        throw std::runtime_error(std::string("sweep: ") + what + " sketch3d has " +
                                 std::to_string(s3.wires.size()) +
                                 " wire chains — pick one with "
                                 "{\"feature\":\"<fid>\",\"wire\":<k>}");
    }
    if (widx >= static_cast<int>(s3.wires.size()))
        throw std::runtime_error(std::string("sweep: ") + what + " sketch3d wire index " +
                                 std::to_string(widx) + " out of range (has " +
                                 std::to_string(s3.wires.size()) + " chains)");
    return s3.wires[widx];
}

// Read a string field, with a default for an absent key. Throws if present but not a
// string (a malformed feature dict -> error status).
std::string str_field(const json& feat, const char* key, const std::string& dflt) {
    auto it = feat.find(key);
    if (it == feat.end()) return dflt;
    if (!it->is_string())
        throw std::runtime_error(std::string("field '") + key + "' must be a string");
    return it->get<std::string>();
}

// Required string ref id. Throws when absent/non-string.
std::string req_str(const json& feat, const char* key) {
    auto it = feat.find(key);
    if (it == feat.end() || !it->is_string())
        throw std::runtime_error(std::string("missing string ref '") + key + "'");
    return it->get<std::string>();
}

// A reserved axis datum ("axis.x/y/z", or {"kind":"datum","feature":"axis.z"}) ->
// (point on axis, unit direction). nullopt for anything else (a topology selector
// axis is not yet supported here). All reserved axes pass through the world origin
// (engine/doc/features/datum.py reserved_datums), Z-up.
std::optional<std::pair<Eigen::Vector3d, Eigen::Vector3d>> axis_from_datum(const json& ref) {
    std::string name;
    if (ref.is_string()) {
        name = ref.get<std::string>();
    } else if (ref.is_object() && ref.value("kind", std::string()) == "datum" &&
               ref.contains("feature") && ref["feature"].is_string()) {
        name = ref["feature"].get<std::string>();
    } else {
        return std::nullopt;
    }
    const Eigen::Vector3d o(0, 0, 0);
    if (name == "axis.x") return std::make_pair(o, Eigen::Vector3d(1, 0, 0));
    if (name == "axis.y") return std::make_pair(o, Eigen::Vector3d(0, 1, 0));
    if (name == "axis.z") return std::make_pair(o, Eigen::Vector3d(0, 0, 1));
    return std::nullopt;
}

// An EXPLICIT axis spec: an object that carries a direction vector under `axis:[x,y,z]`
// (and an optional through-point under `centroid`/`point`/`origin`, default origin).
// Small local models, asked for a revolve/pattern axis, routinely hand us the axis
// geometry directly but wrap it in an invented `kind` (e.g. {"kind":"axis",...} or an
// edge-selector with a bogus `surf`) instead of the documented datum ref. The geometry
// is unambiguous, so we accept it -> (point, unit dir). nullopt if there is no usable
// 3-vector direction, OR if a through-point key is present but is not exactly three
// numbers: that is a mistake (a 2-D point, a stringified vector), and quietly falling back
// to the origin would revolve/pattern about the wrong line. (validate.cpp refuses the same
// shapes up front with a teaching error; this keeps a saved doc from guessing.) A reserved
// datum is handled by axis_from_datum first. The reserved datums are unsigned (axis.x = +X),
// so a negative cardinal travels as {"axis":[-1,0,0]}.
std::optional<std::pair<Eigen::Vector3d, Eigen::Vector3d>> axis_from_explicit(const json& ref) {
    if (!ref.is_object()) return std::nullopt;
    auto dir = opt_vec3(ref, "axis");
    if (!dir || !(dir->norm() > 1e-9)) return std::nullopt;
    Eigen::Vector3d pt(0, 0, 0);
    for (const char* k : {"centroid", "point", "origin"}) {
        const auto it = ref.find(k);
        if (it == ref.end() || it->is_null()) continue;
        if (!it->is_array() || it->size() != 3 || !(*it)[0].is_number() ||
            !(*it)[1].is_number() || !(*it)[2].is_number())
            return std::nullopt;
        pt = Eigen::Vector3d((*it)[0].get<double>(), (*it)[1].get<double>(),
                             (*it)[2].get<double>());
        break;
    }
    return std::make_pair(pt, dir->normalized());
}

// A reserved plane datum ("plane.top/front/right" or the bare "top"/"front"/"right",
// or {"kind":"datum","feature":"plane.top"}) -> (point, normal), reusing the
// SketchPlane frames so the signs match the rest of the C++ (top=+Z, front=-Y,
// right=+X). nullopt for anything else (a face-selector plane is handled separately).
std::optional<std::pair<Eigen::Vector3d, Eigen::Vector3d>> plane_pt_normal_from_datum( const json& ref) {
    std::string name;
    if (ref.is_string()) {
        name = ref.get<std::string>();
    } else if (ref.is_object() && ref.value("kind", std::string()) == "datum" &&
               ref.contains("feature") && ref["feature"].is_string()) {
        name = ref["feature"].get<std::string>();
    } else {
        return std::nullopt;
    }
    if (name.rfind("plane.", 0) == 0) name = name.substr(6);
    if (name != "top" && name != "front" && name != "right") return std::nullopt;
    chudware::geom::SketchPlane p = plane_from_name(name);
    return std::make_pair(p.origin, p.normal);
}

// Extract the owning feature id from a body/region selector entry or a bare id
// string. A canonical body selector is {"kind":"body","owner_feature":"fN"}; a
// region selector carries "sketch"; the simplified model passes a bare id string.
std::string selector_owner_id(const json& sel) {
    if (sel.is_string()) return sel.get<std::string>();
    if (sel.is_object()) {
        if (sel.contains("owner_feature") && sel["owner_feature"].is_string())
            return sel["owner_feature"].get<std::string>();
        if (sel.contains("sketch") && sel["sketch"].is_string())
            return sel["sketch"].get<std::string>();
        // A {kind:"path",feature:fid} ref (sweep/loft path picked from the tree or
        // the viewport curve picker) names the owning sketch / curve feature.
        if (sel.contains("feature") && sel["feature"].is_string())
            return sel["feature"].get<std::string>();
    }
    return std::string();
}

// Owning sketch feature id from a (possibly already-normalized) profile ref:
// bare string, region object, or list of either. Empty if unresolvable.
std::string profile_sketch_id(const json& profile) {
    if (profile.is_string()) return profile.get<std::string>();
    if (profile.is_object()) return selector_owner_id(profile);
    if (profile.is_array()) {
        for (const json& s : profile) {
            std::string id = s.is_string() ? s.get<std::string>() : selector_owner_id(s);
            if (!id.empty()) return id;
        }
    }
    return std::string();
}

// True when a profile or section ref (or any entry of its list) names a face of the model,
// as a {"kind":"face"} selector or a geometry query, instead of a sketch.
bool picks_model_face(const json& ref) {
    if (ref.is_array()) return std::any_of(ref.begin(), ref.end(), picks_model_face);
    return ref.is_object() && (ref.value("kind", std::string()) == "face" ||
                               chudware::doc::is_geom_query(ref));
}

// Face surface-area (mm^2) for stable region ordering (matches doc_sketch_regions'
// area from BRepGProp::SurfaceProperties).
static double face_surface_area(const TopoDS_Face& f) {
    GProp_GProps props;
    BRepGProp::SurfaceProperties(f, props);
    return props.Mass();
}

// Project a face's area-centroid into the sketch plane's (u,v) frame — same frame
// doc_sketch_regions stamps on region descriptors (session_sketch.cpp::reg_face_descriptor).
static Eigen::Vector2d face_uv_centroid(const TopoDS_Face& f,
                                 const chudware::geom::SketchPlane& plane) {
    GProp_GProps props;
    BRepGProp::SurfaceProperties(f, props);
    gp_Pnt cm = props.CentreOfMass();
    Eigen::Vector3d diff(cm.X() - plane.origin.x(), cm.Y() - plane.origin.y(),
                         cm.Z() - plane.origin.z());
    return Eigen::Vector2d(diff.dot(plane.uAxis), diff.dot(plane.vAxis));
}

// Resolve a feature's `profile` ref to the planar faces that should be extruded /
// revolved / swept / sheetmetal-base-flanged / surfaced. Shared by every consumer
// that previously did `req_str(profile) + require_sketch + src.faces`.
//
// Semantics (backward-compatible with the simplified string model):
//   - bare string sketch id, OR region selector(s) WITHOUT index/centroid/hint_index
//     => ALL material faces of the sketch (even-odd outer regions WITH holes —
//        concentric circles become one washer face).
//   - region selector(s) carrying ONLY hint_index (the seed cad_doc_tools.py injects
//     for "extrude this sketch") => hint_index addresses CONNECTED MATERIAL REGIONS
//     (geom::connected_material_regions): 0 is the sketch's WHOLE material profile
//     (so the injected default keeps meaning "the whole sketch" and never silently
//     drops a region), k>0 narrows to connected region k, and an out-of-range k is
//     its OWN error naming the sketch and the region count. See the guard comment
//     below for the live run that made this load-bearing.
//   - region selector(s) carrying centroid (prefer) and/or index:
//       * centroid present => pick the material face whose (u,v) centroid is
//         nearest the requested centroid (robust vs. reordering).
//       * else index => order material faces the same way doc_sketch_regions
//         orders regions (by centroid u then v) and take that index among the
//         material faces. The GUI region picker emits material-region indices
//         for profile wells (void/hole regions are not selectable as profiles).
//         NB `index` addresses the per-LOOP doc_sketch_regions space (so a washer's
//         void inner disc stays addressable); `hint_index` addresses the coarser
//         connected-material-region space the agent readback narrates.
//   Multiple selectors union their matched faces (de-duplicated by row index).
std::vector<TopoDS_Face> resolve_profile_faces(const FeatureResultMap& results, const json& feat) {
    auto it = feat.find("profile");
    if (it == feat.end())
        throw std::runtime_error("missing string ref 'profile'");
    const json& profile = *it;

    // Collect region selector objects (or invent a whole-sketch one from a bare id).
    std::vector<json> sels;
    std::string sketch_id;
    if (profile.is_string()) {
        sketch_id = profile.get<std::string>();
        sels.push_back(json{{"kind", "region"}, {"sketch", sketch_id}});
    } else if (profile.is_object()) {
        sels.push_back(profile);
        sketch_id = selector_owner_id(profile);
    } else if (profile.is_array()) {
        for (const json& s : profile) {
            if (s.is_string()) {
                if (sketch_id.empty()) sketch_id = s.get<std::string>();
                sels.push_back(json{{"kind", "region"}, {"sketch", s.get<std::string>()}});
            } else if (s.is_object()) {
                sels.push_back(s);
                if (sketch_id.empty()) sketch_id = selector_owner_id(s);
            }
        }
    }
    if (sketch_id.empty())
        throw std::runtime_error("missing string ref 'profile'");

    // All selectors must name the same sketch (multi-sketch profiles not supported).
    for (const json& s : sels) {
        const std::string sid = selector_owner_id(s);
        if (!sid.empty() && sid != sketch_id)
            throw std::runtime_error("profile: multi-sketch region picks are not supported");
    }

    const SketchResult& src = require_sketch(results, sketch_id, sketch_id.c_str());
    if (src.faces.empty())
        throw std::runtime_error("profile sketch has no closed face");

    // Does ANY selector carry a region target (index and/or centroid)?
    bool any_targeted = false;
    for (const json& s : sels) {
        if (!s.is_object()) continue;
        if (s.contains("index") && !s["index"].is_null()) { any_targeted = true; break; }
        if (s.contains("centroid") && s["centroid"].is_array() && s["centroid"].size() >= 2)
            { any_targeted = true; break; }
    }
    if (!any_targeted) {
        // Untargeted, or targeted ONLY by hint_index. `hint_index` is the seed the tool
        // layer injects for a plain "extrude this sketch" (cad_doc_tools.py), so index 0
        // must keep meaning the sketch's WHOLE material profile — every material face,
        // with holes already nested by faces_from_solved_sketch.
        //
        // A NON-ZERO hint is a real request for the k-th CONNECTED material region, and
        // an out-of-range hint gets its OWN error. Live run run-42508173312214
        // ("lexus_f_keychain"): the sketch readback narrated "3 material regions" for
        // three OVERLAPPING rectangles (three closed LOOPS, one connected region), the
        // model dutifully asked for regions 1 and 2, hint_index was silently IGNORED
        // here, and both re-extruded the whole 264 mm^2 union into the body it was
        // already fused into — surfacing as "extrude boss added no material" with a
        // fabricated plane.top diagnosis. Whatever region count the readback reports,
        // hint_index 0..N-1 must each resolve, and N.. must say exactly why it cannot.
        std::vector<int> hints;
        for (const json& s : sels)
            if (s.is_object() && s.contains("hint_index") && s["hint_index"].is_number())
                hints.push_back(static_cast<int>(s["hint_index"].get<double>()));
        bool only_zero = true;
        for (int h : hints)
            if (h != 0) { only_zero = false; break; }
        if (hints.empty() || only_zero) return src.faces;  // whole material profile

        std::vector<std::vector<TopoDS_Face>> groups =
            chudware::geom::connected_material_regions(src.entities, src.plane);
        const int n_regions = static_cast<int>(groups.size());
        std::vector<TopoDS_Face> out;
        std::set<int> taken_group;
        for (int h : hints) {
            if (h < 0 || h >= n_regions) {
                std::string msg =
                    "profile: sketch \"" + sketch_id + "\" has " +
                    std::to_string(n_regions) + " connected material region" +
                    (n_regions == 1 ? "" : "s") + ", addressable as hint_index 0" +
                    (n_regions == 1 ? "" : ".." + std::to_string(n_regions - 1)) +
                    " — hint_index " + std::to_string(h) + " does not exist.";
                if (n_regions == 1)
                    msg += " Closed loops that OVERLAP or TOUCH form ONE material region "
                           "and the extrude already unions them, so there is no second "
                           "region left to add: hint_index 0 is the whole profile. To add "
                           "material elsewhere, sketch a profile that does not overlap "
                           "this one.";
                else
                    msg += " hint_index 0 is the whole profile; 1.." +
                           std::to_string(n_regions - 1) +
                           " each narrow to one connected region.";
                throw std::runtime_error(msg);
            }
            if (h == 0) {  // the whole profile, unioned with any narrowed picks
                for (const TopoDS_Face& f : src.faces) out.push_back(f);
                continue;
            }
            if (!taken_group.insert(h).second) continue;  // de-dup repeated picks
            for (const TopoDS_Face& f : groups[static_cast<size_t>(h)])
                out.push_back(f);
        }
        if (out.empty()) return src.faces;
        return out;
    }

    // Targeted pick: build the FULL region face list (material + void), matching
    // doc_sketch_regions so index/centroid can address the inner disc of a washer.
    std::vector<TopoDS_Face> all_faces =
        chudware::geom::all_region_faces_from_solved_sketch(src.entities, src.plane);
    if (all_faces.empty())
        throw std::runtime_error("profile sketch has no closed face");

    // Build (uv_centroid, area, face, uv bbox) rows, sorted by (u, v) — same order as
    // doc_sketch_regions (session_sketch.cpp) so `index` matches the GUI.
    struct FaceRow {
        Eigen::Vector2d uv;
        double area;
        TopoDS_Face face;
        Eigen::Vector2d lo, hi;  // (u,v) bounding box of the face
    };
    std::vector<FaceRow> rows;
    rows.reserve(all_faces.size());
    for (const TopoDS_Face& f : all_faces) {
        FaceRow r;
        r.face = f;
        r.uv = face_uv_centroid(f, src.plane);
        r.area = face_surface_area(f);
        r.lo = r.hi = r.uv;
        Bnd_Box box;
        BRepBndLib::Add(f, box, Standard_False);
        if (!box.IsVoid()) {
            double x0, y0, z0, x1, y1, z1;
            box.Get(x0, y0, z0, x1, y1, z1);
            for (int k = 0; k < 8; ++k) {  // project the 3D box corners into (u,v): conservative
                const Eigen::Vector3d d(((k & 1) ? x1 : x0) - src.plane.origin.x(),
                                        ((k & 2) ? y1 : y0) - src.plane.origin.y(),
                                        ((k & 4) ? z1 : z0) - src.plane.origin.z());
                const Eigen::Vector2d p(d.dot(src.plane.uAxis), d.dot(src.plane.vAxis));
                r.lo = r.lo.cwiseMin(p);
                r.hi = r.hi.cwiseMax(p);
            }
        }
        rows.push_back(std::move(r));
    }
    std::sort(rows.begin(), rows.end(), [](const FaceRow& a, const FaceRow& b) {
        if (a.uv.x() != b.uv.x()) return a.uv.x() < b.uv.x();
        if (a.uv.y() != b.uv.y()) return a.uv.y() < b.uv.y();
        // Stable when centroids coincide (concentric): smaller area first so the
        // inner disc gets a lower index than the washer when both share a center.
        return a.area < b.area;
    });

    std::vector<TopoDS_Face> out;
    std::vector<bool> taken(rows.size(), false);
    auto take = [&](size_t i) {
        if (i >= rows.size() || taken[i]) return;
        taken[i] = true;
        out.push_back(rows[i].face);
    };

    // A centroid pick that no longer lands on its region is an ERROR, never a silent
    // snap to the nearest survivor. Live 2026-10-10 6-axis run (forearm_lower, sketch
    // f63 / cut f64): an edit_feature replaced six slots' coincident relations with
    // `fix` only, four slots reopened by their 2.9e-5 mm authored rounding gaps, and the
    // six centroid picks snapped onto the two surviving slots (de-duplicated below) —
    // the cut lost 4 of 6 slots with ok:true. Every centroid pick must (a) lie inside
    // the (u,v) box of the region it resolves to (grown by a margin for hand-rounded
    // centroids), and (b) not share its region with a pick that points elsewhere.
    auto num = [](double v) {
        std::ostringstream os;
        os.precision(6);
        os << v;
        return os.str();
    };
    auto pt = [&](double u, double v) { return "[" + num(u) + ", " + num(v) + "]"; };
    const std::string region_count =
        "The sketch now has " + std::to_string(src.faces.size()) + " material region" +
        (src.faces.size() == 1 ? "" : "s") + " (" + std::to_string(rows.size()) +
        " closed loop region" + (rows.size() == 1 ? "" : "s") + ").";
    std::vector<int> taker(rows.size(), -1);           // selector index that took the row
    std::vector<Eigen::Vector2d> taker_at(rows.size());  // ...and the centroid it asked for

    for (size_t si = 0; si < sels.size(); ++si) {
        const json& s = sels[si];
        if (!s.is_object()) continue;
        // Prefer centroid when present (more robust than index).
        if (s.contains("centroid") && s["centroid"].is_array() && s["centroid"].size() >= 2) {
            const double cu = s["centroid"][0].get<double>();
            const double cv = s["centroid"][1].get<double>();
            // Nearest face centroid. When several faces share a centroid (concentric
            // circles both report centre (0,0)), prefer the face with the larger outer
            // extent so the default agent/guide pick {"centroid":[0,0],"hint_index":0}
            // resolves to the washer (material), not the void inner disc. An explicit index still
            // addresses the inner disc. hint_index is only a seed; a strictly closer
            // face still wins.
            const bool has_hint = s.contains("hint_index") && s["hint_index"].is_number();
            // Ties (concentric regions) go to the region with the larger OUTER extent: the
            // washer/tube wall encloses its bore, while the bore can have the larger area
            // (a thin-walled tube's bore disc outweighs its wall).
            auto extent = [&](size_t i) { return (rows[i].hi - rows[i].lo).squaredNorm(); };
            int best = -1;
            double best_d2 = 0.0;
            double best_area = 0.0;
            double best_ext = 0.0;
            if (has_hint) {
                int hi = static_cast<int>(s["hint_index"].get<double>());
                if (hi >= 0 && hi < static_cast<int>(rows.size())) {
                    best = hi;
                    double du = rows[static_cast<size_t>(hi)].uv.x() - cu;
                    double dv = rows[static_cast<size_t>(hi)].uv.y() - cv;
                    best_d2 = du * du + dv * dv;
                    best_area = rows[static_cast<size_t>(hi)].area;
                    best_ext = extent(static_cast<size_t>(hi));
                }
            }
            for (size_t i = 0; i < rows.size(); ++i) {
                double du = rows[i].uv.x() - cu;
                double dv = rows[i].uv.y() - cv;
                double d2 = du * du + dv * dv;
                const double ext = extent(i);
                const bool tie = std::abs(d2 - best_d2) <= 1e-18;
                if (best < 0 || d2 < best_d2 - 1e-18 ||
                    (tie && ext > best_ext * (1 + 1e-9)) ||
                    (tie && std::abs(ext - best_ext) <= best_ext * 1e-9 &&
                     rows[i].area > best_area)) {
                    best = static_cast<int>(i);
                    best_d2 = d2;
                    best_area = rows[i].area;
                    best_ext = ext;
                }
            }
            // Concentric regions share a centroid, so "nearest centroid, then larger area"
            // cannot tell a thin tube wall from its bore: for a 19/15.8 mm tube the bore disc
            // is the larger region, and a sweep picked by a point ON the wall swept the bore
            // into a solid rod (HERC BOM01a upper arm, 2026-11-15). A point that lies inside
            // exactly one region picks that region, unless it sits on a centroid that several
            // regions share (the {"centroid":[0,0]} washer pick keeps the rule above).
            // A region read back from doc_sketch_regions has both fields. Its
            // centroid may be shared with another loop or lie inside a hole.
            // Only trust an explicit index while its centroid still matches.
            // Keep stale picks on the normal path and check duplicates below.
            const double idx = s.contains("index") && s["index"].is_number()
                                   ? s["index"].get<double>() : -1.0;
            const Eigen::Vector2d requested(cu, cv);
            if (idx >= 0 && idx < rows.size() && std::floor(idx) == idx &&
                (rows[static_cast<size_t>(idx)].uv - requested).squaredNorm() <= 1e-12) {
                best = static_cast<int>(idx);
                best_d2 = (rows[static_cast<size_t>(best)].uv - requested).squaredNorm();
            } else if (best >= 0) {
                const gp_Pnt q(src.plane.origin.x() + cu * src.plane.uAxis.x() + cv * src.plane.vAxis.x(),
                               src.plane.origin.y() + cu * src.plane.uAxis.y() + cv * src.plane.vAxis.y(),
                               src.plane.origin.z() + cu * src.plane.uAxis.z() + cv * src.plane.vAxis.z());
                const auto contains = [&](const FaceRow& r) {
                    if (cu < r.lo.x() || cu > r.hi.x() || cv < r.lo.y() || cv > r.hi.y())
                        return false;
                    return BRepClass_FaceClassifier(r.face, q, 1e-7).State() == TopAbs_IN;
                };
                const auto keeps_best = [&](size_t in) {
                    if (static_cast<int>(in) == best) return true;
                    if ((rows[in].uv - requested).squaredNorm() > 1e-12) return false;
                    for (size_t i = 0; i < rows.size(); ++i)
                        if (i != in && (rows[i].uv - rows[in].uv).squaredNorm() <= 1e-12)
                            return true;
                    return false;
                };
                // Classifying a point costs time for every edge of the region, and a sketch
                // can hold hundreds of picked regions: stop at the first one that settles it,
                // and start with the nearest, which nearly always does.
                int inside = -1;
                if (!contains(rows[static_cast<size_t>(best)])) {
                    std::vector<std::pair<double, size_t>> others;
                    others.reserve(rows.size());
                    for (size_t i = 0; i < rows.size(); ++i)
                        if (static_cast<int>(i) != best)
                            others.push_back({(rows[i].uv - requested).squaredNorm(), i});
                    std::sort(others.begin(), others.end());
                    for (const auto& [d2, i] : others) {
                        if (!contains(rows[i])) continue;
                        if (inside >= 0 || keeps_best(i)) {
                            inside = -1;
                            break;
                        }
                        inside = static_cast<int>(i);
                    }
                }
                if (inside >= 0) {
                    const FaceRow& in_row = rows[static_cast<size_t>(inside)];
                    best = inside;
                    best_d2 = (in_row.uv - requested).squaredNorm();
                }
            }
            if (best < 0) continue;
            const FaceRow& br = rows[static_cast<size_t>(best)];
            const std::string where = "profile[" + std::to_string(si) + "] (centroid " +
                                      pt(cu, cv) + ") of sketch \"" + sketch_id + "\"";
            // Without a hint_index seed, a tie between regions at DIFFERENT centroids has
            // no correct answer: refuse instead of taking the first row.
            if (!has_hint) {
                for (size_t i = 0; i < rows.size(); ++i) {
                    if (static_cast<int>(i) == best) continue;
                    const double du = rows[i].uv.x() - cu, dv = rows[i].uv.y() - cv;
                    if (std::abs(du * du + dv * dv - best_d2) <= 1e-9 * std::max(1.0, best_d2) &&
                        (rows[i].uv - br.uv).squaredNorm() > 1e-12)
                        throw std::runtime_error(
                            "profile: " + where + " is equidistant from the regions at " +
                            pt(br.uv.x(), br.uv.y()) + " and " +
                            pt(rows[i].uv.x(), rows[i].uv.y()) +
                            ". Give the centroid of one region from the sketch readback.");
                }
            }
            const Eigen::Vector2d size = br.hi - br.lo;
            const double margin = std::max(0.5, 0.25 * std::max(size.x(), size.y()));
            if (cu < br.lo.x() - margin || cu > br.hi.x() + margin ||
                cv < br.lo.y() - margin || cv > br.hi.y() + margin)
                throw std::runtime_error(
                    "profile: " + where + " is outside the region nearest to it (centroid " +
                    pt(br.uv.x(), br.uv.y()) + "). The selected region is not in the sketch. " +
                    region_count +
                    " If a loop of the sketch is open, close it with coincident relations. "
                    "Then read the sketch regions again and update the profile.");
            const size_t bi = static_cast<size_t>(best);
            if (taker[bi] >= 0 && (taker_at[bi] - Eigen::Vector2d(cu, cv)).squaredNorm() > 1e-12)
                throw std::runtime_error(
                    "profile: " + where + " and profile[" + std::to_string(taker[bi]) +
                    "] (centroid " + pt(taker_at[bi].x(), taker_at[bi].y()) +
                    ") point to different locations but resolve to the same region (centroid " +
                    pt(br.uv.x(), br.uv.y()) + "). " + region_count +
                    " If an edit merged or removed regions, read the sketch regions again "
                    "and update the profile.");
            if (taker[bi] < 0) {
                taker[bi] = static_cast<int>(si);
                taker_at[bi] = Eigen::Vector2d(cu, cv);
            }
            take(bi);
            continue;
        }
        if (s.contains("index") && s["index"].is_number()) {
            int idx = static_cast<int>(s["index"].get<double>());
            if (idx < 0 || idx >= static_cast<int>(rows.size()))
                throw std::runtime_error("profile: region index " + std::to_string(idx) +
                                         " out of range (sketch has " +
                                         std::to_string(rows.size()) + " region(s))");
            take(static_cast<size_t>(idx));
            continue;
        }
        // Untargeted selector mixed with targeted ones: contribute material faces
        // only (same as whole-sketch). Never pull void/hole regions into a profile.
        for (const TopoDS_Face& mf : src.faces) {
            // Match by area+uv against rows to avoid double-adding.
            const double a = face_surface_area(mf);
            const Eigen::Vector2d uv = face_uv_centroid(mf, src.plane);
            for (size_t i = 0; i < rows.size(); ++i) {
                if (taken[i]) continue;
                if (std::abs(rows[i].area - a) <= 1e-9 * std::max(1.0, a) &&
                    (rows[i].uv - uv).squaredNorm() <= 1e-12) {
                    take(i);
                    break;
                }
            }
        }
    }

    if (out.empty())
        throw std::runtime_error("profile: no region face matched the selector(s)");
    return out;
}

// For a CONSUMED solid id: {the feature that consumed it, the surviving body it now lives
// in}. Walks forward through consumers (source_of records a modifying feature's input;
// superseded_by an in-place move). A secondary merge operand is recorded in neither, so
// its owner can fall back to the newest live body whose bounds hold the consumed
// body's centre. Sheet operations require an explicit link, never a bounds guess.
std::pair<std::string, std::string> DocumentCompiler::live_owner_of(const std::string& gone,
        bool infer_merge) {
    std::map<std::string, std::vector<std::string>> consumers;
    for (const auto& kv : source_of) consumers[kv.second].push_back(kv.first);
    for (const auto& kv : superseded_by) consumers[kv.first].push_back(kv.second);
    std::string consumer, owner;
    if (auto c = consumers.find(gone); c != consumers.end() && !c->second.empty())
        consumer = c->second.front();
    const std::set<std::string> order(solid_order.begin(), solid_order.end());
    std::set<std::string> seen;
    std::vector<std::string> stack{gone};
    while (!stack.empty()) {
        const std::string x = stack.back();
        stack.pop_back();
        if (!seen.insert(x).second) continue;
        if (x != gone && order.count(x) && !consumed.count(x)) {
            owner = x;
            break;
        }
        if (auto c = consumers.find(x); c != consumers.end())
            stack.insert(stack.end(), c->second.begin(), c->second.end());
    }
    auto git = results.find(gone);
    if (infer_merge && owner.empty() && git != results.end() &&
        std::holds_alternative<SolidResult>(*git->second)) {
        Bnd_Box cb;
        BRepBndLib::Add(std::get<SolidResult>(*git->second).shape, cb);
        if (!cb.IsVoid()) {
            double xa, ya, za, xb, yb, zb;
            cb.Get(xa, ya, za, xb, yb, zb);
            const gp_Pnt mid((xa + xb) / 2, (ya + yb) / 2, (za + zb) / 2);
            for (auto it = solid_order.rbegin(); it != solid_order.rend(); ++it) {
                if (consumed.count(*it) || !results.count(*it) ||
                    !std::holds_alternative<SolidResult>(*results.at(*it)))
                    continue;
                Bnd_Box lb;
                BRepBndLib::Add(std::get<SolidResult>(*results.at(*it)).shape, lb);
                if (!lb.IsVoid() && !lb.IsOut(mid)) { owner = *it; break; }
            }
        }
    }
    return {consumer, owner};
}

// --- datum resolvers (engine/doc/features/datum.py) --------------------------
// Resolve a ref to a 3-D POINT: a reserved "origin" datum, a point-datum feature
// id, or a {"kind":"datum","feature":id} selector pointing at a point feature.
// Throws (-> error status) on anything not resolvable to a point here (geometry
// vertex selectors are not ported — they raise a clear, contained error).
Eigen::Vector3d DocumentCompiler::resolve_point(const json& ref, const char* slot) {
    std::string fid;
    if (ref.is_string()) fid = ref.get<std::string>();
    else if (ref.is_object() && ref.value("kind", std::string()) == "datum" &&
             ref.contains("feature") && ref["feature"].is_string())
        fid = ref["feature"].get<std::string>();
    if (fid == "origin" || fid == "point.origin") return Eigen::Vector3d(0, 0, 0);
    if (!fid.empty()) {
        auto it = results.find(fid);
        if (it != results.end() && std::holds_alternative<PointResult>(*it->second))
            return std::get<PointResult>(*it->second).pt;
    }
    throw std::runtime_error(std::string(slot) +
        ": expected a point datum (geometry vertex selectors not yet ported here)");
}

// Resolve a ref to a datum AXIS (point, unit dir): a reserved axis.x/y/z, an
// axis-datum feature id, or a {"kind":"datum",...} selector. nullopt otherwise.
std::optional<std::pair<Eigen::Vector3d, Eigen::Vector3d>> DocumentCompiler::resolve_axis_ref(
        const json& ref) {
    if (auto ax = axis_from_datum(ref)) return ax;     // reserved axis.x/y/z
    if (auto ax = axis_from_explicit(ref)) return ax;  // explicit {axis:[..],point?}
    std::string fid;
    if (ref.is_string()) fid = ref.get<std::string>();
    else if (ref.is_object() && ref.value("kind", std::string()) == "datum" &&
             ref.contains("feature") && ref["feature"].is_string())
        fid = ref["feature"].get<std::string>();
    if (!fid.empty()) {
        auto it = results.find(fid);
        if (it != results.end() && std::holds_alternative<AxisResult>(*it->second)) {
            const AxisResult& a = std::get<AxisResult>(*it->second);
            return std::make_pair(a.point, a.dir);
        }
    }
    return std::nullopt;
}

// A straight line of a solved sketch as a world axis (point, direction): the line `ref` names
// as {"kind":"sketch_entity","sketch":"f2","entity":"e5"}, or for a bare sketch id its only
// line, else its only construction line (the centreline of a profile sketch).
std::pair<Eigen::Vector3d, Eigen::Vector3d> DocumentCompiler::sketch_line(
        const json& ref, const SketchResult& sk, const char* what) {
    const std::string sketch = selector_owner_id(ref);
    std::vector<std::string> lines, centerlines;
    if (sk.entities.is_object())
        for (auto it = sk.entities.begin(); it != sk.entities.end(); ++it) {
            if (!it->is_object() || it->value("type", std::string()) != "line") continue;
            lines.push_back(it.key());
            if (it->value("construction", false)) centerlines.push_back(it.key());
        }
    std::string line;
    if (ref.is_object() && ref.contains("entity") && ref["entity"].is_string())
        line = ref["entity"].get<std::string>();
    else if (lines.size() == 1)
        line = lines.front();
    else if (centerlines.size() == 1)
        line = centerlines.front();
    if (std::find(lines.begin(), lines.end(), line) == lines.end()) {
        std::string names;
        for (std::size_t i = 0; i < lines.size() && i < 12; ++i)
            names += (i ? ", " : "") + lines[i];
        if (lines.size() > 12) names += ", ...";
        throw std::runtime_error(
            std::string(what) + ": " +
            (line.empty() ? "sketch " + sketch + " has " + std::to_string(lines.size()) +
                                " lines, so it does not name one axis"
                          : "'" + line + "' is not a line of sketch " + sketch) +
            (lines.empty() ? std::string(". It has no straight line to turn about")
                           : ". Name one: {\"kind\":\"sketch_entity\",\"sketch\":\"" + sketch +
                                 "\",\"entity\":\"" + lines.front() + "\"}. Its lines: " + names));
    }
    const json& entity = sk.entities.at(line);
    auto end = [&](const char* key) {
        const json& p = entity.at(key);
        return sk.plane.lift(Eigen::Vector2d(p.at(0).get<double>(), p.at(1).get<double>()));
    };
    const Eigen::Vector3d a = end("p1"), d = end("p2") - a;
    if (!(d.norm() > 1e-9))
        throw std::runtime_error(std::string(what) + ": sketch line " + line + " has no length");
    return {a, d.normalized()};
}

// The axis (point, unit direction) a revolve or circular pattern turns about.
std::pair<Eigen::Vector3d, Eigen::Vector3d> DocumentCompiler::turning_axis(const json& feat,
                                                                          const char* what) {
    // normalize_feature already turned a reserved or explicit axis into vectors.
    if (feat.contains("axis_pt") && feat.contains("axis_dir"))
        return {req_vec3(feat, "axis_pt"), req_vec3(feat, "axis_dir")};
    auto it = feat.find("axis");
    if (it == feat.end()) throw std::runtime_error(std::string(what) + ": missing axis");
    if (auto axis = resolve_axis_ref(*it)) return *axis;
    if (edge_ref(*it)) {
        const std::string slot = std::string(what) + " axis";
        const TopoDS_Edge edge = resolve_edge_sel(*it, slot.c_str());
        if (BRepAdaptor_Curve(edge).GetType() != GeomAbs_Line)
            throw std::runtime_error(slot + ": the edge is not straight");
        auto [point, dir] = edge_line_dir(edge, slot.c_str());
        return {point, dir.normalized()};
    }
    auto source = results.find(selector_owner_id(*it));
    if (source != results.end() && std::holds_alternative<SketchResult>(*source->second))
        return sketch_line(*it, std::get<SketchResult>(*source->second), what);
    throw std::runtime_error(
        std::string(what) + ": axis " + it->dump() + " is not an axis. Use \"axis.x\" / "
        "\"axis.y\" / \"axis.z\" (through the origin), {\"axis\":[1,0,0],\"point\":[0,0,63]} (any "
        "line), an axis feature id, a sketch line "
        "{\"kind\":\"sketch_entity\",\"sketch\":\"f2\",\"entity\":\"e5\"}, or a straight edge "
        "{\"of\":\"edge\",...}");
}

// Resolve a ref to a datum PLANE (origin, normal): a reserved plane.top/front/
// right, OR a plane/csys datum feature id (its SketchPlane). nullopt otherwise.
std::optional<chudware::geom::SketchPlane> DocumentCompiler::resolve_plane_ref(const json& ref) {
    std::string fid;
    if (ref.is_string()) fid = ref.get<std::string>();
    else if (ref.is_object() && ref.value("kind", std::string()) == "datum" &&
             ref.contains("feature") && ref["feature"].is_string())
        fid = ref["feature"].get<std::string>();
    if (!fid.empty()) {
        auto it = results.find(fid);
        if (it != results.end() && std::holds_alternative<PlaneResult>(*it->second))
            return std::get<PlaneResult>(*it->second).plane;
    }
    std::string name = fid;
    if (name.rfind("plane.", 0) == 0) name = name.substr(6);
    if (name == "top" || name == "front" || name == "right")
        return plane_from_name(name);
    return std::nullopt;
}

// --- selector-driven datum helpers (engine/doc/features/datum.py) -------------
// The oracle distinguishes a DATUM ref (a reserved/feature-id string, or a
// {"kind":"datum",...} selector) from a geometry TOPOLOGY selector
// ({"kind":"face|edge|vertex",...}); the latter resolves against the last body via
// the selectors/picks machinery. Port of datum.py::_is_datum_ref.
bool DocumentCompiler::is_datum_ref(const json& ref) {
    return ref.is_string() ||
           (ref.is_object() && ref.value("kind", std::string()) == "datum");
}

// The running body a geometry selector resolves against (datum.py::_last_body =
// ctx.bodies[-1]). Throws (-> contained error status) when no solid exists yet.
const TopoDS_Shape& DocumentCompiler::last_body_shape(const char* what) {
    const std::string bid = current_solid_id();
    if (bid.empty())
        throw std::runtime_error(std::string(what) +
                                 ": no body to resolve a geometry selector against");
    return require_solid(results, bid, what);
}

// Resolve a FACE selector against the running body -> the unique TopoDS_Face, via
// the SAME resolve_face_picks path the dress/hole compilers use. Throws with the
// dangling reason on a non-resolving selector (datum.py::_resolve_sel "face").
TopoDS_Face DocumentCompiler::resolve_face_sel(const json& sel, const char* slot) {
    const TopoDS_Shape& body = last_body_shape(slot);
    // A plain-language geometry QUERY ({"of":"face","side":"top",...}) resolves the same
    // way a dressed feature's query does — so any face REF (sketch plane, hole target,
    // draft neutral, mirror plane, datum base) can be named "the top face" in words
    // instead of carrying a clicked centroid selector. (A real selector has no "of".)
    if (chudware::doc::is_geom_query(sel)) {
        chudware::doc::QueryPicks qp = chudware::doc::resolve_geom_query(body, sel);
        if (!qp.error.empty())
            throw std::runtime_error(std::string(slot) + ": " + qp.error);
        if (qp.faces.empty())
            throw std::runtime_error(std::string(slot) + ": query matched no face");
        return qp.faces.front();
    }
    chudware::doc::FacePicks fp = chudware::doc::resolve_face_picks(body, sel, slot);
    if (fp.faces.empty()) {
        std::string reason = fp.dangling.empty() ? std::string("unresolved")
                                                 : fp.dangling.front();
        throw std::runtime_error(std::string(slot) + ": face selector dangling — " + reason);
    }
    return fp.faces.front();
}

// The live body a model-face selector picks from: its owner, the body that owner was merged
// into, or the current body when the selector names no owner.
std::string DocumentCompiler::face_body_id(const json& sel, const std::string& slot) {
    std::string owner = selector_owner_id(sel);
    if (consumed.count(owner)) {
        owner = live_owner_of(owner).second;
        if (owner.empty())
            throw std::runtime_error(slot + ": face no longer has a live body");
    }
    if (owner.empty()) {
        last_body_shape(slot.c_str());  // throws when there is no body yet
        owner = current_solid_id();
    }
    return owner;
}

// An extrude `profile` that picks flat faces of the model instead of sketch regions.
DocumentCompiler::PlanarProfile DocumentCompiler::resolve_planar_profile(const json& profile) {
    PlanarProfile out;
    std::optional<gp_Pln> plane;
    for (const json& sel : profile.is_array() ? profile : json::array({profile})) {
        if (!picks_model_face(sel))
            throw std::runtime_error("profile: select sketch regions or flat faces, not both");
        const std::string body = face_body_id(sel, "profile");
        if (out.body.empty()) out.body = body;
        if (body != out.body)
            throw std::runtime_error("profile: the selected faces must belong to one body");
        const auto picks = chudware::doc::resolve_face_picks(
            require_solid(results, body, "profile"), sel, "profile");
        if (!picks.dangling.empty()) throw std::runtime_error(picks.dangling.front());
        for (const TopoDS_Face& face : picks.faces) {
            const BRepAdaptor_Surface surface(face);
            if (surface.GetType() != GeomAbs_Plane)
                throw std::runtime_error(
                    "profile: a curved face cannot be extruded; select a flat face or a sketch");
            const gp_Dir normal = chudware::geom::plane_outward_normal(face, surface.Plane());
            const Eigen::Vector3d n(normal.X(), normal.Y(), normal.Z());
            if (!plane) {
                plane = surface.Plane();
                out.normal = n;
            } else if (n.dot(out.normal) < 1.0 - 1e-9 ||
                       plane->Distance(surface.Plane().Location()) > Precision::Confusion()) {
                throw std::runtime_error(
                    "profile: the selected faces must lie in the same plane and face the same way");
            }
            // A sketch face is always stored forward; extrude the picked one the same way.
            const TopoDS_Face forward = TopoDS::Face(face.Oriented(TopAbs_FORWARD));
            if (std::none_of(out.faces.begin(), out.faces.end(),
                             [&](const TopoDS_Face& f) { return f.IsSame(forward); }))
                out.faces.push_back(forward);
        }
    }
    return out;
}

TopoDS_Edge DocumentCompiler::resolve_edge_on(const TopoDS_Shape& body, const json& sel, const char* slot,
                                              bool require_single) {
    if (chudware::doc::is_geom_query(sel)) {  // word-vocabulary query (see resolve_face_sel)
        chudware::doc::QueryPicks qp = chudware::doc::resolve_geom_query(body, sel);
        if (!qp.error.empty())
            throw std::runtime_error(std::string(slot) + ": " + qp.error);
        if (qp.edges.empty())
            throw std::runtime_error(std::string(slot) + ": query matched no edge");
        if (require_single && qp.edges.size() != 1)
            throw std::runtime_error(std::string(slot) + ": select a single edge");
        return qp.edges.front();
    }
    chudware::doc::EdgePicks ep = chudware::doc::resolve_edge_picks(body, sel);
    if (ep.edges.empty()) {
        std::string reason = ep.dangling.empty() ? std::string("unresolved")
                                                 : ep.dangling.front();
        throw std::runtime_error(std::string(slot) + ": edge selector dangling — " + reason);
    }
    return ep.edges.front();
}

TopoDS_Edge DocumentCompiler::resolve_edge_sel(const json& sel, const char* slot) {
    return resolve_edge_on(last_body_shape(slot), sel, slot, false);
}

// The path and guide wells accept a picked edge, a tree curve, or a sketch.
// Only ownerless picks refer to the running body. An intervening feature can
// replace the named body, but a nearby unrelated solid is never a substitute.
bool DocumentCompiler::edge_ref(const json& ref) {
    return ref.is_object() && (ref.value("kind", "") == "edge" ||
                               chudware::doc::is_geom_query(ref));
}

// A written owner_feature on a picked edge names the body to search, and the body is
// chosen from it before the query runs; the query itself must not carry it again.
json DocumentCompiler::on_owner_body(const json& ref, const std::string& owner) {
    if (owner.empty() || !chudware::doc::is_geom_query(ref)) return ref;
    json q = ref;
    q.erase("owner_feature");
    return q;
}

TopoDS_Wire DocumentCompiler::sweep_wire(const json& ref, const char* slot, const gp_Pnt& center) {
    std::string owner = selector_owner_id(ref);
    if (edge_ref(ref)) {
        if (consumed.count(owner)) {
            owner = live_owner_of(owner, false).second;
            if (owner.empty())
                throw std::runtime_error(std::string(slot) + ": picked body no longer exists");
        }
        const TopoDS_Shape& body = owner.empty() ? last_body_shape(slot)
                                                : require_solid(results, owner, slot);
        TopoDS_Edge edge = resolve_edge_on(body, on_owner_body(ref, owner), slot, true);
        if (BRep_Tool::Degenerated(edge))
            throw std::runtime_error(std::string(slot) + ": degenerate edge");
        // The same edge may be visited in either direction depending on the
        // incident face. Start at the endpoint nearest the section.
        TopoDS_Vertex a, b;
        TopExp::Vertices(edge, a, b, true);
        if (!a.IsNull() && !b.IsNull() &&
            center.SquareDistance(BRep_Tool::Pnt(b)) < center.SquareDistance(BRep_Tool::Pnt(a)))
            edge.Reverse();
        BRepBuilderAPI_MakeWire builder(edge);
        if (!builder.IsDone())
            throw std::runtime_error(std::string(slot) + ": edge produced no wire");
        return builder.Wire();
    }
    if (owner.empty())
        throw std::runtime_error(std::string("sweep: malformed ") + slot + " ref");
    auto it = results.find(owner);
    if (it != results.end()) {
        if (auto* cr = std::get_if<CurveResult>(it->second.get())) {
            // Lift local (x,y,z) through the curve's base plane.
            const auto& b = cr->base;
            gp_Trsf lift;
            lift.SetValues(
                b.uAxis.x(), b.vAxis.x(), b.normal.x(), b.origin.x(),
                b.uAxis.y(), b.vAxis.y(), b.normal.y(), b.origin.y(),
                b.uAxis.z(), b.vAxis.z(), b.normal.z(), b.origin.z());
            return TopoDS::Wire(BRepBuilderAPI_Transform(cr->wire, lift, true).Shape());
        }
        if (auto* s3 = std::get_if<Sketch3DResult>(it->second.get()))
            return sketch3d_ref_wire(*s3, ref, slot);
    }
    const SketchResult& sk = require_sketch(results, owner, slot);
    return chudware::geom::wire_from_solved_sketch(sk.entities, sk.plane);
}

// Validate that any FEATURE id a selector names (refs.<slot>.feature / owner_feature)
// refers to a feature that actually exists in this compile (Bug K4). The picks
// machinery scores a selector by its stamped geometry (centroid/length/normal) and a
// feature OWNER is only a soft tiebreak — so a selector that names a NON-EXISTENT
// feature ("f999") still resolves to whatever geometry scores best and the dress
// silently mutilates the wrong edge (an open shell that reported ok=true). Reject the
// dangling feature reference LOUDLY before the selector is resolved. Recurses into a
// selector list. (A reserved/word selector carries no feature id and passes through.)
void DocumentCompiler::validate_selector_refs(const json& sel, const char* slot) {
    if (sel.is_array()) {
        for (const json& e : sel) validate_selector_refs(e, slot);
        return;
    }
    if (!sel.is_object()) return;
    for (const char* key : {"feature", "owner_feature"}) {
        auto it = sel.find(key);
        if (it != sel.end() && it->is_string()) {
            const std::string fid = it->get<std::string>();
            if (!fid.empty() && fid != "origin" && results.find(fid) == results.end())
                throw std::runtime_error(std::string(slot) +
                    ": selector references unknown feature " + fid);
        }
    }
}

// (point, unit direction) of a straight model edge — datum.py::_edge_line_dir
// (endpoint chord). Throws on a degenerate edge.
std::pair<Eigen::Vector3d, Eigen::Vector3d> DocumentCompiler::edge_line_dir(const TopoDS_Edge& edge,
        const char* slot) {
    BRepAdaptor_Curve ad(edge);
    gp_Pnt p0 = ad.Value(ad.FirstParameter());
    gp_Pnt p1 = ad.Value(ad.LastParameter());
    Eigen::Vector3d a(p0.X(), p0.Y(), p0.Z());
    Eigen::Vector3d b(p1.X(), p1.Y(), p1.Z());
    Eigen::Vector3d d = b - a;
    if (d.norm() < 1e-9)
        throw std::runtime_error(std::string(slot) + ": degenerate (zero-length) edge");
    return {a, d};
}

// Axis (location, unit direction) of a cylindrical/conical face — datum.py::_face_axis.
std::pair<Eigen::Vector3d, Eigen::Vector3d> DocumentCompiler::face_axis(const TopoDS_Face& face,
        const char* slot) {
    BRepAdaptor_Surface ad(face);
    GeomAbs_SurfaceType st = ad.GetType();
    gp_Ax1 ax;
    if (st == GeomAbs_Cylinder) ax = ad.Cylinder().Axis();
    else if (st == GeomAbs_Cone) ax = ad.Cone().Axis();
    else throw std::runtime_error(std::string(slot) +
             ": face is not cylindrical/conical (axis undefined)");
    gp_Pnt loc = ax.Location();
    gp_Dir dr = ax.Direction();
    return {Eigen::Vector3d(loc.X(), loc.Y(), loc.Z()),
            Eigen::Vector3d(dr.X(), dr.Y(), dr.Z())};
}

// (point, unit tangent) on a model edge's underlying curve — datum.py
// ::_curve_point_tangent. Landing on the curve (first non-null wins): a raw curve
// parameter (clamped to the edge range), a 0..1 fraction along that range, or the
// nearest foot of a 3-D point projected onto the curve. Uses BRepAdaptor_Curve D1
// (point + first derivative); falls back to a chord toward the far end when the
// derivative is degenerate. Throws on a fully degenerate tangent.
std::pair<Eigen::Vector3d, Eigen::Vector3d> DocumentCompiler::curve_point_tangent(const TopoDS_Edge& edge,
        std::optional<double> fraction, std::optional<double> param,
        std::optional<Eigen::Vector3d> near_pt, const char* slot) {
    BRepAdaptor_Curve ad(edge);
    const double u0 = ad.FirstParameter();
    const double u1 = ad.LastParameter();
    double u;
    if (param) {
        u = std::max(u0, std::min(u1, *param));
    } else if (near_pt) {
        u = 0.5 * (u0 + u1);
        try {
            Handle(Geom_Curve) geom = ad.Curve().Curve();
            if (!geom.IsNull()) {
                GeomAPI_ProjectPointOnCurve proj(
                    gp_Pnt(near_pt->x(), near_pt->y(), near_pt->z()), geom);
                if (proj.NbPoints() > 0) u = proj.LowerDistanceParameter();
            }
        } catch (...) { /* keep midpoint fallback */ }
        u = std::max(u0, std::min(u1, u));
    } else {
        double fr = fraction ? *fraction : 0.5;
        fr = std::max(0.0, std::min(1.0, fr));
        u = u0 + fr * (u1 - u0);
    }
    gp_Pnt p;
    gp_Vec dv;
    ad.D1(u, p, dv);
    Eigen::Vector3d point(p.X(), p.Y(), p.Z());
    Eigen::Vector3d tangent(dv.X(), dv.Y(), dv.Z());
    if (tangent.norm() < 1e-9) {
        gp_Pnt far_pt = ad.Value(std::abs(u - u0) < std::abs(u - u1) ? u1 : u0);
        tangent = Eigen::Vector3d(far_pt.X() - point.x(), far_pt.Y() - point.y(),
                                  far_pt.Z() - point.z());
    }
    if (tangent.norm() < 1e-9)
        throw std::runtime_error(std::string(slot) +
            ": cannot evaluate a curve tangent (degenerate curve)");
    return {point, tangent.normalized()};
}

// (surface point, unit outward normal) on a face nearest `near` — datum.py
// ::_surface_point_normal. Projects `near` onto the face's Geom_Surface
// (GeomAPI_ProjectPointOnSurf), evaluates the normal at the projected UV via
// GeomLProp_SLProps, then flips it to agree with the face's stored orientation
// (a reversed face still yields its true outward normal). For a planar face this
// is the constant plane normal regardless of `near`.
std::pair<Eigen::Vector3d, Eigen::Vector3d> DocumentCompiler::surface_point_normal(
        const TopoDS_Face& face, const Eigen::Vector3d& near_pt, const char* slot) {
    Handle(Geom_Surface) surf = BRep_Tool::Surface(face);
    if (surf.IsNull())
        throw std::runtime_error(std::string(slot) + ": face has no surface");
    GeomAPI_ProjectPointOnSurf proj(gp_Pnt(near_pt.x(), near_pt.y(), near_pt.z()), surf);
    if (!proj.IsDone() || proj.NbPoints() < 1)
        throw std::runtime_error(std::string(slot) +
            ": could not project the point onto the surface");
    Standard_Real u, v;
    proj.LowerDistanceParameters(u, v);
    gp_Pnt sp = proj.NearestPoint();
    Eigen::Vector3d point(sp.X(), sp.Y(), sp.Z());
    GeomLProp_SLProps sl(surf, u, v, 1, 1e-7);
    if (!sl.IsNormalDefined())
        throw std::runtime_error(std::string(slot) +
            ": surface normal is undefined at the projected point");
    gp_Dir n = sl.Normal();
    Eigen::Vector3d normal(n.X(), n.Y(), n.Z());
    if (normal.norm() < 1e-9)
        throw std::runtime_error(std::string(slot) + ": degenerate surface normal");
    if (face.Orientation() == TopAbs_REVERSED) normal = -normal;
    return {point, normal.normalized()};
}

// The meeting point of two TopoDS shapes via BRepExtrema_DistShapeShape — datum.py
// ::_shape_shape_point. Respects edge/face TRIMMING exactly: when the shapes touch
// the minimal distance is ~0 and the solution point IS the intersection; a gap above
// `touch_tol` (1e-4 mm) means the shapes do not actually meet -> contained error.
// Returns PointOnShape1(1), matching the oracle.
Eigen::Vector3d DocumentCompiler::shape_shape_point(const TopoDS_Shape& a, const TopoDS_Shape& b,
        const char* slot, const char* what) {
    constexpr double kTouchTol = 1e-4;
    BRepExtrema_DistShapeShape d(a, b);
    if (!d.IsDone() || d.NbSolution() < 1)
        throw std::runtime_error(std::string(slot) + ": " + what +
                                 " have no common point");
    if (d.Value() > kTouchTol)
        throw std::runtime_error(std::string(slot) + ": " + what +
                                 " do not intersect");
    gp_Pnt p = d.PointOnShape1(1);
    return Eigen::Vector3d(p.X(), p.Y(), p.Z());
}

// A planar face -> (origin, outward normal), respecting the face orientation, so a
// datum plane can be built on it. Mirrors datum.py::_plane_of's Plane(face) path:
// build123d uses the face centroid as the plane origin + the orientation-aware
// surface normal as z_dir. Throws on a non-planar face.
chudware::geom::SketchPlane DocumentCompiler::face_plane(const TopoDS_Face& face, const char* slot) {
    BRepAdaptor_Surface ad(face);
    if (ad.GetType() != GeomAbs_Plane)
        throw std::runtime_error(std::string(slot) + ": face is not planar");
    Eigen::Vector3d n = src_face_normal(face);  // orientation-aware unit normal
    GProp_GProps props;
    BRepGProp::SurfaceProperties(face, props);
    gp_Pnt cm = props.CentreOfMass();
    return chudware::geom::SketchPlane::from(Eigen::Vector3d(cm.X(), cm.Y(), cm.Z()), n);
}

// Resolve a "planar datum OR planar face selector" ref to a SketchPlane
// (datum.py::_plane_of). A datum ref goes through resolve_plane_ref; a face
// selector resolves against the last body.
chudware::geom::SketchPlane DocumentCompiler::plane_of(const json& ref, const char* slot) {
    if (is_datum_ref(ref)) {
        auto p = resolve_plane_ref(ref);
        if (!p)
            throw std::runtime_error(std::string(slot) +
                                     ": datum is not a planar datum");
        return *p;
    }
    return face_plane(resolve_face_sel(ref, slot), slot);
}

// A 3-D point from a vertex selector OR a point/vertex datum ref
// (datum.py::_vertex_point). A datum ref goes through resolve_point; a vertex
// selector resolves against the last body (describe_vertices + resolve).
Eigen::Vector3d DocumentCompiler::vertex_point(const json& ref, const char* slot) {
    if (is_datum_ref(ref)) return resolve_point(ref, slot);
    const TopoDS_Shape& body = last_body_shape(slot);
    std::vector<chudware::doc::TopoInfo> infos = chudware::doc::describe_vertices(body);
    const double diag = chudware::doc::bbox_diag(body);
    std::optional<int> idx = chudware::doc::resolve_with_hint_fallback(ref, infos, diag);
    if (!idx) {
        chudware::doc::ResolveResult rr = chudware::doc::resolve(ref, infos, diag);
        throw std::runtime_error(std::string(slot) + ": vertex selector dangling — " +
                                 rr.dangling_reason.value_or(std::string("unresolved")));
    }
    // describe_vertices enumerates one descriptor per VERTEX occurrence (a box has
    // 48 for 8 corners); map the resolved descriptor's centroid to the nearest
    // unique vertex of the body, the same de-dup the edge/face pick path uses.
    const Eigen::Vector3d& target = infos[*idx].centroid;
    TopTools_IndexedMapOfShape uniq;
    TopExp::MapShapes(body, TopAbs_VERTEX, uniq);
    Eigen::Vector3d best(0, 0, 0);
    double best_d2 = std::numeric_limits<double>::infinity();
    for (int i = 1; i <= uniq.Extent(); ++i) {
        gp_Pnt p = BRep_Tool::Pnt(TopoDS::Vertex(uniq(i)));
        Eigen::Vector3d v(p.X(), p.Y(), p.Z());
        double d2 = (v - target).squaredNorm();
        if (d2 < best_d2) { best_d2 = d2; best = v; }
    }
    if (!std::isfinite(best_d2))
        throw std::runtime_error(std::string(slot) + ": body has no vertices");
    return best;
}

void DocumentCompiler::build_scad(const json& raw, const std::string& id, FeatureStatus& st) {
    auto built = scad::build(raw.value("params", json::object()), env);
    if (built.shape.IsNull()) throw std::runtime_error("scad: renderer produced no geometry");
    const auto bodies = split_import_bodies(built.shape);
    for (std::size_t k = 0; k < bodies.size(); ++k) {
        const std::string pid = k == 0 ? id : id + "#" + std::to_string(k);
        results[pid] = SolidResult{bodies[k]};
        if (!TopExp_Explorer(bodies[k], TopAbs_SOLID).More())
            body_kinds[pid] = "surface";
        solid_order.push_back(pid);
    }
    st.data = std::move(built.report);
    st.ok = true;
}

void DocumentCompiler::build_sketch(const json& feat, const std::string& id, FeatureStatus& st) {
    // Solve the 2D sketch, then build planar faces on the named plane.
    json sk;
    sk["entities"] = feat.value("entities", json::array());
    sk["constraints"] = feat.value("constraints", json::array());
    chudware::sketch::SketchSolution sol = chudware::sketch::solve_sketch(sk, env_json);
    if (!sol.converged)
        throw std::runtime_error(chudware::sketch::nonconvergence_reason(sk, sol));

    // The sketch plane: a reserved datum NAME ("plane.top"/...), a prior
    // datum-plane feature id, OR a geometry reference to an existing planar
    // FACE ("sketch on the top face"). All three resolve through plane_of —
    // the same helper datum planes use — so a face query/selector lifts the
    // sketch onto that face's OWN frame (2D origin at the face centroid). A
    // spatially-limited model can then draw in 2D on a face without tracking
    // world Z. (plane_of's face path needs a body; base datums need none.)
    const json pref = feat.contains("plane") && !feat.at("plane").is_null()
                          ? feat.at("plane") : json("plane.top");
    chudware::geom::SketchPlane plane = plane_of(pref, "sketch plane");
    // Optional `offset`: shift the resolved plane along its normal (a sketch N
    // mm above a datum/face), matching the loft-on-offset cheatsheet usage.
    if (feat.contains("offset") && !feat.at("offset").is_null())
        plane.origin += plane.normal * num_or_expr(feat.at("offset"), env);
    std::vector<TopoDS_Face> faces =
        chudware::geom::faces_from_solved_sketch(sol.entities, plane);
    // NB: an open sketch (no closed loop) is NOT an error here — it is a
    // valid path/trace for a sweep/rib. A consuming feature that needs a
    // face (extrude/revolve) raises if faces is empty.
    results[id] = SketchResult{std::move(faces), plane, sol.entities};
    auto frame_vec = [](const Eigen::Vector3d& v) {
        return json::array({v.x(), v.y(), v.z()});
    };
    st.data["sketch_plane"] = {{"origin", frame_vec(plane.origin)},
                               {"x_dir", frame_vec(plane.uAxis)},
                               {"y_dir", frame_vec(plane.vAxis)},
                               {"normal", frame_vec(plane.normal)}};
    st.ok = true;
    // Associative Convert Entities: a stale external ref (source
    // selector no longer resolves; last-good projected geometry kept) is a
    // WARNING, never a failure — the sketch still compiles and downstream
    // features build on the last-good converted curves.
    if (feat.contains("external_refs") && feat["external_refs"].is_array()) {
        int n_stale = 0;
        std::string first_stale;
        for (const json& xr : feat["external_refs"])
            if (xr.is_object() && xr.value("stale", false)) {
                if (first_stale.empty())
                    first_stale = xr.value("id", std::string());
                ++n_stale;
            }
        if (n_stale > 0)
            st.warning = std::to_string(n_stale) +
                         " external reference(s) stale (e.g. '" + first_stale +
                         "'): source geometry no longer resolves; converted "
                         "entities kept at their last-good positions";
    }
}

void DocumentCompiler::build_sketch3d(const json& feat, const std::string& id, FeatureStatus& st) {
    // 3D free-space sketch (doc_schema §3B): solve the constraint
    // system in world coordinates, then chain the solved entities
    // into 3D wires a downstream sweep consumes as spine or guide.
    json sk;
    sk["entities"] = feat.value("entities", json::array());
    sk["constraints"] = feat.value("constraints", json::array());
    // External model references (doc_schema §3B): each
    // resolved external_ref (refresh_sketch3d_external_refs already
    // wrote last_point/stale onto the DOC before this compile ran —
    // see session_sketch.cpp) becomes a fixed construction point entity with
    // the ref's own id, plus an implicit fix constraint pinning it, so
    // ordinary constraints (coincident/distance/point_on) can target
    // "x1" exactly like any other fixed handle. A stale ref with no
    // last_point yet is skipped (not injected) rather than failing the
    // whole sketch3d — any constraint that references it will simply
    // fail to resolve, forward-tolerantly, like an unknown handle.
    int n_stale_refs = 0;
    std::string first_stale_ref;
    if (feat.contains("external_refs") && feat["external_refs"].is_array()) {
        for (const json& xr : feat["external_refs"]) {
            if (!xr.is_object()) continue;
            const std::string rid = xr.value("id", std::string());
            if (xr.value("stale", false)) {
                ++n_stale_refs;
                if (first_stale_ref.empty()) first_stale_ref = rid;
            }
            if (rid.empty() || !xr.contains("last_point") ||
                !xr["last_point"].is_array() || xr["last_point"].size() < 3)
                continue;  // never resolved even once — nothing to ground
            sk["entities"].push_back(json{{"id", rid}, {"type", "point"},
                                          {"p", xr["last_point"]},
                                          {"construction", true}});
            sk["constraints"].push_back(
                json{{"id", "__extref_fix_" + rid},
                    {"type", "fix"},
                    {"refs", json::array({rid})}});
        }
    }
    chudware::sketch3d::Sketch3DSolution sol =
        chudware::sketch3d::solve_sketch3d(sk, env_json);
    if (!sol.converged)
        throw std::runtime_error(chudware::sketch3d::nonconvergence_reason(sk, sol));
    std::vector<TopoDS_Wire> wires =
        chudware::geom::wires_from_sketch3d(sol.entities);
    // NB: zero wires is NOT an error here — a points-only skeleton is
    // valid; a consuming sweep raises if it needs a wire.
    results[id] = Sketch3DResult{std::move(wires), sol.entities};
    st.ok = true;
    if (n_stale_refs > 0)
        st.warning = std::to_string(n_stale_refs) +
                     " external reference(s) stale (e.g. '" + first_stale_ref +
                     "'): source vertex no longer resolves; ground point(s) "
                     "kept at their last-good position";
}

void DocumentCompiler::build_plane(const json& feat, const std::string& id, FeatureStatus& st) {
    // Datum plane (engine/doc/features/datum.py compile_plane). Ported
    // methods: offset (datum-only, from a base plane normal), midplane
    // (between two planar datums OR picked planar faces), angle (rotate a
    // base plane — datum or face — about a datum-axis OR picked-edge hinge),
    // three_point (through three point datums OR picked vertices),
    // parallel_point (base datum/face orientation through a point datum or
    // picked vertex), normal_to_curve (z_dir = a curve tangent at a landing
    // point, via D1 / curve-projection), on_surface (z_dir = a surface normal
    // at a projected point, via GeomAPI_ProjectPointOnSurf + GeomLProp_SLProps).
    // Stores a SketchPlane keyed by id; a downstream sketch+extrude gates it.
    const std::string method = feat.value("method", std::string("offset"));

    if (method == "offset") {
        // base is a planar datum (origin plane / upstream datum) OR a picked
        // planar model face — SolidWorks offsets a new plane from either. The
        // host's ref-plane "Reference" well (K_PLANE) routes an origin-plane
        // click as a datum string and a planar-face click as a face selector;
        // plane_of resolves both. (The Python oracle keeps offset datum-only;
        // accepting a face here is a deliberate SW-parity superset that does not
        // affect datum-offset parity.)
        const json bref = feat.contains("base") ? feat.at("base") : json("plane.top");
        chudware::geom::SketchPlane bp = plane_of(bref, "base");
        const double off =
            feat.contains("offset") ? num_or_expr(feat.at("offset"), env) : 0.0;
        chudware::geom::SketchPlane p = bp;
        p.origin = bp.origin + bp.normal * off;
        results[id] = PlaneResult{p};

    } else if (method == "midplane") {
        // base/second are planar datums OR picked planar faces (datum.py
        // _plane_of). mid origin = (a.origin + b.origin)/2 ; orientation = a's frame.
        const json aref = feat.contains("base") ? feat.at("base") : json("plane.top");
        const json bref = feat.contains("second") ? feat.at("second") : json("plane.top");
        chudware::geom::SketchPlane a = plane_of(aref, "base");
        chudware::geom::SketchPlane b = plane_of(bref, "second");
        chudware::geom::SketchPlane p = a;
        p.origin = (a.origin + b.origin) * 0.5;
        results[id] = PlaneResult{p};

    } else if (method == "angle") {
        const json bref = feat.contains("base") ? feat.at("base") : json("plane.top");
        chudware::geom::SketchPlane base = plane_of(bref, "base");
        if (!feat.contains("second"))
            throw std::runtime_error("plane angle: refs.second (a hinge edge) is required");
        // The hinge is a datum axis OR a picked model edge (datum.py: edge
        // endpoints give the hinge point + direction).
        std::optional<std::pair<Eigen::Vector3d, Eigen::Vector3d>> hinge;
        const json& href = feat.at("second");
        if (is_datum_ref(href)) {
            hinge = resolve_axis_ref(href);
            if (!hinge)
                throw std::runtime_error("plane angle: datum hinge must be an axis");
        } else {
            hinge = edge_line_dir(resolve_edge_sel(href, "second"), "second");
        }
        double ang = feat.contains("angle") ? num_or_expr(feat.at("angle"), env) : 45.0;
        if (feat.value("flip", false)) ang = -ang;
        // Rotate the base plane's origin + axes about the hinge (point, dir).
        gp_Trsf trsf;
        trsf.SetRotation(
            gp_Ax1(gp_Pnt(hinge->first.x(), hinge->first.y(), hinge->first.z()),
                   gp_Dir(hinge->second.x(), hinge->second.y(), hinge->second.z())),
            radians(ang));
        auto xf_pt = [&](const Eigen::Vector3d& v) {
            gp_Pnt q(v.x(), v.y(), v.z()); q.Transform(trsf);
            return Eigen::Vector3d(q.X(), q.Y(), q.Z());
        };
        auto xf_dir = [&](const Eigen::Vector3d& v) {
            gp_Vec q(v.x(), v.y(), v.z()); q.Transform(trsf);
            return Eigen::Vector3d(q.X(), q.Y(), q.Z());
        };
        Eigen::Vector3d o = xf_pt(base.origin);
        Eigen::Vector3d nrm = xf_dir(base.normal);
        Eigen::Vector3d uref = xf_dir(base.uAxis);
        results[id] = PlaneResult{chudware::geom::SketchPlane::from(o, nrm, uref)};

    } else if (method == "three_point") {
        auto pit = feat.find("points");
        if (pit == feat.end() || !pit->is_array() || pit->size() < 3)
            throw std::runtime_error(
                "plane three_point: refs.points must be three point datums");
        // Each point is a point datum OR a picked vertex (datum.py _vertex_point).
        Eigen::Vector3d p0 = vertex_point((*pit)[0], "points[0]");
        Eigen::Vector3d p1 = vertex_point((*pit)[1], "points[1]");
        Eigen::Vector3d p2 = vertex_point((*pit)[2], "points[2]");
        Eigen::Vector3d v1 = p1 - p0, v2 = p2 - p0;
        Eigen::Vector3d n = v1.cross(v2);
        if (n.norm() < 1e-9 || v1.norm() < 1e-9 || v2.norm() < 1e-9)
            throw std::runtime_error(
                "plane three_point: the three points are colinear (no unique plane)");
        results[id] = PlaneResult{chudware::geom::SketchPlane::from(p0, n, v1)};

    } else if (method == "parallel_point") {
        // base is a planar datum OR a picked planar face; the through-point is
        // a point datum OR a picked vertex (datum.py parallel_point).
        const json bref = feat.contains("base") ? feat.at("base") : json("plane.top");
        chudware::geom::SketchPlane base = plane_of(bref, "base");
        auto pit = feat.find("points");
        if (pit == feat.end() || !pit->is_array() || pit->empty())
            throw std::runtime_error(
                "plane parallel_point: refs.points[0] (a through-point) is required");
        Eigen::Vector3d thru = vertex_point((*pit)[0], "points[0]");
        chudware::geom::SketchPlane p = base;
        p.origin = thru;
        results[id] = PlaneResult{p};

    } else if (method == "point_normal") {
        // Arbitrary origin + normal: the direct SolidWorks-
        // style "plane through a point, normal to a vector" constructor. No
        // existing method covered this exactly (three_point needs 3 points;
        // parallel_point inherits its orientation from a base plane/face). This
        // is what closes the sketch3d_pipe auto-profile gap (MCP
        // sketch3d_tools.py used to guess an axis-dominant tilt when no plane
        // existed at the spine start — now it can request an exact plane here).
        // `origin`: a point/vertex datum ref, a picked-vertex selector, or a
        // literal [x,y,z]. `normal`: a literal [x,y,z] (need not be unit length).
        if (!feat.contains("origin"))
            throw std::runtime_error("plane point_normal: refs.origin is required");
        Eigen::Vector3d origin;
        const json& oref = feat.at("origin");
        if (oref.is_array() && oref.size() >= 3)
            origin = Eigen::Vector3d(oref[0].get<double>(), oref[1].get<double>(),
                                     oref[2].get<double>());
        else
            origin = vertex_point(oref, "origin");
        if (!feat.contains("normal"))
            throw std::runtime_error("plane point_normal: refs.normal is required");
        Eigen::Vector3d normal = req_vec3(feat, "normal");
        if (normal.norm() < 1e-12)
            throw std::runtime_error("plane point_normal: normal is zero-length");
        // Optional literal `x_dir`: the sketch u axis (projected into the plane), so a profile
        // drawn on the plane has a known in-plane orientation. Without it, u follows the
        // SketchPlane::from fallback (+X projected, else +Y).
        std::optional<Eigen::Vector3d> x_dir;
        if (feat.contains("x_dir")) {
            x_dir = req_vec3(feat, "x_dir");
            const Eigen::Vector3d n = normal.normalized();
            if ((*x_dir - x_dir->dot(n) * n).norm() < 1e-9)
                throw std::runtime_error("plane point_normal: x_dir is zero or parallel to the normal");
        }
        results[id] = PlaneResult{chudware::geom::SketchPlane::from(origin, normal, x_dir)};

    } else if (method == "normal_to_curve") {
        // A plane whose NORMAL is the tangent of a curve at a landing point
        // (datum.py normal_to_curve). The curve is refs.second: a datum axis
        // (origin/dir straight from the axis, optionally re-origined to
        // refs.points[0]) OR a picked model edge (point+tangent via D1, landed
        // by points[0] projected onto the curve / params.fraction / params.t).
        if (!feat.contains("second"))
            throw std::runtime_error(
                "plane normal_to_curve: refs.second (the curve edge) is required");
        const json& cref = feat.at("second");
        Eigen::Vector3d origin, normal;
        auto pit = feat.find("points");
        const bool have_pt =
            pit != feat.end() && pit->is_array() && !pit->empty();
        if (is_datum_ref(cref)) {
            auto ax = resolve_axis_ref(cref);
            if (!ax)
                throw std::runtime_error(
                    "plane normal_to_curve: datum curve must be an axis");
            origin = ax->first;
            normal = ax->second;
            if (have_pt) origin = vertex_point((*pit)[0], "points[0]");
        } else {
            TopoDS_Edge edge = resolve_edge_sel(cref, "second");
            std::optional<Eigen::Vector3d> near_pt;
            if (have_pt) near_pt = vertex_point((*pit)[0], "points[0]");
            std::optional<double> fraction;
            if (feat.contains("fraction"))
                fraction = num_or_expr(feat.at("fraction"), env);
            std::optional<double> param;
            if (feat.contains("t")) param = num_or_expr(feat.at("t"), env);
            std::tie(origin, normal) =
                curve_point_tangent(edge, fraction, param, near_pt, "second");
        }
        results[id] = PlaneResult{chudware::geom::SketchPlane::from(origin, normal)};

    } else if (method == "on_surface") {
        // A plane TANGENT to a surface at a point: z_dir = the surface normal at
        // the projected point, origin = that surface point (datum.py on_surface).
        // refs.base is the face; refs.points[0] is the point to project (defaults
        // to the face area centroid).
        if (!feat.contains("base") || is_datum_ref(feat.at("base")))
            throw std::runtime_error(
                "plane on_surface: refs.base (a surface face) is required");
        TopoDS_Face face = resolve_face_sel(feat.at("base"), "base");
        Eigen::Vector3d near_pt;
        auto pit = feat.find("points");
        if (pit != feat.end() && pit->is_array() && !pit->empty()) {
            near_pt = vertex_point((*pit)[0], "points[0]");
        } else {
            GProp_GProps props;
            BRepGProp::SurfaceProperties(face, props);
            gp_Pnt cm = props.CentreOfMass();
            near_pt = Eigen::Vector3d(cm.X(), cm.Y(), cm.Z());
        }
        auto [origin, normal] = surface_point_normal(face, near_pt, "base");
        results[id] = PlaneResult{chudware::geom::SketchPlane::from(origin, normal)};

    } else {
        // Class-5 fix: name the accepted vocabulary — the if/else chain above
        // IS the plane method list, so a typo ("midpoint" for "midplane")
        // used to get only "not supported" with nothing to compare it against.
        throw std::runtime_error(
            "plane: method '" + method + "' not supported. Plane methods: "
            "offset, midplane, angle, three_point, parallel_point, "
            "point_normal, normal_to_curve, on_surface");
    }
    st.ok = true;
}

void DocumentCompiler::build_axis(const json& feat, const std::string& id, FeatureStatus& st) {
    // Datum axis (engine/doc/features/datum.py compile_axis). Ported:
    // two_points (line through two point datums OR picked vertices), cylinder
    // (a picked cylindrical/conical face's revolve axis OR a datum-axis pass-
    // through), edge (a picked straight model edge OR a datum-axis pass-
    // through), plane_intersect (the line shared by two planar datums/faces),
    // on_surface (a face's revolve axis / planar normal, OR the line through
    // two on-surface points). Stores an AxisResult; a downstream revolve about
    // this axis gates it.
    const std::string method = feat.value("method", std::string("two_points"));
    if (method == "two_points") {
        Eigen::Vector3d a = vertex_point(feat.at("a"), "a");
        Eigen::Vector3d b = vertex_point(feat.at("b"), "b");
        Eigen::Vector3d d = b - a;
        if (d.norm() < 1e-9)
            throw std::runtime_error("axis two_points: coincident points");
        results[id] = AxisResult{a, d.normalized()};
    } else if (method == "cylinder") {
        const json& aref = feat.at("a");
        if (is_datum_ref(aref)) {
            auto ax = resolve_axis_ref(aref);
            if (!ax)
                throw std::runtime_error("axis cylinder: datum ref.a must be an axis");
            results[id] = AxisResult{ax->first, ax->second};
        } else {
            auto [loc, dir] = face_axis(resolve_face_sel(aref, "a"), "a");
            if (dir.norm() < 1e-9)
                throw std::runtime_error("axis cylinder: degenerate face axis");
            results[id] = AxisResult{loc, dir.normalized()};
        }
    } else if (method == "edge") {
        const json& aref = feat.at("a");
        if (is_datum_ref(aref)) {
            auto ax = resolve_axis_ref(aref);
            if (!ax)
                throw std::runtime_error("axis edge: datum ref.a must be an axis");
            results[id] = AxisResult{ax->first, ax->second};
        } else {
            auto [pt, dir] = edge_line_dir(resolve_edge_sel(aref, "a"), "a");
            results[id] = AxisResult{pt, dir.normalized()};
        }
    } else if (method == "plane_intersect") {
        // Line shared by two planes (datum or picked planar face). direction =
        // na × nb; a point on the line solves [na; nb; dir]·x = [na·oa; nb·ob; 0].
        chudware::geom::SketchPlane pa = plane_of(feat.at("a"), "a");
        chudware::geom::SketchPlane pb = plane_of(feat.at("b"), "b");
        Eigen::Vector3d na = pa.normal, nb = pb.normal;
        Eigen::Vector3d dir = na.cross(nb);
        if (dir.norm() < 1e-9)
            throw std::runtime_error(
                "axis plane_intersect: planes are parallel (no intersection line)");
        Eigen::Matrix3d A;
        A.row(0) = na; A.row(1) = nb; A.row(2) = dir;
        Eigen::Vector3d rhs(na.dot(pa.origin), nb.dot(pb.origin), 0.0);
        Eigen::Vector3d pt = A.fullPivLu().solve(rhs);
        results[id] = AxisResult{pt, dir.normalized()};
    } else if (method == "on_surface") {
        // An axis derived from a surface (datum.py axis on_surface). Two forms:
        //   * two-point — refs.a is a point/vertex datum (or refs.b is present):
        //     the axis is the line through the two on-surface points.
        //   * face — refs.a is a face: a cylinder/cone gives its revolve axis
        //     through the face axis location; a planar face gives its normal
        //     through the face area centroid.
        if (!feat.contains("a"))
            throw std::runtime_error(
                "axis on_surface: refs.a (a surface face, or a point with refs.b) "
                "is required");
        const json& aref = feat.at("a");
        const bool has_b = feat.contains("b");
        bool a_is_point;
        if (is_datum_ref(aref)) {
            // a point datum resolves; an axis/plane datum does not.
            std::string fid;
            if (aref.is_string()) fid = aref.get<std::string>();
            else if (aref.is_object() && aref.contains("feature") &&
                     aref["feature"].is_string())
                fid = aref["feature"].get<std::string>();
            a_is_point = (fid == "origin");
            if (!a_is_point && !fid.empty()) {
                auto it = results.find(fid);
                a_is_point = it != results.end() &&
                    std::holds_alternative<PointResult>(*it->second);
            }
        } else {
            a_is_point = aref.is_object() &&
                aref.value("kind", std::string()) == "vertex";
        }
        if (a_is_point || has_b) {
            Eigen::Vector3d pa = vertex_point(aref, "a");
            if (!has_b)
                throw std::runtime_error(
                    "axis on_surface: a point ref.a needs refs.b (a second point)");
            Eigen::Vector3d pb = vertex_point(feat.at("b"), "b");
            Eigen::Vector3d d = pb - pa;
            if (d.norm() < 1e-9)
                throw std::runtime_error("axis on_surface: coincident points");
            results[id] = AxisResult{pa, d.normalized()};
        } else {
            if (is_datum_ref(aref))
                throw std::runtime_error(
                    "axis on_surface: datum ref.a must be a point (use refs.b "
                    "for a 2nd)");
            TopoDS_Face face = resolve_face_sel(aref, "a");
            BRepAdaptor_Surface ad(face);
            GeomAbs_SurfaceType st = ad.GetType();
            Eigen::Vector3d loc, dir;
            if (st == GeomAbs_Cylinder || st == GeomAbs_Cone) {
                std::tie(loc, dir) = face_axis(face, "a");
            } else if (st == GeomAbs_Plane) {
                GProp_GProps props;
                BRepGProp::SurfaceProperties(face, props);
                gp_Pnt cm = props.CentreOfMass();
                Eigen::Vector3d center(cm.X(), cm.Y(), cm.Z());
                auto pn = surface_point_normal(face, center, "a");
                loc = center;
                dir = pn.second;
            } else {
                throw std::runtime_error(
                    "axis on_surface: face must be planar (normal) or "
                    "cylindrical/conical (revolve axis)");
            }
            if (dir.norm() < 1e-9)
                throw std::runtime_error("axis on_surface: degenerate axis");
            results[id] = AxisResult{loc, dir.normalized()};
        }
    } else {
        // accept a datum-axis pass-through for any other method, else flag a
        // clear unsupported-method error.
        auto ax = feat.contains("a") ? resolve_axis_ref(feat.at("a"))
                                     : std::nullopt;
        if (ax) {
            results[id] = AxisResult{ax->first, ax->second};
        } else {
            throw std::runtime_error(
                "axis: method '" + method + "' needs a geometry selector (not yet ported)");
        }
    }
    st.ok = true;
}

void DocumentCompiler::build_point(const json& feat, const std::string& id, FeatureStatus& st) {
    // Datum point (engine/doc/features/datum.py compile_point). Ported:
    // coordinate (explicit XYZ), a point/vertex-datum target pass-through,
    // and the selector-driven methods vertex (a picked vertex), center (a
    // picked circular edge's arc centre or a picked face's centre), centroid
    // (the whole-body volume centroid, or a picked face's area centroid),
    // on_face (a face's Plane(face) uv lift, or its centre), on_curve (a point
    // at params.t / params.fraction along a curve), and intersection (the
    // nearest-approach point of a curve with a second curve or a surface).
    // Stores a PointResult. The datum-point feature is now fully ported.
    const std::string method = feat.value("method", std::string("vertex"));
    auto tit = feat.find("target");
    const bool target_is_datum =
        tit != feat.end() && is_datum_ref(*tit);
    if (method == "coordinate") {
        Eigen::Vector3d p(0, 0, 0);
        auto cit = feat.find("coordinate");
        if (cit != feat.end() && cit->is_array() && cit->size() >= 3) {
            p = Eigen::Vector3d((*cit)[0].get<double>(), (*cit)[1].get<double>(),
                                (*cit)[2].get<double>());
        } else {
            p = Eigen::Vector3d(
                feat.contains("x") ? num_or_expr(feat.at("x"), env) : 0.0,
                feat.contains("y") ? num_or_expr(feat.at("y"), env) : 0.0,
                feat.contains("z") ? num_or_expr(feat.at("z"), env) : 0.0);
        }
        results[id] = PointResult{p};
    } else if (method == "centroid" &&
               (feat.value("body", false) ||
                (tit != feat.end() && tit->is_object() &&
                 tit->value("kind", std::string()) == "body"))) {
        // Whole-body volume centre of mass (datum.py _body_centroid). Needs no
        // target — the running solid.
        const TopoDS_Shape& body = last_body_shape("point centroid");
        GProp_GProps props;
        BRepGProp::VolumeProperties(body, props);
        gp_Pnt cm = props.CentreOfMass();
        results[id] = PointResult{Eigen::Vector3d(cm.X(), cm.Y(), cm.Z())};
    } else if (target_is_datum) {
        // A point/vertex datum target resolves directly regardless of method.
        results[id] = PointResult{resolve_point(*tit, "target")};
    } else if (tit == feat.end()) {
        throw std::runtime_error("point: refs.target is required");
    } else if (method == "vertex") {
        results[id] = PointResult{vertex_point(*tit, "target")};
    } else if (method == "center") {
        const std::string kind = tit->is_object()
            ? tit->value("kind", std::string()) : std::string();
        if (kind == "edge") {
            // Centre of a circular edge (datum.py: edge.arc_center).
            TopoDS_Edge e = resolve_edge_sel(*tit, "target");
            BRepAdaptor_Curve ad(e);
            if (ad.GetType() != GeomAbs_Circle)
                throw std::runtime_error("point center: edge is not circular");
            gp_Pnt c = ad.Circle().Location();
            results[id] = PointResult{Eigen::Vector3d(c.X(), c.Y(), c.Z())};
        } else if (kind == "face") {
            // Centre of a face (datum.py: face.center() — area centroid).
            TopoDS_Face f = resolve_face_sel(*tit, "target");
            GProp_GProps props;
            BRepGProp::SurfaceProperties(f, props);
            gp_Pnt cm = props.CentreOfMass();
            results[id] = PointResult{Eigen::Vector3d(cm.X(), cm.Y(), cm.Z())};
        } else {
            throw std::runtime_error(
                "point center: target must be a circular edge or a face");
        }
    } else if (method == "centroid") {
        // Area centre of mass of a picked face (the body centroid is handled
        // earlier). datum.py _face_centroid.
        if (!tit->is_object() || tit->value("kind", std::string()) != "face")
            throw std::runtime_error(
                "point centroid: target must be a face, or pass params.body");
        TopoDS_Face f = resolve_face_sel(*tit, "target");
        GProp_GProps props;
        BRepGProp::SurfaceProperties(f, props);
        gp_Pnt cm = props.CentreOfMass();
        results[id] = PointResult{Eigen::Vector3d(cm.X(), cm.Y(), cm.Z())};
    } else if (method == "on_face") {
        // A point on a face: with params.uv -> the in-plane (u,v) lift of the
        // face's Plane(face) frame (origin = area centroid); without uv -> the
        // face centre. A non-planar face has no Plane(face) and falls back to
        // the centre regardless of uv. Mirrors datum.py compile_point on_face.
        TopoDS_Face f = resolve_face_sel(*tit, "target");
        auto uvit = feat.find("uv");
        const bool have_uv =
            uvit != feat.end() && uvit->is_array() && uvit->size() >= 2;
        Eigen::Vector3d p;
        BRepAdaptor_Surface ad(f);
        if (ad.GetType() == GeomAbs_Plane && have_uv) {
            // Planar face + uv -> lift on the orientation-aware plane frame
            // (face_plane builds origin=centroid, axes matching Plane(face)).
            chudware::geom::SketchPlane pl = face_plane(f, "target");
            const double u = (*uvit)[0].get<double>();
            const double v = (*uvit)[1].get<double>();
            p = pl.lift(Eigen::Vector2d(u, v));
        } else {
            // No uv (or non-planar) -> the face area centroid (face.center()).
            GProp_GProps props;
            BRepGProp::SurfaceProperties(f, props);
            gp_Pnt cm = props.CentreOfMass();
            p = Eigen::Vector3d(cm.X(), cm.Y(), cm.Z());
        }
        results[id] = PointResult{p};
    } else if (method == "on_curve") {
        // A point AT a parameter / fraction along a model edge's curve. params.t
        // (a raw curve parameter, clamped) wins; else params.fraction (0..1 along
        // the edge range, default 0.5 = midpoint). datum.py _curve_point_tangent.
        TopoDS_Edge e = resolve_edge_sel(*tit, "target");
        std::optional<double> param;
        if (feat.contains("t")) param = num_or_expr(feat.at("t"), env);
        std::optional<double> fraction;
        if (feat.contains("fraction"))
            fraction = num_or_expr(feat.at("fraction"), env);
        auto [pt, tan] =
            curve_point_tangent(e, fraction, param, std::nullopt, "target");
        (void)tan;
        results[id] = PointResult{pt};
    } else if (method == "intersection") {
        // Intersection of refs.target (a curve edge) with params.other (a second
        // curve edge OR a surface face), via BRepExtrema_DistShapeShape nearest
        // approach (trimming-respecting; errors if they do not meet within tol).
        // datum.py _curve_curve_point / _curve_surface_point.
        TopoDS_Edge e = resolve_edge_sel(*tit, "target");
        auto oit = feat.find("other");
        if (oit == feat.end() || !oit->is_object())
            throw std::runtime_error(
                "point intersection: params.other (a second edge or a face "
                "selector) is required");
        const std::string okind = oit->value("kind", std::string());
        Eigen::Vector3d p;
        if (okind == "edge") {
            TopoDS_Edge e2 = resolve_edge_sel(*oit, "other");
            p = shape_shape_point(e, e2, "other", "curves");
        } else if (okind == "face") {
            TopoDS_Face f = resolve_face_sel(*oit, "other");
            p = shape_shape_point(e, f, "other", "curve and surface");
        } else {
            throw std::runtime_error(
                "point intersection: params.other must be an edge or face selector");
        }
        results[id] = PointResult{p};
    } else {
        throw std::runtime_error(
            "point: method '" + method + "' needs a geometry selector (not yet ported)");
    }
    st.ok = true;
}

void DocumentCompiler::build_csys(const json& feat, const std::string& id, FeatureStatus& st) {
    // Datum coordinate system (engine/doc/features/datum.py compile_csys).
    // Geometrically a Plane: origin from a point/vertex datum or a picked
    // vertex (default "origin"); optional x_dir/y_dir from datum axes OR picked
    // model edges (Gram-Schmidt orthonormal frame). Stored as a csys
    // PlaneResult so a sketch can be built on it (gates origin + frame).
    const json oref = feat.contains("origin") ? feat.at("origin") : json("origin");
    Eigen::Vector3d o = vertex_point(oref, "origin");
    // A direction from a datum axis OR a picked model edge (datum.py _dir_from).
    auto dir_from = [&](const char* slot) -> std::optional<Eigen::Vector3d> {
        if (!feat.contains(slot)) return std::nullopt;
        const json& ref = feat.at(slot);
        if (is_datum_ref(ref)) {
            auto ax = resolve_axis_ref(ref);
            if (!ax) throw std::runtime_error(
                std::string("csys ") + slot + ": datum must be an axis");
            return ax->second;
        }
        auto [pt, d] = edge_line_dir(resolve_edge_sel(ref, slot), slot);
        return d;
    };
    std::optional<std::pair<Eigen::Vector3d, Eigen::Vector3d>> xax;
    if (auto xd = dir_from("x_dir")) xax = std::make_pair(o, *xd);
    std::optional<std::pair<Eigen::Vector3d, Eigen::Vector3d>> yax;
    if (auto yd = dir_from("y_dir")) yax = std::make_pair(o, *yd);
    chudware::geom::SketchPlane p;
    if (!xax) {
        p = chudware::geom::SketchPlane::top();
        p.origin = o;
    } else {
        // Gram-Schmidt: x = x_dir; y = y hint ⟂ x; z = x×y (matches datum.py
        // _orthonormal_frame, then Plane(origin, x_dir=x, z_dir=z)).
        Eigen::Vector3d x = xax->second.normalized();
        Eigen::Vector3d y;
        bool have_y = false;
        if (yax) {
            Eigen::Vector3d yh = yax->second;
            Eigen::Vector3d proj = yh - x * x.dot(yh);
            if (proj.norm() >= 1e-9) { y = proj.normalized(); have_y = true; }
        }
        if (!have_y) {
            Eigen::Vector3d ref = (std::abs(x.z()) < 0.9) ? Eigen::Vector3d(0, 0, 1)
                                                          : Eigen::Vector3d(1, 0, 0);
            y = (ref - x * x.dot(ref)).normalized();
        }
        Eigen::Vector3d z = x.cross(y).normalized();
        p = chudware::geom::SketchPlane::from(o, z, x);
    }
    results[id] = PlaneResult{p, true};
    st.ok = true;
}

void DocumentCompiler::build_helix(const json& feat, const std::string& id, FeatureStatus& st) {
    // Curve feature (engine/doc/features/curves.py): build a helix / flat
    // spiral / variable-pitch wire in the base local frame. Ported:
    // constant-pitch helix (incl. taper + start_angle + handedness), the
    // flat Archimedean spiral, and variable-pitch (pitch_table).
    // refs.base = a datum plane / csys (origin + axis) OR a picked planar model
    // face (plane_of, same as the ref-plane offset base); standalone helices fall
    // back to the `radius` param. Stores a CurveResult a sweep consumes.
    const json bref = feat.contains("base") ? feat.at("base") : json("plane.top");
    chudware::geom::SketchPlane base = plane_of(bref, "base");

    const double start_angle =
        feat.contains("start_angle") ? num_or_expr(feat.at("start_angle"), env) : 0.0;
    const bool ccw = feat.value("ccw", true);
    const bool is_spiral = feat.value("spiral", false) ||
        (feat.contains("shape") && feat["shape"].is_string() &&
         feat["shape"].get<std::string>() == "spiral");

    TopoDS_Wire local_wire;
    if (feat.contains("pitch_table")) {
        // Variable pitch — mirror curves.py _parse_pitch_table /
        // _interp_radius / _integrate_height + _build_variable_pitch.
        // Rows are {turn,pitch,dia|diameter|radius} mappings OR bare
        // [turn,pitch,dia?] lists; each scalar may be a {value,expr} dim
        // (matching _scalar: read 'value' if object, else a bare number).
        const double default_radius =
            feat.contains("radius") ? num_or_expr(feat.at("radius"), env) : 10.0;
        const json& table = feat.at("pitch_table");
        if (!table.is_array() || table.empty())
            throw std::runtime_error("helix: pitch_table must be a non-empty list of rows");

        // _scalar: a dim {value,...} reads its numeric 'value'; otherwise a bare number.
        auto cell_scalar = [](const json& v) -> double {
            const json& src = v.is_object() ? v.value("value", json()) : v;
            if (!src.is_number())
                throw std::runtime_error("helix: expected a numeric value in pitch_table");
            return src.get<double>();
        };

        // (turn, pitch, radius_or_nan) before fill.
        std::vector<std::array<double, 3>> raw_rows;
        for (size_t i = 0; i < table.size(); ++i) {
            const json& row = table[i];
            double turn, pitch, rad = std::numeric_limits<double>::quiet_NaN();
            if (row.is_object()) {
                if (!row.contains("turn") || !row.contains("pitch"))
                    throw std::runtime_error(
                        "helix: pitch_table row needs 'turn' and 'pitch' keys");
                turn = cell_scalar(row.at("turn"));
                pitch = cell_scalar(row.at("pitch"));
                if (row.contains("dia") && !row.at("dia").is_null())
                    rad = cell_scalar(row.at("dia")) / 2.0;
                else if (row.contains("diameter") && !row.at("diameter").is_null())
                    rad = cell_scalar(row.at("diameter")) / 2.0;
                else if (row.contains("radius") && !row.at("radius").is_null())
                    rad = cell_scalar(row.at("radius"));
            } else if (row.is_array()) {
                if (row.size() < 2)
                    throw std::runtime_error(
                        "helix: pitch_table row needs at least [turn, pitch]");
                turn = cell_scalar(row[0]);
                pitch = cell_scalar(row[1]);
                if (row.size() >= 3 && !row[2].is_null())
                    rad = cell_scalar(row[2]) / 2.0;
            } else {
                throw std::runtime_error(
                    "helix: pitch_table row must be a mapping or list");
            }
            if (!(pitch > 0.0))
                throw std::runtime_error("helix: pitch_table row pitch must be > 0");
            if (turn < 0.0)
                throw std::runtime_error("helix: pitch_table row turn must be >= 0");
            raw_rows.push_back({turn, pitch, rad});
        }

        // Stable sort by turn (matches Python list.sort stability).
        std::stable_sort(raw_rows.begin(), raw_rows.end(),
                         [](const std::array<double, 3>& a,
                            const std::array<double, 3>& b) { return a[0] < b[0]; });
        // Collapse exact-duplicate turn keys to the last row given for that turn.
        std::vector<std::array<double, 3>> rows;
        for (const auto& r : raw_rows) {
            if (!rows.empty() && std::abs(rows.back()[0] - r[0]) < 1e-12)
                rows.back() = r;
            else
                rows.push_back(r);
        }
        if (rows.size() < 2)
            throw std::runtime_error(
                "helix: pitch_table needs at least two distinct turn rows");
        if (rows[0][0] > 1e-9)
            rows.insert(rows.begin(), {0.0, rows[0][1], rows[0][2]});

        // Forward-fill radii. Seed = first explicit radius (if any) else default.
        double first_explicit = std::numeric_limits<double>::quiet_NaN();
        for (const auto& r : rows)
            if (!std::isnan(r[2])) { first_explicit = r[2]; break; }
        double running = std::isnan(first_explicit) ? default_radius : first_explicit;
        for (auto& r : rows) {
            if (!std::isnan(r[2])) {
                if (!(r[2] > 0.0))
                    throw std::runtime_error(
                        "helix: pitch_table radius/diameter must be > 0");
                running = r[2];
            }
            r[2] = running;
        }

        const double total_turns = rows.back()[0];
        if (!(total_turns > 0.0))
            throw std::runtime_error(
                "helix: pitch_table must span a positive number of turns");

        // Piecewise-linear radius at `turn` (clamped to table range).
        auto interp_radius = [&rows](double turn) -> double {
            if (turn <= rows.front()[0]) return rows.front()[2];
            if (turn >= rows.back()[0]) return rows.back()[2];
            for (size_t k = 0; k + 1 < rows.size(); ++k) {
                double t0 = rows[k][0], t1 = rows[k + 1][0];
                if (t0 <= turn && turn <= t1) {
                    if (t1 - t0 < 1e-12) return rows[k + 1][2];
                    double f = (turn - t0) / (t1 - t0);
                    return rows[k][2] + f * (rows[k + 1][2] - rows[k][2]);
                }
            }
            return rows.back()[2];
        };
        // Cumulative axial height = trapezoidal integral of pitch over turn.
        auto integrate_height = [&rows](double turn) -> double {
            if (turn <= rows.front()[0]) return 0.0;
            double z = 0.0;
            for (size_t k = 0; k + 1 < rows.size(); ++k) {
                double t0 = rows[k][0], t1 = rows[k + 1][0];
                double p0 = rows[k][1], p1 = rows[k + 1][1];
                if (turn <= t0) break;
                double seg_end = std::min(turn, t1);
                if (seg_end <= t0) continue;
                double span = seg_end - t0;
                double p_end = (t1 - t0 < 1e-12)
                    ? p1 : p0 + (seg_end - t0) / (t1 - t0) * (p1 - p0);
                z += 0.5 * (p0 + p_end) * span;
            }
            if (turn > rows.back()[0])
                z += rows.back()[1] * (turn - rows.back()[0]);
            return z;
        };

        const double sign = ccw ? 1.0 : -1.0;
        const double a0 = radians(start_angle);
        int n = std::max(2, (int)std::ceil(total_turns * 48));
        std::vector<std::array<double, 3>> pts;
        pts.reserve(n + 1);
        for (int i = 0; i <= n; ++i) {
            double turn = total_turns * i / n;
            double ang = a0 + sign * 2.0 * PI * turn;
            double r = interp_radius(turn);
            double z = integrate_height(turn);
            pts.push_back({r * std::cos(ang), r * std::sin(ang), z});
        }
        local_wire = ::geom::make_spline_wire(pts);
    } else if (is_spiral) {
        double pitch = feat.contains("pitch") ? num_or_expr(feat.at("pitch"), env) : 5.0;
        if (!(pitch > 0.0)) throw std::runtime_error("helix: spiral pitch must be > 0");
        double turns = feat.contains("turns") ? num_or_expr(feat.at("turns"), env) : 0.0;
        if (!(turns > 0.0)) throw std::runtime_error("helix: spiral needs turns > 0");
        double start_radius =
            feat.contains("start_radius") ? num_or_expr(feat.at("start_radius"), env)
            : (feat.contains("radius") ? num_or_expr(feat.at("radius"), env) : 10.0);
        if (start_radius < 0.0)
            throw std::runtime_error("helix: spiral start_radius must be >= 0");
        const double sign = ccw ? 1.0 : -1.0;
        const double a0 = radians(start_angle);
        const double b = pitch / (2.0 * PI);
        const double total_theta = 2.0 * PI * turns;
        int n = std::max(2, (int)std::ceil(turns * 48));
        std::vector<std::array<double, 3>> pts;
        pts.reserve(n + 1);
        for (int i = 0; i <= n; ++i) {
            double theta = total_theta * i / n;
            double r = start_radius + b * theta;
            double ang = a0 + sign * theta;
            pts.push_back({r * std::cos(ang), r * std::sin(ang), 0.0});
        }
        local_wire = ::geom::make_spline_wire(pts);
    } else {
        double pitch = feat.contains("pitch") ? num_or_expr(feat.at("pitch"), env) : 5.0;
        if (!(pitch > 0.0)) throw std::runtime_error("helix: pitch must be > 0");
        double height = feat.contains("height") ? num_or_expr(feat.at("height"), env) : 20.0;
        double taper = feat.contains("taper") ? num_or_expr(feat.at("taper"), env) : 0.0;
        if (feat.contains("turns")) {
            double turns = num_or_expr(feat.at("turns"), env);
            if (!(turns > 0.0)) throw std::runtime_error("helix: turns must be > 0");
            height = turns * pitch;
        } else if (!(height > 0.0)) {
            throw std::runtime_error("helix: height must be > 0");
        }
        double radius = feat.contains("radius") ? num_or_expr(feat.at("radius"), env) : 10.0;
        if (!(radius > 0.0)) throw std::runtime_error("helix: radius must be > 0");
        local_wire = ::geom::make_helix(pitch, height, radius, taper, start_angle, !ccw);
    }
    if (local_wire.IsNull())
        throw std::runtime_error("helix: produced no curve geometry");
    results[id] = CurveResult{local_wire, base};
    st.ok = true;
}

}  // namespace chudware::doc::document_detail

// Patterns, transforms, holes and finishing features.

#include "doc/document.h"
#include "doc/document_internal.h"

#include "doc/picks.h"
#include "doc/selectors.h"
#include "geom/booleans.h"
#include "geom/dress.h"
#include "geom/face_normal.h"
#include "geom/hole.h"
#include "geom/minimum_distance.h"
#include "geom/op_history.h"
#include "geom/profile3d.h"
#include "geom/self_check.h"
#include "geom/text.h"
#include "geom/thread.h"
#include "geom/transform.h"

#include <BRepAdaptor_Surface.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepCheck_Result.hxx>
#include <BRepCheck_Status.hxx>
#include <BRepClass_FaceClassifier.hxx>
#include <BRepGProp.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepTools.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <Eigen/Dense>
#include <GProp_GProps.hxx>
#include <GeomAbs_CurveType.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <Precision.hxx>
#include <Standard_Failure.hxx>
#include <TopAbs.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListIteratorOfListOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Vertex.hxx>
#include <gp_Ax1.hxx>
#include <gp_Ax2.hxx>
#include <gp_Dir.hxx>
#include <gp_Pln.hxx>
#include <gp_Pnt.hxx>
#include <gp_Vec.hxx>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace chudware::doc::document_detail {

// Total-instance cap shared by every replicating feature (linear/circular pattern,
// bolt_circle). A runaway count used to build tens of thousands of boolean ops and
// HANG the whole MCP server; the cap rejects it loudly before any geometry runs. It
// is generous — far above any real part — so legitimate patterns are never blocked.
constexpr long long kPatternInstanceLimit = 4000;

// W2 (hole-frame determinism) — the [u,v] frame that hole/bolt_circle `positions` are
// measured in. Two fixes over the old (area-centroid + gp_Pln::XAxis) frame:
//   origin: the area centroid of the face's OUTER boundary only. The whole-face centroid
//     MOVES every time a bore removes area, so a second hole feature on the same face
//     landed offset from where the first one's coordinates said (measured 0.57 mm drift
//     on a 60x65 plate after one Ø22.5 bore). The outer boundary is unchanged by holes,
//     so the frame is stable no matter how many features already cut the face.
//   axes: SketchPlane::from's deterministic convention — u = world +X projected into the
//     plane (falls back to +Y when the plane is ⟂X), v = n×u, right-handed around the
//     OUTWARD normal. gp_Pln::XAxis() is an arbitrary artifact of surface
//     parameterization (one extrude's front face measured u→+Z,v→−X while a primitive's
//     top face measured u→+X,v→+Y) — unplaceable without trial and error.
static chudware::geom::SketchPlane hole_face_frame(const TopoDS_Face& face,
                                                const Eigen::Vector3d& outward_normal) {
    const TopoDS_Face* measured = &face;
    TopoDS_Face outer_only;
    TopoDS_Wire ow = BRepTools::OuterWire(face);
    if (!ow.IsNull()) {
        BRepAdaptor_Surface s(face);
        if (s.GetType() == GeomAbs_Plane) {
            BRepBuilderAPI_MakeFace mf(s.Plane(), ow);
            if (mf.IsDone()) {
                outer_only = mf.Face();
                measured = &outer_only;
            }
        }
    }
    GProp_GProps props;
    BRepGProp::SurfaceProperties(*measured, props);
    gp_Pnt c = props.CentreOfMass();
    return chudware::geom::SketchPlane::from(Eigen::Vector3d(c.X(), c.Y(), c.Z()),
                                          outward_normal);
}

// A hole/bolt_circle WORLD point names the bore AXIS — the line through it along the
// drilled face's normal — not necessarily a point on the face: models write the body
// centre (origin:[0,0,0] + direction) or z=0 on a centred plate, and both mean "the bore
// whose axis passes here". So the point is projected along the normal onto the face plane
// (`at`) and mapped to the hole_face_frame: u = (p-origin)·uAxis, v = (p-origin)·vAxis. A
// point more than kHoleWorldPointNoteMm off the plane carries a `note` naming that distance
// and the projected point (the feature warning).
//
// Which face the axis enters: when refs.face was a WORD query ({"of":"face","side":"top"})
// the query names a DIRECTION, and its extreme face is only one of the faces facing that
// way — a post standing on a plate wins "top", yet a bore at the plate centre is drilled
// through the plate's own top. So `body` is non-null for a word query, and when the axis
// misses the resolved face every planar face of the body with the SAME outward normal
// (within kHoleSameNormalRad) whose interior holds the axis crossing is a candidate; the
// one furthest along the normal wins — the face the drill (along -normal) enters first —
// and the substitution is named in the note. Several points of one feature may thus land
// on different faces (four boss tops, at one height or several). A concrete pick (`body`
// null) and a substitution search that finds nothing are refused by name: the axis misses,
// so drilling it would remove nothing or cut where nobody asked.
constexpr double kHoleWorldPointNoteMm = 0.01;
constexpr double kHoleSameNormalRad = 1e-6;

struct HoleWorldPoint {
    Eigen::Vector3d at = Eigen::Vector3d::Zero();  // the axis' crossing of the entered face
    std::string note;  // projection / face-substitution report; empty when neither happened
};

// `what` names the param in the refusal/note ("hole: world_points[1]"). `require_on_face`
// is false for a bolt_circle centre, which legitimately sits in an opening (a ring around
// an existing bore); the ring's own holes are still guarded by its removed-material check.
// `body` (non-null only for a word-query face) enables the same-normal face substitution.
static HoleWorldPoint hole_world_point(const TopoDS_Face& face,
                                       const chudware::geom::SketchPlane& fr,
                                       const json& p, const std::string& what,
                                       const EnvMap& env, bool require_on_face,
                                       const TopoDS_Shape* body) {
    if (!p.is_array() || p.size() != 3)
        throw std::runtime_error(what + " must be a world point [x, y, z] in mm (got " +
                                 p.dump() + ")");
    const Eigen::Vector3d w(num_or_expr(p[0], env), num_or_expr(p[1], env),
                            num_or_expr(p[2], env));
    const Eigen::Vector3d& n = fr.normal;
    const double off = (w - fr.origin).dot(n);
    HoleWorldPoint out;
    out.at = w - off * n;  // the axis' crossing of the resolved face's plane
    double entered_off = off;
    auto inside = [](const TopoDS_Face& f, const Eigen::Vector3d& q, bool in_only) {
        const TopAbs_State s =
            BRepClass_FaceClassifier(f, gp_Pnt(q.x(), q.y(), q.z()), 1e-6).State();
        return in_only ? s == TopAbs_IN : s != TopAbs_OUT;
    };
    std::string substituted;
    if (require_on_face && !inside(face, out.at, false)) {
        bool found = false;
        if (body != nullptr) {
            double best_h = -std::numeric_limits<double>::infinity();
            TopTools_IndexedMapOfShape faces;
            TopExp::MapShapes(*body, TopAbs_FACE, faces);
            for (int i = 1; i <= faces.Extent(); ++i) {
                const TopoDS_Face& cand = TopoDS::Face(faces(i));
                if (cand.IsSame(face)) continue;
                BRepAdaptor_Surface cs(cand);
                if (cs.GetType() != GeomAbs_Plane) continue;
                const gp_Pln cp = cs.Plane();
                const gp_Dir cd = ::chudware::geom::plane_outward_normal(cand, cp);
                const Eigen::Vector3d cn(cd.X(), cd.Y(), cd.Z());
                if (std::atan2(cn.cross(n).norm(), cn.dot(n)) > kHoleSameNormalRad) continue;
                const Eigen::Vector3d loc(cp.Location().X(), cp.Location().Y(),
                                          cp.Location().Z());
                const double h = loc.dot(n);
                const double coff = (w - loc).dot(n);
                const Eigen::Vector3d q = w - coff * n;
                if (h <= best_h || !inside(cand, q, true)) continue;
                best_h = h;
                out.at = q;
                entered_off = coff;
                found = true;
                GProp_GProps props;
                BRepGProp::SurfaceProperties(cand, props);
                const gp_Pnt c = props.CentreOfMass();
                char buf[400];
                std::snprintf(buf, sizeof(buf),
                    "%s: its axis misses the face refs.face resolved to (centre [%.6g, %.6g, "
                    "%.6g]), so it is drilled through the face with the same outward normal "
                    "that the drill enters first, centre [%.6g, %.6g, %.6g].",
                    what.c_str(), fr.origin.x(), fr.origin.y(), fr.origin.z(), c.X(), c.Y(),
                    c.Z());
                substituted = buf;
            }
        }
        if (!found) {
            char buf[900];
            std::snprintf(buf, sizeof(buf),
                "%s [%.6g, %.6g, %.6g]: the bore axis through it crosses the drilled face's "
                "plane at [%.6g, %.6g, %.6g] (%.6g mm along the face normal), which is OUTSIDE "
                "the face (face centre [%.6g, %.6g, %.6g], outward normal [%.6g, %.6g, %.6g])%s "
                "— nothing there to drill. Give a point whose axis passes through refs.face, "
                "or name the face the axis does pass through.",
                what.c_str(), w.x(), w.y(), w.z(), out.at.x(), out.at.y(), out.at.z(),
                std::abs(off), fr.origin.x(), fr.origin.y(), fr.origin.z(), n.x(), n.y(), n.z(),
                body != nullptr ? " and inside no other face of the body facing the same way"
                                : "");
            throw std::runtime_error(buf);
        }
    }
    out.note = substituted;
    if (std::abs(entered_off) > kHoleWorldPointNoteMm) {
        char buf[512];
        std::snprintf(buf, sizeof(buf),
            "%s [%.6g, %.6g, %.6g] is %.6g mm off the drilled face's plane — read as a point "
            "on the bore axis and projected along the face normal to [%.6g, %.6g, %.6g].",
            what.c_str(), w.x(), w.y(), w.z(), std::abs(entered_off), out.at.x(), out.at.y(),
            out.at.z());
        out.note += (out.note.empty() ? "" : " ") + std::string(buf);
    }
    return out;
}

// A subtractive op can only remove material. An exact volume that GROWS means the kernel
// returned a broken solid (c259: a slot cut came back as 3 shells, +44 cm^3, BRepCheck
// invalid, reported ok:true). Refuse it so the feature fails and the prior body stands.
void require_cut_removed_material(const std::string& what, double before_mm3, double after_mm3) {
    const double tol = 1e-6 * std::max(1.0, std::abs(before_mm3));
    if (after_mm3 <= before_mm3 + tol) return;
    std::ostringstream os;
    os.precision(6);
    os << what << " produced a body LARGER than its target (" << before_mm3 << " -> "
       << after_mm3 << " mm^3): the kernel boolean returned an invalid solid. Nothing was "
       "changed. Move the tool off coincident/tangent faces (offset it by ~0.05 mm), or "
       "split the cut into two features that each cross fewer existing faces.";
    throw std::runtime_error(os.str());
}

int count_non_manifold_edges(const TopoDS_Shape& shape) {
    try {
        TopTools_IndexedMapOfShape emap;
        TopExp::MapShapes(shape, TopAbs_EDGE, emap);
        const auto uses = ::geom::edge_boundary_uses(shape, emap);
        int n = 0;
        for (int i = 1; i <= emap.Extent(); ++i)
            if (uses[static_cast<std::size_t>(i)].boundary > 2) ++n;
        return n;
    } catch (const Standard_Failure&) {
        return 0;
    }
}

// A cut whose tool face is exactly tangent to (or flush with) a face of the body can leave two
// regions joined along a line: an edge shared by four faces. The solid is BRepCheck-valid but
// not a manifold, so meshing, offsets and other CAD systems refuse it (a split collar whose slit
// stopped exactly at the bore radius; SolidWorks drops that cut). Warn instead of failing:
// the geometry is what was asked for, but almost never what was meant.
void warn_cut_line_contact(FeatureStatus& st, const std::string& what, const TopoDS_Shape& before,
                           const TopoDS_Shape& after) {
    const int added = count_non_manifold_edges(after) - count_non_manifold_edges(before);
    if (added <= 0) return;
    const std::string w = what + " leaves " + std::to_string(added) +
        " non-manifold edge(s): the cut tool only touches a face of the body along a line "
        "(tangent or flush), so the remaining material meets itself with zero thickness. "
        "Extend the tool ~0.05 mm past that face to cut through, or pull it back to leave "
        "material.";
    st.warning = st.warning.empty() ? w : st.warning + "; " + w;
}

// A profile outline that crosses itself still extrudes: OCCT returns an invalid solid with
// the wrong volume, and the first thing to complain is a later fillet or boolean. Say it on
// the feature that caused it. A warning, not a refusal, so existing files keep opening.
void warn_crossing_profile(FeatureStatus& st, const std::vector<TopoDS_Face>& faces,
                           const std::string& sketch) {
    for (const TopoDS_Face& face : faces) {
        const BRepCheck_Analyzer check(face);
        if (check.IsValid()) continue;
        for (TopExp_Explorer ex(face, TopAbs_WIRE); ex.More(); ex.Next()) {
            const Handle(BRepCheck_Result)& result = check.Result(ex.Current());
            if (result.IsNull()) continue;
            for (result->InitContextIterator(); result->MoreShapeInContext();
                 result->NextShapeInContext()) {
                for (const BRepCheck_Status code : result->StatusOnShape()) {
                    if (code != BRepCheck_SelfIntersectingWire) continue;
                    const std::string w = "the outline of sketch " + sketch +
                        " crosses itself, so this solid is invalid and its volume is wrong. "
                        "Put the sketch points in order around the outline so that no two "
                        "lines cross, before adding fillets, holes or booleans.";
                    st.warning = st.warning.empty() ? w : st.warning + "; " + w;
                    return;
                }
            }
        }
    }
}

// Metric fastener designation (e.g. "M3", "M2.5", "M3x0.5") -> hole bore diameter in mm.
// Clearance (ISO 273 "medium" fit) by default; tap-drill diameter when `tapped`. Returns 0 for an
// unrecognized size. This is a DETERMINISTIC standard lookup (a hole wizard does exactly this), not
// a guess — it lets a model spec a hole by fastener size the way an engineer would ("M3 clearance
// bore") instead of pre-computing 3.4mm. The feature still records the resolved numeric diameter.
double metric_hole_diameter(const std::string& designation, bool tapped) {
    size_t i = designation.find_first_of("Mm");
    if (i == std::string::npos) return 0.0;
    size_t j = i + 1;
    std::string num;
    while (j < designation.size() &&
           (std::isdigit((unsigned char)designation[j]) || designation[j] == '.'))
        num += designation[j++];
    if (num.empty()) return 0.0;
    double m = std::atof(num.c_str());
    struct Row { double m, clear, tap; };
    static const Row tbl[] = {{1.6, 1.8, 1.25}, {2, 2.4, 1.6},  {2.5, 2.9, 2.05}, {3, 3.4, 2.5},
                              {4, 4.5, 3.3},     {5, 5.5, 4.2},  {6, 6.6, 5.0},    {8, 9.0, 6.8},
                              {10, 11.0, 8.5},   {12, 13.5, 10.2}};
    for (const auto& r : tbl)
        if (std::abs(r.m - m) < 1e-6) return tapped ? r.tap : r.clear;
    return 0.0;
}

// A primitive's `axis` value: an explicit [x,y,z] vector OR an axis WORD. Matches the
// spellings picks.cpp::parse_axis_vec accepts and ADDS the SIGN — for a placement the
// direction matters (axis:"-x" grows the primitive toward -X), where a parallel/
// perpendicular pick filter only cares about the axis LINE and can ignore it. Returns
// nullopt when the value is neither form (the caller raises a naming error); the result
// is NOT normalized, so the caller can still reject a zero-length vector.
std::optional<Eigen::Vector3d> parse_signed_axis(const json& j) {
    if (j.is_array() && j.size() >= 3 && j[0].is_number() && j[1].is_number() &&
        j[2].is_number())
        return Eigen::Vector3d(j[0].get<double>(), j[1].get<double>(), j[2].get<double>());
    if (j.is_string()) {
        std::string s;
        for (char c : j.get<std::string>()) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (!std::isspace(u)) s += static_cast<char>(std::tolower(u));
        }
        if (s == "x" || s == "+x") return Eigen::Vector3d(1, 0, 0);
        if (s == "-x")             return Eigen::Vector3d(-1, 0, 0);
        if (s == "y" || s == "+y") return Eigen::Vector3d(0, 1, 0);
        if (s == "-y")             return Eigen::Vector3d(0, -1, 0);
        if (s == "z" || s == "+z" || s == "vertical") return Eigen::Vector3d(0, 0, 1);
        if (s == "-z")             return Eigen::Vector3d(0, 0, -1);
    }
    return std::nullopt;
}

// `brep_checked`: the caller already found `shape` valid with a default BRepCheck_Analyzer,
// which is all heal_brep_issues would re-run. With `source`, the body `shape` was made from,
// only the faces the two do not share are checked for zero area and self-intersection
// (geom::changed_faces).
std::string dress_geometry_rejection(const TopoDS_Shape& shape, bool* timed_out, bool brep_checked,
                                     const TopoDS_Shape* source) {
    if (timed_out) *timed_out = false;
    const std::vector<std::string> issues =
        brep_checked ? std::vector<std::string>() : heal_brep_issues(shape);
    if (!issues.empty()) {
        std::string reason = "BRepCheck failed: ";
        for (const std::string& issue : issues)
            reason += (reason.back() == ' ' ? "" : ", ") + issue;
        return reason;
    }
    try {
        TopTools_IndexedMapOfShape faces, kept;
        TopExp::MapShapes(shape, TopAbs_FACE, faces);
        if (source) TopExp::MapShapes(*source, TopAbs_FACE, kept);
        for (int fi = 1; fi <= faces.Extent(); ++fi) {
            if (kept.Contains(faces(fi))) continue;
            GProp_GProps area;
            BRepGProp::SurfaceProperties(faces(fi), area);
            if (!std::isfinite(area.Mass()) || area.Mass() <= Precision::SquareConfusion())
                return "zero-area face at face index " + std::to_string(fi - 1);
        }
        TopTools_IndexedMapOfShape solids;
        TopExp::MapShapes(shape, TopAbs_SOLID, solids);
        if (solids.IsEmpty()) return "result contains no solid";
        const auto deadline = std::chrono::steady_clock::now() + kDressValidityBudget;
        for (int si = 1; si <= solids.Extent(); ++si) {
            const ::geom::SelfCheckResult check = ::geom::check_self_intersection(
                solids(si), deadline,
                source ? ::geom::changed_faces(solids(si), *source) : ::geom::FaceFocus());
            if (check.status == ::geom::SelfCheckStatus::incomplete) {
                if (timed_out) *timed_out = true;
                return "self-intersection validation incomplete (" +
                       std::to_string(kDressValidityBudget.count()) + " s budget exceeded)";
            }
            if (check.status == ::geom::SelfCheckStatus::failed)
                return "self-intersection validation failed: " + check.error;
            if (check.found.empty()) continue;
            std::ostringstream reason;
            reason.imbue(std::locale::classic());
            reason.setf(std::ios::fixed);
            reason.precision(3);
            // Sub-shape indices mean nothing outside the checker; name where.
            const auto describe = [&](TopAbs_ShapeEnum kind, const std::array<double, 3>& at) {
                TopAbs::Print(kind, reason);
                reason << " near (" << at[0] << ", " << at[1] << ", " << at[2] << ")";
            };
            const ::geom::SelfInterference& pair = check.found.front();
            reason << "self-intersection between ";
            describe(pair.first, pair.first_at);
            reason << " and ";
            describe(pair.second, pair.second_at);
            return reason.str();
        }
    } catch (const Standard_Failure& failure) {
        const char* message = failure.GetMessageString();
        return std::string("geometry validation failed: ") +
               (message && *message ? message : failure.DynamicType()->Name());
    }
    return {};
}

std::vector<DocumentCompiler::SeedTool> DocumentCompiler::seed_tool_ops(const json& feat,
        const char* what) {
    std::vector<std::pair<std::ptrdiff_t, std::string>> ids;
    const json listed = feat.contains("seeds") ? feat.at("seeds")
                                               : json::array({req_str(feat, "seed")});
    for (const json& item : listed) {
        const std::string seed_id = item.get<std::string>();
        auto it = tool_body_of.find(seed_id);
        if (it == tool_body_of.end() || it->second.IsNull())
            throw std::runtime_error(
                std::string(what) + ": feature '" + seed_id + "' has no patternable "
                "geometry (must be an earlier boss/cut/hole, and listed before this feature)");
        ids.emplace_back(std::find(solid_order.begin(), solid_order.end(), seed_id) -
                             solid_order.begin(), seed_id);
    }
    std::stable_sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    std::vector<SeedTool> seeds;
    for (const auto& [order, seed_id] : ids)
        seeds.emplace_back(tool_body_of.at(seed_id),
                           feature_op_of.count(seed_id) ? feature_op_of[seed_id]
                                                        : std::string("add"));
    return seeds;
}

// Re-apply every seed's boolean to the running body `tgt_id` at the poses `copies_of`
// gives for its tool (the pose the seed itself occupies excluded), as feature `id`.
void DocumentCompiler::apply_pattern(const std::string& id, const char* what,
                                     const std::vector<SeedTool>& seeds, const std::string& tgt_id,
                                     const std::function<std::vector<TopoDS_Shape>(const TopoDS_Shape&)>& copies_of) {
    TopoDS_Shape res = require_solid(results, tgt_id, "target");
    // The union of every cut, the seed's own pose included. An OUTER pattern of a
    // subtractive pattern re-subtracts it per cell (Bug J1) instead of fusing the
    // grown body, which would ADD material and leave one ring.
    std::vector<TopoDS_Shape> cut_tools;
    bool adds = false;
    for (const auto& [seed_tool, seed_op] : seeds) {
        const bool cut = seed_op == "cut";
        // Lay down every copy, then ONE multi-argument boolean for the whole field
        // (a single BOPDS pass) instead of N pairwise booleans over the growing body.
        std::vector<TopoDS_Shape> copies = copies_of(seed_tool);
        res = cut ? ::geom::cut_many(res, copies) : ::geom::fuse_many(res, copies);
        if (res.IsNull())
            throw std::runtime_error(std::string(what) + " instance " +
                                     (cut ? "cut" : "fuse") + " failed");
        if (cut) {
            const TopoDS_Shape field = ::geom::fuse_many(seed_tool, copies);
            cut_tools.push_back(field.IsNull() ? seed_tool : field);
        } else {
            // build123d's `+` runs .clean() (UnifySameDomain), so abutting instances
            // that fuse flush merge their coplanar seam faces; the cut path leaves
            // seams, like build123d's `-`.
            adds = true;
            const TopoDS_Shape unified = ::geom::unify_same_domain(res);
            if (!unified.IsNull()) res = unified;
        }
        if (!copies.empty()) {
            // The seed is already a feature of its own. Record only new
            // instances, without subtracting any real overlap with the seed.
            TopoDS_Shape overlap_tool = copies.front();
            copies.erase(copies.begin());
            if (!copies.empty()) {
                try {
                    overlap_tool = ::geom::fuse_many(overlap_tool, copies);
                } catch (const Standard_Failure&) {
                    overlap_tool.Nullify();
                }
            }
            if (overlap_tool.IsNull())
                result.tool_recs.push_back(
                    ToolRec{id, "unavailable_pattern_" + seed_op, TopoDS_Shape()});
            else
                record_tool(id, cut ? "cut" : "add", overlap_tool);
        }
    }
    // The running body is consumed; the pattern result is its new state. A pattern that
    // adds anything exposes its whole grown body as op "add" (matches the oracle, so a
    // pattern of a boss-pattern replicates the full body).
    consumed.insert(tgt_id);
    source_of[id] = tgt_id;  // owner-map: pattern derives from the running body
    tool_body_of[id] = res;
    feature_op_of[id] = "add";
    if (!adds) {
        TopoDS_Shape field = cut_tools.front();
        cut_tools.erase(cut_tools.begin());
        if (!cut_tools.empty()) {
            const TopoDS_Shape all = ::geom::fuse_many(field, cut_tools);
            if (all.IsNull())
                throw std::runtime_error(std::string(what) + ": combining the cuts failed");
            field = all;
        }
        tool_body_of[id] = field;
        feature_op_of[id] = "cut";
    }
    results[id] = SolidResult{res};
    solid_order.push_back(id);
}

// In the live preview the faces beside a chamfer have already been trimmed. Only
// offer the original selector if the operation history proves a unique input for
// that displayed face. A newly generated bevel has no such input.
static json chamfer_reference_faces(const TopoDS_Shape& body, const TopoDS_Shape& result,
                                    const std::vector<TopoDS_Edge>& edges,
                                    const ::geom::OpHistoryScope& history) {
    json rows = json::array();
    if (edges.empty() || history.histories().empty()) return rows;
    TopTools_IndexedMapOfShape before, after;
    TopExp::MapShapes(body, TopAbs_FACE, before);
    TopExp::MapShapes(result, TopAbs_FACE, after);
    std::vector<int> source(after.Extent() + 1, 0);
    for (int i = 1; i <= before.Extent(); ++i) {
        TopTools_ListOfShape images;
        ::geom::op_history_images(before(i), history.histories(), images);
        for (TopTools_ListIteratorOfListOfShape it(images); it.More(); it.Next()) {
            const int j = after.FindIndex(it.Value());
            if (j) source[j] = source[j] == 0 ? i : -1;
        }
    }
    TopTools_IndexedDataMapOfShapeListOfShape adjacent;
    TopExp::MapShapesAndAncestors(body, TopAbs_EDGE, TopAbs_FACE, adjacent);
    if (!adjacent.Contains(edges.front())) return rows;
    for (TopTools_ListIteratorOfListOfShape it(adjacent.FindFromKey(edges.front()));
         it.More(); it.Next()) {
        const auto& face = it.Value();
        const auto incident = [&](const TopoDS_Edge& edge) {
            if (adjacent.Contains(edge))
                for (TopTools_ListIteratorOfListOfShape f(adjacent.FindFromKey(edge)); f.More(); f.Next())
                    if (f.Value().IsSame(face)) return true;
            return false;
        };
        if (!std::all_of(edges.begin(), edges.end(), incident)) continue;
        const int i = before.FindIndex(face);
        if (!i) continue;
        for (int j = 1; j <= after.Extent(); ++j) {
            if (source[j] != i) continue;
            json selector = make_pick_selector(body, "face", i, std::nullopt);
            if (selector.is_object())
                rows.push_back({{"face_id", j}, {"selector", std::move(selector)}});
        }
    }
    return rows;
}

std::optional<::geom::FilletResult> DocumentCompiler::known_fillet(
    const TopoDS_Shape& body, const std::vector<TopoDS_Edge>& edges, double radius) const {
    for (const CorrectedFillet& known : known_fillets) {
        if (known.result.effective_radius != radius || !known.body.IsEqual(body) ||
            !std::equal(known.edges.begin(), known.edges.end(), edges.begin(), edges.end(),
                        [](const TopoDS_Edge& a, const TopoDS_Edge& b) { return a.IsEqual(b); }))
            continue;
        if (::geom::op_history_recording()) {
            if (known.result.provenance.empty()) continue;
            ::geom::op_provenance_record(body, known.result.shape, known.result.provenance);
        }
        // As a fillet that builds at once reports itself.
        ::geom::FilletResult result = known.result;
        result.requested_radius = radius;
        result.probes = 1;
        result.tolerance_mm = 0.0;
        return result;
    }
    return std::nullopt;
}

void DocumentCompiler::build_fillet_or_chamfer(const json& feat, const std::string& id,
                                               const std::string& type, FeatureStatus& st,
                                               const ::geom::OpHistoryScope& history) {
    // normalize_feature stores params.type in hem_type to preserve the
    // feature's top-level type. An absent subtype is the legacy path.
    const std::string blend_type = feat.value("hem_type", std::string());
    if (type == "fillet" && !blend_type.empty() &&
        blend_type != "constant" && blend_type != "variable")
        throw std::runtime_error("fillet type '" + blend_type + "' is not supported");
    if (type == "chamfer" && !blend_type.empty() &&
        blend_type != "symmetric" && blend_type != "asymmetric" &&
        blend_type != "distance_angle" && blend_type != "vertex")
        throw std::runtime_error("chamfer type '" + blend_type + "' is not supported");
    if (type == "fillet" && blend_type == "variable" &&
        (!feat.contains("radius2") || feat.at("radius2").is_null()))
        throw std::runtime_error("fillet: radius2 is required for variable type");
    if (type == "chamfer" && blend_type == "asymmetric" &&
        (!feat.contains("length2") || feat.at("length2").is_null()))
        throw std::runtime_error("chamfer: length2 is required for asymmetric type");
    const std::string body_id = body_ref(feat);
    if (body_id.empty())
        throw std::runtime_error(type + ": no body ref and no current body");
    const TopoDS_Shape& body = require_solid(results, body_id, "body");
    std::optional<Eigen::Vector3d> dir = opt_vec3(feat, "dir");

    // An "edges" key (a single selector object, or a non-empty json array of
    // selectors) routes to the edge-SELECTOR path: each selector is resolved
    // against the body's live B-rep topology (doc/picks::resolve_edge_picks).
    // A fillet rejects any dangling selector instead of committing a subset.
    // When "edges" is absent the legacy `dir`-filter path is used.
    auto edges_it = feat.find("edges");
    const bool has_edge_sel =
        edges_it != feat.end() &&
        (edges_it->is_object() ||
         (edges_it->is_array() && !edges_it->empty()));
    if (type == "fillet" && edges_it != feat.end() && !edges_it->is_null() &&
        !has_edge_sel)
        throw std::runtime_error("fillet: edges must contain at least one edge selector or query");
    if (!blend_type.empty() && blend_type != "vertex" && !has_edge_sel)
        throw std::runtime_error(type + ": refs.edges required for type '" +
                                 blend_type + "'");
    // Reject a selector that names a non-existent feature (Bug K4) before any
    // resolution — a stale owner/feature ref would otherwise score against the
    // wrong edge and silently mutilate the body (an open shell that reports ok).
    if (has_edge_sel) validate_selector_refs(*edges_it, type.c_str());

    std::optional<std::vector<TopoDS_Edge>> picked;
    // "The vertical edges" of a drilled part also matches the seams of its holes,
    // which no one sees or means. A query that matches real edges too leaves
    // them out; one that matches only seams still fails with that reason.
    int n_seams = 0;
    auto query_edges = [&](const json& query) {
        chudware::doc::QueryPicks qp = chudware::doc::resolve_geom_query(body, query);
        if (type != "fillet" || !qp.error.empty()) return qp;
        auto real = ::geom::blendable_only(body, qp.edges);
        if (!real.empty() && real.size() < qp.edges.size()) {
            n_seams += static_cast<int>(qp.edges.size() - real.size());
            qp.edges = std::move(real);
        }
        return qp;
    };
    int n_dangling = 0;   // chamfer retains its existing partial-pick behavior
    auto reject_dangling_fillet = [&](const chudware::doc::EdgePicks& picks) {
        if (type != "fillet" || picks.dangling.empty()) return;
        std::string reason = "fillet: selected edge selector(s) dangling; re-pick: ";
        for (const auto& dangling : picks.dangling) {
            if (reason.back() != ' ') reason += "; ";
            reason += dangling;
        }
        throw std::runtime_error(reason);
    };
    auto resolve_selected_edges = [&](const json& selectors,
                                      const std::vector<std::size_t>* source_indices) {
        if (type != "fillet" || !selectors.is_array())
            return chudware::doc::resolve_edge_picks(body, selectors);
        auto map_reasons = [](chudware::doc::EdgePicks& picks,
                              const std::vector<std::size_t>& source) {
            // EdgePicks identifies failures by index in the submitted
            // selector array. Preserve the original positions if queries
            // or duplicate selectors were removed before that submission.
            for (std::string& reason : picks.dangling) {
                for (std::size_t i = 0; i < source.size(); ++i) {
                    const std::string prefix = "edges[" + std::to_string(i) + "]:";
                    if (reason.compare(0, prefix.size(), prefix) == 0) {
                        reason.replace(0, prefix.size(),
                                       "edges[" + std::to_string(source[i]) + "]:");
                        break;
                    }
                }
            }
        };
        // Identical selectors denote the same pick. Resolving them as
        // separate claims can assign the second to a different edge.
        for (auto it = selectors.begin(); it != selectors.end(); ++it) {
            if (std::find(selectors.begin(), it, *it) != it) {
                json unique = json::array();
                std::vector<std::size_t> source;
                for (std::size_t i = 0; i < selectors.size(); ++i) {
                    const json& selector = selectors[i];
                    if (std::find(unique.begin(), unique.end(), selector) != unique.end())
                        continue;
                    unique.push_back(selector);
                    source.push_back(source_indices ? (*source_indices)[i] : i);
                }
                auto picks = chudware::doc::resolve_edge_picks(body, unique);
                map_reasons(picks, source);
                return picks;
            }
        }
        auto picks = chudware::doc::resolve_edge_picks(body, selectors);
        if (source_indices) map_reasons(picks, *source_indices);
        return picks;
    };
    // A semantic geometry QUERY ({"of":"edge",...}) lets the agent name edges
    // it cannot click — "all edges", "the vertical edges", "the top rim". It
    // expands against the LIVE body to concrete unique edges (doc/picks).
    // A LIST may MIX queries and plain selectors — e.g. "chamfer both ends" =
    // [{"of":"edge","side":"+z"},{"of":"edge","side":"-z"}]. Detect any query
    // element and resolve each entry appropriately, unioning (deduped) the edges.
    const bool list_has_query =
        has_edge_sel && edges_it->is_array() &&
        std::any_of(edges_it->begin(), edges_it->end(),
                    [](const json& e) { return chudware::doc::is_geom_query(e); });
    if (has_edge_sel && chudware::doc::is_geom_query(*edges_it)) {
        chudware::doc::QueryPicks qp = query_edges(*edges_it);
        if (!qp.error.empty())
            throw std::runtime_error(type + ": " + qp.error);
        if (qp.edges.empty())
            throw std::runtime_error(type + ": edge query matched no edges");
        picked = std::move(qp.edges);
    } else if (list_has_query) {
        std::vector<TopoDS_Edge> all;
        TopTools_IndexedMapOfShape seen;
        json plain = json::array();
        std::vector<std::size_t> plain_indices;
        for (std::size_t edge_index = 0; edge_index < edges_it->size(); ++edge_index) {
            const json& el = (*edges_it)[edge_index];
            if (chudware::doc::is_geom_query(el)) {
                chudware::doc::QueryPicks qp = query_edges(el);
                if (!qp.error.empty())
                    throw std::runtime_error(type + ": " +
                        (type == "fillet" ? "edges[" + std::to_string(edge_index) + "]: " : "") +
                        qp.error);
                if (type == "fillet" && qp.edges.empty())
                    throw std::runtime_error("fillet: edges[" +
                        std::to_string(edge_index) + "] query matched no edges");
                for (const TopoDS_Edge& e : qp.edges) {
                    if (!seen.Contains(e)) {
                        seen.Add(e);
                        all.push_back(e);
                    }
                }
            } else {
                plain.push_back(el);  // batch the concrete selectors below
                if (type == "fillet") plain_indices.push_back(edge_index);
            }
        }
        if (!plain.empty()) {
            chudware::doc::EdgePicks picks = resolve_selected_edges(
                plain, type == "fillet" ? &plain_indices : nullptr);
            reject_dangling_fillet(picks);
            n_dangling += (int)picks.dangling.size();
            for (const TopoDS_Edge& e : picks.edges) {
                if (!seen.Contains(e)) {
                    seen.Add(e);
                    all.push_back(e);
                }
            }
        }
        if (all.empty())
            throw std::runtime_error(type + ": edge query/selectors matched no edges");
        picked = std::move(all);
    } else if (has_edge_sel) {
        chudware::doc::EdgePicks picks = resolve_selected_edges(*edges_it, nullptr);
        reject_dangling_fillet(picks);
        n_dangling = (int)picks.dangling.size();
        // Chamfer retains its previous partial-selector behavior. Fillet
        // selectors were checked above and must all resolve.
        if (picks.edges.empty()) {
            std::string msg = type + ": none of the selected edges could be located on "
                "the body";
            if (n_dangling)
                msg += " (" + std::to_string(n_dangling) + " selector(s) dangling)";
            throw std::runtime_error(msg);
        }
        picked = std::move(picks.edges);
    }
    std::vector<TopoDS_Vertex> picked_vertices;
    if (type == "chamfer" && blend_type == "vertex") {
        auto vit = feat.find("vertices");
        if (vit == feat.end() ||
            !(vit->is_object() || (vit->is_array() && !vit->empty())))
            throw std::runtime_error("chamfer: refs.vertices required for type 'vertex'");
        validate_selector_refs(*vit, "chamfer");
        TopTools_IndexedMapOfShape vertices;
        TopExp::MapShapes(body, TopAbs_VERTEX, vertices);
        std::vector<chudware::doc::TopoInfo> infos;
        infos.reserve(vertices.Extent());
        for (int vi = 1; vi <= vertices.Extent(); ++vi) {
            const gp_Pnt p = BRep_Tool::Pnt(TopoDS::Vertex(vertices(vi)));
            chudware::doc::TopoInfo info;
            info.kind = "vertex";
            info.index = vi - 1;
            info.hint_index = vi - 1;
            info.centroid = Eigen::Vector3d(p.X(), p.Y(), p.Z());
            infos.push_back(std::move(info));
        }
        const double diag = chudware::doc::bbox_diag(body);
        TopTools_IndexedMapOfShape selected_vertices;
        auto add_vertex = [&](const json& sel) {
            auto idx = chudware::doc::resolve_with_hint_fallback(sel, infos, diag);
            if (!idx)
                throw std::runtime_error("chamfer: vertex selector dangling");
            selected_vertices.Add(vertices(*idx + 1));
        };
        if (vit->is_array()) {
            for (const json& sel : *vit) add_vertex(sel);
        } else {
            add_vertex(*vit);
        }
        picked_vertices.reserve(selected_vertices.Extent());
        for (int vi = 1; vi <= selected_vertices.Extent(); ++vi)
            picked_vertices.push_back(TopoDS::Vertex(selected_vertices(vi)));
    }

    // EMPTY-QUERY guard (Bug A4): if an edge selector/query was given but
    // resolved to NO edges, fail with a distinct "no edges matched" message
    // FIRST — BEFORE the size-feasibility path below, whose "N mm is too large
    // for the selected edge(s)" message is misleading when in fact nothing was
    // selected. (The query paths above already reject most empty cases; this is
    // the catch-all so an empty resolved set can never surface as "too large".)
    if (picked && picked->empty())
        throw std::runtime_error(type + ": no edges matched the query");

    TopoDS_Shape out;
    int n_dropped = 0;      // chamfer picks that could not be beveled
    double blend_size = 0.0;  // radius / distance in millimeters
    std::optional<::geom::FilletResult> fillet_result;
    const char* size_key = type == "fillet" ? "radius" : "distance";
    if (!feat.contains(size_key) || feat.at(size_key).is_null())
        throw std::runtime_error(type + ": missing required " +
                                 (type == "fillet" ? std::string("radius")
                                                   : std::string("distance/length")));
    blend_size = num_or_expr(feat.at(size_key), env);
    if (type == "fillet" && !std::isfinite(blend_size))
        throw std::runtime_error("fillet: radius must be finite");
    if (type == "chamfer" && !(blend_size > 0.0))
        throw std::runtime_error("chamfer distance must be > 0");
    double chamfer_angle = 0.0;
    std::optional<TopoDS_Face> chamfer_reference_face;
    if (type == "chamfer" && blend_type == "distance_angle") {
        if (!feat.contains("angle") || feat.at("angle").is_null())
            throw std::runtime_error("chamfer: angle is required for distance_angle");
        const double angle_degrees = num_or_expr(feat.at("angle"), env);
        if (!(angle_degrees > 0.0 && angle_degrees < 90.0))
            throw std::runtime_error("chamfer: angle must be between 0 and 90 degrees");
        chamfer_angle = radians(angle_degrees);
        auto ref_it = feat.find("reference_face");
        if (ref_it != feat.end() && !ref_it->is_null()) {
            validate_selector_refs(*ref_it, "reference_face");
            TopoDS_Face face;
            if (chudware::doc::is_geom_query(*ref_it)) {
                chudware::doc::QueryPicks qp =
                    chudware::doc::resolve_geom_query(body, *ref_it);
                if (!qp.error.empty() || qp.faces.size() != 1)
                    throw std::runtime_error("chamfer: reference_face must resolve to one face");
                face = qp.faces.front();
            } else {
                chudware::doc::FacePicks fp =
                    chudware::doc::resolve_face_picks(body, *ref_it, "reference_face");
                if (!fp.dangling.empty() || fp.faces.size() != 1)
                    throw std::runtime_error("chamfer: reference_face must resolve to one face");
                face = fp.faces.front();
            }
            TopTools_IndexedDataMapOfShapeListOfShape adjacent;
            TopExp::MapShapesAndAncestors(body, TopAbs_EDGE, TopAbs_FACE, adjacent);
            for (const TopoDS_Edge& edge : *picked) {
                bool found = false;
                if (adjacent.Contains(edge)) {
                    const TopTools_ListOfShape& faces = adjacent.FindFromKey(edge);
                    for (TopTools_ListIteratorOfListOfShape it(faces); it.More(); it.Next())
                        if (it.Value().IsSame(face)) { found = true; break; }
                }
                if (!found)
                    throw std::runtime_error(
                        "chamfer: reference_face must be adjacent to every selected edge");
            }
            chamfer_reference_face = face;
        }
    }
    // The pre-existing tiny-distance pass-through is chamfer-only. A
    // fillet must always produce a real blend on every selected edge.
    const bool sub_tolerance = type == "chamfer" && blend_size < 1e-7;
    if (sub_tolerance) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
            "chamfer %.3g below tolerance; no material removed", blend_size);
        st.warning = buf;
        out = body;
    } else if (type == "fillet") {
        std::optional<double> radius2;
        if ((blend_type.empty() || blend_type == "variable") &&
            feat.contains("radius2") && !feat.at("radius2").is_null()) {
            const double requested = num_or_expr(feat.at("radius2"), env);
            if (!std::isfinite(requested))
                throw std::runtime_error("fillet: radius2 must be finite");
            // No subtype keeps the legacy absent/zero/equal constant
            // interpretation. A nonzero unequal radius2 selects the
            // variable law even when the endpoints differ only slightly.
            // Explicit variable mode always retains its endpoint law.
            if (blend_type == "variable" ||
                (picked && requested != 0.0 && requested != blend_size))
                radius2 = requested;
        }
        auto bk_src = body_kinds.find(body_id);
        const bool src_is_surface =
            bk_src != body_kinds.end() && bk_src->second == "surface";
        ::geom::FilletValidation validate;
        if (!src_is_surface)
            validate = {::geom::FilletValidationPolicy::document_solid,
                        &validate_fillet_solid};
        const bool exact = feat.value("exact", false);
        if (picked && !radius2) fillet_result = known_fillet(body, *picked, blend_size);
        if (!fillet_result) fillet_result = picked
            ? ::geom::fillet_edges(body, blend_size, *picked, radius2, validate, exact)
            : ::geom::fillet_edges(body, blend_size, dir, radius2, validate, exact);
        const auto& result = *fillet_result;
        if (result.failure != ::geom::FilletFailure::none || result.shape.IsNull())
            throw std::runtime_error("fillet: " +
                (result.reason.empty()
                    ? std::string("could not construct a valid blend on every selected edge; revise the radius or selection")
                    : result.reason));
        if (result.selected_edges <= 0 ||
            result.covered_edges != result.selected_edges ||
            (picked && result.selected_edges != static_cast<int>(picked->size())) ||
            result.requested_radius != blend_size ||
            result.requested_radius2 != radius2 ||
            !std::isfinite(result.effective_radius) || result.effective_radius <= 0.0 ||
            result.effective_radius2.has_value() != radius2.has_value() ||
            (result.effective_radius2 &&
             (!std::isfinite(*result.effective_radius2) || *result.effective_radius2 <= 0.0)) ||
            !std::isfinite(result.tolerance_mm) || result.tolerance_mm < 0.0 ||
            result.probes <= 0)
            throw std::runtime_error(
                "fillet: kernel did not produce a valid result covering every selected edge");
        out = result.shape;
        blend_size = result.effective_radius;
    } else {
        const double distance = blend_size;
        // Two-distance (asymmetric) chamfer (dress.py): leg d1 on one face, d2
        // on the other, active when length2 > 0 and differs from length. Needs
        // picked edges (the asymmetric Add references a specific incident face).
        double length2 = ((blend_type.empty() || blend_type == "asymmetric") &&
                          feat.contains("length2"))
            ? num_or_expr(feat.at("length2"), env) : 0.0;
        const bool asym = (blend_type.empty() || blend_type == "asymmetric") &&
                          picked && length2 > 0.0 &&
                          std::abs(length2 - distance) > 1e-9;
        if (blend_type == "vertex") {
            std::string vertex_diag;
            out = ::geom::chamfer_vertices(body, distance, picked_vertices, &vertex_diag);
            if (out.IsNull())
                throw std::runtime_error("chamfer: " +
                    (vertex_diag.empty() ? std::string("vertex corner cut failed")
                                         : vertex_diag));
        } else if (blend_type == "distance_angle")
            out = ::geom::chamfer_edges_distance_angle(body, distance, chamfer_angle,
                                                        *picked, chamfer_reference_face,
                                                        &n_dropped);
        else if (asym)
            out = ::geom::chamfer_edges_two_distance(body, distance, length2, *picked,
                                                     &n_dropped);
        else
            out = picked ? ::geom::chamfer_edges(body, distance, *picked, &n_dropped)
                         : ::geom::chamfer_edges(body, distance, dir);
    }
    if (out.IsNull()) {
        // A null kernel result does not establish size feasibility.
        if (picked && !picked->empty()) {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                "%s: could not construct a valid closed blend at %.4g mm on the "
                "selected edge(s); size feasibility is undetermined. Inspect edge "
                "continuity and supporting faces, or change the selection or %s",
                type.c_str(), blend_size,
                type == "fillet" ? "radius" : "distance");
            throw std::runtime_error(buf);
        }
        throw std::runtime_error(type + " produced an empty shape");
    }
    // Chamfers retain their existing partial-edge behavior.
    if (type == "chamfer" && !sub_tolerance && picked &&
        n_dropped * 2 > static_cast<int>(picked->size())) {
        char tbuf[224];
        std::snprintf(tbuf, sizeof(tbuf),
            "%s: %.4g mm is too large for this body — %d of %d selected edge(s) "
            "couldn't be %s. Reduce the %s or select fewer edges.",
            type.c_str(), blend_size, n_dropped, static_cast<int>(picked->size()),
            "chamfered",
            type == "fillet" ? "radius" : "distance");
        throw std::runtime_error(tbuf);
    }
    // Chamfer reports any edges dropped or dangling selectors.
    if (type == "chamfer" && !sub_tolerance && picked &&
        (n_dropped > 0 || n_dangling > 0)) {
        const int requested = (int)picked->size() + n_dangling;
        const int chamfered = (int)picked->size() - n_dropped;
        char buf[240];
        const char* sz = type == "fillet" ? "radius" : "distance";
        if (n_dangling > 0 && n_dropped > 0)
            std::snprintf(buf, sizeof(buf),
                "chamfered %d of %d edge(s) at %.4g mm; %d too tight, %d couldn't be "
                "located - lower the %s or re-pick those edge(s)",
                chamfered, requested, blend_size, n_dropped, n_dangling, sz);
        else if (n_dropped > 0)
            std::snprintf(buf, sizeof(buf),
                "chamfered %d of %d edge(s) at %.4g mm; %d too tight - lower the %s or "
                "deselect those edge(s)",
                chamfered, requested, blend_size, n_dropped, sz);
        else
            std::snprintf(buf, sizeof(buf),
                "chamfered %d of %d edge(s); %d selector(s) couldn't be located - re-pick "
                "those edge(s)",
                chamfered, requested, n_dangling);
        st.warning = buf;
    }

    // Final validation for every dress result. A fillet whose returned
    // shape already passed validate_fillet_solid skips the repeated
    // whole-body self-intersection check (the dominant cost of a long
    // fillet history). Surface sources remain exempt from solid closure
    // checks, as does the chamfer-only pass-through.
    {
        auto bk_src = body_kinds.find(body_id);
        const bool src_is_surface =
            bk_src != body_kinds.end() && bk_src->second == "surface";
        if (!src_is_surface && !sub_tolerance && !::geom::is_watertight(out)) {
            char obuf[256];
            std::snprintf(obuf, sizeof(obuf),
                "%s produced an open/invalid body — some edges are too tight at %.4g mm "
                "to reseal the surface (the result has free edges / is not a closed "
                "solid). Reduce the %s or select fewer edges.",
                type.c_str(), blend_size,
                type == "fillet" ? "radius" : "distance");
            throw std::runtime_error(obuf);
        }
        if (!src_is_surface && !sub_tolerance &&
            !(fillet_result && fillet_result->document_validated)) {
            // The chamfer builders for picked edges return only bodies that passed BRepCheck.
            const bool brep_checked = type == "chamfer" && picked && blend_type != "vertex";
            const std::string rejection =
                dress_geometry_rejection(out, nullptr, brep_checked, &body);
            if (!rejection.empty())
                throw std::runtime_error(
                    type + " at " + std::to_string(blend_size) +
                    " mm produced invalid geometry: " + rejection +
                    ". Reduce the " + (type == "fillet" ? "radius" : "distance") +
                    " or revise the selected edges; the preceding body is unchanged.");
        }
        if (!src_is_surface && !sub_tolerance) valid_bodies.Add(out);
    }
    if (fillet_result) {
        const auto& result = *fillet_result;
        bool lower = result.effective_radius > result.requested_radius;
        bool upper = result.effective_radius < result.requested_radius;
        if (result.requested_radius2 && result.effective_radius2) {
            lower = lower || *result.effective_radius2 > *result.requested_radius2;
            upper = upper || *result.effective_radius2 < *result.requested_radius2;
        }
        const char* adjustment = lower && upper ? "both" : lower ? "lower" :
                                 upper ? "upper" : "none";
        st.data = {{"fillet", {
            {"requested", {{"radius", result.requested_radius},
                           {"radius2", result.requested_radius2
                               ? json(*result.requested_radius2) : json(nullptr)}}},
            {"effective", {{"radius", result.effective_radius},
                           {"radius2", result.effective_radius2
                               ? json(*result.effective_radius2) : json(nullptr)}}},
            {"adjustment", adjustment},
            {"selected_edges", result.selected_edges},
            {"covered_edges", result.covered_edges},
            {"tolerance_mm", result.tolerance_mm},
            {"probes", result.probes}
        }}};
        if (n_seams) st.data["fillet"]["seams_left_out"] = n_seams;
        if (lower || upper) {
            char buf[256];
            if (result.requested_radius2) {
                std::snprintf(buf, sizeof(buf),
                    "fillet radii adjusted from %.12g, %.12g mm to %.12g, %.12g mm",
                    result.requested_radius, *result.requested_radius2,
                    result.effective_radius, *result.effective_radius2);
            } else {
                std::snprintf(buf, sizeof(buf),
                    "fillet radius adjusted from %.12g mm to %.12g mm",
                    result.requested_radius, result.effective_radius);
                if (picked && cache) corrected_fillets.push_back({body, *picked, result});
            }
            st.warning = buf;
        }
    }

    if (type == "chamfer" && blend_type == "distance_angle" && picked && !sub_tolerance) {
        json faces = chamfer_reference_faces(body, out, *picked, history);
        if (!faces.empty()) st.data["chamfer_reference_faces"] = std::move(faces);
    }

    // Dress-up REPLACES the source body (SolidWorks-style): the rounded /
    // beveled solid is the current state of that body in the tree. Recording
    // `source_of` here (it was previously omitted) is what lets the owner-map
    // diff keep the unchanged faces with the ORIGINAL feature instead of
    // attributing the whole body to this dress feature (P14).
    consumed.insert(body_id);

    source_of[id] = body_id;  // owner-map: derives from the input body
    results[id] = SolidResult{out};
    solid_order.push_back(id);
    st.ok = true;
}

void DocumentCompiler::build_linear_pattern(const json& feat, const std::string& id, FeatureStatus& st) {
    // Replicate the SEED feature's TOOL BODY on a 1-D row (or 2-D grid),
    // re-applying its boolean to the running body — so a patterned boss fuses
    // N times and a patterned cut/hole subtracts N times (N holes), exactly
    // like SolidWorks. Instance (0,0) IS the seed already baked into the
    // running body, so we only place the additional cells. Port of
    // engine/doc/features/pattern.py's geometry strategy in the id-ref model
    // (no skip / vary / bidirectional).
    const std::vector<SeedTool> seeds = seed_tool_ops(feat, "linear pattern");
    // The running body that already contains instance (0,0) (= bodies[-1]).
    const std::string tgt_id = current_solid_id();
    if (tgt_id.empty())
        throw std::runtime_error("linear pattern: no body to pattern");

    const int count1 =
        static_cast<int>(std::lround(num_or_expr(feat.at("count1"), env)));
    if (count1 < 1)
        throw std::runtime_error("linear pattern count1 must be >= 1");
    const double spacing1 = num_or_expr(feat.at("spacing1"), env);
    // Non-zero spacing guard (Bug B2): spacing1 == 0 with count1 >= 2 stacks
    // every copy on top of the seed (coincident bodies) — accepted silently
    // before. Mirror the count1 >= 1 guard above.
    if (count1 >= 2 && !(std::abs(spacing1) > 0.0))
        throw std::runtime_error(
            "linear_pattern: spacing must be non-zero when count >= 2");
    Eigen::Vector3d dir1 = req_vec3(feat, "dir1");
    if (!(dir1.norm() > 1e-12))
        throw std::runtime_error("linear pattern dir1 has zero length");
    dir1.normalize();

    // Optional second direction -> a 2-D grid. Absent dir2 keeps count2 = 1.
    const bool has_dir2 = feat.contains("dir2");
    int count2 = 1;
    double spacing2 = 0.0;
    Eigen::Vector3d dir2(0.0, 0.0, 0.0);
    if (has_dir2) {
        count2 = feat.contains("count2")
            ? static_cast<int>(std::lround(num_or_expr(feat.at("count2"), env)))
            : 1;
        if (count2 < 1)
            throw std::runtime_error("linear pattern count2 must be >= 1");
        spacing2 = feat.contains("spacing2")
            ? num_or_expr(feat.at("spacing2"), env) : 0.0;
        // Non-zero spacing guard for the second direction (Bug B2).
        if (count2 >= 2 && !(std::abs(spacing2) > 0.0))
            throw std::runtime_error(
                "linear_pattern: spacing must be non-zero when count >= 2");
        dir2 = req_vec3(feat, "dir2");
        if (!(dir2.norm() > 1e-12))
            throw std::runtime_error("linear pattern dir2 has zero length");
        dir2.normalize();
    }

    if (count1 * count2 < 2)
        throw std::runtime_error("linear pattern needs at least 2 instances");
    // INSTANCE CAP (Bug K1): a runaway count (e.g. 100x100 = 10000 cells)
    // builds tens of thousands of boolean ops and used to HANG the whole MCP
    // server (wiping every session doc). Reject an over-large field LOUDLY and
    // BEFORE any expensive geometry runs. The cap is generous (4000) — far
    // above any real part — so legitimate patterns are never blocked.
    {
        const long long total = static_cast<long long>(count1) * count2;
        if (total > kPatternInstanceLimit)
            throw std::runtime_error(
                "pattern: " + std::to_string(total) +
                " instances exceeds the limit (" +
                std::to_string(kPatternInstanceLimit) + "); reduce the count");
    }

    // Lay copies of each seed TOOL at i*spacing1*dir1 (+ j*spacing2*dir2).
    apply_pattern(id, "linear pattern", seeds, tgt_id, [&](const TopoDS_Shape& tool) {
        std::vector<TopoDS_Shape> copies;
        copies.reserve((size_t)count1 * count2);
        for (int i = 0; i < count1; ++i) {
            for (int j = 0; j < count2; ++j) {
                if (i == 0 && j == 0) continue;  // the seed instance
                Eigen::Vector3d offset = dir1 * (i * spacing1);
                if (has_dir2) offset += dir2 * (j * spacing2);
                copies.push_back(::geom::translate_copy(tool, offset));
            }
        }
        return copies;
    });
    st.ok = true;
}

void DocumentCompiler::build_circular_pattern(const json& feat, const std::string& id, FeatureStatus& st) {
    // Replicate the SEED feature's TOOL BODY around an axis, re-applying its
    // boolean. k=0 is the seed (already in the running body); copies
    // k=1..count-1 are rotated by step_deg*k. A patterned cut/hole bores N
    // radial holes; a patterned boss fuses N copies. Mirrors pattern.py.
    const std::vector<SeedTool> seeds = seed_tool_ops(feat, "circular pattern");
    const std::string tgt_id = current_solid_id();
    if (tgt_id.empty())
        throw std::runtime_error("circular pattern: no body to pattern");

    const int count =
        static_cast<int>(std::lround(num_or_expr(feat.at("count"), env)));
    if (count < 2)
        throw std::runtime_error("circular pattern count must be >= 2");
    // INSTANCE CAP (Bug K1): reject a runaway count before the build.
    if (static_cast<long long>(count) > kPatternInstanceLimit)
        throw std::runtime_error(
            "pattern: " + std::to_string(count) +
            " instances exceeds the limit (" +
            std::to_string(kPatternInstanceLimit) + "); reduce the count");

    // Angle is in DEGREES (SolidWorks + pattern.py convention), the same unit
    // as revolve's angle.
    const double angle_deg = feat.contains("angle")
        ? num_or_expr(feat.at("angle"), env) : 360.0;
    const bool equal_spacing = feat.value("equal_spacing", true);
    // equal_spacing: instances fill the total angle (a full 360 wraps
    // cleanly); otherwise `angle` is the increment between instances.
    const double step_deg = equal_spacing ? angle_deg / count : angle_deg;

    const std::pair<Eigen::Vector3d, Eigen::Vector3d> axis = turning_axis(feat, "circular_pattern");

    apply_pattern(id, "circular pattern", seeds, tgt_id, [&](const TopoDS_Shape& tool) {
        std::vector<TopoDS_Shape> copies;
        copies.reserve((size_t)(count - 1));
        for (int k = 1; k < count; ++k)
            copies.push_back(::geom::rotate_copy(
                tool, axis.first, axis.second, radians(step_deg * k)));
        return copies;
    });
    st.ok = true;
}

void DocumentCompiler::build_mirror(const json& feat, const std::string& id, const std::string& type,
                                    FeatureStatus& st) {
    // Reflect a referenced solid body across a plane, then either FUSE the
    // reflection into the body (merge:true, the default — SolidWorks "Mirror
    // bodies" with Merge on) or keep it as a SEPARATE new body (merge:false).
    // The plane comes from a FACE SELECTOR ({"kind":"face",...} resolved
    // against the body's live topology) or an explicit plane_point/normal —
    // the simplified id-ref port of engine/doc/features/pattern.py::compile_mirror.
    std::vector<std::string> body_ids;
    if (auto picked = feat.find("bodies"); picked != feat.end() && picked->is_array())
        for (const json& one : *picked) {
            const std::string picked_id = selector_owner_id(one);
            if (picked_id.empty())
                throw std::runtime_error("mirror: refs.bodies: " + one.dump() +
                                         " is not a body selector or feature id");
            if (consumed.count(picked_id)) {
                const std::string owner = live_owner_of(picked_id).second;
                throw std::runtime_error(
                    "mirror: body '" + picked_id + "' was merged into another body" +
                    (owner.empty() ? "" : "; it currently lives in body '" + owner + "'"));
            }
            if (std::find(body_ids.begin(), body_ids.end(), picked_id) == body_ids.end())
                body_ids.push_back(picked_id);
        }
    if (body_ids.empty()) body_ids.push_back(body_ref(feat));
    const std::string& body_id = body_ids.front();
    if (body_id.empty())
        throw std::runtime_error(type + ": no body ref and no current body");
    const TopoDS_Shape& body = require_solid(results, body_id, "body");

    // Resolve the mirror plane to (point, unit normal).
    Eigen::Vector3d point, normal;
    auto plane_it = feat.find("plane");
    const bool face_plane =
        plane_it != feat.end() && plane_it->is_object() &&
        plane_it->value("kind", std::string()) == "face";
    if (face_plane) {
        validate_selector_refs(*plane_it, "mirror plane");  // Bug K4
        chudware::doc::FacePicks fp =
            chudware::doc::resolve_face_picks(body, *plane_it, "plane");
        if (!fp.dangling.empty()) {
            std::string msg = "mirror: plane selector dangling: ";
            for (std::size_t k = 0; k < fp.dangling.size(); ++k) {
                if (k) msg += "; ";
                msg += fp.dangling[k];
            }
            throw std::runtime_error(msg);
        }
        if (fp.faces.empty())
            throw std::runtime_error("mirror: plane face not resolved");
        BRepAdaptor_Surface surf(fp.faces[0]);
        if (surf.GetType() != GeomAbs_Plane)
            throw std::runtime_error("mirror: selected face is not planar");
        gp_Pln pln = surf.Plane();
        gp_Pnt loc = pln.Location();
        gp_Dir dir = pln.Axis().Direction();
        point = Eigen::Vector3d(loc.X(), loc.Y(), loc.Z());
        normal = Eigen::Vector3d(dir.X(), dir.Y(), dir.Z());
    } else {
        point = req_vec3(feat, "plane_point");
        normal = req_vec3(feat, "plane_normal");
        if (!(normal.norm() > 1e-12))
            throw std::runtime_error("mirror: plane_normal has zero length");
        normal.normalize();
    }

    if (feat.contains("seed")) {
        // FEATURE MIRROR (SolidWorks "Features to Mirror", the oracle's
        // refs.features path): reflect each SEED feature's TOOL body across the
        // plane and re-apply its boolean to the running body — a mirrored cut
        // bores the reflected hole, a mirrored boss fuses the reflected boss.
        // (A whole-body reflect+fuse would be wrong for a subtractive seed.)
        TopoDS_Shape out = body;
        for (const auto& [seed_tool, seed_op] : seed_tool_ops(feat, "mirror")) {
            const bool cut = seed_op == "cut";
            TopoDS_Shape rtool = ::geom::mirror_copy(seed_tool, point, normal);
            if (rtool.IsNull())
                throw std::runtime_error("mirror: reflecting the seed feature "
                                         "produced an empty shape");
            out = cut ? ::geom::cut_unify(out, rtool) : ::geom::fuse_unify(out, rtool);
            if (out.IsNull())
                throw std::runtime_error(std::string("mirror: feature mirror ") +
                    (cut ? "cut" : "fuse") + " produced an empty shape");
            record_tool(id, cut ? "cut" : "add", rtool);
        }
        consumed.insert(body_id);
        source_of[id] = body_id;
        tool_body_of[id] = out;
        feature_op_of[id] = "add";
        results[id] = SolidResult{out};
        solid_order.push_back(id);
        st.ok = true;
    } else {
        const bool merge = feat.value("merge", true);
        for (std::size_t k = 0; k < body_ids.size(); ++k) {
            const std::string pid =
                body_ids.size() == 1 ? id : id + "#" + std::to_string(k);
            const TopoDS_Shape original = require_solid(results, body_ids[k], "body");
            TopoDS_Shape reflected = ::geom::mirror_copy(original, point, normal);
            if (reflected.IsNull())
                throw std::runtime_error("mirror produced an empty reflection");
            if (merge) {
                // Union the reflection into the body; the body is consumed (the
                // merged solid is its new current state in the tree). build123d's
                // mirror merge runs .clean() (UnifySameDomain), so the seam where
                // the two flush halves meet collapses — match the face count.
                TopoDS_Shape out = ::geom::fuse_unify(original, reflected);
                if (out.IsNull())
                    throw std::runtime_error("mirror union (fuse) produced an empty shape");
                consumed.insert(body_ids[k]);
                results[pid] = SolidResult{out};
            } else {
                // The reflection is a NEW standalone body; the original body is
                // NOT consumed, so BOTH survive.
                results[pid] = SolidResult{reflected};
            }
            record_tool(id, "add", reflected);
            solid_order.push_back(pid);
        }
        st.ok = true;
    }
}

void DocumentCompiler::build_transform(const json& feat, const std::string& id, const std::string& type,
                                       FeatureStatus& st) {
    // Move/rotate a body in space — translate + rotate (axis+angle about a pivot).
    // Works on ANY solid (a lofted fuselage, an extruded wing), not just primitives'
    // `at`, so separate components can be placed into a shared frame for assembly
    // (fixes the "no way to position a non-primitive body" gap). `body` targets an
    // earlier feature id; default is the current running body. `copy:true` keeps the
    // original and adds a transformed DUPLICATE as a new body (assembly instancing);
    // default moves the body in place (the source is consumed).
    const std::string body_id = body_ref(feat);
    if (body_id.empty())
        throw std::runtime_error(type + ": no body ref and no current body");
    // Compose on the body's CURRENT descendant (Issue 4). If a prior in-place
    // transform already moved this source body, `body_id` (the original feature id)
    // now points at a consumed shape; chase superseded_by to the live replacement so
    // a second transform moves the placed body rather than re-reading the original
    // and instancing a duplicate. A self-referential or broken chain stops at the
    // last resolvable link (guarded against cycles).
    std::string eff_id = body_id;
    {
        std::set<std::string> guard;
        while (consumed.count(eff_id) && superseded_by.count(eff_id) &&
               guard.insert(eff_id).second)
            eff_id = superseded_by[eff_id];
    }
    // Name the bodies an agent CAN target: a bare "not found" / "target its live
    // body owner" left HERC-rover agents guessing between b<N>, $N and refs.body.
    auto live_bodies = [&]() {
        std::string out;
        int n = 0;
        for (auto it = solid_order.rbegin(); it != solid_order.rend(); ++it) {
            if (consumed.count(*it)) continue;
            if (n == 12) { out += ", ..."; break; }
            out += (n++ ? ", '" : "'") + *it + "'";
        }
        return out.empty() ? std::string("(none)") : out;
    };
    if (!results.count(eff_id))
        throw std::runtime_error("transform: body '" + body_id + "' is not a "
            "feature id here. params.body takes the OWNING FEATURE id of a live body "
            "(e.g. \"f3\", or {\"kind\":\"body\",\"owner_feature\":\"f3\"}), not a "
            "b<N> display id or a batch index; transform takes no refs. Live bodies "
            "(newest first): " + live_bodies());
    if (consumed.count(eff_id)) {
        const std::string owner = live_owner_of(eff_id).second;
        if (owner.empty())
            throw std::runtime_error("transform: body '" + body_id +
                "' is consumed by a later feature; target its live body owner "
                "(params.body = that feature id). Live bodies (newest first): " +
                live_bodies());
        throw std::runtime_error("transform: body '" + body_id +
            "' is consumed by a later feature; target its live body owner '" +
            owner + "': params.body:\"" + owner + "\" (or {\"kind\":\"body\","
            "\"owner_feature\":\"" + owner + "\"}). Moving it moves everything "
            "merged into it; build with merge:false to keep '" + body_id +
            "' a separate body");
    }
    const TopoDS_Shape& body = require_solid(results, eff_id, "body");

    Eigen::Vector3d translate(0, 0, 0);
    if (auto t = opt_vec3(feat, "translate", env)) translate = *t;

    const json rotation = feat.value("rotate", json());
    const bool rotation_object = rotation.is_object();
    const double angle_deg = rotation_object && rotation.contains("angle")
        ? num_or_expr(rotation.at("angle"), env)
        : feat.contains("angle") ? num_or_expr(feat.at("angle"), env) : 0.0;
    Eigen::Vector3d axis_dir(0, 0, 1);
    if (rotation_object) {
        if (auto a = opt_vec3(rotation, "axis", env)) axis_dir = *a;
    } else if (auto a = opt_vec3(feat, "rotate", env)) axis_dir = *a;
    else if (auto a2 = opt_vec3(feat, "axis", env)) axis_dir = *a2;
    Eigen::Vector3d pivot(0, 0, 0);
    if (auto pv = opt_vec3(feat, "pivot", env)) pivot = *pv;

    // Bug A2 — a zero-motion transform (translate:[0,0,0], no rotation) is a
    // harmless NO-OP that SUCCEEDS: it records the body at its current pose
    // (useful for explicitly placing an at-origin component in an assembly).
    // It must NOT error (the old "no motion" rejection was a P0-deadlock
    // trigger via the rollback). The body is committed unchanged below; with
    // copy:true it is duplicated in place (a coincident assembly instance).
    const bool zero_motion =
        !(translate.norm() > 1e-12) && std::abs(angle_deg) <= 1e-9;

    // Rotate first (about the pivot), then translate — the intuitive "orient then
    // place" order. Placed as a shared TopLoc_Location (instance), NOT a baked copy:
    // the moved body keeps sharing its source TShape, so N identical placed parts
    // (e.g. the 4 wheels of an assembly imported from the same file) deserialize +
    // tessellate + mass-prop ONCE, not N times. A rigid move (rotate+translate) is
    // all `transform` ever does, so a location is geometrically exact.
    if (std::abs(angle_deg) > 1e-9 && !(axis_dir.norm() > 1e-12))
        throw std::runtime_error(type + ": rotate axis has zero length");
    TopoDS_Shape out = ::geom::rigid_instance(
        body, pivot, axis_dir,
        std::abs(angle_deg) > 1e-9 ? radians(angle_deg) : 0.0, translate);
    if (out.IsNull())
        throw std::runtime_error(type + ": transform produced an empty shape");

    const bool copy = feat.value("copy", false);
    if (!copy) {
        // The overlap and attachment checks read result.tool_recs. A tool that
        // built this body was recorded at the body's OLD pose, so after the move
        // it no longer matches the part (seen live: f56/f66 reported as a
        // boss_overlap/cut_into_boss at their pre-transform z). Move every tool of
        // the body's lineage by the same rigid motion. Lineage = the source_of
        // chain plus earlier in-place transforms/heals (superseded_by). A tool whose
        // feature is in no live body's lineage (a secondary merge target) belongs
        // to this body when it touches the pre-move body. A tool shared with a
        // body that stays (a split piece) keeps its record and gets a moved copy.
        if (!zero_motion && !result.tool_recs.empty()) {
            std::map<std::string, std::string> supersedes;
            for (const auto& link : superseded_by) supersedes[link.second] = link.first;
            auto lineage_of = [&](const std::string& root) {
                std::set<std::string> seen;
                std::vector<std::string> stack{root};
                while (!stack.empty()) {
                    const std::string x = stack.back();
                    stack.pop_back();
                    if (!seen.insert(x).second) continue;
                    if (auto it = source_of.find(x); it != source_of.end())
                        stack.push_back(it->second);
                    if (auto it = supersedes.find(x); it != supersedes.end())
                        stack.push_back(it->second);
                }
                return seen;
            };
            const std::set<std::string> moved = lineage_of(eff_id);
            std::set<std::string> stays;
            std::vector<TopoDS_Shape> stay_bodies;
            for (const std::string& sid : solid_order) {
                if (sid == eff_id || consumed.count(sid) || !results.count(sid))
                    continue;
                const auto* sr = std::get_if<SolidResult>(&*results.at(sid));
                if (!sr || sr->shape.IsNull()) continue;
                stay_bodies.push_back(sr->shape);
                for (const std::string& f : lineage_of(sid)) stays.insert(f);
            }
            // Prepared for measuring at most once: most tools are of the body's own lineage.
            std::map<const TopoDS_Shape*, ::geom::DistanceOperand> prepared;
            auto touches = [&prepared](const TopoDS_Shape& tool, const TopoDS_Shape& other) {
                try {
                    Bnd_Box ba, bb;
                    if (::geom::enclosing_box(tool, ba) && ::geom::enclosing_box(other, bb)) {
                        ba.Enlarge(1e-6);
                        if (ba.IsOut(bb)) return false;
                    }
                    const auto& target = prepared.try_emplace(&other, other).first->second;
                    return ::geom::minimum_distance(::geom::DistanceOperand(tool), target) <= 1e-6;
                } catch (const Standard_Failure&) {
                    return false;
                } catch (const std::runtime_error&) {  // no distance found
                    return false;
                }
            };
            const double move_rad =
                std::abs(angle_deg) > 1e-9 ? radians(angle_deg) : 0.0;
            std::vector<ToolRec> moved_copies;
            for (ToolRec& tr : result.tool_recs) {
                if (tr.tool.IsNull()) continue;  // unavailable diagnostic has no pose
                bool mine = moved.count(tr.feature_id) > 0;
                bool shared = mine && stays.count(tr.feature_id) > 0;
                if (!mine && !stays.count(tr.feature_id) && touches(tr.tool, body)) {
                    mine = true;
                    for (const TopoDS_Shape& other : stay_bodies)
                        if (touches(tr.tool, other)) { shared = true; break; }
                }
                if (!mine) continue;
                TopoDS_Shape placed = ::geom::rigid_instance(
                    tr.tool, pivot, axis_dir, move_rad, translate);
                if (placed.IsNull()) continue;
                if (shared)
                    moved_copies.push_back(ToolRec{tr.feature_id, tr.role, placed});
                else
                    tr.tool = placed;
            }
            for (ToolRec& tr : moved_copies) result.tool_recs.push_back(std::move(tr));
        }
        consumed.insert(eff_id);            // move in place: source replaced
        superseded_by[eff_id] = id;         // a later transform composes on `id`
    }
    if (auto it = body_kinds.find(eff_id); it != body_kinds.end())
        body_kinds[id] = it->second;
    tool_body_of[id] = out;                // patternable/mirrorable downstream
    feature_op_of[id] = "add";
    results[id] = SolidResult{out};
    solid_order.push_back(id);
    // A zero-motion transform succeeds (Bug A2) but is worth flagging so the
    // caller knows the body was recorded in place rather than actually moved.
    if (zero_motion)
        st.warning = "transform recorded the body at its current pose "
                     "(zero motion — no translate/rotate given)";
    st.ok = true;
}

void DocumentCompiler::build_hole(const json& feat, const std::string& id, const std::string& type,
                                  FeatureStatus& st) {
    // Drill simple / cbore / csink hole(s) into a referenced solid at
    // position(s) on a FACE-SELECTOR-resolved planar face. One tool per
    // position is built, all unioned, then cut from the body in a single
    // boolean (one feature, N holes — SolidWorks Hole Wizard, simplified:
    // no thread tables / cosmetic threads / grid / sketch positions). Port
    // of engine/doc/features/hole.py's geometry core in the id-ref model.
    const std::string body_id = body_ref(feat);
    if (body_id.empty())
        throw std::runtime_error(type + ": no body ref and no current body");
    const TopoDS_Shape& body = require_solid(results, body_id, "body");

    // --- resolve the target planar face (a {"kind":"face"} selector) ---
    auto face_it = feat.find("face");
    if (face_it == feat.end() || !face_it->is_object())
        throw std::runtime_error(
            "hole: 'face' selector is required (the planar face to drill into)");
    validate_selector_refs(*face_it, "hole face");  // Bug K4
    TopoDS_Face face;
    // A WORD query names a direction, not one face — world_points may then land
    // on another face of the body facing the same way (hole_world_point). A sid
    // query or a concrete pick names exactly one face and stays strict.
    const bool word_query_face =
        chudware::doc::is_geom_query(*face_it) && !face_it->contains("sid");
    if (chudware::doc::is_geom_query(*face_it)) {
        // word query: "drill the top face" -> {"of":"face","side":"top"}.
        chudware::doc::QueryPicks qp = chudware::doc::resolve_geom_query(body, *face_it);
        if (!qp.error.empty()) throw std::runtime_error("hole: " + qp.error);
        if (qp.faces.empty()) throw std::runtime_error("hole: query matched no face");
        face = qp.faces.front();
    } else {
        chudware::doc::FacePicks fp =
            chudware::doc::resolve_face_picks(body, *face_it, "face");
        if (!fp.dangling.empty()) {
            std::string msg = "hole: face selector dangling: ";
            for (std::size_t k = 0; k < fp.dangling.size(); ++k) {
                if (k) msg += "; ";
                msg += fp.dangling[k];
            }
            throw std::runtime_error(msg);
        }
        if (fp.faces.empty())
            throw std::runtime_error("hole: target face not resolved");
        face = fp.faces.front();
    }
    // Bug N1 (defensive) — a resolver can hand back a NULL face; BRepAdaptor_
    // Surface / BRep_Tool::Surface would then dereference it (access violation).
    if (face.IsNull())
        throw std::runtime_error("hole: resolved face is null");

    BRepAdaptor_Surface surf(face);
    if (surf.GetType() != GeomAbs_Plane)
        throw std::runtime_error("hole: target face is not planar");
    gp_Pln pln = surf.Plane();

    // --- face frame: see hole_face_frame — origin at the OUTER-boundary area
    // centroid (stable under previously-cut holes; the whole-face centroid is
    // NOT — and gp_Pln::Location() is worse, often a CORNER: a Ø10 hole came
    // out looking like Ø5), axes = the deterministic SketchPlane convention
    // (u = world +X projected, v = n×u) instead of the kernel's arbitrary
    // surface parameterization.
    // OUTWARD normal (geom/face_normal.h: plane-frame handedness + face
    // orientation), so drill_dir points INTO the material (the watch-point: get
    // this wrong and the cut removes nothing — a revolved shaft's x=0 end face has
    // a left-handed plane frame, and Axis() alone drilled it outward into air).
    const gp_Dir nd = ::chudware::geom::plane_outward_normal(face, pln);
    const Eigen::Vector3d normal(nd.X(), nd.Y(), nd.Z());
    const chudware::geom::SketchPlane fframe = hole_face_frame(face, normal);
    const Eigen::Vector3d origin = fframe.origin;
    const Eigen::Vector3d xdir = fframe.uAxis;
    const Eigen::Vector3d ydir = fframe.vAxis;
    const Eigen::Vector3d drill_dir = -normal;

    // --- positions: [u,v] face-local mm pairs, OR world_points: [x,y,z] world
    // mm points on each bore AXIS, projected along the face normal onto the face
    // the drill enters (see hole_world_point: a projection more than
    // kHoleWorldPointNoteMm or a same-normal face substitution becomes the feature
    // warning; an axis that enters no such face is refused by name). The two are
    // mutually exclusive. Neither = one hole at the face centre. `mouths` holds
    // each bore's world point ON its entry face.
    std::vector<Eigen::Vector3d> mouths;
    std::string projection_notes;  // appended to st.warning once the cut lands
    auto pos_it = feat.find("positions");
    auto wpt_it = feat.find("world_points");
    const bool has_pos =
        pos_it != feat.end() && pos_it->is_array() && !pos_it->empty();
    const bool has_wpt = wpt_it != feat.end() && !wpt_it->is_null();
    if (has_pos && has_wpt)
        throw std::runtime_error(
            "hole: give positions (face-local [u, v]) OR world_points (world "
            "[x, y, z]), not both — they place the same holes two different ways");
    if (has_wpt) {
        if (!wpt_it->is_array() || wpt_it->empty())
            throw std::runtime_error(
                "hole: world_points must be a non-empty list of world points "
                "[[x, y, z], ...] in mm (got " + wpt_it->dump() + ")");
        for (std::size_t k = 0; k < wpt_it->size(); ++k) {
            const HoleWorldPoint hp = hole_world_point(
                face, fframe, (*wpt_it)[k],
                "hole: world_points[" + std::to_string(k) + "]", env, true,
                word_query_face ? &body : nullptr);
            mouths.push_back(hp.at);
            if (!hp.note.empty())
                projection_notes += (projection_notes.empty() ? "" : " ") + hp.note;
        }
    } else if (has_pos) {
        for (std::size_t k = 0; k < pos_it->size(); ++k) {
            const json& p = (*pos_it)[k];
            if (!p.is_array() || p.size() < 2)
                throw std::runtime_error(
                    "hole: positions[" + std::to_string(k) + "] must be [u, v]");
            mouths.push_back(origin + p[0].get<double>() * xdir +
                             p[1].get<double>() * ydir);
        }
    } else {
        mouths.push_back(origin);  // back-compat single hole at face centre
    }

    // --- style. "tap" is a TAPPED hole: the oracle (hole.py) drills a plain
    // bore (the cosmetic thread is metadata, not cut geometry) — so tap maps to
    // the Simple bore. cbore/csink add the mouth pocket/cone.
    const std::string style_s = feat.value("style", std::string("simple"));
    ::geom::HoleStyle style;
    if (style_s == "simple" || style_s == "tap") style = ::geom::HoleStyle::Simple;
    else if (style_s == "cbore")  style = ::geom::HoleStyle::Cbore;
    else if (style_s == "csink")  style = ::geom::HoleStyle::Csink;
    else throw std::runtime_error("hole: unknown style '" + style_s + "'");

    // --- dims. Mirrors hole.py::_resolve_dims for standard=="custom": the bore
    // diameter is params.diameter; cbore/csink defaults derive from it (cbore_d =
    // diameter*1.8, csink_d = diameter*2.0) when not explicitly provided. The
    // canonical cbore_d/csink_d keys are read if present; the audit's *_dia keys
    // are NOT (the oracle ignores them too), so both engines use the defaults.
    ::geom::HoleDims dims;
    if (!feat.contains("diameter") || feat.at("diameter").is_null())
        throw std::runtime_error(
            "hole feature needs a bore 'diameter' in mm — e.g. "
            "{\"type\":\"hole\",\"diameter\":3.4,...} for an M3 clearance hole "
            "(synonyms dia/d/bore_diameter/radius are also accepted). Got params: " +
            json_key_list(feat));
    dims.diameter = num_or_expr(feat.at("diameter"), env);
    if (!(dims.diameter > 0.0))
        throw std::runtime_error("hole: 'diameter' must be > 0 (got " +
                                 feat.at("diameter").dump() + ")");
    if (style == ::geom::HoleStyle::Cbore) {
        dims.cbore_d = feat.contains("cbore_d")
            ? num_or_expr(feat.at("cbore_d"), env) : dims.diameter * 1.8;
        dims.cbore_depth = feat.contains("cbore_depth")
            ? num_or_expr(feat.at("cbore_depth"), env) : dims.diameter;
        if (!(dims.cbore_d > dims.diameter))
            throw std::runtime_error("hole: cbore_d must be larger than diameter");
        if (!(dims.cbore_depth > 0.0))
            throw std::runtime_error("hole: cbore_depth must be > 0");
    } else if (style == ::geom::HoleStyle::Csink) {
        dims.csink_d = feat.contains("csink_d")
            ? num_or_expr(feat.at("csink_d"), env) : dims.diameter * 2.0;
        dims.csink_angle_deg = feat.contains("csink_angle")
            ? num_or_expr(feat.at("csink_angle"), env) : 90.0;
        if (!(dims.csink_d > dims.diameter))
            throw std::runtime_error("hole: csink_d must be larger than diameter");
        if (!(dims.csink_angle_deg > 0.0 && dims.csink_angle_deg < 180.0))
            throw std::runtime_error("hole: csink_angle must be in (0, 180)");
    }

    // --- end condition -> shaft depth ---
    const std::string end = feat.value("end", std::string("through_all"));
    double depth;
    if (end == "through_all") {
        // Over-length so the bore fully penetrates; the cut only removes the
        // in-body part, so over-length is harmless.
        depth = chudware::doc::bbox_diag(body) * 1.1;
    } else if (end == "blind") {
        depth = num_or_expr(feat.at("depth"), env);
        if (!(depth > 0.0))
            throw std::runtime_error("hole: blind depth must be > 0");
        // Drill point below the bore (SolidWorks' blind holes: 118 deg).
        if (feat.contains("tip_angle")) {
            dims.tip_angle_deg = num_or_expr(feat.at("tip_angle"), env);
            if (!(dims.tip_angle_deg >= 0.0 && dims.tip_angle_deg < 180.0))
                throw std::runtime_error("hole: tip_angle must be in [0, 180)");
        }
    } else {
        throw std::runtime_error("hole: unknown end '" + end + "'");
    }
    if (end != "blind" && feat.contains("tip_angle"))
        throw std::runtime_error("hole: tip_angle applies to blind holes only");

    // --- build every position's tool, union into one, then cut ---
    const double lift = 0.05;  // tool mouth sits just above the face
    ::geom::HoleDims tool_dims = dims;
    tool_dims.depth = depth + lift;
    // Match hole.py: the cbore pocket / csink cone are over-driven by `lift`
    // too (cb_h = cbore_depth + lift; cone_h gets +lift inside make_hole_tool
    // via cbore_depth/csink_lift), so the mouth pieces clear the face cleanly.
    if (style == ::geom::HoleStyle::Cbore) tool_dims.cbore_depth = dims.cbore_depth + lift;
    tool_dims.csink_lift = lift;

    // Build every position's tool, then union them in ONE BOPDS pass (fuse_many)
    // rather than folding pairwise fuse over a growing union (~O(N²) for a
    // multi-position hole). A single position skips the boolean entirely.
    std::vector<TopoDS_Shape> tools;
    tools.reserve(mouths.size());
    for (const Eigen::Vector3d& world : mouths) {
        Eigen::Vector3d lifted = world + lift * normal;  // just above the face
        TopoDS_Shape t =
            ::geom::make_hole_tool(lifted, drill_dir, style, tool_dims);
        if (t.IsNull())
            throw std::runtime_error("hole: failed to build a hole tool");
        tools.push_back(t);
    }
    if (tools.empty())
        throw std::runtime_error("hole: no positions to drill");
    TopoDS_Shape tool_union = ::geom::fuse_many(
        tools.front(), std::vector<TopoDS_Shape>(tools.begin() + 1, tools.end()));
    if (tool_union.IsNull())
        throw std::runtime_error("hole: tool union (fuse) failed");

    TopoDS_Shape out = ::geom::cut(body, tool_union);
    if (out.IsNull())
        throw std::runtime_error("hole: boolean cut produced an empty shape");

    // MATERIAL-REMOVED GUARD (mirror hole.py): a cut that removed nothing
    // means the positions miss the face/body or the drill went the wrong
    // way — surface it as a clear per-feature error, not a silent no-op.
    const double gp_before = volumes.mass(body);
    const double gp_after = volumes.mass(out);
    if (std::abs(gp_after - gp_before) < 1e-9)
        throw std::runtime_error(
            "hole removed no material (positions may fall outside the face/body)");
    require_cut_removed_material("hole", gp_before, gp_after);

    // BLIND-DEPTH-EXCEEDS-STOCK warning (Bug B1): a blind hole whose requested
    // depth runs PAST the far face of the stock is silently clamped by the
    // boolean (the cut only removes the in-body part). Detect it by drilling a
    // far-overlength "through" tool at the SAME positions/style and comparing
    // the material removed: if the blind cut already removed as much as a
    // full-penetration cut, the blind depth met or exceeded the available stock
    // and was effectively clamped — surface it as a loud warning rather than
    // silently producing a through hole. (Warning, not error: a blind depth that
    // happens to equal the stock exactly is legitimate, so we never reject it.)
    if (end == "blind") {
        ::geom::HoleDims thru_dims = tool_dims;
        thru_dims.depth = chudware::doc::bbox_diag(body) * 1.1 + lift;
        if (style == ::geom::HoleStyle::Cbore)
            thru_dims.cbore_depth = dims.cbore_depth + lift;
        TopoDS_Shape thru_union;
        bool thru_ok = true;
        std::vector<TopoDS_Shape> thru_tools;
        thru_tools.reserve(mouths.size());
        for (const Eigen::Vector3d& world : mouths) {
            Eigen::Vector3d lifted = world + lift * normal;
            TopoDS_Shape t =
                ::geom::make_hole_tool(lifted, drill_dir, style, thru_dims);
            if (t.IsNull()) { thru_ok = false; break; }
            thru_tools.push_back(t);
        }
        if (thru_ok && !thru_tools.empty()) {
            thru_union = ::geom::fuse_many(
                thru_tools.front(),
                std::vector<TopoDS_Shape>(thru_tools.begin() + 1, thru_tools.end()));
            if (thru_union.IsNull()) thru_ok = false;
        }
        if (thru_ok && !thru_union.IsNull()) {
            TopoDS_Shape thru_out = ::geom::cut(body, thru_union);
            if (!thru_out.IsNull()) {
                GProp_GProps gp_thru;
                BRepGProp::VolumeProperties(thru_out, gp_thru);
                // Both cuts removed the same material => the blind bore already
                // ran clean through the stock (clamped).
                const double removed_blind = gp_before - gp_after;
                const double removed_thru = gp_before - gp_thru.Mass();
                if (removed_thru > 1e-9 &&
                    std::abs(removed_blind - removed_thru) < 1e-6 * removed_thru) {
                    char buf[200];
                    std::snprintf(buf, sizeof(buf),
                        "hole: blind depth %.4g exceeds the available stock at the "
                        "hole — it was clamped to a through hole. Use "
                        "end:through_all or reduce the depth.", depth);
                    st.warning = buf;
                }
            }
        }
    }
    if (!projection_notes.empty())
        st.warning = st.warning.empty() ? projection_notes
                                        : st.warning + " " + projection_notes;

    // The drilled solid REPLACES the body (SolidWorks-style): the bored
    // solid is the body's new current state in the tree.
    consumed.insert(body_id);
    source_of[id] = body_id;  // owner-map: derives from the input body
    results[id] = SolidResult{out};
    // Patternable tool: the union of drilled hole tools (instance-0 pose),
    // op "cut" — a later pattern/mirror re-drills it per instance.
    tool_body_of[id] = tool_union;
    feature_op_of[id] = "cut";
    record_tool(id, "cut", tool_union);
    solid_order.push_back(id);
    st.ok = true;
}

void DocumentCompiler::build_bolt_circle(const json& feat, const std::string& id, const std::string& type,
                                         FeatureStatus& st) {
    // INTENT MACRO: a ring of holes (bolt circle) in ONE feature. The model
    // gives a face (default: the top face), the bolt-circle diameter `pcd`, and
    // a `count`; we drill N evenly-spaced holes around the face CENTROID — no
    // per-hole trig for the model to get wrong. Reuses the Hole-Wizard tool
    // builder; style/dims mirror `hole` exactly.
    const std::string body_id = body_ref(feat);
    if (body_id.empty())
        throw std::runtime_error(type + ": no body ref and no current body");
    const TopoDS_Shape& body = require_solid(results, body_id, "body");

    // Target planar face (word query OR clicked selector); default = top face.
    const json face_ref = (feat.contains("face") && !feat.at("face").is_null())
                              ? feat.at("face")
                              : json{{"of", "face"}, {"side", "top"}};
    validate_selector_refs(face_ref, "bolt_circle face");  // Bug K4
    TopoDS_Face face;
    if (chudware::doc::is_geom_query(face_ref)) {
        chudware::doc::QueryPicks qp = chudware::doc::resolve_geom_query(body, face_ref);
        if (!qp.error.empty()) throw std::runtime_error("bolt_circle: " + qp.error);
        if (qp.faces.empty())
            throw std::runtime_error("bolt_circle: query matched no face");
        face = qp.faces.front();
    } else {
        chudware::doc::FacePicks fp =
            chudware::doc::resolve_face_picks(body, face_ref, "face");
        if (fp.faces.empty())
            throw std::runtime_error("bolt_circle: target face not resolved");
        face = fp.faces.front();
    }
    // Bug N1 (defensive) — guard a null face before the kernel dereferences it.
    if (face.IsNull())
        throw std::runtime_error("bolt_circle: resolved face is null");
    BRepAdaptor_Surface bc_surf(face);
    if (bc_surf.GetType() != GeomAbs_Plane)
        throw std::runtime_error("bolt_circle: target face is not planar");

    // Frame centred on the OUTER-boundary area centroid with deterministic
    // axes — see hole_face_frame (W2): stable when the face already carries
    // holes, and the same u/v convention as the `hole` feature.
    Eigen::Vector3d normal = src_face_normal(face);
    chudware::geom::SketchPlane fr = hole_face_frame(face, normal);
    const Eigen::Vector3d drill_dir = -normal;
    // Ring centre: the face centre, or `world_center` [x,y,z] (world mm) — a point
    // on the ring's central axis, projected along the face normal exactly like a
    // hole `world_points` entry (noted when projected; refused when it misses).
    Eigen::Vector3d ring_c = fr.origin;
    if (feat.contains("world_center") && !feat.at("world_center").is_null()) {
        const HoleWorldPoint hp = hole_world_point(
            face, fr, feat.at("world_center"), "bolt_circle: world_center", env,
            false, nullptr);
        ring_c = hp.at;
        if (!hp.note.empty())
            st.warning = st.warning.empty() ? hp.note : st.warning + " " + hp.note;
    }

    // Ring geometry.
    const int count = static_cast<int>(std::llround(num_or_expr(feat.at("count"), env)));
    if (count < 1) throw std::runtime_error("bolt_circle: count must be >= 1");
    // INSTANCE CAP (Bug K1): reject a runaway ring count before the build.
    if (static_cast<long long>(count) > kPatternInstanceLimit)
        throw std::runtime_error(
            "pattern: " + std::to_string(count) +
            " instances exceeds the limit (" +
            std::to_string(kPatternInstanceLimit) + "); reduce the count");
    double pcd;
    if (feat.contains("pcd")) pcd = num_or_expr(feat.at("pcd"), env);
    else if (feat.contains("bolt_circle_d")) pcd = num_or_expr(feat.at("bolt_circle_d"), env);
    else throw std::runtime_error("bolt_circle: 'pcd' (bolt-circle diameter) is required");
    if (!(pcd > 0.0)) throw std::runtime_error("bolt_circle: pcd must be > 0");
    const double ring_r = pcd / 2.0;
    const double PI = std::acos(-1.0);
    const double a0 = feat.contains("start_angle")
                          ? num_or_expr(feat.at("start_angle"), env) * PI / 180.0 : 0.0;

    // Hole style/dims (same contract as `hole`).
    const std::string style_s = feat.value("style", std::string("simple"));
    ::geom::HoleStyle style;
    if (style_s == "simple" || style_s == "tap") style = ::geom::HoleStyle::Simple;
    else if (style_s == "cbore") style = ::geom::HoleStyle::Cbore;
    else if (style_s == "csink") style = ::geom::HoleStyle::Csink;
    else throw std::runtime_error("bolt_circle: unknown style '" + style_s + "'");
    ::geom::HoleDims dims;
    if (!feat.contains("diameter") || feat.at("diameter").is_null())
        throw std::runtime_error(
            "bolt_circle feature needs the hole 'diameter' in mm — e.g. "
            "{\"type\":\"bolt_circle\",\"diameter\":3.4,\"pcd\":...,\"count\":...} "
            "(synonyms dia/d/bore_diameter/radius are also accepted). Got params: " +
            json_key_list(feat));
    dims.diameter = num_or_expr(feat.at("diameter"), env);
    if (!(dims.diameter > 0.0)) throw std::runtime_error("bolt_circle: 'diameter' must be > 0");
    if (style == ::geom::HoleStyle::Cbore) {
        dims.cbore_d = feat.contains("cbore_d")
            ? num_or_expr(feat.at("cbore_d"), env) : dims.diameter * 1.8;
        dims.cbore_depth = feat.contains("cbore_depth")
            ? num_or_expr(feat.at("cbore_depth"), env) : dims.diameter;
    } else if (style == ::geom::HoleStyle::Csink) {
        dims.csink_d = feat.contains("csink_d")
            ? num_or_expr(feat.at("csink_d"), env) : dims.diameter * 2.0;
        dims.csink_angle_deg = feat.contains("csink_angle")
            ? num_or_expr(feat.at("csink_angle"), env) : 90.0;
    }
    const std::string end = feat.value("end", std::string("through_all"));
    double depth;
    if (end == "through_all") depth = chudware::doc::bbox_diag(body) * 1.1;
    else if (end == "blind") {
        depth = num_or_expr(feat.at("depth"), env);
        if (!(depth > 0.0)) throw std::runtime_error("bolt_circle: blind depth must be > 0");
    } else throw std::runtime_error("bolt_circle: unknown end '" + end + "'");

    const double lift = 0.05;  // tool mouth just above the face (matches hole)
    ::geom::HoleDims tool_dims = dims;
    tool_dims.depth = depth + lift;
    if (style == ::geom::HoleStyle::Cbore) tool_dims.cbore_depth = dims.cbore_depth + lift;
    tool_dims.csink_lift = lift;

    // Build every hole tool first, then union them in ONE BOPDS pass (fuse_many)
    // instead of folding pairwise fuse over a growing union (~O(N²) for N holes —
    // this is the bolt-ring hot path). tool_union is kept (not just cut straight
    // through) because it's stored as the nesting tool body an outer pattern reuses.
    std::vector<TopoDS_Shape> tools;
    tools.reserve((size_t)count);
    for (int k = 0; k < count; ++k) {
        const double ang = a0 + 2.0 * PI * static_cast<double>(k) / static_cast<double>(count);
        Eigen::Vector3d world = ring_c + (ring_r * std::cos(ang)) * fr.uAxis +
                                         (ring_r * std::sin(ang)) * fr.vAxis;
        Eigen::Vector3d lifted = world + lift * normal;
        TopoDS_Shape t = ::geom::make_hole_tool(lifted, drill_dir, style, tool_dims);
        if (t.IsNull()) throw std::runtime_error("bolt_circle: failed to build a hole tool");
        tools.push_back(t);
    }
    TopoDS_Shape tool_union = ::geom::fuse_many(
        tools.front(), std::vector<TopoDS_Shape>(tools.begin() + 1, tools.end()));
    if (tool_union.IsNull()) throw std::runtime_error("bolt_circle: tool union (fuse) failed");
    TopoDS_Shape out = ::geom::cut(body, tool_union);
    if (out.IsNull())
        throw std::runtime_error("bolt_circle: boolean cut produced an empty shape");
    const double gp_before = volumes.mass(body);
    const double gp_after = volumes.mass(out);
    if (std::abs(gp_after - gp_before) < 1e-9)
        throw std::runtime_error(
            "bolt_circle removed no material (the ring may fall outside the face)");
    require_cut_removed_material("bolt_circle", gp_before, gp_after);
    consumed.insert(body_id);
    source_of[id] = body_id;
    results[id] = SolidResult{out};
    tool_body_of[id] = tool_union;
    feature_op_of[id] = "cut";
    record_tool(id, "cut", tool_union);
    solid_order.push_back(id);
    st.ok = true;
}

void DocumentCompiler::build_shell(const json& feat, const std::string& id, FeatureStatus& st) {
    // Hollow the current body to a wall thickness, opening any `remove`
    // faces (face selectors). Port of engine/doc/features/dress.py shell.
    const std::string body_id = body_ref(feat);
    if (body_id.empty())
        throw std::runtime_error("shell: no body ref and no current body");
    const TopoDS_Shape& body = require_solid(results, body_id, "body");
    const double t = num_or_expr(feat.at("thickness"), env);
    if (!(t > 0.0))
        throw std::runtime_error("shell thickness must be > 0");

    std::vector<TopoDS_Face> remove;
    auto rm = feat.find("remove");
    if (rm != feat.end() && !rm->is_null())
        validate_selector_refs(*rm, "shell remove");  // Bug K4
    if (rm != feat.end() && chudware::doc::is_geom_query(*rm)) {
        // Query the open face(s) by name: {"of":"face","side":"+z"} = open top.
        chudware::doc::QueryPicks qp = chudware::doc::resolve_geom_query(body, *rm);
        if (!qp.error.empty())
            throw std::runtime_error("shell: " + qp.error);
        if (qp.faces.empty())
            throw std::runtime_error("shell: remove face query matched no faces");
        remove = std::move(qp.faces);
    } else if (rm != feat.end() &&
        (rm->is_object() || (rm->is_array() && !rm->empty()))) {
        chudware::doc::FacePicks fp =
            chudware::doc::resolve_face_picks(body, *rm, "remove");
        if (!fp.dangling.empty()) {
            std::string msg = "shell: remove selector dangling: ";
            for (std::size_t k = 0; k < fp.dangling.size(); ++k) {
                if (k) msg += "; ";
                msg += fp.dangling[k];
            }
            throw std::runtime_error(msg);
        }
        remove = std::move(fp.faces);
    }

    // CLOSED shell = no faces opened (a fully-sealed hollow: a hollow ball, a
    // sealed enclosure). Routes through geom::shell_solid's offset+cut path and
    // needs a different volume guard below (a sealed wall is SMALLER than the
    // original solid even when thickened OUTWARD — it's just the wall, no core).
    const bool closed_shell = remove.empty();
    // REMOVE-ALL-FACES guard (Bug A3): opening EVERY face leaves no skin to
    // hollow — OCCT's BRepOffsetAPI_MakeThickSolid silently hands back the
    // ORIGINAL solid (ok=true, geometry unchanged). Count the body's faces and
    // reject up front when the remove-set covers them all.
    if (!remove.empty()) {
        int n_body_faces = 0;
        for (TopExp_Explorer fx(body, TopAbs_FACE); fx.More(); fx.Next())
            ++n_body_faces;
        if (static_cast<int>(remove.size()) >= n_body_faces)
            throw std::runtime_error(
                "shell: cannot remove all faces (no skin would remain to "
                "hollow) — leave at least one face closed");
    }

    const bool outward = feat.value("outward", false);
    // Capture the input volume so we can prove the shell actually hollowed the
    // part. An impossible shell (thickness >= the wall) and the remove-all case
    // both make BRepOffsetAPI_MakeThickSolid return the ORIGINAL shape (a valid
    // solid) with ok=true — the volume is the tell-tale (Bug A2/A3).
    const double vol_in = volumes.mass(body);

    std::string shell_diag;
    TopoDS_Shape out = ::geom::shell_solid(body, t, outward, remove, &shell_diag);
    if (out.IsNull()) {
        // shell_solid walked every join/tolerance strategy and accepted none
        // (each result must be BRepCheck-valid and watertight there — the open-
        // shell commit of Bug S1/S2 can no longer reach this branch), so name the
        // kernel's ACTUAL reason instead of a guess (Bug L-1). A freeform skin
        // keeps the actionable "build it into the profile" refusal; a revolved /
        // swept body whose offset validates never gets here.
        if (::geom::has_freeform_faces(body))
            throw std::runtime_error(
                "shell is not supported on this lofted / swept / revolved "
                "(B-spline / freeform) body — " + shell_diag + ". Build the "
                "wall thickness INTO the profile instead: sketch a thin closed "
                "wall cross-section (offset inner + outer curves) and "
                "loft/revolve THAT, or loft a second set of sections inset by "
                "the wall and cut it, rather than shelling a solid one.");
        throw std::runtime_error("shell produced an empty shape — " + shell_diag +
                                 " — reduce the thickness or open a face");
    }
    // A VALID inward shell ALWAYS reduces the solid volume (it carves a
    // cavity); a valid OUTWARD shell grows it. Either way the volume must
    // CHANGE — when it doesn't, BRepOffsetAPI_MakeThickSolid handed back the
    // ORIGINAL solid because the wall is too thin for the requested thickness
    // (or every face was opened), and the "shell" is a silent no-op (Bug
    // A2/A3). The check is volume-essentially-unchanged within a tiny relative
    // epsilon so a real, material-moving shell is never wrongly rejected.
    {
        const double vol_out = volumes.mass(out);
        const double eps = 1e-6 * std::max(1.0, std::abs(vol_in));
        // Inward (default): the result must be SMALLER than the input. Outward:
        // it must be LARGER. Both reduce to "the volume essentially changed".
        const bool reduced = vol_out < vol_in - eps;
        const bool grew = vol_out > vol_in + eps;
        // A CLOSED shell (offset+cut path) always yields just the sealed WALL —
        // smaller than the original solid for BOTH inward and outward (outward
        // grows the outer surface but the result is still the wall, not the full
        // core), so the "grew" test never applies; it must simply be a real,
        // positive, reduced-volume wall (a 40^3 box -> 17344, not the 64000 solid).
        const bool ok_change = closed_shell ? reduced : (outward ? grew : reduced);
        if (!(vol_out > eps) || !ok_change) {
            char buf[200];
            std::snprintf(buf, sizeof(buf),
                "shell: thickness %.4g mm too large for the wall (would consume "
                "the part) — reduce the thickness", t);
            throw std::runtime_error(buf);
        }
    }
    consumed.insert(body_id);
    source_of[id] = body_id;  // owner-map: derives from the input body
    results[id] = SolidResult{out};
    solid_order.push_back(id);
    st.ok = true;
}

void DocumentCompiler::build_draft(const json& feat, const std::string& id, FeatureStatus& st) {
    const std::string draft_mode = feat.value("mode", std::string());
    if (!draft_mode.empty() && draft_mode != "neutral_plane")
        throw std::runtime_error("draft mode '" + draft_mode + "' is not supported");
    // Taper the selected faces about a neutral plane (datum or face) by an
    // angle (degrees). Port of engine/doc/features/draft.py neutral_plane mode.
    const std::string body_id = body_ref(feat);
    if (body_id.empty())
        throw std::runtime_error("draft: no body ref and no current body");
    const TopoDS_Shape& body = require_solid(results, body_id, "body");
    const double angle = radians(num_or_expr(feat.at("angle"), env));
    if (!(std::abs(angle) > 0.0))
        throw std::runtime_error("draft angle must be non-zero");

    // Neutral plane: a reserved datum (normalize set plane_point/normal) or
    // a face selector under "neutral".
    Eigen::Vector3d npt, nnl;
    if (feat.contains("plane_point") && feat.contains("plane_normal")) {
        npt = req_vec3(feat, "plane_point");
        nnl = req_vec3(feat, "plane_normal");
    } else {
        auto nit = feat.find("neutral");
        if (nit == feat.end() || !nit->is_object())
            throw std::runtime_error("draft: a 'neutral' plane (datum or face) is required");
        // Resolve the neutral face through the SAME dual path the draft FACES
        // use below (Bug A1): a plain-English geometry QUERY
        // ({"of":"face","side":"bottom"}) goes through resolve_geom_query; a
        // concrete pick selector goes through resolve_face_picks. Previously the
        // neutral slot sent EVERY payload to resolve_face_picks, so a face query
        // always dangled ("neutral face not resolved") even though the identical
        // query resolves via doc_query and via the faces slot. (Bug A1, neutral.)
        TopoDS_Face neutral_face;
        if (chudware::doc::is_geom_query(*nit)) {
            chudware::doc::QueryPicks nq =
                chudware::doc::resolve_geom_query(body, *nit);
            if (!nq.error.empty())
                throw std::runtime_error("draft: neutral " + nq.error);
            if (nq.faces.empty())
                throw std::runtime_error("draft: neutral face query matched no faces");
            neutral_face = nq.faces[0];
        } else {
            chudware::doc::FacePicks fp =
                chudware::doc::resolve_face_picks(body, *nit, "neutral");
            if (!fp.dangling.empty() || fp.faces.empty())
                throw std::runtime_error("draft: neutral face not resolved");
            neutral_face = fp.faces[0];
        }
        BRepAdaptor_Surface surf(neutral_face);
        if (surf.GetType() != GeomAbs_Plane)
            throw std::runtime_error("draft: neutral face is not planar");
        gp_Pln pln = surf.Plane();
        gp_Pnt loc = pln.Location();
        gp_Dir nd = pln.Axis().Direction();
        npt = Eigen::Vector3d(loc.X(), loc.Y(), loc.Z());
        nnl = Eigen::Vector3d(nd.X(), nd.Y(), nd.Z());
    }
    // Pull defaults to the neutral normal (SolidWorks default).
    Eigen::Vector3d pull = opt_vec3(feat, "pull_dir").value_or(nnl);

    auto fit = feat.find("faces");
    if (fit == feat.end() ||
        !(fit->is_object() || (fit->is_array() && !fit->empty())))
        throw std::runtime_error("draft: 'faces' selector(s) required");
    // Resolve the draft faces through the SAME path shell's `remove` uses
    // (above): a plain-English geometry QUERY ({"of":"face","side":"front"})
    // goes through resolve_geom_query, ELSE concrete pick selectors go through
    // resolve_face_picks. Previously draft sent EVERY payload — query or not —
    // straight to resolve_face_picks, so a face QUERY always dangled ("no
    // candidates of matching kind") even though the identical query resolves
    // via query_geometry and via fillet's refs.edges. (Bug A1.)
    std::vector<TopoDS_Face> draft_faces;
    if (chudware::doc::is_geom_query(*fit)) {
        chudware::doc::QueryPicks qp = chudware::doc::resolve_geom_query(body, *fit);
        if (!qp.error.empty())
            throw std::runtime_error("draft: " + qp.error);
        if (qp.faces.empty())
            throw std::runtime_error("draft: faces query matched no faces");
        draft_faces = std::move(qp.faces);
    } else {
        chudware::doc::FacePicks fp =
            chudware::doc::resolve_face_picks(body, *fit, "faces");
        if (!fp.dangling.empty()) {
            std::string msg = "draft: faces selector dangling: ";
            for (std::size_t k = 0; k < fp.dangling.size(); ++k) {
                if (k) msg += "; ";
                msg += fp.dangling[k];
            }
            throw std::runtime_error(msg);
        }
        if (fp.faces.empty())
            throw std::runtime_error("draft: no faces resolved");
        draft_faces = std::move(fp.faces);
    }

    std::string draft_diag;
    TopoDS_Shape out =
        ::geom::draft_faces(body, draft_faces, npt, nnl, pull, angle, &draft_diag);
    if (out.IsNull())
        throw std::runtime_error(
            "draft: " + (draft_diag.empty()
                             ? std::string("the taper could not be applied")
                             : draft_diag));
    consumed.insert(body_id);
    source_of[id] = body_id;  // owner-map: derives from the input body
    results[id] = SolidResult{out};
    solid_order.push_back(id);
    st.ok = true;
}

void DocumentCompiler::build_thread(const json& feat, const std::string& id, FeatureStatus& st) {
    // One-op THREAD: cut a real helical ISO-60° thread into a cylindrical
    // face (external shaft thread or internal bore thread). Params:
    //   size       "M8" -> ISO coarse pitch + major Ø (table below); OR a
    //              bare major_dia + pitch (custom thread).
    //   length     axial run of the thread (mm, from the face axis location).
    //   starts     thread starts (default 1; multi-start multiplies the lead).
    //   handedness "right" (default) / "left".
    //   style      "external" (default — shaft) / "internal" (bore).
    //   turns      optional hard cap on swept turns (robustness).
    //   mode       "cut" (default — real geometry) / "cosmetic" (no geometry,
    //              a lightweight representation that always succeeds).
    // Ref: target_face = the cylindrical face to thread (its axis + radius).
    //
    // Real cuts and raised threads must produce valid geometry. If the
    // helical operation fails, report its diagnostic and reject the
    // candidate before consuming the existing body.
    const std::string body_id = body_ref(feat);
    if (body_id.empty())
        throw std::runtime_error("thread: no body ref and no current body");
    const TopoDS_Shape& body = require_solid(results, body_id, "body");

    // -- size: M-table lookup OR bare major_dia + pitch -------------------
    // ISO metric COARSE pitch + nominal major Ø (mm). Mirrors the catalog
    // (core/parts/catalog.cpp find_metric) for M1.6–M12 and extends the
    // standard coarse series through M24. A self-contained table keeps the
    // thread feature in the geom/doc layer without a new catalog link dep.
    struct MThread { const char* size; double major; double pitch; };
    // ISO 261 metric COARSE pitch series (major Ø mm, pitch mm), M1.6..M24.
    static const MThread kMetric[] = {
        {"M1.6", 1.6, 0.35}, {"M2", 2.0, 0.40}, {"M2.5", 2.5, 0.45},
        {"M3", 3.0, 0.50},   {"M4", 4.0, 0.70}, {"M5", 5.0, 0.80},
        {"M6", 6.0, 1.00},   {"M8", 8.0, 1.25}, {"M10", 10.0, 1.50},
        {"M12", 12.0, 1.75}, {"M14", 14.0, 2.00}, {"M16", 16.0, 2.00},
        {"M18", 18.0, 2.50}, {"M20", 20.0, 2.50}, {"M22", 22.0, 2.50},
        {"M24", 24.0, 3.00},
    };
    // ASME B1.1 Unified inch series — major Ø + pitch already in MM
    // (major_in * 25.4; pitch = 25.4 / TPI). Both UNC (coarse) and UNF (fine)
    // for the common #-number and fractional sizes. Match by the exact SAE
    // designation string ("1/4-20", "#10-32", "1/2-13", ...). The numbers are
    // cross-checked against research_thread_spec (ASME B1.1).
    static const MThread kUnified[] = {
        // # number sizes (major = (0.060 + 0.013*num) in)
        {"#0-80", 1.524, 0.31750}, {"#1-64", 1.854, 0.39688},
        {"#2-56", 2.184, 0.45357}, {"#3-48", 2.515, 0.52917},
        {"#4-40", 2.845, 0.63500}, {"#5-40", 3.175, 0.63500},
        {"#6-32", 3.505, 0.79375}, {"#8-32", 4.166, 0.79375},
        {"#10-24", 4.826, 1.05833}, {"#10-32", 4.826, 0.79375},
        {"#12-24", 5.486, 1.05833}, {"#12-28", 5.486, 0.90714},
        // fractional UNC
        {"1/4-20", 6.350, 1.27000},  {"5/16-18", 7.938, 1.41111},
        {"3/8-16", 9.525, 1.58750},  {"7/16-14", 11.113, 1.81429},
        {"1/2-13", 12.700, 1.95385}, {"9/16-12", 14.288, 2.11667},
        {"5/8-11", 15.875, 2.30909}, {"3/4-10", 19.050, 2.54000},
        {"7/8-9", 22.225, 2.82222},  {"1-8", 25.400, 3.17500},
        // fractional UNF
        {"1/4-28", 6.350, 0.90714},  {"5/16-24", 7.938, 1.05833},
        {"3/8-24", 9.525, 1.05833},  {"7/16-20", 11.113, 1.27000},
        {"1/2-20", 12.700, 1.27000}, {"9/16-18", 14.288, 1.41111},
        {"5/8-18", 15.875, 1.41111}, {"3/4-16", 19.050, 1.58750},
        {"7/8-14", 22.225, 1.81429}, {"1-12", 25.400, 2.11667},
    };
    double major_dia = 0.0, pitch = 0.0;
    if (feat.contains("size") && feat.at("size").is_string()) {
        std::string sz = feat.at("size").get<std::string>();
        // Strip whitespace + a trailing " UNC"/" UNF"/" UN" series tag so
        // "1/4-20 UNC" and "1/4-20" both match. Canonicalize a leading 'm'.
        {
            size_t sp = sz.find(' ');
            if (sp != std::string::npos) sz = sz.substr(0, sp);
        }
        if (!sz.empty() && (sz[0] == 'm')) sz[0] = 'M';
        bool found = false;
        // Metric FINE: "M8x1", "M10X1.25" — major from the M-number, pitch
        // given after the x. Handles any metric fine callout without a table.
        if (!found && !sz.empty() && sz[0] == 'M') {
            size_t xp = sz.find_first_of("xX");
            if (xp != std::string::npos) {
                try {
                    double maj = std::stod(sz.substr(1, xp - 1));
                    double pit = std::stod(sz.substr(xp + 1));
                    if (maj > 0.0 && pit > 0.0) {
                        major_dia = maj; pitch = pit; found = true;
                    }
                } catch (...) { /* fall through to table match */ }
            }
        }
        for (const MThread& m : kMetric)
            if (!found && sz == m.size) { major_dia = m.major; pitch = m.pitch; found = true; break; }
        for (const MThread& m : kUnified)
            if (!found && sz == m.size) { major_dia = m.major; pitch = m.pitch; found = true; break; }
        if (!found)
            throw std::runtime_error(
                "thread: unknown size '" + sz + "' — use an ISO metric size "
                "(M1.6..M24 coarse, or fine e.g. M8x1), a Unified inch size "
                "(e.g. \"1/4-20\", \"#10-32\", \"1/2-13 UNC\"), or pass "
                "major_dia + pitch directly");
    } else {
        if (!feat.contains("major_dia") && !feat.contains("pitch"))
            throw std::runtime_error(
                "thread: provide a 'size' (e.g. \"M8\") OR both 'major_dia' and 'pitch'");
        major_dia = feat.contains("major_dia") ? num_or_expr(feat.at("major_dia"), env) : 0.0;
        pitch = feat.contains("pitch") ? num_or_expr(feat.at("pitch"), env) : 0.0;
        if (!(major_dia > 0.0) || !(pitch > 0.0))
            throw std::runtime_error("thread: major_dia and pitch must be > 0");
    }

    // LENGTH is OPTIONAL: blank / <= 0 ⇒ the thread spans the WHOLE cylindrical
    // face (its full axial extent, computed once the face is resolved below). A
    // positive value is an explicit run length (mm) from the start plane.
    double length =
        feat.contains("length") ? num_or_expr(feat.at("length"), env) : 0.0;
    int starts = 1;
    if (feat.contains("starts")) {
        double sv = num_or_expr(feat.at("starts"), env);
        starts = std::max(1, static_cast<int>(std::lround(sv)));
    }
    const std::string handed = feat.value("handedness", std::string("right"));
    const bool lefthand = (handed == "left" || handed == "lh" || handed == "left_hand");
    const std::string style = feat.value("style", std::string("external"));
    const bool internal = (style == "internal" || style == "tapped" || style == "bore");
    // Thread FORM (cross-section): "v"/"iso"/"unified"/"metric" -> 60° V
    // (default); "acme" -> 29° trapezoid; "trap"/"trapezoidal" -> metric 30°
    // trapezoidal; "square". Accepts `form` or `profile`.
    ::geom::ThreadForm tform = ::geom::ThreadForm::V60;
    {
        std::string fs = feat.contains("form") ? feat.value("form", std::string())
                       : feat.value("profile", std::string());
        for (auto& c : fs) c = static_cast<char>(std::tolower(c));
        if (fs == "acme") tform = ::geom::ThreadForm::ACME;
        else if (fs == "trap" || fs == "trapezoidal" || fs == "metric_trap")
            tform = ::geom::ThreadForm::TRAP;
        else if (fs == "square" || fs == "sq") tform = ::geom::ThreadForm::SQUARE;
        // else V60 (also for "v", "iso", "unified", "un", "metric", "", unknown)
    }

    std::string tmode = feat.value("mode", std::string("cut"));
    // RAISED / EXTRUDE thread: fuse a helical ridge instead of cutting a
    // groove. In this mode the selected cylinder is the ROOT (minor) Ø and the
    // thread grows OUTWARD to the nominal major. Aliases: add/extrude/raised/
    // boss/external_raised -> raised geometry (the boolean mode is still "cut"
    // vs "cosmetic" for the run path below).
    bool raised = false;
    if (tmode == "add" || tmode == "extrude" || tmode == "raised" ||
        tmode == "raise" || tmode == "boss" || tmode == "protrude" ||
        tmode == "proud") {
        raised = true;
        tmode = "cut";  // real-geometry path (fuse selected via `raised`)
    }
    const double turns_cap =
        feat.contains("turns") ? num_or_expr(feat.at("turns"), env) : 0.0;

    // COSMETIC: a lightweight representation — no geometry change. Succeed with
    // a warning (full drawing-callout integration is a separate follow-up).
    if (tmode == "cosmetic") {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
            "cosmetic thread %s%s (no geometry)",
            (feat.contains("size") && feat.at("size").is_string())
                ? feat.at("size").get<std::string>().c_str()
                : "custom",
            internal ? " internal" : "");
        st.warning = buf;
        // The body passes through UNCHANGED (a new id pointing at the same shape).
        consumed.insert(body_id);
        source_of[id] = body_id;
        results[id] = SolidResult{body};
        solid_order.push_back(id);
        st.ok = true;

    } else {
        if (tmode != "cut")
            throw std::runtime_error(
                "thread: unknown mode '" + tmode + "' (use \"cut\" or \"cosmetic\")");

        // Resolve the target cylindrical face -> axis (loc, dir) + radius.
        const json& fref = feat.contains("target_face") ? feat.at("target_face")
                         : (feat.contains("face") ? feat.at("face") : json());
        if (fref.is_null())
            throw std::runtime_error(
                "thread: a 'target_face' ref (the cylindrical face to thread) is required");
        TopoDS_Face tface = resolve_face_sel(fref, "target_face");
        BRepAdaptor_Surface ad(tface);
        if (ad.GetType() != GeomAbs_Cylinder)
            throw std::runtime_error(
                "thread: target_face must be a CYLINDRICAL face (a shaft's outer "
                "cylinder for external, the bore for internal)");
        const gp_Ax1 cyl_axis = ad.Cylinder().Axis();
        const double cyl_radius = ad.Cylinder().Radius();
        gp_Pnt axis_loc = cyl_axis.Location();
        gp_Dir axis_dir = cyl_axis.Direction();

        // ── Thread START anchor, RUN direction, and LENGTH ──────────────────
        // The thread runs from a start plane along the cylinder axis for
        // `length` mm. Three optional inputs shape it:
        //   from / start_ref  a vertex / edge / face / datum whose axial position
        //                     is the thread START (default: the lower face end).
        //   flip / reverse    run toward the OTHER end (start from the far end
        //                     when there's no explicit `from`, reversing the dir);
        //                     lets the user flip when the start reference isn't an
        //                     auto-termination end of the face.
        //   length            explicit run (mm); blank ⇒ span to the far face end.
        // cut_thread clamps the band to the body, so an over-long run is safe.
        const gp_Pnt cyl_loc = axis_loc;             // a point on the axis
        const gp_Vec ad_v(axis_dir);
        // Resolve a start-reference selector (vertex/edge/face/datum) to a point.
        auto thread_ref_point = [&](const json& sref, gp_Pnt& out) -> bool {
            auto center_of = [&](const TopoDS_Shape& sh) -> bool {
                Bnd_Box b; BRepBndLib::Add(sh, b);
                if (b.IsVoid()) return false;
                double x0, y0, z0, x1, y1, z1; b.Get(x0, y0, z0, x1, y1, z1);
                out = gp_Pnt((x0 + x1) * 0.5, (y0 + y1) * 0.5, (z0 + z1) * 0.5);
                return true;
            };
            const std::string of = (sref.is_object() && sref.contains("of"))
                                       ? sref.value("of", std::string())
                                       : std::string();
            try {
                if (of == "edge")   return center_of(resolve_edge_sel(sref, "from"));
                if (of == "face")   return center_of(resolve_face_sel(sref, "from"));
                if (of == "vertex" || is_datum_ref(sref)) {
                    Eigen::Vector3d v = vertex_point(sref, "from");
                    out = gp_Pnt(v.x(), v.y(), v.z()); return true;
                }
                // Unknown/absent kind: try vertex, then edge, then face.
                try { Eigen::Vector3d v = vertex_point(sref, "from");
                      out = gp_Pnt(v.x(), v.y(), v.z()); return true; } catch (...) {}
                try { return center_of(resolve_edge_sel(sref, "from")); } catch (...) {}
                return center_of(resolve_face_sel(sref, "from"));
            } catch (...) { return false; }
        };
        // Face axial extent [s_min, s_max] (signed distance along axis_dir from cyl_loc).
        double s_min = 1e300, s_max = -1e300;
        {
            Bnd_Box fb;
            BRepBndLib::Add(tface, fb);
            double x0, y0, z0, x1, y1, z1;
            fb.Get(x0, y0, z0, x1, y1, z1);
            for (int i = 0; i < 8; ++i) {
                gp_Pnt c((i & 1) ? x1 : x0, (i & 2) ? y1 : y0, (i & 4) ? z1 : z0);
                const double s = gp_Vec(cyl_loc, c).Dot(ad_v);
                s_min = std::min(s_min, s); s_max = std::max(s_max, s);
            }
        }
        // Optional START reference → clamped axial coordinate.
        bool have_from = false; double s_from = 0.0;
        {
            const json& sref = feat.contains("from") ? feat.at("from")
                             : (feat.contains("start_ref") ? feat.at("start_ref")
                             : (feat.contains("start") ? feat.at("start") : json()));
            gp_Pnt rp;
            if (!sref.is_null() && thread_ref_point(sref, rp)) {
                s_from = gp_Vec(cyl_loc, rp).Dot(ad_v);
                s_from = std::max(s_min, std::min(s_max, s_from));
                have_from = true;
            }
        }
        const bool flip = feat.value("flip", false) ||
                          feat.value("reverse", false) ||
                          feat.value("flip_direction", false);
        double s_start; gp_Dir run_dir;
        if (!flip) {
            run_dir = axis_dir;
            s_start = have_from ? s_from : s_min;
            if (!(length > 0.0)) length = s_max - s_start;   // span to the far end
        } else {
            run_dir = axis_dir.Reversed();
            s_start = have_from ? s_from : s_max;
            if (!(length > 0.0)) length = s_start - s_min;   // span to the far end
        }
        if (!(length > 1e-6))
            throw std::runtime_error(
                "thread: computed a zero-length run — the start reference sits at "
                "the end of the face, or the face has no axial extent");
        axis_loc = cyl_loc.Translated(ad_v.Multiplied(s_start));

        // DRAFT PREVIEW (params.preview / draft = true): the GUI's live preview
        // path. The real helical boolean costs 1–3 s (the profiled OCCT floor),
        // which is unusable per-drag-tick. Instead show the thread's EXTENT as a
        // plain turned band — cylinder/plane booleans, ~ms — so start/flip/length
        // edits respond live. The PM re-applies WITHOUT the flag on OK, so real
        // geometry always replaces this before the feature is kept.
        const bool draft_preview =
            feat.value("preview", false) || feat.value("draft", false);
        if (draft_preview) {
            // Visual depth ≈ the V-thread cut depth, clamped so a mismatched
            // size can't eat the whole shaft.
            const double vd = std::min(0.6134 * pitch, 0.45 * cyl_radius);
            const gp_Ax2 band_ax(axis_loc, run_dir);
            TopoDS_Shape out;
            try {
                if (raised) {
                    // Raised: band grows outward to the nominal major Ø.
                    const double r = std::max(major_dia * 0.5, cyl_radius + 0.05);
                    TopoDS_Shape tool =
                        BRepPrimAPI_MakeCylinder(band_ax, r, length).Shape();
                    out = BRepAlgoAPI_Fuse(body, tool).Shape();
                } else if (internal) {
                    // Bore: enlarge the hole over the band (solid tool — the
                    // bore's void core intersects nothing extra).
                    TopoDS_Shape tool = BRepPrimAPI_MakeCylinder(
                        band_ax, cyl_radius + vd, length).Shape();
                    out = BRepAlgoAPI_Cut(body, tool).Shape();
                } else {
                    // Shaft: turn the band down to the approximate minor Ø. The
                    // tool is an ANNULUS (outer > shaft, inner = minor) so the
                    // core of the shaft is untouched.
                    TopoDS_Shape outer = BRepPrimAPI_MakeCylinder(
                        band_ax, cyl_radius + vd + 1.0, length).Shape();
                    TopoDS_Shape inner = BRepPrimAPI_MakeCylinder(
                        band_ax, std::max(cyl_radius - vd, 1e-3), length).Shape();
                    TopoDS_Shape ring = BRepAlgoAPI_Cut(outer, inner).Shape();
                    out = BRepAlgoAPI_Cut(body, ring).Shape();
                }
            } catch (...) { out.Nullify(); }
            if (out.IsNull()) out = body;  // never break the preview chain
            consumed.insert(body_id);
            source_of[id] = body_id;
            results[id] = SolidResult{out};
            solid_order.push_back(id);
            st.ok = true;
        } else {
            ::geom::ThreadResult tr = ::geom::cut_thread(
                body, axis_loc, run_dir, cyl_radius, pitch, major_dia, length,
                starts, lefthand, internal, raised, turns_cap, tform);
            if (!tr.ok || tr.fell_back || tr.shape.IsNull())
                throw std::runtime_error(
                    tr.warning.empty() ? std::string("thread: real geometry failed")
                                       : tr.warning);
            if (!tr.warning.empty()) st.warning = tr.warning;

            // The real threaded body replaces the input only on success.
            consumed.insert(body_id);
            source_of[id] = body_id;
            results[id] = SolidResult{tr.shape};
            solid_order.push_back(id);
            st.ok = true;
        }
    }
}

void DocumentCompiler::build_text(const json& feat, const std::string& id, FeatureStatus& st) {
    // One-op TEXT: emboss (raise) or engrave (recess) a string onto a PLANAR
    // face. Params:
    //   text     the string to mark (required). Aliases: string, value.
    //   height   cap/ascender height of the text (mm, default 5).
    //   depth    emboss height / engrave depth (mm, default 0.5).
    //   mode     "engrave" (default — recessed) / "emboss" (raised). Aliases:
    //            cut/recess/sunk -> engrave; raised/raise/boss/proud -> emboss.
    //   font     optional font name ("rubik"/"mono"/"bold"/"medium") or an
    //            absolute .ttf path; defaults to the bundled Rubik-Regular.
    //   halign   "left"/"center"(default)/"right"; valign "baseline"/
    //            "center"(default)/"top".
    //   offset   optional [du, dv] in-plane shift (mm) from the face centre.
    // Ref: target_face = the planar face to mark.
    //
    // ROBUSTNESS: font rendering + booleans are fragile. geom::emboss_text
    // BRepCheck-validates the result and, on ANY failure, leaves the body
    // UNMARKED (the clean part) with a clear warning rather than corrupting it.
    const std::string body_id = body_ref(feat);
    if (body_id.empty())
        throw std::runtime_error("text: no body ref and no current body");
    const TopoDS_Shape& body = require_solid(results, body_id, "body");

    std::string str;
    for (const char* k : {"text", "string", "value"})
        if (feat.contains(k) && feat.at(k).is_string()) {
            str = feat.at(k).get<std::string>();
            break;
        }
    if (str.empty())
        throw std::runtime_error("text: a non-empty 'text' string is required");

    const double height =
        feat.contains("height")   ? num_or_expr(feat.at("height"), env)
        : feat.contains("size")   ? num_or_expr(feat.at("size"), env)
                                  : 5.0;
    const double depth =
        feat.contains("depth") ? num_or_expr(feat.at("depth"), env) : 0.5;
    if (!(height > 0.0))
        throw std::runtime_error("text: 'height' (mm) must be > 0");
    if (!(depth > 0.0))
        throw std::runtime_error("text: 'depth' (mm) must be > 0");

    const std::string mode = feat.value("mode", std::string("engrave"));
    const bool engrave = !(mode == "emboss" || mode == "raised" ||
                           mode == "raise" || mode == "boss" ||
                           mode == "proud" || mode == "out" ||
                           mode == "extrude");

    auto align_code = [](const std::string& s, int dflt) -> int {
        if (s == "left" || s == "baseline" || s == "bottom") return 0;
        if (s == "center" || s == "centre" || s == "middle") return 1;
        if (s == "right" || s == "top") return 2;
        return dflt;
    };
    const int halign = align_code(feat.value("halign", std::string()), 1);
    const int valign = align_code(feat.value("valign", std::string()), 1);

    // Resolve the planar target face -> outward frame (origin, normal, xdir).
    const json& fref = feat.contains("target_face") ? feat.at("target_face")
                     : (feat.contains("face") ? feat.at("face") : json());
    if (fref.is_null())
        throw std::runtime_error(
            "text: a 'target_face' ref (the planar face to mark) is required");
    TopoDS_Face tface = resolve_face_sel(fref, "target_face");
    BRepAdaptor_Surface ad(tface);
    if (ad.GetType() != GeomAbs_Plane)
        throw std::runtime_error(
            "text: target_face must be a PLANAR face (emboss/engrave marks a "
            "flat surface)");
    gp_Pln pln = ad.Plane();
    gp_Dir normal = ::chudware::geom::plane_outward_normal(tface, pln);
    gp_Dir xdir = pln.XAxis().Direction();
    // READING DIRECTION. A planar face's parametric X axis is arbitrary — on a
    // VERTICAL wall (a box side) OCCT's X often points along world Z, which would
    // lay the text out VERTICALLY and overflow a short wall (e.g. "Chudware" on a
    // 60x10 front face -> detached/overhang). For any non-horizontal face, override
    // xdir to the HORIZONTAL in-plane direction so the text reads left-to-right with
    // "up" toward +Z, the way a person letters a side face. Horizontal faces
    // (normal ~ +/-Z) keep the parametric X (already world-X on a box top).
    {
        const gp_Dir worldZ(0.0, 0.0, 1.0);
        const double ndotz = normal.Dot(worldZ);
        if (std::abs(ndotz) < 0.999) {
            gp_Vec up(gp_Vec(worldZ) - gp_Vec(normal).Multiplied(ndotz));
            if (up.Magnitude() > 1e-7) {
                up.Normalize();
                gp_Vec xd = up.Crossed(gp_Vec(normal));  // xdir = up x normal
                if (xd.Magnitude() > 1e-7) xdir = gp_Dir(xd);
            }
        }
    }

    GProp_GProps fprops;
    BRepGProp::SurfaceProperties(tface, fprops);
    gp_Pnt origin = fprops.CentreOfMass();

    // Optional in-plane offset [du, dv] from the face centre (dv along the
    // right-handed up = normal x xdir, matching the glyph builder's +Y).
    if (feat.contains("offset") && feat.at("offset").is_array() &&
        feat.at("offset").size() >= 2) {
        const double du = num_or_expr(feat.at("offset").at(0), env);
        const double dv = num_or_expr(feat.at("offset").at(1), env);
        gp_Vec vx(xdir), vy(gp_Vec(normal).Crossed(gp_Vec(xdir)));
        origin.Translate(vx.Multiplied(du).Added(vy.Multiplied(dv)));
    }

    const std::string font_path =
        ::geom::resolve_font_path(feat.value("font", std::string()));

    ::geom::TextResult tx = ::geom::emboss_text(
        body, origin, normal, xdir, str, font_path, height, depth, engrave,
        halign, valign);
    if (tx.shape.IsNull())
        throw std::runtime_error(
            tx.warning.empty() ? std::string("text: produced an empty shape")
                               : tx.warning);
    if (!tx.warning.empty()) st.warning = tx.warning;

    // The marked (or, on a fall-back, unmarked) body REPLACES the input.
    consumed.insert(body_id);
    source_of[id] = body_id;
    results[id] = SolidResult{tx.shape};
    solid_order.push_back(id);
    st.ok = true;
}

}  // namespace chudware::doc::document_detail

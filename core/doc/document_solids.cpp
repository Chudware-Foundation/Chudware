// Solid features, imports and booleans.

#include "doc/document.h"
#include "doc/document_internal.h"

#include "doc/formats.h"
#include "doc/native_policy.h"
#include "doc/picks.h"
#include "doc/selectors.h"
#include "doc/op_error.h"
#include "geom/booleans.h"
#include "geom/common_check.h"
#include "geom/dress.h"
#include "geom/features.h"
#include "geom/minimum_distance.h"
#include "geom/profile.h"
#include "geom/profile3d.h"
#include "geom/repeated_rims.h"
#include "geom/self_check.h"
#include "geom/surfacing.h"
#include "geom/transform.h"
#include "util/portable_ref.h"

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepAlgoAPI_Common.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepCheck_Status.hxx>
#include <BRepClass3d_SolidClassifier.hxx>
#include <BRepGProp.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakePrism.hxx>
#include <BRepTools_WireExplorer.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <Eigen/Dense>
#include <GProp_GProps.hxx>
#include <GeomAbs_CurveType.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <Precision.hxx>
#include <ShapeAnalysis.hxx>
#include <TopAbs.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Vertex.hxx>
#include <gp_Ax2.hxx>
#include <gp_Dir.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <iterator>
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

// Close an OPEN revolve profile back to its axis so a bare outer-wall curve can still
// make a solid of revolution. Weak local models routinely sketch the profile curve but
// forget the closing line down the axis; revolving an open wire yields a surface, not a
// solid (status no_geometry_built). We take the open profile wire, project its two free
// ends onto the axis line, and add the perpendicular + along-axis edges that close the
// region, then build a planar face. Returns empty if it cannot be closed into a planar
// face (the caller then errors exactly as before). This is ONLY consulted when the
// sketch produced NO closed region, so it can never alter a model that already closed
// its own profile — it only turns a guaranteed failure into a likely success.
static std::vector<TopoDS_Face> close_profile_to_axis(
    const nlohmann::json& solved_entities, const chudware::geom::SketchPlane& plane,
    const Eigen::Vector3d& axis_pt, const Eigen::Vector3d& axis_dir) {
    std::vector<TopoDS_Face> out;
    TopoDS_Wire open = chudware::geom::wire_from_solved_sketch(solved_entities, plane);
    if (open.IsNull()) return out;
    TopoDS_Vertex va, vb;
    ShapeAnalysis::FindBounds(open, va, vb);          // free ends of the open wire
    if (va.IsNull() || vb.IsNull() || va.IsSame(vb)) return out;  // already closed/degenerate
    gp_Pnt pa = BRep_Tool::Pnt(va), pb = BRep_Tool::Pnt(vb);
    Eigen::Vector3d ea(pa.X(), pa.Y(), pa.Z()), eb(pb.X(), pb.Y(), pb.Z());
    const Eigen::Vector3d d = axis_dir.normalized();
    auto proj = [&](const Eigen::Vector3d& p) { return axis_pt + d * (p - axis_pt).dot(d); };
    const Eigen::Vector3d aa = proj(ea), ab = proj(eb);
    const double tol = 1e-7;
    auto mkedge = [&](const Eigen::Vector3d& a, const Eigen::Vector3d& b) -> TopoDS_Edge {
        if ((a - b).norm() < tol) return TopoDS_Edge();  // skip degenerate (end already on axis)
        return BRepBuilderAPI_MakeEdge(gp_Pnt(a.x(), a.y(), a.z()),
                                       gp_Pnt(b.x(), b.y(), b.z())).Edge();
    };
    // Close: end_b -> axis(end_b) -> axis(end_a) -> end_a. MakeWire stitches by proximity.
    BRepBuilderAPI_MakeWire mw;
    mw.Add(open);
    for (const TopoDS_Edge& e : {mkedge(eb, ab), mkedge(ab, aa), mkedge(aa, ea)})
        if (!e.IsNull()) mw.Add(e);
    if (!mw.IsDone()) return out;
    BRepBuilderAPI_MakeFace mf(mw.Wire(), /*OnlyPlane=*/true);
    if (!mf.IsDone()) return out;
    out.push_back(mf.Face());
    return out;
}

// Record pre-boolean tools for tool-space overlap diagnostics. These are not
// measured added/removed material: through-all tools may extend beyond the body.
// Pattern replay uses separate, seed-inclusive tools in tool_body_of.
// A null shape is never recorded (defensive; every callsite already guards
// IsNull before this point).
void DocumentCompiler::record_tool(const std::string& fid, const char* role, const TopoDS_Shape& shp) {
    if (!shp.IsNull()) result.tool_recs.push_back(ToolRec{fid, role, shp});
}

// The "current top body": the most-recently-produced solid not yet consumed.
// Canonical features that omit an explicit body/seed ref (fillet/chamfer/hole/
// shell/draft/mirror/pattern, and extrude-cut) operate on it (SolidWorks "the
// running body"). Returns "" when no solid exists yet.
std::string DocumentCompiler::current_solid_id() {
    for (auto it = solid_order.rbegin(); it != solid_order.rend(); ++it)
        if (!consumed.count(*it)) return *it;
    return std::string();
}

// Shared solid-feature body policy; see contracts/doc_schema.md "Solid feature modes".
std::string DocumentCompiler::solid_mode(const json& feat, const char* fallback) {
    std::string mode = feat.value("mode", std::string(fallback));
    if (mode != "new" && mode != "boss" && mode != "add" && mode != "cut")
        throw std::runtime_error(feat.value("type", std::string("feature")) +
            ": unknown mode '" + mode + "'. Solid feature modes: new, add, boss, cut");
    return feat.value("merge", true) ? mode : std::string("new");
}

// The one body a solid feature works on: the explicit `body` param (an owning feature id
// or body selector, contracts/feature_params.md) or else the current body. Without `body`
// a cut never reaches any other body, which is how holes meant for a frame landed in the
// last-built hinge barrel. An in-place transform's source id resolves to its moved
// descendant, as for `transform` itself.
std::string DocumentCompiler::named_body(const json& feat) {
    if (!feat.contains("body")) return current_solid_id();
    const std::string type = feat.value("type", std::string("feature"));
    std::string id = selector_owner_id(feat["body"]);
    std::set<std::string> guard;
    while (consumed.count(id) && superseded_by.count(id) && guard.insert(id).second)
        id = superseded_by[id];
    if (id.empty() || !results.count(id) || consumed.count(id) ||
        !std::holds_alternative<SolidResult>(*results.at(id)))
        throw std::runtime_error(type + ": body " + feat["body"].dump() + " is not a "
            "live body. `body` names the owning feature id of the body to cut or join (e.g. "
            "\"f3\"); omit it to cut the current body '" + current_solid_id() + "' or to join "
            "every body the new solid touches");
    return id;
}

// A vertex of `inner` lies strictly inside one of `outer`'s solids.
static bool point_inside_solids(const TopoDS_Shape& outer, const TopoDS_Shape& inner) {
    TopExp_Explorer vertex(inner, TopAbs_VERTEX);
    if (!vertex.More()) return false;
    const gp_Pnt p = BRep_Tool::Pnt(TopoDS::Vertex(vertex.Current()));
    for (TopExp_Explorer solid(outer, TopAbs_SOLID); solid.More(); solid.Next()) {
        BRepClass3d_SolidClassifier classify(solid.Current(), p, Precision::Confusion());
        if (classify.State() == TopAbs_IN) return true;
    }
    return false;
}

bool DocumentCompiler::outward_solids(const TopoDS_Shape& a, const TopoDS_Shape& b) {
    // Earlier features can leave a body as a compound, so ask each of its solids.
    for (const TopoDS_Shape& s : {a, b}) {
        std::vector<TopoDS_Shape> solids;
        for (TopExp_Explorer part(s, TopAbs_SOLID); part.More(); part.Next())
            solids.push_back(part.Current());
        if (solids.empty()) return false;
        // Ask for a lone solid as the body itself, whose volume is already known.
        if (solids.size() == 1) solids.front() = s;
        for (const TopoDS_Shape& solid : solids)
            if (!(volumes.mass_or_zero(solid) > 0.0)) return false;
    }
    return true;
}

DocumentCompiler::BodyTargets DocumentCompiler::solid_targets(const TopoDS_Shape& tool,
        const std::string& mode, const json& feat) {
    BodyTargets targets;
    if (mode == "new" && feat.contains("body"))
        throw std::runtime_error(feat.value("type", std::string("feature")) +
            ": `body` names the body to join or cut, but mode:\"new\" (or merge:false) makes a "
            "separate body. Use mode:\"add\" to join it, or drop `body`");
    if (mode == "new") return targets;  // Never even test existing geometry.
    if (mode == "cut") {
        const std::string id = named_body(feat);
        if (!id.empty()) {
            targets.ids.push_back(id);
            targets.shape = require_solid(results, id, "target");
        }
        return targets;
    }
    // `body` on an add/boss joins that body alone; the others it touches stay separate.
    const std::string only = feat.contains("body") ? named_body(feat) : std::string();
    // Only certain bounds may rule a body out: a sampled box can end inside a
    // revolved or offset surface and leave a touching boss as a separate body.
    Bnd_Box tool_box;
    const bool tool_bounded = ::geom::enclosing_box(tool, tool_box);
    std::optional<::geom::DistanceOperand> tool_parts;
    for (const std::string& id : solid_order) {
        if (consumed.count(id)) continue;
        const TopoDS_Shape& body = require_solid(results, id, "target");
        Bnd_Box body_box;
        if (tool_bounded && ::geom::enclosing_box(body, body_box) && tool_box.IsOut(body_box))
            continue;
        // Contact is decided by the faces near the tool; a body can have hundreds of others.
        const TopoDS_Shape nearby = tool_bounded ? ::geom::faces_near(body, tool_box) : body;
        bool touching = false;
        if (!nearby.IsNull()) {
            if (!tool_parts) tool_parts.emplace(tool);
            try {
                touching = ::geom::minimum_distance(::geom::DistanceOperand(nearby), *tool_parts) <=
                           Precision::Confusion();
            } catch (const std::runtime_error&) {  // no distance found
                throw std::runtime_error("add: could not determine contact with body '" + id +
                                         "'");
            }
        }
        // The distance is between surfaces, so a boss buried in the body (or the body in the
        // boss) is not touching by it. Classify one point of each shape inside the other's
        // solids.
        if (!touching && !point_inside_solids(body, tool) &&
            !point_inside_solids(tool, body))
            continue;
        if (!only.empty() && id != only) {
            left_apart.push_back(id);
            continue;
        }
        targets.ids.push_back(id);
        if (targets.shape.IsNull()) {
            targets.shape = body;
            continue;
        }
        Bnd_Box joined_box, box;
        if (::geom::enclosing_box(targets.shape, joined_box) &&
            ::geom::enclosing_box(body, box) && joined_box.IsOut(box)) {
            TopoDS_Compound compound;
            BRep_Builder builder;
            builder.MakeCompound(compound);
            builder.Add(compound, targets.shape);
            builder.Add(compound, body);
            targets.shape = compound;
        } else {
            // A boolean needs each operand free of self-intersections: with two
            // overlapping bodies in one operand OCCT drops one of them or
            // returns an invalid solid. Join them first.
            targets.shape = ::geom::fuse_unify(targets.shape, body);
            if (targets.shape.IsNull())
                throw std::runtime_error("add: could not join body '" + id +
                                         "' with the other bodies it touches");
        }
    }
    if (!only.empty() && targets.ids.empty())
        throw std::runtime_error(feat.value("type", std::string("feature")) +
            ": the new solid does not touch body '" + only + "', so it cannot join it" +
            (left_apart.empty() ? std::string(". Move it until they touch")
                                : " (it touches '" + left_apart.front() + "')") +
            ", or use mode:\"new\" without `body` for a separate body");
    return targets;
}

// The body a dress/hole/mirror/transform feature targets: an explicit "body"
// ref or, for canonical features that carry no body ref, the current top body.
// The body ref may arrive as a bare id string ("f3") OR a canonical body
// selector object {"kind":"body","owner_feature":"f3"} — accept BOTH via
// selector_owner_id. Previously this only honored an is_string() body, so a
// selector OBJECT (top-level or via refs) silently fell through to the current
// body — the assembly `transform body:"fN"` mistargeting bug where every
// batched per-body move stacked onto the last-imported body instead. Empty
// when neither resolves -> the branch raises a clear error.
std::string DocumentCompiler::body_ref(const json& feat) {
    if (feat.contains("body")) {
        const json& bval = feat["body"];
        std::string bid = selector_owner_id(bval);
        if (!bid.empty()) return bid;
        // E10: body is present but did not resolve to a feature id — the caller passed
        // something that looks like a numeric index (body:2) or an unrecognised selector
        // object. Silently falling through to current_solid_id() would move the WRONG
        // body (the assembly mistargeting pattern). Return a sentinel that causes the
        // caller's require_solid to fire a clear, actionable error instead.
        // We encode the sentinel as a special string so require_solid's "not found"
        // message carries the original value for diagnosis.
        std::string raw;
        if (bval.is_number_integer()) raw = std::to_string(bval.get<int>());
        else if (bval.is_number()) raw = std::to_string(bval.get<double>());
        else if (bval.is_string()) raw = bval.get<std::string>();
        else raw = bval.dump();
        // Return an impossible feature id so require_solid throws:
        //   ref 'body' -> '<body_ref_invalid: 2>' not found
        // The message tells the caller exactly what to fix.
        return "<body_ref_invalid: use a feature id like 'f3' (from get_part), "
               "not: " + raw + ">";
    }
    return current_solid_id();
}

void DocumentCompiler::build_loft(const json& feat, const std::string& id, FeatureStatus& st) {
    auto sit = feat.find("sections");
    if (sit == feat.end() || !sit->is_array() || sit->size() < 2)
        throw std::runtime_error("loft needs >= 2 sections");
    std::vector<TopoDS_Face> sections;
    sections.reserve(sit->size());
    for (const json& s : *sit) {
        const std::string slot = "loft section " + std::to_string(sections.size() + 1);
        const std::string kind = s.is_object() ? s.value("kind", std::string()) : "";
        if (picks_model_face(s)) {
            const TopoDS_Shape& body =
                require_solid(results, face_body_id(s, slot), slot.c_str());
            const auto picks = chudware::doc::resolve_face_picks(body, s, slot);
            if (!picks.dangling.empty()) throw std::runtime_error(picks.dangling.front());
            if (picks.faces.size() != 1 ||
                BRepAdaptor_Surface(picks.faces.front()).GetType() != GeomAbs_Plane)
                throw std::runtime_error(slot + ": select one planar face");
            sections.push_back(picks.faces.front());
        } else {
            if ((!kind.empty() && kind != "region") || selector_owner_id(s).empty())
                throw std::runtime_error(slot + ": select a sketch region or planar face");
            // A sketch drawn as one closed loop has one region, and the
            // section is that region whatever centroid the pick carries.
            // Lofts before 2026-12-16 never read the centroid, and the loft
            // guide's template pick is {"centroid":[0,0],"hint_index":0},
            // so saved airfoil sections far from the origin must still build.
            const std::string sk = selector_owner_id(s);
            const SketchResult& src = require_sketch(results, sk, sk.c_str());
            if (src.faces.size() == 1 && !(s.is_object() && s.contains("index"))) {
                int loops = 0;
                for (TopExp_Explorer ex(src.faces.front(), TopAbs_WIRE); ex.More(); ex.Next())
                    ++loops;
                if (loops == 1) {
                    sections.push_back(src.faces.front());
                    continue;
                }
            }
            const auto faces = resolve_profile_faces(results, json{{"profile", s}});
            if (faces.size() != 1)
                throw std::runtime_error(slot + ": select one closed region in the sketch");
            sections.push_back(faces.front());
        }
    }
    TopoDS_Shape solid = ::geom::loft_profiles(sections, feat.value("ruled", false));
    if (solid.IsNull())
        throw std::runtime_error("loft produced an empty solid");
    // Guard the silent-degenerate case: if every section sits on the SAME plane
    // (a model forgot to offset the 2nd sketch), ThruSections yields a flat /
    // zero-volume shape and we'd report success with vol=0. Fail loudly and tell
    // the model how to fix it instead of emitting an invisible body.
    {
        GProp_GProps lg;
        BRepGProp::VolumeProperties(solid, lg);
        if (!(lg.Mass() > 1e-6))
            throw std::runtime_error(
                "loft produced a zero-volume solid — the sections are coplanar; "
                "put each section on its own plane (offset the later sketch, e.g. "
                "params.offset, or use a different datum plane)");
    }

    const std::string mode = solid_mode(feat, "new");
    const BodyTargets targets = solid_targets(solid, mode, feat);
    TopoDS_Shape out = solid;
    if (!targets.ids.empty()) {
        out = mode == "cut" ? ::geom::cut_unify(targets.shape, solid)
                            : ::geom::fuse_unify(targets.shape, solid);
        if (out.IsNull())
            throw std::runtime_error("loft " + mode + " produced an empty shape");
        if (mode == "cut") {
            const double before = volumes.mass(targets.shape);
            const double after = volumes.mass(out);
            if (std::abs(before - after) < 1e-9)
                throw std::runtime_error("loft cut removed no material");
            require_cut_removed_material("loft cut", before, after);
        }
        consumed.insert(targets.ids.begin(), targets.ids.end());
        source_of[id] = targets.ids.front();
    } else if (mode == "cut") {
        throw std::runtime_error("loft: cut mode requires an existing body");
    }
    results[id] = SolidResult{out};
    tool_body_of[id] = solid;
    feature_op_of[id] = mode == "cut" ? "cut" : "add";
    record_tool(id, mode == "cut" ? "cut" : "add", solid);
    solid_order.push_back(id);
    st.ok = true;
}

void DocumentCompiler::build_primitive(const json& feat, const std::string& id, const std::string& type,
                                       FeatureStatus& st) {
    // Base primitives, centered on the origin and built along their natural
    // local +Z by default. An optional `at` [x,y,z] param MOVES the primitive
    // and an optional `axis` ORIENTS it, so a boss/cut/hole can sit off-origin
    // pointing any direction (e.g. a cylinder cut at a corner = an off-center
    // hole; axis:[1,0,0] = a cross-bore) — see the orientation/placement block
    // after the solid is built. Port of engine/doc/features/primitives.py.
    TopoDS_Shape solid;
    if (type == "box") {
        // Validate the box dims UP FRONT (Bug A6): a 0/negative length, width
        // or height used to fall through to make_box_centered and surface late
        // as the opaque "box produced an empty solid". Reject with a clear,
        // dimension-named message instead.
        const double bl = num_or_expr(feat.at("length"), env);
        const double bw = num_or_expr(feat.at("width"), env);
        const double bh = num_or_expr(feat.at("height"), env);
        if (!(bl > 0.0 && bw > 0.0 && bh > 0.0))
            throw std::runtime_error("box: length/width/height must be > 0");
        // SUB-TOLERANCE guard (Bug K7): a dim above 0 but below OCCT's modelling
        // tolerance (1e-7) builds a degenerate solid that surfaces late as the
        // opaque "unknown error during feature compile". Name the offending dim.
        {
            const double kMinDim = 1e-7;  // Precision::Confusion
            const double bad = std::min({bl, bw, bh});
            if (bad < kMinDim) {
                char buf[160];
                std::snprintf(buf, sizeof(buf),
                    "box: dimension %.3g is below the minimum tolerance (%.0e mm)",
                    bad, kMinDim);
                throw std::runtime_error(buf);
            }
        }
        solid = ::geom::make_box_centered(bl, bw, bh);
    } else if (type == "cylinder") {
        // Sibling primitive on the SAME code path: validate up front so a
        // 0/negative radius or height errors clearly, not as "empty solid".
        const double cr = num_or_expr(feat.at("radius"), env);
        const double ch = num_or_expr(feat.at("height"), env);
        if (!(cr > 0.0 && ch > 0.0))
            throw std::runtime_error("cylinder: radius/height must be > 0");
        solid = ::geom::make_cylinder_centered(cr, ch);
    } else if (type == "sphere") {
        const double sr = num_or_expr(feat.at("radius"), env);
        if (!(sr > 0.0))
            throw std::runtime_error("sphere: radius must be > 0");
        solid = ::geom::make_sphere(sr);
    } else if (type == "cone") {
        // A cone allows ONE radius to be 0 (a pointed apex), but not both, and
        // the height must be positive.
        const double cr1 = num_or_expr(feat.at("r1"), env);
        const double cr2 = num_or_expr(feat.at("r2"), env);
        const double cch = num_or_expr(feat.at("height"), env);
        if (!(cr1 >= 0.0 && cr2 >= 0.0 && (cr1 > 0.0 || cr2 > 0.0)))
            throw std::runtime_error(
                "cone: r1/r2 must be >= 0 and not both 0");
        if (!(cch > 0.0))
            throw std::runtime_error("cone: height must be > 0");
        solid = ::geom::make_cone_centered(cr1, cr2, cch);
    } else {  // torus
        const double mr = num_or_expr(feat.at("major_r"), env);
        const double nr = num_or_expr(feat.at("minor_r"), env);
        if (!(mr > 0.0 && nr > 0.0))
            throw std::runtime_error("torus: major_r/minor_r must be > 0");
        solid = ::geom::make_torus(mr, nr);
    }
    if (solid.IsNull())
        throw std::runtime_error(type + " produced an empty solid");

    // ORIENTATION + PLACEMENT. `axis`, `at`, `at_offset` and `centered` stay
    // NORMAL, auditable feature params — plain editable values shown in the
    // tree and patchable via edit_feature; there is no hidden or baked
    // transform. An `at` [x,y,z] point translates the centered primitive so a
    // boss/cut/hole can sit off-origin, and `axis` rotates the primitive's
    // natural local +Z onto an arbitrary direction so a sideways cylinder no
    // longer needs a sketch+extrude. With `centered:false` the primitive's
    // natural base/corner sits at `at` (SolidWorks convention): box corner,
    // cylinder/cone base center; sphere/torus have no corner so they stay
    // centered on `at`.
    //
    // NORMATIVE ORDER: build centred -> rotate local +Z onto `axis` about the
    // ORIGIN -> add the `centered:false` base offset ALONG THE ROTATED AXIS ->
    // translate by `at` -> add `at_offset`. `axis` defaults to [0,0,1], where
    // the rotation is skipped outright so every pre-existing primitive keeps
    // bit-identical topology. A sphere is rotation-invariant, so it accepts
    // `axis` as a documented geometric no-op rather than erroring.
    Eigen::Vector3d tool_at(0, 0, 0), tool_axis(0, 0, 1);  // the placed axis line
    {
        // (1) The requested axis. `axis` is the canonical feature-level key
        // (op_add_feature hoists it into params, normalize_feature merges params
        // back to the top level — exactly how `at`/`centered` arrive). `axis_dir`
        // is what normalize_feature leaves behind when the model routed the
        // direction through the refs.axis slot instead (a reserved datum
        // "axis.x", or an explicit {"axis":[x,y,z]} wrapper) — honour that form
        // too rather than dropping it silently.
        Eigen::Vector3d paxis(0, 0, 1);
        // An explicit null means "not specified" (same tolerance `plane`/
        // `offset` already give), not a malformed direction.
        const bool has_axis = feat.contains("axis") && !feat.at("axis").is_null();
        const bool has_axis_dir =
            feat.contains("axis_dir") && !feat.at("axis_dir").is_null();
        const char* akey = has_axis ? "axis" : has_axis_dir ? "axis_dir" : nullptr;
        if (akey) {
            const json& av = feat.at(akey);
            std::optional<Eigen::Vector3d> pa = parse_signed_axis(av);
            if (!pa)
                throw std::runtime_error(
                    type + ": axis must be [x,y,z] or one of \"x\", \"+x\", "
                    "\"-x\", \"y\", \"+y\", \"-y\", \"z\", \"+z\", \"-z\" (got " +
                    av.dump() + ")");
            if (!pa->allFinite() || !(pa->norm() > 1e-9))
                throw std::runtime_error(
                    type + ": axis " + av.dump() + " is zero-length or "
                    "non-finite — give a real direction, e.g. axis:[1,0,0]");
            paxis = pa->normalized();
        }

        Eigen::Vector3d at(0, 0, 0);
        bool placed = false;
        auto at_it = feat.find("at");
        // (2) RELATIONAL placement: `at` may be a geometry QUERY ({"of":"face",
        // "side":"top"}) instead of a coordinate — place the primitive at the
        // centroid of the matched face/edge on the current body, so a model can
        // say "a boss on the top face" with no coordinates.
        if (at_it != feat.end() && at_it->is_object() &&
            chudware::doc::is_geom_query(*at_it)) {
            const TopoDS_Shape& abody = last_body_shape("at");
            chudware::doc::QueryPicks qp = chudware::doc::resolve_geom_query(abody, *at_it);
            if (!qp.error.empty())
                throw std::runtime_error(std::string("at: ") + qp.error);
            if (qp.selectors.empty())
                throw std::runtime_error("at: query matched no geometry");
            const json& c = qp.selectors.front().at("centroid");
            at = Eigen::Vector3d(c[0].get<double>(), c[1].get<double>(),
                                 c[2].get<double>());
            placed = true;
        } else if (at_it != feat.end() && at_it->is_array() && at_it->size() >= 3 &&
            (*at_it)[0].is_number()) {
            at = Eigen::Vector3d((*at_it)[0].get<double>(),
                                 (*at_it)[1].get<double>(),
                                 (*at_it)[2].get<double>());
            placed = true;
        }
        // (3) The `centered:false` base offset, measured on the UNROTATED
        // centred solid's unpadded bbox, then carried through the rotation
        // with the body.
        Eigen::Vector3d base_off(0, 0, 0);
        bool has_base = false;
        if (!feat.value("centered", true)) {
            Bnd_Box bb;
            BRepBndLib::Add(solid, bb);
            if (!bb.IsVoid()) {
                double xmn, ymn, zmn, xmx, ymx, zmx;
                // Bnd_Box's tolerance padding is not geometry: including it
                // lifts a nominally touching base off the target face.
                bb.SetGap(0.0);
                bb.Get(xmn, ymn, zmn, xmx, ymx, zmx);
                if (type == "box") {
                    base_off = Eigen::Vector3d((xmx - xmn) / 2.0, (ymx - ymn) / 2.0,
                                               (zmx - zmn) / 2.0);
                } else if (type == "cylinder" || type == "cone") {
                    base_off.z() = (zmx - zmn) / 2.0;
                }
                has_base = true;
            }
        }
        // (4) Rotate local +Z onto `axis` about the origin, BEFORE any
        // translation, and carry the base offset through the same rotation so
        // "base sits at `at`" still holds on the rotated axis. The default +Z
        // takes no transform at all (identity fast path). The antiparallel case
        // (-Z) has a degenerate cross product, so spin a half turn about +X.
        const double cosang = paxis.z();  // paxis is unit; dot with +Z
        if (cosang < 1.0 - 1e-12) {
            Eigen::Vector3d rot_axis(1, 0, 0);
            double angle = PI;
            if (cosang > -1.0 + 1e-12) {
                rot_axis = Eigen::Vector3d(0, 0, 1).cross(paxis).normalized();
                angle = std::acos(std::max(-1.0, std::min(1.0, cosang)));
            }
            solid = ::geom::rotate_copy(solid, Eigen::Vector3d::Zero(), rot_axis,
                                        angle);
            if (solid.IsNull())
                throw std::runtime_error(type +
                                         ": axis rotation produced an empty solid");
            base_off = Eigen::AngleAxisd(angle, rot_axis) * base_off;
        }
        if (has_base) {
            at += base_off;
            placed = true;
        }
        // (5) Optional `at_offset:[dx,dy,dz]` — a world-axis nudge on top of
        // either an absolute or a relational `at` (e.g. a boss centred on the
        // top face then raised: at={of:face,side:top}, at_offset:[0,0,10]).
        if (feat.contains("at_offset") && feat.at("at_offset").is_array() &&
            feat.at("at_offset").size() >= 3 && feat.at("at_offset")[0].is_number()) {
            const json& o = feat.at("at_offset");
            at += Eigen::Vector3d(o[0].get<double>(), o[1].get<double>(),
                                  o[2].get<double>());
            placed = true;
        }
        if (placed) solid = ::geom::translate_copy(solid, at);
        tool_at = at;
        tool_axis = paxis;
    }

    const std::string pmode = solid_mode(feat, "boss");
    const BodyTargets targets = solid_targets(solid, pmode, feat);
    const std::string ptgt = targets.ids.empty() ? std::string() : targets.ids.front();
    if (ptgt.empty()) {
        if (pmode == "cut")
            throw std::runtime_error(type + ": cut mode requires an existing body");
        results[id] = SolidResult{solid};
        record_tool(id, "add", solid);
    } else {
        const TopoDS_Shape& target = targets.shape;
        // Additive booleans run build123d's clean() (UnifySameDomain) like the
        // extrude/loft/mirror/pattern boss paths: a plain fuse leaves every flush
        // or overlapping primitive's coplanar faces split, and the viewport draws
        // those splits as seams that read as "not fused" (6-axis arm, 2026-09-27:
        // upper_arm had 125 faces where 57 describe the solid).
        // A raw result whose volume the operands rule out is not unified (that
        // can run out of memory) and goes to the retry below. A cut removes at
        // most the tool; a fuse keeps at least the larger operand and at most both.
        // Checked when the result's solid count changed (the palm's broken cut
        // turned one solid into three slivers) or the boolean warned (a crossing
        // cut into a finger part left one solid of 76 of 5841 mm^3), so a clean
        // boolean costs no extra volume integral.
        bool sane = true;
        double raw_volume = -1.0;
        const auto accept = [&](const TopoDS_Shape& raw, bool warned) {
            auto solids = [](const TopoDS_Shape& s) {
                int n = 0;
                for (TopExp_Explorer e(s, TopAbs_SOLID); e.More(); e.Next()) ++n;
                return n;
            };
            if (!warned && solids(raw) == solids(target)) return true;
            const double vt = volumes.mass_or_zero(target);
            const double vs = volumes.mass_or_zero(solid);
            raw_volume = volumes.mass_or_zero(raw);
            const double tol = 1e-6 * std::max(1.0, vt + vs);
            sane = pmode == "cut"
                       ? raw_volume >= vt - vs - tol && raw_volume <= vt + tol
                       : raw_volume >= std::max(vt, vs) - tol &&
                             raw_volume <= vt + vs + tol;
            return sane;
        };
        const bool outward = outward_solids(target, solid);
        TopoDS_Shape out =
            (pmode == "cut")
                ? ::geom::cut_unify(target, solid, accept, outward, &valid_bodies)
                : ::geom::fuse_unify(target, solid, accept, outward, &valid_bodies);
        if (out.IsNull())
            throw std::runtime_error("primitive boolean " + pmode +
                                     " produced an empty shape");
        // OCCT can return an INVALID solid from a boolean of two valid ones (a
        // tunnel boss on a finger part lost 140 mm^3 and left the body broken;
        // a later cut on it then ran UnifySameDomain out of memory). Retry with
        // a small fuzzy value or, for a round tool, a turned seam, and keep a
        // retry only if it is valid AND its volume is the exact one the
        // operands imply; otherwise refuse the feature instead of carrying a
        // broken body forward. Only a body that was valid before is retried, so the
        // faces the result shares with it need no second look.
        if (sane && !valid_bodies.Contains(out)) {
            const bool fresh_ok = ::geom::valid_except_shared_faces(out, target);
            if (fresh_ok) {
                const TopoDS_Shape* base = valid_given.Seek(target);
                valid_given.Bind(out, base ? TopoDS_Shape(*base) : target);
            }
            if ((fresh_ok && valid_bodies.Contains(target)) ||
                (!fresh_ok && BRepCheck_Analyzer(out).IsValid()))
                valid_bodies.Add(out);
            else
                sane = fresh_ok;
        }
        if (!sane && BRepCheck_Analyzer(target).IsValid()) {
            auto vol_of = [](const TopoDS_Shape& s) {
                GProp_GProps g;
                BRepGProp::VolumeProperties(s, g);
                return g.Mass();
            };
            const double vt = vol_of(target), vs = vol_of(solid);
            const TopoDS_Shape common = BRepAlgoAPI_Common(target, solid).Shape();
            const bool common_ok =
                !common.IsNull() && BRepCheck_Analyzer(common).IsValid();
            const double vc = common_ok ? vol_of(common) : 0.0;
            const double want = pmode == "cut" ? vt - vc : vt + vs - vc;
            auto run = [&](const TopoDS_Shape& tool, double fuzzy) {
                TopTools_ListOfShape a, b;
                a.Append(target);
                b.Append(tool);
                std::unique_ptr<BRepAlgoAPI_BooleanOperation> op;
                if (pmode == "cut") op = std::make_unique<BRepAlgoAPI_Cut>();
                else op = std::make_unique<BRepAlgoAPI_Fuse>();
                op->SetArguments(a);
                op->SetTools(b);
                op->SetNonDestructive(Standard_True);
                if (fuzzy > 0.0) op->SetFuzzyValue(fuzzy);
                op->Build();
                return op->IsDone() ? op->Shape() : TopoDS_Shape();
            };
            std::vector<std::pair<TopoDS_Shape, double>> tries = {
                {solid, 1e-5}, {solid, 1e-4}};
            if (type == "cylinder" || type == "cone" || type == "torus")
                for (double turn : {1.0, 2.5})
                    tries.push_back(
                        {::geom::rotate_copy(solid, tool_at, tool_axis, turn), 0.0});
            TopoDS_Shape fixed;
            for (const auto& [tool, fuzzy] : tries) {
                if (!common_ok || tool.IsNull()) break;
                const TopoDS_Shape r = run(tool, fuzzy);
                if (r.IsNull() || !BRepCheck_Analyzer(r).IsValid()) continue;
                if (std::abs(vol_of(r) - want) > 1e-4 * std::max(1.0, want)) continue;
                fixed = ::geom::unify_same_domain(r);
                solid = tool;
                break;
            }
            if (fixed.IsNull())
                throw std::runtime_error(
                    type + " " + pmode + ": the geometry kernel produced an invalid "
                    "solid for this " + type + " against the body (the tool's surface "
                    "probably touches or runs tangent to an existing face, edge or "
                    "seam). The body before it is valid; nudge the tool (e.g. its "
                    "radius by 0.01 mm, or its end off the neighbouring face) and "
                    "apply it again.");
            out = fixed;
        }
        if (pmode == "cut") {
            const double gb = volumes.mass(target);
            double ga = volumes.mass(out);
            // A round tool whose seam lies on an earlier same-radius channel's
            // seam (a bent channel continuing the last one, #443) can leave
            // OCCT's cut with nothing removed. The tool is symmetric about its
            // axis: turn it about that axis, which moves only its seam, and cut
            // again.
            if (std::abs(ga - gb) < 1e-9 &&
                (type == "cylinder" || type == "cone" || type == "torus")) {
                const TopoDS_Shape spun =
                    ::geom::rotate_copy(solid, tool_at, tool_axis, 1.0);
                const TopoDS_Shape again =
                    spun.IsNull() ? TopoDS_Shape() : ::geom::cut_unify(target, spun);
                if (!again.IsNull() && std::abs(volumes.mass(again) - gb) >= 1e-9) {
                    solid = spun;
                    out = again;
                    ga = volumes.mass(out);
                }
            }
            if (std::abs(ga - gb) < 1e-9) {
                // Bare "primitive cut removed no material" told the model
                // WHAT happened and nothing about WHY. Live 2026-08-04
                // (replay repro-holster-2) it re-aimed the same drain cut
                // five times — a quarter of the turn's step budget — because
                // nothing said the tool was sitting outside the body. Report
                // both bounding boxes: the overlap is then arithmetic, not a
                // guess. Same shape as the boss guard below.
                auto box_of = [](const TopoDS_Shape& s) {
                    Bnd_Box bb;
                    BRepBndLib::Add(s, bb);
                    if (bb.IsVoid()) return std::string("(empty)");
                    double xa, ya, za, xb, yb, zb;
                    bb.Get(xa, ya, za, xb, yb, zb);
                    std::ostringstream os;
                    os.precision(4);
                    os << "[" << xa << "," << ya << "," << za << "]..["
                       << xb << "," << yb << "," << zb << "]";
                    return os.str();
                };
                // A cut goes to the current body only. When the tool does reach
                // another live body (a palm whose chain broke off a fragment that
                // became "current"), name it: body:"fN" is then the fix.
                std::string elsewhere;
                for (const std::string& other : solid_order) {
                    if (consumed.count(other) || other == ptgt) continue;
                    const TopoDS_Shape& ob = require_solid(results, other, "body");
                    Bnd_Box obb, tbb;
                    BRepBndLib::Add(ob, obb);
                    BRepBndLib::Add(solid, tbb);
                    if (obb.IsOut(tbb)) continue;
                    if (std::abs(volumes.mass(::geom::cut(ob, solid)) -
                                 volumes.mass(ob)) < 1e-9)
                        continue;
                    elsewhere += (elsewhere.empty() ? "" : ", ") +
                                 std::string("'") + other + "' (bbox " +
                                 box_of(ob) + ")";
                }
                if (!elsewhere.empty())
                    throw std::runtime_error(
                        type + " cut removed no material from the current body '" +
                        ptgt + "' (bbox " + box_of(target) + "), but the tool does "
                        "overlap " + elsewhere + ". A cut without `body` goes to "
                        "the current (most recent) body only: give body:\"<id>\" "
                        "to cut that one, or find why the current body is a "
                        "separate fragment (a refused boss earlier in its chain).");
                throw std::runtime_error(
                    type + " cut removed no material — the tool and the body "
                    "do not overlap. Body bbox " + box_of(target) +
                    ", cut tool bbox " + box_of(solid) +
                    ". Primitives are CENTRED on the origin unless you place "
                    "them: give at:{\"of\":\"face\",\"side\":\"top\"} or an "
                    "explicit position inside the body bbox above, and make "
                    "the tool long enough to pass through. Move the tool "
                    "before changing its size.");
            }
            require_cut_removed_material(type + " cut", gb, ga);
            warn_cut_line_contact(st, type + " cut", target, out);
        } else {
            // Symmetric buried-boss guard: a primitive boss merged into a body
            // that adds NO volume lies entirely inside it. Report the
            // OBSERVATION and list the plausible causes — do not assert one of
            // them as fact (same lesson as the extrude-boss guard below, live
            // run run-42508173312214: a single-cause message sent the model
            // three calls deep fixing something that was never wrong).
            const double gb = volumes.mass(target);
            const double ga = volumes.mass(out);
            const std::string redundant = feat.value("redundant", std::string("fail"));
            if (redundant != "fail" && redundant != "keep")
                throw std::runtime_error(type + ": redundant must be \"fail\" or "
                                         "\"keep\" (got \"" + redundant + "\")");
            if (ga <= gb + 1e-9) {
                // No volume gained has two readings: the primitive really lies
                // inside the body, or the kernel's fuse failed (a body left
                // non-manifold by an earlier near-tangent boss makes every later
                // fuse come back empty: 158 failures after one boss on a palm).
                // Their common volume tells them apart, except on a body that
                // is already non-manifold: there the common is no more
                // trustworthy than the fuse (it reported every later channel boss
                // of the palm as buried), so name the boss that broke the body.
                if (auto bad = nonmanifold_since.find(ptgt);
                    bad != nonmanifold_since.end())
                    throw std::runtime_error(
                        type + " boss added no material: the body it fuses into "
                        "has been non-manifold since " + bad->second + ", and the "
                        "kernel's fuses into such a body come back empty, so the "
                        "bosses after that one fail the same way (redundant:"
                        "\"keep\" does not apply). Fix " + bad->second + " first: "
                        "overlap or separate the geometry it touches by ~0.05 mm.");
                const double vs = volumes.mass(solid);
                double vc = -1.0;
                try {
                    BRepAlgoAPI_Common common(target, solid);
                    if (common.IsDone()) vc = volumes.mass(common.Shape());
                } catch (const Standard_Failure&) {
                }
                const bool buried =
                    vs > 0.0 && std::abs(vc - vs) <= 1e-4 * std::max(1.0, vs);
                if (buried && redundant == "keep") {
                    // CSG-style recipes (OpenSCAD unions) put a boss on every
                    // segment and some land inside material already there.
                    // Refusing one left the next boss of its chain detached, and
                    // every later cut went to that fragment (987 failures on a
                    // 1302-op palm). Opted in, it stays as a no-op on the target
                    // unchanged: the fuse of a buried sphere can come back with no
                    // faces at all, which must not be committed.
                    out = target;
                    const std::string w = type + " boss added no material (it "
                        "lies inside the body); kept because redundant:\"keep\"";
                    st.warning = st.warning.empty() ? w : st.warning + "; " + w;
                } else if (buried) {
                    throw std::runtime_error(
                        type + " boss added no material — the fuse with the "
                        "current body gained zero volume, so this primitive lies "
                        "entirely inside it. Plausible causes: (a) it is smaller "
                        "than, and sits inside, the body it merged into; (b) "
                        "primitives are CENTRED on the origin, so it needs placing "
                        "on the surface, e.g. at:{\"of\":\"face\",\"side\":\"top\"}, "
                        "or centered:false; (c) mode:\"cut\" was meant instead of a "
                        "boss. Check the placement before changing anything else. "
                        "In a CSG-style recipe, redundant:\"keep\" keeps it.");
                } else {
                    throw std::runtime_error(
                        type + " boss: the fuse with the current body came back "
                        "with no added material, but the primitive is not inside "
                        "the body (" + std::to_string(vc < 0 ? 0.0 : vc) + " of " +
                        std::to_string(vs) + " mm^3 overlaps it). The geometry "
                        "kernel failed on this placement, often an exact or "
                        "near tangency with existing material: nudge the primitive "
                        "(e.g. its radius by 0.01 mm) and apply it again.");
                }
            }
        }
        record_tool(id, pmode == "cut" ? "cut" : "add", solid);
        consumed.insert(targets.ids.begin(), targets.ids.end());
        source_of[id] = ptgt;  // owner-map: result derives from the target body
        results[id] = SolidResult{out};
    }
    tool_body_of[id] = solid;
    feature_op_of[id] = pmode == "cut" ? "cut" : "add";
    solid_order.push_back(id);
    st.ok = true;
}

void DocumentCompiler::build_import(const json& feat, const json& raw, const std::string& id,
                                    FeatureStatus& st) {
    // Import a neutral B-rep file as frozen body/bodies (engine/doc/features/
    // import_feature.py). PREFER geometry BAKED into the feature itself
    // (`embedded_brep`, written by doc_import_file): that makes a saved .step+
    // self-contained — it no longer depends on the original source file
    // surviving on disk (Bug N-8). Fall back to re-reading `source_path` for
    // legacy features / when no blob is present. Each imported body becomes
    // its OWN body ("<id>#k"), so a multi-body STEP keeps its bodies separate
    // (Bug N-5) instead of being merged into one compound.
    std::vector<TopoDS_Shape> solids;
    // Body-name roster, parallel to `solids` ("" where the source names
    // nothing). It is what keep_bodies/exclude_bodies match strings against,
    // and what an unknown-name error lists back to the caller. Until now
    // `embedded_body_names` (written by doc_import_file) was never read by the
    // compiler at all.
    std::vector<std::string> body_names;
    std::string src_desc;
    const std::string source_reference = str_field(feat, "source_path", "");
    if (native_policy::rooted() && !source_reference.empty())
        native_policy::resolve_reference(source_reference);
    // Read where the document keeps it: many megabytes for an imported mesh.
    const auto params = raw.find("params");
    const bool nested = params != raw.end() && params->is_object() && params->contains("embedded_brep");
    const json& holder = nested ? *params : raw;
    const auto stored = holder.find("embedded_brep");
    if (stored != holder.end() && !stored->is_string())
        throw std::runtime_error("field 'embedded_brep' must be a string");
    static const std::string none;
    const std::string& embedded =
        stored != holder.end() ? stored->get_ref<const std::string&>() : none;
    std::string embedded_error;
    if (!embedded.empty()) {
        src_desc = "embedded geometry";
        // Key by content hash, not the multi-MB blob string.
        const uint64_t emb_key = cc_fnv1a(embedded);
        auto cit = import_cache.find(emb_key);
        if (cit != import_cache.end()) {
            solids = cit->second;  // SHARE the cached TShape(s) across identical imports
        } else {
            // DXF/DWG/SAT imports bake one compound child per imported body
            // (`embedded_bodies` of them): keep that grouping, as the source
            // re-read below does, so a drawing's 2D profile (faces + construction
            // wires) stays one body beside its ACIS solids instead of splitting
            // into face-less wire bodies. Other formats split into solids +
            // remnants as before.
            const TopoDS_Shape baked = brep_b64_to_shape(embedded, &embedded_error);
            const std::string bfmt = str_field(feat, "format", "");
            const auto nit = feat.find("embedded_bodies");
            const long long baked_n =
                nit != feat.end() && nit->is_number_integer() ? nit->get<long long>() : -1;
            std::vector<TopoDS_Shape> children;
            if ((bfmt == "dxf" || bfmt == "dwg" || bfmt == "sat") && !baked.IsNull() &&
                baked.ShapeType() == TopAbs_COMPOUND)
                for (TopoDS_Iterator it(baked); it.More(); it.Next())
                    children.push_back(it.Value());
            solids = baked_n > 0 && static_cast<long long>(children.size()) == baked_n
                         ? children
                         : split_import_bodies(baked);
            // Documents saved before the STEP import did this hold the geometry as it was read.
            for (TopoDS_Shape& solid : solids) solid = ::geom::without_repeated_rims(solid);
            if (embedded_error.empty()) import_cache.emplace(emb_key, solids);
        }
    }
    if (solids.empty()) {
        // No usable embedded blob — read the source file (legacy path).
        const std::string src_path = native_policy::resolve_reference(
            str_field(feat, "source_path", ""));
        if (chudware::util::networkRefRefused(src_path, {}))
            throw std::runtime_error("import: " + (embedded_error.empty()
                ? chudware::util::networkRefMessage(src_path) : embedded_error));
        if (!embedded_error.empty() &&
            (src_path.empty() || !std::filesystem::exists(std::filesystem::u8path(src_path))))
            throw std::runtime_error("import: the geometry stored in this file cannot be used: " +
                                     embedded_error);
        if (src_path.empty())
            throw std::runtime_error(
                "import feature has neither embedded geometry nor 'source_path'");
        src_desc = src_path;
        std::string ifmt = str_field(feat, "format", "");
        if (ifmt.empty()) ifmt = detect_format(src_path);
        std::vector<std::pair<std::string, TopoDS_Shape>> imported;
        std::vector<std::string> import_warnings;
        try {
            imported = import_bodies(src_path, ifmt, &import_warnings);
        } catch (const OpError& oe) {
            throw std::runtime_error("import failed for '" + src_path +
                                     "': " + oe.what());
        }
        for (const std::string& warning : import_warnings)
            st.warning = st.warning.empty() ? warning : st.warning + "; " + warning;
        for (auto& [name, shp] : imported)
            if (!shp.IsNull()) {
                solids.push_back(shp);
                body_names.push_back(name);
            }
    }
    if (solids.empty())
        throw std::runtime_error("import: no usable bodies in '" + src_desc + "'");
    if (body_names.empty()) {
        if (auto nit = feat.find("embedded_body_names");
            nit != feat.end() && nit->is_array())
            for (const auto& nv : *nit)
                body_names.push_back(nv.is_string() ? nv.get<std::string>()
                                                    : std::string());
    }
    body_names.resize(solids.size());

    // --- keep_bodies / exclude_bodies: sub-select which of a multi-body
    // import actually becomes a body. Merging independently sourced CAD means
    // importing a vendor STEP that carries the whole assembly when only one
    // part of it is wanted; without this the extra bodies land in the document
    // and every mass/interference number afterwards is wrong. Entries are
    // 1-based ordinals (matching the "<fid>#k" body order) or body-name
    // strings matched against the roster above. An unknown entry is a COMPILE
    // ERROR listing the roster — a silently ignored filter is how the wrong
    // body ships. Dropped bodies are never registered, so a downstream
    // reference to one fails through the normal require_solid path.
    {
        auto roster = [&]() {
            std::ostringstream os;
            for (std::size_t k = 0; k < solids.size(); ++k) {
                if (k) os << ", ";
                os << (k + 1);
                if (!body_names[k].empty()) os << ":\"" << body_names[k] << "\"";
            }
            return os.str();
        };
        std::vector<char> keep(solids.size(), 1);
        auto apply_list = [&](const json& list, const char* pname, char on) {
            for (const auto& e : list) {
                if (e.is_number_integer()) {
                    const long long ord = e.get<long long>();
                    if (ord < 1 || ord > static_cast<long long>(solids.size()))
                        throw std::runtime_error(
                            std::string("import: ") + pname + " has no body " +
                            std::to_string(ord) + " — ordinals are 1-based and '" +
                            src_desc + "' has " + std::to_string(solids.size()) +
                            " bodies: " + roster());
                    keep[static_cast<std::size_t>(ord) - 1] = on;
                } else if (e.is_string()) {
                    const std::string want = e.get<std::string>();
                    bool hit = false;
                    for (std::size_t k = 0; k < solids.size(); ++k)
                        if (body_names[k] == want) {
                            keep[k] = on;
                            hit = true;
                        }
                    if (!hit)
                        throw std::runtime_error(
                            std::string("import: ") + pname + " names no body '" +
                            want + "' — '" + src_desc + "' has " +
                            std::to_string(solids.size()) + " bodies: " + roster());
                } else {
                    throw std::runtime_error(
                        std::string("import: ") + pname +
                        " entries must be a 1-based body ordinal (int) or a body "
                        "name (string); bodies here: " + roster());
                }
            }
        };
        auto kit = feat.find("keep_bodies");
        if (kit != feat.end() && kit->is_array()) {
            if (kit->empty())
                throw std::runtime_error(
                    "import: keep_bodies is empty — omit it to keep every body. "
                    "Bodies here: " + roster());
            std::fill(keep.begin(), keep.end(), 0);
            apply_list(*kit, "keep_bodies", 1);
        }
        auto xit = feat.find("exclude_bodies");
        if (xit != feat.end() && xit->is_array())
            apply_list(*xit, "exclude_bodies", 0);

        if (std::find(keep.begin(), keep.end(), 1) == keep.end())
            throw std::runtime_error(
                "import: keep_bodies/exclude_bodies dropped every body of '" +
                src_desc + "' — an import must yield at least one body. Bodies "
                "here: " + roster());
        std::vector<TopoDS_Shape> kept;
        std::vector<std::string> kept_names;
        for (std::size_t k = 0; k < solids.size(); ++k)
            if (keep[k]) {
                kept.push_back(solids[k]);
                kept_names.push_back(body_names[k]);
            }
        solids = std::move(kept);
        body_names = std::move(kept_names);
    }

    // Register each surviving body as a separate body (id = "<fid>" then
    // "<fid>#k"), renumbered over the KEPT set.
    for (std::size_t k = 0; k < solids.size(); ++k) {
        std::string pid = (k == 0) ? id : id + "#" + std::to_string(k);
        results[pid] = SolidResult{solids[k]};
        if (!TopExp_Explorer(solids[k], TopAbs_SOLID).More())
            body_kinds[pid] = "surface";
        solid_order.push_back(pid);
    }
    st.ok = true;
}

void DocumentCompiler::build_split(const json& feat, const std::string& id, FeatureStatus& st) {
    // Split the running solid(s) by a planar tool into pieces (engine/doc/
    // features/split.py). PLANAR tool only here (a datum plane / reserved
    // plane; non-planar BOP surface split is deferred). keep="both" yields
    // both half-pieces, "above"/"below" keep one side along +normal. Each
    // resulting piece is a separate body — gated on exact piece volume.
    const std::string keep = feat.value("keep", std::string("both"));
    if (keep != "both" && keep != "above" && keep != "below")
        throw std::runtime_error(
            "split: unknown keep '" + keep + "'. keep must be one of "
            "\"both\", \"above\", \"below\"");
    if (!feat.contains("tool"))
        throw std::runtime_error("split: refs.tool is required (a planar datum)");

    // --- non-planar / surface split (split.py::_surface_split) ----------
    // A FACE selector whose best match across the running bodies is a CURVED
    // surface takes the general BOP splitter path (BRepAlgoAPI_Splitter);
    // planar faces, datum planes, and reserved planes fall through to the
    // half-space planar path below (behaviour for planar tools unchanged).
    // Mirrors split.py::_tool_is_curved_face -> _surface_split exactly.
    bool nonplanar_done = false;
    {
        const json& tool = feat.at("tool");
        bool tool_is_face_sel = tool.is_object() &&
                                tool.value("kind", std::string()) == "face";
        TopoDS_Face tool_face;
        std::string owner_id;  // id of the body that OWNS the tool face
        bool tool_resolved = false;
        bool tool_is_curved = false;
        if (tool_is_face_sel) {
            // Resolve the face pick against every surviving solid body (the
            // oracle scans ctx.bodies and keeps the best-scoring match); take
            // the first body that resolves it, tracking the owner id so the
            // owning body is never split by its own face.
            for (const std::string& cand : solid_order) {
                if (consumed.count(cand)) continue;
                if (!std::holds_alternative<SolidResult>(*results.at(cand))) continue;
                const TopoDS_Shape& cb = std::get<SolidResult>(*results.at(cand)).shape;
                if (cb.IsNull()) continue;
                chudware::doc::FacePicks fp =
                    chudware::doc::resolve_face_picks(cb, tool, "tool");
                if (!fp.faces.empty()) {
                    tool_face = fp.faces.front();
                    owner_id = cand;
                    tool_resolved = true;
                    BRepAdaptor_Surface ad(tool_face);
                    tool_is_curved = (ad.GetType() != GeomAbs_Plane);
                    break;
                }
            }
        }
        if (tool_resolved && tool_is_curved) {
            // Gather surviving solids the tool acts on (the running bodies).
            std::vector<std::string> targets;
            for (const std::string& sid : solid_order)
                if (!consumed.count(sid) &&
                    std::holds_alternative<SolidResult>(*results.at(sid)))
                    targets.push_back(sid);
            if (targets.empty())
                throw std::runtime_error("split: no body to split");

            std::vector<std::pair<std::string, TopoDS_Shape>> new_pieces;
            int split_count = 0;
            for (const std::string& sid : targets) {
                // A body is never split by one of its OWN faces (degenerate:
                // BOP returns it whole) — pass the owner through unchanged.
                if (sid == owner_id) continue;
                const TopoDS_Shape& body =
                    std::get<SolidResult>(*results.at(sid)).shape;
                std::vector<TopoDS_Shape> kept =
                    ::geom::split_solid_by_surface(body, tool_face, keep);
                if (kept.empty()) continue;  // surface missed/tangent
                ++split_count;
                consumed.insert(sid);
                for (const TopoDS_Shape& piece : kept)
                    new_pieces.emplace_back(sid, piece);
            }
            if (split_count == 0)
                throw std::runtime_error(
                    "split: the tool surface does not intersect/divide any body");

            // Register each kept piece as a new solid (id = "<fid>#k").
            int k = 0;
            for (auto& [src_id, shp] : new_pieces) {
                std::string pid =
                    (k == 0 && new_pieces.size() == 1)
                        ? id
                        : id + "#" + std::to_string(k);
                results[pid] = SolidResult{shp};
                solid_order.push_back(pid);
                source_of[pid] = src_id;
                ++k;
            }
            st.ok = true;
            nonplanar_done = true;  // skip the planar half-space path
        }
    }

    if (!nonplanar_done) {
    auto tp = resolve_plane_ref(feat.at("tool"));
    if (!tp)
        throw std::runtime_error(
            "split: tool is not a planar datum (face-selector tools not yet ported)");
    const Eigen::Vector3d point = tp->origin;
    const Eigen::Vector3d normal = tp->normal.normalized();

    // Gather surviving solids (the running bodies the plane acts on).
    std::vector<std::string> targets;
    for (const std::string& sid : solid_order)
        if (!consumed.count(sid) &&
            std::holds_alternative<SolidResult>(*results.at(sid)))
            targets.push_back(sid);
    if (targets.empty())
        throw std::runtime_error("split: no body to split");

    // Reach must cover every body; half-space box near-face on the plane,
    // body extending +normal (mirrors split.py::_half_space exactly).
    double reach = 100.0;
    for (const std::string& sid : targets) {
        Bnd_Box bb;
        BRepBndLib::Add(std::get<SolidResult>(*results.at(sid)).shape, bb);
        if (bb.IsVoid()) continue;
        double xmn, ymn, zmn, xmx, ymx, zmx;
        bb.Get(xmn, ymn, zmn, xmx, ymx, zmx);
        Eigen::Vector3d d(xmx - xmn, ymx - ymn, zmx - zmn);
        reach = std::max(reach, std::max(d.norm(), 1e-3));
    }
    reach = reach * 2.0 + 10.0;

    // Half-space box: a 2*reach cube spanning u,v∈[-reach,reach] and
    // n∈[0,2*reach] in the plane's local frame, so its near face IS the
    // cutting plane and it fills the +normal side (mirrors split.py's
    // make_box(2r,2r,2r).translate(-r,-r,0) placed by the cut plane).
    chudware::geom::SketchPlane cut = chudware::geom::SketchPlane::from(point, normal);
    Eigen::Vector3d corner = cut.origin - cut.uAxis * reach - cut.vAxis * reach;
    gp_Ax2 box_frame(gp_Pnt(corner.x(), corner.y(), corner.z()),
                     gp_Dir(cut.normal.x(), cut.normal.y(), cut.normal.z()),
                     gp_Dir(cut.uAxis.x(), cut.uAxis.y(), cut.uAxis.z()));
    TopoDS_Shape half_space =
        BRepPrimAPI_MakeBox(box_frame, 2 * reach, 2 * reach, 2 * reach).Shape();
    if (half_space.IsNull())
        throw std::runtime_error("split: failed to build the half-space tool");

    std::vector<std::pair<std::string, TopoDS_Shape>> new_pieces;  // (src_id, shape)
    int split_count = 0;
    for (const std::string& sid : targets) {
        const TopoDS_Shape& body = std::get<SolidResult>(*results.at(sid)).shape;
        TopoDS_Shape above = ::geom::common(body, half_space);
        TopoDS_Shape below = ::geom::cut(body, half_space);
        auto vol = [](const TopoDS_Shape& s) -> double {
            if (s.IsNull()) return 0.0;
            GProp_GProps g;
            BRepGProp::VolumeProperties(s, g);
            return g.Mass();
        };
        bool has_above = !above.IsNull() && vol(above) > 1e-9;
        bool has_below = !below.IsNull() && vol(below) > 1e-9;
        if (!(has_above && has_below)) {
            // Plane misses / is tangent to this body: it survives unchanged.
            continue;
        }
        ++split_count;
        consumed.insert(sid);
        if (keep == "above") {
            new_pieces.emplace_back(sid, above);
        } else if (keep == "below") {
            new_pieces.emplace_back(sid, below);
        } else {  // both
            new_pieces.emplace_back(sid, above);
            new_pieces.emplace_back(sid, below);
        }
    }
    if (split_count == 0)
        throw std::runtime_error("split: the tool plane does not intersect any body");

    // Register each kept piece as a new solid result (id = "<fid>#k").
    int k = 0;
    for (auto& [src_id, shp] : new_pieces) {
        std::string pid = (k == 0 && new_pieces.size() == 1) ? id
                                                             : id + "#" + std::to_string(k);
        results[pid] = SolidResult{shp};
        solid_order.push_back(pid);
        source_of[pid] = src_id;  // owner-map: piece derives from the split body
        ++k;
    }
    st.ok = true;
    }  // end planar half-space path (!nonplanar_done)
}

void DocumentCompiler::build_extrude(const json& feat, const std::string& id, FeatureStatus& st,
                                     const json& features, std::size_t _fi) {
    // Profile faces honor region selectors (index/centroid) via the shared
    // resolver; a bare sketch id still means whole-sketch (all material faces).
    // Flat faces of the model extrude like a sketch drawn on that face.
    auto pit = feat.find("profile");
    if (pit == feat.end())
        throw std::runtime_error("missing string ref 'profile'");
    std::optional<PlanarProfile> model_faces;
    std::string prof;  // the profile sketch; empty for model faces
    Eigen::Vector3d profile_normal;
    if (picks_model_face(*pit)) {
        model_faces = resolve_planar_profile(*pit);
        profile_normal = model_faces->normal;
    } else {
        prof = profile_sketch_id(*pit);
        if (prof.empty())
            throw std::runtime_error("missing string ref 'profile'");
        profile_normal = require_sketch(results, prof, prof.c_str()).plane.normal;
    }
    const std::string mode = solid_mode(feat, "new");
    const bool is_cut = (mode == "cut");
    // Canonical end condition: "blind" (depth), "through_all" (penetrate
    // the body both ways), "mid_plane" (centered). Simplified shape uses
    // depth + optional mid_plane bool.
    const std::string end = feat.value("end", std::string("blind"));
    bool mid_plane = feat.value("mid_plane", false) || end == "mid_plane";
    std::optional<Eigen::Vector3d> explicit_dir = opt_vec3(feat, "dir");
    const bool dir_was_explicit = explicit_dir.has_value();
    // A model face's normal points out of its body, so a cut from a face starts inward.
    Eigen::Vector3d dir = explicit_dir.value_or(
        model_faces && is_cut ? Eigen::Vector3d(-profile_normal) : profile_normal);
    // Reverse direction checkbox: negate the resolved dir after plane normal /
    // explicit dir so drag and PM share one truth. Must run before start-shift
    // and depth so offsets follow the flipped side.
    const bool flip = feat.value("flip", false);
    if (flip) dir = -dir;

    // For a cut / through_all we size against the current body, or the body whose
    // face was picked.
    const std::string tgt_id = !is_cut ? std::string()
        : model_faces && !feat.contains("body") ? model_faces->body : named_body(feat);

    // --- thin feature: replace each filled profile face with its thin-wall
    // ring (port of extrude.py::_thin_profile_face). thin_side: one (inside,
    // default) | two/mid (1/2 each side) | outside.
    std::vector<TopoDS_Face> faces;
    if (model_faces) {
        faces = model_faces->faces;
    } else {
        faces = resolve_profile_faces(results, feat);
        warn_crossing_profile(st, faces, prof);
    }
    const bool thin = feat.value("thin", false);
    if (thin) {
        const double thin_thk = feat.contains("thin_thickness")
            ? num_or_expr(feat.at("thin_thickness"), env) : 1.0;
        if (!(thin_thk > 0.0))
            throw std::runtime_error("extrude: thin thickness must be > 0");
        std::string side = feat.value("thin_side", std::string("one"));
        double outer_off, inner_off;
        if (side == "two" || side == "both" || side == "mid") {
            outer_off = thin_thk / 2.0; inner_off = -thin_thk / 2.0;
        } else if (side == "outside" || side == "outer") {
            outer_off = thin_thk; inner_off = 0.0;
        } else {  // one / inside (default)
            outer_off = 0.0; inner_off = -thin_thk;
        }
        std::vector<TopoDS_Face> rings;
        for (const TopoDS_Face& f : faces) {
            TopoDS_Face ring = ::geom::thin_ring_face(f, outer_off, inner_off);
            if (ring.IsNull())
                throw std::runtime_error("extrude: thin wall offset failed "
                                         "(thickness too large for the profile)");
            rings.push_back(ring);
        }
        faces = std::move(rings);
    }

    // --- draft taper (degrees). SW "draft inward" (default) = positive taper
    // (narrows toward the direction); draft_outward flips the sign. Applies to
    // blind / mid_plane only — greyed out for through_all / up_to_* ends.
    double taper_deg = feat.contains("draft")
        ? num_or_expr(feat.at("draft"), env) : 0.0;
    if (feat.value("draft_outward", false)) taper_deg = -taper_deg;
    const bool draftable = (end == "blind" || end == "mid_plane");
    if (!draftable) taper_deg = 0.0;

    // --- direction-1 linear amount + the dir-2 slab. The geometry-driven ends
    // (through_all / up_to_vertex) reduce to a blind amount here; up_to_vertex
    // reads the stamped vertex centroid from the `up_to` selector and projects
    // it onto the direction (extrude.py::_up_to_vertex_amount).
    auto bbox_diag_of_face = [](const TopoDS_Face& f) -> double {
        Bnd_Box bb; BRepBndLib::Add(f, bb);
        if (bb.IsVoid()) return 100.0;
        double xmn, ymn, zmn, xmx, ymx, zmx;
        bb.Get(xmn, ymn, zmn, xmx, ymx, zmx);
        Eigen::Vector3d d(xmx - xmn, ymx - ymn, zmx - zmn);
        return std::max(d.norm(), 1e-3);
    };
    auto face_center = [](const TopoDS_Face& f) -> Eigen::Vector3d {
        GProp_GProps g; BRepGProp::SurfaceProperties(f, g);
        gp_Pnt c = g.CentreOfMass();
        return Eigen::Vector3d(c.X(), c.Y(), c.Z());
    };
    // --- start condition (SW "From"): shift the profile along `dir` so the
    // extrude can begin at an offset, at a reference plane, or plane+offset
    // (default sketch_plane = no shift). A reference is a datum plane OR a
    // planar model face — resolved by plane_of (datum.py::_plane_of), which
    // is what lets the user pick a reference PLANE, not just a model face.
    {
        const std::string start =
            feat.value("start", std::string("sketch_plane"));
        const double soff = feat.contains("start_offset")
            ? num_or_expr(feat.at("start_offset"), env) : 0.0;
        double start_shift = 0.0;
        if (start == "offset") {
            start_shift = soff;
        } else if (start == "from_reference" ||
                   start == "offset_from_reference") {
            if (!feat.contains("start_ref"))
                throw std::runtime_error("extrude: " + start +
                    " needs a `start_ref` plane/surface reference");
            chudware::geom::SketchPlane sp =
                plane_of(feat.at("start_ref"), "start_ref");
            start_shift = dir.dot(sp.origin - face_center(faces[0]));
            if (start == "offset_from_reference") start_shift += soff;
        }
        if (std::abs(start_shift) > 1e-12) {
            Eigen::Vector3d sv = dir * start_shift;
            for (TopoDS_Face& f : faces)
                f = TopoDS::Face(::geom::translate_copy(f, sv));
        }
    }

    // Up-to-plane end state: when set, the prism is built with an overshoot
    // depth and then trimmed to `trim_plane` (+ optional offset) after the
    // build, so the end cap conforms to the reference plane/planar surface.
    bool trim_to_plane = false;
    chudware::geom::SketchPlane trim_plane;
    double end_offset_val = 0.0;

    double depth;
    if (end == "through_all") {
        if (!tgt_id.empty()) {
            const TopoDS_Shape& tb = require_solid(results, tgt_id, "target");
            const double diag = chudware::doc::bbox_diag(tb);
            if (!(diag > 0.0))
                throw std::runtime_error("extrude through_all: body has no extent");
            depth = diag * 2.2;   // span the whole body...
            // ...both directions from the sketch plane, or only along `dir` with
            // one_sided (SolidWorks' Through All; "Through All - Both" is both).
            mid_plane = !feat.value("one_sided", false);
        } else {
            // No prior body: bbox fallback (extrude.py through_all branch) —
            // blind extrude of 1.05 * (2 * profile bbox diag), one direction.
            depth = 1.05 * (bbox_diag_of_face(faces[0]) * 2.0);
            mid_plane = false;
        }
    } else if (end == "up_to_vertex") {
        auto up_it = feat.find("up_to");
        if (up_it == feat.end() || !up_it->is_object())
            throw std::runtime_error("extrude: up_to_vertex needs an `up_to` vertex selector");
        auto cit = up_it->find("centroid");
        if (cit == up_it->end() || !cit->is_array() || cit->size() != 3)
            throw std::runtime_error("extrude: up_to_vertex selector has no centroid");
        Eigen::Vector3d vp((*cit)[0].get<double>(), (*cit)[1].get<double>(),
                           (*cit)[2].get<double>());
        Eigen::Vector3d pc = face_center(faces[0]);
        depth = dir.dot(vp - pc);
        if (!(depth > 1e-9))
            throw std::runtime_error("extrude: up_to_vertex is behind the profile");
        mid_plane = false;
    } else if (end == "up_to_surface" || end == "offset_from_surface" ||
               end == "up_to_reference" || end == "offset_from_reference") {
        // Up to a reference PLANE or planar surface (+ optional offset). The
        // surface/plane forms read the `up_to` well; the *_reference forms
        // read `end_ref`. Both resolve a datum plane or a planar face.
        const char* slot =
            (end == "up_to_reference" || end == "offset_from_reference")
                ? "end_ref" : "up_to";
        if (!feat.contains(slot))
            throw std::runtime_error(std::string("extrude: ") + end +
                " needs an `" + slot + "` plane/surface reference");
        trim_plane = plane_of(feat.at(slot), slot);
        trim_to_plane = true;
        if (end == "offset_from_surface")
            end_offset_val = feat.contains("offset")
                ? num_or_expr(feat.at("offset"), env) : 0.0;
        else if (end == "offset_from_reference")
            end_offset_val = feat.contains("end_offset")
                ? num_or_expr(feat.at("end_offset"), env) : 0.0;
        // Orient `dir` toward the plane, then overshoot far enough to fully
        // cross it; the post-build half-space trim conforms the end cap to
        // the plane (handles parallel AND angled references).
        Eigen::Vector3d pc = face_center(faces[0]);
        double along = dir.dot(trim_plane.origin - pc);
        if (along < 0) { dir = -dir; along = -along; }
        depth = along + bbox_diag_of_face(faces[0]) * 2.0 +
                std::abs(end_offset_val) + 10.0;
        mid_plane = false;
    } else {
        depth = num_or_expr(feat.at("depth"), env);
        if (!(depth > 0.0))
            throw std::runtime_error(
                "extrude depth must be > 0. Depth is a length, not a direction. "
                "To extrude in the opposite direction, set flip to true.");
    }

    // --- second direction (end2 != "none"): a blind slab of depth2 along the
    // NEGATED direction, unioned into the tool (extrude.py Dir2, blind subset).
    const std::string end2 = feat.value("end2", std::string("none"));
    double depth2 = 0.0;
    if (end2 != "none") {
        if (end2 == "blind") {
            depth2 = feat.contains("depth2")
                ? num_or_expr(feat.at("depth2"), env) : 10.0;
        } else if (end2 == "through_all") {
            depth2 = !tgt_id.empty()
                ? chudware::doc::bbox_diag(require_solid(results, tgt_id, "target")) * 2.2
                : 1.05 * (bbox_diag_of_face(faces[0]) * 2.0);
        } else {
            throw std::runtime_error(
                "extrude: end2 '" + end2 + "' not supported. end2 must be "
                "\"none\", \"blind\", or \"through_all\"");
        }
        if (!(depth2 > 0.0))
            throw std::runtime_error("extrude: effective depth2 must be > 0");
    }

    // Extrude each region face; fuse multiple regions into one solid. Draft
    // routes through the tapered loft; otherwise the straight prism. Dir2 adds
    // a second straight slab along -dir.
    std::vector<TopoDS_Shape> prisms;
    prisms.reserve(faces.size());
    for (const TopoDS_Face& f : faces) {
        TopoDS_Shape prism = (std::abs(taper_deg) > 1e-9)
            ? ::geom::extrude_face_tapered(f, dir, depth, taper_deg, mid_plane)
            : ::geom::extrude_face(f, dir, depth, mid_plane);
        if (prism.IsNull())
            throw std::runtime_error("extrude produced an empty solid");
        if (end2 != "none") {
            TopoDS_Shape slab2 = ::geom::extrude_face(f, -dir, depth2, false);
            if (slab2.IsNull())
                throw std::runtime_error("extrude: dir2 slab build failed");
            // build123d's piece + piece2 runs .clean() (UnifySameDomain), so the
            // sketch-plane seam between the two direction slabs collapses to one face.
            prism = ::geom::fuse_unify(prism, slab2);
            if (prism.IsNull())
                throw std::runtime_error("extrude: dir2 fuse failed");
        }
        prisms.push_back(prism);
    }
    if (prisms.empty())
        throw std::runtime_error("extrude produced no solid");
    TopoDS_Shape solid = ::geom::fuse_all(prisms);
    if (solid.IsNull())
        throw std::runtime_error("extrude region fuse failed");

    // --- up-to-plane trim: cut away the overshoot beyond the reference
    // plane (+ offset) so the end cap lands exactly on the plane. The
    // half-space box's near face IS the cut plane; it fills the beyond-plane
    // (overshoot) side, so subtracting it keeps profile -> plane.
    if (trim_to_plane) {
        Eigen::Vector3d pc = face_center(faces[0]);
        Eigen::Vector3d n = trim_plane.normal.normalized();
        Eigen::Vector3d q = trim_plane.origin;
        // removalN points from the plane toward the overshoot (away from the
        // profile); a positive offset extends material that far past the plane.
        Eigen::Vector3d removalN = ((pc - q).dot(n) >= 0) ? -n : n;
        Eigen::Vector3d cutPoint = q + removalN * end_offset_val;
        double reach = chudware::doc::bbox_diag(solid) * 2.0 + 50.0;
        chudware::geom::SketchPlane cut =
            chudware::geom::SketchPlane::from(cutPoint, removalN);
        Eigen::Vector3d corner =
            cut.origin - cut.uAxis * reach - cut.vAxis * reach;
        gp_Ax2 box_frame(gp_Pnt(corner.x(), corner.y(), corner.z()),
                         gp_Dir(cut.normal.x(), cut.normal.y(), cut.normal.z()),
                         gp_Dir(cut.uAxis.x(), cut.uAxis.y(), cut.uAxis.z()));
        TopoDS_Shape hs =
            BRepPrimAPI_MakeBox(box_frame, 2 * reach, 2 * reach, 2 * reach).Shape();
        if (hs.IsNull())
            throw std::runtime_error("extrude up-to: failed to build the trim half-space");
        TopoDS_Shape trimmed = ::geom::cut(solid, hs);
        if (trimmed.IsNull())
            throw std::runtime_error("extrude up-to: trim to the reference plane failed");
        GProp_GProps gtrim; BRepGProp::VolumeProperties(trimmed, gtrim);
        if (!(gtrim.Mass() > 1e-9))
            throw std::runtime_error(
                "extrude up-to: the reference plane/surface does not intersect the extrusion");
        TopoDS_Shape unified = ::geom::unify_same_domain(trimmed);
        solid = unified.IsNull() ? trimmed : unified;
    }

    if (is_cut) {
        if (tgt_id.empty())
            throw std::runtime_error("extrude cut requires an existing body");
        const TopoDS_Shape& tgt = require_solid(results, tgt_id, "target");
        // BLIND-CUT DIRECTION FALLBACK (Bug J5): a blind cut whose sketch sits
        // ON a body face extrudes along the face's OUTWARD normal by default,
        // so the prism leaves the body and removes nothing. When the direction
        // was NOT given explicitly and this is a plain one-sided blind cut (no
        // taper / dir2 / up-to trim / thin / mid_plane), re-build the prism the
        // OTHER way (into the material) and re-cut. through_all already spans
        // both ways (mid_plane), so it is unaffected. Only flips when the first
        // try removed nothing AND the flip removes something — never weakens a
        // legitimately-directed cut.
        // Also skip when the user set Reverse direction (`flip`): that is an
        // explicit side choice and must not be silently undone by this heuristic.
        const bool may_flip = !dir_was_explicit && !flip && !mid_plane && !trim_to_plane &&
            end2 == "none" && std::abs(taper_deg) <= 1e-9 && !thin;
        // Most such prisms start on the face and never reach the body: no need to cut to see that.
        const bool missed = may_flip && ::geom::surely_apart(tgt, solid);
        TopoDS_Shape out = missed ? tgt
            : ::geom::cut_unify(tgt, solid, nullptr, outward_solids(tgt, solid), &valid_bodies);
        if (out.IsNull())
            throw std::runtime_error("extrude cut produced an empty shape");
        const double base_mass = volumes.mass(tgt);
        double cut_mass = missed ? base_mass : volumes.mass(out);
        if (may_flip && std::abs(cut_mass - base_mass) < 1e-9) {
            std::vector<TopoDS_Shape> flipped_prisms;
            flipped_prisms.reserve(faces.size());
            for (const TopoDS_Face& f : faces)
                flipped_prisms.push_back(::geom::extrude_face(f, -dir, depth, false));
            const TopoDS_Shape flipped = ::geom::fuse_all(flipped_prisms);
            if (!flipped.IsNull()) {
                TopoDS_Shape out2 = ::geom::cut_unify(tgt, flipped, nullptr,
                                                      outward_solids(tgt, flipped), &valid_bodies);
                if (!out2.IsNull()) {
                    const double flipped_mass = volumes.mass(out2);
                    if (std::abs(flipped_mass - base_mass) >= 1e-9) {
                        out = out2;
                        cut_mass = flipped_mass;
                        solid = flipped;  // the patternable tool follows the flip
                    }
                }
            }
        }
        if (std::abs(cut_mass - base_mass) < 1e-9)
            throw std::runtime_error("extrude cut removed no material");
        require_cut_removed_material("extrude cut", base_mass, cut_mass);
        warn_cut_line_contact(st, "extrude cut", tgt, out);
        consumed.insert(tgt_id);
        source_of[id] = tgt_id;  // owner-map: cut derives from the target body
        results[id] = SolidResult{out};
        // Patternable tool: the cut PRISM at its instance-0 pose, op "cut" —
        // so a later pattern/mirror re-subtracts it per instance (N holes).
        tool_body_of[id] = solid;
        feature_op_of[id] = "cut";
        record_tool(id, "cut", solid);
    } else {
        const BodyTargets targets = solid_targets(solid, mode, feat);
        const std::string mtgt = targets.ids.empty() ? std::string() : targets.ids.front();
        if (!mtgt.empty()) {
            const TopoDS_Shape& tgt = targets.shape;
            TopoDS_Shape out =
                ::geom::fuse_unify(tgt, solid, nullptr, outward_solids(tgt, solid), &valid_bodies);
            if (out.IsNull())
                throw std::runtime_error("extrude boss fuse produced an empty shape");
            // Zero-volume boss guard. The OBSERVATION is only "the fused solid
            // added nothing, so it lies entirely within the existing body"; the
            // CAUSE has several candidates, and this message used to assert one
            // of them (the centred-primitive mid-plane story) as fact. Live run
            // run-42508173312214 ("lexus_f_keychain"): the sketch was correctly
            // on the top FACE, the real cause was a profile region an earlier
            // extrude had already consumed, and the fabricated plane.top
            // diagnosis burned three consecutive calls editing a plane that was
            // never wrong before the run died on the worker timeout. So: name
            // the earlier consumer when there is one (decisive, cheap, and
            // otherwise invisible to the model), else report what was observed
            // and LIST the causes — keeping the mid-plane hint, which is still
            // the right diagnosis for the centred-primitive case it was written
            // for (see the plane.top guidance in session_sketch.cpp).
            const double gbb = volumes.mass(tgt);
            const double gab = volumes.mass(out);
            if (gab <= gbb + 1e-9) {
                // FIRST earlier feature that consumed this same sketch as its
                // profile — the one that placed the material already there.
                std::string prior;
                for (std::size_t k = 0; !prof.empty() && k < _fi && prior.empty(); ++k) {
                    const json pf = normalize_feature(features[k]);
                    if (features[k].value("suppressed", false) ||
                        pf.value("suppressed", false)) continue;
                    const std::string pt = pf.value("type", std::string());
                    if (pt != "extrude" && pt != "revolve" && pt != "sweep")
                        continue;
                    auto ppit = pf.find("profile");
                    if (ppit == pf.end()) continue;
                    if (profile_sketch_id(*ppit) != prof) continue;
                    prior = pf.value("id", std::string("?"));
                    const std::string pn = pf.value("name", std::string());
                    if (!pn.empty()) prior += " (\"" + pn + "\")";
                }
                std::string msg =
                    "extrude boss added no material — the new solid lies entirely "
                    "within the existing body, so fusing it changed nothing. ";
                if (!prior.empty())
                    msg += "Profile sketch \"" + prof + "\" was ALREADY extruded "
                           "by " + prior + ", which consumed that material "
                           "region; re-extruding the same region cannot add "
                           "anything. Use a profile that does not overlap it, or "
                           "edit " + prior + " instead of adding a feature.";
                else
                    msg += "Plausible causes: (a) an earlier feature already "
                           "extruded this profile region; (b) the boss grows INTO "
                           "the body rather than away from it — flip params.flip "
                           "or set refs/params dir; (c) the sketch sits on a "
                           "MID-plane instead of the surface: primitives are "
                           "centred on the origin, so plane.top is a centred "
                           "block's mid-plane — sketch on the actual face, e.g. "
                           "refs.plane {\"of\":\"face\",\"side\":\"top\"}, not "
                           "plane.top. Check which one applies before editing.";
                throw std::runtime_error(msg);
            }
            consumed.insert(targets.ids.begin(), targets.ids.end());
            source_of[id] = mtgt;  // owner-map: merged boss derives from the body
            results[id] = SolidResult{out};
        } else {
            // A standalone NEW body must be a real, positive-volume solid. A
            // self-intersecting / zero-area profile (a "bowtie" / figure-8 loop)
            // extrudes to a degenerate ZERO-volume solid that OCCT still hands
            // back as a non-null shape with faces — so it slips past the
            // null/empty backstop and commits a body that reads vol=0 / mass=0
            // yet shows up in the viewport. Reject it loudly (parity with the
            // loft/revolve/sweep zero-volume guards). (cut and boss-merge are
            // already covered by their "removed/added no material" checks.)
            if (!(std::abs(volumes.mass(solid)) > 1e-7))
                throw std::runtime_error(
                    "extrude produced a zero-volume solid — the profile is "
                    "self-intersecting or encloses no area (a 'bowtie' / "
                    "figure-8 loop). Fix the sketch so the profile is a simple, "
                    "non-crossing closed region.");
            results[id] = SolidResult{solid};
        }
        // Patternable tool: the boss PRISM (instance-0 pose), op "add" — a
        // later pattern/mirror replicates just this prism, NOT the whole
        // running body (matches the oracle's tool_body for a merged boss).
        tool_body_of[id] = solid;
        feature_op_of[id] = "add";
        record_tool(id, "add", solid);
    }
    solid_order.push_back(id);
    st.ok = true;
}

void DocumentCompiler::build_revolve(const json& feat, const std::string& id, FeatureStatus& st) {
    auto rpit = feat.find("profile");
    if (rpit == feat.end())
        throw std::runtime_error("missing string ref 'profile'");
    const std::string prof = profile_sketch_id(*rpit);
    if (prof.empty())
        throw std::runtime_error("missing string ref 'profile'");
    const SketchResult& src = require_sketch(results, prof, prof.c_str());
    const auto [axis_pt, axis_dir] = turning_axis(feat, "revolve");
    // Canonical revolve angle is in DEGREES (SolidWorks/Python); the kernel
    // revolve_face takes radians.
    const double angle_deg =
        feat.contains("angle") ? num_or_expr(feat.at("angle"), env) : 360.0;
    const double angle = radians(angle_deg);
    if (!(std::abs(angle) > 0.0))
        throw std::runtime_error("revolve angle must be non-zero");

    // Profile faces: region-resolved sketch faces, or — if the model left the
    // profile OPEN (a common weak-model mistake) — a region synthesised by
    // closing the outer curve back to the axis. The fallback only runs when
    // there is no closed region, so a properly closed profile is untouched.
    // resolve_profile_faces throws on empty; catch open-profile case by probing
    // src.faces first for the auto-close path.
    std::vector<TopoDS_Face> rev_faces;
    if (src.faces.empty()) {
        rev_faces = {};  // will auto-close below
    } else {
        rev_faces = resolve_profile_faces(results, feat);
    }
    // Track whether we had to synthesise the region by closing an OPEN profile
    // to the axis, so we can surface it as a warning (Bug B4): the auto-close is
    // useful, but a model that left the profile open should be told its disc was
    // closed for it (it may have intended a thin wall / a different shape).
    const bool auto_closed = rev_faces.empty();
    if (rev_faces.empty())
        rev_faces = close_profile_to_axis(src.entities, src.plane, axis_pt, axis_dir);
    if (rev_faces.empty())
        throw std::runtime_error(
            "revolve: profile has no closed region (close the profile back to the "
            "axis with a line)");
    if (auto_closed)
        st.warning = "revolve: profile was open; auto-closed to the axis";

    // Build the revolve tool. Single region: one MakeRevol (no boolean). Multi-
    // region: revolve each face then fuse_many in ONE BOPDS pass (not pairwise
    // O(N²) fuse fold — same pattern as hole/bolt_circle tool unions).
    // Normalize axis once for thin offset + revolve_face (revolve_face also
    // normalizes, but we need the unit for the thin radial shift).
    const Eigen::Vector3d axis_dir_u = axis_dir.normalized();
    std::vector<TopoDS_Shape> revs;
    revs.reserve(rev_faces.size());
    for (const TopoDS_Face& f : rev_faces) {
        TopoDS_Shape rev = ::geom::revolve_face(f, axis_pt, axis_dir_u, angle);
        if (rev.IsNull())
            throw std::runtime_error("revolve produced an empty solid");
        revs.push_back(std::move(rev));
    }
    TopoDS_Shape tool;
    if (revs.size() == 1) {
        tool = std::move(revs.front());
    } else {
        tool = ::geom::fuse_many(
            revs.front(),
            std::vector<TopoDS_Shape>(revs.begin() + 1, revs.end()));
        if (tool.IsNull())
            throw std::runtime_error("revolve region fuse failed");
    }
    if (tool.IsNull())
        throw std::runtime_error("revolve produced no solid");
    // Guard the silent-degenerate case: a profile that straddles / lies on the
    // axis, or a ~0deg angle, yields a null/sliver solid that OCCT still hands
    // back as a valid (but ~0-volume) shape. Fail loudly instead of reporting a
    // successful body with no material (Bug N-9 class).
    {
        GProp_GProps rv;
        BRepGProp::VolumeProperties(tool, rv);
        if (!(rv.Mass() > 1e-9))
            throw std::runtime_error(
                "revolve produced a zero-volume solid — the profile must sit to "
                "ONE side of the axis (not cross or touch it) and the angle must "
                "be > 0 (got " + std::to_string(angle * 180.0 / M_PI) + " deg)");
    }

    // --- thin feature (revolve.py): subtract a revolve of each profile face
    // offset toward the axis by thin_thickness, leaving a thin wall. side
    // inside (default) | outside | both (1/2 each side, halved here).
    if (feat.value("thin", false)) {
        const double thin_thk = feat.contains("thin_thickness")
            ? num_or_expr(feat.at("thin_thickness"), env) : 0.0;
        if (!(thin_thk > 0.0))
            throw std::runtime_error("revolve: thin requires a positive thin_thickness");
        const std::string side = feat.value("thin_side", std::string("inside"));
        const double per_t = (side == "both") ? thin_thk / 2.0 : thin_thk;
        std::vector<TopoDS_Shape> inrevs;
        inrevs.reserve(rev_faces.size());
        for (const TopoDS_Face& f : rev_faces) {
            // Radial direction = (face centroid - axis) projected perpendicular
            // to the axis; shift the face TOWARD the axis by per_t (matches
            // _offset_face_toward_axis, which uses -thickness for every side).
            GProp_GProps g; BRepGProp::SurfaceProperties(f, g);
            gp_Pnt cm = g.CentreOfMass();
            Eigen::Vector3d c(cm.X(), cm.Y(), cm.Z());
            Eigen::Vector3d diff = c - axis_pt;
            Eigen::Vector3d radial = diff - axis_dir_u * diff.dot(axis_dir_u);
            if (!(radial.norm() > 1e-9)) continue;
            radial.normalize();
            Eigen::Vector3d shift = radial * (-per_t);
            gp_Trsf tr; tr.SetTranslation(gp_Vec(shift.x(), shift.y(), shift.z()));
            TopoDS_Face inf = TopoDS::Face(
                BRepBuilderAPI_Transform(f, tr, true).Shape());
            TopoDS_Shape inrev = ::geom::revolve_face(inf, axis_pt, axis_dir_u, angle);
            if (inrev.IsNull()) continue;
            inrevs.push_back(std::move(inrev));
        }
        TopoDS_Shape inner;
        if (inrevs.size() == 1) {
            inner = std::move(inrevs.front());
        } else if (inrevs.size() > 1) {
            inner = ::geom::fuse_many(
                inrevs.front(),
                std::vector<TopoDS_Shape>(inrevs.begin() + 1, inrevs.end()));
        }
        if (!inner.IsNull()) {
            TopoDS_Shape hollow = ::geom::cut(tool, inner);
            if (!hollow.IsNull()) {
                const double gh = volumes.mass(hollow);
                const double gt = volumes.mass(tool);
                // Accept only if material was actually removed (a wall remains).
                if (gh > 1e-9 && gh < gt - 1e-9)
                    tool = hollow;
            }
        }
    }

    const std::string rmode = solid_mode(feat, "boss");
    const BodyTargets targets = solid_targets(tool, rmode, feat);
    const std::string rtgt = targets.ids.empty() ? std::string() : targets.ids.front();

    if (rtgt.empty()) {
        if (rmode == "cut")
            throw std::runtime_error(
                "revolve: cut mode requires an existing body to subtract from");
        results[id] = SolidResult{tool};
    } else {
        const TopoDS_Shape& target = targets.shape;
        TopoDS_Shape out = (rmode == "cut")
            ? ::geom::cut_unify(target, tool, nullptr, false, &valid_bodies)
            : ::geom::fuse_unify(target, tool, nullptr, false, &valid_bodies);
        if (out.IsNull())
            throw std::runtime_error(
                std::string("revolve boolean ") + rmode + " produced an empty shape");
        if (rmode == "cut") {
            const double gb = volumes.mass(target);
            const double ga = volumes.mass(out);
            if (std::abs(ga - gb) < 1e-9)
                throw std::runtime_error("revolve cut removed no material");
            require_cut_removed_material("revolve cut", gb, ga);
            warn_cut_line_contact(st, "revolve cut", target, out);
        }
        consumed.insert(targets.ids.begin(), targets.ids.end());
        source_of[id] = rtgt;  // owner-map: result derives from the target body
        results[id] = SolidResult{out};
    }
    // Patternable tool: the revolved solid (instance-0 pose); op follows mode.
    tool_body_of[id] = tool;
    feature_op_of[id] = (rmode == "cut") ? "cut" : "add";
    record_tool(id, (rmode == "cut") ? "cut" : "add", tool);
    solid_order.push_back(id);
    st.ok = true;
}

void DocumentCompiler::build_sweep(const json& feat, const std::string& id, FeatureStatus& st) {
    // Sweep profile region face(s) along a path sketch's raw wire
    // (BRepOffsetAPI_MakePipe). Port of engine/doc/features/sweep.py's
    // MakePipe fast path (guides/twist/orientation/thin deferred).
    auto spit = feat.find("profile");
    if (spit == feat.end())
        throw std::runtime_error("missing string ref 'profile'");
    std::vector<TopoDS_Face> sw_faces = resolve_profile_faces(results, feat);
    if (sw_faces.empty())
        throw std::runtime_error("sweep: profile sketch has no closed face");

    auto pit = feat.find("path");
    if (pit == feat.end())
        throw std::runtime_error("sweep: a 'path' ref is required");
    GProp_GProps pg;
    BRepGProp::SurfaceProperties(sw_faces.front(), pg);
    TopoDS_Wire spine = sweep_wire(*pit, "path", pg.CentreOfMass());
    if (spine.IsNull())
        throw std::runtime_error(
            "sweep: path sketch produced no wire — the path edges do not "
            "form a single connected chain. Check that consecutive entities "
            "share endpoints (line end == next arc start, etc.); a mixed "
            "line+arc path now stitches across small float gaps, so a failure "
            "here means a real break or a stray/closed entity in the path.");

    // Profile orientation law along the path (see geom::sweep_profile).
    int orient = 0;  // follow_path (CorrectedFrenet) — SolidWorks default
    if (feat.contains("orientation") && feat.at("orientation").is_string()) {
        const std::string o = feat.at("orientation").get<std::string>();
        if (o == "frenet") orient = 1;
        else if (o == "keep_normal") orient = 2;
    }

    // A guide resolves the same way as the path. It is an auxiliary
    // spine that steers the profile's orientation + scaling as it sweeps
    // (SolidWorks "Guide Curves"). MakePipeShell drives ONE auxiliary
    // spine, so a single guide is supported; more than one is rejected
    // loudly rather than silently dropped.
    std::vector<TopoDS_Wire> guides;
    if (auto git = feat.find("guides");
        git != feat.end() && git->is_array() && !git->empty()) {
        if (git->size() > 1)
            throw std::runtime_error(
                "sweep: only a single guide curve is supported — remove the "
                "extra guide(s) (multi-guide sweeps are not implemented yet)");
        const nlohmann::json& gsel = git->front();
        TopoDS_Wire gw = sweep_wire(gsel, "guide", pg.CentreOfMass());
        if (gw.IsNull())
            throw std::runtime_error(
                "sweep: guide-curve sketch produced no wire — its edges must "
                "form a single connected chain (check consecutive entities "
                "share endpoints)");
        const bool same_path = edge_ref(gsel) && edge_ref(*pit)
            ? BRepTools_WireExplorer(gw).Current().IsSame(
                  BRepTools_WireExplorer(spine).Current())
            : selector_owner_id(gsel) == selector_owner_id(*pit);
        if (same_path)
            throw std::runtime_error(
                "sweep: the guide curve must be different from the path");
        guides.push_back(gw);
    }

    spine = start_closed_path_at(spine, pg.CentreOfMass(), 1e-4);
    std::vector<TopoDS_Shape> pipes;
    pipes.reserve(sw_faces.size());
    for (const TopoDS_Face& f : sw_faces) {
        TopoDS_Shape pipe = ::geom::sweep_profile(f, spine, orient, guides);
        if (pipe.IsNull())
            throw std::runtime_error("sweep produced an empty solid "
                "(check the profile sits on/near the path start, roughly "
                "perpendicular to it)");
        pipes.push_back(pipe);
    }
    if (pipes.empty())
        throw std::runtime_error("sweep produced no solid");
    TopoDS_Shape solid = ::geom::fuse_all(pipes);
    if (solid.IsNull())
        throw std::runtime_error("sweep region fuse failed");
    // Guard the silent-degenerate case: when the profile plane is not aligned
    // with the START of the path (the profile sits off the path's first point),
    // MakePipe sweeps a collapsed/near-zero section and OCCT still returns a
    // valid-but-empty solid. Fail loudly rather than report a successful body
    // with ~0 volume (Bug N-9).
    double sweep_volume = 0.0;
    {
        GProp_GProps sv;
        BRepGProp::VolumeProperties(solid, sv);
        sweep_volume = sv.Mass();
        if (!(sweep_volume > 1e-9)) {
            // ACCURATE DIAGNOSTIC (Bug H6): the dominant cause of a zero-volume
            // sweep is the profile not sitting on the path START — e.g. a profile
            // on plane.front but a path on plane.right whose start coordinate does
            // not coincide with the profile centroid. Measure the actual gap and,
            // when it is significant, name the exact distance so the user fixes the
            // right coordinate instead of guessing.
            GProp_GProps pc; BRepGProp::SurfaceProperties(sw_faces.front(), pc);
            gp_Pnt pcm = pc.CentreOfMass();
            BRepAdaptor_Curve spc(TopoDS::Edge(
                TopExp_Explorer(spine, TopAbs_EDGE).Current()));
            gp_Pnt p0 = spc.Value(spc.FirstParameter());
            const double gap = pcm.Distance(p0);
            if (gap > 1e-6) {
                char buf[256];
                std::snprintf(buf, sizeof(buf),
                    "sweep produced a zero-volume solid — the profile centre is %.4g mm "
                    "from the path START (%.4g, %.4g, %.4g). Move the path's first point "
                    "to the profile centre, or the profile onto the path start (a "
                    "cross-plane sweep needs the profile plane's origin to coincide "
                    "with the path's first point).",
                    gap, p0.X(), p0.Y(), p0.Z());
                throw std::runtime_error(buf);
            }
            throw std::runtime_error(
                "sweep produced a zero-volume solid — the profile must sit ON the "
                "START of the path and be roughly perpendicular to it (anchor the "
                "path's first point at the profile, e.g. start the path at the "
                "profile's plane origin)");
        }
    }

    // SELF-INTERSECTION guard (Bug B3): when the profile is larger than the
    // path's bend radius, MakePipe folds the tube through itself and OCCT hands
    // back a CORRUPT B-rep that still reports ok=true with no geometry-check
    // issues. Detect it two ways and combine them so a legitimate curved sweep
    // (whose swept BSpline skin can trip BRepCheck on a harmless tolerance nit)
    // is NOT wrongly rejected:
    //   (1) BRepCheck_Analyzer validity — invalid is the strong signal.
    //   (2) a volume sanity estimate: a straight drag of the profile along the
    //       path has volume ~ profile_area * path_length; a self-overlap loses a
    //       large fraction of that. A real curved sweep stays close to it.
    // REJECT only when BOTH agree (invalid AND grossly under-volume) — that is
    // the self-intersecting case. If only one fires, surface a WARNING rather
    // than fail, so a fussy-but-valid coil still compiles.
    const bool brep_invalid = !BRepCheck_Analyzer(solid).IsValid();
    double vol_estimate = 0.0;
    {
        GProp_GProps pa;
        double profile_area = 0.0;
        for (const TopoDS_Face& f : sw_faces) {
            BRepGProp::SurfaceProperties(f, pa);
            profile_area += pa.Mass();
        }
        GProp_GProps pl;
        BRepGProp::LinearProperties(spine, pl);
        vol_estimate = profile_area * pl.Mass();
    }
    // A guide curve legitimately scales the cross-section along the path,
    // so the profile_area * path_length estimate no longer bounds the
    // volume — skip this heuristic for guided sweeps to avoid false
    // rejects (the zero-volume guard above still catches an empty result).
    const bool gross_under_volume =
        guides.empty() &&
        vol_estimate > 1e-9 && sweep_volume < 0.5 * vol_estimate;
    if (brep_invalid && gross_under_volume)
        throw std::runtime_error(
            "sweep: result is self-intersecting/invalid (profile too large for "
            "the path bend radius) — shrink the profile or ease the path's "
            "curvature");
    if (brep_invalid)
        st.warning =
            "sweep: the result fails a B-rep validity check (the swept surface "
            "may self-intersect — profile large for the path's bend radius); "
            "verify the geometry";
    else if (gross_under_volume)
        st.warning =
            "sweep: result volume is well below profile_area * path_length — "
            "the pipe may self-intersect (profile large for the path's bend "
            "radius); verify the geometry";
    else {
        // (3) A WIDE profile bent in its own plane folds through itself while
        // staying B-rep valid and near the volume estimate: a 50 mm strap round a
        // 20 mm bend (HERC BOM07f harness, 2026-11-15). Other CAD refuses to build
        // it and it meshes badly, so run the full self-intersection check.
        const ::geom::SelfCheckResult check = ::geom::check_self_intersection(
            solid, std::chrono::steady_clock::now() + kSweepValidityBudget);
        const std::size_t si = check.found.size();
        if (si > 0)
            st.warning =
                "sweep: the swept solid intersects itself (" + std::to_string(si) +
                " self-interferences): the profile is wider than a bend of the "
                "path allows in that direction. Other CAD will not build it and it "
                "meshes badly; narrow the profile, ease the bend, or turn the "
                "profile so the path bends about its thin side";
    }

    const std::string smode = solid_mode(feat, "boss");
    const BodyTargets targets = solid_targets(solid, smode, feat);
    const std::string stgt = targets.ids.empty() ? std::string() : targets.ids.front();
    if (!stgt.empty()) {
        const TopoDS_Shape& tgt = targets.shape;
        // A sweep from a face of the body (a spring's tail swept from the coil's
        // end cap) only touches it, and the exact fuse can drop part of it there.
        TopoDS_Shape out;
        if (smode != "cut") {
            bool on_body = false;
            BRepClass3d_SolidClassifier where(tgt);
            for (const TopoDS_Face& f : sw_faces) {
                GProp_GProps fp;
                BRepGProp::SurfaceProperties(f, fp);
                where.Perform(fp.CentreOfMass(), 1e-4);
                on_body = on_body || where.State() == TopAbs_ON;
            }
            if (on_body) {
                out = ::geom::fuse_touching(tgt, solid, volumes.mass(tgt), sweep_volume);
            }
        }
        if (out.IsNull())
            out = (smode == "cut")
                      ? ::geom::cut_unify(tgt, solid, nullptr, false, &valid_bodies)
                      : ::geom::fuse_unify(tgt, solid, nullptr, false, &valid_bodies);
        if (out.IsNull())
            throw std::runtime_error(
                std::string("sweep ") + smode + " produced an empty shape");
        if (smode == "cut") {
            const double gsb = volumes.mass(tgt);
            const double gsa = volumes.mass(out);
            if (std::abs(gsa - gsb) < 1e-9)
                throw std::runtime_error("sweep cut removed no material");
            require_cut_removed_material("sweep cut", gsb, gsa);
        }
        consumed.insert(targets.ids.begin(), targets.ids.end());
        source_of[id] = stgt;  // owner-map: result derives from the body
        results[id] = SolidResult{out};
    } else {
        if (smode == "cut")
            throw std::runtime_error("sweep: cut mode requires an existing body");
        results[id] = SolidResult{solid};
    }
    // Patternable tool: the swept solid (instance-0 pose), op follows the
    // mode — so a later pattern/mirror replicates JUST the swept tool, and a
    // loft/sweep boss can be a pattern seed (Bug J3).
    tool_body_of[id] = solid;
    feature_op_of[id] = (smode == "cut") ? "cut" : "add";
    record_tool(id, (smode == "cut") ? "cut" : "add", solid);
    solid_order.push_back(id);
    st.ok = true;
}

void DocumentCompiler::build_rib(const json& feat, const std::string& id, FeatureStatus& st) {
    // Grow an open contour toward actual supports, not toward a bbox
    // centroid. Consider both in-plane directions and reject ambiguity.
    const std::string body_id = body_ref(feat);
    if (body_id.empty())
        throw std::runtime_error("rib: no body ref and no current body");
    const TopoDS_Shape& body = require_solid(results, body_id, "body");
    const double thickness =
        feat.contains("thickness") ? num_or_expr(feat.at("thickness"), env) : 3.0;
    if (!(thickness > 0.0))
        throw std::runtime_error("rib thickness must be > 0");

    // Rib uses the OPEN contour of the profile sketch (not closed regions).
    auto rib_pit = feat.find("profile");
    if (rib_pit == feat.end())
        throw std::runtime_error("missing string ref 'profile'");
    const std::string prof = profile_sketch_id(*rib_pit);
    if (prof.empty())
        throw std::runtime_error("missing string ref 'profile'");
    const SketchResult& src = require_sketch(results, prof, prof.c_str());
    TopoDS_Wire contour =
        chudware::geom::wire_from_solved_sketch(src.entities, src.plane);
    if (contour.IsNull())
        throw std::runtime_error("rib: profile sketch produced no contour");

    Bnd_Box bb;
    BRepBndLib::Add(body, bb);
    if (bb.IsVoid()) throw std::runtime_error("rib: body has no bounds");
    double xmn, ymn, zmn, xmx, ymx, zmx;
    bb.Get(xmn, ymn, zmn, xmx, ymx, zmx);
    TopoDS_Vertex v1, v2;
    TopExp::Vertices(contour, v1, v2);
    if (v1.IsNull() || v2.IsNull() || v1.IsSame(v2))
        throw std::runtime_error("rib: contour is closed (a rib needs an open contour)");
    gp_Pnt q1 = BRep_Tool::Pnt(v1), q2 = BRep_Tool::Pnt(v2);
    Eigen::Vector3d chord(q2.X() - q1.X(), q2.Y() - q1.Y(), q2.Z() - q1.Z());
    Eigen::Vector3d drop = src.plane.normal.cross(chord);
    if (drop.norm() < 1e-9)
        throw std::runtime_error("rib: contour has no unambiguous drop direction");
    drop.normalize();
    const double reach = chudware::doc::bbox_diag(body) * 1.5 + thickness;
    gp_Trsf back;
    back.SetTranslation(gp_Vec(-src.plane.normal.x() * thickness / 2,
                               -src.plane.normal.y() * thickness / 2,
                               -src.plane.normal.z() * thickness / 2));
    TopoDS_Shape start = BRepPrimAPI_MakePrism(
        BRepBuilderAPI_Transform(contour, back, true).Shape(),
        gp_Vec(src.plane.normal.x() * thickness,
               src.plane.normal.y() * thickness,
               src.plane.normal.z() * thickness)).Shape();
    GProp_GProps gb;
    BRepGProp::VolumeProperties(body, gb);
    std::vector<std::pair<TopoDS_Shape, TopoDS_Shape>> candidates;
    for (double sign : {1.0, -1.0}) {
        TopoDS_Shape slab = ::geom::make_rib_slab(
            contour, src.plane.normal, sign * drop, thickness, reach);
        if (slab.IsNull()) continue;
        // Cutting away the support separates the bounded web from
        // material beyond it. Select only regions with a face on the
        // authored contour; never truncate an unsupported region at a box.
        TopoDS_Shape free = ::geom::cut(slab, body);
        if (free.IsNull()) continue;
        for (TopExp_Explorer ex(free, TopAbs_SOLID); ex.More(); ex.Next()) {
            const TopoDS_Shape piece = ex.Current();
            TopoDS_Shape on_start = ::geom::common(piece, start);
            if (on_start.IsNull()) continue;
            GProp_GProps area;
            BRepGProp::SurfaceProperties(on_start, area);
            if (area.Mass() <= 1e-8) continue;
            Bnd_Box pb;
            BRepBndLib::Add(piece, pb);
            if (pb.IsVoid()) continue;
            double ax, ay, az, bx, by, bz;
            pb.Get(ax, ay, az, bx, by, bz);
            const double tol = 1e-5;
            if (ax < xmn - tol || ay < ymn - tol || az < zmn - tol ||
                bx > xmx + tol || by > ymx + tol || bz > zmx + tol)
                continue;
            TopoDS_Shape fused = ::geom::fuse_unify(body, piece);
            if (fused.IsNull() || !BRepCheck_Analyzer(fused).IsValid()) continue;
            int nsolids = 0;
            for (TopExp_Explorer sx(fused, TopAbs_SOLID); sx.More(); sx.Next())
                ++nsolids;
            GProp_GProps ga;
            BRepGProp::VolumeProperties(fused, ga);
            if (nsolids != 1 || !(ga.Mass() > gb.Mass() + 1e-6)) continue;
            // A second web settles it. Each further one costs a fuse of the whole body.
            if (!candidates.empty())
                throw std::runtime_error(
                    "rib: support is ambiguous in the two drop directions");
            candidates.emplace_back(piece, fused);
        }
    }
    if (candidates.empty())
        throw std::runtime_error(
            "rib: no bounded, face-supported connected web reaches the contour");
    const TopoDS_Shape& trimmed = candidates.front().first;
    const TopoDS_Shape& out = candidates.front().second;
    record_tool(id, "add", trimmed);

    consumed.insert(body_id);
    source_of[id] = body_id;  // owner-map: derives from the input body
    results[id] = SolidResult{out};
    solid_order.push_back(id);
    st.ok = true;
}

void DocumentCompiler::build_boolean(const json& feat, const std::string& id, FeatureStatus& st) {
    // Keep the two selection lists distinct for validation and keep_tools.
    const std::string op = req_str(feat, "op");
    std::vector<std::string> target_ids{req_str(feat, "a")};
    std::vector<std::string> tool_ids;
    if (feat.contains("b")) tool_ids.push_back(req_str(feat, "b"));
    auto add_bodies = [&](const char* slot, std::vector<std::string>& ids) {
        auto more = feat.find(slot);
        if (more == feat.end()) return;
        for (const json& extra : *more) {
            const std::string extra_id = extra.get<std::string>();
            if (extra_id.empty())
                throw std::runtime_error("boolean: a listed body is not a body "
                                         "selector or feature id");
            if (std::find(ids.begin(), ids.end(), extra_id) == ids.end())
                ids.push_back(extra_id);
        }
    };
    add_bodies("more_targets", target_ids);
    add_bodies("more_tools", tool_ids);
    if (tool_ids.empty() && (op != "fuse" || target_ids.size() < 2))
        throw std::runtime_error(op == "fuse" ?
            "boolean: select at least two distinct bodies to combine" :
            "boolean: select a tool body for subtract or intersect");
    for (const std::string& target : target_ids)
        if (std::find(tool_ids.begin(), tool_ids.end(), target) != tool_ids.end())
            throw std::runtime_error("boolean: body '" + target +
                                     "' is listed as both a target and a tool");
    const auto keep = feat.find("keep_tools");
    const bool keep_tools = keep != feat.end() && keep->is_boolean() && keep->get<bool>();
    // NO SILENT WRONG GEOMETRY: a boolean operand whose body was already CONSUMED by
    // an earlier merge (a default-mode "boss" primitive fuses into the running body
    // and consumes it) no longer exists as a standalone solid — results[id] now holds
    // the MERGED body, so common/cut would quietly operate on the wrong shape (e.g.
    // common(A, A∪B) = A). Error loudly and tell the caller to keep the operand
    // separate with merge:false, instead of returning a plausible-but-wrong solid.
    auto check_live = [&](const std::string& opnd) {
        if (consumed.count(opnd)) {
            if (superseded_by.count(opnd)) {
                const auto owner = live_owner_of(opnd, false).second;
                throw std::runtime_error(
                    "boolean: operand '" + opnd + "' was superseded by '" +
                    superseded_by.at(opnd) + "'" +
                    (owner.empty() ? ". Select a live body." :
                        ". Use the current body '" + owner + "' as the operand."));
            }
            // Name the feature to rebuild: the one that merged the operand away
            // (and the body it now lives in), not just "that body".
            const auto [by, owner] = live_owner_of(opnd);
            std::string fix;
            if (!by.empty())
                fix = "rebuild feature '" + by + "' with \"merge\":false so '" +
                      opnd + "' stays a separate solid for the boolean";
            else
                fix = "rebuild the feature that merged it (the first later "
                      "add/boss touching '" + opnd + "') with \"merge\":false";
            if (!owner.empty()) fix += "; it currently lives in body '" + owner + "'";
            throw std::runtime_error(
                "boolean: operand '" + opnd + "' was already merged into another body "
                "(a default primitive fuses with mode:\"boss\") — " + fix);
        }
    };
    for (const auto& target : target_ids) check_live(target);
    for (const auto& tool : tool_ids) check_live(tool);

    // Subtract produces one result per target. For union and intersection
    // fold the remaining targets into the first result, in the original
    // evaluation order (first tool, remaining targets, remaining tools).
    const std::size_t result_count = op == "cut" ? target_ids.size() : 1;
    auto operands = tool_ids;
    if (op != "cut" && target_ids.size() > 1)
        operands.insert(operands.empty() ? operands.end() : operands.begin() + 1,
                        target_ids.begin() + 1, target_ids.end());
    // A cut can only shrink its target, so a tool clear of the original target
    // stays clear after earlier cuts. Skip a pair only when certain bounds
    // prove it apart: BRepBndLib samples revolved and swept surfaces and can
    // end inside them, which silently dropped shallow cuts. A shape that
    // cannot be bounded for certain keeps a void box and is never skipped.
    auto certain_bounds = [](const TopoDS_Shape& shape) {
        Bnd_Box box;
        if (!::geom::enclosing_box(shape, box)) box.SetVoid();
        return box;
    };
    std::vector<Bnd_Box> tool_boxes;
    if (op == "cut" && (result_count > 1 || operands.size() > 1))
        for (const auto& tool : operands)
            tool_boxes.push_back(certain_bounds(require_solid(results, tool, "b")));
    std::vector<TopoDS_Shape> made;
    made.reserve(result_count);
    for (std::size_t k = 0; k < result_count; ++k) {
        TopoDS_Shape out = require_solid(results, target_ids[k], "a");
        Bnd_Box target_box;
        if (!tool_boxes.empty()) target_box = certain_bounds(out);
        for (std::size_t i = 0; i < operands.size(); ++i) {
            if (!tool_boxes.empty() && !target_box.IsVoid() && !tool_boxes[i].IsVoid() &&
                target_box.IsOut(tool_boxes[i])) continue;
            const TopoDS_Shape& b = require_solid(results, operands[i], "b");
            if (op == "fuse")        out = ::geom::fuse_unify(out, b, nullptr, false, &valid_bodies);  // skip unify if no section edges
            else if (op == "cut") {
                const TopoDS_Shape whole = out;
                out = ::geom::cut_unify(whole, b, nullptr, false, &valid_bodies);
                if (!out.IsNull() && chudware::geom::cut_left_material(whole, b, out))
                    throw std::runtime_error(
                        "boolean: the geometry kernel left material in the body that the tool should "
                        "have removed. Bodies that nearly coincide can do this: change the offset "
                        "between them, or make their faces coincide exactly, and apply it again.");
            }
            else if (op == "common") out = ::geom::common(out, b);
            else throw std::runtime_error(
                "unknown boolean op '" + op + "'. Boolean ops: fuse, cut, common");
            if (out.IsNull())
                throw std::runtime_error("boolean '" + op + "' produced an empty shape");
        }
        if (op == "fuse") {
            // NO SILENT DISJOINT FUSE (issue #8): the BOOLEAN contract in
            // ops_cheatsheet.md promises a fuse produces ONE connected solid. Two
            // operands that don't intersect or touch still pass BRepAlgoAPI_Fuse's
            // IsDone() — OCCT happily returns a >1-solid compound — so mirror the
            // disjoint check the cut/intersect branch below already applies instead of
            // silently accepting a multi-body "fuse".
            int nsolids = 0;
            for (TopExp_Explorer sx(out, TopAbs_SOLID); sx.More(); sx.Next()) ++nsolids;
            if (nsolids != 1)
                throw std::runtime_error(
                    "boolean: fuse produced " + std::to_string(nsolids) +
                    " disjoint solids (operands must intersect or touch)");
        } else {
            // subtract / intersect: the oracle (boolean.py) calls getattr(result,
            // "volume", 0.0) <= 1e-9 -> FAIL. build123d's `volume` attribute is
            // None/0 on a multi-solid ShapeList, so a cut/intersect that yields >1
            // DISJOINT solid is treated by the oracle as an empty result. Reproduce
            // exactly: a disjoint subtract/intersect fails (leaving the inputs).
            int nsolids = 0;
            for (TopExp_Explorer sx(out, TopAbs_SOLID); sx.More(); sx.Next()) ++nsolids;
            if (nsolids != 1)
                throw std::runtime_error(
                    std::string("boolean: ") + (op == "cut" ? "subtract" : "intersect") +
                    " produced an empty body");
        }
        made.push_back(out);
    }
    if (op != "common")
        for (const std::string& tool_id : operands)
            record_tool(id, op == "cut" ? "cut" : "add",
                        require_solid(results, tool_id, "b"));

    // All targets were replaced. Only the explicitly selected tools can survive.
    consumed.insert(target_ids.begin(), target_ids.end());
    if (!keep_tools) consumed.insert(tool_ids.begin(), tool_ids.end());
    for (std::size_t k = 0; k < made.size(); ++k) {
        const std::string pid = made.size() == 1 ? id : id + "#" + std::to_string(k);
        source_of[pid] = target_ids[k];  // owner-map: result derives from its target
        results[pid] = SolidResult{made[k]};
        solid_order.push_back(pid);
    }
    st.ok = true;
}

}  // namespace chudware::doc::document_detail

// Sheet metal, weldments and surface features.

#include "doc/document.h"
#include "doc/document_internal.h"

#include "doc/picks.h"
#include "doc/selectors.h"
#include "doc/session.h"
#include "geom/booleans.h"
#include "geom/face_normal.h"
#include "geom/features.h"
#include "geom/profile.h"
#include "geom/profile3d.h"
#include "geom/surfacing.h"
#include "geom/transform.h"
#include "geom/weldment.h"

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepCheck_Status.hxx>
#include <BRepGProp.hxx>
#include <BRepTools.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <Eigen/Dense>
#include <GC_MakeArcOfCircle.hxx>
#include <GProp_GProps.hxx>
#include <GeomAbs_CurveType.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <Geom_Surface.hxx>
#include <Standard_Failure.hxx>
#include <TopAbs.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <gp_Ax2.hxx>
#include <gp_Circ.hxx>
#include <gp_Dir.hxx>
#include <gp_Pnt.hxx>
#include <gp_Vec.hxx>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace chudware::doc::document_detail {

std::map<std::string, SheetBase>::iterator DocumentCompiler::sheet_base(const std::string& body,
        std::set<std::string>* history) {
    const std::string* sid = &body;
    for (std::size_t depth = 0; depth <= source_of.size(); ++depth) {
        auto base = sheet_bases.find(*sid);
        if (base != sheet_bases.end()) return base;
        auto parent = source_of.find(*sid);
        if (parent == source_of.end()) break;
        if (history) history->insert(*sid);
        sid = &parent->second;
    }
    return sheet_bases.end();
}

// --- surfacing helpers (engine/doc/features/surf_*.py) -----------------------
// Resolve a `profile` ref (sketch id or region selector after normalize_feature)
// to its planar faces — same region semantics as extrude/revolve/sweep.
std::vector<TopoDS_Face> DocumentCompiler::surf_profile_faces(const json& feat) {
    return resolve_profile_faces(results, feat);
}

// A picked face retains its creating feature even after a trim or deletion.
// Follow the recorded replacements before reading or consuming the sheet.
std::string DocumentCompiler::live_surface_id(const json& sel, const char* slot) {
    const std::string source = selector_owner_id(sel);
    const std::string owner = consumed.count(source)
        ? live_owner_of(source, false).second : source;
    if (owner.empty())
        throw std::runtime_error(std::string(slot) + ": select a surviving surface body");
    const TopoDS_Shape& shape = require_solid(results, owner, slot);
    if (TopExp_Explorer(shape, TopAbs_SOLID).More() ||
        !TopExp_Explorer(shape, TopAbs_FACE).More())
        throw std::runtime_error(std::string(slot) + ": '" + owner +
                                 "' is not a surface body. Select a sheet.");
    return owner;
}

// Planar-face normal (build123d face.normal_at() analogue): the geometric surface
// normal at the face's UV midpoint, used to set the surf_extrude sweep direction.
Eigen::Vector3d DocumentCompiler::src_face_normal(const TopoDS_Face& f) {
    Standard_Real u0, u1, v0, v1;
    BRepTools::UVBounds(f, u0, u1, v0, v1);
    Handle(Geom_Surface) gs = BRep_Tool::Surface(f);
    Eigen::Vector3d n(0, 0, 1);
    if (!gs.IsNull()) {
        gp_Pnt p;
        gp_Vec du, dv;
        gs->D1((u0 + u1) / 2.0, (v0 + v1) / 2.0, p, du, dv);
        gp_Vec nv = du.Crossed(dv);
        if (nv.Magnitude() > 1e-12) {
            nv.Normalize();
            n = Eigen::Vector3d(nv.X(), nv.Y(), nv.Z());
        }
    }
    if (f.Orientation() == TopAbs_REVERSED) n = -n;
    return n;
}

// A picked edge always belongs to its named body, even if a newer
// body was added or an intervening edit replaced the original.
TopoDS_Wire DocumentCompiler::surf_sketch_wire(const json& ref, const char* slot, TopoDS_Face* support) {
    std::string owner = selector_owner_id(ref);
    // Direct compile callers can supply an older untagged edge fingerprint.
    const bool raw_edge = ref.is_object() && ref.contains("centroid") &&
                          !ref.contains("kind") && !ref.contains("sketch");
    const bool edge = raw_edge || (ref.is_object() && ref.value("kind", "") == "edge") ||
                      chudware::doc::is_geom_query(ref);
    if (!edge) {
        const SketchResult& src = require_sketch(results, owner, slot);
        if (support)
            throw std::runtime_error(std::string(slot) + ": a sketch has no tangent support. Use g0.");
        TopoDS_Wire w = chudware::geom::wire_from_solved_sketch(src.entities, src.plane);
        if (w.IsNull())
            throw std::runtime_error(std::string("surf: ") + slot + " sketch produced no wire");
        return w;
    }
    if (consumed.count(owner)) {
        owner = live_owner_of(owner, false).second;
        if (owner.empty())
            throw std::runtime_error(std::string(slot) + ": picked body no longer exists");
    }
    const TopoDS_Shape& body = owner.empty() ? last_body_shape(slot)
                                            : require_solid(results, owner, slot);
    TopoDS_Edge e = resolve_edge_on(body, on_owner_body(ref, owner), slot, true);
    if (BRep_Tool::Degenerated(e))
        throw std::runtime_error(std::string(slot) + ": degenerate edge");
    if (support) {
        // A free edge has one unambiguous tangent support on the picked body.
        // A solid rim can have two different normals, with no face selected.
        TopTools_IndexedDataMapOfShapeListOfShape adjacent;
        TopExp::MapShapesAndAncestors(body, TopAbs_EDGE, TopAbs_FACE, adjacent);
        if (!adjacent.Contains(e) || adjacent.FindFromKey(e).Extent() != 1)
            throw std::runtime_error(std::string(slot) + ": G1 needs a free edge of one face. "
                                     "Use g0 for a shared edge.");
        *support = TopoDS::Face(adjacent.FindFromKey(e).First());
    }
    BRepBuilderAPI_MakeWire wire(e);
    if (!wire.IsDone())
        throw std::runtime_error(std::string("surf: ") + slot + " edge produced no wire");
    return wire.Wire();
}

void DocumentCompiler::build_sm_base_flange(const json& feat, const std::string& id, FeatureStatus& st) {
    // Base flange — extrude a sketch region by `thickness` to make the
    // base sheet. Establishes the part as sheet metal (stores thickness /
    // k-factor / default bend radius so later flanges inherit them). Port
    // of engine/doc/features/sheetmetal.py::compile_sm_base_flange.
    auto sm_pit = feat.find("profile");
    if (sm_pit == feat.end())
        throw std::runtime_error("missing string ref 'profile'");
    const std::string prof = profile_sketch_id(*sm_pit);
    if (prof.empty())
        throw std::runtime_error("missing string ref 'profile'");
    const SketchResult& src = require_sketch(results, prof, prof.c_str());
    std::vector<TopoDS_Face> sm_faces = resolve_profile_faces(results, feat);
    if (sm_faces.empty())
        throw std::runtime_error("sm_base_flange: profile sketch has no closed face");

    const double thickness = num_or_expr(feat.at("thickness"), env);
    const double k_factor = feat.contains("k_factor")
        ? num_or_expr(feat.at("k_factor"), env) : 0.45;
    const double default_bend_radius = feat.contains("default_bend_radius")
        ? num_or_expr(feat.at("default_bend_radius"), env) : thickness;
    if (!(thickness > 0.0))
        throw std::runtime_error("sm_base_flange: thickness must be > 0");
    if (!(k_factor >= 0.0 && k_factor <= 1.0))
        throw std::runtime_error("sm_base_flange: k_factor must be in 0..1");

    // Extrude each region face along its plane normal by thickness, union.
    TopoDS_Shape sheet;
    for (const TopoDS_Face& fc : sm_faces) {
        TopoDS_Shape piece =
            ::geom::extrude_face(fc, src.plane.normal, thickness, false);
        if (piece.IsNull())
            throw std::runtime_error("sm_base_flange: extrude failed");
        sheet = sheet.IsNull() ? piece : ::geom::fuse(sheet, piece);
        if (sheet.IsNull())
            throw std::runtime_error("sm_base_flange: region fuse failed");
    }
    if (sheet.IsNull())
        throw std::runtime_error("sm_base_flange: produced no solid");

    sheet_bases[id] = {thickness, k_factor, default_bend_radius};

    results[id] = SolidResult{sheet};
    solid_order.push_back(id);
    st.ok = true;
}

void DocumentCompiler::build_edge_flange_or_hem(const json& feat, const std::string& id,
        const std::string& type, FeatureStatus& st) {
    // Bent walls off a straight bend edge of the sheet's thickness face.
    // Each resolves the SAME bend-edge frame (sm_bend_frame) and builds a
    // true bend+wall (edge flange) or constant-thickness strip (hem / jog)
    // solid, fused to the running sheet, then appends a bend record for
    // the flat pattern. Ports of compile_sm_edge_flange / _hem / _jog.
    const std::string body_id = current_solid_id();
    const auto base = sheet_base(body_id);
    if (base == sheet_bases.end())
        throw std::runtime_error(type + ": the active body is not sheet metal — add a base flange first");
    const TopoDS_Shape& body = require_solid(results, body_id, "body");
    const double thickness = base->second.thickness;
    const double k_default = base->second.k_factor;
    const double radius_default = base->second.default_bend_radius;

    // Resolve the single straight bend edge (reuse the dress edge picker).
    auto edge_it = feat.find("edge");
    if (edge_it == feat.end())
        throw std::runtime_error(type + ": refs.edge is required (the bend line)");
    chudware::doc::EdgePicks picks;
    if (chudware::doc::is_geom_query(*edge_it)) {
        chudware::doc::QueryPicks qp =
            chudware::doc::resolve_geom_query(body, *edge_it);
        if (!qp.error.empty()) throw std::runtime_error(type + ": " + qp.error);
        if (qp.edges.size() != 1)
            throw std::runtime_error(
                type + ": the edge query matched " + std::to_string(qp.edges.size()) +
                " edges, but a bend line is one edge; add near:[x,y,z] and count:1");
        picks.edges = std::move(qp.edges);
    } else {
        picks = chudware::doc::resolve_edge_picks(body, *edge_it);
    }
    if (!picks.dangling.empty()) {
        std::string msg = type + ": edge selector dangling: ";
        for (std::size_t k = 0; k < picks.dangling.size(); ++k) {
            if (k) msg += "; ";
            msg += picks.dangling[k];
        }
        throw std::runtime_error(msg);
    }
    if (picks.edges.empty())
        throw std::runtime_error(type + ": bend edge not resolved");

    ::geom::BendFrame fr =
        ::geom::sm_bend_frame(body, picks.edges[0], thickness);
    if (!fr.ok) throw std::runtime_error(fr.error);

    const bool flip = feat.value("flip", false);
    Eigen::Vector3d fold_dir = fr.n_broad * (flip ? -1.0 : 1.0);
    fold_dir.normalize();
    // The bend grows out of the sheet on the face it folds toward. The
    // picked edge lies on the other face when the fold is flipped.
    if (flip) {
        fr.p_start += fold_dir * thickness;
        fr.p_end += fold_dir * thickness;
    }

    TopoDS_Shape tool;
    TopoDS_Shape sheet = body;
    double rec_angle = 0.0, rec_radius = 0.0, rec_wall = 0.0;
    std::string rec_position = "material_inside";
    // A jog appends TWO bend records (the up bend + the back bend).
    std::vector<::geom::BendRecord> new_recs;

    if (type == "sm_edge_flange") {
        const double angle_deg = feat.contains("angle")
            ? num_or_expr(feat.at("angle"), env) : 90.0;
        const double wall = feat.contains("length")
            ? num_or_expr(feat.at("length"), env) : 20.0;
        const double inner_radius = feat.contains("radius")
            ? num_or_expr(feat.at("radius"), env) : radius_default;
        const double k_factor = feat.contains("k_factor")
            ? num_or_expr(feat.at("k_factor"), env) : k_default;
        const std::string position = feat.value("position", std::string("material_inside"));
        if (!(inner_radius > 0.0))
            throw std::runtime_error("sm_edge_flange: bend radius must be > 0");
        if (!(wall > 0.0))
            throw std::runtime_error("sm_edge_flange: flange length must be > 0");
        if (!(std::abs(angle_deg) >= 1e-6 && std::abs(angle_deg) < 180.0))
            throw std::runtime_error("sm_edge_flange: angle must be in (0, 180) degrees");

        tool = ::geom::sm_edge_flange_solid(
            fr.p_start, fr.e_dir, fr.length_dir, fold_dir, fr.edge_length,
            thickness, inner_radius, angle_deg, wall, position);
        sheet = ::geom::sm_trim_to_bend(
            body, fr.p_start, fr.e_dir, fr.length_dir, fold_dir, fr.edge_length,
            thickness, inner_radius, position);
        if (sheet.IsNull())
            throw std::runtime_error("sm_edge_flange: the sheet is too short for this bend radius and position");
        rec_angle = angle_deg; rec_radius = inner_radius; rec_wall = wall;
        rec_position = position;
        ::geom::BendRecord rec;
        rec.angle = angle_deg; rec.radius = inner_radius;
        rec.thickness = thickness;
        rec.bend_allowance = ::geom::sm_bend_allowance(angle_deg, inner_radius,
                                                       thickness, k_factor);
        rec.wall_length = wall; rec.position = position;
        rec.p_start = fr.p_start; rec.p_end = fr.p_end;
        rec.e_dir = fr.e_dir; rec.length_dir = fr.length_dir;
        rec.fold_dir = fold_dir;
        new_recs.push_back(rec);

    } else if (type == "sm_hem") {
        const std::string htype = feat.value("hem_type", std::string("closed"));
        if (htype != "closed" && htype != "open" && htype != "teardrop")
            throw std::runtime_error("sm_hem: type must be closed|open|teardrop");
        double length = feat.contains("length")
            ? num_or_expr(feat.at("length"), env) : 5.0 * thickness;
        const double radius_default_hem =
            (htype == "closed") ? (thickness / 2.0) : thickness;
        const double inner_radius = feat.contains("radius")
            ? num_or_expr(feat.at("radius"), env) : radius_default_hem;
        const double k_factor = feat.contains("k_factor")
            ? num_or_expr(feat.at("k_factor"), env) : k_default;
        if (!(inner_radius > 0.0))
            throw std::runtime_error("sm_hem: bend radius must be > 0");
        length = std::max(length, 1.5 * thickness);

        const double bend_angle = (htype == "teardrop") ? 235.0 : 180.0;
        // A teardrop's return wall heads back down at the sheet: stop short of it.
        if (htype == "teardrop") {
            const double a = radians(bend_angle);
            length = std::min(length, 0.9 * inner_radius * (1.0 - std::cos(a)) / -std::sin(a));
        }
        const double Rc = inner_radius + thickness / 2.0;
        const double start_x = -(inner_radius + thickness);
        const double start_y = -thickness / 2.0;
        const double pre_run = inner_radius + thickness;
        std::vector<::geom::StripOp> ops = {
            {::geom::StripOp::Run, pre_run, 0.0, true},
            {::geom::StripOp::Bend, bend_angle, Rc, true},
            {::geom::StripOp::Run, length, 0.0, true}};
        tool = ::geom::sm_strip_from_centerline(
            fr.p_start, fr.e_dir, fr.length_dir, fold_dir, fr.edge_length,
            thickness, ops, start_x, start_y);
        rec_angle = bend_angle; rec_radius = inner_radius; rec_wall = length;
        ::geom::BendRecord rec;
        rec.angle = bend_angle; rec.radius = inner_radius;
        rec.thickness = thickness;
        rec.bend_allowance = ::geom::sm_bend_allowance(bend_angle, inner_radius,
                                                       thickness, k_factor);
        rec.wall_length = length; rec.position = "bend_outside";
        rec.p_start = fr.p_start; rec.p_end = fr.p_end;
        rec.e_dir = fr.e_dir; rec.length_dir = fr.length_dir;
        rec.fold_dir = fold_dir;
        new_recs.push_back(rec);

    } else {  // sm_jog
        const double angle_deg = feat.contains("angle")
            ? num_or_expr(feat.at("angle"), env) : 90.0;
        const double offset = feat.contains("offset")
            ? num_or_expr(feat.at("offset"), env) : 10.0;
        const double wall = feat.contains("length")
            ? num_or_expr(feat.at("length"), env) : 20.0;
        const double inner_radius = feat.contains("radius")
            ? num_or_expr(feat.at("radius"), env) : radius_default;
        const double k_factor = feat.contains("k_factor")
            ? num_or_expr(feat.at("k_factor"), env) : k_default;
        const std::string position = feat.value("position", std::string("material_inside"));
        if (!(inner_radius > 0.0))
            throw std::runtime_error("sm_jog: bend radius must be > 0");
        if (!(wall > 0.0))
            throw std::runtime_error("sm_jog: flange length must be > 0");
        if (!(std::abs(angle_deg) >= 1e-6 && std::abs(angle_deg) <= 90.0 + 1e-6))
            throw std::runtime_error("sm_jog: angle must be in (0, 90] degrees");

        const double ang = radians(angle_deg);
        const double Rc = inner_radius + thickness / 2.0;
        const double bend_rise = 2.0 * Rc * (1.0 - std::cos(ang));
        const double needed = offset - bend_rise;
        double connector = (std::sin(ang) > 1e-6) ? needed / std::sin(ang) : 0.0;
        if (connector < 0.0) connector = 0.05 * thickness;

        double x0;
        if (position == "material_inside")       x0 = -(inner_radius + thickness);
        else if (position == "material_outside") x0 = -inner_radius;
        else                                     x0 = 0.0;
        const double start_y = -thickness / 2.0;
        // The first bend starts at the position's setback, like an edge flange's.
        sheet = ::geom::sm_trim_to_bend(
            body, fr.p_start, fr.e_dir, fr.length_dir, fold_dir, fr.edge_length,
            thickness, inner_radius, position);
        if (sheet.IsNull())
            throw std::runtime_error("sm_jog: the sheet is too short for this bend radius and position");
        std::vector<::geom::StripOp> ops = {
            {::geom::StripOp::Bend, angle_deg, Rc, true},
            {::geom::StripOp::Run, connector, 0.0, true},
            {::geom::StripOp::Bend, angle_deg, Rc, false},
            {::geom::StripOp::Run, wall, 0.0, true}};
        tool = ::geom::sm_strip_from_centerline(
            fr.p_start, fr.e_dir, fr.length_dir, fold_dir, fr.edge_length,
            thickness, ops, x0, start_y);
        rec_angle = angle_deg; rec_radius = inner_radius; rec_wall = wall;
        rec_position = position;
        // Record the two actual tangent frames. The second bend
        // starts on the opposite skin of the connector and returns
        // toward the original sheet direction.
        ::geom::BendRecord first;
        first.angle = angle_deg; first.radius = inner_radius;
        first.thickness = thickness;
        first.bend_allowance = ::geom::sm_bend_allowance(
            angle_deg, inner_radius, thickness, k_factor);
        first.wall_length = connector; first.position = "bend_outside";
        first.p_start = fr.p_start + fr.length_dir * x0;
        first.p_end = first.p_start + fr.e_dir * fr.edge_length;
        first.e_dir = fr.e_dir; first.length_dir = fr.length_dir;
        first.fold_dir = fold_dir;
        new_recs.push_back(first);
        const Eigen::Vector3d connector_dir =
            fr.length_dir * std::cos(ang) + fold_dir * std::sin(ang);
        const Eigen::Vector3d connector_radial =
            fr.length_dir * std::sin(ang) - fold_dir * std::cos(ang);
        ::geom::BendRecord second = first;
        second.wall_length = wall;
        second.p_start = first.p_start
            + fr.length_dir * (inner_radius * std::sin(ang))
            + fold_dir * (inner_radius * (1.0 - std::cos(ang)))
            + connector_dir * connector + connector_radial * thickness;
        second.p_end = second.p_start + fr.e_dir * fr.edge_length;
        second.length_dir = connector_dir;
        second.fold_dir = connector_radial;
        second.parent_index = static_cast<int>(bend_records.size());
        new_recs.push_back(second);
    }
    (void)rec_angle; (void)rec_radius; (void)rec_wall; (void)rec_position;

    if (tool.IsNull())
        throw std::runtime_error(type + ": geometry build failed");
    GProp_GProps gt;
    BRepGProp::VolumeProperties(tool, gt);
    if (gt.Mass() <= 1e-9)
        throw std::runtime_error(type + ": produced an empty solid");

    TopoDS_Shape fused = ::geom::fuse(sheet, tool);
    if (fused.IsNull())
        throw std::runtime_error(type + ": fuse to sheet failed");
    // A valid wall shares a face with the sheet -> ONE connected solid.
    int nsolids = 0;
    for (TopExp_Explorer sx(fused, TopAbs_SOLID); sx.More(); sx.Next()) ++nsolids;
    if (nsolids > 1)
        throw std::runtime_error(type + ": result is not connected to the sheet");
    const double gb = volumes.mass(sheet);
    const double ga = volumes.mass(fused);
    if (ga <= gb + 1e-9)
        throw std::runtime_error(type + ": added no material (degenerate placement?)");

    for (::geom::BendRecord& r : new_recs) {
        r.feature_id = id;
        bend_records.push_back(r);
    }
    consumed.insert(body_id);
    source_of[id] = body_id;
    results[id] = SolidResult{fused};
    solid_order.push_back(id);
    st.ok = true;
}

void DocumentCompiler::build_sm_flat_pattern(const std::string& id, FeatureStatus& st) {
    // Develop the actual base and flange faces in a common frame.
    const std::string body_id = current_solid_id();
    std::set<std::string> history;
    const auto sheet = sheet_base(body_id, &history);
    if (sheet == sheet_bases.end())
        throw std::runtime_error("sm_flat_pattern: the active body is not sheet metal");
    const TopoDS_Shape& body = require_solid(results, body_id, "body");
    const TopoDS_Shape& base = require_solid(results, sheet->first, "base flange");
    // A jog's second bend refers to the first by its document-wide index.
    // Remap explicit parents without changing the public bend report.
    std::vector<::geom::BendRecord> bends;
    std::vector<int> local(bend_records.size(), -1);
    for (std::size_t i = 0; i < bend_records.size(); ++i) {
        if (!history.count(bend_records[i].feature_id)) continue;
        auto bend = bend_records[i];
        if (bend.parent_index >= 0) {
            const auto parent = static_cast<std::size_t>(bend.parent_index);
            if (parent >= i || local[parent] < 0)
                throw std::runtime_error("sm_flat_pattern: missing parent bend on this sheet");
            bend.parent_index = local[parent];
        }
        local[i] = static_cast<int>(bends.size());
        bends.push_back(std::move(bend));
    }
    if (bends.empty())
        throw std::runtime_error("sm_flat_pattern: this sheet has no bends to unfold");

    ::geom::FlatPattern fpat =
        ::geom::sm_flat_pattern(body, base, sheet->second.thickness, bends);
    const TopoDS_Shape& flat = fpat.solid;
    if (flat.IsNull())
        throw std::runtime_error("sm_flat_pattern: " +
            (fpat.error.empty() ? std::string("produced an empty flat body") : fpat.error));
    GProp_GProps gf;
    BRepGProp::VolumeProperties(flat, gf);
    if (gf.Mass() <= 1e-9)
        throw std::runtime_error("sm_flat_pattern: produced an empty flat body");

    // Surface the flat-blank metadata export_flat_dxf needs (base normal +
    // FLAT-SPACE bend seam lines); the 2D outline + holes are read back off the
    // flat solid's broad face. Parity: CompileResult.sheet_metal_flat.
    {
        json bls = json::array();
        for (const auto& seg : fpat.bend_lines)
            bls.push_back(json::array(
                {json::array({seg[0].x(), seg[0].y(), seg[0].z()}),
                 json::array({seg[1].x(), seg[1].y(), seg[1].z()})}));
        // Per developed bend, the manufacturing data CAM needs (cam_sheet_metal_flat).
        json bends_out = json::array();
        for (std::size_t i = 0; i < fpat.bend_centres.size() && i < bends.size(); ++i) {
            const auto& c = fpat.bend_centres[i];
            const auto& b = bends[i];
            bends_out.push_back(
                {{"feature_id", b.feature_id}, {"angle_deg", b.angle},
                 {"inner_radius", b.radius}, {"bend_allowance", std::abs(b.bend_allowance)},
                 {"up", c.up},
                 {"line", json::array({json::array({c.p0.x(), c.p0.y(), c.p0.z()}),
                                       json::array({c.p1.x(), c.p1.y(), c.p1.z()})})}});
        }
        result.sheet_metal_flat[id] =
            json{{"n_base", json::array({fpat.n_base.x(), fpat.n_base.y(),
                                         fpat.n_base.z()})},
                 {"bend_lines", bls},
                 {"thickness", sheet->second.thickness},
                 {"bends", bends_out}};
    }

    // A developed blank can be bent again, starting from its flat outline.
    sheet_bases[id] = sheet->second;
    consumed.insert(body_id);
    source_of[id] = body_id;
    results[id] = SolidResult{flat};
    solid_order.push_back(id);
    st.ok = true;
}

void DocumentCompiler::build_weld_member(const json& feat, const std::string& id, FeatureStatus& st) {
    // Structural weldment members: sweep a library profile perpendicular
    // to each selected sketch segment (BRepOffsetAPI_MakePipe), one
    // SEPARATE body per segment (an assembly of members). Port of
    // engine/doc/features/weldment.py::compile_weld_member.
    //
    // Corner trimming (miter/butt/cope) is ported: where straight members
    // meet at a shared vertex or a T-joint they are trimmed to match the
    // oracle (see ::geom::weld_corner_trim). trim_corners=false leaves each
    // member's volume the exact swept prism area*length.
    const std::string profile = feat.value("profile", std::string("square_tube"));
    if (!::geom::weld_profile_known(profile))
        throw std::runtime_error("weld_member: unknown profile '" + profile + "'");
    const std::string justify = feat.value("justify", std::string("center"));
    if (justify != "center" && justify != "corner")
        throw std::runtime_error("weld_member: unknown justify '" + justify + "'");
    const double angle = feat.contains("angle") && !feat.at("angle").is_null()
        ? num_or_expr(feat.at("angle"), env) : 0.0;
    const bool trim_corners = feat.value("trim_corners", true);
    const std::string joint = feat.value("joint", std::string("miter"));
    if (joint != "miter" && joint != "butt" && joint != "cope")
        throw std::runtime_error("weld_member: unknown joint '" + joint +
                                 "' (miter|butt|cope)");

    // The source sketch (its raw segments become the member paths). The
    // `sketch` ref is SelOrDatum (validate.cpp), so accept a bare feature-id
    // string OR a selector that names the owning sketch (region {sketch:fid} /
    // {owner_feature} / {feature}) via selector_owner_id — rather than demanding
    // a bare string, which dangled "missing string ref 'sketch'" on a selector
    // object even though every other ref slot takes one (Bug W-1).
    std::string sid;
    if (feat.contains("sketch")) sid = selector_owner_id(feat.at("sketch"));
    if (sid.empty())
        throw std::runtime_error(
            "weld_member: a 'sketch' ref is required (the path sketch's feature id, "
            "or a selector naming it, e.g. {\"kind\":\"region\",\"sketch\":\"f1\"})");
    const SketchResult& src = require_sketch(results, sid, sid.c_str());
    // Optional segment filter: a list of entity ids (default = all).
    std::set<std::string> wanted;
    bool have_filter = false;
    auto seg_it = feat.find("segments");
    if (seg_it != feat.end() && seg_it->is_array()) {
        have_filter = true;
        for (const json& s : *seg_it)
            if (s.is_string()) wanted.insert(s.get<std::string>());
    }

    // Build the profile face once (local frame); reused per segment.
    double area = 0.0, env_w = 0.0, env_h = 0.0;
    std::string perr;
    TopoDS_Face face_local = ::geom::weld_profile_face(
        profile, feat, justify, angle, area, perr, &env_w, &env_h);
    if (face_local.IsNull())
        throw std::runtime_error("weld_member: " + perr);

    // Resolve (entity_id, world-space edge) pairs to sweep along. Straight
    // LINE segments AND ARC segments are swept (a closed circle or a
    // construction entity is skipped, exactly like the oracle's
    // _segment_edges which keeps any OPEN line/arc edge). `t_start`/`t_end`
    // are the path tangents at the ends (parallel for a line), `length` is
    // the swept-axis length — the CHORD for a line but the true ARC LENGTH
    // for an arc (oracle reads edge.length), and `straight` flags a line
    // member (only straight members are corner-trimmed).
    struct Seg {
        std::string eid; TopoDS_Edge edge;
        Eigen::Vector3d start, end, t_start, t_end;
        double length = 0.0; bool straight = true;
    };
    std::vector<Seg> segs;
    const json& ents = src.entities;
    if (ents.is_object()) {
        for (auto eit = ents.begin(); eit != ents.end(); ++eit) {
            const json& ent = eit.value();
            if (!ent.is_object()) continue;
            if (ent.value("construction", false)) continue;
            const std::string eid = ent.value("id", eit.key());
            if (have_filter && !wanted.count(eid)) continue;
            const std::string etype = ent.value("type", std::string());
            if (etype == "line") {
                if (!ent.contains("p1") || !ent.contains("p2")) continue;
                Eigen::Vector2d a(ent["p1"][0].get<double>(), ent["p1"][1].get<double>());
                Eigen::Vector2d b(ent["p2"][0].get<double>(), ent["p2"][1].get<double>());
                if ((a - b).norm() < 1e-9) continue;
                Eigen::Vector3d wa = src.plane.lift(a), wb = src.plane.lift(b);
                BRepBuilderAPI_MakeEdge me(gp_Pnt(wa.x(), wa.y(), wa.z()),
                                           gp_Pnt(wb.x(), wb.y(), wb.z()));
                if (!me.IsDone()) continue;
                Seg sg;
                sg.eid = eid;
                sg.edge = me.Edge();
                sg.start = wa;
                sg.end = wb;
                sg.t_start = (wb - wa).normalized();
                sg.t_end = sg.t_start;  // a line: start/end tangents parallel
                sg.length = (wb - wa).norm();
                sg.straight = true;
                segs.push_back(std::move(sg));
            } else if (etype == "arc") {
                // Build the arc identically to build123d's Edge.make_circle
                // (oracle _entity_to_edges): a CCW arc of the circle in the
                // sketch frame; if ccw=false the start/end angles swap.
                // The angles are DEGREES (matching the entity store + the
                // build123d API). Lifted into the sketch plane's world frame
                // (circle axis = plane normal, x-ref = plane uAxis), so the
                // swept geometry + arc length match the oracle.
                if (!ent.contains("center") || !ent.contains("radius")) continue;
                Eigen::Vector2d c(ent["center"][0].get<double>(),
                                  ent["center"][1].get<double>());
                double r = ent.value("radius", 0.0);
                if (r <= 1e-9) continue;
                double sa = ent.value("start", 0.0);  // degrees
                double ea = ent.value("end", 0.0);
                bool ccw = ent.value("ccw", true);
                if (std::abs(ea - sa) < 1e-9) continue;  // degenerate (no span)
                double a1 = (ccw ? sa : ea) * PI / 180.0;
                double a2 = (ccw ? ea : sa) * PI / 180.0;
                Eigen::Vector3d cw = src.plane.lift(c);
                gp_Ax2 ax(gp_Pnt(cw.x(), cw.y(), cw.z()),
                          gp_Dir(src.plane.normal.x(), src.plane.normal.y(),
                                 src.plane.normal.z()),
                          gp_Dir(src.plane.uAxis.x(), src.plane.uAxis.y(),
                                 src.plane.uAxis.z()));
                gp_Circ circ(ax, r);
                GC_MakeArcOfCircle mkarc(circ, a1, a2, Standard_True);  // CCW
                if (!mkarc.IsDone()) continue;
                BRepBuilderAPI_MakeEdge me(mkarc.Value());
                if (!me.IsDone()) continue;
                Seg sg;
                sg.eid = eid;
                sg.edge = me.Edge();
                // Endpoints + end tangents from the curve (D1 = forward
                // derivative); length = the true arc length (LinearProperties,
                // the same measure as build123d's edge.length).
                BRepAdaptor_Curve curve(sg.edge);
                gp_Pnt p0, p1; gp_Vec d0, d1;
                curve.D1(curve.FirstParameter(), p0, d0);
                curve.D1(curve.LastParameter(), p1, d1);
                sg.start = Eigen::Vector3d(p0.X(), p0.Y(), p0.Z());
                sg.end = Eigen::Vector3d(p1.X(), p1.Y(), p1.Z());
                sg.t_start = Eigen::Vector3d(d0.X(), d0.Y(), d0.Z());
                if (sg.t_start.norm() > 1e-12) sg.t_start.normalize();
                sg.t_end = Eigen::Vector3d(d1.X(), d1.Y(), d1.Z());
                if (sg.t_end.norm() > 1e-12) sg.t_end.normalize();
                GProp_GProps lp;
                BRepGProp::LinearProperties(sg.edge, lp);
                sg.length = lp.Mass();
                sg.straight = false;  // an arc is not corner-trimmed
                if (sg.length < 1e-9) continue;
                segs.push_back(std::move(sg));
            } else {
                continue;  // circle/other closed or unsupported path: skipped
            }
        }
    }
    if (segs.empty())
        throw std::runtime_error("weld_member: sketch has no usable segments to sweep along");

    // Sweep one member solid per segment, carrying the straight-axis
    // geometry the corner trim needs (mirrors weldment.py building the
    // `members` dicts before _mitre_trim / _butt_cope_trim).
    std::vector<::geom::WeldMember> members;
    members.reserve(segs.size());
    // Parallel cut-list metadata per member (the oracle's member dict keys
    // not carried on WeldMember): the source segment id + the section area.
    std::vector<std::string> member_eids;
    member_eids.reserve(segs.size());
    double max_len = 1.0;
    for (const Seg& sg : segs) {
        // Orient the section perpendicular to the path at the START using the
        // start tangent (oracle _sweep_member sweeps along the edge from its
        // start tangent) — for a line this is the segment direction, for an
        // arc the curve tangent at the first endpoint.
        TopoDS_Shape member =
            ::geom::weld_sweep_member(face_local, sg.edge, sg.start, sg.t_start);
        if (member.IsNull())
            throw std::runtime_error("weld_member: sweep failed for segment '" + sg.eid + "'");
        GProp_GProps gm;
        BRepGProp::VolumeProperties(member, gm);
        if (gm.Mass() <= 1e-9)
            throw std::runtime_error("weld_member: produced an empty member solid");
        ::geom::WeldMember wm;
        wm.solid = member;
        wm.start = sg.start;
        wm.end = sg.end;
        wm.t_start = sg.t_start;
        wm.t_end = sg.t_end;
        // Swept-axis length: the chord for a line, the true arc length for an
        // arc (the oracle stores edge.length on each member record).
        wm.length = sg.length;
        wm.straight = sg.straight;  // arcs are flagged non-straight (not trimmed)
        wm.env_w = env_w;
        wm.env_h = env_h;
        max_len = std::max(max_len, wm.length);
        members.push_back(std::move(wm));
        member_eids.push_back(sg.eid);
    }

    // Trim shared corners / joints (best-effort; never fails the feature).
    // reach = max_len*4 matches the oracle's half-space sizing.
    if (trim_corners && members.size() > 1) {
        try {
            ::geom::weld_corner_trim(members, max_len * 4.0, joint);
        } catch (...) {
            // leave members untrimmed on any trim error (oracle parity)
        }
    }

    // Resolved profile dims (= the oracle's build_profile_face dims): the
    // key the cut list groups + describes members by.
    json wm_dims = ::geom::weld_profile_dims(profile, feat);

    // One SEPARATE surviving body per member. Store each under a synthetic
    // id (feature_id#k) so the surviving-body set + count + total volume
    // match the oracle (which appends each member to ctx.bodies). At the
    // same time build the cut-list side-channel record per member, mirroring
    // weldment.py's member_records (start/end/area/volume captured POST-trim,
    // exactly like the oracle reads m["solid"].volume after the trim pass).
    json wm_member_records = json::array();
    int k = 0;
    for (::geom::WeldMember& wm : members) {
        std::string mid = id + "#" + std::to_string(k);
        results[mid] = SolidResult{wm.solid};
        solid_order.push_back(mid);
        GProp_GProps gv;
        BRepGProp::VolumeProperties(wm.solid, gv);
        wm_member_records.push_back(json{
            {"segment_id", member_eids[static_cast<std::size_t>(k)]},
            {"profile", profile},
            {"length", wm.length},
            {"start", {wm.start.x(), wm.start.y(), wm.start.z()}},
            {"end", {wm.end.x(), wm.end.y(), wm.end.z()}},
            {"area", area},
            {"volume", gv.Mass()},
        });
        ++k;
    }
    result.weld_members[id] = json{
        {"profile", profile}, {"dims", wm_dims},
        {"members", std::move(wm_member_records)},
    };
    st.ok = true;
}

void DocumentCompiler::build_weld_end(const json& feat, const std::string& id, const std::string& type,
                                      FeatureStatus& st) {
    // Dress weldment features: a plate resolved from picked planar face(s)
    // on the EXISTING member bodies. Both are SEPARATE new bodies appended
    // to the rolling list (the members are NOT consumed). Ports of
    // compile_weld_end_cap / compile_weld_gusset.
    //
    // Face picks resolve against ALL current surviving bodies (members are
    // kept separate), keeping the candidate with the smallest centroid
    // distance — the C++ analogue of weldment.py::_resolve_face_any_body.
    std::vector<std::string> live;
    for (const std::string& s : solid_order)
        if (!consumed.count(s)) live.push_back(s);
    if (live.empty())
        throw std::runtime_error(type + ": no member bodies — add weld_member first");

    // Resolve ONE face selector against every live body, returning the
    // best (smallest selector-centroid distance) face.
    auto resolve_face_any = [&](const json& sel, const char* slot) -> TopoDS_Face {
        if (!sel.is_object() || sel.value("kind", std::string()) != "face")
            throw std::runtime_error(std::string(slot) + ": a planar face selector is required");
        std::array<double, 3> want{0, 0, 0};
        bool have_want = false;
        auto cit = sel.find("centroid");
        if (cit != sel.end() && cit->is_array() && cit->size() == 3) {
            want = {(*cit)[0].get<double>(), (*cit)[1].get<double>(), (*cit)[2].get<double>()};
            have_want = true;
        }
        TopoDS_Face best;
        double best_d = std::numeric_limits<double>::max();
        for (const std::string& bid : live) {
            const TopoDS_Shape& body = std::get<SolidResult>(*results.at(bid)).shape;
            chudware::doc::FacePicks fp = chudware::doc::resolve_face_picks(body, sel, slot);
            for (const TopoDS_Face& fc : fp.faces) {
                double d = 0.0;
                if (have_want) {
                    GProp_GProps gp;
                    BRepGProp::SurfaceProperties(fc, gp);
                    gp_Pnt c = gp.CentreOfMass();
                    d = std::sqrt((c.X() - want[0]) * (c.X() - want[0]) +
                                  (c.Y() - want[1]) * (c.Y() - want[1]) +
                                  (c.Z() - want[2]) * (c.Z() - want[2]));
                }
                if (d < best_d) { best_d = d; best = fc; }
            }
        }
        if (best.IsNull())
            throw std::runtime_error(std::string(slot) + ": face selector did not resolve on any member body");
        return best;
    };

    // Planar face normal (build123d normal_at: geometric normal, flipped
    // when the face is REVERSED) — matches the oracle's _require_planar.
    auto face_normal = [&](const TopoDS_Face& fc, const char* what) -> Eigen::Vector3d {
        BRepAdaptor_Surface surf(fc);
        if (surf.GetType() != GeomAbs_Plane)
            throw std::runtime_error(std::string(what) + ": the picked face is not planar");
        const gp_Dir d = ::chudware::geom::plane_outward_normal(fc, surf.Plane());
        Eigen::Vector3d n(d.X(), d.Y(), d.Z());
        if (n.norm() < 1e-9)
            throw std::runtime_error(std::string(what) + ": degenerate face normal");
        return n.normalized();
    };
    auto face_center = [&](const TopoDS_Face& fc) -> Eigen::Vector3d {
        GProp_GProps gp;
        BRepGProp::SurfaceProperties(fc, gp);
        gp_Pnt c = gp.CentreOfMass();
        return Eigen::Vector3d(c.X(), c.Y(), c.Z());
    };

    TopoDS_Shape plate;
    if (type == "weld_end_cap") {
        const double thickness = feat.contains("thickness")
            ? num_or_expr(feat.at("thickness"), env) : 5.0;
        // normalize_feature puts params.type in hem_type. The
        // top-level type is the feature name, never the plate style.
        const std::string cap_type = feat.value("hem_type", std::string("outer"));
        const double offset = feat.contains("offset") && !feat.at("offset").is_null()
            ? num_or_expr(feat.at("offset"), env) : 0.0;
        const double overhang = feat.contains("overhang") && !feat.at("overhang").is_null()
            ? num_or_expr(feat.at("overhang"), env) : 0.0;
        if (!(thickness > 0.0))
            throw std::runtime_error("weld_end_cap: thickness must be > 0");
        if (cap_type != "outer" && cap_type != "inner")
            throw std::runtime_error("weld_end_cap: type must be 'outer' or 'inner'");
        if (overhang < 0.0)
            throw std::runtime_error("weld_end_cap: overhang must be >= 0");

        auto fsit = feat.find("face");
        if (fsit == feat.end())
            throw std::runtime_error("weld_end_cap: refs.face is required (a planar member END face)");
        json fsel = *fsit;
        if (fsel.is_array()) {
            if (fsel.size() != 1)
                throw std::runtime_error("weld_end_cap: refs.face takes exactly one face selector");
            fsel = fsel.front();
        }
        TopoDS_Face end_face = resolve_face_any(fsel, "face");
        Eigen::Vector3d n = face_normal(end_face, "weld_end_cap");
        std::string cerr;
        plate = ::geom::weld_end_cap_plate(end_face, n, cap_type, thickness,
                                           offset, overhang, cerr);
        if (plate.IsNull())
            throw std::runtime_error("weld_end_cap: " + cerr);

    } else {  // weld_gusset
        const double thickness = feat.contains("thickness")
            ? num_or_expr(feat.at("thickness"), env) : 5.0;
        const double d1 = feat.contains("d1") ? num_or_expr(feat.at("d1"), env) : 30.0;
        const double d2 = feat.contains("d2") ? num_or_expr(feat.at("d2"), env) : 30.0;
        const std::string gtype = feat.value("hem_type", std::string("triangular"));
        const std::string location = feat.value("location", std::string("centered"));
        const double offset = feat.contains("offset") && !feat.at("offset").is_null()
            ? num_or_expr(feat.at("offset"), env) : 0.0;
        if (!(thickness > 0.0))
            throw std::runtime_error("weld_gusset: thickness must be > 0");
        if (!(d1 > 0.0 && d2 > 0.0))
            throw std::runtime_error("weld_gusset: legs d1 and d2 must be > 0");
        if (gtype != "triangular" && gtype != "polygonal")
            throw std::runtime_error("weld_gusset: type must be 'triangular' or 'polygonal'");
        if (location != "centered" && location != "inner" && location != "outer")
            throw std::runtime_error("weld_gusset: location must be 'centered', 'inner' or 'outer'");

        auto fsit = feat.find("faces");
        if (fsit == feat.end() || !fsit->is_array() || fsit->size() != 2)
            throw std::runtime_error("weld_gusset: refs.faces must be exactly two planar face selectors");
        TopoDS_Face f1 = resolve_face_any((*fsit)[0], "faces[0]");
        TopoDS_Face f2 = resolve_face_any((*fsit)[1], "faces[1]");
        Eigen::Vector3d n1 = face_normal(f1, "weld_gusset");
        Eigen::Vector3d n2 = face_normal(f2, "weld_gusset");
        Eigen::Vector3d c1 = face_center(f1), c2 = face_center(f2);
        double len1 = 0.0, len2 = 0.0;
        Eigen::Vector3d axis1 = ::geom::weld_longest_edge_dir(f1, len1);
        Eigen::Vector3d axis2 = ::geom::weld_longest_edge_dir(f2, len2);
        if (len1 < 1e-6 || len2 < 1e-6)
            throw std::runtime_error("weld_gusset: could not recover a member axis from a picked face");
        if (std::abs(axis1.dot(axis2)) > 0.999)
            throw std::runtime_error("weld_gusset: the two picked faces are parallel/collinear members");

        Eigen::Vector3d apex =
            ::geom::weld_closest_point_between_lines(c1, axis1, c2, axis2);

        // Gusset plane normal: average of the two face normals when they
        // share a plane; else axis1 x axis2 (oracle).
        Eigen::Vector3d gn;
        if (std::abs(n1.dot(n2)) > 0.5) {
            gn = n1 + (n1.dot(n2) > 0 ? n2 : -n2);
            if (gn.norm() < 1e-9) gn = axis1.cross(axis2);
        } else {
            gn = axis1.cross(axis2);
        }
        if (gn.norm() < 1e-9)
            throw std::runtime_error("weld_gusset: could not determine the gusset plane normal");
        gn.normalize();

        auto toward = [](const Eigen::Vector3d& apex, const Eigen::Vector3d& target,
                         const Eigen::Vector3d& axis) -> Eigen::Vector3d {
            Eigen::Vector3d v = target - apex;
            return axis.dot(v) >= 0 ? axis : -axis;
        };
        auto in_plane = [](const Eigen::Vector3d& v, const Eigen::Vector3d& nn) -> Eigen::Vector3d {
            return v - nn * v.dot(nn);
        };
        Eigen::Vector3d leg1 = in_plane(toward(apex, c1, axis1), gn);
        Eigen::Vector3d leg2 = in_plane(toward(apex, c2, axis2), gn);
        if (leg1.norm() < 1e-9 || leg2.norm() < 1e-9)
            throw std::runtime_error("weld_gusset: degenerate leg direction at the corner");
        leg1.normalize();
        leg2.normalize();

        Eigen::Vector3d p_a = apex;
        Eigen::Vector3d p_b = apex + leg1 * d1;
        Eigen::Vector3d p_c = apex + leg2 * d2;
        std::vector<Eigen::Vector3d> corners;
        if (gtype == "triangular") {
            corners = {p_a, p_b, p_c};
        } else {
            // Clip 70% of each side from the far corner. Returning
            // along either leg would retrace an edge of the plate.
            const Eigen::Vector3d outer_corner = p_b + leg2 * d2;
            const Eigen::Vector3d pb2 = outer_corner - leg2 * (d2 * 0.7);
            const Eigen::Vector3d pc2 = outer_corner - leg1 * (d1 * 0.7);
            corners = {p_a, p_b, pb2, pc2, p_c};
        }

        double loc_off = offset;
        if (location == "inner") loc_off -= thickness / 2.0;
        else if (location == "outer") loc_off += thickness / 2.0;

        plate = ::geom::weld_make_solid_plate(corners, gn, thickness, loc_off);
        if (plate.IsNull())
            throw std::runtime_error("weld_gusset: plate build failed");
    }

    if (!BRepCheck_Analyzer(plate).IsValid())
        throw std::runtime_error(type + ": produced an invalid plate");
    GProp_GProps gp;
    BRepGProp::VolumeProperties(plate, gp);
    if (!(gp.Mass() > 1e-9))
        throw std::runtime_error(type + ": produced an empty/degenerate plate");
    // The plate is a SEPARATE new body (members survive untouched).
    results[id] = SolidResult{plate};
    solid_order.push_back(id);
    st.ok = true;
}

void DocumentCompiler::build_surf_planar(const json& feat, const std::string& id, FeatureStatus& st) {
    std::vector<TopoDS_Face> faces = surf_profile_faces(feat);
    TopoDS_Shape sheet = faces.front();
    if (faces.size() > 1) {
        TopoDS_Compound panels;
        BRep_Builder builder;
        builder.MakeCompound(panels);
        for (const auto& face : faces) builder.Add(panels, face);
        sheet = panels;
    }
    results[id] = SolidResult{sheet};
    solid_order.push_back(id);
    body_kinds[id] = "surface";
    st.ok = true;
}

void DocumentCompiler::build_surf_extrude(const json& feat, const std::string& id, FeatureStatus& st) {
    std::vector<TopoDS_Face> faces = surf_profile_faces(feat);
    const std::string end = feat.value("end", std::string("blind"));
    const bool flip = feat.value("flip", false);
    const double depth = feat.contains("depth")
        ? num_or_expr(feat.at("depth"), env) : 10.0;
    // Direction = first profile face normal (flip negates). Sketch plane
    // normal is the exact analogue of build123d face.normal_at() here.
    Eigen::Vector3d normal = src_face_normal(faces.front());
    if (flip) normal = -normal;
    double amount = depth;
    bool mid = (end == "mid_plane");
    if (end == "through_all") {
        Bnd_Box bb;
        BRepBndLib::Add(faces.front(), bb);
        double x0, y0, z0, x1, y1, z1;
        bb.Get(x0, y0, z0, x1, y1, z1);
        double diag = std::sqrt((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0) +
                                (z1 - z0) * (z1 - z0));
        amount = 1.05 * std::max(diag, 1e-3) * 2.0;
    }
    if (!(amount > 0.0))
        throw std::runtime_error("surf_extrude: effective depth must be > 0");
    TopoDS_Shape shell = ::geom::surf_extrude_walls(faces, normal, amount, mid);
    if (shell.IsNull())
        throw std::runtime_error("surf_extrude: side-wall build failed");
    results[id] = SolidResult{shell};
    solid_order.push_back(id);
    body_kinds[id] = "surface";
    st.ok = true;
}

void DocumentCompiler::build_surf_revolve(const json& feat, const std::string& id, FeatureStatus& st) {
    std::vector<TopoDS_Face> faces = surf_profile_faces(feat);
    const Eigen::Vector3d axis_pt = req_vec3(feat, "axis_pt");
    const Eigen::Vector3d axis_dir = req_vec3(feat, "axis_dir");
    double angle_deg = feat.contains("angle")
        ? num_or_expr(feat.at("angle"), env) : 360.0;
    if (std::abs(angle_deg) < 1e-6)
        throw std::runtime_error("surf_revolve: angle must be non-zero");
    if (std::abs(angle_deg) > 360.0 + 1e-6)
        angle_deg = std::copysign(360.0, angle_deg);
    TopoDS_Shape shell = ::geom::surf_revolve_walls(
        faces, axis_pt, axis_dir, radians(std::abs(angle_deg)));
    if (shell.IsNull())
        throw std::runtime_error("surf_revolve: MakeRevol failed");
    results[id] = SolidResult{shell};
    solid_order.push_back(id);
    body_kinds[id] = "surface";
    st.ok = true;
}

void DocumentCompiler::build_surf_sweep(const json& feat, const std::string& id, FeatureStatus& st) {
    std::vector<TopoDS_Face> faces = surf_profile_faces(feat);
    auto pit = feat.find("path");
    if (pit == feat.end())
        throw std::runtime_error("surf_sweep: a 'path' ref is required");
    if (faces.empty())
        throw std::runtime_error("surf_sweep: profile sketch has no closed face");
    GProp_GProps pg;
    BRepGProp::SurfaceProperties(faces.front(), pg);
    TopoDS_Wire spine = sweep_wire(*pit, "path", pg.CentreOfMass());
    if (spine.IsNull())
        throw std::runtime_error("surf_sweep: path produced no wire");
    if (edge_ref(*pit))
        spine = start_closed_path_at(spine, pg.CentreOfMass(), 1e-4);
    TopoDS_Shape shell = ::geom::surf_sweep_walls(faces, spine);
    if (shell.IsNull())
        throw std::runtime_error("surf_sweep: build failed");
    results[id] = SolidResult{shell};
    solid_order.push_back(id);
    body_kinds[id] = "surface";
    st.ok = true;
}

void DocumentCompiler::build_surf_loft(const json& feat, const std::string& id, FeatureStatus& st) {
    auto sit = feat.find("sections");
    if (sit == feat.end() || !sit->is_array() || sit->size() < 2)
        throw std::runtime_error("surf_loft: needs >= 2 sections");
    std::vector<TopoDS_Wire> wires;
    for (const json& s : *sit) {
        const std::string sk = selector_owner_id(s);
        const auto faces = surf_profile_faces(json{{"profile", s}});
        if (faces.size() != 1)
            throw std::runtime_error("surf_loft: pick one region for section '" + sk + "'");
        TopoDS_Wire w = BRepTools::OuterWire(faces.front());
        if (w.IsNull())
            throw std::runtime_error("surf_loft: section '" + sk + "' has no wire");
        wires.push_back(w);
    }
    const bool ruled = feat.value("ruled", false);
    TopoDS_Shape shell = ::geom::surf_loft_shell(wires, ruled);
    if (shell.IsNull())
        throw std::runtime_error("surf_loft: ThruSections failed");
    results[id] = SolidResult{shell};
    solid_order.push_back(id);
    body_kinds[id] = "surface";
    st.ok = true;
}

void DocumentCompiler::build_surf_ruled(const json& feat, const std::string& id, FeatureStatus& st) {
    if (!feat.contains("edge_a") || !feat.contains("edge_b"))
        throw std::runtime_error("surf_ruled: edge_a and edge_b are required");
    TopoDS_Wire wa = surf_sketch_wire(feat.at("edge_a"), "edge_a");
    TopoDS_Wire wb = surf_sketch_wire(feat.at("edge_b"), "edge_b");
    TopoDS_Shape surf = ::geom::surf_ruled_surface(wa, wb);
    if (surf.IsNull())
        throw std::runtime_error("surf_ruled: could not form a sheet. "
                                 "Choose two distinct rails that do not cross.");
    results[id] = SolidResult{surf};
    solid_order.push_back(id);
    body_kinds[id] = "surface";
    st.ok = true;
}

void DocumentCompiler::build_surf_offset(const json& feat, const std::string& id, FeatureStatus& st) {
    const std::string body_id = body_ref(feat);
    if (body_id.empty())
        throw std::runtime_error("surf_offset: requires an existing body");
    const TopoDS_Shape& body = require_solid(results, body_id, "body");
    const double distance = feat.contains("distance")
        ? num_or_expr(feat.at("distance"), env) : 5.0;
    if (std::abs(distance) < 1e-9)
        throw std::runtime_error("surf_offset: distance must be non-zero");
    auto fit = feat.find("faces");
    if (fit == feat.end())
        throw std::runtime_error("surf_offset: refs.faces is required");
    chudware::doc::FacePicks picks =
        chudware::doc::resolve_face_picks(body, *fit, "faces");
    if (!picks.dangling.empty())
        throw std::runtime_error("surf_offset: face selector(s) dangling");
    if (picks.faces.empty())
        throw std::runtime_error("surf_offset: no faces resolved");
    TopoDS_Shape surf = ::geom::surf_offset_surface(picks.faces, distance);
    if (surf.IsNull())
        throw std::runtime_error("surf_offset: offset build failed");
    results[id] = SolidResult{surf};
    solid_order.push_back(id);
    body_kinds[id] = "surface";
    st.ok = true;
}

void DocumentCompiler::build_surface_patch(const json& feat, const std::string& id,
                                           const std::string& type, FeatureStatus& st) {
    // Boundary edges come from sketch region curve(s). For surf_fill the
    // ref slot is "edges"; for surf_boundary it is "dir1" (+ optional dir2).
    const std::string continuity = feat.value("continuity", std::string("g0"));
    const bool tangent = continuity == "g1" || continuity == "G1";
    if (!tangent && continuity != "g0" && continuity != "G0")
        throw std::runtime_error(type + ": continuity must be g0 or g1");
    std::vector<TopoDS_Edge> edges;
    std::vector<TopoDS_Face> supports;
    auto add_wire_edges = [&](const json& ref, const char* slot) {
        TopoDS_Face support;
        TopoDS_Wire w = surf_sketch_wire(ref, slot, tangent ? &support : nullptr);
        if (tangent) supports.push_back(support);
        for (TopExp_Explorer ex(w, TopAbs_EDGE); ex.More(); ex.Next())
            edges.push_back(TopoDS::Edge(ex.Current()));
    };
    if (type == "surf_fill") {
        auto eit = feat.find("edges");
        if (eit == feat.end() || !eit->is_array() || eit->empty())
            throw std::runtime_error("surf_fill: refs.edges is required");
        for (const json& s : *eit) add_wire_edges(s, "edges");
    } else {
        auto d1 = feat.find("dir1");
        if (d1 == feat.end())
            throw std::runtime_error("surf_boundary: refs.dir1 is required");
        if (d1->is_array()) { for (const json& s : *d1) add_wire_edges(s, "dir1"); }
        else add_wire_edges(*d1, "dir1");
        auto d2 = feat.find("dir2");
        if (d2 != feat.end()) {
            if (d2->is_array()) { for (const json& s : *d2) add_wire_edges(s, "dir2"); }
            else add_wire_edges(*d2, "dir2");
        }
    }
    TopoDS_Shape patch;
    try {
        patch = ::geom::surf_fill_patch(edges, tangent ? 1 : 0, supports);
    } catch (const Standard_Failure&) {
        // Report a selection error below.
    }
    if (patch.IsNull())
        throw std::runtime_error(type + ": choose one closed boundary without crossings or gaps." +
            (tangent ? " If the tangents are incompatible, use g0." : ""));
    results[id] = SolidResult{patch};
    solid_order.push_back(id);
    body_kinds[id] = "surface";
    st.ok = true;
}

void DocumentCompiler::build_surf_knit(const json& feat, const std::string& id, FeatureStatus& st) {
    auto sit = feat.find("surfaces");
    if (sit == feat.end() || !sit->is_array() || sit->size() < 2)
        throw std::runtime_error("surf_knit: needs >= 2 surface bodies");
    std::vector<TopoDS_Shape> inputs;
    std::set<std::string> consumed_ids;
    for (const json& s : *sit) {
        const std::string owner = live_surface_id(s, "surf_knit: surfaces");
        if (!consumed_ids.insert(owner).second) continue;
        inputs.push_back(require_solid(results, owner, "surfaces"));
    }
    if (inputs.size() < 2)
        throw std::runtime_error("surf_knit: pick at least two different surface bodies");
    // Sew tolerance: 1e-3 * combined bbox diagonal, clamped [1e-4, 0.1].
    Bnd_Box bb;
    for (const TopoDS_Shape& s : inputs) BRepBndLib::Add(s, bb);
    double tol = 1e-3;
    if (!bb.IsVoid()) {
        double x0, y0, z0, x1, y1, z1;
        bb.Get(x0, y0, z0, x1, y1, z1);
        double diag = std::sqrt((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0) +
                                (z1 - z0) * (z1 - z0));
        tol = std::max(1e-4, std::min(0.1, diag * 1e-3));
    }
    bool is_solid = false;
    TopoDS_Shape knit = ::geom::surf_knit_bodies(inputs, tol, is_solid);
    if (knit.IsNull())
        throw std::runtime_error("surf_knit: sewing failed");
    for (const std::string& cid : consumed_ids) consumed.insert(cid);
    results[id] = SolidResult{knit};
    solid_order.push_back(id);
    body_kinds[id] = is_solid ? "solid" : "surface";
    st.ok = true;
}

void DocumentCompiler::build_surf_delete_face(const json& feat, const std::string& id, FeatureStatus& st) {
    const std::string body_id = body_ref(feat);
    if (body_id.empty())
        throw std::runtime_error("surf_delete_face: requires an existing body");
    const TopoDS_Shape& body = require_solid(results, body_id, "body");
    auto fit = feat.find("faces");
    if (fit == feat.end())
        throw std::runtime_error("surf_delete_face: refs.faces is required");
    chudware::doc::FacePicks picks =
        chudware::doc::resolve_face_picks(body, *fit, "faces");
    if (!picks.dangling.empty())
        throw std::runtime_error("surf_delete_face: face selector(s) dangling");
    if (picks.faces.empty())
        throw std::runtime_error("surf_delete_face: no faces resolved");
    std::vector<Eigen::Vector3d> cents;
    for (const TopoDS_Face& f : picks.faces)
        cents.push_back(::geom::face_centroid(f));
    double tol = std::max(chudware::doc::bbox_diag(body), 1.0) * 1e-4;
    TopoDS_Shape shell = ::geom::surf_delete_faces(body, cents, tol);
    if (shell.IsNull())
        throw std::runtime_error("surf_delete_face: nothing left after delete");
    // REPLACE the solid with the opened shell (same body, now a surface).
    consumed.insert(body_id);
    source_of[id] = body_id;
    results[id] = SolidResult{shell};
    solid_order.push_back(id);
    body_kinds[id] = "surface";
    st.ok = true;
}

void DocumentCompiler::build_surf_untrim(const json& feat, const std::string& id, FeatureStatus& st) {
    // UNTRIM: recover the full underlying surface patch of each selected face,
    // dropping its trim wires (incl. inner holes), as a NEW surface body. The
    // source body is LEFT INTACT (untrim extracts geometry, it does not modify
    // the part) — so this is "give me the underlying surfaces of these faces".
    // (Bug S-1: surf_untrim was validator-accepted but had NO compiler, so it
    // always failed at build with "no compiler for feature type".)
    const std::string body_id = body_ref(feat);
    if (body_id.empty())
        throw std::runtime_error("surf_untrim: requires an existing body");
    const TopoDS_Shape& body = require_solid(results, body_id, "body");
    auto fit = feat.find("faces");
    if (fit == feat.end())
        throw std::runtime_error("surf_untrim: refs.faces is required");
    chudware::doc::FacePicks picks =
        chudware::doc::resolve_face_picks(body, *fit, "faces");
    if (!picks.dangling.empty())
        throw std::runtime_error("surf_untrim: face selector(s) dangling");
    if (picks.faces.empty())
        throw std::runtime_error("surf_untrim: no faces resolved");
    const double utol = std::max(chudware::doc::bbox_diag(body), 1.0) * 1e-6;
    BRep_Builder ubb;
    TopoDS_Compound ucomp;
    ubb.MakeCompound(ucomp);
    int un = 0;
    for (const TopoDS_Face& f : picks.faces) {
        Handle(Geom_Surface) surf = BRep_Tool::Surface(f);
        if (surf.IsNull()) continue;
        double umin, umax, vmin, vmax;
        BRepTools::UVBounds(f, umin, umax, vmin, vmax);
        if (!(umax > umin) || !(vmax > vmin)) continue;
        BRepBuilderAPI_MakeFace mk(surf, umin, umax, vmin, vmax, utol);
        if (!mk.IsDone()) continue;
        ubb.Add(ucomp, mk.Face());
        ++un;
    }
    if (un == 0)
        throw std::runtime_error(
            "surf_untrim: no face could be untrimmed (the underlying surface "
            "could not be rebuilt over its parameter bounds)");
    // One face -> commit the bare face; several -> the compound of patches.
    TopoDS_Shape uout = ucomp;
    if (un == 1) {
        TopExp_Explorer uex(ucomp, TopAbs_FACE);
        if (uex.More()) uout = uex.Current();
    }
    results[id] = SolidResult{uout};   // NEW body; source NOT consumed
    solid_order.push_back(id);
    body_kinds[id] = "surface";
    st.ok = true;
}

void DocumentCompiler::build_surf_trim(const json& feat, const std::string& id, FeatureStatus& st) {
    auto ssel = feat.find("surface");
    if (ssel == feat.end())
        throw std::runtime_error("surf_trim: refs.surface is required");
    const std::string surf_owner = live_surface_id(*ssel, "surf_trim: surface");
    const TopoDS_Shape& surface = require_solid(results, surf_owner, "surface");
    auto tit = feat.find("tool");
    if (tit == feat.end())
        throw std::runtime_error("surf_trim: refs.tool is required");
    TopoDS_Face tool_face;
    std::string tool_owner = selector_owner_id(*tit);
    auto tool = results.find(tool_owner);
    if (tool != results.end() && std::holds_alternative<SketchResult>(*tool->second)) {
        const auto faces = surf_profile_faces(json{{"profile", *tit}});
        if (faces.size() != 1)
            throw std::runtime_error("surf_trim: pick one region for the trim tool");
        tool_face = faces.front();
    } else if (tit->is_object() && tit->value("kind", "") == "face") {
        // An ownerless geometry pick can search the live bodies. A named
        // pick must never jump to a different, coincident panel.
        if (consumed.count(tool_owner)) {
            tool_owner = live_owner_of(tool_owner, false).second;
            if (tool_owner.empty())
                throw std::runtime_error("surf_trim: tool face no longer has a live body");
        }
        for (const std::string& cand : solid_order) {
            if (consumed.count(cand) || cand == surf_owner ||
                (!tool_owner.empty() && cand != tool_owner)) continue;
            const auto& shape = require_solid(results, cand, "tool");
            const auto picks = chudware::doc::resolve_face_picks(shape, *tit, "tool");
            if (picks.faces.size() == 1) { tool_face = picks.faces.front(); break; }
        }
    } else {
        tool_owner = live_surface_id(*tit, "surf_trim: tool");
        const auto& shape = require_solid(results, tool_owner, "tool");
        TopTools_IndexedMapOfShape faces;
        TopExp::MapShapes(shape, TopAbs_FACE, faces);
        if (faces.Extent() != 1)
            throw std::runtime_error("surf_trim: pick one face of the tool surface");
        tool_face = TopoDS::Face(faces(1));
    }
    if (tool_face.IsNull() || tool_owner == surf_owner)
        throw std::runtime_error("surf_trim: select a separate tool face");
    const std::string keep = feat.value("keep", std::string("both"));
    int split_count = 0;
    TopoDS_Shape trimmed =
        ::geom::surf_trim_surface(surface, tool_face, keep, split_count);
    if (trimmed.IsNull() || split_count == 0)
        throw std::runtime_error("surf_trim: tool did not divide the surface");
    consumed.insert(surf_owner);
    source_of[id] = surf_owner;
    results[id] = SolidResult{trimmed};
    solid_order.push_back(id);
    body_kinds[id] = "surface";
    st.ok = true;
}

void DocumentCompiler::build_surf_replace_face(const json& feat, const std::string& id, FeatureStatus& st) {
    // The modification target is the last SOLID body (a surface body in the
    // list is skipped — replace_face heals a solid, not a sheet).
    std::string body_id;
    if (feat.contains("body") && feat["body"].is_string()) {
        body_id = feat["body"].get<std::string>();
    } else {
        for (auto it = solid_order.rbegin(); it != solid_order.rend(); ++it) {
            if (consumed.count(*it)) continue;
            auto kit = body_kinds.find(*it);
            if (kit != body_kinds.end() && kit->second == "surface") continue;
            body_id = *it;
            break;
        }
    }
    if (body_id.empty())
        throw std::runtime_error("surf_replace_face: requires an existing solid");
    const TopoDS_Shape& solid = require_solid(results, body_id, "body");
    auto fit = feat.find("faces");
    if (fit == feat.end())
        throw std::runtime_error("surf_replace_face: refs.faces is required");
    chudware::doc::FacePicks picks =
        chudware::doc::resolve_face_picks(solid, *fit, "faces");
    if (picks.faces.empty())
        throw std::runtime_error("surf_replace_face: no target faces resolved");
    auto ssel = feat.find("surface");
    if (ssel == feat.end())
        throw std::runtime_error("surf_replace_face: refs.surface is required");
    // The replacement surface is a BODY selector (a whole surface body) or a
    // FACE selector (a single face on any running body). Resolve either.
    TopoDS_Shape replacement;
    const std::string surf_owner = selector_owner_id(*ssel);
    if (!surf_owner.empty() && results.count(surf_owner) &&
        std::holds_alternative<SolidResult>(*results.at(surf_owner)) &&
        surf_owner != body_id) {
        replacement = std::get<SolidResult>(*results.at(surf_owner)).shape;
    } else if (ssel->is_object() &&
               ssel->value("kind", std::string()) == "face") {
        for (const std::string& cand : solid_order) {
            if (cand == body_id || consumed.count(cand)) continue;
            if (!std::holds_alternative<SolidResult>(*results.at(cand))) continue;
            const TopoDS_Shape& cb = std::get<SolidResult>(*results.at(cand)).shape;
            if (cb.IsNull()) continue;
            chudware::doc::FacePicks rp =
                chudware::doc::resolve_face_picks(cb, *ssel, "surface");
            if (!rp.faces.empty()) { replacement = rp.faces.front(); break; }
        }
    }
    if (replacement.IsNull())
        throw std::runtime_error("surf_replace_face: replacement surface did not resolve");
    std::vector<Eigen::Vector3d> cents;
    for (const TopoDS_Face& f : picks.faces)
        cents.push_back(::geom::face_centroid(f));
    TopoDS_Shape healed =
        ::geom::surf_replace_face_solid(solid, cents, replacement,
                                        chudware::doc::bbox_diag(solid));
    if (healed.IsNull())
        throw std::runtime_error("surf_replace_face: could not heal a solid");
    consumed.insert(body_id);
    source_of[id] = body_id;
    results[id] = SolidResult{healed};
    solid_order.push_back(id);
    body_kinds[id] = "solid";
    st.ok = true;
}

void DocumentCompiler::build_surf_thicken(const json& feat, const std::string& id, FeatureStatus& st) {
    auto ssel = feat.find("surface");
    if (ssel == feat.end())
        throw std::runtime_error("surf_thicken: refs.surface is required");
    const std::string surf_owner = live_surface_id(*ssel, "surf_thicken: surface");
    const TopoDS_Shape& surface = require_solid(results, surf_owner, "surface");
    const double thickness = feat.contains("thickness")
        ? num_or_expr(feat.at("thickness"), env) : 2.0;
    if (!(thickness > 0.0))
        throw std::runtime_error("surf_thicken: thickness must be > 0");
    const std::string side = feat.value("side", std::string("one"));
    const bool flip = feat.value("flip", false);
    TopoDS_Shape solid =
        ::geom::surf_thicken_solid(surface, thickness, side, flip);
    if (solid.IsNull())
        throw std::runtime_error("surf_thicken: thickening failed");
    // The solid REPLACES the consumed surface body.
    consumed.insert(surf_owner);
    source_of[id] = surf_owner;
    results[id] = SolidResult{solid};
    solid_order.push_back(id);
    body_kinds[id] = "solid";
    st.ok = true;
}

}  // namespace chudware::doc::document_detail

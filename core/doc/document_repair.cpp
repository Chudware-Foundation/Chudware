// Topology refinement and repair.

#include "doc/document.h"
#include "doc/document_internal.h"

#include "doc/picks.h"
#include "doc/selectors.h"
#include "doc/session.h"
#include "geom/booleans.h"
#include "geom/dress.h"
#include "geom/op_history.h"
#include "geom/transform.h"

#include <BOPAlgo_MakerVolume.hxx>
#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepBuilderAPI_MakeSolid.hxx>
#include <BRepBuilderAPI_Sewing.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepCheck_ListOfStatus.hxx>
#include <BRepCheck_Result.hxx>
#include <BRepCheck_Status.hxx>
#include <BRepClass3d.hxx>
#include <BRepGProp.hxx>
#include <BRepLib.hxx>
#include <BRepTools_History.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <Eigen/Dense>
#include <GProp_GProps.hxx>
#include <Precision.hxx>
#include <ShapeFix_Shape.hxx>
#include <ShapeFix_Solid.hxx>
#include <ShapeFix_Wireframe.hxx>
#include <ShapeUpgrade_UnifySameDomain.hxx>
#include <Standard_Failure.hxx>
#include <TopAbs.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListIteratorOfListOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Iterator.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Shell.hxx>
#include <TopoDS_Solid.hxx>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <exception>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace chudware::doc::document_detail {

// The `heal` feature's evidence: every distinct non-OK BRepCheck status name on a shape,
// so the recorded op result can say WHAT was wrong before and what (if anything) survived
// the ShapeFix pass. The numeric enum is useless to a reading agent — the live defect that
// motivated the op reported `bad_orientation_of_subshape`, and that string is the whole
// diagnosis — so unnamed statuses fall back to "brep_check_<n>" rather than being dropped.
// Deliberately duplicated in spirit (not code) by session_evaluate.cpp::health_status_text, which is
// a file-local static there and covers only the orientation subset eval_solid_health needs.
static const char* heal_status_name(BRepCheck_Status st) {
    switch (st) {
        case BRepCheck_NoError:                     return nullptr;
        case BRepCheck_InvalidPointOnCurve:         return "invalid_point_on_curve";
        case BRepCheck_InvalidPointOnCurveOnSurface: return "invalid_point_on_curve_on_surface";
        case BRepCheck_InvalidPointOnSurface:       return "invalid_point_on_surface";
        case BRepCheck_No3DCurve:                   return "no_3d_curve";
        case BRepCheck_Multiple3DCurve:             return "multiple_3d_curve";
        case BRepCheck_Invalid3DCurve:              return "invalid_3d_curve";
        case BRepCheck_NoCurveOnSurface:            return "no_curve_on_surface";
        case BRepCheck_InvalidCurveOnSurface:       return "invalid_curve_on_surface";
        case BRepCheck_InvalidCurveOnClosedSurface: return "invalid_curve_on_closed_surface";
        case BRepCheck_InvalidSameRangeFlag:        return "invalid_same_range_flag";
        case BRepCheck_InvalidSameParameterFlag:    return "invalid_same_parameter_flag";
        case BRepCheck_InvalidDegeneratedFlag:      return "invalid_degenerated_flag";
        case BRepCheck_FreeEdge:                    return "free_edge";
        case BRepCheck_InvalidMultiConnexity:       return "invalid_multi_connexity";
        case BRepCheck_InvalidRange:                return "invalid_range";
        case BRepCheck_EmptyWire:                   return "empty_wire";
        case BRepCheck_RedundantEdge:               return "redundant_edge";
        case BRepCheck_SelfIntersectingWire:        return "self_intersecting_wire";
        case BRepCheck_NoSurface:                   return "no_surface";
        case BRepCheck_InvalidWire:                 return "invalid_wire";
        case BRepCheck_RedundantWire:               return "redundant_wire";
        case BRepCheck_IntersectingWires:           return "intersecting_wires";
        case BRepCheck_InvalidImbricationOfWires:   return "invalid_imbrication_of_wires";
        case BRepCheck_EmptyShell:                  return "empty_shell";
        case BRepCheck_RedundantFace:               return "redundant_face";
        case BRepCheck_UnorientableShape:           return "unorientable_shape";
        case BRepCheck_NotClosed:                   return "not_closed";
        case BRepCheck_NotConnected:                return "not_connected";
        case BRepCheck_SubshapeNotInShape:          return "subshape_not_in_shape";
        case BRepCheck_BadOrientation:              return "bad_orientation";
        case BRepCheck_BadOrientationOfSubshape:    return "bad_orientation_of_subshape";
        case BRepCheck_InvalidPolygonOnTriangulation:
            return "invalid_polygon_on_triangulation";
        case BRepCheck_InvalidToleranceValue:       return "invalid_tolerance_value";
        case BRepCheck_EnclosedRegion:              return "enclosed_region";
        case BRepCheck_CheckFail:                   return "check_fail";
        default:                                    return nullptr;
    }
}

// Distinct BRepCheck issue names on `shape`, in first-seen order (deterministic across
// rebuilds). Empty for a valid shape. Never throws — a kernel failure inside the analyzer
// is reported as the single issue "check_fail", because "heal found nothing wrong" and
// "the checker itself blew up" must not read the same.
std::vector<std::string> heal_brep_issues(const TopoDS_Shape& shape) {
    std::vector<std::string> out;
    if (shape.IsNull()) return out;
    auto note = [&out](const char* name, int raw) {
        std::string s = name ? std::string(name)
                             : ("brep_check_" + std::to_string(raw));
        if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(std::move(s));
    };
    try {
        BRepCheck_Analyzer analyzer(shape);
        if (analyzer.IsValid()) return out;
        // Walk every sub-shape the analyzer holds a result for, not just the root: a
        // reversed face inside an otherwise-fine shell reports on the SHELL, and the root
        // solid's own status list is empty.
        TopTools_IndexedMapOfShape all;
        TopExp::MapShapes(shape, all);
        std::vector<TopoDS_Shape> targets;
        targets.push_back(shape);
        for (int i = 1; i <= all.Extent(); ++i) targets.push_back(all.FindKey(i));
        for (const TopoDS_Shape& sub : targets) {
            // Result() raises on a sub-shape the analyzer never recorded, so one bad
            // lookup must not discard the findings already collected.
            try {
                const Handle(BRepCheck_Result)& res = analyzer.Result(sub);
                if (res.IsNull()) continue;
                // Two distinct status lists per result, and the interesting ones live in
                // the SECOND. `Status()` holds defects of the sub-shape in isolation;
                // defects of the sub-shape IN A CONTEXT — which is where a shell's
                // `bad_orientation_of_subshape` inside its solid is filed — are only
                // reachable through the context iterator. Reading `Status()` alone
                // reported the motivating live defect as an unhelpful "check_fail".
                for (BRepCheck_ListOfStatus::Iterator it(res->Status()); it.More(); it.Next())
                    if (it.Value() != BRepCheck_NoError)
                        note(heal_status_name(it.Value()), static_cast<int>(it.Value()));
                for (res->InitContextIterator(); res->MoreShapeInContext();
                     res->NextShapeInContext()) {
                    for (BRepCheck_ListOfStatus::Iterator it(res->StatusOnShape());
                         it.More(); it.Next())
                        if (it.Value() != BRepCheck_NoError)
                            note(heal_status_name(it.Value()), static_cast<int>(it.Value()));
                }
            } catch (const Standard_Failure&) {
                continue;
            }
        }
        // The analyzer said INVALID, so an empty list would be a lie about what it found.
        if (out.empty()) note("check_fail", static_cast<int>(BRepCheck_CheckFail));
    } catch (const Standard_Failure&) {
        out.clear();
        note("check_fail", static_cast<int>(BRepCheck_CheckFail));
    }
    return out;
}

// Enclosed volume of a shape, 0.0 for anything without a solid (an open shell body).
double heal_volume(const TopoDS_Shape& shape) {
    if (shape.IsNull()) return 0.0;
    try {
        GProp_GProps props;
        BRepGProp::VolumeProperties(shape, props);
        return props.Mass();
    } catch (const Standard_Failure&) {
        return 0.0;
    }
}

// Drop the sliver voids a boolean can leave inside a solid: inner shells enclosing less than
// kSliverVoidMm3. A 504-op palm carried four (1e-6 to 3e-3 mm^3) from earlier sweeps, and
// every later cut on it came back as those slivers alone (3 solids of ~0 volume), which
// UnifySameDomain then ran out of memory on. Returns the shape unchanged when it has none;
// `removed` gets the count and `removed_mm3` their total volume.
constexpr double kSliverVoidMm3 = 1e-2;
TopoDS_Shape drop_sliver_voids(const TopoDS_Shape& shape, int& removed, double& removed_mm3) {
    removed = 0;
    removed_mm3 = 0.0;
    if (shape.IsNull()) return shape;
    bool any = false;
    for (TopExp_Explorer sx(shape, TopAbs_SOLID); sx.More() && !any; sx.Next()) {
        int shells = 0;
        for (TopExp_Explorer hx(sx.Current(), TopAbs_SHELL); hx.More() && shells < 2; hx.Next())
            ++shells;
        any = shells > 1;
    }
    if (!any) return shape;
    BRep_Builder builder;
    TopoDS_Compound rebuilt;
    builder.MakeCompound(rebuilt);
    int solids = 0;
    TopoDS_Shape only;
    for (TopExp_Explorer sx(shape, TopAbs_SOLID); sx.More(); sx.Next()) {
        const TopoDS_Solid solid = TopoDS::Solid(sx.Current());
        const TopoDS_Shell outer = BRepClass3d::OuterShell(solid);
        TopoDS_Solid kept;
        builder.MakeSolid(kept);
        bool dropped = false;
        for (TopoDS_Iterator it(solid); it.More(); it.Next()) {
            if (it.Value().ShapeType() == TopAbs_SHELL && !outer.IsNull() &&
                !it.Value().IsSame(outer)) {
                TopoDS_Solid alone;
                builder.MakeSolid(alone);
                builder.Add(alone, it.Value());
                GProp_GProps g;
                BRepGProp::VolumeProperties(alone, g);
                if (std::abs(g.Mass()) < kSliverVoidMm3) {
                    ++removed;
                    removed_mm3 += std::abs(g.Mass());
                    dropped = true;
                    continue;
                }
            }
            builder.Add(kept, it.Value());
        }
        const TopoDS_Shape piece = dropped ? TopoDS_Shape(kept) : TopoDS_Shape(solid);
        builder.Add(rebuilt, piece);
        only = piece;
        ++solids;
    }
    if (!removed) return shape;
    // A lone solid stays a solid; anything else (a compound of several) stays a compound.
    return solids == 1 && shape.ShapeType() == TopAbs_SOLID ? only : TopoDS_Shape(rebuilt);
}

// Total surface area of a shape. Unlike the volume integral this is INDEPENDENT of
// face orientation, which makes it the only trustworthy "did the heal rebuild
// geometry?" witness on a body whose orientation flags are the defect.
static double heal_area(const TopoDS_Shape& shape) {
    if (shape.IsNull()) return 0.0;
    try {
        GProp_GProps props;
        BRepGProp::SurfaceProperties(shape, props);
        return props.Mass();
    } catch (const Standard_Failure&) {
        return 0.0;
    }
}

// Axis-aligned bounds as [minx,miny,minz,maxx,maxy,maxz]; all zeros for a null/void
// shape. The envelope is what proves a repair did not MOVE the part.
static std::array<double, 6> heal_bbox(const TopoDS_Shape& shape) {
    std::array<double, 6> out{0, 0, 0, 0, 0, 0};
    if (shape.IsNull()) return out;
    try {
        Bnd_Box box;
        BRepBndLib::Add(shape, box);
        if (box.IsVoid()) return out;
        box.Get(out[0], out[1], out[2], out[3], out[4], out[5]);
    } catch (const Standard_Failure&) {
    }
    return out;
}

// Number of edges whose two adjacent faces traverse them in the SAME direction.
//
// This is exactly the test BRepCheck_Shell::Orientation applies to a shell inside a
// solid, and therefore exactly what `bad_orientation_of_subshape` means: a closed
// orientable shell must present every non-degenerate edge twice, once forward and
// once reversed. 0 for a sound body (verified against MakeBox/MakeCylinder and a
// boolean-cut tube); the live rover spine arrived with 144 of its 344 edges bad.
// Reported alongside the issue names because "one issue kind" hides whether a repair
// went from 144 bad edges to 68 or to 0.
static int heal_bad_edge_count(const TopoDS_Shape& shape) {
    if (shape.IsNull()) return 0;
    try {
        TopTools_IndexedMapOfShape emap;
        TopExp::MapShapes(shape, TopAbs_EDGE, emap);
        // Per edge index: the traversal orientations it takes across all faces.
        std::vector<std::array<TopAbs_Orientation, 2>> seen(
            static_cast<std::size_t>(emap.Extent()) + 1,
            {TopAbs_INTERNAL, TopAbs_INTERNAL});
        std::vector<int> uses(static_cast<std::size_t>(emap.Extent()) + 1, 0);
        for (TopExp_Explorer fe(shape, TopAbs_FACE); fe.More(); fe.Next()) {
            // TopExp_Explorer composes parent orientations, so Orientation() already
            // IS the sense in which the oriented face traverses the edge.
            for (TopExp_Explorer ee(fe.Current(), TopAbs_EDGE); ee.More(); ee.Next()) {
                const int i = emap.FindIndex(ee.Current());
                if (i < 1) continue;
                const std::size_t k = static_cast<std::size_t>(i);
                if (uses[k] < 2) seen[k][uses[k]] = ee.Current().Orientation();
                ++uses[k];
            }
        }
        int bad = 0;
        for (int i = 1; i <= emap.Extent(); ++i) {
            const std::size_t k = static_cast<std::size_t>(i);
            if (uses[k] != 2 || seen[k][0] != seen[k][1]) continue;
            if (BRep_Tool::Degenerated(TopoDS::Edge(emap.FindKey(i)))) continue;
            ++bad;
        }
        return bad;
    } catch (const Standard_Failure&) {
        return 0;
    }
}

// Wrap closed shells as a solid, orienting each shell OUTWARD (positive enclosed
// volume) first. BRepLib::OrientClosedSolid only flips the SOLID, which leaves the
// shell's own flag — and therefore BRepCheck's shell-in-solid verdict — untouched;
// reversing the shell is what actually fixes an inside-out body.
static TopoDS_Shape heal_solid_from_shells(const TopoDS_Shape& shape) {
    BRepBuilderAPI_MakeSolid mk;
    int n = 0;
    for (TopExp_Explorer se(shape, TopAbs_SHELL); se.More(); se.Next()) {
        TopoDS_Shell shell = TopoDS::Shell(se.Current());
        GProp_GProps props;
        BRepGProp::VolumeProperties(shell, props);
        if (props.Mass() < 0.0) shell.Reverse();
        mk.Add(shell);
        ++n;
    }
    if (n == 0 || !mk.IsDone()) return TopoDS_Shape();
    TopoDS_Solid solid = mk.Solid();
    try {
        BRepLib::OrientClosedSolid(solid);
    } catch (const Standard_Failure&) {
    }
    return solid;
}

// Flood-fill the face-orientation graph of every shell: two faces sharing an edge
// must traverse it in opposite senses, so flipping one face flips that constraint.
// Returns the re-oriented shape and reports how many faces were flipped and how many
// constraints could NOT be satisfied (`conflicts` > 0 means the input's edge sharing
// is self-contradictory — flag repair alone cannot fix it, and rebuild_solid is the
// next escalation). Purely topological: no surface is rebuilt, so areas and analytic
// surface types are preserved exactly.
static TopoDS_Shape heal_flood_orientation(const TopoDS_Shape& shape, int& flipped,
                                    int& conflicts) {
    flipped = 0;
    conflicts = 0;
    std::vector<TopoDS_Shape> faces;
    for (TopExp_Explorer fe(shape, TopAbs_FACE); fe.More(); fe.Next())
        faces.push_back(fe.Current());
    const int nf = static_cast<int>(faces.size());
    if (nf == 0) return shape;

    TopTools_IndexedMapOfShape emap;
    TopExp::MapShapes(shape, TopAbs_EDGE, emap);
    // Per edge: the (face, +1 forward / -1 reversed) uses, capped at two.
    struct Use { int face = -1; int sense = 0; };
    std::vector<std::array<Use, 2>> uses(static_cast<std::size_t>(emap.Extent()) + 1);
    std::vector<int> count(static_cast<std::size_t>(emap.Extent()) + 1, 0);
    for (int i = 0; i < nf; ++i)
        for (TopExp_Explorer ee(faces[i], TopAbs_EDGE); ee.More(); ee.Next()) {
            const int e = emap.FindIndex(ee.Current());
            if (e < 1) continue;
            if (BRep_Tool::Degenerated(TopoDS::Edge(emap.FindKey(e)))) continue;
            const std::size_t k = static_cast<std::size_t>(e);
            if (count[k] < 2)
                uses[k][count[k]] = Use{i, ee.Current().Orientation() == TopAbs_FORWARD
                                                ? 1 : -1};
            ++count[k];
        }
    // flip[a] * flip[b] == need  for every manifold edge shared by two DISTINCT faces.
    // A seam edge (same face twice) carries no constraint between faces.
    std::vector<std::vector<std::pair<int, int>>> adj(static_cast<std::size_t>(nf));
    for (int e = 1; e <= emap.Extent(); ++e) {
        const std::size_t k = static_cast<std::size_t>(e);
        if (count[k] != 2) continue;
        const Use& a = uses[k][0];
        const Use& b = uses[k][1];
        if (a.face == b.face) continue;
        const int need = -a.sense * b.sense;
        adj[static_cast<std::size_t>(a.face)].push_back({b.face, need});
        adj[static_cast<std::size_t>(b.face)].push_back({a.face, need});
    }

    std::vector<int> flip(static_cast<std::size_t>(nf), 0);
    std::vector<int> queue;
    for (int s = 0; s < nf; ++s) {
        if (flip[static_cast<std::size_t>(s)] != 0) continue;
        flip[static_cast<std::size_t>(s)] = 1;
        queue.clear();
        queue.push_back(s);
        for (std::size_t qi = 0; qi < queue.size(); ++qi) {
            const int u = queue[qi];
            for (const auto& [v, need] : adj[static_cast<std::size_t>(u)]) {
                const int want = need * flip[static_cast<std::size_t>(u)];
                int& fv = flip[static_cast<std::size_t>(v)];
                if (fv == 0) {
                    fv = want;
                    queue.push_back(v);
                } else if (fv != want) {
                    ++conflicts;
                }
            }
        }
    }
    conflicts /= 2;  // every unsatisfiable constraint is met from both ends

    // Rebuild each shell with the flood-filled orientations, then re-wrap as a solid.
    BRep_Builder bb;
    TopoDS_Compound comp;
    bb.MakeCompound(comp);
    int fi = 0;
    int shells = 0;
    for (TopExp_Explorer se(shape, TopAbs_SHELL); se.More(); se.Next()) {
        TopoDS_Shell out;
        bb.MakeShell(out);
        for (TopExp_Explorer fe(se.Current(), TopAbs_FACE); fe.More(); fe.Next(), ++fi) {
            const bool rev = flip[static_cast<std::size_t>(fi)] < 0;
            if (rev) ++flipped;
            bb.Add(out, rev ? faces[static_cast<std::size_t>(fi)].Reversed()
                            : faces[static_cast<std::size_t>(fi)]);
        }
        out.Closed(BRep_Tool::IsClosed(out));
        bb.Add(comp, out);
        ++shells;
    }
    if (shells == 0) return shape;
    const TopoDS_Shape solid = heal_solid_from_shells(comp);
    return solid.IsNull() ? TopoDS_Shape(comp) : solid;
}

// Re-derive the solid from its FACES with BOPAlgo_MakerVolume: the faces are
// intersected against each other and every enclosed cell is rebuilt with a
// geometrically-derived orientation, so a body whose stored flags are
// self-contradictory (see heal_flood_orientation's `conflicts`) is recovered.
// Self-intersecting input splits into several cells; the principal (largest) lump is
// the body and the rest are the artefacts the intersection exposed — both are
// reported so the caller judges the loss instead of trusting it.
//
// `fuzzy` (mm, <= 0 = OCCT's own tolerance) is the intersection's merge distance and it
// decides whether the result is MESHABLE. At the default tolerance every pair of
// near-coincident faces in the input yields its own intersection line, so the rebuild
// hands back razor strips: body 47 came out valid but carrying two crescent faces
// 0.011 mm wide, and polymesh refused the whole fill ("CAD face 5 has no aligned
// delivered boundary patch", the quoted distance being exactly that width) at h=8 mm and
// again at 4.8 — no element size resolves an 11 micron strip. At fuzzy 0.05 mm the same
// faces merge during the intersection and the strips are never created.
static TopoDS_Shape heal_rebuild_solid(const TopoDS_Shape& shape, int& lumps,
                                double& kept_volume, double& discarded_volume,
                                double fuzzy) {
    lumps = 0;
    kept_volume = 0.0;
    discarded_volume = 0.0;
    TopTools_ListOfShape args;
    for (TopExp_Explorer fe(shape, TopAbs_FACE); fe.More(); fe.Next())
        args.Append(fe.Current());
    if (args.IsEmpty()) return TopoDS_Shape();
    BOPAlgo_MakerVolume mv;
    mv.SetArguments(args);
    mv.SetIntersect(Standard_True);
    mv.SetAvoidInternalShapes(Standard_True);
    if (fuzzy > 0.0) mv.SetFuzzyValue(fuzzy);
    mv.Perform();
    if (mv.HasErrors()) return TopoDS_Shape();
    const TopoDS_Shape cells = mv.Shape();
    if (cells.IsNull()) return TopoDS_Shape();

    TopoDS_Shape best;
    double total = 0.0;
    for (TopExp_Explorer se(cells, TopAbs_SOLID); se.More(); se.Next()) {
        const double v = heal_volume(se.Current());
        total += v;
        ++lumps;
        if (best.IsNull() || v > kept_volume) {
            kept_volume = v;
            best = se.Current();
        }
    }
    if (best.IsNull()) return TopoDS_Shape();
    discarded_volume = total - kept_volume;
    return best;
}

// The width of the NARROWEST face of a shape (mm): min over faces of 2*area/perimeter,
// the mean width of a strip. A rebuild can hand back a perfectly valid solid carrying a
// face 0.011 mm across, which no volume mesher can resolve at any element size — the
// number that predicts that is this one, so `heal` reports it instead of leaving the
// caller to discover it in a mesher refusal.
static double heal_narrowest_face(const TopoDS_Shape& shape) {
    double narrowest = 0.0;
    if (shape.IsNull()) return narrowest;
    try {
        for (TopExp_Explorer fe(shape, TopAbs_FACE); fe.More(); fe.Next()) {
            GProp_GProps ap;
            BRepGProp::SurfaceProperties(fe.Current(), ap);
            double perimeter = 0.0;
            for (TopExp_Explorer ee(fe.Current(), TopAbs_EDGE); ee.More(); ee.Next()) {
                GProp_GProps lp;
                BRepGProp::LinearProperties(ee.Current(), lp);
                perimeter += lp.Mass();
            }
            if (!(perimeter > 1e-12)) continue;
            const double width = 2.0 * ap.Mass() / perimeter;
            if (narrowest <= 0.0 || width < narrowest) narrowest = width;
        }
    } catch (const Standard_Failure&) {
    }
    return narrowest;
}

// Keep the copy and unifier histories local as well as recording them for owner
// attribution. A disappeared seam is allowed; a referenced seam is not.
struct RefineTopology {
    TopTools_IndexedMapOfShape before, after;
    std::vector<std::vector<int>> images;
    std::vector<int> predecessors;
};

static RefineTopology refine_topology(const TopoDS_Shape& before, const TopoDS_Shape& after,
                              TopAbs_ShapeEnum kind,
                              const std::vector<Handle(BRepTools_History)>& histories) {
    RefineTopology map;
    TopExp::MapShapes(before, kind, map.before);
    TopExp::MapShapes(after, kind, map.after);
    map.images.resize(static_cast<std::size_t>(map.before.Extent()) + 1);
    map.predecessors.resize(static_cast<std::size_t>(map.after.Extent()) + 1, 0);
    for (int i = 1; i <= map.before.Extent(); ++i) {
        TopTools_ListOfShape images;
        ::geom::op_history_images(map.before.FindKey(i), histories, images);
        for (TopTools_ListIteratorOfListOfShape it(images); it.More(); it.Next()) {
            const int j = map.after.FindIndex(it.Value());
            if (j == 0) continue;
            auto& row = map.images[static_cast<std::size_t>(i)];
            if (std::find(row.begin(), row.end(), j) == row.end()) {
                row.push_back(j);
                ++map.predecessors[static_cast<std::size_t>(j)];
            }
        }
    }
    return map;
}

static bool refine_one_to_one(const RefineTopology& map) {
    if (map.before.Extent() != map.after.Extent()) return false;
    for (int i = 1; i <= map.before.Extent(); ++i) {
        const auto& row = map.images[static_cast<std::size_t>(i)];
        if (row.size() != 1 || map.predecessors[static_cast<std::size_t>(row[0])] != 1)
            return false;
    }
    return true;
}

// Exact persisted fingerprints, not the normal fuzzy selector fallback. An exact
// output-only match can have been authored after refine; a pre-refine match must
// retain a unique one-to-one history image.
static std::vector<int> refine_fingerprint_matches(const TopoDS_Shape& shape,
                                            const RefineTopology& topology,
                                            const json& selector, bool output) {
    std::vector<int> found;
    if (!selector.is_object() || !selector.contains("sid") ||
        !selector["sid"].is_string() || !selector.contains("centroid") ||
        !selector.contains("kind") || !selector["kind"].is_string()) return found;
    const std::string kind = selector["kind"].get<std::string>();
    auto matches = [&](const json& candidate) {
        for (const char* key : {"kind", "sid", "surf", "centroid", "axis", "area_or_len",
                                "normal", "side", "concavity", "radius"}) {
            if (selector.contains(key) &&
                (!candidate.contains(key) || selector.at(key) != candidate.at(key)))
                return false;
        }
        return true;
    };
    if (kind == "face") {
        const auto inventory = face_sid_inventory(shape);
        const auto it = inventory.find(selector["sid"].get<std::string>());
        if (it != inventory.end())
            for (const auto& item : it->second)
                if (matches(item.second)) found.push_back(static_cast<int>(item.first));
    } else {
        const auto& shapes = output ? topology.after : topology.before;
        PickCache picks;
        for (int i = 1; i <= shapes.Extent(); ++i) {
            const json candidate = make_pick_selector(shape, kind, i, std::nullopt, &picks);
            if (candidate.is_object() && matches(candidate)) found.push_back(i);
        }
    }
    return found;
}

static bool refine_preserves_fingerprint(const TopoDS_Shape& before, const TopoDS_Shape& after,
                                  const RefineTopology& topology, const json& selector) {
    const auto old_matches = refine_fingerprint_matches(before, topology, selector, false);
    const auto new_matches = refine_fingerprint_matches(after, topology, selector, true);
    if (old_matches.size() > 1 || new_matches.size() != 1) return false;
    if (old_matches.empty()) return true;
    const auto& images = topology.images[static_cast<std::size_t>(old_matches[0])];
    return images.size() == 1 && images[0] == new_matches[0] &&
           topology.predecessors[static_cast<std::size_t>(images[0])] == 1;
}

static bool refine_preserves_query(const TopoDS_Shape& before, const TopoDS_Shape& after,
                            const RefineTopology& faces, const RefineTopology& edges,
                            const json& query) {
    const QueryPicks old_picks = resolve_geom_query(before, query);
    const QueryPicks new_picks = resolve_geom_query(after, query);
    if (!old_picks.error.empty() || !new_picks.error.empty()) return false;
    // resolve_geom_query defaults absent/null/empty "of" to faces and matches
    // the domain case-insensitively. Select the history map the same way.
    std::string of = query.contains("of") && query["of"].is_string()
                         ? query["of"].get<std::string>() : std::string();
    std::transform(of.begin(), of.end(), of.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const bool want_faces = of.empty() || of == "face";
    const RefineTopology& topology = want_faces ? faces : edges;
    std::vector<int> old_indices, new_indices;
    if (want_faces) {
        for (const auto& s : old_picks.faces) old_indices.push_back(topology.before.FindIndex(s));
        for (const auto& s : new_picks.faces) new_indices.push_back(topology.after.FindIndex(s));
    } else {
        for (const auto& s : old_picks.edges) old_indices.push_back(topology.before.FindIndex(s));
        for (const auto& s : new_picks.edges) new_indices.push_back(topology.after.FindIndex(s));
    }
    if (old_indices.empty() || old_indices.size() != new_indices.size()) return false;
    // Preserve order too: single-ref slots consume the first query match.
    for (std::size_t i = 0; i < old_indices.size(); ++i) {
        if (old_indices[i] <= 0 || new_indices[i] <= 0) return false;
        const auto& images = topology.images[static_cast<std::size_t>(old_indices[i])];
        if (images.size() != 1 || images[0] != new_indices[i] ||
            topology.predecessors[static_cast<std::size_t>(images[0])] != 1) return false;
    }
    return true;
}

static bool refine_references_safe(const json& value, const TopoDS_Shape& before,
                            const TopoDS_Shape& after, const RefineTopology& faces,
                            const RefineTopology& edges, const RefineTopology& vertices) {
    if (value.is_array()) {
        for (const auto& item : value)
            if (!refine_references_safe(item, before, after, faces, edges, vertices)) return false;
    } else if (value.is_object()) {
        const std::string kind = value.contains("kind") && value["kind"].is_string()
                                     ? value["kind"].get<std::string>() : std::string();
        // Convert Entities wraps the actual selector in source.kind + selector.
        // Its consumer supplies the wrapper's kind when the selector omits it.
        if ((kind == "face" || kind == "edge" || kind == "vertex") &&
            value.contains("selector")) {
            if (!value["selector"].is_object()) return false;
            json selector = value["selector"];
            if (!selector.contains("kind") && !is_geom_query(selector)) selector["kind"] = kind;
            if (!selector.contains("kind") || !selector["kind"].is_string() ||
                selector["kind"] != kind) return false;
            // Associative refresh resolves the nested selector as a fingerprint,
            // even when it also contains query-readback fields such as "of".
            const RefineTopology& map = kind == "face" ? faces : kind == "edge" ? edges : vertices;
            return refine_preserves_fingerprint(before, after, map, selector);
        }
        // The recursive scan also visits non-selector metadata. A non-string kind
        // is harmless there, but an "of" object with such a kind cannot be a
        // query the consumer can resolve.
        if (value.contains("kind") && !value["kind"].is_string()) {
            if (value.contains("of")) return false;
        } else if (is_geom_query(value)) {
            return refine_preserves_query(before, after, faces, edges, value);
        }
        if (kind == "face" || kind == "edge" || kind == "vertex") {
            const RefineTopology& map = kind == "face" ? faces : kind == "edge" ? edges : vertices;
            return refine_preserves_fingerprint(before, after, map, value);
        }
        for (auto it = value.begin(); it != value.end(); ++it) {
            if ((it.key() == "edge_index" || it.key() == "edge_indices" ||
                 it.key() == "face_index" || it.key() == "face_indices" ||
                 it.key() == "vertex_index" || it.key() == "vertex_indices") &&
                !it.value().is_null()) return false;
            if (!refine_references_safe(it.value(), before, after, faces, edges, vertices))
                return false;
        }
    }
    return true;
}

void DocumentCompiler::build_refine(const json& feat, const std::string& id, FeatureStatus& st,
                                    const json& features, std::size_t _fi, std::size_t n_features,
                                    std::size_t active_features) {
    st.data = {{"attempted", false}, {"changed", false}};
    auto refuse = [&](const std::string& reason) -> void {
        st.data["refusal"] = reason;
        throw std::runtime_error("refine REFUSED; body unchanged: " + reason);
    };
    try {
        const std::string body_id = body_ref(feat);
        if (body_id.empty()) refuse("no target body and no current body");
        std::string eff_id = body_id;
        std::set<std::string> guard;
        while (consumed.count(eff_id) && superseded_by.count(eff_id) &&
               guard.insert(eff_id).second)
            eff_id = superseded_by[eff_id];
        if (consumed.count(eff_id))
            refuse("target body is consumed and has no live replacement");
        const TopoDS_Shape& body = require_solid(results, eff_id, "body");
        // Appending a replacement otherwise reorders b1/b2/... and silently
        // transfers ordinal-indexed body materials and appearances.
        if (eff_id != current_solid_id())
            refuse("target is not the current body; replacing it would reorder body "
                   "material and appearance assignments");
        const auto count = [](const TopoDS_Shape& shape, TopAbs_ShapeEnum kind) {
            TopTools_IndexedMapOfShape map;
            TopExp::MapShapes(shape, kind, map);
            return map.Extent();
        };
        const auto bounds = [&](const TopoDS_Shape& shape) {
            Bnd_Box box;
            BRepBndLib::Add(shape, box, Standard_False);
            if (box.IsVoid() || box.IsOpen()) refuse("bounding box is unavailable");
            std::array<double, 6> v{};
            box.Get(v[0], v[1], v[2], v[3], v[4], v[5]);
            for (double x : v)
                if (!std::isfinite(x)) refuse("bounding box is non-finite");
            return v;
        };
        const auto volume = [&](const TopoDS_Shape& shape) {
            GProp_GProps props;
            BRepGProp::VolumeProperties(shape, props);
            const double v = props.Mass();
            if (!std::isfinite(v)) refuse("material volume is non-finite");
            return v;
        };
        const int nsolids = count(body, TopAbs_SOLID);
        const int nfaces = count(body, TopAbs_FACE);
        const int nedges = count(body, TopAbs_EDGE);
        const bool before_valid = !body.IsNull() && BRepCheck_Analyzer(body).IsValid();
        st.data["before"] = {{"faces", nfaces}, {"edges", nedges},
                             {"solids", nsolids}, {"valid", before_valid}};
        if (!before_valid || nsolids == 0 || nfaces == 0)
            refuse("input is not a valid solid; use heal for repair");
        auto only_solid_topology = [&](const TopoDS_Shape& shape) {
            for (TopAbs_ShapeEnum kind : {TopAbs_FACE, TopAbs_EDGE, TopAbs_VERTEX}) {
                TopTools_IndexedMapOfShape all, in_solids;
                TopExp::MapShapes(shape, kind, all);
                for (TopExp_Explorer ex(shape, TopAbs_SOLID); ex.More(); ex.Next())
                    TopExp::MapShapes(ex.Current(), kind, in_solids);
                if (all.Extent() != in_solids.Extent()) return false;
            }
            return true;
        };
        if (!only_solid_topology(body))
            refuse("input has topology outside its solid material");
        const double before_volume = volume(body);
        if (!(before_volume > 0.0)) refuse("input has no positive material volume");
        const auto before_box = bounds(body);
        st.data["before"]["volume_mm3"] = before_volume;
        st.data["before"]["bbox_mm"] = before_box;

        // Safe-input mode alone is insufficient: OCCT can edit shared edge
        // TShapes. Copy topology before unification, just as geom::unify_same_domain
        // does, but never convert an exception or missing result to success.
        BRepBuilderAPI_Copy copier(body, Standard_False, Standard_False);
        if (!copier.IsDone() || copier.Shape().IsNull())
            refuse("the topology copy failed");
        TopTools_ListOfShape args;
        args.Append(body);
        Handle(BRepTools_History) copy_history = new BRepTools_History(args, copier);
        ShapeUpgrade_UnifySameDomain unify(copier.Shape(), Standard_True,
                                           Standard_True, Standard_False);
        ::geom::keep_unsafe_merges(unify, copier.Shape());
        st.data["attempted"] = true;
        unify.Build();
        TopoDS_Shape out = unify.Shape();
        if (out.IsNull() || unify.History().IsNull())
            refuse("same-domain unification returned no shape or operation history");
        const std::vector<Handle(BRepTools_History)> histories = {
            copy_history, unify.History()};
        const int out_solids = count(out, TopAbs_SOLID);
        const int out_faces = count(out, TopAbs_FACE);
        const int out_edges = count(out, TopAbs_EDGE);
        const bool after_valid = BRepCheck_Analyzer(out).IsValid();
        st.data["after"] = {{"faces", out_faces}, {"edges", out_edges},
                            {"solids", out_solids}, {"valid", after_valid}};
        if (!after_valid || out_solids != nsolids || out_faces == 0)
            refuse("result is invalid or changed the solid count");
        const double after_volume = volume(out);
        if (!(after_volume > 0.0)) refuse("result has no positive material volume");
        if (!only_solid_topology(out))
            refuse("result has topology outside its solid material");
        const auto after_box = bounds(out);
        st.data["after"]["volume_mm3"] = after_volume;
        st.data["after"]["bbox_mm"] = after_box;
        const double dx = before_box[3] - before_box[0];
        const double dy = before_box[4] - before_box[1];
        const double dz = before_box[5] - before_box[2];
        const double bbox_tolerance =
            std::max(10.0 * Precision::Confusion(), std::sqrt(dx*dx + dy*dy + dz*dz) * 1e-9);
        double bbox_delta = 0.0;
        for (std::size_t i = 0; i < before_box.size(); ++i)
            bbox_delta = std::max(bbox_delta, std::abs(before_box[i] - after_box[i]));
        st.data["bbox_max_difference_mm"] = bbox_delta;
        st.data["bbox_tolerance_mm"] = bbox_tolerance;
        if (bbox_delta > bbox_tolerance) refuse("bounding box changed");

        // Equal total volumes are not evidence of equal material. Test both
        // directional differences with non-destructive kernel booleans.
        auto difference = [&](const TopoDS_Shape& left, const TopoDS_Shape& right,
                              const char* direction) {
            TopTools_ListOfShape a, b;
            a.Append(left);
            b.Append(right);
            BRepAlgoAPI_Cut cut;
            cut.SetArguments(a);
            cut.SetTools(b);
            cut.SetNonDestructive(Standard_True);
            json& check = st.data["material_difference_checks"][direction];
            check = {{"done", false}, {"has_errors", nullptr}, {"has_warnings", nullptr},
                     {"result_null", nullptr}, {"result_valid", nullptr}};
            try {
                cut.Build();
                const bool done = cut.IsDone();
                const bool errors = cut.HasErrors();
                const bool warnings = cut.HasWarnings();
                check["done"] = done;
                check["has_errors"] = errors;
                check["has_warnings"] = warnings;
                if (errors) {
                    std::ostringstream report;
                    cut.DumpErrors(report);
                    check["errors"] = report.str();
                }
                if (warnings) {
                    std::ostringstream report;
                    cut.DumpWarnings(report);
                    check["warnings"] = report.str();
                }
                if (done) {
                    const TopoDS_Shape& residual = cut.Shape();
                    check["result_null"] = residual.IsNull();
                    if (!residual.IsNull())
                        check["result_valid"] = BRepCheck_Analyzer(residual).IsValid();
                }
                if (!done || errors || warnings || check["result_null"] == true ||
                    check["result_valid"] != true)
                    refuse(std::string("the ") + direction +
                           " directional material-difference check was inconclusive");
                return std::abs(volume(cut.Shape()));
            } catch (const Standard_Failure& e) {
                check["exception"] = e.GetMessageString() ? e.GetMessageString() : "OCCT failure";
                if (check["has_errors"].is_null()) {
                    check["done"] = cut.IsDone();
                    check["has_errors"] = cut.HasErrors();
                    check["has_warnings"] = cut.HasWarnings();
                    if (cut.HasErrors()) {
                        std::ostringstream report;
                        cut.DumpErrors(report);
                        check["errors"] = report.str();
                    }
                    if (cut.HasWarnings()) {
                        std::ostringstream report;
                        cut.DumpWarnings(report);
                        check["warnings"] = report.str();
                    }
                }
                throw;
            }
        };
        const double removed = difference(body, out, "removed");
        st.data["material_difference_mm3"]["removed"] = removed;
        const double added = difference(out, body, "added");
        const double material_tolerance = std::max(1e-9, before_volume * 1e-10);
        st.data["material_difference_mm3"] =
            {{"removed", removed}, {"added", added}, {"tolerance", material_tolerance}};
        if (removed > material_tolerance || added > material_tolerance)
            refuse("directional material difference exceeds tolerance");

        const RefineTopology faces = refine_topology(body, out, TopAbs_FACE, histories);
        const RefineTopology edges = refine_topology(body, out, TopAbs_EDGE, histories);
        const RefineTopology vertices = refine_topology(body, out, TopAbs_VERTEX, histories);
        // Every resulting face/edge must be explained by the operation history,
        // and the analytic surface/curve kind must survive each mapping.
        for (int j = 1; j <= faces.after.Extent(); ++j)
            if (faces.predecessors[static_cast<std::size_t>(j)] == 0)
                refuse("result face has no trustworthy source history");
        for (int i = 1; i <= faces.before.Extent(); ++i) {
            const auto& images = faces.images[static_cast<std::size_t>(i)];
            if (images.empty()) refuse("source face has no trustworthy result history");
            const auto old_type = BRepAdaptor_Surface(TopoDS::Face(faces.before.FindKey(i))).GetType();
            for (int j : images)
                if (BRepAdaptor_Surface(TopoDS::Face(faces.after.FindKey(j))).GetType() != old_type)
                    refuse("a face changed analytic surface type");
        }
        for (int j = 1; j <= edges.after.Extent(); ++j)
            if (edges.predecessors[static_cast<std::size_t>(j)] == 0)
                refuse("result edge has no trustworthy source history");
        for (int i = 1; i <= edges.before.Extent(); ++i) {
            const TopoDS_Edge old_edge = TopoDS::Edge(edges.before.FindKey(i));
            for (int j : edges.images[static_cast<std::size_t>(i)]) {
                const TopoDS_Edge new_edge = TopoDS::Edge(edges.after.FindKey(j));
                const bool old_degenerate = BRep_Tool::Degenerated(old_edge);
                if (old_degenerate != BRep_Tool::Degenerated(new_edge))
                    refuse("an edge changed degeneracy");
                if (!old_degenerate &&
                    BRepAdaptor_Curve(old_edge).GetType() != BRepAdaptor_Curve(new_edge).GetType())
                    refuse("an edge changed analytic curve type");
            }
        }
        const bool changed = !refine_one_to_one(faces) || !refine_one_to_one(edges);
        st.data["candidate_changed"] = changed;
        // Only transform/heal/refine follow superseded_by. Other explicit
        // body consumers would read a cached ancestor and leave the refined
        // body live, even when refinement made no topology change.
        std::set<std::string> old_body_ids{eff_id};
        for (const auto& link : superseded_by) {
            std::string cursor = link.first;
            std::set<std::string> visited;
            while (consumed.count(cursor) && superseded_by.count(cursor) &&
                   visited.insert(cursor).second)
                cursor = superseded_by.at(cursor);
            if (cursor == eff_id) old_body_ids.insert(link.first);
        }
        const auto old_body_ref = [&](const json& ref) {
            if (ref.is_array()) {
                for (const auto& item : ref)
                    if (old_body_ids.count(selector_owner_id(item))) return true;
                return false;
            }
            return old_body_ids.count(selector_owner_id(ref)) != 0;
        };
        for (std::size_t k = _fi + 1; k < active_features; ++k) {
            const json later = normalize_feature(features[k]);
            if (features[k].value("suppressed", false) ||
                later.value("suppressed", false)) continue;
            const std::string later_type = later.value("type", std::string());
            const bool reads_body =
                later_type == "rib" || later_type == "fillet" || later_type == "chamfer" ||
                later_type == "mirror" || later_type == "hole" || later_type == "bolt_circle" ||
                later_type == "shell" || later_type == "draft" || later_type == "thread" ||
                later_type == "text" || later_type == "surf_offset" ||
                later_type == "surf_delete_face" || later_type == "surf_untrim" ||
                later_type == "surf_replace_face";
            bool stale_target = reads_body &&
                                later.contains("body") && old_body_ref(later["body"]);
            if (later_type == "boolean")
                stale_target = (later.contains("a") && old_body_ref(later["a"])) ||
                               (later.contains("b") && old_body_ref(later["b"])) ||
                               (later.contains("more_targets") &&
                                old_body_ref(later["more_targets"])) ||
                               (later.contains("more_tools") &&
                                old_body_ref(later["more_tools"]));
            if (later_type == "surf_trim" || later_type == "surf_thicken")
                stale_target = later.contains("surface") && old_body_ref(later["surface"]);
            if (later_type == "surf_knit")
                stale_target = later.contains("surfaces") && old_body_ref(later["surfaces"]);
            if (stale_target)
                refuse("downstream feature '" + later.value("id", std::string("?")) +
                       "' explicitly targets a superseded source body; target the refine result");
        }
        if (changed) {
            for (std::size_t k = _fi + 1; k < n_features; ++k) {
                const json later = normalize_feature(features[k]);
                const std::string later_type = later.value("type", std::string());
                if ((later_type == "fillet" || later_type == "chamfer") &&
                    !later.contains("edges") && !later.contains("vertices"))
                    refuse("downstream feature '" + later.value("id", std::string("?")) +
                           "' implicitly selects edges whose topology changed");
                if (!refine_references_safe(features[k], body, out, faces, edges, vertices))
                    refuse("downstream feature '" +
                           features[k].value("id", std::string("?")) +
                           "' has an ambiguous or changed topology reference");
            }
            for (auto it = doc.begin(); it != doc.end(); ++it) {
                if (it.key() == "features" || it.key() == "face_appearances") continue;
                if (!refine_references_safe(it.value(), body, out, faces, edges, vertices))
                    refuse("document field '" + it.key() + "' has an ambiguous topology reference");
            }
            const auto all = doc.find("face_appearances");
            if (all != doc.end() && !all->is_object())
                refuse("face appearance records are malformed");
            bool has_finishes = false;
            if (all != doc.end())
                for (auto it = all->begin(); it != all->end(); ++it)
                    if (!it.value().is_object() || !it.value().empty()) {
                        has_finishes = true;
                        break;
                    }
            if (has_finishes) {
                // Finish keys refer to FINAL surviving-body ordinals, not the
                // number of bodies live at this point. Simulate suffix moves
                // when their lineage is unambiguous; other solid operations may
                // change body order or topology in ways we cannot prove here.
                std::vector<std::string> live;
                for (const auto& sid : solid_order)
                    if (!consumed.count(sid) && sid != eff_id) live.push_back(sid);
                live.push_back(id);
                auto links = superseded_by;
                links[eff_id] = id;
                // true means a downstream transform changed this descendant's
                // pose, so its final finish cannot be checked against `out`.
                std::map<std::string, bool> descendants{{id, false}};
                for (std::size_t k = _fi + 1; k < active_features; ++k) {
                    const json later = normalize_feature(features[k]);
                    if (features[k].value("suppressed", false) ||
                        later.value("suppressed", false)) continue;
                    const std::string lt = later.value("type", std::string());
                    if (lt == "sketch" || lt == "sketch3d" || lt == "plane" ||
                        lt == "axis" || lt == "point" || lt == "csys" || lt == "helix")
                        continue;
                    if (lt != "transform")
                        refuse("final body order for face finishes cannot be proven through downstream feature '" +
                               later.value("id", std::string("?")) + "'");
                    std::string target = later.contains("body")
                        ? selector_owner_id(later["body"])
                        : (live.empty() ? std::string() : live.back());
                    std::set<std::string> visited;
                    while (std::find(live.begin(), live.end(), target) == live.end() &&
                           links.count(target) && visited.insert(target).second)
                        target = links.at(target);
                    auto pos = std::find(live.begin(), live.end(), target);
                    if (pos == live.end())
                        refuse("final body order for face finishes cannot be proven through a transform target");
                    const std::string next = later.value("id", std::string());
                    if (next.empty())
                        refuse("final body order for face finishes cannot be proven through an unnamed transform");
                    const bool copy = later.value("copy", false);
                    auto descendant = descendants.find(target);
                    if (descendant != descendants.end()) {
                        Eigen::Vector3d translation = Eigen::Vector3d::Zero();
                        if (auto t = opt_vec3(later, "translate")) translation = *t;
                        const json rotation = later.value("rotate", json());
                        const double angle = rotation.is_object() && rotation.contains("angle")
                            ? num_or_expr(rotation.at("angle"), env)
                            : later.contains("angle") ? num_or_expr(later.at("angle"), env) : 0.0;
                        const bool same_pose =
                            translation.x() == 0.0 && translation.y() == 0.0 &&
                            translation.z() == 0.0 && std::abs(angle) <= 1e-9;
                        descendants[next] = descendant->second || !same_pose;
                        if (!copy) descendants.erase(descendant);
                    }
                    if (!copy) {
                        live.erase(pos);
                        links[target] = next;
                    }
                    live.push_back(next);
                }
                for (std::size_t k = 0; k < live.size(); ++k) {
                    const auto descendant = descendants.find(live[k]);
                    if (descendant == descendants.end()) continue;
                    const std::string key = "b" + std::to_string(k + 1);
                    if (!all->contains(key)) continue;
                    const json& records = all->at(key);
                    if (!records.is_object()) refuse("face appearance records are malformed");
                    if (descendant->second && !records.empty())
                        refuse("a face finish on a downstream transformed refine result cannot be mapped");
                    for (auto it = records.begin(); it != records.end(); ++it) {
                        if (!it.value().is_object() || !it.value().contains("selector") ||
                            !it.value().contains("appearance") ||
                            !refine_preserves_fingerprint(body, out, faces, it.value()["selector"]))
                            refuse("a face finish cannot be preserved unambiguously");
                    }
                }
            }
            ::geom::op_history_record(copy_history);
            ::geom::op_history_record(unify.History());
        } else {
            // No topology reduction: retain the original exact handle and finishes.
            out = body;
            st.warning = "refine found no same-domain faces or edges to merge";
        }
        st.data["changed"] = changed;
        consumed.insert(eff_id);
        superseded_by[eff_id] = id;
        source_of[id] = eff_id;
        tool_body_of[id] = out;
        feature_op_of[id] = "add";
        results[id] = SolidResult{out};
        solid_order.push_back(id);
        st.ok = true;
    } catch (const Standard_Failure& e) {
        refuse(std::string("kernel could not prove a safe refinement: ") +
               (e.GetMessageString() ? e.GetMessageString() : "OCCT failure"));
    }
}

void DocumentCompiler::build_heal(const json& feat, const std::string& id, const std::string& type,
                                  FeatureStatus& st) {
    // REPAIR a topologically broken solid — the op that had no answer before.
    // A live frame assembly's imported STEP spine failed health with
    // `bad_orientation_of_subshape`, and because nothing in the tree could fix
    // shape topology the agent tried booleans, BREP round-trips and STL sewing
    // in turn (all wrong, all silently lossy).
    //
    // ShapeFix is the first answer and often the only one needed, but it is NOT
    // sufficient: the live rover spine (body 47 of CD-100 Stage 5) arrived with
    // 144 of its 344 edges traversed the SAME way by both adjacent faces, and a
    // five-point ShapeFix tolerance ladder (1e-7 … 0.1 mm) either did nothing or,
    // at 0.1 mm, destroyed 99.21 mm^3 and invented three new defect kinds. So the
    // op offers three escalating repairs beyond ShapeFix, each opt-in and each
    // recorded, and REFUSES outright when the result is worse than the input.
    //
    // Params:
    //   tolerance        precision handed to ShapeFix (mm). Default 1e-7 —
    //                    OCCT's Confusion; raise it (0.01-0.1) for a coarse
    //                    imported mesh/STEP whose gaps are real.
    //   fix_small_edges  also run ShapeFix_Wireframe (drop tiny edges, close
    //                    wire gaps). Off by default: it REMOVES topology, so a
    //                    body whose small edges are intentional (a 0.05 mm
    //                    fillet band) must opt in.
    //   sew_tolerance_mm re-sew the faces at this tolerance (BRepBuilderAPI_
    //                    Sewing): edge sharing is re-derived from GEOMETRY, which
    //                    fixes a body whose stored sharing is wrong. Null = off.
    //   fix_orientation  flood-fill the face-orientation graph (every edge must be
    //                    traversed oppositely by its two faces), then re-wrap the
    //                    shells outward. Purely topological — no surface is
    //                    rebuilt, so areas and analytic surface types survive
    //                    exactly. This is the right first escalation and the whole
    //                    fix for a merely inside-out import.
    //   rebuild_solid    re-derive the solid from its faces with
    //                    BOPAlgo_MakerVolume: the faces are intersected and every
    //                    enclosed cell rebuilt with a geometrically-derived
    //                    orientation. The escalation for a body whose edge sharing
    //                    is self-CONTRADICTORY (fix_orientation reports
    //                    `orientation.conflicts` > 0) — the case ShapeFix, sewing
    //                    and flag repair all provably cannot reach. Self-
    //                    intersecting input splits into cells; the principal lump
    //                    is kept and the discarded ones are reported, budgeted by
    //                    max_volume_change_pct.
    //   rebuild_fuzzy_mm the rebuild's intersection merge distance (mm). Null =
    //                    OCCT's own tolerance, which gives every pair of near-
    //                    coincident input faces its own intersection line and so
    //                    leaves RAZOR STRIP faces behind — valid geometry that no
    //                    volume mesher can resolve (body 47's rebuild carried two
    //                    0.011 mm crescents and polymesh refused the fill at every
    //                    element size). 0.05 merges them during the intersection.
    //                    Only meaningful with rebuild_solid.
    //   unify_faces      ShapeUpgrade_UnifySameDomain: merge the same-domain faces
    //                    a rebuild leaves split.
    //   max_volume_change_pct
    //                    refusal budget, default 0.5 (%). See the guard block.
    // Ref: `body` targets an earlier feature id; default is the current running
    // body. The healed body REPLACES the input (copy:false semantics, like
    // `transform`) — a repair that left the broken original alive would keep
    // exporting the broken one.
    const std::string body_id = body_ref(feat);
    if (body_id.empty())
        throw std::runtime_error(type + ": no body ref and no current body");
    // Compose on the body's CURRENT descendant, same chase as `transform`: a
    // prior in-place transform/heal leaves `body_id` pointing at a consumed
    // shape, and healing the stale original would resurrect it as a duplicate.
    std::string eff_id = body_id;
    {
        std::set<std::string> guard;
        while (consumed.count(eff_id) && superseded_by.count(eff_id) &&
               guard.insert(eff_id).second)
            eff_id = superseded_by[eff_id];
    }
    const TopoDS_Shape& body = require_solid(results, eff_id, "body");

    double tol = 1e-7;  // Precision::Confusion
    if (feat.contains("tolerance") && !feat.at("tolerance").is_null())
        tol = num_or_expr(feat.at("tolerance"), env);
    if (!(tol > 0.0))
        throw std::runtime_error(type + ": tolerance must be > 0");
    const bool fix_small_edges = feat.value("fix_small_edges", false);
    const bool fix_orientation = feat.value("fix_orientation", false);
    const bool rebuild_solid = feat.value("rebuild_solid", false);
    const bool unify_faces = feat.value("unify_faces", false);
    double sew_tol = 0.0;  // 0 = sewing off
    if (feat.contains("sew_tolerance_mm") && !feat.at("sew_tolerance_mm").is_null()) {
        sew_tol = num_or_expr(feat.at("sew_tolerance_mm"), env);
        if (!(sew_tol > 0.0))
            throw std::runtime_error(type + ": sew_tolerance_mm must be > 0 "
                                            "(omit it to skip the sewing pass)");
    }
    double rebuild_fuzzy = 0.0;  // 0 = OCCT's own intersection tolerance
    if (feat.contains("rebuild_fuzzy_mm") &&
        !feat.at("rebuild_fuzzy_mm").is_null()) {
        rebuild_fuzzy = num_or_expr(feat.at("rebuild_fuzzy_mm"), env);
        if (!(rebuild_fuzzy > 0.0))
            throw std::runtime_error(type + ": rebuild_fuzzy_mm must be > 0 "
                                            "(omit it for OCCT's own tolerance)");
    }
    double max_vol_pct = 0.5;
    if (feat.contains("max_volume_change_pct") &&
        !feat.at("max_volume_change_pct").is_null()) {
        max_vol_pct = num_or_expr(feat.at("max_volume_change_pct"), env);
        if (!(max_vol_pct >= 0.0))
            throw std::runtime_error(type + ": max_volume_change_pct must be >= 0");
    }

    auto count_of = [](const TopoDS_Shape& s, TopAbs_ShapeEnum t) {
        TopTools_IndexedMapOfShape m;
        TopExp::MapShapes(s, t, m);
        return m.Extent();
    };
    const std::vector<std::string> before_issues = heal_brep_issues(body);
    const bool before_valid = before_issues.empty();
    const double volume_before = heal_volume(body);
    const double area_before = heal_area(body);
    const std::array<double, 6> bbox_before = heal_bbox(body);
    const int bad_edges_before = heal_bad_edge_count(body);
    const int faces_before = count_of(body, TopAbs_FACE);
    const int solids_before_heal = count_of(body, TopAbs_SOLID);
    // A signed volume integral over a shell whose faces disagree about which
    // side is material is NOT a volume — reversing one face of a 24000 mm^3 box
    // makes it read 16000. So the raw `volume_before` is only a trustworthy
    // baseline when the input carries no orientation defect.
    auto reading_trustworthy = [](const std::vector<std::string>& issues) {
        for (const std::string& s : issues)
            if (s.find("orientation") != std::string::npos ||
                s == "unorientable_shape")
                return false;
        return true;
    };
    const bool volume_reading_trustworthy = reading_trustworthy(before_issues);
    // The budget still has to apply to that input — it is the whole reason this
    // op exists — so an untrustworthy reading is NORMALIZED instead of excused:
    // flood-orient a COPY (topology only, not one surface rebuilt) and integrate
    // that. The result is the material the shape was MEANT to enclose, and it is
    // computed the same way on both sides of the repair, so the comparison is
    // like-for-like whether or not the defect survived. Excusing it instead left
    // the live spine's -0.93% raw drift completely unguarded.
    auto material_volume = [&](const TopoDS_Shape& s, bool trustworthy) {
        if (trustworthy) return heal_volume(s);
        try {
            int f = 0, c = 0;
            const TopoDS_Shape oriented = heal_flood_orientation(s, f, c);
            const double v = std::abs(heal_volume(oriented));
            if (v > 1e-12) return v;
        } catch (const Standard_Failure&) {
        }
        return heal_volume(s);
    };
    const double material_before =
        material_volume(body, volume_reading_trustworthy);

    // --- the ShapeFix pass ------------------------------------------------
    // MaxTolerance is what actually lets the fixer close a gap: with precision
    // alone it refuses to move anything further than `tol`. 100x precision (at
    // least 0.01 mm) is the OCCT-idiomatic headroom used by our own importer.
    TopoDS_Shape out = body;
    try {
        ShapeFix_Shape fixer(out);
        fixer.SetPrecision(tol);
        fixer.SetMaxTolerance(std::max(tol * 100.0, 1e-2));
        fixer.SetMinTolerance(tol);
        fixer.Perform();
        const TopoDS_Shape fixed = fixer.Shape();
        if (!fixed.IsNull()) out = fixed;
    } catch (const Standard_Failure&) {
        out = body;  // a fixer crash leaves the body exactly as it came in
    }
    if (fix_small_edges) {
        try {
            ShapeFix_Wireframe wf(out);
            wf.SetPrecision(tol);
            wf.SetMaxTolerance(std::max(tol * 100.0, 1e-2));
            wf.ModeDropSmallEdges() = Standard_True;
            wf.FixSmallEdges();
            wf.FixWireGaps();
            const TopoDS_Shape wfixed = wf.Shape();
            if (!wfixed.IsNull()) out = wfixed;
        } catch (const Standard_Failure&) {
            // keep whatever ShapeFix_Shape produced
        }
    }
    // Solid/shell orientation is the class of defect that motivated the op, and
    // ShapeFix_Shape's solid tool does not always reach it on an imported body —
    // run the dedicated tool on each solid explicitly. A compound of solids is
    // rebuilt from the healed members so a multi-lump import is fixed whole.
    try {
        if (out.ShapeType() == TopAbs_SOLID) {
            ShapeFix_Solid sfx(TopoDS::Solid(out));
            sfx.SetPrecision(tol);
            sfx.Perform();
            const TopoDS_Shape sfixed = sfx.Solid();
            if (!sfixed.IsNull()) out = sfixed;
        } else {
            TopTools_IndexedMapOfShape smap;
            TopExp::MapShapes(out, TopAbs_SOLID, smap);
            if (smap.Extent() > 0) {
                BRep_Builder bb;
                TopoDS_Compound comp;
                bb.MakeCompound(comp);
                bool any = false;
                for (int si = 1; si <= smap.Extent(); ++si) {
                    TopoDS_Shape member = smap.FindKey(si);
                    ShapeFix_Solid sfx(TopoDS::Solid(member));
                    sfx.SetPrecision(tol);
                    sfx.Perform();
                    const TopoDS_Shape sfixed = sfx.Solid();
                    bb.Add(comp, sfixed.IsNull() ? member : sfixed);
                    any = true;
                }
                if (any) out = comp;
            }
        }
    } catch (const Standard_Failure&) {
        // keep the ShapeFix_Shape result
    }
    if (out.IsNull())
        throw std::runtime_error(type + ": ShapeFix produced an empty shape");

    // --- escalation 1: re-sew ---------------------------------------------
    // Adding every FACE (not Load()ing the shape) is what forces the sewer to
    // re-derive edge sharing from geometry instead of preserving the stored one.
    if (sew_tol > 0.0) {
        try {
            BRepBuilderAPI_Sewing sew(sew_tol);
            sew.SetNonManifoldMode(Standard_False);
            for (TopExp_Explorer fe(out, TopAbs_FACE); fe.More(); fe.Next())
                sew.Add(fe.Current());
            sew.Perform();
            const TopoDS_Shape sewn = sew.SewedShape();
            if (!sewn.IsNull()) {
                const TopoDS_Shape solid = heal_solid_from_shells(sewn);
                out = solid.IsNull() ? sewn : solid;
            }
        } catch (const Standard_Failure&) {
            // keep the ShapeFix result
        }
    }

    // --- escalation 2: topological face-orientation flood fill ------------
    int orient_flipped = 0, orient_conflicts = 0;
    if (fix_orientation) {
        try {
            const TopoDS_Shape fixed =
                heal_flood_orientation(out, orient_flipped, orient_conflicts);
            if (!fixed.IsNull()) out = fixed;
        } catch (const Standard_Failure&) {
            orient_flipped = 0;
            orient_conflicts = 0;
        }
    }

    // --- escalation 3: rebuild the solid from its faces -------------------
    int rebuild_lumps = 0;
    double rebuild_kept = 0.0, rebuild_discarded = 0.0;
    if (rebuild_solid) {
        try {
            const TopoDS_Shape rebuilt = heal_rebuild_solid(
                out, rebuild_lumps, rebuild_kept, rebuild_discarded, rebuild_fuzzy);
            if (rebuilt.IsNull())
                throw std::runtime_error(
                    type + ": rebuild_solid failed — BOPAlgo_MakerVolume could not "
                           "enclose a volume with this body's faces. The faces do "
                           "not bound a closed region; fix the import.");
            out = rebuilt;
        } catch (const Standard_Failure& ex) {
            throw std::runtime_error(type + ": rebuild_solid raised in the kernel: " +
                                     std::string(ex.GetMessageString() ?
                                                 ex.GetMessageString() : "?"));
        }
    }

    // Internal edges are allowed here, so a kept edge cannot isolate an unsafe
    // merge: skip unification rather than crash or hang (geom::keep_unsafe_merges).
    const bool unsafe_merge = unify_faces && ::geom::has_unsafe_merge(out);
    if (unify_faces && !unsafe_merge) {
        try {
            ShapeUpgrade_UnifySameDomain uni(out, Standard_True, Standard_True,
                                             Standard_True);
            uni.Build();
            const TopoDS_Shape unified = uni.Shape();
            if (!unified.IsNull()) out = unified;
        } catch (const Standard_Failure&) {
            // keep the un-unified result
        }
    }
    if (out.IsNull())
        throw std::runtime_error(type + ": the repair produced an empty shape");

    const std::vector<std::string> after_issues = heal_brep_issues(out);
    const bool after_valid = after_issues.empty();
    const double volume_after = heal_volume(out);
    const double area_after = heal_area(out);
    const std::array<double, 6> bbox_after = heal_bbox(out);
    const int bad_edges_after = heal_bad_edge_count(out);
    const bool volume_reading_trustworthy_after = reading_trustworthy(after_issues);
    const double material_after =
        material_volume(out, volume_reading_trustworthy_after);

    double bbox_shift = 0.0;
    for (int k = 0; k < 6; ++k)
        bbox_shift = std::max(bbox_shift, std::abs(bbox_after[k] - bbox_before[k]));
    double diag = 0.0;
    for (int k = 0; k < 3; ++k) {
        const double d = bbox_before[k + 3] - bbox_before[k];
        diag += d * d;
    }
    diag = std::sqrt(diag);
    // "The envelope did not move": ten times the LARGEST merge distance the
    // caller authorized (ShapeFix precision, sewing, the rebuild's fuzzy value),
    // floored at 1e-6 mm and at 1e-5 of the part's own diagonal so a metre-scale
    // body is not judged on a micron it never resolved. The fuzzy value belongs in
    // there: asking the intersection to merge geometry within 0.05 mm authorizes
    // movement on that scale, and leaving it out refused body 47's own fix over an
    // 18 micron shift on an 887 mm part.
    const double bbox_budget =
        std::max({1e-6, 10.0 * std::max({tol, sew_tol, rebuild_fuzzy}),
                  1e-5 * diag});

    auto pct = [](double from, double to) {
        return std::abs(from) > 1e-12 ? 100.0 * (to - from) / std::abs(from) : 0.0;
    };
    const double volume_change_pct = pct(volume_before, volume_after);
    // The verdict number: material in vs material out, both normalized the same
    // way, so a surviving orientation defect cannot fake a drift and a corrected
    // reading cannot fake a loss.
    const double material_change_pct = pct(material_before, material_after);
    const double area_change_pct = pct(area_before, area_after);
    const double discarded_pct =
        (rebuild_kept + rebuild_discarded) > 1e-12
            ? 100.0 * rebuild_discarded / (rebuild_kept + rebuild_discarded)
            : 0.0;

    json before_j = json::array();
    for (const std::string& s : before_issues) before_j.push_back(s);
    json after_j = json::array();
    for (const std::string& s : after_issues) after_j.push_back(s);
    st.data = json{
        {"fixed", !before_valid && after_valid},
        {"before", {{"valid", before_valid},
                    {"issues", before_j},
                    {"bad_edges", bad_edges_before},
                    {"faces", faces_before},
                    {"solids", solids_before_heal},
                    {"area_mm2", area_before},
                    {"bbox", json::array({bbox_before[0], bbox_before[1],
                                          bbox_before[2], bbox_before[3],
                                          bbox_before[4], bbox_before[5]})}}},
        {"after", {{"valid", after_valid},
                   {"issues", after_j},
                   {"bad_edges", bad_edges_after},
                   {"faces", count_of(out, TopAbs_FACE)},
                   {"solids", count_of(out, TopAbs_SOLID)},
                   {"area_mm2", area_after},
                   {"bbox", json::array({bbox_after[0], bbox_after[1],
                                         bbox_after[2], bbox_after[3],
                                         bbox_after[4], bbox_after[5]})}}},
        {"volume_before", volume_before},
        {"volume_after", volume_after},
        {"volume_change_pct", volume_change_pct},
        {"volume_reading_trustworthy_before", volume_reading_trustworthy},
        {"volume_reading_trustworthy_after", volume_reading_trustworthy_after},
        // Orientation-normalized volumes: what the budget is actually judged on.
        {"material_volume_before", material_before},
        {"material_volume_after", material_after},
        {"material_change_pct", material_change_pct},
        {"area_change_pct", area_change_pct},
        {"bbox_shift_mm", bbox_shift},
        {"tolerance", tol},
        {"fix_small_edges", fix_small_edges},
        {"sew_tolerance_mm", sew_tol > 0.0 ? json(sew_tol) : json(nullptr)},
        {"fix_orientation", fix_orientation},
        {"rebuild_solid", rebuild_solid},
        {"rebuild_fuzzy_mm",
         rebuild_fuzzy > 0.0 ? json(rebuild_fuzzy) : json(nullptr)},
        {"unify_faces", unify_faces},
        {"max_volume_change_pct", max_vol_pct}};
    if (fix_orientation)
        st.data["orientation"] = json{{"faces_flipped", orient_flipped},
                                      {"conflicts", orient_conflicts}};
    if (unsafe_merge)
        st.warning = "heal: unify_faces skipped: the body has a fillet corner patch or "
                     "opposed coaxial faces, which the kernel cannot merge safely";
    if (rebuild_solid)
        st.data["rebuild"] = json{{"lumps", rebuild_lumps},
                                  {"kept_volume_mm3", rebuild_kept},
                                  {"discarded_volume_mm3", rebuild_discarded},
                                  {"discarded_pct", discarded_pct},
                                  // The narrowest face left behind: a strip below
                                  // the mesher's reach is what makes an otherwise
                                  // valid rebuild unmeshable, so it is REPORTED.
                                  {"narrowest_face_mm", heal_narrowest_face(out)}};

    // --- the refusal guard -------------------------------------------------
    // A heal that hands back something worse than it was given is the exact
    // failure this op exists to prevent, so it FAILS the feature: the batch is
    // rolled back and the document is untouched. `st.data` above survives the
    // throw, so the caller still gets every number the verdict was made on.
    auto refuse = [&](const std::string& why) {
        throw std::runtime_error(
            type + " REFUSED and the body was left untouched: " + why +
            " [before: valid=" + (before_valid ? "true" : "false") + ", " +
            std::to_string(before_issues.size()) + " issue kind(s), " +
            std::to_string(bad_edges_before) + " bad edges, volume " +
            std::to_string(volume_before) + " mm^3, area " +
            std::to_string(area_before) + " mm^2 | after: valid=" +
            (after_valid ? "true" : "false") + ", " +
            std::to_string(after_issues.size()) + " issue kind(s), " +
            std::to_string(bad_edges_after) + " bad edges, volume " +
            std::to_string(volume_after) + " mm^3, area " +
            std::to_string(area_after) + " mm^2]");
    };
    if (after_issues.size() > before_issues.size())
        refuse("the repair left MORE defect kinds than it found (" +
               std::to_string(before_issues.size()) + " -> " +
               std::to_string(after_issues.size()) + "; new: " +
               [&] {
                   std::string s;
                   for (const std::string& a : after_issues)
                       if (std::find(before_issues.begin(), before_issues.end(), a) ==
                           before_issues.end())
                           s += (s.empty() ? "" : ", ") + a;
                   return s;
               }() +
               "). Lower `tolerance` — a tolerance above the part's real feature "
               "size merges geometry instead of repairing it");
    if (bbox_shift > bbox_budget)
        refuse("the bounding box MOVED by " + std::to_string(bbox_shift) +
               " mm (budget " + std::to_string(bbox_budget) +
               " mm) — the repair rebuilt geometry rather than repairing "
               "topology, so the part is no longer the part");
    if (discarded_pct > max_vol_pct)
        refuse("rebuild_solid would discard " +
               std::to_string(rebuild_discarded) + " mm^3 across " +
               std::to_string(rebuild_lumps > 0 ? rebuild_lumps - 1 : 0) +
               " secondary lump(s) = " + std::to_string(discarded_pct) +
               "% of the enclosed volume, over the " +
               std::to_string(max_vol_pct) + "% budget. The faces enclose "
               "genuinely disjoint regions; this body needs fixing upstream, "
               "not here");
    if (std::abs(material_change_pct) > max_vol_pct)
        refuse("the enclosed MATERIAL changed by " +
               std::to_string(material_change_pct) + "% (" +
               std::to_string(material_before) + " -> " +
               std::to_string(material_after) + " mm^3, budget " +
               std::to_string(max_vol_pct) +
               "%) — that is lost or invented material, not a corrected volume "
               "reading" +
               (volume_reading_trustworthy
                    ? std::string(" (the input's own reading was already "
                                  "trustworthy: no orientation defect)")
                    : std::string(" (both sides measured with their face "
                                  "orientations flood-corrected first, so a "
                                  "wrong-signed integral cannot explain it)")));
    if (!volume_reading_trustworthy && rebuild_lumps <= 1 &&
        std::abs(area_change_pct) > max_vol_pct)
        refuse("the input's signed volume integral was not a volume (it carries an "
               "orientation defect), so the drift budget falls on surface AREA, "
               "which changed by " + std::to_string(area_change_pct) +
               "% (budget " + std::to_string(max_vol_pct) +
               "%) — an orientation repair must not touch a single surface");

    if (!before_valid && !after_valid) {
        st.warning =
            "heal: the repair did not clear every defect — still " +
            std::to_string(after_issues.size()) + " issue kind(s) (" +
            after_issues.front() + (after_issues.size() > 1 ? ", …" : "") +
            "), " + std::to_string(bad_edges_after) + " badly-oriented edge(s) " +
            "(was " + std::to_string(bad_edges_before) + "). Escalate: " +
            (!fix_orientation ? "try fix_orientation:true"
                              : (orient_conflicts > 0 && !rebuild_solid
                                     ? "the face-orientation graph is self-"
                                       "contradictory (" +
                                           std::to_string(orient_conflicts) +
                                           " conflicts) — try rebuild_solid:true"
                                     : "or fix the import that produced the body"));
    }
    // A VALID body can still be unusable: at OCCT's own intersection tolerance
    // the rebuild gives every pair of near-coincident input faces its own
    // intersection line, and the leftovers are razor strips. Body 47's rebuild
    // came out BRep-valid carrying two 0.011 mm crescents, and polymesh then
    // refused the whole fill at 8 mm and again at 4.8 — the refusal names a face
    // index and a distance, nothing a caller can act on. So the strip is called
    // out HERE, where the fix is one parameter. Threshold: 1e-4 of the body's own
    // diagonal (0.089 mm on the 887 mm spine, 0.005 mm on a 50 mm bracket) — a
    // face that narrow is an artefact of the rebuild, never a designed feature.
    if (rebuild_solid) {
        const double narrowest = st.data["rebuild"]["narrowest_face_mm"].get<double>();
        const double strip_floor = 1e-4 * diag;
        if (narrowest > 0.0 && narrowest < strip_floor) {
            const std::string note =
                "heal: the rebuild left a razor face " +
                std::to_string(narrowest) + " mm wide (under " +
                std::to_string(strip_floor) + " mm = 1e-4 of the body's " +
                std::to_string(diag) + " mm diagonal). The body is BRep-valid but "
                "no volume mesher can resolve a strip that narrow at any element "
                "size. Re-run with rebuild_fuzzy_mm around 0.05 so the "
                "near-coincident faces merge during the intersection instead.";
            st.warning = st.warning.empty() ? note : st.warning + " " + note;
        }
    }

    consumed.insert(eff_id);        // the healed body REPLACES the input
    superseded_by[eff_id] = id;     // a later transform/heal composes on `id`
    source_of[id] = eff_id;
    tool_body_of[id] = out;         // patternable/mirrorable downstream
    feature_op_of[id] = "add";
    results[id] = SolidResult{out};
    solid_order.push_back(id);
    st.ok = true;
}

}  // namespace chudware::doc::document_detail

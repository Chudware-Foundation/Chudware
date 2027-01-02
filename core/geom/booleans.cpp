#include "geom/booleans.h"

#include <BOPAlgo_PaveFiller.hxx>
#include <Bnd_Box.hxx>
#include <BRepAlgoAPI_Common.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepCheck_ListIteratorOfListOfStatus.hxx>
#include <BRepCheck_Shell.hxx>
#include <BRepCheck_Solid.hxx>
#include <BRepClass3d_SolidClassifier.hxx>
#include <BRep_Builder.hxx>
#include <BRepGProp.hxx>
#include <BRep_Tool.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepTools_History.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <GProp_GProps.hxx>
#include <Geom_ElementarySurface.hxx>
#include <BRepAdaptor_Curve.hxx>
#include <Geom_BSplineCurve.hxx>
#include <Geom_BSplineSurface.hxx>
#include <Geom_BezierCurve.hxx>
#include <Geom_BezierSurface.hxx>
#include <Geom_Circle.hxx>
#include <Geom_ConicalSurface.hxx>
#include <Geom_CylindricalSurface.hxx>
#include <Geom_Ellipse.hxx>
#include <Geom_Line.hxx>
#include <Geom_OffsetCurve.hxx>
#include <Geom_OffsetSurface.hxx>
#include <Geom_Plane.hxx>
#include <Geom_SphericalSurface.hxx>
#include <Geom_SurfaceOfLinearExtrusion.hxx>
#include <Geom_SurfaceOfRevolution.hxx>
#include <Geom_ToroidalSurface.hxx>
#include <Geom_TrimmedCurve.hxx>
#include <Message_ProgressScope.hxx>
#include <NCollection_DataMap.hxx>
#include <Precision.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Vertex.hxx>
#include <Geom_RectangularTrimmedSurface.hxx>
#include <ShapeUpgrade_UnifySameDomain.hxx>
#include <TopExp.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_ShapeMapHasher.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListIteratorOfListOfShape.hxx>
#include <mutex>
#ifndef _WIN32
#include <OSD.hxx>
#include <Standard_ErrorHandler.hxx>
#include <signal.h>
#endif
#include <TopTools_ListOfShape.hxx>
#include <TopTools_MapOfShape.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Iterator.hxx>
#include <TopoDS.hxx>
#include <gp_Lin.hxx>
#include <gp_Trsf.hxx>

#include <algorithm>
#include <iterator>
#include <atomic>
#include <cmath>
#include <map>
#include <optional>
#include <vector>

#include "geom/cut_builder.h"
#include "geom/op_history.h"
#include "util/hardware_fault.h"
#include "util/thread_pool.h"

namespace geom {

// All three follow the same OCCT recipe: seed the arguments + tools, Build() to run it,
// then gate on IsDone() before handing back the result. IsDone()==false means the kernel
// could not produce a valid result (e.g. non-manifold inputs, an empty intersection); we
// return a default-constructed (null) TopoDS_Shape so the caller can detect emptiness
// instead of crashing — the same contained-failure contract boolean.py enforces.
//
// PARALLELISM: OCCT booleans are single-threaded by default. We drive them through the
// DEFERRED API (default-construct → SetArguments/SetTools → SetRunParallel → Build)
// rather than the eager 2-arg constructor, because the constructor runs the op immediately
// so a later SetRunParallel would be a no-op. Parallel mode lets the BOPDS face-face
// intersection use the OCCT thread pool — a real win for tool-heavy ops like a bolt-circle
// cut. SMALL ops (box×box, single hole) stay serial: multi-agent boxes oversubscribe TBB
// when every tiny cut spins a pool (profiling showed ~35% self-time in
// syscall/lock/yield under load-16). Gate on total face count / tool count.
//
// NON-DESTRUCTIVE: without it an OCCT BOP may mutate its ARGUMENT shapes in place
// (tolerance refinement on the shared TShapes) while building the result. The compile
// checkpoints (document.h CompileCache) and the body tessellation cache both hold live
// TShapes across compiles, so an in-place tolerance bump would silently edit cached
// inputs. SetNonDestructive(true) makes the op copy-on-touch instead — the RESULT shape
// is geometrically identical either way; only the inputs are left untouched.
namespace {
// Count the solids in a shape (a single solid → 1, a disjoint compound → N).
int solid_count(const TopoDS_Shape& s) {
    int n = 0;
    for (TopExp_Explorer ex(s, TopAbs_SOLID); ex.More(); ex.Next()) ++n;
    return n;
}

int count_of(const TopoDS_Shape& s, TopAbs_ShapeEnum kind) {
    if (s.IsNull()) return 0;
    TopTools_IndexedMapOfShape m;
    TopExp::MapShapes(s, kind, m);
    return m.Extent();
}

// 16 faces ≈ a box (6) + a modest tool. Bolt-circle tool unions and dense fillet
// bodies are well above this; pure box×box / single-hole cuts stay serial.
bool want_run_parallel(const TopoDS_Shape& a, const TopoDS_Shape& b) {
    return !chudware::pool::in_forked_child() &&
           count_of(a, TopAbs_FACE) + count_of(b, TopAbs_FACE) >= 16;
}

bool want_run_parallel_list(const TopTools_ListOfShape& args,
                            const TopTools_ListOfShape& tls) {
    if (chudware::pool::in_forked_child()) return false;
    // Multi-tool ops (fuse_many/cut_many with ≥4 tools) almost always benefit.
    if (tls.Extent() >= 4) return true;
    int n = 0;
    for (TopTools_ListIteratorOfListOfShape it(args); it.More(); it.Next())
        n += count_of(it.Value(), TopAbs_FACE);
    for (TopTools_ListIteratorOfListOfShape it(tls); it.More(); it.Next())
        n += count_of(it.Value(), TopAbs_FACE);
    return n >= 16;
}

// Run a two-operand boolean in (optionally) parallel deferred form.
template <class Op>
TopoDS_Shape run_pair(const TopoDS_Shape& a, const TopoDS_Shape& b, bool* warned = nullptr,
                      bool outward = false) {
    if (a.IsNull()) return TopoDS_Shape();
    TopTools_ListOfShape args, tls;
    args.Append(a);
    if (!b.IsNull()) tls.Append(b);
    Op op;
    op.SetArguments(args);
    op.SetTools(tls);
    op.SetRunParallel(want_run_parallel(a, b) ? Standard_True : Standard_False);
    op.SetNonDestructive(Standard_True);  // never mutate cached argument TShapes (see above)
    if (outward) op.SetCheckInverted(Standard_False);
    op.Build();
    if (!op.IsDone()) return TopoDS_Shape();
    if (warned) *warned = op.HasWarnings();
    if (op_history_recording()) op_history_record(op.History());
    return op.Shape();
}
}  // namespace

TopoDS_Shape fuse(const TopoDS_Shape& a, const TopoDS_Shape& b) {
    if (b.IsNull()) return a;
    return run_pair<BRepAlgoAPI_Fuse>(a, b);
}

TopoDS_Shape fuse_unify(const TopoDS_Shape& a, const TopoDS_Shape& b) {
    return fuse_unify(a, b, BooleanAccept());
}

TopoDS_Shape fuse_unify(const TopoDS_Shape& a, const TopoDS_Shape& b, const BooleanAccept& accept,
                        bool outward, TopTools_MapOfShape* valid) {
    // Run fuse with the deferred API so we can inspect SectionEdges
    // before paying for UnifySameDomain (no-op / expensive walk when disjoint).
    if (b.IsNull()) return a;
    if (a.IsNull()) return TopoDS_Shape();
    TopTools_ListOfShape args, tls;
    args.Append(a);
    tls.Append(b);
    BRepAlgoAPI_Fuse op;
    op.SetArguments(args);
    op.SetTools(tls);
    op.SetRunParallel(want_run_parallel(a, b) ? Standard_True : Standard_False);
    op.SetNonDestructive(Standard_True);
    if (outward) op.SetCheckInverted(Standard_False);
    op.Build();
    if (!op.IsDone()) return TopoDS_Shape();
    if (op_history_recording()) op_history_record(op.History());
    TopoDS_Shape out = op.Shape();
    // An earlier version skipped unify when SectionEdges() was empty, but that shortcut misses the
    // FLUSH-WELD case: two solids sharing a coincident coplanar face (e.g. mirroring a body
    // about its own +X face) merge into one solid yet produce NO section edges — coincident
    // faces are "same domain", not a transversal intersection. That is exactly the case whose
    // now-coplanar side faces need collapsing. Gate on whether a weld actually happened: unify
    // iff the fuse reduced the solid count (flush contact OR overlap) or reported section
    // edges. Genuinely disjoint operands keep their solid count (compound of N) and still skip
    // the unify walk, so the skip-unify perf win survives.
    const TopTools_ListOfShape& se = op.SectionEdges();
    const bool merged = solid_count(out) < solid_count(a) + solid_count(b);
    if (se.IsEmpty() && !merged) return out;
    if (accept && !accept(out, op.HasWarnings())) return out;
    return valid ? unify_same_domain(out, a, *valid) : unify_same_domain(out);
}

namespace {
// Two shapes that do not meet, in one compound with the solids in the order BRepAlgoAPI_Fuse
// leaves them: loose solids first, then what the operands that are compounds hold.
TopoDS_Shape gather(const TopoDS_Shape& a, const TopoDS_Shape& b) {
    TopoDS_Compound all;
    BRep_Builder builder;
    builder.MakeCompound(all);
    for (const TopoDS_Shape* s : {&a, &b})
        if (s->ShapeType() != TopAbs_COMPOUND) builder.Add(all, *s);
    for (const TopoDS_Shape* s : {&a, &b})
        if (s->ShapeType() == TopAbs_COMPOUND)
            for (TopoDS_Iterator it(*s); it.More(); it.Next()) builder.Add(all, it.Value());
    return all;
}

bool solid_or_solids(const TopoDS_Shape& s) {
    if (s.ShapeType() == TopAbs_SOLID) return true;
    if (s.ShapeType() != TopAbs_COMPOUND) return false;
    for (TopoDS_Iterator it(s); it.More(); it.Next())
        if (it.Value().ShapeType() != TopAbs_SOLID) return false;
    return true;
}
}  // namespace

TopoDS_Shape fuse_all(const std::vector<TopoDS_Shape>& parts) {
    if (parts.size() < 2) return parts.empty() ? TopoDS_Shape() : parts.front();
    TopoDS_Shape sum;
    std::vector<Bnd_Box> boxes;  // of the parts in `sum`, while every one of them has a certain box
    bool bounded = true;
    for (const TopoDS_Shape& part : parts) {
        if (part.IsNull()) return TopoDS_Shape();
        Bnd_Box box;
        bounded = bounded && solid_or_solids(part) && enclosing_box(part, box);
        const bool clear = bounded && std::all_of(boxes.begin(), boxes.end(),
                                                  [&](const Bnd_Box& b) { return b.IsOut(box); });
        if (sum.IsNull()) sum = part;
        else sum = clear ? gather(sum, part) : fuse_unify(sum, part);
        if (sum.IsNull()) return TopoDS_Shape();
        boxes.push_back(box);
    }
    return sum;
}

TopoDS_Shape fuse_touching(const TopoDS_Shape& a, const TopoDS_Shape& b, double va, double vb) {
    if (a.IsNull() || b.IsNull()) return TopoDS_Shape();
    // Both volumes, to B-spline integration accuracy; a fuse that lost any material fails it.
    auto holds_both = [&](const TopoDS_Shape& s) {
        if (s.IsNull() || solid_count(s) != solid_count(a)) return false;
        GProp_GProps g;
        BRepGProp::VolumeProperties(s, g);
        return std::abs(g.Mass() - (va + vb)) <= 1e-5 * (va + vb) &&
               BRepCheck_Analyzer(s).IsValid();
    };
    TopTools_ListOfShape args, tls;
    args.Append(a);
    tls.Append(b);
    // Exact first; then snapping within a micron; then gluing on the shared face. Which one
    // gets a coincident curved boundary right depends on the shapes.
    for (int attempt = 0; attempt < 3; ++attempt) {
        BRepAlgoAPI_Fuse op;
        op.SetArguments(args);
        op.SetTools(tls);
        if (attempt == 1) op.SetFuzzyValue(1e-3);
        if (attempt == 2) op.SetGlue(BOPAlgo_GlueShift);
        op.SetRunParallel(want_run_parallel(a, b) ? Standard_True : Standard_False);
        op.SetNonDestructive(Standard_True);
        op.Build();
        if (!op.IsDone() || op.HasErrors() || !holds_both(op.Shape())) continue;
        if (op_history_recording()) op_history_record(op.History());
        return op.Shape();
    }
    return TopoDS_Shape();
}

TopoDS_Shape cut(const TopoDS_Shape& a, const TopoDS_Shape& b, bool outward) {
    // Cut is asymmetric: the result is a's material with b removed (a − b).
    if (b.IsNull()) return a;
    return run_pair<CutOperation>(a, b, nullptr, outward);
}

TopoDS_Shape cut_unify(const TopoDS_Shape& a, const TopoDS_Shape& b) {
    return cut_unify(a, b, BooleanAccept());
}

TopoDS_Shape cut_unify(const TopoDS_Shape& a, const TopoDS_Shape& b, const BooleanAccept& accept,
                      bool outward, TopTools_MapOfShape* valid) {
    // A cut tool flush with an existing face (a pocket floor level with a step, a slot
    // through a wall joint) leaves the survivors of that face split along the tool's
    // boundary; build123d's BuildPart subtract runs clean() for the same reason.
    if (b.IsNull()) return a;
    bool warned = false;
    const TopoDS_Shape out = run_pair<CutOperation>(a, b, &warned, outward);
    if (out.IsNull() || (accept && !accept(out, warned))) return out;
    return valid ? unify_same_domain(out, a, *valid) : unify_same_domain(out);
}

// Multi-argument fuse/cut. The modern BRepAlgoAPI_BooleanOperation API takes the operands
// as two lists (Arguments + Tools) and runs ONE BOPDS intersection over the whole set —
// the union/difference is computed in a single pass instead of N pairwise rebuilds. We put
// `base` in Arguments and every replicated instance in Tools: Fuse(args, tools) = the union
// of all; Cut(args, tools) = base minus the union of all tools. Both are exactly what the
// pairwise loop produced, just without the O(N²) re-traversal of the growing accumulator.
TopoDS_Shape fuse_many(const TopoDS_Shape& base, const std::vector<TopoDS_Shape>& tools) {
    TopTools_ListOfShape args, tls;
    args.Append(base);
    for (const auto& t : tools)
        if (!t.IsNull()) tls.Append(t);
    if (tls.IsEmpty()) return base;  // nothing to add
    BRepAlgoAPI_Fuse op;
    op.SetArguments(args);
    op.SetTools(tls);
    op.SetRunParallel(want_run_parallel_list(args, tls) ? Standard_True : Standard_False);
    op.SetNonDestructive(Standard_True);  // never mutate cached argument TShapes (see above)
    op.Build();
    if (!op.IsDone()) return TopoDS_Shape();
    if (op_history_recording()) op_history_record(op.History());
    return op.Shape();
}

namespace {

// Adds the solids of `shape`, looking into compounds; false when it holds anything else.
bool collect_solids(const TopoDS_Shape& shape, std::vector<TopoDS_Shape>& solids) {
    if (shape.IsNull()) return false;
    if (shape.ShapeType() == TopAbs_SOLID) {
        solids.push_back(shape);
        return true;
    }
    if (shape.ShapeType() != TopAbs_COMPOUND) return false;
    for (TopoDS_Iterator it(shape); it.More(); it.Next())
        if (!collect_solids(it.Value(), solids)) return false;
    return true;
}

// Whether the boxes of the solids all miss each other.
bool all_apart(const std::vector<TopoDS_Shape>& solids) {
    std::vector<Bnd_Box> boxes(solids.size());
    for (std::size_t i = 0; i < solids.size(); ++i)
        if (!enclosing_box(solids[i], boxes[i]) || boxes[i].IsOpen()) return false;
    std::sort(boxes.begin(), boxes.end(), [](const Bnd_Box& a, const Bnd_Box& b) {
        return a.CornerMin().X() < b.CornerMin().X();
    });
    for (std::size_t i = 0; i < boxes.size(); ++i) {
        const double end = boxes[i].CornerMax().X();
        for (std::size_t j = i + 1; j < boxes.size() && boxes[j].CornerMin().X() <= end; ++j)
            if (!boxes[i].IsOut(boxes[j])) return false;
    }
    return true;
}

}  // namespace

TopoDS_Shape combine_tools(const std::vector<TopoDS_Shape>& tools) {
    if (tools.empty()) return TopoDS_Shape();
    if (tools.size() == 1) return tools.front();
    std::vector<TopoDS_Shape> solids;
    if (std::all_of(tools.begin(), tools.end(),
                    [&](const TopoDS_Shape& t) { return collect_solids(t, solids); }) &&
        all_apart(solids)) {
        TopoDS_Compound together;
        BRep_Builder builder;
        builder.MakeCompound(together);
        for (const TopoDS_Shape& solid : solids) builder.Add(together, solid);
        return together;
    }
    return fuse_many(tools.front(), std::vector<TopoDS_Shape>(tools.begin() + 1, tools.end()));
}

TopoDS_Shape cut_many(const TopoDS_Shape& base, const std::vector<TopoDS_Shape>& tools) {
    TopTools_ListOfShape args, tls;
    args.Append(base);
    for (const auto& t : tools)
        if (!t.IsNull()) tls.Append(t);
    if (tls.IsEmpty()) return base;  // nothing to remove
    CutOperation op;
    op.SetArguments(args);
    op.SetTools(tls);
    op.SetRunParallel(want_run_parallel_list(args, tls) ? Standard_True : Standard_False);
    op.SetNonDestructive(Standard_True);  // never mutate cached argument TShapes (see above)
    op.Build();
    if (!op.IsDone()) return TopoDS_Shape();
    if (op_history_recording()) op_history_record(op.History());
    return op.Shape();
}

TopoDS_Shape common(const TopoDS_Shape& a, const TopoDS_Shape& b) {
    if (a.IsNull() || b.IsNull()) return TopoDS_Shape();
    return run_pair<BRepAlgoAPI_Common>(a, b);
}

PairSplit split_pair(const TopoDS_Shape& a, const TopoDS_Shape& b, double fuzzy,
                     bool want_b_minus_a, const Message_ProgressRange& progress) {
    PairSplit out;
    if (a.IsNull() || b.IsNull()) return out;
    Message_ProgressScope steps(progress, nullptr, want_b_minus_a ? 4 : 3);
    TopTools_ListOfShape args;
    args.Append(a);
    args.Append(b);
    BOPAlgo_PaveFiller filler;
    filler.SetArguments(args);
    if (fuzzy > 0.0) filler.SetFuzzyValue(fuzzy);
    filler.SetNonDestructive(Standard_True);  // never mutate cached argument TShapes
    filler.Perform(steps.Next());
    if (filler.HasErrors() || steps.UserBreak()) return out;
    BRepAlgoAPI_Common common_op(a, b, filler, steps.Next());
    if (common_op.IsDone()) out.common = common_op.Shape();
    BRepAlgoAPI_Cut cut_ab(a, b, filler, /*bFWD=*/Standard_True, steps.Next());
    if (cut_ab.IsDone()) out.a_minus_b = cut_ab.Shape();
    if (want_b_minus_a) {
        BRepAlgoAPI_Cut cut_ba(a, b, filler, /*bFWD=*/Standard_False, steps.Next());
        if (cut_ba.IsDone()) out.b_minus_a = cut_ba.Shape();
    }
    return out;
}

bool is_degenerate_patch(const TopoDS_Face& face) {
    for (TopExp_Explorer ex(face, TopAbs_EDGE); ex.More(); ex.Next())
        if (BRep_Tool::Degenerated(TopoDS::Edge(ex.Current()))) return true;
    return false;
}

namespace {

// The elementary surface under `face` with its axis in world coordinates, or null when the
// face is not on a U-periodic elementary surface (cylinder, cone, sphere, torus).
Handle(Geom_ElementarySurface) periodic_basis(const TopoDS_Face& face, gp_Ax1& axis) {
    TopLoc_Location loc;
    Handle(Geom_Surface) surface = BRep_Tool::Surface(face, loc);
    while (auto trimmed = Handle(Geom_RectangularTrimmedSurface)::DownCast(surface))
        surface = trimmed->BasisSurface();
    Handle(Geom_ElementarySurface) basis = Handle(Geom_ElementarySurface)::DownCast(surface);
    if (basis.IsNull() || !basis->IsUPeriodic()) return {};
    axis = basis->Position().Axis().Transformed(loc.Transformation());
    return basis;
}

// Two faces on distinct periodic surfaces that share an axis line but run it in opposite
// directions. UnifySameDomain treats them as one domain and re-expresses the second face's
// pcurves on the first one's reversed parameterisation; its contour walk
// (RelocatePCurvesToNewUorigin) then finds no edge continuing the contour. OCCT 7.9.1, which
// Fedora ships as its 7.9.3 package, never leaves that walk: a 2 mm pad arc made exactly
// concentric with a hole spun one engine thread for over 20 minutes (TBOT btn_clamp_R,
// 2026-11-17). Upstream 7.9.3 ends the contour there and leaves the pair unmerged, so not
// merging it is the 7.9.3 result on every platform.
bool reversed_coaxial(const TopoDS_Face& a, const TopoDS_Face& b) {
    gp_Ax1 axis_a, axis_b;
    const Handle(Geom_ElementarySurface) sa = periodic_basis(a, axis_a);
    const Handle(Geom_ElementarySurface) sb = periodic_basis(b, axis_b);
    if (sa.IsNull() || sb.IsNull() || sa == sb) return false;
    constexpr double kAngular = 1e-6, kLinear = 1e-4;  // lenient: a false match only skips a merge
    if (!axis_a.IsOpposite(axis_b, kAngular)) return false;
    return gp_Lin(axis_a).Distance(axis_b.Location()) < kLinear;
}

// Visits every edge joining a reversed_coaxial pair until `visit` returns false.
template <class F>
void for_each_reversed_coaxial_edge(const TopoDS_Shape& input, F&& visit) {
    TopTools_IndexedDataMapOfShapeListOfShape edge_faces;
    TopExp::MapShapesAndUniqueAncestors(input, TopAbs_EDGE, TopAbs_FACE, edge_faces);
    for (int i = 1; i <= edge_faces.Extent(); ++i) {
        const TopTools_ListOfShape& faces = edge_faces(i);
        if (faces.Extent() != 2) continue;
        const TopoDS_Face& a = TopoDS::Face(faces.First());
        const TopoDS_Face& b = TopoDS::Face(faces.Last());
        if (reversed_coaxial(a, b) && !visit(edge_faces.FindKey(i))) return;
    }
}

}  // namespace

void keep_unsafe_merges(ShapeUpgrade_UnifySameDomain& unify, const TopoDS_Shape& input) {
    // Degenerate patches: upstream added a null-pcurve check in 7.9.3, but Fedora's 7.9.3-2
    // package does not carry it (its sources are 7.9.1): keep this guard. OCCT 7.9.1
    // evaluates every boundary pcurve of a merge on the reference face (ComputeMinEdgeSize)
    // without a null check. A degenerated edge of another face in the merge has no pcurve
    // there: a non-planar reference skips degenerated edges when transforming pcurves, and a
    // planar reference derives pcurves from the 3D curve, which a degenerated edge lacks.
    // Merging any face that has a degenerated edge (a fillet corner patch, or a planar face
    // a fillet left one on) dereferences a null pcurve and kills the process. Keeping every
    // edge of such a face leaves it unmerged; every other face still unifies.
    for (TopExp_Explorer fx(input, TopAbs_FACE); fx.More(); fx.Next()) {
        if (!is_degenerate_patch(TopoDS::Face(fx.Current()))) continue;
        for (TopExp_Explorer ex(fx.Current(), TopAbs_EDGE); ex.More(); ex.Next())
            unify.KeepShape(ex.Current());
    }
    // Reversed coaxial periodic faces: keeping their shared edges keeps them apart.
    for_each_reversed_coaxial_edge(input, [&](const TopoDS_Shape& edge) {
        unify.KeepShape(edge);
        return true;
    });
}

bool has_unsafe_merge(const TopoDS_Shape& input) {
    for (TopExp_Explorer fx(input, TopAbs_FACE); fx.More(); fx.Next())
        if (is_degenerate_patch(TopoDS::Face(fx.Current()))) return true;
    bool found = false;
    for_each_reversed_coaxial_edge(input, [&](const TopoDS_Shape&) {
        found = true;
        return false;
    });
    return found;
}

namespace {

// Whether UnifySameDomain could join two faces that share an edge. Exact for planes and
// cylinders, which are nearly every face of a machined part; any other pair may join. The
// tolerances are far looser than the algorithm's own (1e-7 mm, 1e-12 rad), so rounding here
// can only answer "may".
bool faces_may_join(const TopoDS_Face& a, const TopoDS_Face& b) {
    constexpr double kAngular = 1e-6, kLinear = 1e-4;
    TopLoc_Location la, lb;
    Handle(Geom_Surface) sa = BRep_Tool::Surface(a, la), sb = BRep_Tool::Surface(b, lb);
    if (sa.IsNull() || sb.IsNull() || (sa == sb && la == lb)) return true;
    if (auto trimmed = Handle(Geom_RectangularTrimmedSurface)::DownCast(sa))
        sa = trimmed->BasisSurface();
    if (auto trimmed = Handle(Geom_RectangularTrimmedSurface)::DownCast(sb))
        sb = trimmed->BasisSurface();
    const auto plane_a = Handle(Geom_Plane)::DownCast(sa);
    const auto plane_b = Handle(Geom_Plane)::DownCast(sb);
    const auto cyl_a = Handle(Geom_CylindricalSurface)::DownCast(sa);
    const auto cyl_b = Handle(Geom_CylindricalSurface)::DownCast(sb);
    if (!plane_a.IsNull() && !plane_b.IsNull()) {
        const gp_Pln pa = plane_a->Pln().Transformed(la.Transformation());
        const gp_Pln pb = plane_b->Pln().Transformed(lb.Transformation());
        return pa.Axis().Direction().IsParallel(pb.Axis().Direction(), kAngular) &&
               pa.Distance(pb.Location()) < kLinear;
    }
    if (!cyl_a.IsNull() && !cyl_b.IsNull()) {
        const gp_Cylinder ca = cyl_a->Cylinder().Transformed(la.Transformation());
        const gp_Cylinder cb = cyl_b->Cylinder().Transformed(lb.Transformation());
        return std::abs(ca.Radius() - cb.Radius()) < kLinear &&
               ca.Axis().Direction().IsParallel(cb.Axis().Direction(), kAngular) &&
               gp_Lin(ca.Axis()).Distance(cb.Location()) < kLinear;
    }
    return !((!plane_a.IsNull() && !cyl_b.IsNull()) || (!cyl_a.IsNull() && !plane_b.IsNull()));
}

// Whether UnifySameDomain could join two edges that meet at a vertex no other edge uses.
// Exact for lines and circles; the tolerances are loose as in faces_may_join.
bool edges_may_join(const TopoDS_Edge& a, const TopoDS_Edge& b) {
    constexpr double kAngular = 1e-6, kLinear = 1e-4;
    double first, last;
    TopLoc_Location la, lb;
    Handle(Geom_Curve) ca = BRep_Tool::Curve(a, la, first, last);
    Handle(Geom_Curve) cb = BRep_Tool::Curve(b, lb, first, last);
    if (ca.IsNull() || cb.IsNull()) return true;
    if (auto trimmed = Handle(Geom_TrimmedCurve)::DownCast(ca)) ca = trimmed->BasisCurve();
    if (auto trimmed = Handle(Geom_TrimmedCurve)::DownCast(cb)) cb = trimmed->BasisCurve();
    const auto line_a = Handle(Geom_Line)::DownCast(ca), line_b = Handle(Geom_Line)::DownCast(cb);
    const auto circ_a = Handle(Geom_Circle)::DownCast(ca);
    const auto circ_b = Handle(Geom_Circle)::DownCast(cb);
    if (!line_a.IsNull() && !line_b.IsNull())
        return line_a->Lin().Direction().Transformed(la.Transformation()).IsParallel(
            line_b->Lin().Direction().Transformed(lb.Transformation()), kAngular);
    if (!circ_a.IsNull() && !circ_b.IsNull())
        return circ_a->Location().Transformed(la.Transformation()).Distance(
                   circ_b->Location().Transformed(lb.Transformation())) < kLinear;
    return !((!line_a.IsNull() && !circ_b.IsNull()) || (!circ_a.IsNull() && !line_b.IsNull()));
}

}  // namespace

bool nothing_to_unify(const TopoDS_Shape& s) {
    // UnifySameDomain joins faces only across an edge that exactly two faces use, and edges
    // only at a vertex that exactly two edges use.
    TopTools_IndexedDataMapOfShapeListOfShape users;
    TopExp::MapShapesAndAncestors(s, TopAbs_EDGE, TopAbs_FACE, users);
    for (int i = 1; i <= users.Extent(); ++i) {
        const TopTools_ListOfShape& faces = users(i);
        if (faces.Extent() != 2 || faces.First().IsSame(faces.Last())) continue;
        if (faces_may_join(TopoDS::Face(faces.First()), TopoDS::Face(faces.Last()))) return false;
    }
    users.Clear();
    TopExp::MapShapesAndUniqueAncestors(s, TopAbs_VERTEX, TopAbs_EDGE, users);
    for (int i = 1; i <= users.Extent(); ++i) {
        const TopTools_ListOfShape& edges = users(i);
        if (edges.Extent() != 2) continue;
        if (edges_may_join(TopoDS::Edge(edges.First()), TopoDS::Edge(edges.Last()))) return false;
    }
    return true;
}

// Each group gets a BRepCheck of its own. BRepCheck's parallel mode keeps one state per wire, and
// called valid faces that share a wire invalid.
bool faces_valid(const std::vector<TopoDS_Face>& faces) {
    constexpr std::size_t kGroup = 16;
    const int groups = static_cast<int>((faces.size() + kGroup - 1) / kGroup);
    std::atomic<bool> valid{true};
    const auto check = [&](int group) {
        if (!valid) return;
        BRep_Builder builder;
        TopoDS_Compound part;
        builder.MakeCompound(part);
        const std::size_t first = group * kGroup;
        for (std::size_t i = first; i < std::min(first + kGroup, faces.size()); ++i)
            builder.Add(part, faces[i]);
        try {
            if (!BRepCheck_Analyzer(part).IsValid()) valid = false;
        } catch (const Standard_Failure&) {
            valid = false;
        }
    };
    if (groups < 3 || chudware::pool::in_forked_child())
        for (int group = 0; group < groups; ++group) check(group);
    else
        chudware::pool::shared().parallel_for(groups, check);
    return valid;
}

namespace {
// `solid` without the cavities made only of `old` faces. BRepCheck classifies every cavity
// against the outer shell and each other, which took most of the time on a frame of closed
// tubes. A cavity that still has all its faces is still enclosed by the material around it,
// and by this solid's if it is out of reach of the `others`.
TopoDS_Shape without_old_cavities(const TopoDS_Shape& solid, const TopTools_MapOfShape& old,
                                  const std::vector<Bnd_Box>& others) {
    TopTools_MapOfShape seen;
    for (TopExp_Explorer ex(solid, TopAbs_FACE); ex.More(); ex.Next())
        if (!seen.Add(ex.Current())) return solid;  // a repeated face: BRepCheck reports it
    TopoDS_Shape largest;  // the outer shell, if the box of its corners tells; it always stays
    double size = -1.0;
    std::vector<Bnd_Box> boxes;
    for (TopoDS_Iterator it(solid); it.More(); it.Next()) {
        Bnd_Box& corners = boxes.emplace_back();
        for (TopExp_Explorer v(it.Value(), TopAbs_VERTEX); v.More(); v.Next())
            corners.Add(BRep_Tool::Pnt(TopoDS::Vertex(v.Current())));
        const double extent = corners.IsVoid() ? 0.0 : corners.SquareExtent();
        if (extent > size) {
            size = extent;
            largest = it.Value();
        }
    }
    if (boxes.size() < 2) return solid;
    BRep_Builder builder;
    TopoDS_Solid out;
    builder.MakeSolid(out);
    std::size_t at = 0;
    for (TopoDS_Iterator it(solid); it.More(); it.Next(), ++at) {
        bool keep = it.Value().IsSame(largest);
        for (const Bnd_Box& other : others) keep = keep || !boxes[at].IsOut(other);
        for (TopExp_Explorer ex(it.Value(), TopAbs_FACE); ex.More() && !keep; ex.Next())
            keep = !old.Contains(ex.Current());
        if (keep) builder.Add(out, it.Value());
    }
    return out;
}

// BRepCheck compares every two wires of a face, which took seconds on a circuit board with a
// thousand holes. Only a face with more holes than this is checked in parts. Each part checks
// the outer wire again, which costs more than it saves on fewer holes unless the wires are simple,
// or unless there are so many edges (holes made of facets) that looking for each corner among all
// of them takes most of the time.
constexpr int kManyHoles = 64;
constexpr int kManySimpleHoles = 16, kSimpleWire = 8;
constexpr int kManyEdges = 512;

// BRepCheck_Analyzer keeps its findings for every part of the shape until it is done, 13 KB for
// each face of an imported mesh. Past this many faces it gets them in groups.
constexpr int kManyFaces = 1024;

bool has_many_holes(const TopoDS_Face& face) {
    const int wires = face.NbChildren();
    if (wires <= kManySimpleHoles || Handle(Geom_Plane)::DownCast(BRep_Tool::Surface(face)).IsNull())
        return false;
    if (wires > kManyHoles) return true;
    int edges = 0, longest = 0;
    for (TopoDS_Iterator wire(face); wire.More(); wire.Next()) {
        edges += wire.Value().NbChildren();
        longest = std::max(longest, wire.Value().NbChildren());
    }
    return longest <= kSimpleWire || (edges > kManyEdges && longest * 8 < edges);
}

// The wires `face` has in common with faces of `body` on the same surface, by their edges: a
// boolean rebuilds the wires of a face it changes, but keeps the edges it does not touch.
class SharedWires {
public:
    SharedWires(const TopoDS_Face& face, const TopoDS_Shape& body) {
        TopLoc_Location at, here;
        const Handle(Geom_Surface) surface = BRep_Tool::Surface(face, at);
        int faces = 0;
        for (TopExp_Explorer ex(body, TopAbs_FACE); ex.More(); ex.Next()) {
            const TopoDS_Face& other = TopoDS::Face(ex.Current());
            if (BRep_Tool::Surface(other, here) != surface || !here.IsEqual(at) ||
                BRep_Tool::Tolerance(other) != BRep_Tool::Tolerance(face))
                continue;
            ++faces;
            for (TopoDS_Iterator wire(other.Oriented(TopAbs_FORWARD)); wire.More(); wire.Next()) {
                for (TopoDS_Iterator edge(wire.Value()); edge.More(); edge.Next())
                    edges_.Bind(edge.Value(), {wires_.size(), edge.Value().Orientation()});
                wires_.push_back({faces, wire.Value().NbChildren()});
            }
        }
    }

    // The number of the face that has this wire, edge for edge, or 0.
    int face_with(const TopoDS_Shape& wire) const {
        std::size_t same = wires_.size();
        for (TopoDS_Iterator edge(wire); edge.More(); edge.Next()) {
            const Use* use = edges_.Seek(edge.Value());
            if (!use || use->orientation != edge.Value().Orientation() ||
                (same != wires_.size() && use->wire != same))
                return 0;
            same = use->wire;
        }
        return same != wires_.size() && wires_[same].edges == wire.NbChildren() ? wires_[same].face
                                                                                : 0;
    }

private:
    struct Use {
        std::size_t wire;
        TopAbs_Orientation orientation;
    };
    struct Wire {
        int face, edges;
    };
    NCollection_DataMap<TopoDS_Shape, Use, TopTools_ShapeMapHasher> edges_;
    std::vector<Wire> wires_;
};

// Adds faces that are all valid only if the flat `face` is, given that those of `valid` are:
// each has the outer wire and some of the holes. Holes whose boxes in the plane do not touch
// cannot cross or enclose each other, so only those that do have to be checked together, and
// not again when a face of `valid` has the same ones in the same outline. False, adding
// nothing, when checking the whole face is no slower.
bool add_in_parts(const TopoDS_Face& face, const TopoDS_Shape& valid,
                  std::vector<TopoDS_Face>& out) {
    constexpr int kFewHoles = 8;
    if (face.NbChildren() <= kFewHoles ||
        Handle(Geom_Plane)::DownCast(BRep_Tool::Surface(face)).IsNull())
        return false;
    gp_Trsf flat;
    flat.SetTransformation(Handle(Geom_Plane)::DownCast(BRep_Tool::Surface(face))->Position());
    struct Wire {
        TopoDS_Shape shape;
        double x0, y0, x1, y1;
        std::size_t group;
    };
    std::vector<Wire> wires;
    const TopoDS_Shape forward = face.Oriented(TopAbs_FORWARD);
    for (TopoDS_Iterator it(forward); it.More(); it.Next()) {
        Bnd_Box box;
        BRepBndLib::Add(it.Value().Moved(TopLoc_Location(flat)), box, Standard_False);
        double z0, z1;
        Wire& w = wires.emplace_back();
        w.shape = it.Value();
        box.Get(w.x0, w.y0, z0, w.x1, w.y1, z1);  // throws when void: then all is checked
    }
    const auto size = [](const Wire& w) { return (w.x1 - w.x0) * (w.y1 - w.y0); };
    std::iter_swap(wires.begin(), std::max_element(wires.begin(), wires.end(),
        [&](const Wire& a, const Wire& b) { return size(a) < size(b); }));  // the outer wire
    std::sort(wires.begin() + 1, wires.end(),
              [](const Wire& a, const Wire& b) { return a.x0 < b.x0; });
    for (std::size_t i = 0; i < wires.size(); ++i) wires[i].group = i;
    const auto group_of = [&](std::size_t i) {
        while (wires[i].group != i) i = wires[i].group = wires[wires[i].group].group;
        return i;
    };
    for (std::size_t i = 1; i < wires.size(); ++i)
        for (std::size_t k = i + 1; k < wires.size() && wires[k].x0 <= wires[i].x1; ++k)
            if (wires[k].y0 <= wires[i].y1 && wires[k].y1 >= wires[i].y0)
                wires[group_of(k)].group = group_of(i);
    std::map<std::size_t, std::vector<std::size_t>> groups;
    for (std::size_t i = 1; i < wires.size(); ++i) groups[group_of(i)].push_back(i);

    const SharedWires shared(face, valid);
    bool skipped = false;
    if (const int home = shared.face_with(wires[0].shape))
        for (auto group = groups.begin(); group != groups.end();) {
            const bool checked = std::all_of(group->second.begin(), group->second.end(),
                [&](std::size_t i) { return shared.face_with(wires[i].shape) == home; });
            skipped = skipped || checked;
            group = checked ? groups.erase(group) : std::next(group);
        }
    if (!skipped && !has_many_holes(face)) return false;

    BRep_Builder builder;
    TopoDS_Shape part;
    int holes = 0, edges = 0;
    const int enough_edges = std::max(kManyEdges / 4, 2 * wires[0].shape.NbChildren());
    const auto finish = [&] {
        if (holes) out.push_back(TopoDS::Face(part.Oriented(face.Orientation())));
        holes = edges = 0;
    };
    for (const auto& [first, members] : groups) {
        if (holes == 0) {
            part = forward.EmptyCopied();
            builder.Add(part, wires[0].shape);
        }
        for (const std::size_t i : members) {
            builder.Add(part, wires[i].shape);
            edges += wires[i].shape.NbChildren();
        }
        holes += static_cast<int>(members.size());
        if (holes >= kManyHoles / 4 || edges >= enough_edges) finish();
    }
    finish();
    return true;
}

// BRepCheck of a compound of faces, given that those of `valid` are.
bool new_faces_valid(const TopoDS_Compound& faces, const TopoDS_Shape& valid) {
    std::vector<TopoDS_Face> parts;
    for (TopoDS_Iterator it(faces); it.More(); it.Next()) {
        const TopoDS_Face& face = TopoDS::Face(it.Value());
        if (!add_in_parts(face, valid, parts)) parts.push_back(face);
    }
    return faces_valid(parts);
}
}  // namespace

namespace {
// Whether `shell` certainly passes BRepCheck: connected, with every edge used once in each
// direction. BRepCheck_Shell itself walks all edges of a face again for each of them.
bool surely_closed(const TopoDS_Shape& shell) {
    struct Use {
        int face;
        TopAbs_Orientation orientation;
        bool paired;
    };
    NCollection_DataMap<TopoDS_Shape, Use, TopTools_ShapeMapHasher> uses;
    TopTools_MapOfShape seen;
    std::vector<int> link;  // of each face, one it hangs together with
    const auto first = [&](int face) {
        while (link[face] != face) face = link[face] = link[link[face]];
        return face;
    };
    const auto oriented = [](const TopoDS_Shape& s) {
        return s.Orientation() == TopAbs_FORWARD || s.Orientation() == TopAbs_REVERSED;
    };
    for (TopExp_Explorer face(shell, TopAbs_FACE); face.More(); face.Next()) {
        if (!oriented(face.Current()) || !seen.Add(face.Current())) return false;
        const int at = static_cast<int>(link.size());
        link.push_back(at);
        for (TopExp_Explorer edge(face.Current(), TopAbs_EDGE); edge.More(); edge.Next()) {
            if (!oriented(edge.Current())) return false;
            const Use use{at, edge.Current().Orientation(), false};
            Use* other = uses.ChangeSeek(edge.Current());
            if (!other) {
                uses.Bind(edge.Current(), use);
                continue;
            }
            if (other->paired || other->orientation == use.orientation) return false;
            other->paired = true;
            link[first(other->face)] = first(at);
        }
    }
    for (decltype(uses)::Iterator it(uses); it.More(); it.Next())
        if (!it.Value().paired && !BRep_Tool::Degenerated(TopoDS::Edge(it.Key()))) return false;
    for (std::size_t face = 1; face < link.size(); ++face)
        if (first(static_cast<int>(face)) != first(0)) return false;
    return !link.empty();
}
}  // namespace

bool brep_valid(const TopoDS_Shape& s) {
    bool many = false;
    int faces = 0;
    for (TopExp_Explorer ex(s, TopAbs_FACE); ex.More() && !many; ex.Next())
        many = ++faces > kManyFaces || has_many_holes(TopoDS::Face(ex.Current()));
    if (many) {
        BRep_Builder builder;
        TopoDS_Compound none;
        builder.MakeCompound(none);
        if (valid_except_shared_faces(s, none)) return true;
    }
    return BRepCheck_Analyzer(s).IsValid();
}

bool valid_except_shared_faces(const TopoDS_Shape& result, const TopoDS_Shape& target) {
    if (result.IsNull() || target.IsNull()) return false;
    try {
        TopTools_MapOfShape shared;
        for (TopExp_Explorer ex(target, TopAbs_FACE); ex.More(); ex.Next()) shared.Add(ex.Current());
        BRep_Builder builder;
        TopoDS_Compound fresh;
        builder.MakeCompound(fresh);
        // The checks BRepCheck_Analyzer makes above the faces, solid by solid.
        const auto solid_ok = [&](const TopoDS_Shape& solid) {
            std::vector<Bnd_Box> others;
            if (solid.NbChildren() > 1)
                for (TopExp_Explorer ex(result, TopAbs_SOLID); ex.More(); ex.Next())
                    if (!ex.Current().IsSame(solid))
                        BRepBndLib::Add(ex.Current(), others.emplace_back(), Standard_False);
            Handle(BRepCheck_Solid) whole =
                new BRepCheck_Solid(TopoDS::Solid(without_old_cavities(solid, shared, others)));
            if (whole->Status().First() != BRepCheck_NoError) return false;
            for (TopoDS_Iterator shells(solid); shells.More(); shells.Next()) {
                const TopoDS_Shape& shell = shells.Value();
                if (shell.ShapeType() != TopAbs_SHELL) return false;
                if (!surely_closed(shell)) {
                    Handle(BRepCheck_Shell) check = new BRepCheck_Shell(TopoDS::Shell(shell));
                    check->InContext(solid);
                    if (check->Status().First() != BRepCheck_NoError) return false;
                    for (BRepCheck_ListIteratorOfListOfStatus st(check->StatusOnShape(solid));
                         st.More(); st.Next())
                        if (st.Value() != BRepCheck_NoError) return false;
                }
                for (TopoDS_Iterator faces(shell); faces.More(); faces.Next()) {
                    if (faces.Value().ShapeType() != TopAbs_FACE) return false;
                    if (!shared.Contains(faces.Value())) builder.Add(fresh, faces.Value());
                }
            }
            return true;
        };
        if (result.ShapeType() == TopAbs_SOLID) {
            if (!solid_ok(result)) return false;
        } else if (result.ShapeType() == TopAbs_COMPOUND) {
            for (TopoDS_Iterator solids(result); solids.More(); solids.Next())
                if (solids.Value().ShapeType() != TopAbs_SOLID || !solid_ok(solids.Value()))
                    return false;
        } else {
            return false;
        }
        return new_faces_valid(fresh, target);
    } catch (const Standard_Failure&) {
        return false;
    }
}

namespace {
// The faces of `before` that UnifySameDomain left alone on the way to `after`. It also edits
// edges and vertices of the faces it merges in place, so a face touching one of those is out.
TopoDS_Compound untouched_faces(const TopoDS_Shape& before, const TopoDS_Shape& after) {
    TopTools_MapOfShape kept, edited;
    for (TopExp_Explorer ex(after, TopAbs_FACE); ex.More(); ex.Next()) kept.Add(ex.Current());
    for (TopExp_Explorer ex(before, TopAbs_FACE); ex.More(); ex.Next())
        if (!kept.Contains(ex.Current()))
            for (TopExp_Explorer v(ex.Current(), TopAbs_VERTEX); v.More(); v.Next())
                edited.Add(v.Current());
    BRep_Builder builder;
    TopoDS_Compound out;
    builder.MakeCompound(out);
    for (TopExp_Explorer ex(before, TopAbs_FACE); ex.More(); ex.Next()) {
        bool touched = !kept.Contains(ex.Current());
        for (TopExp_Explorer v(ex.Current(), TopAbs_VERTEX); v.More() && !touched; v.Next())
            touched = edited.Contains(v.Current());
        if (!touched) builder.Add(out, ex.Current());
    }
    return out;
}

TopoDS_Shape unify(const TopoDS_Shape& s, const TopoDS_Shape* target, TopTools_MapOfShape* valid) {
    if (s.IsNull()) return s;
    // Most features leave nothing to merge. Returning the shape itself then also lets the next
    // feature share its untouched faces instead of a fresh copy of every one.
    if (nothing_to_unify(s)) return s;
    // On an invalid solid (a boolean that went wrong upstream) UnifySameDomain can loop
    // merging faces without bound: a cut on a BRepCheck-invalid finger part grew hostd to
    // the 20 GB scope limit and the kernel killed it, taking every open document with it.
    // An invalid shape is returned as it is; callers that care report it as invalid.
    const bool checked =
        valid && valid->Contains(*target) && valid_except_shared_faces(s, *target);
    if (!checked && !brep_valid(s)) return s;
    try {
        // UnifySameDomain edits sub-shapes of its INPUT in place even in its default "safe
        // input" mode: it hangs temporary pcurves on the existing edges of the faces it
        // merges and re-ranges them (BRep_Builder::UpdateEdge/Range), and can re-seat a
        // reference face's surface. A NonDestructive boolean shares every untouched
        // face/edge TShape with its argument, i.e. with the compiler's cached checkpoints,
        // so unifying a boolean's output in place rewrote cached prefix shapes. c259
        // (6-axis base_revD, 2026-10-12): a slot cut, then deleting it, restored a
        // BRepCheck-invalid prefix 9 cm^3 larger, which the agent then saved. Unify a
        // topology copy; geometry handles stay shared (the algorithm copies curves before
        // transforming them).
        BRepBuilderAPI_Copy copier(s, Standard_False, Standard_False);
        const TopoDS_Shape work = copier.Shape();
        if (work.IsNull()) return s;
        // Unify faces AND edges sharing a domain (concatBSplines=false): the seam between
        // two flush coplanar faces collapses to one face, matching build123d's clean().
        ShapeUpgrade_UnifySameDomain up(work, Standard_True, Standard_True, Standard_False);
        keep_unsafe_merges(up, work);
        up.Build();
        TopoDS_Shape r = up.Shape();
        if (r.IsNull()) return s;
        // Merging only ever removes faces and edges. When none went, the copy is no better than
        // the shape itself, and it would make every face look new to what follows: a body with
        // one pair of faces that look mergeable was copied, meshed and checked whole per edit.
        if (count_of(r, TopAbs_FACE) == count_of(s, TopAbs_FACE) &&
            count_of(r, TopAbs_EDGE) == count_of(s, TopAbs_EDGE))
            return s;
        if (op_history_recording()) {
            TopTools_ListOfShape args;
            args.Append(s);
            op_history_record(new BRepTools_History(args, copier));
            // UnifySameDomain rebuilds every face it merges; its history names the pieces.
            op_history_record(up.History());
        }
        if (valid && valid_except_shared_faces(r, untouched_faces(work, r))) valid->Add(r);
        return r;
    } catch (...) {
        return s;  // best-effort: keep the un-unified shape on any kernel hiccup
    }
}
}  // namespace

TopoDS_Shape unify_same_domain(const TopoDS_Shape& s) { return unify(s, nullptr, nullptr); }

TopoDS_Shape unify_same_domain(const TopoDS_Shape& s, const TopoDS_Shape& target,
                               TopTools_MapOfShape& valid) {
    return unify(s, &target, &valid);
}

namespace {
// Grow `box` by the cube of half-side r around p.
void add_cube(Bnd_Box& box, const gp_Pnt& p, double r) {
    box.Add(gp_Pnt(p.X() - r, p.Y() - r, p.Z() - r));
    box.Add(gp_Pnt(p.X() + r, p.Y() + r, p.Z() + r));
}

// Grow `box` by the cylinder of radius r around the segment a-b along `axis`: each disc
// reaches r * sin(angle between the axis and a coordinate direction) along that direction.
void add_tube(Bnd_Box& box, const gp_XYZ& a, const gp_XYZ& b, const gp_Dir& axis, double r) {
    const gp_XYZ e(r * std::sqrt(std::max(0.0, 1.0 - axis.X() * axis.X())),
                   r * std::sqrt(std::max(0.0, 1.0 - axis.Y() * axis.Y())),
                   r * std::sqrt(std::max(0.0, 1.0 - axis.Z() * axis.Z())));
    for (const gp_XYZ& c : {a, b}) {
        box.Add(gp_Pnt(c - e));
        box.Add(gp_Pnt(c + e));
    }
}

// The corners of a non-void, finite box.
bool box_corners(const Bnd_Box& b, gp_Pnt (&corner)[8]) {
    if (b.IsVoid() || b.IsOpen()) return false;
    double lo[3], hi[3];
    b.Get(lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]);
    for (int i = 0; i < 8; ++i)
        corner[i] = gp_Pnt(i & 1 ? hi[0] : lo[0], i & 2 ? hi[1] : lo[1], i & 4 ? hi[2] : lo[2]);
    return true;
}

// Grow `box` by `r` on every side (Bnd_Box::Enlarge only sets a gap).
bool grow(Bnd_Box& box, double r) {
    gp_Pnt c[8];
    if (!box_corners(box, c)) return false;
    for (const gp_Pnt& p : c) add_cube(box, p, r);
    return true;
}

// Bound the curve over [first, last], or over its own domain when `ranged` is false.
bool curve_box(const Handle(Geom_Curve)& c, double first, double last, bool ranged, Bnd_Box& box) {
    if (c.IsNull()) return false;
    if (auto t = Handle(Geom_TrimmedCurve)::DownCast(c))
        return ranged ? curve_box(t->BasisCurve(), first, last, true, box)
                      : curve_box(t->BasisCurve(), t->FirstParameter(), t->LastParameter(), true, box);
    if (Handle(Geom_Line)::DownCast(c)) {
        if (!ranged || Precision::IsInfinite(first) || Precision::IsInfinite(last)) return false;
        box.Add(c->Value(first));
        box.Add(c->Value(last));
        return true;
    }
    // A whole circle or ellipse: along each axis, centre +- the semi-axes' projections.
    auto conic = [&box](const gp_Ax2& pos, double a, double b) {
        const gp_Dir& x = pos.XDirection();
        const gp_Dir& y = pos.YDirection();
        const gp_Pnt& o = pos.Location();
        const double e[3] = {std::hypot(a * x.X(), b * y.X()), std::hypot(a * x.Y(), b * y.Y()),
                             std::hypot(a * x.Z(), b * y.Z())};
        box.Add(gp_Pnt(o.X() - e[0], o.Y() - e[1], o.Z() - e[2]));
        box.Add(gp_Pnt(o.X() + e[0], o.Y() + e[1], o.Z() + e[2]));
        return true;
    };
    if (auto circle = Handle(Geom_Circle)::DownCast(c))
        return conic(circle->Position(), circle->Radius(), circle->Radius());
    if (auto ellipse = Handle(Geom_Ellipse)::DownCast(c))
        return conic(ellipse->Position(), ellipse->MajorRadius(), ellipse->MinorRadius());
    // Rational weights are positive, so every point lies in the control polygon's hull.
    if (auto bs = Handle(Geom_BSplineCurve)::DownCast(c)) {
        for (int i = 1; i <= bs->NbPoles(); ++i) box.Add(bs->Pole(i));
        return true;
    }
    if (auto bz = Handle(Geom_BezierCurve)::DownCast(c)) {
        for (int i = 1; i <= bz->NbPoles(); ++i) box.Add(bz->Pole(i));
        return true;
    }
    if (auto off = Handle(Geom_OffsetCurve)::DownCast(c)) {
        Bnd_Box basis;
        if (!curve_box(off->BasisCurve(), first, last, ranged, basis) ||
            !grow(basis, std::abs(off->Offset())))
            return false;
        box.Add(basis);
        return true;
    }
    return false;  // parabola, hyperbola or unknown: no certain bound
}

// Bound the surface into `box`, or set `ruled` when the face's edges bound it instead.
bool surface_box(const Handle(Geom_Surface)& s, Bnd_Box& box, bool& ruled) {
    if (s.IsNull()) return false;
    if (auto t = Handle(Geom_RectangularTrimmedSurface)::DownCast(s))
        return surface_box(t->BasisSurface(), box, ruled);
    if (Handle(Geom_Plane)::DownCast(s) || Handle(Geom_CylindricalSurface)::DownCast(s) ||
        Handle(Geom_ConicalSurface)::DownCast(s) ||
        Handle(Geom_SurfaceOfLinearExtrusion)::DownCast(s)) {
        ruled = true;
        return true;
    }
    if (auto sphere = Handle(Geom_SphericalSurface)::DownCast(s)) {
        add_cube(box, sphere->Location(), sphere->Radius());
        return true;
    }
    if (auto torus = Handle(Geom_ToroidalSurface)::DownCast(s)) {
        const gp_Ax1 axis = torus->Axis();
        const gp_XYZ o = axis.Location().XYZ();
        const double r = torus->MinorRadius();
        add_tube(box, o - r * axis.Direction().XYZ(), o + r * axis.Direction().XYZ(),
                 axis.Direction(), torus->MajorRadius() + r);
        return true;
    }
    if (auto bs = Handle(Geom_BSplineSurface)::DownCast(s)) {
        for (int i = 1; i <= bs->NbUPoles(); ++i)
            for (int j = 1; j <= bs->NbVPoles(); ++j) box.Add(bs->Pole(i, j));
        return true;
    }
    if (auto bz = Handle(Geom_BezierSurface)::DownCast(s)) {
        for (int i = 1; i <= bz->NbUPoles(); ++i)
            for (int j = 1; j <= bz->NbVPoles(); ++j) box.Add(bz->Pole(i, j));
        return true;
    }
    if (auto rev = Handle(Geom_SurfaceOfRevolution)::DownCast(s)) {
        // Turning keeps each point's height along the axis and its distance from it. Both
        // are extreme at a corner of the profile's box (one is linear, the other convex).
        Bnd_Box profile;
        gp_Pnt corner[8];
        if (!curve_box(rev->BasisCurve(), 0.0, 0.0, false, profile) ||
            !box_corners(profile, corner))
            return false;
        const gp_Lin axis(rev->Axis());
        const gp_Pnt& o = axis.Location();
        const gp_XYZ d = axis.Direction().XYZ();
        double lo = 0.0, hi = 0.0, r = 0.0;
        for (int i = 0; i < 8; ++i) {
            const double h = (corner[i].XYZ() - o.XYZ()).Dot(d);
            lo = i ? std::min(lo, h) : h;
            hi = i ? std::max(hi, h) : h;
            r = std::max(r, axis.Distance(corner[i]));
        }
        add_tube(box, o.XYZ() + lo * d, o.XYZ() + hi * d, axis.Direction(), r);
        return true;
    }
    if (auto off = Handle(Geom_OffsetSurface)::DownCast(s)) {
        // Offsetting a plane, cylinder, cone or extrusion gives another surface of that
        // kind; any other basis grows by the offset distance.
        Bnd_Box basis;
        bool basis_ruled = false;
        if (!surface_box(off->BasisSurface(), basis, basis_ruled)) return false;
        if (basis_ruled) {
            ruled = true;
            return true;
        }
        if (!grow(basis, std::abs(off->Offset()))) return false;
        box.Add(basis);
        return true;
    }
    return false;  // sweeps and other free-form surfaces: no certain bound
}
}  // namespace

bool enclosing_box(const TopoDS_Shape& shape, Bnd_Box& box) {
    box.SetVoid();
    if (shape.IsNull()) return false;
    double tolerance = 0.0;
    int faces = 0;
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next(), ++faces) {
        const TopoDS_Face& face = TopoDS::Face(ex.Current());
        bool ruled = false;
        if (!surface_box(BRep_Tool::Surface(face), box, ruled)) return false;
        if (ruled && !TopExp_Explorer(face, TopAbs_EDGE).More()) return false;
        tolerance = std::max(tolerance, BRep_Tool::Tolerance(face));
    }
    if (faces == 0) return false;
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(shape, TopAbs_EDGE, edges);
    for (int i = 1; i <= edges.Extent(); ++i) {
        const TopoDS_Edge& edge = TopoDS::Edge(edges(i));
        tolerance = std::max(tolerance, BRep_Tool::Tolerance(edge));
        if (BRep_Tool::Degenerated(edge)) continue;
        double first = 0.0, last = 0.0;
        if (!curve_box(BRep_Tool::Curve(edge, first, last), first, last, true, box)) return false;
    }
    TopTools_IndexedMapOfShape vertices;
    TopExp::MapShapes(shape, TopAbs_VERTEX, vertices);
    for (int i = 1; i <= vertices.Extent(); ++i) {
        const TopoDS_Vertex& vertex = TopoDS::Vertex(vertices(i));
        box.Add(BRep_Tool::Pnt(vertex));
        tolerance = std::max(tolerance, BRep_Tool::Tolerance(vertex));
    }
    return grow(box, tolerance + Precision::Confusion());
}

TopoDS_Shape faces_near(const TopoDS_Shape& shape, const Bnd_Box& box) {
    TopoDS_Compound nearby;
    BRep_Builder builder;
    builder.MakeCompound(nearby);
    bool any = false;
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next()) {
        Bnd_Box face_box;
        if (enclosing_box(ex.Current(), face_box) && face_box.IsOut(box)) continue;
        builder.Add(nearby, ex.Current());
        any = true;
    }
    return any ? TopoDS_Shape(nearby) : TopoDS_Shape();
}

bool surely_apart(const TopoDS_Shape& body, const TopoDS_Shape& tool) {
    // The kernel takes what is closer than 1e-7 mm to be touching; boxes add that on both sides.
    constexpr double kTouching = 1e-6;
    try {
        std::vector<Bnd_Box> tools;
        Bnd_Box all_tools;
        for (TopExp_Explorer ex(tool, TopAbs_SOLID); ex.More(); ex.Next()) {
            Bnd_Box box;
            gp_Pnt c[8];
            if (!enclosing_box(ex.Current(), box) || !box_corners(box, c)) return false;
            const gp_XYZ in(kTouching, kTouching, kTouching);
            const gp_XYZ lo = c[0].XYZ() + in, hi = c[7].XYZ() - in;
            if (lo.X() >= hi.X() || lo.Y() >= hi.Y() || lo.Z() >= hi.Z()) return false;
            Bnd_Box& inner = tools.emplace_back();
            inner.Add(gp_Pnt(lo));
            inner.Add(gp_Pnt(hi));
            all_tools.Add(inner);
        }
        if (tools.empty()) return false;
        // With no face of the body in such a box, all of it is in the body or none.
        Bnd_Box whole;
        for (TopExp_Explorer ex(body, TopAbs_FACE); ex.More(); ex.Next()) {
            Bnd_Box face;
            if (!enclosing_box(ex.Current(), face)) return false;
            whole.Add(face);
            if (face.IsOut(all_tools)) continue;
            for (const Bnd_Box& box : tools)
                if (!face.IsOut(box)) return false;
        }
        for (TopExp_Explorer ex(body, TopAbs_SOLID); ex.More(); ex.Next()) {
            std::optional<BRepClass3d_SolidClassifier> solid;
            for (const Bnd_Box& box : tools) {
                if (whole.IsOut(box)) continue;
                if (!solid) solid.emplace(ex.Current());
                const gp_XYZ middle = (box.CornerMin().XYZ() + box.CornerMax().XYZ()) / 2.0;
                solid->Perform(gp_Pnt(middle), kTouching);
                if (solid->State() != TopAbs_OUT) return false;
            }
        }
        return true;
    } catch (const Standard_Failure&) {
        return false;
    }
}

void install_kernel_signal_handlers() {
#ifdef _WIN32
    chudware::util::install_crash_rescue();
#else
    static std::once_flag once;
    std::call_once(once, [] {
        // OSD::SetSignal also claims these; they stay the process's own.
        const int keep[] = {SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGTRAP, SIGABRT,
                            SIGSYS, SIGXCPU, SIGXFSZ, SIGPIPE};
        struct sigaction saved[sizeof keep / sizeof keep[0]];
        for (std::size_t i = 0; i < sizeof keep / sizeof keep[0]; ++i)
            sigaction(keep[i], nullptr, &saved[i]);
        OSD::SetSignal(OSD_SignalMode_SetUnhandled, Standard_False);
        for (std::size_t i = 0; i < sizeof keep / sizeof keep[0]; ++i)
            sigaction(keep[i], &saved[i], nullptr);
    });
    // Outside the kernel's own guards that handler would end the process.
    chudware::util::install_crash_rescue(&Standard_ErrorHandler::IsInTryBlock);
#endif
}

}  // namespace geom

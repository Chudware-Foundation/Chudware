#include "geom/self_check.h"
#include "geom/body_parts.h"
#include "geom/hull_gap.h"
#include "util/process_isolation.h"
#include "util/thread_pool.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <locale>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <sstream>
#include <thread>
#include <utility>

#include <BOPAlgo_Alerts.hxx>
#include <BOPDS_DS.hxx>
#include <BOPDS_IteratorSI.hxx>
#include <BOPDS_MapOfPair.hxx>
#include <BOPDS_Pair.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepTools.hxx>
#include <BRepTools_ReShape.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <Geom2d_Curve.hxx>
#include <GeomAdaptor_Surface.hxx>
#include <Geom_BSplineSurface.hxx>
#include <IntTools_Context.hxx>
#include <IntTools_FaceFace.hxx>
#include <Message_ProgressIndicator.hxx>
#include <Message_ProgressScope.hxx>
#include <OSD_Parallel.hxx>
#include <Precision.hxx>
#include <Standard_ErrorHandler.hxx>
#include <Standard_Failure.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Iterator.hxx>
#include <TopoDS_Vertex.hxx>
#include <gp_Ax2d.hxx>
#include <gp_Torus.hxx>
#include <gp_Trsf2d.hxx>

namespace geom {

bool self_check_parallel(const TopoDS_Shape& shape) {
    if (chudware::pool::in_forked_child()) return false;
    constexpr int kParallelMinFaces = 128;
    constexpr int kParallelMinFreeformFaces = 2;
    int faces = 0, freeform = 0;
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next()) {
        if (++faces >= kParallelMinFaces) return true;
        switch (BRepAdaptor_Surface(TopoDS::Face(ex.Current()), Standard_False).GetType()) {
            case GeomAbs_Plane:
            case GeomAbs_Cylinder:
            case GeomAbs_Cone:
            case GeomAbs_Sphere:
            case GeomAbs_Torus:
                break;
            default:
                if (++freeform >= kParallelMinFreeformFaces) return true;
        }
    }
    return false;
}

namespace {

constexpr PatchTurn kTurnU = 1, kTurnV = 2, kTurnBoth = 3;

bool pole_row_collapsed(const Handle(Geom_BSplineSurface)& surface, bool along_u, int index) {
    const int count = along_u ? surface->NbUPoles() : surface->NbVPoles();
    const gp_Pnt first = along_u ? surface->Pole(1, index) : surface->Pole(index, 1);
    for (int k = 2; k <= count; ++k) {
        const gp_Pnt pole = along_u ? surface->Pole(k, index) : surface->Pole(index, k);
        if (pole.Distance(first) > Precision::Confusion()) return false;
    }
    return true;
}

bool has_collapsed_boundary_row(const Handle(Geom_BSplineSurface)& surface) {
    return pole_row_collapsed(surface, true, 1) ||
           pole_row_collapsed(surface, true, surface->NbVPoles()) ||
           pole_row_collapsed(surface, false, 1) ||
           pole_row_collapsed(surface, false, surface->NbUPoles());
}

// The face's parameter box on `surface` with one direction reversed, at the face's tolerance
// (which sets the intersector's tolerances). Null if the face cannot be made.
TopoDS_Face reversed_parameter_face(const TopoDS_Face& face,
                                    const Handle(Geom_BSplineSurface)& surface, bool reverse_u) {
    double u0 = 0.0, u1 = 0.0, v0 = 0.0, v1 = 0.0;
    BRepTools::UVBounds(face, u0, u1, v0, v1);
    Handle(Geom_BSplineSurface) reversed = Handle(Geom_BSplineSurface)::DownCast(surface->Copy());
    if (reverse_u) {
        const double first = surface->UReversedParameter(u1), last = surface->UReversedParameter(u0);
        reversed->UReverse();
        u0 = first;
        u1 = last;
    } else {
        const double first = surface->VReversedParameter(v1), last = surface->VReversedParameter(v0);
        reversed->VReverse();
        v0 = first;
        v1 = last;
    }
    BRepBuilderAPI_MakeFace make(reversed, u0, u1, v0, v1, Precision::Confusion());
    if (!make.IsDone()) return {};
    TopoDS_Face out = make.Face();
    BRep_Builder().UpdateFace(out, BRep_Tool::Tolerance(face));
    return out;
}

// The surface of a non-periodic B-spline face with no closed edge: the faces the checker can
// re-parameterize.
Handle(Geom_BSplineSurface) reversible_spline(const TopoDS_Face& face) {
    const Handle(Geom_BSplineSurface) spline =
        Handle(Geom_BSplineSurface)::DownCast(BRep_Tool::Surface(face));
    if (spline.IsNull() || spline->IsUPeriodic() || spline->IsVPeriodic()) return {};
    for (TopExp_Explorer e(face, TopAbs_EDGE); e.More(); e.Next())
        if (BRep_Tool::IsClosed(TopoDS::Edge(e.Current()), face)) return {};
    return spline;
}

// `face` (of a private copy, whose edges take the new pcurves) on its surface turned by
// `turn`. Reversing one direction mirrors the parameter plane, which turns the wires' sense, so
// the wires go in reversed and the face's orientation flips; reversing both is a half turn,
// which keeps them. Either way each edge keeps its use in the shell.
TopoDS_Face turned_copy_face(const TopoDS_Face& face, PatchTurn turn) {
    const TopLoc_Location placed = face.Location();
    const TopoDS_Face local = TopoDS::Face(face.Located(TopLoc_Location()).Oriented(TopAbs_FORWARD));
    TopLoc_Location surface_location;
    const Handle(Geom_BSplineSurface) surface =
        Handle(Geom_BSplineSurface)::DownCast(BRep_Tool::Surface(local, surface_location));
    Handle(Geom_BSplineSurface) turned = Handle(Geom_BSplineSurface)::DownCast(surface->Copy());
    const gp_Pnt2d middle(surface->UReversedParameter(0.0) / 2.0,
                          surface->VReversedParameter(0.0) / 2.0);
    const bool mirrored = turn != kTurnBoth;
    gp_Trsf2d to_turned;
    if (mirrored)
        to_turned.SetMirror(gp_Ax2d(middle, turn == kTurnU ? gp_Dir2d(0.0, 1.0)
                                                           : gp_Dir2d(1.0, 0.0)));
    else
        to_turned.SetMirror(middle);
    if (turn & kTurnU) turned->UReverse();
    if (turn & kTurnV) turned->VReverse();
    BRep_Builder builder;
    TopoDS_Face out;
    builder.MakeFace(out, turned, surface_location, BRep_Tool::Tolerance(local));
    builder.NaturalRestriction(out, BRep_Tool::NaturalRestriction(local));
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(local, TopAbs_EDGE, edges);
    for (int i = 1; i <= edges.Extent(); ++i) {
        const TopoDS_Edge& edge = TopoDS::Edge(edges(i));
        double first = 0.0, last = 0.0;
        const Handle(Geom2d_Curve) pcurve = BRep_Tool::CurveOnSurface(edge, local, first, last);
        if (pcurve.IsNull()) return {};
        builder.UpdateEdge(edge, Handle(Geom2d_Curve)::DownCast(pcurve->Transformed(to_turned)),
                           out, BRep_Tool::Tolerance(edge));
        builder.Range(edge, out, first, last);
    }
    for (TopoDS_Iterator wire(local); wire.More(); wire.Next())
        builder.Add(out, mirrored ? wire.Value().Reversed() : wire.Value());
    out.Orientation(mirrored ? TopAbs::Reverse(face.Orientation()) : face.Orientation());
    out.Location(placed);
    return out;
}

// The checker's default turns: U for every patch with a collapsed row.
std::vector<PatchTurn> default_turns(const TopTools_IndexedMapOfShape& faces) {
    std::vector<PatchTurn> turns(static_cast<std::size_t>(faces.Extent()), 0);
    for (int i = 1; i <= faces.Extent(); ++i) {
        const Handle(Geom_BSplineSurface) spline = reversible_spline(TopoDS::Face(faces(i)));
        if (!spline.IsNull() && has_collapsed_boundary_row(spline))
            turns[static_cast<std::size_t>(i - 1)] = kTurnU;
    }
    return turns;
}

// `shape` with its patches on surfaces turned by `turns` (one per face), or `shape` itself
// when that changes nothing. `originals` maps each substituted face to the face of `shape` it
// stands for; `images`, when `shape` is copied, maps every face of `shape` to its face in the
// copy.
TopoDS_Shape with_turned_patches(const TopoDS_Shape& shape, std::vector<PatchTurn> turns,
                                 TopTools_DataMapOfShapeShape& originals,
                                 TopTools_DataMapOfShapeShape& images) {
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(shape, TopAbs_FACE, faces);
    if (turns.size() != static_cast<std::size_t>(faces.Extent())) turns = default_turns(faces);
    std::vector<int> patches;
    for (int i = 1; i <= faces.Extent(); ++i)
        if (turns[static_cast<std::size_t>(i - 1)] &&
            !reversible_spline(TopoDS::Face(faces(i))).IsNull())
            patches.push_back(i);
    if (patches.empty()) return shape;
    BRepBuilderAPI_Copy copy(shape, Standard_False);
    Handle(BRepTools_ReShape) reshape = new BRepTools_ReShape;
    std::vector<std::pair<TopoDS_Face, TopoDS_Shape>> substituted;
    for (int i : patches) {
        const TopoDS_Face copied = TopoDS::Face(copy.Modified(faces(i)).First());
        const TopoDS_Face replacement =
            turned_copy_face(copied, turns[static_cast<std::size_t>(i - 1)]);
        if (replacement.IsNull()) return shape;
        reshape->Replace(copied, replacement);
        substituted.emplace_back(replacement, faces(i));
    }
    const TopoDS_Shape out = reshape->Apply(copy.Shape());
    for (const auto& [replacement, original] : substituted) originals.Bind(replacement, original);
    for (int i = 1; i <= faces.Extent(); ++i)
        images.Bind(faces(i), reshape->Value(copy.Modified(faces(i)).First()));
    return out;
}

// One face-against-itself intersection, as BOPAlgo_CheckerSI runs it.
// A surface adaptor that keeps the evaluation cache of several spans at once.
//
// OCCT's adaptor caches the one span it evaluated last. A face checked against itself walks two
// points at once on one adaptor, so on a surface of many spans each point throws away the
// other's cache and nearly every evaluation rebuilds it: five sixths of the 8 s (30 s on
// Windows) a four-turn coil took to check. Every span here goes to its own OCCT adaptor, which
// computes the same values.
class ManySpanSurface : public GeomAdaptor_Surface {
public:
    void D0(Standard_Real u, Standard_Real v, gp_Pnt& p) const override { at(u, v).D0(u, v, p); }
    gp_Pnt Value(Standard_Real u, Standard_Real v) const override { return at(u, v).Value(u, v); }
    void D1(Standard_Real u, Standard_Real v, gp_Pnt& p, gp_Vec& du, gp_Vec& dv) const override {
        at(u, v).D1(u, v, p, du, dv);
    }
    void D2(Standard_Real u, Standard_Real v, gp_Pnt& p, gp_Vec& du, gp_Vec& dv, gp_Vec& duu,
            gp_Vec& dvv, gp_Vec& duv) const override {
        at(u, v).D2(u, v, p, du, dv, duu, dvv, duv);
    }

private:
    static constexpr std::size_t kSlots = 64;

    const GeomAdaptor_Surface& at(double u, double v) const {
        if (surface_ != Surface()) {  // loaded since the last evaluation
            surface_ = Surface();
            for (Handle(GeomAdaptor_Surface)& slot : slots_) slot.Nullify();
            u_knots_.clear();
            v_knots_.clear();
            const Handle(Geom_BSplineSurface) spline = Handle(Geom_BSplineSurface)::DownCast(surface_);
            if (!spline.IsNull()) {
                u_knots_.assign(spline->UKnots().begin(), spline->UKnots().end());
                v_knots_.assign(spline->VKnots().begin(), spline->VKnots().end());
            }
        }
        const auto span = [](const std::vector<double>& knots, double t) {
            return static_cast<std::size_t>(std::upper_bound(knots.begin(), knots.end(), t) -
                                            knots.begin());
        };
        Handle(GeomAdaptor_Surface)& slot = slots_[(span(u_knots_, u) * 7 + span(v_knots_, v)) % kSlots];
        if (slot.IsNull()) slot = Handle(GeomAdaptor_Surface)::DownCast(ShallowCopy());
        return *slot;
    }

    mutable Handle(Geom_Surface) surface_;
    mutable std::vector<double> u_knots_, v_knots_;
    mutable std::array<Handle(GeomAdaptor_Surface), kSlots> slots_;
};

// OCCT's face intersector on adaptors that keep their caches.
struct SelfFaceIntersector : IntTools_FaceFace {
    SelfFaceIntersector() {
        myHS1 = new ManySpanSurface();
        myHS2 = new ManySpanSurface();
    }
};

struct FaceSelfCheck {
    int index = -1;
    TopoDS_Face face;
    Message_ProgressRange range;
    bool parallel = false;
    bool done = false;
    bool found = false;
    void run() {
        Message_ProgressScope scope(range, nullptr, 1);
        if (scope.UserBreak()) return;
        SelfFaceIntersector intersect;
        intersect.Perform(face, face, parallel ? Standard_True : Standard_False);
        done = intersect.IsDone();
        found = done && (intersect.Lines().Length() > 0 || intersect.Points().Length() > 0);
    }
};

// OCCT's pairs of sub-shapes with overlapping boxes, less those that cannot interfere because
// their convex hulls are apart, and those in which neither one is in `focus` (if given).
class NearbyPairs : public BOPDS_IteratorSI {
public:
    NearbyPairs(const Handle(NCollection_BaseAllocator)& allocator,
                const TopTools_MapOfShape* focus)
        : BOPDS_IteratorSI(allocator), focus_(focus) {}

protected:
    void Intersect(const Handle(IntTools_Context)& context, const Standard_Boolean obb,
                   const Standard_Real fuzzy) override {
        BOPDS_IteratorSI::Intersect(context, obb, fuzzy);
        const int count = myDS->NbSourceShapes();
        reaches_.assign(static_cast<std::size_t>(count), {});
        std::vector<char> focused(static_cast<std::size_t>(count), 1);
        for (int i = 0; focus_ && i < count; ++i) focused[i] = focus_->Contains(myDS->Shape(i));
        for (int k = 0; k < myLists.Length(); ++k) {
            BOPDS_VectorOfPair kept(256, myAllocator);
            for (BOPDS_VectorOfPair::Iterator it(myLists(k)); it.More(); it.Next()) {
                Standard_Integer a = 0, b = 0;
                it.Value().Indices(a, b);
                if (a >= 0 && b >= 0 && a < count && b < count &&
                    ((!focused[a] && !focused[b]) || apart(a, b, fuzzy)))
                    continue;
                kept.Append(it.Value());
            }
            myLists(k) = kept;
        }
    }

private:
    struct Reach {
        bool made = false;
        Hull hull;
        double tolerance = 0.0;  // the largest of the sub-shape's and its parts'
    };

    const Reach& reach(int i) {
        Reach& out = reaches_[static_cast<std::size_t>(i)];
        if (out.made) return out;
        out.made = true;
        const BOPDS_ShapeInfo& info = myDS->ShapeInfo(i);
        const TopoDS_Shape& shape = info.Shape();
        const auto take = [&](const TopoDS_Shape& part, Hull& into) {
            const int at = myDS->Index(part);
            if (at < 0) return false;
            const Reach& own = reach(at);
            into.add(own.hull);
            out.tolerance = std::max(out.tolerance, own.tolerance);
            return true;
        };
        bool complete = true;
        if (info.ShapeType() == TopAbs_VERTEX) {
            const TopoDS_Vertex& vertex = TopoDS::Vertex(shape);
            out.tolerance = BRep_Tool::Tolerance(vertex);
            out.hull.add(BRep_Tool::Pnt(vertex).XYZ());
        } else if (info.ShapeType() == TopAbs_EDGE) {
            const TopoDS_Edge& edge = TopoDS::Edge(shape);
            out.tolerance = BRep_Tool::Tolerance(edge);
            out.hull.add_edge(edge, {info.Box()});
            for (TopExp_Explorer end(edge, TopAbs_VERTEX); end.More(); end.Next())
                complete = take(end.Current(), out.hull) && complete;
        } else if (info.ShapeType() == TopAbs_FACE) {
            const TopoDS_Face& face = TopoDS::Face(shape);
            out.tolerance = BRep_Tool::Tolerance(face);
            Hull edges;
            for (TopExp_Explorer edge(face, TopAbs_EDGE); edge.More(); edge.Next())
                complete = take(edge.Current(), edges) && complete;
            out.hull.add_face(face, edges, 0.0, info.Box());
            out.hull.remove_repeated();
        } else {
            complete = false;
        }
        if (!complete) out.hull = Hull();
        return out;
    }

    // Each may reach past its hull by its tolerance, and interferes within its tolerance.
    bool apart(int a, int b, double fuzzy) {
        const Reach &one = reach(a), &other = reach(b);
        if (!one.hull.known() || !other.hull.known()) return false;
        const double enough =
            2.0 * (one.tolerance + other.tolerance) + fuzzy + Precision::Confusion();
        return hull_gap(one.hull, other.hull, enough).at_least >= enough;
    }

    const TopTools_MapOfShape* focus_;
    std::vector<Reach> reaches_;
};

}  // namespace

FaceFocus changed_faces(const TopoDS_Shape& result, const TopoDS_Shape& source) {
    TopTools_IndexedMapOfShape kept, faces;
    TopExp::MapShapes(source, TopAbs_FACE, kept);
    TopExp::MapShapes(result, TopAbs_FACE, faces);
    FaceFocus focus(static_cast<std::size_t>(faces.Extent()), 0);
    for (int i = 1; i <= faces.Extent(); ++i) focus[i - 1] = !kept.Contains(faces(i));
    return focus;
}

void SelfIntersectionChecker::Init(const Message_ProgressRange& range) {
    BOPAlgo_CheckerSI::Init(range);
    if (HasErrors() || myDS == nullptr) return;
    NearbyPairs* pairs = new NearbyPairs(myAllocator, focused_ ? &focus_ : nullptr);
    pairs->SetDS(myDS);
    pairs->Prepare(myContext, myUseOBB, myFuzzyValue);
    pairs->UpdateByLevelOfCheck(myLevelOfCheck);
    delete myIterator;
    myIterator = pairs;
}

// BOPAlgo_CheckerSI::Perform (unchanged from OCCT 7.9.1 through 7.9.3) with the face pass replaced.
void SelfIntersectionChecker::Perform(const Message_ProgressRange& range) {
    try {
        OCC_CATCH_SIGNALS
        if (myArguments.Extent() != 1) {
            AddError(new BOPAlgo_AlertMultipleArguments);
            return;
        }
        TopTools_DataMapOfShapeShape originals, images;
        const TopoDS_Shape argument = myArguments.First();
        const TopoDS_Shape checked = with_turned_patches(argument, turns_, originals, images);
        if (!checked.IsSame(argument)) {
            myArguments.Clear();
            myArguments.Append(checked);
        }
        focus_.Clear();
        TopTools_IndexedMapOfShape faces;
        TopExp::MapShapes(argument, TopAbs_FACE, faces);
        focused_ = focus_faces_.size() == static_cast<std::size_t>(faces.Extent());
        for (int i = 1; focused_ && i <= faces.Extent(); ++i) {
            if (!focus_faces_[static_cast<std::size_t>(i - 1)]) continue;
            const TopoDS_Shape& face = images.IsBound(faces(i)) ? images.Find(faces(i)) : faces(i);
            focus_.Add(face);
            for (TopAbs_ShapeEnum kind : {TopAbs_EDGE, TopAbs_VERTEX})
                for (TopExp_Explorer part(face, kind); part.More(); part.Next())
                    focus_.Add(part.Current());
        }
        Message_ProgressScope scope(range, "Checking shape on self-intersection", 10);
        BOPAlgo_PaveFiller::Perform(scope.Next(8));
        if (UserBreak(scope)) return;
        check_face_self_intersection(scope.Next(), originals);
        Message_ProgressScope solids(scope.Next(), nullptr, 4);
        if (!HasErrors()) PerformVZ(solids.Next());
        if (!HasErrors()) PerformEZ(solids.Next());
        if (!HasErrors()) PerformFZ(solids.Next());
        if (!HasErrors()) PerformZZ(solids.Next());
        if (HasErrors()) return;
        PostTreat();
    } catch (const Standard_Failure&) {
        AddError(new BOPAlgo_AlertIntersectionFailed);
    }
}

// BOPAlgo_CheckerSI::CheckFaceSelfIntersection, except for faces with a collapsed pole row
// (see the class comment), which are checked from the argument's own face.
void SelfIntersectionChecker::check_face_self_intersection(
    const Message_ProgressRange& range, const TopTools_DataMapOfShapeShape& originals) {
    if (myLevelOfCheck < 5) return;
    BOPDS_MapOfPair& pairs = *const_cast<BOPDS_MapOfPair*>(&myDS->Interferences());
    pairs.Clear();
    const int count = myDS->NbSourceShapes();
    std::vector<FaceSelfCheck> checks;
    for (int i = 0; i < count; ++i) {
        const BOPDS_ShapeInfo& info = myDS->ShapeInfo(i);
        if (info.ShapeType() != TopAbs_FACE) continue;
        if (focused_ && !focus_.Contains(info.Shape())) continue;
        const TopoDS_Face face = TopoDS::Face(originals.IsBound(info.Shape())
                                                  ? originals.Find(info.Shape())
                                                  : info.Shape());
        BRepAdaptor_Surface adaptor(face, Standard_False);
        const GeomAbs_SurfaceType type = adaptor.GetType();
        if (type == GeomAbs_Plane || type == GeomAbs_Cylinder || type == GeomAbs_Cone ||
            type == GeomAbs_Sphere)
            continue;
        if (type == GeomAbs_Torus) {
            const gp_Torus torus = adaptor.Torus();
            if (torus.MajorRadius() > torus.MinorRadius() + Precision::Confusion()) continue;
        }
        const Handle(Geom_BSplineSurface) spline =
            Handle(Geom_BSplineSurface)::DownCast(BRep_Tool::Surface(face));
        if (!spline.IsNull() && !spline->IsUPeriodic() && !spline->IsVPeriodic() &&
            has_collapsed_boundary_row(spline)) {
            const TopoDS_Face u = reversed_parameter_face(face, spline, true);
            const TopoDS_Face v = reversed_parameter_face(face, spline, false);
            if (!u.IsNull() && !v.IsNull()) {
                checks.push_back({i, u});
                checks.push_back({i, v});
                continue;
            }
        }
        checks.push_back({i, face});
    }
    Message_ProgressScope outer(range, nullptr, 1);
    Message_ProgressScope each(outer.Next(), "Checking surface on self-intersection",
                               static_cast<int>(checks.size()));
    for (FaceSelfCheck& check : checks) {
        check.range = each.Next();
        check.parallel = myRunParallel;
    }
    OSD_Parallel::For(0, static_cast<int>(checks.size()),
                      [&](int k) { checks[static_cast<std::size_t>(k)].run(); },
                      !myRunParallel);
    if (UserBreak(outer)) return;
    std::vector<char> interfering(static_cast<std::size_t>(count), 0);
    std::vector<char> unfinished(static_cast<std::size_t>(count), 0);
    for (const FaceSelfCheck& check : checks) {
        if (check.found) interfering[check.index] = 1;
        else if (!check.done) unfinished[check.index] = 1;
    }
    for (int i = 0; i < count; ++i) {
        if (!unfinished[i] || interfering[i]) continue;
        const TopoDS_Face face = TopoDS::Face(originals.IsBound(myDS->Shape(i))
                                                  ? originals.Find(myDS->Shape(i))
                                                  : myDS->Shape(i));
        // An unfinished stock check stays unfinished, as in OCCT.
        if (std::any_of(checks.begin(), checks.end(), [&](const FaceSelfCheck& check) {
                return check.index == i && check.face.IsSame(face);
            }))
            continue;
        FaceSelfCheck stock{i, face};
        stock.parallel = myRunParallel;
        stock.run();
        if (stock.found) interfering[i] = 1;
    }
    for (int i = 0; i < count; ++i) {
        if (!interfering[i]) continue;
        BOPDS_Pair pair;
        pair.SetIndices(i, i);
        pairs.Add(pair);
    }
}

namespace {

using Clock = std::chrono::steady_clock;

class CheckDeadline : public Message_ProgressIndicator {
public:
    explicit CheckDeadline(Clock::time_point deadline) : deadline_(deadline) {}
    bool passed() const { return passed_.load(std::memory_order_relaxed); }
protected:
    Standard_Boolean UserBreak() override {
        if (Clock::now() < deadline_) return Standard_False;
        passed_.store(true, std::memory_order_relaxed);
        return Standard_True;
    }
    void Show(const Message_ProgressScope&, const Standard_Boolean) override {}
private:
    Clock::time_point deadline_;
    std::atomic<bool> passed_{false};  // UserBreak runs on the checker's worker threads
};

std::array<double, 3> box_centre(const TopoDS_Shape& shape) {
    Bnd_Box box;
    BRepBndLib::Add(shape, box);
    if (box.IsVoid()) return {};
    double x0, y0, z0, x1, y1, z1;
    box.Get(x0, y0, z0, x1, y1, z1);
    return {(x0 + x1) / 2, (y0 + y1) / 2, (z0 + z1) / 2};
}

// One complete check on this thread. Empty `turns` means the checker's default.
SelfCheckResult run_check(const TopoDS_Shape& shape, std::vector<PatchTurn> turns,
                          Clock::time_point deadline, const FaceFocus& focus) {
    Handle(CheckDeadline) budget = new CheckDeadline(deadline);
    SelfCheckResult out;
    try {
        SelfIntersectionChecker checker;
        TopTools_ListOfShape one;
        one.Append(shape);
        checker.SetArguments(one);
        checker.SetLevelOfCheck(9);
        checker.SetNonDestructive(Standard_True);
        checker.SetRunParallel(self_check_parallel(shape) ? Standard_True : Standard_False);
        checker.SetPatchTurns(std::move(turns));
        checker.SetFocus(focus);
        checker.Perform(budget->Start());
        if (budget->passed()) {
            out.status = SelfCheckStatus::incomplete;
            return out;
        }
        if (checker.HasErrors()) {
            std::ostringstream errors;
            checker.DumpErrors(errors);
            out.error = errors.str();
            return out;
        }
        if (checker.PDS() == nullptr) {
            out.error = "the checker returned no data structure";
            return out;
        }
        const BOPDS_DS& ds = *checker.PDS();
        for (BOPDS_MapOfPair::Iterator it(ds.Interferences()); it.More(); it.Next()) {
            Standard_Integer a = 0, b = 0;
            it.Value().Indices(a, b);
            if (ds.IsNewShape(a) || ds.IsNewShape(b)) continue;
            const TopoDS_Shape &first = ds.Shape(a), &second = ds.Shape(b);
            out.found.push_back({first.ShapeType(), second.ShapeType(), box_centre(first),
                                 box_centre(second)});
        }
        out.status = out.found.empty() ? SelfCheckStatus::clear : SelfCheckStatus::interfering;
    } catch (const Standard_Failure& failure) {
        if (budget->passed()) {
            out.status = SelfCheckStatus::incomplete;
        } else {
            const char* message = failure.GetMessageString();
            out.error = message && *message ? message : failure.DynamicType()->Name();
        }
    }
    return out;
}

// The check of a body that has a flat face with very many holes, a few holes at a time (see
// BodyParts). Holes and bosses in different pieces are out of reach of each other, and the flat
// faces of a piece reach at least as far as the body's own, so the body is clear when every piece
// is. Nothing when one is not, or when there is nothing to gain: then the whole body is checked.
std::optional<SelfCheckResult> check_in_parts(const TopoDS_Shape& shape,
                                              Clock::time_point deadline,
                                              const FaceFocus& focus) try {
    constexpr std::size_t kFewFeatures = 16;
    const BodyParts body(shape);
    const std::size_t count = body.features().size();
    if (count <= kFewFeatures) return std::nullopt;
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(shape, TopAbs_FACE, faces);
    const bool focused = focus.size() == static_cast<std::size_t>(faces.Extent());
    std::vector<char> look(body.faces().size(), 1);
    bool look_at_all = false;  // a changed face outside the holes and bosses may meet any of them
    std::vector<char> wanted(count, 0);
    std::vector<Bnd_Box> boxes(count);
    for (std::size_t i = 0; i < look.size(); ++i) {
        const int at = faces.FindIndex(body.faces()[i]);
        if (!at) return std::nullopt;
        look[i] = !focused || focus[static_cast<std::size_t>(at - 1)];
        const int feature = body.feature_of_face(i);
        if (feature == BodyParts::kRest) {
            look_at_all = look_at_all || look[i];
        } else {
            if (look[i]) wanted[feature] = 1;
            BRepBndLib::Add(body.faces()[i], boxes[feature]);
        }
    }

    // Holes and bosses whose boxes meet have to be in the same piece.
    std::vector<int> group(count), by_x(count);
    std::iota(group.begin(), group.end(), 0);
    std::iota(by_x.begin(), by_x.end(), 0);
    std::vector<double> x0(count), x1(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (boxes[i].IsVoid() || boxes[i].IsOpen()) return std::nullopt;
        double y0, z0, y1, z1;
        boxes[i].Get(x0[i], y0, z0, x1[i], y1, z1);
    }
    std::sort(by_x.begin(), by_x.end(), [&](int a, int b) { return x0[a] < x0[b]; });
    const auto group_of = [&](int i) {
        while (group[i] != i) i = group[i] = group[group[i]];
        return i;
    };
    for (std::size_t a = 0; a < count; ++a)
        for (std::size_t b = a + 1; b < count && x0[by_x[b]] <= x1[by_x[a]]; ++b)
            if (!boxes[by_x[a]].IsOut(boxes[by_x[b]]))
                group[group_of(by_x[b])] = group_of(by_x[a]);
    std::map<int, std::pair<bool, std::vector<int>>> groups;
    for (const int i : by_x) {
        auto& [needed, members] = groups[group_of(i)];
        needed = needed || look_at_all || wanted[i];
        members.push_back(i);
    }
    std::vector<std::vector<int>> pieces(1);
    for (const auto& [first, entry] : groups) {
        if (!entry.first) continue;
        if (pieces.back().size() >= kFewFeatures) pieces.emplace_back();
        pieces.back().insert(pieces.back().end(), entry.second.begin(), entry.second.end());
    }
    if (pieces.front().size() == count) return std::nullopt;

    for (std::size_t p = 0; p < pieces.size(); ++p) {
        const BodyParts::Piece piece = body.with(std::move(pieces[p]));
        TopTools_IndexedMapOfShape here;
        TopExp::MapShapes(piece.solid, TopAbs_FACE, here);
        FaceFocus part(static_cast<std::size_t>(here.Extent()), 0);
        for (std::size_t i = 0; i < look.size(); ++i) {
            if (piece.faces[i].IsNull()) continue;
            // The rest of the body is checked against itself with the first piece only.
            const bool feature = body.feature_of_face(i) != BodyParts::kRest;
            part[static_cast<std::size_t>(here.FindIndex(piece.faces[i]) - 1)] =
                feature ? look[i] || look_at_all : p == 0 && look[i];
        }
        const SelfCheckResult result = run_check(piece.solid, {}, deadline, part);
        if (result.status == SelfCheckStatus::incomplete) return result;
        if (result.status != SelfCheckStatus::clear) return std::nullopt;
    }
    return SelfCheckResult{SelfCheckStatus::clear, {}, {}};
} catch (const Standard_Failure&) {
    return std::nullopt;
}

bool has_reversible_patch(const TopoDS_Shape& shape) {
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next())
        if (!reversible_spline(TopoDS::Face(ex.Current())).IsNull()) return true;
    return false;
}

std::atomic<bool> g_abandon_allowed{false};

// Two faces of the body, by their indices in `faces`.
struct FacePair {
    int first = 0, second = 0;
};

// The pairs of `pairs` whose intersection stalls with the patches turned by `turns`. A pair has
// stalled once it has run for a second and for twenty times the median of those that finished.
// Gives up, reporting nothing, as soon as `stop` says so. Each pair gets a thread of its own,
// which a stalled one keeps until the process ends.
std::optional<std::vector<FacePair>> stalled_pairs(const TopTools_IndexedMapOfShape& faces,
                                                   const std::vector<FacePair>& pairs,
                                                   const std::vector<PatchTurn>& turns,
                                                   const std::function<bool()>& stop) {
    struct Shared {
        std::mutex mutex;
        std::condition_variable changed;
        std::vector<double> seconds;  // negative while running
    };
    const auto shared = std::make_shared<Shared>();
    shared->seconds.assign(pairs.size(), -1.0);
    const std::size_t width = std::max(2u, std::thread::hardware_concurrency());
    std::vector<Clock::time_point> started(pairs.size());
    std::vector<char> given_up(pairs.size(), 0);
    std::size_t next = 0;
    std::unique_lock<std::mutex> lock(shared->mutex);
    for (;;) {
        if (stop()) return std::nullopt;
        std::vector<double> finished;
        for (std::size_t i = 0; i < next; ++i)
            if (shared->seconds[i] >= 0.0) finished.push_back(shared->seconds[i]);
        double limit = 1.0;
        if (!finished.empty()) {
            const auto middle = finished.begin() + static_cast<std::ptrdiff_t>(finished.size() / 2);
            std::nth_element(finished.begin(), middle, finished.end());
            limit = std::max(limit, 20.0 * *middle);
        }
        std::size_t running = 0;
        const auto now = Clock::now();
        for (std::size_t i = 0; i < next; ++i) {
            if (shared->seconds[i] >= 0.0 || given_up[i]) continue;
            if (std::chrono::duration<double>(now - started[i]).count() > limit) given_up[i] = 1;
            else ++running;
        }
        for (; next < pairs.size() && running < width; ++next, ++running) {
            started[next] = now;
            const auto face = [&](int index) {
                return std::make_pair(TopoDS::Face(faces(index)),
                                      turns[static_cast<std::size_t>(index - 1)]);
            };
            std::thread([shared, slot = next, a = face(pairs[next].first),
                         b = face(pairs[next].second)] {
                const auto start = Clock::now();
                try {
                    const auto turned = [](const std::pair<TopoDS_Face, PatchTurn>& item) {
                        const TopoDS_Face copy = TopoDS::Face(
                            BRepBuilderAPI_Copy(item.first, Standard_False).Shape());
                        if (!item.second || reversible_spline(copy).IsNull()) return copy;
                        const TopoDS_Face out = turned_copy_face(copy, item.second);
                        return out.IsNull() ? copy : out;
                    };
                    IntTools_FaceFace intersect;
                    intersect.Perform(turned(a), turned(b));
                } catch (...) {
                    // Only the time matters here; the check of the body reports failures.
                }
                std::lock_guard<std::mutex> done(shared->mutex);
                shared->seconds[slot] =
                    std::chrono::duration<double>(Clock::now() - start).count();
                shared->changed.notify_all();
            }).detach();
        }
        if (next == pairs.size() && running == 0) break;
        shared->changed.wait_for(lock, std::chrono::milliseconds(20));
    }
    std::vector<FacePair> out;
    for (std::size_t i = 0; i < pairs.size(); ++i)
        if (given_up[i] && shared->seconds[i] < 0.0) out.push_back(pairs[i]);
    return out;
}

// Turns for the patches of `shape` with which no pair of its faces stalls, or nothing when the
// default turns already do, when no choice does, or once `stop` says so.
std::optional<std::vector<PatchTurn>> unstalled_turns(const TopoDS_Shape& shape,
                                                      const FaceFocus& focus,
                                                      const std::function<bool()>& stop) {
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(shape, TopAbs_FACE, faces);
    const int count = faces.Extent();
    std::vector<char> patch(static_cast<std::size_t>(count) + 1, 0);
    std::vector<Bnd_Box> boxes(static_cast<std::size_t>(count) + 1);
    for (int i = 1; i <= count; ++i) {
        patch[i] = !reversible_spline(TopoDS::Face(faces(i))).IsNull();
        BRepBndLib::Add(faces(i), boxes[i]);
    }
    // A focused check intersects only the pairs with a focused face.
    const bool focused = focus.size() == static_cast<std::size_t>(count);
    const auto checked = [&](int i) { return !focused || focus[static_cast<std::size_t>(i - 1)]; };
    std::vector<FacePair> pairs;
    for (int i = 1; i <= count; ++i)
        for (int j = i + 1; j <= count; ++j)
            if ((patch[i] || patch[j]) && (checked(i) || checked(j)) && !boxes[i].IsOut(boxes[j]))
                pairs.push_back({i, j});

    std::vector<PatchTurn> turns = default_turns(faces);
    std::vector<unsigned> tried(static_cast<std::size_t>(count) + 1, 0);  // a bit per turn
    for (int i = 1; i <= count; ++i) tried[i] = 1u << turns[i - 1];
    // Moves one patch of the pair to a turn it has not had yet.
    const auto turn_one = [&](const FacePair& pair) {
        for (int face : {pair.first, pair.second}) {
            if (!patch[face]) continue;
            for (PatchTurn turn : {kTurnU, kTurnV, kTurnBoth, PatchTurn{0}}) {
                if (tried[face] & (1u << turn)) continue;
                tried[face] |= 1u << turn;
                turns[face - 1] = turn;
                return face;
            }
        }
        return 0;
    };
    auto stalled = stalled_pairs(faces, pairs, turns, stop);
    if (!stalled || stalled->empty()) return std::nullopt;
    while (!stalled->empty()) {
        std::vector<char> changed(static_cast<std::size_t>(count) + 1, 0);
        for (const FacePair& pair : *stalled) {
            if (changed[pair.first] || changed[pair.second]) continue;
            const int face = turn_one(pair);
            if (!face) return std::nullopt;
            changed[face] = 1;
        }
        std::vector<FacePair> again;
        for (const FacePair& pair : pairs)
            if (changed[pair.first] || changed[pair.second]) again.push_back(pair);
        stalled = stalled_pairs(faces, again, turns, stop);
        if (!stalled) return std::nullopt;
    }
    return turns;
}

// The check in a process that can be thrown away: as it stands first, then also with the turns
// that keep its face pairs from stalling, whichever answers first.
SelfCheckResult race_checks(const TopoDS_Shape& shape, Clock::time_point deadline,
                            const FaceFocus& focus) {
    struct Shared {
        std::mutex mutex;
        std::condition_variable changed;
        std::optional<SelfCheckResult> answer, failure;
        int running = 0;
    };
    const auto shared = std::make_shared<Shared>();
    const auto start = [&](std::vector<PatchTurn> turns) {
        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            ++shared->running;
        }
        std::thread([shared, shape, turns = std::move(turns), deadline, focus]() mutable {
            SelfCheckResult result = run_check(shape, std::move(turns), deadline, focus);
            std::lock_guard<std::mutex> lock(shared->mutex);
            --shared->running;
            if (result.status == SelfCheckStatus::failed) shared->failure = std::move(result);
            else if (!shared->answer) shared->answer = std::move(result);
            shared->changed.notify_all();
        }).detach();
    };
    const auto settled = [&] { return shared->answer || shared->running == 0; };
    start({});
    // Long enough that an ordinary body never pays for the second look.
    constexpr auto kPatience = std::chrono::milliseconds(1500);
    std::unique_lock<std::mutex> lock(shared->mutex);
    if (!shared->changed.wait_until(lock, std::min(deadline, Clock::now() + kPatience), settled) &&
        Clock::now() < deadline) {
        lock.unlock();
        auto turns = unstalled_turns(shape, focus, [&] {
            std::lock_guard<std::mutex> held(shared->mutex);
            return settled() || Clock::now() >= deadline;
        });
        if (turns) start(std::move(*turns));
        lock.lock();
        shared->changed.wait_until(lock, deadline, settled);
    }
    if (shared->answer) return *shared->answer;
    if (shared->failure && shared->running == 0) return *shared->failure;
    SelfCheckResult late;
    late.status = SelfCheckStatus::incomplete;
    return late;
}

}  // namespace

void allow_abandoned_self_checks() { g_abandon_allowed.store(true); }

std::string encode_self_check(const SelfCheckResult& result) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out.precision(17);
    out << static_cast<int>(result.status) << ' ' << result.found.size();
    for (const SelfInterference& pair : result.found) {
        out << ' ' << static_cast<int>(pair.first) << ' ' << static_cast<int>(pair.second);
        for (double value : pair.first_at) out << ' ' << value;
        for (double value : pair.second_at) out << ' ' << value;
    }
    out << '\n' << result.error;
    return out.str();
}

bool decode_self_check(const std::string& text, SelfCheckResult& result) {
    const std::size_t line = text.find('\n');
    if (line == std::string::npos) return false;
    std::istringstream in(text.substr(0, line));
    in.imbue(std::locale::classic());
    int status = -1;
    std::size_t count = 0;
    if (!(in >> status >> count) || status < 0 ||
        status > static_cast<int>(SelfCheckStatus::failed) || count > text.size())
        return false;
    SelfCheckResult out;
    out.status = static_cast<SelfCheckStatus>(status);
    out.found.resize(count);
    for (SelfInterference& pair : out.found) {
        int first = -1, second = -1;
        if (!(in >> first >> second) || first < 0 || second < 0 || first > TopAbs_SHAPE ||
            second > TopAbs_SHAPE)
            return false;
        pair.first = static_cast<TopAbs_ShapeEnum>(first);
        pair.second = static_cast<TopAbs_ShapeEnum>(second);
        for (double& value : pair.first_at)
            if (!(in >> value)) return false;
        for (double& value : pair.second_at)
            if (!(in >> value)) return false;
    }
    if ((out.status == SelfCheckStatus::interfering) != !out.found.empty()) return false;
    out.error = text.substr(line + 1);
    result = std::move(out);
    return true;
}

SelfCheckResult check_self_intersection(const TopoDS_Shape& shape, Clock::time_point deadline,
                                        const FaceFocus& focus) {
    if (has_reversible_patch(shape)) {
        if (g_abandon_allowed.load()) return race_checks(shape, deadline, focus);
        if (chudware::util::strict_shape_isolation_enabled()) {
            using chudware::util::ShapeBuildFailure;
            // The worker's references name the focused faces (1-based face indices).
            std::vector<chudware::util::ShapeWorkerEdge> focused;
            for (std::size_t i = 0; i < focus.size(); ++i)
                if (focus[i]) focused.push_back({static_cast<std::uint32_t>(i + 1), 0});
            if (!focus.empty() && focused.empty()) return {SelfCheckStatus::clear, {}, {}};
            chudware::util::ShapeBuildExecSession worker(shape, focused);
            chudware::util::FilletWorkerParameters request;
            request.self_check = true;
            request.deadline = deadline;
            std::string answer;
            const auto run = worker.run(request, answer);
            SelfCheckResult out;
            if (run.failure == ShapeBuildFailure::timed_out) {
                out.status = SelfCheckStatus::incomplete;
                return out;
            }
            if (run.failure == ShapeBuildFailure::crash) {
                out.error = "OCCT crashed while checking the body";
                return out;
            }
            if (run.failure == ShapeBuildFailure::construction && decode_self_check(answer, out))
                return out;
            // No worker to ask: check here, as for any other body.
        }
    }
    if (const auto answer = check_in_parts(shape, deadline, focus)) return *answer;
    return run_check(shape, {}, deadline, focus);
}

}  // namespace geom

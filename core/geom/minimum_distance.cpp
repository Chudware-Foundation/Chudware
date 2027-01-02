#include "geom/minimum_distance.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>

#include <BRepAdaptor_Curve.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_MakeVertex.hxx>
#include <BRepClass3d_SolidClassifier.hxx>
#include <BRepExtrema_DistanceSS.hxx>
#include <BRep_Tool.hxx>
#include <BndLib_Add3dCurve.hxx>
#include <Precision.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>

namespace geom {
namespace {

using Elements = DistanceOperand::Elements;
using Between = std::function<void()>;

// Two distances no further apart than this are the same: far more than the arithmetic loses,
// far less than Precision::Confusion().
constexpr double kSame = 1e-9;

void collect(const TopoDS_Shape& shape, TopAbs_ShapeEnum type, Elements& out) {
    TopExp::MapShapes(shape, type, out.shapes);
    if (out.shapes.IsEmpty()) return;
    out.boxes.Resize(1, out.shapes.Extent(), Standard_False);
    for (int i = 1; i <= out.shapes.Extent(); ++i) {
        Bnd_Box box;
        BRepBndLib::Add(out.shapes(i), box);
        out.boxes(i) = box;
    }
}

// Lower `best` to the distance between the elements of a and b, nearest boxes first, unless it
// is down to `least` already.
template <class RuledOut>
void improve(const Elements& a, const Elements& b, double least, double& best,
             const Between& between, RuledOut ruled_out) {
    if (best <= least) return;
    struct Pair {
        int i, j;
        double gap;
    };
    std::vector<Pair> pairs;
    for (int i = 1; i <= a.shapes.Extent(); ++i) {
        if (a.boxes(i).IsVoid()) continue;
        for (int j = 1; j <= b.shapes.Extent(); ++j) {
            if (b.boxes(j).IsVoid()) continue;
            const double gap = a.boxes(i).Distance(b.boxes(j));
            if (gap < best) pairs.push_back({i, j, gap});
        }
    }
    std::sort(pairs.begin(), pairs.end(), [](const Pair& x, const Pair& y) {
        return x.gap != y.gap ? x.gap < y.gap : x.i != y.i ? x.i < y.i : x.j < y.j;
    });
    for (const Pair& p : pairs) {
        if (p.gap >= best || best <= least) return;
        if (ruled_out(p.i, p.j)) continue;
        if (between) between();
        const BRepExtrema_DistanceSS found(a.shapes(p.i), b.shapes(p.j), a.boxes(p.i),
                                           b.boxes(p.j), best);
        if (found.IsDone()) best = std::min(best, found.DistValue());
    }
}

void improve(const Elements& a, const Elements& b, double least, double& best,
             const Between& between) {
    improve(a, b, least, best, between, [](int, int) { return false; });
}

// Measuring anything curved is slow, and a box around it says little about where it runs.
bool hulls_apart(const Hull& a, const Hull& b, double best) {
    return a.known() && b.known() && hull_gap(a, b, best - kSame).at_least >= best - kSame;
}

bool pieces_apart(const std::vector<Bnd_Box>& a, const std::vector<Bnd_Box>& b, double best) {
    if (a.empty() || b.empty()) return false;
    for (const Bnd_Box& x : a)
        for (const Bnd_Box& y : b)
            if (x.Distance(y) < best) return false;
    return true;
}

// The point of the shape nearest to `point`, which is on the shape or very close to it.
// False when nothing of the shape is that close.
bool nearest_on(const DistanceOperand& s, const gp_Pnt& point, gp_Pnt& found) {
    double best = Precision::Confusion();
    bool any = false;
    for (int i = 1; i <= s.vertices.shapes.Extent(); ++i) {
        const gp_Pnt corner = BRep_Tool::Pnt(TopoDS::Vertex(s.vertices.shapes(i)));
        if (corner.Distance(point) >= best) continue;
        best = corner.Distance(point);
        found = corner;
        any = true;
    }
    const TopoDS_Shape probe = BRepBuilderAPI_MakeVertex(point).Vertex();
    Bnd_Box at;
    at.Add(point);
    for (const Elements* elements : {&s.edges, &s.faces})
        for (int i = 1; i <= elements->shapes.Extent() && best > 0.1 * kSame; ++i) {
            if (elements->boxes(i).IsVoid() || elements->boxes(i).IsOut(point)) continue;
            // Given a limit of Precision::Confusion(), this finds nothing at a distance of 0.
            const BRepExtrema_DistanceSS to(probe, elements->shapes(i), at, elements->boxes(i),
                                            best + 2.0 * Precision::Confusion());
            if (!to.IsDone() || to.DistValue() >= best || to.Seq2Value().IsEmpty()) continue;
            best = to.DistValue();
            found = to.Seq2Value().First().Point();
            any = true;
        }
    return any;
}

std::vector<Bnd_Box> pieces_of(const TopoDS_Edge& edge) {
    constexpr int kPieces = 16;
    double first = 0.0, last = 0.0;
    if (BRep_Tool::Degenerated(edge) || BRep_Tool::Curve(edge, first, last).IsNull() ||
        Precision::IsInfinite(first) || Precision::IsInfinite(last))
        return {};
    const BRepAdaptor_Curve curve(edge);
    const double tolerance = BRep_Tool::Tolerance(edge);
    std::vector<Bnd_Box> out(kPieces);
    for (int k = 0; k < kPieces; ++k)
        BndLib_Add3dCurve::Add(curve, first + (last - first) * k / kPieces,
                               first + (last - first) * (k + 1) / kPieces, tolerance, out[k]);
    return out;
}

// Whether a corner of `other` lies inside the solid `s`.
bool holds_corner_of(const DistanceOperand& s, const DistanceOperand& other,
                     const Between& between) {
    if (s.shape.ShapeType() != TopAbs_SOLID && s.shape.ShapeType() != TopAbs_COMPSOLID)
        return false;
    Bnd_Box box;
    for (int i = 1; i <= s.faces.shapes.Extent(); ++i) box.Add(s.faces.boxes(i));
    std::vector<gp_Pnt> corners;
    for (int i = 1; i <= other.vertices.shapes.Extent(); ++i) {
        const gp_Pnt p = BRep_Tool::Pnt(TopoDS::Vertex(other.vertices.shapes(i)));
        if (!box.IsOut(p)) corners.push_back(p);
    }
    if (corners.empty()) return false;
    BRepClass3d_SolidClassifier classifier(s.shape);
    for (const gp_Pnt& p : corners) {
        if (between) between();
        classifier.Perform(p, 0.001);
        if (classifier.State() == TopAbs_IN) return true;
    }
    return false;
}

}  // namespace

DistanceOperand::DistanceOperand(const TopoDS_Shape& s) : shape(s) {
    collect(s, TopAbs_VERTEX, vertices);
    collect(s, TopAbs_EDGE, edges);
    collect(s, TopAbs_FACE, faces);
    // The surface of a face may lie off its edges by their tolerance. Up to `kExact` that is no
    // matter: two parts that close together already count as touching.
    constexpr double kExact = 1e-6;
    std::vector<double> pads;
    for (int i = 1; i <= edges.shapes.Extent(); ++i) {
        const TopoDS_Edge& edge = TopoDS::Edge(edges.shapes(i));
        edge_pieces.push_back(pieces_of(edge));
        edge_hulls.emplace_back().add_edge(edge, edge_pieces.back());
        double tolerance = BRep_Tool::Tolerance(edge);
        for (TopExp_Explorer end(edge, TopAbs_VERTEX); end.More(); end.Next())
            tolerance = std::max(tolerance, BRep_Tool::Tolerance(TopoDS::Vertex(end.Current())));
        pads.push_back(tolerance > kExact ? tolerance : 0.0);
    }
    // The whole hull is made of the faces' own. One that is only loosely known is left out when
    // others hold its edges: the wall of a hole drilled across a shaft ends on the shaft.
    std::vector<std::vector<int>> edges_of;
    std::vector<char> by_edges, held(edges.shapes.Extent(), 0);
    for (int i = 1; i <= faces.shapes.Extent(); ++i) {
        const TopoDS_Face& face = TopoDS::Face(faces.shapes(i));
        std::vector<int>& own = edges_of.emplace_back();
        Hull around;
        double pad = 0.0;
        for (TopExp_Explorer it(face, TopAbs_EDGE); it.More(); it.Next()) {
            own.push_back(edges.shapes.FindIndex(it.Current()) - 1);
            around.add(edge_hulls[own.back()], pads[own.back()]);
            pad = std::max(pad, pads[own.back()]);
        }
        Hull& found = face_hulls.emplace_back();
        by_edges.push_back(found.add_face(face, around, pad, faces.boxes(i)));
        found.remove_repeated();
        if (found.loose()) continue;
        hull.add(found);
        for (const int edge : own) held[edge] = 1;
    }
    for (std::size_t i = 0; i < face_hulls.size(); ++i) {
        if (!face_hulls[i].loose()) continue;
        const bool in_others = by_edges[i] &&
            std::all_of(edges_of[i].begin(), edges_of[i].end(), [&](int edge) {
                return held[edge] || !edge_hulls[edge].loose();
            });
        if (!in_others) {
            hull.add(face_hulls[i]);
            continue;
        }
        for (const int edge : edges_of[i])
            if (!held[edge]) hull.add(edge_hulls[edge], pads[edge]);
    }
    for (TopExp_Explorer it(s, TopAbs_EDGE, TopAbs_FACE); it.More(); it.Next())
        hull.add(edge_hulls[edges.shapes.FindIndex(it.Current()) - 1]);
    for (int i = 1; i <= vertices.shapes.Extent(); ++i)
        hull.add(BRep_Tool::Pnt(TopoDS::Vertex(vertices.shapes(i))).XYZ());
    hull.remove_repeated();
}

DistanceBounds distance_bounds(const DistanceOperand& a, const DistanceOperand& b) {
    if (!a.hull.known() || !b.hull.known()) return {};
    const HullGap gap = hull_gap(a.hull, b.hull);
    const auto corner = [](const DistanceOperand& s, const gp_Pnt& at) {
        std::optional<gp_Pnt> nearest;
        for (int i = 1; i <= s.vertices.shapes.Extent(); ++i) {
            const gp_Pnt p = BRep_Tool::Pnt(TopoDS::Vertex(s.vertices.shapes(i)));
            if (!nearest || p.SquareDistance(at) < nearest->SquareDistance(at)) nearest = p;
        }
        return nearest;
    };
    DistanceBounds bounds{gap.at_least};
    const auto on_a = corner(a, gap.on_a), on_b = corner(b, gap.on_b);
    if (on_a && on_b) bounds.at_most = on_a->Distance(*on_b);
    return bounds;
}

std::vector<HulledFace> hulled_faces(const TopoDS_Shape& shape) {
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(shape, TopAbs_EDGE, edges);
    std::vector<Hull> edge_hulls(edges.Extent());
    std::vector<double> tolerances;
    for (int i = 1; i <= edges.Extent(); ++i) {
        const TopoDS_Edge& edge = TopoDS::Edge(edges(i));
        edge_hulls[i - 1].add_edge(edge, pieces_of(edge));
        double tolerance = BRep_Tool::Tolerance(edge);
        for (TopExp_Explorer end(edge, TopAbs_VERTEX); end.More(); end.Next())
            tolerance = std::max(tolerance, BRep_Tool::Tolerance(TopoDS::Vertex(end.Current())));
        tolerances.push_back(tolerance);
    }
    std::vector<HulledFace> faces;
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        const TopoDS_Face& face = TopoDS::Face(it.Current());
        HulledFace& found = faces.emplace_back();
        found.tolerance = BRep_Tool::Tolerance(face);
        Hull around;
        double pad = 0.0;
        for (TopExp_Explorer of(face, TopAbs_EDGE); of.More(); of.Next()) {
            const int edge = edges.FindIndex(of.Current()) - 1;
            around.add(edge_hulls[edge], tolerances[edge]);
            pad = std::max(pad, tolerances[edge]);
        }
        found.tolerance = std::max(found.tolerance, pad);
        Bnd_Box box;
        BRepBndLib::Add(face, box);
        found.hull.add_face(face, around, pad, box);
        found.hull.remove_repeated();
    }
    return faces;
}

bool faces_apart(const HulledFace& a, const HulledFace& b) {
    if (!a.hull.known() || !b.hull.known()) return false;
    const double enough = a.tolerance + b.tolerance + 10.0 * Precision::Confusion();
    return hull_gap(a.hull, b.hull, enough).at_least >= enough;
}

double minimum_distance(const DistanceOperand& a, const DistanceOperand& b, bool boundaries_only,
                        const Between& between, double limit) {
    constexpr double kNone = std::numeric_limits<double>::max();
    // The search takes the limit for a distance found already. What it rules out is at least that
    // far, so a distance below the limit comes out the same as without one.
    double best = limit;
    // Two shapes side by side are as far apart as their convex hulls, if the nearest points of
    // the hulls are points of the shapes. That needs no search.
    double least = Precision::Confusion();
    bool apart = false;
    if (a.hull.known() && b.hull.known()) {
        if (between) between();
        const HullGap gap = hull_gap(a.hull, b.hull);
        apart = gap.at_least > Precision::Confusion();
        gp_Pnt on_a, on_b;
        if (apart) {
            least = gap.at_least + kSame;
            if (gap.at_least > limit) return std::numeric_limits<double>::infinity();
            if (nearest_on(a, gp_Pnt(gap.on_a), on_a) && nearest_on(b, gp_Pnt(gap.on_b), on_b))
                best = std::min(best, on_a.Distance(on_b));
        }
    }
    for (int i = 1; i <= a.vertices.shapes.Extent() && best > least; ++i) {
        const gp_Pnt p = BRep_Tool::Pnt(TopoDS::Vertex(a.vertices.shapes(i)));
        for (int j = 1; j <= b.vertices.shapes.Extent(); ++j)
            best = std::min(best, p.Distance(BRep_Tool::Pnt(TopoDS::Vertex(b.vertices.shapes(j)))));
    }
    // Cheap measurements first: each lowers the bound that rules out the expensive ones.
    improve(a.vertices, b.edges, least, best, between);
    improve(a.edges, b.vertices, least, best, between);
    improve(a.vertices, b.faces, least, best, between);
    improve(a.faces, b.vertices, least, best, between);
    improve(a.edges, b.faces, least, best, between, [&](int i, int j) {
        return hulls_apart(a.edge_hulls[i - 1], b.face_hulls[j - 1], best);
    });
    improve(a.faces, b.edges, least, best, between, [&](int i, int j) {
        return hulls_apart(a.face_hulls[i - 1], b.edge_hulls[j - 1], best);
    });
    improve(a.edges, b.edges, least, best, between, [&](int i, int j) {
        return pieces_apart(a.edge_pieces[i - 1], b.edge_pieces[j - 1], best) ||
               hulls_apart(a.edge_hulls[i - 1], b.edge_hulls[j - 1], best);
    });
    improve(a.faces, b.faces, least, best, between, [&](int i, int j) {
        return hulls_apart(a.face_hulls[i - 1], b.face_hulls[j - 1], best);
    });
    // The search ended at contact, so a smaller value may be nothing but the first one found.
    if (best <= Precision::Confusion()) return 0.0;
    if (!boundaries_only && !apart &&
        (holds_corner_of(a, b, between) || holds_corner_of(b, a, between))) return 0.0;
    if (best == kNone) throw std::runtime_error("no distance found");
    return best < limit ? best : std::numeric_limits<double>::infinity();
}

}  // namespace geom

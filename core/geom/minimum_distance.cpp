#include "geom/minimum_distance.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <vector>

#include <BRepAdaptor_Curve.hxx>
#include <BRepBndLib.hxx>
#include <BRepClass3d_SolidClassifier.hxx>
#include <BRepExtrema_DistanceSS.hxx>
#include <BRep_Tool.hxx>
#include <BndLib_Add3dCurve.hxx>
#include <Precision.hxx>
#include <TopExp.hxx>
#include <TopoDS.hxx>

namespace geom {
namespace {

using Elements = DistanceOperand::Elements;
using Between = std::function<void()>;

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

// Lower `best` to the distance between the elements of a and b, nearest boxes first.
template <class RuledOut>
void improve(const Elements& a, const Elements& b, double& best, const Between& between,
             RuledOut ruled_out) {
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
        if (p.gap >= best || best <= Precision::Confusion()) return;
        if (ruled_out(p.i, p.j)) continue;
        if (between) between();
        const BRepExtrema_DistanceSS found(a.shapes(p.i), b.shapes(p.j), a.boxes(p.i),
                                           b.boxes(p.j), best);
        if (found.IsDone()) best = std::min(best, found.DistValue());
    }
}

void improve(const Elements& a, const Elements& b, double& best, const Between& between) {
    improve(a, b, best, between, [](int, int) { return false; });
}

// Measuring two curves is slow, and the box around a long one says little about where it runs.
void improve_edges(const DistanceOperand& a, const DistanceOperand& b, double& best,
                   const Between& between) {
    improve(a.edges, b.edges, best, between, [&](int i, int j) {
        const auto& p = a.edge_pieces[i - 1];
        const auto& q = b.edge_pieces[j - 1];
        if (p.empty() || q.empty()) return false;
        for (const Bnd_Box& x : p)
            for (const Bnd_Box& y : q)
                if (x.Distance(y) < best) return false;
        return true;
    });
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
    for (int i = 1; i <= edges.shapes.Extent(); ++i)
        edge_pieces.push_back(pieces_of(TopoDS::Edge(edges.shapes(i))));
}

double minimum_distance(const DistanceOperand& a, const DistanceOperand& b, bool boundaries_only,
                        const Between& between) {
    constexpr double kNone = std::numeric_limits<double>::max();
    double best = kNone;
    for (int i = 1; i <= a.vertices.shapes.Extent(); ++i) {
        const gp_Pnt p = BRep_Tool::Pnt(TopoDS::Vertex(a.vertices.shapes(i)));
        for (int j = 1; j <= b.vertices.shapes.Extent(); ++j)
            best = std::min(best, p.Distance(BRep_Tool::Pnt(TopoDS::Vertex(b.vertices.shapes(j)))));
    }
    // Cheap measurements first: each lowers the bound that rules out the expensive ones.
    improve(a.vertices, b.edges, best, between);
    improve(a.edges, b.vertices, best, between);
    improve(a.vertices, b.faces, best, between);
    improve(a.faces, b.vertices, best, between);
    improve(a.edges, b.faces, best, between);
    improve(a.faces, b.edges, best, between);
    improve_edges(a, b, best, between);
    improve(a.faces, b.faces, best, between);
    // The search ended at contact, so a smaller value may be nothing but the first one found.
    if (best <= Precision::Confusion()) return 0.0;
    if (!boundaries_only && (holds_corner_of(a, b, between) || holds_corner_of(b, a, between))) return 0.0;
    if (best == kNone) throw std::runtime_error("no distance found");
    return best;
}

}  // namespace geom

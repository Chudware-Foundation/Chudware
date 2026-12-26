// core/geom/joint_finder.cpp — see joint_finder.h.
#include "geom/joint_finder.h"

#include <algorithm>
#include <cmath>
#include <optional>

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_MakeVertex.hxx>
#include <BRepClass3d_SolidClassifier.hxx>
#include <BRepExtrema_DistShapeShape.hxx>
#include <BRepTools.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <GCPnts_AbscissaPoint.hxx>
#include <Geom2d_Curve.hxx>
#include <IntCurvesFace_ShapeIntersector.hxx>
#include <Precision.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <gp_Ax1.hxx>
#include <gp_Circ.hxx>
#include <gp_Cylinder.hxx>
#include <gp_Lin.hxx>

#include "geom/face_normal.h"

namespace chudware::geom {
namespace {

constexpr double kPi = 3.14159265358979323846;

struct Span {
    double lo, hi;
};

// Where the part has material along a line.
std::vector<Span> material_along(const TopoDS_Shape& part, const gp_Lin& line) {
    IntCurvesFace_ShapeIntersector hits;
    hits.Load(part, Precision::Confusion());
    hits.Perform(line, -Precision::Infinite(), Precision::Infinite());
    std::vector<double> at;
    if (hits.IsDone())
        for (int i = 1; i <= hits.NbPnt(); ++i) at.push_back(hits.WParameter(i));
    std::sort(at.begin(), at.end());
    BRepClass3d_SolidClassifier inside(part);
    std::vector<Span> out;
    for (std::size_t i = 1; i < at.size(); ++i) {
        if (at[i] - at[i - 1] < 1e-6) continue;
        inside.Perform(gp_Pnt(line.Location().XYZ() + 0.5 * (at[i] + at[i - 1]) * line.Direction().XYZ()),
                       Precision::Confusion());
        if (inside.State() != TopAbs_IN) continue;
        if (!out.empty() && at[i - 1] - out.back().hi < 1e-6) out.back().hi = at[i];
        else out.push_back({at[i - 1], at[i]});
    }
    return out;
}

bool contains(const TopoDS_Shape& part, const TopoDS_Shape& piece) {
    TopTools_IndexedMapOfShape map;
    TopExp::MapShapes(part, piece.ShapeType(), map);
    return map.Contains(piece);
}

int owner_of(const std::vector<TopoDS_Shape>& parts, const TopoDS_Shape& piece) {
    for (std::size_t i = 0; i < parts.size(); ++i)
        if (contains(parts[i], piece)) return static_cast<int>(i);
    return -1;
}

Bnd_Box box_of(const TopoDS_Shape& s, double margin) {
    Bnd_Box b;
    BRepBndLib::Add(s, b);
    b.Enlarge(margin);
    return b;
}

// ---- bolts ---------------------------------------------------------------------------------------

struct HoleWall {
    int part;
    gp_Ax1 axis;
    double radius, lo, hi;  // lo, hi along its own axis
};

std::vector<HoleWall> hole_walls(const std::vector<TopoDS_Shape>& parts) {
    std::vector<HoleWall> out;
    for (std::size_t i = 0; i < parts.size(); ++i)
        for (TopExp_Explorer e(parts[i], TopAbs_FACE); e.More(); e.Next()) {
            const TopoDS_Face face = TopoDS::Face(e.Current());
            const BRepAdaptor_Surface s(face);
            if (s.GetType() != GeomAbs_Cylinder) continue;
            const gp_Cylinder c = s.Cylinder();
            if (surface_outward_sign(face, c.Position()) > 0.0) continue;  // a shaft, not a hole
            double u1, u2, v1, v2;
            BRepTools::UVBounds(face, u1, u2, v1, v2);
            out.push_back({static_cast<int>(i), c.Axis(), c.Radius(), v1, v2});
        }
    return out;
}

// One wall thickness on the bolt's axis: a part, its hole there and the faces it is clamped by.
struct Layer {
    int part;
    double radius;
    Span hole, material;
};

std::vector<Layer> layers_on(const std::vector<TopoDS_Shape>& parts, const std::vector<HoleWall>& walls,
                             const gp_Ax1& axis, double radius) {
    std::vector<Layer> out;
    const auto along = [&](const gp_Pnt& p) { return gp_Vec(axis.Location(), p).Dot(axis.Direction()); };
    for (const HoleWall& w : walls) {
        if (std::abs(w.axis.Direction().Dot(axis.Direction())) < 0.9999) continue;
        if (gp_Lin(axis).Distance(w.axis.Location()) > std::max(0.3, 0.05 * radius)) continue;
        const gp_Vec d(w.axis.Direction());
        Span s{along(w.axis.Location().Translated(d * w.lo)), along(w.axis.Location().Translated(d * w.hi))};
        if (s.lo > s.hi) std::swap(s.lo, s.hi);
        out.push_back({w.part, w.radius, s, s});
    }
    std::sort(out.begin(), out.end(), [](const Layer& a, const Layer& b) { return a.hole.lo < b.hole.lo; });
    // A hole's wall comes in pieces (two halves, a counterbore, a chamfer between them). The
    // narrowest piece is the hole the bolt goes through.
    std::vector<Layer> merged;
    for (const Layer& l : out) {
        Layer* same = nullptr;
        for (Layer& m : merged)
            if (m.part == l.part && l.hole.lo <= m.hole.hi + 0.5 * radius && l.hole.hi >= m.hole.lo - 0.5 * radius) same = &m;
        if (same == nullptr) merged.push_back(l);
        else if (l.radius < 0.99 * same->radius) *same = l;
        else if (l.radius < 1.01 * same->radius)
            same->hole = {std::min(l.hole.lo, same->hole.lo), std::max(l.hole.hi, same->hole.hi)};
    }
    // The clamped faces are where the material under the head starts and ends, which a chamfer
    // or a counterbore keeps the wall itself from showing.
    for (Layer& l : merged) {
        const double middle = 0.5 * (l.hole.lo + l.hole.hi);
        const gp_Ax2 frame(axis.Location(), axis.Direction());
        std::vector<double> lo, hi;
        for (int k = 0; k < 8; ++k) {
            const double a = kPi * (k + 0.5) / 4.0;
            const gp_Vec out_by = (gp_Vec(frame.XDirection()) * std::cos(a) + gp_Vec(frame.YDirection()) * std::sin(a)) * (1.35 * l.radius);
            for (const Span& s : material_along(parts[static_cast<std::size_t>(l.part)], gp_Lin(axis.Location().Translated(out_by), axis.Direction())))
                if (s.lo < middle && s.hi > middle) {
                    lo.push_back(s.lo);
                    hi.push_back(s.hi);
                }
        }
        if (lo.size() < 3) continue;
        std::sort(lo.begin(), lo.end());
        std::sort(hi.begin(), hi.end());
        l.material = {lo[lo.size() / 2], hi[hi.size() / 2]};
    }
    std::sort(merged.begin(), merged.end(), [](const Layer& a, const Layer& b) { return a.material.lo < b.material.lo; });
    return merged;
}

std::optional<FoundBolt> bolt_through(const std::vector<TopoDS_Shape>& parts, const std::vector<HoleWall>& walls,
                                      const HoleWall& start, double max_gap, std::string& why) {
    gp_Ax1 axis = start.axis;
    // The head goes on the side the axis points at; make that the upper one.
    const gp_XYZ d = axis.Direction().XYZ();
    const double lead = std::abs(d.Z()) > 0.1 ? d.Z() : std::abs(d.Y()) > 0.1 ? d.Y() : d.X();
    if (lead < 0.0) axis.Reverse();
    const std::vector<Layer> on_axis = layers_on(parts, walls, axis, start.radius);
    const double picked = gp_Vec(axis.Location(), start.axis.Location().Translated(gp_Vec(start.axis.Direction()) * (0.5 * (start.lo + start.hi)))).Dot(axis.Direction());
    std::size_t first = on_axis.size();
    for (std::size_t i = 0; i < on_axis.size(); ++i)
        if (on_axis[i].part == start.part && on_axis[i].material.lo <= picked && on_axis[i].material.hi >= picked) first = i;
    if (first == on_axis.size()) {
        why = "No bolt hole was found there. Click inside a round hole.";
        return std::nullopt;
    }
    std::size_t last = first;
    while (first > 0 && on_axis[first].material.lo - on_axis[first - 1].material.hi <= max_gap) --first;
    while (last + 1 < on_axis.size() && on_axis[last + 1].material.lo - on_axis[last].material.hi <= max_gap) ++last;
    if (first == last) {
        why = "Only one part has a hole here. A bolt clamps at least two parts: line up a hole in the other part.";
        return std::nullopt;
    }
    std::vector<Layer> stack(on_axis.begin() + static_cast<std::ptrdiff_t>(first), on_axis.begin() + static_cast<std::ptrdiff_t>(last) + 1);
    // An end part takes the thread when its hole is a size smaller or stops inside it.
    const auto takes_thread = [&](const Layer& end, const Layer& next, bool low_end) {
        const double beyond = low_end ? end.hole.lo - end.material.lo : end.material.hi - end.hole.hi;
        return end.radius < 0.95 * next.radius || beyond > 0.5 * end.radius;
    };
    const bool low = takes_thread(stack.front(), stack[1], true);
    const bool high = takes_thread(stack.back(), stack[stack.size() - 2], false);
    FoundBolt out;
    out.tapped = low || high;
    // The thread at the lower end keeps the head on top; otherwise turn the bolt over.
    const bool head_on_top = !high || (low && stack.front().radius <= stack.back().radius);
    if (head_on_top) std::reverse(stack.begin(), stack.end());
    const auto at = [&](double t) { return axis.Location().Translated(gp_Vec(axis.Direction()) * t); };
    const Layer& end = stack.back();
    out.head = at(head_on_top ? stack.front().material.hi : stack.front().material.lo);
    const double entry = head_on_top ? end.material.hi : end.material.lo, exit = head_on_top ? end.material.lo : end.material.hi;
    out.nut = at(out.tapped ? entry : exit);
    out.hole_diameter = 2.0 * stack.front().radius;
    for (std::size_t i = 0; i < stack.size(); ++i) {
        out.parts.push_back(stack[i].part);
        if (!out.tapped || i + 1 < stack.size()) out.hole_diameter = std::min(out.hole_diameter, 2.0 * stack[i].radius);
    }
    if (out.tapped) {
        out.tapped_diameter = 2.0 * end.radius;
        out.thread_depth = end.hole.hi - end.hole.lo;
    }
    return out;
}

// ---- welds ---------------------------------------------------------------------------------------

struct Parts {
    const std::vector<TopoDS_Shape>& shapes;
    std::vector<Bnd_Box> boxes;
    double gap;

    double distance(int part, const gp_Pnt& p) const {
        if (boxes[static_cast<std::size_t>(part)].IsOut(p)) return 2.0 * gap + 1.0;
        BRepExtrema_DistShapeShape d(BRepBuilderAPI_MakeVertex(p).Vertex(), shapes[static_cast<std::size_t>(part)]);
        return d.IsDone() ? d.Value() : 2.0 * gap + 1.0;
    }
    bool inside(int part, const gp_Pnt& p) const {
        if (boxes[static_cast<std::size_t>(part)].IsOut(p)) return false;
        return BRepClass3d_SolidClassifier(shapes[static_cast<std::size_t>(part)], p, Precision::Confusion()).State() == TopAbs_IN;
    }
    // Material thickness from `p` along `d`; `p` is just inside the part.
    double thickness(int part, const gp_Pnt& p, const gp_Dir& d) const {
        for (const Span& s : material_along(shapes[static_cast<std::size_t>(part)], gp_Lin(p, d)))
            if (s.lo <= 1e-6 && s.hi > 0.0) return s.hi - s.lo;
        return 0.0;
    }
};

std::optional<gp_Dir> normal_at(const TopoDS_Edge& edge, const TopoDS_Face& face, double t) {
    double a, b;
    const Handle(Geom2d_Curve) on_face = BRep_Tool::CurveOnSurface(edge, face, a, b);
    if (on_face.IsNull()) return std::nullopt;
    const gp_Pnt2d uv = on_face->Value(t);
    gp_Pnt p;
    gp_Vec du, dv;
    BRepAdaptor_Surface(face).D1(uv.X(), uv.Y(), p, du, dv);
    gp_Vec n = du.Crossed(dv);
    if (n.Magnitude() < 1e-12) return std::nullopt;
    if (face.Orientation() == TopAbs_REVERSED) n.Reverse();
    return gp_Dir(n);
}

// The welds along one edge of `part` where it runs on the surface of `other`.
void welds_on(const Parts& parts, int part, const TopoDS_Edge& edge, const TopTools_ListOfShape& faces, int other,
              std::vector<FoundWeld>& out) {
    if (BRep_Tool::Degenerated(edge) || faces.Extent() != 2) return;
    const BRepAdaptor_Curve curve(edge);
    const double a = curve.FirstParameter(), b = curve.LastParameter();
    const bool straight = curve.GetType() == GeomAbs_Line;
    const int n = straight ? 16 : 48;
    const auto at = [&](int i) { return a + (b - a) * i / n; };
    const auto touching = [&](double t) { return parts.distance(other, curve.Value(t)) <= parts.gap; };
    const auto boundary = [&](double on, double off) {
        for (int k = 0; k < 10; ++k) (touching(0.5 * (on + off)) ? on : off) = 0.5 * (on + off);
        return on;
    };
    std::vector<bool> on(static_cast<std::size_t>(n) + 1);
    for (int i = 0; i <= n; ++i) on[static_cast<std::size_t>(i)] = touching(at(i));
    for (int i = 0; i <= n; ++i) {
        if (!on[static_cast<std::size_t>(i)]) continue;
        const double from = i == 0 ? a : boundary(at(i), at(i - 1));
        while (i < n && on[static_cast<std::size_t>(i) + 1]) ++i;
        const double to = i == n ? b : boundary(at(i), at(i + 1));
        const double length = to > from ? GCPnts_AbscissaPoint::Length(curve, from, to) : 0.0;
        if (length < 1.0) continue;
        // Look at the corner halfway along: which of the edge's two faces lies on the other
        // part, and is there room beside the other one for a weld?
        const double middle = 0.5 * (from + to);
        const gp_Pnt p = curve.Value(middle);
        const auto n1 = normal_at(edge, TopoDS::Face(faces.First()), middle);
        const auto n2 = normal_at(edge, TopoDS::Face(faces.Last()), middle);
        if (!n1 || !n2 || n1->Dot(*n2) > 0.9) continue;
        const double e = parts.distance(other, p) + 0.05;
        const auto by = [&](const gp_Dir& u, double su, const gp_Dir& v, double sv) {
            return p.Translated(gp_Vec(u) * (su * e) + gp_Vec(v) * (sv * e));
        };
        const bool on1 = parts.inside(other, by(*n1, 1, *n2, -1)), on2 = parts.inside(other, by(*n2, 1, *n1, -1));
        if (on1 == on2) continue;
        const gp_Dir mating = on1 ? *n1 : *n2, free = on1 ? *n2 : *n1;
        const gp_Pnt room = by(free, 1, mating, -1);
        bool blocked = false;
        for (std::size_t k = 0; k < parts.shapes.size() && !blocked; ++k) blocked = parts.inside(static_cast<int>(k), room);
        if (blocked) continue;
        FoundWeld w;
        w.part = part;
        w.other = other;
        w.butt = !parts.inside(other, by(free, 1, mating, 1));
        const gp_Pnt mine = by(free, -0.1, mating, -1), theirs = by(free, w.butt ? -0.1 : 1, mating, 1);
        const double t1 = parts.thickness(part, mine, free.Reversed());
        const double t2 = parts.thickness(other, theirs, w.butt ? free.Reversed() : mating);
        w.thickness = t1 > 0.0 && t2 > 0.0 ? std::min(t1, t2) : std::max(t1, t2);
        if (!(w.thickness > 0.0)) continue;
        const int points = straight ? 1 : 24;
        for (int k = 0; k <= points; ++k) w.path.push_back(curve.Value(from + (to - from) * k / points));
        out.push_back(std::move(w));
    }
}

// The weld in an inner corner of one part: its plates were drawn as one solid.
void weld_in_corner(const Parts& parts, int part, const TopoDS_Edge& edge, const TopTools_ListOfShape& faces,
                    std::vector<FoundWeld>& out) {
    if (BRep_Tool::Degenerated(edge) || faces.Extent() != 2) return;
    const BRepAdaptor_Curve curve(edge);
    const double a = curve.FirstParameter(), b = curve.LastParameter(), middle = 0.5 * (a + b);
    if (GCPnts_AbscissaPoint::Length(curve, a, b) < 1.0) return;
    const gp_Pnt p = curve.Value(middle);
    const auto n1 = normal_at(edge, TopoDS::Face(faces.First()), middle);
    const auto n2 = normal_at(edge, TopoDS::Face(faces.Last()), middle);
    if (!n1 || !n2 || std::abs(n1->Dot(*n2)) > 0.9) return;
    const auto by = [&](double s1, double s2) { return p.Translated(0.05 * (gp_Vec(*n1) * s1 + gp_Vec(*n2) * s2)); };
    if (parts.inside(part, by(1, 1)) || !parts.inside(part, by(1, -1)) || !parts.inside(part, by(-1, 1))) return;
    FoundWeld w;
    w.part = w.other = part;
    const double t1 = parts.thickness(part, by(-0.1, 1), n1->Reversed()), t2 = parts.thickness(part, by(1, -0.1), n2->Reversed());
    w.thickness = t1 > 0.0 && t2 > 0.0 ? std::min(t1, t2) : std::max(t1, t2);
    if (!(w.thickness > 0.0)) return;
    const int points = curve.GetType() == GeomAbs_Line ? 1 : 24;
    for (int k = 0; k <= points; ++k) w.path.push_back(curve.Value(a + (b - a) * k / points));
    out.push_back(std::move(w));
}

}  // namespace

std::vector<TopoDS_Shape> solid_parts(const std::vector<TopoDS_Shape>& bodies) {
    std::vector<TopoDS_Shape> out;
    for (const TopoDS_Shape& body : bodies)
        for (TopExp_Explorer e(body, TopAbs_SOLID); e.More(); e.Next()) out.push_back(e.Current());
    return out;
}

std::vector<FoundBolt> bolts_at(const std::vector<TopoDS_Shape>& parts, const TopoDS_Shape& pick, double max_gap,
                                std::string& why) {
    const int part = owner_of(parts, pick);
    const std::vector<HoleWall> walls = hole_walls(parts);
    std::optional<gp_Cylinder> round;
    if (pick.ShapeType() == TopAbs_FACE) {
        const BRepAdaptor_Surface s(TopoDS::Face(pick));
        if (s.GetType() == GeomAbs_Cylinder) round = s.Cylinder();
    } else if (pick.ShapeType() == TopAbs_EDGE) {
        const BRepAdaptor_Curve c(TopoDS::Edge(pick));
        if (c.GetType() == GeomAbs_Circle) round = gp_Cylinder(gp_Ax3(c.Circle().Position()), c.Circle().Radius());
    }
    // The narrowest hole of this part on that axis: the pick may be a counterbore or a chamfer.
    const HoleWall* start = nullptr;
    if (round)
        for (const HoleWall& w : walls)
            if (w.part == part && std::abs(w.axis.Direction().Dot(round->Axis().Direction())) > 0.9999 &&
                gp_Lin(round->Axis()).Distance(w.axis.Location()) < 0.05 * w.radius && w.radius < 1.01 * round->Radius() &&
                (start == nullptr || w.radius < start->radius))
                start = &w;
    if (start == nullptr) {
        why = "That is not a bolt hole. Click inside a round hole or on its edge.";
        return {};
    }
    std::vector<FoundBolt> out;
    const auto first = bolt_through(parts, walls, *start, max_gap, why);
    if (!first) return {};
    out.push_back(*first);
    for (const HoleWall& w : walls) {
        if (w.part != part || std::abs(w.radius - start->radius) > 0.01 * start->radius ||
            std::abs(w.axis.Direction().Dot(start->axis.Direction())) < 0.9999)
            continue;
        std::string ignored;
        const auto bolt = bolt_through(parts, walls, w, max_gap, ignored);
        if (!bolt || bolt->parts != first->parts || bolt->tapped != first->tapped ||
            std::abs(bolt->hole_diameter - first->hole_diameter) > 0.01 * first->hole_diameter)
            continue;
        if (std::none_of(out.begin(), out.end(), [&](const FoundBolt& b) { return b.head.Distance(bolt->head) < start->radius; }))
            out.push_back(*bolt);
    }
    return out;
}

std::vector<FoundWeld> welds_at(const std::vector<TopoDS_Shape>& shapes, const TopoDS_Shape& pick, double max_gap,
                                std::string& why) {
    Parts parts{shapes, {}, max_gap};
    for (const TopoDS_Shape& s : shapes) parts.boxes.push_back(box_of(s, max_gap + 0.1));
    const int part = owner_of(shapes, pick);
    std::vector<FoundWeld> out;
    if (part < 0) {
        why = "That is not on a solid part.";
        return out;
    }
    const auto along = [&](int owner, const TopTools_IndexedMapOfShape& edges, int only, const TopoDS_Shape* on_face) {
        const TopoDS_Shape& shape = shapes[static_cast<std::size_t>(owner)];
        TopTools_IndexedDataMapOfShapeListOfShape faces;
        TopExp::MapShapesAndAncestors(shape, TopAbs_EDGE, TopAbs_FACE, faces);
        for (int i = 1; i <= edges.Extent(); ++i) {
            const TopoDS_Edge edge = TopoDS::Edge(edges(i));
            if (!faces.Contains(edge)) continue;
            const Bnd_Box box = box_of(edge, 0.0);
            if (on_face != nullptr) {
                const BRepAdaptor_Curve c(edge);
                BRepExtrema_DistShapeShape d(BRepBuilderAPI_MakeVertex(c.Value(0.5 * (c.FirstParameter() + c.LastParameter()))).Vertex(), *on_face);
                if (!d.IsDone() || d.Value() > max_gap) continue;
            }
            for (int other = 0; other < static_cast<int>(shapes.size()); ++other)
                if (other != owner && (only < 0 || other == only) && !parts.boxes[static_cast<std::size_t>(other)].IsOut(box))
                    welds_on(parts, owner, edge, faces.FindFromKey(edge), other, out);
        }
    };
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(pick, TopAbs_EDGE, edges);
    along(part, edges, -1, nullptr);
    if (out.empty() && pick.ShapeType() == TopAbs_FACE) {
        const Bnd_Box around = box_of(pick, max_gap + 0.1);
        for (int other = 0; other < static_cast<int>(shapes.size()); ++other) {
            if (other == part || parts.boxes[static_cast<std::size_t>(other)].IsOut(around)) continue;
            TopTools_IndexedMapOfShape theirs;
            TopExp::MapShapes(shapes[static_cast<std::size_t>(other)], TopAbs_EDGE, theirs);
            along(other, theirs, part, &pick);
        }
    }
    if (out.empty()) {
        TopTools_IndexedDataMapOfShapeListOfShape faces;
        TopExp::MapShapesAndAncestors(shapes[static_cast<std::size_t>(part)], TopAbs_EDGE, TopAbs_FACE, faces);
        for (int i = 1; i <= edges.Extent(); ++i)
            if (faces.Contains(edges(i))) weld_in_corner(parts, part, TopoDS::Edge(edges(i)), faces.FindFromKey(edges(i)), out);
    }
    if (out.empty())
        why = "No weld fits here. Click the line where two parts meet, or an inner corner of a part drawn as one solid.";
    return out;
}

}  // namespace chudware::geom

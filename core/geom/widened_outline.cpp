#include "geom/widened_outline.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakeVertex.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <BRepTools_WireExplorer.hxx>
#include <BRep_Builder.hxx>
#include <ElCLib.hxx>
#include <Geom_Circle.hxx>
#include <Precision.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Vertex.hxx>
#include <TopoDS_Wire.hxx>
#include <gp_Ax3.hxx>
#include <gp_Pln.hxx>
#include <gp_XY.hxx>

namespace geom {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kShort = 1e-5;  // mm: strokes shorter than this are left out, and gaps closed
// Strokes that meet at a smaller angle are taken to run on smoothly. Their moved ends are put
// together, which takes them kSmooth^2 / 8 of the distance too close at most. At a larger angle
// the bit of an inside corner that reaches past the other side is kSmooth^2 / 4 too close.
constexpr double kSmooth = 2e-3;
constexpr double kClose = kSmooth * kSmooth / 6;

gp_XY turned(const gp_XY& v, double angle) {
    const double c = std::cos(angle), s = std::sin(angle);
    return gp_XY(c * v.X() - s * v.Y(), s * v.X() + c * v.Y());
}
gp_XY rightward(const gp_XY& v) { return gp_XY(v.Y(), -v.X()); }
double angle_between(const gp_XY& a, const gp_XY& b) { return std::atan2(a ^ b, a * b); }

// A line, or an arc around `centre` that turns left by `turn` radians (right when negative).
// Along an outline the material is on its left.
struct Stroke {
    gp_XY from, to, centre;
    double turn = 0;

    bool line() const { return turn == 0; }
    double radius() const { return (from - centre).Modulus(); }
    double length() const { return line() ? (to - from).Modulus() : radius() * std::abs(turn); }
    gp_XY at(double s) const {
        return line() ? from + (to - from) * s : centre + turned(from - centre, turn * s);
    }
    gp_XY direction(double s) const {
        if (line()) return (to - from).Normalized();
        const gp_XY out = (at(s) - centre).Normalized();
        return turn > 0 ? -rightward(out) : rightward(out);
    }
    // Where `p`, a point near the curve, lies along it: 0 at `from`, 1 at `to`.
    double along(const gp_XY& p) const {
        if (line()) return ((p - from) * (to - from)) / (to - from).SquareModulus();
        double angle = angle_between(from - centre, p - centre) * (turn > 0 ? 1 : -1);
        // Measured from the middle of what the arc leaves out, so that both ends keep their side.
        const double gap = 0.5 * (2 * kPi - std::abs(turn));
        if (angle < -gap) angle += 2 * kPi;
        return angle / std::abs(turn);
    }
    double distance(const gp_XY& p) const {
        const double s = along(p);
        if (s > 0 && s < 1)
            return line() ? std::abs((p - from) ^ (to - from)) / (to - from).Modulus()
                          : std::abs((p - centre).Modulus() - radius());
        return std::min((p - from).Modulus(), (p - to).Modulus());
    }
    Stroke part(double a, double b) const {
        Stroke out = *this;
        out.from = at(a);
        out.to = at(b);
        out.turn = turn * (b - a);
        return out;
    }
    // Whether it goes on along the curve of `before`, which ends where it begins.
    bool continues(const Stroke& before) const {
        if (line() || before.line())
            return line() && before.line() &&
                   std::abs(angle_between(before.direction(1), direction(0))) < 1e-9;
        return (turn > 0) == (before.turn > 0) && (centre - before.centre).Modulus() < 1e-9;
    }
    // Moves an end by a hair along the curve.
    void end_at(const gp_XY& p) {
        if (!line()) turn += angle_between(to - centre, p - centre);
        to = p;
    }
    void start_at(const gp_XY& p) {
        if (!line()) turn -= angle_between(from - centre, p - centre);
        from = p;
    }
    Stroke reversed() const {
        Stroke out = *this;
        std::swap(out.from, out.to);
        out.turn = -turn;
        return out;
    }
};
using Loop = std::vector<Stroke>;

// The arc that leaves `from` in the direction `ahead` and ends at `to`.
Stroke arc(const gp_XY& from, const gp_XY& ahead, const gp_XY& to) {
    Stroke out;
    out.from = from;
    out.to = to;
    const double turn = 2 * angle_between(ahead, to - from);
    if (std::abs(turn) < 1e-7) return out;
    out.turn = turn;
    out.centre = from - rightward(ahead) * ((to - from).Modulus() / (2 * std::sin(turn / 2)));
    return out;
}

// Arcs that follow `curve` from parameter a to b to within `tolerance`, each going on in the
// direction in which the one before it ends: two at a time, halved until they are close enough.
void follow(const std::function<gp_XY(double)>& curve, double a, double b, const gp_XY& leaving,
            const gp_XY& arriving, const std::function<gp_XY(double)>& direction, double tolerance,
            int depth, Loop& out) {
    const gp_XY p = curve(a), q = curve(b), chord = q - p, sum = leaving + arriving;
    const double fold = 2 * (1 - leaving * arriving), across = chord * sum;
    const double reach =  // of the tangents at both ends, up to where the two arcs meet
        fold > 1e-9 ? (std::sqrt(across * across + fold * chord.SquareModulus()) - across) / fold
                    : chord.SquareModulus() / std::max(2 * across, 1e-12);
    const gp_XY meet = (p + q + (leaving - arriving) * reach) * 0.5;
    const Stroke first = arc(p, leaving, meet);
    const Stroke second = arc(q, arriving.Reversed(), meet).reversed();
    bool close = std::abs(first.turn) < 1.5 && std::abs(second.turn) < 1.5;
    for (int i = 1; i < 8 && close; ++i) {
        const gp_XY on = curve(a + (b - a) * i / 8);
        close = std::min(first.distance(on), second.distance(on)) < tolerance;
    }
    if (!close && depth < 12) {
        const double middle = 0.5 * (a + b);
        const gp_XY through = direction(middle);
        follow(curve, a, middle, leaving, through, direction, tolerance, depth + 1, out);
        follow(curve, middle, b, through, arriving, direction, tolerance, depth + 1, out);
        return;
    }
    for (const Stroke& stroke : {first, second})
        if (stroke.length() > Precision::Confusion()) out.push_back(stroke);
}

// The outline of a wire in the plane `at`, not yet checked for the side its material is on.
Loop strokes_of(const TopoDS_Wire& wire, const TopoDS_Face& face, const gp_Ax3& at, double by) {
    struct Curve {
        BRepAdaptor_Curve curve;
        double a, b;
        gp_XY leaving, arriving;
        bool free;
    };
    const auto flat = [&](const gp_Vec& v) {
        return gp_XY(v.Dot(gp_Vec(at.XDirection())), v.Dot(gp_Vec(at.YDirection())));
    };
    std::vector<Curve> curves;
    for (BRepTools_WireExplorer ex(wire, face); ex.More(); ex.Next()) {
        Curve c{BRepAdaptor_Curve(ex.Current()), 0, 0, {}, {}, false};
        c.a = c.curve.FirstParameter();
        c.b = c.curve.LastParameter();
        c.free = c.curve.GetType() != GeomAbs_Line && c.curve.GetType() != GeomAbs_Circle;
        if (ex.Current().Orientation() == TopAbs_REVERSED) std::swap(c.a, c.b);
        curves.push_back(c);
    }
    const auto point = [&](const Curve& c, double u) {
        return flat(gp_Vec(at.Location(), c.curve.Value(u)));
    };
    const auto direction = [&](const Curve& c, double u) {
        gp_Pnt p;
        gp_Vec d;
        c.curve.D1(u, p, d);
        return flat(c.b > c.a ? d : d.Reversed()).Normalized();
    };
    for (Curve& c : curves) {
        c.leaving = direction(c, c.a);
        c.arriving = direction(c, c.b);
    }
    // Fonts round their control points, so curves that should run on smoothly miss by a little.
    for (std::size_t i = 0; i < curves.size(); ++i) {
        Curve &c = curves[i], &next = curves[(i + 1) % curves.size()];
        if ((!c.free && !next.free) || std::abs(angle_between(c.arriving, next.leaving)) > 0.02)
            continue;
        const gp_XY both = !c.free      ? c.arriving
                           : !next.free ? next.leaving
                                        : (c.arriving + next.leaving).Normalized();
        c.arriving = next.leaving = both;
    }
    Loop out;
    for (const Curve& c : curves) {
        if (c.free) {
            follow([&](double u) { return point(c, u); }, c.a, c.b, c.leaving, c.arriving,
                   [&](double u) { return direction(c, u); }, 1e-3 * by, 0, out);
            continue;
        }
        Stroke stroke;
        stroke.from = point(c, c.a);
        stroke.to = point(c, c.b);
        if (c.curve.GetType() == GeomAbs_Circle) {
            stroke.centre = flat(gp_Vec(at.Location(), c.curve.Circle().Location()));
            const bool left = ((stroke.from - stroke.centre) ^ c.leaving) > 0;
            stroke.turn = std::abs(c.b - c.a) * (left ? 1 : -1);
        }
        out.push_back(stroke);
    }
    return out;
}

double area(const Loop& loop) {
    double twice = 0;
    for (const Stroke& s : loop) {
        twice += s.from ^ s.to;
        if (!s.line()) twice += s.radius() * s.radius() * (s.turn - std::sin(s.turn));
    }
    return 0.5 * twice;
}

// Whether `loop` goes around `p`, which is not on it. Its arcs count by the angle they sweep.
bool goes_around(const Loop& loop, const gp_XY& p) {
    double angle = 0;
    for (const Stroke& s : loop) {
        const int steps = s.line() ? 1 : 1 + static_cast<int>(std::abs(s.turn) / 0.1);
        for (int i = 0; i < steps; ++i)
            angle += angle_between(s.at(double(i) / steps) - p, s.at(double(i + 1) / steps) - p);
    }
    return std::abs(angle) > kPi;
}

// The points that two strokes share, touching included.
std::vector<gp_XY> crossings(const Stroke& a, const Stroke& b) {
    constexpr double kTouch = 1e-7;
    std::vector<gp_XY> points = {a.from, a.to, b.from, b.to};
    if (a.line() && b.line()) {
        const gp_XY u = a.to - a.from, v = b.to - b.from;
        if (std::abs(u ^ v) > 1e-12 * u.Modulus() * v.Modulus())
            points.push_back(a.from + u * (((b.from - a.from) ^ v) / (u ^ v)));
    } else if (a.line() || b.line()) {
        const Stroke &line = a.line() ? a : b, &round = a.line() ? b : a;
        const gp_XY along = (line.to - line.from).Normalized();
        const gp_XY foot = line.from + along * ((round.centre - line.from) * along);
        const double off = (foot - round.centre).Modulus(), r = round.radius();
        if (off < r + kTouch) {
            const double half = std::sqrt(std::max(0.0, r * r - off * off));
            points.push_back(foot + along * half);
            points.push_back(foot - along * half);
        }
    } else {
        const gp_XY between = b.centre - a.centre;
        const double d = between.Modulus(), ra = a.radius(), rb = b.radius();
        if (d > kTouch && d < ra + rb + kTouch && d > std::abs(ra - rb) - kTouch) {
            const gp_XY along = between / d;
            const double x = (d * d + ra * ra - rb * rb) / (2 * d);
            const double half = std::sqrt(std::max(0.0, ra * ra - x * x));
            points.push_back(a.centre + along * x + rightward(along) * half);
            points.push_back(a.centre + along * x - rightward(along) * half);
        }
    }
    points.erase(std::remove_if(points.begin(), points.end(), [&](const gp_XY& p) {
        return a.distance(p) > kTouch || b.distance(p) > kTouch;
    }), points.end());
    return points;
}

}  // namespace

std::vector<TopoDS_Face> widened_outline(const std::vector<TopoDS_Face>& faces, double by) {
    if (faces.empty() || !(by > 0)) return {};
    const BRepAdaptor_Surface surface(faces.front());
    if (surface.GetType() != GeomAbs_Plane) return {};
    const gp_Ax3 at = surface.Plane().Position();

    // The outlines, with the material on their left.
    std::vector<Loop> outlines;
    for (const TopoDS_Face& face : faces) {
        const std::size_t first = outlines.size();
        std::size_t outer = first;
        for (TopExp_Explorer ex(face, TopAbs_WIRE); ex.More(); ex.Next()) {
            outlines.push_back(strokes_of(TopoDS::Wire(ex.Current()), face, at, by));
            if (outlines.back().empty()) return {};
            if (std::abs(area(outlines.back())) > std::abs(area(outlines[outer])))
                outer = outlines.size() - 1;
        }
        for (std::size_t i = first; i < outlines.size(); ++i) {
            if ((area(outlines[i]) > 0) == (i == outer)) continue;
            std::reverse(outlines[i].begin(), outlines[i].end());
            for (Stroke& stroke : outlines[i]) stroke = stroke.reversed();
        }
    }

    // Every stroke moved out by `by`, and joined to the next where they part.
    std::vector<Stroke> moved;
    struct Corner { gp_XY tip, before, point, after; };
    std::vector<Corner> corners;  // the sharp ones, which reach farther out than `by`
    for (const Loop& loop : outlines) {
        std::vector<Stroke> out(loop.size());
        std::vector<Loop> joints(loop.size());
        for (std::size_t i = 0; i < loop.size(); ++i) {
            out[i] = loop[i];
            out[i].from += rightward(loop[i].direction(0)) * by;
            out[i].to += rightward(loop[i].direction(1)) * by;
        }
        for (std::size_t i = 0; i < loop.size(); ++i) {
            const std::size_t next = (i + 1) % loop.size();
            const gp_XY tip = loop[i].to, a = loop[i].direction(1), b = loop[next].direction(0);
            const double turn = angle_between(a, b);
            if (std::abs(turn) < kSmooth) {
                const gp_XY both = (out[i].to + out[next].from) * 0.5;
                if (i != next) out[i].end_at(both), out[next].start_at(both);
            } else if (turn > 0 && turn < kPi / 2 + 1e-6) {
                const Corner corner{tip, out[i].to,
                                    tip + (rightward(a) + rightward(b)) * (by / (1 + a * b)),
                                    out[next].from};
                corners.push_back(corner);
                Stroke side;
                if (loop[i].line()) out[i].to = corner.point;
                else side.from = corner.before, side.to = corner.point, joints[i].push_back(side);
                if (loop[next].line()) out[next].from = corner.point;
                else side.from = corner.point, side.to = corner.after, joints[i].push_back(side);
            } else if (turn > 0) {
                Stroke round;
                round.from = out[i].to;
                round.to = out[next].from;
                round.centre = tip;
                round.turn = turn;
                joints[i].push_back(round);
            }
        }
        for (std::size_t i = 0; i < loop.size(); ++i) {
            // An arc around the outside vanishes when it is moved past its centre.
            const bool gone = loop[i].turn < 0 && loop[i].radius() < by * (1 + 1e-6);
            if (!gone) moved.push_back(out[i]);
            moved.insert(moved.end(), joints[i].begin(), joints[i].end());
        }
    }

    // Split them where they meet, and keep what nothing reaches past.
    std::vector<std::vector<double>> splits(moved.size(), {0.0, 1.0});
    for (std::size_t i = 0; i < moved.size(); ++i) {
        for (std::size_t j = i + 1; j < moved.size(); ++j) {
            for (const gp_XY& p : crossings(moved[i], moved[j])) {
                for (const std::size_t k : {i, j}) {
                    const double s = moved[k].along(p);
                    if (s > 0 && s < 1) splits[k].push_back(s);
                }
            }
        }
    }
    const auto outside = [&](const gp_XY& p, double least) {
        for (const Loop& loop : outlines)
            for (const Stroke& stroke : loop)
                if (stroke.distance(p) < least) return false;
        for (const Corner& c : corners) {
            const gp_XY ring[] = {c.tip, c.before, c.point, c.after};
            bool in = true;
            for (int i = 0; i < 4 && in; ++i)
                in = ((ring[(i + 1) % 4] - ring[i]).Normalized() ^ (p - ring[i])) > 1e-7;
            if (in) return false;
        }
        int around = 0;
        for (const Loop& loop : outlines)
            if (goes_around(loop, p)) around += area(loop) > 0 ? 1 : -1;
        return around <= 0;
    };
    std::vector<Stroke> kept;
    for (std::size_t i = 0; i < moved.size(); ++i) {
        std::sort(splits[i].begin(), splits[i].end());
        double last = 0;
        for (const double s : splits[i]) {
            if ((s - last) * moved[i].length() < kShort) continue;
            Stroke part = moved[i].part(last, s);
            last = s;
            // A hair farther out, so that two sides of a gap that just closes do not count.
            const gp_XY beside = part.at(0.5) + rightward(part.direction(0.5)) *
                                                    (kClose * by + Precision::Confusion());
            if (!outside(beside, by + Precision::Confusion())) continue;
            // Two faces with sides in line can put the same stretch there twice.
            const bool twice = std::any_of(kept.begin(), kept.end(), [&](const Stroke& other) {
                return (other.from - part.from).Modulus() + (other.to - part.to).Modulus() +
                           (other.at(0.5) - part.at(0.5)).Modulus() < 1e-6;
            });
            if (!twice) kept.push_back(part);
        }
    }

    // Follow what is left around. Where two loops touch, stay on the same side of the material.
    std::vector<Loop> rings;
    Loop spare;
    std::vector<std::size_t> visit(kept.size(), 0);  // which walk came by first, from 1
    for (std::size_t start = 0; start < kept.size(); ++start) {
        if (visit[start]) continue;
        std::vector<std::size_t> path;
        std::size_t now = start;
        while (!visit[now]) {
            visit[now] = start + 1;
            path.push_back(now);
            const gp_XY end = kept[now].to, back = kept[now].direction(1).Reversed();
            const auto gap = [&](const Stroke& other) { return (other.from - end).Modulus(); };
            const Stroke& nearest = *std::min_element(kept.begin(), kept.end(), [&](
                const Stroke& a, const Stroke& b) { return gap(a) < gap(b); });
            if (gap(nearest) > 3 * kShort) return {};
            std::size_t next = kept.size();
            double least = std::numeric_limits<double>::max();
            for (std::size_t i = 0; i < kept.size(); ++i) {
                if (gap(kept[i]) > gap(nearest) + 1e-7) continue;
                double clockwise = -angle_between(back, kept[i].direction(0));
                if (clockwise < 1e-9) clockwise += 2 * kPi;
                if (clockwise < least) least = clockwise, next = i;
            }
            now = next;
        }
        // Where one side runs into another at next to no angle, both are kept for a bit. The walk
        // then ends in a ring that leaves out the first of its strokes, or in one found before.
        const auto closed = visit[now] == start + 1 ? std::find(path.begin(), path.end(), now)
                                                    : path.end();
        for (auto i = path.begin(); i != closed; ++i) spare.push_back(kept[*i]);
        Loop ring;
        for (auto i = closed; i != path.end(); ++i) ring.push_back(kept[*i]);
        if (ring.empty()) continue;
        // Put strokes that were only split together again.
        std::size_t first = 0;
        while (first + 1 < ring.size() &&
               ring[first].continues(ring[(first + ring.size() - 1) % ring.size()]))
            ++first;
        std::rotate(ring.begin(), ring.begin() + first, ring.end());
        Loop whole;
        for (const Stroke& stroke : ring) {
            if (!whole.empty() && stroke.continues(whole.back())) {
                whole.back().to = stroke.to;
                whole.back().turn += stroke.turn;
            } else {
                whole.push_back(stroke);
            }
        }
        rings.push_back(whole);
    }
    for (const Stroke& stroke : spare) {
        for (const double s : {0.0, 0.5, 1.0}) {
            double least = std::numeric_limits<double>::max();
            for (const Loop& ring : rings)
                for (const Stroke& other : ring)
                    least = std::min(least, other.distance(stroke.at(s)));
            if (least > 1e-4 * by) return {};
        }
    }

    const auto lift = [&](const gp_XY& p) { return ElCLib::To3d(at.Ax2(), gp_Pnt2d(p)); };
    const auto wire_of = [&](const Loop& ring) {
        std::vector<TopoDS_Vertex> ends;
        const BRep_Builder builder;
        for (const Stroke& s : ring) {
            const TopoDS_Vertex vertex = BRepBuilderAPI_MakeVertex(lift(s.from));
            const gp_XY other = (&s == &ring.front() ? ring.back() : *(&s - 1)).to;
            builder.UpdateVertex(vertex, 1.1 * (other - s.from).Modulus() + Precision::Confusion());
            ends.push_back(vertex);
        }
        BRepBuilderAPI_MakeWire wire;
        for (std::size_t i = 0; i < ring.size(); ++i) {
            const Stroke& s = ring[i];
            const TopoDS_Vertex &a = ends[i], &b = ends[(i + 1) % ring.size()];
            if (s.line()) {
                wire.Add(BRepBuilderAPI_MakeEdge(a, b).Edge());
                continue;
            }
            const gp_Dir axis = s.turn > 0 ? at.Direction() : at.Direction().Reversed();
            const gp_Ax2 around(lift(s.centre), axis, gp_Vec(lift(s.centre), lift(s.from)));
            const Handle(Geom_Curve) circle = new Geom_Circle(around, s.radius());
            wire.Add(BRepBuilderAPI_MakeEdge(circle, a, b, 0,
                                             std::min(std::abs(s.turn), 2 * kPi)).Edge());
        }
        return wire.IsDone() ? wire.Wire() : TopoDS_Wire();
    };
    std::vector<std::vector<TopoDS_Wire>> wires(rings.size());  // of each ring around material
    for (std::size_t i = 0; i < rings.size(); ++i) {
        std::size_t owner = i;
        for (std::size_t j = 0; j < rings.size() && area(rings[i]) < 0; ++j)
            if (area(rings[j]) > 0 && goes_around(rings[j], rings[i].front().at(0.5)) &&
                (owner == i || area(rings[j]) < area(rings[owner])))
                owner = j;
        const TopoDS_Wire wire = wire_of(rings[i]);
        if (wire.IsNull() || area(rings[owner]) <= 0) return {};
        wires[owner].insert(owner == i ? wires[i].begin() : wires[owner].end(), wire);
    }
    std::vector<TopoDS_Face> out;
    for (const std::vector<TopoDS_Wire>& edges : wires) {
        if (edges.empty()) continue;
        BRepBuilderAPI_MakeFace face(gp_Pln(at), edges.front());
        for (std::size_t i = 1; i < edges.size(); ++i) face.Add(edges[i]);
        if (!face.IsDone()) return {};
        out.push_back(face.Face());
    }
    return out;
}

}  // namespace geom

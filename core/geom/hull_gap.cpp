#include "geom/hull_gap.h"

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRep_Tool.hxx>
#include <GeomAbs_CurveType.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <Geom_BSplineCurve.hxx>
#include <Geom_BSplineSurface.hxx>
#include <Geom_BezierCurve.hxx>
#include <Geom_BezierSurface.hxx>
#include <Precision.hxx>
#include <TopExp.hxx>
#include <TopoDS_Vertex.hxx>
#include <gp_Ax3.hxx>
#include <gp_Circ.hxx>
#include <gp_Cone.hxx>
#include <gp_Cylinder.hxx>
#include <gp_Elips.hxx>
#include <gp_Pnt.hxx>
#include <gp_Sphere.hxx>
#include <gp_Torus.hxx>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace geom {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kMaxPoles = 400;

struct Corner {
    gp_XYZ apart, a, b;  // apart = a - b
};

// The point of the simplex nearest the origin; keeps only the corners it lies between.
// Returns false when it is the origin itself.
bool nearest(std::vector<Corner>& simplex, gp_XYZ& apart, gp_XYZ& a, gp_XYZ& b) {
    const int n = static_cast<int>(simplex.size());
    double best = std::numeric_limits<double>::max();
    std::array<double, 4> best_weights{};
    int best_set = 0, best_count = 0;
    for (int set = 1; set < (1 << n); ++set) {
        int at[4], count = 0;
        for (int i = 0; i < n; ++i)
            if (set & (1 << i)) at[count++] = i;
        const gp_XYZ& p0 = simplex[at[0]].apart;
        std::array<double, 4> weight{};
        if (count == 1) {
            weight[at[0]] = 1.0;
        } else if (count == 2) {
            const gp_XYZ e = simplex[at[1]].apart - p0;
            const double length = e.SquareModulus();
            if (length <= 0.0) continue;
            const double t = -p0.Dot(e) / length;
            if (t <= 0.0 || t >= 1.0) continue;
            weight[at[0]] = 1.0 - t;
            weight[at[1]] = t;
        } else if (count == 3) {
            const gp_XYZ e = simplex[at[1]].apart - p0, f = simplex[at[2]].apart - p0;
            const double ee = e.SquareModulus(), ff = f.SquareModulus(), ef = e.Dot(f);
            const double det = ee * ff - ef * ef;
            if (det <= 1e-14 * ee * ff) continue;
            const double pe = -p0.Dot(e), pf = -p0.Dot(f);
            const double s = (pe * ff - pf * ef) / det, t = (pf * ee - pe * ef) / det;
            if (s <= 0.0 || t <= 0.0 || s + t >= 1.0) continue;
            weight[at[0]] = 1.0 - s - t;
            weight[at[1]] = s;
            weight[at[2]] = t;
        } else {
            const gp_XYZ e = simplex[1].apart - p0, f = simplex[2].apart - p0,
                         g = simplex[3].apart - p0;
            const double det = e.Dot(f.Crossed(g));
            if (std::abs(det) <= 1e-14 * e.Modulus() * f.Modulus() * g.Modulus()) continue;
            const gp_XYZ to = p0 * -1.0;
            const double r = to.Dot(f.Crossed(g)) / det, s = e.Dot(to.Crossed(g)) / det,
                         t = e.Dot(f.Crossed(to)) / det;
            if (r < 0.0 || s < 0.0 || t < 0.0 || r + s + t > 1.0) continue;
            return false;
        }
        gp_XYZ point(0.0, 0.0, 0.0);
        for (int i = 0; i < count; ++i) point += simplex[at[i]].apart * weight[at[i]];
        // Between two that are equally near but for rounding, more corners tell the direction
        // better.
        const double distance = point.SquareModulus();
        const double rounding = count > best_count ? 1e-14 : -1e-14;
        if (distance < best * (1.0 + rounding)) {
            best = distance;
            best_weights = weight;
            best_set = set;
            best_count = count;
        }
    }
    std::vector<Corner> kept;
    apart = a = b = gp_XYZ(0.0, 0.0, 0.0);
    for (int i = 0; i < n; ++i) {
        if (!(best_set & (1 << i))) continue;
        apart += simplex[i].apart * best_weights[i];
        a += simplex[i].a * best_weights[i];
        b += simplex[i].b * best_weights[i];
        kept.push_back(simplex[i]);
    }
    simplex = std::move(kept);
    return true;
}

// `apart` made square to the line or plane through the corners. It is that already but for
// rounding, which counts for a wide flat face: the least tilt moves its far end a lot.
gp_XYZ squared(const std::vector<Corner>& simplex, const gp_XYZ& apart) {
    if (simplex.size() < 2) return apart;
    const gp_XYZ along = simplex[1].apart - simplex[0].apart;
    if (simplex.size() == 3) {
        const gp_XYZ normal = along.Crossed(simplex[2].apart - simplex[0].apart);
        const double size = normal.SquareModulus();
        return size > 0.0 ? normal * (apart.Dot(normal) / size) : apart;
    }
    return apart - along * (apart.Dot(along) / along.SquareModulus());
}

}  // namespace

Hull::Angles Hull::Angles::between(double first, double last) {
    Angles out;
    const double half = 0.5 * std::abs(last - first), middle = 0.5 * (first + last);
    if (half >= kPi) return out;
    out.cosine = std::cos(middle);
    out.sine = std::sin(middle);
    out.reach = std::cos(half) - 1e-12;
    return out;
}

void Hull::add(const Hull& other, double pad) {
    known_ = known_ && other.known_;
    loose_ = loose_ || other.loose_;
    const auto append = [pad](auto& to, const auto& from) {
        for (auto item : from) {
            item.pad = std::max(item.pad, pad);
            to.push_back(item);
        }
    };
    append(points_, other.points_);
    append(arcs_, other.arcs_);
    append(patches_, other.patches_);
}

void Hull::add_box(const Bnd_Box& box) {
    if (box.IsVoid() || box.IsOpen()) {
        known_ = false;
        return;
    }
    double x0, y0, z0, x1, y1, z1;
    box.Get(x0, y0, z0, x1, y1, z1);
    for (int corner = 0; corner < 8; ++corner)
        add(gp_XYZ(corner & 1 ? x1 : x0, corner & 2 ? y1 : y0, corner & 4 ? z1 : z0));
    loose_ = true;
}

void Hull::add_arc(const gp_XYZ& centre, const gp_XYZ& x, const gp_XYZ& y, double first,
                   double last, double pad) {
    for (const double t : {first, last}) add(centre + x * std::cos(t) + y * std::sin(t), pad);
    arcs_.push_back({centre, x, y, Angles::between(first, last), pad});
}

void Hull::add_edge(const TopoDS_Edge& edge, const std::vector<Bnd_Box>& pieces) {
    if (BRep_Tool::Degenerated(edge)) return;  // a point, which is its vertex
    if (!BRep_Tool::IsGeometric(edge) || pieces.empty()) {
        known_ = false;
        return;
    }
    const BRepAdaptor_Curve curve(edge);
    const double first = curve.FirstParameter(), last = curve.LastParameter();
    // For a placed edge the curve is a copy, which lives no longer than this handle.
    const auto add_poles = [this](const auto& spline) {
        for (const gp_Pnt& pole : spline->Poles()) add(pole.XYZ());
        loose_ = true;
    };
    TopoDS_Vertex ends[2];
    TopExp::Vertices(edge, ends[0], ends[1]);
    for (const double t : {first, last}) {
        gp_Pnt point = curve.Value(t);
        // The vertex itself where it is the same point, so that it is one for all its edges.
        for (const TopoDS_Vertex& end : ends)
            if (!end.IsNull() && BRep_Tool::Pnt(end).IsEqual(point, 1e-10))
                point = BRep_Tool::Pnt(end);
        add(point.XYZ());
    }
    switch (curve.GetType()) {
        case GeomAbs_Line:
            return;
        case GeomAbs_Circle:
        case GeomAbs_Ellipse: {
            const gp_XYZ centre = curve.GetType() == GeomAbs_Circle
                                      ? curve.Circle().Location().XYZ()
                                      : curve.Ellipse().Location().XYZ();
            arcs_.push_back({centre, curve.Value(0.0).XYZ() - centre,
                             curve.Value(0.5 * kPi).XYZ() - centre,
                             Angles::between(first, last), 0.0});
            return;
        }
        // A curve lies within the hull of its poles.
        case GeomAbs_BezierCurve:
            if (curve.NbPoles() > kMaxPoles) break;
            return add_poles(curve.Bezier());
        case GeomAbs_BSplineCurve:
            if (curve.NbPoles() > kMaxPoles) break;
            return add_poles(curve.BSpline());
        default:
            break;
    }
    for (const Bnd_Box& piece : pieces) add_box(piece);
}

bool Hull::has(const Arc& arc) const {
    static constexpr double kClose = 1e-9;
    const auto same = [](const gp_XYZ& a, const gp_XYZ& b) {
        return (a - b).SquareModulus() < kClose * kClose;
    };
    const auto middle = [](const Arc& a) { return a.x * a.angles.cosine + a.y * a.angles.sine; };
    const gp_XYZ normal = arc.x.Crossed(arc.y);
    return std::any_of(arcs_.begin(), arcs_.end(), [&](const Arc& own) {
        const bool whole = arc.angles.reach < -1.0;
        return same(own.centre, arc.centre) &&
               std::abs(own.x.Modulus() - arc.x.Modulus()) < kClose &&
               std::abs(own.y.Modulus() - arc.y.Modulus()) < kClose &&
               normal.Crossed(own.x.Crossed(own.y)).Modulus() <=
                   kClose * normal.SquareModulus() &&
               (whole ? own.angles.reach < -1.0
                      : std::abs(own.angles.reach - arc.angles.reach) < kClose &&
                            same(middle(own), middle(arc)));
    });
}

bool Hull::add_face(const TopoDS_Face& face, const Hull& edges, double pad, const Bnd_Box& box) {
    const BRepAdaptor_Surface surface(face, Standard_True);
    const double u0 = surface.FirstUParameter(), u1 = surface.LastUParameter(),
                 v0 = surface.FirstVParameter(), v1 = surface.LastVParameter();
    if (Precision::IsInfinite(u0) || Precision::IsInfinite(u1) || Precision::IsInfinite(v0) ||
        Precision::IsInfinite(v1)) {
        known_ = false;
        return false;
    }
    // An edge known only loosely, such as that of a hole drilled across a shaft, would spoil
    // the simple shape of a round face. The arcs at the ends of its range hold it too, and
    // nothing more where they are edges themselves.
    const auto ring = [&](const gp_Ax3& at, double radius, double height) {
        add_arc(at.Location().XYZ() + at.Direction().XYZ() * height,
                at.XDirection().XYZ() * radius, at.YDirection().XYZ() * radius, u0, u1, pad);
        loose_ = loose_ || !edges.has(arcs_.back());
    };
    const auto patch = [&](const gp_Ax3& at, double around, double radius) {
        const gp_XYZ centre = at.Location().XYZ(), x = at.XDirection().XYZ(),
                     y = at.YDirection().XYZ(), z = at.Direction().XYZ();
        const Angles u = Angles::between(u0, u1), v = Angles::between(v0, v1);
        patches_.push_back({centre, x, y, z, around, radius, u, v, edges.loose_ ? pad : 0.0});
        if (!edges.loose_) return add(edges, pad);
        for (const double at_v : {v0, v1})
            ring(at, around + radius * std::cos(at_v), radius * std::sin(at_v));
        for (const double at_u : {u0, u1}) {
            const gp_XYZ out = x * std::cos(at_u) + y * std::sin(at_u);
            add_arc(centre + out * around, out * radius, z * radius, v0, v1, pad);
        }
        const bool whole = u.reach < -1.0 && v1 - v0 >= (around > 0.0 ? 2.0 : 1.0) * kPi - 1e-9;
        loose_ = !whole;
    };
    switch (surface.GetType()) {
        case GeomAbs_Cylinder:
            if (!edges.loose_) break;
            for (const double v : {v0, v1})
                ring(surface.Cylinder().Position(), surface.Cylinder().Radius(), v);
            return true;
        case GeomAbs_Cone: {
            if (!edges.loose_) break;
            const gp_Cone cone = surface.Cone();
            for (const double v : {v0, v1})
                ring(cone.Position(), cone.RefRadius() + v * std::sin(cone.SemiAngle()),
                     v * std::cos(cone.SemiAngle()));
            return true;
        }
        case GeomAbs_Plane:
        case GeomAbs_SurfaceOfExtrusion:
            break;
        case GeomAbs_Sphere:
            patch(surface.Sphere().Position(), 0.0, surface.Sphere().Radius());
            return false;
        case GeomAbs_Torus:
            if (surface.Torus().MajorRadius() <= surface.Torus().MinorRadius()) {
                add_box(box);
                return false;
            }
            patch(surface.Torus().Position(), surface.Torus().MajorRadius(),
                  surface.Torus().MinorRadius());
            return false;
        // A spline surface lies within the hull of its poles.
        case GeomAbs_BezierSurface:
        case GeomAbs_BSplineSurface: {
            if (surface.NbUPoles() * surface.NbVPoles() > kMaxPoles) {
                add_box(box);
                return false;
            }
            const auto add_poles = [&](const auto& spline) {
                for (const gp_Pnt& pole : spline->Poles()) add(pole.XYZ(), pad);
                loose_ = true;
            };
            if (surface.GetType() == GeomAbs_BezierSurface) add_poles(surface.Bezier());
            else add_poles(surface.BSpline());
            return false;
        }
        default:
            add_box(box);
            return false;
    }
    add(edges, pad);
    return true;
}

void Hull::remove_repeated() {
    const auto unique = [](auto& items, auto key) {
        std::sort(items.begin(), items.end(), [&](const auto& a, const auto& b) {
            const auto x = key(a), y = key(b);
            return x != y ? x < y : a.pad > b.pad;  // the widest first
        });
        items.erase(std::unique(items.begin(), items.end(), [&](const auto& a, const auto& b) {
                        return key(a) == key(b);
                    }), items.end());
    };
    unique(points_, [](const Point& p) {
        return std::array<double, 3>{p.at.X(), p.at.Y(), p.at.Z()};
    });
    unique(arcs_, [](const Arc& arc) {
        return std::array<double, 12>{
            arc.centre.X(), arc.centre.Y(), arc.centre.Z(), arc.x.X(), arc.x.Y(), arc.x.Z(),
            arc.y.X(), arc.y.Y(), arc.y.Z(), arc.angles.cosine, arc.angles.sine,
            arc.angles.reach};
    });
}

gp_XYZ Hull::farthest(const gp_XYZ& direction) const {
    const double length = direction.Modulus();
    double best = -std::numeric_limits<double>::max(), pad = 0.0;
    gp_XYZ at(0.0, 0.0, 0.0);
    for (const Point& p : points_) {
        const double reach = p.at.Dot(direction) + p.pad * length;
        if (reach > best) {
            best = reach;
            at = p.at;
            pad = p.pad;
        }
    }
    for (const Arc& arc : arcs_) {
        const double x = arc.x.Dot(direction), y = arc.y.Dot(direction);
        const double h = std::sqrt(x * x + y * y);
        const double reach = arc.centre.Dot(direction) + h + arc.pad * length;
        if (reach <= best || h <= 0.0 || !arc.angles.hold(x / h, y / h)) continue;
        best = reach;
        at = arc.centre + arc.x * (x / h) + arc.y * (y / h);
        pad = arc.pad;
    }
    for (const Patch& patch : patches_) {
        const double x = patch.x.Dot(direction), y = patch.y.Dot(direction),
                     z = patch.z.Dot(direction);
        const double out = std::sqrt(x * x + y * y);
        const double reach = patch.centre.Dot(direction) + patch.ring * out +
                             patch.radius * length + patch.pad * length;
        if (reach <= best) continue;
        // Straight along the axis every angle around reaches equally far.
        const double c = out > 0.0 ? x / out : patch.around.cosine;
        const double s = out > 0.0 ? y / out : patch.around.sine;
        if (!patch.around.hold(c, s) || !patch.across.hold(out / length, z / length)) continue;
        best = reach;
        at = patch.centre +
             (patch.x * c + patch.y * s) * (patch.ring + patch.radius * out / length) +
             patch.z * (patch.radius * z / length);
        pad = patch.pad;
    }
    return pad > 0.0 ? at + direction * (pad / length) : at;
}

// The Gilbert-Johnson-Keerthi search: the difference of the hulls is convex too, and its
// nearest point to the origin is closed in on by tetrahedra of its outermost points.
HullGap hull_gap(const Hull& a, const Hull& b, double enough) {
    constexpr int kMaxSteps = 100, kMaxStalls = 4;
    constexpr double kClose = 1e-10;
    HullGap gap;
    std::vector<Corner> simplex;
    gp_XYZ apart(1.0, 0.0, 0.0);
    int stalls = 0;
    for (int step = 0; step < kMaxSteps; ++step) {
        const gp_XYZ on_a = a.farthest(apart * -1.0), on_b = b.farthest(apart);
        const gp_XYZ corner = on_a - on_b;
        const double size = apart.Modulus();
        // Everything lies beyond the plane through this corner.
        if (step) gap.at_least = std::max(gap.at_least, apart.Dot(corner) / size);
        if (gap.at_least >= enough || gap.at_most - gap.at_least <= kClose) return gap;
        for (const Corner& known : simplex)
            if ((known.apart - corner).SquareModulus() == 0.0) return gap;
        simplex.push_back({corner, on_a, on_b});
        gp_XYZ closer, closer_a, closer_b;
        if (!nearest(simplex, closer, closer_a, closer_b)) return {0.0, 0.0, on_a, on_b};
        const double distance = closer.Modulus();
        if (distance < gap.at_most) {
            gap.at_most = distance;
            gap.on_a = closer_a;
            gap.on_b = closer_b;
        } else if (++stalls > kMaxStalls) {
            return gap;  // as near as the arithmetic gets
        }
        apart = squared(simplex, closer);
        if (distance < enough && enough < std::numeric_limits<double>::max()) return gap;
        if (distance <= kClose) return {0.0, distance, closer_a, closer_b};
    }
    return gap;
}

}  // namespace geom

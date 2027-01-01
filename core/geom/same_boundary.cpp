#include "geom/same_boundary.h"
#include "geom/face_normal.h"

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRep_Tool.hxx>
#include <Standard_Failure.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <gp_Circ.hxx>
#include <gp_Cone.hxx>
#include <gp_Cylinder.hxx>
#include <gp_Elips.hxx>
#include <gp_Lin.hxx>
#include <gp_Sphere.hxx>
#include <gp_Torus.hxx>

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>
#include <vector>

namespace chudware::geom {
namespace {

// The outlines on one curve. Going along an edge adds its end and takes away its start, and each
// outline runs around its face in the same sense. So an edge between two faces of one surface
// cancels, and so do the outlines of both bodies, once those of the second count backwards.
struct Outline {
    GeomAbs_CurveType type;
    gp_Ax2 frame;            // a line runs along its axis
    double major = 0, minor = 0;
    std::vector<std::pair<gp_Pnt, int>> ends;
    double turned = 0;       // the angle covered on a circle or an ellipse
};
struct Surface {
    GeomAbs_SurfaceType type;
    gp_Ax1 axis;             // a plane looks along it; a sphere only has the location
    double major = 0, minor = 0;  // for a cone: the radius at the location, and the slope
    double side = 1;         // whether the material is inside, and which half of a cone it is
    std::vector<Outline> outlines;
    bool in_a = false, in_b = false;
};

double across(const gp_Dir& x, const gp_Dir& y) { return x.XYZ().CrossMagnitude(y.XYZ()); }
bool on_line(const gp_Ax1& line, const gp_Pnt& p, double tolerance) {
    return gp_Lin(line).Distance(p) <= tolerance;
}
constexpr double kAngle = 1e-6;

bool same_surface(const Surface& x, const Surface& y, double tolerance) {
    if (x.type != y.type || x.side != y.side || std::abs(x.major - y.major) > tolerance) return false;
    const gp_Dir &along = x.axis.Direction(), &other = y.axis.Direction();
    const gp_Pnt &at = x.axis.Location(), &there = y.axis.Location();
    switch (x.type) {
        case GeomAbs_Plane:
            return along.Dot(other) > 0 && across(along, other) < kAngle &&
                   std::abs(gp_Vec(at, there).Dot(along)) <= tolerance;
        case GeomAbs_Cylinder:
            return across(along, other) < kAngle && on_line(x.axis, there, tolerance);
        case GeomAbs_Sphere:
            return at.Distance(there) <= tolerance;
        default:  // a cone measured from its apex, or a torus
            return across(along, other) < kAngle && at.Distance(there) <= tolerance &&
                   std::abs(x.minor - y.minor) <= (x.type == GeomAbs_Cone ? kAngle : tolerance) &&
                   (x.type == GeomAbs_Torus || along.Dot(other) > 0);
    }
}

std::optional<Surface> surface_of(const TopoDS_Face& face) {
    const BRepAdaptor_Surface adapted(face, Standard_False);
    Surface s{adapted.GetType()};
    const auto place = [&](const gp_Ax3& frame) {
        s.axis = frame.Axis();
        s.side = surface_outward_sign(face, frame);
    };
    switch (s.type) {
        case GeomAbs_Plane:
            s.axis = gp_Ax1(adapted.Plane().Location(), plane_outward_normal(face, adapted.Plane()));
            return s;
        case GeomAbs_Cylinder:
            place(adapted.Cylinder().Position());
            s.major = adapted.Cylinder().Radius();
            return s;
        case GeomAbs_Sphere:
            place(adapted.Sphere().Position());
            s.major = adapted.Sphere().Radius();
            return s;
        case GeomAbs_Torus:
            place(adapted.Torus().Position());
            s.major = adapted.Torus().MajorRadius();
            s.minor = adapted.Torus().MinorRadius();
            return s;
        case GeomAbs_Cone: {
            const gp_Cone cone = adapted.Cone();
            place(cone.Position());
            s.minor = std::abs(std::tan(cone.SemiAngle()));
            // The axis points from the apex into the half that the face is on.
            for (TopExp_Explorer it(face, TopAbs_EDGE); it.More(); it.Next()) {
                const TopoDS_Edge& edge = TopoDS::Edge(it.Current());
                if (BRep_Tool::Degenerated(edge)) continue;
                const BRepAdaptor_Curve curve(edge);
                const gp_Vec to(cone.Apex(), curve.Value((curve.FirstParameter() + curve.LastParameter()) / 2));
                const double height = to.Dot(s.axis.Direction());
                if (height == 0) return std::nullopt;
                s.axis = gp_Ax1(cone.Apex(), height > 0 ? s.axis.Direction() : s.axis.Direction().Reversed());
                // The frame looks away from the axis only on the half where its own radius is positive.
                if ((height > 0) != (cone.SemiAngle() > 0)) s.side = -s.side;
                return s;
            }
            return std::nullopt;
        }
        default: return std::nullopt;
    }
}

// Adds an edge of a face, `sign` times. False for a kind of curve that is not compared.
bool add_edge(Surface& surface, const TopoDS_Edge& edge, int sign, double tolerance) {
    if (BRep_Tool::Degenerated(edge)) return true;
    if (edge.Orientation() != TopAbs_FORWARD && edge.Orientation() != TopAbs_REVERSED) return false;
    if (edge.Orientation() == TopAbs_REVERSED) sign = -sign;
    const BRepAdaptor_Curve curve(edge);
    if (!curve.Is3DCurve()) return false;
    const double first = curve.FirstParameter(), last = curve.LastParameter();
    const gp_Pnt from = curve.Value(first), to = curve.Value(last);
    Outline o{curve.GetType()};
    if (o.type == GeomAbs_Line) {
        o.frame = gp_Ax2(curve.Line().Location(), curve.Line().Direction());
    } else if (o.type == GeomAbs_Circle) {
        o.frame = curve.Circle().Position();
        o.major = o.minor = curve.Circle().Radius();
    } else if (o.type == GeomAbs_Ellipse) {
        o.frame = curve.Ellipse().Position();
        o.major = curve.Ellipse().MajorRadius();
        o.minor = curve.Ellipse().MinorRadius();
    } else {
        return false;
    }
    const auto known = std::find_if(surface.outlines.begin(), surface.outlines.end(), [&](const Outline& k) {
        if (k.type != o.type) return false;
        if (o.type == GeomAbs_Line)
            return on_line(k.frame.Axis(), from, tolerance) && on_line(k.frame.Axis(), to, tolerance);
        return std::abs(k.major - o.major) <= tolerance && std::abs(k.minor - o.minor) <= tolerance &&
               k.frame.Location().Distance(o.frame.Location()) <= tolerance &&
               across(k.frame.Direction(), o.frame.Direction()) * o.major <= tolerance &&
               (o.type == GeomAbs_Circle ||
                across(k.frame.XDirection(), o.frame.XDirection()) * o.major <= tolerance);
    });
    const gp_Dir around = o.frame.Direction();
    Outline& outline = known == surface.outlines.end() ? surface.outlines.emplace_back(std::move(o)) : *known;
    if (outline.type != GeomAbs_Line)
        outline.turned += sign * (last - first) * (outline.frame.Direction().Dot(around) > 0 ? 1 : -1);
    for (const auto& [point, count] : {std::pair(to, sign), std::pair(from, -sign)}) {
        const auto opposite = std::find_if(outline.ends.begin(), outline.ends.end(), [&, c = count, p = point](const auto& end) {
            return end.second == -c && end.first.Distance(p) <= 2 * tolerance;
        });
        if (opposite == outline.ends.end()) outline.ends.emplace_back(point, count);
        else outline.ends.erase(opposite);
    }
    return true;
}

bool add_body(std::vector<Surface>& surfaces, const TopoDS_Shape& body, bool is_a, double tolerance) {
    // A loose shell or face encloses nothing.
    if (TopExp_Explorer(body, TopAbs_SHELL, TopAbs_SOLID).More() ||
        TopExp_Explorer(body, TopAbs_FACE, TopAbs_SHELL).More())
        return false;
    for (TopExp_Explorer it(body, TopAbs_FACE); it.More(); it.Next()) {
        const TopoDS_Face& face = TopoDS::Face(it.Current());
        if (face.Orientation() != TopAbs_FORWARD && face.Orientation() != TopAbs_REVERSED) return false;
        std::optional<Surface> found = surface_of(face);
        if (!found) return false;
        auto known = std::find_if(surfaces.begin(), surfaces.end(),
                                  [&](const Surface& s) { return same_surface(s, *found, tolerance); });
        if (known == surfaces.end()) {
            if (!is_a) return false;  // the other body has nothing there
            known = surfaces.insert(surfaces.end(), std::move(*found));
        }
        (is_a ? known->in_a : known->in_b) = true;
        for (TopExp_Explorer edges(face, TopAbs_EDGE); edges.More(); edges.Next())
            if (!add_edge(*known, TopoDS::Edge(edges.Current()), is_a ? 1 : -1, tolerance)) return false;
    }
    return true;
}

}  // namespace

bool same_boundary(const TopoDS_Shape& a, const TopoDS_Shape& b, double tolerance) {
    if (a.IsNull() || b.IsNull()) return false;
    try {
        std::vector<Surface> surfaces;
        if (!add_body(surfaces, a, true, tolerance) || !add_body(surfaces, b, false, tolerance)) return false;
        // Where the outlines cancel, the two bodies have the same part of the surface, or one has
        // all of it and the other nothing.
        return !surfaces.empty() && std::all_of(surfaces.begin(), surfaces.end(), [](const Surface& s) {
            return s.in_a && s.in_b && std::all_of(s.outlines.begin(), s.outlines.end(), [](const Outline& o) {
                return o.ends.empty() && std::abs(o.turned) < 1;  // otherwise a whole turn
            });
        });
    } catch (const Standard_Failure&) {
        return false;
    }
}

}  // namespace chudware::geom

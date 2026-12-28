#include "sim/glued_sheets.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <utility>

#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRepGProp.hxx>
#include <BRepTools.hxx>
#include <BRepTopAdaptor_FClass2d.hxx>
#include <Bnd_Box.hxx>
#include <GProp_GProps.hxx>
#include <IntCurvesFace_ShapeIntersector.hxx>
#include <Precision.hxx>
#include <Standard_Failure.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Face.hxx>
#include <gp_Lin.hxx>

namespace chudware::sim {
namespace {

constexpr double kExtent = 10.0;   // a sheet is this many times as wide as it is thick
constexpr double kThicker = 3.0;   // and its stack this many times as thick as the sheet
constexpr double kWidest = 40.0;   // elements wider than this many times the sheet chip its edges
constexpr double kCovered = 0.8;   // over at least this part of its area
constexpr int kSteps = 8;          // points along each side of a face

struct Solid {
    Bnd_Box box;
    double thick = 0.0, area = 0.0;
    std::unique_ptr<IntCurvesFace_ShapeIntersector> rays;
};

struct Point {
    gp_Pnt at;
    gp_Dir normal;
    double area;
};

std::vector<Point> points_on(const TopoDS_Shape& solid) {
    std::vector<Point> out;
    for (TopExp_Explorer ex(solid, TopAbs_FACE); ex.More(); ex.Next()) {
        const TopoDS_Face face = TopoDS::Face(ex.Current());
        double u0, u1, v0, v1;
        BRepTools::UVBounds(face, u0, u1, v0, v1);
        const BRepAdaptor_Surface surface(face);
        BRepTopAdaptor_FClass2d inside(face, Precision::PConfusion());
        const double cell = (u1 - u0) * (v1 - v0) / (kSteps * kSteps);
        for (int i = 0; i < kSteps; ++i)
            for (int j = 0; j < kSteps; ++j) {
                const gp_Pnt2d uv(u0 + (i + 0.5) * (u1 - u0) / kSteps, v0 + (j + 0.5) * (v1 - v0) / kSteps);
                if (inside.Perform(uv) != TopAbs_IN) continue;
                gp_Pnt at;
                gp_Vec along_u, along_v;
                surface.D1(uv.X(), uv.Y(), at, along_u, along_v);
                const gp_Vec normal = along_u.Crossed(along_v);
                if (normal.Magnitude() > 1e-12) out.push_back({at, gp_Dir(normal), normal.Magnitude() * cell});
            }
    }
    return out;
}

// How far solid `own` and what is glued to it reach along a line through one of its surface points.
double stack_at(std::vector<Solid>& solids, const Point& point, std::size_t own, const std::function<bool(std::size_t, std::size_t)>& glued) {
    const double touch = std::max(1e-3, 0.02 * solids[own].thick);
    struct Span {
        std::size_t solid;
        double from, to;
    };
    std::vector<Span> spans;
    const gp_Lin line(point.at, point.normal);
    for (std::size_t s = 0; s < solids.size(); ++s) {
        if (solids[s].box.IsOut(line)) continue;
        solids[s].rays->Perform(line, -Precision::Infinite(), Precision::Infinite());
        if (!solids[s].rays->IsDone()) continue;
        std::vector<double> hits;
        for (int k = 1; k <= solids[s].rays->NbPnt(); ++k) hits.push_back(solids[s].rays->WParameter(k));
        std::sort(hits.begin(), hits.end());
        hits.erase(std::unique(hits.begin(), hits.end(), [](double a, double b) { return b - a < 1e-6; }), hits.end());  // on an edge
        if (hits.size() % 2) continue;  // grazes it
        for (std::size_t k = 0; k < hits.size(); k += 2) spans.push_back({s, hits[k], hits[k + 1]});
    }
    const auto start = std::find_if(spans.begin(), spans.end(), [&](const Span& s) {
        return s.solid == own && std::min(std::abs(s.from), std::abs(s.to)) < touch;
    });
    if (start == spans.end()) return 0.0;
    double from = start->from, to = start->to;
    std::size_t first = own, last = own;
    for (bool grew = true; grew;) {
        grew = false;
        for (const Span& s : spans) {
            if (std::abs(s.from - to) < touch && s.to > to && glued(last, s.solid)) to = s.to, last = s.solid, grew = true;
            if (std::abs(s.to - from) < touch && s.from < from && glued(first, s.solid)) from = s.from, first = s.solid, grew = true;
        }
    }
    return to - from;
}

}  // namespace

std::vector<double> glued_sheet_mm(const std::vector<TopoDS_Shape>& shapes, const std::function<bool(std::size_t, std::size_t)>& glued) {
    std::vector<double> out(shapes.size(), 0.0);
    if (shapes.size() < 2) return out;
    try {
        std::vector<Solid> solids(shapes.size());
        for (std::size_t s = 0; s < shapes.size(); ++s) {
            GProp_GProps volume, area;
            BRepGProp::VolumeProperties(shapes[s], volume);
            BRepGProp::SurfaceProperties(shapes[s], area);
            BRepBndLib::Add(shapes[s], solids[s].box);
            solids[s].area = area.Mass();
            if (solids[s].area > 0.0) solids[s].thick = 2.0 * std::abs(volume.Mass()) / solids[s].area;
            solids[s].rays = std::make_unique<IntCurvesFace_ShapeIntersector>();
            solids[s].rays->Load(shapes[s], Precision::Confusion());
        }
        for (std::size_t s = 0; s < shapes.size(); ++s) {
            const double thick = solids[s].thick;
            if (!(thick > 0.0) || solids[s].area / 2 < std::pow(kExtent * thick, 2)) continue;
            std::vector<std::pair<double, double>> stacks;  // thickness, area
            double total = 0.0, covered = 0.0;
            for (const Point& point : points_on(shapes[s])) {
                total += point.area;
                const double stack = stack_at(solids, point, s, glued);
                if (stack < kThicker * thick) continue;
                covered += point.area;
                stacks.emplace_back(stack, point.area);
            }
            if (stacks.empty() || covered < kCovered * total) continue;
            std::sort(stacks.begin(), stacks.end());  // the thinnest tenth of its area decides
            double sum = 0.0;
            for (const auto& [stack, area] : stacks)
                if ((sum += area) >= 0.1 * covered) {
                    out[s] = std::min(stack, kWidest * thick);
                    break;
                }
        }
    } catch (const Standard_Failure&) {
        std::fill(out.begin(), out.end(), 0.0);  // each solid is then sized by itself
    }
    return out;
}

}  // namespace chudware::sim

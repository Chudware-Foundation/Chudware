#include "geom/optimal_box.h"

#include <Adaptor3d_Curve.hxx>
#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRep_Tool.hxx>
#include <BndLib_Add3dCurve.hxx>
#include <BndLib_AddSurface.hxx>
#include <GeomAbs_CurveType.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <Precision.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <gp_Ax1.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>

#include <algorithm>
#include <array>
#include <cstddef>
#include <vector>

namespace geom {
namespace {

using Extent = std::array<double, 6>;  // how far along -x, -y, -z, +x, +y, +z

Extent extent_of(const Bnd_Box& box) {
    double x0, y0, z0, x1, y1, z1;
    box.Get(x0, y0, z0, x1, y1, z1);
    return {-x0, -y0, -z0, x1, y1, z1};
}

struct Candidate {
    TopoDS_Face face;
    Extent reach;
    bool added = false;
};

// A box that surely holds the surface patch, void when none is known. BndLib encloses
// elementary and spline shapes analytically or by their control net. It samples the rest, which
// is no guarantee, so a revolved or extruded patch is enclosed from the curve that makes it.
Bnd_Box enclosing_box(const BRepAdaptor_Surface& surface) {
    Bnd_Box box;
    const GeomAbs_SurfaceType type = surface.GetType();
    if (type == GeomAbs_Plane || type == GeomAbs_Cylinder || type == GeomAbs_Cone ||
        type == GeomAbs_Sphere || type == GeomAbs_Torus || type == GeomAbs_BezierSurface ||
        type == GeomAbs_BSplineSurface) {
        BndLib_AddSurface::Add(surface, 0.0, box);
        return box;
    }
    if (type != GeomAbs_SurfaceOfRevolution && type != GeomAbs_SurfaceOfExtrusion) return box;
    const Handle(Adaptor3d_Curve) curve = surface.BasisCurve();
    if (curve->GetType() == GeomAbs_OffsetCurve || curve->GetType() == GeomAbs_OtherCurve) return box;
    const bool revolved = type == GeomAbs_SurfaceOfRevolution;
    Bnd_Box profile;
    BndLib_Add3dCurve::Add(*curve, revolved ? surface.FirstVParameter() : surface.FirstUParameter(),
                           revolved ? surface.LastVParameter() : surface.LastUParameter(), 0.0,
                           profile);
    if (profile.IsVoid() || profile.IsOpen()) return box;
    if (!revolved) {
        const gp_Vec along(surface.Direction());
        for (const double v : {surface.FirstVParameter(), surface.LastVParameter()}) {
            if (Precision::IsInfinite(v)) return Bnd_Box();
            gp_Trsf shift;
            shift.SetTranslation(along * v);
            box.Add(profile.Transformed(shift));
        }
        return box;
    }
    // Every point keeps its height and its distance from the axis: a coaxial cylinder.
    double x0, y0, z0, x1, y1, z1;
    profile.Get(x0, y0, z0, x1, y1, z1);
    const gp_Ax1 axis = surface.AxeOfRevolution();
    double low = 0.0, high = 0.0, radius = 0.0;
    for (int corner = 0; corner < 8; ++corner) {
        const gp_Vec to(axis.Location(), gp_Pnt(corner & 1 ? x1 : x0, corner & 2 ? y1 : y0,
                                                corner & 4 ? z1 : z0));
        const double height = to.Dot(gp_Vec(axis.Direction()));
        low = corner ? std::min(low, height) : height;
        high = corner ? std::max(high, height) : height;
        radius = std::max(radius, to.Crossed(gp_Vec(axis.Direction())).Magnitude());
    }
    for (const double height : {low, high}) {
        const gp_Pnt centre = axis.Location().Translated(gp_Vec(axis.Direction()) * height);
        box.Add(centre.Translated(gp_Vec(-radius, -radius, -radius)));
        box.Add(centre.Translated(gp_Vec(radius, radius, radius)));
    }
    return box;
}

}  // namespace

Bnd_Box optimal_box(const TopoDS_Shape& shape, bool with_tolerance) {
    Bnd_Box result;
    if (shape.IsNull()) return result;
    const auto add = [&](const TopoDS_Shape& part) {
        Bnd_Box box;
        BRepBndLib::AddOptimal(part, box, Standard_False, with_tolerance);
        if (box.IsVoid()) return;
        const Extent e = extent_of(box);
        result.Update(-e[0], -e[1], -e[2], e[3], e[4], e[5]);
    };
    std::vector<Candidate> faces;
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        const TopoDS_Face& face = TopoDS::Face(it.Current());
        Bnd_Box quick = enclosing_box(BRepAdaptor_Surface(face, Standard_True));
        if (quick.IsVoid() || quick.IsOpen()) {
            add(face);
            continue;
        }
        // The optimal box of a curved face can follow its edges, and an imported edge may lie
        // well off the surface.
        double tolerance = std::max(Precision::Confusion(), BRep_Tool::Tolerance(face));
        for (TopExp_Explorer e(face, TopAbs_EDGE); e.More(); e.Next()) {
            const TopoDS_Edge& edge = TopoDS::Edge(e.Current());
            tolerance = std::max(tolerance, BRep_Tool::Tolerance(edge));
            if (!BRep_Tool::Degenerated(edge) && BRep_Tool::IsGeometric(edge))
                BndLib_Add3dCurve::Add(BRepAdaptor_Curve(edge), 0.0, quick);
        }
        Extent reach = extent_of(quick);
        for (double& side : reach)
            side += with_tolerance ? 4.0 * tolerance : -Precision::Confusion();
        faces.push_back({face, reach});
    }
    for (TopExp_Explorer it(shape, TopAbs_EDGE, TopAbs_FACE); it.More(); it.Next())
        add(it.Current());
    for (TopExp_Explorer it(shape, TopAbs_VERTEX, TopAbs_EDGE); it.More(); it.Next())
        add(it.Current());
    // From the outside in, in each direction, until no face left could reach further.
    for (std::size_t side = 0; side < 6; ++side) {
        std::sort(faces.begin(), faces.end(), [side](const Candidate& a, const Candidate& b) {
            return a.reach[side] > b.reach[side];
        });
        for (Candidate& face : faces) {
            if (!result.IsVoid() && face.reach[side] <= extent_of(result)[side]) break;
            if (face.added) continue;
            add(face.face);
            face.added = true;
        }
    }
    return result;
}

}  // namespace geom

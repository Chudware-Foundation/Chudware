// Hole cutting-tool builder — see hole.h for the design rationale (the simplified
// shaft + optional cbore-cylinder / csink-cone model, ported from
// engine/doc/features/hole.py::_make_hole_tool).
//
// All pieces share the same axis (gp_Ax2 at `origin` pointing along `drill_dir`), so
// the shaft, the counterbore cylinder, and the countersink cone are coaxial; the
// caller positions the origin just above the target face (a small lift) so the tool
// cleanly clears the face's coplanarity when the doc model cuts it from the body.

#include "geom/hole.h"

#include <cmath>

#include <BRepPrimAPI_MakeCone.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <gp_Ax2.hxx>
#include <gp_Dir.hxx>
#include <gp_Pnt.hxx>

#include "geom/booleans.h"
#include "geom/transform.h"

namespace geom {

namespace {
constexpr double kPi = 3.14159265358979323846;
inline double radians(double deg) { return deg * kPi / 180.0; }
}  // namespace

TopoDS_Shape make_hole_tool(const Eigen::Vector3d& origin,
                            const Eigen::Vector3d& drill_dir,
                            HoleStyle style, const HoleDims& dims) {
    if (!(dims.diameter > 0.0) || !(dims.depth > 0.0)) return TopoDS_Shape();
    // Coaxial frame: cylinder/cone build along +axis from `origin` toward the
    // material (drill_dir). gp_Dir normalises drill_dir (it need not be unit-length).
    gp_Ax2 ax(gp_Pnt(origin.x(), origin.y(), origin.z()),
              gp_Dir(drill_dir.x(), drill_dir.y(), drill_dir.z()));

    // Shaft: the bore. radius = diameter/2, height = depth (already includes the
    // caller's lift so the mouth clears the face).
    const double r = dims.diameter / 2.0;
    TopoDS_Shape tool = BRepPrimAPI_MakeCylinder(ax, r, dims.depth).Shape();
    if (tool.IsNull()) return TopoDS_Shape();

    if (dims.tip_angle_deg > 0.0) {
        // Drill point: a cone from the shaft's end narrowing to its apex on the axis. It is
        // built from the apex back toward the mouth, so its surface opens along its own axis
        // (positive semi-angle), the way STEP and Parasolid write a drill point. Built from
        // the shaft end instead, the semi-angle is negative, and a boolean against an
        // imported copy of the same cone crashed inside OCCT's face-face intersection
        // (ProjLib_ComputeApprox, an NX drilled block, 2026-12-19).
        const double t = std::tan(radians(dims.tip_angle_deg / 2.0));
        const double tip_h = r / (t > 1e-9 ? t : 1e-9);
        const Eigen::Vector3d apex =
            origin + (dims.depth + tip_h) * drill_dir.normalized();
        gp_Ax2 tip_ax(gp_Pnt(apex.x(), apex.y(), apex.z()),
                      gp_Dir(-drill_dir.x(), -drill_dir.y(), -drill_dir.z()));
        TopoDS_Shape tip = BRepPrimAPI_MakeCone(tip_ax, 0.0, r, tip_h).Shape();
        if (tip.IsNull()) return TopoDS_Shape();
        tool = fuse(tool, tip);
    }

    if (style == HoleStyle::Cbore) {
        // Wider, shallow cylinder at the mouth (the counterbore pocket).
        const double cb_r = dims.cbore_d / 2.0;
        TopoDS_Shape cbore = BRepPrimAPI_MakeCylinder(ax, cb_r, dims.cbore_depth).Shape();
        if (cbore.IsNull()) return TopoDS_Shape();
        tool = fuse(tool, cbore);
    } else if (style == HoleStyle::Csink) {
        // Cone at the mouth: base radius csink_d/2 (at origin), narrowing to 0 over a
        // height that gives the requested included angle: cone_h = (csink_d/2)/tan(a/2).
        const double cs_r = dims.csink_d / 2.0;
        const double half = radians(dims.csink_angle_deg / 2.0);
        const double t = std::tan(half);
        const double cone_h = cs_r / (t > 1e-9 ? t : 1e-9) + dims.csink_lift;
        TopoDS_Shape cone = BRepPrimAPI_MakeCone(ax, cs_r, 0.0, cone_h).Shape();
        if (cone.IsNull()) return TopoDS_Shape();
        tool = fuse(tool, cone);
    }

    return tool;
}

std::vector<TopoDS_Shape> make_hole_tools(const std::vector<Eigen::Vector3d>& origins,
                                          const Eigen::Vector3d& drill_dir,
                                          HoleStyle style, const HoleDims& dims) {
    const bool fused = style != HoleStyle::Simple || dims.tip_angle_deg > 0.0;
    TopoDS_Shape first;
    if (fused && origins.size() > 1) {
        first = make_hole_tool(Eigen::Vector3d::Zero(), drill_dir, style, dims);
        if (first.IsNull()) return {};
    }
    std::vector<TopoDS_Shape> tools;
    tools.reserve(origins.size());
    for (const Eigen::Vector3d& origin : origins) {
        tools.push_back(first.IsNull() ? make_hole_tool(origin, drill_dir, style, dims)
                                       : translate_copy(first, origin));
        if (tools.back().IsNull()) return {};
    }
    return tools;
}

}  // namespace geom

// A mesh for a part that is one sheet of even thickness, such as a tube with holes, a cone or a dome. Filling such a wall with elements as small as it
// is thin takes minutes or fails. Here one side of the sheet gets even triangles that follow its surface, each node has a partner straight through the
// wall, and the elements between them go through the wall in one row. Quadratic elements bend well even when they are much wider than the wall.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

#include <Eigen/Core>
#include <TopoDS_Shape.hxx>

namespace chudware::sim {

struct SheetMesh {
    double thickness_mm = 0.0;
    double side_mm = 0.0;  // of the triangles on its flattest curved face
    std::vector<Eigen::Vector3d> nodes;
    std::vector<std::array<std::uint32_t, 4>> tets;  // right-handed
};

struct SheetSize {
    double side_mm = 0.0;    // side of a triangle; 0 to take only what follows from the bend
    double of_bend = 0.35;   // and at most this share of the root of radius times thickness
    double of_bend_most = 0.35;  // as far as `of_bend` may grow to stay below `tets`
    double tets = 120000.0;
    double tets_most = 2e6;  // no mesh at all above this many
};

// False, with `out` unspecified, where `solid` is no such sheet: two sides of planes, cylinders, cones, spheres and tori that run smoothly into each other,
// one even distance apart, joined by the narrow faces of the rim and of holes. `fits(radius, thickness)` is asked before the work starts.
bool mesh_sheet(const TopoDS_Shape& solid, const std::function<bool(double, double)>& fits, const std::function<SheetSize(double, double)>& sizes,
                const std::function<void()>& stop_if_cancelled, SheetMesh& out);

}  // namespace chudware::sim

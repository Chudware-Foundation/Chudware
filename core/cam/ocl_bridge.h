// core/cam/ocl_bridge.h — the seam to OpenCAMLib (LGPL-2.1-or-later, linked as the
// shared library ocl.dll / libocl.so). Exact 3-axis cutter-location math on the part's
// triangle mesh: drop-cutter (the tool lowered onto the surface along +Z until it
// touches) and waterline (the closed loops a tool's tip follows at one Z while touching
// the part). ocl_bridge.cpp is the only file that includes OpenCAMLib headers; without
// CHUDWARE_WITH_OCL (the WASM build) make() returns null and the ops use the sampled
// HeightField instead.
#pragma once

#include <memory>
#include <vector>

#include "cam/model.h"

namespace chudware {
namespace cam {

class OclSurface {
public:
    // The part mesh and the tool shape, ready for repeated queries. Null when OpenCAMLib
    // is not built in, the mesh is empty, or the tool has no 3-axis cutter shape (lathe
    // inserts, cutting heads, a cone without an angle). `stock_to_leave` grows the cutter
    // uniformly, so every result keeps that allowance off the surface.
    static std::unique_ptr<OclSurface> make(const TriMesh& mesh, const Tool& tool,
                                            double stock_to_leave = 0.0);
    ~OclSurface();
    OclSurface(const OclSurface&) = delete;
    OclSurface& operator=(const OclSurface&) = delete;

    // Tip Z of the tool dropped at each XY (never below floor_z). Runs in parallel.
    std::vector<double> drop(const std::vector<Vec2>& xy, double floor_z) const;
    // Drop along a polyline: sampled at least every `sampling` mm, then each step is
    // halved until the straight move between its points stays within `tolerance` of
    // the cutter-location surface at its midpoint. Returns the tip points in order,
    // starting with path[0] (and back to it if closed).
    std::vector<Vec3> drop_path(const Path2& path, double floor_z, double sampling,
                                double tolerance, bool closed = false) const;
    // Closed tool-tip loops at tip height z (the tool touches the part all along each
    // loop). `sampling` is the fibre spacing; corners are refined adaptively.
    std::vector<Path2> waterline(double z, double sampling) const;

    // True when this build links OpenCAMLib.
    static bool available();

private:
    struct Impl;
    explicit OclSurface(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
};

}  // namespace cam
}  // namespace chudware

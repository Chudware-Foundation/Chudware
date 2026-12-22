#include "geom/optimal_box.h"

#include <BRepBndLib.hxx>
#include <Precision.hxx>
#include <TopExp_Explorer.hxx>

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
    TopoDS_Shape shape;
    Extent reach;  // never less than the shape's optimal box
    bool added = false;
};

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
        Bnd_Box quick;
        BRepBndLib::Add(it.Current(), quick, Standard_False);
        if (quick.IsVoid() || quick.IsOpen()) {
            add(it.Current());
            continue;
        }
        // The optimal box is widened by at least a confusion, the quick one by its tolerance.
        quick.Enlarge(2.0 * Precision::Confusion());
        faces.push_back({it.Current(), extent_of(quick)});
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
            add(face.shape);
            face.added = true;
        }
    }
    return result;
}

}  // namespace geom

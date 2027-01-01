#include "geom/mirror_lines.h"
#include "geom/tessellate.h"

#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <IMeshTools_Parameters.hxx>
#include <Poly_Triangulation.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Face.hxx>
#include <gp_Ax3.hxx>
#include <gp_Trsf.hxx>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <utility>
#include <vector>

namespace chudware::geom {
namespace {
struct Crossing {
    double height;
    int turn;  // +1 enters the body, -1 leaves it
};
struct Turn {
    double height;
    int body, image;
};
}  // namespace

MirrorLines mirror_lines(const TopoDS_Shape& body, const gp_Ax2& plane, int count, double deflection,
                         bool parallel) {
    const TopoDS_Shape shape =
        BRepBuilderAPI_Copy(body, /*copyGeom=*/Standard_False, /*copyMesh=*/Standard_False).Shape();
    Bnd_Box bounds;
    BRepBndLib::Add(shape, bounds, Standard_False);
    if (bounds.IsVoid() || bounds.IsOpen()) throw std::runtime_error("body_unbounded");
    const double diagonal = std::sqrt(bounds.SquareExtent());
    IMeshTools_Parameters params;
    params.Deflection = diagonal * deflection;
    params.Angle = 0.2;
    params.InParallel = parallel;
    ::geom::mesh_with_flat_faces_apart(
        shape, params, [](const TopoDS_Shape& part, const IMeshTools_Parameters& asked) {
            BRepMesh_IncrementalMesh mesher;
            mesher.SetShape(part);
            mesher.ChangeParameters() = asked;
            mesher.Perform();
        });

    gp_Trsf to_plane;  // the plane becomes z = 0
    to_plane.SetTransformation(gp_Ax3(plane));
    MirrorLines result;
    std::vector<gp_Pnt> corners;  // three for each triangle, in the order that faces outward
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        const TopoDS_Face& face = TopoDS::Face(it.Current());
        TopLoc_Location place;
        const Handle(Poly_Triangulation) mesh = BRep_Tool::Triangulation(face, place);
        if (mesh.IsNull()) throw std::runtime_error("face_not_meshed");
        const gp_Trsf move = to_plane * place.Transformation();
        const bool flip = (face.Orientation() == TopAbs_REVERSED) != (move.VectorialPart().Determinant() < 0);
        double area = 0;
        for (int i = 1; i <= mesh->NbTriangles(); ++i) {
            int a, b, c;
            mesh->Triangle(i).Get(a, b, c);
            if (flip) std::swap(b, c);
            const gp_Pnt p = mesh->Node(a).Transformed(move), q = mesh->Node(b).Transformed(move),
                         r = mesh->Node(c).Transformed(move);
            area += gp_Vec(p, q).Crossed(gp_Vec(p, r)).Magnitude() / 2;
            corners.insert(corners.end(), {p, q, r});
        }
        // Body and image are both off by this much. A flat face is exact inside its edges, and
        // the curved face beside an edge already counts for that edge.
        if (BRepAdaptor_Surface(face, Standard_False).GetType() != GeomAbs_Plane) {
            result.error += 2 * area * mesh->Deflection();
            result.deflection = std::max(result.deflection, mesh->Deflection() / diagonal);
        }
    }
    if (corners.empty()) throw std::runtime_error("face_not_meshed");

    double low[2] = {corners[0].X(), corners[0].Y()}, high[2] = {low[0], low[1]};
    for (const gp_Pnt& p : corners)
        for (int k = 0; k < 2; ++k) {
            low[k] = std::min(low[k], p.Coord(k + 1));
            high[k] = std::max(high[k], p.Coord(k + 1));
        }
    const double step[2] = {(high[0] - low[0]) / count, (high[1] - low[1]) / count};
    if (!(step[0] > 0) || !(step[1] > 0)) throw std::runtime_error("body_flat");
    // Uneven offsets keep the lines off edges that lie on round numbers.
    const double start[2] = {low[0] + 0.3819660113 * step[0], low[1] + 0.7236067977 * step[1]};

    const auto each_crossing = [&](const auto& visit) {
        for (std::size_t t = 0; t < corners.size(); t += 3) {
            const gp_Pnt* p = &corners[t];
            const double area = (p[1].X() - p[0].X()) * (p[2].Y() - p[0].Y()) -
                                (p[2].X() - p[0].X()) * (p[1].Y() - p[0].Y());
            if (area == 0) continue;
            int first[2], last[2];
            for (int k = 0; k < 2; ++k) {
                const auto ends = std::minmax({p[0].Coord(k + 1), p[1].Coord(k + 1), p[2].Coord(k + 1)});
                first[k] = std::max(0, static_cast<int>(std::ceil((ends.first - start[k]) / step[k])));
                last[k] = std::min(count - 1, static_cast<int>(std::floor((ends.second - start[k]) / step[k])));
            }
            for (int i = first[0]; i <= last[0]; ++i) for (int j = first[1]; j <= last[1]; ++j) {
                const double x = start[0] + i * step[0], y = start[1] + j * step[1];
                const double u = ((p[1].X() - x) * (p[2].Y() - y) - (p[2].X() - x) * (p[1].Y() - y)) / area;
                const double v = ((p[2].X() - x) * (p[0].Y() - y) - (p[0].X() - x) * (p[2].Y() - y)) / area;
                const double w = 1 - u - v;
                if (u < 0 || v < 0 || w < 0) continue;
                visit(static_cast<std::size_t>(i) * count + j,
                      Crossing{u * p[0].Z() + v * p[1].Z() + w * p[2].Z(), area > 0 ? -1 : 1});
            }
        }
    };
    // Count the crossings of each line, then store them line by line.
    std::vector<std::size_t> next(static_cast<std::size_t>(count) * count, 0);
    each_crossing([&](std::size_t line, const Crossing&) { ++next[line]; });
    std::size_t total = 0;
    for (std::size_t& n : next) total += std::exchange(n, total);
    std::vector<Crossing> crossings(total);
    each_crossing([&](std::size_t line, const Crossing& crossing) { crossings[next[line]++] = crossing; });

    const double cell = step[0] * step[1];
    double part[2] = {0, 0};  // the lines in two interleaved grids
    std::size_t lines = 0, bad = 0;
    std::vector<Turn> turns;
    std::size_t i = 0;
    for (int line = 0; line < count * count; ++line) {  // next[line] is now its end
        const std::size_t begin = i, end = next[line];
        if (begin == end) continue;
        int depth = 0;
        double length = 0;
        for (; i < end; ++i) {
            depth += crossings[i].turn;
            length -= crossings[i].turn * crossings[i].height;
        }
        ++lines;
        if (depth != 0) { ++bad; continue; }
        turns.clear();
        for (std::size_t k = begin; k < i; ++k) {
            turns.push_back({crossings[k].height, crossings[k].turn, 0});
            turns.push_back({-crossings[k].height, 0, -crossings[k].turn});
        }
        std::sort(turns.begin(), turns.end(), [](const Turn& a, const Turn& b) { return a.height < b.height; });
        int inside = 0, image = 0;
        double differ = 0;
        for (std::size_t k = 0; k < turns.size(); ++k) {
            if ((inside != 0) != (image != 0)) differ += turns[k].height - turns[k - 1].height;
            inside += turns[k].body;
            image += turns[k].image;
        }
        part[(line / count + line % count) % 2] += differ * cell;
        result.volume += length * cell;
    }
    result.volume = std::abs(result.volume);
    result.deviation = part[0] + part[1];
    result.error += std::abs(part[0] - part[1]);
    result.bad = lines ? static_cast<double>(bad) / lines : 1;
    return result;
}

}  // namespace chudware::geom

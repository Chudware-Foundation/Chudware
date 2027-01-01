#include "geom/line_volumes.h"

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <GCPnts_TangentialDeflection.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <Poly_PolygonOnTriangulation.hxx>
#include <Poly_Triangulation.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <gp_Ax3.hxx>
#include <gp_Pln.hxx>
#include <gp_Trsf.hxx>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <utility>
#include <vector>

namespace chudware::geom {
namespace {
struct FlatFace {
    std::vector<gp_Pnt> sides;  // two for each straight piece of the outline and the holes
    gp_Pnt at;
    gp_Dir normal;              // outward
};
struct Mesh {
    std::vector<gp_Pnt> corners;  // of the curved faces: three for each triangle, in the order that faces outward
    std::vector<FlatFace> flat;   // triangles through a flat face with hundreds of holes take many seconds
    double error = 0;             // mm^3: the most that it can be off the body
    double deflection = 0;        // mm, the largest on a curved face
    double usual = 0;             // mm, the average over the curved faces
    double diagonal = 0;
};
// The mesh of a copy of the body, in the frame where the lines run along z.
Mesh mesh_of(const TopoDS_Shape& body, const gp_Ax2& frame, double deflection, bool parallel) {
    const TopoDS_Shape shape =
        BRepBuilderAPI_Copy(body, /*copyGeom=*/Standard_False, /*copyMesh=*/Standard_False).Shape();
    Bnd_Box bounds;
    BRepBndLib::Add(shape, bounds, Standard_False);
    if (bounds.IsVoid() || bounds.IsOpen()) throw std::runtime_error("body_unbounded");
    Mesh result;
    result.diagonal = std::sqrt(bounds.SquareExtent());
    BRep_Builder builder;
    TopoDS_Compound curved_faces;
    builder.MakeCompound(curved_faces);
    std::vector<std::pair<TopoDS_Face, gp_Pln>> flat_faces;
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        const TopoDS_Face& face = TopoDS::Face(it.Current());
        const BRepAdaptor_Surface surface(face, Standard_False);
        if (surface.GetType() == GeomAbs_Plane) flat_faces.emplace_back(face, surface.Plane());
        else builder.Add(curved_faces, face);
    }
    BRepMesh_IncrementalMesh(curved_faces, result.diagonal * deflection, Standard_False, 0.2, parallel);
    gp_Trsf to_frame;
    to_frame.SetTransformation(gp_Ax3(frame));
    double curved = 0;
    for (TopExp_Explorer it(curved_faces, TopAbs_FACE); it.More(); it.Next()) {
        const TopoDS_Face& face = TopoDS::Face(it.Current());
        TopLoc_Location place;
        const Handle(Poly_Triangulation) mesh = BRep_Tool::Triangulation(face, place);
        if (mesh.IsNull()) throw std::runtime_error("face_not_meshed");
        const gp_Trsf move = to_frame * place.Transformation();
        const bool flip = (face.Orientation() == TopAbs_REVERSED) != (move.VectorialPart().Determinant() < 0);
        double area = 0;
        for (int i = 1; i <= mesh->NbTriangles(); ++i) {
            int a, b, c;
            mesh->Triangle(i).Get(a, b, c);
            if (flip) std::swap(b, c);
            const gp_Pnt p = mesh->Node(a).Transformed(move), q = mesh->Node(b).Transformed(move),
                         r = mesh->Node(c).Transformed(move);
            area += gp_Vec(p, q).Crossed(gp_Vec(p, r)).Magnitude() / 2;
            result.corners.insert(result.corners.end(), {p, q, r});
        }
        // A flat face is exact inside its edges, and the curved face beside an edge already
        // counts for that edge.
        curved += area;
        result.error += area * mesh->Deflection();
        result.deflection = std::max(result.deflection, mesh->Deflection());
    }
    for (const auto& [face, plane] : flat_faces) {
        FlatFace flat;
        flat.at = plane.Location().Transformed(to_frame);
        flat.normal = plane.Axis().Direction().Transformed(to_frame);
        if ((face.Orientation() == TopAbs_REVERSED) == plane.Direct()) flat.normal.Reverse();
        for (TopExp_Explorer it(face, TopAbs_EDGE); it.More(); it.Next()) {
            const TopoDS_Edge& edge = TopoDS::Edge(it.Current());
            if (BRep_Tool::Degenerated(edge) || edge.Orientation() == TopAbs_INTERNAL || edge.Orientation() == TopAbs_EXTERNAL)
                continue;
            // The same points as the curved face on the other side, so that no gap opens.
            std::vector<gp_Pnt> points;
            Handle(Poly_PolygonOnTriangulation) along;
            Handle(Poly_Triangulation) mesh;
            TopLoc_Location place;
            BRep_Tool::PolygonOnTriangulation(edge, along, mesh, place);
            if (!along.IsNull() && !mesh.IsNull()) {
                const gp_Trsf move = to_frame * place.Transformation();
                for (int i = 1; i <= along->NbNodes(); ++i) points.push_back(mesh->Node(along->Node(i)).Transformed(move));
            } else {
                const BRepAdaptor_Curve curve(edge);
                const GCPnts_TangentialDeflection steps(curve, 0.2, result.diagonal * deflection);
                for (int i = 1; i <= steps.NbPoints(); ++i) points.push_back(steps.Value(i).Transformed(to_frame));
            }
            for (std::size_t i = 1; i < points.size(); ++i)
                flat.sides.insert(flat.sides.end(), {points[i - 1], points[i]});
        }
        if (flat.sides.empty()) throw std::runtime_error("face_not_meshed");
        result.flat.push_back(std::move(flat));
    }
    if (result.corners.empty() && result.flat.empty()) throw std::runtime_error("face_not_meshed");
    if (curved > 0) result.usual = result.error / curved;
    return result;
}

struct Grid {
    int count;
    double start[2], step[2];
    double cell() const { return step[0] * step[1]; }
};
Grid grid_over(int count, std::initializer_list<const Mesh*> meshes) {
    double low[2], high[2];
    for (int k = 0; k < 2; ++k) {
        low[k] = std::numeric_limits<double>::infinity();
        high[k] = -low[k];
        const auto reach = [&](const std::vector<gp_Pnt>& points) {
            for (const gp_Pnt& p : points) {
                low[k] = std::min(low[k], p.Coord(k + 1));
                high[k] = std::max(high[k], p.Coord(k + 1));
            }
        };
        for (const Mesh* mesh : meshes) {
            reach(mesh->corners);
            for (const FlatFace& face : mesh->flat) reach(face.sides);
        }
    }
    Grid grid{count, {}, {(high[0] - low[0]) / count, (high[1] - low[1]) / count}};
    if (!(grid.step[0] > 0) || !(grid.step[1] > 0)) throw std::runtime_error("body_flat");
    // Uneven offsets keep the lines off edges that lie on round numbers.
    grid.start[0] = low[0] + 0.3819660113 * grid.step[0];
    grid.start[1] = low[1] + 0.7236067977 * grid.step[1];
    return grid;
}

struct Crossing {
    double height;
    int turn;  // +1 enters the body, -1 leaves it
};
struct Crossings {
    std::vector<std::size_t> end;  // of each line; a line starts where the one before it ends
    std::vector<Crossing> all;
};
Crossings cross(const Mesh& mesh, const Grid& grid) {
    const auto line_from = [&](int k, double at) {
        return std::min(grid.count, std::max(0, static_cast<int>(std::ceil((at - grid.start[k]) / grid.step[k]))));
    };
    // Where a row meets a side. Both faces at an edge get the same number, so no line slips
    // between them or counts twice.
    const auto meets = [](const gp_Pnt& p, const gp_Pnt& q, double x, double& y) {
        const gp_Pnt &from = p.X() > q.X() ? q : p, &to = p.X() > q.X() ? p : q;
        if (x < from.X() || x >= to.X()) return false;
        y = from.Y() + (x - from.X()) / (to.X() - from.X()) * (to.Y() - from.Y());
        return true;
    };
    struct Span { const FlatFace* face; int row, first, last; };
    std::vector<Span> spans;
    std::vector<std::pair<int, double>> hits;
    for (const FlatFace& face : mesh.flat) {
        if (std::abs(face.normal.Z()) < 1e-9) continue;  // along the lines
        hits.clear();
        for (std::size_t k = 0; k < face.sides.size(); k += 2) {
            const gp_Pnt &p = face.sides[k], &q = face.sides[k + 1];
            const auto ends = std::minmax({p.X(), q.X()});
            double y;
            for (int i = line_from(0, ends.first), last = line_from(0, ends.second); i < last; ++i)
                if (meets(p, q, grid.start[0] + i * grid.step[0], y)) hits.emplace_back(i, y);
        }
        std::sort(hits.begin(), hits.end());
        // The row is inside the face from every odd side to the next.
        for (std::size_t k = 0; k + 1 < hits.size();) {
            if (hits[k].first != hits[k + 1].first) { ++k; continue; }  // an outline with a gap
            const int first = line_from(1, hits[k].second), last = line_from(1, hits[k + 1].second);
            if (first < last) spans.push_back({&face, hits[k].first, first, last});
            k += 2;
        }
    }
    const auto each = [&](const auto& visit) {
        for (const Span& span : spans) {
            const gp_Pnt& at = span.face->at;
            const gp_Dir& n = span.face->normal;
            const double x = grid.start[0] + span.row * grid.step[0];
            for (int j = span.first; j < span.last; ++j) {
                const double y = grid.start[1] + j * grid.step[1];
                visit(static_cast<std::size_t>(span.row) * grid.count + j,
                      Crossing{at.Z() - (n.X() * (x - at.X()) + n.Y() * (y - at.Y())) / n.Z(), n.Z() > 0 ? -1 : 1});
            }
        }
        for (std::size_t t = 0; t < mesh.corners.size(); t += 3) {
            const gp_Pnt* p = &mesh.corners[t];
            const double area = (p[1].X() - p[0].X()) * (p[2].Y() - p[0].Y()) -
                                (p[2].X() - p[0].X()) * (p[1].Y() - p[0].Y());
            if (area == 0) continue;
            const auto ends = std::minmax({p[0].X(), p[1].X(), p[2].X()});
            for (int i = line_from(0, ends.first), last = line_from(0, ends.second); i < last; ++i) {
                const double x = grid.start[0] + i * grid.step[0];
                double low = std::numeric_limits<double>::infinity(), high = -low, y;
                for (int k = 0; k < 3; ++k)
                    if (meets(p[k], p[(k + 1) % 3], x, y)) {
                        low = std::min(low, y);
                        high = std::max(high, y);
                    }
                for (int j = line_from(1, low), stop = line_from(1, high); j < stop; ++j) {
                    y = grid.start[1] + j * grid.step[1];
                    const double u = ((p[1].X() - x) * (p[2].Y() - y) - (p[2].X() - x) * (p[1].Y() - y)) / area;
                    const double v = ((p[2].X() - x) * (p[0].Y() - y) - (p[0].X() - x) * (p[2].Y() - y)) / area;
                    visit(static_cast<std::size_t>(i) * grid.count + j,
                          Crossing{u * p[0].Z() + v * p[1].Z() + (1 - u - v) * p[2].Z(), area > 0 ? -1 : 1});
                }
            }
        }
    };
    // Count the crossings of each line, then store them line by line.
    Crossings result;
    result.end.assign(static_cast<std::size_t>(grid.count) * grid.count, 0);
    each([&](std::size_t line, const Crossing&) { ++result.end[line]; });
    std::size_t total = 0;
    for (std::size_t& n : result.end) total += std::exchange(n, total);
    result.all.resize(total);
    each([&](std::size_t line, const Crossing& crossing) { result.all[result.end[line]++] = crossing; });
    return result;
}

struct Lengths {
    double common = 0, only_a = 0, only_b = 0, a = 0, b = 0;
};
// Walks every line through both bodies. `visit(line, low, high, in_a)` gets the stretches that
// only one of them has. Returns the two interleaved halves of the grid, to show its spread.
template <class Visit>
std::array<Lengths, 2> walk(const Crossings& a, const Crossings& b, int count, double& bad_share, const Visit& visit) {
    struct Turn { double height; int a, b; };
    std::array<Lengths, 2> halves;
    std::vector<Turn> turns;
    std::size_t at_a = 0, at_b = 0, lines = 0, bad = 0;
    for (std::size_t line = 0; line < a.end.size(); ++line) {
        turns.clear();
        int depth_a = 0, depth_b = 0;
        double length_a = 0, length_b = 0;
        for (; at_a < a.end[line]; ++at_a) {
            const Crossing& c = a.all[at_a];
            turns.push_back({c.height, c.turn, 0});
            depth_a += c.turn;
            length_a -= c.turn * c.height;
        }
        for (; at_b < b.end[line]; ++at_b) {
            const Crossing& c = b.all[at_b];
            turns.push_back({c.height, 0, c.turn});
            depth_b += c.turn;
            length_b -= c.turn * c.height;
        }
        if (turns.empty()) continue;
        ++lines;
        if (depth_a != 0 || depth_b != 0) { ++bad; continue; }
        std::sort(turns.begin(), turns.end(), [](const Turn& x, const Turn& y) { return x.height < y.height; });
        Lengths& half = halves[(line / count + line % count) % 2];
        half.a += length_a;
        half.b += length_b;
        int in_a = 0, in_b = 0;
        for (std::size_t k = 0; k < turns.size(); ++k) {
            if (k > 0 && (in_a != 0 || in_b != 0)) {
                const double low = turns[k - 1].height, high = turns[k].height;
                if (in_a != 0 && in_b != 0) half.common += high - low;
                else {
                    (in_a != 0 ? half.only_a : half.only_b) += high - low;
                    visit(line, low, high, in_a != 0);
                }
            }
            in_a += turns[k].a;
            in_b += turns[k].b;
        }
    }
    bad_share = lines ? static_cast<double>(bad) / lines : 1;
    return halves;
}
}  // namespace

MirrorLines mirror_lines(const TopoDS_Shape& body, const gp_Ax2& plane, int count,
                         double deflection, bool parallel) {
    const Mesh mesh = mesh_of(body, plane, deflection, parallel);
    const Grid grid = grid_over(count, {&mesh});
    const Crossings crossings = cross(mesh, grid);
    Crossings image = crossings;
    for (Crossing& c : image.all) c = {-c.height, -c.turn};
    MirrorLines result;
    const auto halves = walk(crossings, image, count, result.bad, [](auto&&...) {});
    const double cell = grid.cell();
    const double first = (halves[0].only_a + halves[0].only_b) * cell,
                 second = (halves[1].only_a + halves[1].only_b) * cell;
    result.deviation = first + second;
    result.volume = std::abs(halves[0].a + halves[1].a) * cell;
    result.error = 2 * mesh.error + std::abs(first - second);
    result.deflection = mesh.deflection / mesh.diagonal;
    return result;
}

PairLines pair_lines(const TopoDS_Shape& a, const TopoDS_Shape& b, int count, double deflection,
                     bool parallel) {
    // Parts are mostly square to the axes. Tilted lines cross their faces and edges evenly.
    const gp_Ax2 frame(gp_Pnt(0, 0, 0), gp_Dir(0.2718, 0.1414, 1), gp_Dir(1, 0.3141, 0));
    const Mesh mesh_a = mesh_of(a, frame, deflection, parallel), mesh_b = mesh_of(b, frame, deflection, parallel);
    const Grid grid = grid_over(count, {&mesh_a, &mesh_b});
    struct Stretch { std::size_t line; double low, high; bool only_a; };
    std::vector<Stretch> stretches;
    // Faces that coincide still differ by rounding and by their meshes. Those stretches count in
    // the volumes, but would join separate regions and widen them.
    const double sliver = mesh_a.usual + mesh_b.usual + 1e-6 * std::max(mesh_a.diagonal, mesh_b.diagonal);
    PairLines result;
    const auto halves = walk(cross(mesh_a, grid), cross(mesh_b, grid), count, result.bad,
        [&](std::size_t line, double low, double high, bool only_a) {
            if (high - low > 4 * sliver) stretches.push_back({line, low, high, only_a});
        });
    const double cell = grid.cell();
    const auto sum = [&](double Lengths::*part) { return (halves[0].*part + halves[1].*part) * cell; };
    result.common = sum(&Lengths::common);
    result.only_a = sum(&Lengths::only_a);
    result.only_b = sum(&Lengths::only_b);
    result.volume_a = std::abs(sum(&Lengths::a));
    result.volume_b = std::abs(sum(&Lengths::b));
    result.error = mesh_a.error + mesh_b.error + std::abs(halves[0].common - halves[1].common) * cell;

    // Stretches of neighbouring lines that meet belong to one region. Along a thin layer on a
    // sloping face they lie a little apart.
    const double apart = grid.step[0] + grid.step[1];
    std::vector<std::size_t> parent(stretches.size());
    std::iota(parent.begin(), parent.end(), std::size_t{0});
    const auto root = [&](std::size_t i) {
        while (parent[i] != i) i = parent[i] = parent[parent[i]];
        return i;
    };
    std::vector<std::size_t> first(static_cast<std::size_t>(count) * count + 1, 0);
    for (const Stretch& s : stretches) ++first[s.line + 1];
    std::partial_sum(first.begin(), first.end(), first.begin());
    for (std::size_t i = 0; i < stretches.size(); ++i) {
        const Stretch& s = stretches[i];
        for (const std::size_t beside : {s.line % count ? s.line - 1 : s.line, s.line - count}) {
            if (beside >= s.line) continue;  // no line there
            for (std::size_t k = first[beside]; k < first[beside + 1]; ++k)
                if (stretches[k].only_a == s.only_a && stretches[k].low < s.high + apart &&
                    s.low < stretches[k].high + apart)
                    parent[root(i)] = root(k);
        }
    }
    gp_Trsf to_world;
    to_world.SetTransformation(gp_Ax3(frame), gp_Ax3());
    std::vector<LineRegion> regions(stretches.size());
    std::vector<std::size_t> lines(stretches.size(), 0);
    for (std::size_t i = 0; i < stretches.size(); ++i) {
        const Stretch& s = stretches[i];
        const std::size_t r = root(i);
        LineRegion& region = regions[r];
        for (const double height : {s.low, s.high}) {
            const gp_Pnt p = gp_Pnt(grid.start[0] + (s.line / count) * grid.step[0],
                                    grid.start[1] + (s.line % count) * grid.step[1], height).Transformed(to_world);
            for (int k = 0; k < 3; ++k) {
                const bool fresh = lines[r] == 0 && height == s.low;
                region.min[k] = fresh ? p.Coord(k + 1) : std::min(region.min[k], p.Coord(k + 1));
                region.max[k] = fresh ? p.Coord(k + 1) : std::max(region.max[k], p.Coord(k + 1));
            }
        }
        region.only_a = s.only_a;
        region.volume += (s.high - s.low) * cell;
        ++lines[r];
    }
    for (std::size_t i = 0; i < regions.size(); ++i)
        if (lines[i] > 2 && regions[i].volume > sliver * lines[i] * cell) result.regions.push_back(regions[i]);
    std::sort(result.regions.begin(), result.regions.end(),
              [](const LineRegion& x, const LineRegion& y) { return x.volume > y.volume; });
    return result;
}

}  // namespace chudware::geom

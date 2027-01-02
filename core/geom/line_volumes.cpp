#include "geom/line_volumes.h"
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
#include <cstdint>
#include <limits>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace chudware::geom {
struct LineMeshes::Mesh {
    std::vector<gp_Pnt> nodes;
    std::vector<std::array<std::uint32_t, 3>> triangles;  // in the order that faces outward
    double error = 0;             // mm^3: the most that it can be off the body
    double deflection = 0;        // mm, the largest on a curved face
    double usual = 0;             // mm, the average over the curved faces
    double diagonal = 0;
};
namespace {
using Mesh = LineMeshes::Mesh;
// The mesh of a copy of the body, in the frame where the lines run along z.
Mesh mesh_of(const TopoDS_Shape& body, const gp_Ax2& frame, double deflection, bool parallel) {
    const TopoDS_Shape shape =
        BRepBuilderAPI_Copy(body, /*copyGeom=*/Standard_False, /*copyMesh=*/Standard_False).Shape();
    Bnd_Box bounds;
    BRepBndLib::Add(shape, bounds, Standard_False);
    if (bounds.IsVoid() || bounds.IsOpen()) throw std::runtime_error("body_unbounded");
    Mesh result;
    result.diagonal = std::sqrt(bounds.SquareExtent());
    IMeshTools_Parameters params;
    params.Deflection = result.diagonal * deflection;
    params.Angle = 0.2;
    params.InParallel = parallel;
    ::geom::mesh_with_flat_faces_apart(
        shape, params, [](const TopoDS_Shape& part, const IMeshTools_Parameters& asked) {
            BRepMesh_IncrementalMesh mesher;
            mesher.SetShape(part);
            mesher.ChangeParameters() = asked;
            mesher.Perform();
        });
    gp_Trsf to_frame;
    to_frame.SetTransformation(gp_Ax3(frame));
    std::size_t nodes = 0, triangles = 0;
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        TopLoc_Location place;
        const Handle(Poly_Triangulation) mesh = BRep_Tool::Triangulation(TopoDS::Face(it.Current()), place);
        if (mesh.IsNull()) continue;
        nodes += mesh->NbNodes();
        triangles += mesh->NbTriangles();
    }
    result.nodes.reserve(nodes);
    result.triangles.reserve(triangles);
    double curved = 0;
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        const TopoDS_Face& face = TopoDS::Face(it.Current());
        TopLoc_Location place;
        const Handle(Poly_Triangulation) mesh = BRep_Tool::Triangulation(face, place);
        if (mesh.IsNull()) throw std::runtime_error("face_not_meshed");
        const gp_Trsf move = to_frame * place.Transformation();
        const bool flip = (face.Orientation() == TopAbs_REVERSED) != (move.VectorialPart().Determinant() < 0);
        double area = 0;
        const std::size_t before = result.nodes.size();
        for (int i = 1; i <= mesh->NbNodes(); ++i) result.nodes.push_back(mesh->Node(i).Transformed(move));
        for (int i = 1; i <= mesh->NbTriangles(); ++i) {
            int a, b, c;
            mesh->Triangle(i).Get(a, b, c);
            if (flip) std::swap(b, c);
            const auto at = [&](int node) { return static_cast<std::uint32_t>(before + node - 1); };
            const std::array<std::uint32_t, 3> ids{at(a), at(b), at(c)};
            const gp_Pnt &p = result.nodes[ids[0]], &q = result.nodes[ids[1]], &r = result.nodes[ids[2]];
            area += gp_Vec(p, q).Crossed(gp_Vec(p, r)).Magnitude() / 2;
            result.triangles.push_back(ids);
        }
        // A flat face is exact inside its edges, and the curved face beside an edge already
        // counts for that edge.
        if (BRepAdaptor_Surface(face, Standard_False).GetType() != GeomAbs_Plane) {
            curved += area;
            result.error += area * mesh->Deflection();
            result.deflection = std::max(result.deflection, mesh->Deflection());
        }
    }
    if (result.triangles.empty()) throw std::runtime_error("face_not_meshed");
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
        for (const Mesh* mesh : meshes)
            for (const auto& triangle : mesh->triangles)
                for (const std::uint32_t node : triangle) {
                    const double at = mesh->nodes[node].Coord(k + 1);
                    low[k] = std::min(low[k], at);
                    high[k] = std::max(high[k], at);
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
// Visits where the mesh crosses the lines in rows `first` to `last` of the grid.
template <class Visit>
void each_crossing(const Mesh& mesh, const Grid& grid, int first, int last, const Visit& visit) {
    for (const auto& ids : mesh.triangles) {
        const gp_Pnt p[3] = {mesh.nodes[ids[0]], mesh.nodes[ids[1]], mesh.nodes[ids[2]]};
        const double area = (p[1].X() - p[0].X()) * (p[2].Y() - p[0].Y()) -
                            (p[2].X() - p[0].X()) * (p[1].Y() - p[0].Y());
        if (area == 0) continue;
        const auto ends = std::minmax({p[0].X(), p[1].X(), p[2].X()});
        const auto line_from = [&](int k, double at) {
            return std::min(grid.count, std::max(0, static_cast<int>(std::ceil((at - grid.start[k]) / grid.step[k]))));
        };
        for (int i = std::max(first, line_from(0, ends.first)), end = std::min(last, line_from(0, ends.second)); i < end; ++i) {
            const double x = grid.start[0] + i * grid.step[0];
            // Where the row meets the two edges. Both triangles at an edge get the same
            // number, so no line slips between them or counts twice.
            double low = std::numeric_limits<double>::infinity(), high = -low;
            for (int k = 0; k < 3; ++k) {
                const gp_Pnt *from = &p[k], *to = &p[(k + 1) % 3];
                if (from->X() > to->X()) std::swap(from, to);
                if (x < from->X() || x >= to->X()) continue;
                const double y = from->Y() + (x - from->X()) / (to->X() - from->X()) * (to->Y() - from->Y());
                low = std::min(low, y);
                high = std::max(high, y);
            }
            for (int j = line_from(1, low), stop = line_from(1, high); j < stop; ++j) {
                const double y = grid.start[1] + j * grid.step[1];
                const double u = ((p[1].X() - x) * (p[2].Y() - y) - (p[2].X() - x) * (p[1].Y() - y)) / area;
                const double v = ((p[2].X() - x) * (p[0].Y() - y) - (p[0].X() - x) * (p[2].Y() - y)) / area;
                visit(static_cast<std::size_t>(i) * grid.count + j,
                      Crossing{u * p[0].Z() + v * p[1].Z() + (1 - u - v) * p[2].Z(), area > 0 ? -1 : 1});
            }
        }
    }
}
// Where one body crosses a few rows of lines, line by line.
struct Crossings {
    const Mesh& mesh;
    std::vector<std::size_t> end;  // of each line; a line starts where the one before it ends
    std::vector<Crossing> all;

    Crossings(const Mesh& body, const Grid& grid)
        : mesh(body), end(static_cast<std::size_t>(grid.count) * grid.count, 0) {
        // For now only how many each line has.
        each_crossing(mesh, grid, 0, grid.count, [&](std::size_t line, const Crossing&) { ++end[line]; });
    }
    void fill(const Grid& grid, int first, int last) {
        std::size_t total = 0;
        for (std::size_t line = static_cast<std::size_t>(first) * grid.count;
             line < static_cast<std::size_t>(last) * grid.count; ++line)
            total += std::exchange(end[line], total);
        all.resize(total);
        each_crossing(mesh, grid, first, last,
                      [&](std::size_t line, const Crossing& crossing) { all[end[line]++] = crossing; });
    }
};

struct Lengths {
    double common = 0, only_a = 0, only_b = 0, a = 0, b = 0;
};
// Walks every line through both bodies; without `b`, through `a` and its mirror image.
// `visit(line, low, high, in_a)` gets the stretches that only one of them has. Returns the two
// interleaved halves of the grid, to show its spread.
template <class Visit>
std::array<Lengths, 2> walk(const Mesh& mesh_a, const Mesh* mesh_b, const Grid& grid, double& bad_share,
                            const Visit& visit) {
    struct Turn { double height; int a, b; };
    const std::size_t count = grid.count;
    Crossings a(mesh_a, grid);
    std::optional<Crossings> b;
    if (mesh_b) b.emplace(*mesh_b, grid);
    std::array<Lengths, 2> halves;
    std::vector<Turn> turns;
    std::size_t lines = 0, bad = 0;
    // Lines along thousands of holes cross tens of millions of times, so take a few rows at once.
    constexpr std::size_t kAtOnce = 2'000'000;
    for (int first = 0, last = 0; first < grid.count; first = last) {
        for (std::size_t held = 0; last < grid.count; ++last) {
            for (std::size_t line = last * count; line < (last + 1) * count; ++line)
                held += a.end[line] + (b ? b->end[line] : 0);
            if (held > kAtOnce && last > first) break;
        }
        a.fill(grid, first, last);
        if (b) b->fill(grid, first, last);
        std::size_t at_a = 0, at_b = 0;
        for (std::size_t line = first * count; line < last * count; ++line) {
            turns.clear();
            int depth_a = 0, depth_b = 0;
            double length_a = 0, length_b = 0;
            const auto add_b = [&](const Crossing& c) {
                turns.push_back({c.height, 0, c.turn});
                depth_b += c.turn;
                length_b -= c.turn * c.height;
            };
            const std::size_t start = at_a;
            for (; at_a < a.end[line]; ++at_a) {
                const Crossing& c = a.all[at_a];
                turns.push_back({c.height, c.turn, 0});
                depth_a += c.turn;
                length_a -= c.turn * c.height;
            }
            if (b)
                for (; at_b < b->end[line]; ++at_b) add_b(b->all[at_b]);
            else
                for (std::size_t k = start; k < at_a; ++k) add_b({-a.all[k].height, -a.all[k].turn});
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
    }
    bad_share = lines ? static_cast<double>(bad) / lines : 1;
    return halves;
}
}  // namespace

MirrorLines mirror_lines(const TopoDS_Shape& body, const gp_Ax2& plane, int count,
                         double deflection, bool parallel) {
    const Mesh mesh = mesh_of(body, plane, deflection, parallel);
    const Grid grid = grid_over(count, {&mesh});
    MirrorLines result;
    const auto halves = walk(mesh, nullptr, grid, result.bad, [](auto&&...) {});
    const double cell = grid.cell();
    const double first = (halves[0].only_a + halves[0].only_b) * cell,
                 second = (halves[1].only_a + halves[1].only_b) * cell;
    result.deviation = first + second;
    result.volume = std::abs(halves[0].a + halves[1].a) * cell;
    result.error = 2 * mesh.error + std::abs(first - second);
    result.deflection = mesh.deflection / mesh.diagonal;
    return result;
}

// Parts are mostly square to the axes. Tilted lines cross their faces and edges evenly.
static gp_Ax2 tilted_frame() {
    return gp_Ax2(gp_Pnt(0, 0, 0), gp_Dir(0.2718, 0.1414, 1), gp_Dir(1, 0.3141, 0));
}

struct LineMeshes::Entry {
    TopoDS_Shape body;
    double deflection;
    std::unique_ptr<const Mesh> mesh;
};
LineMeshes::LineMeshes() = default;
LineMeshes::~LineMeshes() = default;
int LineMeshes::made() const { return static_cast<int>(entries_.size()); }
const LineMeshes::Mesh& LineMeshes::of(const TopoDS_Shape& body, double deflection, bool parallel) {
    for (const Entry& entry : entries_)
        if (entry.deflection == deflection && entry.body.IsEqual(body)) return *entry.mesh;
    entries_.push_back({body, deflection, std::make_unique<const Mesh>(
                                              mesh_of(body, tilted_frame(), deflection, parallel))});
    return *entries_.back().mesh;
}

PairLines pair_lines(const TopoDS_Shape& a, const TopoDS_Shape& b, int count, double deflection,
                     bool parallel, LineMeshes* meshes) {
    const gp_Ax2 frame = tilted_frame();
    LineMeshes own;
    LineMeshes& made = meshes ? *meshes : own;
    const Mesh &mesh_a = made.of(a, deflection, parallel), &mesh_b = made.of(b, deflection, parallel);
    const Grid grid = grid_over(count, {&mesh_a, &mesh_b});
    struct Stretch { std::size_t line; double low, high; bool only_a; };
    std::vector<Stretch> stretches;
    // Faces that coincide still differ by rounding and by their meshes. Those stretches count in
    // the volumes, but would join separate regions and widen them.
    const double sliver = mesh_a.usual + mesh_b.usual + 1e-6 * std::max(mesh_a.diagonal, mesh_b.diagonal);
    PairLines result;
    const auto halves = walk(mesh_a, &mesh_b, grid, result.bad,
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

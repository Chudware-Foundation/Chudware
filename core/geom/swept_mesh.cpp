#include "geom/swept_mesh.h"
#include "geom/tessellate.h"

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRepTools.hxx>
#include <BRep_Tool.hxx>
#include <GeomAbs_CurveType.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <IMeshTools_Parameters.hxx>
#include <Poly_PolygonOnTriangulation.hxx>
#include <Poly_Triangulation.hxx>
#include <Precision.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <gp_Ax2.hxx>
#include <gp_Dir.hxx>
#include <gp_XY.hxx>
#include <gp_XYZ.hxx>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace chudware::geom {
namespace {
constexpr double kInfinite = std::numeric_limits<double>::infinity();
constexpr double kRounding = 1e-6;  // mm

double segment_distance(const gp_XYZ& p, const gp_XYZ& a, const gp_XYZ& b) {
    const gp_XYZ along = b - a;
    const double length = along.SquareModulus();
    const double t = length > 0 ? std::clamp((p - a).Dot(along) / length, 0.0, 1.0) : 0;
    return (p - a - along * t).Modulus();
}
double triangle_distance(const gp_XYZ& p, const std::array<gp_Pnt, 3>& corners) {
    const gp_XYZ &a = corners[0].XYZ(), &b = corners[1].XYZ(), &c = corners[2].XYZ();
    const gp_XYZ normal = (b - a).Crossed(c - a);
    if (normal.SquareModulus() > 0 && normal.Dot((b - a).Crossed(p - a)) >= 0 &&
        normal.Dot((c - b).Crossed(p - b)) >= 0 && normal.Dot((a - c).Crossed(p - c)) >= 0)
        return std::abs(normal.Dot(p - a)) / normal.Modulus();
    return std::min({segment_distance(p, a, b), segment_distance(p, b, c), segment_distance(p, c, a)});
}

// The most that some points of the surface over a triangle in its parameters are away from it.
double deviation(const BRepAdaptor_Surface& surface, const gp_XY& a, const gp_XY& b, const gp_XY& c,
                 const std::array<gp_Pnt, 3>& corners) {
    double most = 0;
    for (const gp_XY& uv : {(a + b + c) / 3, (a + b) / 2, (b + c) / 2, (c + a) / 2})
        most = std::max(most, triangle_distance(surface.Value(uv.X(), uv.Y()).XYZ(), corners));
    return most;
}

struct FaceMesh {
    std::vector<std::array<gp_Pnt, 3>> corners;
    std::vector<double> errors;
};
// The triangles of a face, each with the most that the surface is away from it: twice what the
// mesher was asked for, or twice what samples inside and along the edges show if that is more.
// The mesh must end where the face does: then it covers the whole face.
FaceMesh face_mesh(const TopoDS_Face& face, double deflection) {
    TopLoc_Location place;
    const Handle(Poly_Triangulation) mesh = BRep_Tool::Triangulation(face, place);
    const BRepAdaptor_Surface surface(face, Standard_False);
    const bool plane = surface.GetType() == GeomAbs_Plane;
    if (mesh.IsNull() || mesh->NbTriangles() == 0 || (!plane && !mesh->HasUVNodes()))
        throw std::runtime_error("face_not_meshed");
    const int count = mesh->NbTriangles();
    FaceMesh result;
    result.corners.resize(count);
    // A curved triangle can look exact by chance: it gets no less than `deflection`.
    result.errors.assign(count, plane ? 0 : deflection);
    std::map<std::pair<int, int>, std::pair<int, int>> sides;  // by nodes: a triangle, how many
    for (int t = 0; t < count; ++t) {
        int n[3];
        mesh->Triangle(t + 1).Get(n[0], n[1], n[2]);
        for (int k = 0; k < 3; ++k) {
            result.corners[t][k] = mesh->Node(n[k]).Transformed(place.Transformation());
            auto& side = sides[std::minmax({n[k], n[(k + 1) % 3]})];
            side.first = t;
            ++side.second;
        }
        if (plane) continue;
        const gp_XY a = mesh->UVNode(n[0]).XY(), b = mesh->UVNode(n[1]).XY(), c = mesh->UVNode(n[2]).XY();
        result.errors[t] = std::max(result.errors[t], deviation(surface, a, b, c, result.corners[t]));
    }
    for (TopExp_Explorer it(face, TopAbs_EDGE); it.More(); it.Next()) {
        const TopoDS_Edge& edge = TopoDS::Edge(it.Current());
        const Handle(Poly_PolygonOnTriangulation) polygon = BRep_Tool::PolygonOnTriangulation(edge, mesh, place);
        if (polygon.IsNull()) {
            if (BRep_Tool::Degenerated(edge)) continue;
            throw std::runtime_error("edge_not_meshed");
        }
        const BRepAdaptor_Curve curve(edge, face);
        for (int i = 1; i < polygon->NbNodes(); ++i) {
            if (polygon->Node(i) == polygon->Node(i + 1)) continue;
            const auto side = sides.find(std::minmax({polygon->Node(i), polygon->Node(i + 1)}));
            if (side == sides.end()) throw std::runtime_error("edge_not_in_mesh");
            side->second.second = 0;
            if (!polygon->HasParameters()) throw std::runtime_error("edge_not_meshed");
            const int t = side->second.first;
            if (curve.GetType() != GeomAbs_Line) result.errors[t] = std::max(result.errors[t], deflection);
            const double from = polygon->Parameter(i), to = polygon->Parameter(i + 1);
            for (const double part : {0.25, 0.5, 0.75})
                result.errors[t] = std::max(result.errors[t],
                    triangle_distance(curve.Value(from + (to - from) * part).XYZ(), result.corners[t]));
        }
    }
    for (const auto& [nodes, side] : sides)
        if (side.second == 1 && mesh->Node(nodes.first).Distance(mesh->Node(nodes.second)) > Precision::Confusion())
            throw std::runtime_error("mesh_not_whole");
    for (double& error : result.errors) error = 2 * error + BRep_Tool::Tolerance(face);
    return result;
}
// For a face with a broken boundary, which the mesher gets wrong: its surface over the whole range
// of the parameters that the face uses. That holds the face, and more.
FaceMesh surface_mesh(const TopoDS_Face& face, double deflection) {
    const BRepAdaptor_Surface surface(face, Standard_False);
    double low_u, high_u, low_v, high_v;
    BRepTools::UVBounds(face, low_u, high_u, low_v, high_v);
    for (int across = 4, along = 4;;) {
        const auto uv = [&](double i, double j) {
            return gp_XY(low_u + (high_u - low_u) * i / across, low_v + (high_v - low_v) * j / along);
        };
        const auto at = [&](double i, double j) { return surface.Value(uv(i, j).X(), uv(i, j).Y()); };
        FaceMesh result;
        double most = 0, bend_u = 0, bend_v = 0;
        for (int i = 0; i < across; ++i) for (int j = 0; j < along; ++j) {
            const gp_Pnt p = at(i, j), q = at(i + 1, j), r = at(i, j + 1), s = at(i + 1, j + 1);
            for (const auto& [a, b, c, corners] : {std::tuple(uv(i, j), uv(i + 1, j), uv(i, j + 1), std::array{p, q, r}),
                                                   std::tuple(uv(i + 1, j), uv(i + 1, j + 1), uv(i, j + 1), std::array{q, s, r})}) {
                const double off = std::max(deflection, deviation(surface, a, b, c, corners));
                most = std::max(most, off);
                result.corners.push_back(corners);
                result.errors.push_back(2 * off + BRep_Tool::Tolerance(face));
            }
            bend_u = std::max(bend_u, segment_distance(at(i + 0.5, j).XYZ(), p.XYZ(), q.XYZ()));
            bend_v = std::max(bend_v, segment_distance(at(i, j + 0.5).XYZ(), p.XYZ(), r.XYZ()));
        }
        if (most <= deflection || across * along >= 16384) return result;
        (bend_u > bend_v ? across : along) *= 2;
    }
}
}  // namespace

BoundedMesh::BoundedMesh(const TopoDS_Shape& body, double deflection) {
    const TopoDS_Shape shape =
        BRepBuilderAPI_Copy(body, /*copyGeom=*/Standard_False, /*copyMesh=*/Standard_False).Shape();
    IMeshTools_Parameters params;
    params.Deflection = deflection;
    params.Angle = 0.5;
    ::geom::mesh_with_flat_faces_apart(
        shape, params, [](const TopoDS_Shape& part, const IMeshTools_Parameters& asked) {
            BRepMesh_IncrementalMesh mesher;
            mesher.SetShape(part);
            mesher.ChangeParameters() = asked;
            mesher.Perform();
        });
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(shape, TopAbs_FACE, faces);
    std::vector<FaceMesh> meshes;
    for (int f = 1; f <= faces.Extent(); ++f) {
        const TopoDS_Face& face = TopoDS::Face(faces(f));
        try {
            meshes.push_back(face_mesh(face, deflection));
        } catch (const std::runtime_error&) {
            meshes.push_back(surface_mesh(face, deflection));
            closed_ = false;
        }
        face_points_.push_back(meshes.back().corners[0][0]);
    }
    std::vector<bool> used(meshes.size(), false);
    const auto take = [&](int f, int solid) {
        used[f] = true;
        for (std::size_t t = 0; t < meshes[f].corners.size(); ++t)
            triangles_.push_back({meshes[f].corners[t], meshes[f].errors[t], f, solid});
    };
    for (TopExp_Explorer solid(shape, TopAbs_SOLID); solid.More(); solid.Next()) {
        double volume = 0;
        for (TopExp_Explorer it(solid.Current(), TopAbs_FACE); it.More(); it.Next()) {
            const int f = faces.FindIndex(it.Current()) - 1;
            take(f, solids_);
            const bool flip = (it.Current().Orientation() == TopAbs_REVERSED) !=
                              (it.Current().Location().Transformation().VectorialPart().Determinant() < 0);
            for (const auto& c : meshes[f].corners)
                volume += (flip ? -1 : 1) * c[0].XYZ().Dot(c[1].XYZ().Crossed(c[2].XYZ()));
        }
        // The material of a solid that is inside out reaches to infinity.
        if (closed_ && !(volume > 0)) throw std::runtime_error("inside_out");
        ++solids_;
    }
    for (std::size_t f = 0; f < meshes.size(); ++f)
        if (!used[f]) take(static_cast<int>(f), -1);
    if (triangles_.empty() || solids_ == 0) throw std::runtime_error("missing_solid");
    build(0, static_cast<int>(triangles_.size()));
}

int BoundedMesh::build(int first, int count) {
    const int index = static_cast<int>(nodes_.size());
    Node node{gp_XYZ(kInfinite, kInfinite, kInfinite), gp_XYZ(-kInfinite, -kInfinite, -kInfinite), 0, first, count, 0};
    for (int i = first; i < first + count; ++i) {
        node.error = std::max(node.error, triangles_[i].error);
        for (const gp_Pnt& p : triangles_[i].corners)
            for (int k = 1; k <= 3; ++k) {
                node.low.SetCoord(k, std::min(node.low.Coord(k), p.Coord(k)));
                node.high.SetCoord(k, std::max(node.high.Coord(k), p.Coord(k)));
            }
    }
    nodes_.push_back(node);
    if (count <= 4) return index;
    const gp_XYZ size = node.high - node.low;
    const int axis = size.X() >= size.Y() && size.X() >= size.Z() ? 1 : size.Y() >= size.Z() ? 2 : 3;
    const auto at = [axis](const Triangle& t) {
        return t.corners[0].Coord(axis) + t.corners[1].Coord(axis) + t.corners[2].Coord(axis);
    };
    std::nth_element(triangles_.begin() + first, triangles_.begin() + first + count / 2, triangles_.begin() + first + count,
                     [&](const Triangle& a, const Triangle& b) { return at(a) < at(b); });
    build(first, count / 2);
    const int right = build(first + count / 2, count - count / 2);
    nodes_[index].count = 0;
    nodes_[index].right = right;
    return index;
}

// Every place where the line through `from` meets a triangle, as visit(distance, solid).
template <class Visit>
void BoundedMesh::crossings(const gp_Pnt& from, const gp_Vec& along, const Visit& visit) const {
    std::vector<int> open{0};
    while (!open.empty()) {
        const int index = open.back();
        const Node& node = nodes_[index];
        open.pop_back();
        double enter = -kInfinite, leave = kInfinite;
        for (int k = 1; k <= 3; ++k) {
            const double low = node.low.Coord(k) - kRounding - from.Coord(k),
                         high = node.high.Coord(k) + kRounding - from.Coord(k);
            if (along.Coord(k) == 0) {
                if (low > 0 || high < 0) leave = -kInfinite;
                continue;
            }
            const double a = low / along.Coord(k), b = high / along.Coord(k);
            enter = std::max(enter, std::min(a, b));
            leave = std::min(leave, std::max(a, b));
        }
        if (enter > leave) continue;
        if (node.count == 0) {
            open.push_back(node.right);
            open.push_back(index + 1);
            continue;
        }
        for (int i = node.first; i < node.first + node.count; ++i) {
            const auto& c = triangles_[i].corners;
            const gp_Vec ab(c[0], c[1]), ac(c[0], c[2]), to(c[0], from);
            const gp_Vec across = along.Crossed(ac), turned = to.Crossed(ab);
            const double volume = ab.Dot(across);
            if (volume == 0) continue;
            const double u = to.Dot(across) / volume, v = along.Dot(turned) / volume;
            if (u >= 0 && v >= 0 && u + v <= 1) visit(ac.Dot(turned) / volume, triangles_[i].solid);
        }
    }
}

double BoundedMesh::size() const { return (nodes_[0].high - nodes_[0].low).Modulus(); }

std::optional<bool> BoundedMesh::holds(const gp_Pnt& point) const {
    if (!closed_) return std::nullopt;
    for (int k = 1; k <= 3; ++k)
        if (point.Coord(k) < nodes_[0].low.Coord(k) || point.Coord(k) > nodes_[0].high.Coord(k)) return false;
    std::vector<int> odd(solids_, 0);
    const std::array<gp_Vec, 4> ways = {gp_Vec(0.5377, 0.2913, 0.7911), gp_Vec(-0.6131, 0.7219, 0.3209),
                                        gp_Vec(0.2111, -0.8713, 0.4431), gp_Vec(-0.3719, -0.4337, -0.8207)};
    for (const gp_Vec& way : ways) {
        std::vector<int> met(solids_, 0);
        crossings(point, way, [&](double distance, int solid) { if (distance > 0 && solid >= 0) ++met[solid]; });
        for (std::size_t s = 0; s < met.size(); ++s) odd[s] += met[s] % 2;
    }
    if (std::find(odd.begin(), odd.end(), static_cast<int>(ways.size())) != odd.end()) return true;
    if (std::all_of(odd.begin(), odd.end(), [](int n) { return n == 0; })) return false;
    return std::nullopt;
}

double BoundedMesh::clearance(const gp_Pnt& point) const {
    double best = kInfinite;
    const auto bound = [&](const Node& node) {
        gp_XYZ out;
        for (int k = 1; k <= 3; ++k)
            out.SetCoord(k, std::max({0.0, node.low.Coord(k) - point.Coord(k), point.Coord(k) - node.high.Coord(k)}));
        return out.Modulus() - node.error;
    };
    std::vector<int> open{0};
    while (!open.empty()) {
        const int index = open.back();
        const Node& node = nodes_[index];
        open.pop_back();
        if (bound(node) >= best) continue;
        if (node.count == 0) {
            int closer = index + 1, farther = node.right;
            if (bound(nodes_[farther]) < bound(nodes_[closer])) std::swap(closer, farther);
            open.push_back(farther);
            open.push_back(closer);
            continue;
        }
        for (int i = node.first; i < node.first + node.count; ++i)
            best = std::min(best, triangle_distance(point.XYZ(), triangles_[i].corners) - triangles_[i].error);
    }
    return best;
}

struct SweptMeshes {
    using Triangle = BoundedMesh::Triangle;
    using Node = BoundedMesh::Node;
    const BoundedMesh &part, &other;
    gp_XYZ move, side, up;  // side and up: square to the move

    SweptMeshes(const BoundedMesh& a, const BoundedMesh& b, const gp_Vec& way) : part(a), other(b), move(way.XYZ()) {
        const gp_Ax2 frame(gp_Pnt(0, 0, 0), gp_Dir(way));
        side = frame.XDirection().XYZ();
        up = frame.YDirection().XYZ();
    }
    // How far apart two stretches are along an axis, the first one swept by `shift`.
    static double gap(double low_a, double high_a, double shift, double low_b, double high_b) {
        return std::max(low_a + std::min(0.0, shift) - high_b, low_b - high_a - std::max(0.0, shift));
    }
    bool apart(const Node& a, const Node& b, const gp_XYZ& way) const {
        const double margin = a.error + b.error + kRounding;
        for (int k = 1; k <= 3; ++k)
            if (gap(a.low.Coord(k), a.high.Coord(k), way.Coord(k), b.low.Coord(k), b.high.Coord(k)) > margin) return true;
        for (const gp_XYZ& axis : {side, up}) {
            const auto reach = [&](const Node& n) {
                const gp_XYZ half = (n.high - n.low) / 2;
                return std::abs(half.X() * axis.X()) + std::abs(half.Y() * axis.Y()) + std::abs(half.Z() * axis.Z());
            };
            const double distance = std::abs(((a.low + a.high) / 2 - (b.low + b.high) / 2).Dot(axis));
            if (distance - reach(a) - reach(b) > margin) return true;
        }
        return false;
    }
    // Two convex bodies keep at least the gap between them along any axis.
    bool apart(const Triangle& a, const Triangle& b, const gp_XYZ& way) const {
        const double margin = a.error + b.error + kRounding;
        const auto& p = a.corners;
        const auto& q = b.corners;
        const auto along = [&](gp_XYZ axis) {
            const double length = axis.Modulus();
            if (length < 1e-12) return false;
            axis /= length;
            const auto ends = [&](const std::array<gp_Pnt, 3>& c) {
                const double x = c[0].XYZ().Dot(axis), y = c[1].XYZ().Dot(axis), z = c[2].XYZ().Dot(axis);
                return std::pair<double, double>(std::min({x, y, z}), std::max({x, y, z}));
            };
            const auto [low_a, high_a] = ends(p);
            const auto [low_b, high_b] = ends(q);
            return gap(low_a, high_a, way.Dot(axis), low_b, high_b) > margin;
        };
        std::array<gp_XYZ, 3> sides_a, sides_b;
        for (int k = 0; k < 3; ++k) {
            sides_a[k] = p[(k + 1) % 3].XYZ() - p[k].XYZ();
            sides_b[k] = q[(k + 1) % 3].XYZ() - q[k].XYZ();
        }
        if (along(sides_b[0].Crossed(sides_b[1])) || along(sides_a[0].Crossed(sides_a[1]))) return true;
        for (const gp_XYZ& edge : sides_a) if (along(edge.Crossed(move))) return true;
        for (const gp_XYZ& edge : sides_b) if (along(edge.Crossed(move))) return true;
        for (const gp_XYZ& x : sides_a) for (const gp_XYZ& y : sides_b) if (along(x.Crossed(y))) return true;
        // Between two corners the widest gap lies square to neither.
        for (const gp_Pnt& x : p) for (const gp_Pnt& y : q) {
            const gp_XYZ between = y.XYZ() - x.XYZ();
            if (along(between) || along(between - move * (between.Dot(move) / move.SquareModulus())) || along(between - way)) return true;
        }
        return false;
    }
    bool misses(const std::vector<bool>* faces, const gp_XYZ& way) const {
        std::vector<std::pair<int, int>> open{{0, 0}};
        while (!open.empty()) {
            const auto [i, j] = open.back();
            open.pop_back();
            const Node &a = part.nodes_[i], &b = other.nodes_[j];
            if (apart(a, b, way)) continue;
            if (a.count > 0 && b.count > 0) {
                for (int s = a.first; s < a.first + a.count; ++s) {
                    const Triangle& x = part.triangles_[s];
                    if (faces && !(*faces)[x.face]) continue;
                    for (int t = b.first; t < b.first + b.count; ++t)
                        if (!apart(x, other.triangles_[t], way)) return false;
                }
            } else if (b.count > 0 || (a.count == 0 && (a.high - a.low).SquareModulus() > (b.high - b.low).SquareModulus())) {
                open.push_back({a.right, j});
                open.push_back({i + 1, j});
            } else {
                open.push_back({i, b.right});
                open.push_back({i, j + 1});
            }
        }
        return true;
    }
    bool misses(const SweptParts& parts) const {
        // When the surfaces keep apart, one body can only lie inside the other.
        if (parts.start) {
            if (!misses(nullptr, gp_XYZ(0, 0, 0))) return false;
            for (const gp_Pnt& p : other.face_points_) if (part.holds(p) != false) return false;
            for (const gp_Pnt& p : part.face_points_) if (other.holds(p) != false) return false;
        }
        if (!misses(&parts.faces, move)) return false;
        for (std::size_t f = 0; f < part.face_points_.size(); ++f)
            if (parts.faces[f] && other.holds(part.face_points_[f]) != false) return false;
        return true;
    }
    double hits(double limit) const {
        // Lines along the move where both bodies are. The most room that a point has on its line,
        // in the part and then in the other body, tells where to look first.
        double low[2], high[2];
        for (int k = 0; k < 2; ++k) {
            const gp_XYZ& axis = k ? up : side;
            const auto ends = [&](const BoundedMesh& mesh) {
                double least = kInfinite, most = -kInfinite;
                for (const Triangle& t : mesh.triangles_) for (const gp_Pnt& p : t.corners) {
                    least = std::min(least, p.XYZ().Dot(axis));
                    most = std::max(most, p.XYZ().Dot(axis));
                }
                return std::pair<double, double>(least, most);
            };
            const auto a = ends(part), b = ends(other);
            low[k] = std::max(a.first, b.first);
            high[k] = std::min(a.second, b.second);
            if (!(high[k] > low[k])) return 0;
        }
        struct Spot { double room; gp_Pnt start, end; };
        std::vector<Spot> spots;
        const double distance = move.Modulus();
        const gp_XYZ along = move / distance;
        constexpr int count = 48;
        struct Stretch { double from, to; };  // of a line inside a solid
        std::vector<Stretch> in_part, in_other;
        for (int i = 0; i < count; ++i) for (int j = 0; j < count; ++j) {
            // Uneven offsets keep the lines off edges that lie on round numbers.
            const gp_Pnt base(side * (low[0] + (high[0] - low[0]) * (i + 0.3819660113) / count) +
                              up * (low[1] + (high[1] - low[1]) * (j + 0.7236067977) / count));
            const auto meet = [&](const BoundedMesh& mesh, std::vector<Stretch>& inside) {
                std::vector<std::pair<int, double>> at;
                mesh.crossings(base, gp_Vec(along), [&](double where, int solid) { if (solid >= 0) at.push_back({solid, where}); });
                std::sort(at.begin(), at.end());
                inside.clear();
                for (std::size_t k = 1; k < at.size(); k += 2) {
                    if (at[k - 1].first == at[k].first) inside.push_back({at[k - 1].second, at[k].second});
                    else --k;  // an edge that counted once: go on with the next solid
                }
            };
            meet(other, in_other);
            if (in_other.empty()) continue;
            meet(part, in_part);
            for (const auto& [a, b] : in_part) for (const auto& [c, e] : in_other) {
                const double room = std::min({b - a, e - c, e - a, distance + b - c}) / 2;
                if (room <= kRounding) continue;
                double y = (a + b) / 2, x = (c + e) / 2;
                if (x < y) { x = std::min(e - room, y); y = std::min(y, x); }
                if (x - y > distance) { x = std::max(c + room, y + distance); y = std::max(y, x - distance); }
                spots.push_back({room, base.Translated(along * y), base.Translated(along * x)});
            }
        }
        std::sort(spots.begin(), spots.end(), [](const Spot& x, const Spot& y) { return x.room > y.room; });
        for (std::size_t k = 0; k < spots.size() && k < 400; ++k) {
            const double radius = std::min(part.clearance(spots[k].start), other.clearance(spots[k].end)) - kRounding;
            if (radius <= 0) continue;
            const double volume = 4 * std::acos(-1) / 3 * radius * radius * radius;
            if (volume > limit && part.holds(spots[k].start) == true && other.holds(spots[k].end) == true) return volume;
        }
        return 0;
    }
};

bool sweep_misses(const BoundedMesh& part, const SweptParts& parts, const gp_Vec& move, const BoundedMesh& other) {
    return SweptMeshes(part, other, move).misses(parts);
}

double sweep_hits(const BoundedMesh& part, const gp_Vec& move, const BoundedMesh& other, double limit) {
    return SweptMeshes(part, other, move).hits(limit);
}

}  // namespace chudware::geom

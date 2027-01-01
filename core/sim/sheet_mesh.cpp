#include "sim/sheet_mesh.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <numbers>
#include <numeric>
#include <optional>
#include <unordered_map>
#include <utility>

#include <Eigen/Geometry>

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepGProp.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRep_Tool.hxx>
#include <GCPnts_AbscissaPoint.hxx>
#include <GProp_GProps.hxx>
#include <GeomAPI_ProjectPointOnCurve.hxx>
#include <Geom_Curve.hxx>
#include <Poly_PolygonOnTriangulation.hxx>
#include <Poly_Triangulation.hxx>
#include <Standard_Failure.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Vertex.hxx>
#include <gp_Cone.hxx>
#include <gp_Cylinder.hxx>
#include <gp_Pln.hxx>
#include <gp_Sphere.hxx>
#include <gp_Torus.hxx>

namespace chudware::sim {
namespace {

using Vec = Eigen::Vector3d;
using Triangle = std::array<int, 3>;

constexpr double kInfinite = std::numeric_limits<double>::infinity();
constexpr double kSmooth = 0.99996;     // cosine of half a degree
constexpr double kTightest = 3.0;       // the smallest radius, in thicknesses
constexpr double kWidestRim = 1.5;      // rim faces are at most this many thicknesses wide
constexpr double kRoundHole = 0.26;     // side over radius of a hole: 24 round it
constexpr double kGrows = 0.35;         // how much longer the sides get for each mm away from a hole
constexpr double kEven = 0.433;         // area of a triangle with sides of 1
constexpr double kWorstAngle = 12.0;    // degrees
constexpr double kPi = std::numbers::pi;

Vec vec(const gp_XYZ& p) { return {p.X(), p.Y(), p.Z()}; }

// A surface that has an exact parallel one.
struct Side {
    GeomAbs_SurfaceType kind = GeomAbs_OtherSurface;
    Vec at = Vec::Zero(), axis = Vec::UnitZ();
    double radius = 0.0, tube = 0.0, slope = 0.0;  // slope: half the angle of a cone

    struct Foot {
        Vec point, normal;
        double distance, radius;  // along the normal; the smallest radius of the bend there
    };
    Foot foot(const Vec& p) const {
        const Vec from = p - at;
        const double up = from.dot(axis);
        if (kind == GeomAbs_Plane) return {p - up * axis, axis, up, kInfinite};
        if (kind == GeomAbs_Sphere) {
            const double away_by = from.norm();
            const Vec n = away_by > 0.0 ? Vec(from / away_by) : axis;
            return {at + radius * n, n, away_by - radius, radius};
        }
        const Vec across = from - up * axis;
        const double away_by = across.norm();
        const Vec away = away_by > 0.0 ? Vec(across / away_by) : axis.unitOrthogonal();
        if (kind == GeomAbs_Cylinder) return {at + up * axis + radius * away, away, away_by - radius, radius};
        if (kind == GeomAbs_Cone) {
            const Vec n = std::cos(slope) * away - std::sin(slope) * axis;
            const double d = (away_by - radius) * std::cos(slope) - up * std::sin(slope);
            const Vec point = p - d * n;
            return {point, n, d, std::max(0.0, (point - at).dot(away)) / std::cos(slope)};
        }
        const Vec ring = at + radius * away;
        const double off = (p - ring).norm();
        const Vec n = off > 0.0 ? Vec((p - ring) / off) : away;
        const double turn = std::abs(n.dot(away));
        const double other = turn > 1e-9 ? (ring + tube * n - at).dot(away) / turn : kInfinite;
        return {ring + tube * n, n, off - tube, std::min(tube, other)};
    }
};

std::optional<Side> side_of(const BRepAdaptor_Surface& surface) {
    Side s;
    s.kind = surface.GetType();
    const auto place = [&](const gp_Ax3& axes) {
        s.at = vec(axes.Location().XYZ());
        s.axis = vec(axes.Direction().XYZ());
    };
    switch (s.kind) {
        case GeomAbs_Plane: place(surface.Plane().Position()); return s;
        case GeomAbs_Cylinder: place(surface.Cylinder().Position()); s.radius = surface.Cylinder().Radius(); return s;
        case GeomAbs_Sphere: place(surface.Sphere().Position()); s.radius = surface.Sphere().Radius(); return s;
        case GeomAbs_Cone:
            place(surface.Cone().Position());
            s.radius = surface.Cone().RefRadius();
            s.slope = surface.Cone().SemiAngle();
            return s;
        case GeomAbs_Torus:
            place(surface.Torus().Position());
            s.radius = surface.Torus().MajorRadius();
            s.tube = surface.Torus().MinorRadius();
            if (s.tube < s.radius) return s;
            return std::nullopt;
        default: return std::nullopt;
    }
}

struct Face {
    TopoDS_Face shape;
    std::optional<Side> side;
    double out = 1.0;  // whether the normal of `side` leaves the material
    double area = 0.0;
    std::vector<Vec> samples;
};

// A line between two faces, or along the rim.
struct Line {
    Handle(Geom_Curve) curve;
    double first = 0.0, last = 0.0;
    int from = -1, to = -1;  // nodes at its ends
    bool rim = false;
    Vec at(double t) const { return vec(curve->Value(t).XYZ()); }
};

struct Node {
    enum Kind { kFixed, kLine, kFace } kind = kFace;
    int on = -1;     // index of its line or face
    double t = 0.0;  // along the line
    Vec p = Vec::Zero();
    double size = 0.0;
};

std::uint64_t key(int a, int b) {
    if (a > b) std::swap(a, b);
    return static_cast<std::uint64_t>(a) << 32 | static_cast<std::uint32_t>(b);
}

// The triangles of one side of the sheet, made even by splitting long sides, joining short ones, turning sides and moving nodes.
class Skin {
public:
    std::vector<Node> nodes;
    std::vector<Triangle> triangles;
    std::vector<int> owner;  // the face of each triangle
    std::vector<Face> faces;
    std::vector<Line> lines;
    std::unordered_map<std::uint64_t, int> on_line;  // sides that lie on a line
    std::function<double(const Vec&, double)> size;  // at a point with this radius

    Vec outward(int face, const Vec& p) const { return faces[face].out * faces[face].side->foot(p).normal; }

    void measure(Node& n) const {
        if (n.kind == Node::kFace) {
            const auto foot = faces[n.on].side->foot(n.p);
            n.p = foot.point;
            n.size = size(n.p, foot.radius);
        } else {
            n.size = kInfinite;  // the smallest of the faces round it, see `settle_sizes`
        }
    }

    void settle_sizes() {
        for (Node& n : nodes) measure(n);
        for (std::size_t i = 0; i < triangles.size(); ++i)
            for (const int v : triangles[i])
                if (nodes[v].kind != Node::kFace)
                    nodes[v].size = std::min(nodes[v].size, size(nodes[v].p, faces[owner[i]].side->foot(nodes[v].p).radius));
    }

    bool make_even(const std::function<void()>& stop_if_cancelled) {
        settle_sizes();
        for (int round = 0; round < 10; ++round) {
            stop_if_cancelled();
            for (int i = 0; i < 40 && split(); ++i) {}
            for (int i = 0; i < 4 && join(); ++i) {}
            for (int i = 0; i < 3; ++i) {
                for (int j = 0; j < 6 && turn(); ++j) {}
                smooth();
            }
            settle_sizes();
        }
        for (int i = 0; i < 6; ++i) {
            for (int j = 0; j < 6 && turn(); ++j) {}
            smooth();
        }
        for (std::size_t i = 0; i < triangles.size(); ++i)
            if (facing(i, triangles[i]) < 0.8 || worst_angle(triangles[i]) < kWorstAngle) return false;
        return true;
    }

private:
    std::unordered_map<std::uint64_t, std::array<int, 2>> sides_;
    std::vector<std::vector<int>> star_;

    Vec normal(const Triangle& t) const { return (nodes[t[1]].p - nodes[t[0]].p).cross(nodes[t[2]].p - nodes[t[0]].p); }
    // Cosine between a triangle and the surface below it.
    double facing(std::size_t i, const Triangle& t) const {
        const Vec n = normal(t), middle = (nodes[t[0]].p + nodes[t[1]].p + nodes[t[2]].p) / 3.0;
        const double area = n.norm();
        return area > 0.0 ? n.dot(outward(owner[i], middle)) / area : -1.0;
    }
    double angle(int at, int a, int b) const {
        const Vec u = nodes[a].p - nodes[at].p, v = nodes[b].p - nodes[at].p;
        return std::atan2(u.cross(v).norm(), u.dot(v));
    }
    double worst_angle(const Triangle& t) const {
        return 180.0 / kPi * std::min({angle(t[0], t[1], t[2]), angle(t[1], t[2], t[0]), angle(t[2], t[0], t[1])});
    }
    double length(int a, int b) const { return (nodes[a].p - nodes[b].p).norm(); }
    double wished(int a, int b) const { return std::min(nodes[a].size, nodes[b].size); }

    void connect() {
        sides_.clear();
        sides_.reserve(triangles.size() * 2);
        star_.assign(nodes.size(), {});
        for (std::size_t i = 0; i < triangles.size(); ++i)
            for (int k = 0; k < 3; ++k) {
                const Triangle& t = triangles[i];
                star_[t[k]].push_back(static_cast<int>(i));
                const auto [it, fresh] = sides_.try_emplace(key(t[k], t[(k + 1) % 3]), std::array<int, 2>{static_cast<int>(i), -1});
                if (!fresh) it->second[1] = static_cast<int>(i);
            }
    }

    // The sides whose length over the wished one passes `test`, in a fixed order.
    std::vector<std::uint64_t> sorted_sides(const std::function<bool(double)>& test, bool longest_first) const {
        std::vector<std::pair<double, std::uint64_t>> found;
        for (const auto& [id, pair] : sides_) {
            const int a = static_cast<int>(id >> 32), b = static_cast<int>(id & 0xffffffffu);
            const double ratio = length(a, b) / wished(a, b);
            if (test(ratio)) found.emplace_back(longest_first ? -ratio : ratio, id);
        }
        std::sort(found.begin(), found.end());
        std::vector<std::uint64_t> out;
        out.reserve(found.size());
        for (const auto& entry : found) out.push_back(entry.second);
        return out;
    }

    double along(int node, const Line& line, double beside) const {
        if (nodes[node].kind == Node::kLine) return nodes[node].t;
        if (line.from == line.to) return std::abs(beside - line.first) < std::abs(beside - line.last) ? line.first : line.last;
        return node == line.from ? line.first : line.last;
    }

    bool split() {
        connect();
        std::vector<char> used(triangles.size(), 0);
        bool any = false;
        for (const std::uint64_t id : sorted_sides([](double r) { return r > 4.0 / 3.0; }, true)) {
            const int a = static_cast<int>(id >> 32), b = static_cast<int>(id & 0xffffffffu);
            const auto pair = sides_.at(id);
            if (used[pair[0]] || (pair[1] >= 0 && used[pair[1]])) continue;
            Node middle;
            const auto line = on_line.find(id);
            if (line != on_line.end()) {
                const Line& l = lines[line->second];
                const double ta = along(a, l, nodes[b].t), tb = along(b, l, nodes[a].t);
                middle.kind = Node::kLine;
                middle.on = line->second;
                middle.t = 0.5 * (ta + tb);
                middle.p = l.at(middle.t);
                middle.size = wished(a, b);
            } else {
                middle.on = owner[pair[0]];
                middle.p = 0.5 * (nodes[a].p + nodes[b].p);
                measure(middle);
            }
            const int m = static_cast<int>(nodes.size());
            nodes.push_back(middle);
            if (line != on_line.end()) {
                const int which = line->second;
                on_line.erase(line);
                on_line[key(a, m)] = on_line[key(m, b)] = which;
            }
            for (const int i : pair) {
                if (i < 0) continue;
                used[i] = 1;
                Triangle half = triangles[i];
                std::replace(half.begin(), half.end(), a, m);
                std::replace(triangles[i].begin(), triangles[i].end(), b, m);
                triangles.push_back(half);
                owner.push_back(owner[i]);
                used.push_back(1);
            }
            any = true;
        }
        return any;
    }

    // Moves node `gone` onto `kept` where that leaves every triangle sound.
    bool pull_together(int gone, int kept, std::vector<char>& used, std::vector<char>& dead) {
        const auto side = on_line.find(key(gone, kept));
        const Node& n = nodes[gone];
        if (n.kind == Node::kFixed || (n.kind == Node::kLine && (side == on_line.end() || side->second != n.on))) return false;
        for (const int v : {gone, kept})
            for (const int i : star_[v])
                if (used[i]) return false;
        std::vector<int> round_gone, round_kept, common;
        const auto round = [&](int v, std::vector<int>& to) {
            for (const int i : star_[v])
                for (const int w : triangles[i])
                    if (w != v) to.push_back(w);
            std::sort(to.begin(), to.end());
            to.erase(std::unique(to.begin(), to.end()), to.end());
        };
        round(gone, round_gone);
        round(kept, round_kept);
        std::set_intersection(round_gone.begin(), round_gone.end(), round_kept.begin(), round_kept.end(), std::back_inserter(common));
        const auto pair = sides_.at(key(gone, kept));
        if (common.size() != (pair[1] >= 0 ? 2u : 1u)) return false;
        for (const int w : round_gone)
            if (w != kept && length(w, kept) > 4.0 / 3.0 * wished(w, kept)) return false;
        for (const int i : star_[gone]) {
            Triangle t = triangles[i];
            if (std::find(t.begin(), t.end(), kept) != t.end()) continue;
            std::replace(t.begin(), t.end(), gone, kept);
            if (facing(i, t) < 0.8 || worst_angle(t) < std::min(kWorstAngle, worst_angle(triangles[i]))) return false;
        }
        for (const int v : {gone, kept})
            for (const int i : star_[v]) used[i] = 1;
        if (n.kind == Node::kLine) {
            for (const int w : round_gone) {
                const auto it = on_line.find(key(gone, w));
                if (it == on_line.end()) continue;
                const int which = it->second;
                on_line.erase(it);
                if (w != kept) on_line[key(kept, w)] = which;
            }
        }
        for (const int i : star_[gone]) {
            Triangle& t = triangles[i];
            if (std::find(t.begin(), t.end(), kept) != t.end()) dead[i] = 1;
            else std::replace(t.begin(), t.end(), gone, kept);
        }
        return true;
    }

    bool join() {
        connect();
        std::vector<char> used(triangles.size(), 0), dead(triangles.size(), 0);
        bool any = false;
        for (const std::uint64_t id : sorted_sides([](double r) { return r < 0.8; }, false)) {
            const int a = static_cast<int>(id >> 32), b = static_cast<int>(id & 0xffffffffu);
            any |= pull_together(a, b, used, dead) || pull_together(b, a, used, dead);
        }
        if (!any) return false;
        std::size_t kept = 0;
        for (std::size_t i = 0; i < triangles.size(); ++i)
            if (!dead[i]) triangles[kept] = triangles[i], owner[kept++] = owner[i];
        triangles.resize(kept);
        owner.resize(kept);
        drop_unused();
        return true;
    }

    void drop_unused() {
        std::vector<int> name(nodes.size(), -1);
        for (const Triangle& t : triangles)
            for (const int v : t) name[v] = 0;
        int count = 0;
        for (std::size_t v = 0; v < nodes.size(); ++v)
            if (name[v] == 0) nodes[count] = nodes[v], name[v] = count++;
        nodes.resize(count);
        for (Triangle& t : triangles)
            for (int& v : t) v = name[v];
        std::unordered_map<std::uint64_t, int> moved;
        for (const auto& [id, line] : on_line) moved[key(name[id >> 32], name[id & 0xffffffffu])] = line;
        on_line = std::move(moved);
        for (Line& l : lines)
            for (int* end : {&l.from, &l.to}) *end = *end < 0 ? -1 : name[*end];
    }

    // Turns the side between two triangles where the angles opposite it add up to more than half a turn.
    bool turn() {
        connect();
        std::vector<char> used(triangles.size(), 0);
        bool any = false;
        for (const std::uint64_t id : sorted_sides([](double) { return true; }, true)) {
            const auto pair = sides_.at(id);
            if (pair[1] < 0 || used[pair[0]] || used[pair[1]] || on_line.count(id)) continue;
            int a = static_cast<int>(id >> 32), b = static_cast<int>(id & 0xffffffffu);
            const auto other = [&](int i) {
                for (const int v : triangles[i])
                    if (v != a && v != b) return v;
                return -1;
            };
            const int c = other(pair[0]), d = other(pair[1]);
            if (c < 0 || d < 0 || c == d || sides_.count(key(c, d))) continue;
            if (angle(c, a, b) + angle(d, a, b) < kPi + 1e-6) continue;
            const Triangle& t = triangles[pair[0]];
            for (int k = 0; k < 3; ++k)
                if (t[k] == b && t[(k + 1) % 3] == a) { std::swap(a, b); break; }
            const Triangle one{a, d, c}, two{d, b, c};  // the first held a, b, c in this order
            if (facing(pair[0], one) < 0.8 || facing(pair[1], two) < 0.8) continue;
            used[pair[0]] = used[pair[1]] = 1;
            triangles[pair[0]] = one;
            triangles[pair[1]] = two;
            any = true;
        }
        return any;
    }

    void smooth() {
        connect();
        for (std::size_t v = 0; v < nodes.size(); ++v) {
            Node& n = nodes[v];
            if (n.kind == Node::kFixed) continue;
            const Node before = n;
            double worst = 180.0;
            for (const int i : star_[v]) worst = std::min(worst, facing(i, triangles[i]) < 0.8 ? 0.0 : worst_angle(triangles[i]));
            if (n.kind == Node::kFace) {
                Vec sum = Vec::Zero();
                double weight = 0.0;
                for (const int i : star_[v]) {
                    const Triangle& t = triangles[i];
                    const double side = (nodes[t[0]].size + nodes[t[1]].size + nodes[t[2]].size) / 3.0;
                    const double w = normal(t).norm() / (side * side);
                    sum += w * (nodes[t[0]].p + nodes[t[1]].p + nodes[t[2]].p) / 3.0;
                    weight += w;
                }
                if (!(weight > 0.0)) continue;
                n.p = faces[n.on].side->foot(sum / weight).point;
            } else {
                double sum = 0.0;
                int count = 0;
                for (const int i : star_[v])
                    for (const int w : triangles[i]) {
                        if (w == static_cast<int>(v)) continue;
                        const auto side = on_line.find(key(w, static_cast<int>(v)));
                        const auto pair = side == on_line.end() ? std::array<int, 2>{-1, -1} : sides_.at(side->first);
                        if (pair[0] != i) continue;  // once for each side
                        sum += along(w, lines[n.on], n.t);
                        ++count;
                    }
                if (count != 2) continue;
                n.t = 0.5 * sum;
                n.p = lines[n.on].at(n.t);
            }
            double now = 180.0;
            for (const int i : star_[v]) now = std::min(now, facing(i, triangles[i]) < 0.8 ? 0.0 : worst_angle(triangles[i]));
            if (now < std::min(worst, 25.0)) n = before;
        }
    }
};

// The point of the rim on the other side that belongs to one on this side.
std::optional<Vec> across_rim(const std::vector<Line>& rim, const Vec& wish) {
    std::optional<Vec> best;
    for (const Line& l : rim) {
        std::vector<Vec> found{l.at(l.first), l.at(l.last)};
        const GeomAPI_ProjectPointOnCurve foot(gp_Pnt(wish.x(), wish.y(), wish.z()), l.curve, l.first, l.last);
        if (foot.NbPoints() > 0) found.push_back(vec(foot.NearestPoint().XYZ()));
        for (const Vec& p : found)
            if (!best || (p - wish).norm() < (*best - wish).norm()) best = p;
    }
    return best;
}

bool mesh(const TopoDS_Shape& solid, const std::function<bool(double, double)>& fits, const std::function<SheetSize(double, double)>& sizes,
          const std::function<void()>& stop_if_cancelled, SheetMesh& out) {
    TopTools_IndexedMapOfShape faces_of, edges_of, corners_of;
    const TopoDS_Shape own = BRepBuilderAPI_Copy(solid, Standard_True, Standard_False).Shape();
    TopExp::MapShapes(own, TopAbs_FACE, faces_of);
    TopExp::MapShapes(own, TopAbs_EDGE, edges_of);
    TopExp::MapShapes(own, TopAbs_VERTEX, corners_of);
    if (faces_of.Extent() < 2 || faces_of.Extent() > 2000) return false;
    TopTools_IndexedDataMapOfShapeListOfShape beside;
    TopExp::MapShapesAndAncestors(own, TopAbs_EDGE, TopAbs_FACE, beside);

    std::vector<Face> faces(faces_of.Extent());
    bool curved = false;
    for (std::size_t i = 0; i < faces.size(); ++i) {
        Face& f = faces[i];
        f.shape = TopoDS::Face(faces_of(static_cast<int>(i) + 1));
        const BRepAdaptor_Surface surface(f.shape);
        f.side = side_of(surface);
        GProp_GProps area;
        BRepGProp::SurfaceProperties(f.shape, area);
        f.area = area.Mass();
        if (!f.side) continue;
        curved |= f.side->kind != GeomAbs_Plane;
        const double u = 0.5 * (surface.FirstUParameter() + surface.LastUParameter());
        const double v = surface.FirstVParameter() + 0.43 * (surface.LastVParameter() - surface.FirstVParameter());
        gp_Pnt p;
        gp_Vec du, dv;
        surface.D1(u, v, p, du, dv);
        const Vec n = vec(du.Crossed(dv).XYZ()) * (f.shape.Orientation() == TopAbs_REVERSED ? -1.0 : 1.0);
        if (!(n.norm() > 0.0)) return false;
        f.out = n.dot(f.side->foot(vec(p.XYZ())).normal) > 0.0 ? 1.0 : -1.0;
    }
    if (!curved) return false;

    // Faces that run smoothly into each other are one side. The two largest sides are those of the sheet.
    std::vector<std::vector<int>> around(edges_of.Extent());
    std::vector<int> group(faces.size());
    std::iota(group.begin(), group.end(), 0);
    const auto root = [&](int i) {
        while (group[i] != i) i = group[i] = group[group[i]];
        return i;
    };
    for (int e = 1; e <= edges_of.Extent(); ++e) {
        const TopoDS_Edge edge = TopoDS::Edge(edges_of(e));
        auto& list = around[e - 1];
        for (const TopoDS_Shape& f : beside.FindFromKey(edge)) list.push_back(faces_of.FindIndex(f) - 1);
        std::sort(list.begin(), list.end());
        list.erase(std::unique(list.begin(), list.end()), list.end());
        if (list.size() != 2 || BRep_Tool::Degenerated(edge) || !faces[list[0]].side || !faces[list[1]].side) continue;
        const BRepAdaptor_Curve curve(edge);
        bool smooth = true;
        for (const double part : {0.13, 0.5, 0.87}) {
            const Vec p = vec(curve.Value(curve.FirstParameter() + part * (curve.LastParameter() - curve.FirstParameter())).XYZ());
            const Vec a = faces[list[0]].out * faces[list[0]].side->foot(p).normal, b = faces[list[1]].out * faces[list[1]].side->foot(p).normal;
            smooth &= a.dot(b) > kSmooth;
        }
        if (smooth) group[root(list[0])] = root(list[1]);
    }
    std::map<int, double> area;
    for (std::size_t i = 0; i < faces.size(); ++i) area[root(static_cast<int>(i))] += faces[i].area;
    if (area.size() < 2) return false;
    std::vector<std::pair<double, int>> largest;
    for (const auto& [which, mm2] : area) largest.emplace_back(-mm2, which);
    std::sort(largest.begin(), largest.end());
    const int front = largest[0].second, back = largest[1].second;
    GProp_GProps whole;
    BRepGProp::VolumeProperties(own, whole);
    const double volume = whole.Mass(), about = -2.0 * volume / (largest[0].first + largest[1].first);
    if (!(about > 0.0) || largest[1].first > 0.5 * largest[0].first) return false;
    const auto side_of_face = [&](int i) { return root(i) == front ? 0 : root(i) == back ? 1 : 2; };

    // A first look at the radii keeps this cheap for the parts that are no such sheet.
    double widest = 0.0;
    for (std::size_t i = 0; i < faces.size(); ++i) {
        if (side_of_face(static_cast<int>(i)) == 2) continue;
        if (!faces[i].side) return false;
        const Side& s = *faces[i].side;
        const auto radius = [&](const TopoDS_Shape& v) { return s.foot(vec(BRep_Tool::Pnt(TopoDS::Vertex(v)).XYZ())).radius; };
        if (s.kind == GeomAbs_Cone)
            for (TopExp_Explorer it(faces[i].shape, TopAbs_VERTEX); it.More(); it.Next()) widest = std::max(widest, radius(it.Current()));
        else if (s.kind != GeomAbs_Plane)
            widest = std::max(widest, s.kind == GeomAbs_Torus ? s.tube : s.radius);
    }
    if (!(widest > 0.0) || !fits(widest, about)) return false;
    stop_if_cancelled();

    const double bend = std::sqrt(widest * about);
    BRepMesh_IncrementalMesh(own, 0.02 * bend, Standard_False, 0.2, Standard_False);
    std::vector<Handle(Poly_Triangulation)> drawn(faces.size());
    std::vector<TopLoc_Location> moved(faces.size());
    const auto drawn_point = [&](std::size_t f, int k) { return vec(drawn[f]->Node(k).Transformed(moved[f].Transformation()).XYZ()); };
    for (std::size_t i = 0; i < faces.size(); ++i) {
        drawn[i] = BRep_Tool::Triangulation(faces[i].shape, moved[i]);
        if (drawn[i].IsNull()) return false;
        if (side_of_face(static_cast<int>(i)) == 2) continue;
        const int step = std::max(1, drawn[i]->NbNodes() / 200);
        for (int k = 1; k <= drawn[i]->NbNodes(); k += step) faces[i].samples.push_back(drawn_point(i, k));
    }

    // Every face has a parallel one on the other side, all at one distance.
    double thick = 0.0;
    for (std::size_t i = 0; i < faces.size(); ++i) {
        const int mine = side_of_face(static_cast<int>(i));
        if (mine == 2) continue;
        bool found = false;
        for (std::size_t j = 0; j < faces.size() && !found; ++j) {
            if (side_of_face(static_cast<int>(j)) != 1 - mine) continue;
            double low = kInfinite, high = -kInfinite;
            for (const Vec& p : faces[j].samples) {
                const double d = -faces[i].out * faces[i].side->foot(p).distance;
                low = std::min(low, d), high = std::max(high, d);
            }
            const double wish = thick > 0.0 ? thick : 0.5 * (low + high);
            const double slack = 1e-4 * about + 1e-6;
            if (high - low > slack || std::abs(0.5 * (low + high) - wish) > slack || std::abs(wish - about) > 0.2 * about) continue;
            thick = wish;
            found = true;
        }
        if (!found) return false;
        for (const Vec& p : faces[i].samples)
            if (faces[i].side->foot(p).radius < kTightest * about) return false;
    }

    // Both sides end in lines of the rim, and nothing else is between them.
    Skin skin;
    std::vector<int> face_name(faces.size(), -1);
    for (std::size_t i = 0; i < faces.size(); ++i)
        if (side_of_face(static_cast<int>(i)) == 0) face_name[i] = static_cast<int>(skin.faces.size()), skin.faces.push_back(faces[i]);
    std::vector<Line> far_rim;
    std::vector<int> line_name(edges_of.Extent(), -1);
    std::vector<char> ends[2];
    for (auto& e : ends) e.assign(corners_of.Extent(), 0);
    std::vector<int> across;
    for (int e = 1; e <= edges_of.Extent(); ++e) {
        const TopoDS_Edge edge = TopoDS::Edge(edges_of(e));
        if (BRep_Tool::Degenerated(edge)) continue;
        int at[3] = {};
        for (const int f : around[e - 1]) ++at[side_of_face(f)];
        if (around[e - 1].size() == 1 && at[2] == 0) continue;  // where a face closes on itself
        if (at[0] && at[1]) return false;
        if (!at[0] && !at[1]) { across.push_back(e); continue; }
        Line l;
        l.curve = BRep_Tool::Curve(edge, l.first, l.last);
        if (l.curve.IsNull()) return false;
        l.rim = at[2] > 0;
        const int mine = at[0] ? 0 : 1;
        if (l.rim)
            for (TopExp_Explorer it(edge, TopAbs_VERTEX); it.More(); it.Next()) ends[mine][corners_of.FindIndex(it.Current()) - 1] = 1;
        if (mine == 1) {
            if (l.rim) far_rim.push_back(l);
            continue;
        }
        line_name[e - 1] = static_cast<int>(skin.lines.size());
        skin.lines.push_back(l);
    }
    for (const int e : across) {
        int met[2] = {};
        for (TopExp_Explorer it(edges_of(e), TopAbs_VERTEX); it.More(); it.Next())
            for (int s = 0; s < 2; ++s) met[s] += ends[s][corners_of.FindIndex(it.Current()) - 1];
        const BRepAdaptor_Curve curve(TopoDS::Edge(edges_of(e)));
        if (!met[0] || !met[1] || GCPnts_AbscissaPoint::Length(curve) > kWidestRim * thick) return false;
    }

    // The triangles that draw the front, joined along its lines.
    std::vector<int> corner_node(corners_of.Extent(), -1);
    std::map<std::pair<int, int>, int> line_node;
    for (std::size_t i = 0; i < faces.size(); ++i) {
        if (face_name[i] < 0) continue;
        std::vector<int> name(drawn[i]->NbNodes() + 1, -1);
        for (TopExp_Explorer it(faces[i].shape, TopAbs_EDGE); it.More(); it.Next()) {
            const TopoDS_Edge edge = TopoDS::Edge(it.Current());
            const int e = edges_of.FindIndex(edge) - 1;
            const Handle(Poly_PolygonOnTriangulation) points = BRep_Tool::PolygonOnTriangulation(edge, drawn[i], moved[i]);
            if (points.IsNull() || !points->HasParameters()) return false;
            TopoDS_Vertex first, last;
            TopExp::Vertices(TopoDS::Edge(edge.Oriented(TopAbs_FORWARD)), first, last);
            if (first.IsNull() || last.IsNull()) return false;
            const int count = points->NbNodes(), line = line_name[e];
            for (int k = 1; k <= count; ++k) {
                int& slot = k == 1 || k == count ? corner_node[corners_of.FindIndex(k == 1 ? first : last) - 1]
                                                 : line_node.try_emplace({e, BRep_Tool::Degenerated(edge) ? 0 : k}, -1).first->second;
                if (BRep_Tool::Degenerated(edge) && k > 1 && k < count) slot = corner_node[corners_of.FindIndex(first) - 1];
                if (slot < 0) {
                    slot = static_cast<int>(skin.nodes.size());
                    Node n;
                    n.p = drawn_point(i, points->Node(k));
                    if (k == 1 || k == count) n.kind = Node::kFixed;
                    else if (line >= 0) n.kind = Node::kLine, n.on = line, n.t = points->Parameter(k);
                    else n.on = face_name[i];
                    skin.nodes.push_back(n);
                }
                name[points->Node(k)] = slot;
                if (k > 1 && line >= 0) skin.on_line[key(name[points->Node(k - 1)], slot)] = line;
            }
            if (line >= 0) skin.lines[line].from = corner_node[corners_of.FindIndex(first) - 1], skin.lines[line].to = corner_node[corners_of.FindIndex(last) - 1];
        }
        for (int k = 1; k <= drawn[i]->NbNodes(); ++k)
            if (name[k] < 0) {
                name[k] = static_cast<int>(skin.nodes.size());
                Node n;
                n.on = face_name[i];
                n.p = drawn_point(i, k);
                skin.nodes.push_back(n);
            }
        for (int k = 1; k <= drawn[i]->NbTriangles(); ++k) {
            int a, b, c;
            drawn[i]->Triangle(k).Get(a, b, c);
            Triangle t{name[a], name[b], name[c]};
            if (t[0] == t[1] || t[1] == t[2] || t[2] == t[0]) continue;
            const Vec n = (skin.nodes[t[1]].p - skin.nodes[t[0]].p).cross(skin.nodes[t[2]].p - skin.nodes[t[0]].p);
            if (n.dot(skin.outward(face_name[i], (skin.nodes[t[0]].p + skin.nodes[t[1]].p + skin.nodes[t[2]].p) / 3.0)) < 0.0) std::swap(t[1], t[2]);
            skin.triangles.push_back(t);
            skin.owner.push_back(face_name[i]);
        }
    }

    // Small where the sheet bends sharply or beside a small hole, and growing slowly from there.
    const SheetSize wish = sizes(widest, thick);
    double share = wish.of_bend;
    const auto plain = [&](double radius) {
        const double by_bend = share * std::sqrt(radius * thick);
        return wish.side_mm > 0.0 ? std::min(wish.side_mm, by_bend) : std::min(by_bend, share * std::sqrt(widest * thick));
    };
    std::vector<std::pair<Vec, double>> seeds;
    const auto sow = [&] {
        seeds.clear();
        for (std::size_t k = 0; k < skin.lines.size(); ++k) {
            const Line& l = skin.lines[k];
            const double usual = plain(widest);
            Vec last = Vec::Constant(kInfinite);
            for (int i = 0; i <= 720; ++i) {
                const double t = l.first + (l.last - l.first) * i / 720.0;
                gp_Pnt p;
                gp_Vec d1, d2;
                l.curve->D2(t, p, d1, d2);
                const Vec here = vec(p.XYZ());
                double least = usual;
                if (l.rim && d1.Magnitude() > 0.0) {
                    const double curve = d1.Crossed(d2).Magnitude() / std::pow(d1.Magnitude(), 3);
                    if (curve > 0.0) least = std::min(least, std::max(kRoundHole / curve, 0.4 * thick));
                }
                for (const Face& f : skin.faces) {
                    const auto foot = f.side->foot(here);
                    if (std::abs(foot.distance) < 1e-3 * thick) least = std::min(least, plain(foot.radius));
                }
                if (least > 0.95 * usual || (here - last).norm() < 0.5 * least) continue;
                seeds.emplace_back(here, least);
                last = here;
            }
        }
    };
    skin.size = [&](const Vec& p, double radius) {
        double least = plain(radius);
        for (const auto& [at, mm] : seeds) least = std::min(least, mm + kGrows * (p - at).norm());
        return least;
    };
    double tets = 0.0;
    for (;; share = std::min(1.05 * share, wish.of_bend_most)) {
        sow();
        tets = 0.0;
        for (std::size_t i = 0; i < skin.triangles.size(); ++i) {
            const Triangle& t = skin.triangles[i];
            const Vec a = skin.nodes[t[0]].p, b = skin.nodes[t[1]].p, c = skin.nodes[t[2]].p, middle = (a + b + c) / 3.0;
            const double side = skin.size(middle, skin.faces[skin.owner[i]].side->foot(middle).radius);
            tets += 3.0 * 0.5 * (b - a).cross(c - a).norm() / (kEven * side * side);
        }
        if (tets <= wish.tets || share >= wish.of_bend_most) break;
    }
    if (tets > wish.tets_most || seeds.size() > 20000) return false;
    if (!skin.make_even(stop_if_cancelled)) return false;

    // Straight through the wall.
    const std::size_t count = skin.nodes.size();
    out.nodes.clear();
    out.tets.clear();
    out.nodes.reserve(2 * count);
    for (const Node& n : skin.nodes) out.nodes.push_back(n.p);
    std::vector<char> rim(count, 0);
    for (const auto& [id, line] : skin.on_line)
        if (skin.lines[line].rim) rim[id >> 32] = rim[id & 0xffffffffu] = 1;
    std::vector<int> any_face(count, -1);
    for (std::size_t i = 0; i < skin.triangles.size(); ++i)
        for (const int v : skin.triangles[i]) any_face[v] = skin.owner[i];
    std::vector<Vec> far_corners;
    for (int v = 1; v <= corners_of.Extent(); ++v)
        if (ends[1][v - 1]) far_corners.push_back(vec(BRep_Tool::Pnt(TopoDS::Vertex(corners_of(v))).XYZ()));
    for (std::size_t v = 0; v < count; ++v) {
        const Node& n = skin.nodes[v];
        Vec through = n.p - thick * skin.outward(any_face[v], n.p);
        if (rim[v]) {
            std::optional<Vec> met;
            if (n.kind == Node::kFixed)
                for (const Vec& p : far_corners)
                    if ((p - n.p).norm() <= kWidestRim * thick && (!met || (p - n.p).norm() < (*met - n.p).norm())) met = p;
            if (!met) met = across_rim(far_rim, through);
            if (!met || (*met - n.p).norm() > kWidestRim * thick) return false;
            through = *met;
        }
        out.nodes.push_back(through);
    }
    double filled = 0.0;
    for (Triangle t : skin.triangles) {
        std::sort(t.begin(), t.end());
        const auto front_node = [&](int k) { return static_cast<std::uint32_t>(t[k]); };
        const auto back_node = [&](int k) { return static_cast<std::uint32_t>(t[k] + count); };
        double turn = 0.0;  // neighbours cut their common face along the same diagonal, from the lower node in front to the higher one behind
        for (std::array<std::uint32_t, 4> tet : {std::array<std::uint32_t, 4>{front_node(0), front_node(1), front_node(2), back_node(2)}, {front_node(0), front_node(1), back_node(1), back_node(2)},
                                                 {front_node(0), back_node(0), back_node(1), back_node(2)}}) {
            const Vec& a = out.nodes[tet[0]];
            const double six = (out.nodes[tet[1]] - a).cross(out.nodes[tet[2]] - a).dot(out.nodes[tet[3]] - a);
            if (six == 0.0) return false;
            if (six < 0.0) std::swap(tet[2], tet[3]);
            turn += std::abs(six);
            out.tets.push_back(tet);
        }
        const double area = 0.5 * (out.nodes[front_node(1)] - out.nodes[front_node(0)]).cross(out.nodes[front_node(2)] - out.nodes[front_node(0)]).norm();
        if (turn / 6.0 > 2.0 * area * thick || turn / 6.0 < 0.5 * area * thick) return false;  // a folded one counts double
        filled += turn / 6.0;
    }
    if (std::abs(filled - volume) > 0.01 * volume) return false;
    out.thickness_mm = thick;
    out.side_mm = plain(widest);
    return true;
}

}  // namespace

bool mesh_sheet(const TopoDS_Shape& solid, const std::function<bool(double, double)>& fits, const std::function<SheetSize(double, double)>& sizes,
                const std::function<void()>& stop_if_cancelled, SheetMesh& out) {
    try {
        return mesh(solid, fits, sizes, stop_if_cancelled, out);
    } catch (const Standard_Failure&) {
        return false;
    }
}

}  // namespace chudware::sim

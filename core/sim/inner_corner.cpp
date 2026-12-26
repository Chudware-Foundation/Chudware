#include "sim/inner_corner.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <numeric>
#include <queue>
#include <utility>

#include <BRepAdaptor_Curve.hxx>
#include <BRepGProp.hxx>
#include <GCPnts_TangentialDeflection.hxx>
#include <GProp_GProps.hxx>
#include <Standard_Failure.hxx>
#include <TopExp.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Shape.hxx>
#include <gp_Pnt.hxx>

#include "geom/edge_analysis.h"

namespace chudware::sim {
namespace {

using json = nlohmann::json;
using Point = std::array<double, 3>;

constexpr double kPi = 3.14159265358979323846;
constexpr double kSharpTurnDeg = 15.0;
constexpr double kZoneOfWall = 0.4;
constexpr double kLead = 0.05;  // smaller differences are noise of the mesh

Point node(const std::vector<double>& points, std::size_t n) {
    return {points[3 * n], points[3 * n + 1], points[3 * n + 2]};
}
Point minus(const Point& a, const Point& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
double dot(const Point& a, const Point& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

double distance(const InnerEdge& edge, const Point& p) {
    double best = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i + 1 < edge.points.size(); ++i) {
        const Point side = minus(edge.points[i + 1], edge.points[i]), to = minus(p, edge.points[i]);
        const double len2 = dot(side, side);
        const double t = len2 > 0.0 ? std::clamp(dot(to, side) / len2, 0.0, 1.0) : 0.0;
        const Point off = {to[0] - t * side[0], to[1] - t * side[1], to[2] - t * side[2]};
        best = std::min(best, dot(off, off));
    }
    return std::sqrt(best);
}

// The exponent q of Williams' plate corner with free sides, opening symmetrically.
double exponent(double material_deg) {
    const double w = std::clamp(material_deg, 180.0, 360.0) * kPi / 180.0;
    double low = 0.5, high = 1.0;  // the sum below falls from positive to negative
    for (int i = 0; i < 60; ++i) {
        const double q = 0.5 * (low + high);
        (std::sin(q * w) + q * std::sin(w) > 0.0 ? low : high) = q;
    }
    return low;
}

}  // namespace

void to_json(json& out, const InnerEdge& edge) {
    out = {{"material_deg", edge.material_deg}, {"wall_mm", edge.wall_mm}, {"on_mm", edge.on_mm},
           {"points", edge.points}};
}

void from_json(const json& in, InnerEdge& edge) {
    in.at("material_deg").get_to(edge.material_deg);
    in.at("wall_mm").get_to(edge.wall_mm);
    in.at("on_mm").get_to(edge.on_mm);
    in.at("points").get_to(edge.points);
}

double inner_corner_rise(double material_deg) {
    return std::exp2(1.0 - exponent(material_deg)) - 1.0;
}

std::vector<InnerEdge> sharp_inner_edges(const TopoDS_Shape& shape, double element_mm) {
    std::vector<InnerEdge> out;
    if (shape.IsNull() || !(element_mm > 0.0)) return out;
    TopTools_IndexedMapOfShape solids;
    TopExp::MapShapes(shape, TopAbs_SOLID, solids);
    for (int s = 1; s <= solids.Extent(); ++s) {
        const TopoDS_Shape& solid = solids.FindKey(s);
        try {
            const json found =
                geom::edge_analysis(solid, {{"min_dihedral_dev_deg", kSharpTurnDeg}});
            TopTools_IndexedMapOfShape edges;
            TopExp::MapShapes(solid, TopAbs_EDGE, edges);
            double wall = -1.0;
            for (const json& row : found["edges"]) {
                if (row["kind"] != "concave") continue;
                if (wall < 0.0) {
                    GProp_GProps volume, surface;
                    BRepGProp::VolumeProperties(solid, volume);
                    BRepGProp::SurfaceProperties(solid, surface);
                    wall = surface.Mass() > 0.0 ? 2.0 * std::abs(volume.Mass()) / surface.Mass() : 0.0;
                }
                InnerEdge edge;
                edge.material_deg = row["dihedral_deg"].get<double>();
                edge.wall_mm = wall;
                edge.on_mm = 0.05 * element_mm;
                const BRepAdaptor_Curve curve(TopoDS::Edge(edges.FindKey(row["edge_id"].get<int>())));
                const GCPnts_TangentialDeflection line(curve, 0.5, 0.02 * element_mm, 2);
                for (int i = 1; i <= line.NbPoints(); ++i) {
                    const gp_Pnt p = line.Value(i);
                    edge.points.push_back({p.X(), p.Y(), p.Z()});
                }
                if (edge.points.size() > 1) out.push_back(std::move(edge));
            }
        } catch (const Standard_Failure&) {
            // An edge the kernel cannot read is not reported.
        }
    }
    return out;
}

InnerCornerZone inner_corner_zone(const std::vector<InnerEdge>& edges,
                                  const std::vector<double>& points, const std::vector<int>& tets,
                                  int nodes_per_elem, const std::vector<double>& von_mises) {
    InnerCornerZone zone;
    const std::size_t n = points.size() / 3;
    if (edges.empty() || n == 0 || nodes_per_elem < 4 || von_mises.size() != n) return zone;
    std::vector<int> near(n, -1);  // the closest inner edge within its reach
    zone.off_mm.assign(n, std::numeric_limits<double>::infinity());
    std::vector<std::size_t> by_x(n);
    std::iota(by_x.begin(), by_x.end(), std::size_t{0});
    std::sort(by_x.begin(), by_x.end(),
              [&](std::size_t a, std::size_t b) { return points[3 * a] < points[3 * b]; });
    for (std::size_t e = 0; e < edges.size(); ++e) {
        const InnerEdge& edge = edges[e];
        if (edge.points.size() < 2) continue;
        const double reach = std::max(kZoneOfWall * edge.wall_mm, edge.on_mm);
        Point low = edge.points.front(), high = low;
        for (const Point& p : edge.points)
            for (std::size_t c = 0; c < 3; ++c) {
                low[c] = std::min(low[c], p[c]);
                high[c] = std::max(high[c], p[c]);
            }
        auto it = std::lower_bound(by_x.begin(), by_x.end(), low[0] - reach,
                                   [&](std::size_t i, double x) { return points[3 * i] < x; });
        for (; it != by_x.end() && points[3 * *it] <= high[0] + reach; ++it) {
            const Point p = node(points, *it);
            if (p[1] < low[1] - reach || p[1] > high[1] + reach || p[2] < low[2] - reach ||
                p[2] > high[2] + reach)
                continue;
            const double off = distance(edge, p);
            if (off > reach || off >= zone.off_mm[*it]) continue;
            zone.off_mm[*it] = off;
            near[*it] = static_cast<int>(e);
        }
    }

    const auto stride = static_cast<std::size_t>(nodes_per_elem);
    const auto at = [&](std::size_t t, std::size_t j) { return static_cast<std::size_t>(tets[t + j]); };
    std::vector<std::vector<std::size_t>> tets_at(n);  // only for nodes near an edge
    zone.edge.assign(n, -1);
    std::priority_queue<std::pair<double, std::size_t>> open;  // lowest stress on the way, node
    for (std::size_t t = 0; t + stride <= tets.size(); t += stride)
        for (std::size_t j = 0; j < stride; ++j) {
            const std::size_t from = at(t, j);
            if (near[from] < 0) continue;
            tets_at[from].push_back(t);
            if (zone.off_mm[from] > edges[static_cast<std::size_t>(near[from])].on_mm) continue;
            for (std::size_t k = 0; k < stride; ++k) {
                const std::size_t to = at(t, k);
                if (zone.edge[to] >= 0) continue;
                zone.edge[to] = near[from];
                if (near[to] < 0)
                    zone.off_mm[to] =
                        distance(edges[static_cast<std::size_t>(near[from])], node(points, to));
                open.emplace(von_mises[to], to);
            }
        }
    if (open.empty()) return {};
    // The way with the highest low point comes first, so a node is judged by its best way once.
    while (!open.empty()) {
        const auto [lowest, from] = open.top();
        open.pop();
        for (const std::size_t t : tets_at[from])
            for (std::size_t k = 0; k < stride; ++k) {
                const std::size_t to = at(t, k);
                if (near[to] < 0 || zone.edge[to] >= 0 || von_mises[to] > (1.0 + kLead) * lowest)
                    continue;
                zone.edge[to] = near[to];
                open.emplace(std::min(lowest, von_mises[to]), to);
            }
    }
    return zone;
}

std::string mark_inner_corner(json& summary, const InnerCornerZone& zone,
                              const std::vector<InnerEdge>& edges,
                              const std::vector<double>& points,
                              const std::vector<SummaryExtreme>& extremes) {
    if (zone.edge.empty()) return {};
    std::vector<std::uint8_t> in(zone.edge.size());
    for (std::size_t i = 0; i < in.size(); ++i) in[i] = zone.edge[i] >= 0;
    const auto is_stress = [](const std::string& key) {
        return key.size() > 4 && key.compare(key.size() - 4, 4, "_mpa") == 0;
    };
    const auto size_of = [&](const char* key) {
        const auto found = summary.find(key);
        return found != summary.end() && found->is_number() ? std::abs(found->get<double>()) : 0.0;
    };
    std::vector<SummaryExtreme> follow_the_mesh;
    for (SummaryExtreme x : extremes) {
        if (std::string(x.key) == "max_disp_mm") continue;  // finite at such an edge
        x.slack = kLead * std::max(size_of(x.key), is_stress(x.key) ? size_of("max_von_mises_mpa") : 0.0);
        follow_the_mesh.push_back(x);
    }
    const MarkedExtremes marked = mark_extremes(
        summary, "inner_corner", in, points, follow_the_mesh,
        [](const std::string& spot) {
            return "Lies at a sharp inner corner near " + spot +
                   ", where the exact stress has no limit, so it follows the mesh.";
        });
    if (marked.first_key.empty()) return {};
    const int e = zone.edge[marked.first_node];
    double away = 0.0;  // how far from that edge the values "elsewhere" start
    for (std::size_t i = 0; i < in.size(); ++i)
        if (zone.edge[i] == e) away = std::max(away, zone.off_mm[i]);
    const double angle = edges[static_cast<std::size_t>(e)].material_deg;
    const double rise = 100.0 * inner_corner_rise(angle);
    json& block = summary["inner_corner"];
    block["material_angle_deg"] = std::round(angle * 10.0) / 10.0;
    block["rise_per_halving_pct"] = std::round(rise * 10.0) / 10.0;
    block["left_out_mm"] = std::round(away * 1e4) / 1e4;
    summary["peak_stress_converges"] = false;
    const std::string& key = marked.first_key;
    const std::string what = key == "max_von_mises_mpa"          ? "peak stress"
                             : key == "max_principal_mpa"        ? "highest tension"
                             : key == "max_abs_principal_mpa"    ? "highest tension or compression"
                             : key == "max_tresca_mpa"           ? "highest Tresca stress"
                                                                 : "highest value of " + key;
    std::string text = "inner_corner_peak: the " + what +
                       " lies at a sharp inner corner. The exact stress there has no limit: ";
    char part[240];
    std::snprintf(part, sizeof part,
                  "every halving of the element size raises it by up to %.0f %%, and it gives no real "
                  "safety factor.",
                  rise);
    text += part;
    if (const json rest = block["elsewhere"].value(key, json()); rest.is_number()) {
        std::snprintf(part, sizeof part, " In the rest of the part it is %.4g%s.", rest.get<double>(),
                      is_stress(key) ? " MPa" : "");
        text += part;
    }
    return text + " A brittle part, or one under a changing load, cracks at such a corner first. To judge "
                  "the corner, give it its real radius and solve again.";
}

}  // namespace chudware::sim

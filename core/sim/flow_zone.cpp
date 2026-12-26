#include "sim/flow_zone.h"

#include <map>
#include <set>

#include "sim/stress_field.h"

namespace chudware::sim {
namespace {

constexpr double kWorkShare = 0.95;  // of the work: what is left is spread thin over a large volume
constexpr double kThinShare = 0.1;   // of the open surface, so that a corner does not count as a thin wall
constexpr int kFaces[4][4] = {{0, 1, 2, 3}, {0, 1, 3, 2}, {0, 2, 3, 1}, {1, 2, 3, 0}};

}  // namespace

FlowZone flow_zone(const std::vector<double>& points, const std::vector<int>& tets, const std::vector<double>& power) {
    using Eigen::Vector3d;
    FlowZone zone;
    double total = 0.0;
    for (const double p : power) total += p;
    if (!(total > 0.0)) return zone;
    std::vector<std::size_t> order(power.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return power[a] > power[b]; });
    std::size_t count = 0;
    for (double sum = 0.0; count < order.size() && sum < kWorkShare * total; ++count) sum += power[order[count]];
    order.resize(count);

    const std::vector<double> none;
    StressField part(points, tets, {&none, &none, &none, &none, &none, &none});
    // Every face of the part's surface has one element.
    std::map<std::array<int, 3>, int> uses;
    const auto key = [&](std::size_t e, const int* f) {
        std::array<int, 3> k{part.node(e, f[0]), part.node(e, f[1]), part.node(e, f[2])};
        std::sort(k.begin(), k.end());
        return k;
    };
    for (std::size_t e = 0; e < tets.size() / 10; ++e)
        for (const auto& f : kFaces) ++uses[key(e, f)];

    std::set<int> nodes;
    Vector3d low = part.at(part.node(order[0], 0)), high = low;
    double sides = 0.0;
    for (const std::size_t e : order) {
        for (int c = 0; c < 10; ++c) nodes.insert(part.node(e, c));
        for (const auto& m : kTetMiddle) sides += (part.at(part.node(e, m[0])) - part.at(part.node(e, m[1]))).norm();
        const Vector3d a = part.at(part.node(e, 0));
        zone.volume_mm3 += std::abs((part.at(part.node(e, 1)) - a).cross(part.at(part.node(e, 2)) - a)
                                        .dot(part.at(part.node(e, 3)) - a)) / 6.0;
    }
    zone.size_mm = sides / (6.0 * static_cast<double>(order.size()));
    for (const int n : nodes) {
        const Vector3d p = part.at(n);
        low = low.cwiseMin(p), high = high.cwiseMax(p);
        zone.points.insert(zone.points.end(), p.data(), p.data() + 3);
    }

    // How far it is from each open face to the other side.
    const double probe = 0.25 * zone.size_mm, most = 12.0 * zone.size_mm;
    const Vector3d room = Vector3d::Constant(most);
    part.open(low - room, high + room);
    std::vector<std::pair<double, double>> walls;  // thickness, area
    double open = 0.0;
    for (const std::size_t e : order)
        for (const auto& f : kFaces) {
            if (uses[key(e, f)] != 1) continue;
            const Vector3d a = part.at(part.node(e, f[0])), b = part.at(part.node(e, f[1])), c = part.at(part.node(e, f[2]));
            Vector3d n = (b - a).cross(c - a);
            const double area = 0.5 * n.norm();
            n.normalize();
            if (n.dot(part.at(part.node(e, f[3])) - a) < 0.0) n = -n;
            const Vector3d start = (a + b + c) / 3.0;
            double in = probe;
            while (in < most && part.inside(start + (in + probe) * n)) in += probe;
            double out = in + probe;
            for (int half = 0; half < 6; ++half) {
                const double middle = 0.5 * (in + out);
                (part.inside(start + middle * n) ? in : out) = middle;
            }
            walls.push_back({in, area});
            open += area;
        }
    std::sort(walls.begin(), walls.end());
    double sum = 0.0;
    for (const auto& [wall, area] : walls) {
        zone.wall_mm = wall;
        if ((sum += area) >= kThinShare * open) break;
    }
    return zone;
}

}  // namespace chudware::sim

// The place on a meshed part that is nearest to a given point, and how its nodes give a value there.
#pragma once

#include <Eigen/Dense>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

namespace chudware::sim {

struct PartPlace {
    double away_mm = std::numeric_limits<double>::infinity();  // from the given point
    Eigen::Vector3d at = Eigen::Vector3d::Zero();
    int node = -1;                                 // of the element there, the one nearest to the point
    std::vector<std::pair<int, double>> weights;  // node, share: a value at the place is the sum over these. The shares add up to 1
};

// Shares of the corners a, b and c in the point of their triangle that is nearest to p (Ericson, Real-Time Collision Detection, 5.1.5).
inline std::array<double, 3> nearest_on_triangle(const Eigen::Vector3d& p, const Eigen::Vector3d& a, const Eigen::Vector3d& b,
                                                 const Eigen::Vector3d& c) {
    const Eigen::Vector3d ab = b - a, ac = c - a, ap = p - a, bp = p - b, cp = p - c;
    const double d1 = ab.dot(ap), d2 = ac.dot(ap), d3 = ab.dot(bp), d4 = ac.dot(bp), d5 = ab.dot(cp), d6 = ac.dot(cp);
    if (d1 <= 0.0 && d2 <= 0.0) return {1.0, 0.0, 0.0};
    if (d3 >= 0.0 && d4 <= d3) return {0.0, 1.0, 0.0};
    if (d6 >= 0.0 && d5 <= d6) return {0.0, 0.0, 1.0};
    const double vc = d1 * d4 - d3 * d2, vb = d5 * d2 - d1 * d6, va = d3 * d6 - d5 * d4;
    if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) return {1.0 - d1 / (d1 - d3), d1 / (d1 - d3), 0.0};
    if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) return {1.0 - d2 / (d2 - d6), 0.0, d2 / (d2 - d6)};
    if (va <= 0.0 && d4 - d3 >= 0.0 && d5 - d6 >= 0.0) {
        const double w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        return {0.0, 1.0 - w, w};
    }
    const double sum = va + vb + vc;
    return {va / sum, vb / sum, vc / sum};
}

inline PartPlace place_on_part(const std::vector<double>& points, const std::vector<int>& tets, int nodes_per_elem, const Eigen::Vector3d& p) {
    const auto node = [&](int i) { return Eigen::Vector3d(Eigen::Vector3d::Map(&points[3 * static_cast<std::size_t>(i)])); };
    double least = std::numeric_limits<double>::infinity();
    std::size_t found = tets.size();
    std::array<double, 4> share{};
    const auto keep = [&](std::size_t e, const std::array<double, 4>& at, double away) {
        if (away < least) least = away, found = e, share = at;
    };
    for (std::size_t e = 0; e + static_cast<std::size_t>(nodes_per_elem) <= tets.size() && least > 0.0; e += static_cast<std::size_t>(nodes_per_elem)) {
        const std::array<Eigen::Vector3d, 4> x = {node(tets[e]), node(tets[e + 1]), node(tets[e + 2]), node(tets[e + 3])};
        double reach = 0.0;
        for (int k = 1; k < 4; ++k) reach = std::max(reach, (x[k] - x[0]).norm());
        if ((x[0] - p).norm() - reach >= least) continue;
        Eigen::Matrix3d sides;
        sides << x[1] - x[0], x[2] - x[0], x[3] - x[0];
        const Eigen::Vector3d inside = sides.inverse() * (p - x[0]);
        if (inside.allFinite() && inside.minCoeff() >= 0.0 && inside.sum() <= 1.0) {
            keep(e, {1.0 - inside.sum(), inside[0], inside[1], inside[2]}, 0.0);
            continue;
        }
        for (int left_out = 0; left_out < 4; ++left_out) {
            const int a = (left_out + 1) % 4, b = (left_out + 2) % 4, c = (left_out + 3) % 4;
            const auto near_by = nearest_on_triangle(p, x[a], x[b], x[c]);
            std::array<double, 4> at{};
            at[a] = near_by[0], at[b] = near_by[1], at[c] = near_by[2];
            keep(e, at, (near_by[0] * x[a] + near_by[1] * x[b] + near_by[2] * x[c] - p).norm());
        }
    }
    PartPlace out;
    if (found >= tets.size()) return out;
    const auto add = [&](int k, double weight) {
        const int n = tets[found + static_cast<std::size_t>(k)];
        if (out.node < 0 || (node(n) - p).norm() < (node(out.node) - p).norm()) out.node = n;
        if (std::abs(weight) > 1e-12) out.weights.push_back({n, weight}), out.at += weight * node(n);
    };
    constexpr int mids[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
    for (int k = 0; k < 4; ++k) add(k, nodes_per_elem == 10 ? share[k] * (2.0 * share[k] - 1.0) : share[k]);
    if (nodes_per_elem == 10)
        for (int k = 0; k < 6; ++k) add(4 + k, 4.0 * share[mids[k][0]] * share[mids[k][1]]);
    out.away_mm = (out.at - p).norm();
    return out;
}

}  // namespace chudware::sim

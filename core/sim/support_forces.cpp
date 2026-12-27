#include "sim/support_forces.h"

#include <Eigen/Geometry>
#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <map>
#include <numeric>

namespace chudware::sim {
namespace {

using nlohmann::json;
constexpr double kPi = 3.14159265358979323846;

template <typename Vector>
json three(const Vector& v) {
    return {six_digits(v(0)), six_digits(v(1)), six_digits(v(2))};
}

json place(const HeldPlace& p) { return {{"fixture", p.fixture}, {"at_mm", three(p.at)}}; }

}  // namespace

std::vector<HeldPlace> held_places(const std::vector<double>& points, const std::vector<int>& tets, int nodes_per_elem,
                                   const std::vector<std::vector<int>>& fixtures) {
    const std::size_t n = points.size() / 3;
    std::vector<int> owner(n, -1), root(n);
    std::iota(root.begin(), root.end(), 0);
    for (std::size_t f = 0; f < fixtures.size(); ++f)
        for (const int node : fixtures[f])
            if (owner[static_cast<std::size_t>(node)] < 0) owner[static_cast<std::size_t>(node)] = static_cast<int>(f);
    const auto top = [&](int i) {
        while (root[static_cast<std::size_t>(i)] != i) i = root[static_cast<std::size_t>(i)] = root[static_cast<std::size_t>(root[static_cast<std::size_t>(i)])];
        return i;
    };
    const auto at = [&](int node) { return Eigen::Vector3d(Eigen::Vector3d::Map(&points[3 * static_cast<std::size_t>(node)])); };
    // Along the edges of the elements. An edge between two holes has a middle node that is not held.
    static constexpr int kTet[6][3] = {{0, 1, 4}, {1, 2, 5}, {0, 2, 6}, {0, 3, 7}, {2, 3, 8}, {1, 3, 9}};
    static constexpr int kHex[12][2] = {{0, 1}, {1, 2}, {2, 3}, {3, 0}, {4, 5}, {5, 6}, {6, 7}, {7, 4}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
    static constexpr int kFace[4][3] = {{0, 1, 2}, {0, 1, 3}, {1, 2, 3}, {0, 2, 3}};
    std::map<std::array<int, 3>, int> faces;  // held in all corners, and how many elements have it
    const auto join = [&](int a, int b) {
        if (owner[static_cast<std::size_t>(a)] >= 0 && owner[static_cast<std::size_t>(a)] == owner[static_cast<std::size_t>(b)]) root[static_cast<std::size_t>(top(a))] = top(b);
    };
    for (std::size_t e = 0; e + static_cast<std::size_t>(nodes_per_elem) <= tets.size(); e += static_cast<std::size_t>(nodes_per_elem)) {
        const int* t = &tets[e];
        if (std::all_of(t, t + nodes_per_elem, [&](int node) { return owner[static_cast<std::size_t>(node)] < 0; })) continue;
        if (nodes_per_elem == 8) {
            for (const auto& edge : kHex) join(t[edge[0]], t[edge[1]]);
            continue;
        }
        for (const auto& edge : kTet) {
            if (nodes_per_elem != 10) join(t[edge[0]], t[edge[1]]);
            else join(t[edge[0]], t[edge[2]]), join(t[edge[2]], t[edge[1]]);
        }
        for (const auto& face : kFace) {
            std::array<int, 3> f{t[face[0]], t[face[1]], t[face[2]]};
            if (std::any_of(f.begin(), f.end(), [&](int node) { return owner[static_cast<std::size_t>(node)] < 0; })) continue;
            std::sort(f.begin(), f.end());
            ++faces[f];
        }
    }
    std::map<std::pair<int, int>, std::size_t> found;
    std::vector<HeldPlace> out;
    std::vector<double> area;
    for (std::size_t i = 0; i < n; ++i) {
        if (owner[i] < 0) continue;
        const auto [it, added] = found.try_emplace({owner[i], top(static_cast<int>(i))}, out.size());
        if (added) out.push_back({owner[i], {}, Eigen::Vector3d::Zero()}), area.push_back(0.0);
        out[it->second].nodes.push_back(static_cast<int>(i));
    }
    for (const auto& [face, count] : faces) {
        const auto it = found.find({owner[static_cast<std::size_t>(face[0])], top(face[0])});
        if (count != 1 || top(face[1]) != top(face[0]) || top(face[2]) != top(face[0]) || it == found.end()) continue;
        const Eigen::Vector3d a = at(face[0]), b = at(face[1]), c = at(face[2]);
        const double size = (b - a).cross(c - a).norm();
        out[it->second].at += size * (a + b + c) / 3.0;
        area[it->second] += size;
    }
    for (std::size_t p = 0; p < out.size(); ++p) {
        if (area[p] > 0.0) {
            out[p].at /= area[p];
            continue;
        }
        out[p].at.setZero();
        for (const int node : out[p].nodes) out[p].at += at(node) / static_cast<double>(out[p].nodes.size());
    }
    std::stable_sort(out.begin(), out.end(), [](const HeldPlace& a, const HeldPlace& b) { return a.fixture < b.fixture; });
    return out;
}

Eigen::MatrixXd held_loads(const std::vector<double>& points, const std::vector<HeldPlace>& places,
                           const std::vector<int>& dofs, const Eigen::MatrixXd& forces) {
    std::vector<int> place_of(points.size() / 3, -1);
    for (std::size_t p = 0; p < places.size(); ++p)
        for (const int node : places[p].nodes) place_of[static_cast<std::size_t>(node)] = static_cast<int>(p);
    Eigen::MatrixXd out = Eigen::MatrixXd::Zero(6 * static_cast<Eigen::Index>(places.size()), forces.cols());
    for (std::size_t i = 0; i < dofs.size(); ++i) {
        const int node = dofs[i] / 3, axis = dofs[i] % 3, p = place_of[static_cast<std::size_t>(node)];
        if (p < 0) continue;
        const auto force = forces.row(static_cast<Eigen::Index>(i));
        out.row(6 * p + axis) += force;
        const Eigen::Vector3d arm = Eigen::Vector3d::Map(&points[3 * static_cast<std::size_t>(node)]) - places[static_cast<std::size_t>(p)].at;
        const Eigen::Vector3d turns = arm.cross(Eigen::Vector3d::Unit(axis));
        for (int k = 0; k < 3; ++k) out.row(6 * p + 3 + k) += turns(k) * force;
    }
    return out;
}

json supports_at_rest(const std::vector<HeldPlace>& places, const Eigen::MatrixXd& loads) {
    json out = json::array();
    for (std::size_t p = 0; p < places.size(); ++p) {
        const Eigen::Matrix<double, 6, 1> load = loads.block<6, 1>(6 * static_cast<Eigen::Index>(p), 0);
        json row = place(places[p]);
        row["force_n"] = three(load.head<3>());
        row["moment_nmm"] = three(load.tail<3>());
        row["max_force_n"] = six_digits(load.head<3>().norm());
        row["max_moment_nmm"] = six_digits(load.tail<3>().norm());
        out.push_back(std::move(row));
    }
    return out;
}

json supports_while_shaken(const HeldWhileShaken& held, const ShakenStress& r, Shaking kind, double sigmas) {
    const Eigen::VectorXd steady = held.steady.size() ? held.steady : Eigen::VectorXd(Eigen::VectorXd::Zero(held.terms.rows()));
    const Eigen::MatrixXcd parts = held.terms * r.waves;
    const Eigen::VectorXd each = steady.cwiseAbs() + largest_swing(parts, kind, sigmas);
    json out = json::array();
    for (std::size_t p = 0; p < held.places.size(); ++p) {
        const Eigen::Index at = 6 * static_cast<Eigen::Index>(p);
        json row = place(held.places[p]);
        row["force_n"] = three(each.segment<3>(at));
        row["moment_nmm"] = three(each.segment<3>(at + 3));
        double most[2] = {0.0, 0.0}, hz = 0.0;
        for (int m = 0; m < 2; ++m) {
            const Eigen::Vector3d rest = steady.segment<3>(at + 3 * m);
            const Eigen::MatrixXcd own = parts.middleRows(at + 3 * m, 3);
            if (kind != Shaking::Sine) {
                most[m] = rest.norm() + (kind == Shaking::Random ? sigmas * own.norm() : own.colwise().norm().sum());
                continue;
            }
            constexpr int kMoments = 72;
            const double short_of = 1.0 / std::cos(kPi / kMoments);  // the most that a swing is missed by between two of them
            for (Eigen::Index w = 0; w < own.cols(); ++w)
                for (int i = 0; i < kMoments; ++i) {
                    const double now = (rest + (own.col(w) * std::polar(short_of, 2.0 * kPi * i / kMoments)).real()).norm();
                    if (now <= most[m]) continue;
                    most[m] = now;
                    if (m == 0) hz = r.waves_hz[static_cast<std::size_t>(w)];
                }
        }
        row["max_force_n"] = six_digits(most[0]);
        row["max_moment_nmm"] = six_digits(most[1]);
        if (kind == Shaking::Sine) row["max_force_hz"] = six_digits(hz);
        if (held.steady.size()) row["steady_force_n"] = three(steady.segment<3>(at)), row["steady_moment_nmm"] = three(steady.segment<3>(at + 3));
        out.push_back(std::move(row));
    }
    return out;
}

}  // namespace chudware::sim

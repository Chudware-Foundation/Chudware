// Reads the averaged stress of ten-node tets at any point of a part.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>
#include <unordered_map>
#include <utility>
#include <vector>

#include <Eigen/Dense>

namespace chudware::sim {

using StressTensor = Eigen::Matrix<double, 6, 1>;  // xx, yy, zz, xy, yz, xz

// The largest pull in any direction, at least 0 and at most the von Mises stress, as in a fatigue study (mean_tension).
inline double tension_of(const StressTensor& s, double von_mises) {
    Eigen::Matrix3d m;
    m << s[0], s[3], s[5], s[3], s[1], s[4], s[5], s[4], s[2];
    const double pull = Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d>(m, Eigen::EigenvaluesOnly).eigenvalues()(2);
    return std::clamp(pull, 0.0, von_mises);
}

inline constexpr int kTetMiddle[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
// Straight elements cut the arc of a curved wall, so a line along that wall runs just outside them.
inline constexpr double kOutsideElement = -0.15;

using NodeShares = std::vector<std::pair<int, double>>;

inline int tree_root(std::vector<int>& parent, int i) {
    while (parent[static_cast<std::size_t>(i)] != i)
        i = parent[static_cast<std::size_t>(i)] = parent[static_cast<std::size_t>(parent[static_cast<std::size_t>(i)])];
    return i;
}

class StressField {
public:
    StressField(const std::vector<double>& points, const std::vector<int>& tets,
          const std::array<const std::vector<double>*, 6>& stress)
        : points_(points), tets_(tets), stress_(stress), body_(points.size() / 3) {
        std::iota(body_.begin(), body_.end(), 0);
        for (std::size_t e = 0; e < tets.size() / 10; ++e)
            for (int c = 1; c < 4; ++c)
                body_[static_cast<std::size_t>(tree_root(body_, node(e, c)))] = tree_root(body_, node(e, 0));
    }

    int node(std::size_t e, int c) const { return tets_[e * 10 + static_cast<std::size_t>(c)]; }
    Eigen::Vector3d at(int n) const { return Eigen::Map<const Eigen::Vector3d>(&points_[static_cast<std::size_t>(n) * 3]); }

    int part(int n) { return tree_root(body_, n); }

    // Sorts the elements that reach into the box into cells.
    void open(const Eigen::Vector3d& low, const Eigen::Vector3d& high) {
        cells_.clear();
        std::vector<std::size_t> inside;
        double mean = 0.0, largest = 0.0;
        for (std::size_t e = 0; e < tets_.size() / 10; ++e) {
            const auto [a, b] = box(e);
            if ((a.array() > high.array()).any() || (b.array() < low.array()).any()) continue;
            inside.push_back(e);
            const double size = (b - a).maxCoeff();
            mean += size;
            largest = std::max(largest, size);
        }
        if (inside.empty()) return;
        cell_ = std::max(mean / static_cast<double>(inside.size()), largest / 8.0);
        for (const std::size_t e : inside) {
            const auto [a, b] = box(e);
            const auto i = cell(a), j = cell(b);
            for (auto x = i[0]; x <= j[0]; ++x)
                for (auto y = i[1]; y <= j[1]; ++y)
                    for (auto z = i[2]; z <= j[2]; ++z) cells_[{x, y, z}].push_back(e);
        }
    }

    // The stress at a point of the body that node `of` belongs to. False outside that body.
    bool read(const Eigen::Vector3d& p, int of, StressTensor& out) {
        NodeShares shares;
        if (!read(p, of, shares)) return false;
        out.setZero();
        for (const auto& [n, share] : shares)
            for (int k = 0; k < 6; ++k) out[k] += share * (*stress_[static_cast<std::size_t>(k)])[static_cast<std::size_t>(n)];
        return true;
    }

    // The nodes whose stress it is made of, for any stress on this mesh.
    bool read(const Eigen::Vector3d& p, int of, NodeShares& out) {
        const auto found = cells_.find(cell(p));
        if (found == cells_.end()) return false;
        const int body = tree_root(body_, of);
        double best = kOutsideElement;
        std::size_t element = 0;
        Eigen::Vector4d l = Eigen::Vector4d::Zero();
        for (const std::size_t e : found->second) {
            if (tree_root(body_, node(e, 0)) != body) continue;
            const Eigen::Vector3d a = at(node(e, 0));
            Eigen::Matrix3d m;
            for (int c = 1; c < 4; ++c) m.col(c - 1) = at(node(e, c)) - a;
            const Eigen::Vector3d x = m.inverse() * (p - a);
            const Eigen::Vector4d here(1.0 - x.sum(), x[0], x[1], x[2]);
            if (!(here.minCoeff() > best)) continue;
            best = here.minCoeff();
            element = e;
            l = here;
        }
        if (!(best > kOutsideElement)) return false;
        out.clear();
        for (int c = 0; c < 4; ++c) out.push_back({node(element, c), l[c] * (2.0 * l[c] - 1.0)});
        for (int m = 0; m < 6; ++m) out.push_back({node(element, 4 + m), 4.0 * l[kTetMiddle[m][0]] * l[kTetMiddle[m][1]]});
        return true;
    }

    // Whether a point lies in any part.
    bool inside(const Eigen::Vector3d& p) const {
        const auto found = cells_.find(cell(p));
        if (found == cells_.end()) return false;
        for (const std::size_t e : found->second) {
            const Eigen::Vector3d a = at(node(e, 0));
            Eigen::Matrix3d m;
            for (int c = 1; c < 4; ++c) m.col(c - 1) = at(node(e, c)) - a;
            const Eigen::Vector3d x = m.inverse() * (p - a);
            if (std::min({x[0], x[1], x[2], 1.0 - x.sum()}) > -1e-6) return true;
        }
        return false;
    }

private:
    using Cell = std::array<long long, 3>;
    struct Hash {
        std::size_t operator()(const Cell& c) const {
            return static_cast<std::size_t>(c[0] * 73856093LL ^ c[1] * 19349663LL ^ c[2] * 83492791LL);
        }
    };

    Cell cell(const Eigen::Vector3d& p) const {
        return {static_cast<long long>(std::floor(p[0] / cell_)), static_cast<long long>(std::floor(p[1] / cell_)),
                static_cast<long long>(std::floor(p[2] / cell_))};
    }
    std::pair<Eigen::Vector3d, Eigen::Vector3d> box(std::size_t e) const {
        Eigen::Vector3d a = at(node(e, 0)), b = a;
        for (int c = 1; c < 4; ++c) {
            a = a.cwiseMin(at(node(e, c)));
            b = b.cwiseMax(at(node(e, c)));
        }
        const Eigen::Vector3d room = Eigen::Vector3d::Constant(-kOutsideElement * (b - a).maxCoeff());  // for points just outside
        return {a - room, b + room};
    }

    const std::vector<double>& points_;
    const std::vector<int>& tets_;
    const std::array<const std::vector<double>*, 6> stress_;
    std::vector<int> body_;
    double cell_ = 1.0;
    std::unordered_map<Cell, std::vector<std::size_t>, Hash> cells_;
};

}  // namespace chudware::sim

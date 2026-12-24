// A point tied to a face by an area-weighted average (the "RBE3" coupling FE codes use for
// remote forces and attached masses). The face stays free to deform: the point follows its
// mean translation and rotation. Shared by remote static loads (fea_run.cpp) and attached
// modal masses (fea_modal.cpp) so the two cannot disagree.
#pragma once

#include <Eigen/Dense>
#include <cmath>
#include <cstddef>
#include <optional>
#include <vector>

namespace chudware::sim {

struct RemotePoint {
    std::vector<int> nodes;
    std::vector<double> share;  // sums to 1
    Eigen::Vector3d centroid = Eigen::Vector3d::Zero();
    Eigen::Matrix3d inverse_inertia = Eigen::Matrix3d::Zero();  // of the shares about centroid

    static Eigen::Matrix3d skew(const Eigen::Vector3d& v) {
        Eigen::Matrix3d m;
        m << 0, -v.z(), v.y(), v.z(), 0, -v.x(), -v.y(), v.x(), 0;
        return m;
    }

    // nullopt when the nodes lie on one line: they cannot carry a moment about it.
    static std::optional<RemotePoint> build(const std::vector<double>& points,
                                            const std::vector<int>& nodes,
                                            const std::vector<double>& weights,
                                            bool keep_negative = false) {
        RemotePoint rp;
        double total = 0.0;
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            if (!(weights[i] > 0.0) && !keep_negative) continue;  // flat tri6 corners carry no area
            rp.nodes.push_back(nodes[i]);
            rp.share.push_back(weights[i]);
            total += weights[i];
        }
        if (rp.nodes.size() < 3 || !std::isfinite(total)) return std::nullopt;
        for (std::size_t i = 0; i < rp.nodes.size(); ++i) {
            rp.share[i] /= total;
            rp.centroid += rp.share[i] * node(points, rp.nodes[i]);
        }
        Eigen::Matrix3d inertia = Eigen::Matrix3d::Zero();
        for (std::size_t i = 0; i < rp.nodes.size(); ++i) {
            const Eigen::Vector3d r = node(points, rp.nodes[i]) - rp.centroid;
            inertia += rp.share[i] * (r.squaredNorm() * Eigen::Matrix3d::Identity() -
                                      r * r.transpose());
        }
        const Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> eigen(inertia);
        const Eigen::Vector3d e = eigen.eigenvalues();
        if (!e.allFinite() || !(e(0) > 1e-9 * e(2))) return std::nullopt;
        rp.inverse_inertia = eigen.eigenvectors() * e.cwiseInverse().asDiagonal() *
                             eigen.eigenvectors().transpose();
        return rp;
    }

    // Nodal force of node i for a force and a moment (about the centroid) on the point.
    Eigen::Vector3d nodal_force(const std::vector<double>& points, std::size_t i,
                                const Eigen::Vector3d& force,
                                const Eigen::Vector3d& moment) const {
        const Eigen::Vector3d r = node(points, nodes[i]) - centroid;
        return share[i] * (force + (inverse_inertia * moment).cross(r));
    }

    // d(displacement of the point `at`) / d(displacement of node i).
    Eigen::Matrix3d follow(const std::vector<double>& points, std::size_t i,
                           const Eigen::Vector3d& at) const {
        const Eigen::Vector3d r = node(points, nodes[i]) - centroid;
        return share[i] * (Eigen::Matrix3d::Identity() -
                           skew(at - centroid) * inverse_inertia * skew(r));
    }

    static Eigen::Vector3d node(const std::vector<double>& points, int id) {
        const std::size_t at = static_cast<std::size_t>(id) * 3;
        return {points[at], points[at + 1], points[at + 2]};
    }
};

}  // namespace chudware::sim

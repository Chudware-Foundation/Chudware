// A point tied to a face by an area-weighted average (the "RBE3" coupling FE codes use for
// remote forces and attached masses). The face stays free to deform: the point follows its
// mean translation and rotation. Shared by remote static loads (fea_run.cpp) and attached
// modal masses (fea_modal.cpp) so the two cannot disagree.
#pragma once

#include <Eigen/Dense>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <utility>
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

    // d(turn of the patch about x, y and z) / d(displacement of node i).
    Eigen::Matrix3d turns(const std::vector<double>& points, std::size_t i) const {
        return share[i] * inverse_inertia * skew(node(points, nodes[i]) - centroid);
    }

    // d(turn of the patch about the direction `about`) / d(displacement of node i).
    Eigen::Vector3d turn(const std::vector<double>& points, std::size_t i, const Eigen::Vector3d& about) const {
        return share[i] * (inverse_inertia * about).cross(node(points, nodes[i]) - centroid);
    }

    static Eigen::Vector3d node(const std::vector<double>& points, int id) {
        const std::size_t at = static_cast<std::size_t>(id) * 3;
        return {points[at], points[at + 1], points[at + 2]};
    }
};

// Spreads `most` nodes over a face (farthest point first) and gives each dropped node's area to the kept node nearest to it.
// To couple all nodes of a large face with each other would fill the factorization.
inline void even_sample(const std::vector<double>& points, std::vector<int>& nodes, std::vector<double>& area, std::size_t most) {
    if (nodes.size() <= most) return;
    std::vector<double> dist(nodes.size(), std::numeric_limits<double>::infinity());
    std::vector<std::size_t> nearest(nodes.size(), 0), kept;
    std::size_t next = 0;
    while (kept.size() < most) {
        const Eigen::Vector3d p = RemotePoint::node(points, nodes[next]);
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            const double r = (RemotePoint::node(points, nodes[i]) - p).squaredNorm();
            if (r < dist[i]) {
                dist[i] = r;
                nearest[i] = kept.size();
            }
        }
        kept.push_back(next);
        next = static_cast<std::size_t>(std::max_element(dist.begin(), dist.end()) - dist.begin());
    }
    std::vector<int> n;
    std::vector<double> a(kept.size(), 0.0);
    for (std::size_t k : kept) n.push_back(nodes[k]);
    for (std::size_t i = 0; i < nodes.size(); ++i) a[nearest[i]] += area[i];
    nodes = std::move(n);
    area = std::move(a);
}

// A force that keeps its direction and acts at a point off its face pushes further out of line as the face tilts.
// For the tilt t of the face, its work beyond the nodal forces is -1/2 t' stiffness t (SOLVER_VERIFICATION.md, P14).
struct LeverArm {
    RemotePoint tie;  // an even sample of the face: it has the same tilt, and couples few enough nodes to factor
    Eigen::Matrix3d stiffness = Eigen::Matrix3d::Zero();  // N mm

    static std::optional<LeverArm> build(const std::vector<double>& points, const RemotePoint& face,
                                         const Eigen::Vector3d& at, const Eigen::Vector3d& force) {
        const Eigen::Vector3d r = at - face.centroid;
        Eigen::Matrix3d spread = Eigen::Matrix3d::Zero();
        for (std::size_t i = 0; i < face.nodes.size(); ++i) {
            const Eigen::Vector3d x = RemotePoint::node(points, face.nodes[i]) - face.centroid;
            spread += face.share[i] * (x * x.transpose());
        }
        // The point moves by t x r + 1/2 t x (t x r). The mean rotation of the nodes, which carries the moment of
        // the force, reads 1/2 inverse_inertia (spread t) x t more than t.
        const Eigen::Matrix3d turn = spread * RemotePoint::skew(face.inverse_inertia * r.cross(force));
        LeverArm arm;
        arm.stiffness = r.dot(force) * Eigen::Matrix3d::Identity() -
                        0.5 * (force * r.transpose() + r * force.transpose() + turn + turn.transpose());
        if (!(arm.stiffness.norm() > 1e-12 * force.norm() * std::sqrt(spread.trace()))) return std::nullopt;
        std::vector<int> nodes = face.nodes;
        std::vector<double> shares = face.share;
        even_sample(points, nodes, shares, 250);
        auto tie = RemotePoint::build(points, nodes, shares);
        arm.tie = tie ? std::move(*tie) : face;
        return arm;
    }

    // add(node a, axis i, node b, axis j, value)
    template <class Add>
    void add_stiffness(const std::vector<double>& points, Add add) const {
        std::vector<Eigen::Matrix3d> tilt;
        for (std::size_t n = 0; n < tie.nodes.size(); ++n)
            tilt.push_back(tie.share[n] * tie.inverse_inertia *
                           RemotePoint::skew(RemotePoint::node(points, tie.nodes[n]) - tie.centroid));
        for (std::size_t a = 0; a < tilt.size(); ++a)
            for (std::size_t b = 0; b < tilt.size(); ++b) {
                const Eigen::Matrix3d block = tilt[a].transpose() * stiffness * tilt[b];
                for (int i = 0; i < 3; ++i)
                    for (int j = 0; j < 3; ++j) add(tie.nodes[a], i, tie.nodes[b], j, block(i, j));
            }
    }
};

}  // namespace chudware::sim

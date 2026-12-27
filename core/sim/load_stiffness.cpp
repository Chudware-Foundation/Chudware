#include "sim/load_stiffness.h"

#include "sim/fea_element.h"

#include <cmath>

namespace chudware::sim {

bool stress_stiffness(int npe, const Eigen::Vector3d* points, const Eigen::Matrix<double, 6, 6>& C,
                      const Eigen::Matrix<double, 30, 1>& u, const double* held_heat, Eigen::Matrix<double, 10, 10>& G) {
    G.setZero();
    for (int g = 0; g < (npe == 10 ? 4 : 1); ++g) {
        Eigen::Matrix<double, 6, 30> B;
        double weight = 0.0;
        if (!fea_element_gauss_b(npe, points, g, B, weight) || !std::isfinite(weight) || !(weight > 0.0)) return false;
        Eigen::Matrix<double, 6, 1> stress = C * (B * u);
        if (held_heat) stress.head<3>().array() -= fea_held_heat_at(held_heat, npe, g);
        if (!stress.allFinite()) return false;
        Eigen::Matrix3d S;
        S << stress(0), stress(3), stress(5),
             stress(3), stress(1), stress(4),
             stress(5), stress(4), stress(2);
        // All three normal and three shear stresses participate, including the nonuniform
        // stress near fixtures; never substitute an Euler proxy.
        Eigen::Matrix<double, 10, 3> gradients = Eigen::Matrix<double, 10, 3>::Zero();
        for (int j = 0; j < npe; ++j) gradients.row(j) << B(0, 3 * j), B(1, 3 * j + 1), B(2, 3 * j + 2);
        G.noalias() += weight * gradients * S * gradients.transpose();
    }
    return true;
}

// The force on node i is -p * integral(N_i x,r cross x,s), so moving node j by u changes it by
// -p * integral(N_i (N_j,r u cross x,s + N_j,s x,r cross u)). The part that is left out acts only at
// the rim of the loaded surface, where the pressure ends: it does no work on a closed surface or
// where the rim is held.
Eigen::Matrix<double, 18, 18> pressure_stiffness(const FeaPressureFacet& facet,
                                                 const std::vector<double>& points) {
    const auto cross = [](const Eigen::Vector3d& v) {
        Eigen::Matrix3d m;
        m << 0, -v.z(), v.y(), v.z(), 0, -v.x(), -v.y(), v.x(), 0;
        return m;
    };
    // Six points, exact to degree 4, the degree of N_i N_j,r x,s on a curved face.
    constexpr double a = 0.445948490915965, b = 0.091576213509771;
    constexpr double wa = 0.5 * 0.223381589678011, wb = 0.5 * 0.109951743655322;
    constexpr double rule[6][3] = {{a, a, wa}, {1 - 2 * a, a, wa}, {a, 1 - 2 * a, wa},
                                   {b, b, wb}, {1 - 2 * b, b, wb}, {b, 1 - 2 * b, wb}};
    Eigen::Matrix<double, 18, 18> change = Eigen::Matrix<double, 18, 18>::Zero();
    for (const auto& [r, s, weight] : rule) {
        const double t = 1 - r - s;
        const double n[6] = {t * (2 * t - 1), r * (2 * r - 1), s * (2 * s - 1), 4 * t * r, 4 * r * s, 4 * s * t};
        const double nr[6] = {1 - 4 * t, 4 * r - 1, 0, 4 * (t - r), 4 * s, -4 * s};
        const double ns[6] = {1 - 4 * t, 0, 4 * s - 1, -4 * r, 4 * r, 4 * (t - s)};
        Eigen::Vector3d xr = Eigen::Vector3d::Zero(), xs = xr;
        for (int i = 0; i < 6; ++i) {
            const Eigen::Map<const Eigen::Vector3d> x(&points[3 * static_cast<std::size_t>(facet.nodes[i])]);
            xr += nr[i] * x;
            xs += ns[i] * x;
        }
        for (int i = 0; i < 6; ++i)
            for (int j = 0; j < 6; ++j)
                change.block<3, 3>(3 * i, 3 * j) +=
                    weight * facet.mpa * n[i] * (ns[j] * cross(xr) - nr[j] * cross(xs));
    }
    return 0.5 * (change + change.transpose());
}

}  // namespace chudware::sim

// First-ply failure criteria for a unidirectional ply, as load factors rather than bare indices.
// Every criterion is quadratic in the stress inside one sign regime, so the factor R with
// f(base + R * load) = 1 is a root of a quadratic between the sign changes.
//   Tsai-Hill and Tsai-Wu: Jones, Mechanics of Composite Materials, 2nd ed., sections 2.9.3-2.9.5.
#pragma once

#include <Eigen/Core>
#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace chudware::mechanical::ply_failure {
constexpr double unlimited = std::numeric_limits<double>::infinity();

// f(s) = s'Qs + l's over the stresses for which every sign condition holds.
// sign[i] is +1 for s[i] >= 0, -1 for s[i] <= 0 and 0 for either.
template <int N>
struct Surface {
    const char* criterion;
    const char* mode;
    Eigen::Matrix<double, N, N> Q = Eigen::Matrix<double, N, N>::Zero();
    Eigen::Matrix<double, N, 1> l = Eigen::Matrix<double, N, 1>::Zero();
    Eigen::Matrix<int, N, 1> sign = Eigen::Matrix<int, N, 1>::Zero();

    // Smallest R >= 0 where this surface is reached. Zero when base is already on or beyond it.
    double factor(const Eigen::Matrix<double, N, 1>& base, const Eigen::Matrix<double, N, 1>& load) const {
        double lo = 0, hi = unlimited;
        for (int i = 0; i < N; ++i) {
            if (sign[i] == 0) continue;
            const double b = sign[i] * base[i], d = sign[i] * load[i];
            if (d == 0) {
                if (b < 0) return unlimited;
            } else if (d > 0)
                lo = std::max(lo, -b / d);
            else
                hi = std::min(hi, -b / d);
        }
        if (lo > hi) return unlimited;
        const double a = load.dot(Q * load), b = 2 * base.dot(Q * load) + l.dot(load),
                     c = base.dot(Q * base) + l.dot(base) - 1;
        if ((a * lo + b) * lo + c >= 0) return lo;
        // Below the surface at lo: the next crossing is the larger root of an upward parabola.
        double root = unlimited;
        const double disc = b * b - 4 * a * c;
        if (a > 0 && disc >= 0)
            root = b > 0 ? -2 * c / (b + std::sqrt(disc)) : (-b + std::sqrt(disc)) / (2 * a);
        else if (b > 0)
            root = -c / b;
        return root >= lo && root <= hi * (1 + 1e-12) ? root : unlimited;
    }
};

// Plane stress (s1, s2, s12). Strengths are positive magnitudes.
inline std::vector<Surface<3>> plane_stress(double Xt, double Xc, double Yt, double Yc, double S) {
    std::vector<Surface<3>> out;
    auto stress = [&](int i, int sign, double limit, const char* mode) {
        Surface<3> f{"max_stress", mode};
        f.Q(i, i) = 1 / (limit * limit);
        f.sign[i] = sign;
        out.push_back(f);
    };
    stress(0, 1, Xt, "Xt_mpa");
    stress(0, -1, Xc, "Xc_mpa");
    stress(1, 1, Yt, "Yt_mpa");
    stress(1, -1, Yc, "Yc_mpa");
    stress(2, 0, S, "S12_mpa");
    for (int i : {1, -1})
        for (int j : {1, -1}) {
            const double X = i > 0 ? Xt : Xc, Y = j > 0 ? Yt : Yc;
            Surface<3> f{"tsai_hill", "combined"};
            f.Q.diagonal() << 1 / (X * X), 1 / (Y * Y), 1 / (S * S);
            f.Q(0, 1) = f.Q(1, 0) = -.5 / (X * X);
            f.sign << i, j, 0;
            out.push_back(f);
        }
    Surface<3> f{"tsai_wu", "combined"};
    f.Q.diagonal() << 1 / (Xt * Xc), 1 / (Yt * Yc), 1 / (S * S);
    f.Q(0, 1) = f.Q(1, 0) = -.5 / std::sqrt(Xt * Xc * Yt * Yc);
    f.l << 1 / Xt - 1 / Xc, 1 / Yt - 1 / Yc, 0;
    out.push_back(f);
    return out;
}

// Solid stress order 11, 22, 33, 12, 23, 13. Delamination onset is the quadratic interlaminar
// criterion of Brewer and Lagace, J. Composite Materials 22 (1988) 1141, with tension only.
inline std::vector<Surface<6>> solid(double Xt, double Xc, double Yt, double Yc, double Zt, double Zc,
                                     double S12, double S23, double S13) {
    std::vector<Surface<6>> out;
    const double tension[] = {Xt, Yt, Zt}, compression[] = {Xc, Yc, Zc}, shear[] = {S12, S23, S13};
    const char* normal_modes[][2] = {{"Xt_mpa", "Xc_mpa"}, {"Yt_mpa", "Yc_mpa"}, {"Zt_mpa", "Zc_mpa"}};
    const char* shear_modes[] = {"S12_mpa", "S23_mpa", "S13_mpa"};
    Surface<6> wu{"tsai_wu", "combined"};
    for (int i = 0; i < 3; ++i) {
        for (int compressed : {0, 1}) {
            const double limit = compressed ? compression[i] : tension[i];
            Surface<6> f{"max_stress", normal_modes[i][compressed]};
            f.Q(i, i) = 1 / (limit * limit);
            f.sign[i] = compressed ? -1 : 1;
            out.push_back(f);
        }
        Surface<6> f{"max_stress", shear_modes[i]};
        f.Q(3 + i, 3 + i) = 1 / (shear[i] * shear[i]);
        out.push_back(f);
        wu.l[i] = 1 / tension[i] - 1 / compression[i];
        wu.Q(i, i) = 1 / (tension[i] * compression[i]);
        wu.Q(3 + i, 3 + i) = 1 / (shear[i] * shear[i]);
    }
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            if (i != j) wu.Q(i, j) = -.5 * std::sqrt(wu.Q(i, i) * wu.Q(j, j));
    out.push_back(wu);
    for (int sign : {1, -1}) {
        Surface<6> f{"interlaminar_onset", "peel and shear"};
        if (sign > 0) f.Q(2, 2) = 1 / (Zt * Zt);
        f.Q(4, 4) = 1 / (S23 * S23);
        f.Q(5, 5) = 1 / (S13 * S13);
        f.sign[2] = sign;
        out.push_back(f);
    }
    return out;
}
}  // namespace chudware::mechanical::ply_failure

#include "sim/fea_buckling.h"
#include "sim/fea_eigen.h"
#include "sim/fea_element.h"
#include "sim/fea_static.h"
#include "sim/solver_threads.h"
#include "sim/supernodal_llt.h"

#include <Eigen/Dense>
#include <Eigen/SparseCholesky>
#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <iomanip>
#include <limits>
#include <sstream>

namespace chudware::sim {
namespace {
// Minus the change of a face's pressure forces with the movement of its nodes, symmetric part.
//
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
}

FeaBucklingResult fea_buckling_solve(
    const std::vector<double>& points, const std::vector<int>& tets,
    double E_mpa, double nu, const std::vector<int>& fixed_nodes,
    const std::vector<double>& nodal_forces, int n_modes,
    int nodes_per_elem, double max_load_factor, const SimCancelToken& cancel_token,
    const std::vector<FeaPressureFacet>& pressure, const std::vector<LeverArm>& arms) {
    FeaBucklingResult result;
    auto refuse = [&](const std::string& error) {
        result.ok = false;
        result.n_modes = 0;
        result.load_factors.clear();
        result.mode_shapes.clear();
        result.error = "fea_buckling: " + error;
        return result;
    };
    auto cancelled = [&] {
        return cancel_token && cancel_token->load(std::memory_order_relaxed);
    };
    try {
        if (nodes_per_elem != 4 && nodes_per_elem != 10)
            return refuse("only tet4 and tet10 elements are supported");
        if (n_modes < 1 || n_modes > 100)
            return refuse("n_modes must be between 1 and 100");
        if (!std::isfinite(max_load_factor) || !(max_load_factor > 0.0) ||
            !std::isfinite(1.0/max_load_factor))
            return refuse("max_load_factor must be finite and positive");
        if (fixed_nodes.empty()) return refuse("reference equilibrium requires fixtures");
        if (cancelled()) return refuse("cancelled");
        // This also validates coordinates, connectivity, material, supports and forces,
        // and uses the same CHOLMOD/LDLT solver ladder as a static study.
        const auto reference = fea_static_solve(points, tets, E_mpa, nu, E_mpa,
            fixed_nodes, nodal_forces, nodes_per_elem, {}, cancel_token);
        if (!reference.ok) return refuse("reference static solve failed: " + reference.error);
        if (!reference.conditioning_warning.empty())
            return refuse("reference stiffness is not positive definite: " + reference.conditioning_warning);
        result.n_nodes = reference.n_nodes;
        result.n_dof = reference.n_dof;
        const int ndof = static_cast<int>(points.size());
        std::vector<int> reduced(ndof, -1);
        std::vector<bool> fixed(ndof, false), referenced(result.n_nodes, false);
        for (int node : tets) referenced[node] = true;
        for (int node : fixed_nodes)
            for (int axis = 0; axis < 3; ++axis) fixed[3 * node + axis] = true;
        int nfree = 0;
        for (int d = 0; d < ndof; ++d)
            if (!fixed[d] && referenced[d / 3]) reduced[d] = nfree++;
        if (nfree < n_modes + 2) return refuse("too few free degrees of freedom for requested modes");
        const double mu = E_mpa / (2.0 * (1.0 + nu));
        const double lam = E_mpa * nu / ((1.0 + nu) * (1.0 - 2.0 * nu));
        Eigen::Matrix<double, 6, 6> C = Eigen::Matrix<double, 6, 6>::Zero();
        C.topLeftCorner<3, 3>().setConstant(lam);
        C.diagonal().head<3>().array() += 2.0 * mu;
        C.diagonal().tail<3>().setConstant(mu);
        const int npe = nodes_per_elem, edof = 3 * npe;
        const int nelem = static_cast<int>(tets.size() / npe);
        std::vector<Eigen::Triplet<double>> kt, gt;
        kt.reserve(static_cast<size_t>(nelem) * edof * edof);
        gt.reserve(static_cast<size_t>(nelem) * npe * npe * 3);
        for (int e = 0; e < nelem; ++e) {
            if ((e & 255) == 0 && cancelled()) return refuse("cancelled");
            std::array<Eigen::Vector3d, 10> ep;
            Eigen::Matrix<double, 30, 1> ue = Eigen::Matrix<double, 30, 1>::Zero();
            for (int j = 0; j < npe; ++j) {
                const int node = tets[e * npe + j];
                ep[j] = Eigen::Map<const Eigen::Vector3d>(&points[3 * node]);
                ue.segment<3>(3 * j) = Eigen::Map<const Eigen::Vector3d>(&reference.displacement[3 * node]);
            }
            Eigen::Matrix<double, 30, 30> Ke = Eigen::Matrix<double, 30, 30>::Zero();
            Eigen::Matrix<double, 10, 10> Ge = Eigen::Matrix<double, 10, 10>::Zero();
            const int ng = npe == 10 ? 4 : 1;
            for (int g = 0; g < ng; ++g) {
                Eigen::Matrix<double, 6, 30> B;
                double weight = 0.0;
                if (!fea_element_gauss_b(npe, ep.data(), g, B, weight) ||
                    !std::isfinite(weight) || !(weight > 0.0))
                    return refuse("invalid element quadrature");
                const Eigen::Matrix<double, 6, 1> stress = C * (B * ue);
                Eigen::Matrix3d S;
                S << stress(0), stress(3), stress(5),
                     stress(3), stress(1), stress(4),
                     stress(5), stress(4), stress(2);
                // Initial-stress stiffness: delta_ab * integral(grad Ni . sigma . grad Nj).
                // All three normal and three shear stresses participate, including the
                // nonuniform prestress near fixtures; never substitute an Euler proxy.
                Eigen::Matrix<double, 10, 3> gradients = Eigen::Matrix<double, 10, 3>::Zero();
                for (int j = 0; j < npe; ++j)
                    gradients.row(j) << B(0, 3*j), B(1, 3*j+1), B(2, 3*j+2);
                Ke.noalias() += weight * B.transpose() * C * B;
                Ge.noalias() += weight * gradients * S * gradients.transpose();
                if (!stress.allFinite()) return refuse("non-finite reference stress");
            }
            for (int a = 0; a < edof; ++a) {
                const int ra = reduced[3 * tets[e*npe + a/3] + a%3];
                if (ra < 0) continue;
                for (int b = 0; b < edof; ++b) {
                    const int rb = reduced[3 * tets[e*npe + b/3] + b%3];
                    if (rb < 0) continue;
                    kt.emplace_back(ra, rb, Ke(a,b));
                    if (a%3 == b%3) gt.emplace_back(ra, rb, Ge(a/3,b/3));
                }
            }
        }
        for (const LeverArm& arm : arms)
            arm.add_stiffness(points, [&](int a, int i, int b, int j, double value) {
                const int ra = reduced[3 * a + i], rb = reduced[3 * b + j];
                if (ra >= 0 && rb >= 0) gt.emplace_back(ra, rb, value);
            });
        Eigen::SparseMatrix<double> K(nfree,nfree), KG(nfree,nfree);
        K.setFromTriplets(kt.begin(),kt.end());
        KG.setFromTriplets(gt.begin(),gt.end());
        std::vector<Eigen::Triplet<double>>().swap(kt);
        std::vector<Eigen::Triplet<double>>().swap(gt);
        K.makeCompressed(); KG.makeCompressed();
        const double kd = K.norm(), gd = KG.norm();
        if (!(gd > 0.0) || !std::isfinite(kd/gd)) return refuse("zero geometric stiffness");
        // K + s KG is positive definite exactly while no mode lies at or below load s, and only then
        // does its Cholesky factorization succeed (SOLVER_VERIFICATION.md, P14).
        const auto stable_at = [&](const Eigen::SparseMatrix<double>& KG, double load) {
            const Eigen::SparseMatrix<double> shifted = K + load * KG;
            cap_solver_threads_for_host();
            SupernodalLLT cholesky;
            return cholesky.analyze(shifted) && cholesky.factorize(shifted);
        };
        struct Modes {
            std::vector<double> factors, shapes;
            std::string refusal;       // nothing can be said
            std::string none;          // no mode below the search limit
        };
        const auto lowest_modes = [&](const Eigen::SparseMatrix<double>& KG) {
            Modes found;
            const auto refuse = [&](const std::string& error) {
                found.refusal = error;
                return found;
            };
            // The same question answered by counting the negative pivots, for when the factorization
            // above does not succeed: it may also have run out of memory. -1 when there is no answer.
            const auto modes_below = [&](double load) {
                const Eigen::SparseMatrix<double> shifted = KG + (1.0 / load) * K;
                Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>> pivots(shifted);
                if (pivots.info() != Eigen::Success || !pivots.vectorD().allFinite()) return -1;
                return static_cast<int>((pivots.vectorD().array() < 0.0).count());
            };
            // This is the caller's engineering search ceiling, not a stress filter.
            const double zero_tolerance = 1.0 / max_load_factor;
            const auto none = [&] {
                std::ostringstream reason;
                reason << std::setprecision(17) << "no buckling mode below load factor " << max_load_factor
                       << "; reciprocal eigenvalue cutoff epsilon=" << zero_tolerance;
                found.none = reason.str();
                return found;
            };
            if (stable_at(KG, max_load_factor)) return none();
            // Solve the reciprocal pencil K_G phi = mu K phi. Its most negative
            // eigenvalues are the LOWEST positive load factors lambda=-1/mu. Unlike
            // the shifted buckling transform, it stays bounded near a tensile state.
            Eigen::VectorXd values;
            Eigen::MatrixXd vectors;
            if (cancelled()) return refuse("cancelled");
            if (!fea_shift_invert(K, KG, n_modes, 0.0, true, values, vectors, 50)) {
                // Fewer modes than asked for: the next ones crowd together at mu = 0 and never converge.
                const int count = modes_below(max_load_factor);
                if (count < 0) return refuse("geometric pencil inertia factorization failed");
                if (count == 0) return none();
                if (cancelled()) return refuse("cancelled");
                if (!fea_shift_invert(K, KG, std::min(n_modes, count), 0.0, true, values, vectors))
                    return refuse("buckling eigenproblem did not converge");
            }
            for (int m = 0; m < values.size(); ++m) {
                if (!(values(m) < -zero_tolerance)) continue;
                const double factor = -1.0/values(m);
                if (!std::isfinite(factor)) return refuse("non-finite buckling load factor");
                const Eigen::VectorXd ku = K * vectors.col(m);
                const Eigen::VectorXd gu = KG * vectors.col(m);
                const double residual = (ku + factor*gu).norm() /
                    std::max(ku.norm() + factor*gu.norm(), 1e-30);
                if (!std::isfinite(residual) || residual > 1e-5)
                    return refuse("buckling eigenpair residual exceeds tolerance");
                const double scale = vectors.col(m).cwiseAbs().maxCoeff();
                if (!(scale > 0.0)) return refuse("zero buckling mode");
                found.factors.push_back(factor);
                for (int d = 0; d < ndof; ++d)
                    found.shapes.push_back(reduced[d] < 0 ? 0.0 : vectors(reduced[d],m)/scale);
            }
            // The iteration finds the lowest modes only as a rule, so prove that it did.
            if (!found.factors.empty()) {
                const double below = 0.999 * found.factors.front();
                if (!stable_at(KG, below) && modes_below(below) != 0)
                    return refuse("there is a lower buckling mode than the ones found, so no load factor "
                                  "can be given");
            }
            if (found.factors.empty())
                found.none = "no compressive load factor; minimum reciprocal eigenvalue " +
                             std::to_string(values.minCoeff());
            return found;
        };
        Modes modes;
        if (!pressure.empty()) {
            // Pressure on a wall that moves. A fluid turns with the wall, which lowers the load of a
            // long tube by a quarter. On the end of a column the same term would hold the column up,
            // which nothing that presses on it does. So the lower of the two answers counts.
            for (const FeaPressureFacet& facet : pressure) {
                const auto turn = pressure_stiffness(facet, points);
                for (int a = 0; a < 18; ++a)
                    for (int b = 0; b < 18; ++b) {
                        const int ra = reduced[3 * facet.nodes[a / 3] + a % 3];
                        const int rb = reduced[3 * facet.nodes[b / 3] + b % 3];
                        if (ra >= 0 && rb >= 0) gt.emplace_back(ra, rb, turn(a, b));
                    }
            }
            Eigen::SparseMatrix<double> turned(nfree, nfree);
            turned.setFromTriplets(gt.begin(), gt.end());
            turned += KG;
            turned.makeCompressed();
            modes = lowest_modes(turned);
            if (!modes.refusal.empty()) return refuse(modes.refusal);
            result.pressure_turns =
                !modes.factors.empty() && stable_at(KG, 0.999 * modes.factors.front());
        }
        if (!result.pressure_turns) {
            Modes fixed_direction = lowest_modes(KG);
            if (!fixed_direction.refusal.empty()) return refuse(fixed_direction.refusal);
            // Not lower after all when the test above ran out of memory.
            result.pressure_turns = !modes.factors.empty() &&
                                    (fixed_direction.factors.empty() ||
                                     modes.factors.front() < fixed_direction.factors.front());
            if (!result.pressure_turns) modes = std::move(fixed_direction);
        }
        if (modes.factors.empty()) return refuse(modes.none);
        result.load_factors = std::move(modes.factors);
        result.mode_shapes = std::move(modes.shapes);
        const double error = npe == 10 ? fea_mesh_energy_error(points, tets, E_mpa, nu, {}, fixed_nodes, result.mode_shapes).front()
                                       : std::numeric_limits<double>::quiet_NaN();
        result.mesh_error = error / (1.0 - error);
        result.n_modes = static_cast<int>(result.load_factors.size());
        result.reference_displacement = reference.displacement;
        result.reference_von_mises = reference.von_mises;
        result.summary_node = reference.summary_node;
        result.ok = true;
        return result;
    } catch (const std::exception& e) {
        return refuse(e.what());
    }
}
}

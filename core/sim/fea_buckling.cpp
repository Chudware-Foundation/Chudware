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
#include <stdexcept>

namespace chudware::sim {
namespace {

using Triplets = std::vector<Eigen::Triplet<double>>;

// What the metal keeps at `load` times the reference load. Its stiffness follows buckling_with_yielding. Metal that yields keeps the
// few percent with which metals harden, and presses on the part with its yield stress and no more.
struct Softening {
    double load = 0.0, yield_mpa = 0.0;
};
constexpr double kHardens = 0.02;

// The unknowns that nothing holds, numbered from 0; -1 for the others.
std::vector<int> free_unknowns(std::size_t ndof, const std::vector<int>& tets, const std::vector<int>& fixed_nodes,
                               const std::vector<int>& roller_dofs, int& nfree) {
    std::vector<char> open(ndof, 0);
    for (int node : tets) open[3 * node] = open[3 * node + 1] = open[3 * node + 2] = 1;
    for (int node : fixed_nodes) open[3 * node] = open[3 * node + 1] = open[3 * node + 2] = 0;
    for (int d : roller_dofs) open[d] = 0;
    std::vector<int> reduced(ndof, -1);
    nfree = 0;
    for (std::size_t d = 0; d < ndof; ++d)
        if (open[d]) reduced[d] = nfree++;
    return reduced;
}

double von_mises(const Eigen::Matrix<double, 6, 1>& s) {
    return std::sqrt(0.5 * ((s[0] - s[1]) * (s[0] - s[1]) + (s[1] - s[2]) * (s[1] - s[2]) + (s[2] - s[0]) * (s[2] - s[0])) +
                     3.0 * s.tail<3>().squaredNorm());
}

// Stiffness and stress stiffness of the part, its springs and its lever arms. With `soft` the elements fill only the lower triangle, which
// is all that the factorization reads. What is wrong, or nothing.
std::string assemble(const std::vector<double>& points, const std::vector<int>& tets, int npe, double E_mpa, double nu,
                     const std::vector<double>& displacement, const SteadyLoad& load, const std::vector<BondSpring>& ties,
                     const std::vector<int>& reduced, const Softening* soft, const SimCancelToken& cancel_token, Triplets& kt, Triplets& gt) {
    const double mu = E_mpa / (2.0 * (1.0 + nu));
    const double lam = E_mpa * nu / ((1.0 + nu) * (1.0 - 2.0 * nu));
    Eigen::Matrix<double, 6, 6> C = Eigen::Matrix<double, 6, 6>::Zero();
    C.topLeftCorner<3, 3>().setConstant(lam);
    C.diagonal().head<3>().array() += 2.0 * mu;
    C.diagonal().tail<3>().setConstant(mu);
    const int edof = 3 * npe;
    const int nelem = static_cast<int>(tets.size() / npe);
    kt.reserve(static_cast<size_t>(nelem) * edof * edof);
    gt.reserve(static_cast<size_t>(nelem) * npe * npe * 3);
    for (int e = 0; e < nelem; ++e) {
        if ((e & 255) == 0 && cancel_token && cancel_token->load(std::memory_order_relaxed)) return "cancelled";
        std::array<Eigen::Vector3d, 10> ep;
        Eigen::Matrix<double, 30, 1> ue = Eigen::Matrix<double, 30, 1>::Zero();
        for (int j = 0; j < npe; ++j) {
            const int node = tets[e * npe + j];
            ep[j] = Eigen::Map<const Eigen::Vector3d>(&points[3 * node]);
            ue.segment<3>(3 * j) = Eigen::Map<const Eigen::Vector3d>(&displacement[3 * node]);
        }
        Eigen::Matrix<double, 30, 30> Ke = Eigen::Matrix<double, 30, 30>::Zero();
        Eigen::Matrix<double, 10, 10> Ge;
        const double* heat = load.held_heat_mpa.empty() ? nullptr : &load.held_heat_mpa[4 * static_cast<std::size_t>(e)];
        if (!stress_stiffness(npe, ep.data(), C, ue, heat, Ge)) return "invalid element or reference stress";
        const int ng = npe == 10 ? 4 : 1;
        double most = 1.0;  // stress over yield stress, where it is above 1
        for (int g = 0; g < ng; ++g) {
            Eigen::Matrix<double, 6, 30> B;
            double weight = 0.0;
            if (!fea_element_gauss_b(npe, ep.data(), g, B, weight) ||
                !std::isfinite(weight) || !(weight > 0.0))
                return "invalid element quadrature";
            double kept = 1.0;
            if (soft) {
                Eigen::Matrix<double, 6, 1> stress = C * (B * ue);
                if (heat) stress.head<3>().array() -= fea_held_heat_at(heat, npe, g);
                const double share = soft->load * von_mises(stress) / soft->yield_mpa;
                kept = share <= 0.5 ? 1.0 : share < 1.0 ? std::max(4.0 * share * (1.0 - share), kHardens) : kHardens;
                most = std::max(most, share);
            }
            Ke.noalias() += kept * weight * B.transpose() * C * B;
        }
        for (int a = 0; a < edof; ++a) {
            const int ra = reduced[3 * tets[e*npe + a/3] + a%3];
            if (ra < 0) continue;
            for (int b = 0; b < edof; ++b) {
                const int rb = reduced[3 * tets[e*npe + b/3] + b%3];
                if (rb < 0 || (soft && rb > ra)) continue;
                kt.emplace_back(ra, rb, Ke(a,b));
                if (a%3 == b%3) gt.emplace_back(ra, rb, Ge(a/3,b/3) / most);
            }
        }
    }
    for (const BondSpring& tie : ties) {
        tie.stiffness([&](int row, int i, int column, int j, double k) {
            const int a = reduced[3 * row + i], b = reduced[3 * column + j];
            if (a >= 0 && b >= 0) kt.emplace_back(a, b, k);
        });
    }
    for (const LeverArm& arm : load.arms)
        arm.add_stiffness(points, [&](int a, int i, int b, int j, double value) {
            const int ra = reduced[3 * a + i], rb = reduced[3 * b + j];
            if (ra >= 0 && rb >= 0) gt.emplace_back(ra, rb, value);
        });
    return {};
}

// The stiffness by which pressure turns with the wall.
void add_pressure(const std::vector<double>& points, const SteadyLoad& load, const std::vector<int>& reduced, Triplets& gt) {
    for (const FeaPressureFacet& facet : load.pressure) {
        const auto turn = pressure_stiffness(facet, points);
        for (int a = 0; a < 18; ++a)
            for (int b = 0; b < 18; ++b) {
                const int ra = reduced[3 * facet.nodes[a / 3] + a % 3];
                const int rb = reduced[3 * facet.nodes[b / 3] + b % 3];
                if (ra >= 0 && rb >= 0) gt.emplace_back(ra, rb, turn(a, b));
            }
    }
}

}  // namespace

FeaBucklingResult fea_buckling_solve(
    const std::vector<double>& points, const std::vector<int>& tets,
    double E_mpa, double nu, const std::vector<int>& fixed_nodes,
    const SteadyLoad& load, int n_modes,
    int nodes_per_elem, double max_load_factor, const SimCancelToken& cancel_token,
    const std::vector<int>& roller_dofs, const std::vector<BondSpring>& ties) {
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
        if (fixed_nodes.empty() && roller_dofs.empty()) return refuse("reference equilibrium requires fixtures");
        if (cancelled()) return refuse("cancelled");
        // This also validates coordinates, connectivity, material, supports and forces,
        // and uses the same CHOLMOD/LDLT solver ladder as a static study.
        FeaMaterials heated;
        heated.held_heat_mpa = load.held_heat_mpa;
        const auto reference = fea_static_solve(points, tets, E_mpa, nu, E_mpa,
            fixed_nodes, load.nodal_forces, nodes_per_elem, ties, cancel_token, heated, roller_dofs);
        if (!reference.ok) return refuse("reference static solve failed: " + reference.error);
        if (!reference.conditioning_warning.empty())
            return refuse("reference stiffness is not positive definite: " + reference.conditioning_warning);
        result.n_nodes = reference.n_nodes;
        result.n_dof = reference.n_dof;
        const int ndof = static_cast<int>(points.size());
        std::vector<int> held = fixed_nodes;
        for (int d : roller_dofs) held.push_back(d / 3);
        for (const BondSpring& tie : ties) held.push_back(tie.a), held.push_back(tie.b);
        int nfree = 0;
        const std::vector<int> reduced = free_unknowns(points.size(), tets, fixed_nodes, roller_dofs, nfree);
        if (nfree < n_modes + 2) return refuse("too few free degrees of freedom for requested modes");
        const int npe = nodes_per_elem;
        Triplets kt, gt;
        if (const std::string bad = assemble(points, tets, npe, E_mpa, nu, reference.displacement, load, ties, reduced, nullptr, cancel_token, kt, gt);
            !bad.empty())
            return refuse(bad);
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
            // above does not succeed. -1 when there is no answer.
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
        if (!load.pressure.empty()) {
            // Pressure on a wall that moves. A fluid turns with the wall, which lowers the load of a
            // long tube by a quarter. On the end of a column the same term would hold the column up,
            // which nothing that presses on it does. So the lower of the two answers counts.
            add_pressure(points, load, reduced, gt);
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
        const double error = npe == 10 ? fea_mesh_energy_error(points, tets, E_mpa, nu, {}, held, result.mode_shapes).front()
                                       : std::numeric_limits<double>::quiet_NaN();
        result.mesh_error = error / (1.0 - error);
        result.n_modes = static_cast<int>(result.load_factors.size());
        result.reference_displacement = reference.displacement;
        result.reference_von_mises = reference.von_mises;
        result.summary_node = reference.summary_node;
        result.ok = true;
        return result;
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& e) {
        return refuse(e.what());
    }
}

double fea_buckling_softened_load(const std::vector<double>& points, const std::vector<int>& tets, double E_mpa, double nu, double yield_mpa,
                                  const std::vector<int>& fixed_nodes, const SteadyLoad& load, const std::vector<double>& reference_displacement,
                                  bool pressure_turns, double most, int nodes_per_elem, const SimCancelToken& cancel_token,
                                  const std::vector<int>& roller_dofs, const std::vector<BondSpring>& ties) {
    int nfree = 0;
    const std::vector<int> reduced = free_unknowns(points.size(), tets, fixed_nodes, roller_dofs, nfree);
    SupernodalLLT cholesky;
    bool analyzed = false;
    // As in fea_buckling_solve: the factorization succeeds exactly while the part is stable.
    const auto stable_at = [&](double factor) {
        const Softening soft{factor, yield_mpa};
        Triplets kt, gt;
        if (const std::string bad = assemble(points, tets, nodes_per_elem, E_mpa, nu, reference_displacement, load, ties, reduced, &soft, cancel_token, kt, gt);
            !bad.empty())
            throw std::runtime_error("fea_buckling: " + bad);
        if (pressure_turns) add_pressure(points, load, reduced, gt);
        Eigen::SparseMatrix<double> K(nfree, nfree), KG(nfree, nfree);
        K.setFromTriplets(kt.begin(), kt.end());
        Triplets().swap(kt);
        KG.setFromTriplets(gt.begin(), gt.end());
        Triplets().swap(gt);
        K += factor * KG;
        K.makeCompressed();
        cap_solver_threads_for_host();
        if (!analyzed && !(analyzed = cholesky.analyze(K))) throw std::runtime_error("fea_buckling: the softened stiffness cannot be factorized");
        return cholesky.factorize(K);
    };
    // Most parts are stable up to the load that their own shapes gave, and then one factorization is all. Most others lose a few percent, so
    // the steps down begin small. Between a stable load and one that is not, halves.
    constexpr double kClose = 4e-3;
    if (stable_at((1.0 - kClose) * most)) return most;
    double low = 0.0, high = (1.0 - kClose) * most, step = 0.05;
    while (high - low > kClose * high) {
        const double middle = low > 0.0 ? 0.5 * (low + high) : (1.0 - step) * high;
        (stable_at(middle) ? low : high) = middle;
        step = std::min(3.0 * step, 0.5);
        if (high < 1e-3 * most) break;
    }
    return 0.5 * (low + high);
}
}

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

// The metal at `load` times the reference load. By the rule of buckling_with_yielding it keeps 4 s (1 - s) of its stiffness for further strain,
// where s >= 1/2 is its stress over its yield stress. That is the slope of one curve: at the strain that would give an elastic part e times the
// yield stress, s = e up to 1/2 and 1 / (1 + exp(2 - 4 e)) from there on.
struct Softening {
    double load = 0.0, yield_mpa = 1.0;
    bool further = false;  // the stiffness for further strain; otherwise stress over strain
};
constexpr double kHardens = 0.02;  // of the stiffness, what yielded metal keeps for further strain

// Stress over that of an elastic part, and the share of the stiffness kept for further strain. `elastic` is the stress of an elastic part under a load of 1.
std::array<double, 2> softened(const Softening& soft, const Eigen::Matrix<double, 6, 1>& elastic) {
    const double strained = soft.load * von_mises_of(elastic) / soft.yield_mpa;
    if (!(strained > 0.5)) return {1.0, 1.0};
    const double share = 1.0 / (1.0 + std::exp(2.0 - 4.0 * strained));
    return {share / strained, std::max(4.0 * share * (1.0 - share), kHardens)};
}

Eigen::Matrix<double, 6, 6> elasticity(double E_mpa, double nu) {
    const double mu = E_mpa / (2.0 * (1.0 + nu)), lam = E_mpa * nu / ((1.0 + nu) * (1.0 - 2.0 * nu));
    Eigen::Matrix<double, 6, 6> C = Eigen::Matrix<double, 6, 6>::Zero();
    C.topLeftCorner<3, 3>().setConstant(lam);
    C.diagonal().head<3>().array() += 2.0 * mu;
    C.diagonal().tail<3>().setConstant(mu);
    return C;
}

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

// Stiffness and stress stiffness of the elements. With `soft` the elements fill only the lower triangle, which
// is all that the factorization reads. What is wrong, or nothing.
std::string assemble(const std::vector<double>& points, const std::vector<int>& tets, int npe, double E_mpa, double nu,
                     const std::vector<double>& displacement, const SteadyLoad& load, const std::vector<int>& reduced, const Softening* soft,
                     const SimCancelToken& cancel_token, Triplets& kt, Triplets& gt) {
    const Eigen::Matrix<double, 6, 6> C = elasticity(E_mpa, nu);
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
        double carried = 0.0;  // of the stress of an elastic part, the average in the element
        for (int g = 0; g < ng; ++g) {
            Eigen::Matrix<double, 6, 30> B;
            double weight = 0.0;
            if (!fea_element_gauss_b(npe, ep.data(), g, B, weight) ||
                !std::isfinite(weight) || !(weight > 0.0))
                return "invalid element quadrature";
            double kept = 1.0, of_stress = 1.0;
            if (soft) {
                Eigen::Matrix<double, 6, 1> stress = C * (B * ue);
                if (heat) stress.head<3>().array() -= fea_held_heat_at(heat, npe, g);
                const auto [secant, tangent] = softened(*soft, stress);
                of_stress = secant, kept = soft->further ? tangent : secant;
            }
            carried += of_stress / ng;
            Ke.noalias() += kept * weight * B.transpose() * C * B;
        }
        for (int a = 0; a < edof; ++a) {
            const int ra = reduced[3 * tets[e*npe + a/3] + a%3];
            if (ra < 0) continue;
            for (int b = 0; b < edof; ++b) {
                const int rb = reduced[3 * tets[e*npe + b/3] + b%3];
                if (rb < 0 || (soft && rb > ra)) continue;
                kt.emplace_back(ra, rb, Ke(a,b));
                if (a%3 == b%3) gt.emplace_back(ra, rb, Ge(a/3,b/3) * carried);
            }
        }
    }
    return {};
}

// The same of the springs and the lever arms, both triangles.
void add_couplings(const std::vector<double>& points, const SteadyLoad& load, const std::vector<BondSpring>& ties, const std::vector<int>& reduced,
                   Triplets& kt, Triplets& gt) {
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
    const std::vector<int>& roller_dofs, const std::vector<BondSpring>& ties, const FeaBucklingResult* earlier) {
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
        FeaStaticResult reference;
        if (earlier) {
            reference.ok = true;
            reference.n_nodes = static_cast<int>(points.size() / 3), reference.n_dof = static_cast<int>(points.size());
            reference.displacement = earlier->reference_displacement;
            reference.von_mises = earlier->reference_von_mises;
            reference.summary_node = earlier->summary_node;
            // Held nodes at the end of the list, such as those of soft supports, may have been taken off since.
            reference.displacement.resize(points.size(), 0.0);
            reference.von_mises.resize(points.size() / 3, 0.0);
            reference.summary_node.resize(points.size() / 3, 0);
        } else {
            reference = fea_static_solve(points, tets, E_mpa, nu, E_mpa,
                fixed_nodes, load.nodal_forces, nodes_per_elem, ties, cancel_token, heated, roller_dofs);
        }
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
        if (const std::string bad = assemble(points, tets, npe, E_mpa, nu, reference.displacement, load, reduced, nullptr, cancel_token, kt, gt);
            !bad.empty())
            return refuse(bad);
        add_couplings(points, load, ties, reduced, kt, gt);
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
        // The lowest load of crowded modes. The two kinds of pressure below give almost the same one.
        double lowest = earlier && earlier->crowded ? earlier->load_factors.front() : 0.0;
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
            if (!earlier && stable_at(KG, max_load_factor)) return none();
            // Solve the reciprocal pencil K_G phi = mu K phi. Its most negative
            // eigenvalues are the LOWEST positive load factors lambda=-1/mu. Unlike
            // the shifted buckling transform, it stays bounded near a tensile state.
            Eigen::VectorXd values;
            Eigen::MatrixXd vectors;
            if (cancelled()) return refuse("cancelled");
            const bool converged = fea_shift_invert(K, KG, n_modes, 0.0, true, values, vectors, 50, &lowest);
            result.crowded = lowest > 0.0;
            if (!converged) {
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
            if (!found.factors.empty() && !(earlier && found.factors.front() > (1.0 - 1e-5) * earlier->load_factors.front())) {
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
        if (!load.pressure.empty() && !(earlier && !earlier->pressure_turns)) {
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
                !modes.factors.empty() && (earlier || stable_at(KG, 0.999 * modes.factors.front()));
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

struct LoadedPart::State {
    const std::vector<double>& points;
    const std::vector<int>& tets;
    double E_mpa, nu;
    const SteadyLoad& load;
    const std::vector<double>& reference;
    int nodes_per_elem;
    SimCancelToken cancel_token;
    std::vector<int> reduced;
    int nfree = 0;
    Triplets springs, turns;                  // what is not of the elements: of the stiffness, and of the one that grows with the load
    Eigen::SparseMatrix<double> spring, turn;  // the same
    SupernodalLLT cholesky;
    bool analyzed = false;

    // Whether the part holds `soft.load`, for the metal in the state that `movement` gives: that under the load, over the load. By a factorization,
    // as in fea_buckling_solve, which solve() then uses.
    bool stable(const std::vector<double>& movement, const Softening& soft) {
        Triplets kt, gt;
        if (const std::string bad = assemble(points, tets, nodes_per_elem, E_mpa, nu, movement, load, reduced, &soft, cancel_token, kt, gt); !bad.empty())
            throw std::runtime_error("fea_buckling: " + bad);
        kt.insert(kt.end(), springs.begin(), springs.end());
        gt.insert(gt.end(), turns.begin(), turns.end());
        Eigen::SparseMatrix<double> sum(nfree, nfree), by_stress(nfree, nfree);
        sum.setFromTriplets(kt.begin(), kt.end());
        Triplets().swap(kt);
        by_stress.setFromTriplets(gt.begin(), gt.end());
        Triplets().swap(gt);
        sum += soft.load * by_stress;
        sum.makeCompressed();
        cap_solver_threads_for_host();
        if (!analyzed && !(analyzed = cholesky.analyze(sum))) throw std::runtime_error("fea_buckling: the stiffness of the loaded part cannot be factorized");
        return cholesky.factorize(sum);
    }
    // The load that the softened part does not balance in this movement, over the load.
    Eigen::VectorXd left_over(const std::vector<double>& movement, const Softening& soft) const {
        const Eigen::Matrix<double, 6, 6> C = elasticity(E_mpa, nu);
        Eigen::VectorXd rest = Eigen::VectorXd::Zero(nfree), moved = rest;
        for (std::size_t d = 0; d < reduced.size(); ++d)
            if (reduced[d] >= 0) rest[reduced[d]] = load.nodal_forces[d], moved[reduced[d]] = movement[d];
        const int npe = nodes_per_elem, ng = npe == 10 ? 4 : 1;
        for (std::size_t e = 0; e < tets.size() / npe; ++e) {
            if ((e & 255) == 0 && cancel_token && cancel_token->load(std::memory_order_relaxed)) throw std::runtime_error("fea_buckling: cancelled");
            const int* nodes = &tets[e * npe];
            std::array<Eigen::Vector3d, 10> at;
            Eigen::Matrix<double, 30, 1> u = Eigen::Matrix<double, 30, 1>::Zero(), force = u;
            for (int i = 0; i < npe; ++i) {
                at[i] = Eigen::Map<const Eigen::Vector3d>(&points[3 * nodes[i]]);
                u.segment<3>(3 * i) = Eigen::Map<const Eigen::Vector3d>(&movement[3 * nodes[i]]);
            }
            Eigen::Matrix<double, 10, 10> G = Eigen::Matrix<double, 10, 10>::Zero();
            double carried = 0.0;
            for (int g = 0; g < ng; ++g) {
                Eigen::Matrix<double, 6, 30> B;
                double weight = 0.0;
                if (!fea_element_gauss_b(npe, at.data(), g, B, weight)) throw std::runtime_error("fea_buckling: invalid element quadrature");
                const double held = load.held_heat_mpa.empty() ? 0.0 : fea_held_heat_at(&load.held_heat_mpa[4 * e], npe, g);
                Eigen::Matrix<double, 6, 1> stress = C * (B * u);
                stress.head<3>().array() -= held;
                Eigen::Matrix3d tensor;
                tensor << stress(0), stress(3), stress(5), stress(3), stress(1), stress(4), stress(5), stress(4), stress(2);
                Eigen::Matrix<double, 10, 3> gradients = Eigen::Matrix<double, 10, 3>::Zero();
                for (int i = 0; i < npe; ++i) gradients.row(i) << B(0, 3 * i), B(1, 3 * i + 1), B(2, 3 * i + 2);
                G.noalias() += weight * gradients * tensor * gradients.transpose();
                const double share = softened(soft, stress)[0];
                carried += share / ng;
                stress *= share;
                stress.head<3>().array() += held;  // the forces of the heat are in the load
                force.noalias() += weight * B.transpose() * stress;
            }
            for (int axis = 0; axis < 3; ++axis) {
                Eigen::Matrix<double, 10, 1> along = Eigen::Matrix<double, 10, 1>::Zero();
                for (int i = 0; i < npe; ++i) along[i] = u[3 * i + axis];
                const Eigen::Matrix<double, 10, 1> by_stress = soft.load * carried * (G * along);
                for (int i = 0; i < npe; ++i)
                    if (const int r = reduced[3 * nodes[i] + axis]; r >= 0) rest[r] -= force[3 * i + axis] + by_stress[i];
            }
        }
        rest.noalias() -= spring * moved;
        rest.noalias() -= soft.load * (turn * moved);
        return rest;
    }
    // By the last factorization that succeeded. One number for each unknown of the mesh, 0 where it is held. Empty when it fails.
    Eigen::VectorXd solve(Eigen::VectorXd forces) const {
        Eigen::VectorXd all;
        if (!cholesky.solve_in_place(forces.data()) || !forces.allFinite()) return all;
        all.setZero(static_cast<Eigen::Index>(reduced.size()));
        for (std::size_t d = 0; d < reduced.size(); ++d)
            if (reduced[d] >= 0) all[static_cast<Eigen::Index>(d)] = forces[reduced[d]];
        return all;
    }
};

LoadedPart::LoadedPart(const std::vector<double>& points, const std::vector<int>& tets, double E_mpa, double nu, const std::vector<int>& fixed_nodes,
                       const SteadyLoad& load, const std::vector<double>& reference_displacement, bool pressure_turns, int nodes_per_elem,
                       const SimCancelToken& cancel_token, const std::vector<int>& roller_dofs, const std::vector<BondSpring>& ties)
    : state_(new State{points, tets, E_mpa, nu, load, reference_displacement, nodes_per_elem, cancel_token}) {
    State& s = *state_;
    s.reduced = free_unknowns(points.size(), tets, fixed_nodes, roller_dofs, s.nfree);
    add_couplings(points, load, ties, s.reduced, s.springs, s.turns);
    if (pressure_turns) add_pressure(points, load, s.reduced, s.turns);
    s.spring.resize(s.nfree, s.nfree), s.turn.resize(s.nfree, s.nfree);
    s.spring.setFromTriplets(s.springs.begin(), s.springs.end());
    s.turn.setFromTriplets(s.turns.begin(), s.turns.end());
}
LoadedPart::~LoadedPart() = default;

std::vector<double> LoadedPart::movement(double factor) {
    State& s = *state_;
    if (!s.stable(s.reference, {factor, std::numeric_limits<double>::infinity()})) return {};
    Eigen::VectorXd forces(s.nfree);
    for (std::size_t d = 0; d < s.reduced.size(); ++d)
        if (s.reduced[d] >= 0) forces[s.reduced[d]] = s.load.nodal_forces[d];
    const Eigen::VectorXd moved = s.solve(std::move(forces));
    return {moved.data(), moved.data() + moved.size()};
}

double LoadedPart::gives_way_at(double yield_mpa, double most) {
    State& s = *state_;
    std::vector<double> rest;  // the movement at the highest load so far that holds, over that load
    const auto holds = [&](double factor) {
        // Under a higher load the metal is no stiffer. So what gives way in the state of a lower load does so here.
        std::vector<double> moved = rest.empty() ? s.reference : rest;
        const Softening further{factor, yield_mpa, true}, whole{factor, yield_mpa};
        if (!s.stable(moved, further) || !s.stable(moved, whole)) return false;
        // Where the metal softens, the part moves farther and the stress goes elsewhere. Each step adds the movement that the load left over makes
        // in the part as it was at the start. That alone gains little near the yield stress, so the last few steps are combined (Anderson's
        // mixing): with the weights, one in sum, that leave the least of their changes. Without an end to that there is no balance at this load.
        constexpr int kSteps = 30, kKept = 6;
        std::vector<Eigen::VectorXd> nexts, changes;
        for (int step = 0; step < kSteps; ++step) {
            Eigen::Map<Eigen::VectorXd> now(moved.data(), static_cast<Eigen::Index>(moved.size()));
            changes.push_back(s.solve(s.left_over(moved, whole)));
            if (changes.back().size() == 0) return false;
            nexts.push_back(now + changes.back());
            const bool settled = changes.back().norm() < 1e-3 * nexts.back().norm();
            if (nexts.size() > kKept) nexts.erase(nexts.begin()), changes.erase(changes.begin());
            const auto older = static_cast<Eigen::Index>(nexts.size()) - 1;
            now = nexts.back();
            if (settled) {
                if (!s.stable(moved, further)) return false;
                rest = std::move(moved);
                return true;
            }
            if (older > 0) {
                Eigen::MatrixXd apart(now.size(), older);
                for (Eigen::Index k = 0; k < older; ++k) apart.col(k) = changes.back() - changes[static_cast<std::size_t>(k)];
                const Eigen::VectorXd weights = apart.colPivHouseholderQr().solve(changes.back());
                for (Eigen::Index k = 0; k < older; ++k) now -= weights[k] * (nexts.back() - nexts[static_cast<std::size_t>(k)]);
            }
        }
        return false;
    };
    // Most parts hold the load that their own shapes gave, and then one step is all. Most others lose a few percent, so the steps down begin
    // small. Between a load that holds and one that does not, halves.
    constexpr double kClose = 8e-3;
    if (holds((1.0 - kClose) * most)) return most;
    double low = 0.0, high = (1.0 - kClose) * most, step = 0.05;
    while (high - low > kClose * high) {
        const double middle = low > 0.0 ? 0.5 * (low + high) : (1.0 - step) * high;
        (holds(middle) ? low : high) = middle;
        step = std::min(3.0 * step, 0.5);
        if (high < 1e-3 * most) break;
    }
    return 0.5 * (low + high);
}
}

// Modal FEA solver implementation — see fea_modal.h.
//
// Reuses the static solver's tet4 stiffness; adds the CONSISTENT tet4 mass matrix and a
// shift-invert generalized eigensolve. The eigenvalue->frequency conversion + the
// unit-max mode-shape normalization mirror engine/sim/fea_modal.py exactly.

#include "sim/fea_modal.h"
#include "sim/tet10_jacobian.h"
#include "sim/fea_eigen.h"
#include "sim/fea_element.h"
#include "sim/large_movement.h"
#include "sim/block_modes.h"
#include "sim/mass_matrix.h"
#include "sim/mesh_matrix.h"
#include "sim/two_level.h"

#include "sim/solver_threads.h"
#include "sim/spin_modes.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>

#include <Eigen/Dense>
#include <Eigen/SparseCore>
#include <Eigen/SparseCholesky>

#include "prof/phases.h"
#ifdef CHUDWARE_WITH_CHOLMOD
#include "sim/cholmod_llt.h"
#endif
#ifdef CHUDWARE_HAVE_OPENMP
#include <omp.h>
#endif

#include "sim/supernodal_llt.h"

#include <Spectra/MatOp/SparseSymMatProd.h>
#include <Spectra/SymGEigsSolver.h>
#include <Spectra/SymGEigsShiftSolver.h>

namespace chudware::sim {

namespace {

constexpr double kPi = 3.14159265358979323846;

// y = A x for a symmetric matrix with both its triangles stored: each y_i is one dot product, whichever thread does it.
class SymmetricMatrix {
public:
    using Scalar = double;
    explicit SymmetricMatrix(const Eigen::SparseMatrix<double>& A) : A_(A) {}
    Eigen::Index rows() const { return A_.rows(); }
    Eigen::Index cols() const { return A_.cols(); }
    void perform_op(const double* in, double* out) const {
        const int n = static_cast<int>(A_.cols());
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(static) if (A_.nonZeros() > 200000)
#endif
        for (int i = 0; i < n; ++i) {
            double sum = 0.0;
            for (Eigen::SparseMatrix<double>::InnerIterator it(A_, i); it; ++it) sum += it.value() * in[it.row()];
            out[i] = sum;
        }
    }

private:
    const Eigen::SparseMatrix<double>& A_;
};

class SymmetricProduct {
public:
    using Scalar = double;
    explicit SymmetricProduct(const MassMatrix& M) : M_(M), own_(M.own) {}
    Eigen::Index rows() const { return own_.rows(); }
    Eigen::Index cols() const { return own_.cols(); }
    void perform_op(const double* in, double* out) const {
        own_.perform_op(in, out);
        Eigen::Map<Eigen::VectorXd> y(out, rows());
        M_.add_carried(Eigen::Map<const Eigen::VectorXd>(in, rows()), y);
    }

private:
    const MassMatrix& M_;
    SymmetricMatrix own_;
};

#ifdef CHUDWARE_WITH_CHOLMOD
// Spectra shift-invert op backed by CHOLMOD supernodal LLT (P2). Spectra's stock
// SymShiftInvert factorizes (K - sigma*M) with Eigen's scalar single-threaded LDLT —
// the dominant modal cost on real meshes. sigma < 0 here (see the shift note below),
// so K - sigma*M = K + |sigma|*M is strictly SPD and CHOLMOD's LLT applies. Throws on
// factorization failure so the caller can fall back to the stock LDLT op.
class CholmodShiftInvert {
public:
    using Scalar = double;
    CholmodShiftInvert(const Eigen::SparseMatrix<double>& K,
                       const Eigen::SparseMatrix<double>& M)
        : K_(K), M_(M) {}
    Eigen::Index rows() const { return K_.rows(); }
    Eigen::Index cols() const { return K_.cols(); }
    void set_shift(const double& sigma) {
        if (sigma == 0.0) llt_.compute(K_);
        else {
            Eigen::SparseMatrix<double> A = K_ - sigma * M_;
            llt_.compute(A);
        }
        if (llt_.info() != Eigen::Success)
            throw std::runtime_error("CHOLMOD LLT of (K - sigma*M) failed");
    }
    void perform_op(const double* x_in, double* y_out) const {
        Eigen::Map<const Eigen::VectorXd> x(x_in, K_.rows());
        Eigen::Map<Eigen::VectorXd> y(y_out, K_.rows());
        y = llt_.solve(x);
    }
    void prepare_cholesky() {}
    void lower_triangular_solve(const double* input, double* output) const {
        llt_.lower_solve(input, output);
    }
    void upper_triangular_solve(const double* input, double* output) const {
        llt_.upper_solve(input, output);
    }

private:
    const Eigen::SparseMatrix<double>& K_;
    const Eigen::SparseMatrix<double>& M_;
    CholmodLLT llt_;
};
#endif

// The same shift-invert op on the in-tree supernodal LLT, for a build without
// SuiteSparse. Throws on a factorization failure so the caller falls back to LDLT. It inverts K - sigma*M.own, in the
// pattern that counts the modes with what M carries.
class SupernodalShiftInvert {
public:
    using Scalar = double;
    SupernodalShiftInvert(const Eigen::SparseMatrix<double>& K, const MassMatrix& M)
        : K_(K), M_(M), room_(M.border() > 0 ? K.rows() + M.border() : 0) {}
    Eigen::Index rows() const { return K_.rows(); }
    Eigen::Index cols() const { return K_.cols(); }
    void set_shift(const double& sigma) {
        Eigen::SparseMatrix<double> A = K_;
        if (sigma != 0.0) A = K_ - sigma * M_.own;
        A.makeCompressed();
        if (M_.carried) A = M_.with_border(A, sigma, true);
        if (!llt_.analyze(A, {}, M_.border()) || !llt_.factorize(A))
            throw std::runtime_error("supernodal LLT of (K - sigma*M) failed");
    }
    void perform_op(const double* x_in, double* y_out) const {
        double* x = room_.size() > 0 ? room_.data() : y_out;
        std::copy_n(x_in, K_.rows(), x);
        if (room_.size() > 0) room_.tail(M_.border()).setZero();
        llt_.solve_in_place(x);
        if (room_.size() > 0) std::copy_n(x, K_.rows(), y_out);
    }
    void prepare_cholesky() {}
    void lower_triangular_solve(const double* input, double* output) const {
        llt_.lower_solve(input, output);
    }
    void upper_triangular_solve(const double* input, double* output) const {
        llt_.upper_solve(input, output);
    }
    SupernodalLLT& pivots() { return llt_; }  // analyzed for the pattern of K - sigma*M

private:
    const Eigen::SparseMatrix<double>& K_;
    const MassMatrix M_;
    mutable Eigen::VectorXd room_;
    SupernodalLLT llt_;
};

class LdltShiftInvert {
public:
    using Scalar = double;
    LdltShiftInvert(const Eigen::SparseMatrix<double>& K,
                    const Eigen::SparseMatrix<double>& M) : K_(K), M_(M) {}
    Eigen::Index rows() const { return K_.rows(); }
    Eigen::Index cols() const { return K_.cols(); }
    void set_shift(const double& sigma) {
        if (sigma == 0.0) factor_.compute(K_);
        else {
            Eigen::SparseMatrix<double> A = K_ - sigma * M_;
            factor_.compute(A);
        }
        if (factor_.info() != Eigen::Success || !factor_.vectorD().allFinite() ||
            (factor_.vectorD().array() <= 0.0).any())
            throw std::runtime_error("shifted stiffness is not positive definite");
    }
    void perform_op(const double* input, double* output) const {
        Eigen::Map<const Eigen::VectorXd> x(input, rows());
        Eigen::Map<Eigen::VectorXd> y(output, rows());
        y = factor_.solve(x);
    }
    void prepare_cholesky() {
        inverse_sqrt_diagonal_ = factor_.vectorD().array().sqrt().inverse();
    }
    void lower_triangular_solve(const double* input, double* output) const {
        Eigen::Map<const Eigen::VectorXd> x(input, rows());
        Eigen::Map<Eigen::VectorXd> y(output, rows());
        y = factor_.permutationP() * x;
        factor_.matrixL().solveInPlace(y);
        y.array() *= inverse_sqrt_diagonal_.array();
    }
    void upper_triangular_solve(const double* input, double* output) const {
        Eigen::Map<const Eigen::VectorXd> x(input, rows());
        Eigen::Map<Eigen::VectorXd> y(output, rows());
        y = x.array() * inverse_sqrt_diagonal_.array();
        factor_.matrixU().solveInPlace(y);
        y = factor_.permutationPinv() * y;
    }
private:
    const Eigen::SparseMatrix<double>& K_;
    const Eigen::SparseMatrix<double>& M_;
    Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>> factor_;
    Eigen::VectorXd inverse_sqrt_diagonal_;
};

template <class Op>
bool solve_shifted(Op& op, Spectra::SparseSymMatProd<double>& metric, int modes,
                   double sigma, Eigen::VectorXd& values, Eigen::MatrixXd& vectors) {
    const int ncv = std::min<int>(op.rows(), std::max(3 * modes + 1, 30));
    Spectra::SymGEigsShiftSolver<Op, Spectra::SparseSymMatProd<double>,
                                 Spectra::GEigsMode::ShiftInvert>
        eigs(op, metric, modes, ncv, sigma);
    eigs.init();
    eigs.compute(Spectra::SortRule::LargestMagn,
                 10 * op.rows(), 1e-10, Spectra::SortRule::SmallestAlge);
    if (eigs.info() != Spectra::CompInfo::Successful) return false;
    values = eigs.eigenvalues();
    vectors = eigs.eigenvectors();
    return values.allFinite() && vectors.allFinite();
}


template <class Inverse>
bool solve_buckling_reciprocal(Inverse& inverse, const Eigen::SparseMatrix<double>& K,
                               const Eigen::SparseMatrix<double>& KG, int modes, int restarts,
                               Eigen::VectorXd& values, Eigen::MatrixXd& vectors, double& lowest) {
    // K_G phi = mu K phi, lambda = -1/mu. The zero-shift K inverse uses the
    // modal factor ladder, but the bounded reciprocal spectrum avoids the
    // lambda/(lambda-sigma) cluster at one in a non-compressive reference state.
    const int ncv = std::min<int>(K.rows(), std::max(3 * modes + 1, 60));
    // A dome or a thin tube has a hundred modes within a few percent of load. Seen from just below the lowest one they are far
    // apart: K phi = nu (K + s K_G) phi, nu = lambda / (lambda - s). The factorization succeeds only where no mode lies below s.
    const auto search_above = [&](double below) {
        for (int attempt = 0; attempt < 3; ++attempt, below *= 0.9) {
            try {
                SymmetricMatrix stiffness(K);
                Spectra::SymGEigsShiftSolver<Inverse, SymmetricMatrix, Spectra::GEigsMode::Buckling> eigs(inverse, stiffness, modes, ncv, -below);
                eigs.init();
                eigs.compute(Spectra::SortRule::LargestAlge, restarts, 1e-8, Spectra::SortRule::LargestAlge);
                if (eigs.info() != Spectra::CompInfo::Successful) return false;
                values = eigs.eigenvalues().cwiseInverse();  // those of K phi = -lambda K_G phi
                vectors = eigs.eigenvectors();
                return values.allFinite() && vectors.allFinite();
            } catch (const std::runtime_error&) {
                continue;  // a mode lies below
            }
        }
        return false;
    };
    constexpr double kBelow = 0.97;
    if (lowest > 0.0 && search_above(kBelow * lowest)) return true;
    lowest = 0.0;
    inverse.set_shift(0.0);
    inverse.prepare_cholesky();
    Spectra::SparseSymMatProd<double> geometric(KG);
    const auto search = [&](int count, int room, int rounds, double tolerance) {
        Spectra::SymGEigsSolver<Spectra::SparseSymMatProd<double>, Inverse, Spectra::GEigsMode::Cholesky> eigs(geometric, inverse, count, room);
        eigs.init();
        eigs.compute(Spectra::SortRule::SmallestAlge, rounds, tolerance, Spectra::SortRule::SmallestAlge);
        if (eigs.info() != Spectra::CompInfo::Successful) return false;
        values = eigs.eigenvalues();
        vectors = eigs.eigenvectors();
        return values.allFinite() && vectors.allFinite();
    };
    constexpr int kEasy = 2;  // rounds that suffice where the modes are well apart
    if (search(modes, ncv, std::min(restarts, kEasy), 1e-10)) return true;
    if (restarts <= kEasy) return false;
    if (search(1, std::min<int>(K.rows(), 60), 20, 1e-3) && values(0) < 0.0) {
        const double found = -1.0 / values(0);  // not below the lowest one
        if (search_above(kBelow * found)) {
            lowest = found;
            return true;
        }
        inverse.set_shift(0.0);
        inverse.prepare_cholesky();
    }
    return search(modes, ncv, restarts, 1e-10);
}

void lame(double E, double nu, double& lam, double& mu) {
    lam = E * nu / ((1.0 + nu) * (1.0 - 2.0 * nu));
    mu = E / (2.0 * (1.0 + nu));
}

Eigen::Matrix<double, 6, 6> elasticity(double lam, double mu) {
    Eigen::Matrix<double, 6, 6> C = Eigen::Matrix<double, 6, 6>::Zero();
    C(0, 0) = C(1, 1) = C(2, 2) = lam + 2 * mu;
    C(0, 1) = C(0, 2) = C(1, 0) = C(1, 2) = C(2, 0) = C(2, 1) = lam;
    C(3, 3) = C(4, 4) = C(5, 5) = mu;
    return C;
}

bool tet4_B(const std::array<Eigen::Vector3d, 4>& ep, Eigen::Matrix<double, 6, 12>& B,
            double& vol) {
    Eigen::Matrix4d T;
    for (int j = 0; j < 4; ++j) {
        T(j, 0) = 1.0; T(j, 1) = ep[j].x(); T(j, 2) = ep[j].y(); T(j, 3) = ep[j].z();
    }
    vol = std::abs(T.determinant()) / 6.0;
    if (vol <= 0.0) return false;
    Eigen::Matrix4d Tinv = T.inverse();
    if (!Tinv.allFinite()) { vol = 0.0; return false; }
    Eigen::Matrix<double, 3, 4> dN = Tinv.block<3, 4>(1, 0);
    B.setZero();
    for (int j = 0; j < 4; ++j) {
        int col = j * 3;
        B(0, col + 0) = dN(0, j);
        B(1, col + 1) = dN(1, j);
        B(2, col + 2) = dN(2, j);
        B(3, col + 0) = dN(1, j); B(3, col + 1) = dN(0, j);
        B(4, col + 1) = dN(2, j); B(4, col + 2) = dN(1, j);
        B(5, col + 0) = dN(2, j); B(5, col + 2) = dN(0, j);
    }
    return true;
}

// ── tet10 (quadratic) element helpers ───────────────────────────────────────────────
// Node ordering MIRRORS fea_static.cpp's validated tet10_dN exactly (corners 0-3, then
// edges {0,1},{1,2},{2,0},{3,0},{3,2},{3,1}) so the stiffness here matches the static
// solver and the consistent mass below uses the SAME shape functions.
Eigen::Matrix<double, 10, 3> tet10_dN(double r, double s, double t) {
    const double L0 = 1.0 - r - s - t, L1 = r, L2 = s, L3 = t;
    const Eigen::Vector3d g0(-1.0, -1.0, -1.0), g1(1.0, 0.0, 0.0),
        g2(0.0, 1.0, 0.0), g3(0.0, 0.0, 1.0);
    Eigen::Matrix<double, 10, 3> dN;
    dN.row(0) = (4.0 * L0 - 1.0) * g0.transpose();
    dN.row(1) = (4.0 * L1 - 1.0) * g1.transpose();
    dN.row(2) = (4.0 * L2 - 1.0) * g2.transpose();
    dN.row(3) = (4.0 * L3 - 1.0) * g3.transpose();
    dN.row(4) = (4.0 * (L0 * g1 + L1 * g0)).transpose();  // edge {0,1}
    dN.row(5) = (4.0 * (L1 * g2 + L2 * g1)).transpose();  // edge {1,2}
    dN.row(6) = (4.0 * (L2 * g0 + L0 * g2)).transpose();  // edge {2,0}
    dN.row(7) = (4.0 * (L3 * g0 + L0 * g3)).transpose();  // edge {3,0}
    dN.row(8) = (4.0 * (L3 * g2 + L2 * g3)).transpose();  // edge {3,2}
    dN.row(9) = (4.0 * (L3 * g1 + L1 * g3)).transpose();  // edge {3,1}
    return dN;
}

// 4-point degree-2 tet rule (exact for the tet10 stiffness integrand B^T C B).
struct TetGauss4 {
    double pt[4][3];
    double w[4];
    TetGauss4() {
        const double a = 0.5854101966249685, b = 0.1381966011250105;
        const double P[4][3] = {{a, b, b}, {b, a, b}, {b, b, a}, {b, b, b}};
        for (int g = 0; g < 4; ++g) {
            for (int k = 0; k < 3; ++k) pt[g][k] = P[g][k];
            w[g] = 1.0 / 24.0;
        }
    }
};

bool tet10_B_at(const std::array<Eigen::Vector3d, 10>& ep, double r, double s, double t,
                Eigen::Matrix<double, 6, 30>& B, double& detJ) {
    const Eigen::Matrix<double, 10, 3> dNrst = tet10_dN(r, s, t);
    Eigen::Matrix3d J = Eigen::Matrix3d::Zero();
    for (int n = 0; n < 10; ++n) J += ep[n] * dNrst.row(n);
    detJ = J.determinant();
    if (!(std::abs(detJ) > 0.0)) return false;
    Eigen::Matrix3d Jinv = J.inverse();
    if (!Jinv.allFinite()) return false;
    const Eigen::Matrix<double, 10, 3> dNxyz = dNrst * Jinv;
    B.setZero();
    for (int n = 0; n < 10; ++n) {
        const int col = n * 3;
        const double dx = dNxyz(n, 0), dy = dNxyz(n, 1), dz = dNxyz(n, 2);
        B(0, col + 0) = dx;
        B(1, col + 1) = dy;
        B(2, col + 2) = dz;
        B(3, col + 0) = dy; B(3, col + 1) = dx;
        B(4, col + 1) = dz; B(4, col + 2) = dy;
        B(5, col + 0) = dz; B(5, col + 2) = dx;
    }
    return true;
}

}  // namespace

// Consistent tet10 mass for a quadratic isoparametric element. For curved elements det(J)
// varies over the element and cannot be pulled out as one scalar volume multiplier: doing so
// preserves total mass but puts it on the wrong nodes. A 5x5x5 Gauss-Legendre Duffy rule is
// degree-7 exact after the cube-to-tet Jacobian, covering N_i*N_j (degree 4) times detJ
// (degree <=3). Straight elements produce the same closed-form matrix to roundoff.
Eigen::Matrix<double, 10, 10> tet10_mass(
    double rho, const std::array<Eigen::Vector3d, 10>& ep) {
    static constexpr double x[5] = {
        0.0469100770306680, 0.2307653449471585, 0.5,
        0.7692346550528415, 0.9530899229693320};
    static constexpr double w[5] = {
        0.1184634425280945, 0.2393143352496832, 0.2844444444444444,
        0.2393143352496832, 0.1184634425280945};
    Eigen::Matrix<double, 10, 10> M = Eigen::Matrix<double, 10, 10>::Zero();
    double jacobian_sign = 0.0;
    for (int iu = 0; iu < 5; ++iu)
        for (int iv = 0; iv < 5; ++iv)
            for (int iw = 0; iw < 5; ++iw) {
                const double u = x[iu], v = x[iv], q = x[iw];
                const double r = u;
                const double s = (1.0 - u) * v;
                const double t = (1.0 - u) * (1.0 - v) * q;
                const double L[4] = {1.0 - r - s - t, r, s, t};
                Eigen::Matrix<double, 10, 1> N;
                for (int i = 0; i < 4; ++i) N(i) = L[i] * (2.0 * L[i] - 1.0);
                N(4) = 4.0 * L[0] * L[1];
                N(5) = 4.0 * L[1] * L[2];
                N(6) = 4.0 * L[2] * L[0];
                N(7) = 4.0 * L[3] * L[0];
                N(8) = 4.0 * L[3] * L[2];
                N(9) = 4.0 * L[3] * L[1];
                const Eigen::Matrix<double, 10, 3> dNrst = tet10_dN(r, s, t);
                Eigen::Matrix3d J = Eigen::Matrix3d::Zero();
                for (int n = 0; n < 10; ++n) J += ep[n] * dNrst.row(n);
                const double detJ = J.determinant();
                if (!std::isfinite(detJ) || !(std::abs(detJ) > 0.0) ||
                    (jacobian_sign != 0.0 &&
                     jacobian_sign * detJ <= 0.0))
                    return Eigen::Matrix<double, 10, 10>::Zero();
                jacobian_sign = detJ;
                const double dV = std::abs(detJ) * (1.0 - u) * (1.0 - u) *
                                  (1.0 - v) * w[iu] * w[iv] * w[iw];
                M.noalias() += (rho * dV) * (N * N.transpose());
            }
    return M;
}

bool fea_shift_invert(const Eigen::SparseMatrix<double>& K,
                      const Eigen::SparseMatrix<double>& M, int n_modes,
                      double sigma, bool buckling,
                      Eigen::VectorXd& values, Eigen::MatrixXd& vectors, int restarts, double* lowest) {
    double known = lowest ? *lowest : 0.0;
    cap_solver_threads_for_host();
    Spectra::SparseSymMatProd<double> metric(buckling ? K : M);
    auto solve = [&](auto& op) {
        if (!buckling) return solve_shifted(op, metric, n_modes, sigma, values, vectors);
        const bool found = solve_buckling_reciprocal(op, K, M, n_modes, restarts, values, vectors, known);
        if (lowest) *lowest = known;
        return found;
    };
#ifdef CHUDWARE_WITH_CHOLMOD
    try {
        CholmodShiftInvert op(K, M);
        return solve(op);
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception&) {}
#else
    try {
        SupernodalShiftInvert op(K, M);
        return solve(op);
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception&) {}
#endif
    try {
        LdltShiftInvert op(K, M);
        return solve(op);
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception&) {
        return false;
    }
}

namespace {

// The modes of K x = lambda M x from the lowest up, at least as many as asked for when `converged`.
struct LowestModes {
    Eigen::VectorXd values;
    Eigen::MatrixXd vectors;  // x' M x = 1
    bool converged = false;
    bool counted = false;     // proven to be every mode up to the last one
    bool searched_twice = false;  // instead, a second search from other shapes found none that was missing
    int missing = 0;          // how many are known to lie among them that could not be found
};

// (K - sigma M)^-1 from that of K - sigma M.own, by Woodbury's identity.
template <class Op>
struct WithCarried {
    using Scalar = double;
    const Op& op;
    const MassMatrix& M;
    Eigen::MatrixXd by_them, back;
    WithCarried(const Op& own, const MassMatrix& mass, double sigma) : op(own), M(mass) {
        if (!M.carried) return;
        by_them.resize(rows(), M.border());
        for (Eigen::Index c = 0; c < by_them.cols(); ++c) op.perform_op(M.carried->col(c).data(), by_them.col(c).data());
        const Eigen::MatrixXd one = Eigen::MatrixXd::Identity(M.border(), M.border());
        back = sigma * (one - sigma * (M.carried->transpose() * by_them)).partialPivLu().solve(one);
    }
    Eigen::Index rows() const { return op.rows(); }
    Eigen::Index cols() const { return op.cols(); }
    void perform_op(const double* in, double* out) const {
        op.perform_op(in, out);
        if (!M.carried) return;
        Eigen::Map<Eigen::VectorXd> y(out, rows());
        const Eigen::VectorXd moved = back * (M.carried->transpose() * y);
        y.noalias() += by_them * moved;
    }
};

// The inverse, factored once for every search, without the modes that are known already.
template <class Op>
struct WithoutKnown {
    using Scalar = double;
    const Op& op;
    Eigen::MatrixXd known, weighted;  // M known
    Eigen::Index rows() const { return op.rows(); }
    Eigen::Index cols() const { return op.cols(); }
    void set_shift(const double&) {}
    void perform_op(const double* in, double* out) const {
        op.perform_op(in, out);
        Eigen::Map<Eigen::VectorXd> y(out, rows());
        for (int pass = 0; pass < 2 && known.cols() > 0; ++pass) y -= known * (weighted.transpose() * y);
    }
};

// Where to count so that everything below is known: in the widest gap between two found modes, from the one after
// `count` on. Empty when there is none. `clear` is the least width of a gap, in the units of the eigenvalues.
std::vector<double> places_above(const Eigen::VectorXd& values, int count, double clear) {
    int best = -1;
    double widest = 1e-3;
    for (int i = count - 1; i + 1 < values.size(); ++i) {
        const double gap = values(i + 1) - values(i), share = gap / std::max(std::abs(values(i + 1)), clear);
        if (gap > clear && share > widest) best = i, widest = share;
    }
    if (best < 0) return {};
    const double from = values(best), width = values(best + 1) - from;
    return {from + 0.5 * width, from + 0.35 * width, from + 0.65 * width};
}

// Just below the `count`-th mode and those that equal it. With none missing below here, the first `count` values are
// right, whichever of the equal ones they belong to.
double place_below(const Eigen::VectorXd& values, int count, double clear) {
    int first = count - 1;
    const auto step = [&](int i) { return std::max(1e-4 * std::abs(values(i)), clear); };
    while (first > 0 && values(first) - values(first - 1) <= step(first)) --first;
    return values(first) - 0.5 * step(first);
}

// K - place M with a border for what M carries (MassMatrix::with_border).
Eigen::SparseMatrix<double> shifted_by(const Eigen::SparseMatrix<double>& K, const MassMatrix& M, double place) {
    Eigen::SparseMatrix<double> shifted = K - place * M.own;
    shifted.makeCompressed();
    return M.carried ? M.with_border(shifted, place) : shifted;
}

// How many modes lie below `place`, -1 when that cannot be told. `pivots` is analyzed for the pattern of `shifted_by`. The
// count is that of a matrix which differs from this one by rounding, and `off` is how far that can move a mode.
int count_below(SupernodalLLT& pivots, const Eigen::SparseMatrix<double>& K, const MassMatrix& M, double place, double scale, double& off) {
    double growth = 0.0, border_growth = 0.0;
    const int negative = pivots.negative_eigenvalues(shifted_by(K, M, place), growth, 0, &border_growth);
    // Rounding in the border changes the carried masses by that part of them, and so moves a mode by no larger a part.
    off = 100.0 * std::numeric_limits<double>::epsilon() * (growth * scale + (M.carried ? border_growth * std::abs(place) : 0.0));
    return negative < 0 ? -1 : negative - (place < 0.0 ? M.border() : 0);
}

// The same, and -1 too when one of the modes `values` is that close.
int modes_below(SupernodalLLT& pivots, const Eigen::SparseMatrix<double>& K, const MassMatrix& M,
                const Eigen::VectorXd& values, double place, double scale) {
    prof::phases::PhaseScope counting("solve.count");
    double off = 0.0;
    const int below = count_below(pivots, K, M, place, scale, off);
    return off < (values.array() - place).abs().minCoeff() ? below : -1;
}

// Up to `wanted` of the lowest modes beside the known ones, by block Lanczos: it starts from as many vectors as there are
// modes to find, so equal ones come together. Appends those that converged; false when none did.
template <class Op>
bool search_rest(const Op& op, const MassMatrix& M, double sigma, int wanted, std::mt19937& random,
                 LowestModes& modes, const std::function<bool()>& cancelled) {
    const Eigen::Index n = M.own.rows(), had = modes.values.size();
    const Eigen::Index size = std::min<Eigen::Index>(wanted, n - had);
    if (size < 1) return false;
    const Eigen::MatrixXd known = modes.vectors, weighted = M * known;
    Eigen::MatrixXd start(n, size);
    for (double& x : start.reshaped()) x = static_cast<double>(random()) / 4294967295.0 - 0.5;
    constexpr int kSteps = 5, kRestarts = 40;
    constexpr double kTolerance = 1e-7;  // of a shape; the frequency is off by about its square
    for (int restart = 0; restart < kRestarts; ++restart) {
        // Q' M Q = 1 and AQ = (K - sigma M)^-1 M Q.
        const Eigen::Index room = std::min<Eigen::Index>(size * kSteps, n - had);
        Eigen::MatrixXd Q(n, room), MQ(n, room), AQ(n, room);
        Eigen::Index filled = 0, done = 0;
        const auto add = [&](Eigen::VectorXd x) {
            if (filled == room) return;
            const double before = std::sqrt(std::max(0.0, x.dot(M * x)));
            for (int pass = 0; pass < 3; ++pass) {
                x -= known * (weighted.transpose() * x);
                x -= Q.leftCols(filled) * (MQ.leftCols(filled).transpose() * x);
            }
            const Eigen::VectorXd mx = M * x;
            const double length = std::sqrt(std::max(0.0, x.dot(mx)));
            if (!(length > 1e-12 * before) || !std::isfinite(length)) return;
            Q.col(filled) = x / length;
            MQ.col(filled++) = mx / length;
        };
        for (Eigen::Index i = 0; i < size; ++i) add(start.col(i));
        for (; done < filled; ++done) {
            if (cancelled()) return false;
            Eigen::VectorXd y(n);
            op.perform_op(MQ.col(done).data(), y.data());
            y -= known * (weighted.transpose() * y);
            AQ.col(done) = y;
            add(std::move(y));
        }
        if (filled == 0) return false;
        const Eigen::MatrixXd T = MQ.leftCols(filled).transpose() * AQ.leftCols(filled);
        const Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> small(0.5 * (T + T.transpose()));
        if (small.info() != Eigen::Success) return false;
        const Eigen::Index take = std::min(size, filled);
        const Eigen::MatrixXd turn = small.eigenvectors().rightCols(take).rowwise().reverse();
        const Eigen::VectorXd inverse = small.eigenvalues().tail(take).reverse();
        const Eigen::MatrixXd X = Q.leftCols(filled) * turn, AX = AQ.leftCols(filled) * turn;
        Eigen::Index good = 0;  // from the lowest up, without a gap
        for (; good < take && inverse(good) > 0.0; ++good) {
            const Eigen::VectorXd off = AX.col(good) - inverse(good) * X.col(good);
            if (!(std::sqrt(std::max(0.0, off.dot(M * off))) <= kTolerance * inverse(good))) break;
        }
        if (good < take && !(good > 0 && restart + 1 == kRestarts)) {
            start.leftCols(take) = X;
            for (Eigen::Index i = take; i < size; ++i)
                for (double& x : start.col(i)) x = static_cast<double>(random()) / 4294967295.0 - 0.5;
            continue;
        }
        Eigen::VectorXd values(had + good);
        Eigen::MatrixXd vectors(n, had + good);
        values << modes.values, (sigma + inverse.head(good).array().inverse()).matrix();
        vectors << known, X.leftCols(good);
        std::vector<int> order(static_cast<std::size_t>(had + good));
        std::iota(order.begin(), order.end(), 0);
        std::stable_sort(order.begin(), order.end(), [&](int i, int j) { return values(i) < values(j); });
        modes.values = values(order);
        modes.vectors = vectors(Eigen::all, order);
        return true;
    }
    return false;
}

// Lanczos starts from one vector, and what that vector lacks it cannot find: of equal frequencies it can return one and
// go on to higher modes as if they were the next. So the modes below a place in between are counted, by the signs of
// the pivots of K - place M, and the search is repeated without the known ones until none is missing (P13).
template <class Op>
LowestModes search_modes(Op& own_op, const Eigen::SparseMatrix<double>& K, const MassMatrix& M, int count,
                         double sigma, double scale, const Eigen::MatrixXd& rigid, const SimCancelToken& cancel) {
    LowestModes out;
    out.values.setZero(rigid.cols());
    out.vectors = rigid;
    const int n = static_cast<int>(K.rows());
    const auto cancelled = [&] { return cancel && cancel->load(std::memory_order_relaxed); };
    SymmetricProduct metric(M);
    std::mt19937 random(1);
    {
        prof::phases::PhaseScope factoring("solve.factor");
        own_op.set_shift(sigma);
    }
    const WithCarried<Op> op(own_op, M, sigma);
    const auto search = [&](int wanted) {
        prof::phases::PhaseScope searching("solve.search");
        const int known = static_cast<int>(rigid.cols());
        wanted = std::min(wanted, n - known - 2);
        if (wanted < 1) return false;
        WithoutKnown<WithCarried<Op>> rest{op, rigid, M * rigid};
        Spectra::SymGEigsShiftSolver<WithoutKnown<WithCarried<Op>>, SymmetricProduct, Spectra::GEigsMode::ShiftInvert>
            eigs(rest, metric, wanted, std::min(n - known, std::max(3 * wanted + 1, 30)), sigma);
        Eigen::VectorXd start(n);
        for (double& x : start) x = static_cast<double>(random()) / 4294967295.0 - 0.5;
        if (known > 0) start -= rigid * (rest.weighted.transpose() * start);
        eigs.init(start.data());
        eigs.compute(Spectra::SortRule::LargestMagn, 1000, 1e-10, Spectra::SortRule::SmallestAlge);
        if (eigs.info() != Spectra::CompInfo::Successful || !eigs.eigenvalues().allFinite() || !eigs.eigenvectors().allFinite())
            return false;
        out.values.conservativeResize(known + wanted);
        out.values.tail(wanted) = eigs.eigenvalues();
        out.vectors.conservativeResize(n, known + wanted);
        out.vectors.rightCols(wanted) = eigs.eigenvectors();
        return true;
    };
    // A few more than asked for show where the next gap is.
    const int beside = std::max(0, count - static_cast<int>(rigid.cols()));
    if (!search(beside + 3)) search(beside);
    out.converged = out.values.size() >= std::min(count, n - 2);
    if (!out.converged || cancelled()) return out;

    SupernodalLLT own;
    SupernodalLLT* pivots = &own;
    if constexpr (std::is_same_v<Op, SupernodalShiftInvert>) {
        pivots = &own_op.pivots();
    } else if (!own.analyze(shifted_by(K, M, sigma), {}, M.border())) {
        return out;
    }
    const double clear = 1e-12 * scale;
    const auto count_below = [&](double place) { return modes_below(*pivots, K, M, out.values, place, scale); };
    const auto found_below = [&](double place) { return static_cast<int>((out.values.array() < place).count()); };
    const auto keep = [&](int modes) {  // what is above the place of a count may have gaps
        out.counted = true;
        out.missing = 0;
        out.values.conservativeResize(modes);
        out.vectors.conservativeResize(Eigen::NoChange, modes);
        return out;
    };
    count = std::min<int>(count, static_cast<int>(out.values.size()));
    double place = 0.0;
    int below = -1;
    for (const double at : places_above(out.values, count, clear)) {
        if (cancelled()) return out;
        if ((below = count_below(at)) >= 0) {
            place = at;
            break;
        }
    }
    const auto complete = [&] { return below >= 0 && found_below(place) == below; };
    if (complete()) return keep(below);
    for (double lowest = std::numeric_limits<double>::infinity();;) {
        if (cancelled()) return out;
        if (const double at = place_below(out.values, count, clear); at < lowest) {
            lowest = at;
            const int under = count_below(at);
            if (under >= 0 && found_below(at) == under) return keep(count);
            if (under >= 0) place = at, below = under;
        }
        if (below < 0) return out;
        out.missing = std::max(0, below - found_below(place));
        if (out.missing == 0) return out;  // more than there are: rounding is in the way
        if (!search_rest(op, M, sigma, std::min(out.missing, 40), random, out, cancelled)) return out;
        if (complete()) return keep(std::max(below, count));  // the last may be among those just above the place
    }
}

LowestModes lowest_modes(const Eigen::SparseMatrix<double>& K, const MassMatrix& M, int count, double sigma,
                         double scale, const Eigen::MatrixXd& rigid, const SimCancelToken& cancel) {
    cap_solver_threads_for_host();
#ifdef CHUDWARE_WITH_CHOLMOD
    try {
        CholmodShiftInvert op(K, M.own);
        return search_modes(op, K, M, count, sigma, scale, rigid, cancel);
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception&) {}
#else
    try {
        SupernodalShiftInvert op(K, M);
        return search_modes(op, K, M, count, sigma, scale, rigid, cancel);
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception&) {}
#endif
    try {
        LdltShiftInvert op(K, M.own);
        return search_modes(op, K, M, count, sigma, scale, rigid, cancel);
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception&) {
        return {};
    }
}

}  // namespace

int fea_most_modes(int n_dof) {
    return static_cast<int>(std::clamp(1.2e7 / std::max(n_dof, 1), 20.0, 1.0 * kMostModes));
}

uint64_t fea_modal_storage_bytes(const std::vector<int>& elements, int nodes_per_elem, uint64_t n_nodes, int n_modes,
                                 const std::vector<std::array<int, 2>>& coupled, bool turns) {
    const uint64_t direct = fea_direct_storage_bytes(elements, nodes_per_elem, n_nodes, coupled);
    if (direct == 0) return 0;
    const double blocks = 2.0 * static_cast<double>(fea_node_pairs(elements, nodes_per_elem, n_nodes) + coupled.size()) + static_cast<double>(n_nodes);
    const double stiffness = 9.0 * blocks * (sizeof(double) + sizeof(int));  // the mass has a third of the entries of the elements
    // One factor at a time, which `direct` covers with the stiffness and its shifted copy. Beside it the mass with and without
    // what is attached, the stiffness of a load, the next shifted copy while it is made, and the vectors of the search.
    const double vectors = 3.0 * static_cast<double>(n_nodes) * sizeof(double) * (std::max(30, 3 * n_modes + 10) + 4.0 * n_modes);
    const double solve = (turns ? 2.0 : 1.0) * static_cast<double>(direct) + 1.25 * (3.0 * stiffness + vectors);
    return solve >= 1.8e19 ? UINT64_MAX : static_cast<uint64_t>(solve);
}

uint64_t fea_modal_search_storage_bytes(const std::vector<int>& elements, uint64_t n_nodes, int n_modes,
                                        const std::vector<std::array<int, 2>>& coupled) {
    const uint64_t pairs = fea_node_pairs(elements, 10, n_nodes);
    const uint64_t levels = pairs > 0 ? fea_two_level_storage_bytes(elements, n_nodes, pairs, coupled) : 0;
    if (levels == 0) return 0;
    const double stiffness = 9.0 * (2.0 * static_cast<double>(pairs) + static_cast<double>(n_nodes)) * (sizeof(double) + sizeof(int));
    // `levels` holds the stiffness and its preconditioner. Beside them the mass with and without what is attached, a shifted
    // copy of the stiffness, and the shapes of the search with all that is made of them.
    const double vectors = 3.0 * static_cast<double>(n_nodes) * sizeof(double) * 24.0 * block_modes_size(n_modes);
    const double solve = static_cast<double>(levels) + 1.25 * (2.0 * stiffness + vectors);
    return solve >= 1.8e19 ? UINT64_MAX : static_cast<uint64_t>(solve);
}

FeaModalResult fea_modal_solve(const std::vector<double>& points, const std::vector<int>& tets,
                               double E_mpa, double nu, double density_g_cm3,
                               const std::vector<int>& fixed_nodes, int n_modes,
                               int nodes_per_elem, const SimCancelToken& cancel_token,
                               const std::vector<FeaAttachedMass>& attached,
                               const FeaMaterials& materials,
                               const std::vector<BondSpring>& ties,
                               const std::optional<Eigen::Vector3d>& steady_direction,
                               const std::optional<SteadyLoad>& load,
                               const std::vector<int>& roller_dofs, double up_to_hz,
                               const std::vector<RowSpring>& joints, double mass_percent,
                               const std::vector<Eigen::Vector3d>& more_directions, bool only_shapes,
                               const std::vector<double>& swinging_force, bool little_memory) {
    FeaModalResult res;
    const int n_nodes = static_cast<int>(points.size() / 3);
    const int n_dof = n_nodes * 3;
    res.n_nodes = n_nodes;
    res.n_dof = n_dof;
    auto cancelled = [&]() {
        return cancel_token && cancel_token->load(std::memory_order_relaxed);
    };
    auto cancel_result = [&]() {
        res.error = "fea_modal: cancelled";
        return res;
    };
    if (cancelled()) return cancel_result();
    if (n_nodes == 0 || tets.empty()) { res.error = "fea_modal: empty mesh"; return res; }
    if (points.size() % 3 != 0) {
        res.error = "fea_modal: points length must be divisible by 3";
        return res;
    }
    if (nodes_per_elem != 4 && nodes_per_elem != 10) {
        res.error = "fea_modal: nodes_per_elem must be 4 (tet4) or 10 (tet10)";
        return res;
    }
    if (tets.size() % static_cast<size_t>(nodes_per_elem) != 0) {
        res.error = "fea_modal: tets length must be divisible by nodes_per_elem";
        return res;
    }
    if (n_modes <= 0) {
        res.error = "fea_modal: n_modes must be > 0";
        return res;
    }
    if (load && (nodes_per_elem != 10 ||
                 load->nodal_forces.size() != static_cast<size_t>(n_dof))) {
        res.error = "fea_modal: the frequencies of a loaded part need quadratic elements and one "
                    "force per degree of freedom";
        return res;
    }
    const bool turns = load && !load->spin.isZero(0.0);
    if (turns && (steady_direction || !load->spin.allFinite())) {
        res.error = "fea_modal: a part that turns needs a finite speed, and its supports cannot shake";
        return res;
    }
    if (!(mass_percent >= 0.0 && mass_percent < 100.0) || (mass_percent > 0.0 && (turns || (fixed_nodes.empty() && roller_dofs.empty())))) {
        res.error = "fea_modal: a share of the mass is above 0 and below 100 %, and needs supports and a part that does not turn";
        return res;
    }
    const bool mixed = !materials.materials.empty();
    if (materials.elem_material.size() !=
        (mixed ? tets.size() / static_cast<size_t>(nodes_per_elem) : 0)) {
        res.error = "fea_modal: material index map must match the element count";
        return res;
    }
    struct Constants {
        Eigen::Matrix<double, 6, 6> C;
        double density;  // g/mm^3
    };
    std::vector<Constants> constants;
    for (const FeaMaterial& m : mixed ? materials.materials
                                      : std::vector<FeaMaterial>{{E_mpa, nu, 0.0, density_g_cm3}}) {
        if (!std::isfinite(m.E_mpa) || m.E_mpa <= 0.0 || !std::isfinite(m.nu) || m.nu <= -1.0 ||
            m.nu >= 0.5 || !std::isfinite(m.density_g_cm3) || m.density_g_cm3 <= 0.0) {
            res.error = "fea_modal: material requires finite E>0, -1<nu<0.5 and density>0";
            return res;
        }
        double lam, mu;
        lame(m.E_mpa, m.nu, lam, mu);
        constants.push_back({elasticity(lam, mu), m.density_g_cm3 * 1e-3});
        if (m.stiffness_mpa) constants.back().C = Eigen::Map<const Eigen::Matrix<double, 6, 6>>(m.stiffness_mpa->data());
        if (!constants.back().C.allFinite()) {
            res.error = "fea_modal: material constants overflowed";
            return res;
        }
    }
    for (uint16_t index : materials.elem_material)
        if (index >= constants.size()) {
            res.error = "fea_modal: element material index out of range";
            return res;
        }
    for (const BondSpring& tie : ties)
        if (tie.a < 0 || tie.a >= n_nodes || tie.b < 0 || tie.b >= n_nodes ||
            !tie.valid()) {
            res.error = "fea_modal: invalid bonded tie";
            return res;
        }
    for (const RowSpring& joint : joints)
        if (joint.row.empty() || !std::isfinite(joint.k) || joint.k < 0.0 ||
            std::any_of(joint.row.begin(), joint.row.end(),
                        [&](const auto& w) { return w.first < 0 || w.first >= n_dof || !std::isfinite(w.second); })) {
            res.error = "fea_modal: invalid joint spring";
            return res;
        }
    for (double x : points) {
        if (!std::isfinite(x)) {
            res.error = "fea_modal: mesh coordinates must be finite";
            return res;
        }
    }
    for (int nid : tets) {
        if (nid < 0 || nid >= n_nodes) {
            res.error = "fea_modal: element node index out of range";
            return res;
        }
    }
    for (int nid : fixed_nodes) {
        if (nid < 0 || nid >= n_nodes) {
            res.error = "fea_modal: fixed node index out of range";
            return res;
        }
    }
    for (int d : roller_dofs) {
        if (d < 0 || d >= n_dof) {
            res.error = "fea_modal: held direction index out of range";
            return res;
        }
    }

    auto constants_of = [&](int e) -> const Constants& {
        return constants[mixed ? materials.elem_material[static_cast<size_t>(e)] : 0];
    };
    auto node_pt = [&](int nid) {
        return Eigen::Vector3d(points[nid * 3], points[nid * 3 + 1], points[nid * 3 + 2]);
    };
    const int n_tets = static_cast<int>(tets.size() / nodes_per_elem);

    std::vector<char> fixed(n_dof, 0);
    for (int nid : fixed_nodes)
        if (nid >= 0 && nid < n_nodes)
            for (int k = 0; k < 3; ++k) fixed[nid * 3 + k] = 1;
    for (int d : roller_dofs) fixed[d] = 1;
    std::vector<int> reduced(n_dof, -1);
    int n_free = 0;
    for (int d = 0; d < n_dof; ++d)
        if (!fixed[d]) reduced[d] = n_free++;
    if (little_memory && (turns || nodes_per_elem != 10)) { res.error = "fea_modal: a part that turns, or four-node elements, need the direct solver"; return res; }
    if (n_free < 3) { res.error = "fea_modal: too few free DOFs"; return res; }
    // The rows of what is held give the force of the supports: (K - w^2 M) phi there.
    std::vector<int> held_row(n_dof, -1);
    if (steady_direction || !swinging_force.empty())
        for (int d = 0; d < n_dof; ++d)
            if (fixed[d]) held_row[d] = static_cast<int>(res.held_dofs.size()), res.held_dofs.push_back(d);
    const int n_held = static_cast<int>(res.held_dofs.size());
    std::vector<Eigen::Triplet<double>> held_k, held_m;
    Eigen::Matrix<double, Eigen::Dynamic, 3> held_moved = Eigen::Matrix<double, Eigen::Dynamic, 3>::Zero(n_held, 3);
    const auto entry = [&](std::vector<Eigen::Triplet<double>>& free, std::vector<Eigen::Triplet<double>>& held, int row, int column, double value) {
        const int c = reduced[column];
        if (c < 0) return;
        if (reduced[row] >= 0) free.emplace_back(reduced[row], c, value);
        else if (held_row[row] >= 0) held.emplace_back(held_row[row], c, value);
    };

    // Reduced free-free K + CONSISTENT M. A consistent mass matrix (vs the old diagonal-
    // lumped one) restores the near-degenerate first bending PAIR on a square cross-section
    // and removes the systematic low-frequency bias a lumped mass introduces on a coarse
    // tet mesh. For tet4 the consistent block for a node pair (a,b) is rho*V/20*(1+delta_ab);
    // for tet10 (2nd-order) both K and M are integrated/derived from the quadratic shape
    // functions — far more accurate in bending, which is the real cure for the square-section
    // split + low reading (Bug N-1).
    std::optional<prof::phases::PhaseScope> phase(std::in_place, "solve.assemble");
    const int threads = chudware::governor::plan_for(0, "fea_solver", governed_solver_threads(n_free < 60000 ? 4 : 8)).workers;
    const int npe = nodes_per_elem;
    std::vector<Eigen::Triplet<double>> trips;  // what springs add to the elements
    Eigen::SparseMatrix<double> Kff, own_mass;          // the latter of the part, without the attached ones
    const MeshMatrix mesh(tets, npe, reduced, n_free);
    if (!mesh.every_axis(Kff) || !mesh.same_axis(own_mass)) {
        res.error = "fea_modal: the mesh has more entries than an index can count. Use larger elements.";
        return res;
    }
    // Mass each free DOF feels when the whole body moves rigidly by one of six motions (the columns): along x, y and z,
    // and turning about them through `about`. The sums are over ALL nodes, fixed ones included, because a moving base
    // carries them. `whole_mass` is the mass matrix of those six motions.
    Eigen::Matrix<double, Eigen::Dynamic, 6> moved_mass = Eigen::Matrix<double, Eigen::Dynamic, 6>::Zero(n_free, 6);
    Eigen::Matrix<double, 6, 6> whole_mass = Eigen::Matrix<double, 6, 6>::Zero();
    const Eigen::Vector3d about = Eigen::Map<const Eigen::Matrix3Xd>(points.data(), 3, n_nodes).rowwise().mean();
    const auto rigid_about = [](const Eigen::Vector3d& at, const Eigen::Vector3d& center) {
        const Eigen::Vector3d r = at - center;
        Eigen::Matrix<double, 3, 6> motion;
        motion << 1, 0, 0, 0, r(2), -r(1), 0, 1, 0, -r(2), 0, r(0), 0, 0, 1, r(1), -r(0), 0;
        return motion;
    };
    const auto rigid_motion = [&](const Eigen::Vector3d& at) { return rigid_about(at, about); };
    const auto add_moved = [&](const int* nodes, const Eigen::MatrixXd& mass) {
        std::array<Eigen::Matrix<double, 3, 6>, 10> motion;
        for (Eigen::Index a = 0; a < mass.rows(); ++a) motion[static_cast<std::size_t>(a)] = rigid_motion(node_pt(nodes[a]));
        for (Eigen::Index a = 0; a < mass.rows(); ++a) {
            Eigen::Matrix<double, 3, 6> feels = Eigen::Matrix<double, 3, 6>::Zero();
            for (Eigen::Index b = 0; b < mass.cols(); ++b) feels += mass(a, b) * motion[static_cast<std::size_t>(b)];
            whole_mass += motion[static_cast<std::size_t>(a)].transpose() * feels;
            for (int k = 0; k < 3; ++k) {
                if (const int ra = reduced[nodes[a] * 3 + k]; ra >= 0) moved_mass.row(ra) += feels.row(k);
                if (const int h = held_row[nodes[a] * 3 + k]; h >= 0) held_moved.row(h) += feels.row(k).head<3>();
            }
        }
    };
    // The elements are worked out side by side, a few thousand at a time, and added one after the other: the sums are the same
    // however many threads there are.
    const auto assemble = [&](auto of_node, const auto& matrices) {
        constexpr int kNodes = decltype(of_node)::value;
        struct Element {
            Eigen::Matrix<double, 3 * kNodes, 3 * kNodes> stiffness;
            Eigen::Matrix<double, kNodes, kNodes> mass;
            const char* wrong = nullptr;
        };
        std::vector<Element> some(static_cast<std::size_t>(std::min(n_tets, 4096)));
        for (int from = 0; from < n_tets; from += 4096) {
            if (cancelled()) return false;
            const int count = std::min(4096, n_tets - from);
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1)
#endif
            for (int i = 0; i < count; ++i) {
                Element& one = some[static_cast<std::size_t>(i)];
                one.wrong = matrices(from + i, one.stiffness, one.mass);
            }
            for (int i = 0; i < count; ++i) {
                const Element& one = some[static_cast<std::size_t>(i)];
                if (one.wrong) {
                    res.error = "fea_modal: " + std::string(one.wrong) + " element " + std::to_string(from + i);
                    return false;
                }
                const int* nodes = &tets[static_cast<std::size_t>(from + i) * kNodes];
                mesh.add_every_axis(Kff, nodes, one.stiffness);
                mesh.add_same_axis(own_mass, nodes, one.mass);
                add_moved(nodes, one.mass);
                for (int a = 0; a < kNodes && n_held > 0; ++a)
                    for (int k = 0; k < 3; ++k) {
                        const int row = held_row[nodes[a] * 3 + k];
                        if (row < 0) continue;
                        for (int b = 0; b < kNodes; ++b) {
                            for (int j = 0; j < 3; ++j)
                                if (const int c = reduced[nodes[b] * 3 + j]; c >= 0) held_k.emplace_back(row, c, one.stiffness(3 * a + k, 3 * b + j));
                            if (const int c = reduced[nodes[b] * 3 + k]; c >= 0) held_m.emplace_back(row, c, one.mass(a, b));
                        }
                    }
            }
        }
        return true;
    };
    const bool assembled = npe == 4
        ? assemble(std::integral_constant<int, 4>(), [&](int e, auto& Ke, auto& Ms) -> const char* {
              const auto& [C, density] = constants_of(e);
              std::array<Eigen::Vector3d, 4> ep;
              for (int j = 0; j < 4; ++j) ep[j] = node_pt(tets[e * 4 + j]);
              Eigen::Matrix<double, 6, 12> B;
              double vol;
              if (!tet4_B(ep, B, vol) || !std::isfinite(vol)) return "degenerate";
              Ke = B.transpose() * C * B * vol;
              // Consistent mass: rho V / 20, twice that of a node with itself.
              Ms = density * vol / 20.0 * (Eigen::Matrix4d::Ones() + Eigen::Matrix4d::Identity());
              return nullptr;
          })
        : assemble(std::integral_constant<int, 10>(), [&](int e, auto& Ke, auto& Ms) -> const char* {
              static const TetGauss4 gauss;
              const auto& [C, density] = constants_of(e);
              std::array<Eigen::Vector3d, 10> ep;
              const double* nodes[10];
              for (int j = 0; j < 10; ++j) ep[j] = node_pt(tets[e * 10 + j]), nodes[j] = ep[j].data();
              if (!tet10_jacobian_certified(nodes, 0.0)) return "degenerate or inverted";
              // Stiffness: sum_g w_g * detJ_g * B_g^T C B_g.
              Ke.setZero();
              double jacobian_sign = 0.0;
              for (int g = 0; g < 4; ++g) {
                  Eigen::Matrix<double, 6, 30> B;
                  double detJ;
                  if (!tet10_B_at(ep, gauss.pt[g][0], gauss.pt[g][1], gauss.pt[g][2], B, detJ) || !std::isfinite(detJ) ||
                      (jacobian_sign != 0.0 && jacobian_sign * detJ <= 0.0))
                      return "degenerate or inverted";
                  jacobian_sign = detJ;
                  // |detJ|: the element connectivity may be negatively oriented (a CW tet);
                  // the physical volume is positive, so use the magnitude (mirrors fea_static).
                  Ke += (gauss.w[g] * std::abs(detJ)) * (B.transpose() * C * B);
              }
              // Consistent mapped mass is integrated with a degree-7-exact Duffy
              // rule. Its helper also rejects a non-finite, degenerate, or
              // sign-changing Jacobian anywhere in that denser integration grid.
              Ms = tet10_mass(density, ep);
              return Ms.trace() > 0.0 && Ms.allFinite() ? nullptr : "invalid mass matrix for";
          });
    if (!assembled) return cancelled() && res.error.empty() ? cancel_result() : res;
    for (const BondSpring& tie : ties)
        tie.stiffness([&](int row, int i, int column, int j, double k) {
            entry(trips, held_k, row * 3 + i, column * 3 + j, k);
        });
    Eigen::SparseMatrix<double> bolted(n_free, n_free);
    for (auto first = joints.begin(), last = first; first != joints.end(); first = last) {
        const auto same = [&](const RowSpring& other) {
            return std::equal(first->row.begin(), first->row.end(), other.row.begin(), other.row.end(),
                              [](const auto& a, const auto& b) { return a.first == b.first; });
        };
        last = std::find_if_not(first, joints.end(), same);
        if (first->row.size() < 300) {
            for (auto joint = first; joint != last; ++joint)
                for (const auto& [row, wr] : joint->row)
                    for (const auto& [column, wc] : joint->row) entry(trips, held_k, row, column, joint->k * wr * wc);
            continue;
        }
        // The six springs of a bolt join the same nodes, each with every other: 40 million entries under two finely meshed
        // heads. They go in as their sum and without a list of single entries, which took more memory than the solve.
        std::map<int, Eigen::VectorXd> free, held;
        for (auto joint = first; joint != last; ++joint)
            for (const auto& [dof, weight] : joint->row) {
                const int r = reduced[dof] >= 0 ? reduced[dof] : held_row[dof];
                if (r < 0) continue;
                auto [at, added] = (reduced[dof] >= 0 ? free : held).try_emplace(r);
                if (added) at->second = Eigen::VectorXd::Zero(last - first);
                at->second(joint - first) += std::sqrt(joint->k) * weight;
            }
        Eigen::SparseMatrix<double> block(n_free, n_free);
        Eigen::VectorXi count = Eigen::VectorXi::Zero(n_free);
        for (const auto& [c, unused] : free) count(c) = static_cast<int>(free.size());
        block.reserve(count);
        for (const auto& [c, by_c] : free) {
            for (const auto& [r, by_r] : free) block.insert(r, c) = by_r.dot(by_c);
            for (const auto& [r, by_r] : held) held_k.emplace_back(r, c, by_r.dot(by_c));
        }
        block.makeCompressed();
        if (bolted.nonZeros() == 0) bolted.swap(block);
        else bolted += block;
    }
    if (bolted.nonZeros() > 0) Kff += bolted;
    bolted = {};
    // A turning part also feels the centrifugal pull grow as it moves outwards, which takes w^2 (I - n n') m off its
    // stiffness, and the Coriolis force 2 m w x v. In the units of the eigenvalues a speed counts 1e-3 of rad/s.
    std::vector<Eigen::Triplet<double>> outward, sideways;
    const Eigen::Vector3d w = turns ? Eigen::Vector3d(1e-3 * load->spin) : Eigen::Vector3d::Zero();
    const Eigen::Matrix3d across = w.squaredNorm() * Eigen::Matrix3d::Identity() - w * w.transpose();
    Eigen::Matrix3d coriolis;
    coriolis << 0, -w(2), w(1), w(2), 0, -w(0), -w(1), w(0), 0;
    coriolis *= 2.0;
    if (turns) {
        // Fixtures hold all three directions of a node, so the free ones stay in threes.
        for (int c = 0; c < n_free; c += 3)
            for (Eigen::SparseMatrix<double>::InnerIterator it(own_mass, c); it; ++it)
                if (it.row() % 3 == 0)
                    for (int a = 0; a < 3; ++a)
                        for (int b = 0; b < 3; ++b) {
                            const int row = static_cast<int>(it.row()) + a;
                            if (across(a, b) != 0.0) outward.emplace_back(row, c + b, -it.value() * across(a, b));
                            if (coriolis(a, b) != 0.0) sideways.emplace_back(row, c + b, it.value() * coriolis(a, b));
                        }
    }
    // Attached mass m at a point that follows the nodes as u_p = sum(T_i u_i) adds m T_i^T T_j, and its inertia J, which
    // turns with them as sum(W_i u_i), adds W_i^T J W_j. All of them together are G G^T.
    Eigen::MatrixXd carried_by = Eigen::MatrixXd::Zero(n_free, 6 * static_cast<Eigen::Index>(attached.size()));  // G
    Eigen::MatrixXd carried_by_held = Eigen::MatrixXd::Zero(n_held, carried_by.cols());
    for (const FeaAttachedMass& mass : attached) {
        auto its_part = carried_by.middleCols<6>(6 * (&mass - attached.data()));
        auto its_held_part = carried_by_held.middleCols<6>(6 * (&mass - attached.data()));
        const Eigen::Matrix3d inertia = mass.inertia.asDiagonal();
        std::vector<Eigen::Matrix3d> follow, turn;
        for (std::size_t i = 0; i < mass.tie.nodes.size(); ++i) {
            follow.push_back(mass.tie.follow(points, i, mass.at));
            turn.push_back(mass.tie.turns(points, i));
        }
        const Eigen::Matrix<double, 3, 6> motion = rigid_motion(mass.at);
        whole_mass += mass.mass_g * motion.transpose() * motion;
        whole_mass.bottomRightCorner<3, 3>() += inertia;
        for (std::size_t i = 0; i < follow.size(); ++i) {
            // The point moves rigidly with the body, so it adds m T_i^T times that motion. An offset
            // mass also loads a DOF across its own axis.
            for (int a = 0; a < 3; ++a) {
                const int dof = mass.tie.nodes[i] * 3 + a, ra = reduced[dof];
                Eigen::Matrix<double, 1, 6> feels = mass.mass_g * follow[i].col(a).transpose() * motion;
                feels.tail<3>() += turn[i].col(a).transpose() * inertia;
                Eigen::Matrix<double, 1, 6> part;
                part << std::sqrt(mass.mass_g) * follow[i].col(a).transpose(),
                    turn[i].col(a).cwiseProduct(mass.inertia.cwiseSqrt()).transpose();
                if (ra >= 0) moved_mass.row(ra) += feels, its_part.row(ra) += part;
                if (held_row[dof] >= 0) held_moved.row(held_row[dof]) += feels.head<3>(), its_held_part.row(held_row[dof]) += part;
            }
        }
    }
    const MassMatrix Mff(own_mass, &carried_by);
    if (!trips.empty()) {
        Eigen::SparseMatrix<double> more(n_free, n_free);
        more.setFromTriplets(trips.begin(), trips.end());
        Kff += more;
        Kff.makeCompressed();
        std::vector<Eigen::Triplet<double>>().swap(trips);
    }
    if (Kff.nonZeros() == 0 || Mff.own.nonZeros() == 0) {
        res.error = "fea_modal: no valid element stiffness or mass";
        return res;
    }
    phase.reset();
    if (cancelled()) return cancel_result();

    // Turn about the centre of mass c instead: e x (p - c) = e x (p - about) + (c - about) x e.
    {
        const double mass = whole_mass(0, 0);
        const Eigen::Vector3d off = Eigen::Vector3d(whole_mass(1, 5), whole_mass(2, 3), whole_mass(0, 4)) / mass;
        Eigen::Matrix<double, 6, 6> shift = Eigen::Matrix<double, 6, 6>::Identity();
        shift.topRightCorner<3, 3>() << 0, -off(2), off(1), off(2), 0, -off(0), -off(1), off(0), 0;
        moved_mass = (moved_mass * shift).eval();
        whole_mass = (shift.transpose() * whole_mass * shift).eval();
        const Eigen::Vector3d center = about + off;
        res.mass_g = mass;
        res.mass_center = {center(0), center(1), center(2)};
        for (int i = 0; i < 6; ++i) res.rigid_mass[static_cast<std::size_t>(i)] = whole_mass(i, i);
    }

    // Shift-invert generalized eigensolve for the lowest modes. A SMALL NEGATIVE spectral
    // shift sigma makes (K - sigma*M) = (K + |sigma|*M) strictly positive-definite, so the
    // shift-invert factorization is robust even when K is ill-conditioned (a slender tet10
    // beam can hand an exactly-zero shift a non-positive LDLT pivot and fail). Any sigma < 0
    // still targets the smallest-positive eigenvalues (they remain the ones closest to it),
    // and Spectra returns the TRUE generalized eigenvalues, so frequencies are unbiased. We
    // scale |sigma| to the average K/M diagonal ratio, which follows the SMALLEST elements:
    // a soft part's first mode can sit 1e-8 below it. The shift has to stay under that
    // mode, or 1/(lambda - sigma) is nearly the same for every mode and Lanczos stalls.
    int k_req = std::min(n_modes, n_free - 2);
    if (k_req < 1) k_req = 1;

    double kdiag = 0.0, mdiag = 0.0;
    for (int i = 0; i < n_free; ++i) { kdiag += Kff.coeff(i, i); mdiag += Mff.own.coeff(i, i); }
    if (Mff.carried) mdiag += Mff.carried->squaredNorm();
    const double evscale = (mdiag > 0.0) ? kdiag / mdiag : 1.0;
    if (!std::isfinite(kdiag) || !std::isfinite(mdiag) || !(kdiag > 0.0) ||
        !(mdiag > 0.0) || !std::isfinite(evscale) || !(evscale > 0.0)) {
        res.error = "fea_modal: assembled stiffness/mass is non-finite or degenerate";
        return res;
    }

    // The rigid motions that the supports leave: of a free part six for each piece that elements, bonds and attached masses do
    // not join, of one on rollers those along them. They are known without a search, about the piece's centre, along the
    // axes where they can be, scaled to phi' M phi = 1.
    Eigen::MatrixXd rigid(n_free, 0);
    {
        std::vector<int> piece(static_cast<std::size_t>(n_nodes), -1);
        const auto root = [&](int node) {
            while (piece[static_cast<std::size_t>(node)] != node) {
                piece[static_cast<std::size_t>(node)] = piece[static_cast<std::size_t>(piece[static_cast<std::size_t>(node)])];
                node = piece[static_cast<std::size_t>(node)];
            }
            return node;
        };
        const auto join = [&](int a, int b) { piece[static_cast<std::size_t>(root(a))] = root(b); };
        for (int node : tets) piece[static_cast<std::size_t>(node)] = node;
        for (int e = 0; e < n_tets; ++e)
            for (int j = 1; j < npe; ++j) join(tets[static_cast<std::size_t>(e) * npe], tets[static_cast<std::size_t>(e) * npe + j]);
        for (const BondSpring& tie : ties) {
            for (int node : {tie.a, tie.b})  // what stands behind a support that gives way has no element
                if (piece[static_cast<std::size_t>(node)] < 0) piece[static_cast<std::size_t>(node)] = node;
            join(tie.a, tie.b);
        }
        for (const RowSpring& joint : joints)
            for (const auto& [dof, weight] : joint.row) join(joint.row.front().first / 3, dof / 3);
        for (const FeaAttachedMass& mass : attached)
            for (int node : mass.tie.nodes) join(mass.tie.nodes.front(), node);
        std::map<int, std::vector<int>> pieces;
        for (int node = 0; node < n_nodes; ++node)
            if (piece[static_cast<std::size_t>(node)] >= 0) pieces[root(node)].push_back(node);
        for (const auto& [first, nodes] : pieces) {
            Eigen::Vector3d center = Eigen::Vector3d::Zero();
            for (int node : nodes) center += node_pt(node) / static_cast<double>(nodes.size());
            double reach = 0.0;
            for (int node : nodes) reach = std::max(reach, (node_pt(node) - center).norm());
            if (!(reach > 0.0)) continue;
            // Turns are counted at the farthest point, so that all six are lengths.
            const auto motion_of = [&](int node) {
                Eigen::Matrix<double, 3, 6> motion = rigid_about(node_pt(node), center);
                motion.rightCols<3>() /= reach;
                return motion;
            };
            Eigen::Matrix<double, 6, 6> resisted = Eigen::Matrix<double, 6, 6>::Zero();
            for (int node : nodes)
                for (int k = 0; k < 3; ++k)
                    if (reduced[node * 3 + k] < 0) resisted += motion_of(node).row(k).transpose() * motion_of(node).row(k);
            const Eigen::SelfAdjointEigenSolver<Eigen::Matrix<double, 6, 6>> held(resisted);
            const int left = static_cast<int>((held.eigenvalues().array() <= 1e-12 * resisted.trace()).count());
            if (left == 0) continue;
            const Eigen::MatrixXd span = held.eigenvectors().leftCols(left);
            Eigen::MatrixXd kept(6, 0);  // the same span, from its shadows on the axes
            for (int axis = 0; axis < 6 && kept.cols() < left; ++axis) {
                Eigen::VectorXd along = span * span.row(axis).transpose();
                along -= kept * (kept.transpose() * along).eval();
                if (along.norm() < 1e-3) continue;
                kept.conservativeResize(Eigen::NoChange, kept.cols() + 1);
                kept.rightCols<1>() = along.normalized();
            }
            if (kept.cols() < left) kept = span;
            Eigen::MatrixXd motions = Eigen::MatrixXd::Zero(n_free, left);
            for (int node : nodes)
                for (int k = 0; k < 3; ++k)
                    if (const int row = reduced[node * 3 + k]; row >= 0) motions.row(row) = motion_of(node).row(k) * kept;
            for (int pass = 0; pass < 2; ++pass) {
                const Eigen::MatrixXd mass = motions.transpose() * (Mff * motions);
                const Eigen::LLT<Eigen::MatrixXd> root_of_mass(mass);
                if (root_of_mass.info() != Eigen::Success) {
                    res.error = "fea_modal: a loose piece has no mass that can turn";
                    return res;
                }
                root_of_mass.matrixU().solveInPlace<Eigen::OnTheRight>(motions);
            }
            rigid.conservativeResize(Eigen::NoChange, rigid.cols() + left);
            rigid.rightCols(left) = motions;
        }
        if (rigid.cols() > 0 && !((rigid.transpose() * (Kff * rigid)).cwiseAbs().maxCoeff() <= 1e-9 * evscale)) {
            res.error = "fea_modal: the model resists a motion of the free part as a whole, so its stiffness is wrong";
            return res;
        }
        if (rigid.cols() > 0 && (load || steady_direction)) {
            res.error = "fea_modal: a load or a shaking base would carry the part away. They need supports that let it neither slide "
                        "nor turn";
            return res;
        }
    }
    // A held body has no rigid modes, so its shift only has to clear roundoff. Those of a free one are known and kept
    // out of the search, but its matrix still needs a little more to be positive definite.
    double sigma = (rigid.cols() > 0 ? -1e-11 : -1e-12) * evscale;

    // A coarser model of the part stands in for the factor where that does not fit in memory. Null when it cannot.
    bool gives_way = false;  // under its load, as a shape that takes no force shows
    const auto coarser_model = [&](const Eigen::SparseMatrix<double>& A) {
        prof::phases::PhaseScope factoring("solve.factor");
        cap_solver_threads_for_host();
        std::unique_ptr<TwoLevel> levels;
        for (const auto coarse : {TwoLevel::Coarse::Corners, TwoLevel::Coarse::Groups}) {
            levels = std::make_unique<TwoLevel>(coarse, points, tets, npe, reduced, A);
            const auto fits = [](std::uint64_t bytes) {
                std::string why;
                return chudware::governor::admit(bytes + chudware::governor::process_rss_bytes(), "coarser model of the part", why);
            };
            if (levels->update(A, threads, fits)) return levels;
            if ((gives_way = levels->gives_way())) break;
        }
        levels.reset();
        return levels;
    };

    // The movement of the held part under each column of loads that stay. Empty when it cannot be solved. `kept` is good until Kff changes.
    std::unique_ptr<SupernodalLLT> kept;
    const auto steady_solve = [&](const Eigen::MatrixXd& force, bool again = false) {
        Eigen::MatrixXd u = force;
        if (little_memory) {
            const auto levels = coarser_model(Kff);
            for (Eigen::Index c = 0; levels && c < u.cols(); ++c)
                if (!steady_shape(Kff, force.col(c), [&](const auto& r, auto& z) { levels->apply(Kff, r, z); }, threads, cancelled, u.col(c)))
                    return Eigen::MatrixXd(0, 1);
            if (!levels) u.resize(0, 1);
            return u;
        }
        // Judged by the energy of the error, as in `steady_shape`: on a thin sheet rounding alone leaves more than 1e-6 of the force.
        const auto solves = [&](const auto& in_place) {
            u = force;
            if (!in_place(u) || !u.allFinite()) return false;
            const Eigen::MatrixXd left = force - Kff * u;
            Eigen::MatrixXd off = left;
            if (!in_place(off) || !off.allFinite()) return false;
            for (Eigen::Index c = 0; c < u.cols(); ++c)
                if (!(std::abs(left.col(c).dot(off.col(c))) <= kSteadyError * kSteadyError * std::abs(force.col(c).dot(u.col(c))))) return false;
            return true;
        };
        if (!kept || !again) {
            kept = std::make_unique<SupernodalLLT>();
            if (!kept->analyze(Kff) || !kept->factorize(Kff)) kept.reset();
        }
        std::unique_ptr<SupernodalLLT> factor = std::move(kept);
        if (factor && solves([&](Eigen::MatrixXd& x) {
                for (Eigen::Index c = 0; c < x.cols(); ++c)
                    if (!factor->solve_in_place(x.col(c).data())) return false;
                return true;
            })) {
            if (again) kept = std::move(factor);
            return u;
        }
        factor.reset();
        const Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>> ldlt(Kff);
        if (ldlt.info() != Eigen::Success || !solves([&](Eigen::MatrixXd& x) { x = ldlt.solve(x).eval(); return true; })) u.resize(0, 1);
        return u;
    };
    const auto scatter = [&](const Eigen::VectorXd& u) {
        std::vector<double> full(static_cast<std::size_t>(n_dof), 0.0);
        for (int d = 0; d < n_dof; ++d)
            if (reduced[d] >= 0) full[static_cast<std::size_t>(d)] = u(reduced[d]);
        return full;
    };

    // A load changes the stiffness against small movements about the position it holds the part in.
    Eigen::SparseMatrix<double> by_load(n_free, n_free), by_turning(n_free, n_free);
    if (load) {
        Eigen::VectorXd force(n_free);
        for (int d = 0; d < n_dof; ++d)
            if (reduced[d] >= 0) force(reduced[d]) = load->nodal_forces[static_cast<std::size_t>(d)];
        const Eigen::VectorXd rest = steady_solve(force, true);
        if (rest.size() == 0) {
            res.error = "fea_modal: the movement under the load could not be solved";
            return res;
        }
        res.load_displacement = scatter(rest);
        if (n_held > 0) {
            Eigen::SparseMatrix<double> rows(n_held, n_free);
            rows.setFromTriplets(held_k.begin(), held_k.end());
            res.held_load = rows * rest;
            for (int h = 0; h < n_held; ++h) res.held_load(h) -= load->nodal_forces[static_cast<std::size_t>(res.held_dofs[static_cast<std::size_t>(h)])];
        }
        // A sheet that the load stretches is stiffer than the linear movement says, also where it moves further than that because heat presses
        // on it. Not for a part that turns.
        std::vector<double> stretched;
        if (!turns) {
            const auto stiffness = [&](int e) { return constants_of(e).C; };
            const auto again = [&](const Eigen::VectorXd& r) { return Eigen::VectorXd(steady_solve(r, true)); };
            auto large = large_movement(points, tets, reduced, n_free, load->nodal_forces, stiffness, res.load_displacement, again, threads, load->held_heat_mpa);
            if (cancelled()) return cancel_result();
            // One shape misses how a part that is pressed bends more, and gives no stress. An arm that bends far keeps it.
            const double load_n = load_besides_heat(points, tets, load->nodal_forces, load->held_heat_mpa);
            const bool shaped = large && !large->more_mm.empty();
            if (!shaped || large->share > 1.0 || 0.5 * sum_of_forces(large->held_force_n) > load_n) {
                Eigen::VectorXd start = rest;
                for (int d = 0; shaped && d < n_dof; ++d)
                    if (reduced[d] >= 0) start(reduced[d]) += large->more_mm[static_cast<std::size_t>(d)];
                const auto held_by = [&](const Eigen::VectorXd& u) { return Eigen::VectorXd(Kff * (u - rest)); };
                auto whole = solved_large_movement(points, tets, reduced, n_free, stiffness, rest, held_by, false, again, {}, load->held_heat_mpa, load_n, threads, start,
                                                   shaped ? 0.0 : 0.01);
                if (whole && (std::abs(whole->share - 1.0) > 0.02 || shaped)) large = std::move(whole);
                if (cancelled()) return cancel_result();
            }
            if (large && !large->more_mm.empty()) {
                stretched = res.load_displacement;
                for (std::size_t d = 0; d < stretched.size(); ++d) stretched[d] += large->more_mm[d];
                res.stretched_share = large->share;
                if (large->solved) {
                    res.load_stands = stretched;
                    for (int h = 0; h < n_held; ++h) res.held_load(h) += large->held_force_n[static_cast<std::size_t>(res.held_dofs[static_cast<std::size_t>(h)])];
                }
            }
        }
        std::vector<Eigen::Triplet<double>>& added = trips;
        stretched.empty() ? mesh.same_axis(by_load) : mesh.every_axis(by_load);
        const auto add = [&](int a, int i, int b, int j, double value) { entry(added, held_k, 3 * a + i, 3 * b + j, value); };
        for (int e = 0; e < n_tets; ++e) {
            if ((e & 255) == 0 && cancelled()) return cancel_result();
            const int* nodes = &tets[static_cast<std::size_t>(e) * 10];
            std::array<Eigen::Vector3d, 10> at;
            Eigen::Matrix<double, 30, 1> moved;
            for (int j = 0; j < 10; ++j) {
                at[j] = node_pt(nodes[j]);
                moved.segment<3>(3 * j) = Eigen::Map<const Eigen::Vector3d>(&res.load_displacement[3 * static_cast<std::size_t>(nodes[j])]);
            }
            const double* heat = load->held_heat_mpa.empty() ? nullptr : &load->held_heat_mpa[4 * static_cast<std::size_t>(e)];
            if (!stretched.empty()) {
                for (int j = 0; j < 10; ++j) moved.segment<3>(3 * j) = Eigen::Map<const Eigen::Vector3d>(&stretched[3 * static_cast<std::size_t>(nodes[j])]);
                Eigen::Matrix<double, 30, 30> more;
                if (!stiffness_when_moved(at, constants_of(e).C, moved, heat, more)) {
                    res.error = "fea_modal: the stress under the load is not finite in element " + std::to_string(e);
                    return res;
                }
                for (int a = 0; a < 30; ++a)
                    if (reduced[3 * nodes[a / 3] + a % 3] < 0)
                        for (int b = 0; b < 30; ++b) add(nodes[a / 3], a % 3, nodes[b / 3], b % 3, more(a, b));
                mesh.add_every_axis(by_load, nodes, more);
                continue;
            }
            Eigen::Matrix<double, 10, 10> G;
            if (!stress_stiffness(10, at.data(), constants_of(e).C, moved, heat, G)) {
                res.error = "fea_modal: the stress under the load is not finite in element " + std::to_string(e);
                return res;
            }
            for (int a = 0; a < 10; ++a)
                for (int b = 0; b < 10; ++b)
                    for (int k = 0; k < 3; ++k)
                        if (reduced[3 * nodes[a] + k] < 0) add(nodes[a], k, nodes[b], k, G(a, b));
            mesh.add_same_axis(by_load, nodes, G);
        }
        for (const LeverArm& arm : load->arms) arm.add_stiffness(points, add);
        Eigen::SparseMatrix<double> by_arms(n_free, n_free);
        by_arms.setFromTriplets(added.begin(), added.end());
        by_load += by_arms;
        if (!load->pressure.empty()) {
            added.clear();
            for (const FeaPressureFacet& facet : load->pressure) {
                const auto turn = pressure_stiffness(facet, points);
                for (int a = 0; a < 18; ++a)
                    for (int b = 0; b < 18; ++b) add(facet.nodes[a / 3], a % 3, facet.nodes[b / 3], b % 3, turn(a, b));
            }
            by_turning.setFromTriplets(added.begin(), added.end());
            by_load += by_turning;
        }
        if (turns) {
            Eigen::SparseMatrix<double> softening(n_free, n_free);
            softening.setFromTriplets(outward.begin(), outward.end());
            by_load += softening;
        }
        kept.reset();
        Kff += by_load;
        Kff.makeCompressed();
    }
    std::vector<Eigen::Triplet<double>>().swap(trips);

    Eigen::SparseMatrix<double> C(turns ? n_free : 0, turns ? n_free : 0);
    if (turns) C.setFromTriplets(sideways.begin(), sideways.end());
    // Without the pull that grows on what is attached, `Kff` is stiffer than the turning part. `spinning` has all of it.
    std::optional<SpinProblem> spinning;
    if (turns) spinning.emplace(Kff, Mff, C, w);
    const std::string too_fast = "fea_modal: the part turns at or above its first critical speed, or buckles under its load. Its "
                                 "frequencies are only solved below that.";
    const int most = fea_most_modes(n_dof);
    if (up_to_hz > 0.0 && !little_memory) {
        // The signs of the pivots of K - w^2 M say how many modes lie below w. A mode at w itself may fall on either side.
        const double w = 1e-3 * 2.0 * kPi * up_to_hz;
        double growth = 0.0;  // where the count holds is not asked here
        if (turns) {
            res.modes_below = spin_modes_below(*spinning, w, evscale, growth);
        } else {
            SupernodalLLT pivots;
            if (pivots.analyze(shifted_by(Kff, Mff, w * w), {}, Mff.border())) res.modes_below = count_below(pivots, Kff, Mff, w * w, evscale, growth);
        }
        if (cancelled()) return cancel_result();
        k_req = std::min(std::max(k_req, std::min(res.modes_below + 1, most)), n_free - 2);
    }
    // The rigid motions of the whole are always all given. A part that turns needs more shapes than it has modes to give.
    int k_solve = std::max(k_req, std::min(turns ? 2 * k_req + 4 : std::max(k_req, static_cast<int>(rigid.cols())), n_free - 2));

    Eigen::VectorXd evals;
    Eigen::MatrixXd evecs;
    LowestModes found;
    // Without a kept factor the modes can still be counted, where the passing memory of the elimination is free. Those that the
    // search passed over are looked for beside the ones it found.
    const auto count_modes = [&] {
        Eigen::SparseMatrix<double> shifted = Kff - sigma * Mff.own;
        shifted.makeCompressed();
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (cancelled()) return;
            {
                SupernodalLLT pivots;
                std::string why;
                if (!pivots.analyze(shifted_by(Kff, Mff, sigma), {}, Mff.border())) return;
                const std::uint64_t copy = static_cast<std::uint64_t>(shifted.nonZeros()) * (sizeof(double) + sizeof(int));
                if (!chudware::governor::admit(pivots.count_bytes() + copy + chudware::governor::process_rss_bytes(), "count of the modes", why))
                    return;
                const double place = place_below(evals, static_cast<int>(evals.size()), 1e-12 * evscale);
                const int below = modes_below(pivots, Kff, Mff, evals, place, evscale);
                found.searched_twice = false;
                if (below < 0) return;
                found.missing = std::max(0, below - static_cast<int>((evals.array() < place).count()));
                found.counted = found.missing == 0;
            }
            if (found.counted || attempt == 2) return;
            const auto levels = coarser_model(shifted);
            if (!levels) return;
            prof::phases::PhaseScope searching("solve.search");
            const BlockModes more = block_modes(Kff, Mff, found.missing, evecs, [&](const auto& r, auto& z) { levels->apply(shifted, r, z); }, threads, cancelled);
            if (!more.converged) return;
            Eigen::VectorXd values(evals.size() + more.values.size());
            values << evals, more.values;
            Eigen::MatrixXd shapes(evecs.rows(), values.size());
            shapes << evecs, more.vectors;
            std::vector<int> order(static_cast<std::size_t>(values.size()));
            std::iota(order.begin(), order.end(), 0);
            std::stable_sort(order.begin(), order.end(), [&](int i, int j) { return values(i) < values(j); });
            evals = values(order);
            evecs = shapes(Eigen::all, order);
        }
    };
    const auto eigensolve = [&] {
        if (little_memory) {
            found = {};
            const int beside = k_solve - static_cast<int>(rigid.cols());
            BlockModes modes;
            {
                const Eigen::SparseMatrix<double> shifted = rigid.cols() > 0 ? Eigen::SparseMatrix<double>(Kff - sigma * Mff.own) : Eigen::SparseMatrix<double>();
                const Eigen::SparseMatrix<double>& A = rigid.cols() > 0 ? shifted : Kff;
                const auto levels = coarser_model(A);
                if (!levels) return false;
                prof::phases::PhaseScope searching("solve.search");
                modes = block_modes(Kff, Mff, beside, rigid, [&](const auto& r, auto& z) { levels->apply(A, r, z); }, threads, cancelled);
            }
            found.converged = found.searched_twice = modes.converged;
            gives_way = modes.lowest < -1e-12 * evscale;
            evals.setZero(k_solve);
            evecs = rigid;
            evecs.conservativeResize(Eigen::NoChange, k_solve);
            if (modes.converged && beside > 0) evals.tail(beside) = modes.values, evecs.rightCols(beside) = modes.vectors;
            try {
                if (found.converged) count_modes();
            } catch (const std::bad_alloc&) {  // the modes stand without their count
            }
            return found.converged;
        }
        found = lowest_modes(Kff, Mff, k_solve, sigma, evscale, rigid, cancel_token);
        evals = found.values;
        evecs = found.vectors;
        return found.converged;
    };
    bool solved = eigensolve();
    if (!solved && load && !cancelled()) {
        if (!little_memory) {
            const Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>> pivots(Kff);
            gives_way = pivots.info() == Eigen::Success && (pivots.vectorD().array() <= 0.0).any();
        }
        res.error = gives_way
            ? turns ? too_fast
                    : "fea_modal: the part buckles under this load, so it has no frequencies about its rest position. "
                      "A buckling study gives the load that it can carry."
            : "fea_modal: eigensolve did not converge";
        return res;
    }
    if (!solved && !cancelled()) {  // fixtures that barely hold it
        sigma = -1e-5 * evscale;
        solved = eigensolve();
    }
    if (!solved) {
        if (cancelled()) return cancel_result();
        res.error = "fea_modal: eigensolve did not converge";
        return res;
    }
    if (little_memory && up_to_hz > 0.0) {  // without a count of the modes below, more are found until one lies above
        const double w = 1e-3 * 2.0 * kPi * up_to_hz;
        const auto below = [&] { return static_cast<int>((evals.array() < w * w).count()); };
        while (below() == evals.size() && k_solve < std::min(most, n_free - 2)) {
            k_solve = std::min({2 * k_solve, most, n_free - 2});
            if (eigensolve()) continue;
            if (cancelled()) return cancel_result();
            res.error = "fea_modal: eigensolve did not converge";
            return res;
        }
        res.modes_below = below() < evals.size() ? below() : -1;
        k_req = std::max(k_req, std::min(below() + 1, k_solve));
    }
    if (!turns && !only_shapes) {
        // What all modes of this mesh carry together. The rest sits at the supports and moves with them.
        // M = own + T^T m T. A heavy mass on a light part would take thousands of rounds, so it is added afterwards:
        // M^-1 b = x - own^-1 T^T (1/m + T own^-1 T^T)^-1 T x, with x = own^-1 b.
        prof::phases::PhaseScope sharing("solve.movable_mass");
        // Every column has a solve of its own, so they are shared between the threads.
        const auto spread = [&](const Eigen::MatrixXd& right) {
            Eigen::MatrixXd out(right.rows(), right.cols());
            const int columns = static_cast<int>(right.cols());
#ifdef CHUDWARE_HAVE_OPENMP
#pragma omp parallel for schedule(dynamic, 1)
#endif
            for (int c = 0; c < columns; ++c) {
                Eigen::ConjugateGradient<Eigen::SparseMatrix<double>, Eigen::Lower> one(own_mass);
                one.setTolerance(1e-13);
                out.col(c) = one.solve(right.col(c));
            }
            return out;
        };
        Eigen::MatrixXd moves = spread(moved_mass);
        if (!attached.empty()) {
            const Eigen::MatrixXd by_them = spread(carried_by);
            Eigen::MatrixXd between = carried_by.transpose() * by_them;
            between.diagonal().array() += 1.0;
            moves -= by_them * between.ldlt().solve(carried_by.transpose() * moves);
        }
        for (int i = 0; i < 6; ++i) res.movable_mass[static_cast<std::size_t>(i)] = moved_mass.col(i).dot(moves.col(i));
    }
    if (mass_percent > 0.0) {
        // How many of the lowest modes move enough along every axis, 0 when all that are solved do not.
        const auto enough = [&] {
            std::vector<int> rank(static_cast<std::size_t>(evals.size()));
            std::iota(rank.begin(), rank.end(), 0);
            std::sort(rank.begin(), rank.end(), [&](int a, int b) { return evals(a) < evals(b); });
            Eigen::Vector3d left;
            for (int c = 0; c < 3; ++c) {
                const double all = res.movable_mass[static_cast<std::size_t>(c)];
                left(c) = all > 1e-9 * res.rigid_mass[static_cast<std::size_t>(c)] ? 0.01 * mass_percent * all : 0.0;
            }
            for (std::size_t m = 0; m < rank.size(); ++m) {
                const auto shape = evecs.col(rank[m]);
                left -= (moved_mass.leftCols<3>().transpose() * shape).cwiseAbs2() / shape.dot(Mff * shape);
                if (left.maxCoeff() <= 0.0) return static_cast<int>(m) + 1;
            }
            return 0;
        };
        int needed = enough();
        while (needed == 0 && k_solve < std::min(most, n_free - 2)) {
            k_solve = std::min({2 * k_solve, most, n_free - 2});
            if (!eigensolve()) {
                if (cancelled()) return cancel_result();
                res.error = "fea_modal: eigensolve did not converge";
                return res;
            }
            needed = enough();
        }
        res.mass_reached = needed > 0;
        k_req = std::max(k_req, needed > 0 ? needed : k_solve);
    }
    if (cancelled()) return cancel_result();
    if (found.missing > 0) {
        res.error = "fea_modal: " + std::to_string(found.missing) + " of the lowest modes could not be found, so no list of "
                    "frequencies can be given. Ask for a few more or fewer modes.";
        return res;
    }
    res.all_counted = found.counted;
    res.searched_twice = found.searched_twice;
    if (evals.size() < k_req || evecs.cols() < k_req || !evals.allFinite() ||
        !evecs.allFinite()) {
        res.error = "fea_modal: eigensolve returned incomplete or non-finite modes";
        return res;
    }
    const double negative_tol = 1e-9 * evscale;
    for (int i = 0; i < evals.size(); ++i) {
        if (evals(i) < -negative_tol) {
            res.error = "fea_modal: materially negative eigenvalue (unstable/invalid model)";
            return res;
        }
    }
    const int k = std::min(static_cast<int>(evals.size()), k_req);  // truncate over-request

    SpinModes spun;
    if (turns) {
        // One more than asked for shows where the next one is. A mode that these shapes leave out is looked for once more
        // from twice as many.
        for (int attempt = 0; attempt < 2; ++attempt) {
            spun = spin_modes(*spinning, evecs, std::min<int>(k + 1, static_cast<int>(evecs.cols())), cancel_token);
            if (cancelled()) return cancel_result();
            if (!spun.ok) {
                res.error = spun.gives_way ? too_fast : "fea_modal: the frequencies of the turning part did not converge";
                return res;
            }
            const Eigen::VectorXd squares = spun.omega.array().square();
            const double clear = 1e-12 * evscale;
            std::vector<double> places = places_above(squares, k, clear);
            places.push_back(place_below(squares, k, clear));
            int missing = 0;
            res.all_counted = false;
            for (const double place : places) {
                double off = 0.0;
                const int below = place > 0.0 ? spin_modes_below(*spinning, std::sqrt(place), evscale, off) : 0;
                if (cancelled()) return cancel_result();
                const double nearest = (squares.array() - place).abs().minCoeff();
                if (below < 0 || !(off < nearest)) continue;
                missing = below - static_cast<int>((squares.array() < place).count());
                res.all_counted = missing == 0;
                break;
            }
            if (missing <= 0) break;
            const LowestModes more = attempt == 0
                ? lowest_modes(Kff, Mff, std::min(2 * k_solve, n_free - 2), sigma, evscale, rigid, cancel_token) : LowestModes();
            if (!more.converged) {
                res.error = "fea_modal: " + std::to_string(missing) + " of the lowest modes of the turning part could not be found, "
                            "so no list of frequencies can be given. Ask for a few more or fewer modes.";
                return res;
            }
            evecs = more.vectors;
        }
        evals = spun.omega.head(k).array().square();
        evecs = spun.now;
    }

    // omega[rad/s] = sqrt(max(eig,0) * 1e6); freq[Hz] = omega / 2pi. Rank EVERY computed
    // mode ascending, then emit only the k lowest (drops the over-requested tail).
    std::vector<std::pair<double, int>> order;
    order.reserve(static_cast<size_t>(evals.size()));
    for (int i = 0; i < static_cast<int>(evals.size()); ++i) {
        double ev = std::max(evals(i), 0.0);
        double freq = std::sqrt(ev * 1e6) / (2.0 * kPi);
        order.emplace_back(freq, i);
    }
    std::sort(order.begin(), order.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    res.n_modes = k;
    res.n_rigid_modes = std::min(static_cast<int>(rigid.cols()), k);
    res.freqs_hz.resize(k);
    res.mode_shapes.assign(static_cast<std::size_t>(k) * n_nodes * 3, 0.0);
    if (!turns) res.participation.assign(static_cast<std::size_t>(k) * 3, 0.0);
    Eigen::SparseMatrix<double> Khf(n_held, n_free), Mhf(n_held, n_free);
    Khf.setFromTriplets(held_k.begin(), held_k.end());
    Mhf.setFromTriplets(held_m.begin(), held_m.end());
    res.held_force.resize(n_held, n_held > 0 ? k + 1 : 0);
    for (int m = 0; m < k; ++m) {
        res.freqs_hz[m] = order[m].first;
        int src = order[m].second;
        // Scatter the reduced eigenvector to full DOFs, normalize by unit max |u|.
        std::vector<double> u_full(n_dof, 0.0);
        double scale = 0.0;
        for (int d = 0; d < n_dof; ++d)
            if (reduced[d] >= 0) {
                double v = evecs(reduced[d], src);
                u_full[d] = v;
                scale = std::max(scale, std::abs(v));
            }
        double inv = scale > 0.0 ? 1.0 / scale : 1.0;
        if (!(scale > 0.0) || !std::isfinite(scale)) {
            res.error = "fea_modal: eigenvector normalization failed";
            res.freqs_hz.clear();
            res.mode_shapes.clear();
            res.n_modes = 0;
            return res;
        }
        for (int i = 0; i < n_nodes; ++i)
            for (int c = 0; c < 3; ++c)
                res.mode_shapes[(static_cast<std::size_t>(m) * n_nodes + i) * 3 + c] =
                    u_full[i * 3 + c] * inv;
        if (turns) {
            for (int d = 0; d < n_dof; ++d)
                res.quarter_shapes.push_back(reduced[d] >= 0 ? spun.quarter(reduced[d], src) * inv : 0.0);
            continue;
        }
        if (n_held > 0)
            res.held_force.col(m + 1) = inv * (Khf * evecs.col(src) - evals(src) * (Mhf * evecs.col(src) +
                                                                                    carried_by_held * (carried_by.transpose() * evecs.col(src))));
        // Dividing by the unscaled modal mass and by inv expresses it for the scaled shape.
        const double modal_mass = evecs.col(src).dot(Mff * evecs.col(src));
        const Eigen::Matrix<double, 6, 1> carried = moved_mass.transpose() * evecs.col(src);
        for (int c = 0; c < 3; ++c)
            res.participation[static_cast<std::size_t>(m) * 3 + c] = carried(c) / (modal_mass * inv);
        for (int c = 0; c < 6; ++c) res.effective_mass.push_back(carried(c) * carried(c) / modal_mass);
        res.modal_mass.push_back(modal_mass * inv * inv);
    }
    res.mesh_error.assign(static_cast<std::size_t>(k), std::numeric_limits<double>::quiet_NaN());
    if (nodes_per_elem == 10 && !only_shapes) {
        prof::phases::PhaseScope judging("solve.mesh_error");
        std::vector<int> held = fixed_nodes;
        for (int d : roller_dofs) held.push_back(d / 3);
        for (const FeaAttachedMass& mass : attached)
            held.insert(held.end(), mass.tie.nodes.begin(), mass.tie.nodes.end());
        for (const BondSpring& tie : ties) held.insert(held.end(), {tie.a, tie.b});
        for (const RowSpring& joint : joints)
            for (const auto& [dof, weight] : joint.row) held.push_back(dof / 3);
        const std::vector<double> error =
            fea_mesh_energy_error(points, tets, E_mpa, nu, materials, held, res.mode_shapes);
        const std::vector<double> later = turns
            ? fea_mesh_energy_error(points, tets, E_mpa, nu, materials, held, res.quarter_shapes) : std::vector<double>();
        // The square of the frequency is too high by the energy the mesh leaves out (P13). A motion
        // without strain has none.
        for (std::size_t m = 0; m < error.size(); ++m)
            if (static_cast<int>(m) >= res.n_rigid_modes && evals(order[m].second) > 1e-13 * evscale) {
                double part = error[m];
                if (turns) {
                    // By the first-order change of w in x* (K - w^2 M + i w C) x = 0 with an error e of K: e / (w^2 m + k) of it.
                    double wrong = 0.0, all = 0.0;
                    for (const auto& [shapes, off] : {std::pair{&spun.now, &error}, {&spun.quarter, &later}}) {
                        const Eigen::VectorXd shape = shapes->col(order[m].second);
                        const double strain = shape.dot(Kff * shape) - shape.dot(by_load * shape);
                        all += shape.dot(spinning->stiff(shape)) + evals(order[m].second) * shape.dot(Mff * shape);
                        if (strain > 0.0 && std::isfinite((*off)[m])) wrong += (*off)[m] * strain;
                    }
                    part = std::min(0.75, 2.0 * wrong / all);
                } else if (load) {  // the mesh adds to the energy of the strain, which the load may cancel in part
                    const Eigen::VectorXd shape = evecs.col(order[m].second);
                    const double all = shape.dot(Kff * shape);
                    part = std::min(0.75, part * std::max(0.0, all - shape.dot(by_load * shape)) / all);
                }
                res.mesh_error[m] = 1.0 / std::sqrt(1.0 - part) - 1.0;
            }
    }
    if (turns && !load->pressure.empty())
        for (int m = 0; m < k; ++m) {  // the same first-order change as for the mesh error
            double less = 0.0, all = 0.0;
            for (const Eigen::MatrixXd* shapes : {&spun.now, &spun.quarter}) {
                const Eigen::VectorXd shape = shapes->col(order[m].second);
                less += shape.dot(by_turning * shape);
                all += shape.dot(spinning->stiff(shape)) + evals(order[m].second) * shape.dot(Mff * shape);
            }
            res.fixed_direction_hz.push_back(res.freqs_hz[m] * std::max(0.0, 1.0 - less / all));
        }
    else if (load && !load->pressure.empty())
        for (int m = 0; m < k; ++m) {  // Rayleigh's quotient of the same shape
            const Eigen::VectorXd shape = evecs.col(order[m].second);
            const double square = evals(order[m].second) - shape.dot(by_turning * shape) / shape.dot(Mff * shape);
            res.fixed_direction_hz.push_back(std::sqrt(std::max(0.0, square) * 1e6) / (2.0 * kPi));
        }
    if (steady_direction) {
        // In the units of the eigenvalues, a mass counts 1e-6 of what it does here.
        Eigen::MatrixXd along(3, 1 + static_cast<Eigen::Index>(more_directions.size()));
        along.col(0) = *steady_direction;
        for (std::size_t i = 0; i < more_directions.size(); ++i) along.col(static_cast<Eigen::Index>(i) + 1) = more_directions[i];
        const Eigen::MatrixXd u = steady_solve(-9806.65e-6 * (moved_mass.leftCols<3>() * along));
        if (u.size() == 0) {
            res.error = "fea_modal: the movement under a steady acceleration could not be solved";
            return res;
        }
        res.steady_shape = scatter(u.col(0));
        for (Eigen::Index i = 1; i < u.cols(); ++i) res.more_steady_shapes.push_back(scatter(u.col(i)));
        if (n_held > 0) {
            const Eigen::MatrixXd forces = Khf * u + 9806.65e-6 * (held_moved * along);
            res.held_force.col(0) = forces.col(0);
            res.more_held_force = forces.rightCols(forces.cols() - 1);
        }
    }
    if (!swinging_force.empty()) {
        if (turns || steady_direction || swinging_force.size() != static_cast<std::size_t>(n_dof)) {
            res.error = "fea_modal: a swinging force needs one value for each axis of each node, and a part that does not turn or shake";
            return res;
        }
        if (res.n_rigid_modes < static_cast<int>(rigid.cols())) {
            res.error = "fea_modal: nothing holds the part, so it needs at least " + std::to_string(rigid.cols() + 1) + " modes under a swinging force";
            return res;
        }
        Eigen::VectorXd force(n_free);
        for (int d = 0; d < n_dof; ++d)
            if (reduced[d] >= 0) force(reduced[d]) = swinging_force[static_cast<std::size_t>(d)];
        // Without supports the force speeds the part up as a whole. The inertia of that is taken off, and what is left, in
        // balance, bends the part. As many springs as there are such motions keep it in place and carry nothing.
        const Eigen::MatrixXd carried = Mff * rigid;
        const Eigen::LDLT<Eigen::MatrixXd> weight(rigid.transpose() * carried);
        std::vector<std::pair<double*, double>> as_before;
        if (rigid.cols() > 0) {
            force -= carried * weight.solve(rigid.transpose() * force);
            const Eigen::ColPivHouseholderQR<Eigen::MatrixXd> pick(rigid.transpose());
            for (Eigen::Index i = 0; i < rigid.cols(); ++i) {
                const Eigen::Index d = pick.colsPermutation().indices()(i);
                double& own = Kff.coeffRef(d, d);
                as_before.emplace_back(&own, own);
                own *= 2.0;
            }
        }
        Eigen::VectorXd u = steady_solve(force);
        for (const auto& [own, value] : as_before) *own = value;
        if (u.size() == 0) {
            res.error = "fea_modal: the movement under the swinging force could not be solved";
            return res;
        }
        if (rigid.cols() > 0) u -= rigid * weight.solve(carried.transpose() * u);
        res.steady_shape = scatter(u);
        if (n_held > 0) {
            res.held_force.col(0) = Khf * u;
            for (int h = 0; h < n_held; ++h) res.held_force(h, 0) -= swinging_force[static_cast<std::size_t>(res.held_dofs[static_cast<std::size_t>(h)])];
        }
        const Eigen::Map<const Eigen::VectorXd> whole(swinging_force.data(), n_dof);
        for (int m = 0; m < k; ++m) {
            const Eigen::Map<const Eigen::VectorXd> shape(res.mode_shapes.data() + static_cast<std::size_t>(m) * static_cast<std::size_t>(n_dof), n_dof);
            res.force_participation.push_back(-1e6 / 9806.65 * shape.dot(whole) / res.modal_mass[static_cast<std::size_t>(m)]);
        }
    }
    res.ok = true;
    return res;
}

}  // namespace chudware::sim

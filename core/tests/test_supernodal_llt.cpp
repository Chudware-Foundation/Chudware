// SupernodalLLT (sim/supernodal_llt.h): the in-tree sparse Cholesky that leads the
// FEA solver ladder in a build without SuiteSparse.
//
// Every case is checked against Eigen's SimplicialLDLT on the same matrix, so a
// wrong ordering, a wrong scatter map or a wrong extend-add shows up as a solution
// mismatch rather than as a plausible-looking residual.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <array>
#include <limits>
#include <map>
#include <random>
#include <utility>
#include <vector>

#include <Eigen/Eigenvalues>
#include <Eigen/SparseCholesky>
#include <Eigen/SparseCore>

#ifdef _OPENMP
#include <omp.h>
#endif

#include "sim/mass_matrix.h"
#include "sim/spin_modes.h"
#include "sim/supernodal_llt.h"

using chudware::sim::SupernodalLLT;
using chudware::sim::solve_contact_ldlt;

namespace {

using SpMat = Eigen::SparseMatrix<double>;

// A random SPD "stiffness" on a Kuhn tet10 box mesh with `b` unknowns per node:
// each element contributes G G^T + 0.5 I over its nodes, so the pattern is exactly
// a finite-element one (full b x b node blocks when b == 3).
SpMat tet10_box(int nx, int ny, int nz, int b, unsigned seed) {
    const auto vid = [&](int i, int j, int k) { return (i * (ny + 1) + j) * (nz + 1) + k; };
    int nn = (nx + 1) * (ny + 1) * (nz + 1);
    std::map<std::pair<int, int>, int> mid;
    std::vector<std::array<int, 10>> elems;
    const int perms[6][3] = {{0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
    for (int i = 0; i < nx; ++i)
        for (int j = 0; j < ny; ++j)
            for (int k = 0; k < nz; ++k)
                for (const auto& p : perms) {
                    int c[3] = {i, j, k};
                    int v[4];
                    v[0] = vid(c[0], c[1], c[2]);
                    for (int s = 0; s < 3; ++s) {
                        ++c[p[s]];
                        v[s + 1] = vid(c[0], c[1], c[2]);
                    }
                    std::array<int, 10> e{};
                    for (int a = 0; a < 4; ++a) e[a] = v[a];
                    int q = 4;
                    for (int a = 0; a < 4; ++a)
                        for (int d = a + 1; d < 4; ++d) {
                            const auto key = std::minmax(v[a], v[d]);
                            auto it = mid.find(key);
                            if (it == mid.end()) it = mid.emplace(key, nn++).first;
                            e[q++] = it->second;
                        }
                    elems.push_back(e);
                }
    std::mt19937 rng(seed);
    std::normal_distribution<double> nd;
    const int ed = 10 * b;
    Eigen::MatrixXd G(ed, ed);
    std::vector<Eigen::Triplet<double>> trips;
    for (const auto& e : elems) {
        for (int a = 0; a < ed * ed; ++a) G.data()[a] = nd(rng);
        const Eigen::MatrixXd Ke = G * G.transpose() + 0.5 * Eigen::MatrixXd::Identity(ed, ed);
        for (int a = 0; a < 10; ++a)
            for (int c = 0; c < 10; ++c)
                for (int i = 0; i < b; ++i)
                    for (int j = 0; j < b; ++j)
                        trips.emplace_back(e[a] * b + i, e[c] * b + j, Ke(a * b + i, c * b + j));
    }
    SpMat A(nn * b, nn * b);
    A.setFromTriplets(trips.begin(), trips.end());
    A.makeCompressed();
    return A;
}

Eigen::VectorXd reference_solve(const SpMat& A, const Eigen::VectorXd& rhs) {
    Eigen::SimplicialLDLT<SpMat> ldlt(A);
    REQUIRE(ldlt.info() == Eigen::Success);
    return ldlt.solve(rhs);
}

Eigen::VectorXd supernodal_solve(SupernodalLLT& llt, const Eigen::VectorXd& rhs) {
    Eigen::VectorXd x = rhs;
    REQUIRE(llt.solve_in_place(x.data()));
    return x;
}

double rel(const Eigen::VectorXd& a, const Eigen::VectorXd& b) {
    return (a - b).norm() / b.norm();
}

}  // namespace

TEST_CASE("contact LDLT follows the active graph while the stored pattern stays fixed") {
    const SpMat full = tet10_box(4, 2, 2, 3, 37u);
    const auto n = full.rows();
    const Eigen::VectorXd rhs = Eigen::VectorXd::LinSpaced(n, -0.7, 1.7);
    Eigen::VectorXd x;
    for (int group : {1, 2, 7}) {
        SpMat A = full;
        // Split the matrix into SPD principal submatrices. Keep all the
        // inactive coupling blocks, as the contact assembly does.
        for (int j = 0; j < n; ++j)
            for (SpMat::InnerIterator it(A, j); it; ++it)
                if ((it.row() / 3) % group != (j / 3) % group) it.valueRef() = 0;
        REQUIRE(A.nonZeros() == full.nonZeros());
        REQUIRE(solve_contact_ldlt(A, rhs, x));
        CHECK(rel(x, reference_solve(A, rhs)) < 1e-10);
        CHECK(rel(A * x, rhs) < 1e-11);
    }
    REQUIRE(solve_contact_ldlt(full, Eigen::VectorXd::Zero(n), x));
    CHECK(x.isZero(0));
}

TEST_CASE("contact LDLT leaves output unchanged when the general solver is needed") {
    SpMat A = tet10_box(1, 1, 1, 3, 17u);
    const Eigen::VectorXd b = Eigen::VectorXd::Ones(A.rows());
    Eigen::VectorXd x = Eigen::VectorXd::Constant(1, 42);
    SUBCASE("incomplete node blocks") { A.setIdentity(); }
    SUBCASE("uncompressed") { A.uncompress(); }
    SUBCASE("wrong size") { A.resize(3, 3); }
    SUBCASE("non-positive pivot") { A.coeffRef(0, 0) = -1; }
    SUBCASE("non-finite") { A.coeffRef(1, 1) = std::numeric_limits<double>::infinity(); }
    SUBCASE("full residual catches asymmetric input") { A.coeffRef(0, 1) += 1000; }
    CHECK_FALSE(solve_contact_ldlt(A, b, x));
    REQUIRE(x.size() == 1);
    CHECK(x[0] == 42);
}

TEST_CASE("matches LDLT on node-blocked (3 DOF/node) and scalar finite-element patterns") {
    for (int b : {1, 3}) {
        CAPTURE(b);
        // 8x4x4 cells is large enough (> 2000 graph nodes for b == 1) to exercise
        // the nested-dissection candidate as well as minimum degree.
        const SpMat A = tet10_box(8, 4, 4, b, 7u + static_cast<unsigned>(b));
        const Eigen::VectorXd rhs = Eigen::VectorXd::Random(A.rows());
        SupernodalLLT llt;
        REQUIRE(llt.analyze(A));
        REQUIRE(llt.factorize(A));
        CHECK(llt.size() == A.rows());
        CHECK(llt.supernodes() > 1);
        CHECK(llt.work() > 0.0);
        const Eigen::VectorXd x = supernodal_solve(llt, rhs);
        CHECK((A * x - rhs).norm() / rhs.norm() < 1e-12);
        CHECK(rel(x, reference_solve(A, rhs)) < 1e-10);
    }
}

TEST_CASE("only the lower triangle is read") {
    const SpMat full = tet10_box(3, 2, 2, 3, 11u);
    const SpMat lower = full.triangularView<Eigen::Lower>();
    const Eigen::VectorXd rhs = Eigen::VectorXd::Random(full.rows());
    SupernodalLLT a, b;
    REQUIRE(a.analyze(full));
    REQUIRE(a.factorize(full));
    REQUIRE(b.analyze(lower));
    REQUIRE(b.factorize(lower));
    CHECK(rel(supernodal_solve(b, rhs), supernodal_solve(a, rhs)) < 1e-13);
}

TEST_CASE("refactorization reuses the symbolic analysis and is bit-reproducible") {
    SpMat A = tet10_box(4, 3, 3, 3, 3u);
    const Eigen::VectorXd rhs = Eigen::VectorXd::Random(A.rows());
    SupernodalLLT llt;
    REQUIRE(llt.analyze(A));
    REQUIRE(llt.factorize(A, 1));
    const Eigen::VectorXd serial = supernodal_solve(llt, rhs);
    REQUIRE(llt.factorize(A, 4));
    CHECK(supernodal_solve(llt, rhs) == serial);  // thread count changes nothing

    // New values on the same pattern (a contact iteration / Newton tangent).
    A *= 2.0;
    REQUIRE(llt.factorize(A));
    CHECK(rel(supernodal_solve(llt, rhs), 0.5 * serial) < 1e-12);
}

TEST_CASE("refactorize after a change on one face is the full factorization, bit for bit") {
    const int nx = 12, ny = 5, nz = 5, end = nx * (ny + 1) * (nz + 1);
    SpMat A = tet10_box(nx, ny, nz, 3, 11u);
    std::vector<int> face;  // the corner nodes of one end
    for (int row = 3 * end; row < 3 * (end + (ny + 1) * (nz + 1)); ++row) face.push_back(row);
    SupernodalLLT part, whole;
    REQUIRE(part.analyze(A, face));
    REQUIRE(whole.analyze(A, face));
    CHECK(part.changing_work() < 0.2 * part.work());
    const Eigen::VectorXd rhs = Eigen::VectorXd::Random(A.rows());
    const auto check_alike = [&](int threads) {
        REQUIRE(part.refactorize(A, threads));
        REQUIRE(whole.factorize(A, 1));
        const Eigen::VectorXd x = supernodal_solve(part, rhs);
        CHECK(x == supernodal_solve(whole, rhs));
        CHECK(rel(x, reference_solve(A, rhs)) < 1e-9);
    };
    check_alike(4);  // the first one does it all
    // Springs between neighbours on the face, stiffer from one to the next.
    const auto stiffen = [&](double by) {
        for (int j = 0; j <= ny; ++j)
            for (int k = 0; k < nz; ++k) {
                const int a = 3 * (end + j * (nz + 1) + k), b = a + 3;
                const double spring = by * (1 + (j + k) % 4);
                A.coeffRef(a, a) += spring;
                A.coeffRef(b, b) += spring;
                A.coeffRef(a, b) -= spring;
                A.coeffRef(b, a) -= spring;
            }
    };
    for (const double by : {3.0, 1e4, -1e4}) {
        stiffen(by);
        check_alike(by > 0.0 ? 4 : 1);
    }
    // An indefinite step is refused. The next good one still finds what was kept.
    stiffen(-1e6);
    CHECK_FALSE(part.refactorize(A, 4));
    CHECK_FALSE(part.factored());
    stiffen(1e6);
    check_alike(4);
    CHECK_FALSE(part.analyze(A, {static_cast<int>(A.rows())}));
}

TEST_CASE("the AVX2 and portable dense kernels agree") {
    // Large enough for Eigen to thread its products where a build lets it. On one thread the
    // portable kernel then gave answers 0.1 % off (see EIGEN_DONT_PARALLELIZE in CMakeLists.txt).
    const SpMat A = tet10_box(12, 5, 5, 3, 5u);
    const Eigen::VectorXd rhs = Eigen::VectorXd::Random(A.rows());
    SupernodalLLT llt;
    REQUIRE(llt.analyze(A));
    REQUIRE(llt.factorize(A));
    const Eigen::VectorXd fast = supernodal_solve(llt, rhs);
    for (const int threads : {1, 4}) {
        SupernodalLLT::use_portable_kernel(true);
        const bool refactored = llt.factorize(A, threads);
        SupernodalLLT::use_portable_kernel(false);
        REQUIRE(refactored);
        CHECK(rel(supernodal_solve(llt, rhs), fast) < 1e-12);
    }
}

TEST_CASE("lower_solve then upper_solve is the full solve") {
    const SpMat A = tet10_box(3, 3, 2, 3, 9u);
    const Eigen::VectorXd rhs = Eigen::VectorXd::Random(A.rows());
    SupernodalLLT llt;
    REQUIRE(llt.analyze(A));
    REQUIRE(llt.factorize(A));
    Eigen::VectorXd y(A.rows()), x(A.rows());
    REQUIRE(llt.lower_solve(rhs.data(), y.data()));
    // ||L^-1 P b||^2 == b^T A^-1 b: the halves really are a Cholesky factor's.
    const Eigen::VectorXd full = supernodal_solve(llt, rhs);
    CHECK(std::abs(y.squaredNorm() - rhs.dot(full)) < 1e-10 * rhs.dot(full));
    REQUIRE(llt.upper_solve(y.data(), x.data()));
    CHECK(rel(x, full) < 1e-13);
}

TEST_CASE("a large solve gives the same bits with one thread and with many") {
    const SpMat A = tet10_box(9, 8, 8, 3, 5u);
    const Eigen::VectorXd rhs = Eigen::VectorXd::Random(A.rows());
    SupernodalLLT llt;
    REQUIRE(llt.analyze(A));
    REQUIRE(llt.factorize(A));
    CHECK(llt.factor_entries() > 3000000);  // large enough to be shared between threads
    const Eigen::VectorXd many = supernodal_solve(llt, rhs);
    CHECK((A * many - rhs).norm() / rhs.norm() < 1e-12);
#ifdef _OPENMP
    const int before = omp_get_max_threads();
    for (const int threads : {1, 3}) {
        omp_set_num_threads(threads);
        CHECK(supernodal_solve(llt, rhs) == many);
    }
    omp_set_num_threads(before);
#endif
}

TEST_CASE("the storage forecast counts the updates as they are stored, one triangle of each") {
    // Two dense groups that meet in a third. The second is eliminated together with it, the first passes it one update.
    const int side = 400, middle = 400, n = 2 * side + middle;
    std::vector<Eigen::Triplet<double>> trips;
    for (int c = 0; c < n; ++c)
        for (int r = 0; r < n; ++r)
            if (r / side == c / side || r >= 2 * side || c >= 2 * side) trips.emplace_back(r, c, r == c ? 2.0 * n : -1.0);
    SpMat A(n, n);
    A.setFromTriplets(trips.begin(), trips.end());
    SupernodalLLT llt;
    REQUIRE(llt.analyze(A));
    REQUIRE(llt.factorize(A));
    const double whole = 1.0 * middle * middle;
    CHECK(llt.update_entries_peak() >= 0.5 * whole);
    CHECK(llt.update_entries_peak() < 0.65 * whole);
}

TEST_CASE("springs along one direction leave the unknowns in threes") {
    // As between pressed faces: only the third unknown of a pair of nodes is joined, so the 3x3 blocks have gaps.
    SpMat A = tet10_box(5, 4, 4, 3, 13u);
    const int nodes = static_cast<int>(A.rows() / 3);
    std::vector<Eigen::Triplet<double>> trips;
    for (int i = 0; i + 40 < nodes; i += 7) {
        const int a = 3 * i + 2, b = 3 * (i + 40) + 2;
        trips.insert(trips.end(), {{a, a, 50.0}, {b, b, 50.0}, {a, b, -50.0}, {b, a, -50.0}});
    }
    SpMat springs(A.rows(), A.rows());
    springs.setFromTriplets(trips.begin(), trips.end());
    // The same with those blocks written out.
    for (int i = 0; i + 40 < nodes; i += 7)
        for (int u = 0; u < 9; ++u) {
            const int a = 3 * i + u / 3, b = 3 * (i + 40) + u % 3;
            trips.insert(trips.end(), {{a, b, 0.0}, {b, a, 0.0}});
        }
    SpMat whole(A.rows(), A.rows());
    whole.setFromTriplets(trips.begin(), trips.end());
    whole += A;
    whole.makeCompressed();
    A += springs;
    A.makeCompressed();
    REQUIRE(whole.nonZeros() > A.nonZeros());
    SupernodalLLT padded;
    REQUIRE(padded.analyze(whole));
    REQUIRE(padded.factorize(whole));
    const Eigen::VectorXd rhs = Eigen::VectorXd::Random(A.rows());
    SupernodalLLT llt;
    REQUIRE(llt.analyze(A));
    REQUIRE(llt.factorize(A));
    CHECK(rel(supernodal_solve(llt, rhs), reference_solve(A, rhs)) < 1e-10);
    double growth = 0.0;
    CHECK(llt.negative_eigenvalues(A, growth) == 0);
    CHECK(llt.supernodes() == padded.supernodes());
    CHECK(llt.work() == padded.work());
    CHECK(supernodal_solve(llt, rhs) == supernodal_solve(padded, rhs));
}

TEST_CASE("disconnected components and a diagonal matrix factor") {
    // Two separate blocks: the ordering must cover every component.
    const SpMat one = tet10_box(2, 2, 2, 3, 1u);
    const Eigen::Index n = one.rows();
    std::vector<Eigen::Triplet<double>> trips;
    for (int k = 0; k < one.outerSize(); ++k)
        for (SpMat::InnerIterator it(one, k); it; ++it) {
            trips.emplace_back(it.row(), it.col(), it.value());
            trips.emplace_back(it.row() + n, it.col() + n, 2.0 * it.value());
        }
    SpMat two(2 * n, 2 * n);
    two.setFromTriplets(trips.begin(), trips.end());
    const Eigen::VectorXd rhs = Eigen::VectorXd::Random(two.rows());
    SupernodalLLT llt;
    REQUIRE(llt.analyze(two));
    REQUIRE(llt.factorize(two));
    CHECK(rel(supernodal_solve(llt, rhs), reference_solve(two, rhs)) < 1e-10);

    SpMat diag(5, 5);
    for (int i = 0; i < 5; ++i) diag.insert(i, i) = i + 1.0;
    diag.makeCompressed();
    SupernodalLLT d;
    REQUIRE(d.analyze(diag));
    REQUIRE(d.factorize(diag));
    Eigen::VectorXd ones = Eigen::VectorXd::Ones(5);
    REQUIRE(d.solve_in_place(ones.data()));
    for (int i = 0; i < 5; ++i) CHECK(ones[i] == doctest::Approx(1.0 / (i + 1.0)));
}

TEST_CASE("strict: an indefinite or non-finite matrix is refused, not perturbed") {
    SpMat A = tet10_box(3, 2, 2, 3, 13u);
    SupernodalLLT llt;
    REQUIRE(llt.analyze(A));
    A.coeffRef(A.rows() / 2, A.rows() / 2) = -1e6;
    CHECK_FALSE(llt.factorize(A));
    CHECK_FALSE(llt.factored());
    Eigen::VectorXd x = Eigen::VectorXd::Ones(A.rows());
    CHECK_FALSE(llt.solve_in_place(x.data()));

    A.coeffRef(A.rows() / 2, A.rows() / 2) = std::numeric_limits<double>::quiet_NaN();
    CHECK_FALSE(llt.factorize(A));
}

TEST_CASE("the negative eigenvalues of an indefinite matrix are counted exactly") {
    // Enough unknowns for fronts of several panels, whose eigenvalues can still all be had.
    for (const int b : {1, 3}) {
        const SpMat A = b == 1 ? tet10_box(6, 5, 4, 1, 3u) : tet10_box(4, 3, 3, 3, 5u);
        const Eigen::VectorXd all = Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd>(Eigen::MatrixXd(A), Eigen::EigenvaluesOnly).eigenvalues();
        SupernodalLLT llt;
        REQUIRE(llt.analyze(A));
        REQUIRE(llt.factorize(A));
        const Eigen::VectorXd rhs = Eigen::VectorXd::Ones(A.rows());
        const Eigen::VectorXd before = supernodal_solve(llt, rhs);
        const int n = static_cast<int>(all.size());
        for (const int below : {0, 1, 2, 7, 40, n / 3, n / 2, n - 1, n}) {
            const double shift = below == 0 ? 0.5 * all(0) : below == n ? 1.1 * all(n - 1) : 0.5 * (all(below - 1) + all(below));
            SpMat shifted = A;
            for (int i = 0; i < n; ++i) shifted.coeffRef(i, i) -= shift;
            for (const int threads : {1, 4})
                for (const bool portable : {false, true}) {
                    SupernodalLLT::use_portable_kernel(portable);
                    double growth = 0.0;
                    CHECK(llt.negative_eigenvalues(shifted, growth, threads) == below);
                    CHECK(growth > 0.0);
                    if (below == 0) CHECK(growth <= 1.0 + 1e-12);
                }
            SupernodalLLT::use_portable_kernel(false);
        }
        // The factor of the other matrix is still there.
        CHECK((supernodal_solve(llt, rhs) - before).norm() == 0.0);
    }
    // A zero pivot gives no count, and unknowns that change have no use for one.
    SpMat zero(2, 2);
    zero.insert(0, 0) = 0.0, zero.insert(1, 0) = 1.0, zero.insert(0, 1) = 1.0, zero.insert(1, 1) = 0.0;
    zero.makeCompressed();
    SupernodalLLT llt;
    double growth = 0.0;
    REQUIRE(llt.analyze(zero));
    CHECK(llt.negative_eigenvalues(zero, growth) == -1);
}

TEST_CASE("the count with a border is that of the matrix with the masses which it stands for") {
    // Two units, one on every node and one on a few, as six columns each.
    for (const int b : {1, 3}) {
        const SpMat K = b == 1 ? tet10_box(6, 5, 4, 1, 3u) : tet10_box(4, 3, 3, 3, 5u);
        const int n = static_cast<int>(K.rows());
        SpMat own(n, n);
        own.setIdentity();
        std::mt19937 rng(9);
        std::normal_distribution<double> nd;
        Eigen::MatrixXd carried = Eigen::MatrixXd::Zero(n, 12);
        for (int r = 0; r < n; ++r)
            for (int c = 0; c < (r / 3 < 20 ? 12 : 6); ++c) carried(r, c) = (c < 6 ? 0.3 : 5.0) * nd(rng);
        const chudware::sim::MassMatrix M(own, &carried);
        const Eigen::MatrixXd whole = Eigen::MatrixXd(own) + carried * carried.transpose();
        CHECK((M * Eigen::MatrixXd::Identity(n, n) - whole).norm() < 1e-12 * whole.norm());
        const Eigen::VectorXd all = Eigen::GeneralizedSelfAdjointEigenSolver<Eigen::MatrixXd>(Eigen::MatrixXd(K), whole, Eigen::EigenvaluesOnly).eigenvalues();
        const auto shifted = [&](double place) {
            SpMat A = K - place * own;
            A.makeCompressed();
            return A;
        };
        SupernodalLLT llt;
        REQUIRE(llt.analyze(M.with_border(shifted(-1.0), -1.0, true), {}, M.border()));
        for (const int below : {0, 1, 2, 5, 11, 12, 13, 40, n / 2, n}) {
            const double place = below == 0 ? 0.5 * all(0) : below == n ? 1.1 * all(n - 1) : 0.5 * (all(below - 1) + all(below));
            double growth = 0.0, border_growth = 0.0;
            CHECK(llt.negative_eigenvalues(M.with_border(shifted(place), place), growth, 0, &border_growth) == below);
            CHECK(growth > 0.0);
            CHECK(border_growth > 0.0);
        }
        double growth = 0.0;  // a place below zero adds one for each column
        CHECK(llt.negative_eigenvalues(M.with_border(shifted(-2.0), -2.0), growth) == 12);
        CHECK(growth <= 1.0 + 1e-12);
        // Apart from the border it is the factor of the part alone.
        REQUIRE(llt.factorize(M.with_border(shifted(-1.0), -1.0, true)));
        Eigen::VectorXd rhs = Eigen::VectorXd::Zero(n + 12);
        rhs.head(n).setOnes();
        CHECK(rel(supernodal_solve(llt, rhs).head(n), reference_solve(shifted(-1.0), rhs.head(n))) < 1e-10);
        CHECK_FALSE(llt.analyze(K, {0}, 3));
        CHECK_FALSE(llt.analyze(K, {}, n));
    }
}

TEST_CASE("the units on a turning part count in full for its modes, though they stand beside the matrices") {
    using Complex = std::complex<double>;
    const SpMat K = tet10_box(4, 3, 3, 3, 5u);
    const int n = static_cast<int>(K.rows());
    SpMat own(n, n);
    own.setIdentity();
    std::mt19937 rng(4);
    std::normal_distribution<double> nd;
    Eigen::MatrixXd carried = Eigen::MatrixXd::Zero(n, 12);  // two units, one on every node and one on a few
    for (int r = 0; r < n; ++r)
        for (int c = 0; c < 3; ++c) {
            carried(r, c) = 0.3 * nd(rng);
            if (r / 3 < 20) carried(r, 6 + c) = 2.0 * nd(rng);
        }
    const chudware::sim::MassMatrix M(own, &carried);
    const Eigen::MatrixXd mass = Eigen::MatrixXd(own) + carried * carried.transpose();
    const auto first = [&](const Eigen::MatrixXd& stiff) {
        return Eigen::GeneralizedSelfAdjointEigenSolver<Eigen::MatrixXd>(stiff, mass);
    };
    const double lowest = std::sqrt(first(Eigen::MatrixXd(K)).eigenvalues()(0));
    const Eigen::Vector3d axis = Eigen::Vector3d(1, -2, 0.5).normalized();
    for (const double share : {0.0, 0.3, 0.9, 3.0}) {
        CAPTURE(share);
        const Eigen::Vector3d spin = share * lowest * axis;
        Eigen::Matrix3d turn;
        turn << 0, -spin(2), spin(1), spin(2), 0, -spin(0), -spin(1), spin(0), 0;
        // The part alone has the mass 1 at every node.
        std::vector<Eigen::Triplet<double>> softening, sideways;
        const Eigen::Matrix3d pull = -turn * turn;
        for (int i = 0; i < n; i += 3)
            for (int a = 0; a < 3; ++a)
                for (int b = 0; b < 3; ++b) softening.emplace_back(i + a, i + b, -pull(a, b)), sideways.emplace_back(i + a, i + b, 2.0 * turn(a, b));
        SpMat less(n, n), C(n, n);
        less.setFromTriplets(softening.begin(), softening.end());
        C.setFromTriplets(sideways.begin(), sideways.end());
        SpMat softened = K + less;
        softened.makeCompressed();
        const chudware::sim::SpinProblem problem(softened, M, C, spin);

        Eigen::MatrixXd stiff = Eigen::MatrixXd(softened), coriolis = Eigen::MatrixXd(C);
        for (const int unit : {0, 6}) {
            const Eigen::MatrixXd g = carried.middleCols(unit, 3);
            stiff -= g * pull * g.transpose();
            coriolis += 2.0 * g * turn * g.transpose();
        }
        const Eigen::VectorXd x = Eigen::VectorXd::Random(n);
        CHECK((problem.stiff(x) - stiff * x).norm() < 1e-12 * (stiff * x).norm());
        CHECK((problem.coriolis(x) - coriolis * x).norm() <= 1e-12 * (coriolis * x).norm());

        const auto still = first(stiff);
        const auto got = chudware::sim::spin_modes(problem, still.eigenvectors().leftCols(16), 8);
        if (still.eigenvalues()(0) <= 0.0) {
            CHECK(share == 3.0);
            CHECK_FALSE(got.ok);
            CHECK(got.gives_way);
            continue;
        }
        CHECK(share < 3.0);
        REQUIRE(got.ok);
        // [K 0; 0 M] z = w [-iC M; M 0] z, whose positive w are the frequencies.
        Eigen::MatrixXcd left = Eigen::MatrixXcd::Zero(2 * n, 2 * n), right = left;
        left.topLeftCorner(n, n) = stiff.cast<Complex>(), left.bottomRightCorner(n, n) = mass.cast<Complex>();
        right.topLeftCorner(n, n) = Complex(0, -1) * coriolis;
        right.topRightCorner(n, n) = right.bottomLeftCorner(n, n) = mass.cast<Complex>();
        const Eigen::VectorXd inverse = Eigen::GeneralizedSelfAdjointEigenSolver<Eigen::MatrixXcd>(right, left, Eigen::EigenvaluesOnly).eigenvalues();
        const auto exact = [&](int mode) { return 1.0 / inverse(2 * n - 1 - mode); };
        for (int m = 0; m < 8; ++m) CHECK(got.omega(m) == doctest::Approx(exact(m)).epsilon(1e-9));
        for (const int below : {0, 1, 2, 5, 12, 40, n / 2}) {
            const double omega = below == 0 ? 0.5 * exact(0) : 0.5 * (exact(below - 1) + exact(below));
            double off = 0.0;
            CHECK(chudware::sim::spin_modes_below(problem, omega, K.diagonal().mean(), off) == below);
            CHECK(off > 0.0);
        }
    }
}

TEST_CASE("unsupported inputs are rejected up front") {
    SupernodalLLT llt;
    SpMat rect(4, 3);
    rect.insert(0, 0) = 1.0;
    rect.makeCompressed();
    CHECK_FALSE(llt.analyze(rect));

    SpMat uncompressed(3, 3);
    uncompressed.reserve(Eigen::VectorXi::Constant(3, 2));
    for (int i = 0; i < 3; ++i) uncompressed.insert(i, i) = 1.0;
    CHECK_FALSE(llt.analyze(uncompressed));

    // A matrix whose pattern differs from the analyzed one cannot be factored.
    const SpMat A = tet10_box(2, 2, 2, 3, 2u);
    REQUIRE(llt.analyze(A));
    SpMat diag(A.rows(), A.cols());
    diag.setIdentity();
    diag.makeCompressed();
    CHECK_FALSE(llt.factorize(diag));
}

#ifdef CHUDWARE_WITH_CHOLMOD
#include "sim/cholmod_llt.h"

namespace {
// A graph with random links has no good elimination order, so a small matrix fills in as
// much as a very large solid mesh does.
Eigen::SparseMatrix<double> random_links(int n, int links) {
    std::mt19937 rng(7);
    std::uniform_int_distribution<int> pick(0, n - 1);
    std::vector<Eigen::Triplet<double>> entries;
    for (int i = 0; i < n; ++i) {
        entries.emplace_back(i, i, 4.0 * links);
        for (int k = 0; k < links; ++k) {
            const int j = pick(rng);
            if (j == i) continue;
            entries.emplace_back(i, j, -1.0);
            entries.emplace_back(j, i, -1.0);
        }
    }
    // Links picked twice add up; the diagonal still dominates every row that matters here.
    Eigen::SparseMatrix<double> A(n, n);
    A.setFromTriplets(entries.begin(), entries.end());
    return A;
}
}  // namespace

TEST_CASE("cholmod: a factor past 2^31 entries is analyzed with 64-bit indices, not crashed on") {
    const auto A = random_links(150000, 5);
    chudware::sim::CholmodFactor<int> narrow;
    narrow.analyzePattern(A);
    REQUIRE(narrow.status() == CHOLMOD_TOO_LARGE);
    CHECK(narrow.info() != Eigen::Success);
    narrow.factorize(A);  // read a missing factor before
    CHECK(narrow.info() != Eigen::Success);

    chudware::sim::CholmodLLT llt;
    llt.analyzePattern(A);
    CHECK(llt.uses_wide_indices());
    CHECK(llt.info() == Eigen::Success);
    CHECK(llt.cholmod().lnz > 2147483648.0);
}

TEST_CASE("cholmod: 32-bit and 64-bit factors give the same whole and half solves") {
    const auto A = random_links(400, 3);
    const Eigen::VectorXd b = Eigen::VectorXd::LinSpaced(400, -1.0, 2.0);
    chudware::sim::CholmodFactor<int> narrow;
    chudware::sim::CholmodFactor<SuiteSparse_long> wide;
    const auto check = [&](auto& llt) {
        llt.analyzePattern(A);
        llt.factorize(A);
        REQUIRE(llt.info() == Eigen::Success);
        const Eigen::VectorXd x = llt.solve(b);
        CHECK((A * x - b).norm() < 1e-12 * b.norm());
        Eigen::VectorXd half(400), y(400);
        llt.lower_solve(b.data(), half.data());
        llt.upper_solve(half.data(), y.data());
        CHECK((y - x).norm() < 1e-12 * x.norm());
    };
    check(narrow);
    check(wide);
}
#endif

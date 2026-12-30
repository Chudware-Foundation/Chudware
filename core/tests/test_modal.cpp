// Modal FEA suite — locks the round-3 N-1 fix (consistent mass matrix). A square-section
// cantilever has two orthogonal first-bending modes that MUST be near-degenerate. The old
// diagonal-lumped mass split them ~10% and read ~20% low; the consistent mass restores the
// pair. We mesh the beam with a y<->z SYMMETRIC Kuhn (6-tet-per-cube) decomposition so any
// residual split is the mass formulation's, not mesh asymmetry.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <complex>
#include <cstdio>
#include <map>
#include <utility>
#include <vector>

#include <Eigen/Dense>
#include <random>

#include "sim/block_modes.h"
#include "sim/directional_material.h"
#include "sim/fea_modal.h"
#include "sim/fea_vibration.h"
#include "sim/support_forces.h"
#include "sim/launch_levels.h"

namespace {

// Build a beam [0,L] x [0,a] x [0,a] meshed nx x 1 x 1 cells, each cube split into the 6
// Kuhn tets sharing the main diagonal. That decomposition is invariant under swapping the
// y and z axes, so the mesh itself is y<->z symmetric (no mesh-induced mode split).
struct Mesh {
    std::vector<double> pts;   // 3*N
    std::vector<int> tets;     // 4*M
    std::vector<int> fixed;    // nodes at x≈0
};

// Rectangular-section variant: [0,L] x [0,ay] x [0,az], meshed nx x ny x nz Kuhn cells.
Mesh beam_mesh_rect(double L, double ay, double az, int nx, int ny, int nz) {
    Mesh m;
    auto nid = [&](int i, int j, int k) { return (i * (ny + 1) + j) * (nz + 1) + k; };
    for (int i = 0; i <= nx; ++i)
        for (int j = 0; j <= ny; ++j)
            for (int k = 0; k <= nz; ++k) {
                m.pts.push_back(L * i / nx);
                m.pts.push_back(ay * j / ny);
                m.pts.push_back(az * k / nz);
                if (i == 0) m.fixed.push_back(nid(i, j, k));
            }
    const int paths[6][4][3] = {
        {{0,0,0},{1,0,0},{1,1,0},{1,1,1}}, {{0,0,0},{1,0,0},{1,0,1},{1,1,1}},
        {{0,0,0},{0,1,0},{1,1,0},{1,1,1}}, {{0,0,0},{0,1,0},{0,1,1},{1,1,1}},
        {{0,0,0},{0,0,1},{1,0,1},{1,1,1}}, {{0,0,0},{0,0,1},{0,1,1},{1,1,1}},
    };
    for (int ci = 0; ci < nx; ++ci)
        for (int cj = 0; cj < ny; ++cj)
            for (int ck = 0; ck < nz; ++ck)
                for (int t = 0; t < 6; ++t)
                    for (int v = 0; v < 4; ++v) {
                        const int* d = paths[t][v];
                        m.tets.push_back(nid(ci + d[0], cj + d[1], ck + d[2]));
                    }
    return m;
}

Mesh beam_mesh(double L, double a, int nx, int ny, int nz) {
    Mesh m;
    auto nid = [&](int i, int j, int k) { return (i * (ny + 1) + j) * (nz + 1) + k; };
    for (int i = 0; i <= nx; ++i)
        for (int j = 0; j <= ny; ++j)
            for (int k = 0; k <= nz; ++k) {
                m.pts.push_back(L * i / nx);
                m.pts.push_back(a * j / ny);
                m.pts.push_back(a * k / nz);
                if (i == 0) m.fixed.push_back(nid(i, j, k));
            }
    // 6 Kuhn paths (orderings of incrementing x,y,z): each is {000, mid1, mid2, 111}. The
    // set is invariant under y<->z swap, so a grid with ny==nz stays globally symmetric.
    const int paths[6][4][3] = {
        {{0,0,0},{1,0,0},{1,1,0},{1,1,1}}, {{0,0,0},{1,0,0},{1,0,1},{1,1,1}},
        {{0,0,0},{0,1,0},{1,1,0},{1,1,1}}, {{0,0,0},{0,1,0},{0,1,1},{1,1,1}},
        {{0,0,0},{0,0,1},{1,0,1},{1,1,1}}, {{0,0,0},{0,0,1},{0,1,1},{1,1,1}},
    };
    for (int ci = 0; ci < nx; ++ci)
        for (int cj = 0; cj < ny; ++cj)
            for (int ck = 0; ck < nz; ++ck)
                for (int t = 0; t < 6; ++t)
                    for (int v = 0; v < 4; ++v) {
                        const int* d = paths[t][v];
                        m.tets.push_back(nid(ci + d[0], cj + d[1], ck + d[2]));
                    }
    return m;
}

// Promote a tet4 mesh to tet10 by inserting a mid-edge node on every unique edge. The
// 6 local edges are emitted in the SAME order fea_modal_solve's tet10 shape functions
// expect: {0,1},{1,2},{2,0},{3,0},{3,2},{3,1}. Mid-edge nodes whose two endpoints are
// both at x≈0 are added to `fixed` so the clamped face stays fully built-in.
struct Mesh10 {
    std::vector<double> pts;
    std::vector<int> tets;   // 10*M
    std::vector<int> fixed;
};

Mesh10 to_tet10(const Mesh& m4) {
    Mesh10 m;
    m.pts = m4.pts;
    std::map<std::pair<int, int>, int> mid;
    auto midnode = [&](int a, int b) {
        auto key = std::minmax(a, b);
        auto it = mid.find({key.first, key.second});
        if (it != mid.end()) return it->second;
        int id = static_cast<int>(m.pts.size() / 3);
        for (int c = 0; c < 3; ++c)
            m.pts.push_back(0.5 * (m.pts[a * 3 + c] + m.pts[b * 3 + c]));
        mid.emplace(std::make_pair(key.first, key.second), id);
        return id;
    };
    const int LE[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
    const int nt = static_cast<int>(m4.tets.size() / 4);
    for (int e = 0; e < nt; ++e) {
        int c[4];
        for (int j = 0; j < 4; ++j) c[j] = m4.tets[e * 4 + j];
        for (int j = 0; j < 4; ++j) m.tets.push_back(c[j]);
        for (int ed = 0; ed < 6; ++ed) m.tets.push_back(midnode(c[LE[ed][0]], c[LE[ed][1]]));
    }
    const int nn = static_cast<int>(m.pts.size() / 3);
    for (int n = 0; n < nn; ++n)
        if (std::abs(m.pts[n * 3]) < 1e-9) m.fixed.push_back(n);
    return m;
}

}  // namespace

// The CONSISTENT mass matrix is correct iff a FREE-FREE body has exactly 6 (near-)zero
// rigid-body modes and a positive first elastic mode. A diagonal-lumped mass passes the
// rank test too, but a botched consistent-mass assembly (asymmetric / wrong coefficients)
// would corrupt the rigid-body null space. This is the formulation check behind Bug N-1.
TEST_CASE("modal: free-free body has 6 rigid-body modes then a positive elastic mode") {
    Mesh m = beam_mesh(100.0, 12.0, 10, 2, 2);
    auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, 210000.0, 0.30, 7.85,
                                         /*fixed*/ {}, /*n_modes*/ 9);
    REQUIRE(r.ok);
    REQUIRE(r.freqs_hz.size() >= 8);
    // First six are rigid-body (≈0); the lowest elastic mode (index 6) is clearly nonzero.
    for (int i = 0; i < 6; ++i) CHECK(r.freqs_hz[i] < 5.0);
    CHECK(r.freqs_hz[6] > 100.0);
    CHECK(r.freqs_hz[7] >= r.freqs_hz[6]);  // ascending
}

// A cantilever's bending modes come out as REAL, positive, ascending frequencies in a
// physically sane band. (Tight first-pair degeneracy needs a 4-fold-symmetric mesh; a
// single-diagonal tet mesh stays mildly anisotropic — see N-1 notes — so we don't assert
// it here. The consistent mass removes the lumped-mass low bias, which this band checks.)
TEST_CASE("modal: square cantilever bending modes are sane") {
    Mesh m = beam_mesh(100.0, 12.0, 20, 3, 3);
    auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, 210000.0, 0.30, 7.85,
                                         m.fixed, /*n_modes*/ 4);
    REQUIRE(r.ok);
    REQUIRE(r.freqs_hz.size() >= 2);
    const double f1 = r.freqs_hz[0], f2 = r.freqs_hz[1];
    CHECK(f1 > 400.0);     // not collapsed / not the lumped-mass ~20%-low reading
    CHECK(f1 < 1700.0);    // not absurd (coarse linear tets read a little stiff)
    CHECK(f2 >= f1);       // ascending
    CHECK(f2 < 1.5 * f1);  // the two are the first-bending pair, not f1 + a far higher mode
}

// N-1, the real cure: 2nd-order (tet10) elements. On the SAME beam the quadratic element
// (a) reads close to the Euler-Bernoulli reference (~1000 Hz for this 100x12x12 steel
// cantilever) instead of the coarse-tet4 bias, and (b) keeps the first bending PAIR tightly
// degenerate (no ~10% square-section split). We assert both, plus that tet10 reads LOWER
// (less over-stiff) than tet4 on the identical geometry.
TEST_CASE("modal: tet10 reads near Euler-Bernoulli with a tight bending pair (N-1)") {
    Mesh m4 = beam_mesh(100.0, 12.0, 16, 2, 2);
    Mesh10 m = to_tet10(m4);
    auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, 210000.0, 0.30, 7.85,
                                         m.fixed, /*n_modes*/ 4, /*nodes_per_elem*/ 10);
    REQUIRE(r.ok);
    REQUIRE(r.freqs_hz.size() >= 2);
    const double f1 = r.freqs_hz[0], f2 = r.freqs_hz[1];
    CHECK(f1 > 850.0);      // near the ~1000 Hz Euler-Bernoulli first bending, not low/stiff
    CHECK(f1 < 1150.0);
    CHECK(f2 >= f1);        // ascending
    CHECK(f2 < 1.06 * f1);  // first bending PAIR near-degenerate — the N-1 split is gone

    // Same geometry, tet4: more over-stiff than tet10 (so its f1 sits higher).
    auto r4 = chudware::sim::fea_modal_solve(m4.pts, m4.tets, 210000.0, 0.30, 7.85,
                                          m4.fixed, /*n_modes*/ 4, /*nodes_per_elem*/ 4);
    REQUIRE(r4.ok);
    CHECK(r4.freqs_hz[0] >= f1);  // tet4 stiffer => not below the tet10 reading
}

// With one element across, the twisting mode has no jump of stress between elements, and only the free
// surface shows that the mesh is wrong.
TEST_CASE("modal: the stated mesh error follows the real one") {
    const auto solve = [](int along, int across) {
        const Mesh10 m = to_tet10(beam_mesh_rect(100.0, 12.0, 9.0, along, across, across));
        auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, 210000.0, 0.30, 7.85, m.fixed, 6, 10);
        REQUIRE(r.ok);
        REQUIRE(r.mesh_error.size() == 6);
        return r;
    };
    const auto exact = solve(32, 4);
    for (const auto& [along, across] : {std::pair{4, 1}, std::pair{8, 1}, std::pair{8, 2}, std::pair{16, 2}}) {
        const auto r = solve(along, across);
        for (std::size_t m = 0; m < 5; ++m) {  // the sixth changes place with the lengthwise mode
            const double real = r.freqs_hz[m] / exact.freqs_hz[m] - 1.0, stated = r.mesh_error[m];
            std::printf("%d by %d, mode %d: %.2f%% too high, stated %.2f%%\n", along, across, static_cast<int>(m) + 1,
                        100 * real, 100 * stated);
            CHECK(real > 0.0);
            CHECK(stated > 0.4 * real);
            CHECK(stated < 4.0 * real + 0.01);
        }
    }
    for (double stated : exact.mesh_error) CHECK(stated < 0.01);
}

TEST_CASE("modal: the stated mesh error allows for stress that jumps where two materials meet") {
    const Mesh10 m = to_tet10(beam_mesh_rect(100.0, 12.0, 8.0, 32, 4, 4));
    chudware::sim::FeaMaterials layers;
    layers.materials = {{210000.0, 0.3, 250.0, 7.85}, {2000.0, 0.3, 30.0, 1.2}};
    for (std::size_t e = 0; e < m.tets.size(); e += 10) {
        double z = 0.0;
        for (std::size_t k = 0; k < 4; ++k) z += m.pts[3 * static_cast<std::size_t>(m.tets[e + k]) + 2] / 4.0;
        layers.elem_material.push_back(z > 4.0);
    }
    const auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, 210000.0, 0.3, 7.85, m.fixed, 4, 10, {}, {}, layers);
    REQUIRE(r.ok);
    for (double stated : r.mesh_error) {
        std::printf("two layers: stated %.2f%%\n", 100 * stated);
        CHECK(stated < 0.02);
    }
}

TEST_CASE("modal: a rigid motion and linear elements state no mesh error") {
    const Mesh m = beam_mesh(60.0, 12.0, 5, 1, 1);
    const Mesh10 q = to_tet10(m);
    const auto free = chudware::sim::fea_modal_solve(q.pts, q.tets, 210000.0, 0.3, 7.85, {}, 7, 10);
    REQUIRE(free.ok);
    for (std::size_t i = 0; i < 6; ++i) CHECK(std::isnan(free.mesh_error[i]));
    CHECK(free.mesh_error[6] > 0.0);
    const auto linear = chudware::sim::fea_modal_solve(m.pts, m.tets, 210000.0, 0.3, 7.85, m.fixed, 2, 4);
    REQUIRE(linear.ok);
    for (double stated : linear.mesh_error) CHECK(std::isnan(stated));
}

// F3 — NON-SQUARE cantilever first bending near the analytic value. A 200(x) x 20(y) x
// 10(z) steel cantilever bends most easily about the y-axis (the 10 mm dimension), giving
// Euler-Bernoulli f1 = (1.875^2/2pi) sqrt(E I / (rho A L^4)) ~ 209 Hz with I = b h^3/12,
// b=20, h=10. The consistent tet10 mass (M_ij = rho * mapped-volume * exact N_iN_j moments)
// must read in that band — the old corner-tet-volume mass mis-stated the inertia on
// distorted high-aspect elements and read several-fold high (Bug F3). On a STRAIGHT mesh the
// Gauss-integrated mapped volume equals the corner volume exactly, so this also confirms the
// fix did not perturb a regular mesh. f2 (bending about the 20 mm dimension) sits higher,
// near ~418 Hz, and must be well above f1.
TEST_CASE("modal: non-square cantilever f1 near Euler-Bernoulli (~209 Hz) (F3)") {
    Mesh m4 = beam_mesh_rect(200.0, 20.0, 10.0, 24, 3, 2);
    Mesh10 m = to_tet10(m4);
    auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, 210000.0, 0.30, 7.85,
                                         m.fixed, /*n_modes*/ 3, /*nodes_per_elem*/ 10);
    REQUIRE(r.ok);
    REQUIRE(r.freqs_hz.size() >= 2);
    const double f1 = r.freqs_hz[0], f2 = r.freqs_hz[1];
    MESSAGE("F3 non-square f1=", f1, " f2=", f2, " (analytic weak~209, strong~418)");
    // f1 near the 209 Hz weak-axis Euler-Bernoulli value. The band is generous on the high
    // side for the coarse straight mesh (slightly over-stiff), but its UPPER bound (300 Hz)
    // categorically rejects the ~762 Hz the corner-volume mass produced — F3's 3.x-too-high
    // signature. Lower bound guards against a collapse.
    CHECK(f1 > 150.0);
    CHECK(f1 < 300.0);
    CHECK(f2 >= f1);               // ascending
    CHECK(f2 > 1.25 * f1);         // strong-axis bending is distinctly higher (not degenerate)
}

// F6 — a FREE-FREE (no fixtures) non-square body is a VALID unconstrained solve: it must
// return ~6 rigid-body modes near 0 Hz and then positive elastic modes, NOT an error. The
// solver already supports fixtures=={} (the negative spectral shift keeps the singular K
// factorable); this pins that contract for a rectangular section too.
TEST_CASE("modal: free-free non-square body returns rigid-body modes, not an error (F6)") {
    Mesh m = beam_mesh_rect(120.0, 20.0, 10.0, 12, 2, 1);
    auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, 210000.0, 0.30, 7.85,
                                         /*fixed*/ {}, /*n_modes*/ 9);
    REQUIRE(r.ok);                       // empty fixtures is NOT an error
    REQUIRE(r.freqs_hz.size() >= 8);
    for (int i = 0; i < 6; ++i) CHECK(r.freqs_hz[i] < 5.0);   // 6 rigid-body modes ~0 Hz
    CHECK(r.freqs_hz[6] > 50.0);                              // first elastic mode is positive
    CHECK(r.freqs_hz[7] >= r.freqs_hz[6]);                    // ascending
}

// C4 regression (fixed 2026-07-12): with n_modes=8 on a slender tet10 free-free beam the
// old solver (k_req = n_modes, ncv = 2k+1) converged only PART of the 6-fold-degenerate
// rigid cluster and silently substituted elastic modes — observed 3 rigid + 5 elastic.
// The solver now over-requests + widens the subspace + verifies the rigid count
// internally, so the caller gets all 6 rigid modes even at small n_modes.
TEST_CASE("modal: free-free tet10 slender beam resolves ALL 6 rigid modes at n_modes=8 (C4)") {
    Mesh m4 = beam_mesh(100.0, 12.0, 16, 2, 2);
    Mesh10 m = to_tet10(m4);
    auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, 210000.0, 0.30, 7.85,
                                         /*fixed*/ {}, /*n_modes*/ 8, /*npe*/ 10);
    REQUIRE(r.ok);
    REQUIRE(r.freqs_hz.size() == 8);  // truncated back to the caller's count
    int rigid = 0;
    for (double f : r.freqs_hz) if (f < 0.5) ++rigid;
    CHECK(rigid == 6);                                    // the full degenerate cluster
    CHECK(r.freqs_hz[6] > 100.0);                         // then real elastic modes
    CHECK(r.freqs_hz[7] >= r.freqs_hz[6]);                // ascending
}

TEST_CASE("modal: free-free rigid cluster survives even when n_modes < 6") {
    Mesh m = beam_mesh(100.0, 12.0, 10, 2, 2);
    auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, 210000.0, 0.30, 7.85,
                                         /*fixed*/ {}, /*n_modes*/ 4);
    REQUIRE(r.ok);
    REQUIRE(r.freqs_hz.size() == 4);
    for (double f : r.freqs_hz) CHECK(f < 0.5);  // the 4 lowest are all rigid (~0 Hz)
}


// A long, thin leaf in fine elements: its first mode is about 1e-13 of the average K/M
// diagonal ratio. A spectral shift scaled to that ratio sat far beyond every wanted mode,
// and the solve ran on without converging.
TEST_CASE("modal: a soft slender leaf converges to its beam frequency") {
    const double L = 300.0, b = 1.0, t = 0.5, E = 2100.0, rho = 1.27;
    const Mesh10 m = to_tet10(beam_mesh_rect(L, b, t, 300, 2, 2));
    const auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, E, 0.38, rho,
                                                  m.fixed, /*n_modes*/ 6, /*npe*/ 10);
    REQUIRE(r.ok);
    // Clamped-free Euler-Bernoulli bending; E in MPa and g/mm^3 give (rad/s)^2 / 1e6.
    const auto beam_hz = [&](double beta, double h) {
        return beta * beta / (2.0 * 3.14159265358979323846) *
               std::sqrt(E * 1e6 * h * h / (12.0 * rho * 1e-3)) / (L * L);
    };
    CHECK(r.freqs_hz[0] == doctest::Approx(beam_hz(1.87510, t)).epsilon(0.02));
    CHECK(r.freqs_hz[1] == doctest::Approx(beam_hz(1.87510, b)).epsilon(0.02));
    CHECK(r.freqs_hz[2] == doctest::Approx(beam_hz(4.69409, t)).epsilon(0.02));
}

TEST_CASE("modal: degenerate elements are rejected before eigensolve") {
    const std::vector<double> points = {
        0, 0, 0,  1, 0, 0,  0, 1, 0,  1, 1, 0};
    const std::vector<int> tets = {0, 1, 2, 3};
    const auto result = chudware::sim::fea_modal_solve(
        points, tets, 210000.0, 0.3, 7.85, {}, 1, 4);
    CHECK_FALSE(result.ok);
    CHECK(result.error.find("degenerate") != std::string::npos);
}

TEST_CASE("modal: invalid material and connectivity fail deterministically") {
    const std::vector<double> points = {
        0, 0, 0,  1, 0, 0,  0, 1, 0,  0, 0, 1};
    const std::vector<int> valid = {0, 1, 2, 3};
    CHECK_FALSE(chudware::sim::fea_modal_solve(
                    points, valid, 210000.0, 0.3, 0.0, {}, 1, 4)
                    .ok);
    const std::vector<int> invalid = {0, 1, 2, 4};
    const auto result = chudware::sim::fea_modal_solve(
        points, invalid, 210000.0, 0.3, 7.85, {}, 1, 4);
    CHECK_FALSE(result.ok);
    CHECK(result.error.find("index") != std::string::npos);
}

TEST_CASE("modal: a pre-cancelled token aborts before assembly") {
    Mesh mesh = beam_mesh(10.0, 2.0, 2, 1, 1);
    auto token = std::make_shared<std::atomic<bool>>(true);
    const auto result = chudware::sim::fea_modal_solve(
        mesh.pts, mesh.tets, 210000.0, 0.3, 7.85, mesh.fixed, 2, 4,
        token);
    CHECK_FALSE(result.ok);
    CHECK(result.error.find("cancelled") != std::string::npos);
}

// A carried part (camera, motor) as a point mass tied to the free end, against beam theory:
// f = sqrt(k / (M + 33/140 m)) / 2pi with k = 3EI/L^3 at the tip, and k = 3EI/((L+e)^3 - e^3)
// when the mass hangs a rigid distance e past it (the beam's own share is then small).
TEST_CASE("modal: an attached mass lowers a cantilever's frequency as beam theory says") {
    const double L = 100.0, a = 12.0, E = 210000.0, rho = 7.85, grams = 500.0;
    Mesh10 m = to_tet10(beam_mesh(L, a, 16, 2, 2));
    std::vector<int> tip;
    std::vector<double> weights;
    for (int n = 0; n < static_cast<int>(m.pts.size() / 3); ++n)
        if (std::abs(m.pts[n * 3] - L) < 1e-9) {
            tip.push_back(n);
            weights.push_back(1.0);
        }
    const auto tie = chudware::sim::RemotePoint::build(m.pts, tip, weights);
    REQUIRE(tie);
    const double I = a * a * a * a / 12.0, beam_g = L * a * a * rho * 1e-3;
    const double pi = std::acos(-1.0);
    for (const double e : {0.0, 100.0}) {
        CAPTURE(e);
        const Eigen::Vector3d at = tie->centroid + Eigen::Vector3d(e, 0, 0);
        const auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, E, 0.30, rho, m.fixed, 2, 10,
                                                   {}, {{grams, at, *tie}}, {}, {}, Eigen::Vector3d::UnitY());
        REQUIRE(r.ok);
        if (e == 0.0) {  // one g sideways bends the beam by the weight at its tip and its own
            double most = 0.0;
            for (std::size_t i = 1; i < r.steady_shape.size(); i += 3) most = std::max(most, std::abs(r.steady_shape[i]));
            const double g = 9806.65e-6;  // N per gram
            CHECK(most == doctest::Approx(g * (grams / 3.0 + beam_g / 8.0) * L * L * L / (E * I)).epsilon(0.03));
        }
        const double k = 3.0 * E * I / (std::pow(L + e, 3) - std::pow(e, 3));  // N/mm
        const double moving = grams + (e == 0.0 ? 33.0 / 140.0 * beam_g : 0.0);
        CHECK(r.freqs_hz[0] ==
              doctest::Approx(std::sqrt(k * 1e6 / moving) / (2.0 * pi)).epsilon(0.03));
        // The base moving along y carries the heavy mass with it, and the first bending pair
        // is nearly all of that motion, so those modes add up to about 1 at the mass.
        double moved = 0.0;
        for (int mode = 0; mode < 2; ++mode)
            for (std::size_t i = 0; i < tie->nodes.size(); ++i) {
                const std::size_t n = (static_cast<std::size_t>(mode) * r.n_nodes + tie->nodes[i]) * 3;
                const Eigen::Vector3d u(r.mode_shapes[n], r.mode_shapes[n + 1], r.mode_shapes[n + 2]);
                moved += r.participation[mode * 3 + 1] * tie->follow(m.pts, i, at).row(1).dot(u);
            }
        CHECK(moved == doctest::Approx(1.0).epsilon(0.06));
    }
}

TEST_CASE("modal: the size of an attached unit slows how it rocks and twists as the theory says") {
    // A cube on the tip of a beam that weighs almost nothing: for each plane two unknowns, movement and turn of the tip.
    const double L = 400.0, a = 10.0, E = 210000.0, nu = 0.3, grams = 500.0, side = 100.0;
    const Mesh10 m = to_tet10(beam_mesh(L, a, 60, 3, 3));
    std::vector<int> tip;
    for (int n = 0; n < static_cast<int>(m.pts.size() / 3); ++n)
        if (std::abs(m.pts[3 * n] - L) < 1e-9) tip.push_back(n);
    chudware::sim::FeaAttachedMass cube;
    cube.mass_g = grams;
    cube.tie = *chudware::sim::RemotePoint::build(m.pts, tip, std::vector<double>(tip.size(), 1.0));
    cube.at = cube.tie.centroid;
    const double turning = grams * side * side / 6.0, EI = E * a * a * a * a / 12.0;
    cube.inertia.setConstant(turning);
    const auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, E, nu, 1e-4, m.fixed, 6, 10, {}, {cube});
    REQUIRE_MESSAGE(r.ok, r.error);
    const double grams_to_tonnes = 1e-6, mass = grams * grams_to_tonnes, J = turning * grams_to_tonnes;
    Eigen::Matrix2d K, own;
    K << 12 * EI / (L * L * L), -6 * EI / (L * L), -6 * EI / (L * L), 4 * EI / L;
    own << mass, 0, 0, J;
    const Eigen::Vector2d bends = Eigen::GeneralizedSelfAdjointEigenSolver<Eigen::Matrix2d>(K, own).eigenvalues();
    const double twist = E / (2 * (1 + nu)) * 0.140577 * a * a * a * a / L / J;  // Saint-Venant, square section
    std::vector<double> theory;
    for (const double square : {bends(0), bends(0), bends(1), bends(1), twist, E * a * a / L / mass})
        theory.push_back(std::sqrt(square) / (2 * std::acos(-1.0)));
    std::sort(theory.begin(), theory.end());
    for (std::size_t i = 0; i < theory.size(); ++i) {
        CAPTURE(i);
        CHECK(r.freqs_hz[i] == doctest::Approx(theory[i]).epsilon(0.005));
    }
    // As a point it would swing far too fast in the shapes that turn it.
    cube.inertia.setZero();
    const auto point = chudware::sim::fea_modal_solve(m.pts, m.tets, E, nu, 1e-4, m.fixed, 3, 10, {}, {cube});
    REQUIRE_MESSAGE(point.ok, point.error);
    CHECK(point.freqs_hz[0] > 1.01 * r.freqs_hz[0]);
    CHECK(point.freqs_hz[2] > 3 * theory[2]);
}

TEST_CASE("remote point: nodes on one line cannot carry a moment and are refused") {
    CHECK_FALSE(chudware::sim::RemotePoint::build({0, 0, 0, 1, 0, 0, 2, 0, 0}, {0, 1, 2}, {1, 1, 1}));
}

// Two materials in one body. With the clamped half close to rigid, only the free half bends:
// f = 1.875^2 / (2 pi) * sqrt(E I / (rho A (L/2)^4)); four times its density halves that.
TEST_CASE("modal: each element uses its own stiffness and density") {
    const double L = 200.0, a = 8.0, E = 70000.0, rho = 2.7;
    const Mesh10 m = to_tet10(beam_mesh(L, a, 32, 1, 1));
    auto first = [&](double tip_density) {
        chudware::sim::FeaMaterials table;
        table.materials = {{E * 1e4, 0.3, 250.0, rho}, {E, 0.3, 250.0, tip_density}};
        for (std::size_t e = 0; e < m.tets.size(); e += 10) {
            double x = 0.0;
            for (int k = 0; k < 4; ++k) x += m.pts[m.tets[e + k] * 3] / 4.0;
            table.elem_material.push_back(x > L / 2 ? 1 : 0);
        }
        // The scalar arguments are ignored once there is a table.
        const auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, 1.0, 0.0, 1.0, m.fixed, 1, 10,
                                                   {}, {}, table);
        REQUIRE(r.ok);
        return r.freqs_hz[0];
    };
    const double half = L / 2, pi = std::acos(-1.0);
    const double beam = 1.8751 * 1.8751 / (2 * pi) *
                        std::sqrt(E * 1e6 * a * a / 12.0 / (rho * 1e-3 * std::pow(half, 4)));
    CHECK(first(rho) == doctest::Approx(beam).epsilon(0.03));
    CHECK(first(4 * rho) == doctest::Approx(first(rho) / 2).epsilon(0.01));

    chudware::sim::FeaMaterials short_table;
    short_table.materials = {{E, 0.3, 250.0, rho}};
    short_table.elem_material = {0};
    CHECK_FALSE(chudware::sim::fea_modal_solve(m.pts, m.tets, E, 0.3, rho, m.fixed, 1, 10, {}, {},
                                            short_table).ok);
}

// Two halves meshed apart and bonded where they meet vibrate like the one-piece beam.
TEST_CASE("modal: bonded bodies vibrate as one part") {
    const double L = 200.0, a = 8.0, E = 70000.0, rho = 2.7;
    const Mesh10 whole = to_tet10(beam_mesh(L, a, 32, 1, 1));
    const auto one = chudware::sim::fea_modal_solve(whole.pts, whole.tets, E, 0.3, rho, whole.fixed, 1, 10);
    REQUIRE(one.ok);
    Mesh10 m = to_tet10(beam_mesh(L / 2, a, 16, 1, 1));
    const Mesh10 half = m;
    const int n = static_cast<int>(half.pts.size() / 3);
    for (int i = 0; i < n; ++i) {
        m.pts.push_back(half.pts[i * 3] + L / 2);
        m.pts.push_back(half.pts[i * 3 + 1]);
        m.pts.push_back(half.pts[i * 3 + 2]);
    }
    for (int id : half.tets) m.tets.push_back(id + n);
    std::vector<chudware::sim::BondSpring> ties;
    for (int i = 0; i < n; ++i)
        for (int j : half.fixed)
            if (std::abs(half.pts[i * 3] - L / 2) < 1e-9 &&
                std::abs(half.pts[i * 3 + 1] - half.pts[j * 3 + 1]) < 1e-9 &&
                std::abs(half.pts[i * 3 + 2] - half.pts[j * 3 + 2]) < 1e-9)
                ties.push_back({i, j + n, E * a});
    REQUIRE(ties.size() == half.fixed.size());
    const auto two = chudware::sim::fea_modal_solve(m.pts, m.tets, E, 0.3, rho, half.fixed, 1, 10, {}, {},
                                                 {}, ties);
    REQUIRE(two.ok);
    CHECK(two.freqs_hz[0] == doctest::Approx(one.freqs_hz[0]).epsilon(0.02));
}

namespace {

// How many of the lowest frequencies of `arms` equal arms side by side are not those of one arm, each of them `arms` times.
int wrong_of_equal_arms(int cells, bool held, int arms, int modes, bool little_memory = false) {
    const Mesh10 arm = to_tet10(beam_mesh_rect(80.0, 6.0, 3.0, cells, 1, 1));
    const auto solve = [&](const Mesh10& mesh, int n_modes) {
        const auto r = chudware::sim::fea_modal_solve(mesh.pts, mesh.tets, 70000.0, 0.3, 2.7, held ? mesh.fixed : std::vector<int>{},
                                                      n_modes, 10, {}, {}, {}, {}, {}, {}, {}, 0.0, {}, 0.0, {}, false, {}, little_memory);
        REQUIRE_MESSAGE(r.ok, r.error);
        CHECK((little_memory ? r.searched_twice : r.all_counted));
        return r.freqs_hz;
    };
    const std::vector<double> alone = solve(arm, held ? 8 : 14);
    const int n = static_cast<int>(arm.pts.size() / 3);
    Mesh10 rack;
    for (int a = 0; a < arms; ++a) {
        for (int i = 0; i < n; ++i)
            rack.pts.insert(rack.pts.end(), {arm.pts[3 * i], arm.pts[3 * i + 1] + 20.0 * a, arm.pts[3 * i + 2]});
        for (int id : arm.tets) rack.tets.push_back(id + a * n);
        for (int id : arm.fixed) rack.fixed.push_back(id + a * n);
    }
    modes = std::min(modes, arms * static_cast<int>(alone.size()));
    const std::vector<double> got = solve(rack, modes);
    int wrong = 0;
    for (int m = 0; m < modes; ++m) wrong += std::abs(got[m] - alone[m / arms]) > 1e-5 * alone.back();
    return wrong;
}

}  // namespace

// Equal parts have equal frequencies, one for each of them. An iteration that starts from one vector can overlook some and
// give higher modes in their place, as it did in these cases, so the solver counts what lies below (P13).
TEST_CASE("modal: no mode is missing among many equal ones") {
    CHECK(wrong_of_equal_arms(8, true, 20, 20) == 0);
    CHECK(wrong_of_equal_arms(8, false, 3, 7) == 0);
    CHECK(wrong_of_equal_arms(8, false, 3, 20) == 0);
    CHECK(wrong_of_equal_arms(4, false, 9, 45) == 0);
    CHECK(wrong_of_equal_arms(4, false, 40, 45) == 0);
    CHECK(wrong_of_equal_arms(8, true, 20, 20, true) == 0);
    CHECK(wrong_of_equal_arms(8, false, 3, 20, true) == 0);
    CHECK(wrong_of_equal_arms(4, false, 40, 45, true) == 0);
}

TEST_CASE("modal: no mode is missing among equal arms that turn on a hub") {
    const Mesh10 arm = to_tet10(beam_mesh_rect(80.0, 6.0, 3.0, 8, 1, 1));
    const int n = static_cast<int>(arm.pts.size() / 3), arms = 12;
    const auto solve = [&](const Mesh10& mesh, int modes) {
        chudware::sim::SteadyLoad turning;
        turning.nodal_forces.assign(mesh.pts.size(), 0.0);
        turning.spin = {0.0, 0.0, 1500.0};
        return chudware::sim::fea_modal_solve(mesh.pts, mesh.tets, 70000.0, 0.3, 2.7, mesh.fixed, modes, 10, {}, {}, {}, {}, {}, turning);
    };
    const auto place = [&](int count) {
        Mesh10 hub;
        for (int a = 0; a < count; ++a) {
            const double c = std::cos(6.283185307179586 * a / arms), s = std::sin(6.283185307179586 * a / arms);
            for (int i = 0; i < n; ++i) {
                const double x = arm.pts[3 * i] + 20.0, y = arm.pts[3 * i + 1] - 3.0;
                hub.pts.insert(hub.pts.end(), {c * x - s * y, s * x + c * y, arm.pts[3 * i + 2]});
            }
            for (int id : arm.tets) hub.tets.push_back(id + a * n);
            for (int id : arm.fixed) hub.fixed.push_back(id + a * n);
        }
        return hub;
    };
    const auto alone = solve(place(1), 4);
    REQUIRE_MESSAGE(alone.ok, alone.error);
    CHECK(alone.all_counted);
    for (const int modes : {1, 5, 12, 20, 30}) {
        const auto r = solve(place(arms), modes);
        REQUIRE_MESSAGE(r.ok, r.error);
        CHECK(r.all_counted);
        int wrong = 0;
        for (int m = 0; m < modes; ++m) wrong += std::abs(r.freqs_hz[m] - alone.freqs_hz[m / arms]) > 1e-5 * alone.freqs_hz[3];
        CHECK_MESSAGE(wrong == 0, modes << " modes, " << wrong << " wrong");
    }
}

TEST_CASE("modal: every mode up to a frequency is found, and the next one") {
    const Mesh10 beam = to_tet10(beam_mesh_rect(80.0, 6.0, 3.0, 8, 1, 1));
    chudware::sim::SteadyLoad turning;
    turning.nodal_forces.assign(beam.pts.size(), 0.0);
    turning.spin = {0.0, 0.0, 1500.0};
    for (const char* kind : {"held", "floating", "turning"}) {
        const std::string name = kind;
        const auto solve = [&](int modes, double up_to_hz) {
            return chudware::sim::fea_modal_solve(beam.pts, beam.tets, 70000.0, 0.3, 2.7, name == "floating" ? std::vector<int>{} : beam.fixed,
                                                  modes, 10, {}, {}, {}, {}, {},
                                                  name == "turning" ? std::optional(turning) : std::nullopt, {}, up_to_hz);
        };
        const auto all = solve(24, 0.0);
        REQUIRE_MESSAGE(all.ok, all.error);
        CHECK(all.modes_below == -1);
        for (const int below : {name == "floating" ? 6 : 0, 7, 12, 21}) {
            const double from = below ? all.freqs_hz[below - 1] : 0.0;
            const auto r = solve(1, 0.5 * (from + all.freqs_hz[below]));
            REQUIRE_MESSAGE(r.ok, r.error);
            CHECK_MESSAGE(r.modes_below == below, name, " below ", below);
            CHECK(r.all_counted);
            REQUIRE(r.n_modes == below + 1);
            for (int m = 0; m <= below; ++m) CHECK(r.freqs_hz[m] == doctest::Approx(all.freqs_hz[m]).epsilon(1e-6));
        }
        const auto more = solve(5, 0.5 * all.freqs_hz[name == "floating" ? 6 : 0]);  // at least as many as asked for
        CHECK(more.n_modes == std::max(5, more.modes_below + 1));
        const auto most = solve(1, 1e6);
        REQUIRE_MESSAGE(most.ok, most.error);
        CHECK(most.modes_below > chudware::sim::kMostModes);
        CHECK(most.n_modes == chudware::sim::kMostModes);
    }
}

// Along a clamped rod the first mode moves 81.06 % and the first two 90.06 %, so 90 % takes the second, at 3 c / (4 L) = 19.1 kHz. Below
// it lie eight pairs of bending modes and two that twist.
TEST_CASE("modal: modes are added until they move the share of the mass asked for") {
    const Mesh10 m = to_tet10(beam_mesh(200.0, 5.0, 60, 1, 1));
    const auto solve = [&](int modes, double percent, const std::vector<int>& held) {
        return chudware::sim::fea_modal_solve(m.pts, m.tets, 70000.0, 0.0, 2.7, held, modes, 10, {}, {}, {}, {}, {}, {}, {}, 0.0, {}, percent);
    };
    const auto share = [](const chudware::sim::FeaModalResult& r, int modes, int axis) {
        double sum = 0.0;
        for (int i = 0; i < modes; ++i) sum += r.effective_mass[static_cast<std::size_t>(i) * 6 + axis];
        return 100.0 * sum / r.movable_mass[static_cast<std::size_t>(axis)];
    };
    const auto r = solve(1, 90.0, m.fixed);
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.mass_reached);
    CHECK(r.all_counted);
    CHECK(r.n_modes == 20);
    CHECK(r.freqs_hz.back() == doctest::Approx(3.0 * std::sqrt(70000.0 / 2.7e-9) / (4.0 * 200.0)).epsilon(1e-3));
    for (int axis = 0; axis < 3; ++axis) CHECK(share(r, 20, axis) >= 90.0);
    CHECK(share(r, 19, 0) == doctest::Approx(800.0 / (9.8696044)).epsilon(2e-3));
    const auto same = solve(20, 0.0, m.fixed);
    REQUIRE(same.ok);
    for (int i = 0; i < 20; ++i) CHECK(r.freqs_hz[i] == doctest::Approx(same.freqs_hz[i]).epsilon(1e-6));
    const auto more = solve(25, 90.0, m.fixed);  // never fewer than asked for
    CHECK(more.n_modes == 25);
    CHECK(more.mass_reached);
    const auto most = solve(1, 99.9, m.fixed);
    REQUIRE_MESSAGE(most.ok, most.error);
    CHECK_FALSE(most.mass_reached);
    CHECK(most.n_modes == chudware::sim::kMostModes);
    CHECK_FALSE(solve(1, 90.0, {}).ok);
    CHECK_FALSE(solve(1, 100.0, m.fixed).ok);
}

// Clamped at one end, mode i of a rod carries 8 / ((2 i - 1) pi)^2 of the mass along it. The bending modes of a slender
// beam carry 61.3, 18.8 and 6.5 % across it (Blevins, Formulas for Natural Frequency and Mode Shape, 1979).
TEST_CASE("modal: the mass that each mode carries is that of beam theory") {
    const double L = 200.0, a = 5.0, rho = 2.7;
    const Mesh10 m = to_tet10(beam_mesh(L, a, 60, 1, 1));
    const auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, 70000.0, 0.0, rho, m.fixed, 16, 10);
    REQUIRE(r.ok);
    REQUIRE(r.effective_mass.size() == 16 * 6);
    const double mass = rho * 1e-3 * L * a * a;
    CHECK(r.mass_g == doctest::Approx(mass).epsilon(1e-9));
    CHECK(r.mass_center[0] == doctest::Approx(L / 2).epsilon(1e-9));
    CHECK(r.mass_center[1] == doctest::Approx(a / 2).epsilon(1e-9));
    for (int i = 0; i < 3; ++i) CHECK(r.rigid_mass[i] == doctest::Approx(mass).epsilon(1e-9));
    CHECK(r.rigid_mass[3] == doctest::Approx(mass * a * a / 6).epsilon(1e-9));
    CHECK(r.rigid_mass[4] == doctest::Approx(mass * (L * L + a * a) / 12).epsilon(1e-9));
    CHECK(r.rigid_mass[5] == doctest::Approx(mass * (L * L + a * a) / 12).epsilon(1e-9));
    // The bending modes come in pairs, one for each way across in any mix.
    std::vector<double> across, along;
    double sum[6] = {};
    for (int i = 0; i < 16; ++i) {
        const double* e = &r.effective_mass[6 * i];
        for (int c = 0; c < 6; ++c) sum[c] += e[c];
        if (e[0] > 0.01 * mass) along.push_back(e[0] / mass);
        if (e[1] + e[2] > 0.01 * mass) {
            if (across.size() < 2 * 3) across.push_back((e[1] + e[2]) / mass);
        }
    }
    REQUIRE(along.size() >= 1);
    CHECK(along[0] == doctest::Approx(8 / 9.869604401).epsilon(0.005));
    REQUIRE(across.size() == 6);
    const double expected[3] = {0.6131, 0.1883, 0.0647};
    for (int pair = 0; pair < 3; ++pair)
        CHECK(across[2 * pair] + across[2 * pair + 1] == doctest::Approx(2 * expected[pair]).epsilon(0.02));
    for (int c = 0; c < 6; ++c) {
        CHECK(sum[c] <= r.movable_mass[c] * (1 + 1e-9));
        CHECK(r.movable_mass[c] < r.rigid_mass[c]);
    }
    CHECK(r.movable_mass[0] > 0.98 * mass);
}

TEST_CASE("modal: the modes together carry all of the mass that can move") {
    // Nearly every mode of a small mesh, with a mass out on an arm. The two left out are the highest.
    const Mesh10 m = to_tet10(beam_mesh_rect(30.0, 10.0, 8.0, 2, 1, 1));
    const int n = static_cast<int>(m.pts.size() / 3);
    chudware::sim::FeaAttachedMass load;
    load.mass_g = 5.0;
    load.at = {40.0, 12.0, 4.0};
    load.inertia = {900.0, 1400.0, 700.0};
    std::vector<int> end;
    for (int i = 0; i < n; ++i)
        if (m.pts[3 * i] > 30.0 - 1e-9) end.push_back(i);
    load.tie = *chudware::sim::RemotePoint::build(m.pts, end, std::vector<double>(end.size(), 1.0));
    const int free_dofs = 3 * (n - static_cast<int>(m.fixed.size()));
    const auto held = chudware::sim::fea_modal_solve(m.pts, m.tets, 70000.0, 0.3, 2.7, m.fixed, free_dofs - 2, 10, {}, {load});
    REQUIRE_MESSAGE(held.ok, held.error);
    CHECK(held.mass_g == doctest::Approx(5.0 + 2.7e-3 * 2400).epsilon(1e-9));
    CHECK(held.mass_center[0] == doctest::Approx((5.0 * 40 + 6.48 * 15) / 11.48).epsilon(1e-9));
    for (int c = 0; c < 6; ++c) {
        double sum = 0;
        for (int i = 0; i < held.n_modes; ++i) sum += held.effective_mass[6 * i + c];
        CHECK(sum == doctest::Approx(held.movable_mass[c]).epsilon(0.01));
    }
    CHECK(held.n_rigid_modes == 0);
    // A part that nothing holds moves as a whole at 0 Hz, and its other modes carry nothing.
    const auto loose = chudware::sim::fea_modal_solve(m.pts, m.tets, 70000.0, 0.3, 2.7, {}, 9, 10, {}, {load});
    REQUIRE_MESSAGE(loose.ok, loose.error);
    CHECK(loose.n_rigid_modes == 6);
    CHECK(loose.freqs_hz[5] == 0.0);
    CHECK(loose.freqs_hz[6] > 100.0);
    for (int c = 0; c < 6; ++c) {
        double rigid = 0, rest = 0;
        for (int i = 0; i < 9; ++i) (i < 6 ? rigid : rest) += loose.effective_mass[6 * i + c];
        CHECK(rigid == doctest::Approx(loose.rigid_mass[c]).epsilon(1e-6));
        CHECK(loose.movable_mass[c] == doctest::Approx(loose.rigid_mass[c]).epsilon(1e-6));
        CHECK(rest < 1e-6 * loose.rigid_mass[c]);
    }
    // Also beside masses that weigh far more than the part.
    chudware::sim::FeaAttachedMass heavy = load;
    heavy.mass_g = 2e5;
    heavy.at = {-10.0, 3.0, 20.0};
    const auto laden = chudware::sim::fea_modal_solve(m.pts, m.tets, 70000.0, 0.3, 2.7, {}, 9, 10, {}, {load, heavy});
    REQUIRE_MESSAGE(laden.ok, laden.error);
    for (int c = 0; c < 6; ++c) CHECK(laden.movable_mass[c] == doctest::Approx(laden.rigid_mass[c]).epsilon(1e-6));
}

// A long thin panel in orbit bends slower than once in two seconds. That is a vibration, not a rigid motion: a free beam's
// first is 22.3733 / (2 pi L^2) sqrt(E I / rho A).
// NASA GSFC-STD-7000, tables 2.4-3 and 2.4-4: the overall levels printed there, and the rules for heavy units.
TEST_CASE("the launch levels are those of the NASA standard") {
    using chudware::sim::launch_levels, chudware::sim::spectrum_rms;
    CHECK(spectrum_rms(launch_levels("gevs_qualification")) == doctest::Approx(14.1).epsilon(0.005));
    CHECK(spectrum_rms(launch_levels("gevs_acceptance")) == doctest::Approx(10.0).epsilon(0.005));
    CHECK(spectrum_rms(launch_levels("gevs_workmanship")) == doctest::Approx(6.8).epsilon(0.005));
    CHECK(spectrum_rms(launch_levels("gevs_workmanship", 200)) == doctest::Approx(4.4).epsilon(0.02));
    CHECK(launch_levels("gevs_qualification", 22.7) == launch_levels("gevs_qualification"));
    const auto heavy = launch_levels("gevs_qualification", 45.4);  // half as much, with the same slopes
    CHECK(heavy[1][1] == doctest::Approx(0.08));
    CHECK(heavy[0][1] == doctest::Approx(0.013));
    CHECK(launch_levels("gevs_qualification", 100)[0][1] == 0.01);
    CHECK(launch_levels("gevs_qualification", 500) == launch_levels("gevs_qualification", 182));
    const auto wide = launch_levels("gevs_workmanship", 90.8);  // the plateau reaches the same slopes later
    CHECK(wide[1][0] == doctest::Approx(40));
    CHECK(wide[2][0] == doctest::Approx(1000));
    CHECK(launch_levels("other").empty());
}

TEST_CASE("modal: a slow vibration of a free part is told from its rigid motions") {
    const double L = 8000.0, t = 4.0, E = 70000.0, rho = 2.7;
    const Mesh10 m = to_tet10(beam_mesh_rect(L, 100.0, t, 80, 1, 1));
    const auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, E, 0.0, rho, {}, 8, 10);
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.all_counted);
    CHECK(r.n_rigid_modes == 6);
    CHECK(r.freqs_hz[5] == 0.0);
    const double theory = 22.3733 / (2 * 3.14159265358979 * L * L) * std::sqrt(E * t * t / 12 / (rho * 1e-9));
    CHECK(theory < 0.5);
    CHECK(r.freqs_hz[6] == doctest::Approx(theory).epsilon(0.01));
    CHECK(std::isfinite(r.mesh_error[6]));
}

namespace {

// (omega / omega of the unloaded beam)^2 of a clamped beam that carries the force N along itself at its
// free end, N > 0 pulls. w = A (cosh ax - cos bx) + B (b sinh ax - a sin bx), with no moment at the end and
// a shear force that keeps the direction of N: the third derivative of w is N/EI times the first. `pull` is N L^2 / EI.
double loaded_beam(double pull) {
    const auto lowest = [](double p) {
        const auto end = [&](double q) {  // q = rho A omega^2 L^4 / EI
            const double root = std::sqrt(p * p / 4 + q), a = std::sqrt(root + p / 2), b = std::sqrt(root - p / 2);
            const double ch = std::cosh(a), sh = std::sinh(a), c = std::cos(b), s = std::sin(b);
            const double m1 = a * a * ch + b * b * c, m2 = a * a * b * sh + b * b * a * s;
            const double q1 = a * a * a * sh - b * b * b * s - p * (a * sh + b * s);
            const double q2 = a * a * a * b * ch + b * b * b * a * c - p * a * b * (ch - c);
            return m1 * q2 - m2 * q1;
        };
        double low = 1e-6, high = 1e-6;
        while (end(low) * end(high) > 0) high += 0.01;
        for (int i = 0; i < 100; ++i) (end(low) * end((low + high) / 2) > 0 ? low : high) = (low + high) / 2;
        return high;
    };
    return lowest(pull) / lowest(1e-9);
}

}  // namespace

TEST_CASE("modal: a force along a beam raises or lowers its frequency exactly as the theory says") {
    const double L = 200, E = 200000, wide = 10, thick = 6, inertia = wide * thick * thick * thick / 12;
    const auto m = to_tet10(beam_mesh_rect(L, wide, thick, 40, 3, 2));
    // The unloaded beam: 1.8751^4 = 12.362, and buckling at pi^2/4.
    CHECK(loaded_beam(-3.141592653589793 * 3.141592653589793 / 4 * 0.9999) == doctest::Approx(0.0).epsilon(1e-3));
    std::vector<double> area(m.pts.size() / 3, 0.0);  // of the end, for each node
    for (std::size_t e = 0; e < m.tets.size(); e += 10) {
        constexpr int faces[4][6] = {{0, 1, 2, 4, 5, 6}, {0, 1, 3, 4, 9, 7}, {0, 2, 3, 6, 8, 7}, {1, 2, 3, 5, 8, 9}};
        for (const auto& face : faces) {
            bool end = true;
            for (int v = 0; v < 3; ++v) end = end && m.pts[3 * m.tets[e + face[v]]] > L - 1e-6;
            if (end) for (int v = 3; v < 6; ++v) area[m.tets[e + face[v]]] += wide * thick / (2.0 * 3 * 2 * 3);
        }
    }
    const auto solve = [&](double pull, bool little_memory = false) {
        chudware::sim::SteadyLoad load;
        load.nodal_forces.assign(m.pts.size(), 0.0);
        for (std::size_t i = 0; i < area.size(); ++i) load.nodal_forces[3 * i] = pull * E * inertia / (L * L) * area[i] / (wide * thick);
        return chudware::sim::fea_modal_solve(m.pts, m.tets, E, 0.3, 7.85, m.fixed, 3, 10, {}, {}, {}, {}, {}, load, {}, 0.0, {}, 0.0, {}, false, {}, little_memory);
    };
    const auto plain = chudware::sim::fea_modal_solve(m.pts, m.tets, E, 0.3, 7.85, m.fixed, 3, 10);
    const auto none = solve(0.0);
    REQUIRE(plain.ok);
    REQUIRE_MESSAGE(none.ok, none.error);
    for (int i = 0; i < 3; ++i) CHECK(none.freqs_hz[i] == doctest::Approx(plain.freqs_hz[i]).epsilon(1e-9));
    CHECK(none.mesh_error[0] == doctest::Approx(plain.mesh_error[0]).epsilon(1e-6));
    for (const double pull : {-2.2, -1.2, 2.5, 10.0, 40.0}) {
        const auto r = solve(pull);
        REQUIRE_MESSAGE(r.ok, r.error);
        const double square = std::pow(r.freqs_hz[0] / plain.freqs_hz[0], 2), exact = loaded_beam(pull);
        MESSAGE("N L^2/EI = ", pull, ": (f/f0)^2 = ", square, ", theory ", exact, ", mesh error ", 100 * r.mesh_error[0], " %");
        CHECK(square == doctest::Approx(exact).epsilon(pull < -2 ? 0.03 : 0.01));
        CHECK((r.mesh_error[0] > plain.mesh_error[0]) == (pull < 0));
        CHECK(r.fixed_direction_hz.empty());
        const auto other = solve(pull, true);  // the same without a factor of the stiffness
        REQUIRE_MESSAGE(other.ok, other.error);
        CHECK(other.searched_twice);
        double worst = 0.0;
        for (int i = 0; i < 3; ++i) worst = std::max(worst, std::abs(other.freqs_hz[i] / r.freqs_hz[i] - 1.0));
        MESSAGE("without a factor: ", worst);
        CHECK(worst < 1e-7);
        CHECK(other.mesh_error[0] == doctest::Approx(r.mesh_error[0]).epsilon(1e-4));
    }
    for (const double push : {-2.48, -2.6, -30.0, -1000.0})  // a hair beyond buckling, which the theory puts at -2.467, and far beyond
        for (const bool little_memory : {false, true}) {
            const auto gone = solve(push, little_memory);
            CHECK_FALSE(gone.ok);
            CHECK_MESSAGE(gone.error.find("buckles under this load") != std::string::npos, gone.error);
        }

    const auto free = chudware::sim::fea_modal_solve(m.pts, m.tets, E, 0.3, 7.85, {}, 3, 10, {}, {}, {}, {}, {},
                                                    chudware::sim::SteadyLoad{std::vector<double>(m.pts.size(), 0.0)});
    CHECK(free.error.find("need supports") != std::string::npos);
}

namespace {

// A clamped slender beam whose support shakes across it, from the exact modes of Euler-Bernoulli theory:
// the moment at `x` for one g, as a complex number.
struct ShakenBeam {
    double L, h, E, rho, zeta;  // mm, MPa, tonne/mm^3
    std::vector<double> own = {};  // the damping of each mode instead of zeta
    double omega(int n) const {
        static const double root[] = {1.875104068711961, 4.694091132974175, 7.854757438237613, 10.99554073487547, 14.13716839104647};
        const double k = root[n] / L;
        return k * k * std::sqrt(E * h * h / 12 / rho);
    }
    std::complex<double> stress(double hz, double x) const {  // at the outer fibre
        const double g = 9806.65, pi = 3.14159265358979;
        std::complex<double> moment = -rho * g * (L - x) * (L - x) / 2;  // per unit of area
        for (int n = 0; n < 5; ++n) {
            const double w = omega(n), k = std::sqrt(w / std::sqrt(E * h * h / 12 / rho)), kL = k * L;
            const double s = (std::sinh(kL) - std::sin(kL)) / (std::cosh(kL) + std::cos(kL));
            const double shape2 = k * k * (std::cosh(k * x) + std::cos(k * x) - s * (std::sinh(k * x) + std::sin(k * x)));
            const double gamma = 2 * s / kL;  // mean of the shape over the mean of its square, which is 1
            const double r = 2 * pi * hz / w;
            const std::complex<double> gain = 1.0 / std::complex<double>(1 - r * r, 2 * (own.empty() ? zeta : own[static_cast<std::size_t>(n)]) * r);
            moment += E * h * h / 12 * shape2 * (-gamma * g / (w * w)) * (gain - 1.0);
        }
        return moment * 6.0 / h;
    }
};

}  // namespace

TEST_CASE("vibration: stress of a shaken beam, sine and random (tet10)") {
    const double L = 100, h = 5, zeta = 0.02;
    const auto m4 = beam_mesh_rect(L, 10, h, 40, 4, 2);
    const auto m = to_tet10(m4);
    const Eigen::Vector3d up = Eigen::Vector3d::UnitZ();
    const auto modes = chudware::sim::fea_modal_solve(m.pts, m.tets, 200000, 0.3, 7.85, m.fixed, 6, 10, {}, {}, {}, {}, up);
    REQUIRE_MESSAGE(modes.ok, modes.error);
    REQUIRE(modes.steady_shape.size() == m.pts.size());
    const ShakenBeam beam{L, h, 200000, 7.85e-9, zeta};
    double tip = 0;
    for (std::size_t i = 2; i < m.pts.size(); i += 3) tip = std::max(tip, std::abs(modes.steady_shape[i]));
    CHECK(tip == doctest::Approx(7.85e-9 * 9806.65 * 12 * std::pow(L, 4) / (8 * 200000 * h * h)).epsilon(0.01));

    const chudware::sim::FeaMaterials one;
    const chudware::sim::ShakenPart part{m.pts, m.tets, 200000, 0.3, one, m.fixed, modes.freqs_hz,
                                         modes.mode_shapes, modes.participation, modes.steady_shape};
    // The outer fibre at a quarter of the length, on the middle line.
    std::size_t quarter = m.pts.size();
    for (std::size_t i = 0; i < m.pts.size() / 3; ++i)
        if (std::abs(m.pts[3 * i] - 25) < 1e-6 && std::abs(m.pts[3 * i + 1] - 5) < 1e-6 && std::abs(m.pts[3 * i + 2] - h) < 1e-6) quarter = i;
    REQUIRE(quarter < m.pts.size());

    chudware::sim::BaseMotion motion;
    motion.damping = zeta;
    motion.accel_g = 3;
    for (const double hz : {50.0, 300.0, 1200.0}) {  // well below, near and between resonances
        motion.sweep_hz = {hz};
        const auto sine = chudware::sim::shaken_by_sine(part, motion);
        REQUIRE_MESSAGE(sine.error.empty(), sine.error);
        MESSAGE(hz, " Hz: ", sine.von_mises[quarter], " against ", 3 * std::abs(beam.stress(hz, 25)), ", clamp ",
                sine.held_mpa, " against ", 3 * std::abs(beam.stress(hz, 0)));
        CHECK(sine.von_mises[quarter] == doctest::Approx(3 * std::abs(beam.stress(hz, 25))).epsilon(0.03));
        if (hz > 1000) continue;  // the clamp then carries next to nothing
        CHECK(sine.held_mpa == doctest::Approx(3 * std::abs(beam.stress(hz, 0))).epsilon(0.04));
        CHECK(sine.peak_mpa == sine.held_mpa);
    }
    motion.sweep_hz = {100, 1000};  // the resonance between the two is found
    const auto peak = chudware::sim::shaken_by_sine(part, motion);
    const double first = beam.omega(0) / 6.283185307;
    CHECK(peak.at_hz == doctest::Approx(first).epsilon(0.02));
    MESSAGE("resonance: clamp ", peak.held_mpa, " against ", 3 * std::abs(beam.stress(first, 0)));
    CHECK(peak.held_mpa == doctest::Approx(3 * std::abs(beam.stress(first, 0))).epsilon(0.05));

    // A level that changes with the frequency: at each one the part answers to the level there.
    chudware::sim::BaseMotion levels = motion;
    levels.levels = {{20, 1}, {80, 4}, {200, 4}, {200, 2}, {250, 2}};
    for (const auto& [hz, level] : {std::pair{40.0, 2.0}, {150.0, 4.0}, {200.0, 4.0}, {225.0, 2.0}}) {
        levels.sweep_hz = {hz};
        const auto sine = chudware::sim::shaken_by_sine(part, levels);
        REQUIRE_MESSAGE(sine.error.empty(), sine.error);
        CHECK(sine.von_mises[quarter] == doctest::Approx(level * std::abs(beam.stress(hz, 25))).epsilon(0.03));
    }
    levels.sweep_hz = {10, 5000};  // nothing below 20 and above 250 Hz: the resonance is not reached, the step is worst
    REQUIRE(4 * std::abs(beam.stress(200, 0)) > 2 * std::abs(beam.stress(250, 0)));
    CHECK(chudware::sim::shaken_by_sine(part, levels).at_hz == 200.0);
    levels.sweep_hz = {300, 5000};
    CHECK(chudware::sim::shaken_by_sine(part, levels).error.find("no level") != std::string::npos);

    // How many sweeps it stands: every cycle on the way takes its share, by the stress of beam theory at its frequency. A stress
    // that is 3 % off changes the life by 30 %, so the stresses that would give the two lives are compared.
    chudware::sim::ShakenPart tires = part;
    const std::vector<double> lasting(m.pts.size() / 3, 60.0), breaking(m.pts.size() / 3, 200.0);
    tires.strengths = {{lasting, breaking}};
    chudware::sim::BaseMotion swept = motion;
    swept.sweep_hz = {100, 1000};
    CHECK(chudware::sim::shaken_by_sine(tires, swept).life_sweeps.empty());  // it is not known how fast it sweeps
    swept.sweep_oct_min = 2;
    const double slope = 3 / std::log10(0.9 * 200 / 60);
    CHECK(chudware::sim::strength_slope(60, 200) == doctest::Approx(slope));
    const auto run_through = chudware::sim::shaken_by_sine(tires, swept);
    REQUIRE_MESSAGE(run_through.error.empty(), run_through.error);
    double cycles = 0;
    for (const double c : run_through.waves_cycles) cycles += c;
    CHECK(cycles == doctest::Approx(60 / (2 * std::log(2.0)) * 900).epsilon(1e-9));
    for (const auto& [x, sweeps, seconds] : {std::tuple{25.0, run_through.life_sweeps[quarter], run_through.life_s[quarter]},
                                             {0.0, run_through.held_life_sweeps, run_through.held_life_s}}) {
        double damage = 0, worst = 0;
        for (double hz = 100.005; hz < 1000; hz += 0.01) {
            const double takes = 1e-6 * std::pow(3 * std::abs(beam.stress(hz, x)) / 60, slope);
            damage += 0.01 * 60 / (2 * std::log(2.0)) * takes;
            worst = std::max(worst, hz * takes);
        }
        MESSAGE("at ", x, " mm: ", sweeps, " sweeps against ", 1 / damage, ", ", seconds, " s at its worst frequency against ", 1 / worst);
        CHECK(std::pow(sweeps * damage, 1 / slope) == doctest::Approx(1).epsilon(0.03));
        CHECK(std::pow(seconds * worst, 1 / slope) == doctest::Approx(1).epsilon(0.03));
    }
    const double once = run_through.life_sweeps[quarter];
    swept.sweep_oct_min = 4;  // half as many cycles
    CHECK(chudware::sim::shaken_by_sine(tires, swept).life_sweeps[quarter] == doctest::Approx(2 * once).epsilon(1e-9));
    swept.sweep_hz = {300};
    CHECK(chudware::sim::shaken_by_sine(tires, swept).error.find("band") != std::string::npos);

    motion.psd = {{20, 0.01}, {80, 0.04}, {350, 0.04}, {2000, 0.007}};
    const auto random = chudware::sim::shaken_at_random(part, motion);
    REQUIRE_MESSAGE(random.error.empty(), random.error);
    const auto root_mean_square_of = [&](const ShakenBeam& of, double x) {
        double sum = 0;
        for (double hz = 20.05; hz < 2000; hz += 0.1) {
            std::size_t i = 1;
            while (hz > motion.psd[i][0]) ++i;
            const auto &a = motion.psd[i - 1], &b = motion.psd[i];
            sum += 0.1 * a[1] * std::pow(b[1] / a[1], std::log(hz / a[0]) / std::log(b[0] / a[0])) * std::norm(of.stress(hz, x));
        }
        return std::sqrt(sum);
    };
    const auto root_mean_square = [&](double x) { return root_mean_square_of(beam, x); };
    MESSAGE("random: ", random.von_mises[quarter], " against ", root_mean_square(25), ", clamp ", random.held_mpa, " against ", root_mean_square(0));
    CHECK(random.von_mises[quarter] == doctest::Approx(root_mean_square(25)).epsilon(0.03));
    CHECK(random.held_mpa == doctest::Approx(root_mean_square(0)).epsilon(0.05));

    // What the clamp does: its moment is that of beam theory, and its force the mass of each mode times how it answers.
    using chudware::sim::Shaking;
    chudware::sim::HeldWhileShaken held;
    held.places = chudware::sim::held_places(m.pts, m.tets, 10, {m.fixed});
    REQUIRE(held.places.size() == 1);
    CHECK((held.places[0].at - Eigen::Vector3d(0, 5, h / 2)).norm() < 1e-9);
    held.terms = chudware::sim::held_loads(m.pts, held.places, modes.held_dofs, modes.held_force);
    const double weight = modes.mass_g * 9806.65e-6, section = 10 * h * h / 6;
    CHECK(held.terms(2, 0) == doctest::Approx(weight).epsilon(1e-9));
    CHECK(held.terms(4, 0) == doctest::Approx(-weight * L / 2).epsilon(1e-9));
    motion.accel_g = 3;
    motion.levels.clear();
    for (const double hz : {50.0, 300.0, 1200.0}) {
        motion.sweep_hz = {hz};
        const auto at = chudware::sim::supports_while_shaken(held, chudware::sim::shaken_by_sine(part, motion), Shaking::Sine, 1.0)[0];
        std::complex<double> answers = modes.mass_g;
        for (std::size_t i = 0; i < modes.freqs_hz.size(); ++i) {
            const double r = hz / modes.freqs_hz[i];
            answers += modes.effective_mass[6 * i + 2] * (1.0 / std::complex<double>(1 - r * r, 2 * zeta * r) - 1.0);
        }
        MESSAGE(hz, " Hz: force ", at["max_force_n"].dump(), " for ", 3 * 9806.65e-6 * std::abs(answers), " N, moment ", at["max_moment_nmm"].dump(), " for ",
                3 * std::abs(beam.stress(hz, 0)) * section, " N mm");
        CHECK(at["max_force_n"].get<double>() == doctest::Approx(3 * 9806.65e-6 * std::abs(answers)).epsilon(1e-3));
        CHECK(at["force_n"][2].get<double>() == doctest::Approx(3 * 9806.65e-6 * std::abs(answers)).epsilon(1e-5));
        // At 1200 Hz the moments of the modes nearly cancel, so the miss is held against the moment of a rigid beam too.
        const double moment = 3 * std::abs(beam.stress(hz, 0)) * section;
        CHECK(std::abs(at["max_moment_nmm"].get<double>() - moment) < 0.01 * (moment + 3 * weight * L / 2));
        CHECK(at["max_force_hz"].get<double>() == hz);
    }
    const auto shaken = chudware::sim::supports_while_shaken(held, random, Shaking::Random, 1.0)[0];
    MESSAGE("random: moment ", shaken["max_moment_nmm"].dump(), " for ", root_mean_square(0) * section, " N mm");
    CHECK(shaken["moment_nmm"][1].get<double>() == doctest::Approx(root_mean_square(0) * section).epsilon(0.03));
    // Every mode with the damping that was measured at its frequency: here 0.5 % for the first and 4 % from the second on.
    ShakenBeam measured = beam;
    measured.own = {0.005, 0.04, 0.04, 0.04, 0.04};
    chudware::sim::BaseMotion uneven = motion;
    uneven.accel_g = 100;
    uneven.damping_levels = {{beam.omega(0) / 6.283185307, 0.005}, {beam.omega(1) / 6.283185307, 0.04}};
    for (const int mode : {0, 1}) {
        const double exact = beam.omega(mode) / 6.283185307;
        double own = 0;  // of the mesh
        for (const double f : modes.freqs_hz) if (std::abs(f - exact) < std::abs(own - exact)) own = f;
        uneven.sweep_hz = {own};
        const auto sine = chudware::sim::shaken_by_sine(part, uneven);
        REQUIRE_MESSAGE(sine.error.empty(), sine.error);
        const double moment = chudware::sim::supports_while_shaken(held, sine, Shaking::Sine, 1.0)[0]["max_moment_nmm"].get<double>();
        MESSAGE("own damping, ", own, " Hz: moment ", moment, " for ", 100 * std::abs(measured.stress(exact, 0)) * section,
                " N mm, with one for all ", 100 * std::abs(beam.stress(exact, 0)) * section);
        CHECK(moment == doctest::Approx(100 * std::abs(measured.stress(exact, 0)) * section).epsilon(0.03));
        // The nodes of this mesh show 7 % less in the second mode.
        CHECK(sine.held_mpa == doctest::Approx(100 * std::abs(measured.stress(exact, 0))).epsilon(0.03));
    }
    const auto uneven_random = chudware::sim::shaken_at_random(part, uneven);
    REQUIRE_MESSAGE(uneven_random.error.empty(), uneven_random.error);
    MESSAGE("own damping, random: ", uneven_random.von_mises[quarter], " against ", root_mean_square_of(measured, 25), ", with one for all ", root_mean_square(25));
    CHECK(uneven_random.von_mises[quarter] == doctest::Approx(root_mean_square_of(measured, 25)).epsilon(0.03));

    motion.shock = {{1, 10}, {10000, 10}};  // the same level for every mode: ten times the weight
    const auto hit = chudware::sim::supports_while_shaken(held, chudware::sim::shaken_by_shock(part, motion), Shaking::Shock, 1.0)[0];
    CHECK(hit["force_n"][2].get<double>() == doctest::Approx(10 * weight).epsilon(1e-3));
}

TEST_CASE("vibration: a force that swings at the end of a beam moves and stresses it as the theory says (tet10)") {
    // Timoshenko's beam, with shear and the inertia of turning. One end is held or free, the force F acts at the other.
    const double L = 100, b = 10, h = 5, E = 200000, rho = 7.85e-9, F = 20;
    const auto poisson = [](bool held) { return held ? 0.0 : 0.3; };  // a clamp stops the sides from shrinking, which a beam does not know
    const auto exact = [&](bool held, double hz) {
        const double EI = E * b * h * h * h / 12, shear = 5.0 / 6.0 * E / (2 + 2 * poisson(held)) * b * h, w2 = std::pow(6.283185307179586 * hz, 2);
        Eigen::Matrix4d rate = Eigen::Matrix4d::Zero();  // of movement, turn, moment and shear force along the beam
        rate(0, 1) = 1, rate(0, 3) = 1 / shear, rate(1, 2) = 1 / EI, rate(2, 1) = -rho * b * h * h * h / 12 * w2, rate(2, 3) = -1, rate(3, 0) = -rho * b * h * w2;
        const auto along = [rate](double x) {
            Eigen::Matrix4d out = Eigen::Matrix4d::Identity(), term = out;
            const Eigen::Matrix4d step = rate * x / 64;
            for (int n = 1; n < 12; ++n) term = (term * step / n).eval(), out += term;
            for (int n = 0; n < 6; ++n) out = (out * out).eval();
            return out;
        };
        Eigen::Matrix<double, 4, 2> start = Eigen::Matrix<double, 4, 2>::Zero();
        start.block<2, 2>(held ? 2 : 0, 0).setIdentity();
        const Eigen::Vector4d first = start * (along(L) * start).bottomRows<2>().fullPivLu().solve(Eigen::Vector2d(0, F));
        return [=](double x) {
            const Eigen::Vector4d at = along(x) * first;
            return std::array{at(0), at(2) * h / 2 / (b * h * h * h / 12), at(3), at(2)};
        };
    };
    auto m = to_tet10(beam_mesh_rect(L, b, h, 40, 4, 2));
    std::vector<double> force(m.pts.size(), 0.0);
    std::size_t end = 0, other = 0, middle = 0, at_end = 0;
    for (std::size_t i = 0; i < m.pts.size() / 3; ++i) {
        const Eigen::Vector3d p = Eigen::Vector3d::Map(&m.pts[3 * i]);
        at_end += std::abs(p.x() - L) < 1e-6;
        if ((p - Eigen::Vector3d(L, 5, h)).norm() < 1e-6) end = i;
        if ((p - Eigen::Vector3d(0, 5, h)).norm() < 1e-6) other = i;
        if ((p - Eigen::Vector3d(50, 5, h)).norm() < 1e-6) middle = i;
    }
    REQUIRE((end > 0 && middle > 0));
    for (std::size_t i = 0; i < m.pts.size() / 3; ++i)
        if (std::abs(m.pts[3 * i] - L) < 1e-6) force[3 * i + 2] = F / at_end;
    const chudware::sim::FeaMaterials one;
    for (const bool held : {true, false}) {
        CAPTURE(held);
        const std::vector<int> fixed = held ? m.fixed : std::vector<int>{};
        const auto solve = [&](int modes) {
            return chudware::sim::fea_modal_solve(m.pts, m.tets, E, poisson(held), 7.85, fixed, modes, 10, {}, {}, {}, {}, {}, {}, {}, 0.0, {}, 0.0, {}, false, force);
        };
        const auto modes = solve(held ? 6 : 12);
        REQUIRE_MESSAGE(modes.ok, modes.error);
        const std::vector<double> factors = [&] {
            std::vector<double> three;
            for (const double own : modes.force_participation) three.insert(three.end(), {own, 0.0, 0.0});
            return three;
        }();
        const chudware::sim::ShakenPart part{m.pts, m.tets, E, poisson(held), one, fixed, modes.freqs_hz, modes.mode_shapes, factors, modes.steady_shape};
        chudware::sim::BaseMotion motion;
        motion.by_force = true;
        motion.direction = Eigen::Vector3d::UnitX();
        motion.damping = 1e-5;
        for (const double hz : held ? std::vector<double>{20, 300, 1200, 2000} : std::vector<double>{20, 400, 1500, 4000}) {
            motion.sweep_hz = {hz};
            const auto sine = chudware::sim::shaken_by_sine(part, motion);
            REQUIRE_MESSAGE(sine.error.empty(), sine.error);
            const auto beam = exact(held, hz);
            const auto moved = [&](std::size_t node) {
                std::complex<double> u = 0;
                for (Eigen::Index t = 0; t < sine.waves.rows(); ++t)
                    u += sine.waves(t, 0) * (t == 0 ? modes.steady_shape[3 * node + 2] : modes.mode_shapes[(static_cast<std::size_t>(t) - 1) * m.pts.size() + 3 * node + 2]);
                return u.real();
            };
            MESSAGE((held ? "held, " : "free, "), hz, " Hz: end ", moved(end), " against ", beam(L)[0], " mm, other end ", moved(other), " against ",
                    beam(0)[0], ", stress ", sine.von_mises[middle], " against ", std::abs(beam(50)[1]), " MPa");
            CHECK(moved(end) == doctest::Approx(beam(L)[0]).epsilon(0.01));
            if (!held) CHECK(moved(other) == doctest::Approx(beam(0)[0]).epsilon(0.01));
            CHECK(sine.von_mises[middle] == doctest::Approx(std::abs(beam(50)[1])).epsilon(0.015));
            if (!held) continue;
            CHECK(sine.held_mpa == doctest::Approx(std::abs(beam(0)[1])).epsilon(0.04));
            REQUIRE(modes.held_force.cols() == sine.waves.rows());
            const Eigen::VectorXd pull = modes.held_force * sine.waves.col(0).real();
            double shear = 0.0, moment = 0.0;
            for (std::size_t i = 0; i < modes.held_dofs.size(); ++i) {
                const int dof = modes.held_dofs[i];
                if (dof % 3 == 2) shear += pull(static_cast<Eigen::Index>(i));
                if (dof % 3 == 0) moment += pull(static_cast<Eigen::Index>(i)) * m.pts[static_cast<std::size_t>(dof) + 2];
            }
            CHECK(std::abs(shear) == doctest::Approx(std::abs(beam(0)[2])).epsilon(0.01));
            CHECK(std::abs(moment) == doctest::Approx(std::abs(beam(0)[3])).epsilon(0.01));
        }
        // Random in a narrow band is a sine there, with the root of the mean square of the band.
        motion.damping = 0.02;
        motion.psd = {{1000, 0.5}, {1002, 0.5}};
        motion.sweep_hz = {1001};
        const auto random = chudware::sim::shaken_at_random(part, motion);
        REQUIRE_MESSAGE(random.error.empty(), random.error);
        CHECK(random.von_mises[middle] == doctest::Approx(chudware::sim::shaken_by_sine(part, motion).von_mises[middle]).epsilon(1e-3));
        if (!held) CHECK_FALSE(solve(6 - 1).ok);
    }
}

TEST_CASE("vibration: random shaking cracks a part when the damage of its peaks adds up to one") {
    using chudware::sim::random_life_s;
    const double endurance = 120, ultimate = 420, per_s = 250;
    for (const double used : {0.1, 0.4, 0.8}) {
        // Miner: each peak s takes 1 / N(s), N = 1e6 (s / S_e)^(-k), and the peaks follow Rayleigh.
        const double k = 3 / std::log10(0.9 * ultimate / endurance);
        double damage = 0;
        for (double z = 0.0005; z < 12; z += 0.001) damage += 0.001 * z * std::exp(-z * z / 2) * std::pow(z * used, k) / 1e6;
        CHECK(random_life_s(used, per_s, endurance, ultimate) == doctest::Approx(1 / (per_s * damage)).epsilon(1e-4));
    }
    // The line itself: 0.9 of the ultimate strength at a thousand cycles, the endurance limit at a million.
    CHECK(random_life_s(0.0, per_s, endurance, ultimate) == std::numeric_limits<double>::infinity());
    CHECK(random_life_s(0.4, 2 * per_s, endurance, ultimate) == doctest::Approx(0.5 * random_life_s(0.4, per_s, endurance, ultimate)));
}

// ── Published benchmarks: NAFEMS, Standard Benchmark Tests, Rev. 3 (1990), section 4 ──
namespace {
Mesh10 steel_plate(double a, double b, double t, int nx, int ny, int nz) { return to_tet10(beam_mesh_rect(a, b, t, nx, ny, nz)); }
}  // namespace

TEST_CASE("benchmark: NAFEMS FV12, FV32 and FV52 natural frequencies") {
    const double E = 200000, nu = 0.3, rho = 8.0;
    const auto show = [](const std::string& name, const std::vector<double>& f, std::size_t first, const std::vector<double>& target) {
        for (std::size_t i = 0; i < target.size(); ++i)
            MESSAGE(name, " mode ", first + i + 1, ": ", f[first + i], " Hz, target ", target[i], ", ", 100 * (f[first + i] / target[i] - 1), " %");
    };
    SUBCASE("FV12: a free thin plate") {
        const auto m = steel_plate(10000, 10000, 50, 28, 28, 1);
        const auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, E, nu, rho, {}, 12, 10);
        REQUIRE_MESSAGE(r.ok, r.error);
        CHECK((r.n_rigid_modes == 6 && r.all_counted));
        const std::vector<double> target{1.622, 2.360, 2.922, 4.233, 4.233, 7.416};
        show("FV12", r.freqs_hz, 6, target);
        for (std::size_t i = 0; i < target.size(); ++i) CHECK(std::abs(r.freqs_hz[6 + i] / target[i] - 1) < 0.02);
    }
    SUBCASE("FV32: a tapered membrane held at its wide end") {
        auto m = steel_plate(10000, 1, 50, 16, 8, 2);
        std::vector<int> rollers;
        for (int i = 0; i < static_cast<int>(m.pts.size() / 3); ++i) {
            double* p = &m.pts[static_cast<std::size_t>(3 * i)];
            p[1] = (p[1] - 0.5) * (5000 - 0.4 * p[0]);
            if (p[0] < 1e-6) rollers.insert(rollers.end(), {3 * i, 3 * i + 1});
            if (std::abs(p[2] - 25) < 1e-6) rollers.push_back(3 * i + 2);  // the middle stays in its plane, so stress across is 0
        }
        const auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, E, nu, rho, {}, 6, 10, {}, {}, {}, {}, {}, {}, rollers);
        REQUIRE_MESSAGE(r.ok, r.error);
        CHECK(r.n_rigid_modes == 0);
        const std::vector<double> target{44.623, 130.03, 162.70, 246.05, 379.90, 391.44};
        show("FV32", r.freqs_hz, 0, target);
        for (std::size_t i = 0; i < target.size(); ++i) CHECK(std::abs(r.freqs_hz[i] / target[i] - 1) < 0.005);
    }
    SUBCASE("FV52: a thick plate that rests on the lower edges of its sides and can slide") {
        const auto m = steel_plate(10000, 10000, 1000, 8, 8, 3);
        std::vector<int> rollers;
        for (int i = 0; i < static_cast<int>(m.pts.size() / 3); ++i) {
            const double* p = &m.pts[static_cast<std::size_t>(3 * i)];
            const auto edge = [](double x) { return x < 1e-6 || x > 10000 - 1e-6; };
            if (p[2] < 1e-6 && (edge(p[0]) || edge(p[1]))) rollers.push_back(3 * i + 2);
        }
        const auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, E, nu, rho, {}, 10, 10, {}, {}, {}, {}, {}, {}, rollers);
        REQUIRE_MESSAGE(r.ok, r.error);
        CHECK((r.n_rigid_modes == 3 && r.all_counted));
        // An edge gives way without limit under a line of force, a little more on every finer mesh. So there are two published
        // sets, that of the 1990 edition and a stiffer one, and the result has to lie between them.
        const std::vector<double> target{44.092, 106.66, 106.66, 156.23, 193.58, 200.13, 200.13};
        const std::vector<double> stiffer{45.897, 109.44, 109.44, 167.89, 193.59, 206.19, 206.19};
        show("FV52", r.freqs_hz, 3, target);
        for (std::size_t i = 0; i < target.size(); ++i) {
            CHECK(r.freqs_hz[3 + i] > 0.995 * target[i]);
            CHECK(r.freqs_hz[3 + i] < 1.005 * stiffer[i]);
        }
        // All its mass slides, and only that.
        double along = 0;
        for (int i = 0; i < 3; ++i) along += r.effective_mass[static_cast<std::size_t>(6 * i)];
        CHECK(std::abs(along / r.mass_g - 1) < 1e-6);
        const auto carried = chudware::sim::fea_modal_solve(m.pts, m.tets, E, nu, rho, {}, 10, 10, {}, {}, {}, {}, Eigen::Vector3d::UnitX(), {}, rollers);
        CHECK((!carried.ok && carried.error.find("need supports") != std::string::npos));
    }
}

// Nine moduli that differ, in the axes given.
nlohmann::json fibre_block(std::array<double, 3> axis1, std::array<double, 3> axis3) {
    return {{"E1_mpa", 130000}, {"E2_mpa", 9000}, {"E3_mpa", 14000}, {"G12_mpa", 5000}, {"G23_mpa", 3000}, {"G13_mpa", 7000},
            {"nu12", 0.3}, {"nu13", 0.25}, {"nu23", 0.4}, {"axis1", axis1}, {"axis3", axis3}};
}

chudware::sim::FeaMaterials all_of(const nlohmann::json& material, double density, std::size_t elements) {
    const auto read = chudware::sim::read_directional(material);
    REQUIRE_MESSAGE(read.error.empty(), read.error);
    chudware::sim::FeaMaterials table;
    table.materials = {{read.largest_modulus_mpa, 0.0, 250.0, density}};
    table.materials[0].stiffness_mpa = read.stiffness_mpa;
    table.elem_material.assign(elements, 0);
    return table;
}

// A block between six smooth walls. Its waves u = A sin(px) cos(qy) cos(rz), and so on, meet the walls exactly, and
// (Christoffel - density w^2) A = 0 gives three frequencies for each p, q, r. Every modulus takes part.
TEST_CASE("modal: a block that is stiffer in some directions vibrates exactly as the theory says") {
    const double L[3] = {60, 40, 30}, rho = 1.6, pi = std::acos(-1.0);
    const auto m = to_tet10(beam_mesh_rect(L[0], L[1], L[2], 12, 9, 7));
    std::vector<int> rollers;
    for (int i = 0; i < static_cast<int>(m.pts.size() / 3); ++i)
        for (int k = 0; k < 3; ++k)
            if (const double x = m.pts[static_cast<std::size_t>(3 * i + k)]; x < 1e-9 || x > L[k] - 1e-9) rollers.push_back(3 * i + k);
    // Which axis of the material lies along x, y and z.
    for (const auto& [axis1, axis3, own] : {std::tuple{std::array{1.0, 0.0, 0.0}, std::array{0.0, 0.0, 1.0}, std::array{0, 1, 2}},
                                            std::tuple{std::array{0.0, 0.0, 1.0}, std::array{0.0, 1.0, 0.0}, std::array{1, 2, 0}}}) {
        const auto given = fibre_block(axis1, axis3);
        Eigen::Matrix3d compliance;
        const double E[3] = {130000, 9000, 14000};
        compliance << 1 / E[0], -0.3 / E[0], -0.25 / E[0], -0.3 / E[0], 1 / E[1], -0.4 / E[1], -0.25 / E[0], -0.4 / E[1], 1 / E[2];
        const Eigen::Matrix3d C = compliance.inverse();
        const double G[3][3] = {{0, 5000, 7000}, {5000, 0, 3000}, {7000, 3000, 0}};
        std::vector<double> exact;
        for (int p = 0; p < 7; ++p)
            for (int q = 0; q < 7; ++q)
                for (int r = 0; r < 7; ++r) {
                    const double k[3] = {p * pi / L[0], q * pi / L[1], r * pi / L[2]};
                    Eigen::Matrix3d wave = Eigen::Matrix3d::Zero();
                    for (int i = 0; i < 3; ++i)
                        for (int j = 0; j < 3; ++j)
                            if (i != j) {
                                wave(i, i) += G[own[i]][own[j]] * k[j] * k[j];
                                wave(i, j) = (C(own[i], own[j]) + G[own[i]][own[j]]) * k[i] * k[j];
                            } else wave(i, i) += C(own[i], own[i]) * k[i] * k[i];
                    const Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> waves(wave);
                    // Along a direction without a wave the sine is zero everywhere, so that motion is none.
                    for (int i = 0; i < 3; ++i) {
                        bool real = true;
                        for (int j = 0; j < 3; ++j)
                            if (k[j] == 0.0 && std::abs(waves.eigenvectors()(j, i)) > 1e-9) real = false;
                        if (real && waves.eigenvalues()[i] > 0) exact.push_back(std::sqrt(waves.eigenvalues()[i] * 1e6 / (rho * 1e-3)) / (2 * pi));
                    }
                }
        std::sort(exact.begin(), exact.end());
        const auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, 1, 0, 1, {}, 12, 10, {}, {}, all_of(given, rho, m.tets.size() / 10), {}, {}, {}, rollers);
        REQUIRE_MESSAGE(r.ok, r.error);
        CHECK((r.n_rigid_modes == 0 && r.all_counted));
        double most = 0;
        for (std::size_t i = 0; i < 12; ++i) {
            CHECK(r.freqs_hz[i] == doctest::Approx(exact[i]).epsilon(0.002));
            most = std::max(most, r.freqs_hz[i] / exact[i] - 1);
        }
        MESSAGE("12 modes from ", exact[0], " Hz to ", exact[11], " Hz, at most ", 100 * most, " % high");
    }
}

TEST_CASE("modal: a part cut at an angle to its fibres is as stiff as the theory says") {
    const double length = 300, a = 6, rho = 1.6, pi = std::acos(-1.0);
    const Mesh10 m = to_tet10(beam_mesh_rect(length, a, a, 60, 2, 2));
    for (const double degrees : {0.0, 30.0, 90.0}) {
        const double c = std::cos(degrees * pi / 180), s = std::sin(degrees * pi / 180);
        const auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, 1, 0, 1, m.fixed, 2, 10, {}, {},
                                                   all_of(fibre_block({c, s, 0}, {0, 0, 1}), rho, m.tets.size() / 10));
        REQUIRE_MESSAGE(r.ok, r.error);
        // Stiffness of a slim strip along x (Jones, Mechanics of Composite Materials, off-axis modulus).
        const double E = 1 / (std::pow(c, 4) / 130000 + (1 / 5000.0 - 2 * 0.3 / 130000) * c * c * s * s + std::pow(s, 4) / 9000);
        const double beam = 1.8751 * 1.8751 / (2 * pi) * std::sqrt(E * 1e6 * a * a / 12 / (rho * 1e-3 * std::pow(length, 4)));
        MESSAGE(degrees, " degrees: ", r.freqs_hz[0], " and ", r.freqs_hz[1], " Hz, slim beam ", beam, " Hz");
        for (int i = 0; i < 2; ++i) CHECK(r.freqs_hz[static_cast<std::size_t>(i)] == doctest::Approx(beam).epsilon(0.01));
    }
}

TEST_CASE("modal: turning a part together with the directions of its material changes nothing") {
    const Mesh10 m = to_tet10(beam_mesh_rect(80, 30, 12, 6, 3, 2));
    const Eigen::Matrix3d turn = Eigen::AngleAxisd(0.9, Eigen::Vector3d(1, -2, 0.7).normalized()).toRotationMatrix();
    const auto free = [&](bool turned) {
        auto points = m.pts;
        Eigen::Vector3d one = Eigen::Vector3d(0.6, 0.8, 0), three = Eigen::Vector3d::UnitZ();
        if (turned) {
            one = turn * one, three = turn * three;
            for (std::size_t i = 0; i < points.size(); i += 3) {
                const Eigen::Vector3d at = turn * Eigen::Vector3d(points[i], points[i + 1], points[i + 2]);
                for (int k = 0; k < 3; ++k) points[i + static_cast<std::size_t>(k)] = at[k];
            }
        }
        const auto r = chudware::sim::fea_modal_solve(points, m.tets, 1, 0, 1, {}, 14, 10, {}, {},
                                                   all_of(fibre_block({one[0], one[1], one[2]}, {three[0], three[1], three[2]}), 1.6, m.tets.size() / 10));
        REQUIRE_MESSAGE(r.ok, r.error);
        CHECK(r.n_rigid_modes == 6);
        return r;
    };
    const auto straight = free(false), turned = free(true);
    for (std::size_t i = 6; i < 14; ++i) {
        CHECK(turned.freqs_hz[i] == doctest::Approx(straight.freqs_hz[i]).epsilon(1e-8));
        CHECK(turned.mesh_error[i] == doctest::Approx(straight.mesh_error[i]).epsilon(1e-5));
        CHECK(turned.mesh_error[i] < 0.1);
    }
    // One that is as stiff in every direction, described both ways.
    const double E = 70000, nu = 0.33, G = E / (2 * (1 + nu));
    const nlohmann::json even = {{"E1_mpa", E}, {"E2_mpa", E}, {"E3_mpa", E}, {"G12_mpa", G}, {"G23_mpa", G}, {"G13_mpa", G},
                                 {"nu12", nu}, {"nu13", nu}, {"nu23", nu}, {"axis1", {0.6, 0.8, 0}}, {"axis3", {0, 0, 1}}};
    const auto one = chudware::sim::fea_modal_solve(m.pts, m.tets, E, nu, 2.7, m.fixed, 6, 10);
    const auto other = chudware::sim::fea_modal_solve(m.pts, m.tets, 1, 0, 1, m.fixed, 6, 10, {}, {}, all_of(even, 2.7, m.tets.size() / 10));
    REQUIRE((one.ok && other.ok));
    for (std::size_t i = 0; i < 6; ++i) CHECK(other.freqs_hz[i] == doctest::Approx(one.freqs_hz[i]).epsilon(1e-9));
}

// Another way to the same frequencies: a free square plate that bends (D), shears (S) and weighs `mass` per area, whose movement and two
// turns are each a sum of 12 x 12 Legendre polynomials. The first three vibrations in Hz.
std::array<double, 3> free_shear_plate(double side, double D, double nu, double S, double mass, double turning) {
    constexpr int n = 12, points = 16;
    Eigen::MatrixXd rule = Eigen::MatrixXd::Zero(points, points);  // Gauss points as the eigenvalues of Golub and Welsch
    for (int i = 1; i < points; ++i) rule(i, i - 1) = rule(i - 1, i) = i / std::sqrt(4.0 * i * i - 1.0);
    const Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> gauss(rule);
    Eigen::MatrixXd P(n, points), slope = Eigen::MatrixXd::Zero(n, points);
    for (int g = 0; g < points; ++g) {
        const double x = gauss.eigenvalues()[g];
        P(0, g) = 1, P(1, g) = x, slope(1, g) = 1;
        for (int i = 2; i < n; ++i) {
            P(i, g) = ((2 * i - 1) * x * P(i - 1, g) - (i - 1) * P(i - 2, g)) / i;
            slope(i, g) = slope(i - 2, g) + (2 * i - 1) * P(i - 1, g);
        }
    }
    const Eigen::VectorXd weight = 2 * gauss.eigenvectors().row(0).array().square().matrix().transpose();
    const double half = side / 2;
    const Eigen::MatrixXd one = half * P * weight.asDiagonal() * P.transpose(), two = slope * weight.asDiagonal() * slope.transpose() / half,
                          mix = slope * weight.asDiagonal() * P.transpose();
    const auto both = [&](const Eigen::MatrixXd& x, const Eigen::MatrixXd& y) {
        Eigen::MatrixXd out(n * n, n * n);
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n; ++j) out.block(i * n, j * n, n, n) = x(i, j) * y;
        return out;
    };
    constexpr int N = n * n;
    const Eigen::MatrixXd xx = both(two, one), yy = both(one, two), all = both(one, one), xy = both(mix, mix.transpose());
    Eigen::MatrixXd K = Eigen::MatrixXd::Zero(3 * N, 3 * N), M = K;
    K.block(0, 0, N, N) = S * (xx + yy);
    K.block(0, N, N, N) = -S * both(mix, one), K.block(0, 2 * N, N, N) = -S * both(one, mix);
    K.block(N, N, N, N) = D * (xx + (1 - nu) / 2 * yy) + S * all, K.block(2 * N, 2 * N, N, N) = D * (yy + (1 - nu) / 2 * xx) + S * all;
    K.block(N, 2 * N, N, N) = D * (nu * xy + (1 - nu) / 2 * xy.transpose());
    K = Eigen::MatrixXd(K.selfadjointView<Eigen::Upper>());
    M.block(0, 0, N, N) = mass * all, M.block(N, N, N, N) = M.block(2 * N, 2 * N, N, N) = turning * all;
    const Eigen::GeneralizedSelfAdjointEigenSolver<Eigen::MatrixXd> modes(K, M, Eigen::EigenvaluesOnly);
    std::array<double, 3> hz{};
    for (int i = 0; i < 3; ++i) hz[static_cast<std::size_t>(i)] = std::sqrt(modes.eigenvalues()[3 + i]) / (2 * std::acos(-1.0));
    return hz;
}

// NASA TN D-3549 (Powell and Stephens, 1966): square panels with aluminium facings, on soft springs at 1 torr. Sizes, weights and
// measured frequencies are from its table I and figure 5. It names no moduli but the shear modulus of the light foam, about 500 psi.
// Those of the honeycomb follow from its cells and the 0.003 in of their walls, of which every third one is double (Kelsey, Gellatly
// and Clark, 1958): shear t / d of that of the metal across the ribbon, and 1.5 to 1.67 times as much along it.
TEST_CASE("measured: free sandwich panels with honeycomb and foam cores") {
    const double inch = 25.4, side = 36 * inch, facing = 0.016 * inch, E = 73100, nu = 0.33, wall = 70000;
    struct Panel { const char* name; double core_in, core_density, mass_g, cell_in; std::array<double, 3> measured, plate_theory; };
    for (const Panel& panel : {Panel{"5.2H", 1.005, 0.083, 3900, 0.25, {117.5, 181.1, 226.5}, {124.4, 183.3, 227.8}},
                               Panel{"3.6H", 0.990, 0.058, 3430, 0.375, {120.4, 185.0, 232.0}, {130.9, 192.9, 239.7}},
                               Panel{"2.1F", 1.025, 0.034, 2540, 0.0, {88.5, 117.1, 141.3}, {158.2, 232.8, 289.6}}}) {
        const double core = panel.core_in * inch;
        Mesh corners = beam_mesh_rect(side, side, 4, 16, 16, 4);
        const double height[5] = {0, facing, facing + core / 2, facing + core, 2 * facing + core};
        for (std::size_t i = 2; i < corners.pts.size(); i += 3) corners.pts[i] = height[std::lround(corners.pts[i])];
        const Mesh10 m = to_tet10(corners);
        chudware::sim::FeaMaterials table;
        // What the facings and the core do not weigh is glue, and lies on the facings.
        table.materials = {{E, nu, 250.0, (panel.mass_g / (side * side) - panel.core_density * 1e-3 * core) / (2 * facing) * 1e3},
                           {10.0, 0.0, 250.0, panel.core_density}};
        if (panel.cell_in > 0) {
            const double thin = 0.003 / panel.cell_in, G = wall / (2 * (1 + nu));
            const auto honeycomb = chudware::sim::read_directional(
                {{"E1_mpa", 1}, {"E2_mpa", 1}, {"E3_mpa", 8.0 / 3 * thin * wall}, {"G12_mpa", 1}, {"G23_mpa", thin * G}, {"G13_mpa", 1.58 * thin * G},
                 {"nu12", 0.3}, {"nu13", 0}, {"nu23", 0}, {"axis1", {1, 0, 0}}, {"axis3", {0, 0, 1}}});
            REQUIRE_MESSAGE(honeycomb.error.empty(), honeycomb.error);
            table.materials[1].E_mpa = honeycomb.largest_modulus_mpa, table.materials[1].stiffness_mpa = honeycomb.stiffness_mpa;
        } else table.materials[1].nu = 0.3, table.materials[1].E_mpa = 2 * 1.3 * 3.447;
        for (std::size_t t = 0; t < m.tets.size(); t += 10) {
            double z = 0;
            for (int k = 0; k < 4; ++k) z += m.pts[static_cast<std::size_t>(3 * m.tets[t + static_cast<std::size_t>(k)] + 2)] / 4;
            table.elem_material.push_back(z > facing && z < facing + core ? 1 : 0);
        }
        const auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, 1, 0, 1, {}, 9, 10, {}, {}, table);
        REQUIRE_MESSAGE(r.ok, r.error);
        CHECK((r.n_rigid_modes == 6 && r.all_counted));
        CHECK(r.mass_g == doctest::Approx(panel.mass_g).epsilon(1e-6));
        const double h = core + 2 * facing, along = panel.cell_in > 0 ? 0.003 / panel.cell_in * wall / (2 * (1 + nu)) : 3.447;
        const auto plate = free_shear_plate(side, E * (std::pow(h, 3) - std::pow(core, 3)) / 12 / (1 - nu * nu), nu,
                                            (panel.cell_in > 0 ? 1.29 : 1.0) * along * std::pow(core + facing, 2) / core, panel.mass_g * 1e-6 / (side * side),
                                            table.materials[0].density_g_cm3 * 1e-9 * facing * std::pow(core + facing, 2) / 2);
        for (std::size_t i = 0; i < 3; ++i) {
            const double off = 100 * (r.freqs_hz[6 + i] / panel.measured[i] - 1);
            CHECK(r.freqs_hz[6 + i] == doctest::Approx(plate[i]).epsilon(0.005));
            // The light foam is soft enough for its modulus to matter most, and the report gives that only as about 500 psi.
            if (panel.cell_in > 0) CHECK(std::abs(off) < 4);
            else CHECK((off > 5 && off < 30));
            MESSAGE(std::string(panel.name), " mode ", i + 1, ": ", r.freqs_hz[6 + i], " Hz, measured ", panel.measured[i], ", ", off, " %, plate theory ",
                    100 * (panel.plate_theory[i] / panel.measured[i] - 1), " %");
        }
    }
}

TEST_CASE("a material that no real one can be is refused") {
    const auto why = [](const char* key, nlohmann::json value) {
        auto m = fibre_block({1, 0, 0}, {0, 0, 1});
        m[key] = std::move(value);
        return chudware::sim::read_directional(m).error;
    };
    CHECK(why("nu12", 0.3).empty());
    CHECK(why("nu12", 4.0).find("more work") != std::string::npos);
    CHECK(why("G13_mpa", 0).find("G13_mpa above 0") != std::string::npos);
    CHECK(why("axis1", {1, 0, 1}).find("right angle") != std::string::npos);
    CHECK(why("axis3", {0, 0, 0}).find("axis3 as a direction") != std::string::npos);
    CHECK(why("yield_mpa", 400).find("no yield_mpa") != std::string::npos);
}

TEST_CASE("half of a free panel on its plane of symmetry swings as the whole does") {
    const auto whole = steel_plate(400, 200, 4, 16, 8, 1), half = steel_plate(200, 200, 4, 8, 8, 1);
    std::vector<int> rollers;
    for (int i = 0; i < static_cast<int>(half.pts.size() / 3); ++i)
        if (half.pts[static_cast<std::size_t>(3 * i)] > 200 - 1e-6) rollers.push_back(3 * i);
    const auto all = chudware::sim::fea_modal_solve(whole.pts, whole.tets, 70000, 0.33, 2.7, {}, 16, 10);
    const auto part = chudware::sim::fea_modal_solve(half.pts, half.tets, 70000, 0.33, 2.7, {}, 7, 10, {}, {}, {}, {}, {}, {}, rollers);
    REQUIRE_MESSAGE((all.ok && part.ok), all.error, part.error);
    CHECK((part.n_rigid_modes == 3 && all.n_rigid_modes == 6));
    for (std::size_t i = 0; i < 3; ++i) CHECK(part.freqs_hz[i] == 0.0);
    std::size_t next = 6;
    for (std::size_t i = 3; i < 7; ++i) {
        while (next < 16 && std::abs(all.freqs_hz[next] / part.freqs_hz[i] - 1) > 0.004) ++next;
        CHECK_MESSAGE(next < 16, part.freqs_hz[i], " Hz is no frequency of the whole panel");
        if (next < 16) MESSAGE("half ", part.freqs_hz[i], " Hz, whole ", all.freqs_hz[next], " Hz");
        ++next;
    }
    // The lowest of the whole one is a twist or a bend across; bending along is first here.
    CHECK(part.freqs_hz[3] >= 0.996 * all.freqs_hz[6]);
}

TEST_CASE("a shock never stresses a beam more than its response spectrum says (tet10)") {
    const double L = 100, h = 5, zeta = 0.05, g = 9806.65, pi = 3.14159265358979;
    const auto m = to_tet10(beam_mesh_rect(L, 10, h, 40, 4, 2));
    const auto modes = chudware::sim::fea_modal_solve(m.pts, m.tets, 200000, 0.3, 7.85, m.fixed, 8, 10, {}, {}, {}, {}, Eigen::Vector3d::UnitZ());
    REQUIRE_MESSAGE(modes.ok, modes.error);
    const ShakenBeam beam{L, h, 200000, 7.85e-9, zeta};
    const chudware::sim::FeaMaterials one;
    const chudware::sim::ShakenPart part{m.pts, m.tets, 200000, 0.3, one, m.fixed, modes.freqs_hz,
                                         modes.mode_shapes, modes.participation, modes.steady_shape};
    std::size_t quarter = m.pts.size();
    for (std::size_t i = 0; i < m.pts.size() / 3; ++i)
        if (std::abs(m.pts[3 * i] - 25) < 1e-6 && std::abs(m.pts[3 * i + 1] - 5) < 1e-6 && std::abs(m.pts[3 * i + 2] - h) < 1e-6) quarter = i;
    REQUIRE(quarter < m.pts.size());

    // How an oscillator follows a half-sine push of the supports: w^2 q / g and its own acceleration, step by step.
    const double dt = 1e-6;
    for (const double length_s : {0.0004, 0.002, 0.011}) {
        const auto push = [&](double t) { return t < length_s ? 50 * std::sin(pi * t / length_s) : 0.0; };
        const auto follow = [&](double hz, auto&& each) {
            const double w = 2 * pi * hz;
            double q = 0, v = 0;
            for (double t = 0; t < length_s + 1.5 / hz; t += dt) {
                const auto pull = [&](double at, double x, double speed) { return -push(at) * g - 2 * zeta * w * speed - w * w * x; };
                const double a1 = pull(t, q, v), v2 = v + dt / 2 * a1, a2 = pull(t + dt / 2, q + dt / 2 * v, v2);
                const double v3 = v + dt / 2 * a2, a3 = pull(t + dt / 2, q + dt / 2 * v2, v3), v4 = v + dt * a3;
                const double a4 = pull(t + dt, q + dt * v3, v4);
                q += dt / 6 * (v + 2 * v2 + 2 * v3 + v4);
                v += dt / 6 * (a1 + 2 * a2 + 2 * a3 + a4);
                each(t + dt, q, (2 * zeta * w * v + w * w * q) / g);
            }
        };
        chudware::sim::BaseMotion motion;
        motion.damping = zeta;
        for (double hz = 100; hz < 45000; hz *= 1.06) {
            double most = 0;
            follow(hz, [&](double, double, double own) { most = std::max(most, std::abs(own)); });
            motion.shock.push_back({hz, most});
        }
        const auto shock = chudware::sim::shaken_by_shock(part, motion);
        REQUIRE_MESSAGE(shock.error.empty(), shock.error);

        // The beam theory, moment by moment, with the five lowest bending modes and the rest following the supports.
        const auto real = [&](double x) {
            std::vector<double> stress;
            double left = -beam.rho * g * (L - x) * (L - x) / 2;
            const auto add = [&](std::size_t i, double value) {
                if (stress.size() <= i) stress.resize(i + 1, 0.0);
                stress[i] += value;
            };
            const double steps = length_s + 1.5 / (beam.omega(0) / 2 / pi);
            for (int n = 0; n < 5; ++n) {
                const double w = beam.omega(n), k = std::sqrt(w / std::sqrt(beam.E * h * h / 12 / beam.rho)), kL = k * L;
                const double s = (std::sinh(kL) - std::sin(kL)) / (std::cosh(kL) + std::cos(kL));
                const double bend = beam.E * h * h / 12 * k * k * 2 * s / kL *
                                    (std::cosh(k * x) + std::cos(k * x) - s * (std::sinh(k * x) + std::sin(k * x)));
                left += bend * g / (w * w);
                std::size_t i = 0;
                follow(w / 2 / pi, [&](double, double q, double) { add(i++, bend * q); });
            }
            double most = 0;
            for (std::size_t i = 0; i * dt < steps && i < stress.size(); ++i)
                most = std::max(most, std::abs(stress[i] + left * push((i + 1) * dt)));
            return most * 6 / h;
        };
        const double at_quarter = real(25), at_clamp = real(0);
        MESSAGE(length_s * 1000, " ms: quarter ", shock.von_mises[quarter], " against ", at_quarter, ", clamp ", shock.held_mpa,
                " against ", at_clamp, ", likely ", shock.likely_mpa, ", acceleration ", shock.accel_g);
        CHECK(shock.von_mises[quarter] >= 0.98 * at_quarter);
        CHECK(shock.held_mpa >= 0.98 * at_clamp);
        CHECK(shock.held_mpa <= 2 * at_clamp);
        CHECK(shock.likely_mpa <= shock.peak_mpa);
        CHECK(shock.likely_mpa >= 0.8 * at_clamp);
        CHECK(shock.accel_g >= 50);
    }

    // With one level at every frequency the bound can be summed by hand.
    chudware::sim::BaseMotion flat;
    flat.damping = zeta;
    flat.shock = {{10, 40}, {100000, 40}};
    const auto even = chudware::sim::shaken_by_shock(part, flat);
    double sum = 0, left = beam.rho * g * L * L / 2;
    for (int n = 0; n < 5 && beam.omega(n) / 2 / pi < 1.02 * modes.freqs_hz.back(); ++n) {
        const double w = beam.omega(n), k = std::sqrt(w / std::sqrt(beam.E * h * h / 12 / beam.rho)), kL = k * L;
        const double s = (std::sinh(kL) - std::sin(kL)) / (std::cosh(kL) + std::cos(kL));
        const double one_g = beam.E * h * h / 12 * k * k * 2 * s / kL * 2 * g / (w * w);
        sum += std::abs(one_g);
        left -= one_g;
    }
    CHECK(even.held_mpa == doctest::Approx(40 * 6 / h * (sum + std::abs(left))).epsilon(0.05));
    // A square bar has two modes at every frequency, and they point anywhere across it. Shaken along any direction it is the same.
    const auto bar = to_tet10(beam_mesh_rect(L, 10, 10, 20, 2, 2));
    std::vector<double> movement, acceleration;
    for (const double turn : {0.0, 0.3, 0.785398163}) {
        flat.direction = {0, std::cos(turn), std::sin(turn)};
        const auto r = chudware::sim::fea_modal_solve(bar.pts, bar.tets, 200000, 0.3, 7.85, bar.fixed, 6, 10, {}, {}, {}, {}, flat.direction);
        REQUIRE_MESSAGE(r.ok, r.error);
        REQUIRE(r.freqs_hz[1] - r.freqs_hz[0] < 0.05 * flat.damping * r.freqs_hz[0]);
        const auto s = chudware::sim::shaken_by_shock({bar.pts, bar.tets, 200000, 0.3, one, bar.fixed, r.freqs_hz, r.mode_shapes, r.participation, r.steady_shape}, flat);
        REQUIRE_MESSAGE(s.error.empty(), s.error);
        movement.push_back(s.disp_mm);
        acceleration.push_back(s.accel_g);
    }
    MESSAGE("square bar: movement ", movement[0], " ", movement[1], " ", movement[2], ", acceleration ", acceleration[0], " ", acceleration[1], " ", acceleration[2]);
    for (std::size_t i = 1; i < 3; ++i) {
        CHECK(std::abs(movement[i] / movement[0] - 1) < 0.01);
        CHECK(std::abs(acceleration[i] / acceleration[0] - 1) < 0.02);
    }
    flat.shock.pop_back();
    CHECK_FALSE(chudware::sim::shaken_by_shock(part, flat).error.empty());
}

TEST_CASE("a shaken beam that carries a steady load is judged by both stresses together") {
    const double L = 100, b = 10, h = 5, zeta = 0.02, E = 200000, Se = 100, Su = 400, Sy = 300;
    const auto m = to_tet10(beam_mesh_rect(L, b, h, 40, 4, 2));
    const std::size_t nodes = m.pts.size() / 3;
    const auto at = [&](double x, double y, double z) {
        for (std::size_t i = 0; i < nodes; ++i)
            if (std::hypot(m.pts[3 * i] - x, m.pts[3 * i + 1] - y, m.pts[3 * i + 2] - z) < 1e-6) return i;
        return nodes;
    };
    const std::size_t top = at(25, 5, h), bottom = at(25, 5, 0);
    REQUIRE((top < nodes && bottom < nodes));
    std::vector<std::size_t> end;
    for (std::size_t i = 0; i < nodes; ++i)
        if (std::abs(m.pts[3 * i] - L) < 1e-6) end.push_back(i);
    const ShakenBeam beam{L, h, E, 7.85e-9, zeta};
    const chudware::sim::FeaMaterials one;
    const std::vector<double> yield(nodes, Sy), endurance(nodes, Se), ultimate(nodes, Su);
    chudware::sim::BaseMotion motion;
    motion.damping = zeta;
    motion.accel_g = 60;  // stresses the beam about as much as the load
    motion.sigmas = 3;
    motion.psd = {{20, 0.01}, {80, 0.04}, {350, 0.04}, {2000, 0.007}};

    const auto shaken = [&](const std::vector<double>& forces, auto&& look) {
        const auto r = chudware::sim::fea_modal_solve(m.pts, m.tets, E, 0.3, 7.85, m.fixed, 6, 10, {}, {}, {}, {},
                                                      Eigen::Vector3d::UnitZ(), chudware::sim::SteadyLoad{forces});
        REQUIRE_MESSAGE(r.ok, r.error);
        const chudware::sim::ShakenPart part{m.pts, m.tets, E, 0.3, one, m.fixed, r.freqs_hz, r.mode_shapes, r.participation,
                                             r.steady_shape, {{yield, {}}, {endurance, ultimate}}, 2.5, &r.load_displacement};
        look(part);
    };

    // A pull of 20 N upwards at the end: it stretches the lower side and presses the upper one.
    std::vector<double> up(m.pts.size(), 0.0);
    for (const std::size_t i : end) up[3 * i + 2] = 20.0 / end.size();
    const auto steady = [&](double x) { return 20.0 * (L - x) * 6 / (b * h * h); };
    shaken(up, [&](const chudware::sim::ShakenPart& part) {
        for (const double hz : {50.0, 300.0}) {
            motion.sweep_hz = {hz};
            const auto sine = chudware::sim::shaken_by_sine(part, motion);
            REQUIRE_MESSAGE(sine.error.empty(), sine.error);
            const double swing = motion.accel_g * std::abs(beam.stress(hz, 25)), held = motion.accel_g * std::abs(beam.stress(hz, 0));
            MESSAGE(hz, " Hz: ", sine.von_mises[top], " against ", steady(25) + swing, ", clamp ", sine.held_mpa, " against ", steady(0) + held);
            for (const std::size_t i : {top, bottom}) {
                CHECK(sine.von_mises[i] == doctest::Approx(steady(25) + swing).epsilon(0.03));
                CHECK(sine.used[0][i] == doctest::Approx((steady(25) + swing) / Sy).epsilon(0.03));
            }
            // Goodman: only the stretched side loses strength.
            CHECK(sine.used[1][top] == doctest::Approx(swing / Se).epsilon(0.03));
            CHECK(sine.used[1][bottom] == doctest::Approx(swing / (Se * (1 - steady(25) / Su))).epsilon(0.03));
            CHECK(sine.held_mpa == doctest::Approx(steady(0) + held).epsilon(0.04));
            CHECK(sine.held_used[0] == doctest::Approx((steady(0) + held) / Sy).epsilon(0.04));
            // Relative to the value alone: this share is small beside 1.
            CHECK(std::abs(sine.held_used[1] / (held / (Se * (1 - steady(0) / Su))) - 1) < 0.05);
            CHECK(sine.held_used[1] >= 0.98 * sine.swing_mpa / (Se * (1 - sine.steady_mpa / Su)));
            CHECK(sine.swing_mpa == doctest::Approx(held).epsilon(0.05));
            CHECK(sine.steady_mpa == doctest::Approx(steady(0)).epsilon(0.04));
        }
        const auto random = chudware::sim::shaken_at_random(part, motion);
        chudware::sim::ShakenPart alone = part;
        alone.load_shape = nullptr;
        const auto light = chudware::sim::shaken_at_random(alone, motion);
        CHECK(random.von_mises[top] == doctest::Approx(steady(25) + light.von_mises[top]).epsilon(0.01));
        CHECK(random.held_mpa == doctest::Approx(steady(0) + light.held_mpa).epsilon(0.03));
        CHECK(random.used[1][top] == doctest::Approx(light.used[1][top]).epsilon(1e-9));
        CHECK(random.held_used[1] >= 0.98 * light.held_mpa / (Se * (1 - steady(0) / Su)));
        CHECK(random.used[1][bottom] == doctest::Approx(light.used[1][bottom] / (1 - steady(25) / Su)).epsilon(0.01));
        CHECK(random.disp_mm == light.disp_mm);

        // Every frequency of a sweep counts, whatever the order.
        motion.sweep_hz = {300};
        const auto worst = chudware::sim::shaken_by_sine(part, motion);
        motion.sweep_hz = {300, 50, 200};
        const auto swept = chudware::sim::shaken_by_sine(part, motion);
        CHECK(swept.at_hz == 300);
        for (int s = 0; s < 2; ++s) CHECK(swept.used[s][bottom] == doctest::Approx(worst.used[s][bottom]).epsilon(1e-9));
    });

    // A steady twist is shear, and shaking bends: the two never add up straight, they are the sides of a triangle.
    std::vector<double> twist(m.pts.size(), 0.0);
    double square = 0;
    for (const std::size_t i : end) square += std::pow(m.pts[3 * i + 1] - b / 2, 2) + std::pow(m.pts[3 * i + 2] - h / 2, 2);
    for (const std::size_t i : end) {
        twist[3 * i + 1] = -3000 * (m.pts[3 * i + 2] - h / 2) / square;
        twist[3 * i + 2] = 3000 * (m.pts[3 * i + 1] - b / 2) / square;
    }
    shaken(twist, [&](const chudware::sim::ShakenPart& part) {
        motion.sweep_hz = {300};
        const auto both = chudware::sim::shaken_by_sine(part, motion);
        chudware::sim::ShakenPart alone = part;
        alone.load_shape = nullptr;
        const auto light = chudware::sim::shaken_by_sine(alone, motion);
        // The largest shear of a twisted 2 : 1 bar is T / (0.246 b h^2), in the middle of its wide side.
        const double shear = std::sqrt(3.0) * 3000 / (0.246 * b * h * h);
        MESSAGE("twist: ", both.von_mises[top], " against ", std::hypot(shear, light.von_mises[top]));
        CHECK(both.von_mises[top] == doctest::Approx(std::hypot(shear, light.von_mises[top])).epsilon(0.03));
        const auto random = chudware::sim::shaken_at_random(part, motion);
        const auto light_random = chudware::sim::shaken_at_random(alone, motion);
        CHECK(random.von_mises[top] >= std::hypot(shear * 0.97, light_random.von_mises[top]));
    });
}

// The search that needs no factor of the stiffness gives what the direct solver, whose modes are counted, gives.
TEST_CASE("modal: the search without a factor finds the same modes") {
    using chudware::sim::FeaModalResult;
    const Mesh10 square = to_tet10(beam_mesh(60.0, 6.0, 10, 2, 2));  // its bending modes come in equal pairs
    const Mesh10 sheet = to_tet10(beam_mesh_rect(60.0, 40.0, 1.0, 12, 8, 1));
    const int n = static_cast<int>(square.pts.size() / 3);
    std::vector<int> end, slides;
    for (int i = 0; i < n; ++i) {
        if (square.pts[3 * i] > 60.0 - 1e-9) end.push_back(i);
        if (square.pts[3 * i + 1] < 1e-9) slides.push_back(3 * i + 1);
    }
    chudware::sim::FeaAttachedMass heavy;  // far heavier than the part, out on an arm
    heavy.mass_g = 2000.0;
    heavy.at = {75.0, 9.0, 3.0};
    heavy.inertia = {3e5, 5e5, 4e5};
    heavy.tie = *chudware::sim::RemotePoint::build(square.pts, end, std::vector<double>(end.size(), 1.0));
    struct Case { const char* name; const Mesh10* mesh; double nu; bool held; bool mass; bool rollers; int modes; };
    for (const Case& c : {Case{"held", &square, 0.3, true, false, false, 12}, {"free", &square, 0.3, false, false, false, 14},
                          {"only the rigid modes", &square, 0.3, false, false, false, 6}, {"on rollers", &square, 0.3, false, false, true, 10},
                          {"with a heavy mass", &square, 0.3, true, true, false, 10}, {"like rubber", &square, 0.499, true, false, false, 8},
                          {"thin", &sheet, 0.3, true, false, false, 10}}) {
        const auto solve = [&](bool little_memory, double up_to_hz, double percent) {
            return chudware::sim::fea_modal_solve(c.mesh->pts, c.mesh->tets, 70000.0, c.nu, 2.7, c.held ? c.mesh->fixed : std::vector<int>{}, c.modes, 10, {},
                                                  c.mass ? std::vector{heavy} : std::vector<chudware::sim::FeaAttachedMass>{}, {}, {}, {}, {},
                                                  c.rollers ? slides : std::vector<int>{}, up_to_hz, {}, percent, {}, false, {}, little_memory);
        };
        const FeaModalResult direct = solve(false, 0.0, 0.0), other = solve(true, 0.0, 0.0);
        REQUIRE_MESSAGE(direct.ok, std::string(c.name), ": ", direct.error);
        REQUIRE_MESSAGE(other.ok, std::string(c.name), ": ", other.error);
        CHECK(direct.all_counted);
        CHECK_FALSE(direct.searched_twice);
        CHECK_FALSE(other.all_counted);  // it proves no count, and says so
        CHECK(other.searched_twice);
        CHECK(other.n_rigid_modes == direct.n_rigid_modes);
        REQUIRE(other.freqs_hz.size() == direct.freqs_hz.size());
        double worst = 0.0;
        for (int i = 0; i < c.modes; ++i) worst = std::max(worst, std::abs(other.freqs_hz[i] - direct.freqs_hz[i]) / std::max(direct.freqs_hz[i], 1.0));
        MESSAGE("without a factor, ", std::string(c.name), ": ", worst);
        CHECK(worst < 1e-7);
        if (!c.held || c.mass) continue;
        // As far as a frequency, and as many as move a share of the mass.
        const double hz = 0.5 * (direct.freqs_hz[2] + direct.freqs_hz[3]);
        CHECK(solve(true, hz, 0.0).modes_below == solve(false, hz, 0.0).modes_below);
        CHECK(solve(true, 1.01 * direct.freqs_hz.back(), 0.0).modes_below == solve(false, 1.01 * direct.freqs_hz.back(), 0.0).modes_below);
        if (c.modes != 12) continue;
        const FeaModalResult share = solve(true, 0.0, 80.0), counted = solve(false, 0.0, 80.0);
        CHECK(share.mass_reached == counted.mass_reached);
        CHECK(share.n_modes == counted.n_modes);
    }

    // Its movement under a steady acceleration, and under a force on a part that nothing holds.
    const auto steady = [&](bool little_memory) {
        return chudware::sim::fea_modal_solve(square.pts, square.tets, 70000.0, 0.3, 2.7, square.fixed, 4, 10, {}, {heavy}, {}, {}, Eigen::Vector3d(0, 1, 0),
                                              {}, {}, 0.0, {}, 0.0, {Eigen::Vector3d(1, 0, 0)}, false, {}, little_memory);
    };
    std::vector<double> push(square.pts.size(), 0.0);
    for (const int i : end) push[3 * i + 2] = 1.0;
    const auto swung = [&](bool little_memory) {
        return chudware::sim::fea_modal_solve(square.pts, square.tets, 70000.0, 0.3, 2.7, {}, 8, 10, {}, {}, {}, {}, {}, {}, {}, 0.0, {}, 0.0, {}, false,
                                              push, little_memory);
    };
    const auto close = [](const std::vector<double>& a, const std::vector<double>& b) {
        REQUIRE(a.size() == b.size());
        const auto x = Eigen::Map<const Eigen::VectorXd>(a.data(), static_cast<Eigen::Index>(a.size()));
        const auto y = Eigen::Map<const Eigen::VectorXd>(b.data(), static_cast<Eigen::Index>(b.size()));
        CHECK((x - y).norm() < 1e-7 * y.norm());
    };
    const FeaModalResult one = steady(true), same = steady(false), force = swung(true), before = swung(false);
    REQUIRE_MESSAGE(one.ok, one.error);
    REQUIRE_MESSAGE(force.ok, force.error);
    close(one.steady_shape, same.steady_shape);
    close(one.more_steady_shapes.at(0), same.more_steady_shapes.at(0));
    close(force.steady_shape, before.steady_shape);

    // A sheet so thin that rounding alone leaves more force than its movement is judged by.
    const Mesh10 leaf = to_tet10(beam_mesh_rect(200.0, 150.0, 1.0, 40, 30, 1));
    const auto shaken = [&](bool little_memory) {
        return chudware::sim::fea_modal_solve(leaf.pts, leaf.tets, 2e5, 0.3, 7.85, leaf.fixed, 2, 10, {}, {}, {}, {}, Eigen::Vector3d(0, 0, 1),
                                              {}, {}, 0.0, {}, 0.0, {}, false, {}, little_memory);
    };
    const FeaModalResult soft = shaken(true), stiff = shaken(false);
    REQUIRE_MESSAGE(soft.ok, soft.error);
    REQUIRE_MESSAGE(stiff.ok, stiff.error);
    close(soft.steady_shape, stiff.steady_shape);

    // It is for ten-node elements.
    const Mesh linear = beam_mesh(60.0, 6.0, 10, 2, 2);
    CHECK_FALSE(chudware::sim::fea_modal_solve(linear.pts, linear.tets, 70000.0, 0.3, 2.7, linear.fixed, 4, 4, {}, {}, {}, {}, {}, {}, {}, 0.0, {}, 0.0, {},
                                               false, {}, true).ok);
}

// A chain of masses and springs has the eigenvalues 4 sin^2(i pi / (2 (n + 1))).
TEST_CASE("modal: a mode that the first search cannot see is found by the second") {
    constexpr int n = 400;
    Eigen::SparseMatrix<double> K(n, n), M(n, n);
    std::vector<Eigen::Triplet<double>> entries;
    for (int i = 0; i < n; ++i) {
        entries.emplace_back(i, i, 2.0);
        if (i > 0) entries.emplace_back(i, i - 1, -1.0), entries.emplace_back(i - 1, i, -1.0);
    }
    K.setFromTriplets(entries.begin(), entries.end());
    M.setIdentity();
    const auto exact = [&](int i) { return 4.0 * std::pow(std::sin((i + 1) * std::acos(-1.0) / (2.0 * (n + 1))), 2); };
    const Eigen::LDLT<Eigen::MatrixXd> inverse{Eigen::MatrixXd(K)};
    Eigen::VectorXd third(n);
    for (int i = 0; i < n; ++i) third(i) = std::sin(3.0 * (i + 1) * std::acos(-1.0) / (n + 1));
    third.normalize();
    // The first search improves ten shapes at a time, so an eleventh between two questions whether to stop is the start of the next.
    constexpr int kModes = 6;
    for (const bool forever : {false, true}) {
        bool hidden = true;
        int since = 0;
        const auto precondition = [&](const Eigen::MatrixXd& r, Eigen::MatrixXd& z) {
            if ((since += static_cast<int>(r.cols())) > chudware::sim::block_modes_size(kModes) && !forever) hidden = false;
            z = inverse.solve(r);
            if (hidden) z -= third * (third.transpose() * z).eval();
        };
        const auto modes = chudware::sim::block_modes(K, M, kModes, Eigen::MatrixXd(n, 0), precondition, 1, [&] { since = 0; return false; });
        REQUIRE(modes.converged);
        CHECK(hidden == forever);
        for (int i = 0; i < kModes; ++i) CHECK(modes.values(i) == doctest::Approx(exact(forever && i > 1 ? i + 1 : i)).epsilon(1e-9));
    }
    int asked = 0;
    const auto stopped = chudware::sim::block_modes(K, M, kModes, Eigen::MatrixXd(n, 0), [&](const Eigen::MatrixXd& r, Eigen::MatrixXd& z) { z = inverse.solve(r); },
                                                    1, [&] { return ++asked > 1; });
    CHECK_FALSE(stopped.converged);
}

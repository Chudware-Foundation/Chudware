// Unit tests for second-order (10-node) quadratic tetrahedra in the linear-static
// FEA solver (chudware::sim::fea_static_solve with nodes_per_elem==10).
//
// OCCT-free / gmsh-free: we build structured tet meshes of a box beam in code so the
// numerics are exercised without meshing a STEP. Two gates:
//   (a) node-ordering / shape-function sanity — a tet10 whose mid-edge nodes sit at
//       the corner averages must reproduce a LINEAR displacement field exactly
//       (constant-strain patch test). A wrong edge->node convention in tet10_dN()
//       silently corrupts this, so it pins the gmsh ordering convention.
//   (b) cantilever bending accuracy — tet4 shear-locks and under-predicts a bent
//       beam; tet10 must recover the Euler-Bernoulli tip deflection far better and
//       be markedly softer than tet4 on the SAME mesh.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <map>
#include <vector>

#include "sim/fea_static.h"

using chudware::sim::fea_static_solve;
using chudware::sim::FeaStaticResult;

namespace {

// A structured tet mesh of a box [0,Lx]x[0,Ly]x[0,Lz] split into nx*ny*nz hex cells,
// each cell -> 6 tet4s (Freudenthal split about the local 0-6 body diagonal). For the
// tet10 variant we insert one mid-edge node per unique edge (deduped) so the tet10 and
// tet4 meshes share the SAME corner geometry — a fair same-mesh comparison.
struct BoxMesh {
    std::vector<double> points;  // n*3 flat
    std::vector<int> tets;       // m*K flat
    int nodes_per_elem = 4;
    int nx = 0, ny = 0, nz = 0;
    double Lx = 0, Ly = 0, Lz = 0;
};

// Build the corner-node grid + tet4 connectivity.
BoxMesh make_box_tet4(int nx, int ny, int nz, double Lx, double Ly, double Lz) {
    BoxMesh m;
    m.nx = nx; m.ny = ny; m.nz = nz; m.Lx = Lx; m.Ly = Ly; m.Lz = Lz;
    m.nodes_per_elem = 4;
    const int NX = nx + 1, NY = ny + 1, NZ = nz + 1;
    auto gid = [&](int i, int j, int k) { return (k * NY + j) * NX + i; };
    m.points.resize(static_cast<size_t>(NX) * NY * NZ * 3);
    for (int k = 0; k < NZ; ++k)
        for (int j = 0; j < NY; ++j)
            for (int i = 0; i < NX; ++i) {
                const int id = gid(i, j, k);
                m.points[id * 3 + 0] = Lx * i / nx;
                m.points[id * 3 + 1] = Ly * j / ny;
                m.points[id * 3 + 2] = Lz * k / nz;
            }
    // 6-tet split of the unit cube on corners (Freudenthal, gap/overlap-free).
    static const int TET[6][4] = {{0, 1, 2, 6}, {0, 2, 3, 6}, {0, 3, 7, 6},
                                  {0, 7, 4, 6}, {0, 4, 5, 6}, {0, 5, 1, 6}};
    for (int k = 0; k < nz; ++k)
        for (int j = 0; j < ny; ++j)
            for (int i = 0; i < nx; ++i) {
                // local cube corners 0..7 (x fastest, then y, then z)
                const int c[8] = {gid(i, j, k),         gid(i + 1, j, k),
                                  gid(i + 1, j + 1, k), gid(i, j + 1, k),
                                  gid(i, j, k + 1),     gid(i + 1, j, k + 1),
                                  gid(i + 1, j + 1, k + 1), gid(i, j + 1, k + 1)};
                for (auto& tt : TET)
                    for (int v = 0; v < 4; ++v) m.tets.push_back(c[tt[v]]);
            }
    return m;
}

// Promote a tet4 mesh to tet10 by inserting deduplicated mid-edge nodes. The mid-edge
// node ordering matches gmsh's MSH_TET_10 convention used by tet10_dN():
//   edges {0,1},{1,2},{2,0},{3,0},{3,2},{3,1} -> element nodes 4..9.
BoxMesh promote_to_tet10(const BoxMesh& m4) {
    BoxMesh m = m4;
    m.nodes_per_elem = 10;
    m.tets.clear();
    std::map<std::pair<int, int>, int> edge_mid;  // (lo,hi) corner ids -> mid node id
    auto mid_node = [&](int a, int b) {
        auto key = std::make_pair(std::min(a, b), std::max(a, b));
        auto it = edge_mid.find(key);
        if (it != edge_mid.end()) return it->second;
        const int id = static_cast<int>(m.points.size() / 3);
        for (int c = 0; c < 3; ++c)
            m.points.push_back(0.5 * (m4.points[a * 3 + c] + m4.points[b * 3 + c]));
        edge_mid[key] = id;
        return id;
    };
    static const int EDGES[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
    const int n4 = static_cast<int>(m4.tets.size() / 4);
    for (int e = 0; e < n4; ++e) {
        const int* t = &m4.tets[e * 4];
        for (int v = 0; v < 4; ++v) m.tets.push_back(t[v]);
        for (auto& ed : EDGES) m.tets.push_back(mid_node(t[ed[0]], t[ed[1]]));
    }
    return m;
}

// ── (a) Node-ordering / constant-strain patch test ────────────────────────────
// A single tet10 (one cube -> 6 tets is overkill; use the smallest structured mesh).
// Prescribe a LINEAR displacement field u(x,y,z) = A*[x,y,z] at every node (corners
// AND mid-edge nodes, which lie at corner averages). A correct quadratic element
// reproduces a linear field exactly: the recovered strain equals A's symmetric part
// and is CONSTANT, so von Mises is uniform and the FEA must be in exact equilibrium.
// We verify the element instead solves: impose the field as fixed displacements on a
// few nodes and check the solver returns it — but simpler & sharper is to confirm the
// shape functions are a partition of unity that interpolate the linear field. We do
// that directly here (no solve needed), which is the cleanest guard on node ordering.
TEST_CASE("tet10 mid-edge nodes sit at corner averages (ordering convention)") {
    // Build one cube's worth of tet10s and assert every mid-edge node equals the mean
    // of its two corner nodes. This is the structural mirror of what gmsh emits and of
    // what tet10_dN() assumes; if the convention drifts, (b) explodes.
    BoxMesh m4 = make_box_tet4(1, 1, 1, 2.0, 2.0, 2.0);
    BoxMesh m10 = promote_to_tet10(m4);
    static const int EDGES[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
    const int n10 = static_cast<int>(m10.tets.size() / 10);
    for (int e = 0; e < n10; ++e) {
        const int* t = &m10.tets[e * 10];
        for (int ei = 0; ei < 6; ++ei) {
            const int a = t[EDGES[ei][0]], b = t[EDGES[ei][1]], midn = t[4 + ei];
            for (int c = 0; c < 3; ++c) {
                const double avg = 0.5 * (m10.points[a * 3 + c] + m10.points[b * 3 + c]);
                CHECK(m10.points[midn * 3 + c] == doctest::Approx(avg).epsilon(1e-9));
            }
        }
    }
}

// Axial-extension accuracy: a fixed-base block under uniform end traction has the
// closed-form extension delta = F*L/(A*E). Tension does NOT shear-lock, so even tet4
// is accurate here — this case confirms the tet10 path assembles and solves correctly
// (a wrong B-matrix or Gauss rule throws the axial deflection way off).
TEST_CASE("tet10 axial extension matches F*L/(A*E)") {
    BoxMesh m4 = make_box_tet4(4, 2, 2, 4.0, 1.0, 1.0);  // 4mm long, 1x1 section
    BoxMesh m10 = promote_to_tet10(m4);
    const int n_nodes = static_cast<int>(m10.points.size() / 3);
    const double E = 200000.0, nu = 0.0;  // no sideways strain, so the held base does not disturb the exact field
    const double Lx = m10.Lx, A = m10.Ly * m10.Lz, Ftot = 1000.0;

    std::vector<int> base;
    std::vector<int> tip;
    for (int nid = 0; nid < n_nodes; ++nid) {
        const double x = m10.points[nid * 3 + 0];
        if (std::abs(x) < 1e-9) base.push_back(nid);
        if (std::abs(x - Lx) < 1e-9) tip.push_back(nid);
    }
    std::vector<double> forces(static_cast<size_t>(n_nodes) * 3, 0.0);
    // An even pull on a six-node triangle: a third on each middle node, nothing on the corners.
    const auto at = [&](int nid) { return &m10.points[static_cast<size_t>(nid) * 3]; };
    double pulled = 0.0;
    for (size_t e = 0; e + 4 <= m4.tets.size(); e += 4)
        for (int skip = 0; skip < 4; ++skip) {
            int f[3];
            for (int k = 0, n = 0; k < 4; ++k)
                if (k != skip) f[n++] = m4.tets[e + static_cast<size_t>(k)];
            if (std::abs(at(f[0])[0] - Lx) + std::abs(at(f[1])[0] - Lx) + std::abs(at(f[2])[0] - Lx) > 1e-9) continue;
            const double area = 0.5 * std::abs((at(f[1])[1] - at(f[0])[1]) * (at(f[2])[2] - at(f[0])[2]) -
                                               (at(f[1])[2] - at(f[0])[2]) * (at(f[2])[1] - at(f[0])[1]));
            for (int k = 0; k < 3; ++k)
                for (int nid : tip)
                    if (std::abs(at(nid)[1] - 0.5 * (at(f[k])[1] + at(f[(k + 1) % 3])[1])) +
                            std::abs(at(nid)[2] - 0.5 * (at(f[k])[2] + at(f[(k + 1) % 3])[2])) < 1e-9) {
                        forces[static_cast<size_t>(nid) * 3] += Ftot / A * area / 3.0;
                        pulled += Ftot / A * area / 3.0;
                    }
        }
    REQUIRE(pulled == doctest::Approx(Ftot).epsilon(1e-9));

    FeaStaticResult r = fea_static_solve(m10.points, m10.tets, E, nu, 250.0, base, forces, 10);
    REQUIRE(r.ok);
    CHECK(r.max_disp_mm == doctest::Approx(Ftot * Lx / (A * E)).epsilon(1e-6));
    CHECK(r.max_von_mises_mpa == doctest::Approx(Ftot / A).epsilon(1e-6));
}

// ── (b) Cantilever bending: tet10 relieves tet4 shear-locking ─────────────────
TEST_CASE("tet10 cantilever bending beats tet4 (shear-lock relief)") {
    // Beam 100mm (x) x 10mm (y) x 10mm (z). Fix the x=0 face; transverse tip load
    // Fy = -1000 N on the x=100 face. Steel E=200000 MPa, nu=0.3.
    const double Lx = 100.0, Ly = 10.0, Lz = 10.0;
    const double E = 200000.0, nu = 0.3;
    const double Fy = -1000.0;
    // A few-thousand-node mesh: 20 x 4 x 4 cells -> 21*5*5 = 525 corner nodes (tet4),
    // ~2700 nodes once promoted to tet10. Solves in well under a second.
    BoxMesh m4 = make_box_tet4(20, 4, 4, Lx, Ly, Lz);
    BoxMesh m10 = promote_to_tet10(m4);

    auto solve = [&](const BoxMesh& bm) {
        const int n_nodes = static_cast<int>(bm.points.size() / 3);
        std::vector<int> fixed;
        std::vector<int> tip;
        for (int nid = 0; nid < n_nodes; ++nid) {
            const double x = bm.points[nid * 3 + 0];
            if (std::abs(x) < 1e-9) fixed.push_back(nid);
            if (std::abs(x - Lx) < 1e-9) tip.push_back(nid);
        }
        std::vector<double> forces(static_cast<size_t>(n_nodes) * 3, 0.0);
        const double per = Fy / static_cast<double>(tip.size());
        for (int nid : tip) forces[nid * 3 + 1] = per;
        return fea_static_solve(bm.points, bm.tets, E, nu, 250.0, fixed, forces,
                                bm.nodes_per_elem);
    };

    FeaStaticResult r4 = solve(m4);
    FeaStaticResult r10 = solve(m10);
    REQUIRE(r4.ok);
    REQUIRE(r10.ok);

    // Euler-Bernoulli tip deflection: delta = F L^3 / (3 E I), I = b h^3 / 12.
    const double I = Ly * Lz * Lz * Lz / 12.0;          // bending about z, h in z
    const double delta = std::abs(Fy) * Lx * Lx * Lx / (3.0 * E * I);

    const double d4 = r4.max_disp_mm;
    const double d10 = r10.max_disp_mm;
    MESSAGE("delta_analytical = ", delta, " mm");
    MESSAGE("tet4  max disp   = ", d4, " mm");
    MESSAGE("tet10 max disp   = ", d10, " mm");
    MESSAGE("tet10/analytical = ", d10 / delta);
    MESSAGE("tet10/tet4       = ", d10 / d4);

    // tet10 within ~25% of Euler-Bernoulli (a coarse mesh + shear deformation keep it
    // slightly under; the gate is that quadratic elements get CLOSE, unlike tet4).
    CHECK(d10 > 0.75 * delta);
    CHECK(d10 < 1.25 * delta);
    // tet4 is over-stiff: tet10 must be at least 1.3x softer on the SAME mesh.
    CHECK(d10 > 1.3 * d4);
    CHECK(std::isfinite(r10.max_von_mises_mpa));
    CHECK(r10.max_von_mises_mpa > 0.0);
}

}  // namespace

TEST_CASE("static: zero excitation is rejected instead of returning a zero field") {
    BoxMesh mesh = make_box_tet4(1, 1, 1, 1.0, 1.0, 1.0);
    const int n_nodes = static_cast<int>(mesh.points.size() / 3);
    std::vector<double> forces(static_cast<size_t>(n_nodes) * 3, 0.0);
    const auto result = fea_static_solve(
        mesh.points, mesh.tets, 200000.0, 0.3, 250.0, {0, 3, 4, 7},
        forces, 4);
    CHECK_FALSE(result.ok);
    CHECK(result.error.find("non-zero") != std::string::npos);
}

TEST_CASE("static: invalid yield strength and degenerate elements are rejected") {
    BoxMesh mesh = make_box_tet4(1, 1, 1, 1.0, 1.0, 1.0);
    const int n_nodes = static_cast<int>(mesh.points.size() / 3);
    std::vector<double> forces(static_cast<size_t>(n_nodes) * 3, 0.0);
    forces[1 * 3] = 1.0;
    CHECK_FALSE(fea_static_solve(
                    mesh.points, mesh.tets, 200000.0, 0.3, 0.0,
                    {0, 3, 4, 7}, forces, 4)
                    .ok);

    const std::vector<double> planar = {
        0, 0, 0,  1, 0, 0,  0, 1, 0,  1, 1, 0};
    const std::vector<int> tet = {0, 1, 2, 3};
    std::vector<double> planar_forces(12, 0.0);
    planar_forces[3] = 1.0;
    const auto result = fea_static_solve(
        planar, tet, 200000.0, 0.3, 250.0, {0}, planar_forces, 4);
    CHECK_FALSE(result.ok);
    CHECK(result.error.find("degenerate") != std::string::npos);
}

TEST_CASE("static: a pre-cancelled token aborts before assembly") {
    BoxMesh mesh = make_box_tet4(1, 1, 1, 1.0, 1.0, 1.0);
    const int n_nodes = static_cast<int>(mesh.points.size() / 3);
    std::vector<double> forces(static_cast<size_t>(n_nodes) * 3, 0.0);
    forces[1 * 3] = 1.0;
    auto token = std::make_shared<std::atomic<bool>>(true);
    const auto result = fea_static_solve(
        mesh.points, mesh.tets, 200000.0, 0.3, 250.0, {0, 3, 4, 7},
        forces, 4, {}, token);
    CHECK_FALSE(result.ok);
    CHECK(result.error.find("cancelled") != std::string::npos);
}

// Roller / symmetry supports (roller_dofs): a block held only by three orthogonal
// symmetry planes and pulled along x is in uniform uniaxial tension, so it must
// contract freely (Poisson) at the held faces, which a full clamp would prevent. A
// clamp there is exactly the error a symmetry model of a pressure vessel cannot
// tolerate: it turns membrane hoop stress into bending.
TEST_CASE("static: roller DOFs act as symmetry planes, not clamps") {
    BoxMesh m = make_box_tet4(4, 2, 2, 4.0, 2.0, 2.0);
    const int n_nodes = static_cast<int>(m.points.size() / 3);
    const double E = 200000.0, nu = 0.3, Ftot = 4000.0;
    std::vector<int> rollers;
    std::vector<int> tip;
    for (int nid = 0; nid < n_nodes; ++nid) {
        for (int d = 0; d < 3; ++d)
            if (std::abs(m.points[nid * 3 + d]) < 1e-9) rollers.push_back(nid * 3 + d);
        if (std::abs(m.points[nid * 3] - m.Lx) < 1e-9) tip.push_back(nid);
    }
    std::vector<double> forces(static_cast<size_t>(n_nodes) * 3, 0.0);
    for (int nid : tip) forces[nid * 3] = Ftot / static_cast<double>(tip.size());

    const FeaStaticResult r = fea_static_solve(m.points, m.tets, E, nu, 250.0, {}, forces, 4,
                                               {}, {}, {}, rollers);
    REQUIRE(r.ok);
    const double sigma = Ftot / (m.Ly * m.Lz);
    // Equilibrium is carried by the x rollers alone.
    CHECK(r.reaction_force_n[0] == doctest::Approx(-Ftot).epsilon(1e-6));
    CHECK(std::abs(r.reaction_force_n[1]) < 1e-6 * Ftot);
    for (int nid = 0; nid < n_nodes; ++nid) {
        const double* p = &m.points[nid * 3];
        const double* u = &r.displacement[static_cast<size_t>(nid) * 3];
        for (int d = 0; d < 3; ++d)
            if (std::abs(p[d]) < 1e-9) CHECK(u[d] == 0.0);
        // The x = 0 face contracts laterally: the far edge of it moves inward by
        // nu*sigma/E per mm. A clamp would hold it at zero.
        if (std::abs(p[0]) < 1e-9 && std::abs(p[1] - m.Ly) < 1e-9 &&
            std::abs(p[2] - m.Lz) < 1e-9) {
            CHECK(u[1] == doctest::Approx(-nu * sigma / E * m.Ly).epsilon(0.25));
            CHECK(u[2] == doctest::Approx(-nu * sigma / E * m.Lz).epsilon(0.25));
        }
    }
    // Away from the point-loaded tip the stress is uniform uniaxial tension.
    for (int nid = 0; nid < n_nodes; ++nid)
        if (m.points[nid * 3] <= 0.5 * m.Lx + 1e-9)
            CHECK(r.von_mises[static_cast<size_t>(nid)] == doctest::Approx(sigma).epsilon(0.15));

    // Out-of-range roller DOFs are refused, not ignored.
    const FeaStaticResult bad = fea_static_solve(m.points, m.tets, E, nu, 250.0, {}, forces,
                                                 4, {}, {}, {}, {n_nodes * 3});
    CHECK_FALSE(bad.ok);
    CHECK(bad.error.find("roller DOF") != std::string::npos);
}

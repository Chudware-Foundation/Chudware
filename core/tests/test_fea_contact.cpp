// Unilateral (frictionless, small-deflection) contact FEA gates.
//
// Exercises the two halves of the real contact path together — fea_contact_candidates
// (mesh boundary faces -> surface normals/areas -> candidate pairs across a gap) and
// fea_static_solve_contact (the active-set penalty loop) — on inline structured meshes,
// so the test is OCCT-free and mesher-free.
//
// The three cases are the physics that separates a contact solve from a bonded one:
//   (a) a gap that CLOSES under load transmits the whole load into the support,
//   (b) the same gap loaded the other way OPENS: no tension crosses a contact, so the
//       loaded part is a mechanism and the run must be refused, not solved,
//   (c) a pin in a clearance bore touches on ONE side, and which side is a result.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "environment_test_support.h"
#include "quadratic_mesh.h"
#include "util/resource_governor.h"

#include "mechanical/fasteners.h"
#include "sim/fea_bolts.h"
#include "sim/fea_contact.h"
#include "sim/fea_contact_faces.h"
#ifdef CHUDWARE_WITH_POLYMESH
#include "sim/fea_element.h"
#include "sim/fea_fatigue.h"
#include "sim/fea_modal.h"
#include "sim/fea_run.h"
#include "sim/stress_path.h"
#include "sim/fea_welds.h"
#include "sim/shaken_welds.h"
#endif
#include "sim/fea_selection.h"
#include "sim/fea_static.h"

using chudware::sim::ContactCandidateOptions;
using chudware::sim::fea_contact_candidates;
using chudware::sim::fea_static_solve_contact;
using chudware::sim::FeaContactOptions;
using chudware::sim::FeaContactReport;
using chudware::sim::FeaStaticResult;
using chudware::sim::selection_spans_contact;
using chudware::sim::SelectionSpan;

namespace {

struct Mesh {
    std::vector<double> points;
    std::vector<int> tets;
};

// Freudenthal 6-tet split of every cell of a structured grid over the box
// [x0,x0+Lx] x [y0,y0+Ly] x [z0,z0+Lz], appended into `m` (so two boxes can share one
// mesh array as two DISCONNECTED components — exactly what an imported assembly meshes
// to).
void add_box(Mesh& m, int nx, int ny, int nz, double x0, double y0, double z0, double Lx,
             double Ly, double Lz) {
    const int NX = nx + 1, NY = ny + 1, NZ = nz + 1;
    const int base = static_cast<int>(m.points.size() / 3);
    auto gid = [&](int i, int j, int k) { return base + (k * NY + j) * NX + i; };
    for (int k = 0; k < NZ; ++k)
        for (int j = 0; j < NY; ++j)
            for (int i = 0; i < NX; ++i) {
                m.points.push_back(x0 + Lx * i / nx);
                m.points.push_back(y0 + Ly * j / ny);
                m.points.push_back(z0 + Lz * k / nz);
            }
    static const int TET[6][4] = {{0, 1, 2, 6}, {0, 2, 3, 6}, {0, 3, 7, 6},
                                  {0, 7, 4, 6}, {0, 4, 5, 6}, {0, 5, 1, 6}};
    for (int k = 0; k < nz; ++k)
        for (int j = 0; j < ny; ++j)
            for (int i = 0; i < nx; ++i) {
                const int c[8] = {gid(i, j, k),         gid(i + 1, j, k),
                                  gid(i + 1, j + 1, k), gid(i, j + 1, k),
                                  gid(i, j, k + 1),     gid(i + 1, j, k + 1),
                                  gid(i + 1, j + 1, k + 1), gid(i, j + 1, k + 1)};
                for (auto& tt : TET)
                    for (int v = 0; v < 4; ++v) m.tets.push_back(c[tt[v]]);
            }
}

// A hollow cylindrical tube (annulus r_in..r_out over z0..z0+Lz), structured in
// (radius, angle, z) and split into 6 tets per cell. Hollow so no cell degenerates on
// the axis. Angular wrap closes the ring.
void add_tube(Mesh& m, int nr, int nt, int nz, double r_in, double r_out, double z0,
              double Lz, double cx, double cy) {
    const int NR = nr + 1, NZ = nz + 1;
    const int base = static_cast<int>(m.points.size() / 3);
    auto gid = [&](int ir, int it, int k) {
        return base + (k * nt + (it % nt)) * NR + ir;
    };
    for (int k = 0; k < NZ; ++k)
        for (int it = 0; it < nt; ++it) {
            const double th = 2.0 * M_PI * it / nt;
            for (int ir = 0; ir < NR; ++ir) {
                const double r = r_in + (r_out - r_in) * ir / nr;
                m.points.push_back(cx + r * std::cos(th));
                m.points.push_back(cy + r * std::sin(th));
                m.points.push_back(z0 + Lz * k / nz);
            }
        }
    static const int TET[6][4] = {{0, 1, 2, 6}, {0, 2, 3, 6}, {0, 3, 7, 6},
                                  {0, 7, 4, 6}, {0, 4, 5, 6}, {0, 5, 1, 6}};
    for (int k = 0; k < nz; ++k)
        for (int it = 0; it < nt; ++it)
            for (int ir = 0; ir < nr; ++ir) {
                const int c[8] = {gid(ir, it, k),         gid(ir + 1, it, k),
                                  gid(ir + 1, it + 1, k), gid(ir, it + 1, k),
                                  gid(ir, it, k + 1),     gid(ir + 1, it, k + 1),
                                  gid(ir + 1, it + 1, k + 1), gid(ir, it + 1, k + 1)};
                for (auto& tt : TET)
                    for (int v = 0; v < 4; ++v) m.tets.push_back(c[tt[v]]);
            }
}

const double kE = 200000.0;  // MPa (steel)
const double kNu = 0.3;
const double kYield = 250.0;

// Two 20x20 mm boxes stacked along z with `gap` mm of air between them:
// lower box z in [0,10], upper box z in [10+gap, 20+gap].
Mesh stacked_boxes(double gap) {
    Mesh m;
    add_box(m, 3, 3, 2, 0.0, 0.0, 0.0, 20.0, 20.0, 10.0);
    add_box(m, 3, 3, 2, 0.0, 0.0, 10.0 + gap, 20.0, 20.0, 10.0);
    return m;
}

std::vector<int> nodes_at_z(const Mesh& m, double z) {
    std::vector<int> out;
    const int n = static_cast<int>(m.points.size() / 3);
    for (int i = 0; i < n; ++i)
        if (std::abs(m.points[static_cast<std::size_t>(i) * 3 + 2] - z) < 1e-9)
            out.push_back(i);
    return out;
}

// ── A small SEATED PAD: the interface a coarse mesh cannot describe ─────────────
// A `pad` x `pad` mm boss sitting `gap` mm above a 20 x 20 x 10 mm plate. The
// interface is CONFORMAL (both faces flat and parallel, every candidate's initial
// gap exactly `gap`), so nothing about the physics is marginal: under load the
// seat carries a uniform pressure of F/pad^2, and every pair on it closes at
// once.
//
// What varies is the DISCRETIZATION. `plate_n` and `pad_n` subdivide the plate and
// the pad, i.e. they set the element size AT the interface, which is exactly what
// contact.interface_size_mm sets on a real study (there by refining the candidate
// faces locally instead of meshing the whole part that fine). One element across
// the pad puts four nodes on a seat that has to report a pressure; the tributary
// area those four nodes claim is the plate's own 6.7 mm cells, which is an order
// of magnitude larger than the seat.
Mesh seated_pad(int plate_n, int pad_n, double gap, double pad) {
    Mesh m;
    add_box(m, plate_n, plate_n, 2, 0.0, 0.0, 0.0, 20.0, 20.0, 10.0);
    add_box(m, pad_n, pad_n, 2, 10.0 - pad / 2, 10.0 - pad / 2, 10.0 + gap, pad, pad,
            8.0);
    return m;
}

// How far a pair's two sides moved apart along its normal (ContactSpring::opening).
double opening_along_normal(const chudware::sim::ContactSpring& s,
                            const std::vector<double>& displacement) {
    auto opening = s.opening;
    if (opening.empty()) opening = {{s.a, -1.0}, {s.b, 1.0}};
    double rel = 0.0;
    for (const auto& [node, weight] : opening)
        for (std::size_t d = 0; d < 3; ++d)
            rel += weight * s.normal[d] * displacement[static_cast<std::size_t>(node) * 3 + d];
    return rel;
}

// The active set the converged displacement field implies, and the area
// it carries: a pair is pressed together when its gap has closed.
struct ActivePatch {
    int pairs = 0;
    double area_mm2 = 0.0;
};
ActivePatch active_patch(const std::vector<chudware::sim::ContactSpring>& springs,
                         const std::vector<double>& displacement, double tolerance = 0.0) {
    ActivePatch out;
    for (const auto& s : springs) {
        if (s.gap0_mm + opening_along_normal(s, displacement) >= -tolerance) continue;
        ++out.pairs;
        out.area_mm2 += s.area_mm2;
    }
    return out;
}

// A deterministic pseudo-random value in [0,1) from one integer — the mesher's node
// placement is not random, but it IS arbitrary at this scale, and what varies
// between two meshes of the same solid is exactly this: where on the true surface
// each node landed.
double hash01(unsigned x) {
    x = x * 1664525u + 1013904223u;
    x ^= x >> 16;
    x *= 2246822519u;
    x ^= x >> 13;
    return static_cast<double>(x >> 8) / 16777216.0;
}

// Push one radial LAYER of the tube whose nodes start at `base` in or out by up to
// `amp` mm, node by node. This is the mesher's own surface residual on a curved face
// (measured 4.7e-3 mm mean / 0.40 mm max on the live keyway at h = 0.25 mm): it is
// what makes the CLOSEST APPROACH of a nominally-touching fit a matter of luck, and
// therefore what a seat rule keyed on the closest approach inherits.
void jitter_layer(Mesh& m, int base, int nr, int nt, int nz, int layer, double amp,
                  unsigned seed, double cx, double cy) {
    const int NR = nr + 1;
    for (int k = 0; k <= nz; ++k)
        for (int it = 0; it < nt; ++it) {
            const int nid = base + (k * nt + it) * NR + layer;
            const std::size_t at = static_cast<std::size_t>(nid) * 3;
            const double dx = m.points[at] - cx, dy = m.points[at + 1] - cy;
            const double r = std::sqrt(dx * dx + dy * dy);
            if (!(r > 0.0)) continue;
            const double d =
                amp * (2.0 * hash01(static_cast<unsigned>(nid) * 2654435761u + seed) -
                       1.0);
            m.points[at] = cx + dx * (r + d) / r;
            m.points[at + 1] = cy + dy * (r + d) / r;
        }
}

struct SolverEnvironment {
    std::string name, value;
    bool present;
    SolverEnvironment(const char* key, const char* setting) : name(key) {
        const char* old = std::getenv(key);
        present = old != nullptr;
        if (old) value = old;
        chudware::test::setOrUnsetEnvironment(key, setting);
    }
    ~SolverEnvironment() {
        chudware::test::setOrUnsetEnvironment(name.c_str(), present ? value.c_str() : nullptr);
    }
};

struct MemoryProbeScope {
    chudware::governor::HostMemoryProbe previous;
    explicit MemoryProbeScope(chudware::governor::HostMemoryProbe probe)
        : previous(chudware::governor::set_host_memory_probe(probe)) {}
    ~MemoryProbeScope() { chudware::governor::set_host_memory_probe(previous); }
};

// Straight-edged ten-node tets on the mesh's own corners, in the solver's edge order.
void to_ten_nodes(Mesh& m) {
    static const int EDGE[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
    std::map<std::pair<int, int>, int> middle;
    std::vector<int> ten;
    for (size_t e = 0; e < m.tets.size() / 4; ++e) {
        ten.insert(ten.end(), m.tets.begin() + e * 4, m.tets.begin() + e * 4 + 4);
        for (const auto& edge : EDGE) {
            const int a = m.tets[e * 4 + edge[0]], b = m.tets[e * 4 + edge[1]];
            const auto [it, added] = middle.try_emplace(
                {std::min(a, b), std::max(a, b)}, static_cast<int>(m.points.size() / 3));
            if (added)
                for (int c = 0; c < 3; ++c)
                    m.points.push_back(0.5 * (m.points[a * 3 + c] + m.points[b * 3 + c]));
            ten.push_back(it->second);
        }
    }
    m.tets = std::move(ten);
}

void compare_linear_fields(const FeaStaticResult& actual, const FeaStaticResult& direct) {
    REQUIRE_MESSAGE(actual.ok, actual.error);
    REQUIRE_MESSAGE(direct.ok, direct.error);
    REQUIRE(actual.displacement.size() == direct.displacement.size());
    double squared_error = 0.0, squared_reference = 0.0;
    for (size_t i = 0; i < direct.displacement.size(); ++i) {
        squared_error += std::pow(actual.displacement[i] - direct.displacement[i], 2);
        squared_reference += direct.displacement[i] * direct.displacement[i];
    }
    CHECK(std::sqrt(squared_error / squared_reference) < 2e-6);
    const auto norm = [](const std::array<double, 3>& v) {
        return std::hypot(v[0], v[1], v[2]);
    };
    const double force_scale = std::max(
        {1.0, norm(direct.applied_force_n), norm(direct.reaction_force_n)});
    const double moment_scale = std::max(
        {1.0, norm(direct.applied_moment_nmm), norm(direct.reaction_moment_nmm)});
    std::array<double, 3> force_error{}, moment_error{}, moment_balance{};
    for (int d = 0; d < 3; ++d) {
        force_error[d] = actual.reaction_force_n[d] - direct.reaction_force_n[d];
        moment_error[d] = actual.reaction_moment_nmm[d] - direct.reaction_moment_nmm[d];
        moment_balance[d] = actual.reaction_moment_nmm[d] + actual.applied_moment_nmm[d];
    }
    // Relative vector accuracy must not become an absolute tolerance on a
    // symmetry-zero component. All components still contribute to each norm.
    CHECK(norm(force_error) / force_scale < 2e-6);
    CHECK(norm(moment_error) / moment_scale < 2e-6);
    CHECK(norm(moment_balance) / moment_scale < 2e-5);
    CHECK(actual.equilibrium_error_pct < 1e-4);
    REQUIRE(actual.element_von_mises.size() == direct.element_von_mises.size());
    for (size_t e = 0; e < direct.element_von_mises.size(); ++e) {
        CHECK(actual.element_von_mises[e] ==
              doctest::Approx(direct.element_von_mises[e]).epsilon(2e-5).scale(1.0));
        CHECK(actual.element_factor_of_safety[e] ==
              doctest::Approx(direct.element_factor_of_safety[e]).epsilon(2e-5).scale(1.0));
    }
    for (const auto& step : actual.iterative.solves) CHECK(step.converged);
    // A step before the last may end at what rounding allows, where a loose part moves far.
    REQUIRE_FALSE(actual.iterative.solves.empty());
    CHECK(actual.iterative.solves.back().relative_residual <= 1e-10);
}

}  // namespace

TEST_CASE("contact: a bolt that comes with the next solve leaves this one as it is and saves the next one its factorization") {
    Mesh m = stacked_boxes(0.05);
    ContactCandidateOptions copt;
    copt.max_gap_mm = 0.5;
    const auto cand = fea_contact_candidates(m.points, m.tets, 4, kE, copt);
    const std::vector<int> base = nodes_at_z(m, 0.0), top = nodes_at_z(m, 20.05);
    const auto solve = [&](double push, double k, double next, const std::shared_ptr<chudware::sim::FeaKeptFactor>& kept,
                           FeaContactReport& report) {
        std::vector<double> forces(m.points.size(), 0.0);
        for (int nid : top) forces[static_cast<std::size_t>(nid) * 3 + 2] = -push / static_cast<double>(top.size());
        chudware::sim::FeaBolt bolt;
        bolt.nodes = {top.front(), top.back(), base.front()};
        for (auto& row : bolt.rows) row.assign(3, {0.0, 0.0, 0.0});
        bolt.rows[0] = {{0.0, 0.0, 0.5}, {0.0, 0.0, 0.5}, {0.0, 0.0, -1.0}};
        bolt.k_axial = k;
        bolt.k_axial_next = next;
        FeaContactOptions options;
        options.tangential_stabilization = 1.0;
        options.kept = kept;
        return fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, base, forces, 4, {}, cand.springs, options, report, {},
                                        {}, {bolt});
    };
    const auto same = [](const FeaStaticResult& a, const FeaStaticResult& b) {
        REQUIRE_MESSAGE(a.ok, a.error);
        REQUIRE_MESSAGE(b.ok, b.error);
        double most = 0.0, off = 0.0;
        for (std::size_t d = 0; d < a.displacement.size(); ++d) {
            most = std::max(most, std::abs(a.displacement[d]));
            off = std::max(off, std::abs(a.displacement[d] - b.displacement[d]));
        }
        CHECK(off <= 1e-9 * most);
        return most;
    };
    const double k = 3e5;
    const auto kept = chudware::sim::make_kept_factor();
    FeaContactReport plain, ahead, fresh, went_on, lifted;
    const double without = same(solve(4000.0, 0.0, 0.0, nullptr, plain), solve(4000.0, 0.0, k, kept, ahead));
    CHECK(plain.converged);
    CHECK(ahead.converged);
    CHECK(ahead.active_pairs == plain.active_pairs);
    const FeaStaticResult next = solve(3000.0, k, 0.0, kept, went_on), alone = solve(3000.0, k, 0.0, nullptr, fresh);
    const double with = same(next, alone);
    CHECK(with < 0.75 * without);  // the bolt carries a share of it
    CHECK_FALSE(ahead.matrix_was_factored);
#ifndef CHUDWARE_WITH_CHOLMOD  // which factors everything anew where that is quicker
    CHECK(went_on.matrix_was_factored);
    CHECK(next.displacement == alone.displacement);  // to the last bit
#endif
    // Another matrix is not taken for the one that was kept.
    const auto other = chudware::sim::make_kept_factor();
    solve(4000.0, 0.0, k, other, ahead);
    FeaContactReport changed;
    same(solve(3000.0, 2 * k, 0.0, other, changed), solve(3000.0, 2 * k, 0.0, nullptr, fresh));
    CHECK_FALSE(changed.matrix_was_factored);
    // A part that only the bolt of the next solve would hold is loose in this one.
    CHECK_FALSE(solve(-4000.0, 0.0, k, other, lifted).ok);
}

TEST_CASE("bolts: a sample of the nodes in the matrix gives the answer of all of them") {
    const Mesh m = stacked_boxes(0.05);
    ContactCandidateOptions copt;
    copt.max_gap_mm = 0.5;
    auto springs = fea_contact_candidates(m.points, m.tets, 4, kE, copt).springs;
    const std::vector<int> base = nodes_at_z(m, 0.0), top = nodes_at_z(m, 20.05);
    REQUIRE(top.size() > 12);
    chudware::sim::FeaBolt whole;
    const auto seat = [&](chudware::sim::BoltRows& to, std::size_t each) {
        std::vector<int> used;
        for (std::size_t i = 0; i < top.size(); i += each) used.push_back(top[i]);
        Eigen::Vector3d middle = Eigen::Vector3d::Zero();
        for (int nid : used) middle += Eigen::Vector3d::Map(&m.points[3 * static_cast<std::size_t>(nid)]) / static_cast<double>(used.size());
        to.nodes = used;
        for (int nid : used) {
            const Eigen::Vector3d r = Eigen::Vector3d::Map(&m.points[3 * static_cast<std::size_t>(nid)]) - middle;
            const double w = 1.0 / static_cast<double>(used.size());
            to.rows[0].push_back({0.0, 0.0, w});
            to.rows[1].push_back({w, 0.0, 0.0});
            to.rows[2].push_back({0.0, w, 0.0});
            to.rows[3].push_back({0.0, 0.0, 0.02 * w * r.y()});
            to.rows[4].push_back({0.0, 0.0, -0.02 * w * r.x()});
            to.rows[5].push_back({-0.01 * w * r.y(), 0.01 * w * r.x(), 0.0});
        }
        to.nodes.push_back(base.front());  // the other end
        for (std::size_t r = 0; r < 6; ++r)
            to.rows[r].push_back({r == 1 ? -1.0 : 0.0, r == 2 ? -1.0 : 0.0, r == 0 ? -1.0 : 0.0});
    };
    seat(whole, 1);
    whole.k_axial = 3e5;
    whole.k_side = 1e5;
    whole.k_bend = 3e6;
    whole.k_twist = 1e6;
    chudware::sim::FeaBolt sampled = whole, coarse = whole;
    seat(sampled.few, 3);
    static_cast<chudware::sim::BoltRows&>(coarse) = chudware::sim::BoltRows(sampled.few);
    std::vector<double> forces(m.points.size(), 0.0);
    for (int nid : top) {
        forces[static_cast<std::size_t>(nid) * 3] = 900.0 / static_cast<double>(top.size());
        forces[static_cast<std::size_t>(nid) * 3 + 2] = -40000.0 / static_cast<double>(top.size());
    }
    const auto solve = [&](chudware::sim::FeaBolt bolt, double next = 0.0) {
        FeaContactReport report;
        FeaContactOptions options;
        options.tangential_stabilization = 1.0;
        bolt.k_axial_next = next;
        const FeaStaticResult out = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, base, forces, 4, {}, springs, options, report, {}, {}, {bolt});
        REQUIRE_MESSAGE(out.ok, out.error);
        CHECK(report.converged);
        CHECK(report.active_pairs > 0);
        CHECK(out.equilibrium_error_pct < 1e-4);
        return out.displacement;
    };
    const auto off = [](const std::vector<double>& a, const std::vector<double>& b) {
        const Eigen::Map<const Eigen::VectorXd> x(a.data(), static_cast<Eigen::Index>(a.size())), y(b.data(), static_cast<Eigen::Index>(b.size()));
        return (x - y).lpNorm<Eigen::Infinity>() / y.lpNorm<Eigen::Infinity>();
    };
    const auto exact = solve(whole);
    CHECK(off(solve(coarse), exact) > 1e-3);  // the sample alone is another answer
    CHECK(off(solve(sampled), exact) < 1e-8);
    CHECK(off(solve(sampled, 2e5), exact) < 1e-8);
    {
        const chudware::sim::FeaIterativeSolverScope scope;
        CHECK(off(solve(sampled), exact) < 1e-7);
    }
    for (auto& s : springs) s.friction = 0.2;
    CHECK(off(solve(sampled), solve(whole)) < 1e-6);
}

// ── (a) The gap closes and the load reaches the support ─────────────────────────
TEST_CASE("contact: stacked boxes with a 0.05 mm gap close and carry the load") {
    const double gap = 0.05;
    Mesh m = stacked_boxes(gap);
    ContactCandidateOptions copt;
    copt.max_gap_mm = 0.5;
    auto cand = fea_contact_candidates(m.points, m.tets, 4, kE, copt);
    REQUIRE(cand.error.empty());
    CHECK(cand.n_components == 2);
    REQUIRE_FALSE(cand.springs.empty());
    // Every candidate sits on the interface, faces along z, and its initial gap is the
    // real 0.05 mm air gap — the pairing came from the mesh boundary, not from the CAD.
    for (const auto& s : cand.springs) {
        CHECK(std::abs(s.normal[2]) == doctest::Approx(1.0).epsilon(1e-9));
        CHECK(s.gap0_mm == doctest::Approx(gap).epsilon(1e-6));
        CHECK(s.area_mm2 > 0.0);
    }
    // A CONFORMAL interface is resolved however coarse the elements are next to the
    // gap: h/gap is 133 here and the resolution guard still passes it, because all
    // 16 pairs sit in the closing zone and seat together. That AND is deliberate —
    // refusing on the ratio alone would reject this study, whose reaction, contact
    // resultant and patch pressure are all verified below.
    const chudware::sim::ContactResolution flat =
        chudware::sim::fea_contact_resolution(cand);
    CHECK(flat.ratio > chudware::sim::kContactMaxHOverGap);
    CHECK(flat.seatable_pairs == flat.candidate_pairs);
    CHECK(flat.resolved);

    const int n_nodes = static_cast<int>(m.points.size() / 3);
    std::vector<double> forces(static_cast<std::size_t>(n_nodes) * 3, 0.0);
    const std::vector<int> base = nodes_at_z(m, 0.0);
    const std::vector<int> top = nodes_at_z(m, 20.0 + gap);
    REQUIRE_FALSE(base.empty());
    REQUIRE_FALSE(top.empty());
    const double F = 4000.0;  // N pressing DOWN on the upper box
    for (int nid : top) forces[static_cast<std::size_t>(nid) * 3 + 2] = -F / top.size();

    FeaContactReport report;
    FeaStaticResult r = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, base,
                                                 forces, 4, {}, cand.springs,
                                                 FeaContactOptions{}, report);
    REQUIRE(r.ok);
    CHECK(report.converged);
    CHECK(report.contact_iterations >= 1);
    CHECK(report.active_pairs > 0);
    CHECK(report.candidate_pairs == static_cast<int>(cand.springs.size()));
    REQUIRE(report.groups.size() == 1);

    // The whole load crosses the closed contact into the fixed base.
    CHECK(r.reaction_force_n[2] == doctest::Approx(F).epsilon(0.01));
    CHECK(r.equilibrium_error_pct < 1.0);
    CHECK(report.groups[0].contact_force_n == doctest::Approx(F).epsilon(0.05));
    // Group orientation is canonical: component 0 (the lower box) pushes component 1
    // (the upper box) away from itself, i.e. UP in +z.
    CHECK(report.groups[0].force_n[2] > 0.0);
    CHECK(report.groups[0].max_contact_pressure_mpa > 0.0);
    // The stabilizer must not be carrying the load — this is a frictionless answer.
    CHECK(report.tangential_force_fraction < 0.01);

    // Travel of the upper box = the gap it closes + the elastic compression of both
    // boxes (F*L/(A*E) each) + the penalty indentation (k is E*h, so ~1e-3 mm here).
    const double A = 20.0 * 20.0, L = 10.0;
    const double squash = 2.0 * F * L / (A * kE);
    CHECK(r.max_disp_mm == doctest::Approx(gap + squash).epsilon(0.15));
    CHECK(r.max_disp_mm > gap);  // it really closed the gap
    std::printf("(a) iters=%d active=%d/%d Rz=%.2f N contact=%.2f N pmax=%.3f MPa "
                "disp=%.5f mm (gap+squash=%.5f)\n",
                report.contact_iterations, report.active_pairs, report.candidate_pairs,
                r.reaction_force_n[2], report.groups[0].contact_force_n,
                report.groups[0].max_contact_pressure_mpa, r.max_disp_mm, gap + squash);
}

// ── An arm over a stop that it does not reach ──
TEST_CASE("contact: a load too small to close the gap is the answer without contact") {
    const double gap = 0.1, L = 120.0;
    Mesh m;
    add_box(m, 24, 2, 2, 0.0, 0.0, 0.0, L, 20.0, 10.0);
    add_box(m, 2, 2, 2, 55.0, 0.0, -20.0 - gap, 10.0, 20.0, 20.0);
    ContactCandidateOptions copt;
    copt.max_gap_mm = 0.5;
    const auto cand = fea_contact_candidates(m.points, m.tets, 4, kE, copt);
    REQUIRE(cand.error.empty());
    std::vector<int> held = nodes_at_z(m, -20.0 - gap), end;
    for (int i = 0; i < static_cast<int>(m.points.size() / 3); ++i) {
        if (m.points[3 * static_cast<std::size_t>(i)] < 1e-9) held.push_back(i);
        if (m.points[3 * static_cast<std::size_t>(i)] > L - 1e-9) end.push_back(i);
    }
    FeaContactOptions options;
    options.seat_tolerance_mm = 1.0;  // the search starts with every pair touching, as on a coarse mesh
    // About 185 N at the end would close it. A step that is rounding alone used to count as one that was cut short.
    for (int part = 1; part <= 40; ++part) {
        CAPTURE(part);
        std::vector<double> forces(m.points.size(), 0.0);
        for (int node : end) forces[static_cast<std::size_t>(node) * 3 + 2] = -3.0 * part / static_cast<double>(end.size());
        FeaContactReport report;
        const FeaStaticResult r = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, held, forces, 4, {},
                                                           cand.springs, options, report);
        REQUIRE_MESSAGE(r.ok, r.error);
        const FeaStaticResult alone =
            chudware::sim::fea_static_solve(m.points, m.tets, kE, kNu, kYield, held, forces, 4);
        CHECK(report.converged);
        CHECK(report.active_pairs == 0);
        CHECK(report.contact_iterations < 20);
        CHECK(r.max_disp_mm == doctest::Approx(alone.max_disp_mm).epsilon(1e-6));
    }
}

// ── (b) Reverse the load: the contact separates, so there is no static solution ──
TEST_CASE("contact: a load that lifts the part off is refused, not solved") {
    const double gap = 0.05;
    Mesh m = stacked_boxes(gap);
    ContactCandidateOptions copt;
    copt.max_gap_mm = 0.5;
    auto cand = fea_contact_candidates(m.points, m.tets, 4, kE, copt);
    REQUIRE(cand.error.empty());
    REQUIRE_FALSE(cand.springs.empty());

    const int n_nodes = static_cast<int>(m.points.size() / 3);
    std::vector<double> forces(static_cast<std::size_t>(n_nodes) * 3, 0.0);
    const std::vector<int> base = nodes_at_z(m, 0.0);
    const std::vector<int> top = nodes_at_z(m, 20.0 + gap);
    const double F = 4000.0;  // N pulling UP on the upper box
    for (int nid : top) forces[static_cast<std::size_t>(nid) * 3 + 2] = F / top.size();

    FeaContactReport report;
    FeaStaticResult r = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, base,
                                                 forces, 4, {}, cand.springs,
                                                 FeaContactOptions{}, report);
    CHECK_FALSE(r.ok);
    CHECK(r.error.find("contact separated") != std::string::npos);
    // The refusal still reports the state it refused on: every pair released.
    CHECK(report.candidate_pairs == static_cast<int>(cand.springs.size()));
    CHECK(report.active_pairs == 0);
    CHECK(report.contact_iterations >= 2);  // one solve to discover the tension
    // No fabricated field came back with the refusal.
    CHECK(r.max_disp_mm == 0.0);
    // Nothing stops the block, so the exact step is a whole one. Rounding makes it a little less for some loads.
    for (int pull = 1; pull <= 40; ++pull) {
        CAPTURE(pull);
        std::vector<double> other = forces;
        for (double& f : other) f *= 0.07 * pull;
        const FeaStaticResult s = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, base, other, 4, {},
                                                           cand.springs, FeaContactOptions{}, report);
        CHECK(s.error.find("contact separated") != std::string::npos);
        CHECK(report.contact_iterations < 15);
    }
    std::printf("(b) refused after %d iteration(s): %s\n", report.contact_iterations,
                r.error.c_str());
}

TEST_CASE("contact: mixed three-body interfaces keep the press fit bonded and the pin unilateral") {
    // A structured section through the plate / bushing / pin load path. The
    // zero-gap press-fit section is bilateral; the running seat is 0.05 mm away.
    // The live STEP test covers the actual cylindrical geometry and materials.
    Mesh m;
    add_box(m, 3, 3, 2, 0, 0, 0, 20, 20, 10);
    add_box(m, 3, 3, 2, 0, 0, 10, 20, 20, 10);
    add_box(m, 3, 3, 2, 0, 0, 20.05, 20, 20, 10);
    ContactCandidateOptions opts;
    opts.max_gap_mm = 0.1;
    opts.bonded_pairs = {{1, 2}};
    opts.contact_pairs = {{2, 3}};
    opts.default_interface = chudware::sim::InterfaceKind::Free;
    auto candidates = fea_contact_candidates(m.points, m.tets, 4, kE, opts);
    REQUIRE(candidates.error.empty());
    double glued = 0.0;
    for (const auto& s : candidates.bonded) glued += s.area_mm2;
    CHECK(glued == doctest::Approx(400.0));
    CHECK(candidates.candidate_area_mm2 == doctest::Approx(400.0));  // the pin's whole face, once
    for (const auto& s : candidates.springs) CHECK(s.at.value()[2] >= 20.0);
    CHECK(candidates.min_gap0_mm == doctest::Approx(0.05));
    CHECK(chudware::sim::fea_contact_resolution(candidates).resolved);

    // Load only the sleeve in tension, with the pin independently restrained:
    // none of the unilateral springs can be mistaken for the tensile tie.
    auto fixed = nodes_at_z(m, 0);
    for (size_t i = 0; i < candidates.component.size(); ++i)
        if (candidates.component[i] == 2) fixed.push_back(static_cast<int>(i));
    std::vector<double> force(m.points.size(), 0);
    const auto sleeve_top = nodes_at_z(m, 20);
    for (int i : sleeve_top) force[i * 3 + 2] = 4000.0 / sleeve_top.size();
    auto tension = chudware::sim::fea_static_solve(
        m.points, m.tets, kE, kNu, kYield, fixed, force, 4, candidates.bond_springs);
    REQUIRE(tension.ok);
    CHECK(tension.reaction_force_n[2] == doctest::Approx(-4000).epsilon(0.01));
    double tensile_tie_force = 0;
    for (const auto& s : candidates.bonded) tensile_tie_force += s.force_on_a(tension.displacement)[2];
    CHECK(tensile_tie_force == doctest::Approx(4000).epsilon(0.01));
    CHECK(tension.max_disp_mm < 0.01);

#ifdef CHUDWARE_WITH_POLYMESH
    using nlohmann::json;
    auto faces = [&](double z) {
        json samples = json::array();
        for (int i : nodes_at_z(m, z))
            samples.push_back({m.points[i * 3], m.points[i * 3 + 1], m.points[i * 3 + 2]});
        return json{{"points", samples}, {"tol_mm", 0.001}};
    };
    json study{{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 4},
        {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", kYield}}},
        {"fixtures", json::array({faces(0)})},
        {"loads", json::array({json{{"faces", faces(30.05)}, {"type", "force"},
                                    {"vector", {0, 0, -4000}}}})},
        {"contact", {{"max_gap_mm", 0.1}, {"penalty_scale", 0.5}, {"max_iterations", 50},
                     {"mu", 0.3}}},
        {"interfaces", {{"bonded", {{1, 2}}}, {"contact", {{2, 3}}}, {"default", "free"}}}};
    auto packet = chudware::sim::fea_run_static(study);
    INFO(packet.dump());
    REQUIRE(packet["ok"] == true);
    CHECK(packet["contact"]["interfaces"]["bonded"][0]["area_mm2"] == doctest::Approx(400.0));
    CHECK(packet["contact"]["interfaces"]["contact"][0]["area_mm2"] == doctest::Approx(400.0));
    CHECK(packet["contact"]["interfaces"]["bonded"][0]["a"] == 1);
    CHECK(packet["contact"]["interfaces"]["contact"][0]["b"] == 3);
    CHECK(packet["contact"]["penalty_scale"] == 0.5);
    // The setting is called friction, so this one is reported as not used.
    CHECK(packet["solver_notes"].dump().find("study.contact.mu was NOT used") != std::string::npos);
    CHECK_FALSE(packet["contact"].contains("friction"));
    CHECK(packet["contact"]["load_path"]["fraction"].get<double>() > 0.95);
    CHECK(packet["contact"]["edge_force_fraction"].get<double>() < 0.75);  // a flat seat
    CHECK_FALSE(packet["summary"].contains("peak_stress_converges"));
    study["loads"][0]["vector"] = {0, 0, 4000};
    auto lifted = chudware::sim::fea_run_static(study);
    REQUIRE(lifted["ok"] == false);
    const auto& separation = lifted["contact"]["load_path_refusal"];
    CHECK(separation["criterion"] == "normal_cone_excludes_load");
    CHECK(separation["normal_range"]["min"][2].get<double>() > 0.0);
    CHECK(separation["load_direction"][2] == 1.0);
    CHECK_FALSE(lifted.contains("summary"));

    study["interfaces"]["contact"] = {{2, 1}};
    auto conflict = chudware::sim::fea_run_static(study);
    CHECK(conflict["ok"] == false);
    CHECK(conflict["error"].get<std::string>().find("[1,2]") != std::string::npos);
    study["interfaces"]["contact"] = {{2, 9}};
    auto unknown = chudware::sim::fea_run_static(study);
    CHECK(unknown["ok"] == false);
    CHECK(unknown["error"].get<std::string>().find("ordinal 9") != std::string::npos);
    study["interfaces"]["contact"] = {{1, 3}};
    auto unmatched = chudware::sim::fea_run_static(study);
    CHECK(unmatched["ok"] == false);
    CHECK(unmatched["contact"]["interfaces"]["unmatched"][0]["a"] == 1);
    CHECK(unmatched["contact"]["interfaces"]["unmatched"][0]["b"] == 3);
#endif
}

TEST_CASE("a declared joint between bodies that do not meet is not passed over") {
    // Two held plates 3 mm apart, and a load on the upper one. Without the joint it solves all the same.
    Mesh m;
    add_box(m, 6, 4, 2, 0, 0, 0, 60, 40, 10);
    add_box(m, 6, 4, 2, 0, 0, 13, 60, 40, 10);
    nlohmann::json held = nlohmann::json::array(), loaded = nlohmann::json::array();
    for (std::size_t i = 0; i < m.points.size(); i += 3) {
        const nlohmann::json p = {m.points[i], m.points[i + 1], m.points[i + 2]};
        if (m.points[i] < 1e-6) held.push_back(p);
        if (m.points[i] > 60 - 1e-6 && m.points[i + 2] > 12) loaded.push_back(p);
    }
    const auto run = [&](const char* kind, double max_gap) {
        return chudware::sim::fea_run_static(
            {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 4},
             {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", kYield}}},
             {"fixtures", nlohmann::json::array({{{"points", held}, {"tol_mm", 0.001}}})},
             {"loads", nlohmann::json::array({{{"faces", {{"points", loaded}, {"tol_mm", 0.001}}}, {"type", "force"},
                                               {"vector", {0, 0, -500}}}})},
             {"contact", {{"max_gap_mm", max_gap}}},
             {"interfaces", {{kind, {{2, 1}}}, {"default", "free"}}}});
    };
    const auto bonded = run("bonded", 0.05);
    CHECK(bonded["ok"] == false);
    CHECK(bonded["error"].get<std::string>().find("bodies 1 and 2") != std::string::npos);
    CHECK(bonded["contact"]["interfaces"]["unmatched"][0]["type"] == "bonded");
    const auto apart = run("contact", 0.05);
    INFO(apart.value("error", std::string()));
    REQUIRE(apart["ok"] == true);
    CHECK(apart["warnings"].dump().find("contact_pair_apart") != std::string::npos);
    // Within reach of the bond the plates share the load.
    const auto joined = run("bonded", 3.5);
    INFO(joined.value("error", std::string()));
    REQUIRE(joined["ok"] == true);
    CHECK(joined["contact"]["interfaces"]["unmatched"].empty());
    CHECK(joined["summary"]["max_disp_mm"].get<double>() < 0.6 * apart["summary"]["max_disp_mm"].get<double>());
}

TEST_CASE("bonded faces with different meshes pass on moments as well as forces") {
    // An off-centre pull on a bonded stack, against the same bar in one piece.
    const auto pull = [](const Mesh& m, double& tilt,
                         const std::vector<chudware::sim::BondSpring>& bonds) {
        std::vector<double> force(m.points.size(), 0);
        int corner = -1, opposite = -1;
        for (int i : nodes_at_z(m, 80)) {
            const double x = m.points[i * 3], y = m.points[i * 3 + 1];
            if (x > 9.99 && y > 9.99) corner = i;
            if (x < 0.01 && y < 0.01) opposite = i;
        }
        force[corner * 3] = 30;
        force[corner * 3 + 2] = 100;
        auto r = chudware::sim::fea_static_solve(m.points, m.tets, kE, kNu, kYield,
                                                 nodes_at_z(m, 0), force, 4, bonds);
        REQUIRE_MESSAGE(r.ok, r.error);
        tilt = r.displacement[opposite * 3];
        return r;
    };
    Mesh whole;
    add_box(whole, 4, 4, 16, 0, 0, 0, 10, 10, 80);
    double expected = 0, tilt = 0;
    CHECK(pull(whole, expected, {}).moment_error_pct < 1e-4);

    Mesh m;
    add_box(m, 4, 4, 8, 0, 0, 0, 10, 10, 40);
    add_box(m, 3, 5, 8, 0, 0, 40, 10, 10, 40);
    ContactCandidateOptions options;
    options.max_gap_mm = 0.1;
    options.bonded_pairs = {{1, 2}};
    const auto joint = fea_contact_candidates(m.points, m.tets, 4, kE, options);
    REQUIRE(joint.error.empty());
    const auto bonded = pull(m, tilt, joint.bond_springs);
    CHECK(bonded.moment_error_pct < 1e-4);
    CHECK(tilt == doctest::Approx(expected).epsilon(0.05));
}

TEST_CASE("touching faces with different meshes pass on moments as well as forces") {
    Mesh m;
    add_box(m, 4, 4, 4, 0, 0, 0, 10, 10, 20);
    add_box(m, 3, 5, 4, 0, 0, 20, 10, 10, 20);
    ContactCandidateOptions options;
    options.max_gap_mm = 0.1;
    auto joint = fea_contact_candidates(m.points, m.tets, 4, kE, options);
    REQUIRE(joint.error.empty());
    REQUIRE_FALSE(joint.springs.empty());
    for (const auto& s : joint.springs) {
        double sum = 0;
        for (const auto& [node, weight] : s.opening) sum += weight;
        CHECK(sum == doctest::Approx(0.0).epsilon(1e-9));
    }
    // An off-centre push that keeps the whole seat pressed.
    std::vector<double> force(m.points.size(), 0);
    for (int i : nodes_at_z(m, 40))
        force[i * 3 + 2] = m.points[i * 3] > 5 ? -30 : -10;
    const auto push = [&] {
        chudware::sim::FeaContactReport report;
        auto r = chudware::sim::fea_static_solve_contact(
            m.points, m.tets, kE, kNu, kYield, nodes_at_z(m, 0), force, 4, {}, joint.springs,
            chudware::sim::FeaContactOptions{}, report);
        REQUIRE_MESSAGE(r.ok, r.error);
        CHECK(report.converged);
        CHECK(r.equilibrium_error_pct < 1e-4);
        return r.moment_error_pct;
    };
    CHECK(push() < 1e-4);
    // Node on nearest node, the seat swallows part of the moment.
    for (auto& s : joint.springs) s.opening.clear();
    CHECK(push() > 1.0);
}

TEST_CASE("a bond tie does not resist rigid motion, on curved tet10 edges too") {
    std::vector<double> points{0, 0, 0, 10, 0, 0, 0, 10, 0, 0, 0, 10};
    const int edges[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
    for (int e = 0; e < 6; ++e)
        for (int c = 0; c < 3; ++c)
            points.push_back(0.5 * (points[edges[e][0] * 3 + c] + points[edges[e][1] * 3 + c]) +
                             0.3 * hash01(static_cast<unsigned>(e * 3 + c)));
    // Beside the element, and too far outside it for the element's own weights.
    double depth = -0.2;
    SUBCASE("near") {}
    SUBCASE("far") { depth = -40.0; }
    points.insert(points.end(), {2.0, 3.0, depth});
    const std::vector<int> element{0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    std::vector<chudware::sim::BondSpring> springs;
    chudware::sim::BondTies(points, element, 10).add(10, 0, 1000.0, springs);
    REQUIRE(springs.size() > 1);
    double turned = 0, moved = 0;
    for (const auto& s : springs) {
        // Rotation about z, and a shift of the tied node alone.
        const double du = points[s.b * 3 + 1] - points[s.a * 3 + 1];
        turned += s.k[0] * du * du;
        if (s.a == 10 || s.b == 10) moved += s.k[0];
    }
    CHECK(std::abs(turned) < 1e-6);
    CHECK(moved == doctest::Approx(1000.0));
}

TEST_CASE("contact: concentric plate bushing pin keeps both declared interfaces") {
    Mesh m;
    // Annular plate around a pressed-in sleeve, with the pin's 0.05 mm
    // running clearance. Hollow pin core avoids degenerate axis tetrahedra.
    add_tube(m, 2, 48, 3, 8, 12, 0, 6, 0, 0);
    add_tube(m, 2, 48, 3, 5.05, 8, 0, 6, 0, 0);
    add_tube(m, 2, 48, 3, 1, 5, 0, 6, 0, 0);
    ContactCandidateOptions options;
    options.max_gap_mm = 0.1;
    options.bonded_pairs = {{1, 2}};
    options.contact_pairs = {{2, 3}};
    auto candidates = fea_contact_candidates(m.points, m.tets, 4, kE, options);
    REQUIRE(candidates.error.empty());
    REQUIRE_FALSE(candidates.bonded.empty());
    REQUIRE_FALSE(candidates.springs.empty());
    for (const auto& s : candidates.bonded) {
        CHECK(candidates.component[s.a] == 0);
        CHECK(candidates.component[s.b] == 1);
    }
    for (const auto& s : candidates.springs) {
        CHECK(candidates.component[s.a] == 1);
        CHECK(candidates.component[s.b] == 2);
        CHECK(s.gap0_mm == doctest::Approx(0.05).epsilon(0.01));
    }
    std::vector<int> fixed;
    std::vector<double> forces(m.points.size(), 0);
    int pin_nodes = 0;
    for (int c : candidates.component) if (c == 2) ++pin_nodes;
    for (size_t i = 0; i < candidates.component.size(); ++i) {
        if (candidates.component[i] == 0 &&
            std::hypot(m.points[i * 3], m.points[i * 3 + 1]) > 11.99)
            fixed.push_back(static_cast<int>(i));
        if (candidates.component[i] == 2) forces[i * 3 + 1] = -4000.0 / pin_nodes;
    }
    FeaContactOptions solver_options;
    solver_options.max_iterations = 100;
    FeaContactReport report;
    auto solved = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield,
        fixed, forces, 4, candidates.bond_springs, candidates.springs, solver_options, report);
    INFO(solved.error);
    REQUIRE(solved.ok);
    REQUIRE(report.converged);
    CHECK(report.active_pairs > 6);
    CHECK(solved.reaction_force_n[1] == doctest::Approx(4000).epsilon(0.01));
    CHECK(report.groups[0].force_n[1] == doctest::Approx(4000).epsilon(0.02));
    std::printf("mixed concentric: %zu bonds, %d/%d active contacts, %d iterations, Ry=%.3f N\n",
        candidates.bonded.size(), report.active_pairs, report.candidate_pairs,
        report.contact_iterations, solved.reaction_force_n[1]);
}

// ── (c) Pin in a clearance bore, loaded transversely: one-sided contact ─────────
TEST_CASE("contact: a pin in a 0.1 mm clearance bore touches on one side only") {
    // Pin: tube r 3..5 mm. Bore: tube r 5.1..9 mm. Radial clearance 0.1 mm.
    const double clearance = 0.1;
    Mesh m;
    add_tube(m, 2, 16, 2, 3.0, 5.0, 0.0, 10.0, 0.0, 0.0);                    // pin
    add_tube(m, 2, 16, 2, 5.0 + clearance, 9.0, 0.0, 10.0, 0.0, 0.0);        // bore
    ContactCandidateOptions copt;
    copt.max_gap_mm = 0.4;
    auto cand = fea_contact_candidates(m.points, m.tets, 4, kE, copt);
    REQUIRE(cand.error.empty());
    CHECK(cand.n_components == 2);
    REQUIRE_FALSE(cand.springs.empty());

    const int n_nodes = static_cast<int>(m.points.size() / 3);
    std::vector<double> forces(static_cast<std::size_t>(n_nodes) * 3, 0.0);
    // Fixture: the bore's outer cylinder (r == 9).
    std::vector<int> fixed;
    std::vector<int> pin_nodes;
    for (int i = 0; i < n_nodes; ++i) {
        const double x = m.points[static_cast<std::size_t>(i) * 3];
        const double y = m.points[static_cast<std::size_t>(i) * 3 + 1];
        const double r = std::sqrt(x * x + y * y);
        if (std::abs(r - 9.0) < 1e-6) fixed.push_back(i);
        if (r < 5.0 + 0.5 * clearance) pin_nodes.push_back(i);
    }
    REQUIRE_FALSE(fixed.empty());
    REQUIRE_FALSE(pin_nodes.empty());
    const double F = 1500.0;  // N pushing the pin in +x
    for (int nid : pin_nodes)
        forces[static_cast<std::size_t>(nid) * 3] = F / pin_nodes.size();

    FeaContactReport report;
    FeaStaticResult r = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, fixed,
                                                 forces, 4, {}, cand.springs,
                                                 FeaContactOptions{}, report);
    REQUIRE(r.ok);
    CHECK(report.converged);
    CHECK(report.active_pairs > 0);
    // One-sided: the pin cannot be pressed against the whole bore at once.
    CHECK(report.active_pairs < report.candidate_pairs);
    REQUIRE(report.groups.size() == 1);
    // The bore reacts the applied load.
    CHECK(r.reaction_force_n[0] == doctest::Approx(-F).epsilon(0.01));
    CHECK(r.equilibrium_error_pct < 1.0);
    // Which side carries it: the resultant the pin presses into the bore is +x, so the
    // active arc is the +x side of the bore.
    const double fx = report.groups[0].force_n[0];
    CHECK(fx == doctest::Approx(F).epsilon(0.1));
    CHECK(std::abs(report.groups[0].force_n[1]) < 0.2 * std::abs(fx));

    // Every active pair really is on the loaded side; no pair on the far side carries load.
    int active_plus_x = 0, active_minus_x = 0;
    for (const auto& s : cand.springs) {
        if (s.gap0_mm + opening_along_normal(s, r.displacement) >= 0.0) continue;  // separated
        (s.normal[0] > 0.0 ? active_plus_x : active_minus_x)++;
    }
    CHECK(active_plus_x > 0);
    CHECK(active_minus_x == 0);
    std::printf("(c) iters=%d active=%d/%d (+x %d, -x %d) Rx=%.2f N contact=(%.1f, %.1f, "
                "%.1f) N pmax=%.3f MPa\n",
                report.contact_iterations, report.active_pairs, report.candidate_pairs,
                active_plus_x, active_minus_x, r.reaction_force_n[0],
                report.groups[0].force_n[0], report.groups[0].force_n[1],
                report.groups[0].force_n[2],
                report.groups[0].max_contact_pressure_mpa);
}

// ── (d) A coarse interface funnels the load, and the study is REFUSED ───────────
// The live defect this guard exists for: the FRAME-PEDAL-BRAKE keyway (0.350 mm
// measured clearance) was auto-coarsened to h = 2.91 mm at the interface — 8x the
// clearance — and its contact study CONVERGED with 1 of 848 candidate pairs
// active, 2902 N through that one node pair, and 13,543 MPa of reported "contact
// pressure". Equilibrium error 0.0%, plausibility ok: every other gate in the
// packet is about the SOLVE, and this defect is in the discretization.
//
// Here the same failure is reproduced with a 4 x 4 mm seat and one element across
// it, on elements larger than the seat.
TEST_CASE("contact: a coarse interface that funnels the load is refused") {
    const double gap = 0.35, pad = 4.0;
    Mesh m = seated_pad(/*plate_n=*/3, /*pad_n=*/1, gap, pad);
    ContactCandidateOptions copt;
    copt.max_gap_mm = 0.5;
    auto cand = fea_contact_candidates(m.points, m.tets, 4, kE, copt);
    REQUIRE(cand.error.empty());
    REQUIRE_FALSE(cand.springs.empty());
    // The candidate set measures its OWN interface: element size at the pairs, the
    // closest approach, and how many pairs can seat.
    CHECK(cand.min_gap0_mm == doctest::Approx(gap).epsilon(1e-6));
    CHECK(cand.interface_h_mm > 4.0);

    const chudware::sim::ContactResolution res =
        chudware::sim::fea_contact_resolution(cand);
    CHECK_FALSE(res.resolved);
    CHECK(res.gap_mm == doctest::Approx(gap).epsilon(1e-6));
    CHECK(res.ratio > chudware::sim::kContactMaxHOverGap);
    CHECK(res.seatable_nodes < chudware::sim::kContactMinNodes);
    // The refusal names the size that resolves it, and it is a LOCAL size: four
    // elements across the clearance, not four across the part.
    CHECK(res.required_interface_size_mm > 0.0);
    CHECK(res.required_interface_size_mm <= 4.0 * gap + 1e-9);
    CHECK(res.reason.find("interface_size_mm") != std::string::npos);

    // The solve converges and balances, but on too few pairs to trust its pressure.
    const int n_nodes = static_cast<int>(m.points.size() / 3);
    std::vector<double> forces(static_cast<std::size_t>(n_nodes) * 3, 0.0);
    const std::vector<int> base = nodes_at_z(m, 0.0);
    const std::vector<int> top = nodes_at_z(m, 18.0 + gap);
    REQUIRE_FALSE(base.empty());
    REQUIRE_FALSE(top.empty());
    const double F = 4000.0;
    for (int nid : top) forces[static_cast<std::size_t>(nid) * 3 + 2] = -F / top.size();
    FeaContactReport report;
    FeaStaticResult r = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, base,
                                                 forces, 4, {}, cand.springs,
                                                 FeaContactOptions{}, report);
    REQUIRE(r.ok);
    CHECK(report.converged);
    CHECK(r.equilibrium_error_pct < 1.0);
    REQUIRE(report.groups.size() == 1);
    const chudware::sim::FeaContactGroup& g = report.groups[0];
    CHECK(g.contact_force_n == doctest::Approx(F).epsilon(0.05));
    CHECK(report.active_nodes < chudware::sim::kContactMinNodes);
    // No point of the plate's large faces lies under the pad, so their share of its area is missed.
    CHECK(g.contact_area_mm2 <= pad * pad);
    CHECK(g.contact_area_mm2 > 0.6 * pad * pad);
    const double mean_pressure = g.contact_force_n / g.contact_area_mm2;

    // The a-posteriori clause refuses on the active set alone, so a geometry whose
    // funnel only shows up after the solve is caught too.
    chudware::sim::ContactResolution solved = res;
    solved.resolved = true;
    solved.reason.clear();
    chudware::sim::fea_contact_resolution_after_solve(solved, report.active_nodes,
                                                      g.contact_force_n,
                                                      g.contact_area_mm2);
    CHECK_FALSE(solved.resolved);
    CHECK_FALSE(solved.pressure_reliable);
    CHECK(solved.reason.find("surface node") != std::string::npos);
    std::printf("(d) h_iface=%.3f gap=%.3f ratio=%.1f seatable=%d/%d -> REFUSED "
                "(needs %.3f mm); solve: converged=%d active=%d/%d %.1f N over "
                "%.2f mm^2 = %.2f MPa where the seat carries %.2f MPa, equil=%.4f%%\n",
                res.h_interface_mm, res.gap_mm, res.ratio, res.seatable_pairs,
                res.candidate_pairs, res.required_interface_size_mm,
                report.converged ? 1 : 0, report.active_pairs, report.candidate_pairs,
                g.contact_force_n, g.contact_area_mm2, mean_pressure,
                F / (pad * pad), r.equilibrium_error_pct);
}

// ── (e) The same seat with interface_size_mm set resolves ───────────────────────
// Same geometry, same clearance, same load — only the element size AT the
// interface changed, which is what contact.interface_size_mm buys (local
// refinement of the candidate faces, so the part is not meshed this fine).
TEST_CASE("contact: interface_size_mm resolves the same seat into a real patch") {
    const double gap = 0.35, pad = 4.0;
    Mesh m = seated_pad(/*plate_n=*/20, /*pad_n=*/8, gap, pad);  // 0.5-1.0 mm seat
    ContactCandidateOptions copt;
    copt.max_gap_mm = 0.5;
    auto cand = fea_contact_candidates(m.points, m.tets, 4, kE, copt);
    REQUIRE(cand.error.empty());
    REQUIRE_FALSE(cand.springs.empty());
    CHECK(cand.interface_h_mm < 2.0);

    const chudware::sim::ContactResolution res =
        chudware::sim::fea_contact_resolution(cand);
    CHECK(res.resolved);
    CHECK(res.reason.empty());
    CHECK(res.seatable_nodes >= chudware::sim::kContactMinNodes);

    const int n_nodes = static_cast<int>(m.points.size() / 3);
    std::vector<double> forces(static_cast<std::size_t>(n_nodes) * 3, 0.0);
    const std::vector<int> base = nodes_at_z(m, 0.0);
    const std::vector<int> top = nodes_at_z(m, 18.0 + gap);
    REQUIRE_FALSE(base.empty());
    REQUIRE_FALSE(top.empty());
    const double F = 4000.0;
    for (int nid : top) forces[static_cast<std::size_t>(nid) * 3 + 2] = -F / top.size();
    FeaContactReport report;
    FeaStaticResult r = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, base,
                                                 forces, 4, {}, cand.springs,
                                                 FeaContactOptions{}, report);
    REQUIRE(r.ok);
    CHECK(report.converged);
    CHECK(r.equilibrium_error_pct < 1.0);
    REQUIRE(report.groups.size() == 1);
    const chudware::sim::FeaContactGroup& g = report.groups[0];
    // A patch, not a funnel — and the load still crosses in full: a resolved
    // contact is not a softer one.
    CHECK(report.active_nodes >= chudware::sim::kContactMinNodes);
    CHECK(r.reaction_force_n[2] == doctest::Approx(F).epsilon(0.02));
    CHECK(g.contact_force_n == doctest::Approx(F).epsilon(0.05));

    // The patch cannot exceed the pad's own face (a few of its nodes may stay open), and
    // the solver's number agrees with the active set the displacement field implies.
    CHECK(g.contact_area_mm2 <= pad * pad * (1.0 + 1e-9));
    CHECK(g.contact_area_mm2 > 0.8 * pad * pad);
    const ActivePatch patch = active_patch(cand.springs, r.displacement);
    // A pair that opened may stay open until it closes by more than the solver's tolerance.
    CHECK(report.active_pairs <= patch.pairs);
    CHECK(report.active_pairs >=
          active_patch(cand.springs, r.displacement, report.hysteresis_tol_g_mm).pairs);
    CHECK(patch.area_mm2 == doctest::Approx(g.contact_area_mm2).epsilon(1e-9));
    const double mean_pressure = g.contact_force_n / g.contact_area_mm2;
    const double seat_pressure = F / (pad * pad);
    CHECK(mean_pressure == doctest::Approx(seat_pressure).epsilon(0.25));
    CHECK(mean_pressure <= g.max_contact_pressure_mpa + 1e-9);

    chudware::sim::ContactResolution solved = res;
    chudware::sim::fea_contact_resolution_after_solve(solved, report.active_nodes,
                                                      g.contact_force_n,
                                                      g.contact_area_mm2);
    CHECK(solved.resolved);
    CHECK(solved.pressure_reliable);
    std::printf("(e) h_iface=%.3f gap=%.3f ratio=%.2f seatable=%d/%d -> resolved; "
                "solve: active=%d/%d %.1f N over %.2f mm^2 = %.2f MPa (seat %.2f MPa, "
                "pmax %.2f MPa) Rz=%.1f N\n",
                res.h_interface_mm, res.gap_mm, res.ratio, res.seatable_pairs,
                res.candidate_pairs, report.active_pairs, report.candidate_pairs,
                g.contact_force_n, g.contact_area_mm2, mean_pressure, seat_pressure,
                g.max_contact_pressure_mpa, r.reaction_force_n[2]);
}

// ── (f) TOUCHING faces: the ratio is undefined, the patch decides ───────────────
// Two coincident faces have no clearance, so h/gap is 0/0. That used to read as
// a resolved interface — "clearance 0 mm", ratio 0, below every limit — however
// coarse the mesh was, which is exactly how the live keyway shipped a 1.299 mm
// interface with one active pair as a contact pressure. The judgement for a
// touching interface is the PATCH: enough pairs in contact, and enough elements
// across the candidate area.
TEST_CASE("contact: touching faces are judged on the patch, not on a 0 mm clearance") {
    Mesh m;
    add_box(m, 6, 6, 2, 0.0, 0.0, 0.0, 20.0, 20.0, 10.0);   // 3.33 mm cells
    add_box(m, 6, 6, 2, 0.0, 0.0, 10.0, 20.0, 20.0, 10.0);  // coincident at z=10
    ContactCandidateOptions copt;
    copt.max_gap_mm = 0.5;
    auto cand = fea_contact_candidates(m.points, m.tets, 4, kE, copt);
    REQUIRE(cand.error.empty());
    REQUIRE_FALSE(cand.springs.empty());
    // The interface really is coincident, so there is no clearance to resolve.
    CHECK(cand.min_gap0_mm == doctest::Approx(0.0).epsilon(1e-12));

    const chudware::sim::ContactResolution res =
        chudware::sim::fea_contact_resolution(cand);
    CHECK(chudware::sim::criterion_is(res.criterion, chudware::sim::kCriterionPatchArea));
    CHECK(res.gap_mm == 0.0);
    CHECK(res.ratio == 0.0);      // undefined, and reported as such
    CHECK(res.max_ratio == 0.0);  // the clearance limit does not apply
    CHECK(res.candidate_area_mm2 > 300.0);  // the 20 x 20 mm face
    // Three elements across the patch is the bar, and a 3.33 mm mesh on a 20 mm
    // square face clears it with room to spare.
    CHECK(res.max_h_interface_mm ==
          doctest::Approx(std::sqrt(res.candidate_area_mm2) /
                          chudware::sim::kContactMinPatchElems));
    CHECK(res.h_interface_mm <= res.max_h_interface_mm);
    CHECK(res.seatable_nodes >= chudware::sim::kContactMinNodes);
    CHECK(res.resolved);
    CHECK(res.reason.empty());

    // And it solves as a seated joint: the whole load crosses a real patch.
    const int n_nodes = static_cast<int>(m.points.size() / 3);
    std::vector<double> forces(static_cast<std::size_t>(n_nodes) * 3, 0.0);
    const std::vector<int> base = nodes_at_z(m, 0.0);
    const std::vector<int> top = nodes_at_z(m, 20.0);
    REQUIRE_FALSE(base.empty());
    REQUIRE_FALSE(top.empty());
    const double F = 5000.0;
    for (int nid : top) forces[static_cast<std::size_t>(nid) * 3 + 2] = -F / top.size();
    FeaContactReport report;
    FeaStaticResult r = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, base,
                                                 forces, 4, {}, cand.springs,
                                                 FeaContactOptions{}, report);
    REQUIRE(r.ok);
    CHECK(report.converged);
    CHECK(report.active_nodes >= chudware::sim::kContactMinNodes);
    CHECK(r.reaction_force_n[2] == doctest::Approx(F).epsilon(0.02));
    REQUIRE(report.groups.size() == 1);
    const chudware::sim::FeaContactGroup& g = report.groups[0];
    chudware::sim::ContactResolution solved = res;
    chudware::sim::fea_contact_resolution_after_solve(solved, report.active_nodes,
                                                      g.contact_force_n,
                                                      g.contact_area_mm2);
    CHECK(solved.resolved);
    CHECK(solved.pressure_reliable);
    std::printf("(f) touching: h_iface=%.3f patch=%.1f mm^2 limit=%.3f seatable=%d/%d "
                "-> resolved; solve: active=%d %.1f N over %.2f mm^2\n",
                res.h_interface_mm, res.candidate_area_mm2, res.max_h_interface_mm,
                res.seatable_pairs, res.candidate_pairs, report.active_pairs,
                g.contact_force_n, g.contact_area_mm2);
}

// ── (g) …and a touching interface too coarse for its patch is still refused ─────
// The other half of the patch rule: a 4 x 4 mm seat carried by the plate's own
// 6.7 mm cells has fewer than three elements across it and fewer than six pairs
// on it. The refusal must talk about the PATCH — telling a caller to resolve a
// "0 mm clearance" is advice about a number that does not exist.
TEST_CASE("contact: a touching seat coarser than its own patch is refused") {
    const double pad = 4.0;
    Mesh m = seated_pad(/*plate_n=*/3, /*pad_n=*/1, /*gap=*/0.0, pad);
    ContactCandidateOptions copt;
    copt.max_gap_mm = 0.5;
    auto cand = fea_contact_candidates(m.points, m.tets, 4, kE, copt);
    REQUIRE(cand.error.empty());
    REQUIRE_FALSE(cand.springs.empty());

    const chudware::sim::ContactResolution res =
        chudware::sim::fea_contact_resolution(cand);
    CHECK(chudware::sim::criterion_is(res.criterion, chudware::sim::kCriterionPatchArea));
    CHECK_FALSE(res.resolved);
    CHECK(res.h_interface_mm > res.max_h_interface_mm);
    CHECK(res.seatable_nodes < chudware::sim::kContactMinNodes);
    CHECK(res.reason.find("TOUCH") != std::string::npos);
    CHECK(res.reason.find("patch") != std::string::npos);
    CHECK(res.reason.find("clearance 0") == std::string::npos);
    // The size it names refines the patch to the bar it just failed.
    CHECK(res.required_interface_size_mm > 0.0);
    CHECK(res.required_interface_size_mm <= res.max_h_interface_mm + 1e-9);
    std::printf("(g) touching+coarse: h_iface=%.3f patch=%.1f mm^2 limit=%.3f "
                "seatable=%d/%d -> refused, asks for %.3f mm\n",
                res.h_interface_mm, res.candidate_area_mm2, res.max_h_interface_mm,
                res.seatable_pairs, res.candidate_pairs,
                res.required_interface_size_mm);
}

// ── (h) A nominally-touching fit seats the same arc at every mesh size ──────────
// The defect this case exists for. The seat rule used to be "within TWICE the
// closest approach", which on a fit whose bodies were placed TOUCHING collapses to
// zero the instant one node lands inside the partner face — so only the pairs the
// discretization pushed through could seat, and that population is mesh noise. On
// the live FRAME-PEDAL-BRAKE keyway the same request seated 8, then 12, then 13,
// then 2 pairs across otherwise identical runs, and at 2 the study was refused as a
// point load.
//
// Here: a pin in a bore with 0.35 mm of radial clearance, PLACED TOUCHING on one
// side (the pin axis offset by the whole clearance), meshed at three sizes with a
// different node-placement residual on each. The physical answer does not depend on
// the mesh, so the SEATED ARC must not either: active pairs x h, per axial ring of
// nodes, is a length and it has to agree across the three meshes. The old rule
// cannot do this — its seed is #(gap <= 0), printed below, which swings by a factor
// of several between the same three meshes.
TEST_CASE("contact: a touching pin in a bore seats the same arc at every mesh size") {
    // Both bodies are thin rings, so the fit is COMPLIANT — which is the live
    // regime: on the keyway the load closes 0.42 mm, several times the 0.127 mm the
    // mesh can resolve, so the seated arc is decided by the LOAD and the geometry
    // and not by which nodes happened to land inside the partner face. A solid
    // thick-walled pin is the opposite case: 8 kN closes it by 2 um, an order below
    // any mesh's own surface residual, and then no seat rule can produce a
    // mesh-independent arc because the physics itself is below the noise floor.
    const double clearance = 0.35, r_pin = 6.0, Lz = 4.0, F = 20000.0;
    struct Leg {
        int nt;
        int nz;
        unsigned seed;
    };
    // h at the interface 0.45 / 0.35 / 0.28 mm — 8 to 14 elements across the seated
    // arc, so the arc is resolved on all three and what is being compared is the
    // seat rule, not the element count. The fourth leg re-meshes the middle size
    // with a different surface residual: that is the run-to-run case, where the
    // geometry is identical and only the noise moved.
    const Leg legs[4] = {{84, 9, 1u}, {108, 11, 8u}, {135, 14, 15u}, {108, 11, 23u}};
    double arc_mm[4] = {0.0, 0.0, 0.0, 0.0};
    int seatable[4] = {0, 0, 0, 0};
    for (int L = 0; L < 4; ++L) {
        const int nt = legs[L].nt, nz = legs[L].nz;
        const double h_theta = 2.0 * M_PI * r_pin / nt;
        // The wall is subdivided the same way on every leg: what varies between the
        // three meshes is the size AT THE INTERFACE, which is what
        // contact.interface_size_mm buys, not the bending stiffness of the rings.
        const int nr = 3;
        Mesh m;
        // Pin (r 4.5 .. 6), axis offset +x by the whole clearance: it touches the
        // bore at theta = 0 and opens to 2 x clearance at theta = pi.
        add_tube(m, nr, nt, nz, 4.5, r_pin, 0.0, Lz, clearance, 0.0);
        const int n_pin = static_cast<int>(m.points.size() / 3);
        jitter_layer(m, 0, nr, nt, nz, /*layer=*/nr, 0.05 * h_theta, legs[L].seed,
                     clearance, 0.0);
        // Bore (r 6.35 .. 7.85), fixed on its outer wall.
        add_tube(m, nr, nt, nz, r_pin + clearance, 7.85, 0.0, Lz, 0.0, 0.0);
        jitter_layer(m, n_pin, nr, nt, nz, /*layer=*/0, 0.05 * h_theta,
                     legs[L].seed + 977u, 0.0, 0.0);

        const int n_nodes = static_cast<int>(m.points.size() / 3);
        std::vector<double> forces(static_cast<std::size_t>(n_nodes) * 3, 0.0);
        std::vector<int> fixed;
        for (int i = n_pin; i < n_nodes; ++i) {
            const double x = m.points[static_cast<std::size_t>(i) * 3];
            const double y = m.points[static_cast<std::size_t>(i) * 3 + 1];
            if (std::sqrt(x * x + y * y) > 7.84) fixed.push_back(i);
        }
        REQUIRE_FALSE(fixed.empty());
        for (int i = 0; i < n_pin; ++i)
            forces[static_cast<std::size_t>(i) * 3] = F / n_pin;

        ContactCandidateOptions copt;
        copt.max_gap_mm = 0.4;
        auto cand = fea_contact_candidates(m.points, m.tets, 4, kE, copt);
        REQUIRE(cand.error.empty());
        REQUIRE(cand.n_components == 2);
        // The mesh really is placed touching, and the residual really does put nodes
        // through the partner face — which is why the closest approach is useless as
        // a seat scale and is reported as a penetration depth instead.
        CHECK(cand.min_gap0_mm <= 0.0);
        CHECK(cand.initial_penetration_max_mm > 0.0);
        // The seat limit is a length the interface supplies, and it does not depend
        // on that penetration.
        CHECK(cand.seat_limit_mm >= chudware::sim::kSeatFractionGap * copt.max_gap_mm);
        CHECK(cand.seatable_nodes >= chudware::sim::kContactMinNodes);
        seatable[L] = cand.seatable_pairs;
        int old_rule_seed = 0;
        for (const auto& s : cand.springs)
            if (s.gap0_mm <= 0.0) ++old_rule_seed;

        FeaContactOptions sopt;
        sopt.seat_tolerance_mm = cand.seat_limit_mm;
        FeaContactReport report;
        FeaStaticResult r =
            fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, fixed, forces, 4,
                                     {}, cand.springs, sopt, report);
        REQUIRE(r.ok);
        // A distributed patch, not a point load, on every mesh — and the load really
        // crosses the interface.
        CHECK(report.active_nodes >= chudware::sim::kContactMinNodes);
        CHECK(r.reaction_force_n[0] == doctest::Approx(-F).epsilon(0.02));
        CHECK(r.equilibrium_error_pct < 1.0);
        REQUIRE(report.groups.size() == 1);
        const chudware::sim::FeaContactGroup& g = report.groups[0];
        // Active pairs x h, per ring of axial nodes: the seated ARC in mm.
        arc_mm[L] = report.active_pairs * h_theta / (nz + 1);
        const double mean_p = g.contact_force_n / g.contact_area_mm2;
        std::printf("(h) nt=%d h=%.3f mm: seat_limit=%.4f penetration=%.4f "
                    "seatable=%d/%d active=%d arc=%.3f mm (area %.3f mm^2, %d pair(s) "
                    "at gap<=0 — the old rule's whole seed) disp=%.4f mm iters=%d "
                    "contact=%.1f N mean_p=%.1f MPa peak_p=%.1f MPa\n",
                    nt, h_theta, cand.seat_limit_mm, cand.initial_penetration_max_mm,
                    cand.seatable_pairs, static_cast<int>(cand.springs.size()),
                    report.active_pairs, arc_mm[L], g.contact_area_mm2, old_rule_seed,
                    r.max_disp_mm, report.contact_iterations, g.contact_force_n, mean_p,
                    g.max_contact_pressure_mpa);
    }
    const double lo = std::min({arc_mm[0], arc_mm[1], arc_mm[2]});
    const double hi = std::max({arc_mm[0], arc_mm[1], arc_mm[2]});
    REQUIRE(lo > 0.0);
    CHECK(hi / lo <= 1.25);
    // Legs 1 and 3 are the SAME mesh size with a different surface residual — the
    // run-to-run case the live keyway failed, where the same request seated 8, then
    // 12, then 13, then 2 pairs. Neither the seatable population nor the seated arc
    // may follow the noise.
    CHECK(arc_mm[3] == doctest::Approx(arc_mm[1]).epsilon(0.15));
    CHECK(seatable[3] == doctest::Approx(seatable[1]).epsilon(0.10));
    std::printf("(h) seated arc across three meshes: %.3f / %.3f / %.3f mm — spread "
                "%.1f%%; the middle size re-meshed with another residual: %.3f mm, "
                "seatable %d vs %d\n",
                arc_mm[0], arc_mm[1], arc_mm[2], 100.0 * (hi / lo - 1.0), arc_mm[3],
                seatable[3], seatable[1]);
}

// ── (i) A fixture selection must not SPAN the contact interface ────────────────
// The live defect (keyway isolate, 0.35 mm radial clearance): ONE fixture face-set
// carrying a cylinder filter at the default perp_tol_mm = 1.5 mm was pointed at the
// bore's inner face and resolved the MATING body's outer face as well, because the
// tolerance that finds a face is four times the clearance the study exists to close.
// Both bodies were grounded, the contact carried 9.9 N of a 1500 N load, and the
// run reported CONVERGED with a 0.0% equilibrium error. Nothing downstream can see
// it: the mechanism gate is satisfied (both components reach a fixture), the
// interface is meshed fine, and the fixtures react everything, so equilibrium is
// perfect. It is a defect in the SELECTION and it is refused there.
TEST_CASE("contact: a fixture filter that captures both bores is refused") {
    // Pin r 3..5, bore r 5.35..9 — the live 0.35 mm radial clearance. Node layers
    // sit at r = 3, 4, 5 (pin) and r = 5.35, 7.175, 9 (bore).
    const double clearance = 0.35, r_bore_id = 5.0 + clearance;
    const int nt = 24, nz = 3, nr = 2;
    Mesh m;
    add_tube(m, nr, nt, nz, 3.0, 5.0, 0.0, 10.0, 0.0, 0.0);            // pin  -> body 0
    const int n_pin = static_cast<int>(m.points.size() / 3);
    add_tube(m, nr, nt, nz, r_bore_id, 9.0, 0.0, 10.0, 0.0, 0.0);      // bore -> body 1
    const int n_nodes = static_cast<int>(m.points.size() / 3);

    ContactCandidateOptions copt;
    copt.max_gap_mm = 0.4;
    auto cand = fea_contact_candidates(m.points, m.tets, 4, kE, copt);
    REQUIRE(cand.error.empty());
    REQUIRE(cand.n_components == 2);
    REQUIRE_FALSE(cand.springs.empty());
    REQUIRE(cand.group_components.size() == 1);

    // The fixture: a CYLINDER filter on the bore's inner face. A node belongs when
    // its distance to the r = 5.35 cylinder is within perp_tol_mm — exactly the test
    // nodes_in_faceset_surface applies to a quadric faceset. perp_tol is the only
    // thing that varies between the two legs.
    auto cylinder_filter = [&](double perp_tol) {
        std::vector<int> ids;
        for (int i = 0; i < n_nodes; ++i) {
            const double x = m.points[static_cast<std::size_t>(i) * 3];
            const double y = m.points[static_cast<std::size_t>(i) * 3 + 1];
            if (std::abs(std::sqrt(x * x + y * y) - r_bore_id) <= perp_tol)
                ids.push_back(i);
        }
        return ids;
    };
    // The load: +x on the pin's own inner ring, which neither filter reaches.
    const double F = 1500.0;
    std::vector<int> pin_load;
    for (int i = 0; i < n_pin; ++i) {
        const double x = m.points[static_cast<std::size_t>(i) * 3];
        const double y = m.points[static_cast<std::size_t>(i) * 3 + 1];
        if (std::abs(std::sqrt(x * x + y * y) - 3.0) < 1e-9) pin_load.push_back(i);
    }
    REQUIRE_FALSE(pin_load.empty());
    std::vector<double> forces(static_cast<std::size_t>(n_nodes) * 3, 0.0);
    for (int nid : pin_load)
        forces[static_cast<std::size_t>(nid) * 3] = F / pin_load.size();

    auto carried = [](const FeaContactReport& rep) {
        double sum = 0.0;
        for (const auto& g : rep.groups)
            sum += std::sqrt(g.force_n[0] * g.force_n[0] + g.force_n[1] * g.force_n[1] +
                             g.force_n[2] * g.force_n[2]);
        return sum;
    };

    // ── The loose leg: perp_tol 1.5 mm across a 0.35 mm clearance ──────────────
    const std::vector<int> loose = cylinder_filter(1.5);
    const SelectionSpan span =
        selection_spans_contact("fixture", "1 (F7b4f57)", loose, cand);
    REQUIRE(span.spans);
    // Both bodies are NAMED, with the count captured on each against the body's own
    // size: the whole bore inner face (r = 5.35) plus two layers of the pin
    // (r = 5 at 0.35 mm through the clearance, r = 4 at 1.35 mm).
    CHECK(span.body_a == 0);
    CHECK(span.body_b == 1);
    CHECK(span.captured_a == 2 * (nz + 1) * nt);
    CHECK(span.captured_b == (nz + 1) * nt);
    CHECK(span.body_a_nodes == (nz + 1) * nt * (nr + 1));
    CHECK(span.body_b_nodes == (nz + 1) * nt * (nr + 1));
    CHECK(span.message.find("mesh body 0") != std::string::npos);
    CHECK(span.message.find("mesh body 1") != std::string::npos);
    CHECK(span.message.find("1 (F7b4f57)") != std::string::npos);
    CHECK(span.message.find("perp_tol_mm") != std::string::npos);

    // And this is what the refusal buys: solved, that same study CONVERGES and the
    // contact carries essentially nothing, because the fixture — not the joint —
    // reacts the load on both sides of the interface.
    FeaContactReport loose_rep;
    FeaStaticResult loose_res =
        fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, loose, forces, 4, {},
                                 cand.springs, FeaContactOptions{}, loose_rep);
    REQUIRE(loose_res.ok);
    CHECK(loose_rep.converged);
    CHECK(loose_res.equilibrium_error_pct < 1.0);
    CHECK(carried(loose_rep) < 0.05 * F);

    // ── The tightened leg: perp_tol below the clearance -> one body, and it solves ─
    const std::vector<int> tight = cylinder_filter(0.15);
    REQUIRE(tight.size() == static_cast<std::size_t>((nz + 1) * nt));
    const SelectionSpan ok_span =
        selection_spans_contact("fixture", "1 (F7b4f57)", tight, cand);
    CHECK_FALSE(ok_span.spans);
    CHECK(ok_span.message.empty());

    FeaContactReport tight_rep;
    FeaStaticResult tight_res =
        fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, tight, forces, 4, {},
                                 cand.springs, FeaContactOptions{}, tight_rep);
    REQUIRE(tight_res.ok);
    CHECK(tight_rep.converged);
    CHECK(tight_rep.active_pairs > 0);
    CHECK(tight_rep.active_pairs < tight_rep.candidate_pairs);  // one side only
    CHECK(tight_res.reaction_force_n[0] == doctest::Approx(-F).epsilon(0.01));
    CHECK(tight_res.equilibrium_error_pct < 1.0);
    // Now the joint IS the load path.
    CHECK(carried(tight_rep) == doctest::Approx(F).epsilon(0.1));

    std::printf("(i) perp_tol 1.5 mm over a %.2f mm clearance captured body 0 "
                "(%d/%d nodes) AND body 1 (%d/%d) -> refused; solved anyway it "
                "converges with %.1f N of %.0f N through the contact. perp_tol "
                "0.15 mm captures one body and carries %.1f N.\n",
                clearance, span.captured_a, span.body_a_nodes, span.captured_b,
                span.body_b_nodes, carried(loose_rep), F, carried(tight_rep));
}

// ── (j) A pressure is only an answer when the contact carries the load ──────────
// The second half of the keyway isolate's non-answer. Case (i) refuses the
// FIXTURE SELECTION that grounds both bodies; this one is the a-posteriori guard
// that catches every other way the load can miss the interface — the packet said
// `contact_pressure_reliable: true` while 6 active pairs carried 9.9 N of a
// 1500 N applied load, which is a quotient, not a seat pressure.
//
// Same conformal seated pad as (e), solved twice: once with the pad held ONLY by
// the contact (the interface IS the load path, fraction ~ 1), once with the pad's
// own seat face fixtured too, so both bodies are grounded independently and the
// interface is a redundant parallel spring.
#ifdef CHUDWARE_WITH_POLYMESH
TEST_CASE("contact: a block on a frictionless slope is refused, not answered") {
    using nlohmann::json;
    const Mesh m = stacked_boxes(0.0);
    double top = 0.0;
    for (size_t i = 2; i < m.points.size(); i += 3) top = std::max(top, m.points[i]);
    const auto faces = [&](double z) {
        json samples = json::array();
        for (int i : nodes_at_z(m, z))
            samples.push_back({m.points[i * 3], m.points[i * 3 + 1], m.points[i * 3 + 2]});
        return json{{"points", samples}, {"tol_mm", 0.001}};
    };
    // Weight on a slope, seen from the slope: the load tilts by the slope angle.
    const auto rest_on = [&](double degrees) {
        const double a = degrees * M_PI / 180.0;
        return chudware::sim::fea_run_static(
            {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 4},
             {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", kYield}}},
             {"fixtures", json::array({faces(0.0)})},
             {"loads", json::array({json{{"faces", faces(top)}, {"type", "force"},
                 {"vector", {4000.0 * std::sin(a), 0, -4000.0 * std::cos(a)}}}})},
             {"contact", {{"max_gap_mm", 0.1}, {"max_iterations", 50}}}});
    };
    const json flat = rest_on(0.0);
    INFO(flat.dump());
    REQUIRE(flat["ok"] == true);
    CHECK(flat["plausibility"]["flag"] == "ok");
    CHECK(flat["contact"]["load_path"]["unsupported_fraction"].get<double>() < 1e-3);
    const json slight = rest_on(4.0);  // sin = 7.0 %: answered, with a warning
    INFO(slight.dump());
    REQUIRE(slight["ok"] == true);
    CHECK(slight["plausibility"]["flag"] == "suspect");
    CHECK(slight["warnings"].dump().find("contact_unheld") != std::string::npos);
    const json slope = rest_on(10.0);  // sin = 17.4 %
    INFO(slope.dump());
    REQUIRE(slope["ok"] == false);
    CHECK(slope["error"].get<std::string>().find("not held against this load") != std::string::npos);
    CHECK(slope["contact"]["load_path"]["unsupported_fraction"].get<double>() ==
          doctest::Approx(std::sin(M_PI / 18.0)).epsilon(0.02));
}

TEST_CASE("contact: support ends at the edge of the part, so a block tips when it should") {
    using nlohmann::json;
    // A 6 mm wide block on a wider floor. A downward load F off centre by e tips it once
    // e passes half the width, however the two meshes meet.
    const double width = 6.0, F = 1000.0;
    for (const int across : {1, 2, 4})
        for (const int floor_n : {10, 7}) {  // 3 mm floor elements match 2 across; 7 match nothing
            const bool turned = floor_n == 7;  // 30 degrees, so nothing lines up with the axes
            CAPTURE(across);
            CAPTURE(floor_n);
            Mesh m;
            add_box(m, floor_n, 4, 2, 0.0, 0.0, 0.0, 30.0, 12.0, 6.0);
            add_box(m, across, 4, 3, 12.0, 0.0, 6.0, width, 12.0, 12.0);

            ContactCandidateOptions options;
            options.max_gap_mm = 0.1;
            const auto set = fea_contact_candidates(m.points, m.tets, 4, kE, options);
            REQUIRE(set.error.empty());
            REQUIRE_FALSE(set.springs.empty());
            for (const auto& s : set.springs) {
                const double x = s.at.value()[0];
                CHECK(x > 12.0 - 0.1);
                CHECK(x < 12.0 + width + 0.1);
            }

            std::vector<int> fixed = nodes_at_z(m, 0.0), left, right;
            for (int i : nodes_at_z(m, 18.0)) {
                if (std::abs(m.points[i * 3] - 12.0) < 1e-9) left.push_back(i);
                if (std::abs(m.points[i * 3] - 12.0 - width) < 1e-9) right.push_back(i);
            }
            for (std::size_t i = 0; turned && i < m.points.size(); i += 3) {
                const double x = m.points[i], y = m.points[i + 1], c = std::sqrt(0.75);
                m.points[i] = c * x - 0.5 * y;
                m.points[i + 1] = 0.5 * x + c * y;
            }
            const auto turned_set = fea_contact_candidates(m.points, m.tets, 4, kE, options);
            CHECK(turned_set.candidate_area_mm2 == doctest::Approx(set.candidate_area_mm2).epsilon(1e-6));
            const auto lean = [&](double share) {  // e as a share of the tipping limit
                std::vector<double> loads(m.points.size(), 0.0);
                for (int i : right) loads[i * 3 + 2] = -0.5 * F * (1.0 + share) / right.size();
                for (int i : left) loads[i * 3 + 2] = -0.5 * F * (1.0 - share) / left.size();
                FeaContactOptions solver;
                solver.max_iterations = 100;
                solver.interface_h_mm = set.interface_h_mm;
                FeaContactReport report;
                const auto r = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, fixed,
                    loads, 4, {}, turned_set.springs, solver, report);
                if (!r.ok) CHECK(r.error.find("tips over") != std::string::npos);
                return r.ok && report.converged && r.max_disp_mm < 1.0;
            };
            CHECK(lean(0.0));
            CHECK(lean(0.9));
            CHECK_FALSE(lean(1.05));
            CHECK_FALSE(lean(1.7));
        }
}

TEST_CASE("contact: a part that overhangs its seat is held only where the seat is") {
    Mesh m;
    add_box(m, 3, 3, 2, 0.0, 0.0, 0.0, 20.0, 20.0, 10.0);
    add_box(m, 5, 3, 2, 11.0, 0.0, 10.0, 30.0, 20.0, 10.0);  // 9 of its 30 mm rest on the seat
    ContactCandidateOptions options;
    options.max_gap_mm = 0.1;
    const auto set = fea_contact_candidates(m.points, m.tets, 4, kE, options);
    REQUIRE(set.error.empty());
    REQUIRE_FALSE(set.springs.empty());
    for (const auto& s : set.springs) {
        const double x = s.at.value()[0];
        CHECK(x > 11.0 - 0.1);
        CHECK(x < 20.0 + 0.1);
    }
}

TEST_CASE("contact: a loose part is not hidden by the other parts of the study") {
    using nlohmann::json;
    // Two separate stacks, each a fixed base with two boxes bonded together resting on it.
    Mesh m;
    for (const double x : {0.0, 40.0})
        for (const double z : {0.0, 10.0, 20.0}) add_box(m, 3, 3, 2, x, 0.0, z, 20.0, 20.0, 10.0);
    const auto faces = [&](double z, double from, double to) {
        json samples = json::array();
        for (int i : nodes_at_z(m, z))
            if (m.points[i * 3] > from && m.points[i * 3] < to)
                samples.push_back({m.points[i * 3], m.points[i * 3 + 1], m.points[i * 3 + 2]});
        return json{{"points", samples}, {"tol_mm", 0.001}};
    };
    const auto push = [&](std::array<double, 3> first, std::array<double, 3> second) {
        return chudware::sim::fea_run_static(
            {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 4},
             {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", kYield}}},
             {"fixtures", json::array({faces(0.0, -1.0, 61.0)})},
             {"loads", json::array({
                 json{{"faces", faces(30.0, -1.0, 21.0)}, {"type", "force"}, {"vector", first}},
                 json{{"faces", faces(30.0, 39.0, 61.0)}, {"type", "force"}, {"vector", second}}})},
             {"contact", {{"max_gap_mm", 0.1}, {"max_iterations", 50}}},
             {"interfaces", {{"bonded", {{2, 3}, {5, 6}}}, {"contact", {{1, 2}, {4, 5}}},
                             {"default", "free"}}}});
    };
    const json held = push({0, 0, -4000}, {0, 0, -200});
    INFO(held.dump());
    REQUIRE(held["ok"] == true);
    CHECK(held["plausibility"]["flag"] == "ok");
    // Equal and opposite sideways pushes: the leftovers cancel in the sum of both stacks.
    const json opposed = push({700, 0, -4000}, {-700, 0, -4000});
    INFO(opposed.dump());
    CHECK(opposed["ok"] == false);
    // A small part that slides beside one that carries twenty times its load.
    const json small = push({0, 0, -4000}, {35, 0, -200});
    INFO(small.dump());
    CHECK(small["ok"] == false);
    CHECK(small["contact"]["load_path"]["unsupported_fraction"].get<double>() > 0.1);
}
#endif

TEST_CASE("contact: the load path decides whether the pressure is reliable") {
    const double gap = 0.35, pad = 4.0;
    Mesh m = seated_pad(/*plate_n=*/20, /*pad_n=*/8, gap, pad);
    ContactCandidateOptions copt;
    copt.max_gap_mm = 0.5;
    auto cand = fea_contact_candidates(m.points, m.tets, 4, kE, copt);
    REQUIRE(cand.error.empty());
    REQUIRE_FALSE(cand.springs.empty());
    const chudware::sim::ContactResolution res =
        chudware::sim::fea_contact_resolution(cand);
    REQUIRE(res.resolved);

    const int n_nodes = static_cast<int>(m.points.size() / 3);
    std::vector<double> forces(static_cast<std::size_t>(n_nodes) * 3, 0.0);
    const std::vector<int> base = nodes_at_z(m, 0.0);
    const std::vector<int> seat = nodes_at_z(m, 10.0 + gap);
    const std::vector<int> top = nodes_at_z(m, 18.0 + gap);
    REQUIRE_FALSE(base.empty());
    REQUIRE_FALSE(seat.empty());
    REQUIRE_FALSE(top.empty());
    const double F = 4000.0;
    for (int nid : top) forces[static_cast<std::size_t>(nid) * 3 + 2] = -F / top.size();

    // ── The pad is held only by the seat: the contact is the load path ──────────
    FeaContactReport held_rep;
    FeaStaticResult held_r =
        fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, base, forces, 4, {},
                                 cand.springs, FeaContactOptions{}, held_rep);
    REQUIRE(held_r.ok);
    REQUIRE(held_rep.converged);
    REQUIRE(held_rep.groups.size() == 1);
    const double held_carried = held_rep.groups[0].contact_force_n;
    chudware::sim::ContactResolution held_res = res;
    chudware::sim::fea_contact_resolution_after_solve(
        held_res, held_rep.active_nodes, held_carried,
        held_rep.groups[0].contact_area_mm2);
    REQUIRE(held_res.pressure_reliable);
    chudware::sim::fea_contact_resolution_load_path(held_res, F, held_carried,
                                                    /*held_by_contact_only=*/true);
    CHECK(held_res.contact_carries_load);
    CHECK(held_res.load_fraction == doctest::Approx(1.0).epsilon(0.05));
    CHECK(held_res.applied_load_n == doctest::Approx(F));
    CHECK(held_res.carried_load_n == doctest::Approx(held_carried));
    CHECK(held_res.load_path_note.empty());
    CHECK(held_res.resolved);
    CHECK(held_res.pressure_reliable);  // a real seat pressure survives the guard

    // ── Both bodies grounded: the same seat carries almost nothing ──────────────
    // The fixture now also pins the pad's seat face, which is precisely what a
    // face-set filter that reaches across the clearance does.
    std::vector<int> both = base;
    both.insert(both.end(), seat.begin(), seat.end());
    FeaContactReport gnd_rep;
    FeaStaticResult gnd_r =
        fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, both, forces, 4, {},
                                 cand.springs, FeaContactOptions{}, gnd_rep);
    REQUIRE(gnd_r.ok);
    REQUIRE(gnd_rep.converged);
    double gnd_carried = 0.0, gnd_area = 0.0;
    for (const chudware::sim::FeaContactGroup& g : gnd_rep.groups) {
        gnd_carried += g.contact_force_n;
        gnd_area += g.contact_area_mm2;
    }
    // Grounded on its own seat, the pad routes the load straight into the fixture:
    // whatever the interface picked up is a rounding error on the applied load.
    CHECK(gnd_carried < 0.05 * F);
    chudware::sim::ContactResolution gnd_res = res;
    chudware::sim::fea_contact_resolution_after_solve(gnd_res, gnd_rep.active_nodes,
                                                      gnd_carried, gnd_area);
    // held_by_contact_only is EMPTY here — every body reaches a fixture without
    // the interface — so the packet must say the path is redundant rather than
    // quote a pressure, and it must not refuse the study either.
    chudware::sim::fea_contact_resolution_load_path(gnd_res, 0.0, gnd_carried,
                                                    /*held_by_contact_only=*/false);
    CHECK_FALSE(gnd_res.contact_carries_load);
    CHECK_FALSE(gnd_res.pressure_reliable);
    CHECK_FALSE(gnd_res.load_path_note.empty());
    CHECK(gnd_res.load_path_note.find("REDUNDANT") != std::string::npos);
    CHECK(gnd_res.resolved);  // a redundant path is not a broken model

    // ── The live shape: held by contact, but the load went somewhere else ───────
    // 9.9 N of 1500 N. Under the bar, so this one REFUSES: a converged solve that
    // routes the load elsewhere is not an answer about this seat.
    chudware::sim::ContactResolution miss = res;
    chudware::sim::fea_contact_resolution_after_solve(
        miss, held_rep.active_nodes, 9.9, held_rep.groups[0].contact_area_mm2);
    REQUIRE(miss.pressure_reliable);
    chudware::sim::fea_contact_resolution_load_path(miss, 1500.0, 9.9,
                                                    /*held_by_contact_only=*/true);
    CHECK_FALSE(miss.contact_carries_load);
    CHECK_FALSE(miss.pressure_reliable);
    CHECK_FALSE(miss.resolved);
    CHECK(miss.load_fraction == doctest::Approx(9.9 / 1500.0).epsilon(1e-6));
    CHECK(miss.load_fraction < chudware::sim::kMinLoadFraction);
    CHECK(miss.reason == miss.load_path_note);

    // ── Most of the load crosses, but the body is still free to slide ───────────
    chudware::sim::ContactResolution loose = res;
    chudware::sim::fea_contact_resolution_after_solve(
        loose, held_rep.active_nodes, 0.88 * F, held_rep.groups[0].contact_area_mm2);
    chudware::sim::fea_contact_resolution_load_path(loose, F, 0.88 * F,
                                                    /*held_by_contact_only=*/true, {0.12, 0.12});
    CHECK(loose.load_fraction > chudware::sim::kMinLoadFraction);
    CHECK_FALSE(loose.contact_carries_load);
    CHECK_FALSE(loose.pressure_reliable);
    CHECK_FALSE(loose.resolved);
    CHECK(loose.reason.find("not held against this load") != std::string::npos);
    chudware::sim::ContactResolution doubtful = res;
    chudware::sim::fea_contact_resolution_after_solve(
        doubtful, held_rep.active_nodes, F, held_rep.groups[0].contact_area_mm2);
    chudware::sim::fea_contact_resolution_load_path(doubtful, F, F, true, {0.06, 0.0});
    CHECK(doubtful.resolved);
    CHECK_FALSE(doubtful.pressure_reliable);
    CHECK(doubtful.load_path_note.find("doubtful") != std::string::npos);
    chudware::sim::ContactResolution levered = res;  // a pin held only by its bore
    chudware::sim::fea_contact_resolution_after_solve(
        levered, held_rep.active_nodes, F, held_rep.groups[0].contact_area_mm2);
    chudware::sim::fea_contact_resolution_load_path(levered, F, F, true, {0.03, 0.001});
    CHECK(levered.pressure_reliable);
    CHECK(levered.load_path_note.empty());

    std::printf("(j) seated pad: pad held by contact -> %.1f N of %.0f N crosses "
                "(fraction %.3f, %d active pairs) reliable=%d; both bodies grounded "
                "-> %.2f N (%d active) carries_load=%d reliable=%d redundant note "
                "%zu chars; 9.9 N of 1500 N -> fraction %.4f refused=%d\n",
                held_carried, F, held_res.load_fraction, held_rep.active_pairs,
                held_res.pressure_reliable ? 1 : 0, gnd_carried, gnd_rep.active_pairs,
                gnd_res.contact_carries_load ? 1 : 0,
                gnd_res.pressure_reliable ? 1 : 0, gnd_res.load_path_note.size(),
                miss.load_fraction, miss.resolved ? 0 : 1);
}

// ── (k) The clearance is the SURFACES', not the facets' ─────────────────────────
// A Ø12.000 pin sits in a Ø12.600 saddle: a 0.300 mm radial clearance. Meshed at ~3 mm, the flat
// facets of the bore cut into it and read less than a third of that, and the resolution guard would
// ask for elements three times as fine as the fit needs.
//
// So the gap is measured on the analytic faces (ContactGapProbe), which for nested cylinders is
// r_bore − r_pin everywhere however coarsely they are faceted. The facet value is kept beside it,
// and the difference is reported.
TEST_CASE("contact: a pin in a bore reports the CAD clearance, not the facet one") {
    const double r_pin = 6.000, r_bore = 6.300, clearance = r_bore - r_pin;
    // ~3 mm elements: 13 divisions of the pin's 37.70 mm circumference (2.90 mm),
    // 12 of the bore's 39.58 mm (3.30 mm), 3 mm axially, one element radially. The
    // two counts are deliberately DIFFERENT — coprime, so the relative angular
    // phase drifts around the ring and the population contains every misalignment
    // from perfectly aligned to half a facet, exactly as an unstructured mesh does.
    Mesh m;
    add_tube(m, 1, 13, 3, 3.0, r_pin, 0.0, 9.0, 0.0, 0.0);
    const int n_pin = static_cast<int>(m.points.size() / 3);
    add_tube(m, 1, 12, 3, r_bore, 9.3, 0.0, 9.0, 0.0, 0.0);

    // The analytic oracle: two concentric cylinders, so the clearance is the difference of
    // their radii everywhere (detail::make_cad_gap_probe in sim/fea_run.cpp measures it on the
    // study's own STEP; this test is OCCT-free by construction).
    struct NestedCylinders : chudware::sim::ContactGapProbe {
        double r_pin = 0.0, r_bore = 0.0;
        bool gap_at(int, const double*, int, const double*, const double*, double& gap_mm) const override {
            gap_mm = r_bore - r_pin;
            return true;
        }
    };
    NestedCylinders probe;
    probe.r_pin = r_pin;
    probe.r_bore = r_bore;

    ContactCandidateOptions facet_opt;
    facet_opt.max_gap_mm = 0.5;
    ContactCandidateOptions cad_opt = facet_opt;
    cad_opt.gap_probe = &probe;

    const auto facet = fea_contact_candidates(m.points, m.tets, 4, kE, facet_opt);
    const auto cad = fea_contact_candidates(m.points, m.tets, 4, kE, cad_opt);
    REQUIRE(facet.error.empty());
    REQUIRE(cad.error.empty());
    REQUIRE(facet.n_components == 2);
    REQUIRE_FALSE(cad.springs.empty());

    // The CAD measurement recovers the real clearance at EVERY pair, so the closest
    // approach and the median are both the fit's own 0.300 mm (the case asks for
    // 0.300 +/- 0.005 mm, i.e. 1.67 % of it).
    CHECK(cad.min_gap0_mm == doctest::Approx(clearance).epsilon(0.0167));
    CHECK(cad.median_gap0_mm == doctest::Approx(clearance).epsilon(0.0167));
    CHECK(cad.gap_analytic_pairs == static_cast<int>(cad.springs.size()));
    CHECK(cad.gap_fallback_nodes == 0);
    // The facets, on the same mesh, do not.
    CHECK(cad.min_gap_facet_mm < 0.4 * clearance);
    CHECK(cad.min_gap_facet_mm == doctest::Approx(facet.min_gap0_mm).epsilon(1e-9));
    CHECK(cad.facet_error_mm ==
          doctest::Approx(cad.min_gap0_mm - cad.min_gap_facet_mm).epsilon(1e-9));
    // No probe at all: the set is measured on the facets and says so.
    CHECK(facet.gap_analytic_pairs == 0);
    CHECK(facet.min_gap_facet_mm == doctest::Approx(facet.min_gap0_mm).epsilon(1e-12));

    // ── The guard now judges the clearance that exists ──────────────────────────
    const auto cad_res = chudware::sim::fea_contact_resolution(cad);
    const auto facet_res = chudware::sim::fea_contact_resolution(facet);
    CHECK(chudware::sim::criterion_is(cad_res.criterion, chudware::sim::kCriterionClearance));
    CHECK(cad_res.gap_mm == doctest::Approx(clearance).epsilon(0.017));
    CHECK(cad_res.gap_analytic);
    CHECK(cad_res.ratio ==
          doctest::Approx(cad_res.h_interface_mm / clearance).epsilon(0.02));
    // ...and the size it prescribes is the geometric one — four elements across the
    // clearance, a millimetre-class element — not a sub-tenth-of-a-millimetre one
    // that no fill on the machine can place.
    CHECK(cad_res.ratio > chudware::sim::kContactMaxHOverGap);
    CHECK(cad_res.required_interface_size_mm ==
          doctest::Approx(chudware::sim::kContactMaxHOverGap * clearance)
              .epsilon(0.02));
    CHECK(cad_res.required_interface_size_mm > 1.0);
    CHECK(cad.initial_penetration_max_mm == 0.0);
    CHECK(cad.seat_limit_mm ==
          doctest::Approx(0.5 * cad.interface_h_mm).epsilon(1e-9));
    // Judged on the facets, the same mesh would have to be three times as fine.
    CHECK_FALSE(facet_res.gap_analytic);
    CHECK(facet_res.required_interface_size_mm < 0.4 * cad_res.required_interface_size_mm);

    std::printf("(k) pin r%.3f in bore r%.3f at ~3 mm: CAD gap %.6f mm (median "
                "%.6f), facets %.6f mm, facet_error %.6f mm; h_interface %.4f mm, "
                "ratio %.2f, required interface %.4f mm (facet-measured control: "
                "gap %.6f, criterion %s, required %.4f mm)\n",
                r_pin, r_bore, cad.min_gap0_mm, cad.median_gap0_mm,
                cad.min_gap_facet_mm, cad.facet_error_mm, cad_res.h_interface_mm,
                cad_res.ratio, cad_res.required_interface_size_mm, facet_res.gap_mm,
                facet_res.criterion, facet_res.required_interface_size_mm);
}

// The middle of a flat facet of the pin lies 0.076 mm inside its round face, so the facets are up to
// 0.176 mm apart where the fit has 0.1 mm of play. Those points still belong to the contact.
TEST_CASE("contact: a pin with coarse facets touches all round, not only near its nodes") {
    constexpr double radius = 5.0, play = 0.1, length = 4.0;
    Mesh m;
    add_tube(m, 1, 18, 2, 3.0, radius, 0.0, length, 0.0, 0.0);
    add_tube(m, 1, 40, 4, radius + play, 8.0, 0.0, length, 0.0, 0.0);
    struct Probe : chudware::sim::ContactGapProbe {
        bool gap_at(int, const double*, int, const double*, const double*, double& gap) const override {
            gap = play;
            return true;
        }
    } probe;
    ContactCandidateOptions options;
    options.max_gap_mm = 0.12;
    options.gap_probe = &probe;
    const auto found = fea_contact_candidates(m.points, m.tets, 4, kE, options);
    REQUIRE(found.error.empty());
    CHECK(found.candidate_area_mm2 == doctest::Approx(2 * M_PI * radius * length).epsilon(0.03));
}

TEST_CASE("contact: a roller on elements wider than its contact has no peak below the mean pressure") {
    Mesh m;
    add_box(m, 5, 2, 2, -10, 0, -8, 20, 8, 8);
    const int base_nodes = static_cast<int>(m.points.size() / 3);
    Mesh roller;
    add_tube(roller, 2, 24, 2, 10.0, 20.0, 0.0, 8.0, 0.0, 0.0);
    for (std::size_t i = 0; i < roller.points.size(); i += 3) {  // stand it on the block, axis along y
        const double x = roller.points[i], y = roller.points[i + 1], z = roller.points[i + 2];
        m.points.insert(m.points.end(), {x, z, y + 20.0});
    }
    for (std::size_t e = 0; e < roller.tets.size(); e += 4)
        for (int k : {0, 2, 1, 3}) m.tets.push_back(roller.tets[e + static_cast<std::size_t>(k)] + base_nodes);
    ContactCandidateOptions options;
    options.max_gap_mm = 0.2;
    const auto found = fea_contact_candidates(m.points, m.tets, 4, kE, options);
    REQUIRE(found.error.empty());
    std::vector<double> force(m.points.size(), 0.0);
    std::vector<int> lid;
    for (int i = base_nodes; i < static_cast<int>(m.points.size() / 3); ++i)
        if (m.points[static_cast<std::size_t>(i) * 3 + 2] > 39.9) lid.push_back(i);
    for (int i : lid) force[static_cast<std::size_t>(i) * 3 + 2] = -300.0 / static_cast<double>(lid.size());
    FeaContactReport report;
    const auto r = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, nodes_at_z(m, -8), force, 4, {},
                                            found.springs, FeaContactOptions{}, report);
    REQUIRE_MESSAGE(r.ok, r.error);
    const auto& g = report.groups.at(0);
    CHECK(g.contact_force_n == doctest::Approx(300.0).epsilon(0.01));
    CHECK(g.max_contact_pressure_mpa >= g.contact_force_n / g.contact_area_mm2 * (1 - 1e-12));
}

// In a grid with cells as small as the small faces, the large one would fill 400 million of them.
TEST_CASE("contact: a very large face beside very small ones is found without a huge table") {
    using chudware::sim::ContactFace;
    std::vector<double> points;
    std::vector<ContactFace> faces;
    const auto quad = [&](int body, double side, double z, double up) {
        ContactFace f;
        for (const auto& [x, y] : {std::pair{0.0, 0.0}, {side, 0.0}, {side, side}, {0.0, side}}) {
            f.nodes[static_cast<std::size_t>(f.count++)] = static_cast<int>(points.size() / 3);
            points.insert(points.end(), {x, y, z});
        }
        f.body = body;
        f.outward = Eigen::Vector3d(0, 0, up);
        f.size = side;
        faces.push_back(f);
    };
    quad(0, 1000.0, 0.0, 1.0);
    for (int i = 0; i < 3; ++i) quad(1, 0.05, 0.01, -1.0);
    using chudware::sim::ContactFaces;
    const ContactFaces both(points, faces, 0.02);
    const auto hits = both.across({0.02, 0.02, 0.01}, Eigen::Vector3d(0, 0, -1), both.faces()[1], 0.5);
    REQUIRE(hits.size() == 1);
    CHECK(hits[0].gap == doctest::Approx(0.01));
    CHECK(hits[0].face == &both.faces()[0]);
    double area = 0.0;
    both.shared(0.5, ContactFaces::Use::Contact, [&](const ContactFaces::Shared& piece) {
        CHECK(piece.low == &both.faces()[0]);
        for (const auto& p : piece.points) {
            CHECK(p.gap == doctest::Approx(0.01));
            area += p.area;
        }
    });
    CHECK(area == doctest::Approx(3 * 0.05 * 0.05));
}

TEST_CASE("heterogeneous bonded and contact bars reproduce series compliance") {
    Mesh m;
    add_box(m, 2, 2, 16, 0, 0, 0, 4, 4, 32);
    const size_t steel_elements = m.tets.size() / 4;
    const int steel_nodes = static_cast<int>(m.points.size() / 3);
    add_box(m, 2, 2, 16, 0, 0, 32, 4, 4, 32);
    chudware::sim::FeaMaterials materials;
    // nu=0 gives an exact uniaxial solution with all-DOF end fixtures.
    materials.materials = {{200000, 0, 500}, {70000, 0, 200}};
    materials.elem_material.assign(m.tets.size() / 4, 1);
    std::fill(materials.elem_material.begin(),
              materials.elem_material.begin() + steel_elements, 0);
    auto fixed = nodes_at_z(m, 0);
    auto top = nodes_at_z(m, 64);
    std::vector<double> forces(m.points.size(), 0);
    // Consistent uniform pressure on the triangulated top surface: derive each
    // triangle's area load rather than giving corners the same load as interiors.
    for (int j = 0; j < 2; ++j) for (int i = 0; i < 2; ++i) {
        const int n00 = top[j * 3 + i], n10 = top[j * 3 + i + 1];
        const int n01 = top[(j + 1) * 3 + i], n11 = top[(j + 1) * 3 + i + 1];
        for (int n : {n00, n10, n11, n00, n11, n01}) forces[n * 3 + 2] -= 40.0 / 3.0;
    }
    const double force = 320.0;
    const double analytic = force / 16.0 * (32.0 / 200000.0 + 32.0 / 70000.0);
    ContactCandidateOptions options;
    options.max_gap_mm = 0.01;
    options.penalty_scale = 10000;
    options.pair_modulus = [&](int a, int b) {
        return a < steel_nodes && b < steel_nodes ? 200000.0 : 70000.0;
    };
    const auto candidates = fea_contact_candidates(m.points, m.tets, 4, 200000, options);
    REQUIRE(candidates.error.empty());
    REQUIRE_FALSE(candidates.springs.empty());
    std::vector<chudware::sim::BondSpring> bonds;
    for (const auto& s : candidates.springs) {
        CHECK(s.k == doctest::Approx(chudware::sim::kContactStiffness * 70000 / s.h_mm * s.area_mm2 *
                                     options.penalty_scale));
        bonds.push_back({s.a, s.b, s.k});
    }
    for (bool contact : {false, true}) {
        FeaContactReport report;
        FeaStaticResult result = contact
            ? fea_static_solve_contact(m.points, m.tets, 200000, 0, 500, fixed,
                forces, 4, {}, candidates.springs, FeaContactOptions{}, report, {}, materials)
            : chudware::sim::fea_static_solve(m.points, m.tets, 200000, 0, 500,
                fixed, forces, 4, bonds, {}, materials);
        REQUIRE_MESSAGE(result.ok, result.error);
        if (contact) REQUIRE(report.converged);
        double displacement = 0;
        for (int n : top) displacement -= result.displacement[n * 3 + 2] / top.size();
        CHECK(displacement == doctest::Approx(analytic).epsilon(0.02));
        double steel_stress = 0, aluminium_stress = 0;
        int ns = 0, na = 0;
        for (int n : nodes_at_z(m, 32)) {
            if (n < steel_nodes) { steel_stress += result.von_mises[n]; ++ns; }
            else { aluminium_stress += result.von_mises[n]; ++na; }
        }
        steel_stress /= ns;
        aluminium_stress /= na;
        CHECK(steel_stress == doctest::Approx(aluminium_stress).epsilon(0.05));
        CHECK(steel_stress == doctest::Approx(force / 16).epsilon(0.05));
        // Aluminium governs at FoS=10; incorrectly using steel yield caps at 15.
        CHECK(result.min_fos == doctest::Approx(200.0 / (force / 16)).epsilon(0.02));
        std::printf("series %s: displacement %.9g analytic %.9g; interface VM steel %.9g aluminium %.9g\n",
                    contact ? "contact" : "bonded", displacement, analytic, steel_stress, aluminium_stress);
    }
}

TEST_CASE("contact: closed fit idealizes CAD clearance but remains unilateral") {
    Mesh m;
    constexpr double gap = 0.05, radius = 6.0, length = 2.4, force = 1500.0;
    add_tube(m, 2, 64, 4, 3.0, radius, 0, length, 0, 0);
    const int pin_nodes = static_cast<int>(m.points.size() / 3);
    add_tube(m, 2, 64, 4, radius + gap, 9.0, 0, length, 0, 0);
    struct Probe : chudware::sim::ContactGapProbe {
        bool gap_at(int, const double*, int, const double*, const double*, double& value) const override {
            value = gap;
            return true;
        }
    } probe;
    ContactCandidateOptions options;
    options.max_gap_mm = 0.2;
    options.gap_probe = &probe;
    options.closed_fit = true;
    auto candidates = fea_contact_candidates(m.points, m.tets, 4, kE, options);
    REQUIRE(candidates.error.empty());
    REQUIRE(candidates.closed_fit_pairs == static_cast<int>(candidates.springs.size()));
    CHECK(candidates.interface_h_mm / gap > 10);
    CHECK(candidates.interface_h_mm / gap < 16);
    CHECK(candidates.min_gap0_mm == doctest::Approx(gap));
    for (const auto& spring : candidates.springs) CHECK(spring.gap0_mm == 0);
    auto resolution = chudware::sim::fea_contact_resolution(candidates);
    CHECK(resolution.resolved);
    std::vector<int> fixed;
    std::vector<double> loads(m.points.size(), 0);
    for (int i = pin_nodes; i < static_cast<int>(m.points.size() / 3); ++i)
        if (std::hypot(m.points[i * 3], m.points[i * 3 + 1]) > 8.99) fixed.push_back(i);
    FeaContactOptions solver;
    solver.max_iterations = 100;
    const double full_bearing = force / (2 * radius * length);
    const double effective_radius = radius * (radius + gap) / gap;
    const double effective_modulus = kE / (2 * (1 - kNu * kNu));
    const double hertz_peak = std::sqrt(force / length * effective_modulus /
                                      (M_PI * effective_radius));
    for (double direction : {1.0, -1.0}) {
        CHECK_FALSE(chudware::sim::fea_contact_support_cone(
            candidates, 0, {direction * force, 0, 0}).excludes_load);
        for (int i = 0; i < pin_nodes; ++i) loads[i * 3] = direction * force / pin_nodes;
        FeaContactReport report;
        auto solved = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield,
            fixed, loads, 4, {}, candidates.springs, solver, report);
        REQUIRE(solved.ok);
        CHECK(solved.reaction_force_n[0] == doctest::Approx(-direction * force).epsilon(0.01));
        CHECK(report.active_nodes >= chudware::sim::kContactMinNodes);
        CHECK(report.active_pairs < report.candidate_pairs);
        REQUIRE(report.groups.size() == 1);
        CHECK(report.groups[0].force_n[0] * direction > 0);
        int wrong_side = 0;
        for (const auto& spring : candidates.springs) {
            const double relative = opening_along_normal(spring, solved.displacement);
            if (relative < -1e-10 && spring.normal[0] * direction < -0.1)
                ++wrong_side;
        }
        CHECK(wrong_side == 0);  // The formerly loaded side lifts off on reversal.
        CHECK(report.groups[0].max_contact_pressure_mpa >= full_bearing);
        CHECK(report.groups[0].max_contact_pressure_mpa <= hertz_peak);
        chudware::sim::fea_contact_resolution_after_solve(resolution, report.active_nodes,
            report.groups[0].contact_force_n, report.groups[0].contact_area_mm2);
        CHECK(resolution.resolved);
        std::printf("closed fit direction %.0f h/gap %.3f: %d/%d active, mean %.6g MPa, peak %.6g MPa"
                    " (full bearing %.6g, Hertz peak %.6g MPa)\n",
            direction, candidates.interface_h_mm / gap, report.active_pairs, report.candidate_pairs,
            report.groups[0].contact_force_n / report.groups[0].contact_area_mm2,
            report.groups[0].max_contact_pressure_mpa, full_bearing, hertz_peak);
    }
    options.closed_fit = false;
    auto resolved = fea_contact_candidates(m.points, m.tets, 4, kE, options);
    CHECK(resolved.closed_fit_pairs == 0);
    for (const auto& spring : resolved.springs) CHECK(spring.gap0_mm == doctest::Approx(gap));
    // A sparse solved patch is still refused with an actionable size.
    auto refusal = chudware::sim::fea_contact_resolution(resolved);
    chudware::sim::fea_contact_resolution_after_solve(refusal, 2, force, 0.1);
    CHECK_FALSE(refusal.resolved);
    CHECK(refusal.required_interface_size_mm ==
          doctest::Approx(std::max(4 * gap, 0.5 * refusal.h_interface_mm)));
}

TEST_CASE("contact: a clearance stays open unless closing it is asked for") {
    // Tight at one end, loose at the other: 0.02 mm at z = 0, 0.22 mm at z = 10.
    Mesh m;
    add_tube(m, 2, 32, 5, 3.0, 6.0, 0, 10.0, 0, 0);
    add_tube(m, 2, 32, 5, 6.1, 9.0, 0, 10.0, 0, 0);
    struct Probe : chudware::sim::ContactGapProbe {
        bool gap_at(int, const double* a, int, const double*, const double*, double& value) const override {
            value = 0.02 + 0.02 * a[2];
            return true;
        }
    } probe;
    ContactCandidateOptions options;
    options.max_gap_mm = 0.4;
    options.gap_probe = &probe;
    const auto open = fea_contact_candidates(m.points, m.tets, 4, kE, options);
    REQUIRE(open.error.empty());
    REQUIRE(open.springs.size() > 100);
    CHECK(open.interface_h_mm * 0.25 > 0.22);  // coarse enough that the mesh could close it all
    CHECK(open.closed_fit_pairs == 0);
    for (const auto& s : open.springs)
        CHECK(s.gap0_mm == doctest::Approx(0.02 + 0.02 * s.at.value()[2]));

    // Asked for, only the end tighter than the limit closes.
    options.closed_fit = true;
    options.closed_fit_gap_mm = 0.1;
    const auto closed = fea_contact_candidates(m.points, m.tets, 4, kE, options);
    REQUIRE(closed.springs.size() == open.springs.size());
    CHECK(closed.closed_fit_pairs > 0);
    CHECK(closed.closed_fit_pairs < static_cast<int>(closed.springs.size()));
    for (std::size_t i = 0; i < closed.springs.size(); ++i) {
        const double gap = open.springs[i].gap0_mm;
        CHECK(closed.springs[i].gap0_mm == doctest::Approx(gap < 0.1 ? 0.0 : gap));
    }
}

#ifdef CHUDWARE_WITH_POLYMESH
TEST_CASE("contact: a pin of flat facets that touches at a few points is refused") {
    using nlohmann::json;
    // Without CAD faces the pin and its bore are prisms. Pushed at its end the pin tilts and also wedges
    // itself by turning 3 degrees, which a round pin would not do: 0.97 mm in place of 0.69 mm.
    Mesh m;
    add_tube(m, 2, 32, 12, 3.0, 6.0, 0.0, 18.0, 0.0, 0.0);
    add_tube(m, 2, 32, 12, 6.3, 12.0, -6.0, 18.0, 0.0, 0.0);
    const auto faces = [&](double z) {
        json samples = json::array();
        for (int i : nodes_at_z(m, z))
            samples.push_back({m.points[i * 3], m.points[i * 3 + 1], m.points[i * 3 + 2]});
        return json{{"points", samples}, {"tol_mm", 0.001}};
    };
    const json packet = chudware::sim::fea_run_static(
        {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 4},
         {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", kYield}}},
         {"fixtures", json::array({faces(-6.0)})},
         {"loads", json::array({json{{"faces", faces(18.0)}, {"type", "force"}, {"vector", {20, 0, 0}}}})},
         {"contact", {{"max_gap_mm", 0.9}, {"max_iterations", 100}}}});
    INFO(packet.dump().substr(0, 3000));
    CHECK(packet["ok"] == false);
    CHECK(packet["error"].dump().find("surface node(s)") != std::string::npos);
}

TEST_CASE("contact: a loose pin that bites at its edges says its peak stress is not converged") {
    using nlohmann::json;
    // Pushed at its free end, the pin tilts in 0.3 mm of clearance and touches at two rims.
    Mesh m;
    add_tube(m, 2, 64, 12, 3.0, 6.0, 0.0, 18.0, 0.0, 0.0);
    add_tube(m, 2, 64, 12, 6.3, 10.0, -6.0, 18.0, 0.0, 0.0);
    const auto faces = [&](double z) {
        json samples = json::array();
        for (int i : nodes_at_z(m, z))
            samples.push_back({m.points[i * 3], m.points[i * 3 + 1], m.points[i * 3 + 2]});
        return json{{"points", samples}, {"tol_mm", 0.001}};
    };
    const json packet = chudware::sim::fea_run_static(
        {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 4},
         {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", kYield}}},
         {"fixtures", json::array({faces(-6.0)})},
         {"loads", json::array({json{{"faces", faces(18.0)}, {"type", "force"},
                                     {"vector", {1500, 0, 0}}}})},
         {"contact", {{"max_gap_mm", 0.8}, {"max_iterations", 100}}}});
    INFO(packet.dump().substr(0, 4000));
    REQUIRE(packet["ok"] == true);
    CHECK(packet["contact"]["edge_force_fraction"].get<double>() > 0.75);
    CHECK(packet["summary"]["peak_stress_converges"] == false);
    CHECK(packet["summary"]["max_von_mises_away_from_contact_edges_mpa"].get<double>() <
          packet["summary"]["max_von_mises_raw_mpa"].get<double>());
    CHECK(packet["warnings"].dump().find("contact_edge_peak") != std::string::npos);
    // Linear elements read contact stress far too low: no safety factor anywhere in the reply.
    CHECK(packet["summary"]["draft"].get<std::string>().find("not for a safety factor") != std::string::npos);
    CHECK(packet["warnings"][0] == packet["summary"]["draft"]);
    for (const char* key : {"min_fos", "min_fos_raw", "min_fos_tresca", "min_fos_rankine"})
        CHECK_FALSE(packet["summary"].contains(key));
    for (const char* key : {"factor_of_safety", "element_factor_of_safety", "low_fos_regions"})
        CHECK_FALSE(packet.contains(key));
}
#endif

namespace {

struct ContactTrial {
    FeaStaticResult result;
    FeaContactReport report;
    bool refused(const char* words) const {
        return !result.ok && result.error.find(words) != std::string::npos;
    }
};

ContactTrial push_on(const Mesh& m, const std::vector<int>& fixed,
                     const std::vector<double>& forces, const ContactCandidateOptions& options,
                     int max_iterations = 100, int nodes_per_elem = 4,
                     double sideways = FeaContactOptions{}.tangential_stabilization) {
    const auto found = fea_contact_candidates(m.points, m.tets, nodes_per_elem, kE, options);
    REQUIRE(found.error.empty());
    REQUIRE_FALSE(found.springs.empty());
    FeaContactOptions solver;
    solver.max_iterations = max_iterations;
    solver.interface_h_mm = found.interface_h_mm;
    solver.tangential_stabilization = sideways;
    ContactTrial t;
    t.result = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, fixed, forces, nodes_per_elem, {},
                                        found.springs, solver, t.report);
    if (t.result.ok && t.report.converged) {
        // Every pair that overlaps must push: a pair left out makes the others carry its share.
        std::array<double, 3> pushes{};
        double scale = 0.0;
        for (const auto& s : found.springs) {
            const double push = -s.k * (s.gap0_mm + opening_along_normal(s, t.result.displacement));
            if (push <= 0.0) continue;
            scale += push;
            for (std::size_t c = 0; c < 3; ++c) pushes[c] += push * s.normal[c];
        }
        for (const auto& g : t.report.groups)
            for (std::size_t c = 0; c < 3; ++c) pushes[c] -= g.force_n[c];
        CHECK(std::hypot(pushes[0], pushes[1], pushes[2]) <= 1e-3 * scale);
    }
    return t;
}

// `force` shared by the nodes in the box from `low` to `high`.
void pull(const Mesh& m, std::vector<double>& forces, const std::array<double, 3>& low,
          const std::array<double, 3>& high, const std::array<double, 3>& force) {
    std::vector<std::size_t> nodes;
    for (std::size_t i = 0; i < m.points.size() / 3; ++i) {
        bool inside = true;
        for (std::size_t c = 0; c < 3; ++c)
            inside = inside && m.points[i * 3 + c] > low[c] - 1e-6 && m.points[i * 3 + c] < high[c] + 1e-6;
        if (inside) nodes.push_back(i);
    }
    REQUIRE_FALSE(nodes.empty());
    for (std::size_t n : nodes)
        for (std::size_t c = 0; c < 3; ++c) forces[n * 3 + c] += force[c] / nodes.size();
}

// The round surfaces themselves: the facets' own normals miss the axis.
struct RoundPinProbe : chudware::sim::ContactGapProbe {
    double r_pin, r_bore;
    RoundPinProbe(double pin, double bore) : r_pin(pin), r_bore(bore) {}
    bool gap_at(int, const double*, int, const double*, const double*, double& gap) const override {
        gap = r_bore - r_pin;
        return true;
    }
    bool push_line(int, const double* p, int, const double*, const double* toward,
                   std::array<double, 3>& direction) const override {
        const double r = std::hypot(p[0], p[1]);
        const double way = p[0] * toward[0] + p[1] * toward[1] > 0.0 ? 1.0 : -1.0;
        direction = {way * p[0] / r, way * p[1] / r, 0.0};
        return true;
    }
};

// The same mesh with nodes in the middle of every edge; for tubes around z, on the round surfaces.
Mesh quadratic(const Mesh& m, bool tubes) {
    Mesh out;
    out.points = m.points;
    std::map<std::pair<int, int>, int> middles;
    constexpr int edges[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
    for (std::size_t e = 0; e < m.tets.size(); e += 4) {
        for (int v = 0; v < 4; ++v) out.tets.push_back(m.tets[e + v]);
        for (const auto& edge : edges) {
            const int a = m.tets[e + edge[0]], b = m.tets[e + edge[1]];
            const auto [at, added] = middles.try_emplace(
                std::minmax(a, b), static_cast<int>(out.points.size() / 3));
            if (added) {
                const double *p = &m.points[a * 3], *q = &m.points[b * 3];
                const double x = p[0] + q[0], y = p[1] + q[1];
                const double out_by = tubes ? (std::hypot(p[0], p[1]) + std::hypot(q[0], q[1])) / std::hypot(x, y) : 1.0;
                for (double c : {0.5 * out_by * x, 0.5 * out_by * y, 0.5 * (p[2] + q[2])})
                    out.points.push_back(c);
            }
            out.tets.push_back(at->second);
        }
    }
    return out;
}

// The energy in the glue when the whole model turns and shifts, as a share of the sum of its parts.
double glue_against_turning(const Mesh& m, const std::vector<chudware::sim::BondSpring>& glue) {
    const Eigen::Vector3d turn(0.7, -0.4, 0.5), shift(0.3, 0.2, -0.6);
    const auto moved = [&](int n) { return Eigen::Vector3d(turn.cross(Eigen::Vector3d::Map(&m.points[n * 3])) + shift); };
    double energy = 0.0, parts = 0.0;
    for (const auto& s : glue)
        s.stiffness([&](int row, int i, int column, int j, double k) {
            const double e = k * moved(row)(i) * moved(column)(j);
            energy += e;
            parts += std::abs(e);
        });
    return std::abs(energy) / parts;
}

constexpr const char* kTipsWords = "tips over or slides away";
constexpr const char* kSqueezeWords = "more than 100 times the load";

}  // namespace

// A square column of two halves under an eccentric push: far from its ends the pressure is F/A + M x/I, highest at a rim.
TEST_CASE("contact: the highest pressure at the rim of a face is read at the rim, not averaged with what lies inside") {
    for (const int across : {3, 4, 6}) {
        Mesh m;
        add_box(m, across, across, 2 * across, 0, 0, 0, 20, 20, 40);
        add_box(m, across, across, 2 * across, 0, 0, 40, 20, 20, 40);
        m = quadratic(m, false);
        const auto cand = fea_contact_candidates(m.points, m.tets, 10, kE, {});
        REQUIRE_MESSAGE(cand.error.empty(), cand.error);
        std::vector<double> forces(m.points.size(), 0.0);
        const std::vector<int> top = nodes_at_z(m, 80.0);
        double push = 0.0, moment = 0.0;
        for (int nid : top) {
            const double x = m.points[static_cast<std::size_t>(nid) * 3] - 10.0, f = 1000.0 * (1.0 + 0.05 * x) / static_cast<double>(top.size());
            forces[static_cast<std::size_t>(nid) * 3 + 2] = -f;
            push += f;
            moment += f * x;
        }
        const double exact = push / 400.0 + moment * 10.0 / (20.0 * 8000.0 / 12.0);
        FeaContactReport report;
        const FeaStaticResult r = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, nodes_at_z(m, 0.0), forces, 10, {},
                                                           cand.springs, FeaContactOptions{}, report);
        REQUIRE_MESSAGE(r.ok, r.error);
        REQUIRE(report.groups.size() == 1);
        const double off = report.groups[0].max_contact_pressure_mpa / exact - 1.0;
        MESSAGE("elements across ", across, ": ", 100.0 * off, " % off, said ", 100.0 * report.groups[0].peak_pressure_loss, " % low");
        CHECK(std::abs(off) < 0.005);  // 1.5 % when the points right at the rim are read alone
    }
}

TEST_CASE("glued faces with different meshes pass on an even pull evenly") {
    // 100 MPa through two blocks whose meshes do not fit together. Every point must read 100 MPa.
    for (const auto [upper, gap] : {std::pair{3, 0.0}, std::pair{4, 0.0}, std::pair{5, 0.3}, std::pair{8, 0.3}}) {
        CAPTURE(upper);
        CAPTURE(gap);
        Mesh m;
        add_box(m, 3, 3, 3, 0, 0, 0, 10, 10, 10);
        add_box(m, upper, upper, upper, 0, 0, 10 + gap, 10, 10, 10);
        for (std::size_t i = 0; i < m.points.size(); i += 3) {  // and the joint is tilted in space
            const double y = m.points[i + 1], z = m.points[i + 2];
            m.points[i + 1] = 0.8 * y - 0.6 * z;
            m.points[i + 2] = 0.6 * y + 0.8 * z;
        }
        m = quadratic(m, false);
        ContactCandidateOptions options;
        options.max_gap_mm = 0.5;
        options.default_interface = chudware::sim::InterfaceKind::Bonded;
        const auto joint = fea_contact_candidates(m.points, m.tets, 10, kE, options);
        REQUIRE_MESSAGE(joint.error.empty(), joint.error);
        double area = 0.0;
        for (const auto& s : joint.bonded) area += s.area_mm2;
        CHECK(area == doctest::Approx(100.0));

        CHECK(glue_against_turning(m, joint.bond_springs) < 1e-12);

        const double along[3] = {0.0, -0.6, 0.8};
        std::vector<double> force(m.points.size(), 0.0);
        for (std::size_t e = 0; e < m.tets.size(); e += 10) {
            const int* el = &m.tets[e];
            static const int face[4][6] = {{0, 1, 2, 4, 5, 6}, {0, 1, 3, 4, 9, 7}, {1, 2, 3, 5, 8, 9}, {0, 2, 3, 6, 8, 7}};
            for (const auto& f : face) {
                const auto height = [&](int n) {
                    return along[1] * m.points[el[n] * 3 + 1] + along[2] * m.points[el[n] * 3 + 2];
                };
                for (const double end : {0.0, 20.0 + gap}) {
                    if (std::abs(height(f[0]) - end) + std::abs(height(f[1]) - end) + std::abs(height(f[2]) - end) > 1e-6) continue;
                    const auto at = [&](int n) { return Eigen::Vector3d(Eigen::Vector3d::Map(&m.points[el[n] * 3])); };
                    const double a = 0.5 * (at(f[1]) - at(f[0])).cross(at(f[2]) - at(f[0])).norm();
                    for (int k = 3; k < 6; ++k)  // an even pull on a quadratic face sits on its mid-edge nodes
                        for (int c = 0; c < 3; ++c) force[el[f[k]] * 3 + c] += (end > 10.0 ? 100.0 : -100.0) * a / 3.0 * along[c];
                }
            }
        }
        std::vector<int> held;
        const Eigen::Vector3d corners[3] = {{0, 0, 0}, {10, 0, 0}, {0, 8, 6}};
        for (const auto& corner : corners)
            for (int i = 0; i < static_cast<int>(m.points.size() / 3); ++i)
                if ((Eigen::Vector3d::Map(&m.points[i * 3]) - corner).norm() < 1e-6) held.push_back(i);
        REQUIRE(held.size() == 3);
        const std::vector<int> rollers = {held[1] * 3 + 1, held[1] * 3 + 2, held[2] * 3 + 1};  // against turning
        const auto r = chudware::sim::fea_static_solve(m.points, m.tets, kE, 0.0, kYield, {held[0]}, force, 10,
                                                       joint.bond_springs, {}, {}, rollers);
        REQUIRE_MESSAGE(r.ok, r.error);
        CHECK(*std::min_element(r.von_mises.begin(), r.von_mises.end()) == doctest::Approx(100.0).epsilon(0.001));
        CHECK(*std::max_element(r.von_mises.begin(), r.von_mises.end()) == doctest::Approx(100.0).epsilon(0.001));
    }
}

TEST_CASE("glued faces cover a round joint once, whichever mesh is finer") {
    // Flat facets of 12 and 31 sides that cut into each other, or leave a gap.
    for (const double clearance : {0.0, 0.02}) {
        Mesh m;
        add_tube(m, 1, 12, 2, 5.0, 8.0, 0.0, 6.0, 0.0, 0.0);
        add_tube(m, 1, 31, 5, 2.0, 5.0 - clearance, 0.0, 6.0, 0.0, 0.0);
        ContactCandidateOptions options;
        options.max_gap_mm = 0.05;
        options.default_interface = chudware::sim::InterfaceKind::Bonded;
        const auto joint = fea_contact_candidates(m.points, m.tets, 4, kE, options);
        REQUIRE_MESSAGE(joint.error.empty(), joint.error);
        double area = 0.0;
        for (const auto& s : joint.bonded) {
            area += s.area_mm2;
        }
        CHECK(area == doctest::Approx(2.0 * M_PI * 5.0 * 6.0).epsilon(0.03));
        CHECK(glue_against_turning(m, joint.bond_springs) < 1e-12);
    }
}

TEST_CASE("contact: faces with different meshes pass on an even push evenly") {
    // 100 MPa through a joint. Points spread over each face for itself read up to 10.7 MPa wrong.
    for (const bool curved : {false, true})
        for (const auto [below, above] : {std::pair{3, 3}, {3, 4}, {3, 5}, {4, 7}}) {
            CAPTURE(curved);
            CAPTURE(below);
            CAPTURE(above);
            Mesh m;
            add_box(m, below, below, 2, 0, 0, 0, 10, 10, 10);
            add_box(m, above, above, 2, 0, 0, 10, 10, 10, 10);
            if (curved) m = quadratic(m, false);
            const auto where = [&](int axis, double at) {
                nlohmann::json points = nlohmann::json::array();
                for (std::size_t i = 0; i < m.points.size(); i += 3)
                    if (std::abs(m.points[i + static_cast<std::size_t>(axis)] - at) < 1e-9)
                        points.push_back({m.points[i], m.points[i + 1], m.points[i + 2]});
                return nlohmann::json{{"points", points}, {"tol_mm", 1e-4}};
            };
            nlohmann::json fixtures = nlohmann::json::array();
            for (int axis = 0; axis < 3; ++axis) {
                auto side = where(axis, 0.0);
                side["dofs"] = nlohmann::json::array({axis});
                fixtures.push_back(side);
            }
            const auto out = chudware::sim::fea_run_static(
                {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", curved ? 10 : 4},
                 {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", 1000.0}}}, {"fixtures", fixtures},
                 {"loads", {{{"type", "pressure"}, {"magnitude", 100.0}, {"faces", where(2, 20.0)}}}},
                 {"interfaces", {{"default", "contact"}}}, {"contact", {{"max_gap_mm", 0.05}}}});
            INFO(out.value("error", std::string()));
            REQUIRE(out["ok"] == true);
            double worst = 0.0;
            for (const auto& s : out["stress_zz"]) worst = std::max(worst, std::abs(s.get<double>() + 100.0));
            CHECK(worst < 0.01);
            CHECK(out["contact"]["pairs"][0]["contact_area_mm2"].get<double>() == doctest::Approx(100.0).epsilon(1e-6));
        }
}

TEST_CASE("glued rings carry pressure like one ring") {
    // 100 MPa inside a ring of 10 to 20 mm radius that is glued together at 15 mm, against Lame.
    for (const auto [inner, outer, gap] :
         {std::tuple{32, 32, 0.0}, std::tuple{32, 52, 0.0}, std::tuple{48, 28, 0.0}, std::tuple{32, 52, 0.1}}) {
        CAPTURE(inner);
        CAPTURE(outer);
        CAPTURE(gap);
        Mesh m;
        add_tube(m, inner / 12, inner, 1, 10.0, 15.0, 0.0, 2.0, 0.0, 0.0);
        const double seam = double(m.points.size() / 3);
        add_tube(m, outer / 12, outer, 1, 15.0 + gap, 20.0 + gap, 0.0, 2.0, 0.0, 0.0);
        m = quadratic(m, true);
        std::vector<char> outside(m.points.size() / 3, 0);
        for (std::size_t e = 0; e < m.tets.size(); e += 10)
            for (int v = 0; v < 10; ++v) outside[m.tets[e + v]] = m.tets[e] >= seam;
        const auto where = [&](const std::function<bool(double, double, double)>& take) {
            nlohmann::json points = nlohmann::json::array();
            for (std::size_t i = 0; i < m.points.size(); i += 3)
                if (take(std::hypot(m.points[i], m.points[i + 1]), std::atan2(m.points[i + 1], m.points[i]), m.points[i + 2]))
                    points.push_back({m.points[i], m.points[i + 1], m.points[i + 2]});
            return nlohmann::json{{"points", points}, {"tol_mm", 1e-4}};
        };
        auto flat = where([](double, double, double z) { return z < 1e-9; });
        flat["dofs"] = {2};
        // Two points of the bore, one each way, stop it from drifting and turning.
        auto across = where([](double r, double a, double z) { return z < 1e-9 && r < 10.001 && std::abs(std::sin(a)) < 1e-9; });
        across["dofs"] = {1};
        auto along = where([](double r, double a, double z) { return z < 1e-9 && r < 10.001 && std::abs(std::cos(a)) < 1e-9; });
        along["dofs"] = {0};
        const auto out = chudware::sim::fea_run_static(
            {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 10},
             {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", 1000.0}}}, {"fixtures", {flat, across, along}},
             {"loads", {{{"type", "pressure"}, {"magnitude", 100.0}, {"faces", where([](double r, double, double) { return r < 10.001; })}}}},
             {"interfaces", {{"default", "bonded"}}}, {"contact", {{"max_gap_mm", 0.5}}}});
        INFO(out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        double worst = 0.0;
        for (std::size_t i = 0; i < outside.size(); ++i) {
            const double x = m.points[3 * i], y = m.points[3 * i + 1], r = std::hypot(x, y);
            if (std::abs(r - 15.0 - (outside[i] ? gap : 0.0)) > 1e-6) continue;
            const double c = x / r, s = y / r, xx = out["stress_xx"][i].get<double>(), yy = out["stress_yy"][i].get<double>(),
                         xy = out["stress_xy"][i].get<double>();
            const double grow = 400.0 / (r * r) * 100.0 / 3.0;
            worst = std::max({worst, std::abs(xx * c * c + yy * s * s + 2 * xy * c * s - (100.0 / 3.0 - grow)),
                              std::abs(xx * s * s + yy * c * c - 2 * xy * c * s - (100.0 / 3.0 + grow))});
        }
        MESSAGE("glued rings ", inner, " in ", outer, " gap ", gap, ": worst stress error at the joint ", worst, " MPa");
        CHECK(worst < 2.5);
    }
}

TEST_CASE("contact: a leaning block stands only above its limit") {
    // 1000 N down on a 20 mm foot, 500 N sideways into a wall that starts at 80 mm: without
    // friction the foot turns the block until the push is 60 mm up.
    Mesh m;
    add_box(m, 4, 4, 20, -10, -10, 0, 20, 20, 100);
    const int block = static_cast<int>(m.points.size() / 3);
    add_box(m, 6, 4, 2, -15, -10, -10, 30, 20, 10);
    add_box(m, 2, 4, 3, 10, -10, 80, 10, 20, 15);
    std::vector<int> fixed;
    for (int i = block; i < static_cast<int>(m.points.size() / 3); ++i)
        if (m.points[i * 3 + 2] < -9.99 || m.points[i * 3] > 19.99) fixed.push_back(i);
    ContactCandidateOptions options;
    options.max_gap_mm = 0.2;
    const auto run = [&](double height, double scale) {
        std::vector<double> forces(m.points.size(), 0.0);
        pull(m, forces, {-10, -10, 100}, {10, 10, 100}, {0, 0, -1000 * scale});
        // The push acts between two rows of nodes.
        const double below = std::floor(height / 5.0) * 5.0, share = (height - below) / 5.0;
        pull(m, forces, {-10, -10, below}, {-10, 10, below}, {500 * scale * (1 - share), 0, 0});
        pull(m, forces, {-10, -10, below + 5}, {-10, 10, below + 5}, {500 * scale * share, 0, 0});
        return push_on(m, fixed, forces, options);
    };
    for (double height : {62.0, 75.0}) {
        const auto t = run(height, 1.0);
        CHECK_MESSAGE(t.result.ok, height << ": " << t.result.error);
        CHECK_FALSE(t.report.tipping_unchecked);
    }
    for (double height : {58.0, 30.0}) CHECK(run(height, 1.0).refused(kTipsWords));
    // The size of the load does not matter, and no load is nothing to tip.
    CHECK(run(75.0, 1e-6).result.ok);
    CHECK(run(30.0, 1e-6).refused(kTipsWords));
    const auto idle = run(30.0, 0.0);
    CHECK_FALSE(idle.refused(kTipsWords));
    CHECK_FALSE(idle.refused(kSqueezeWords));
}

TEST_CASE("contact: a pin that tilts in its bore moves by the play, however few points touch") {
    // Pushed at its top end, the pin moves by the play one way at the rim of the bore (z = 10) and by
    // the play the other way at its lower end (z = -5). That alone moves its loaded end by `tilted`.
    constexpr double r_pin = 5.0, r_bore = 5.2, play = r_bore - r_pin;
    constexpr double tilted = play + 2.0 * play * 5.0 / 15.0;  // at z = 15
    for (int around : {12, 16, 22}) {
        Mesh m;
        add_tube(m, 2, around, 8, 2.0, r_pin, -5, 20, 0, 0);
        const int pin = static_cast<int>(m.points.size() / 3);
        add_tube(m, 2, around, 4, r_bore, 12.0, -10, 20, 0, 0);
        std::vector<int> fixed;
        std::vector<double> forces(m.points.size(), 0.0);
        int loaded = 0;
        for (int i = 0; i < pin; ++i) loaded += m.points[i * 3 + 2] > 14.99;
        for (int i = 0; i < static_cast<int>(m.points.size() / 3); ++i) {
            if (i >= pin && std::hypot(m.points[i * 3], m.points[i * 3 + 1]) > 11.99) fixed.push_back(i);
            if (i < pin && m.points[i * 3 + 2] > 14.99) forces[i * 3] = 10.0 / loaded;
        }
        const RoundPinProbe probe{r_pin, r_bore};
        ContactCandidateOptions options;
        options.max_gap_mm = 0.4;
        options.gap_probe = &probe;
        auto found = fea_contact_candidates(m.points, m.tets, 4, kE, options);
        REQUIRE(found.error.empty());
        // A meshed face gives the direction of a push to about 1e-4.
        int at = 0;
        for (auto& s : found.springs) {
            const double turn = 2e-4 * std::sin(2.4 * at++);
            s.normal = {s.normal[0] - turn * s.normal[1], s.normal[1] + turn * s.normal[0], s.normal[2]};
        }
        FeaContactOptions solver;
        solver.interface_h_mm = found.interface_h_mm;
        ContactTrial t;
        t.result = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield, fixed, forces, 4, {},
                                            found.springs, solver, t.report);
        REQUIRE_MESSAGE(t.result.ok, t.result.error);
        double along = 0.0, across = 0.0, overlap = 0.0;
        for (int i = 0; i < pin; ++i) {
            if (m.points[i * 3 + 2] < 14.99) continue;
            along = std::max(along, t.result.displacement[i * 3]);
            across = std::max(across, std::abs(t.result.displacement[i * 3 + 1]));
        }
        for (const auto& s : found.springs)
            overlap = std::max(overlap, -s.gap0_mm - opening_along_normal(s, t.result.displacement));
        INFO(around << " around, " << t.report.active_nodes << " touching nodes");
        CHECK(along == doctest::Approx(tilted).epsilon(0.05));
        CHECK(across < 0.05 * tilted);
        CHECK(overlap < 0.01 * play);
        // The estimate of what the few points leave open covers the real error and stays small.
        const auto off = [&](double yield) {
            return chudware::sim::fea_contact_point_error_mm(found, found.component[0], m.points, t.result.displacement,
                                                             kE, kNu, {yield, yield});
        };
        CHECK(off(kYield) > std::abs(along - tilted));
        CHECK(off(kYield) < 0.05 * along);
        CHECK(off(100.0 * kYield) > 2.0 * off(kYield));  // harder metal bears on a smaller spot
    }
}

TEST_CASE("contact: a slender plate on a narrow foot stands whatever the load") {
    // A 2 mm wide plate 40 mm tall comes down 0.6 mm onto a base, pushed 0.7 mm beside its middle.
    // Far softer contact than the real one would lay it flat on the way.
    constexpr double gap = 0.6;
    Mesh m;
    add_box(m, 4, 3, 10, -1, -5, gap, 2, 10, 40);
    const int plate = static_cast<int>(m.points.size() / 3);
    add_box(m, 8, 3, 2, -4, -5, -10, 8, 10, 10);
    std::vector<int> fixed;
    for (int i = plate; i < static_cast<int>(m.points.size() / 3); ++i)
        if (m.points[i * 3 + 2] < -9.99) fixed.push_back(i);
    ContactCandidateOptions options;
    options.max_gap_mm = 1.0;
    for (double load : {100.0, 1.0, 0.01}) {
        std::vector<double> forces(m.points.size(), 0.0);
        // 85 % on one long edge of the top and 15 % on the other: 0.7 mm beside the middle.
        pull(m, forces, {1, -5, 40 + gap}, {1, 5, 40 + gap}, {0, 0, -0.85 * load});
        pull(m, forces, {-1, -5, 40 + gap}, {-1, 5, 40 + gap}, {0, 0, -0.15 * load});
        const auto t = push_on(m, fixed, forces, options);
        REQUIRE_MESSAGE(t.result.ok, load << " N: " << t.result.error);
        REQUIRE(t.report.converged);
        CHECK(t.report.contact_iterations <= 25);
        REQUIRE(t.report.groups.size() == 1);
        CHECK(t.report.groups[0].contact_force_n == doctest::Approx(load).epsilon(1e-3));
        CHECK(t.result.max_disp_mm > 0.99 * gap);
        if (load <= 1.0) CHECK(t.result.max_disp_mm == doctest::Approx(gap).epsilon(0.02));
    }
}

TEST_CASE("contact: a ring turns on its pin unless the load passes through the pin") {
    constexpr double r_pin = 6.35, r_bore = 6.4;
    Mesh m;
    add_tube(m, 1, 24, 3, 3.0, r_pin, 0, 9, 0, 0);
    const int pin = static_cast<int>(m.points.size() / 3);
    add_tube(m, 3, 31, 3, r_bore, 16.0, 0, 9, 0, 0);
    std::vector<int> fixed;
    for (int i = 0; i < pin; ++i)
        if (std::hypot(m.points[i * 3], m.points[i * 3 + 1]) < 3.01) fixed.push_back(i);
    const RoundPinProbe probe{r_pin, r_bore};
    ContactCandidateOptions options;
    options.max_gap_mm = 0.3;
    options.gap_probe = &probe;
    options.closed_fit = true;
    // `load` along +y on the whole ring, moved sideways by a couple.
    const auto run = [&](double lever, double along = 0.0, int max_iterations = 100, double load = 1000.0) {
        std::vector<double> forces(m.points.size(), 0.0);
        double square = 0.0;
        const int count = static_cast<int>(m.points.size() / 3) - pin;
        for (int i = pin; i < pin + count; ++i)
            square += m.points[i * 3] * m.points[i * 3] + m.points[i * 3 + 1] * m.points[i * 3 + 1];
        for (int i = pin; i < pin + count; ++i) {
            forces[i * 3] = -load * lever * m.points[i * 3 + 1] / square;
            forces[i * 3 + 1] = load / count + load * lever * m.points[i * 3] / square;
            forces[i * 3 + 2] = along / count;
        }
        return push_on(m, fixed, forces, options, max_iterations);
    };
    const auto held = run(0.0);
    CHECK_MESSAGE(held.result.ok, held.result.error);
    for (double lever : {1.0, 9.0}) CHECK(run(lever).refused(kTipsWords));

    // The ring crosses the open clearance and stops. A trace of turning or sliding load, which
    // nothing resists, must not show as movement, only as free motion.
    options.closed_fit = false;
    const auto moved = [](const ContactTrial& t) {
        return *std::max_element(t.result.disp_magnitude.begin(), t.result.disp_magnitude.end());
    };
    const auto seated = run(0.0);
    REQUIRE_MESSAGE(seated.result.ok, seated.result.error);
    CHECK(moved(seated) == doctest::Approx(r_bore - r_pin).epsilon(0.25));
    for (const auto& t : {run(0.05), run(0.0, 2.0)}) {
        REQUIRE_MESSAGE(t.result.ok, t.result.error);
        CHECK(moved(t) == doctest::Approx(moved(seated)).epsilon(0.02));
        CHECK(t.report.free_motion_mm > 0.2 * moved(seated));
    }
    CHECK(seated.report.contact_iterations <= 20);
    // A light load closes the same clearance and presses as hard as it is large.
    for (double share : {0.03, 0.001}) {
        const auto light = run(0.0, 0.0, 100, 1000.0 * share);
        REQUIRE_MESSAGE(light.report.converged, light.result.error);
        CHECK(light.report.contact_iterations <= 20);
        CHECK(moved(light) == doctest::Approx(r_bore - r_pin).epsilon(0.05));
        REQUIRE(light.report.groups.size() == 1);
        CHECK(light.report.groups[0].contact_force_n == doctest::Approx(1000.0 * share).epsilon(1e-3));
    }
    // The search is no shorter for a low limit: it finds the same state.
    const auto second = run(0.0, 0.0, 1);
    REQUIRE_MESSAGE(second.report.converged, second.result.error);
    CHECK(moved(second) == doctest::Approx(moved(seated)).epsilon(1e-3));
    REQUIRE(second.report.groups.size() == 1);
    // A pair that only just touches may count as open or closed.
    CHECK(std::abs(second.report.active_pairs - seated.report.active_pairs) <= 1);
    CHECK(second.report.groups[0].contact_force_n ==
          doctest::Approx(seated.report.groups[0].contact_force_n).epsilon(1e-3));
}

TEST_CASE("contact: the made-up sideways stiffness does not move the stress of a quadratic pin") {
    constexpr double r_pin = 6.35, r_bore = 6.4;
    Mesh linear;
    add_tube(linear, 2, 24, 3, 3.0, r_pin, 0, 9, 0, 0);
    const int linear_pin = static_cast<int>(linear.points.size() / 3);
    add_tube(linear, 3, 31, 4, r_bore, 16.0, 0, 9, 0, 0);
    const Mesh m = quadratic(linear, true);
    const int nodes = static_cast<int>(m.points.size() / 3);
    std::vector<int> fixed;
    std::vector<char> on_ring(static_cast<std::size_t>(nodes), 0);
    for (std::size_t e = 0; e < m.tets.size(); e += 10)
        if (m.tets[e] >= linear_pin)
            for (std::size_t v = 0; v < 10; ++v) on_ring[static_cast<std::size_t>(m.tets[e + v])] = 1;
    for (int i = 0; i < nodes; ++i)
        if (!on_ring[i] && std::hypot(m.points[i * 3], m.points[i * 3 + 1]) < 3.01) fixed.push_back(i);
    const RoundPinProbe probe{r_pin, r_bore};
    ContactCandidateOptions options;
    options.max_gap_mm = 0.3;
    options.gap_probe = &probe;
    // Pulled through the axis at 7 degrees, between the nodes of both surfaces.
    std::vector<double> forces(m.points.size(), 0.0);
    const double ring_nodes = static_cast<double>(std::count(on_ring.begin(), on_ring.end(), char{1}));
    double x_mean = 0.0, y_mean = 0.0;
    for (int i = 0; i < nodes; ++i)
        if (on_ring[i]) {
            x_mean += m.points[i * 3] / ring_nodes;
            y_mean += m.points[i * 3 + 1] / ring_nodes;
        }
    REQUIRE(std::hypot(x_mean, y_mean) < 1e-9);
    for (int i = 0; i < nodes; ++i)
        if (on_ring[i]) {
            forces[i * 3] = 1000.0 * std::cos(0.122) / ring_nodes;
            forces[i * 3 + 1] = 1000.0 * std::sin(0.122) / ring_nodes;
        }
    std::vector<double> peak, moved;
    for (double sideways : {1e-4, 1e-5, 1e-6}) {
        const auto t = push_on(m, fixed, forces, options, 100, 10, sideways);
        REQUIRE_MESSAGE(t.result.ok, sideways << ": " << t.result.error);
        peak.push_back(t.result.max_von_mises_raw_mpa);
        moved.push_back(*std::max_element(t.result.disp_magnitude.begin(), t.result.disp_magnitude.end()));
    }
    INFO("peaks " << peak[0] << " " << peak[1] << " " << peak[2] << ", movements " << moved[0] << " "
                  << moved[1] << " " << moved[2]);
    CHECK(peak[0] == doctest::Approx(peak[2]).epsilon(0.01));
    CHECK(peak[1] == doctest::Approx(peak[2]).epsilon(0.002));
    CHECK(moved[1] == doctest::Approx(moved[2]).epsilon(0.002));
}

TEST_CASE("contact: a shallow slot holds a lever until it must squeeze too hard") {
    // A tongue between two jaws, loaded down at its far end.
    const auto run = [](double width, double depth, double lever) {
        Mesh m;
        const int along = static_cast<int>(std::ceil(lever / 20.0));
        add_box(m, 2, 4, 2, 0, 0, 0, depth, width, 4);
        const int seat = static_cast<int>(m.points.size() / 3);
        // The free length shares the seat's end nodes.
        Mesh free_length;
        add_box(free_length, along, 4, 2, depth, 0, 0, lever, width, 4);
        std::vector<int> number(free_length.points.size() / 3);
        for (std::size_t i = 0; i < number.size(); ++i) {
            number[i] = -1;
            for (std::size_t j = 0; j < static_cast<std::size_t>(seat); ++j)
                if (std::hypot(m.points[j * 3] - free_length.points[i * 3],
                               m.points[j * 3 + 1] - free_length.points[i * 3 + 1],
                               m.points[j * 3 + 2] - free_length.points[i * 3 + 2]) < 1e-9)
                    number[i] = static_cast<int>(j);
            if (number[i] >= 0) continue;
            number[i] = static_cast<int>(m.points.size() / 3);
            m.points.insert(m.points.end(), free_length.points.begin() + i * 3,
                            free_length.points.begin() + i * 3 + 3);
        }
        for (int n : free_length.tets) m.tets.push_back(number[static_cast<std::size_t>(n)]);
        const int jaws = static_cast<int>(m.points.size() / 3);
        add_box(m, 2, 4, 2, 0, 0, -4, depth, width, 4);
        add_box(m, 2, 4, 2, 0, 0, 4, depth, width, 4);
        std::vector<int> fixed;
        for (int i = jaws; i < static_cast<int>(m.points.size() / 3); ++i)
            if (m.points[i * 3 + 2] < -3.99 || m.points[i * 3 + 2] > 7.99) fixed.push_back(i);
        std::vector<double> forces(m.points.size(), 0.0);
        pull(m, forces, {depth + lever, 0, 0}, {depth + lever, width, 4}, {0, 0, -10});
        ContactCandidateOptions options;
        options.max_gap_mm = 0.1;
        return push_on(m, fixed, forces, options);
    };
    for (const auto& t : {run(10, 3, 60), run(10, 3, 500)}) {
        CHECK_MESSAGE(!t.refused(kSqueezeWords), t.result.error);
        CHECK_MESSAGE(!t.refused(kTipsWords), t.result.error);
    }
    const auto wide = run(400, 2, 300);
    CHECK_MESSAGE(wide.refused(kSqueezeWords), wide.result.error);
}

TEST_CASE("contact: a stack too large for the tipping check says so") {
    Mesh m;
    const int cubes = 60;
    for (int i = 0; i < cubes; ++i) add_box(m, 1, 1, 1, 0, 0, i, 1, 1, 1);
    ContactCandidateOptions options;
    options.max_gap_mm = 0.1;
    const auto found = fea_contact_candidates(m.points, m.tets, 4, kE, options);
    REQUIRE(found.error.empty());
    REQUIRE_FALSE(found.springs.empty());
    std::vector<double> forces(m.points.size(), 0.0);
    pull(m, forces, {0, 0, cubes}, {1, 1, cubes}, {0, 0, -1});
    const auto run = [&](std::size_t copies) {
        std::vector<chudware::sim::ContactSpring> springs;
        for (const auto& s : found.springs)
            for (std::size_t i = 0; i < copies; ++i) {
                springs.push_back(s);
                springs.back().k /= static_cast<double>(copies);
                springs.back().area_mm2 /= static_cast<double>(copies);
            }
        FeaContactReport report;
        const auto result = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield,
            nodes_at_z(m, 0.0), forces, 4, {}, springs, FeaContactOptions{}, report);
        CHECK_MESSAGE(result.ok, result.error);
        return report.tipping_unchecked;
    };
    CHECK_FALSE(run(1));
    // 6 rows a cube, 4 columns a pair, 50 million entries.
    CHECK(run(50000000 / (24 * (cubes - 1) * found.springs.size()) + 1));
}

TEST_CASE("contact: coarse closed bore settles a marginal off-axis bearing patch") {
    // Nonmatching 32/31-sector surfaces, a cantilevered pin, and a 0.0038-degree
    // off-axis load. The zero-threshold loop alternated two sets at iteration 6
    // (53/128 active pairs), despite balancing the load: the patch rim repeatedly
    // released and re-seated. Keep the geometry and load, not an iteration cap.
    Mesh m;
    add_tube(m, 2, 32, 4, 3.0, 6.0, 0.0, 15.0, 0.0, 0.0);
    const int pin_nodes = static_cast<int>(m.points.size() / 3);
    add_tube(m, 2, 31, 4, 6.05, 9.0, -5.0, 15.0, 0.0, 0.0);
    struct Probe : chudware::sim::ContactGapProbe {
        bool gap_at(int, const double*, int, const double*, const double*, double& gap) const override {
            gap = 0.05;
            return true;
        }
    } probe;
    ContactCandidateOptions options;
    options.max_gap_mm = 0.3;
    options.penalty_scale = 0.5;
    options.gap_probe = &probe;
    options.closed_fit = true;
    const auto candidates = fea_contact_candidates(m.points, m.tets, 4, kE, options);
    REQUIRE(candidates.error.empty());
    REQUIRE(candidates.closed_fit_pairs == static_cast<int>(candidates.springs.size()));
    std::vector<int> fixed;
    std::vector<double> loads(m.points.size(), 0.0);
    for (int i = pin_nodes; i < static_cast<int>(m.points.size() / 3); ++i)
        if (m.points[i * 3 + 2] < -4.99) fixed.push_back(i);
    for (int i = 0; i < pin_nodes; ++i)
        if (m.points[i * 3 + 2] > 14.99) {
            loads[i * 3] = 1500.0 / 96;
            loads[i * 3 + 1] = 0.1 / 96;
        }
    FeaContactOptions solver;
    solver.max_iterations = 100;
    solver.interface_h_mm = candidates.interface_h_mm;
    FeaContactReport report;
    const auto result = fea_static_solve_contact(m.points, m.tets, kE, kNu, kYield,
        fixed, loads, 4, {}, candidates.springs, solver, report);
    REQUIRE_MESSAGE(result.ok, result.error);
    REQUIRE(report.converged);
    CHECK(result.equilibrium_error_pct < 0.01);
    CHECK(result.reaction_force_n[0] == doctest::Approx(-1500.0).epsilon(0.001));
    CHECK(result.reaction_force_n[1] == doctest::Approx(-0.1).epsilon(0.001));
    REQUIRE(report.groups.size() == 1);
    CHECK(report.groups[0].force_n[0] == doctest::Approx(1500.0).epsilon(0.01));
    CHECK(report.tangential_force_fraction < 0.01);
    CHECK(report.active_nodes >= chudware::sim::kContactMinNodes);
    CHECK(report.active_pairs < report.candidate_pairs);
    std::printf("coarse off-axis bore: iterations=%d cycles_broken=%d active=%d/%d "
                "tol_g=%.9g mm tol_f=%.9g N Rx=%.9g N\n",
        report.contact_iterations, report.cycles_broken, report.active_pairs,
        report.candidate_pairs, report.hysteresis_tol_g_mm, report.hysteresis_tol_f_n,
        result.reaction_force_n[0]);
}

TEST_CASE("contact: an open saddle cannot carry a load outside its normal cone") {
    chudware::sim::ContactCandidateSet candidates;
    candidates.component = {0, 1};
    candidates.n_components = 2;
    candidates.group_components = {{0, 1}};
    for (int i = 0; i <= 30; ++i) {
        const double angle = (-43.5 + 87.0 * i / 30) * M_PI / 180;
        chudware::sim::ContactSpring spring;
        spring.a = 0;
        spring.b = 1;
        spring.group = 0;
        spring.normal = {std::cos(angle), 0, std::sin(angle)};
        candidates.springs.push_back(spring);
    }
    const auto transverse = chudware::sim::fea_contact_support_cone(
        candidates, 0, {0, 0, -1446});
    CHECK(transverse.excludes_load);
    CHECK(transverse.separating_axis == 0);
    CHECK(transverse.normal_max[0] < -0.7);
    CHECK(transverse.supported_arc_deg == doctest::Approx(87));
    // The saddle can oppose a load into its seat, but never one pulling away.
    CHECK_FALSE(chudware::sim::fea_contact_support_cone(
        candidates, 0, {1446, 0, 0}).excludes_load);
    CHECK(chudware::sim::fea_contact_support_cone(
        candidates, 0, {-1446, 0, 0}).excludes_load);
    // An opposing seat restores the missing reaction; this sufficient refusal
    // must not declare that two-sided bearing geometrically impossible.
    candidates.springs.front().normal = {-1, 0, 0};
    CHECK_FALSE(chudware::sim::fea_contact_support_cone(
        candidates, 0, {0, 0, -1446}).excludes_load);
}

TEST_CASE("ICCG: heterogeneous bonded bars preserve direct displacements stresses and reactions") {
    Mesh m;
    add_box(m, 2, 2, 4, 0, 0, 0, 4, 4, 8);
    const size_t first_elements = m.tets.size() / 4;
    const int first_nodes = static_cast<int>(m.points.size() / 3);
    const auto lower_interface = nodes_at_z(m, 8);
    add_box(m, 2, 2, 4, 0, 0, 8, 4, 4, 8);
    chudware::sim::FeaMaterials materials;
    materials.materials = {{200000, 0, 500}, {70000, 0, 200}};
    materials.elem_material.assign(m.tets.size() / 4, 1);
    std::fill(materials.elem_material.begin(),
              materials.elem_material.begin() + first_elements, 0);
    std::vector<chudware::sim::BondSpring> bonds;
    for (size_t i = 0; i < lower_interface.size(); ++i)
        bonds.push_back({lower_interface[i], first_nodes + static_cast<int>(i), 1e6});
    const auto fixed = nodes_at_z(m, 0), top = nodes_at_z(m, 16);
    std::vector<double> loads(m.points.size(), 0.0);
    // Consistent triangular traction, with eccentric x loading to test moments.
    for (int j = 0; j < 2; ++j) for (int i = 0; i < 2; ++i) {
        const int a = top[j * 3 + i], b = top[j * 3 + i + 1];
        const int c = top[(j + 1) * 3 + i], d = top[(j + 1) * 3 + i + 1];
        for (int n : {a, b, d, a, d, c}) {
            loads[n * 3 + 2] -= 40.0 / 3.0;
            loads[n * 3] += 1.0;
        }
    }
    SolverEnvironment backend("CHUDWARE_FEA_SOLVER", "ldlt");
    const auto direct = chudware::sim::fea_static_solve(
        m.points, m.tets, kE, 0, 500, fixed, loads, 4, bonds, {}, materials);
    chudware::test::setEnvironment("CHUDWARE_FEA_SOLVER", "iccg");
    const auto iterative = chudware::sim::fea_static_solve(
        m.points, m.tets, kE, 0, 500, fixed, loads, 4, bonds, {}, materials);
    compare_linear_fields(iterative, direct);
    // Reassign the soft body: compliance must change, not merely copy table fields.
    materials.materials[1].E_mpa *= 2;
    const auto stiffer = chudware::sim::fea_static_solve(
        m.points, m.tets, kE, 0, 500, fixed, loads, 4, bonds, {}, materials);
    REQUIRE_MESSAGE(stiffer.ok, stiffer.error);
    CHECK(stiffer.max_disp_mm < iterative.max_disp_mm);
}

TEST_CASE("ICCG: changing unilateral bore active sets match direct contact and moments") {
    Mesh m;
    add_tube(m, 2, 16, 2, 3, 5, 0, 10, 0, 0);
    add_tube(m, 2, 16, 2, 5.1, 9, 0, 10, 0, 0);
    ContactCandidateOptions options;
    options.max_gap_mm = 0.4;
    const auto candidates = fea_contact_candidates(m.points, m.tets, 4, kE, options);
    REQUIRE(candidates.error.empty());
    std::vector<int> fixed, pin;
    for (int i = 0; i < static_cast<int>(m.points.size() / 3); ++i) {
        const double radius = std::hypot(m.points[i * 3], m.points[i * 3 + 1]);
        if (std::abs(radius - 9) < 1e-6) fixed.push_back(i);
        if (radius < 5.05) pin.push_back(i);
    }
    std::vector<double> loads(m.points.size(), 0.0);
    for (int n : pin) loads[n * 3] = 1500.0 / pin.size();
    SolverEnvironment backend("CHUDWARE_FEA_SOLVER", "ldlt");
    FeaContactReport direct_report, iterative_report;
    const auto direct = fea_static_solve_contact(
        m.points, m.tets, kE, kNu, kYield, fixed, loads, 4, {},
        candidates.springs, FeaContactOptions{}, direct_report);
    chudware::test::setEnvironment("CHUDWARE_FEA_SOLVER", "iccg");
    const auto iterative = fea_static_solve_contact(
        m.points, m.tets, kE, kNu, kYield, fixed, loads, 4, {},
        candidates.springs, FeaContactOptions{}, iterative_report);
    compare_linear_fields(iterative, direct);
    REQUIRE(iterative_report.converged);
    CHECK(iterative_report.active_pairs == direct_report.active_pairs);
    CHECK(iterative_report.active_pairs < iterative_report.candidate_pairs);
    CHECK(iterative_report.contact_iterations > 1);
    CHECK(iterative_report.tangential_force_fraction ==
          doctest::Approx(direct_report.tangential_force_fraction).epsilon(1e-5).scale(1e-8));
    REQUIRE(iterative_report.groups.size() == direct_report.groups.size());
    for (size_t i = 0; i < direct_report.groups.size(); ++i)
        CHECK(iterative_report.groups[i].contact_force_n ==
              doctest::Approx(direct_report.groups[i].contact_force_n).epsilon(2e-6));
}

TEST_CASE("ICCG: iteration exhaustion and cancellation never return a direct answer") {
    Mesh m;
    add_box(m, 3, 3, 8, 0, 0, 0, 4, 4, 20);
    const auto fixed = nodes_at_z(m, 0), top = nodes_at_z(m, 20);
    std::vector<double> loads(m.points.size(), 0.0);
    for (int n : top) loads[n * 3] = 100.0 / top.size();
    SolverEnvironment backend("CHUDWARE_FEA_SOLVER", "iccg");
    SolverEnvironment limit("CHUDWARE_FEA_ICCG_MAX_ITERATIONS", "1");
    const auto failed = chudware::sim::fea_static_solve(
        m.points, m.tets, kE, kNu, kYield, fixed, loads);
    CHECK_FALSE(failed.ok);
    CHECK(failed.displacement.empty());
    REQUIRE(failed.iterative.solves.size() == 2);  // the coarser model, then the incomplete factor
    for (const auto& solve : failed.iterative.solves) {
        CHECK(solve.iterations == 1);
        CHECK(solve.relative_residual > 1e-10);
    }
    const auto token = std::make_shared<std::atomic<bool>>(true);
    const auto cancelled = chudware::sim::fea_static_solve(
        m.points, m.tets, kE, kNu, kYield, fixed, loads, 4, {}, token);
    CHECK_FALSE(cancelled.ok);
    CHECK(cancelled.error.find("cancelled") != std::string::npos);
    CHECK(cancelled.displacement.empty());
}

// A thin blade in bending: the true residual bottoms out at the rounding floor of K*u, which must
// be accepted instead of reported as stagnation. The groups of nodes must be small here: 104 steps
// with 20 nodes in a group, 1880 with 80.
TEST_CASE("ICCG: four-node tets converge in few steps on a thin bending blade") {
    Mesh m;
    add_box(m, 10, 1, 60, 0, 0, 0, 20, 0.5, 60);
    const auto fixed = nodes_at_z(m, 0), tip = nodes_at_z(m, 60);
    std::vector<double> loads(m.points.size(), 0.0);
    for (int n : tip) loads[n * 3 + 1] = 1.0 / static_cast<double>(tip.size());
    SolverEnvironment backend("CHUDWARE_FEA_SOLVER", "ldlt");
    const auto direct = chudware::sim::fea_static_solve(
        m.points, m.tets, kE, 0.3, 500, fixed, loads, 4);
    REQUIRE_MESSAGE(direct.ok, direct.error);
    chudware::test::setEnvironment("CHUDWARE_FEA_SOLVER", "iccg");
    const auto iterative = chudware::sim::fea_static_solve(
        m.points, m.tets, kE, 0.3, 500, fixed, loads, 4);
    REQUIRE_MESSAGE(iterative.ok, iterative.error);
    REQUIRE(iterative.iterative.solves.size() == 1);
    MESSAGE("iterations " << iterative.iterative.solves[0].iterations << " residual "
            << iterative.iterative.solves[0].relative_residual << " floor "
            << iterative.iterative.solves[0].attained_floor);
    CHECK(iterative.solver == "CG(two-level)");
    CHECK(iterative.iterative.solves[0].iterations < 200);
    CHECK(iterative.max_disp_mm == doctest::Approx(direct.max_disp_mm).epsilon(1e-6));
}

// A plate that hangs on a pin with play is held by weak springs alone until the search for the
// touching points has found the seat. The incomplete factor gave up there on fine meshes.
TEST_CASE("ICCG: a plate that hangs loose on its pin takes few steps on every mesh") {
    for (const int fine : {1, 2}) {
        Mesh m;
        add_tube(m, 3 * fine, 24 * fine, 4 * fine, 2, 5, -4, 14, 0, -0.2);
        add_tube(m, 3 * fine, 24 * fine, 4 * fine, 5.2, 11, 0, 6, 0, 0);
        ContactCandidateOptions options;
        options.max_gap_mm = 0.5;
        const auto candidates = fea_contact_candidates(m.points, m.tets, 4, kE, options);
        REQUIRE(candidates.error.empty());
        std::vector<int> fixed, rim;
        for (int i = 0; i < static_cast<int>(m.points.size() / 3); ++i) {
            const double z = m.points[i * 3 + 2];
            if (z < -3.99 || z > 9.99) fixed.push_back(i);
            if (std::hypot(m.points[i * 3], m.points[i * 3 + 1]) > 10.99) rim.push_back(i);
        }
        std::vector<double> loads(m.points.size(), 0.0);
        for (int n : rim) loads[n * 3 + 1] = 300.0 / static_cast<double>(rim.size());
        SolverEnvironment backend("CHUDWARE_FEA_SOLVER", nullptr);
        FeaContactReport direct_report, iterative_report;
        const auto direct = fea_static_solve_contact(
            m.points, m.tets, kE, kNu, kYield, fixed, loads, 4, {},
            candidates.springs, FeaContactOptions{}, direct_report);
        chudware::test::setEnvironment("CHUDWARE_FEA_SOLVER", "iccg");
        const auto iterative = fea_static_solve_contact(
            m.points, m.tets, kE, kNu, kYield, fixed, loads, 4, {},
            candidates.springs, FeaContactOptions{}, iterative_report);
        REQUIRE_MESSAGE(direct.ok, direct.error);
        REQUIRE_MESSAGE(iterative.ok, iterative.error);
        CHECK(iterative.solver == "CG(two-level)");
        CHECK(iterative_report.contact_iterations > 3);
        CHECK(iterative_report.active_pairs == direct_report.active_pairs);
        CHECK(iterative.max_disp_mm == doctest::Approx(direct.max_disp_mm).epsilon(1e-5));
        CHECK(iterative.max_von_mises_mpa == doctest::Approx(direct.max_von_mises_mpa).epsilon(1e-5));
        int most = 0;
        for (const auto& step : iterative.iterative.solves) most = std::max(most, step.iterations);
        const auto elements = m.tets.size() / 4;
        MESSAGE(elements << " elements: at most " << most << " steps in "
                << iterative_report.contact_iterations << " contact steps");
        CHECK(most < 150);
    }
}

// Ten-node tets are preconditioned by a direct solve on their corner nodes. The number of
// steps must then stay small on a slender thin wall, where the incomplete factor needs
// about 10,000, and the answer must be the direct solver's. The first mesh has elements four
// times as long as the wall is thick: flat elements cost more steps, 144 against 48.
TEST_CASE("ICCG: ten-node tets converge in few steps on a slender thin blade") {
    for (const auto& [cells, limit] : {std::pair{30, 200}, std::pair{60, 80}}) {
        Mesh m;
        add_box(m, cells / 6, 1, cells, 0, 0, 0, 10, 0.5, 60);
        to_ten_nodes(m);
        const auto fixed = nodes_at_z(m, 0), tip = nodes_at_z(m, 60);
        std::vector<double> loads(m.points.size(), 0.0);
        for (int n : tip) loads[n * 3 + 1] = 1.0 / static_cast<double>(tip.size());
        SolverEnvironment backend("CHUDWARE_FEA_SOLVER", "ldlt");
        const auto direct = chudware::sim::fea_static_solve(
            m.points, m.tets, kE, 0.3, 500, fixed, loads, 10);
        chudware::test::setEnvironment("CHUDWARE_FEA_SOLVER", "iccg");
        const auto iterative = chudware::sim::fea_static_solve(
            m.points, m.tets, kE, 0.3, 500, fixed, loads, 10);
        REQUIRE_MESSAGE(iterative.ok, iterative.error);
        CHECK(iterative.solver == "CG(two-level)");
        CHECK(iterative.conditioning_warning.empty());
        REQUIRE(iterative.iterative.solves.size() == 1);
        const int steps = iterative.iterative.solves[0].iterations;
        MESSAGE(cells << " cells: " << steps << " steps, residual "
                << iterative.iterative.solves[0].relative_residual);
        CHECK(steps < limit);
        CHECK(iterative.max_disp_mm == doctest::Approx(direct.max_disp_mm).epsilon(1e-6));
        CHECK(iterative.max_von_mises_mpa == doctest::Approx(direct.max_von_mises_mpa).epsilon(1e-5));
    }
}

TEST_CASE("ICCG: ten-node contact keeps its preconditioner while the active set changes") {
    Mesh m;
    add_tube(m, 1, 16, 1, 3, 5, 0, 10, 0, 0);
    add_tube(m, 1, 16, 1, 5.1, 9, 0, 10, 0, 0);
    to_ten_nodes(m);
    ContactCandidateOptions options;
    options.max_gap_mm = 0.4;
    const auto candidates = fea_contact_candidates(m.points, m.tets, 10, kE, options);
    REQUIRE(candidates.error.empty());
    std::vector<int> fixed, pin;
    for (int i = 0; i < static_cast<int>(m.points.size() / 3); ++i) {
        const double radius = std::hypot(m.points[i * 3], m.points[i * 3 + 1]);
        if (radius > 8.7) fixed.push_back(i);
        if (radius < 5.05) pin.push_back(i);
    }
    std::vector<double> loads(m.points.size(), 0.0);
    for (int n : pin) loads[n * 3] = 1500.0 / static_cast<double>(pin.size());
    SolverEnvironment backend("CHUDWARE_FEA_SOLVER", "ldlt");
    FeaContactReport direct_report, iterative_report;
    const auto direct = fea_static_solve_contact(
        m.points, m.tets, kE, kNu, kYield, fixed, loads, 10, {},
        candidates.springs, FeaContactOptions{}, direct_report);
    chudware::test::setEnvironment("CHUDWARE_FEA_SOLVER", "iccg");
    const auto iterative = fea_static_solve_contact(
        m.points, m.tets, kE, kNu, kYield, fixed, loads, 10, {},
        candidates.springs, FeaContactOptions{}, iterative_report);
    REQUIRE_MESSAGE(iterative.ok, iterative.error);
    REQUIRE_MESSAGE(direct.ok, direct.error);
    CHECK(iterative.solver == "CG(two-level)");
    CHECK(iterative_report.contact_iterations > 1);
    CHECK(iterative_report.active_pairs == direct_report.active_pairs);
    double error = 0.0, reference = 0.0;
    for (size_t i = 0; i < direct.displacement.size(); ++i) {
        error += std::pow(iterative.displacement[i] - direct.displacement[i], 2);
        reference += std::pow(direct.displacement[i], 2);
    }
    CHECK(std::sqrt(error / reference) < 2e-6);
    CHECK(iterative.reaction_force_n[0] == doctest::Approx(direct.reaction_force_n[0]).epsilon(1e-6));
    CHECK(iterative.reaction_moment_nmm[1] == doctest::Approx(direct.reaction_moment_nmm[1]).epsilon(1e-6));
    CHECK(iterative.max_von_mises_mpa == doctest::Approx(direct.max_von_mises_mpa).epsilon(1e-5));
    for (const auto& step : iterative.iterative.solves) CHECK(step.iterations < 100);
}

// The corners of a large block can be too many to factor. Groups of nodes then take their place.
TEST_CASE("ICCG: ten-node tets with too many corners for the memory are solved with groups") {
    Mesh m;
    add_box(m, 24, 24, 24, 0, 0, 0, 60, 60, 60);
    to_ten_nodes(m);
    const auto fixed = nodes_at_z(m, 0), top = nodes_at_z(m, 60);
    std::vector<double> loads(m.points.size(), 0.0);
    for (int n : top) loads[n * 3] = 1000.0 / static_cast<double>(top.size());
    SolverEnvironment backend("CHUDWARE_FEA_SOLVER", "iccg");
    const auto roomy = chudware::sim::fea_static_solve(m.points, m.tets, kE, kNu, kYield, fixed, loads, 10);
    REQUIRE_MESSAGE(roomy.ok, roomy.error);
    REQUIRE(roomy.iterative.solves.size() == 1);
    // How much the process holds besides differs between systems, so the limit goes down from
    // what the solver counted until the corners no longer fit.
    static uint64_t budget;
    SolverEnvironment governor("CHUDWARE_GOVERNOR", "1");
    SolverEnvironment fraction("CHUDWARE_MEM_FRAC", "1");
    SolverEnvironment headroom("CHUDWARE_HEADROOM_GB", "0");
    const auto previous = chudware::governor::set_host_memory_probe(
        +[] { return chudware::governor::HostMem{budget, budget}; });
    chudware::sim::FeaStaticResult tight;
    budget = roomy.iterative.maximum_projected_peak_bytes;
    do {
        budget -= budget / 20;
        tight = chudware::sim::fea_static_solve(m.points, m.tets, kE, kNu, kYield, fixed, loads, 10);
    } while (tight.ok && tight.iterative.solves.size() == 1);
    chudware::governor::set_host_memory_probe(previous);
    REQUIRE_MESSAGE(tight.ok, tight.error);
    CHECK(tight.solver == "CG(two-level)");
    REQUIRE(tight.iterative.solves.size() == 2);
    CHECK_FALSE(tight.iterative.solves[0].converged);
    const uint64_t limit_mib = budget / 1048576;
    MESSAGE("limit " << limit_mib << " MiB: " << roomy.iterative.solves[0].iterations << " steps with the corners, "
            << tight.iterative.solves[1].iterations << " with groups");
    CHECK(tight.iterative.solves[1].iterations < 100);
    CHECK(tight.max_disp_mm == doctest::Approx(roomy.max_disp_mm).epsilon(1e-7));
    CHECK(tight.max_von_mises_mpa == doctest::Approx(roomy.max_von_mises_mpa).epsilon(1e-6));
}

// The coarse factorization is a strict test: a part nothing holds must not come back as solved.
TEST_CASE("ICCG: a part without supports is not reported as solved by the coarser model") {
    int nodes_per_elem = 4;
    SUBCASE("four-node tets") {}
    SUBCASE("ten-node tets") { nodes_per_elem = 10; }
    Mesh m;
    add_box(m, 2, 2, 4, 0, 0, 0, 4, 4, 8);
    if (nodes_per_elem == 10) to_ten_nodes(m);
    std::vector<double> loads(m.points.size(), 0.0);
    for (int n : nodes_at_z(m, 8)) loads[n * 3] = 1.0;
    SolverEnvironment backend("CHUDWARE_FEA_SOLVER", "iccg");
    SolverEnvironment limit("CHUDWARE_FEA_ICCG_MAX_ITERATIONS", "200");
    // One node held: free to turn about it.
    const auto r = chudware::sim::fea_static_solve(
        m.points, m.tets, kE, 0.3, 500, {0}, loads, nodes_per_elem);
    CHECK(r.solver != "CG(two-level)");
    CHECK((!r.ok || !r.conditioning_warning.empty()));
}

// A thin plate's stiffness graph is nearly two-dimensional, so its Cholesky factor
// fills far less than a solid's with the same element count. The element-count model,
// calibrated on a solid box, refused a 128 x 128 x 4 mm frame at any useful mesh size;
// the symbolic forecast must see the difference and stay below that model: about 0.4
// of it with CHOLMOD and 0.6 with the in-tree solver, whose update matrices count too.
// It is consulted only where that model refuses, i.e. at sizes like these (480k tet4):
// on small meshes its assembled-matrix terms dominate and it is the more conservative.
TEST_CASE("direct storage forecast sees a thin plate's two-dimensional fill") {
    Mesh plate, cube;
    add_box(plate, 200, 200, 2, 0, 0, 0, 200, 200, 2);
    add_box(cube, 43, 43, 43, 0, 0, 0, 100, 100, 100);
    const auto elements = [](const Mesh& m) { return m.tets.size() / 4; };
    REQUIRE(elements(cube) == doctest::Approx(elements(plate)).epsilon(0.05));
    const uint64_t plate_bytes = chudware::sim::fea_direct_storage_bytes(
        plate.tets, 4, plate.points.size() / 3);
    const uint64_t cube_bytes = chudware::sim::fea_direct_storage_bytes(
        cube.tets, 4, cube.points.size() / 3);
    const uint64_t model = chudware::governor::fea_peak_bytes(elements(plate), 4, 3);
    MESSAGE("plate " << plate_bytes / 1048576 << " MiB, cube " << cube_bytes / 1048576
            << " MiB, element-count model " << model / 1048576 << " MiB");
    REQUIRE(plate_bytes > 0);
    REQUIRE(cube_bytes > 0);
    CHECK(plate_bytes * 2 < cube_bytes);
    CHECK(plate_bytes < model);
    // A frequency study holds more beside its factor, and was refused at twice the element-count model. Measured on ten-node
    // elements with the in-tree solver, cubes of 101,901 and 184,372 nodes peaked at 8.0 GB of 9.9 and 18.6 of 21.0, a
    // tray of 127,711 nodes at 2.3 of 4.3: its bottom is held and so is not factored.
    const uint64_t swinging = chudware::sim::fea_modal_storage_bytes(plate.tets, 4, plate.points.size() / 3, 13);
    CHECK(swinging > plate_bytes);
    CHECK(swinging < 2 * model);
    CHECK(chudware::sim::fea_modal_storage_bytes({0, 1, 2, 7}, 4, 4, 13) == 0);
    // The springs of a bolt fill the stiffness in every copy that the study keeps of it, not only in the factor.
    std::vector<std::array<int, 2>> bolt;
    for (int i = 1; i < 1500; ++i)
        for (int j = 0; j < i; ++j) bolt.push_back({j, i});
    const std::size_t points = plate.points.size() / 3;
    const uint64_t factor = chudware::sim::fea_direct_storage_bytes(plate.tets, 4, points, bolt);
    CHECK(chudware::sim::fea_modal_storage_bytes(plate.tets, 4, points, 13, bolt) - factor > swinging - plate_bytes + 3 * 9 * 2 * 12 * bolt.size());
    CHECK(chudware::sim::fea_direct_storage_bytes({0, 1, 2, 7}, 4, 4) == 0);
}

TEST_CASE("modal: springs of a bolt with many nodes go into the stiffness as the same springs do one by one") {
    Mesh beam;
    add_box(beam, 12, 4, 4, 0, 0, 0, 120, 40, 40);
    const int nodes = static_cast<int>(beam.points.size() / 3);
    std::vector<int> held;
    for (int i = 0; i < nodes; ++i)
        if (beam.points[3 * i] < 1e-9) held.push_back(i);
    const auto frequencies = [&](int unused) {  // each row also names that many nodes without a share
        std::vector<chudware::sim::RowSpring> springs;
        for (int bolt = 0; bolt < 2; ++bolt)
            for (int r = 0; r < 6; ++r) {
                chudware::sim::RowSpring spring{{}, 1e5 * (r + 1)};
                for (int i = 0; i < 20 + unused; ++i)
                    for (int d = 0; d < 3; ++d)
                        spring.row.emplace_back(3 * (5 * bolt + i) + d, i < 20 ? std::sin(1.0 + i * (r + 1) + 2 * d + bolt) / 5 : 0.0);
                springs.push_back(std::move(spring));
            }
        const auto r = chudware::sim::fea_modal_solve(beam.points, beam.tets, 2e5, 0.3, 7.85, held, 4, 4, {}, {}, {}, {}, std::nullopt, std::nullopt, {}, 0.0, springs);
        REQUIRE_MESSAGE(r.ok, r.error);
        return r.freqs_hz;
    };
    const auto few = frequencies(0), many = frequencies(150);
    const auto none = chudware::sim::fea_modal_solve(beam.points, beam.tets, 2e5, 0.3, 7.85, held, 4, 4);
    CHECK(few[0] > 1.01 * none.freqs_hz[0]);
    for (std::size_t m = 0; m < 4; ++m) CHECK(many[m] == doctest::Approx(few[m]).epsilon(1e-9));
}

// Bond ties and contact candidates couple nodes that share no element, and the solver
// factors the graph with them in it. A pin-in-bore study's 4185 candidates doubled its
// factor, so a forecast of the bare mesh admitted a solve that peaked at twice the
// estimate. The forecast must grow with such couplings.
TEST_CASE("direct storage forecast counts couplings outside the elements") {
    Mesh cube;
    add_box(cube, 14, 14, 14, 0, 0, 0, 100, 100, 100);
    const int nodes = static_cast<int>(cube.points.size() / 3);
    std::vector<std::array<int, 2>> pairs;
    for (int i = 0; i < nodes / 2; i += 3) pairs.push_back({i, nodes - 1 - i});
    const uint64_t bare = chudware::sim::fea_direct_storage_bytes(cube.tets, 4, nodes);
    const uint64_t coupled =
        chudware::sim::fea_direct_storage_bytes(cube.tets, 4, nodes, pairs);
    MESSAGE("bare " << bare / 1024 << " KiB, with " << pairs.size() << " couplings "
            << coupled / 1024 << " KiB");
    REQUIRE(bare > 0);
    CHECK(coupled > bare);
    CHECK(chudware::sim::fea_direct_storage_bytes(cube.tets, 4, nodes, {{3, 3}}) == bare);
    CHECK(chudware::sim::fea_direct_storage_bytes(cube.tets, 4, nodes, {{0, nodes}}) == 0);
}

// fea_run falls back to ICCG through this scope when the direct factorization would
// not fit; it must select ICCG for this thread only, and only while it lives.
TEST_CASE("ICCG: the iterative solver scope selects ICCG without the environment") {
    SolverEnvironment backend("CHUDWARE_FEA_SOLVER", nullptr);
    Mesh m;
    add_box(m, 1, 1, 1, 0, 0, 0, 1, 1, 1);
    std::vector<double> loads(m.points.size(), 0.0);
    for (int n : nodes_at_z(m, 1)) loads[n * 3 + 2] = -1;
    CHECK_FALSE(chudware::sim::fea_static_uses_iccg());
    {
        const chudware::sim::FeaIterativeSolverScope scope;
        CHECK(chudware::sim::fea_static_uses_iccg());
        bool other_thread = true;
        std::thread([&] { other_thread = chudware::sim::fea_static_uses_iccg(); }).join();
        CHECK_FALSE(other_thread);
        const auto iterative = chudware::sim::fea_static_solve(
            m.points, m.tets, kE, kNu, kYield, nodes_at_z(m, 0), loads);
        REQUIRE(iterative.ok);
        CHECK(iterative.solver == "CG(two-level)");
    }
    CHECK_FALSE(chudware::sim::fea_static_uses_iccg());
    const auto direct = chudware::sim::fea_static_solve(
        m.points, m.tets, kE, kNu, kYield, nodes_at_z(m, 0), loads);
    REQUIRE(direct.ok);
    CHECK(direct.solver != "CG(two-level)");
}

// A solid part of 40,000 nodes and more goes to the iterative solver first, a sheet to the direct one. Pulled evenly between
// rollers both have an exact answer: movement F L / (E A), stress F / A.
TEST_CASE("large solids take the iterative solver, sheets the direct one, and both give the exact stretch") {
    SolverEnvironment backend("CHUDWARE_FEA_SOLVER", nullptr);
    const auto pull = [](int across, int thick, double depth, const char* solver, double force) {
        const double side = 60.0;
        Mesh m;
        add_box(m, across, across, thick, 0, 0, 0, side, side, depth);
        m = quadratic(m, false);
        REQUIRE(m.points.size() / 3 >= 40000);
        const auto at = [&](int axis, double value) {
            nlohmann::json out = nlohmann::json::array();
            for (std::size_t i = 0; i < m.points.size(); i += 3)
                if (std::abs(m.points[i + axis] - value) < 1e-9) out.push_back({m.points[i], m.points[i + 1], m.points[i + 2]});
            return out;
        };
        nlohmann::json study{{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 10},
                             {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", kYield}}}};
        for (int axis = 0; axis < 3; ++axis)
            study["fixtures"].push_back({{"points", at(axis, 0.0)}, {"tol_mm", 1e-3}, {"dofs", nlohmann::json::array({axis})}});
        study["loads"] = nlohmann::json::array({nlohmann::json{
            {"faces", {{"points", at(0, side)}, {"tol_mm", 1e-3}, {"face_normal", {1, 0, 0}}}}, {"type", "force"}, {"vector", {force, 0, 0}}}});
        const auto out = chudware::sim::fea_run_static(study);
        INFO(out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        const bool iterative = out.dump().find("CG(two-level)") != std::string::npos;
        CHECK(iterative == (std::string(solver) == "iterative"));
        const double stress = force / (side * depth), poisson = kNu * stress / kE;
        const double stretch = std::sqrt(std::pow(stress / kE * side, 2) + std::pow(poisson * side, 2) + std::pow(poisson * depth, 2));
        CHECK(out["summary"]["max_von_mises_mpa"].get<double>() == doctest::Approx(stress).epsilon(1e-4));
        CHECK(out["summary"]["max_disp_mm"].get<double>() == doctest::Approx(stretch).epsilon(1e-3));
    };
    pull(17, 17, 60.0, "iterative", 3.6e5);
    pull(60, 1, 1.0, "direct", 6e3);
    SolverEnvironment limit("CHUDWARE_FEA_ICCG_MAX_ITERATIONS", "3");
    pull(17, 17, 60.0, "direct", 3.7e5);  // where the iterative one gives up
}

// The fallback is only worth taking where the iterative bound grows slower than the
// direct factor: at the sizes the direct solver is refused for, ICCG must fit in a
// fraction of it.
TEST_CASE("ICCG: storage bound grows linearly and undercuts the direct estimate") {
    // Pairs per node: 13 on the 2 mm tet10 bracket (3.96M on 305k nodes), about 7 on tet4.
    const uint64_t small = chudware::sim::fea_iccg_storage_bytes(140000, 100000, 140000 * 13);
    const uint64_t large = chudware::sim::fea_iccg_storage_bytes(560000, 400000, 560000 * 13);
    CHECK(large > 3 * small);
    CHECK(large < 5 * small);
    CHECK(large < chudware::governor::fea_peak_bytes(400000, 10, 3) / 2);
    CHECK(chudware::sim::fea_iccg_storage_bytes(560000, 400000, 560000 * 7) < large);
}

// With ten-node tets only the corner nodes are factored: a thin plate then needs less than
// the incomplete factor and far less than the direct solver.
TEST_CASE("ICCG: ten-node storage forecast counts the factor of the corner nodes") {
    Mesh m;
    add_box(m, 60, 60, 2, 0, 0, 0, 120, 120, 2);
    to_ten_nodes(m);
    const uint64_t nodes = m.points.size() / 3, elements = m.tets.size() / 10;
    const uint64_t pairs = chudware::sim::fea_node_pairs(m.tets, 10, nodes);
    const uint64_t two = chudware::sim::fea_two_level_storage_bytes(m.tets, nodes, pairs);
    const uint64_t one = chudware::sim::fea_iccg_storage_bytes(nodes, elements, pairs);
    const uint64_t direct = chudware::sim::fea_direct_storage_bytes(m.tets, 10, nodes);
    MESSAGE(elements << " elements: two-level " << two / 1048576 << " MiB, incomplete factor " << one / 1048576
            << " MiB, direct " << direct / 1048576 << " MiB");
    REQUIRE(two > 0);
    CHECK(two < one);
    CHECK(2 * two < direct);
    // A tie far across the plate, on a middle node, counts as well.
    std::vector<std::array<int, 2>> ties;
    for (int i = 0; i < 400; ++i) ties.push_back({m.tets[i * 10 + 5], m.tets[m.tets.size() - 10 * i - 7]});
    CHECK(chudware::sim::fea_two_level_storage_bytes(m.tets, nodes, pairs, ties) > two);
    CHECK(chudware::sim::fea_two_level_storage_bytes({0, 1, 2, 3, 4, 5, 6, 7, 8, 10}, 10, 45) == 0);
}

// The pre-mesh bound counts the mesh's own adjacency: on a Kuhn-split box it must find
// exactly the pairs a direct count does.
TEST_CASE("ICCG: node pairs are the mesh's distinct element-sharing pairs") {
    Mesh m;
    add_box(m, 1, 1, 1, 0, 0, 0, 1, 1, 1);
    const uint64_t nodes = m.points.size() / 3;
    std::set<std::pair<int, int>> pairs;
    for (std::size_t e = 0; e < m.tets.size(); e += 4)
        for (int a = 0; a < 4; ++a)
            for (int b = 0; b < 4; ++b)
                if (m.tets[e + a] < m.tets[e + b]) pairs.insert({m.tets[e + a], m.tets[e + b]});
    CHECK(chudware::sim::fea_node_pairs(m.tets, 4, nodes) == pairs.size());
    CHECK(chudware::sim::fea_node_pairs({0, 1, 2, 7}, 4, 4) == 0);
}

TEST_CASE("ICCG: conservative governor refusal survives explicit iterative selection") {
    SolverEnvironment backend("CHUDWARE_FEA_SOLVER", "iccg");
    SolverEnvironment governor("CHUDWARE_GOVERNOR", "1");
    MemoryProbeScope memory(+[]() -> chudware::governor::HostMem {
        return {1024 * 1024, 1024 * 1024};
    });
    Mesh m;
    add_box(m, 1, 1, 1, 0, 0, 0, 1, 1, 1);
    std::vector<double> loads(m.points.size(), 0.0);
    for (int n : nodes_at_z(m, 1)) loads[n * 3 + 2] = -1;
    const auto result = chudware::sim::fea_static_solve(
        m.points, m.tets, kE, kNu, kYield, nodes_at_z(m, 0), loads);
    CHECK_FALSE(result.ok);
    CHECK(result.displacement.empty());
    CHECK(result.iterative.solves.empty());
    CHECK(result.iterative.projected_peak_bytes > chudware::governor::budget_bytes());
    // Selecting ICCG does not change the calibrated direct-mode policy.
    std::string error;
    CHECK_FALSE(chudware::governor::admit_fea(100000, 10, 3, "direct reference", error));
}

TEST_CASE("ICCG: memory lost after adjacency discovery refuses before matrix allocation") {
    SolverEnvironment backend("CHUDWARE_FEA_SOLVER", "iccg");
    SolverEnvironment governor("CHUDWARE_GOVERNOR", "1");
    static unsigned queries;
    queries = 0;
    MemoryProbeScope memory(+[]() -> chudware::governor::HostMem {
        if (++queries == 1) return {1ull << 40, 1ull << 40};
        return {1024 * 1024, 1024 * 1024};
    });
    Mesh m;
    add_box(m, 1, 1, 1, 0, 0, 0, 1, 1, 1);
    std::vector<double> loads(m.points.size(), 0.0);
    for (int n : nodes_at_z(m, 1)) loads[n * 3 + 2] = -1;
    const auto result = chudware::sim::fea_static_solve(
        m.points, m.tets, kE, kNu, kYield, nodes_at_z(m, 0), loads);
    CHECK_FALSE(result.ok);
    CHECK(result.displacement.empty());
    CHECK(result.iterative.solves.empty());
    CHECK(result.iterative.free_dofs == 12);
    CHECK(result.iterative.stored_nonzeros > 0);
    CHECK(result.iterative.projected_peak_bytes > chudware::governor::budget_bytes());
}

TEST_CASE("ICCG: cancellation arriving after admission discards the in-flight solve") {
    SolverEnvironment backend("CHUDWARE_FEA_SOLVER", "iccg");
    SolverEnvironment governor("CHUDWARE_GOVERNOR", "1");
    static chudware::sim::SimCancelToken token;
    static unsigned queries;
    token = std::make_shared<std::atomic<bool>>(false);
    queries = 0;
    MemoryProbeScope memory(+[]() -> chudware::governor::HostMem {
        // A deterministic external cancellation while the solver is running,
        // rather than a timing-sensitive sleeping thread or a pre-cancelled job.
        if (++queries >= 2) token->store(true, std::memory_order_relaxed);
        return {1ull << 40, 1ull << 40};
    });
    Mesh m;
    add_box(m, 2, 2, 3, 0, 0, 0, 4, 4, 6);
    std::vector<double> loads(m.points.size(), 0.0);
    for (int n : nodes_at_z(m, 6)) loads[n * 3 + 2] = -10;
    const auto result = chudware::sim::fea_static_solve(
        m.points, m.tets, kE, kNu, kYield, nodes_at_z(m, 0), loads, 4, {}, token);
    CHECK_FALSE(result.ok);
    CHECK(result.error.find("cancelled") != std::string::npos);
    CHECK(result.displacement.empty());
    token.reset();
}

#ifdef CHUDWARE_WITH_POLYMESH
// Two 20 mm thick steel rings clamped by one M10 bolt through the middle. The numbers they are
// held to come from statics (what the bolt gains and the joint loses must add up to the pull)
// and from the pressure-cone stiffness the hand calculator uses, not from an earlier run.
namespace {

struct BoltedRings {
    nlohmann::json study;
    explicit BoltedRings(int upper_segments = 32, int lower_radial = 10, bool collar = false,
                         bool quadratic_elements = false, double thickness = 20.0, int lower_segments = 32) {
        Mesh m;
        const int layers = thickness < 10.0 ? 2 : 5;
        add_tube(m, lower_radial, lower_segments, layers, 5.5, 20.0, 0.0, thickness, 0.0, 0.0);
        add_tube(m, 10, upper_segments, layers, 5.5, 20.0, thickness, thickness, 0.0, 0.0);
        if (collar) add_tube(m, 3, 32, 6, 20.0, 26.0, 8.0, 24.0, 0.0, 0.0);  // around both rings
        if (quadratic_elements) m = quadratic(m, true);
        study = {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", quadratic_elements ? 10 : 4},
                 {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", kYield}}},
                 {"fixtures", nlohmann::json::array({outer_ring(m, 0.0)})},
                 {"contact", {{"max_gap_mm", 0.05}, {"max_iterations", 60}}},
                 {"bolts", nlohmann::json::array({nlohmann::json{
                               {"head", {0, 0, 2 * thickness}}, {"nut", {0, 0, 0}}, {"size", "M10"},
                               {"grade", "8.8"}, {"preload_n", 20000}}})}};
        ring = outer_ring(m, 2 * thickness);
    }

    nlohmann::json run(double fx, double fz) {
        if (fx != 0.0 || fz != 0.0)
            study["loads"] = nlohmann::json::array({nlohmann::json{
                {"faces", ring}, {"type", "force"}, {"vector", {fx, 0, fz}}}});
        return chudware::sim::fea_run_static(study);
    }

private:
    nlohmann::json ring;

    static nlohmann::json outer_ring(const Mesh& m, double z) {
        nlohmann::json samples = nlohmann::json::array();
        for (int i : nodes_at_z(m, z))
            if (std::hypot(m.points[i * 3], m.points[i * 3 + 1]) > 14.0)
                samples.push_back({m.points[i * 3], m.points[i * 3 + 1], m.points[i * 3 + 2]});
        return {{"points", samples}, {"tol_mm", 0.001}};
    }
};

}  // namespace

TEST_CASE("bolts: tightening alone puts the preload in the bolt and in the joint") {
    auto out = BoltedRings().run(0, 0);
    INFO(out.value("error", std::string()));
    REQUIRE(out["ok"] == true);
    const auto& bolt = out["bolts"]["bolts"][0];
    CHECK(bolt["bolt_force_n"].get<double>() == doctest::Approx(20000).epsilon(1e-6));
    CHECK(out["bolts"]["clamped_faces"][0]["clamp_tightened_n"].get<double>() ==
          doctest::Approx(20000).epsilon(1e-3));
    CHECK(out["reactions"]["equilibrium_error_pct"].get<double>() < 0.1);
    CHECK(out["reactions"]["moment_error_pct"].get<double>() < 0.1);  // rounding is no lost moment
    CHECK(out["bolts"]["verdict"] == "draft");  // linear elements: never a pass
    // Shigley Eq. 8-20 for 40 mm of steel under an M10 head (d_w = 1.5 d): 2.6e6 N/mm.
    const double t = 40.0, d = 10.0, c = 0.5774;
    const double cone = c * M_PI * kE * d /
                        (2.0 * std::log(5.0 * (c * t + 0.5 * d) / (c * t + 2.5 * d)));
    CHECK(bolt["parts_stiffness_n_per_mm"].get<double>() == doctest::Approx(cone).epsilon(0.2));
    CHECK(out["bolts"]["not_checked"].size() == 5);
    // Bolt force over the washer's ring, 20 mm washer on an 11 mm hole at most.
    CHECK(bolt["head_pressure_mpa"].get<double>() > bolt["bolt_force_n"].get<double>() / (3.1416 / 4 * (20 * 20 - 11 * 11)));
}

// Two rings under one bolt on a very soft foot. The exact peak is that of benchmarks/machine_elements/bolted_discs.py.
TEST_CASE("bolts: the pressure at the hole is carried on to its edge, and what it still lacks is stated") {
    const double thickness = 10.0, exact = 90.6;
    BoltedRings rings(32, 10, false, true, thickness);
    Mesh m;
    add_tube(m, 5, 32, 3, 5.5, 20.0, 0.0, thickness, 0.0, 0.0);
    add_tube(m, 5, 32, 3, 5.5, 20.0, thickness, thickness, 0.0, 0.0);
    m = quadratic(m, true);
    rings.study["points"] = m.points;
    rings.study["tets"] = m.tets;
    nlohmann::json foot = nlohmann::json::array();
    for (int i : nodes_at_z(m, 0.0)) foot.push_back({m.points[i * 3], m.points[i * 3 + 1], 0.0});
    rings.study["fixtures"] = nlohmann::json::array({nlohmann::json{{"points", foot}, {"tol_mm", 0.001}, {"stiffness_n_mm", 100}}});
    const auto out = rings.run(0, 0);
    INFO(out.value("error", std::string()));
    REQUIRE(out["ok"] == true);
    const double off = 1.0 - out["contact"]["pairs"][0]["max_contact_pressure_mpa"].get<double>() / exact;
    const double stated = out["contact"]["pairs"][0]["peak_pressure_loss"].get<double>();
    MESSAGE("", 100.0 * off, " % low, said ", 100.0 * stated);
    CHECK(off > 0.0);
    CHECK(off < 0.055);  // 9.4 % when the points right at the edge are read alone, 6.8 % with a straight fit
    CHECK(stated > off);
    CHECK(stated < off + 0.03);
}

TEST_CASE("bolts: the stress under the head stays near the washer pressure, however fine the mesh") {
    for (const int segments : {32, 64}) {
        const auto out = BoltedRings(segments).run(0, 0);
        INFO(segments, " segments: ", out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        const double pressure = out["bolts"]["bolts"][0]["head_pressure_mpa"].get<double>();
        const auto& summary = out["summary"];
        CHECK(summary["max_von_mises_mpa"].get<double>() < 1.3 * pressure);
        CHECK(summary["max_von_mises_mpa"].get<double>() > 0.6 * pressure);
        // Nothing beside a bolt is left out of the peak.
        CHECK(summary["max_von_mises_raw_mpa"].get<double>() < 1.3 * pressure);
        CHECK(summary["max_von_mises_reduction"] == "node_averaged_excluding_fixture_ring2");
    }
}

TEST_CASE("bolts: the springs of a bolt act on every node under its head, and a sample of them is in the matrix") {
    // A disc of nodes 0.25 mm apart under the head and another under the nut.
    std::vector<double> points;
    for (const double z : {0.0, 20.0})
        for (double x = -8.0; x <= 8.0; x += 0.25)
            for (double y = -8.0; y <= 8.0; y += 0.25)
                if (const double r = std::hypot(x, y); r >= 5.5 && r <= 7.0) points.insert(points.end(), {x, y, z});
    std::vector<chudware::sim::BoltSpec> specs;
    std::string error;
    REQUIRE_MESSAGE(chudware::sim::parse_bolts({{{"head", {0, 0, 20}}, {"nut", {0, 0, 0}}, {"size", "M10"}}}, specs, error), error);
    const auto even = [&](const std::unordered_set<int>& nodes, const chudware::sim::BoltSeat*) {
        std::vector<double> area(points.size() / 3, 0.0);
        for (int n : nodes) area[static_cast<std::size_t>(n)] = 0.0625;
        return area;
    };
    const auto in_matrix = [&](std::size_t bolts, bool shaken) {
        chudware::sim::FeaBolt bolt;
        REQUIRE_MESSAGE(chudware::sim::seat_bolt(specs[0], points, even, chudware::sim::seat_nodes_in_matrix(bolts, shaken), bolt, error), error);
        CHECK(bolt.seat_nodes.size() == points.size() / 3);
        CHECK(bolt.nodes.size() == points.size() / 3);
        return bolt.in_matrix().nodes.size();
    };
    REQUIRE(points.size() / 6 > 800);
    REQUIRE(points.size() / 6 < 1100);
    CHECK(in_matrix(1, false) == 2 * 150);
    CHECK(in_matrix(1, true) == points.size() / 3);
    CHECK(in_matrix(4, true) == 2 * 550);
    CHECK(in_matrix(1000, true) == 2 * 150);
}

TEST_CASE("bolts: the mesh is finer under every head and nut, within a budget") {
    const auto seats = [](int count, bool tapped) {
        nlohmann::json bolts = nlohmann::json::array();
        for (int i = 0; i < count; ++i)
            bolts.push_back({{"head", {30.0 * i, 0, 10}}, {"nut", {30.0 * i, 0, 0}}, {"size", "M5"}, {"tapped", tapped}});
        std::vector<chudware::sim::BoltSpec> specs;
        std::string error;
        REQUIRE_MESSAGE(chudware::sim::parse_bolts(bolts, specs, error), error);
        return std::pair{specs[0].seat_radius, chudware::sim::finer_seats(specs)};
    };
    const auto [radius, one] = seats(1, false);
    CHECK(one.size_mm == doctest::Approx(radius / 6.0));
    bool head = false, nut = false;
    for (std::size_t i = 0; i < one.points.size(); i += 3) {
        const double r = std::hypot(one.points[i], one.points[i + 1]), z = one.points[i + 2];
        CHECK(r >= 2.5 - 1e-9);
        CHECK(r <= radius + one.size_mm + 1e-9);
        (z > 5.0 ? head : nut) = true;
        CHECK((std::abs(z) < 1e-9 || std::abs(z - 10.0) < 1e-9));
    }
    CHECK(head);
    CHECK(nut);
    const auto threaded = seats(1, true).second;  // a thread has no seat at its far end
    for (std::size_t i = 2; i < threaded.points.size(); i += 3) CHECK(threaded.points[i] == doctest::Approx(10.0));
    nlohmann::json bolt = {{{"head", {0, 0, 10}}, {"nut", {0, 0, 0}}, {"size", "M5"}}};
    std::vector<chudware::sim::BoltSpec> specs;
    std::string error;
    REQUIRE(chudware::sim::parse_bolts(bolt, specs, error));
    specs[0].joints_mm = {4.0};  // around the hole where the parts meet, until the seats would have to give way too far
    const auto joint = [](const chudware::sim::MeshLocalRefine& finer) {
        double widest = 0.0;
        for (std::size_t i = 0; i < finer.points.size(); i += 3)
            if (std::abs(finer.points[i + 2] - 6.0) < 1e-9) widest = std::max(widest, std::hypot(finer.points[i], finer.points[i + 1]));
        return widest;
    };
    CHECK(joint(chudware::sim::finer_seats(specs)) == doctest::Approx(2.5));
    CHECK(chudware::sim::finer_seats(specs).size_mm == doctest::Approx(one.size_mm));
    for (int count : {3, 4}) {
        const auto several = chudware::sim::finer_seats(std::vector(static_cast<std::size_t>(count), specs[0]));
        const double s = several.size_mm;
        CHECK(joint(several) >= 2.5);
        CHECK(s > one.size_mm);
        CHECK(s <= 1.5 * one.size_mm);
        const double cells = count * 2 * M_PI * (radius * radius + (2.5 + 2 * s) * (2.5 + 2 * s) - 2.5 * 2.5) / (s * s);
        CHECK(125.0 * cells == doctest::Approx(100000.0));
    }
    const auto five = chudware::sim::finer_seats(std::vector(5, specs[0]));
    CHECK(joint(five) == 0.0);
    CHECK(five.size_mm < chudware::sim::finer_seats(std::vector(4, specs[0])).size_mm);
    // A static study can have twice the nodes: up to eight such bolts keep the finer elements around the hole.
    for (int count : {3, 5, 8, 9})
        CHECK((joint(chudware::sim::finer_seats(std::vector(static_cast<std::size_t>(count), specs[0]), chudware::sim::kSeatElements,
                                                chudware::sim::kSeatNodesStatic)) > 0.0) == (count < 9));
    // Asked for more, it takes what those need and no more: up to seventeen of them.
    for (int count : {1, 8, 9, 12, 17, 18}) {
        const auto bolts = std::vector(static_cast<std::size_t>(count), specs[0]);
        const auto most = chudware::sim::finer_seats(bolts, chudware::sim::kSeatElements, chudware::sim::kSeatNodesMost);
        const auto before = chudware::sim::finer_seats(bolts, chudware::sim::kSeatElements, chudware::sim::kSeatNodesStatic);
        INFO(count, " bolts");
        CHECK((joint(most) > 0.0) == (count < 18));
        if (count < 9 || count > 17)
            CHECK(most.size_mm == doctest::Approx(before.size_mm));
        else
            CHECK(most.size_mm == doctest::Approx(1.5 * one.size_mm));  // four elements under each head
    }
    nlohmann::json fixed{{"bolts", bolt}}, sliding = fixed, yielding = fixed;
    sliding["contact"]["friction"] = 0.2;
    yielding["plasticity"]["enabled"] = true;
    for (nlohmann::json* study : {&fixed, &sliding, &yielding}) chudware::sim::allow_more_seat_nodes(*study);
    CHECK(fixed.value("bolt_seat_nodes", 0.0) == chudware::sim::kSeatNodesMost);
    // Between thin plates the edges of the holes get elements of half the size, where the study asks for them.
    CHECK(one.rim_points.empty());
    const auto halved = [&](double joint) {
        auto thin = std::vector(1, specs[0]);
        thin[0].joints_mm = {joint};
        return chudware::sim::finer_seats(thin, chudware::sim::kSeatElements, chudware::sim::kSeatNodesStatic, true);
    };
    const auto rims = halved(5.0);
    CHECK(rims.rim_size_mm == doctest::Approx(0.5 * rims.size_mm));
    REQUIRE_FALSE(rims.rim_points.empty());
    for (std::size_t i = 0; i < rims.rim_points.size(); i += 3)
        CHECK(std::hypot(rims.rim_points[i], rims.rim_points[i + 1]) == doctest::Approx(0.55 * specs[0].d));
    auto thick = std::vector(1, specs[0]);
    thick[0].nut = thick[0].head + 5.0 * specs[0].d * (thick[0].nut - thick[0].head).normalized();
    thick[0].joints_mm = {2.5 * specs[0].d};
    CHECK(chudware::sim::finer_seats(thick, chudware::sim::kSeatElements, chudware::sim::kSeatNodesStatic, true).rim_points.empty());
    CHECK_FALSE(sliding.contains("bolt_seat_nodes"));
    CHECK_FALSE(yielding.contains("bolt_seat_nodes"));
    const auto many = seats(40, false).second;
    CHECK(many.size_mm > 1.5 * one.size_mm);
    CHECK(125.0 * 40 * 2 * M_PI * radius * radius / (many.size_mm * many.size_mm) == doctest::Approx(100000.0));
}

TEST_CASE("bolts: the solve with the load starts from what touched once they were tight, and that one from a cone") {
    BoltedRings rings(24, 10, false, true, 4.0);  // so thin that they gape beside the bolt
    const auto rounds = [&](double pull) {
        const auto out = rings.run(0, pull);
        REQUIRE_MESSAGE(out["ok"] == true, out.value("error", std::string()));
        return out["contact"]["contact_iterations"].get<int>();
    };
    const int tightening = rounds(0), loaded = rounds(1);  // a load that changes next to nothing
    INFO("tightening ", tightening, ", loaded ", loaded);
    CHECK(tightening <= 6);  // 9 when every point starts out touching
    CHECK(loaded <= 2);
}

TEST_CASE("bolts: elements as wide as the ring under a head are named, whatever made them so large") {
    const auto warned = [](int radial, int segments) {
        auto out = BoltedRings(32, radial, false, true, 20.0, segments).run(0, 0);
        INFO(out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        for (const auto& w : out.value("warnings", nlohmann::json::array()))
            if (w.get<std::string>().rfind("bolt_seats_coarse: under the heads of 1 of 1 bolts", 0) == 0) return true;
        return false;
    };
    CHECK(warned(2, 8));
    CHECK_FALSE(warned(10, 32));
}

TEST_CASE("bolts: a mesh too fine for the memory gets larger seats instead of a refusal") {
    using nlohmann::json;
    std::string refusal;
    chudware::test::setOrUnsetEnvironment("CHUDWARE_MEM_CAP_GB", "1");
    REQUIRE_FALSE(chudware::governor::admit(uint64_t{1} << 50, "the solve", refusal));
    chudware::test::setOrUnsetEnvironment("CHUDWARE_MEM_CAP_GB", nullptr);
    const json bolted{{"bolts", {{{"head", {0, 0, 10}}, {"nut", {0, 0, 0}}, {"size", "M5"}}}}};
    const auto solve = [&](json study, double fits, const std::string& error) {
        json tried = json::array();
        const json out = chudware::sim::solve_with_seats_that_fit(study, [&](const json& one) {
            tried.push_back(one.value("bolt_seat_elements", 6.0));
            return tried.back().get<double>() <= fits ? json{{"ok", true}} : json{{"ok", false}, {"error", error}};
        });
        return std::tuple{out, tried, study.value("bolt_seat_elements", 6.0)};
    };
    for (const auto& [fits, tries] : {std::pair{6.0, json{6.0}}, {4.0, json{6.0, 4.0}}, {0.0, json{6.0, 4.0, 0.0}}}) {
        const auto [out, tried, kept] = solve(bolted, fits, refusal);
        CHECK(out["ok"] == true);
        CHECK(tried == tries);
        CHECK(kept == fits);  // the picture is drawn on the mesh of the study as it is now
        CHECK(out.contains("warnings") == (fits < 6.0));
    }
    CHECK(std::get<0>(solve(bolted, -1.0, refusal))["error"] == refusal);
    // Many bolts first give up the elements around the holes, not those under the heads.
    json many = bolted, nodes = json::array();
    chudware::sim::allow_more_seat_nodes(many);
    const json kept = chudware::sim::solve_with_seats_that_fit(many, [&](const json& one) {
        nodes.push_back(one.value("bolt_seat_nodes", 0.0));
        return nodes.size() == 2 ? json{{"ok", true}} : json{{"ok", false}, {"error", refusal}};
    });
    CHECK(kept["ok"] == true);
    CHECK_FALSE(kept.contains("warnings"));
    CHECK(nodes == json{chudware::sim::kSeatNodesMost, chudware::sim::kSeatNodesStatic});
    CHECK(std::get<1>(solve(bolted, 0.0, chudware::governor::out_of_memory())).size() == 3);  // a failed allocation is one too
    CHECK(std::get<1>(solve(bolted, 0.0, "the part is loose")).size() == 1);  // only memory is a reason
    CHECK(std::get<1>(solve(json::object(), 0.0, refusal)).size() == 1);
    json sized = bolted;
    sized["contact"]["interface_size_mm"] = 0.5;
    CHECK(std::get<1>(solve(sized, 0.0, refusal)).size() == 1);
}

// The element-count model knows no contact and no bolts: two bolted plates that it put at 2.4 GB took 7.3.
TEST_CASE("bolts: memory is planned with what the contact and the bolts join, not from the element count alone") {
    BoltedRings rings;
    rings.study["bolts"][0]["preload_n"] = 21000;  // no other test has this study, so it is not in the cache
    const uint64_t model = chudware::governor::fea_peak_bytes(rings.study["tets"].size() / 4, 4, 3);
    static uint64_t ram = 0;  // half of it is the budget
    const MemoryProbeScope small([] { return chudware::governor::HostMem{ram, 0}; });
    ram = 6 * model;
    const auto planned = rings.run(0, 0);
    INFO("model ", model, " bytes, ", planned.value("error", std::string()));
    REQUIRE(planned["provenance"]["governor"].contains("symbolic_estimate_gb"));
    CHECK(planned["provenance"]["governor"]["symbolic_estimate_gb"].get<double>() > 0.0);
    // Its frequencies need the direct solver, so where that does not fit they are refused before the bolts are tightened.
    ram = 2 * model + 2;
    rings.study["material"]["density_g_cm3"] = 7.85;
    const auto refused = chudware::sim::fea_run_modal(rings.study, 3);
    CHECK(refused["ok"] == false);
    CHECK_MESSAGE(chudware::governor::is_refusal(refused.value("error", std::string())), refused.value("error", std::string()));
}

TEST_CASE("bolts: a head may press as hard as the calculator allows, and no harder") {
    // Without washers an M10 head presses 28 kN on the part with more than its 250 MPa yield
    // strength and less than the 400 MPa ultimate strength that A36 has in the library.
    nlohmann::json squeeze;
    double fos = 0.0;
    const auto run = [&](double preload, const char* grade, const char* material) {
        BoltedRings rings(24, 6, false, true);  // only quadratic elements can give a pass
        auto& bolt = rings.study["bolts"][0];
        bolt["washers"] = false;
        bolt["preload_n"] = preload;
        bolt["grade"] = grade;
        rings.study["material"]["yield_mpa"] = 250;
        if (*material) rings.study["material"]["name"] = material;
        const auto out = rings.run(0, 0);
        INFO(out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        squeeze = out["summary"].value("bolt_squeeze", nlohmann::json());
        fos = out["summary"]["min_fos"].get<double>();
        return out["bolts"];
    };
    const auto known = run(28000, "8.8", "steel_a36");
    // The safety factor agrees: the metal under the head is past yield, and without that squeeze nothing is.
    CHECK(fos < 1.0);
    REQUIRE(squeeze.is_object());
    CHECK(squeeze["elsewhere"]["min_fos"].get<double>() > 1.5);
    CHECK(squeeze["elsewhere"]["max_von_mises_mpa"].get<double>() ==
          doctest::Approx(250.0 / squeeze["elsewhere"]["min_fos"].get<double>()).epsilon(1e-3));
    CHECK(known["bolts"][0]["head_pressure_mpa"].get<double>() > 250);
    CHECK(known["bolts"][0]["head_pressure_limit_mpa"].get<double>() == doctest::Approx(400).epsilon(0.02));
    CHECK(known["verdict"] == "pass");
    const auto unknown = run(28000, "8.8", "");
    CHECK(unknown["bolts"][0]["head_pressure_limit_mpa"].get<double>() == doctest::Approx(250));
    CHECK(unknown["verdict"] == "marginal");
    CHECK(squeeze.is_null());  // pressed harder than the part can take, so nothing is set aside
    CHECK(fos < 1.0);
    const auto crushed = run(45000, "12.9", "steel_a36");
    CHECK(crushed["verdict"] == "marginal");
    CHECK(crushed["warnings"].dump().find("can sink in") != std::string::npos);
    CHECK(squeeze.is_null());
    CHECK(fos < 1.0);
}

TEST_CASE("bolts: only the squeeze of the bolt is set aside, not what else stresses the metal there") {
    // Along z: 300 MPa of pressure, of which 280 are the bolt's. Across it: a pull of the given size.
    const auto judged = [](double pull, double pressure) {
        chudware::sim::LoadState s;
        const double stress[] = {pull, 0, -pressure, 0, 0, 0}, bolt[] = {0, 0, 280, 0, 0, 0};
        for (std::size_t k = 0; k < 6; ++k) {
            s.tensor[k] = {stress[k]};
            s.squeeze[k] = {bolt[k]};
        }
        s.von_mises = {chudware::sim::von_mises_of(s.at(0))};
        return s.judged(0);
    };
    CHECK(judged(0, 300) == doctest::Approx(20));
    CHECK(judged(260, 300) == doctest::Approx(std::sqrt(260 * 260 + 20 * 20 + 260 * 20)));  // a pull past yield stays one
    CHECK(judged(0, 100) == doctest::Approx(100));  // never more than the stress itself
}

// Two thin wide rings, which an M10 bolt presses together only around itself, held at the rim below. `top` is the rim above.
static nlohmann::json bolted_rings(Mesh& m, nlohmann::json& top) {
    add_tube(m, 8, 24, 2, 5.5, 40.0, 0.0, 6.0, 0.0, 0.0);
    add_tube(m, 8, 24, 2, 5.5, 40.0, 6.0, 6.0, 0.0, 0.0);
    m = quadratic(m, true);
    const auto rim = [&](double z) {
        nlohmann::json samples = nlohmann::json::array();
        for (int i : nodes_at_z(m, z))
            if (std::hypot(m.points[i * 3], m.points[i * 3 + 1]) > 31.0)
                samples.push_back({m.points[i * 3], m.points[i * 3 + 1], m.points[i * 3 + 2]});
        return nlohmann::json{{"points", samples}, {"tol_mm", 0.001}};
    };
    top = rim(12.0);
    return {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 10},
            {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", kYield}, {"density_g_cm3", 7.85}}},
            {"fixtures", nlohmann::json::array({rim(0.0)})},
            {"contact", {{"max_gap_mm", 0.05}, {"max_iterations", 60}}},
            {"bolts", nlohmann::json::array({nlohmann::json{{"head", {0, 0, 12}}, {"nut", {0, 0, 0}}, {"size", "M10"},
                                                            {"grade", "8.8"}, {"preload_n", 20000}}})}};
}

TEST_CASE("bolts: a joint that is tightened once for several loads answers each as if it were alone") {
    Mesh m;
    nlohmann::json top;
    auto study = bolted_rings(m, top);
    const auto at = [&](double pull) {
        study["loads"] = nlohmann::json::array({nlohmann::json{{"faces", top}, {"type", "force"}, {"vector", {0.3 * pull, 0, pull}}}});
        const auto out = chudware::sim::fea_run_static(study);
        REQUIRE_MESSAGE(out.value("ok", false), out.value("error", std::string()));
        return out;
    };
    const double loads[] = {3000, 9000, 1000, 8500};  // up to where the rings open
    std::vector<nlohmann::json> alone, together;
    for (double pull : loads) alone.push_back(at(pull));
    {
        const chudware::sim::SameJoint joint;
        for (double pull : loads) together.push_back(at(pull * (1.0 + 1e-9)));  // another load, or the stored result would answer
    }
    for (std::size_t i = 0; i < alone.size(); ++i) {
        const auto a = alone[i]["von_mises"].get<std::vector<double>>(), b = together[i]["von_mises"].get<std::vector<double>>();
        REQUIRE(a.size() == b.size());
        double off = 0.0;
        for (std::size_t n = 0; n < a.size(); ++n) off = std::max(off, std::abs(a[n] - b[n]));
        CHECK(off < 1e-3 * alone[i]["summary"]["max_von_mises_mpa"].get<double>());
        CHECK(alone[i]["bolts"]["bolts"][0]["bolt_force_n"].get<double>() ==
              doctest::Approx(together[i]["bolts"]["bolts"][0]["bolt_force_n"].get<double>()).epsilon(1e-5));
    }
}

TEST_CASE("bolts: shaking loads the joint with the mass that it carries") {
    // 200 kg on the upper ring. What the joint carries at any moment is that mass times its acceleration, so the forces are
    // known without the joint. Of a pull the clamp loses all, and what the bolt lets go too: at the rim it bends the rings so that
    // the bolt is eased. A side force is shared by grip and bolt.
    Mesh m;
    nlohmann::json top;
    auto study = bolted_rings(m, top);
    const double mass_g = 2e5, weight = mass_g * 1e-3 * 9.80665, damping = 0.02, psd = 1e-4, f0 = 20.0;
    study["masses"] = nlohmann::json::array({nlohmann::json{{"faces", top}, {"mass_g", mass_g}}});
    const auto shaken = [&](nlohmann::json direction, double g) {
        auto s = study;
        s["base_motion"] = {{"direction", direction}, {"damping", damping}, {"accel_g", g}, {"sweep_hz", {f0}},
                            {"psd", {{1.0, psd}, {3000.0, psd}}}, {"shock_levels", {{1.0, g}, {10000.0, g}}}};
        const auto out = chudware::sim::fea_run_modal(s, 8);
        INFO(out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        return out;
    };
    const auto still = [&](double fz, double fx = 0.0) {
        auto s = study;
        s.erase("masses");
        s["loads"] = nlohmann::json::array({nlohmann::json{{"faces", top}, {"type", "force"}, {"vector", {fx, 0, fz}}}});
        const auto out = chudware::sim::fea_run_static(s);
        REQUIRE(out["ok"] == true);
        return out["bolts"];
    };
    for (const bool along : {true, false}) {
        const auto out = shaken(along ? nlohmann::json{0, 0, 1} : nlohmann::json{1, 0, 0}, 1.0);
        const double hz = out["freqs_hz"][along ? 0 : 1].get<double>(), r = f0 / hz;
        const auto carried = [&](const char* kind) {
            const auto& bolts = out["shaking"][kind]["bolts"];
            const auto &bolt = bolts["bolts"][0], &face = bolts["clamped_faces"][0];
            return along ? 20000.0 - face["clamp_left_n"].get<double>() - bolt["added_by_shaking_n"].get<double>()
                         : face["friction_needed_n"].get<double>() + bolt["side_force_n"].get<double>();
        };
        const double sine = weight / std::hypot(1.0 - r * r, 2.0 * damping * r);
        const double random = 3.0 * weight * std::sqrt(M_PI / 2.0 * hz / (2.0 * damping) * psd);
        MESSAGE(std::string(along ? "along the bolt, " : "across, "), hz, " Hz. Sine ", carried("sine"), " for ", sine, " N, random ", carried("random"), " for ", random,
                " N, shock ", carried("shock"), " for ", weight, " N");
        CHECK(carried("sine") == doctest::Approx(sine).epsilon(0.01));
        CHECK(carried("random") == doctest::Approx(random).epsilon(0.02));
        CHECK(carried("shock") >= 0.999 * weight);
        CHECK(carried("shock") < 1.05 * weight);
        const auto& bolts = out["shaking"]["sine"]["bolts"];
        CHECK(bolts["verdict"].get<std::string>() == "pass");
        if (along) {
            CHECK(out["warnings"].dump().find("joint_moves: under the sine") != std::string::npos);
            // A tenth of that, against the same pull and push in a study with contact that may open.
            const auto gentle = shaken({0, 0, 1}, 0.1);
            const auto &one = gentle["shaking"]["sine"]["bolts"], &face = one["clamped_faces"][0];
            CHECK(gentle.value("warnings", nlohmann::json::array()).dump().find("under the sine") == std::string::npos);
            CHECK(face["lifts_off_percent"].get<double>() < 25.0);
            const double most = still(-0.1 * sine)["bolts"][0]["bolt_force_n"].get<double>();
            const double least = still(0.1 * sine)["clamped_faces"][0]["clamp_in_service_n"].get<double>();
            MESSAGE("bolt ", one["bolts"][0]["bolt_force_n"].dump(), " N, with contact ", most, "; clamp ", face["clamp_left_n"].dump(), " N, with contact ", least,
                    "; lifts ", face["lifts_off_percent"].dump(), " %, closes ", face["closes_percent"].dump(), " %");
            CHECK(one["bolts"][0]["bolt_force_n"].get<double>() == doctest::Approx(most).epsilon(0.001));
            CHECK(face["clamp_left_n"].get<double>() == doctest::Approx(least).epsilon(0.003));
            CHECK(bolts["bolts"][0]["swing_stress_mpa"].get<double>() == doctest::Approx(bolts["bolts"][0]["added_by_shaking_n"].get<double>() / 58.0).epsilon(0.01));
        } else {
            CHECK(bolts["clamped_faces"][0]["slip_safety_factor"].get<double>() ==
                  doctest::Approx(0.15 * 20000.0 / bolts["clamped_faces"][0]["friction_needed_n"].get<double>()).epsilon(0.02));
            // The bending of the bolt, against the same steady push in a study with contact.
            const auto gentle = shaken({1, 0, 0}, 0.1)["shaking"]["sine"]["bolts"]["bolts"][0];
            const double pushed = still(0.0, 0.1 * sine)["bolts"][0]["bending_stress_mpa"].get<double>();
            MESSAGE("the bolt bends with ", gentle["bending_stress_mpa"].dump(), " MPa, pushed ", pushed);
            CHECK(gentle["bending_stress_mpa"].get<double>() == doctest::Approx(pushed).epsilon(0.01));
            CHECK(gentle["swing_stress_mpa"].get<double>() == doctest::Approx(pushed).epsilon(0.01));
            const auto harder = shaken({1, 0, 0}, 3.0);
            CHECK(harder["shaking"]["sine"]["bolts"]["verdict"] == "fail");
            CHECK(harder["warnings"].dump().find("joint_slips: under the sine") != std::string::npos);
        }
    }
}

TEST_CASE("bolts: shaking tires a thread by every swing of its stress") {
    // 200 kg on the upper ring, shaken along the bolt: one mode carries it, so the stress at each frequency follows from that at
    // the resonance. The level makes the thread swing by twice what it stands for ever.
    Mesh m;
    nlohmann::json top;
    auto study = bolted_rings(m, top);
    const double damping = 0.02, endures = 0.85 * (150.0 / 10.0 + 45.0);
    study["masses"] = nlohmann::json::array({nlohmann::json{{"faces", top}, {"mass_g", 2e5}}});
    study["material"]["ultimate_mpa"] = 5000.0;  // so that the rings do not tire
    study["material"]["endurance_mpa"] = 2500.0;
    double hz = 0.0;
    const auto shaken = [&](nlohmann::json motion) {
        auto s = study;
        motion["direction"] = {0, 0, 1}, motion["damping"] = damping;
        s["base_motion"] = std::move(motion);
        const auto out = chudware::sim::fea_run_modal(s, 8);
        INFO(out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        hz = out["freqs_hz"][0];
        return out;
    };
    const auto bolt_of = [](const nlohmann::json& out, const char* kind) { return out["shaking"][kind]["bolts"]["bolts"][0]; };
    const auto one_g = bolt_of(shaken({{"accel_g", 1.0}, {"sweep_hz", {10.0, 2000.0}}}), "sine");
    const double g = 2.0 * endures / one_g["swing_stress_mpa"].get<double>(), top_mpa = 2.0 * endures;

    // Left at the resonance, where it cracks after 2 million / 2^3 cycles.
    const auto stays = shaken({{"accel_g", g}, {"sweep_hz", {10.0, 2000.0}}});
    CHECK(bolt_of(stays, "sine")["endurance_fos"].get<double>() == doctest::Approx(0.5).epsilon(1e-3));
    CHECK(bolt_of(stays, "sine")["life_s"].get<double>() == doctest::Approx(2e6 / 8 / hz).epsilon(0.01));
    CHECK_FALSE(stays["shaking"].contains("life"));
    for (const auto& open : stays["bolts"]["not_checked"]) CHECK(open != "repeated loads");  // this study is about them

    // Swept once through it, at 2 octaves a minute.
    double damage = 0.0;
    for (double r = 10.0 / hz; r < 2000.0 / hz; r += 1e-4) {
        const double swing = top_mpa * 2.0 * damping / std::hypot(1 - r * r, 2 * damping * r);
        damage += 1e-4 * hz * 60 / (2 * std::log(2.0)) / chudware::mechanical::thread_life(endures, swing);
    }
    const double level = 1e-3, rms_g = std::sqrt(M_PI / 2 * hz / (2 * damping) * level), rms = rms_g / (g / (2 * damping)) * top_mpa;
    const nlohmann::json psd = {{hz / 30, level}, {5 * hz, level}};
    const auto both = shaken({{"accel_g", g}, {"sweep_hz", {10.0, 2000.0}}, {"sweep_oct_min", 2.0}, {"sweeps", 3}, {"psd", psd}, {"duration_s", 60.0}});
    const auto swept = bolt_of(both, "sine"), random = bolt_of(both, "random");
    MESSAGE(hz, " Hz, ", g, " g. Swept: ", swept.dump(), " for ", 1 / damage, " sweeps. Random: ", random.dump(), ". Together: ", both["shaking"]["life"].dump());
    CHECK(swept["life_sweeps"].get<double>() == doctest::Approx(1 / damage).epsilon(0.05));
    CHECK(swept["life_factor"].get<double>() == doctest::Approx(swept["life_sweeps"].get<double>() / 3).epsilon(1e-4));
    CHECK(random["swing_stress_mpa"].get<double>() == doctest::Approx(3 * rms).epsilon(0.03));
    CHECK(random["life_s"].get<double>() == doctest::Approx(chudware::sim::random_joint_life_s(2 * endures, 2e6, random["swing_stress_mpa"].get<double>() / 3, hz)).epsilon(0.03));

    const auto& life = both["shaking"]["life"];
    CHECK(life["of"] == swept["name"]);
    CHECK(life["used"].get<double>() == doctest::Approx(1 / swept["life_factor"].get<double>() + 1 / random["life_factor"].get<double>()).epsilon(1e-3));

    // Without an end of the sine that tires the thread, nobody knows what all of it takes.
    const auto open = shaken({{"accel_g", g}, {"sweep_hz", {10.0, 2000.0}}, {"psd", psd}, {"duration_s", 60.0}});
    CHECK_FALSE(open["shaking"].contains("life"));

    // The curve itself, with peaks that follow Rayleigh.
    for (const double mpa : {5.0, 30.0, 90.0}) {
        double each = 0.0;
        for (double z = 0.0005; z < 14; z += 0.001) each += 0.001 * z * std::exp(-z * z / 2) / chudware::mechanical::thread_life(endures, z * mpa);
        CHECK(chudware::sim::random_joint_life_s(2 * endures, 2e6, mpa, 100.0) == doctest::Approx(1 / (100.0 * each)).epsilon(1e-4));
    }
}

TEST_CASE("bolts: a part that hardly shakes is stressed by what tightened and loaded it") {
    // The stress that stays is that of the contact study at every node, without what the bolt presses together under its head and nut.
    Mesh m;
    nlohmann::json top;
    auto study = bolted_rings(m, top);
    study["loads"] = nlohmann::json::array({nlohmann::json{{"faces", top}, {"type", "force"}, {"vector", {300, 0, 2000}}}});
    study["material"]["endurance_mpa"] = 200.0;
    study["material"]["ultimate_mpa"] = 500.0;
    auto still = study;
    still["stress_rate"] = true;  // so that the reply has the squeeze
    const auto rest = chudware::sim::fea_run_static(still);
    REQUIRE(rest["ok"] == true);
    study["base_motion"] = {{"direction", {0, 0, 1}}, {"damping", 0.02}, {"accel_g", 1e-6}, {"sweep_hz", {20.0}}};
    const auto out = chudware::sim::fea_run_modal(study, 4);
    INFO(out.value("error", std::string()));
    REQUIRE(out["ok"] == true);
    const auto& shaken = out["shaking"]["sine"];
    // Averaged at the nodes as a vibration study does: every element by its volume.
    const auto moved = rest["displacement"].get<std::vector<double>>();
    const auto stress = chudware::sim::fea_nodal_stress(m.points, m.tets, study["material"]["E_mpa"], study["material"]["nu"], {}, moved.data());
    double most = 0.0, off = 0.0, squeezed = 0.0;
    for (std::size_t i = 0; i < m.points.size() / 3; ++i) {
        const auto von_mises = [&](bool without) {
            double s[6];
            for (std::size_t k = 0; k < 6; ++k)
                s[k] = stress[i](static_cast<Eigen::Index>(k)) + (without ? rest["bolt_squeeze"][k][i].get<double>() : 0.0);
            return std::sqrt(0.5 * ((s[0] - s[1]) * (s[0] - s[1]) + (s[1] - s[2]) * (s[1] - s[2]) + (s[2] - s[0]) * (s[2] - s[0])) +
                             3.0 * (s[3] * s[3] + s[4] * s[4] + s[5] * s[5]));
        };
        const double whole = von_mises(false), expected = std::min(whole, von_mises(true));
        most = std::max(most, expected);
        squeezed = std::max(squeezed, whole);
        off = std::max(off, std::abs(shaken["von_mises"][i].get<double>() - expected));
    }
    MESSAGE("up to ", most, " MPa, ", squeezed, " with the squeeze, off by at most ", off, "; reported ", shaken["max_von_mises_mpa"].dump());
    CHECK(off < 1e-3 * most);
    CHECK(most < squeezed);
    CHECK(shaken["max_von_mises_mpa"].get<double>() == doctest::Approx(most).epsilon(0.01));
    CHECK(shaken["peak_parts_mpa"]["steady"].get<double>() == doctest::Approx(most).epsilon(0.01));
}

TEST_CASE("bolts: a bolted part swings as fast as its tightened joint is stiff") {
    // A ton hangs on the upper ring, so that the rings act only as a spring. How far a small force bends the tight joint is
    // solved with contact that may open and slide, and the frequency has to be sqrt(k / m).
    Mesh m;
    nlohmann::json top;
    auto study = bolted_rings(m, top);
    const double force = 10.0, mass_g = 1e6;
    const auto pulled = [&](double fx, double fz) {
        auto s = study;
        if (fx != 0.0 || fz != 0.0)
            s["loads"] = nlohmann::json::array({nlohmann::json{{"faces", top}, {"type", "force"}, {"vector", {fx, 0, fz}}}});
        auto out = chudware::sim::fea_run_static(s);
        INFO(out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        return out["displacement"].get<std::vector<double>>();
    };
    // An even force on ten-node faces goes to the nodes in the middle of their edges, a third of each face to each.
    std::map<int, double> share;
    for (std::size_t e = 0; e < m.tets.size(); e += 10)
        for (const auto& [f, mid] : {std::pair{std::array{0, 1, 2}, std::array{4, 5, 6}}, {std::array{0, 1, 3}, std::array{4, 8, 7}},
                                     {std::array{1, 2, 3}, std::array{5, 9, 8}}, {std::array{0, 2, 3}, std::array{6, 9, 7}}}) {
            std::array<Eigen::Vector3d, 3> p;
            bool on = true;
            for (std::size_t i = 0; i < 3; ++i) {
                p[i] = Eigen::Vector3d::Map(&m.points[3 * static_cast<std::size_t>(m.tets[e + static_cast<std::size_t>(f[i])])]);
                on = on && p[i].z() > 12 - 1e-6 && p[i].head<2>().norm() > 31.0;
            }
            if (on)
                for (const int i : mid) share[m.tets[e + static_cast<std::size_t>(i)]] += (p[1] - p[0]).cross(p[2] - p[0]).norm() / 6;
        }
    REQUIRE(!share.empty());
    const auto rest = pulled(0, 0);
    const auto hz = [&](const std::vector<double>& u, int axis) {
        double sum = 0, all = 0;
        for (const auto& [node, w] : share) {
            const std::size_t at = 3 * static_cast<std::size_t>(node) + static_cast<std::size_t>(axis);
            sum += w * (u[at] - rest[at]), all += w;
        }
        return std::sqrt(force / (sum / all) * 1e6 / mass_g) / (2 * M_PI);
    };
    const double across = hz(pulled(force, 0), 0), along = hz(pulled(0, force), 2);

    const auto swings = [&](nlohmann::json s, int modes) {
        const auto out = chudware::sim::fea_run_modal(s, modes);
        INFO(out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        CHECK(out["all_modes_counted"] == true);
        return out;
    };
    auto heavy = study;
    heavy["masses"] = nlohmann::json::array({nlohmann::json{{"faces", top}, {"mass_g", mass_g}}});
    const auto swing = swings(heavy, 3);
    CHECK(swing["n_rigid_modes"] == 0);
    CHECK(swing["joint"]["pressed_area_mm2"].get<double>() < 0.6 * swing["joint"]["touching_area_mm2"].get<double>());
    CHECK(swing["bolts"]["bolts"][0]["bolt_force_n"].get<double>() == doctest::Approx(20000).epsilon(1e-6));
    auto f = swing["freqs_hz"].get<std::vector<double>>();
    MESSAGE(f[0], ", ", f[1], " and ", f[2], " Hz; by stiffness ", across, " across and ", along, " along the bolt");
    const std::size_t axial = along < across ? 0 : 2;
    CHECK(f[axial] == doctest::Approx(along).epsilon(0.005));
    CHECK(f[1] == doctest::Approx(across).epsilon(0.005));

    // Glued over the whole face it is stiffer.
    auto glued = heavy;
    for (const char* key : {"bolts", "contact"}) glued.erase(key);
    glued["interfaces"] = {{"default", "bonded"}};
    const auto one = swings(glued, 3);
    MESSAGE("glued: ", one["freqs_hz"].dump());
    CHECK(one["freqs_hz"][axial].get<double>() > 1.1 * f[axial]);
    // The bolted study says so by itself, mode by mode.
    MESSAGE("joined all over: ", swing["joint"]["joined_hz"].dump());
    for (std::size_t mode = 0; mode < 3; ++mode)  // glued, it swings across before it swings along
        CHECK(swing["joint"]["joined_hz"][mode].get<double>() ==
              doctest::Approx(one["freqs_hz"][mode == axial ? 2 : 0].get<double>()).epsilon(0.03));
    CHECK(swing["warnings"].dump().find("joint_matters: ") != std::string::npos);

    // Turning slowly about the bolt changes little.
    auto turning = heavy;
    turning["rotation"] = {{"axis", {0, 0, 1}}, {"at", {0, 0, 0}}, {"rpm", 60}};
    const auto spun = swings(turning, 3);
    CHECK(spun["freqs_hz"][axial].get<double>() == doctest::Approx(f[axial]).epsilon(0.01));
    CHECK(!spun["joint"].contains("joined_hz"));

    // Nothing holds it.
    study["fixtures"] = nlohmann::json::array();
    const auto adrift = swings(study, 8);
    CHECK(adrift["n_rigid_modes"] == 6);
    glued.erase("masses");
    glued["fixtures"] = nlohmann::json::array();
    const auto whole = swings(glued, 8);
    MESSAGE("free: ", adrift["freqs_hz"][6].dump(), " Hz, glued ", whole["freqs_hz"][6].dump(), ", joined ", adrift["joint"]["joined_hz"].dump());
    CHECK(adrift["freqs_hz"][6].get<double>() < whole["freqs_hz"][6].get<double>());
    CHECK(adrift["joint"]["joined_hz"][5].is_null());
    // The rings nod against each other, which joined ones do not.
    CHECK(adrift["joint"]["joined_hz"][6].is_null());
    CHECK(adrift["warnings"].dump().find("mode 7 between 3996 and above ") != std::string::npos);

    study.erase("bolts");
    CHECK(chudware::sim::fea_run_modal(study, 3)["error"].get<std::string>().find("needs the bolts") != std::string::npos);
}

TEST_CASE("bolts: a pull right under the head and nut splits by stiffness") {
    // Two springs side by side: the bolt takes k_bolt / (k_bolt + k_parts), no more and no less.
    // Too little would hide fatigue in the bolt. Pulled further out, the parts let go sooner and it takes less.
    BoltedRings rings;
    const auto seat = [&](double z) {
        nlohmann::json samples = nlohmann::json::array();
        const std::vector<double> p = rings.study["points"];
        for (std::size_t i = 0; i < p.size(); i += 3)
            if (std::abs(p[i + 2] - z) < 1e-6 && std::hypot(p[i], p[i + 1]) < 8.5)
                samples.push_back({p[i], p[i + 1], p[i + 2]});
        return nlohmann::json{{"points", samples}, {"tol_mm", 0.001}};
    };
    rings.study["fixtures"] = nlohmann::json::array({seat(0)});
    rings.study["loads"] = nlohmann::json::array(
        {{{"faces", seat(40)}, {"type", "force"}, {"vector", {0, 0, 4000}}}});
    const auto out = rings.run(0, 0);
    INFO(out.value("error", std::string()));
    REQUIRE(out["ok"] == true);
    const auto& bolt = out["bolts"]["bolts"][0];
    // 2.4 % more on this mesh: the pull and the bolt head do not press on exactly the same ring.
    CHECK(bolt["added_by_load_n"].get<double>() / 4000 ==
          doctest::Approx(bolt["load_share"].get<double>()).epsilon(0.03));
}

TEST_CASE("fatigue: a place that is pulled at both ends of the cycle is not at rest in between") {
    // A block pushed to and fro in the hole of a strip that is held at both ends. The bridges beside the
    // hole are pulled both times, so the two ends of the cycle alone show little change there.
    Mesh m;
    const auto grid = [&](const std::vector<double>& xs, const std::vector<double>& ys, double height, bool hole) {
        const int nx = int(xs.size()), ny = int(ys.size());
        std::vector<int> id(std::size_t(nx * ny * 2), -1);
        const auto node = [&](int x, int y, int z) {
            int& n = id[std::size_t((z * ny + y) * nx + x)];
            if (n < 0) {
                n = int(m.points.size() / 3);
                m.points.insert(m.points.end(), {xs[x], ys[y], z * height});
            }
            return n;
        };
        static const int cut[6][4] = {{0, 1, 2, 6}, {0, 2, 3, 6}, {0, 3, 7, 6}, {0, 7, 4, 6}, {0, 4, 5, 6}, {0, 5, 1, 6}};
        for (int y = 0; y + 1 < ny; ++y)
            for (int x = 0; x + 1 < nx; ++x) {
                if (hole && std::abs(xs[x] + xs[x + 1]) < 8.0 && std::abs(ys[y] + ys[y + 1]) < 8.0) continue;
                const int c[8] = {node(x, y, 0), node(x + 1, y, 0), node(x + 1, y + 1, 0), node(x, y + 1, 0),
                                  node(x, y, 1), node(x + 1, y, 1), node(x + 1, y + 1, 1), node(x, y + 1, 1)};
                for (const auto& tet : cut)
                    for (int v : tet) m.tets.push_back(c[v]);
            }
    };
    grid({-200, -100, -50, -25, -12, -7, -5, -4, -2, 0, 2, 4, 5, 7, 12, 25, 50, 100, 200}, {-4.5, -4, -2, 0, 2, 4, 4.5}, 2.0, true);
    const double strip = double(m.points.size() / 3);
    grid({-4, -2, 0, 2, 4}, {-3, 0, 3}, 2.0, false);
    m = quadratic(m, false);
    std::vector<char> of_block(m.points.size() / 3, 0);
    for (std::size_t e = 0; e < m.tets.size(); e += 10)
        for (int v = 0; v < 10; ++v) of_block[m.tets[e + v]] = m.tets[e] >= strip;
    const auto where = [&](const std::function<bool(double, double, double, bool)>& take) {
        nlohmann::json points = nlohmann::json::array();
        for (std::size_t i = 0; i < of_block.size(); ++i)
            if (take(m.points[3 * i], m.points[3 * i + 1], m.points[3 * i + 2], of_block[i]))
                points.push_back({m.points[3 * i], m.points[3 * i + 1], m.points[3 * i + 2]});
        return nlohmann::json{{"points", points}, {"tol_mm", 1e-3}};
    };
    auto flat = where([](double x, double, double z, bool block) { return block && z < 1e-6 && std::abs(x) < 3.9; });
    flat["dofs"] = {2};
    auto level = where([](double x, double y, double z, bool block) {
        return block && z < 1e-6 && std::abs(x) < 3.9 && std::abs(y) < 1e-6;
    });
    level["dofs"] = {1};
    nlohmann::json study = {
        {"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 10},
        {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", 2000.0}, {"ultimate_mpa", 3000.0}}},
        {"fixtures", {where([](double x, double, double, bool) { return std::abs(x) > 199.999; }), flat, level}},
        {"contact", {{"max_gap_mm", 0.05}, {"max_iterations", 60}}}};
    const auto push = [&](double fx) {
        study["loads"] = {{{"type", "force"}, {"vector", {fx, 0.0, 0.0}},
                           {"faces", where([](double x, double, double z, bool block) { return block && z > 1.999 && std::abs(x) < 3.9; })}}};
    };
    std::array<nlohmann::json, 3> state;
    for (int k = 0; k < 2; ++k) {
        push(k == 0 ? 2000.0 : -2000.0);
        state[k] = chudware::sim::fea_run_static(study);
        INFO(state[k].value("error", std::string()));
        REQUIRE(state[k]["ok"] == true);
    }
    // Goodman by hand, from the nodal stress of the two studies.
    const char* const parts[] = {"stress_xx", "stress_yy", "stress_zz", "stress_xy", "stress_yz", "stress_xz"};
    const auto worst = [&](double sut, bool with_rest) {
        double most = 0.0;
        for (std::size_t i = 0; i < of_block.size(); ++i)
            for (const auto& [a, b] : {std::pair{0, 1}, std::pair{0, 2}, std::pair{1, 2}}) {
                if (b == 2 && !with_rest) continue;
                std::array<double, 6> d{}, mean{};
                for (int c = 0; c < 6; ++c) {
                    const double x = state[a][parts[c]][i].get<double>(), y = b == 2 ? 0.0 : state[b][parts[c]][i].get<double>();
                    d[c] = 0.5 * (x - y);
                    mean[c] = 0.5 * (x + y);
                }
                const auto mises = [](const std::array<double, 6>& t) {
                    return std::sqrt(0.5 * ((t[0] - t[1]) * (t[0] - t[1]) + (t[1] - t[2]) * (t[1] - t[2]) + (t[2] - t[0]) * (t[2] - t[0])) +
                                     3.0 * (t[3] * t[3] + t[4] * t[4] + t[5] * t[5]));
                };
                Eigen::Matrix3d s;
                s << mean[0], mean[3], mean[5], mean[3], mean[1], mean[4], mean[5], mean[4], mean[2];
                const double pull = Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d>(s).eigenvalues()(2);
                most = std::max(most, mises(d) / (1.0 - std::min(mises(mean), std::max(pull, 0.0)) / sut));
            }
        return most;
    };
    const double sut = 1000.0;
    study["fatigue"] = {{"se_corrected_mpa", 60.0}, {"ultimate_mpa", sut}, {"yield_mpa", 2000.0}, {"lmin", -1.0}, {"lmax", 1.0}};
    const auto life = chudware::sim::fea_run_fatigue(study);
    INFO(life.value("error", std::string()));
    REQUIRE(life["ok"] == true);
    const double found = life["summary"]["theories"]["goodman"]["sa_eq_mpa"].get<double>();
    CHECK(found == doctest::Approx(worst(sut, true)).epsilon(0.02));
    CHECK(worst(sut, false) < 0.6 * found);
    CHECK(life["warnings"].dump().find("two_stress_cycles") != std::string::npos);
}

TEST_CASE("bolts: a joint pressed together was stressed most by the tightening") {
    // The seat of the nut lies beside the held ring. Its stress counts as that of the head does, so both must ease.
    BoltedRings rings(16, 6, false, true);
    // While the head presses within its limit, that is no harm to report.
    const auto held = rings.run(0, -30000);
    REQUIRE(held["ok"] == true);
    CHECK_FALSE(held["summary"].contains("higher_before"));
    rings = BoltedRings(16, 6, false, true);
    rings.study["material"]["yield_mpa"] = 80;  // less than the pressure under the head
    const auto tight = rings.run(0, 0);
    const auto pressed = rings.run(0, -30000);
    REQUIRE(tight["ok"] == true);
    REQUIRE(pressed["ok"] == true);
    const double most = tight["summary"]["max_von_mises_mpa"].get<double>();
    MESSAGE("tightened ", most, " MPa, pressed ", pressed["summary"]["max_von_mises_mpa"].get<double>());
    CHECK(pressed["summary"]["max_von_mises_mpa"].get<double>() < 0.95 * most);
    REQUIRE(pressed["summary"].contains("higher_before"));
    CHECK(pressed["summary"]["higher_before"]["load"].get<double>() == 0.0);
    CHECK(pressed["summary"]["higher_before"]["max_von_mises_mpa"].get<double>() == doctest::Approx(most).epsilon(1e-4));
    // The faces stay together, so the stress of the load alone is the difference between the two.
    rings.study["stress_rate"] = true;
    const auto out = rings.run(0, -30000);
    REQUIRE(out["ok"] == true);
    double off = 0.0;
    for (std::size_t i = 0; i < out["stress_zz"].size(); ++i)
        off = std::max(off, std::abs(out["stress_zz"][i].get<double>() - out["stress_rate"][2][i].get<double>() -
                                     tight["stress_zz"][i].get<double>()));
    CHECK(off < 1e-3 * most);
    // A load cycle then has nothing to solve between its ends.
    rings.study.erase("stress_rate");
    rings.study["material"]["ultimate_mpa"] = 600.0;
    rings.study["fatigue"] = {{"se_corrected_mpa", 200.0}, {"lmin", 0.0}, {"lmax", 1.0}};
    const auto life = chudware::sim::fea_run_fatigue(rings.study);
    INFO(life.value("error", std::string()));
    REQUIRE(life["ok"] == true);
    CHECK(life["summary"]["cycle_loads"] == nlohmann::json::array({0.0, 1.0}));
}

TEST_CASE("bolts: the tension that stays is no part of the stress that cycles") {
    BoltedRings rings(16, 3, false, true);
    const auto tight = rings.run(0, 0);
    const auto loaded = rings.run(0, 2000);
    REQUIRE(tight["ok"] == true);
    REQUIRE(loaded["ok"] == true);
    rings.study["material"]["ultimate_mpa"] = 600.0;
    rings.study["fatigue"] = {{"se_corrected_mpa", 200.0}, {"lmin", -0.5}, {"lmax", 1.0}};
    const auto life = chudware::sim::fea_run_fatigue(rings.study);
    INFO(life.value("error", std::string()));
    REQUIRE(life["ok"] == true);
    const auto &a = tight["von_mises"], &b = loaded["von_mises"];
    double peak = 0.0, most = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        double difference = 0.0;  // von Mises stress of what the load changes
        const auto d = [&](const char* key) { return loaded[key][i].get<double>() - tight[key][i].get<double>(); };
        const double x = d("stress_xx"), y = d("stress_yy"), z = d("stress_zz");
        for (const char* shear : {"stress_xy", "stress_yz", "stress_xz"}) difference += 3.0 * d(shear) * d(shear);
        difference = std::sqrt(difference + 0.5 * ((x - y) * (x - y) + (y - z) * (y - z) + (z - x) * (z - x)));
        most = std::max(most, 0.5 * difference);
        peak = std::max({peak, a[i].get<double>(), b[i].get<double>()});
    }
    const auto& s = life["summary"];
    CHECK(s["cycle_ends"] == "solved");
    CHECK(s["max_cycle_stress_mpa"].get<double>() == doctest::Approx(peak).epsilon(1e-3));
    CHECK(s["crit_sigma_a"].get<double>() >= most);  // between no load and full load
    CHECK(s["crit_sigma_a"].get<double>() <= 1.8 * most);  // and half as much the other way, with the scatter between elements
    CHECK(s["crit_sigma_a"].get<double>() < 0.1 * peak);    // half the peak when one solve was scaled
    CHECK(life["solver_notes"].dump().find("and without load") != std::string::npos);
}

TEST_CASE("the stress of the difference to a part of the same movement is the rest of the stress") {
    BoltedRings rings(24, 6);
    const auto whole = rings.run(0, 2000);
    REQUIRE(whole["ok"] == true);
    std::vector<double> from = whole["displacement"];
    for (double& u : from) u *= 0.25;
    rings.study["stress_change_from"] = nlohmann::json::array({from});
    const auto out = rings.run(0, 2000);
    REQUIRE(out["ok"] == true);
    double off = 0.0;
    for (std::size_t i = 0; i < whole["von_mises"].size(); ++i)
        off = std::max(off, std::abs(out["von_mises_change"][0][i].get<double>() - 0.75 * whole["von_mises"][i].get<double>()));
    CHECK(off < 1e-6 * whole["summary"]["max_von_mises_raw_mpa"].get<double>());
}

TEST_CASE("bolts: the clamp force adds up when the two parts have different meshes") {
    auto out = BoltedRings(44).run(0, 0);
    INFO(out.value("error", std::string()));
    REQUIRE(out["ok"] == true);
    CHECK(out["bolts"]["clamped_faces"][0]["clamp_tightened_n"].get<double>() ==
          doctest::Approx(20000).epsilon(1e-3));
}

TEST_CASE("bolts: a pull is shared between the bolt and the joint") {
    BoltedRings rings;
    auto out = rings.run(0, 8000);
    INFO(out.value("error", std::string()));
    REQUIRE(out["ok"] == true);
    const auto& bolt = out["bolts"]["bolts"][0];
    const auto& face = out["bolts"]["clamped_faces"][0];
    const double added = bolt["added_by_load_n"], left = face["clamp_in_service_n"];
    CHECK(bolt["bolt_force_n"].get<double>() - left == doctest::Approx(8000).epsilon(0.005));
    CHECK(added > 0.0);
    CHECK(added < 1.1 * bolt["load_share"].get<double>() * 8000);
    CHECK(face["friction_needed_n"].get<double>() < 0.01 * 8000);  // a straight pull slides nothing
    CHECK(out["reactions"]["applied_force_n"][2].get<double>() == doctest::Approx(8000).epsilon(1e-6));
    CHECK(out["reactions"]["equilibrium_error_pct"].get<double>() < 0.1);
    CHECK(out["bolts"]["verdict"] == "draft");

    // Past the preload the joint is open and the bolt takes the lot, whatever was assumed.
    out = rings.run(0, 30000);
    INFO(out.dump().substr(0, 400));
    REQUIRE(out["ok"] == true);
    CHECK(out["bolts"]["verdict"] == "fail");
    CHECK(out["bolts"]["bolts"][0]["bolt_force_n"].get<double>() == doctest::Approx(30000).epsilon(1e-3));
}

TEST_CASE("bolts: a pull and a bending moment together use up a round section") {
    using chudware::sim::pull_and_bending;
    CHECK(pull_and_bending(0.75, 0.0) == 0.75);
    CHECK(pull_and_bending(0.0, 16.0 / (3.0 * M_PI)) == doctest::Approx(1.0));
    // Yielding all through about a line at half its radius, by adding up strips of the circle.
    double area = 0.0, pull = 0.0, moment = 0.0, inertia = 0.0;
    constexpr int kStrips = 200000;
    for (int i = 0; i < kStrips; ++i) {
        const double y = -1.0 + (i + 0.5) * 2.0 / kStrips, strip = 2.0 * std::sqrt(1.0 - y * y) * 2.0 / kStrips;
        const double stress = y > -0.5 ? 1.0 : -1.0;
        area += strip, pull += stress * strip, moment += stress * y * strip, inertia += y * y * strip;
    }
    CHECK(pull_and_bending(pull / area, moment / inertia) == doctest::Approx(1.0).epsilon(1e-5));
    CHECK(pull_and_bending(0.5 * pull / area, 0.5 * moment / inertia) == doctest::Approx(0.5).epsilon(1e-5));
}

TEST_CASE("bolts: a part that one bolt alone still holds bends that bolt") {
    // Two rings that no longer touch hang on the bolt. A pull beside its axis turns the upper one until the bolt
    // carries pull times distance: known from the balance of the ring alone.
    Mesh m;
    add_tube(m, 6, 32, 4, 5.5, 14.0, 0.0, 20.0, 0.0, 0.0);
    add_tube(m, 6, 32, 4, 5.5, 14.0, 20.0, 20.0, 0.0, 0.0);
    nlohmann::json held = nlohmann::json::array(), pulled = nlohmann::json::array();
    for (std::size_t i = 0; i < m.points.size(); i += 3) {
        const nlohmann::json p = {m.points[i], m.points[i + 1], m.points[i + 2]};
        const double r = std::hypot(m.points[i], m.points[i + 1]);
        if (r > 13.9 && m.points[i + 2] < 1e-6) held.push_back(p);
        if (r > 11.0 && m.points[i + 2] > 40 - 1e-6) pulled.push_back(p);
    }
    const double pull = 32000.0;
    const auto hang = [&](double beside) { return chudware::sim::fea_run_static(
        {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 4},
         {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", kYield}}},
         {"fixtures", nlohmann::json::array({{{"points", held}, {"tol_mm", 0.001}}})},
         {"loads", nlohmann::json::array({{{"faces", {{"points", pulled}, {"tol_mm", 0.001}}}, {"type", "force"},
                                           {"vector", {0, 0, pull}}, {"moment", {0, -pull * beside, 0}}}})},
         {"contact", {{"max_gap_mm", 0.05}, {"max_iterations", 60}}},
         {"bolts", nlohmann::json::array({nlohmann::json{{"head", {0, 0, 40}}, {"nut", {0, 0, 0}}, {"size", "M10"},
                                                         {"grade", "12.9"}, {"preload_n", 20000}}})}}); };
    const double beside = 0.1;
    const auto out = hang(beside);
    INFO(out.value("error", std::string()));
    REQUIRE(out["ok"] == true);
    const auto& bolt = out["bolts"]["bolts"][0];
    CHECK(out["bolts"]["clamped_faces"][0]["clamp_in_service_n"].get<double>() < 1.0);
    CHECK(bolt["bolt_force_n"].get<double>() == doctest::Approx(pull).epsilon(1e-3));
    CHECK(bolt["bending_moment_nmm"].get<double>() == doctest::Approx(pull * beside).epsilon(0.01));
    const double d = 2.0 * std::sqrt(58.0 / M_PI);  // of the 58 mm2 that pull on an M10 thread
    CHECK(bolt["bending_stress_mpa"].get<double>() == doctest::Approx(32.0 * pull * beside / (M_PI * d * d * d)).epsilon(0.015));
    CHECK(bolt["used_with_bending"].get<double>() > bolt["proof_used"].get<double>());
    CHECK(out["bolts"]["verdict"] == "fail");

    // Farther beside the axis the ring turns until its edge touches again: said as an open joint, not as a coarse mesh.
    const auto leans = hang(0.5);
    CHECK(leans["ok"] == false);
    CHECK(leans["error"].get<std::string>().find("the joint opens at bolt 1") != std::string::npos);
}

TEST_CASE("bolts: a joint that opens at one bolt fails although the rest stays clamped") {
    // A plate on a block with two bolts, pulled up beside one of them.
    Mesh m;
    add_box(m, 24, 6, 3, 0, 0, 0, 120, 30, 20);
    add_box(m, 24, 6, 3, 0, 0, 20, 120, 30, 20);
    nlohmann::json held = nlohmann::json::array(), pulled = nlohmann::json::array();
    for (std::size_t i = 0; i < m.points.size(); i += 3) {
        const nlohmann::json p = {m.points[i], m.points[i + 1], m.points[i + 2]};
        if (m.points[i + 2] < 1e-6 && m.points[i] > 40 && m.points[i] < 80) held.push_back(p);
        if (m.points[i + 2] > 40 - 1e-6 && m.points[i] > 105) pulled.push_back(p);
    }
    const auto bolt = [](double x) {
        return nlohmann::json{{"head", {x, 15, 40}}, {"nut", {x, 15, 0}}, {"size", "M10"}, {"grade", "8.8"}, {"preload_n", 20000}};
    };
    const auto run = [&](double pull) {
        return chudware::sim::fea_run_static(
            {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 4},
             {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", kYield}}},
             {"fixtures", nlohmann::json::array({{{"points", held}, {"tol_mm", 0.001}}})},
             {"loads", nlohmann::json::array({{{"faces", {{"points", pulled}, {"tol_mm", 0.001}}}, {"type", "force"},
                                               {"vector", {0, 0, pull}}}})},
             {"contact", {{"max_gap_mm", 0.05}, {"max_iterations", 60}}},
             {"bolts", nlohmann::json::array({bolt(20), bolt(100)})}});
    };
    const auto light = run(1000), heavy = run(22000);
    INFO(light.value("error", std::string()) << heavy.value("error", std::string()));
    REQUIRE(light["ok"] == true);
    REQUIRE(heavy["ok"] == true);
    const auto kept = [](const nlohmann::json& out, int i) { return out["bolts"]["bolts"][i]["clamp_kept"].get<double>(); };
    MESSAGE("clamp kept: light ", kept(light, 0), " ", kept(light, 1), ", heavy ", kept(heavy, 0), " ", kept(heavy, 1), ", whole joint ",
            heavy["bolts"]["clamped_faces"][0]["clamp_kept"].get<double>());
    CHECK(kept(light, 1) > 0.85);
    CHECK(kept(heavy, 0) > 0.8);
    CHECK(kept(heavy, 1) < 0.05);
    CHECK(heavy["bolts"]["clamped_faces"][0]["clamp_kept"].get<double>() > 0.25);  // the whole joint alone would pass
    CHECK(heavy["bolts"]["verdict"] == "fail");
    CHECK(heavy["bolts"]["warnings"].dump().find("opens at bolt 2") != std::string::npos);
}

TEST_CASE("bolts: a side load is held by friction until the clamp runs out") {
    BoltedRings rings;
    auto held = rings.run(1500, 0);
    REQUIRE(held["ok"] == true);
    const auto& face = held["bolts"]["clamped_faces"][0];
    // Friction carries what the bolt shank does not.
    CHECK(face["friction_needed_n"].get<double>() + held["bolts"]["bolts"][0]["side_force_n"].get<double>() >
          1400.0);
    CHECK(held["bolts"]["verdict"] == "draft");
    auto slid = rings.run(6000, 0);
    REQUIRE(slid["ok"] == true);
    CHECK(slid["bolts"]["clamped_faces"][0]["slip_safety_factor"].get<double>() < 1.0);
    CHECK(slid["bolts"]["verdict"] == "fail");
}

TEST_CASE("bolts: a part that fits around the joint is not judged as a clamped face") {
    // Like a dowel in its hole: it is held by its shape, no bolt presses it, and it only helps.
    const auto held = BoltedRings(32, 10, true).run(1500, 0);
    INFO(held.dump().substr(0, 3000));
    REQUIRE(held["ok"] == true);
    CHECK(held["bolts"]["clamped_faces"].size() == 1);
    CHECK(held["bolts"]["verdict"] == "draft");  // linear elements: never a pass
    CHECK(held["bolts"]["not_checked"].back().get<std::string>().find("no bolt clamps") != std::string::npos);
}

TEST_CASE("bolts: a twist about the bolt needs friction although its net force is zero") {
    const auto friction_needed = [](int upper_segments, int lower_radial) {
        BoltedRings rings(upper_segments, lower_radial);
        auto loads = nlohmann::json::array();
        for (const double side : {-1.0, 1.0})
            loads.push_back({{"faces", {{"points", {{side * 20.0, 0, 40}}}, {"tol_mm", 0.001}}},
                             {"type", "force"}, {"vector", {0, side * 400.0, 0}}});
        rings.study["loads"] = loads;
        const auto out = rings.run(0, 0);
        INFO(out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        return out["bolts"]["clamped_faces"][0]["friction_needed_n"].get<double>();
    };
    const double torque = 400.0 * 40.0;  // held somewhere between the hole and the rim
    const double need = friction_needed(32, 10);
    CHECK(need > torque / 20.0);
    CHECK(need < torque / 5.5);
    // The answer belongs to the joint, not to how the two meshes meet.
    CHECK(friction_needed(44, 10) == doctest::Approx(need).epsilon(0.015));
    // 1.0 % apart; 2.1 % when the lever arm is measured to the wrong node of each pair.
    CHECK(friction_needed(32, 4) == doctest::Approx(need).epsilon(0.015));
}

TEST_CASE("bolts: a bolt that cannot be placed is refused in words") {
    const auto error = [](const char* key, nlohmann::json value) {
        BoltedRings rings;
        rings.study["bolts"][0][key] = std::move(value);
        auto out = rings.run(0, 1000);
        CHECK(out["ok"] == false);
        return out.value("error", std::string());
    };
    CHECK(error("head", {0, 0, 47}).find("under the head") != std::string::npos);
    CHECK(error("size", "M11").find("M11") != std::string::npos);
    CHECK(error("torque_nm", 40).find("not both") != std::string::npos);
    CHECK(error("tork", 40).find("tork") != std::string::npos);
    BoltedRings loose;
    loose.study.erase("contact");
    CHECK(loose.run(0, 1000)["error"].get<std::string>().find("contact") != std::string::npos);
}

// A 6 mm rib standing on a 10 mm plate, held by a fillet weld along each side of it. What the
// welds carry has to add up to the load, and the stress in them is the hand calculation's.
namespace {

// The two meshes meet node to node unless the plate gets its own number of elements.
nlohmann::json rib_study(int across, double fx, double fz, nlohmann::json material,
                         int plate_across = 0, int plate_along = 10, bool quadratic_elements = false) {
    Mesh m;
    add_box(m, plate_across > 0 ? plate_across : 10 * across, plate_along, 2 * across, -30, 0, 0, 60, 40, 10);
    add_box(m, across, 10, 4 * across, -3, 0, 10, 6, 40, 30);
    if (quadratic_elements) m = quadratic(m, false);
    const auto at = [&](double z) {
        nlohmann::json samples = nlohmann::json::array();
        for (int i : nodes_at_z(m, z)) samples.push_back({m.points[i * 3], m.points[i * 3 + 1], z});
        return nlohmann::json{{"points", samples}, {"tol_mm", 0.001}};
    };
    const auto weld = [](double x) {
        return nlohmann::json{{"path", {{x, 0, 10}, {x, 40, 10}}}, {"leg_mm", 3}, {"thickness_mm", 6}};
    };
    return {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", quadratic_elements ? 10 : 4}, {"material", std::move(material)},
         {"fixtures", nlohmann::json::array({at(0)})},
         {"loads", nlohmann::json::array({{{"faces", at(40)}, {"type", "force"}, {"vector", {fx, 0, fz}}}})},
         {"contact", {{"max_gap_mm", 0.05}}},
         {"welds", nlohmann::json::array({weld(-3), weld(3)})}};
}

nlohmann::json welded_rib(int across, double fx, double fz, nlohmann::json material,
                          int plate_across = 0, int plate_along = 10, bool quadratic_elements = false) {
    return chudware::sim::fea_run_static(
        rib_study(across, fx, fz, std::move(material), plate_across, plate_along, quadratic_elements));
}

const nlohmann::json kMildSteel = {{"name", "steel_a36"}, {"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", 250.0}};

}  // namespace

TEST_CASE("welds: two fillet welds share a pull, whatever the mesh") {
    for (int across : {2, 3}) {
        const auto out = welded_rib(across, 0, 8000, kMildSteel);
        INFO(across, " elements across the rib: ", out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        CHECK(out["reactions"]["equilibrium_error_pct"].get<double>() < 0.1);
        for (const auto& w : out["welds"]["welds"]) {
            // The plate bends and pulls each weld sideways too: 4060 N in all on finer meshes.
            CHECK(w["force_n"].get<double>() == doctest::Approx(4060).epsilon(0.03));
            // 4000 N on 40 mm: 100 N/mm over a 0.707 x 3 mm throat.
            CHECK(w["weld_stress_mpa"].get<double>() == doctest::Approx(100 / (0.707 * 3)).epsilon(0.1));
            CHECK(w["haz_yield_mpa"].get<double>() == doctest::Approx(250));
        }
        CHECK(out["welds"]["verdict"] == "draft");  // linear elements: never a pass
        CHECK(out["material_id"].empty() == false);
    }
}

TEST_CASE("welds: a repeated load gives each weld the life of its own class") {
    const auto check_of = [](const nlohmann::json& weld, const std::string& crack) {
        for (const auto& c : weld["checks"])
            if (c["crack"] == crack) return c;
        FAIL("no check for a crack ", crack);
        return nlohmann::json();
    };
    const auto life = [](int across, double fx, double fz, double lmin, const nlohmann::json& metal) {
        nlohmann::json study = rib_study(across, fx, fz, metal, 0, 10, true);
        study["material"]["ultimate_mpa"] = 400.0;
        study["fatigue"] = {{"se_corrected_mpa", 150.0}, {"ultimate_mpa", 400.0}, {"lmin", lmin}, {"lmax", 1.0}};
        const auto out = chudware::sim::fea_run_fatigue(study);
        INFO(out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        REQUIRE(out["welds"]["welds"].size() == 2);
        // The faces beside a weld press on each other as the mesh has it. No size of element settles that.
        CHECK(out.value("warnings", nlohmann::json::array()).dump().find("contact_pressure_coarse") == std::string::npos);
        for (const auto& w : out["welds"]["welds"])
            for (const auto& c : w["checks"])
                MESSAGE(across, " across, ", fx, " N aside, ", fz, " N up: ", c.dump());
        return out;
    };
    for (const int across : {2, 3}) {
        // 500 N to and fro bends the rib at the edge of the bead, 3 mm up: 500 x 27 / (40 x 6^2 / 6) = 56.25 MPa each way.
        const auto bent = life(across, 500, 0, -1.0, kMildSteel);
        for (const auto& w : bent["welds"]["welds"]) {
            const auto edge = check_of(w, "at the edge of the weld");
            CHECK(edge["stress_range_mpa"].get<double>() == doctest::Approx(112.5).epsilon(0.06));
            CHECK(edge["cycles"].get<double>() == doctest::Approx(2e6 * std::pow(90 / 112.5, 3)).epsilon(0.18));
            // The small weld gives way first. Statics asks for 2512 N on it one way, and as much the other way.
            CHECK(w["crack"] == "through the weld");
            CHECK(w["stress_range_mpa"].get<double>() > 2 * 2512 / (0.707 * 3 * 40));
        }
        // 8000 N on and off: 100 N/mm on each weld, 47 MPa in its throat, a class of 36.
        const auto pulled = life(across, 0, 8000, 0.0, kMildSteel);
        for (const auto& w : pulled["welds"]["welds"]) {
            CHECK(w["crack"] == "through the weld");
            CHECK(w["stress_range_mpa"].get<double>() == doctest::Approx(100 / (0.707 * 3)).epsilon(0.1));
        }
    }
}

TEST_CASE("welds: a butt weld across a pulled or bent plate has the plate's own stress") {
    // Two 60 x 40 x 10 mm plates end to end, held at one end. 20 kN on and off: 50 MPa, a class of 100 in steel.
    const auto run = [](int through, double fx, double fz, bool separate, double depth, double E, bool contact = true) {
        Mesh m;
        if (separate) {
            add_box(m, 12 * through / 2, 4 * through / 2, through, -60, 0, 0, 60, 40, 10);
            add_box(m, 12 * through / 2, 4 * through / 2, through, 0, 0, 0, 60, 40, 10);
        } else {
            add_box(m, 24 * through / 2, 4 * through / 2, through, -60, 0, 0, 120, 40, 10);
        }
        m = quadratic(m, false);
        const auto at = [&](double x) {
            nlohmann::json samples = nlohmann::json::array();
            for (std::size_t i = 0; i < m.points.size() / 3; ++i)
                if (std::abs(m.points[i * 3] - x) < 1e-6) samples.push_back({x, m.points[i * 3 + 1], m.points[i * 3 + 2]});
            return nlohmann::json{{"points", samples}, {"tol_mm", 0.001}};
        };
        nlohmann::json metal = kMildSteel;
        if (E < 1e5) metal = {{"name", "aluminum_6061_t6"}, {"nu", 0.33}, {"yield_mpa", 276.0}};
        metal["E_mpa"] = E;
        metal["ultimate_mpa"] = 310.0;
        nlohmann::json study = {
            {"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 10}, {"material", metal},
            {"fixtures", nlohmann::json::array({at(-60)})},
            {"loads", nlohmann::json::array({{{"faces", at(60)}, {"type", "force"}, {"vector", {fx, 0, fz}}}})},
            {"contact", {{"max_gap_mm", 0.05}}},
            {"welds", nlohmann::json::array({{{"path", {{0, 0, 10}, {0, 40, 10}}}, {"type", "butt"}, {"depth_mm", depth}}})},
            {"fatigue", {{"se_corrected_mpa", 100.0}, {"ultimate_mpa", 310.0}, {"lmin", 0.0}, {"lmax", 1.0}}}};
        if (!contact) study.erase("contact");
        const auto out = chudware::sim::fea_run_fatigue(study);
        INFO(out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        MESSAGE("stress range ", out["welds"]["welds"][0].value("stress_range_mpa", 0.0), " MPa");
        return out["welds"]["welds"][0];
    };
    for (const bool separate : {true, false}) {
        const auto pulled = run(2, 20000, 0, separate, 10, kE);
        CHECK(pulled["crack"] == "at the edge of the weld");
        CHECK(pulled["stress_range_mpa"].get<double>() == doctest::Approx(50).epsilon(0.05));
        // Below the knee of the curve, 100 x (2 / 10)^(1/3) = 58.5 MPa, the slope is 5.
        CHECK(pulled["cycles"].get<double>() == doctest::Approx(1e7 * std::pow(58.48 / 50, 5)).epsilon(0.25));
    }
    // One solid without contact is solved once and scaled. The answer is the same.
    CHECK(run(2, 20000, 0, false, 10, kE, false)["cycles"].get<double>() ==
          doctest::Approx(run(2, 20000, 0, false, 10, kE)["cycles"].get<double>()).epsilon(1e-6));
    // 600 N down at the end, 50 to 60 mm away: 600 x 50 / (40 x 10^2 / 6) = 45 MPa at the far edge of the bead, more at
    // the near one: 63 MPa. It pulls on top and presses below, and both count.
    const auto bent = run(2, 0, -600, true, 10, kE);
    CHECK(bent["stress_range_mpa"].get<double>() == doctest::Approx(63).epsilon(0.06));
    // A weld half through carries 20 kN on 5 mm, 2.5 mm off its middle: 100 + 300 MPa, a class of 36.
    const auto shallow = run(2, 20000, 0, true, 5, kE);
    CHECK(shallow["crack"] == "through the weld");
    CHECK(shallow["stress_range_mpa"].get<double>() == doctest::Approx(400).epsilon(0.05));
    CHECK(shallow["fatigue_class_mpa"] == 36.0);
    const auto aluminum = run(2, 20000, 0, true, 10, 69000);
    CHECK(aluminum["fatigue_class_mpa"] == 40.0);
    // Steel and aluminum only.
    const auto other = run(2, 20000, 0, true, 10, 110000);
    CHECK(!other.contains("cycles"));
    CHECK(other.contains("note"));
}

TEST_CASE("welds: a bent or off-centre butt weld is judged on its bending too") {
    // The plates of the test above. The load at the free end, 60 mm from the weld, bends it by 60 times the force.
    const auto run = [](int through, double fx, double fz, double depth, double line_z = 10.0) {
        Mesh m;
        add_box(m, 12 * through / 2, 4 * through / 2, through, -60, 0, 0, 60, 40, 10);
        add_box(m, 12 * through / 2, 4 * through / 2, through, 0, 0, 0, 60, 40, 10);
        m = quadratic(m, false);
        const auto at = [&](double x) {
            nlohmann::json samples = nlohmann::json::array();
            for (std::size_t i = 0; i < m.points.size() / 3; ++i)
                if (std::abs(m.points[i * 3] - x) < 1e-6) samples.push_back({x, m.points[i * 3 + 1], m.points[i * 3 + 2]});
            return nlohmann::json{{"points", samples}, {"tol_mm", 0.001}};
        };
        const auto out = chudware::sim::fea_run_static(
            {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 10}, {"material", kMildSteel},
             {"fixtures", nlohmann::json::array({at(-60)})},
             {"loads", nlohmann::json::array({{{"faces", at(60)}, {"type", "force"}, {"vector", {fx, 0, fz}}}})},
             {"contact", {{"max_gap_mm", 0.05}}},
             {"welds", nlohmann::json::array({{{"path", {{0, 0, line_z}, {0, 40, line_z}}}, {"type", "butt"},
                                               {"depth_mm", depth}, {"thickness_mm", 10}}})}});
        INFO(out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        return out["welds"];
    };
    const auto stress = [](const nlohmann::json& report) { return report["welds"][0]["weld_stress_mpa"].get<double>(); };
    for (const int through : {2, 4}) {
        CAPTURE(through);
        CHECK(stress(run(through, 20000, 0, 10)) == doctest::Approx(50).epsilon(0.02));
        // 6 x 2000 x 60 / (40 x 10^2) = 180 MPa, and 5 MPa of shear. Allowed is 0.6 x 250 = 150.
        for (const double line_z : {10.0, 5.0}) {
            CAPTURE(line_z);
            const auto bent = run(through, 0, -2000, 10, line_z);
            CHECK(stress(bent) == doctest::Approx(std::hypot(180, 5 * std::sqrt(3.0))).epsilon(0.02));
            CHECK(bent["welds"][0]["used"].get<double>() == doctest::Approx(1.2).epsilon(0.02));
            CHECK(bent["verdict"] == "fail");
        }
        // Half through and bent open: 6 x 1000 x 60 / (40 x 5^2) = 360 MPa. Bent shut, the rest of the faces presses.
        CHECK(stress(run(through, 0, 1000, 5)) == doctest::Approx(360).epsilon(0.05));
        CHECK(stress(run(through, 0, -1000, 5)) < 180);
        // Half through and pulled: 100 MPa, and the pull is 2.5 mm off the middle of the weld: 300 MPa more.
        CHECK(stress(run(through, 20000, 0, 5)) == doctest::Approx(400).epsilon(0.05));
    }
}

TEST_CASE("welds: a rib welded on both sides is not judged on the peak at the other weld") {
    // 500 N at 30 mm bends the 6 x 40 mm rib to 500 x 30 / (40 x 6^2 / 6) = 62.5 MPa at the plate.
    // The first row beside each weld is skipped, so the stress judged is a little less than that.
    for (const int across : {4, 6}) {
        const auto out = welded_rib(across, 500, 0, kMildSteel);
        INFO(across, " elements across: ", out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        for (const auto& w : out["welds"]["welds"]) {
            CHECK(w["beside_stress_mpa"].get<double>() < 1.1 * 62.5);
            CHECK(w["beside_stress_mpa"].get<double>() > 0.5 * 62.5);
        }
        const auto& summary = out["summary"];
        CHECK(summary["max_von_mises_reduction"] == "node_averaged_excluding_fixture_ring2_and_weld_bead");
        CHECK(summary["max_von_mises_mpa"].get<double>() < 1.25 * 62.5);
        CHECK(summary["max_von_mises_raw_mpa"].get<double>() >= summary["max_von_mises_mpa"].get<double>());
    }
}

TEST_CASE("welds: a rib pushed sideways pulls on its weld as hard as statics asks") {
    // The rib can only push on the plate within its own 6 mm. So the pulled weld carries at least
    // 500 x 30 / 6 = 2500 N upward, and half of the 500 N sideways: 2512 N.
    for (const int across : {2, 4, 6}) {
        const auto out = welded_rib(across, 500, 0, kMildSteel);
        INFO(across, " elements across: ", out.value("error", std::string()));
        REQUIRE(out["ok"] == true);
        double pulled = 0.0;
        for (const auto& w : out["welds"]["welds"]) pulled = std::max(pulled, w["force_n"].get<double>());
        MESSAGE(across, " elements across: the pulled weld carries ", pulled, " N");
        CHECK(pulled > 0.99 * 2512);
        CHECK(pulled < 1.6 * 2512);
    }
}

TEST_CASE("welds: one linear element through the rib is too few for a pass") {
    const auto out = welded_rib(1, 500, 0, kMildSteel);
    INFO(out.value("error", std::string()));
    REQUIRE(out["ok"] == true);
    CHECK(out["welds"]["verdict"] != "pass");
    CHECK(out["welds"]["warnings"].dump().find("one element through") != std::string::npos);
    CHECK(out["welds"]["headline"].get<std::string>().find("little margin") == std::string::npos);
}

TEST_CASE("welds: in parts modelled as one piece only the metal beside the weld is judged") {
    Mesh m;
    add_box(m, 12, 8, 4, 0, 0, 0, 60, 40, 10);
    const auto at = [&](double z) {
        nlohmann::json samples = nlohmann::json::array();
        for (int i : nodes_at_z(m, z)) samples.push_back({m.points[i * 3], m.points[i * 3 + 1], z});
        return nlohmann::json{{"points", samples}, {"tol_mm", 0.001}};
    };
    const auto out = chudware::sim::fea_run_static(
        {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 4}, {"material", kMildSteel},
         {"fixtures", nlohmann::json::array({at(0)})},
         {"loads", nlohmann::json::array({{{"faces", at(10)}, {"type", "force"}, {"vector", {0, 0, 5000}}}})},
         {"welds", nlohmann::json::array({{{"path", {{30, 0, 10}, {30, 40, 10}}}, {"leg_mm", 3}}})}});
    INFO(out.value("error", std::string()));
    REQUIRE(out["ok"] == true);
    CHECK(out["welds"]["verdict"] == "draft");  // linear elements: never a pass
    CHECK(out["welds"]["not_checked"][0].get<std::string>().find("the weld itself") == 0);
}

TEST_CASE("welds: a welded assembly that only rests on something still has to be held") {
    Mesh m;
    add_box(m, 12, 8, 2, -30, 0, -10, 60, 40, 10);  // the fixed block it stands on
    add_box(m, 20, 10, 4, -30, 0, 0, 60, 40, 10);
    add_box(m, 2, 10, 8, -3, 0, 10, 6, 40, 30);
    const auto at = [&](double z, double x_min) {
        nlohmann::json samples = nlohmann::json::array();
        for (int i : nodes_at_z(m, z))
            if (m.points[i * 3] >= x_min) samples.push_back({m.points[i * 3], m.points[i * 3 + 1], z});
        return nlohmann::json{{"points", samples}, {"tol_mm", 0.001}};
    };
    const auto weld = [](double x) {
        return nlohmann::json{{"path", {{x, 0, 10}, {x, 40, 10}}}, {"leg_mm", 3}, {"thickness_mm", 6}};
    };
    const auto run = [&](double sideways, double down, double friction = 0.0) {
        return chudware::sim::fea_run_static(
            {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 4}, {"material", kMildSteel},
             {"fixtures", nlohmann::json::array({at(-10, -100)})},
             {"loads", nlohmann::json::array(
                 {{{"faces", at(40, -100)}, {"type", "force"}, {"vector", {0, 0, -down}}},
                  {{"faces", at(10, 29.9)}, {"type", "force"}, {"vector", {sideways, 0, 0}}}})},
             {"contact", {{"max_gap_mm", 0.05}, {"friction", friction}}},
             {"welds", nlohmann::json::array({weld(-3), weld(3)})}});
    };
    const auto pressed = run(1, 8000);
    INFO(pressed.value("error", std::string()));
    REQUIRE(pressed["ok"] == true);
    CHECK(pressed["contact"]["contact_carries_load"] == true);
    CHECK(pressed["contact"]["load_path"]["fraction"].get<double>() == doctest::Approx(1.0).epsilon(0.02));
    // Nothing but friction, which is not given, would stop this one from sliding away.
    const auto sliding = run(4000, 1700);
    CHECK(sliding["ok"] == false);
    INFO(sliding.value("error", std::string()));
    CHECK(sliding.value("error", std::string()).find("not held against this load") != std::string::npos);
    // With friction the welded parts hold or slide as one: 1500 N against 0.3 or 0.1 x 8000 N.
    const auto held = run(1500, 8000, 0.3);
    INFO(held.value("error", std::string()));
    REQUIRE(held["ok"] == true);
    CHECK(held["contact"]["load_path"]["unsupported_fraction"].get<double>() < 1e-3);
    double least = 1e9;
    for (const auto& pair : held["contact"]["pairs"])
        if (const auto& f = pair["friction"]; f["bodies"] == nlohmann::json({1, 2})) {
            CHECK(f["force_n"].get<double>() == doctest::Approx(1500).epsilon(1e-3));
            least = f["slip_safety_factor"].get<double>();
        }
    CHECK(least == doctest::Approx(1.6).epsilon(0.02));
    const auto slid = run(1500, 8000, 0.1);
    CHECK(slid["ok"] == false);
    CHECK_MESSAGE(slid.value("error", std::string()).find("Not held: bodies 2, 3 ") != std::string::npos,
                  slid.value("error", std::string()));
}

TEST_CASE("welds: parts with different meshes pass on force and moment") {
    // No plate node lies on either weld line, and few lie across from a rib node.
    const auto pulled = welded_rib(3, 0, 8000, kMildSteel, 28, 13);
    INFO(pulled.value("error", std::string()));
    REQUIRE(pulled["ok"] == true);
    CHECK(pulled["reactions"]["equilibrium_error_pct"].get<double>() < 0.1);
    for (const auto& w : pulled["welds"]["welds"]) {
        CHECK(w["force_n"].get<double>() == doctest::Approx(4000).epsilon(0.03));
        CHECK(w["weld_stress_mpa"].get<double>() == doctest::Approx(100 / (0.707 * 3)).epsilon(0.1));
    }
    // Pushed sideways at the top, the joint has to carry a moment down to the plate.
    const auto pushed = welded_rib(3, 500, 0, kMildSteel, 28, 13);
    INFO(pushed.value("error", std::string()));
    REQUIRE(pushed["ok"] == true);
    CHECK(pushed["reactions"]["equilibrium_error_pct"].get<double>() < 0.1);
    CHECK(pushed["reactions"]["moment_error_pct"].get<double>() < 0.1);
}

TEST_CASE("welds: an undersized weld fails and says what size it needs") {
    const auto out = welded_rib(2, 0, 30000, kMildSteel);
    INFO(out.value("error", std::string()));
    REQUIRE(out["ok"] == true);
    CHECK(out["welds"]["verdict"] == "fail");
    // 375 N/mm: over 0.3 x 482 on the throat needs 3.7 mm, over 0.4 x 250 beside it 3.75 mm.
    CHECK(out["welds"]["welds"][0]["leg_needed_mm"].get<double>() == doctest::Approx(3.75).epsilon(0.1));
}

TEST_CASE("welds: heat-treated aluminum is weaker beside the weld, and only there") {
    const nlohmann::json aluminum = {{"name", "aluminum_6061_t6"}, {"E_mpa", 69000.0}, {"nu", 0.33}, {"yield_mpa", 276.0}};
    // Linear elements give no safety factor.
    const auto out = welded_rib(2, 0, 8000, aluminum, 0, 10, true);
    INFO(out.value("error", std::string()));
    REQUIRE(out["ok"] == true);
    const auto& w = out["welds"]["welds"][0];
    CHECK(w["haz_yield_mpa"].get<double>() == doctest::Approx(115));
    CHECK(w["haz_reach_mm"].get<double>() == doctest::Approx(20));
    CHECK(w["haz_is_estimate"] == false);
    // Safety factor times stress gives back the strength each element was judged with.
    std::set<int> strengths;
    for (std::size_t e = 0; e < out["element_von_mises"].size(); ++e) {
        const double fos = out["element_factor_of_safety"][e], vm = out["element_von_mises"][e];
        if (fos < 14.9) strengths.insert(static_cast<int>(std::lround(fos * vm)));
    }
    CHECK(strengths == std::set<int>{115, 276});
}

TEST_CASE("welds: a weld that joins nothing is refused in words") {
    auto study = nlohmann::json{{"path", {{0, 0, 0}}}, {"leg_mm", 3}};
    std::vector<chudware::sim::WeldSpec> specs;
    std::string error;
    CHECK_FALSE(chudware::sim::parse_welds(nlohmann::json::array({study}), specs, error));
    CHECK(error.find("two or more points") != std::string::npos);
    study = {{"path", {{0, 0, 0}, {10, 0, 0}}}, {"type", "butt"}};
    CHECK_FALSE(chudware::sim::parse_welds(nlohmann::json::array({study}), specs, error));
    CHECK(error.find("depth_mm") != std::string::npos);
}

// The rib with a heavy block on it, 2 kg, which the welds alone hold: an oscillator of one mass.
namespace {

nlohmann::json shaken_rib(int across, nlohmann::json direction) {
    nlohmann::json metal = kMildSteel;
    metal.update({{"density_g_cm3", 7.85}, {"ultimate_mpa", 400.0}, {"endurance_mpa", 200.0}});
    nlohmann::json study = rib_study(across, 0, 0, metal, 0, 10, true);
    study["masses"] = nlohmann::json::array({{{"faces", study["loads"][0]["faces"]}, {"mass_g", 2000.0}}});
    study["base_motion"] = {{"direction", std::move(direction)}, {"damping", 0.02}};
    study.erase("loads");
    study.erase("contact");
    return study;
}

nlohmann::json shaken(const nlohmann::json& study, int modes = 6) {
    auto out = chudware::sim::fea_run_modal(study, modes);
    INFO(out.value("error", std::string()));
    REQUIRE(out["ok"] == true);
    return out;
}

double most_used(const nlohmann::json& welds) {
    double most = 0.0;
    for (const auto& w : welds["welds"]) most = std::max(most, w["used"].get<double>());
    return most;
}

}  // namespace

TEST_CASE("welds: a welded rib swings on its welds, not on glued faces") {
    for (const int across : {2, 3}) {
        nlohmann::json study = shaken_rib(across, {0, 0, 1});
        study["base_motion"]["sweep_hz"] = {10.0};
        const auto out = shaken(study);
        // Pulled up by its weight, the block moves by u: then f = sqrt(g / u) / (2 pi).
        nlohmann::json still = study;
        still.erase("base_motion");
        still["contact"] = {{"max_gap_mm", 0.05}};
        still["gravity_g"] = {0, 0, 1};
        const auto pulled = chudware::sim::fea_run_static(still);
        INFO(pulled.value("error", std::string()));
        REQUIRE(pulled["ok"] == true);
        const double hz = std::sqrt(9806.65 / pulled["summary"]["max_disp_mm"].get<double>()) / (2 * 3.14159265358979);
        double upward = 0.0, share = 0.0;  // the mode that lifts the block
        for (std::size_t m = 0; m < 6; ++m)
            if (const double part = out["effective_mass"]["percent"][m][2].get<double>(); part > share) share = part, upward = out["freqs_hz"][m].get<double>();
        nlohmann::json glued = study;
        glued.erase("welds");
        nlohmann::json one = study;  // a weld on one side only is a hinge, and the frequency drops
        one["welds"].erase(1);
        glued["interfaces"] = {{"default", "bonded"}, {"max_gap_mm", 0.05}};
        const auto stiff = shaken(glued), hinged = shaken(one);
        MESSAGE(across, " across: ", upward, " Hz up, from the static pull ", hz, "; first ", out["freqs_hz"][0].get<double>(), " Hz, glued ",
                stiff["freqs_hz"][0].get<double>(), ", welded on one side ", hinged["freqs_hz"][0].get<double>());
        CHECK(upward == doctest::Approx(hz).epsilon(0.03));
        CHECK(out["freqs_hz"][0].get<double>() == doctest::Approx(stiff["freqs_hz"][0].get<double>()).epsilon(0.01));
        CHECK(hinged["freqs_hz"][0].get<double>() < 0.8 * stiff["freqs_hz"][0].get<double>());
        CHECK(hinged["warnings"].dump().find("weld_hinge: in mode(s) 1") != std::string::npos);
        CHECK(out.value("warnings", nlohmann::json::array()).dump().find("weld_hinge") == std::string::npos);
        // Far below its resonance the shaken part is loaded as by its weight.
        const double used = most_used(out["shaking"]["sine"]["welds"]);
        CHECK(used == doctest::Approx(most_used(pulled["welds"])).epsilon(0.03));
    }
}

TEST_CASE("welds: shaking loads a weld as an oscillator of one mass does") {
    for (const nlohmann::json& direction : {nlohmann::json{0, 0, 1}, nlohmann::json{1, 0, 0}}) {
        nlohmann::json study = shaken_rib(2, direction);
        study["base_motion"]["sweep_hz"] = {10.0};
        const auto slow = shaken(study);
        double hz = 0.0, share = 0.0;
        const std::size_t axis = direction[2] == 1 ? 2 : 0;
        for (std::size_t m = 0; m < 6; ++m)
            if (const double part = slow["effective_mass"]["percent"][m][axis].get<double>(); part > share) share = part, hz = slow["freqs_hz"][m].get<double>();
        const double still = most_used(slow["shaking"]["sine"]["welds"]);

        // At its resonance 1 / (2 z) times as much, and a little more for the support that moves too.
        study["base_motion"]["sweep_hz"] = {hz};
        const auto sine = shaken(study)["shaking"]["sine"]["welds"];
        MESSAGE("along ", direction.dump(), ": ", hz, " Hz, ", share, " % of the mass, used ", still, " at rest, ", most_used(sine), " at the resonance");
        CHECK(most_used(sine) / still == doctest::Approx(25.0).epsilon(0.05));

        // A sweep through it: every cycle takes its share, as large as the oscillator swings at its frequency.
        auto through = study;
        through["base_motion"]["sweep_hz"] = {hz / 3, 3 * hz};
        through["base_motion"]["sweep_oct_min"] = 2.0;
        through["base_motion"]["sweeps"] = 5;
        const auto swept = shaken(through)["shaking"]["sine"]["welds"];
        for (std::size_t w = 0; w < 2; ++w) {
            const auto& tired = swept["welds"][w]["crack"];
            double damage = 0.0;
            for (double r = 1.0 / 3; r < 3; r += 1e-4)
                damage += 1e-4 * hz * 60 / (2 * std::log(2.0)) /
                    chudware::mechanical::weld_life(tired["fatigue_class_mpa"], sine["welds"][w]["crack"]["stress_range_mpa"].get<double>() / 25 /
                                                    std::hypot(1 - r * r, 0.04 * r)).cycles;
            MESSAGE("  swept: ", tired.dump(), " against ", 0.5 / damage, " sweeps");
            REQUIRE(tired["where"] == sine["welds"][w]["crack"]["where"]);
            CHECK(tired["life_sweeps"].get<double>() == doctest::Approx(0.5 / damage).epsilon(0.1));
            CHECK(tired["life_factor"].get<double>() == doctest::Approx(tired["life_sweeps"].get<double>() / 5).epsilon(1e-4));
        }

        // Miles: rms = sqrt(pi / 2 f Q W), here for a spectrum that is flat around the resonance. Reported are three of them.
        const double level = 1e-3, rms = std::sqrt(3.14159265358979 / 2 * hz * 25.0 * level);
        study["base_motion"].erase("sweep_hz");
        study["base_motion"]["psd"] = {{hz / 30, level}, {5 * hz, level}};
        study["base_motion"]["duration_s"] = 60.0;
        const auto random = shaken(study)["shaking"]["random"]["welds"];
        MESSAGE("  random: ", random.dump());
        CHECK(most_used(random) == doctest::Approx(3 * rms * still).epsilon(0.05));
        for (std::size_t w = 0; w < 2; ++w) {
            const auto& tired = sine["welds"][w]["crack"];
            const auto& tires = random["welds"][w]["crack"];
            REQUIRE(tired["where"] == tires["where"]);
            // The same place swings by the same share of what one g does, at its resonance.
            CHECK(tires["stress_range_mpa"].get<double>() / tired["stress_range_mpa"].get<double>() == doctest::Approx(3 * rms / 25.0).epsilon(0.05));
            CHECK(tires["life_s"].get<double>() ==
                  doctest::Approx(chudware::sim::random_weld_life_s(tires["fatigue_class_mpa"], tires["stress_range_mpa"].get<double>() / 6, hz)).epsilon(0.1));
            CHECK(tires["life_factor"].get<double>() == doctest::Approx(tires["life_s"].get<double>() / 60).epsilon(1e-3));
        }

        // Both in one study: the welds crack long before the metal, and the shares of the one that is worse add up.
        through["base_motion"]["psd"] = study["base_motion"]["psd"];
        through["base_motion"]["duration_s"] = 60.0;
        through["base_motion"]["life_used"] = 0.01;
        through["material"]["ultimate_mpa"] = 1000.0;
        through["material"]["endurance_mpa"] = 500.0;
        const auto life = shaken(through)["shaking"]["life"];
        double most = 0.0;
        for (std::size_t w = 0; w < 2; ++w)
            most = std::max(most, 1 / swept["welds"][w]["crack"]["life_factor"].get<double>() + 1 / random["welds"][w]["crack"]["life_factor"].get<double>());
        MESSAGE("  together: ", life.dump());
        CHECK(life["of"].get<std::string>().rfind("weld ", 0) == 0);
        CHECK(life["used"].get<double>() == doctest::Approx(most).epsilon(1e-3));
        CHECK(life["life_factor"].get<double>() == doctest::Approx(1 / (most + 0.01)).epsilon(1e-3));
    }
}

TEST_CASE("welds: shaking bends a butt weld as the same steady push does") {
    // Two 60 x 40 x 10 mm plates end to end, held at one end and shaken square to them, far below their resonance.
    for (const double depth : {10.0, 5.0}) {
        CAPTURE(depth);
        Mesh m;
        add_box(m, 12, 4, 2, -60, 0, 0, 60, 40, 10);
        add_box(m, 12, 4, 2, 0, 0, 0, 60, 40, 10);
        m = quadratic(m, false);
        nlohmann::json held = nlohmann::json::array();
        for (std::size_t i = 0; i < m.points.size() / 3; ++i)
            if (std::abs(m.points[i * 3] + 60) < 1e-6) held.push_back({-60, m.points[i * 3 + 1], m.points[i * 3 + 2]});
        nlohmann::json metal = kMildSteel;
        metal["density_g_cm3"] = 7.85;
        nlohmann::json study = {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 10}, {"material", metal},
                                {"fixtures", nlohmann::json::array({{{"points", held}, {"tol_mm", 0.001}}})},
                                {"welds", nlohmann::json::array({{{"path", {{0, 0, 10}, {0, 40, 10}}}, {"type", "butt"},
                                                                  {"depth_mm", depth}, {"thickness_mm", 10}}})}};
        nlohmann::json still = study;
        still["contact"] = {{"max_gap_mm", 0.05}};
        still["gravity_g"] = {0, 0, 20};
        const auto pushed = chudware::sim::fea_run_static(still);
        INFO(pushed.value("error", std::string()));
        REQUIRE(pushed["ok"] == true);
        study["base_motion"] = {{"direction", {0, 0, 1}}, {"accel_g", 20.0}, {"damping", 0.02}, {"sweep_hz", {10.0}}};
        study["interfaces"] = {{"default", "free"}, {"max_gap_mm", 0.05}};
        const auto sine = shaken(study)["shaking"]["sine"]["welds"]["welds"][0];
        const auto& steady = pushed["welds"]["welds"][0];
        MESSAGE("steady ", steady.dump(), "\n shaken ", sine.dump());
        CHECK(steady["bending_stress_mpa"].get<double>() > 0.9 * steady["weld_stress_mpa"].get<double>());
        CHECK(sine["weld_stress_mpa"].get<double>() == doctest::Approx(steady["weld_stress_mpa"].get<double>()).epsilon(0.02));
        CHECK(sine["force_per_length_n_mm"].get<double>() == doctest::Approx(steady["force_per_length_n_mm"].get<double>()).epsilon(0.02));
        if (depth == 10.0) continue;
        // Half through, it cracks from its root, and swings both ways.
        CHECK(sine["crack"]["where"] == "through the weld");
        CHECK(sine["crack"]["stress_range_mpa"].get<double>() == doctest::Approx(2 * steady["weld_stress_mpa"].get<double>()).epsilon(0.02));
    }
}

TEST_CASE("welds: random shaking cracks a weld when the damage of its peaks adds up to one half") {
    for (const double rms : {2.0, 10.0, 60.0}) {
        const double per_s = 120.0;
        double damage = 0.0;
        for (double z = 0.0005; z < 14; z += 0.001)
            damage += 0.001 * z * std::exp(-z * z / 2) / chudware::mechanical::weld_life(36.0, 2 * z * rms).cycles;
        CHECK(chudware::sim::random_weld_life_s(36.0, rms, per_s) == doctest::Approx(0.5 / (per_s * damage)).epsilon(1e-4));
    }
    CHECK(chudware::sim::random_weld_life_s(36.0, 0.0, 100.0) == std::numeric_limits<double>::infinity());
}

TEST_CASE("welds: a shaken weldment says what its welds cannot take") {
    nlohmann::json study = shaken_rib(2, {1, 0, 0});
    study["base_motion"].update({{"accel_g", 20.0}, {"sweep_hz", {20.0, 2000.0}}, {"shock_levels", {{100, 50}, {2000, 1000}}}});
    const auto out = shaken(study);
    const auto& sine = out["shaking"]["sine"]["welds"];
    CHECK(sine["verdict"] == "fail");
    CHECK(out["warnings"].dump().find("weld_overloaded: under the sine weld") != std::string::npos);
    CHECK_FALSE(out["shaking"]["shock"]["welds"]["welds"][0].contains("crack"));
    // The metal under the bead is judged by the force on the weld, so its stress is not the peak.
    CHECK(out["shaking"]["sine"]["max_von_mises_raw_mpa"].get<double>() >= out["shaking"]["sine"]["max_von_mises_mpa"].get<double>());

    nlohmann::json unknown = study;
    unknown["material"].erase("yield_mpa");
    CHECK(chudware::sim::fea_run_modal(unknown, 6)["error"].get<std::string>().find("yield_mpa") != std::string::npos);
    nlohmann::json apart = study;
    for (auto& w : apart["welds"])
        for (auto& p : w["path"]) p[2] = 35.0;
    CHECK(chudware::sim::fea_run_modal(apart, 6)["error"].get<std::string>().find("no two parts meet along its path") != std::string::npos);
    // Titanium: the force on the weld is judged, its life is not known.
    nlohmann::json titanium = study;
    titanium["material"].update({{"name", "ti_6al_4v"}, {"E_mpa", 114000.0}, {"density_g_cm3", 4.43}, {"yield_mpa", 880.0}, {"ultimate_mpa", 950.0}});
    const auto light = shaken(titanium)["shaking"]["sine"]["welds"];
    CHECK(light["welds"][0]["note"].get<std::string>().find("no fatigue data") != std::string::npos);
    CHECK(light["verdict"] != "pass");
}

// ── Friction in a study. The kernel is held to exact answers in test_fea_verification.cpp ──
namespace {

// Equal blocks of 12 x 12 x 6 mm on top of each other, the lowest one held at its foot.
struct BlockStack {
    Mesh m;
    nlohmann::json study;
    int blocks = 0;

    explicit BlockStack(int n) : blocks(n) {
        for (int i = 0; i < n; ++i) add_box(m, 4 + i % 2, 4 + i % 2, 2, 0.0, 0.0, 6.0 * i, 12.0, 12.0, 6.0);
        study = {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 4},
                 {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", kYield}}},
                 {"fixtures", nlohmann::json::array({level(0.0)})},
                 {"contact", {{"max_gap_mm", 0.1}, {"max_iterations", 50}}}};
    }
    nlohmann::json level(double z) const {
        nlohmann::json samples = nlohmann::json::array();
        for (int i : nodes_at_z(m, z))
            samples.push_back({m.points[i * 3], m.points[i * 3 + 1], m.points[i * 3 + 2]});
        return {{"points", samples}, {"tol_mm", 0.001}};
    }
    // On the top face: `down` presses, `side` pushes along x.
    nlohmann::json run(double side, double down, double friction = -1.0) {
        study["loads"] = nlohmann::json::array({nlohmann::json{
            {"faces", level(6.0 * blocks)}, {"type", "force"}, {"vector", {side, 0, -down}}}});
        if (friction >= 0.0) study["contact"]["friction"] = friction;
        return chudware::sim::fea_run_static(study);
    }
};

std::string error_of(const nlohmann::json& out) { return out.value("error", std::string()); }
bool says(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

}  // namespace

TEST_CASE("friction: a block stays on a slope until the slope reaches the friction coefficient") {
    // Statics: a weight W on a slope pushes with W cos and pulls with W sin, so it slides at
    // tan(slope) = friction whatever W is.
    const double W = 4000.0, mu = 0.2;
    for (const double share : {0.3, 0.7, 0.95, 1.05, 1.5}) {
        const double slope = std::atan(share * mu);
        const auto out = BlockStack(2).run(W * std::sin(slope), W * std::cos(slope), mu);
        CAPTURE(share);
        INFO(error_of(out));
        if (share > 1.0) {
            REQUIRE(out["ok"] == false);
            CHECK(says(error_of(out), "slides away"));
            CHECK(says(error_of(out), "Not held: body 2 "));
            CHECK_FALSE(out.contains("displacement"));
            continue;
        }
        REQUIRE(out["ok"] == true);
        const auto& f = out["contact"]["pairs"][0]["friction"];
        CHECK(f["bodies"] == nlohmann::json({1, 2}));
        CHECK(f["force_n"].get<double>() == doctest::Approx(W * std::sin(slope)).epsilon(1e-3));
        CHECK(f["force_vector_n"][0].get<double>() == doctest::Approx(-W * std::sin(slope)).epsilon(1e-3));
        CHECK(f["limit_n"].get<double>() == doctest::Approx(mu * W * std::cos(slope)).epsilon(1e-3));
        CHECK(f["slip_safety_factor"].get<double>() == doctest::Approx(1.0 / share).epsilon(5e-3));
        CHECK((f["state"] == "sticks" || f["state"] == "partly slides"));
        CHECK(out["contact"]["load_path"]["unsupported_fraction"].get<double>() < 1e-3);
        CHECK(out["plausibility"]["flag"] == "ok");
        CHECK(out["reactions"]["equilibrium_error_pct"].get<double>() < 0.05);
        CHECK(out["reactions"]["moment_error_pct"].get<double>() < 0.05);
        CHECK(says(out.value("warnings", nlohmann::json::array()).dump(), "contact_near_sliding") == (share > 0.8));
    }
}

TEST_CASE("friction: a block whose points all creep still holds") {
    // The blocks spread a little differently under the push. With so little friction every point of
    // the face slips, each its own way, while friction still holds the block as a whole.
    const double down = 4000.0, mu = 0.002;
    for (const double share : {0.5, 0.9}) {
        const auto out = BlockStack(2).run(share * mu * down, down, mu);
        CAPTURE(share);
        INFO(error_of(out));
        REQUIRE(out["ok"] == true);
        const auto& f = out["contact"]["pairs"][0]["friction"];
        CAPTURE(f.dump());
        CHECK(f["sticking_pairs"] == 0);
        CHECK(f["state"] == "partly slides");
        CHECK(f["slip_safety_factor"].get<double>() == doctest::Approx(1.0 / share).epsilon(0.02));
        const std::string warnings = out.value("warnings", nlohmann::json::array()).dump();
        CHECK_FALSE_MESSAGE(says(warnings, "contact_slides"), warnings);
        CHECK(says(warnings, "contact_near_sliding") == (share > 0.8));
    }
}

TEST_CASE("friction: zero and absent are the frictionless solve, bit for bit") {
    const auto numbers = [](nlohmann::json out) {
        REQUIRE(out["ok"] == true);
        nlohmann::json kept;
        for (const char* key : {"displacement", "von_mises", "stress_xx", "stress_xz", "summary", "reactions"})
            kept[key] = out[key];
        kept["pairs"] = out["contact"]["pairs"];
        CHECK_FALSE(out["contact"].contains("friction"));
        return kept.dump();
    };
    const std::string absent = numbers(BlockStack(2).run(0, 4000));
    CHECK(numbers(BlockStack(2).run(0, 4000, 0.0)) == absent);
    BlockStack by_pair(2);
    by_pair.study["contact"]["friction_pairs"] = nlohmann::json::array({{1, 2, 0.0}});
    CHECK(numbers(by_pair.run(0, 4000)) == absent);
}

TEST_CASE("friction: a pair of bodies can have its own coefficient") {
    // The side load on the top block crosses both faces with the same push.
    const double down = 4000.0, side = 0.2 * down;
    BlockStack stack(3);
    auto out = stack.run(side, down, 0.4);
    INFO(error_of(out));
    REQUIRE(out["ok"] == true);
    for (const auto& pair : out["contact"]["pairs"]) {
        CHECK(pair["friction"]["force_n"].get<double>() == doctest::Approx(side).epsilon(1e-3));
        CHECK(pair["friction"]["slip_safety_factor"].get<double>() == doctest::Approx(2.0).epsilon(5e-3));
    }
    stack.study["contact"]["friction_pairs"] = nlohmann::json::array({{3, 2, 0.25}});
    out = stack.run(side, down);
    INFO(error_of(out));
    REQUIRE(out["ok"] == true);
    for (const auto& pair : out["contact"]["pairs"]) {
        const bool upper = pair["friction"]["bodies"] == nlohmann::json({2, 3});
        CHECK(pair["friction"]["coefficient"].get<double>() == (upper ? 0.25 : 0.4));
        CHECK(pair["friction"]["slip_safety_factor"].get<double>() ==
              doctest::Approx(upper ? 1.25 : 2.0).epsilon(5e-3));
    }
    stack.study["contact"]["friction_pairs"] = nlohmann::json::array({{2, 3, 0.1}});
    out = stack.run(side, down);
    REQUIRE(out["ok"] == false);
    CHECK_MESSAGE(says(error_of(out), "Not held: body 3 "), error_of(out));
    // Slippery below: the two upper blocks go together.
    stack.study["contact"]["friction_pairs"] = nlohmann::json::array({{1, 2, 0.1}});
    out = stack.run(side, down);
    REQUIRE(out["ok"] == false);
    CHECK_MESSAGE(says(error_of(out), "Not held: bodies 2, 3 "), error_of(out));
}

TEST_CASE("friction: a setting that cannot be used is refused in words") {
    const auto refused = [](const nlohmann::json& contact, const char* part, const nlohmann::json& more = {}) {
        BlockStack stack(2);
        stack.study["contact"].update(contact);
        if (more.is_object()) stack.study.update(more, true);
        const auto out = stack.run(0, 4000);
        CHECK(out["ok"] == false);
        CHECK_MESSAGE(says(error_of(out), part), error_of(out));
    };
    refused({{"friction", -0.1}}, "from 0 to 2");
    refused({{"friction", "dry"}}, "from 0 to 2");
    refused({{"friction_pairs", {{1, 2}}}}, "friction_pairs");
    refused({{"friction_pairs", {{1, 1, 0.2}}}}, "friction_pairs");
    refused({{"friction_pairs", {{1, 2, 0.2}, {2, 1, 0.3}}}}, "once");
    refused({{"friction_pairs", {{1, 3, 0.2}}}}, "names bodies 1 and 3");
    refused({{"friction", 0.2}}, "plasticity",
            {{"material", {{"plasticity", {{"yield_mpa", kYield}, {"hardening_mpa", 1000.0}}}}}});
    // A repeated load has a history, and this friction is for a load applied once.
    BlockStack cycled(2);
    cycled.study["contact"]["friction"] = 0.2;
    cycled.study["material"]["ultimate_mpa"] = 600.0;
    cycled.study["loads"] = nlohmann::json::array();
    const auto life = chudware::sim::fea_run_fatigue(cycled.study);
    CHECK(life["ok"] == false);
    CHECK_MESSAGE(says(error_of(life), "applied once"), error_of(life));
}

TEST_CASE("yielding: one limit for the metal, its safety factor and every body") {
    const double down = 0.5 * kYield * 144.0;
    BlockStack stack(2);
    stack.study = quadratic(stack.study);  // linear elements give no safety factor
    stack.m.points = stack.study["points"].get<std::vector<double>>();
    stack.study["fixtures"] = nlohmann::json::array({stack.level(0.0)});
    stack.study["material"]["plasticity"] = {{"yield_mpa", 1.4 * kYield}, {"hardening_mpa", 1000.0}, {"tol", 0.05}};
    auto out = stack.run(0, down);
    INFO(error_of(out));
    REQUIRE(out["ok"] == true);
    CHECK(out["material_yield_mpa"][0].get<double>() == doctest::Approx(1.4 * kYield));
    CHECK(out["summary"]["min_fos"].get<double>() * out["summary"]["max_von_mises_mpa"].get<double>() ==
          doctest::Approx(1.4 * kYield).epsilon(0.01));
    CHECK(says(out["warnings"].dump(), "loose_tolerance"));

    // With a material per body each yields at its own strength, so another limit would be ignored.
    const nlohmann::json steel = {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", kYield}};
    BlockStack two(2);
    two.study["material"] = {{"per_body", {{"1", steel}, {"2", steel}}}, {"plasticity", {{"yield_mpa", kYield}}}};
    out = two.run(0, down);
    CHECK(out["ok"] == false);
    CHECK_MESSAGE(says(error_of(out), "its own yield_mpa"), error_of(out));
    two.study["material"].erase("plasticity");
    two.study["material"]["default"] = steel;
    two.study["material"]["default"]["plasticity"] = {{"enabled", true}};
    out = two.run(0, down);
    CHECK(out["ok"] == false);
    CHECK_MESSAGE(says(error_of(out), "whole study"), error_of(out));
}

TEST_CASE("friction: the iterative solver finds the same sticking and sliding points") {
    BlockStack a(2), b(2);
    const auto direct = a.run(700, 4000, 0.2);
    REQUIRE(direct["ok"] == true);
    b.study["contact"]["friction"] = 0.2;
    nlohmann::json iterative;
    {
        const chudware::sim::FeaIterativeSolverScope scope;
        iterative = b.run(700, 4001);  // another load, so the saved answer is not returned
    }
    INFO(error_of(iterative));
    REQUIRE(iterative["ok"] == true);
    const auto &f = direct["contact"]["pairs"][0]["friction"], &g = iterative["contact"]["pairs"][0]["friction"];
    CHECK(f["sticking_pairs"] == g["sticking_pairs"]);
    CHECK(f["sliding_pairs"] == g["sliding_pairs"]);
    CHECK(f["force_n"].get<double>() == doctest::Approx(g["force_n"].get<double>()).epsilon(1e-3));
    CHECK(direct["summary"]["max_disp_mm"].get<double>() ==
          doctest::Approx(iterative["summary"]["max_disp_mm"].get<double>()).epsilon(2e-3));
}

TEST_CASE("friction: a bolted joint slides when friction is used up, and the bolt takes the rest") {
    // Statics: friction and the bolt shank together hold the side load; friction alone stops at
    // the coefficient times the clamp.
    const double mu = 0.15;
    const auto joint = [&](double side) {
        BoltedRings rings;
        rings.study["contact"]["friction"] = mu;
        auto out = rings.run(side, 0);
        INFO(error_of(out));
        REQUIRE(out["ok"] == true);
        const auto& f = out["contact"]["pairs"][0]["friction"];
        const double held = -f["force_vector_n"][0].get<double>();
        const double shank = out["bolts"]["bolts"][0]["side_force_n"];
        const double clamp = out["bolts"]["clamped_faces"][0]["clamp_in_service_n"];
        CAPTURE(side);
        CHECK(held + shank == doctest::Approx(side).epsilon(5e-3));
        CHECK(held <= mu * clamp * 1.0001);
        CHECK(f["limit_n"].get<double>() == doctest::Approx(mu * clamp).epsilon(1e-3));
        return out;
    };
    const auto held = joint(1500);
    CHECK(held["contact"]["pairs"][0]["friction"]["state"] != "slides");
    CHECK(held["bolts"]["clamped_faces"][0]["slip_safety_factor"].get<double>() > 1.5);
    CHECK(held["bolts"]["verdict"] == "draft");
    const auto slid = joint(6000);
    CHECK(slid["contact"]["pairs"][0]["friction"]["state"] == "slides");
    CHECK(slid["bolts"]["clamped_faces"][0]["slip_safety_factor"].get<double>() == doctest::Approx(1.0));
    CHECK(slid["bolts"]["bolts"][0]["side_force_n"].get<double>() > 2500.0);
    CHECK(slid["bolts"]["verdict"] == "fail");

    BoltedRings twice;
    twice.study["contact"]["friction"] = mu;
    twice.study["bolt_friction"] = mu;
    const auto refused = twice.run(1500, 0);
    CHECK(refused["ok"] == false);
    CHECK_MESSAGE(says(error_of(refused), "not both"), error_of(refused));
}

// ── Symmetry planes and rollers beside parts that touch ──
namespace {

// The mesh and its mirror image across the plane where coordinate `axis` is 0, as one piece.
Mesh mirrored(const Mesh& m, int axis) {
    Mesh out = m;
    std::vector<int> image(m.points.size() / 3);
    for (std::size_t i = 0; i < image.size(); ++i) {
        std::array<double, 3> p{m.points[i * 3], m.points[i * 3 + 1], m.points[i * 3 + 2]};
        image[i] = static_cast<int>(p[axis] == 0.0 ? i : out.points.size() / 3);
        if (p[axis] == 0.0) continue;
        p[axis] = -p[axis];
        out.points.insert(out.points.end(), p.begin(), p.end());
    }
    for (std::size_t e = 0; e < m.tets.size(); e += 4)  // two corners swapped: a mirror turns them round
        for (int v : {1, 0, 2, 3}) out.tets.push_back(image[m.tets[e + v]]);
    return out;
}

// A thin plate on a block, both cut by the planes x = 0 and y = 0, pushed in the middle. The
// plate bends and its rim lifts off. Few enough elements for the contact stiffness, which goes by
// the size of at most 2000 of them, to be the same in the cut and the whole mesh.
struct Cut {
    double gap = 0.0, friction = 0.0, side = 0.0, down = 3000.0, yield = 0.0, reach = 1.5;
    int planes = 2;  // 2: a quarter of the part, cut at x = 0 and y = 0. 1: a half, cut at y = 0
    int nodes = 4;

    nlohmann::json study(bool whole) const {
        Mesh m;
        for (const double x0 : planes == 2 ? std::vector<double>{0.0} : std::vector<double>{0.0, -6.0}) {
            Mesh part;
            add_box(part, 4, 4, 2, 0.0, 0.0, 0.0, 6.0, 6.0, 6.0);
            add_box(part, 4, 4, 1, 0.0, 0.0, 6.0 + gap, 6.0, 6.0, 1.5);
            m = x0 < 0.0 ? mirrored(part, 0) : part;
        }
        if (whole && planes == 2) m = mirrored(m, 0);
        if (whole) m = mirrored(m, 1);
        nlohmann::json out = {{"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 4}};
        if (nodes == 10) out = ::quadratic(out);
        const std::vector<double> points = out["points"];
        const auto where = [&](auto&& wanted) {
            nlohmann::json samples = nlohmann::json::array();
            for (std::size_t i = 0; i < points.size(); i += 3)
                if (wanted(points[i], points[i + 1], points[i + 2]))
                    samples.push_back({points[i], points[i + 1], points[i + 2]});
            return nlohmann::json{{"points", samples}, {"tol_mm", 0.001}};
        };
        const double share = whole ? 1.0 : planes == 2 ? 0.25 : 0.5, top = 7.5 + gap, r = reach + 1e-6;
        out["material"] = {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", yield > 0.0 ? yield : 1e6}};
        out["fixtures"] = nlohmann::json::array({where([](double, double, double z) { return z == 0.0; })});
        out["loads"] = nlohmann::json::array({{{"faces", where([&](double x, double y, double z) {
                                                    return z == top && std::abs(x) < r && std::abs(y) < r;
                                                })},
                                               {"type", "force"},
                                               {"vector", {share * side, 0.0, -share * down}}}});
        out["contact"] = {{"max_gap_mm", 0.1}, {"max_iterations", 60}};
        if (friction > 0.0) out["contact"]["friction"] = friction;
        if (yield > 0.0) out["material"]["plasticity"] = {{"enabled", true}, {"hardening_mpa", 2000.0}};
        for (int axis = 0; axis < 2 && !whole; ++axis) {
            if (axis == 0 && planes == 1) continue;
            auto plane = where([&](double x, double y, double) { return (axis == 0 ? x : y) == 0.0; });
            plane["dofs"] = nlohmann::json::array({axis});
            out["fixtures"].push_back(plane);
        }
        return out;
    }
};

}  // namespace

TEST_CASE("contact: a part cut at its symmetry planes answers like the whole part") {
    std::vector<Cut> cases(7);
    cases[1].friction = 0.2;
    cases[2].gap = 0.01;
    cases[3].planes = 1;
    cases[3].friction = 0.3;
    cases[3].side = 400.0;
    cases[4].planes = 1;
    cases[4].reach = 6.0;
    cases[5].yield = 250.0;
    cases[6].nodes = 10;
    for (std::size_t i = 0; i < cases.size(); ++i) {
        CAPTURE(i);
        const Cut& c = cases[i];
        const auto cut_study = c.study(false), whole_study = c.study(true);
        const auto cut = chudware::sim::fea_run_static(cut_study), whole = chudware::sim::fea_run_static(whole_study);
        INFO("cut: " << error_of(cut) << "  whole: " << error_of(whole));
        REQUIRE(cut["ok"] == true);
        REQUIRE(whole["ok"] == true);
        // Where the two bodies touch, the point of the block comes first in both meshes.
        std::map<std::array<long long, 3>, std::vector<std::size_t>> at, met;
        const std::vector<double> all = whole_study["points"], own = cut_study["points"];
        const auto key = [](const std::vector<double>& p, std::size_t n) {
            return std::array{std::llround(p[n * 3] * 1e6), std::llround(p[n * 3 + 1] * 1e6),
                              std::llround(p[n * 3 + 2] * 1e6)};
        };
        for (std::size_t n = 0; n < all.size() / 3; ++n) at[key(all, n)].push_back(n);
        const std::vector<double> u = cut["displacement"], v = whole["displacement"];
        double off = 0.0, most = 0.0;
        for (std::size_t n = 0; n < own.size() / 3; ++n) {
            auto& before = met[key(own, n)];
            const std::size_t same = at.at(key(own, n)).at(before.size());
            before.push_back(n);
            for (int d = 0; d < 3; ++d) {
                most = std::max(most, std::abs(u[n * 3 + d]));
                off = std::max(off, std::abs(u[n * 3 + d] - v[same * 3 + d]));
            }
        }
        MESSAGE("case " << i << ": differs by at most " << off / most << " of the largest movement");
        CHECK(off < 1e-3 * most);
        const double parts = c.planes == 2 ? 4.0 : 2.0;
        const auto& a = cut["contact"]["pairs"][0];
        const auto& b = whole["contact"]["pairs"][0];
        CHECK(parts * a["contact_force_n"].get<double>() == doctest::Approx(c.down).epsilon(2e-3));
        CHECK(parts * a["contact_area_mm2"].get<double>() ==
              doctest::Approx(b["contact_area_mm2"].get<double>()).epsilon(1e-3));
        if (c.reach < 6.0) CHECK(b["contact_area_mm2"].get<double>() < 0.9 * 144.0);
        CHECK(cut["reactions"]["equilibrium_error_pct"].get<double>() < 0.01);
        if (c.side > 0.0)
            CHECK(parts * std::abs(a["friction"]["force_vector_n"][0].get<double>()) ==
                  doctest::Approx(c.side).epsilon(2e-3));
    }
}

TEST_CASE("contact: a symmetry plane or roller holds what it says and no more") {
    const auto refusal = [](const nlohmann::json& study) {
        const auto out = chudware::sim::fea_run_static(study);
        CHECK(out["ok"] == false);
        return error_of(out);
    };
    Cut lifts;
    lifts.down = -100.0;
    CHECK_MESSAGE(says(refusal(lifts.study(false)), "contact separated"), refusal(lifts.study(false)));
    // Pushed sideways without friction the plate slides away: the plane y = 0 does not stop it.
    Cut slides;
    slides.planes = 1;
    slides.side = 1500.0;
    const std::string why = refusal(slides.study(false));
    CHECK_MESSAGE(says(why, "slides away"), why);
    CHECK(refusal(slides.study(true)) == why);
    // Planes alone can hold the block below. Without the one under it, it can move down.
    Cut c;
    auto rollers = c.study(false);
    rollers["fixtures"][0]["dofs"] = {2};
    const auto held = chudware::sim::fea_run_static(rollers);
    INFO(error_of(held));
    REQUIRE(held["ok"] == true);
    CHECK(held["contact"]["pairs"][0]["contact_force_n"].get<double>() == doctest::Approx(750.0).epsilon(2e-3));
    rollers["fixtures"].erase(0);
    CHECK_MESSAGE(says(refusal(rollers), "rigid-body modes free"), refusal(rollers));
    // One roller on both of the faces that press on each other would carry the load past them.
    auto across = c.study(false);
    auto joint = across["fixtures"][0];
    joint["points"] = nlohmann::json::array();
    const std::vector<double> points = across["points"];
    for (std::size_t i = 0; i < points.size(); i += 3)
        if (points[i + 2] == 6.0) joint["points"].push_back({points[i], points[i + 1], points[i + 2]});
    joint["dofs"] = {2};
    across["fixtures"].push_back(joint);
    CHECK_MESSAGE(says(refusal(across), "holds both faces where body 1 and body 2 touch"), refusal(across));
}

TEST_CASE("contact: a symmetry plane may pass beside a bolt but not through it") {
    // Two 36 x 18 mm plates of 8 mm with bolts through holes at x = -9 and x = 9, or the piece x > 0
    // with one of them. Pulled apart evenly, both give the bolt the same force.
    const auto joint = [](double from, bool cut) {
        Mesh m;
        for (const double z : {0.0, 8.0}) {
            const int nx = cut ? 12 : 24;
            Mesh plate;
            add_box(plate, nx, 12, 2, from, 0.0, z, cut ? 18.0 : 36.0, 18.0, 8.0);
            const int base = static_cast<int>(m.points.size() / 3);
            std::vector<int> tets;
            for (std::size_t e = 0; e < plate.tets.size(); e += 24) {  // one cell
                double x = 0.0, y = 0.0;
                for (int v = 0; v < 24; ++v) {
                    x = std::max(x, std::abs(plate.points[plate.tets[e + v] * 3]));
                    y = std::max(y, plate.points[plate.tets[e + v] * 3 + 1]);
                }
                const bool hole = x > 6.1 && x < 12.1 && y > 6.1 && y < 12.1;
                for (int v = 0; v < 24 && !hole; ++v) tets.push_back(base + plate.tets[e + v]);
            }
            m.points.insert(m.points.end(), plate.points.begin(), plate.points.end());
            m.tets.insert(m.tets.end(), tets.begin(), tets.end());
        }
        const auto where = [&](auto&& wanted) {
            nlohmann::json samples = nlohmann::json::array();
            for (std::size_t i = 0; i < m.points.size(); i += 3)
                if (wanted(m.points[i], m.points[i + 1], m.points[i + 2]))
                    samples.push_back({m.points[i], m.points[i + 1], m.points[i + 2]});
            return nlohmann::json{{"points", samples}, {"tol_mm", 0.001}};
        };
        const auto rim = [](double y) { return y < 1.6 || y > 16.4; };
        nlohmann::json study = {
            {"points", m.points}, {"tets", m.tets}, {"nodes_per_elem", 4},
            {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", 640.0}}},
            {"fixtures", nlohmann::json::array({where([&](double, double y, double z) { return z == 0.0 && rim(y); })})},
            {"loads", nlohmann::json::array({{{"faces", where([&](double, double y, double z) {
                                                   return z == 16.0 && rim(y);
                                               })},
                                              {"type", "force"}, {"vector", {0, 0, cut ? 3000.0 : 6000.0}}}})},
            {"contact", {{"max_gap_mm", 0.05}, {"max_iterations", 60}}},
            {"bolts", nlohmann::json::array()}};
        for (const double x : cut ? std::vector<double>{9.0} : std::vector<double>{-9.0, 9.0})
            study["bolts"].push_back({{"head", {x, 9, 16}}, {"nut", {x, 9, 0}}, {"size", "M6"}, {"grade", "8.8"},
                                      {"preload_n", 8000}});
        if (cut) {
            auto plane = where([&](double x, double, double) { return x == from; });
            plane["dofs"] = {0};
            study["fixtures"].push_back(plane);
        }
        return chudware::sim::fea_run_static(study);
    };
    const auto whole = joint(-18.0, false), half = joint(0.0, true);
    INFO(error_of(whole) << error_of(half));
    REQUIRE(whole["ok"] == true);
    REQUIRE(half["ok"] == true);
    const auto bolt = [](const nlohmann::json& out) { return out["bolts"]["bolts"].back()["bolt_force_n"].get<double>(); };
    CHECK(bolt(whole) > 8050.0);
    CHECK(bolt(half) == doctest::Approx(bolt(whole)).epsilon(2e-3));

    const auto through = joint(9.0, true);  // along the axis of the bolt
    CHECK(through["ok"] == false);
    CHECK_MESSAGE(error_of(through).find("bolt 1 lies on a symmetry plane") != std::string::npos, error_of(through));
}

TEST_CASE("contact: a roller counts in a study with resting parts") {
    // A bar held at x = 0 and carried by a roller at x = 60, with a block resting on its middle. The
    // roller was left out here: the bar bent as if nothing carried its far end.
    Mesh m;
    add_box(m, 24, 4, 2, 0.0, 0.0, 0.0, 60.0, 8.0, 4.0);
    add_box(m, 4, 4, 2, 25.0, 0.0, 4.0, 10.0, 8.0, 4.0);
    const auto mesh = quadratic({{"points", m.points}, {"tets", m.tets}});
    const std::vector<double> points = mesh["points"];
    const auto where = [&](auto&& wanted) {
        nlohmann::json samples = nlohmann::json::array();
        for (std::size_t i = 0; i < points.size(); i += 3)
            if (wanted(points[i], points[i + 2]))
                samples.push_back({points[i], points[i + 1], points[i + 2]});
        return nlohmann::json{{"points", samples}, {"tol_mm", 0.001}};
    };
    nlohmann::json study = {
        {"points", points}, {"tets", mesh["tets"]}, {"nodes_per_elem", 10},
        {"material", {{"E_mpa", kE}, {"nu", kNu}, {"yield_mpa", kYield}}},
        {"fixtures", nlohmann::json::array({where([](double x, double) { return x == 0.0; })})},
        {"loads", nlohmann::json::array({{{"faces", where([](double, double z) { return z == 8.0; })},
                                          {"type", "force"}, {"vector", {0.0, 0.0, -100.0}}}})},
        {"contact", {{"max_gap_mm", 0.1}, {"max_iterations", 60}}}};
    const auto alone = chudware::sim::fea_run_static(study);
    INFO(error_of(alone));
    REQUIRE(alone["ok"] == true);
    auto end = where([](double x, double) { return x == 60.0; });
    end["dofs"] = {2};
    study["fixtures"].push_back(end);
    const auto carried = chudware::sim::fea_run_static(study);
    INFO(error_of(carried));
    REQUIRE(carried["ok"] == true);
    // Beam theory, load in the middle: 5 F L^3 / 48 E I at the end of the free bar; the carried
    // one moves most at 0.447 L from the roller, by F L^3 / (48 sqrt(5) E I).
    const double EI = kE * 8.0 * 64.0 / 12.0, L3 = 60.0 * 60.0 * 60.0;
    CHECK(alone["summary"]["max_disp_mm"].get<double>() == doctest::Approx(5 * 100.0 * L3 / (48 * EI)).epsilon(0.05));
    CHECK(carried["summary"]["max_disp_mm"].get<double>() ==
          doctest::Approx(100.0 * L3 / (48 * std::sqrt(5.0) * EI)).epsilon(0.1));
}
#endif

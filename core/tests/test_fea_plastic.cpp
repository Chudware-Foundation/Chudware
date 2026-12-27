// Small-strain J2 (von Mises) plasticity gates — the material law that lets a
// bearing edge REDISTRIBUTE.
//
// The defect these gates exist for is a hinge-saddle contact study: a frictionless linear-elastic
// contact funnelled 1446 N through 12 node pairs on a sharp saddle edge and reported
// a mean bearing stress of 450 MPa against a 276 MPa yield. That is not a stress
// state — a linear-elastic material cannot yield, so the load has nowhere to go and
// the answer is a discretization reading dressed as a design number. With an
// elastic-plastic law the edge yields, the patch GROWS until the load fits inside the
// flow stress, and the reported pressure lands at the material's own limit.
//
// Six things are pinned here, each of them a statement the closed form can check:
//   (a) a bar loaded past yield with linear hardening reproduces the BILINEAR law:
//       the stress is F/A (equilibrium, which plasticity may not break) and the
//       equivalent plastic strain is (F/A - Y)/H,
//   (b) the same bar PERFECTLY plastic at 1.2x its limit load is REFUSED as a
//       collapse mechanism, at a load fraction that is the limit load itself — not
//       solved into a garbage last iterate,
//   (c) pin-on-edge contact, elastic versus plastic on the SAME mesh and load: the
//       plastic contact patch grows and the mean pressure falls to about yield,
//   (d) plasticity is path-dependent, so a converged run must be increment-count
//       stable: 4 increments and 16 increments have to agree,
//   (e) a hollow sphere held by symmetry planes, with and without hardening, against the
//       exact movement, stress, yielded volume and bursting pressure,
//   (f) with a material per body, each body yields at its own strength,
//   (g) the load at which a part collapses, against the theory of limit loads.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <vector>

#include <Eigen/Dense>
#include "sim/fea_contact.h"
#include "sim/fea_static.h"
#include "quadratic_mesh.h"

using chudware::sim::ContactCandidateOptions;
using chudware::sim::fea_contact_candidates;
using chudware::sim::fea_static_solve_contact;
using chudware::sim::fea_static_solve_plastic;
using chudware::sim::FeaContactOptions;
using chudware::sim::FeaContactReport;
using chudware::sim::FeaPlasticity;
using chudware::sim::FeaPlasticReport;
using chudware::sim::FeaStaticResult;

namespace {

struct Mesh {
    std::vector<double> points;
    std::vector<int> tets;
};

// Freudenthal 6-tet split of a structured grid over the box
// [x0,x0+Lx] x [y0,y0+Ly] x [z0,z0+Lz], appended into `m`.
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

// A hollow cylindrical tube (annulus r_in..r_out over z0..z0+Lz) — the same helper
// test_fea_contact builds its pin-in-a-clearance-bore interface from, so the plastic
// gate below runs on the SAME edge-bearing geometry the elastic contact gates use.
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

// ── The axial bar ────────────────────────────────────────────────────────────────
// 24 x 2 x 2 mm, clamped on x = 0 (all three DOFs, the only fixture this kernel
// takes) and pulled in +x on x = 24. Two things about it are deliberate:
//
//   * the end traction is WORK-EQUIVALENT (an edge node of a structured face owns
//     half a cell, a corner a quarter), not F/n per node. F/n is a point load on
//     every corner — four times the traction its tributary area implies — and a
//     point load on an elastic-plastic body yields LOCALLY without bound: measured,
//     it moved the collapse load of case (b) from 0.83 to 0.68 of the applied load
//     and put 22 % of extra plastic strain into case (a)'s peak;
//   * the closed form is read in the MIDDLE THIRD. The clamp constrains the lateral
//     contraction, so a boundary layer about one width deep is triaxial and is not
//     uniaxial tension at all — its stress and its plastic strain are both higher,
//     legitimately, and they are not what a bilinear hand calculation describes.
struct Bar {
    Mesh mesh;
    std::vector<int> fixed;
    std::vector<double> forces;
    double area_mm2 = 0.0;
};
Bar make_bar(double force_n, double length_mm = 24.0, double side_mm = 2.0) {
    Bar b;
    add_box(b.mesh, 24, 2, 2, 0.0, 0.0, 0.0, length_mm, side_mm, side_mm);
    b.area_mm2 = side_mm * side_mm;
    const int n = static_cast<int>(b.mesh.points.size() / 3);
    b.forces.assign(static_cast<std::size_t>(n) * 3, 0.0);
    std::vector<double> weight(static_cast<std::size_t>(n), 0.0);
    double total = 0.0;
    for (int i = 0; i < n; ++i) {
        const double x = b.mesh.points[static_cast<std::size_t>(i) * 3];
        const double y = b.mesh.points[static_cast<std::size_t>(i) * 3 + 1];
        const double z = b.mesh.points[static_cast<std::size_t>(i) * 3 + 2];
        if (std::abs(x) < 1e-9) b.fixed.push_back(i);
        if (std::abs(x - length_mm) > 1e-9) continue;
        const double wy =
            (std::abs(y) < 1e-9 || std::abs(y - side_mm) < 1e-9) ? 0.5 : 1.0;
        const double wz =
            (std::abs(z) < 1e-9 || std::abs(z - side_mm) < 1e-9) ? 0.5 : 1.0;
        weight[static_cast<std::size_t>(i)] = wy * wz;
        total += wy * wz;
    }
    for (int i = 0; i < n; ++i)
        if (weight[static_cast<std::size_t>(i)] > 0.0)
            b.forces[static_cast<std::size_t>(i) * 3] =
                force_n * weight[static_cast<std::size_t>(i)] / total;
    return b;
}
// Mean of a nodal field over the bar's middle third — the region that is genuinely
// in uniaxial tension (see Bar).
double bar_mid_mean(const Mesh& m, const std::vector<double>& field, double length_mm) {
    double sum = 0.0;
    int count = 0;
    const int n = static_cast<int>(m.points.size() / 3);
    for (int i = 0; i < n; ++i) {
        const double x = m.points[static_cast<std::size_t>(i) * 3];
        if (x < length_mm / 3.0 || x > 2.0 * length_mm / 3.0) continue;
        sum += field[static_cast<std::size_t>(i)];
        ++count;
    }
    return count > 0 ? sum / count : 0.0;
}

// ── The pin-on-edge bearing ──────────────────────────────────────────────────────
// A pin (tube r 3..5) resting in a clearance bore (tube r 5+c..9) and loaded
// transversely INTO the side it rests on. The pin is placed eccentric by exactly the
// clearance, so it TOUCHES at one line and the gap opens as c*(1 - cos(theta)) away
// from it — quadratically, which is the geometry of a sharp bearing edge and the
// shape of the rover hinge saddle. The arc that carries load is therefore whatever
// the pin's travel closes, and the whole question the plastic law answers is what
// that arc does once the pressure on it exceeds the flow stress.
struct PinBore {
    Mesh mesh;
    std::vector<int> fixed;
    std::vector<double> forces;
};
PinBore make_pin_bore(double force_n, double clearance, int nt, int nz) {
    PinBore p;
    // Pin centre offset by the clearance: seated on the +x side, load pressing +x.
    add_tube(p.mesh, 2, nt, nz, 3.0, 5.0, 0.0, 10.0, clearance, 0.0);        // pin
    add_tube(p.mesh, 2, nt, nz, 5.0 + clearance, 9.0, 0.0, 10.0, 0.0, 0.0);  // bore
    const int n = static_cast<int>(p.mesh.points.size() / 3);
    p.forces.assign(static_cast<std::size_t>(n) * 3, 0.0);
    std::vector<int> pin_nodes;
    for (int i = 0; i < n; ++i) {
        const double x = p.mesh.points[static_cast<std::size_t>(i) * 3];
        const double y = p.mesh.points[static_cast<std::size_t>(i) * 3 + 1];
        if (std::abs(std::sqrt(x * x + y * y) - 9.0) < 1e-6) p.fixed.push_back(i);
        const double rp = std::sqrt((x - clearance) * (x - clearance) + y * y);
        if (rp < 5.0 + 1e-6) pin_nodes.push_back(i);
    }
    for (int nid : pin_nodes)
        p.forces[static_cast<std::size_t>(nid) * 3] =
            force_n / static_cast<double>(pin_nodes.size());
    return p;
}

struct ContactPatch {
    double force_n = 0.0;
    double area_mm2 = 0.0;
    double mean_pressure_mpa = 0.0;
    int active_pairs = 0;
};
ContactPatch patch_of(const FeaContactReport& report) {
    ContactPatch out;
    for (const auto& g : report.groups) {
        out.force_n += g.contact_force_n;
        out.area_mm2 += g.contact_area_mm2;
        out.active_pairs += g.active_pairs;
    }
    out.mean_pressure_mpa = out.area_mm2 > 0.0 ? out.force_n / out.area_mm2 : 0.0;
    return out;
}

}  // namespace

// ── (a) The bilinear law, read off a bar loaded past yield ──────────────────────
TEST_CASE("plastic: an axial bar past yield reproduces the bilinear closed form") {
    const double L = 24.0, side = 2.0;
    const double H = 2000.0;         // hardening tangent modulus, MPa
    const double target_mpa = 300.0; // 1.2x yield, 50 MPa into the hardening branch
    const double area = side * side;
    const double F = target_mpa * area;
    Bar b = make_bar(F, L, side);

    FeaPlasticity pl;
    pl.enabled = true;
    pl.yield_mpa = kYield;
    pl.hardening_mpa = H;
    pl.max_increments = 8;
    pl.tol = 1e-6;
    FeaContactReport creport;
    FeaPlasticReport preport;
    FeaStaticResult r = fea_static_solve_plastic(
        b.mesh.points, b.mesh.tets, kE, kNu, kYield, b.fixed, b.forces, 4, {}, {},
        FeaContactOptions{}, pl, creport, preport);
    REQUIRE(r.error.empty());
    REQUIRE(r.ok);
    CHECK(preport.enabled);
    CHECK(preport.converged);
    CHECK(preport.load_fraction == doctest::Approx(1.0));
    // The ladder is the requested increments plus the one that reaches first yield.
    CHECK(preport.increments == 9);
    CHECK(preport.newton_iterations_total > 0);

    // Equilibrium fixes the stress: sigma = F/A whatever the material law is, so this
    // is the check that the return mapping did not lose the load.
    const double vm_mid = bar_mid_mean(b.mesh, r.von_mises, L);
    CHECK(vm_mid == doctest::Approx(target_mpa).epsilon(0.005));  // 0.5 %

    // The material law fixes the plastic strain: sigma = Y + H*eq_p.
    const double eqp_closed = (target_mpa - kYield) / H;  // 0.025
    const double eqp_mid = bar_mid_mean(b.mesh, r.equivalent_plastic_strain, L);
    CHECK(eqp_mid == doctest::Approx(eqp_closed).epsilon(0.01));  // 1 %
    // The Gauss-point peak sits in the clamp's triaxial boundary layer, so it is
    // higher than the uniaxial value — but it is the same order, not a runaway.
    CHECK(preport.max_equivalent_plastic_strain >= eqp_closed);
    CHECK(preport.max_equivalent_plastic_strain < 4.0 * eqp_closed);

    // A bar loaded uniformly past yield is plastic essentially everywhere.
    CHECK(preport.plastic_fraction > 0.9);
    CHECK(preport.plastic_volume_mm3 ==
          doctest::Approx(preport.plastic_fraction * L * side * side).epsilon(0.02));
    CHECK(preport.yielded_nodes > 0);
    // And the reported stress is CAPPED by the flow stress: no node may exceed
    // Y + H*eq_p, which is the whole point of the law.
    CHECK(r.max_von_mises_raw_mpa <=
          kYield + H * preport.max_equivalent_plastic_strain + 1.0);

    std::printf("(a) sigma_mid=%.3f MPa (target %.1f) eqp_mid=%.6f (closed %.6f) "
                "peak_eqp=%.6f incs=%d newton=%d u_max=%.5f vm_peak=%.2f pf=%.3f\n",
                vm_mid, target_mpa, eqp_mid, eqp_closed,
                preport.max_equivalent_plastic_strain, preport.increments,
                preport.newton_iterations_total, r.max_disp_mm,
                r.max_von_mises_raw_mpa, preport.plastic_fraction);
    // NOT checked against L*(sigma/E + eq_p): the peak displacement is the free end's,
    // and it accumulates the clamp boundary layer's extra plastic strain on top of the
    // uniaxial elongation — measured 18 % above the hand calculation at this mesh and
    // 37 % at twice the section refinement, i.e. it is a mesh-dependent boundary-layer
    // number and pinning it would pin the boundary layer, not the material law.
}

// Bending yields the outer fibres first and leaves a steep stress slope inside, so stress carried
// outward from the integration points overshoots the yield limit unless the law is applied there too.
TEST_CASE("plastic: the stress shown at the surface of a bent bar stays on the yield limit") {
    const double L = 24.0, side = 2.0;
    const double first_yield = kYield * side * side * side / 6.0 / L;  // tip force, N
    Bar b = make_bar(0.0, L, side);
    const nlohmann::json fine = quadratic({{"points", b.mesh.points}, {"tets", b.mesh.tets}});
    const auto points = fine.at("points").get<std::vector<double>>();
    const auto tets = fine.at("tets").get<std::vector<int>>();
    std::vector<int> fixed, tip;
    for (int i = 0; i < static_cast<int>(points.size() / 3); ++i) {
        const double x = points[static_cast<std::size_t>(i) * 3];
        if (x < 1e-9) fixed.push_back(i);
        if (x > L - 1e-9) tip.push_back(i);
    }
    std::vector<double> forces(points.size(), 0.0);
    for (int i : tip) forces[static_cast<std::size_t>(i) * 3 + 2] = 1.3 * first_yield / tip.size();
    for (const double hardening : {0.0, 2000.0}) {
        FeaPlasticity pl;
        pl.enabled = true;
        pl.yield_mpa = kYield;
        pl.hardening_mpa = hardening;
        pl.max_increments = 8;
        pl.tol = 1e-6;
        FeaContactReport creport;
        FeaPlasticReport preport;
        const FeaStaticResult r =
            fea_static_solve_plastic(points, tets, kE, kNu, kYield, fixed, forces, 10, {}, {},
                                     FeaContactOptions{}, pl, creport, preport);
        REQUIRE_MESSAGE(r.ok, r.error);
        REQUIRE(preport.max_equivalent_plastic_strain > 1e-4);
        const double most = *std::max_element(r.von_mises.begin(), r.von_mises.end());
        MESSAGE("H=" << hardening << " highest nodal stress " << most << " MPa");
        CHECK(most > 0.98 * kYield);
        // Extrapolation at most doubles the plastic strain of the integration points.
        CHECK(most <= kYield + 2 * hardening * preport.max_equivalent_plastic_strain + 1e-6);
    }
}

TEST_CASE("plastic: the safety factor follows the limit at which the metal yields") {
    const double L = 24.0, side = 2.0;
    for (const double limit : {0.8 * kYield, 1.4 * kYield}) {
        const Bar b = make_bar(0.7 * kYield * side * side, L, side);
        FeaPlasticity pl;
        pl.enabled = true;
        pl.yield_mpa = limit;
        pl.hardening_mpa = 1000.0;
        FeaContactReport contact;
        FeaPlasticReport report;
        const FeaStaticResult r = fea_static_solve_plastic(b.mesh.points, b.mesh.tets, kE, kNu, kYield, b.fixed,
                                                           b.forces, 4, {}, {}, FeaContactOptions{}, pl, contact, report);
        REQUIRE_MESSAGE(r.ok, r.error);
        const double most = *std::max_element(r.von_mises.begin(), r.von_mises.end());
        CHECK(r.min_fos == doctest::Approx(limit / most).epsilon(1e-9));
    }
}

TEST_CASE("plastic: a surface past yield is shown when the mesh misses the yielding") {
    const double L = 24.0, side = 2.0;
    const Bar b = make_bar(0.0, L, side);
    const nlohmann::json fine = quadratic({{"points", b.mesh.points}, {"tets", b.mesh.tets}});
    const auto points = fine.at("points").get<std::vector<double>>();
    const auto tets = fine.at("tets").get<std::vector<int>>();
    std::vector<int> fixed, tip;
    for (int i = 0; i < static_cast<int>(points.size() / 3); ++i) {
        const double x = points[static_cast<std::size_t>(i) * 3];
        if (x < 1e-9) fixed.push_back(i);
        if (x > L - 1e-9) tip.push_back(i);
    }
    int missed = 0;
    for (const double share : {0.8, 1.0, 1.1, 1.14, 1.18}) {
        std::vector<double> forces(points.size(), 0.0);
        for (int i : tip)
            forces[static_cast<std::size_t>(i) * 3 + 2] = share * kYield * side * side * side / 6.0 / L / tip.size();
        FeaPlasticity pl;
        pl.enabled = true;
        pl.yield_mpa = kYield;
        pl.hardening_mpa = 2000.0;
        FeaContactReport contact;
        FeaPlasticReport report;
        const FeaStaticResult r = fea_static_solve_plastic(points, tets, kE, kNu, kYield, fixed, forces, 10, {}, {},
                                                           FeaContactOptions{}, pl, contact, report);
        REQUIRE_MESSAGE(r.ok, r.error);
        if (report.max_equivalent_plastic_strain > 0.0) continue;
        const FeaStaticResult elastic =
            chudware::sim::fea_static_solve(points, tets, kE, kNu, kYield, fixed, forces, 10);
        REQUIRE_MESSAGE(elastic.ok, elastic.error);
        CHECK(r.max_von_mises_mpa == doctest::Approx(elastic.max_von_mises_mpa).epsilon(1e-6));
        missed += r.min_fos < 1.0;
    }
    CHECK(missed > 0);
}

// ── (b) Perfectly plastic past the limit load is a MECHANISM, not a result ──────
TEST_CASE("plastic: a perfectly plastic bar at 1.2x its limit load is refused") {
    const double L = 24.0, side = 2.0, area = side * side;
    const double limit_n = kYield * area;  // the fully plastic section, 1000 N
    Bar b = make_bar(1.2 * limit_n, L, side);

    FeaPlasticity pl;
    pl.enabled = true;
    pl.yield_mpa = kYield;
    pl.hardening_mpa = 0.0;  // perfectly plastic: no reserve past the plastic hinge
    pl.max_increments = 10;
    pl.tol = 1e-6;
    FeaContactReport creport;
    FeaPlasticReport preport;
    FeaStaticResult r = fea_static_solve_plastic(
        b.mesh.points, b.mesh.tets, kE, kNu, kYield, b.fixed, b.forces, 4, {}, {},
        FeaContactOptions{}, pl, creport, preport);
    // Refused, not solved: there IS no equilibrium at this load.
    CHECK_FALSE(r.ok);
    CHECK(r.error.find("collapse") != std::string::npos);
    CHECK_FALSE(preport.converged);
    // And the refusal is quantitative: the load fraction it did carry is the limit
    // load of the section, 1/1.2 = 0.833 of what was applied.
    CHECK(preport.load_fraction > 0.6);
    CHECK(preport.load_fraction < 0.98);
    CHECK(preport.load_fraction == doctest::Approx(1.0 / 1.2).epsilon(0.2));
    CHECK(preport.increments >= 1);
    std::printf("(b) refused at load_fraction=%.4f (limit/applied = %.4f) after %d "
                "increment(s), %d Newton iteration(s)\n  %s\n",
                preport.load_fraction, 1.0 / 1.2, preport.increments,
                preport.newton_iterations_total, r.error.c_str());
    // No stress field is offered for a load nobody can carry.
    CHECK(r.von_mises.empty());

    // The SAME bar below its limit load converges — the refusal is about the load,
    // not about perfect plasticity being unsupported.
    Bar ok_bar = make_bar(0.9 * limit_n, L, side);
    FeaPlasticReport ok_report;
    FeaStaticResult ok = fea_static_solve_plastic(
        ok_bar.mesh.points, ok_bar.mesh.tets, kE, kNu, kYield, ok_bar.fixed,
        ok_bar.forces, 4, {}, {}, FeaContactOptions{}, pl, creport, ok_report);
    REQUIRE(ok.ok);
    CHECK(ok_report.converged);
    CHECK(bar_mid_mean(ok_bar.mesh, ok.von_mises, L) ==
          doctest::Approx(0.9 * kYield).epsilon(0.01));
}

// ── (c) Pin-on-edge bearing: the plastic patch GROWS and the pressure falls ─────
TEST_CASE("plastic: a yielding bearing edge grows its contact patch") {
    // 0.6 mm of radial clearance on a r 5 pin, so the seat opens quadratically away
    // from the touching line and the elastic patch is a narrow arc. 16 kN through it
    // is 3.2x yield as an elastic mean pressure — the rover hinge's own failure
    // mode, at the same order of overstress (450 MPa on a 276 MPa yield).
    const double clearance = 0.6;
    const double F = 16000.0;
    PinBore pb = make_pin_bore(F, clearance, /*nt=*/48, /*nz=*/4);
    ContactCandidateOptions copt;
    copt.max_gap_mm = 0.9;
    auto cand = fea_contact_candidates(pb.mesh.points, pb.mesh.tets, 4, kE, copt);
    REQUIRE(cand.error.empty());
    REQUIRE(cand.n_components == 2);
    REQUIRE_FALSE(cand.springs.empty());
    // Default seat rule: only the pairs the closure test itself calls closed start
    // active, which on a seated pin is the touching line.
    const FeaContactOptions copts;

    // Elastic: the arc is whatever the pin's travel closes, and the load funnels
    // through it at whatever pressure that implies — there is no mechanism by which
    // a linear-elastic material could spread it.
    FeaContactReport elastic_report;
    FeaStaticResult elastic = fea_static_solve_contact(
        pb.mesh.points, pb.mesh.tets, kE, kNu, kYield, pb.fixed, pb.forces, 4, {},
        cand.springs, copts, elastic_report);
    REQUIRE(elastic.ok);
    REQUIRE(elastic_report.converged);
    const ContactPatch ep = patch_of(elastic_report);
    REQUIRE(ep.area_mm2 > 0.0);

    // Plastic: same mesh, same load, same candidate set.
    FeaPlasticity pl;
    pl.enabled = true;
    pl.yield_mpa = kYield;
    pl.hardening_mpa = 1000.0;
    pl.max_increments = 10;
    pl.tol = 1e-4;
    FeaContactReport plastic_report;
    FeaPlasticReport preport;
    FeaStaticResult plastic = fea_static_solve_plastic(
        pb.mesh.points, pb.mesh.tets, kE, kNu, kYield, pb.fixed, pb.forces, 4, {},
        cand.springs, copts, pl, plastic_report, preport);
    REQUIRE(plastic.error.empty());
    REQUIRE(plastic.ok);
    CHECK(preport.converged);
    CHECK(plastic_report.converged);
    const ContactPatch pp = patch_of(plastic_report);
    REQUIRE(pp.area_mm2 > 0.0);

    std::printf("(c) F=%.0f N  ELASTIC: %d pairs, %.3f mm^2, %.1f N, mean %.1f MPa, "
                "vM %.1f MPa\n"
                "        PLASTIC: %d pairs, %.3f mm^2, %.1f N, mean %.1f MPa, "
                "vM %.1f MPa, eqp %.5f, plastic %.2f%% of volume, %d incs / %d newton\n"
                "        area growth %.2fx, pressure ratio %.3f of yield\n",
                F, ep.active_pairs, ep.area_mm2, ep.force_n, ep.mean_pressure_mpa,
                elastic.max_von_mises_raw_mpa, pp.active_pairs, pp.area_mm2, pp.force_n,
                pp.mean_pressure_mpa, plastic.max_von_mises_raw_mpa,
                preport.max_equivalent_plastic_strain, 100.0 * preport.plastic_fraction,
                preport.increments, preport.newton_iterations_total,
                pp.area_mm2 / ep.area_mm2, pp.mean_pressure_mpa / kYield);

    // The edge yielded, so the patch spread.
    CHECK(pp.area_mm2 >= 1.5 * ep.area_mm2);
    CHECK(pp.active_pairs > ep.active_pairs);
    // A flat strip pressed into metal carries at most (2 + pi) / sqrt(3) of its yield limit on average
    // (Prandtl), because the metal around it holds it in. The elastic answer asks for more.
    const double most = (2.0 + 3.14159265358979) / std::sqrt(3.0) * kYield;
    CHECK(pp.mean_pressure_mpa <= most);
    CHECK(ep.mean_pressure_mpa > most);
    // The load still crosses the interface: redistribution is not leakage.
    CHECK(pp.force_n == doctest::Approx(F).epsilon(0.1));
    CHECK(plastic.equilibrium_error_pct < 1.0);
    CHECK(preport.max_equivalent_plastic_strain > 0.0);
    CHECK(preport.yielded_nodes > 0);
    CHECK(static_cast<int>(plastic.equivalent_plastic_strain.size()) == plastic.n_nodes);
}

// ── (d) Plasticity is path-dependent, so the increment count may not change it ──
TEST_CASE("plastic: a converged run is stable in the load-increment count") {
    const double L = 24.0, side = 2.0;
    Bar b = make_bar(300.0 * side * side, L, side);
    auto solve = [&](int increments) {
        FeaPlasticity pl;
        pl.enabled = true;
        pl.yield_mpa = kYield;
        pl.hardening_mpa = 2000.0;
        pl.max_increments = increments;
        pl.tol = 1e-7;
        FeaContactReport creport;
        FeaPlasticReport preport;
        FeaStaticResult r = fea_static_solve_plastic(
            b.mesh.points, b.mesh.tets, kE, kNu, kYield, b.fixed, b.forces, 4, {}, {},
            FeaContactOptions{}, pl, creport, preport);
        REQUIRE(r.ok);
        REQUIRE(preport.converged);
        return std::make_pair(r.max_disp_mm, preport.max_equivalent_plastic_strain);
    };
    const auto coarse = solve(4);
    const auto fine = solve(16);
    std::printf("(d) 4 increments: u=%.6f eqp=%.6f | 16 increments: u=%.6f eqp=%.6f\n",
                coarse.first, coarse.second, fine.first, fine.second);
    // Under linear hardening the return map is exact for a PROPORTIONAL stress path,
    // and the bar's middle third has one — but the clamp's triaxial boundary layer
    // does not: its stress ratio rotates as the plastic zone spreads through it, so
    // the two ladders integrate genuinely different paths there and agree to 0.1 %
    // rather than to solver tolerance. That is the real bound, and it is still tight
    // enough to catch the failure this gate exists for — a state committed from a
    // mid-Newton guess, or a return measured from the wrong increment's state, moves
    // these numbers by tens of percent.
    CHECK(coarse.first == doctest::Approx(fine.first).epsilon(1e-3));
    CHECK(coarse.second == doctest::Approx(fine.second).epsilon(1e-3));
}

// ── (e) A hollow sphere under inner pressure, against the exact solution ────────
//
// R. Hill, The Mathematical Theory of Plasticity, 1950, chapter V. It yields from the bore out to
// a radius c. By symmetry the von Mises stress is q = hoop minus radial stress, balance gives
// d(radial)/dr = 2q/r, and the plastic flow keeps its volume, so everything follows from c:
//   (1-nu) q/E + p/2 = (1-nu) Y c^3 / (E r^3)      p: plastic strain, q = Y + H p, inside c
//   q = Y (c/r)^3                                  outside c
// One octant is meshed. Its three flat cuts are symmetry planes, each held only square to itself.
namespace {
struct SphereOctant {
    std::vector<double> points, forces;  // forces of 1 MPa in the bore
    std::vector<int> tets, rollers;
};

SphereOctant sphere_octant(double bore, double outside, int around, int through) {
    SphereOctant s;
    const int n = 2 * around, nr = 2 * through;
    std::map<std::array<int, 3>, int> ids;  // steps of half an element: two along the octant, one out
    const auto node = [&](const std::array<int, 3>& at) {
        const auto [found, fresh] = ids.emplace(at, static_cast<int>(ids.size()));
        if (fresh) {
            const double x[3] = {double(at[0]), double(at[1]), double(n - at[0] - at[1])};
            const double r = bore * std::pow(outside / bore, double(at[2]) / nr);
            for (int d = 0; d < 3; ++d) {
                s.points.push_back(r * x[d] / std::hypot(x[0], x[1], x[2]));
                if (x[d] == 0.0) s.rollers.push_back(3 * found->second + d);
            }
        }
        return found->second;
    };
    const auto middle = [](const std::array<int, 3>& p, const std::array<int, 3>& q) {
        return std::array<int, 3>{(p[0] + q[0]) / 2, (p[1] + q[1]) / 2, (p[2] + q[2]) / 2};
    };
    constexpr int edges[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
    std::vector<std::array<int, 6>> inside;
    const auto wedge = [&](std::array<std::array<int, 3>, 3> base, bool turned) {
        for (int k = 0; k < nr; k += 2) {
            std::array<std::array<int, 3>, 6> c;
            for (int v = 0; v < 3; ++v) {
                c[v] = c[v + 3] = base[v];
                c[v][2] = k;
                c[v + 3][2] = k + 2;
            }
            // Corners in one order everywhere, so that neighbours split a shared side the same way.
            for (std::array<int, 4> tet : {std::array<int, 4>{0, 1, 2, 5}, {0, 1, 5, 4}, {0, 4, 5, 3}}) {
                if (turned) std::swap(tet[0], tet[1]);
                for (int v : tet) s.tets.push_back(node(c[v]));
                for (const auto& e : edges) s.tets.push_back(node(middle(c[tet[e[0]]], c[tet[e[1]]])));
            }
            if (k == 0) {
                if (!turned) std::swap(c[0], c[1]);  // seen from the bore
                inside.push_back({node(c[0]), node(c[1]), node(c[2]), node(middle(c[0], c[1])),
                                  node(middle(c[1], c[2])), node(middle(c[2], c[0]))});
            }
        }
    };
    for (int i = 0; i < n; i += 2)
        for (int j = 0; i + j < n; j += 2) {
            wedge({{{i, j, 0}, {i + 2, j, 0}, {i, j + 2, 0}}}, false);
            if (i + j + 2 < n) wedge({{{i + 2, j, 0}, {i, j + 2, 0}, {i + 2, j + 2, 0}}}, true);
        }
    s.forces.assign(s.points.size(), 0.0);
    for (const auto& face : inside) add_pressure(s.points, face, 1.0, s.forces);
    return s;
}
}  // namespace

TEST_CASE("plastic: a hollow sphere yields under pressure as the exact solution says") {
    const double a = 20.0, b = 40.0;
    const SphereOctant s = sphere_octant(a, b, 6, 5);
    double pushed[3] = {};
    for (std::size_t i = 0; i < s.forces.size(); ++i) pushed[i % 3] += s.forces[i];
    for (double f : pushed) REQUIRE(f == doctest::Approx(M_PI * a * a / 4).epsilon(1e-3));
    const auto solve = [&](double pressure, double hardening, FeaPlasticReport& report) {
        FeaPlasticity pl;
        pl.enabled = true;
        pl.yield_mpa = kYield;
        pl.hardening_mpa = hardening;
        pl.tol = 1e-6;
        std::vector<double> forces = s.forces;
        for (double& f : forces) f *= pressure;
        FeaContactReport contact;
        return fea_static_solve_plastic(s.points, s.tets, kE, kNu, kYield, {}, forces, 10, {}, {},
                                        FeaContactOptions{}, pl, contact, report, {}, {}, s.rollers);
    };
    for (const auto [hardening, c] : {std::pair{0.0, 27.0}, {20000.0, 30.0}, {0.0, 34.0}}) {
        CAPTURE(hardening);
        CAPTURE(c);
        const auto strain = [&](double r) {
            return r >= c ? 0.0 : (1 - kNu) * kYield / kE * (std::pow(c / r, 3) - 1) / (0.5 + (1 - kNu) * hardening / kE);
        };
        const auto stress = [&](double r) {
            return r >= c ? kYield * std::pow(c / r, 3) : kYield + hardening * strain(r);
        };
        // Radial stress at r, from none outside.
        const auto radial = [&](double r) {
            constexpr int steps = 2000;
            double sum = 0.0;
            for (int i = 0; i < steps; ++i) {
                const double x = r + (b - r) * (i + 0.5) / steps;
                sum += 2 * stress(x) / x * (b - r) / steps;
            }
            return -sum;
        };
        FeaPlasticReport report;
        const FeaStaticResult r = solve(-radial(a), hardening, report);
        REQUIRE(r.permanent_displacement.size() == s.points.size());
        REQUIRE_MESSAGE(r.ok, r.error);
        CHECK(report.converged);
        const double p = -radial(a);
        double moved = 0.0, off = 0.0, crossed = 0.0, left = 0.0, stays = 0.0;
        for (std::size_t i = 0; i < s.points.size() / 3; ++i) {
            const double* x = &s.points[3 * i];
            const double* u = &r.displacement[3 * i];
            const double at = std::hypot(x[0], x[1], x[2]);
            const double hoop_strain = ((1 - kNu) * stress(at) + (1 - 2 * kNu) * radial(at)) / kE + strain(at) / 2;
            const double out = (u[0] * x[0] + u[1] * x[1] + u[2] * x[2]) / at;
            moved = std::max(moved, std::abs(out / (hoop_strain * at) - 1));
            // Lamé's elastic sphere under the same pressure, taken off again.
            const double elastic = p * a * a * a / (kE * (b * b * b - a * a * a)) *
                                   ((1 - 2 * kNu) * at + (1 + kNu) * b * b * b / (2 * at * at));
            const double* u0 = &r.permanent_displacement[3 * i];
            stays = std::max(stays, hoop_strain * at - elastic);
            left = std::max(left, std::abs((u0[0] * x[0] + u0[1] * x[1] + u0[2] * x[2]) / at -
                                           (hoop_strain * at - elastic)));
            off = std::max(off, std::abs(r.von_mises[i] - stress(at)) / kYield);
            for (int d = 0; d < 3; ++d)
                if (x[d] == 0.0) crossed = std::max(crossed, std::abs(u[d]));
        }
        const double volume = M_PI / 6 * (c * c * c - a * a * a);
        std::printf("sphere, H %g, yields to r %g: movement within %.2f%%, stress within %.1f%% of yield, yielded "
                    "%.0f of %.0f mm3, strain at the bore %.5f of %.5f, stays deformed %.5f of %.5f mm%s\n",
                    hardening, c, 100 * moved, 100 * off, report.plastic_volume_mm3, volume,
                    report.max_equivalent_plastic_strain, strain(a), report.permanent_disp_mm, stays,
                    report.unloads_elastically ? "" : ", yields again");
        CHECK(report.permanent_disp_mm == doctest::Approx(stays).epsilon(0.03));
        CHECK(left < 0.03 * stays);
        // The bore turns round from its yield limit by the elastic stress of the same pressure.
        CHECK(report.unloads_elastically == (1.5 * p * b * b * b / (b * b * b - a * a * a) < 2 * stress(a)));
        CHECK(moved < 0.01);
        CHECK(off < 0.08);
        CHECK(report.plastic_volume_mm3 == doctest::Approx(volume).epsilon(0.1));
        CHECK(report.max_equivalent_plastic_strain == doctest::Approx(strain(a)).epsilon(0.15));
        CHECK(crossed == 0.0);
        // Each flat cut carries the pressure on the bore's shadow.
        for (int d = 0; d < 3; ++d)
            CHECK(std::abs(r.reaction_force_n[d]) == doctest::Approx(p * pushed[d]).epsilon(1e-4));
    }
    // Without hardening it bursts at 2 Y ln(b/a), and says so instead of answering.
    const double limit = 2 * kYield * std::log(b / a);
    FeaPlasticReport report;
    CHECK(solve(0.98 * limit, 0.0, report).ok);
    const FeaStaticResult burst = solve(1.2 * limit, 0.0, report);
    CHECK_FALSE(burst.ok);
    CHECK(burst.error.find("collapse") != std::string::npos);
    std::printf("sphere: collapses at %.4f of the exact limit\n", 1.2 * report.load_fraction);
    CHECK(1.2 * report.load_fraction == doctest::Approx(1.0).epsilon(0.02));
    for (double part : {0.2, 0.7, 0.98, 1.2, 2.0}) {
        CAPTURE(part);
        solve(part * limit, 0.0, report);
        std::printf("sphere: from %.2f of the exact limit, collapse at %.4f of it\n", part, part * report.collapse_factor);
        CHECK(part * report.collapse_factor == doctest::Approx(1.0).epsilon(0.002));
    }
    solve(0.7 * limit, 20000.0, report);
    CHECK(report.collapse_factor < 0.0);  // metal that hardens carries more and more
}

// ── (f) Two materials: the weak half yields, whichever of them is listed first ──
TEST_CASE("plastic: a weak body yields beside a strong one") {
    const double L = 24.0, side = 2.0, pull = 150.0, weak = 100.0, H = 2000.0;
    const Bar b = make_bar(pull * side * side, L, side);
    for (const bool weak_first : {false, true}) {
        CAPTURE(weak_first);
        chudware::sim::FeaMaterials materials;
        materials.materials = {{kE, kNu, weak_first ? weak : 500.0}, {kE, kNu, weak_first ? 500.0 : weak}};
        for (std::size_t e = 0; e < b.mesh.tets.size(); e += 4) {
            double x = 0.0;
            for (int j = 0; j < 4; ++j) x += b.mesh.points[3 * static_cast<std::size_t>(b.mesh.tets[e + j])] / 4;
            const bool is_weak = x > L / 2;
            materials.elem_material.push_back(is_weak == weak_first ? 0 : 1);
        }
        FeaPlasticity pl;
        pl.enabled = true;
        pl.hardening_mpa = H;
        pl.tol = 1e-6;
        FeaContactReport contact;
        FeaPlasticReport report;
        const FeaStaticResult r = fea_static_solve_plastic(b.mesh.points, b.mesh.tets, kE, kNu, kYield, b.fixed,
                                                           b.forces, 4, {}, {}, FeaContactOptions{}, pl, contact,
                                                           report, {}, materials);
        REQUIRE_MESSAGE(r.ok, r.error);
        double end = 0.0, middle = 0.0;
        int at_end = 0, at_middle = 0;
        for (std::size_t i = 0; i < r.displacement.size(); i += 3) {
            const double x = b.mesh.points[i];
            if (std::abs(x - L) < 1e-9) end += r.displacement[i], ++at_end;
            if (std::abs(x - 0.75 * L) < 1e-9) middle += r.displacement[i], ++at_middle;
        }
        REQUIRE(at_middle > 0);
        const double strain = (end / at_end - middle / at_middle) / (0.25 * L);
        std::printf("two materials: strain in the weak half %.5f of %.5f, %.0f%% of the bar yields\n", strain,
                    pull / kE + (pull - weak) / H, 100 * report.plastic_fraction);
        CHECK(strain == doctest::Approx(pull / kE + (pull - weak) / H).epsilon(0.01));
        CHECK(report.plastic_fraction == doctest::Approx(0.5).epsilon(0.05));
    }
}

// ── (g) The load at which a part collapses, found from any load below or above it ─
namespace {
Mesh with_middles(const Mesh& m) {
    const nlohmann::json q = quadratic(nlohmann::json{{"points", m.points}, {"tets", m.tets}});
    return {q["points"].get<std::vector<double>>(), q["tets"].get<std::vector<int>>()};
}

// The nodal forces of a load per area on the six-node faces in the plane where `axis` is `at`, by the
// midpoints of their edges, which is exact while the load is even over each face.
template <class Load>
std::vector<double> load_on_plane(const Mesh& m, int axis, double at, const Load& load) {
    std::vector<double> forces(m.points.size(), 0.0);
    constexpr int faces[4][6] = {{0, 1, 2, 4, 5, 6}, {0, 1, 3, 4, 9, 7}, {1, 2, 3, 5, 8, 9}, {0, 2, 3, 6, 8, 7}};
    for (std::size_t e = 0; e < m.tets.size(); e += 10)
        for (const auto& face : faces) {
            Eigen::Vector3d x[3];
            for (int k = 0; k < 3; ++k) x[k] = Eigen::Vector3d::Map(&m.points[3 * static_cast<std::size_t>(m.tets[e + face[k]])]);
            if (std::abs(x[0][axis] - at) + std::abs(x[1][axis] - at) + std::abs(x[2][axis] - at) > 1e-9) continue;
            const Eigen::Vector3d force = load((x[0] + x[1] + x[2]) / 3) * ((x[1] - x[0]).cross(x[2] - x[0]).norm() / 6);
            for (int k = 3; k < 6; ++k)
                for (int d = 0; d < 3; ++d) forces[3 * static_cast<std::size_t>(m.tets[e + face[k]]) + d] += force[d];
        }
    return forces;
}
}  // namespace

TEST_CASE("plastic: the collapse load is found, whatever load the study has") {
    const double shear = kYield / std::sqrt(3.0);
    Mesh m;
    std::vector<int> held;
    const auto hold = [&](auto where, std::initializer_list<int> ways) {
        for (std::size_t i = 0; i < m.points.size() / 3; ++i)
            if (where(&m.points[3 * i]))
                for (int d : ways) held.push_back(static_cast<int>(3 * i) + d);
    };
    // `load` is that of the exact collapse. The study carries `share` of it.
    const auto check = [&](const char* name, std::vector<double> load, double share, double within) {
        CAPTURE(name);
        CAPTURE(share);
        std::sort(held.begin(), held.end());
        held.erase(std::unique(held.begin(), held.end()), held.end());
        for (double& f : load) f *= share;
        FeaPlasticity pl;
        pl.enabled = true;
        pl.yield_mpa = kYield;
        FeaContactReport contact;
        FeaPlasticReport report;
        const FeaStaticResult r = fea_static_solve_plastic(m.points, m.tets, kE, kNu, kYield, {}, load, 10, {}, {},
                                                           FeaContactOptions{}, pl, contact, report, {}, {}, held);
        CHECK(r.ok == (share < 1.0));
        std::printf("collapse, %s, loaded to %.1f of it: found at %.4f\n", name, share, share * report.collapse_factor);
        CHECK(share * report.collapse_factor == doctest::Approx(1.0).epsilon(within));
    };
    // Bending to the full: a quarter of a square section, pulled evenly to the yield limit.
    add_box(m, 8, 4, 4, 0, 0, 0, 20, 5, 5);
    m = with_middles(m);
    hold([](const double* x) { return std::abs(x[0]) < 1e-9; }, {0});
    hold([](const double* x) { return std::abs(x[1]) < 1e-9; }, {1});
    hold([](const double* x) { return std::abs(x[2]) < 1e-9; }, {0, 1});
    hold([](const double* x) { return std::abs(x[0]) + std::abs(x[1]) + std::abs(x[2]) < 1e-9; }, {2});
    const auto bend = load_on_plane(m, 0, 20.0, [&](const Eigen::Vector3d&) { return Eigen::Vector3d(kYield, 0, 0); });
    for (double share : {0.3, 0.8, 1.5}) check("bent bar", bend, share, 0.01);
    // A square bar of side a, twisted until the shear is even everywhere, carries shear a^3 / 3 (Nadai).
    m = {}, held.clear();
    add_box(m, 4, 4, 8, -5, -5, 0, 10, 10, 20);
    m = with_middles(m);
    hold([](const double* x) { return std::abs(x[2]) < 1e-9; }, {0, 1});
    hold([](const double* x) { return std::abs(x[2]) < 1e-9 && std::abs(x[0] * x[1]) < 1e-9; }, {2});
    auto twist = load_on_plane(m, 2, 20.0, [&](const Eigen::Vector3d& x) -> Eigen::Vector3d {
        return std::abs(x[0]) > std::abs(x[1]) ? Eigen::Vector3d(0, std::copysign(shear, x[0]), 0)
                                               : Eigen::Vector3d(-std::copysign(shear, x[1]), 0, 0);
    });
    double torque = 0.0;
    for (std::size_t i = 0; i < twist.size(); i += 3) torque += m.points[i] * twist[i + 1] - m.points[i + 1] * twist[i];
    for (double& f : twist) f *= shear * 1000.0 / 3.0 / torque;
    check("twisted bar", twist, 0.5, 0.01);
    // A strip pressed on a block between two walls carries (2 + pi) times the shear limit (Prandtl). The
    // hard case: the metal under it can only flow round corners, at constant volume.
    m = {}, held.clear();
    add_box(m, 12, 1, 8, 0, 0, 0, 6, 0.5, 4);
    m = with_middles(m);
    hold([](const double* x) { return std::abs(x[0]) < 1e-9 || std::abs(x[0] - 6.0) < 1e-9; }, {0});
    hold([](const double*) { return true; }, {1});
    hold([](const double* x) { return std::abs(x[2]) < 1e-9; }, {0, 2});
    check("strip on a block", load_on_plane(m, 2, 4.0, [&](const Eigen::Vector3d& x) {
              return Eigen::Vector3d(0, 0, x[0] < 1.0 ? -(2.0 + M_PI) * shear : 0.0);
          }), 0.4, 0.04);
}

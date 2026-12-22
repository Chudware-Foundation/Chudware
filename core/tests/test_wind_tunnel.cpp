// The wind tunnel (core/sim/lbm_*.{h,cpp}, tunnel_*.{h,cpp}, flow_run.cpp) against answers that
// do not come from it: exact solutions of the Navier-Stokes equations, conservation laws, exact
// areas, and the known drag of spheres and cubes. Longer runs, finer grids and the
// fast flows it refuses: core/tools/tunnel_study.cpp.
#include <doctest/doctest.h>

#include "sim/flow_run.h"
#include "sim/lbm.h"
#include "sim/lbm_grid.h"
#include "sim/lbm_rows.h"
#include "sim/tunnel_grid.h"
#include "sim/tunnel_run.h"

#include <array>
#include <cmath>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace chudware::sim;

namespace {

constexpr double kPi = 3.14159265358979323846;
using Body = std::pair<std::vector<float>, std::vector<uint32_t>>;
using Field = std::array<std::vector<float>, 4>;

std::unique_ptr<LbmBackend> lattice(const LbmGrid& g, const LbmFlow& f, const char* backend = "cpu") {
    std::string note, error;
    auto b = lbm_make(backend, g, f, note, error);
    REQUIRE_MESSAGE(b, error);
    return b;
}
LbmGrid periodic(int nx, int ny, int nz) {
    LbmGrid g;
    g.level.push_back({nx, ny, nz, 0, 0, 0});
    for (LbmSide& s : g.side) s = LbmSide::periodic;
    return g;
}

Body box(double x0, double y0, double z0, double x1, double y1, double z1) {
    std::vector<float> p;
    for (double z : {z0, z1})
        for (const auto& c : {std::array<double, 2>{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}}) {
            p.push_back(float(c[0]));
            p.push_back(float(c[1]));
            p.push_back(float(z));
        }
    return {p, {0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4,
                2, 3, 7, 2, 7, 6, 0, 4, 7, 0, 7, 3, 1, 2, 6, 1, 6, 5}};
}
// Surface of revolution about X (pole to pole); points are (x, r) with r = 0 at both ends.
Body revolve(const std::vector<std::array<double, 2>>& line, int around) {
    std::vector<float> p;
    std::vector<uint32_t> t;
    const int rings = int(line.size()) - 2;
    auto add = [&](double x, double y, double z) { p.push_back(float(x)); p.push_back(float(y)); p.push_back(float(z)); };
    add(line.front()[0], 0, 0);
    for (int i = 1; i <= rings; ++i)
        for (int k = 0; k < around; ++k)
            add(line[i][0], line[i][1] * std::cos(2 * kPi * k / around), line[i][1] * std::sin(2 * kPi * k / around));
    add(line.back()[0], 0, 0);
    auto at = [&](int i, int k) { return uint32_t(1 + i * around + k % around); };
    const uint32_t last = uint32_t(1 + rings * around);
    for (int k = 0; k < around; ++k) {
        t.insert(t.end(), {0, at(0, k + 1), at(0, k)});
        for (int i = 0; i + 1 < rings; ++i)
            t.insert(t.end(), {at(i, k), at(i, k + 1), at(i + 1, k), at(i + 1, k), at(i, k + 1), at(i + 1, k + 1)});
        t.insert(t.end(), {last, at(rings - 1, k), at(rings - 1, k + 1)});
    }
    return {p, t};
}
Body sphere(double d) {
    std::vector<std::array<double, 2>> line;
    for (int i = 0; i <= 32; ++i)
        line.push_back({-0.5 * d * std::cos(kPi * i / 32), i % 32 ? 0.5 * d * std::sin(kPi * i / 32) : 0.0});
    return revolve(line, 64);
}
// Turned by `deg` about the Y axis, positive = nose (upstream end) up, then moved.
void place(Body& b, double deg, double dx, double dy, double dz) {
    const double c = std::cos(deg * kPi / 180), s = std::sin(deg * kPi / 180);
    for (size_t i = 0; i < b.first.size(); i += 3) {
        const double x = b.first[i], z = b.first[i + 2];
        b.first[i] = float(x * c + z * s + dx);
        b.first[i + 1] += float(dy);
        b.first[i + 2] = float(-x * s + z * c + dz);
    }
}
std::vector<double> soup(const Body& b) {
    std::vector<double> t;
    for (uint32_t i : b.second) for (int k : {0, 2, 1}) t.push_back(b.first[3 * i + k]);  // tunnel axes: x, lift, side
    for (size_t f = 0; f < t.size(); f += 9) for (int k = 0; k < 3; ++k) std::swap(t[f + 3 + k], t[f + 6 + k]);
    return t;
}
// Reynolds number `re` on `length_mm` in air at 10 m/s.
FlowParams at_reynolds(double re, double length_mm, int cells) {
    FlowParams p;
    p.velocity_ms = 10.0;
    p.nu_fluid = 10.0 * length_mm * 1e-3 / re;
    p.cells = cells;
    return p;
}

}  // namespace

TEST_CASE("wind tunnel: a shear wave carried by a stream decays at the exact rate") {
    // u = U, v = a sin(k(x - U t)) exp(-nu k^2 t) solves Navier-Stokes. Checks the viscosity and
    // that it does not depend on the speed of the stream (Galilean invariance).
    const int n = 32;
    const double nu = 0.01, a = 0.01, k = 2 * kPi / n;
    for (double U : {0.0, 0.1}) {
        CAPTURE(U);
        LbmFlow f;
        f.u = 0.1;
        f.nu = nu;
        auto b = lattice(periodic(n, 3, 3), f);
        b->fill([&](int, int x, int, int) {
            return std::array<float, 4>{0.0f, float(U), float(a * std::sin(k * (x + 0.5))), 0.0f};
        });
        auto wave = [&](double& amplitude, double& phase) {
            Field m;
            b->read(0, false, m);
            double s = 0, c = 0;
            for (int x = 0; x < n; ++x) {
                s += m[2][size_t(x) * 9] * std::sin(k * (x + 0.5)) * 2 / n;
                c += m[2][size_t(x) * 9] * std::cos(k * (x + 0.5)) * 2 / n;
            }
            amplitude = std::hypot(s, c);
            phase = std::atan2(-c, s);
        };
        double a0, p0, a1, p1;
        for (int i = 0; i < 100; ++i) b->step(nullptr);
        wave(a0, p0);
        const int steps = 1000;
        for (int i = 0; i < steps; ++i) b->step(nullptr);
        wave(a1, p1);
        CHECK(std::log(a0 / a1) / (k * k * steps) == doctest::Approx(nu).epsilon(0.01));
        const double travelled = std::remainder(p1 - p0 - k * U * steps, 2 * kPi) / k;
        CHECK(std::abs(travelled) < 0.002 * steps * 0.1);
    }
}

TEST_CASE("wind tunnel: Taylor-Green vortices converge at second order, refined patch included") {
    // u = a cos(kx) sin(ky), v = -a sin(kx) cos(ky), both times exp(-2 nu k^2 t).
    auto error = [](int n, bool patch) {
        const double a = 0.04 * 16 / n, nu = 0.02, k = 2 * kPi / n;
        LbmGrid g = periodic(n, n, 14);
        if (patch) g.level.push_back({n, n, 16, n / 4, n / 4, 3});
        LbmFlow f;
        f.u = 0.1;
        f.nu = patch ? 2 * nu : nu;  // given on the finest level
        auto b = lattice(g, f);
        auto exact = [&](int level, int x, int y) {
            const double h = level ? 0.5 : 1.0, o = level ? n / 4 : 0.0;
            const double X = k * (o + h * (x + 0.5)), Y = k * (o + h * (y + 0.5));
            return std::array<double, 3>{a * std::cos(X) * std::sin(Y), -a * std::sin(X) * std::cos(Y),
                                         -0.75 * a * a * (std::cos(2 * X) + std::cos(2 * Y))};
        };
        b->fill([&](int level, int x, int y, int) {
            const auto e = exact(level, x, y);
            return std::array<float, 4>{float(e[2]), float(e[0]), float(e[1]), 0.0f};
        });
        const int steps = int(0.5 / (nu * k * k));
        for (int i = 0; i < steps; ++i) b->step(nullptr);
        const double decay = std::exp(-2 * nu * k * k * steps);
        const int level = int(g.level.size()) - 1;
        const LbmBox& box = g.level[level];
        Field m;
        b->read(level, false, m);
        double wrong = 0, norm = 0;
        for (int x = 0; x < box.nx; ++x)
            for (int y = 0; y < box.ny; ++y) {
                const size_t i = (size_t(x) * box.ny + y) * box.nz + box.nz / 2;
                const auto e = exact(level, x, y);
                wrong += std::pow(m[1][i] - e[0] * decay, 2) + std::pow(m[2][i] - e[1] * decay, 2);
                norm += (e[0] * e[0] + e[1] * e[1]) * decay * decay;
            }
        return std::sqrt(wrong / norm);
    };
    for (bool patch : {false, true}) {
        CAPTURE(patch);
        const double e16 = error(16, patch), e32 = error(32, patch);
        CAPTURE(e16);
        CAPTURE(e32);
        CHECK(e16 < 0.04);
        CHECK(e32 < 0.01);
        CHECK(e16 / e32 > 3.0);
    }
}

TEST_CASE("wind tunnel: flow between walls placed anywhere between cells decays at the exact rate") {
    // u = cos(pi y / H) exp(-nu (pi/H)^2 t): fails if the wall is felt anywhere but where it is.
    for (double H : {6.3, 12.3})
        for (double offset : {0.1, 0.5, 0.9}) {
            CAPTURE(H);
            CAPTURE(offset);
            const int ny = int(H) + 4;
            const double low = 1.0 + offset - 0.5, high = low + H, nu = 0.02;  // cell centres at 0, 1, 2...
            LbmGrid g = periodic(3, ny, 3);
            for (int x = 0; x < 3; ++x)
                for (int y = 0; y < ny; ++y)
                    for (int z = 0; z < 3; ++z) {
                        if (y <= low || y >= high) continue;
                        LbmWallCell w;
                        w.x = x; w.y = y; w.z = z;
                        bool touches = false;
                        for (int q = 0; q < lbmk::NQ; ++q) {
                            const int c = lbmk::cy(q);
                            w.cut[q] = -1.0f;
                            if (c < 0 && y - 1 <= low) w.cut[q] = float(y - low);
                            if (c > 0 && y + 1 >= high) w.cut[q] = float(high - y);
                            touches = touches || w.cut[q] >= 0.0f;
                        }
                        if (touches) g.wall.push_back(w);
                    }
            LbmFlow f;
            f.nu = nu;
            auto b = lattice(g, f);
            b->fill([&](int, int, int y, int) {
                const bool in = y > low && y < high;
                return std::array<float, 4>{0.0f, in ? float(0.02 * std::sin(kPi * (y - low) / H)) : 0.0f, 0.0f, 0.0f};
            });
            auto middle = [&] {
                Field m;
                b->read(0, false, m);
                double s = 0;
                for (int y = 0; y < ny; ++y)
                    if (y > low && y < high) s += m[1][(size_t(ny) + y) * 3 + 1] * std::sin(kPi * (y - low) / H);
                return s;
            };
            const double rate = nu * std::pow(kPi / H, 2);
            const int settle = int(0.3 / rate), steps = int(1.0 / rate);
            for (int i = 0; i < settle; ++i) b->step(nullptr);
            const double before = middle();
            for (int i = 0; i < steps; ++i) b->step(nullptr);
            CHECK(std::log(before / middle()) / steps == doctest::Approx(rate).epsilon(H < 10 ? 0.03 : 0.01));
        }
}

TEST_CASE("wind tunnel: the force on a body is the momentum the fluid loses") {
    // In a closed periodic box nothing else can change the momentum of the fluid.
    Body b = sphere(9.0);
    place(b, 0.0, 0.3, -0.2, 0.1);
    TunnelSpec s;
    s.voxel_mm = 1.0;
    s.size_mm = 9.0;
    s.upstream = s.side = s.downstream = 0.6;
    s.coarsest = 0.01;  // one level
    TunnelGrid t;
    std::string error;
    REQUIRE_MESSAGE(tunnel_grid(soup(b), s, t, error), error);
    REQUIRE(t.grid.level.size() == 1);
    for (LbmSide& side : t.grid.side) side = LbmSide::periodic;
    LbmFlow f;
    f.u = 0.05;
    f.nu = 0.02;
    auto lat = lattice(t.grid, f);
    lat->fill([](int, int, int, int) { return std::array<float, 4>{0.0f, 0.05f, 0.02f, -0.01f}; });
    auto momentum = [&] {
        Field m;
        lat->read(0, false, m);
        std::array<double, 3> p{};
        for (size_t i = 0; i < m[0].size(); ++i)
            for (int k = 0; k < 3; ++k) p[k] += (1.0 + m[0][i]) * m[k + 1][i];
        return p;
    };
    // The body only gains momentum the fluid had, step by step.
    const auto start = momentum();
    std::array<double, 3> given{};
    for (int i = 0; i < 200; ++i) {
        LbmForces F;
        lat->step(&F);
        for (int k = 0; k < 3; ++k) given[k] += F.total[k];
    }
    const auto end = momentum();
    REQUIRE(std::abs(given[0]) > 1.0);
    for (int k = 0; k < 3; ++k) CHECK(start[k] - end[k] == doctest::Approx(given[k]).epsilon(1e-3));
}

TEST_CASE("wind tunnel: outlines are measured on the real surface") {
    CHECK(silhouette_mm2(soup(sphere(50.0)), 0) == doctest::Approx(kPi * 625).epsilon(0.005));
    Body turned = box(-10, -20, -10, 10, 20, 10);
    place(turned, 45.0, 0, 0, 0);
    CHECK(silhouette_mm2(soup(turned), 0) == doctest::Approx(40.0 * 20.0 * std::sqrt(2.0)).epsilon(0.002));
}

TEST_CASE("wind tunnel: sphere drag at low Reynolds number matches experiment") {
    // Schiller and Naumann's fit to the measurements, Cd = 24/Re (1 + 0.15 Re^0.687).
    const double re = 100.0;
    const Body b = sphere(20.0);
    const LbmResult r = run_wind_tunnel({b.first}, {b.second}, at_reynolds(re, 20.0, 50));
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.cd == doctest::Approx(24.0 / re * (1.0 + 0.15 * std::pow(re, 0.687))).epsilon(0.08));
    CHECK(std::abs(r.lift_n) < 0.01 * r.drag_n);
    CHECK(std::abs(r.side_n) < 0.01 * r.drag_n);
}

TEST_CASE("wind tunnel: cube drag at Re 50 matches a published solution, and moments follow the axes") {
    // Saha, Phys. Fluids 16 (2004) 1630: Cd = 24/Re (1 + 0.232 Re^0.628), Reynolds number and
    // area on the sphere of equal volume, as quoted by arXiv:2308.05272.
    Body b = box(-10, -10, -10, 10, 10, 10);
    place(b, 0.0, 300.0, 40.0, -70.0);
    const LbmResult r = run_wind_tunnel({b.first}, {b.second}, at_reynolds(50.0, 20.0, 50));
    REQUIRE_MESSAGE(r.ok, r.error);
    const double d = std::cbrt(6.0 / kPi), re = 50.0 * d;
    CHECK(r.cd == doctest::Approx(24.0 / re * (1.0 + 0.232 * std::pow(re, 0.628)) * kPi / 4 * d * d).epsilon(0.08));
    CHECK(r.drag_error_pct >= 10.0);
    CHECK(r.frontal_area_mm2 == doctest::Approx(400.0).epsilon(1e-3));
    CHECK(r.drag_n == doctest::Approx(0.5 * 1.225 * 100.0 * 400e-6 * r.cd).epsilon(1e-3));
    CHECK(r.reynolds_width == doctest::Approx(50.0).epsilon(1e-3));
    // Drag D along X at (0.3, 0.04, -0.07) m turns the body about the origin by r x F.
    CHECK(r.moment_nm[1] == doctest::Approx(-0.07 * r.drag_n).epsilon(0.01));
    CHECK(r.moment_nm[2] == doctest::Approx(-0.04 * r.drag_n).epsilon(0.02));
}

TEST_CASE("wind tunnel: a plate with its nose up is pushed up and back, by any of the ways to say so") {
    const double angle = 35.0;
    FlowParams p = at_reynolds(50.0, 20.0, 40);
    const Body flat = box(-10, -10, -1, 10, 10, 1);
    p.aoa_deg = angle;
    const LbmResult pitched = run_wind_tunnel({flat.first}, {flat.second}, p);
    REQUIRE_MESSAGE(pitched.ok, pitched.error);
    CHECK(pitched.lift_n > 0.2 * pitched.drag_n);
    // The same plate turned by hand and rolled onto its side is pushed along +Y.
    Body turned = flat;
    place(turned, angle, 0, 0, 0);
    for (size_t i = 0; i < turned.first.size(); i += 3) {
        const float y = turned.first[i + 1];
        turned.first[i + 1] = turned.first[i + 2];
        turned.first[i + 2] = -y;
    }
    p.aoa_deg = 0.0;
    const LbmResult rolled = run_wind_tunnel({turned.first}, {turned.second}, p);
    REQUIRE_MESSAGE(rolled.ok, rolled.error);
    CHECK(rolled.drag_n == doctest::Approx(pitched.drag_n).epsilon(0.01));
    CHECK(rolled.side_n == doctest::Approx(pitched.lift_n).epsilon(0.02));
    CHECK(std::abs(rolled.lift_n) < 0.02 * rolled.side_n);
}

TEST_CASE("wind tunnel: a spheroid with its nose up has the published drag and lift") {
    // An oblate spheroid 5:2 at 45 degrees. Sanjeevi, Kuipers and Padding, Int. J. Multiphase
    // Flow 106 (2018) 325, eqs. 24 to 26, tables 2 and 4: Reynolds number, drag and lift on the
    // sphere of equal volume.
    std::vector<std::array<double, 2>> line;
    for (int i = 0; i <= 32; ++i) line.push_back({-4.0 * std::cos(kPi * i / 32), i % 32 ? 10.0 * std::sin(kPi * i / 32) : 0.0});
    Body b = revolve(line, 64);
    place(b, 90.0, 0, 0, 0);  // flat side up
    const double re = 50.0, d = 2.0 * std::cbrt(400.0);
    FlowParams p = at_reynolds(re, d, 50);
    p.aoa_deg = 45.0;
    const LbmResult r = run_wind_tunnel({b.first}, {b.second}, p);
    REQUIRE_MESSAGE(r.ok, r.error);
    auto cd = [&](double a1, double a2, double a3, double a4, double a5) {
        const double e = std::exp(-a4 * re);
        return (a1 / re + a2 / std::pow(re, a3)) * e + a5 * (1.0 - e);
    };
    const double drag = 0.5 * (cd(24.66, 4.059, 0.349, 0.0007, 0.278) + cd(30.18, 4.396, 0.156, 0.0073, 1.469));
    const double h = std::sqrt(0.5);
    const double lift = (5.28 / re + 8.96 / std::pow(re, 0.234) - 8.095 / std::pow(re, 0.325)) *
                        std::pow(h, 2.0 - 0.004 * std::pow(re, 0.352) - 0.002 * std::pow(re, 0.273));
    const double q = 0.5 * 1.225 * 100.0 * kPi / 4 * d * d * 1e-6;
    CHECK(r.drag_n / q == doctest::Approx(drag).epsilon(0.10));
    CHECK(r.lift_n / q == doctest::Approx(lift).epsilon(0.15));
}

TEST_CASE("wind tunnel: flows outside the proven range give no force") {
    const Body ball = sphere(20.0);
    const LbmResult r = run_wind_tunnel({ball.first}, {ball.second}, at_reynolds(1e5, 20.0, 40));
    CHECK_FALSE(r.ok);
    CHECK(r.steps_run == 0);
    CHECK(r.drag_n == 0.0);
    CHECK(r.unsupported);
    CHECK(r.error.find("No force is reported") != std::string::npos);
    const LbmResult creeping = run_wind_tunnel({ball.first}, {ball.second}, at_reynolds(0.1, 20.0, 40));
    CHECK_FALSE(creeping.ok);
    CHECK(creeping.error.find("creeping") != std::string::npos);
}

TEST_CASE("wind tunnel: AVX2 and baseline loops give the same bits") {
    if (!lbm_avx2::built()) return;
#if defined(__x86_64__) && defined(__GNUC__)
    if (!__builtin_cpu_supports("avx2")) return;
#endif
    constexpr int n = 21;
    std::mt19937 rng(7);
    std::uniform_real_distribution<float> noise(-0.05f, 0.05f);
    std::vector<float> state(n * lbmk::NM), a(n * lbmk::NQ), b(n * lbmk::NQ), sa(state), sb(state);
    for (float& v : state) v = noise(rng);
    const float* s[lbmk::NM];
    float *fa[lbmk::NQ], *fb[lbmk::NQ], *oa[lbmk::NM], *ob[lbmk::NM];
    const float *ca[lbmk::NQ], *cb[lbmk::NQ];
    for (int k = 0; k < lbmk::NM; ++k) { s[k] = &state[k * n]; oa[k] = &sa[k * n]; ob[k] = &sb[k * n]; }
    for (int q = 0; q < lbmk::NQ; ++q) { ca[q] = fa[q] = &a[q * n]; cb[q] = fb[q] = &b[q * n]; }
    lbm_base::scatter_row(s, fa, n, 1.9f, 0.01f);
    lbm_avx2::scatter_row(s, fb, n, 1.9f, 0.01f);
    CHECK(std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0);
    lbm_base::gather_row(ca, oa, n);
    lbm_avx2::gather_row(cb, ob, n);
    CHECK(std::memcmp(sa.data(), sb.data(), sa.size() * sizeof(float)) == 0);
}

TEST_CASE("wind tunnel: CUDA and CPU agree on a refined grid with a curved wall") {
    if (!lbm_cuda_available()) {
        MESSAGE("not exercised: no CUDA build or device");
        return;
    }
    TunnelSpec s;
    s.voxel_mm = 2.0;
    s.size_mm = 20.0;
    s.upstream = s.side = s.downstream = 2.0;
    TunnelGrid t;
    std::string error;
    REQUIRE(tunnel_grid(soup(sphere(20.0)), s, t, error));
    REQUIRE(t.grid.level.size() > 1);
    LbmFlow f;
    f.u = 0.1;
    f.nu = 0.001;
    f.smag = 0.1;
    auto cpu = lattice(t.grid, f, "cpu"), gpu = lattice(t.grid, f, "cuda");
    REQUIRE(std::string(gpu->name()) == "cuda");
    LbmForces a, b;
    for (int i = 0; i < 100; ++i) { cpu->step(&a); gpu->step(&b); }
    for (int k = 0; k < 3; ++k) CHECK(b.total[k] == doctest::Approx(a.total[k]).epsilon(1e-5).scale(std::abs(a.total[0])));
    for (size_t l = 0; l < t.grid.level.size(); ++l) {
        Field ma, mb;
        cpu->read(int(l), false, ma);
        gpu->read(int(l), false, mb);
        double worst = 0;
        for (int k = 0; k < 4; ++k)
            for (size_t i = 0; i < ma[k].size(); ++i) worst = std::max(worst, std::abs(double(ma[k][i]) - mb[k][i]));
        CHECK(worst < 1e-5);
    }
}

// The wind tunnel (core/sim/lbm_*.{h,cpp}, tunnel_*.{h,cpp}, flow_run.cpp) against answers that
// do not come from it: exact solutions of the Navier-Stokes equations, conservation laws, exact
// areas, and the known drag of spheres and cubes. Longer runs, finer grids and the
// fast flows it refuses: core/tools/tunnel_study.cpp.
#include <doctest/doctest.h>

#include "sim/flow_run.h"
#include "sim/lbm.h"
#include "sim/lbm_grid.h"
#include "sim/lbm_rows.h"
#include "sim/tunnel_average.h"
#include "sim/tunnel_grid.h"
#include "sim/tunnel_run.h"
#include "util/aicm_handoff.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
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

// What the app draws for a body, read back from the file it gets.
struct PlotLine { std::vector<float> pos, speed; };
struct Plot {
    std::vector<float> pos, nrm, cp;
    float legend[2] = {0, 0};
    std::map<std::string, std::vector<PlotLine>> lines;
};
// The body is written the way the app does it: as separate triangles.
Plot plot(const Body& b, double reynolds, int cells) {
    const std::string path = (std::filesystem::temp_directory_path() / "chudware_test_flow_plot.stl").string();
    {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        const char header[80] = {};
        const uint32_t count = uint32_t(b.second.size() / 3);
        f.write(header, sizeof header);
        f.write(reinterpret_cast<const char*>(&count), 4);
        for (uint32_t t = 0; t < count; ++t) {
            float rec[12] = {};
            for (int k = 0; k < 9; ++k) rec[3 + k] = b.first[3 * b.second[3 * t + k / 3] + k % 3];
            const uint16_t attribute = 0;
            f.write(reinterpret_cast<const char*>(rec), sizeof rec);
            f.write(reinterpret_cast<const char*>(&attribute), 2);
        }
    }
    const nlohmann::json r = run_flow_stl({{"stl_path", path}, {"speed_mps", 0.1}, {"cells", cells},
        {"fluid", {{"density_kgm3", 1.225}, {"kinematic_visc_m2s", 1.6e-3 / reynolds}}}});  // on 16 mm
    std::filesystem::remove(path);
    REQUIRE_MESSAGE(r.value("ok", false), r.dump());
    chudware::aicm_handoff::Mapping map;
    std::string error;
    REQUIRE(chudware::aicm_handoff::map(r["overlay_aicm"].get<std::string>(), map, error));
    Plot out;
    auto read = [&](size_t at, std::vector<float>& to, size_t n) {
        to.resize(n);
        std::memcpy(to.data(), map.data + at, n * 4);
    };
    for (size_t at = 12; at + 12 <= map.size;) {
        uint64_t bytes = 0;
        uint16_t name = 0;
        uint32_t count = 0;
        std::memcpy(&bytes, map.data + at + 4, 8);
        const size_t body = at + 12;
        const std::string tag(reinterpret_cast<const char*>(map.data + at), 4);
        std::memcpy(&name, map.data + body + 4, 2);
        const size_t after = body + 6 + name;
        if (tag == "BODY") {
            std::memcpy(&count, map.data + after + 12, 4);
            read(after + 20, out.pos, 3 * size_t(count));
            read(after + 20 + 12 * size_t(count), out.nrm, 3 * size_t(count));
        } else if (tag == "SCLR" && std::string(reinterpret_cast<const char*>(map.data + body + 6), name) == "pressure_cp") {
            std::memcpy(out.legend, map.data + after, 8);
            std::memcpy(&count, map.data + after + 8, 4);
            read(after + 12, out.cp, count);
        } else if (tag == "LINS") {
            std::memcpy(&name, map.data + body, 2);
            auto& set = out.lines[std::string(reinterpret_cast<const char*>(map.data + body + 2), name)];
            const size_t sizes = body + 2 + name + 4;
            std::memcpy(&count, map.data + sizes - 4, 4);
            set.resize(count);
            uint32_t points = 0;
            std::memcpy(&points, map.data + sizes + 4 * size_t(count), 4);
            size_t place = sizes + 4 * size_t(count) + 4, value = place + 12 * size_t(points) + 1;
            REQUIRE(map.data[value - 1] == 1);
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t n = 0;
                std::memcpy(&n, map.data + sizes + 4 * size_t(i), 4);
                read(place, set[i].pos, 3 * size_t(n));
                read(value, set[i].speed, n);
                place += 12 * size_t(n);
                value += 4 * size_t(n);
            }
        }
        at = body + size_t(bytes);
    }
    chudware::aicm_handoff::unmap(map);
    REQUIRE(out.cp.size() > 0);
    REQUIRE(out.pos.size() == 3 * out.cp.size());
    // Legend, reported range and the stored values are the same numbers.
    CHECK(out.legend[0] == *std::min_element(out.cp.begin(), out.cp.end()));
    CHECK(out.legend[1] == *std::max_element(out.cp.begin(), out.cp.end()));
    CHECK(r["cp_min"].get<float>() == out.legend[0]);
    CHECK(r["cp_max"].get<float>() == out.legend[1]);
    return out;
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
            // Second order in space: 4 % on 6.3 cells across, a quarter of that on twice as many.
            CHECK(std::log(before / middle()) / steps == doctest::Approx(rate).epsilon(0.04 * std::pow(6.3 / H, 2)));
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

TEST_CASE("wind tunnel: an edge on a line of cells does not fill the space behind it") {
    // Two square posts, corners to the front and sides, standing one behind the other on a plate.
    // The side edge of the first lies exactly on a line of cell centres that runs on through the
    // second. No centre lies on a face, so the solid cells add up to the exact volume.
    std::vector<double> tri;
    auto add = [&](const Body& b) {
        for (uint32_t i : b.second) for (int k = 0; k < 3; ++k) tri.push_back(b.first[3 * i + k]);
    };
    add(box(-12, -6, -8, 12, -2, 8));
    for (const auto& [x, r] : {std::pair<double, double>{-6, 4}, {6, 6}}) {
        Body post = box(-1, -4, -1, 1, 6, 1);
        for (size_t i = 0; i < post.first.size(); i += 3) {
            const float u = post.first[i], w = post.first[i + 2];
            post.first[i] = float(x + 0.5 * r * (u + w));
            post.first[i + 2] = float(0.5 + 0.5 * r * (w - u));
        }
        add(post);
    }
    TunnelSpec spec;
    spec.voxel_mm = 1.0;
    spec.size_mm = 16.0;
    TunnelGrid g;
    std::string error;
    REQUIRE_MESSAGE(tunnel_grid(tri, spec, g, error), error);
    size_t solid = 0;
    for (uint8_t cell : g.grid.solid) solid += cell;
    CHECK(solid == 24 * 16 * 4 + 8 * 2 * (4 * 4 + 6 * 6));
}

TEST_CASE("wind tunnel: the average waits for vortices to reach full strength, and for a gust to die out") {
    // Drag, lift and side force of a long bar whose vortices grow by 4% per width travelled: the
    // drag grows with them from 15.0 to 16.0 (tunnel run of a 12:1 bar at Re 100).
    const double dt = 0.1;
    const auto start = [&](double first, double rate) {
        TunnelAverage a;
        a.per_bin = 150;  // 15 widths
        for (int i = 0; i < 4000; ++i) {
            const double t = i * dt, grown = first * std::exp(rate * t);
            const double size = rate > 0.0 ? grown / std::sqrt(1.0 + grown * grown) : grown;
            a.add({15.0 + (rate > 0.0 ? size * size : size), 1.1 * size * std::sin(2.0 * kPi * t / 7.0), 0.0});
            if (a.settled()) return std::array<double, 2>{t, size};
        }
        return std::array<double, 2>{1e30, 0.0};
    };
    for (double first : {0.3, 0.1, 0.03, 0.01}) {
        CAPTURE(first);
        const auto [t, size] = start(first, 0.04);
        CHECK(t < 250.0);
        CHECK(size > 0.95);  // drag within 0.7%
    }
    const auto [t, size] = start(1.0, -0.04);
    CHECK(t < 250.0);
    CHECK(size < 0.05);
    // A steady flow needs no wait beyond its four bins.
    CHECK(start(0.0, 0.0)[0] == doctest::Approx(60.0).epsilon(0.01));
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
    CHECK(r.drag_error_pct >= 15.0);
    // Its lift is round-off, and the run's own error says so without any fixed limit. That error
    // holds the grid difference and stays apart from the 15% seen against references.
    CHECK(r.lift_sampling_n > 0.0);
    CHECK(std::abs(r.lift_n) <= r.lift_sampling_n + r.lift_grid_change_n);
    CHECK(std::abs(r.side_n) <= r.side_sampling_n + r.side_grid_change_n);
    CHECK(r.lift_sampling_n + r.lift_grid_change_n < 0.05 * r.drag_n);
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
    CHECK(pitched.lift_n > pitched.lift_sampling_n + pitched.lift_grid_change_n);  // told from zero
    CHECK(pitched.lift_grid_change_n > 0.0);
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

TEST_CASE("wind tunnel: the result plot has the real pressures everywhere and smooth curved faces") {
    // A flat block facing the stream: the stagnation point is one hot spot in the middle of a
    // face, and the drawing itself has corners only.
    const Plot block = plot(box(-2, -8, -8, 2, 8, 8), 50.0, 50);
    double hot = 0.0, corner = 1e9;
    size_t at = 0;
    for (size_t v = 0; v < block.cp.size(); ++v) {
        if (block.cp[v] > block.cp[at]) at = v;
        const float* p = &block.pos[3 * v];
        if (p[0] != -2.0f) continue;
        if (std::hypot(p[1], p[2]) < 1.0) hot = std::max(hot, double(block.cp[v]));
        if (std::abs(p[1]) == 8.0f && std::abs(p[2]) == 8.0f) corner = std::min(corner, double(block.cp[v]));
    }
    CHECK(block.pos[3 * at] == -2.0f);
    CHECK(std::hypot(block.pos[3 * at + 1], block.pos[3 * at + 2]) < 3.0);
    CHECK(hot == doctest::Approx(block.legend[1]).epsilon(0.02));
    CHECK(hot > 1.0);  // Bernoulli's 1 plus the viscous part at this Reynolds number
    CHECK(corner < 0.7 * hot);

    // A blunt round bar at Reynolds number 1: viscosity lifts the pressure far above 1.5, where
    // the plot used to be cut. Side corners point along the radius and end corners along the axis.
    const Plot bar = plot(revolve({{-10, 0}, {-10, 8}, {10, 8}, {10, 0}}, 64), 1.0, 50);
    CHECK(bar.legend[1] > 1.5f);
    int sides = 0, ends = 0, wrong = 0;
    for (size_t i = 0; i < bar.pos.size(); i += 3) {
        const float *p = &bar.pos[i], *n = &bar.nrm[i];
        if (std::abs(n[0]) > 0.5) { ++ends; wrong += std::abs(n[0]) < 0.9999; }
        else { ++sides; wrong += (p[1] * n[1] + p[2] * n[2]) / std::hypot(p[1], p[2]) < 0.9995; }
    }
    CHECK(sides > 1000);
    CHECK(ends > 1000);
    CHECK(wrong == 0);
}

TEST_CASE("wind tunnel: the lines of the result plot follow the solved flow and stay out of the part") {
    // Every line stays in the fluid.
    auto in_the_part = [](const Plot& plot, auto&& inside) {
        int points = 0;
        for (const auto& set : plot.lines)
            for (const PlotLine& line : set.second)
                for (size_t i = 3; i < line.pos.size(); i += 3)
                    for (int s = 0; s <= 8; ++s) {
                        float p[3];
                        for (int k = 0; k < 3; ++k)
                            p[k] = line.pos[i - 3 + k] + (line.pos[i + k] - line.pos[i - 3 + k]) * s / 8.0f;
                        points += inside(p);
                    }
        return points;
    };
    const Body b = box(-2, -8, -8, 2, 8, 8);
    const Plot block = plot(b, 50.0, 24);
    CHECK(in_the_part(block, [](const float* p) {
        return std::abs(p[0]) < 1.9999f && std::abs(p[1]) < 7.9999f && std::abs(p[2]) < 7.9999f; }) == 0);
    CHECK(in_the_part(plot(sphere(16.0), 50.0, 24), [](const float* p) {
        return std::hypot(p[0], p[1], p[2]) < 7.9999f * std::cos(kPi / 32); }) == 0);

    // Their speeds and directions are those of the solved flow, read here straight from its cells.
    FlowParams same;
    same.velocity_ms = 0.1;
    same.nu_fluid = 1.6e-3 / 50.0;
    same.rho_fluid = 1.225;
    same.cells = 24;
    same.fields = true;
    const LbmResult solved = run_wind_tunnel({b.first}, {b.second}, same);
    REQUIRE_MESSAGE(solved.ok, solved.error);
    // False where a cell around the point is in the part. Tunnel axes: downstream, lift, side.
    auto flow = [&](const std::array<double, 3>& p, std::array<double, 3>& u) {
        for (size_t l = solved.field.size(); l-- > 0;) {
            const FlowField& f = solved.field[l];
            const double at[3] = {p[0], p[2], p[1]};
            int c[3];
            double w[3];
            bool held = true;
            for (int a = 0; a < 3; ++a) {
                const double g = (at[a] - f.corner_mm[a]) / f.pitch_mm - 0.5;
                c[a] = int(std::floor(g));
                w[a] = g - c[a];
                held = held && c[a] >= 0 && c[a] + 1 < f.n[a];
            }
            if (!held) continue;
            u = {0.0, 0.0, 0.0};
            for (int k = 0; k < 8; ++k) {
                const int d[3] = {k & 1, k >> 1 & 1, k >> 2 & 1};
                const size_t i = (size_t(c[0] + d[0]) * f.n[1] + c[1] + d[1]) * f.n[2] + c[2] + d[2];
                if (f.ux[i] == 0.0f && f.uy[i] == 0.0f && f.uz[i] == 0.0f) return false;
                double weight = 1.0;
                for (int a = 0; a < 3; ++a) weight *= d[a] ? w[a] : 1.0 - w[a];
                u[0] += weight * f.ux[i];
                u[1] += weight * f.uz[i];
                u[2] += weight * f.uy[i];
            }
            return true;
        }
        return false;
    };
    for (const std::string name : {"streamlines", "slices"}) {
        CAPTURE(name);
        const bool slice = name == "slices";
        double speed_off = 0.0, path_off = 0.0, off_plane = 0.0;
        int compared = 0;
        for (const PlotLine& line : block.lines.at(name)) {
            if (slice) off_plane = std::max(off_plane, double(std::abs(line.pos[1])));
            for (size_t i = 0; i + 1 < line.speed.size(); ++i) {
                const float *p = &line.pos[3 * i], *next = p + 3;
                std::array<double, 3> at{p[0], p[1], p[2]}, u{};
                if (!flow(at, u)) continue;
                speed_off = std::max(speed_off, std::abs(line.speed[i] / 0.1 - std::hypot(u[0], u[1], u[2])));
                // Follow the flow from here in 100 small steps: the next point of a streamline is on
                // that way. A slice draws the direction at its first point.
                const double length = std::hypot(next[0] - p[0], next[1] - p[1], next[2] - p[2]);
                double nearest = 1e9;
                bool open = true;
                for (int step = 0; step < 120 && open; ++step) {
                    const double pace = std::hypot(u[0], u[1], u[2]);
                    for (int k = 0; k < 3; ++k) at[k] += 0.01 * length * u[k] / pace;
                    nearest = std::min(nearest, std::hypot(at[0] - next[0], at[1] - next[1], at[2] - next[2]));
                    if (!slice) open = flow(at, u);
                }
                if (!open) continue;
                path_off = std::max(path_off, nearest / length);
                ++compared;
            }
        }
        CHECK(compared > (slice ? 500 : 2000));
        CHECK(speed_off < 1e-3);  // of the free stream
        CHECK(path_off < 0.03);   // of the length of a step
        CHECK(off_plane < 1e-4);
    }
}

TEST_CASE("wind tunnel: flows outside the proven range give no force") {
    const Body ball = sphere(20.0);
    const LbmResult r = run_wind_tunnel({ball.first}, {ball.second}, at_reynolds(1e5, 20.0, 40));
    CHECK_FALSE(r.ok);
    CHECK(r.steps_run == 0);
    CHECK(r.drag_n == 0.0);
    CHECK(r.unsupported);
    CHECK(r.error.find("No force is reported") != std::string::npos);
    const Body cube = box(-10, -10, -10, 10, 10, 10);
    CHECK(run_wind_tunnel({cube.first}, {cube.second}, at_reynolds(199600, 20.0, 40)).error.find(
              "Reynolds number 200,000 on the part's 20 mm width") != std::string::npos);
    const LbmResult creeping = run_wind_tunnel({ball.first}, {ball.second}, at_reynolds(0.1, 20.0, 40));
    CHECK_FALSE(creeping.ok);
    CHECK(creeping.error.find("creeping") != std::string::npos);
}

TEST_CASE("wind tunnel: AVX2 and baseline loops give the same bits") {
#if defined(__x86_64__) && defined(__GNUC__)
    if (!__builtin_cpu_supports("avx2")) return;
#endif
    if (!lbm_avx2::built()) return;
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

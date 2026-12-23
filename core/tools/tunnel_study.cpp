// Wind-tunnel accuracy study: drag of simple bodies against published values, and the evidence
// for the limits in core/sim/tunnel_run.cpp. It drives the lattice directly, so it also runs the
// fast flows that the tunnel itself refuses.
//
//   tunnel_study             proven range: spheres, cubes, 2-D cylinders
//   tunnel_study holdout     tilted spheroids and a rod, drag and lift, and discs, through tunnel_run itself
//   tunnel_study tool        slow spheres and cubes through tunnel_run, on the 10 cells it picks for them
//   tunnel_study fast        Reynolds number 1e5, one row per body and grid (needs a GPU)
//   options: backend=cpu|cuda|auto  only=<text in the case name>  re=<one Reynolds number>
#include "sim/tunnel_run.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>

using namespace chudware::sim;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kSpeed = 0.1, kMaxNu = 0.17;  // as in tunnel_run.cpp
using Soup = std::vector<double>;

// Body of revolution about x from (x, radius) points; the first and last radius are 0.
Soup revolve(const std::vector<std::pair<double, double>>& line, int around = 96) {
    Soup t;
    auto add = [&](size_t i, int k) {
        const double a = 2.0 * kPi * (k % around) / around;
        t.insert(t.end(), {line[i].first, line[i].second * std::cos(a), line[i].second * std::sin(a)});
    };
    for (size_t i = 0; i + 1 < line.size(); ++i)
        for (int k = 0; k < around; ++k) {
            if (line[i].second > 0.0) { add(i, k); add(i, k + 1); add(i + 1, k); }
            if (line[i + 1].second > 0.0) { add(i + 1, k); add(i, k + 1); add(i + 1, k + 1); }
        }
    return t;
}

Soup capsule(double length, double r) {  // axis along the stream, round ends
    std::vector<std::pair<double, double>> p{{-length / 2 - r, 0.0}};
    for (int i = 1; i <= 24; ++i) p.push_back({-length / 2 - r * std::cos(kPi * i / 48), r * std::sin(kPi * i / 48)});
    for (int i = 24; i < 48; ++i) p.push_back({length / 2 - r * std::cos(kPi * i / 48), r * std::sin(kPi * i / 48)});
    p.push_back({length / 2 + r, 0.0});
    return revolve(p);
}
Soup spheroid(double half_axis, double r) {
    std::vector<std::pair<double, double>> p{{-half_axis, 0.0}};
    for (int i = 1; i < 48; ++i) p.push_back({-half_axis * std::cos(kPi * i / 48), r * std::sin(kPi * i / 48)});
    p.push_back({half_axis, 0.0});
    return revolve(p);
}
Soup nose_up(Soup t, double degrees) {  // the upstream (-x) end goes to +y
    const double c = std::cos(degrees * kPi / 180), s = std::sin(degrees * kPi / 180);
    for (size_t i = 0; i < t.size(); i += 3) {
        const double x = t[i], y = t[i + 1];
        t[i] = c * x + s * y;
        t[i + 1] = c * y - s * x;
    }
    return t;
}

Soup sphere() {
    std::vector<std::pair<double, double>> p{{-50.0, 0.0}};
    for (int i = 1; i < 48; ++i) p.push_back({-50.0 * std::cos(kPi * i / 48), 50.0 * std::sin(kPi * i / 48)});
    p.push_back({50.0, 0.0});
    return revolve(p);
}
Soup cylinder(double length) {  // axis along the stream
    return revolve({{-length / 2, 0.0}, {-length / 2, 50.0}, {length / 2, 50.0}, {length / 2, 0.0}});
}
Soup cone(double degrees) {  // full angle, tip upstream
    return revolve({{-50.0 / std::tan(degrees * kPi / 360), 0.0}, {0.0, 50.0}, {0.0, 0.0}});
}
Soup box(double x, double y, double z, double turn = 0.0) {
    static const int f[36] = {0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4,
                              2, 3, 7, 2, 7, 6, 0, 4, 7, 0, 7, 3, 1, 2, 6, 1, 6, 5};
    static const int c[8][3] = {{-1, -1, -1}, {1, -1, -1}, {1, 1, -1}, {-1, 1, -1},
                                {-1, -1, 1},  {1, -1, 1},  {1, 1, 1},  {-1, 1, 1}};
    const double a = turn * kPi / 180;
    Soup t;
    for (int i : f) {
        const double u = c[i][0] * x / 2, v = c[i][1] * y / 2;
        t.insert(t.end(), {u * std::cos(a) + v * std::sin(a), v * std::cos(a) - u * std::sin(a), c[i][2] * z / 2});
    }
    return t;
}

// Mean drag coefficient of a body 100 mm across; false when the solve fails.
bool drag(const Soup& body, double re, double across, double average, const std::string& backend, double& cd) {
    TunnelSpec s;
    s.size_mm = 100.0;
    s.voxel_mm = 100.0 / across;
    s.coarsest = std::max(s.coarsest, 4.0 / across);  // as in tunnel_run.cpp
    TunnelGrid g;
    std::string note, error;
    LbmFlow w;
    w.u = std::min(kSpeed, kMaxNu * re / across);
    w.nu = w.u * across / re;
    if (re > 1000.0) w.smag = 0.1;  // long fast runs blow up without it
    std::unique_ptr<LbmBackend> lat;
    if (!tunnel_grid(body, s, g, error) || !(lat = lbm_make(backend, g.grid, w, note, error))) {
        std::printf("%s\n", error.c_str());
        return false;
    }
    const double steps = across / w.u / (1 << (g.grid.level.size() - 1));  // per width travelled
    const int warm = static_cast<int>(25 * steps), all = warm + static_cast<int>(average * steps);
    double sum = 0.0;
    for (int i = 0; i < all; ++i) {
        LbmForces f;
        lat->step(&f);
        if (i >= warm) sum += f.total[0];
        if (i % 200 == 0 && !lat->healthy(error)) { std::printf("%s\n", error.c_str()); return false; }
    }
    cd = sum / (all - warm) / (0.5 * w.u * w.u * g.frontal_mm2 / (s.voxel_mm * s.voxel_mm));
    return true;
}

// A 2-D cylinder across the stream at Reynolds number 100, on one uniform grid, 40 widths tall.
bool cylinder_2d(bool square, int d, const std::string& backend, double& cd, double& strouhal) {
    LbmGrid g;
    const int nx = 60 * d, ny = 40 * d, nz = 4;
    g.level.push_back({nx, ny, nz, 0, 0, 0});
    g.side[2] = LbmSide::periodic;
    const double x0 = 20.0 * d, y0 = ny / 2.0 - 0.5, r = d / 2.0;
    auto in = [&](double x, double y) {
        return square ? std::fabs(x - x0) < r && std::fabs(y - y0) < r : std::hypot(x - x0, y - y0) < r;
    };
    for (int x = 0; x < nx; ++x)
        for (int y = 0; y < ny; ++y)
            for (int z = 0; z < nz; ++z) {
                g.solid.push_back(in(x, y));
                if (g.solid.back()) continue;
                LbmWallCell w;
                w.x = x; w.y = y; w.z = z;
                w.cut.fill(-1.0f);
                bool touches = false;
                for (int q = 0; q < lbmk::NQ; ++q) {
                    const double cx = lbmk::cx(q), cy = lbmk::cy(q);
                    if (!in(x + cx, y + cy)) continue;
                    double a = 0.0, b = 1.0;
                    for (int i = 0; i < 30; ++i) { const double m = (a + b) / 2; (in(x + m * cx, y + m * cy) ? b : a) = m; }
                    w.cut[q] = static_cast<float>(b);
                    touches = true;
                }
                if (touches) g.wall.push_back(w);
            }
    LbmFlow w;
    w.u = kSpeed;
    w.nu = w.u * d / 100.0;
    std::string note, error;
    auto lat = lbm_make(backend, g, w, note, error);
    if (!lat) { std::printf("%s\n", error.c_str()); return false; }
    // A small swirl behind the body starts the shedding.
    lat->fill([&](int, int x, int y, int) {
        const double e = std::exp(-std::pow((x - x0 - d) / d, 2) - std::pow((y - y0) / d, 2));
        return std::array<float, 4>{0.0f, static_cast<float>(w.u), static_cast<float>(0.2 * w.u * e), 0.0f};
    });
    const double t = d / w.u, q = 0.5 * w.u * w.u * d * nz;
    double sum = 0.0, last = 0.0, first_rise = -1.0, rise = 0.0;
    int n = 0, periods = 0;
    for (int i = 0; i < static_cast<int>(140 * t); ++i) {
        LbmForces f;
        lat->step(&f);
        const double lift = f.total[1];
        if (i > 90 * t) {
            sum += f.total[0] / q;
            ++n;
            if (last < 0.0 && lift >= 0.0) {
                rise = i - lift / (lift - last);
                if (first_rise < 0.0) first_rise = rise; else ++periods;
            }
        }
        last = lift;
    }
    cd = sum / n;
    strouhal = periods * t / (rise - first_rise);
    return true;
}

double schiller_naumann(double re) { return 24 / re * (1 + 0.15 * std::pow(re, 0.687)); }
double saha_cube(double re) {  // Phys. Fluids 16 (2004) 1630, on the sphere of equal volume
    const double d = std::cbrt(6 / kPi);
    return 24 / (re * d) * (1 + 0.232 * std::pow(re * d, 0.628)) * kPi / 4 * d * d;
}

// One body 100 mm across exactly as the tool solves it, on the cells it picks. Re is on the 100 mm.
bool as_tool(const char* name, const Soup& body, double area, double re, double ref, const std::string& backend) {
    TunnelInput in;
    in.tri = body;
    in.velocity_ms = 1.0;
    in.nu = 0.1 / re;
    in.cells_across = 0;
    in.backend = backend;
    const TunnelResult r = tunnel_run(in);
    if (!r.ok) { std::printf("%-22s %5g %4d %s\n", name, re, 0, r.error.c_str()); return false; }
    const double cd = r.fine.force[0] / area;
    std::printf("%-22s %5g %4d %6.2g %6.1f %8.4f %8.4f %+6.1f%%   stated %.1f%%\n", name, re, 0, r.reynolds_width,
                r.fine.cells_across, cd, ref, 100 * (cd / ref - 1), 100 * r.drag_error);
    std::fflush(stdout);
    return true;
}

// Shapes, angles and published drag AND lift that played no part in choosing the grid, the limits
// or the error label of tunnel_run: Sanjeevi, Kuipers and Padding, Int. J. Multiphase Flow 106
// (2018) 325, eqs. 24 to 26, tables 2 and 4 (their fits: mean deviation 1.5 to 2.2% in drag, 3.5 to
// 3.7% in lift). Re, drag and lift are on the sphere of equal volume; the angle is between the
// stream and the long side. Runs at the coarsest grid tunnel_run accepts.
// That source is a lattice-Boltzmann code too. The last two columns compare the prolate spheroid
// up to Re 300 with Zastawny and others (2012), as printed in arXiv:2408.13884, tables 4 and 6,
// whose authors match it with a finite-volume solver on body-fitted meshes.
bool holdout(const std::string& backend, const std::string& only, double only_re) {
    struct Shape {
        const char* name;
        Soup body;        // long side along the stream
        double volume;
        double d0[5], d90[5], l[9];
    };
    const Shape shapes[] = {
        {"prolate spheroid 5:2", spheroid(50, 20), 4 * kPi / 3 * 50 * 20 * 20,
         {23.10, 3.397, 0.364, 0.0008, 0.169}, {27.93, 4.286, 0.234, 0.0018, 0.815},
         {4.484, 1.326, 0.122, 0, 0, 0.016, 0.286, -0.010, 0.332}},
        {"oblate spheroid 5:2", nose_up(spheroid(20, 50), 90), 4 * kPi / 3 * 20 * 50 * 50,
         {24.66, 4.059, 0.349, 0.0007, 0.278}, {30.18, 4.396, 0.156, 0.0073, 1.469},
         {5.28, 8.96, 0.234, -8.095, 0.325, -0.004, 0.352, -0.002, 0.273}},
        {"round-ended rod 4:1", capsule(75, 12.5), kPi * 12.5 * 12.5 * (75 + 4 * 12.5 / 3),
         {24.48, 3.965, 0.41, 0.0005, 0.15}, {31.89, 5.519, 0.229, 0.0032, 1.089},
         {6.83, 0.071, -0.352, 2.592, 0.298, 0.065, 0.262, 0.003, 0.491}},
    };
    std::printf("%-22s %5s %4s %6s %6s %8s %8s %7s %8s %8s %7s %7s\n", "case", "Re", "deg", "Re(w)", "cells",
                "Cd", "ref", "error", "Cl", "ref", "error", "stated");
    std::printf("%116s\n", "Zastawny: Cd, Cl");
    bool ok = true;
    for (const Shape& s : shapes) {
        if (std::string(s.name).find(only) == std::string::npos) continue;
        for (double re : {10.0, 100.0, 300.0, 1000.0})
            if (only_re == 0.0 || re == only_re) for (double deg : {0.0, 30.0, 45.0, 60.0, 90.0}) {
                const double d = std::cbrt(6 * s.volume / kPi), sn = std::sin(deg * kPi / 180), cs = std::cos(deg * kPi / 180);
                auto fit = [&](const double* a) {
                    const double e = std::exp(-a[3] * re);
                    return (a[0] / re + a[1] / std::pow(re, a[2])) * e + a[4] * (1 - e);
                };
                const double* b = s.l;
                const double cd = fit(s.d0) + (fit(s.d90) - fit(s.d0)) * sn * sn;
                const double cl = deg == 0.0 || deg == 90.0 ? 0.0 :
                    (b[0] / re + b[1] / std::pow(re, b[2]) + b[3] / std::pow(re, b[4])) *
                    std::pow(sn, 1 + b[5] * std::pow(re, b[6])) * std::pow(cs, 1 + b[7] * std::pow(re, b[8]));
                TunnelInput in;
                in.tri = nose_up(s.body, deg);
                in.velocity_ms = 1.0;
                in.nu = d * 1e-3 / re;
                in.cells_across = 0;
                in.backend = backend;
                const TunnelResult r = tunnel_run(in);
                if (!r.ok) { std::printf("%-22s %5g %4g %s\n", s.name, re, deg, r.error.c_str()); ok = false; continue; }
                const double area = kPi / 4 * d * d, mcd = r.fine.force[0] / area, mcl = r.fine.force[1] / area;
                std::printf("%-22s %5g %4g %6.0f %6.1f %8.4f %8.4f %+6.1f%% %8.4f %8.4f ", s.name, re, deg,
                            r.reynolds_width, r.fine.cells_across, mcd, cd, 100 * (mcd / cd - 1), mcl, cl);
                if (cl > 0.0) std::printf("%+6.1f%%", 100 * (mcl / cl - 1)); else std::printf("%7s", "");
                std::printf(" %6.1f%%", 100 * r.drag_error);
                if (&s == shapes && re <= 300.0) {
                    auto p = [&](double a, double x) { return a / std::pow(re, x); };
                    const double z0 = p(5.1, 0.48) + p(15.52, 1.05), z90 = p(24.68, 0.98) + p(3.19, 0.21);
                    const double zl = (p(6.079, 0.898) + p(0.704, -0.028)) *
                                      std::pow(sn, 1.067 + 0.0025 * std::pow(re, 0.818)) * std::pow(cs, 1.049);
                    std::printf("   %+6.1f%%", 100 * (mcd / (z0 + (z90 - z0) * sn * sn) - 1));
                    if (cl > 0.0) std::printf(" %+6.1f%%", 100 * (mcl / zl - 1));
                }
                std::printf("\n");
                std::fflush(stdout);
            }
    }
    // Sharp-edged discs across the stream, against benchmarks/openfoam/axisymmetric.py.
    struct Disc { double thickness, re, ref; };
    for (const Disc& c : {Disc{10, 10, 3.959}, {10, 40, 1.857}, {10, 100, 1.265}, {5, 100, 1.269}}) {
        char name[32];
        std::snprintf(name, sizeof name, "disc %.2f D thick", c.thickness / 100);
        if (std::string(name).find(only) == std::string::npos || (only_re != 0.0 && c.re != only_re)) continue;
        ok = as_tool(name, cylinder(c.thickness), kPi / 4 * 100 * 100, c.re, c.ref, backend) && ok;
    }
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    bool fast = false, held_out = false, tool = false;
    std::string backend = "auto", only;
    double only_re = 0.0;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "fast") fast = true;
        else if (a == "holdout") held_out = true;
        else if (a == "tool") tool = true;
        else if (a.rfind("backend=", 0) == 0) backend = a.substr(8);
        else if (a.rfind("only=", 0) == 0) only = a.substr(5);
        else if (a.rfind("re=", 0) == 0) only_re = std::atof(a.c_str() + 3);
        else { std::printf("usage: tunnel_study [holdout|fast|tool] [backend=auto|cpu|cuda] [only=text] [re=number]\n"); return 2; }
    }
    if (held_out) return holdout(backend, only, only_re) ? 0 : 1;
    if (tool) {  // the slow end, where it picks 10 cells; Re 0.64 on the diameter is its limit of 0.5 on the width
        bool ok = true;
        for (double re : {0.64, 0.7, 5.0, 20.0, 50.0}) {
            ok = as_tool("sphere", sphere(), kPi / 4 * 100 * 100, re, schiller_naumann(re), backend) && ok;
            if (re >= 5.0) ok = as_tool("cube", box(100, 100, 100), 100 * 100, re, saha_cube(re), backend) && ok;
        }
        return ok ? 0 : 1;
    }
    std::printf("%-26s %8s %6s %9s %9s %7s\n", "case", "Re", "cells", "Cd", "reference", "error");
    bool ok = true;
    auto row = [&](const std::string& name, const Soup& body, double re, double across, double average, double ref) {
        if (name.find(only) == std::string::npos || (only_re != 0.0 && re != only_re)) return;
        double cd = 0.0;
        if (!drag(body, re, across, average, backend, cd)) { ok = false; return; }
        std::printf("%-26s %8g %6.0f %9.4f %9.4f %+6.1f%%\n", name.c_str(), re, across, cd, ref, 100 * (cd / ref - 1));
        std::fflush(stdout);
    };
    if (!fast) {
        for (double re : {1.0, 5.0, 20.0, 50.0, 100.0, 200.0, 300.0, 500.0, 1000.0})
            for (double finer : {1.0, 1.5, 2.0}) {
                const double n = std::ceil(finer * std::max(10.0, std::sqrt(re)));
                // Clift, Grace and Weber's standard curve above Re 260, Schiller and Naumann below.
                const double w = std::log10(re);
                const double ref = re > 260 ? std::pow(10, 1.6435 - 1.1242 * w + 0.1558 * w * w) : schiller_naumann(re);
                row("sphere", sphere(), re, n, re > 200 ? 150 : 5, ref);
                if (re >= 5.0 && re <= 200.0) row("cube", box(100, 100, 100), re, n, 5, saha_cube(re));
            }
        for (bool square : {false, true})
            for (int d : {16, 24}) {
                const std::string name = square ? "2-D square cylinder" : "2-D round cylinder";
                double cd = 0.0, st = 0.0;
                if (name.find(only) == std::string::npos || (only_re != 0.0 && only_re != 100.0)) continue;
                if (!cylinder_2d(square, d, backend, cd, st)) { ok = false; continue; }
                std::printf("%-26s %8g %6d %9.4f %9s         St %.4f, reference %s\n", name.c_str(), 100.0, d, cd,
                            square ? "" : "1.339", st, square ? "0.146" : "0.166");
                std::fflush(stdout);
            }
        return ok ? 0 : 1;
    }
    // F. White, Fluid Mechanics, table 7.3 (Re above 1e4), as listed at
    // volupe.com/support/c_d-and-c_l-calculation.
    for (double n : {12.0, 16.0, 24.0, 32.0, 48.0}) {
        row("sphere", sphere(), 1e5, n, 200, 0.47);
        row("cube", box(100, 100, 100), 1e5, n, 200, 1.07);
        row("cube, edge first", box(100, 100, 100, 45), 1e5, n, 200, 0.81);
        row("disk", cylinder(5), 1e5, n, 200, 1.17);
        row("cylinder L/D 0.5", cylinder(50), 1e5, n, 200, 1.15);
        row("cylinder L/D 1", cylinder(100), 1e5, n, 200, 0.90);
        row("cylinder L/D 2", cylinder(200), 1e5, n, 200, 0.85);
        row("cone 60 deg", cone(60), 1e5, n, 200, 0.80);
        row("cone 30 deg", cone(30), 1e5, n, 200, 0.55);
    }
    return ok ? 0 : 1;
}

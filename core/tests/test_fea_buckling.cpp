#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include "sim/fea_buckling.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>
#include <utility>
#include <vector>

namespace {
struct Column {
    std::vector<double> points, forces;
    std::vector<int> tets, fixed;
};
Column column(bool quadratic, double load) {
    Column c;
    const int nx=3, ny=3, nz=50;
    auto node = [&](int i,int j,int k) { return (k*(ny+1)+j)*(nx+1)+i; };
    for (int k=0;k<=nz;++k)
        for (int j=0;j<=ny;++j)
            for (int i=0;i<=nx;++i) {
                c.points.push_back(10.0*i/nx);
                c.points.push_back(10.0*j/ny);
                c.points.push_back(200.0*k/nz);
            }
    constexpr int split[6][4]={{0,1,2,6},{0,2,3,6},{0,3,7,6},
                              {0,7,4,6},{0,4,5,6},{0,5,1,6}};
    constexpr int edges[6][2]={{0,1},{1,2},{2,0},{3,0},{3,2},{3,1}};
    std::map<std::pair<int,int>,int> midpoints;
    auto midpoint = [&](int a,int b) {
        auto key=std::minmax(a,b);
        auto found=midpoints.find(key);
        if (found!=midpoints.end()) return found->second;
        const int id=static_cast<int>(c.points.size()/3);
        for(int d=0;d<3;++d) c.points.push_back((c.points[3*a+d]+c.points[3*b+d])*0.5);
        midpoints.emplace(key,id);
        return id;
    };
    for(int k=0;k<nz;++k) for(int j=0;j<ny;++j) for(int i=0;i<nx;++i) {
        const int corners[8]={node(i,j,k),node(i+1,j,k),node(i+1,j+1,k),node(i,j+1,k),
                              node(i,j,k+1),node(i+1,j,k+1),node(i+1,j+1,k+1),node(i,j+1,k+1)};
        for(const auto& tet:split) {
            for(int v:tet) c.tets.push_back(corners[v]);
            if(quadratic) for(const auto& edge:edges)
                c.tets.push_back(midpoint(corners[tet[edge[0]]],corners[tet[edge[1]]]));
        }
    }
    c.forces.assign(c.points.size(),0.0);
    for(int n=0;n<static_cast<int>(c.points.size()/3);++n)
        if(c.points[3*n+2]==0.0) c.fixed.push_back(n);
    // Uniform end traction integrated with the actual triangular face shape functions.
    for(int j=0;j<ny;++j) for(int i=0;i<nx;++i) {
        const int a=node(i,j,nz), b=node(i+1,j,nz), d=node(i,j+1,nz), e=node(i+1,j+1,nz);
        const int triangles[2][3]={{a,b,e},{a,e,d}};
        for(const auto& tri:triangles) for(int p=0;p<3;++p) {
            const int n=quadratic ? midpoint(tri[p],tri[(p+1)%3]) : tri[p];
            c.forces[3*n+2]+=load/(2.0*nx*ny*3.0);
        }
    }
    return c;
}
}

TEST_CASE("tet10 h4 fixed-free Euler column and reference-load scaling") {
    auto c=column(true,-1000.0);
    auto solve=[&] { return chudware::sim::fea_buckling_solve(
        c.points,c.tets,200000.0,0.3,c.fixed,c.forces,4,10); };
    const auto r=solve();
    INFO(r.error);
    REQUIRE(r.ok);
    REQUIRE(r.load_factors.size()==4);
    const double expected=std::acos(-1.0)*std::acos(-1.0)*200000.0*(10000.0/12.0)/(4.0*200.0*200.0);
    const double critical=r.load_factors[0]*1000.0;
    std::printf("Euler fixed-free: critical %.8f N; reference %.8f N; error %.5f%%\n",
                critical,expected,100.0*std::abs(critical/expected-1.0));
    CHECK(std::abs(critical/expected-1.0)<0.05);
    CHECK(r.load_factors[1]/r.load_factors[0]<1.02);
    for(int n:c.fixed) for(int m=0;m<r.n_modes;++m) for(int d=0;d<3;++d)
        CHECK(r.mode_shapes[(static_cast<size_t>(m)*r.n_nodes+n)*3+d]==0.0);
    for(double& force:c.forces) force*=2.0;
    const auto doubled=solve();
    REQUIRE(doubled.ok);
    CHECK(doubled.load_factors[0]*2.0==doctest::Approx(r.load_factors[0]).epsilon(1e-5));
    const auto capped=chudware::sim::fea_buckling_solve(c.points,c.tets,200000.0,0.3,
        c.fixed,c.forces,4,10,1.0);
    CHECK_FALSE(capped.ok);
    CHECK(capped.load_factors.empty());
}

TEST_CASE("tensile reference load has no positive buckling modes") {
    for(bool quadratic:{false,true}) {
        auto c=column(quadratic,1000.0);
        const auto r=chudware::sim::fea_buckling_solve(c.points,c.tets,200000.0,0.3,
            c.fixed,c.forces,4,quadratic?10:4);
        INFO(r.error);
        CHECK_FALSE(r.ok);
        CHECK(r.load_factors.empty());
    }
}

// ── Pressure that turns with the wall ───────────────────────────────────────

namespace {
constexpr double kPi = 3.14159265358979323846;

struct Tube {
    std::vector<double> points, forces;
    std::vector<int> tets, fixed;
    std::vector<chudware::sim::FeaPressureFacet> outside;
};

// Force of the pressure on each node of the facets, by the six-point rule of degree 4.
void add_pressure(const std::vector<double>& points,
                  const std::vector<chudware::sim::FeaPressureFacet>& facets, std::vector<double>& forces) {
    constexpr double a = 0.445948490915965, b = 0.091576213509771;
    constexpr double wa = 0.5 * 0.223381589678011, wb = 0.5 * 0.109951743655322;
    constexpr double rule[6][3] = {{a, a, wa}, {1 - 2 * a, a, wa}, {a, 1 - 2 * a, wa},
                                   {b, b, wb}, {1 - 2 * b, b, wb}, {b, 1 - 2 * b, wb}};
    for (const auto& facet : facets)
        for (const auto& [r, s, w] : rule) {
            const double t = 1 - r - s;
            const double n[6] = {t * (2 * t - 1), r * (2 * r - 1), s * (2 * s - 1), 4 * t * r, 4 * r * s, 4 * s * t};
            const double nr[6] = {1 - 4 * t, 4 * r - 1, 0, 4 * (t - r), 4 * s, -4 * s};
            const double ns[6] = {1 - 4 * t, 0, 4 * s - 1, -4 * r, 4 * r, 4 * (t - s)};
            double x[3] = {}, y[3] = {};
            for (int i = 0; i < 6; ++i)
                for (int d = 0; d < 3; ++d) {
                    x[d] += nr[i] * points[3 * facet.nodes[i] + d];
                    y[d] += ns[i] * points[3 * facet.nodes[i] + d];
                }
            const double out[3] = {x[1] * y[2] - x[2] * y[1], x[2] * y[0] - x[0] * y[2], x[0] * y[1] - x[1] * y[0]};
            for (int i = 0; i < 6; ++i)
                for (int d = 0; d < 3; ++d) forces[3 * facet.nodes[i] + d] -= facet.mpa * w * n[i] * out[d];
        }
}

// A round tube of middle radius R, both ends held, 1 MPa on its outside. All nodes lie on the
// true cylinders, the ones between the corners too.
Tube tube(double R, double wall, double length, int around, int along) {
    Tube t;
    const int na = 2 * around, nz = 2 * along;
    std::map<std::array<int, 3>, int> ids;
    const auto node = [&](std::array<int, 3> at) {  // steps of half an element: round, along, out
        at[0] %= na;
        const auto [found, fresh] = ids.emplace(at, static_cast<int>(ids.size()));
        if (fresh) {
            const double angle = 2 * kPi * at[0] / na, r = R + wall * (at[2] - 1) / 2.0;
            t.points.insert(t.points.end(), {r * std::cos(angle), r * std::sin(angle), length * at[1] / nz});
            if (at[1] == 0 || at[1] == nz) t.fixed.push_back(found->second);
        }
        return found->second;
    };
    constexpr int split[6][4] = {{0, 1, 2, 6}, {0, 2, 3, 6}, {0, 3, 7, 6}, {0, 7, 4, 6}, {0, 4, 5, 6}, {0, 5, 1, 6}};
    constexpr int edges[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
    const auto middle = [](const std::array<int, 3>& p, const std::array<int, 3>& q) {
        return std::array<int, 3>{(p[0] + q[0]) / 2, (p[1] + q[1]) / 2, (p[2] + q[2]) / 2};
    };
    for (int i = 0; i < na; i += 2)
        for (int k = 0; k < nz; k += 2) {
            const std::array<int, 3> c[8] = {{i, k, 0}, {i + 2, k, 0}, {i + 2, k + 2, 0}, {i, k + 2, 0},
                                             {i, k, 2}, {i + 2, k, 2}, {i + 2, k + 2, 2}, {i, k + 2, 2}};
            for (const auto& tet : split) {
                for (int v : tet) t.tets.push_back(node(c[v]));
                for (const auto& e : edges) t.tets.push_back(node(middle(c[tet[e[0]]], c[tet[e[1]]])));
            }
            for (const auto& face : {std::array<int, 3>{4, 5, 6}, std::array<int, 3>{4, 6, 7}}) {
                chudware::sim::FeaPressureFacet facet;
                facet.mpa = 1.0;
                for (int v = 0; v < 3; ++v) {
                    facet.nodes[v] = node(c[face[v]]);
                    facet.nodes[v + 3] = node(middle(c[face[v]], c[face[(v + 1) % 3]]));
                }
                t.outside.push_back(facet);
            }
        }
    t.forces.assign(t.points.size(), 0.0);
    add_pressure(t.points, t.outside, t.forces);
    return t;
}

// R. von Mises, 1914: outside pressure on the wall of a tube whose ends stay round but tilt
// freely, the lowest over the number of waves round it. Clamped ends stiffen the lengthwise
// half-wave, the first term, by at most (4.73/pi)^4.
double von_mises(double R, double wall, double length, double E, double nu, double ends) {
    double lowest = 1e300;
    for (int n = 2; n < 20; ++n) {
        const double a = std::pow(n * length / (kPi * R), 2), m = n * n;
        lowest = std::min(lowest, ends * E * wall / R / ((m - 1) * (1 + a) * (1 + a)) +
                                      E * std::pow(wall / R, 3) / (12 * (1 - nu * nu)) *
                                          (m - 1 + (2 * m - 1 - nu) / (1 + a)));
    }
    return lowest;
}
}

TEST_CASE("buckling: a tube under outside pressure fails at von Mises' load") {
    const double E = 200000, nu = 0.3, R = 25, wall = 2, length = 400;
    const Tube t = tube(R, wall, length, 32, 40);
    const auto solve = [&](const std::vector<chudware::sim::FeaPressureFacet>& pressure) {
        return chudware::sim::fea_buckling_solve(t.points, t.tets, E, nu, t.fixed, t.forces, 2, 10, 1e4, {}, pressure);
    };
    const auto turns = solve(t.outside), keeps = solve({});
    INFO(turns.error, keeps.error);
    REQUIRE(turns.ok);
    REQUIRE(keeps.ok);
    CHECK(turns.pressure_turns);
    CHECK_FALSE(keeps.pressure_turns);
    const double low = von_mises(R, wall, length, E, nu, 1.0), high = von_mises(R, wall, length, E, nu, std::pow(4.73 / kPi, 4));
    std::printf("tube: turns with the wall %.4f MPa, keeps its direction %.4f, von Mises %.4f to %.4f, mesh error %.2f%%\n",
                turns.load_factors[0], keeps.load_factors[0], low, high, 100 * turns.mesh_error);
    CHECK(turns.load_factors[0] > low);
    CHECK(turns.load_factors[0] * (1.0 - turns.mesh_error) < high);
    // A long tube takes a third more from a pressure that keeps its direction.
    CHECK(keeps.load_factors[0] > 1.2 * turns.load_factors[0]);
    // Two waves round the tube can lie at any angle, so the load comes twice.
    CHECK(turns.load_factors[1] == doctest::Approx(turns.load_factors[0]).epsilon(0.01));
}

TEST_CASE("buckling: pressure on the end of a column does not hold it up") {
    auto c = column(true, 0.0);
    std::vector<chudware::sim::FeaPressureFacet> end;
    for (std::size_t e = 0; e < c.tets.size(); e += 10) {
        constexpr int faces[4][6] = {{0, 1, 2, 4, 5, 6}, {0, 1, 3, 4, 9, 7}, {0, 2, 3, 6, 8, 7}, {1, 2, 3, 5, 8, 9}};
        for (const auto& face : faces) {
            chudware::sim::FeaPressureFacet facet;
            facet.mpa = 10.0;
            bool top = true;
            for (int v = 0; v < 6; ++v) {
                facet.nodes[v] = c.tets[e + face[v]];
                top = top && c.points[3 * facet.nodes[v] + 2] > 199.999;
            }
            if (!top) continue;
            const double* p = &c.points[3 * facet.nodes[0]];
            const double* q = &c.points[3 * facet.nodes[1]];
            const double* r = &c.points[3 * facet.nodes[2]];
            if ((q[0] - p[0]) * (r[1] - p[1]) - (q[1] - p[1]) * (r[0] - p[0]) < 0) {
                std::swap(facet.nodes[1], facet.nodes[2]);
                std::swap(facet.nodes[3], facet.nodes[5]);
            }
            end.push_back(facet);
        }
    }
    REQUIRE(end.size() == 18);
    add_pressure(c.points, end, c.forces);
    const auto r = chudware::sim::fea_buckling_solve(c.points, c.tets, 200000.0, 0.3, c.fixed, c.forces, 2, 10, 1e4, {}, end);
    INFO(r.error);
    REQUIRE(r.ok);
    CHECK_FALSE(r.pressure_turns);
    CHECK(r.load_factors[0] == doctest::Approx(kPi * kPi * 200000.0 * (10000.0 / 12.0) / (4.0 * 200.0 * 200.0) / 1000.0).epsilon(0.01));
}

TEST_CASE("buckling: the stated mesh error warns before the load is unsafe") {
    const auto solve = [](int around, int along) {
        const Tube t = tube(25, 1, 100, around, along);
        const auto r = chudware::sim::fea_buckling_solve(t.points, t.tets, 200000, 0.3, t.fixed, t.forces, 1, 10, 1e4, {}, t.outside);
        REQUIRE(r.ok);
        return std::pair{r.load_factors[0], r.mesh_error};
    };
    const double exact = 21.752;  // MPa, on a mesh of the same tube with 439,794 unknowns
    double before = 1.0;
    for (const auto& [around, along] : {std::pair{16, 10}, std::pair{24, 15}, std::pair{32, 20}}) {
        const auto [load, stated] = solve(around, along);
        const double error = load / exact - 1.0;
        std::printf("tube with %d elements round it: %.3f MPa, %.2f%% too high, stated %.2f%%\n", around, load,
                    100 * error, 100 * stated);
        CHECK(error > 0.0);  // always on the unsafe side
        CHECK(error < before);
        CHECK(stated > 0.4 * error);
        CHECK(stated < 2.0 * error + 0.005);
        before = error;
    }
}

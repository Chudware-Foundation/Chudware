#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include "quadratic_mesh.h"
#include "sim/buckling_design.h"
#include "sim/fea_buckling.h"
#include "sim/fea_modal.h"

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
        c.points,c.tets,200000.0,0.3,c.fixed,{c.forces},4,10); };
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
        c.fixed,{c.forces},4,10,1.0);
    CHECK_FALSE(capped.ok);
    CHECK(capped.load_factors.empty());
}

TEST_CASE("tensile reference load has no positive buckling modes") {
    for(bool quadratic:{false,true}) {
        auto c=column(quadratic,1000.0);
        const auto r=chudware::sim::fea_buckling_solve(c.points,c.tets,200000.0,0.3,
            c.fixed,{c.forces},4,quadratic?10:4);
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
    for (const auto& facet : t.outside) add_pressure(t.points, facet.nodes, facet.mpa, t.forces);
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
        return chudware::sim::fea_buckling_solve(t.points, t.tets, E, nu, t.fixed, {t.forces, pressure}, 2, 10);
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

TEST_CASE("the frequency of a tube in the shape that buckles falls to zero as outside pressure nears its buckling pressure") {
    const Tube t = tube(25, 2, 400, 24, 24);
    const auto buckles = chudware::sim::fea_buckling_solve(t.points, t.tets, 200000, 0.3, t.fixed, {t.forces, t.outside}, 2, 10);
    REQUIRE_MESSAGE(buckles.ok, buckles.error);
    REQUIRE(buckles.pressure_turns);
    const double critical = buckles.load_factors[0];
    const auto under = [&](double mpa) {
        chudware::sim::SteadyLoad load{t.forces, t.outside};
        for (double& f : load.nodal_forces) f *= mpa;
        for (auto& facet : load.pressure) facet.mpa *= mpa;
        return chudware::sim::fea_modal_solve(t.points, t.tets, 200000, 0.3, 7.85, t.fixed, 8, 10, {}, {}, {}, {}, {}, load);
    };
    // The tube at rest bends sideways first, so pick the mode by its shape. Two waves can lie at any angle.
    const auto alike = [&](const chudware::sim::FeaModalResult& r) {
        const std::size_t n = t.points.size();
        std::size_t best = 0;
        double most = 0;
        for (std::size_t m = 0; m < r.freqs_hz.size(); ++m) {
            double share = 0;
            for (std::size_t b = 0; b < 2; ++b) {
                double both = 0, one = 0, other = 0;
                for (std::size_t i = 0; i < n; ++i) {
                    const double u = r.mode_shapes[m * n + i], v = buckles.mode_shapes[b * n + i];
                    both += u * v, one += u * u, other += v * v;
                }
                share += both * both / (one * other);
            }
            if (share > most) most = share, best = m;
        }
        CHECK(most > 0.9);
        return best;
    };
    const auto rest = under(0.0);
    REQUIRE_MESSAGE(rest.ok, rest.error);
    const double hz = rest.freqs_hz[alike(rest)];
    for (const double share : {-1.0, 0.5, 0.9}) {
        const auto r = under(share * critical);
        REQUIRE_MESSAGE(r.ok, r.error);
        const std::size_t m = alike(r);
        const double square = std::pow(r.freqs_hz[m] / hz, 2);
        std::printf("tube at %.1f of its buckling pressure: (f/f0)^2 = %.4f, pressure that keeps its direction %.1f Hz against %.1f\n",
                    share, square, r.fixed_direction_hz[m], r.freqs_hz[m]);
        // A straight line in the load, because the shape stays the same.
        CHECK(square == doctest::Approx(1 - share).epsilon(0.02));
        CHECK((r.fixed_direction_hz[m] > r.freqs_hz[m]) == (share > 0));
    }
    const auto gone = under(1.02 * critical);
    CHECK_FALSE(gone.ok);
    CHECK(gone.error.find("buckles under this load") != std::string::npos);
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
    for (const auto& facet : end) add_pressure(c.points, facet.nodes, facet.mpa, c.forces);
    const auto r = chudware::sim::fea_buckling_solve(c.points, c.tets, 200000.0, 0.3, c.fixed, {c.forces, end}, 2, 10);
    INFO(r.error);
    REQUIRE(r.ok);
    CHECK_FALSE(r.pressure_turns);
    CHECK(r.load_factors[0] == doctest::Approx(kPi * kPi * 200000.0 * (10000.0 / 12.0) / (4.0 * 200.0 * 200.0) / 1000.0).epsilon(0.01));
}

TEST_CASE("buckling: the stated mesh error warns before the load is unsafe") {
    const auto solve = [](int around, int along) {
        const Tube t = tube(25, 1, 100, around, along);
        const auto r = chudware::sim::fea_buckling_solve(t.points, t.tets, 200000, 0.3, t.fixed, {t.forces, t.outside}, 1, 10);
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

TEST_CASE("buckling: yielding takes from the load well before the part yields as a whole") {
    using chudware::sim::buckling_with_yielding;
    // Even stress of 100 MPa: Johnson's parabola, y (1 - y / 4e).
    const std::vector<chudware::sim::StrainedPoint> even(3, {0.7, 100.0});
    CHECK(buckling_with_yielding(1.0, 200.0, even) == 1.0);
    CHECK(buckling_with_yielding(1.0000001, 200.0, even) == doctest::Approx(1.0).epsilon(1e-5));  // no step where the curve begins
    CHECK(buckling_with_yielding(2.0, 200.0, even) == doctest::Approx(1.5).epsilon(1e-5));
    CHECK(buckling_with_yielding(20.0, 200.0, even) == doctest::Approx(2.0 * (1.0 - 1.0 / 40.0)).epsilon(1e-4));
}

TEST_CASE("buckling: a peak of stress lowers the load by how much the shape bends the part there") {
    using chudware::sim::buckling_with_yielding;
    const double alone = buckling_with_yielding(2.0, 200.0, {{1.0, 100.0}});
    CHECK(buckling_with_yielding(2.0, 200.0, {{1.0, 100.0}, {0.0, 1000.0}}) == doctest::Approx(alone).epsilon(1e-5));
    // Metal that yields at once holds nothing up. The rest is as before, with less of the elastic load.
    CHECK(buckling_with_yielding(2.0, 200.0, {{0.9, 100.0}, {0.1, 1e6}}) ==
          doctest::Approx(buckling_with_yielding(1.8, 200.0, {{1.0, 100.0}})).epsilon(1e-4));
    // All of the bending at the peak: its stress decides, not the average.
    CHECK(buckling_with_yielding(2.0, 200.0, {{1.0, 200.0}, {0.0, 50.0}}) == doctest::Approx(1.0 * (1.0 - 1.0 / 8.0)).epsilon(1e-5));
}

namespace {
constexpr double kPostE = 70000.0, kPostNu = 0.3, kPostYield = 50.0;
// The elastic load of a post and the one at which it gives way when its metal softens.
std::array<double, 2> post_loads(const Column& c) {
    const auto r = chudware::sim::fea_buckling_solve(c.points, c.tets, kPostE, kPostNu, c.fixed, {c.forces, {}}, 1, 10);
    REQUIRE_MESSAGE(r.ok, r.error);
    const chudware::sim::SteadyLoad load{c.forces, {}};
    return {r.load_factors[0], chudware::sim::LoadedPart(c.points, c.tets, kPostE, kPostNu, c.fixed, load, r.reference_displacement, false, 10)
                                   .gives_way_at(kPostYield, r.load_factors[0])};
}
// The square post `c` made `times` as thick under `load_times` the load.
Column thicker(Column c, double times, double load_times) {
    for (std::size_t n = 0; n < c.points.size(); n += 3) c.points[n] *= times, c.points[n + 1] *= times;
    for (double& f : c.forces) f *= load_times;
    return c;
}
}  // namespace

TEST_CASE("buckling: a column whose metal softens gives way at Johnson's load") {
    // 10 x 10 x 200 mm under -100 N: 1 MPa. Three times as thick: a stocky one.
    for (const double times : {1.0, 2.0, 3.0}) {
        const Column c = thicker(column(true, -100.0), times, times * times);
        const auto [elastic, softened] = post_loads(c);
        const double johnson = elastic <= 0.5 * kPostYield ? elastic : kPostYield * (1.0 - kPostYield / (4.0 * elastic));
        std::printf("post %.0f mm thick: elastic %.2f MPa, softened %.2f, Johnson %.2f\n", 10 * times, elastic, softened, johnson);
        CHECK(softened == doctest::Approx(johnson).epsilon(0.01));
    }
}

TEST_CASE("a static study finds the buckling load that a buckling study finds, with both of its solvers") {
    using namespace chudware::sim;
    const auto compare = [](const char* name, const std::vector<double>& points, const std::vector<int>& tets, double E, double nu,
                            const std::vector<int>& fixed, const SteadyLoad& load, const std::vector<int>& rollers) {
        const auto right = fea_buckling_solve(points, tets, E, nu, fixed, load, 1, 10, 1e4, {}, rollers);
        REQUIRE_MESSAGE(right.ok, right.error);
        FeaMaterials two;  // the same material twice
        two.materials = {{E, nu, 250.0}, {E, nu, 250.0}};
        for (std::size_t e = 0; e < tets.size() / 10; ++e) two.elem_material.push_back(static_cast<int>(e % 2));
        const auto solve = [&](const FeaMaterials& materials) {
            auto r = fea_static_solve(points, tets, E, nu, 250.0, fixed, load.nodal_forces, 10, {}, {}, materials, rollers, &load);
            REQUIRE_MESSAGE(r.ok, r.error);
            REQUIRE(r.buckles_at.has_value());
            return r;
        };
        const auto first = solve({}), again = solve({}), mixed = solve(two);
        FeaStaticResult without_factor;
        {
            const FeaIterativeSolverScope iterative(500);
            without_factor = solve({});
        }
        CHECK(without_factor.solver == "CG(two-level)");
        std::printf("%s: buckling study %.5f, static %.5f, again %.5f, two materials %.5f, %s %.5f\n", name, right.load_factors[0], *first.buckles_at,
                    *again.buckles_at, *mixed.buckles_at, without_factor.solver.c_str(), *without_factor.buckles_at);
        for (const auto* r : std::array<const FeaStaticResult*, 4>{&first, &again, &mixed, &without_factor}) {
            CHECK(*r->buckles_at == doctest::Approx(right.load_factors[0]).epsilon(2e-3));
            CHECK(*r->buckles_at > right.load_factors[0] * (1.0 - 1e-5));
        }
    };
    const Column c = column(true, -1000.0);
    compare("column", c.points, c.tets, 200000.0, 0.3, c.fixed, {c.forces, {}}, {});
    std::vector<int> guided;
    for (int n = 0; n < static_cast<int>(c.points.size() / 3); ++n)
        if (c.points[3 * static_cast<std::size_t>(n) + 2] == 200.0) guided.push_back(3 * n), guided.push_back(3 * n + 1);
    compare("column with a guided end", c.points, c.tets, 200000.0, 0.3, c.fixed, {c.forces, {}}, guided);
    const Tube t = tube(25.0, 2.0, 400.0, 32, 40);
    compare("tube under outside pressure", t.points, t.tets, 200000.0, 0.3, t.fixed, {t.forces, t.outside}, {});

    const Column pulled = column(true, 1000.0);
    const SteadyLoad pull{pulled.forces, {}};
    const auto straight = fea_static_solve(pulled.points, pulled.tets, 200000.0, 0.3, 250.0, pulled.fixed, pull.nodal_forces, 10, {}, {}, {}, {}, &pull);
    REQUIRE(straight.buckles_at.has_value());
    CHECK(std::isinf(*straight.buckles_at));
}

TEST_CASE("buckling: a column under a load beside its axis moves as the secant formula says") {
    Column c = column(true, -100.0);
    const double offset = 2.0, length = 200.0, width = 10.0;
    double total = 0.0, moment = 0.0;
    for (std::size_t n = 0; n < c.points.size(); n += 3) {  // the same load, spread so that its middle lies `offset` beside the axis
        const double beside = c.points[n] - 0.5 * width;
        c.forces[n + 2] *= 1.0 + 12.0 * offset * beside / (width * width);
        total += c.forces[n + 2], moment += c.forces[n + 2] * beside;
    }
    REQUIRE(moment / total == doctest::Approx(offset).epsilon(1e-6));
    const chudware::sim::SteadyLoad load{c.forces, {}};
    const auto r = chudware::sim::fea_buckling_solve(c.points, c.tets, kPostE, kPostNu, c.fixed, load, 1, 10);
    REQUIRE_MESSAGE(r.ok, r.error);
    chudware::sim::LoadedPart part(c.points, c.tets, kPostE, kPostNu, c.fixed, load, r.reference_displacement, false, 10);
    const auto sideways = [&](const std::vector<double>& moved) {
        double sum = 0.0;
        int count = 0;
        for (std::size_t n = 0; n < moved.size(); n += 3)
            if (c.points[n + 2] == length) sum += moved[n], ++count;
        return std::abs(sum) / count;
    };
    for (const double share : {0.01, 0.25, 0.5, 0.8, 0.95}) {
        const auto moved = part.movement(share * r.load_factors[0]);
        REQUIRE(!moved.empty());
        const double at = share * r.load_factors[0] * sideways(moved), secant = offset * (1.0 / std::cos(0.5 * kPi * std::sqrt(share)) - 1.0);
        std::printf("at %.2f of the buckling load the top moves %.4f mm, by the secant formula %.4f\n", share, at, secant);
        CHECK(at == doctest::Approx(secant).epsilon(0.02));
    }
    CHECK(part.movement(1.01 * r.load_factors[0]).empty());
}

TEST_CASE("buckling: a tube that yields under outside pressure collapses at Johnson's load, and sooner when the pressure turns with the wall") {
    const double E = 200000, nu = 0.3, length = 400;
    const Tube t = tube(25, 2, length, 32, 40);
    const auto elastic = chudware::sim::fea_buckling_solve(t.points, t.tets, E, nu, t.fixed, {t.forces, t.outside}, 1, 10);
    REQUIRE_MESSAGE(elastic.ok, elastic.error);
    REQUIRE(elastic.pressure_turns);
    double stress = 0.0;  // the average half way along the tube, away from the clamps
    int count = 0;
    for (std::size_t n = 0; n < elastic.reference_von_mises.size(); ++n)
        if (std::abs(t.points[3 * n + 2] - 0.5 * length) < 1.0) stress += elastic.reference_von_mises[n], ++count;
    REQUIRE(count > 0);
    stress /= count;
    const double yields = 1.2 * elastic.load_factors[0] * stress;  // so that yielding takes a fifth of the load
    const auto softened = [&](bool turns) {
        const chudware::sim::SteadyLoad load{t.forces, t.outside};
        return chudware::sim::LoadedPart(t.points, t.tets, E, nu, t.fixed, load, elastic.reference_displacement, turns, 10)
            .gives_way_at(yields, 2.0 * elastic.load_factors[0]);
    };
    const double turning = softened(true), keeping = softened(false), johnson = elastic.load_factors[0] * 1.2 * (1.0 - 1.2 / 4.0);
    std::printf("tube that yields: elastic %.3f MPa, Johnson %.3f, softened %.3f, pressure that keeps its direction %.3f\n", elastic.load_factors[0], johnson, turning,
                keeping);
    CHECK(turning == doctest::Approx(johnson).epsilon(0.03));
    CHECK(turning < 0.97 * keeping);
}

TEST_CASE("buckling: a stocky post that yields is found beside a slender one that buckles first") {
    const Column slender = thicker(column(true, -100.0), 1.0, 2.0);
    Column both = slender, stocky = thicker(column(true, -100.0), 3.0, 9.0 * 10.0);
    const auto first = post_loads(slender), second = post_loads(stocky);
    REQUIRE(first[0] < second[0]);        // the slender one buckles first
    REQUIRE(second[1] < 0.5 * first[1]);  // the other one gives way first
    const int moved = static_cast<int>(both.points.size() / 3);
    for (std::size_t n = 0; n < stocky.points.size(); n += 3) stocky.points[n] += 100.0;
    both.points.insert(both.points.end(), stocky.points.begin(), stocky.points.end());
    both.forces.insert(both.forces.end(), stocky.forces.begin(), stocky.forces.end());
    for (int n : stocky.tets) both.tets.push_back(n + moved);
    for (int n : stocky.fixed) both.fixed.push_back(n + moved);
    const auto together = post_loads(both);
    std::printf("slender %.3f -> %.3f, stocky %.3f -> %.3f, both %.3f -> %.3f\n", first[0], first[1], second[0], second[1], together[0], together[1]);
    CHECK(together[0] == doctest::Approx(first[0]).epsilon(1e-6));
    CHECK(together[1] == doctest::Approx(second[1]).epsilon(0.01));
    // The one shape that was found bends nothing where the metal yields.
    const auto r = chudware::sim::fea_buckling_solve(both.points, both.tets, kPostE, kPostNu, both.fixed, {both.forces, {}}, 1, 10);
    REQUIRE(r.ok);
    CHECK(chudware::sim::buckling_with_yielding(r.load_factors[0], kPostYield,
                                                chudware::sim::strained_points(both.points, both.tets, 10, kPostE, kPostNu, r.reference_displacement, {},
                                                                               r.mode_shapes.data())) > 2.0 * together[1]);
}

TEST_CASE("buckling: a thin tube with crowded shapes gives the same ones alone, in a wider search, and in one that starts from an earlier answer") {
    // Pressed along its axis, with its free rim kept round, it has dozens of shapes within a few percent of the same load.
    const double length = 30;
    Tube t = tube(50, 0.4, length, 72, 9);
    std::vector<double> forces(t.points.size(), 0.0);
    std::vector<int> guided;
    for (int n = 0; n < static_cast<int>(t.points.size() / 3); ++n)
        if (t.points[3 * n + 2] == length) guided.push_back(3 * n), guided.push_back(3 * n + 1), forces[3 * n + 2] = -1.0;
    t.fixed.erase(std::remove_if(t.fixed.begin(), t.fixed.end(), [&](int n) { return t.points[3 * n + 2] == length; }), t.fixed.end());
    const auto solve = [&](int modes, const chudware::sim::FeaBucklingResult* earlier) {
        return chudware::sim::fea_buckling_solve(t.points, t.tets, 70000, 0.3, t.fixed, {forces, {}}, modes, 10, 1e4, {}, guided, {}, earlier);
    };
    const auto first = solve(1, nullptr), wide = solve(8, nullptr), next = solve(8, &first);
    for (const auto* r : {&first, &wide, &next}) REQUIRE_MESSAGE(r->ok, r->error);
    REQUIRE(wide.n_modes == 8);
    REQUIRE(next.n_modes == 8);
    std::printf("8 shapes of a thin tube from %.5f to %.5f, crowded %d\n", wide.load_factors.front(), wide.load_factors.back(), first.crowded);
    CHECK(first.crowded);
    CHECK(first.load_factors[0] == doctest::Approx(wide.load_factors[0]).epsilon(1e-6));
    for (int m = 0; m < 8; ++m) CHECK(next.load_factors[m] == doctest::Approx(wide.load_factors[m]).epsilon(1e-6));
    CHECK(next.pressure_turns == wide.pressure_turns);
    CHECK(next.reference_displacement == first.reference_displacement);
}

TEST_CASE("buckling: a thin round wall gets the lowest share that tests gave, a tube that bends as a whole does not") {
    const double E = 200000, nu = 0.3;
    const auto walls = [&](const Tube& t, const std::vector<double>& forces, const std::vector<chudware::sim::FeaPressureFacet>& pressure,
                           double expected, double within, const std::vector<int>& guided = {}) {
        const auto r = chudware::sim::fea_buckling_solve(t.points, t.tets, E, nu, t.fixed, {forces, pressure}, 2, 10, 1e4, {}, guided);
        REQUIRE_MESSAGE(r.ok, r.error);
        CHECK(r.load_factors[0] == doctest::Approx(expected).epsilon(within));
        const chudware::sim::CurvedWalls of(t.points, t.tets, 10, nu, r.reference_displacement, {}, E);
        const auto wall = of.dented_by(r.mode_shapes.data());
        // No shape can get less than what the walls alone say, and that is found without a shape.
        CHECK(of.least_factor() < 0.9);
        if (wall) CHECK(of.least_factor() <= wall->factor + 0.01);
        return wall;
    };
    // 1 MPa on the end, which loses its hold.
    const auto pressed = [&](Tube& t, double R, double wall, double length) {
        std::vector<double> forces(t.points.size(), 0.0);
        std::vector<int> end;
        for (int n = 0; n < static_cast<int>(t.points.size() / 3); ++n)
            if (t.points[3 * n + 2] == length) end.push_back(n);
        // In step with the area that belongs to each node: ends of a wall that is thin against its radius press evenly enough.
        for (const int n : end) forces[3 * n + 2] = -2 * kPi * R * wall / static_cast<double>(end.size());
        t.fixed.erase(std::remove_if(t.fixed.begin(), t.fixed.end(), [&](int n) { return t.points[3 * n + 2] == length; }), t.fixed.end());
        return forces;
    };
    {
        Tube t = tube(50, 0.5, 50, 72, 14);
        const auto forces = pressed(t, 50, 0.5, 50);
        std::vector<int> guided;  // a free end would buckle at half the load, so it stays round
        for (int n = 0; n < static_cast<int>(t.points.size() / 3); ++n)
            if (forces[3 * n + 2] != 0.0) guided.insert(guided.end(), {3 * n, 3 * n + 1});
        const auto wall = walls(t, forces, {}, 0.605 * E * 0.5 / 50, 0.12, guided);
        REQUIRE(wall);
        CHECK(wall->rule == "compression, NASA SP-8007");
        CHECK(wall->radius_mm == doctest::Approx(50).epsilon(0.03));
        CHECK(wall->thickness_mm == doctest::Approx(0.5).epsilon(0.01));
        CHECK(wall->factor == doctest::Approx(0.581).epsilon(0.01));
    }
    {
        const Tube t = tube(25, 2, 800, 32, 40);
        const auto wall = walls(t, t.forces, t.outside, von_mises(25, 2, 800, E, nu, 1.0), 0.05);
        REQUIRE(wall);
        CHECK(wall->rule == "outside pressure, oval, NASA SP-8007");
        CHECK(wall->factor == 0.90);
    }
    {
        const double R = 25, length = 1500;  // free at its far end
        Tube t = tube(R, 1, length, 20, 60);
        const double inertia = kPi * R * R * R, area = 2 * kPi * R;
        CHECK_FALSE(walls(t, pressed(t, R, 1, length), {}, kPi * kPi * E * inertia / (4 * length * length * area), 0.03));
    }
}

TEST_CASE("buckling: flat and thick walls have no share to lose") {
    const auto least = [](const Tube& t) {
        const std::vector<double> still(t.points.size(), 0.0);
        return chudware::sim::CurvedWalls(t.points, t.tets, 10, 0.3, still, {}, 200000).least_factor();
    };
    CHECK(least(tube(25, 5, 100, 32, 10)) == 1.0);   // five walls to the radius
    CHECK(least(tube(25, 1, 100, 32, 10)) == doctest::Approx(0.67));  // 25: twisting is the worst for it, also beside a rim
    CHECK(least(tube(50, 0.5, 50, 72, 14)) == doctest::Approx(0.581).epsilon(0.01));
    Tube ball = tube(50, 0.5, 80, 72, 14);  // its height wound over a ball, 46 degrees up and down
    for (std::size_t n = 0; n < ball.points.size(); n += 3) {
        const double x = ball.points[n], y = ball.points[n + 1], up = (ball.points[n + 2] - 40) / 50, r = std::hypot(x, y);
        ball.points[n] = x * std::cos(up), ball.points[n + 1] = y * std::cos(up), ball.points[n + 2] = r * std::sin(up);
    }
    CHECK(least(ball) == doctest::Approx(0.145).epsilon(0.01));  // a dome, NASA SP-8032
    const std::vector<double> box{0, 0, 0, 10, 0, 0, 0, 10, 0, 0, 0, 0.1}, still(12, 0.0);
    CHECK(chudware::sim::CurvedWalls(box, {0, 1, 2, 3}, 4, 0.3, still, {}, 200000).least_factor() == 1.0);
}

// A strip 200 mm long and 1 mm thick between two walls, under an even load. Von Karman's equation for it has an exact solution: a beam
// under the load and the pull S that the longer way along the strip asks for.
TEST_CASE("a static study says how far a sheet really sags, with both of its solvers") {
    using namespace chudware::sim;
    Column c = column(true, 0.0);
    const int nodes = static_cast<int>(c.points.size() / 3);
    std::vector<int> walls, sides;  // no strain across the strip
    std::vector<double> share(static_cast<std::size_t>(nodes), 0.0);
    for (int n = 0; n < nodes; ++n) {
        double* p = &c.points[3 * static_cast<std::size_t>(n)];
        p[0] *= 0.1;
        if (p[2] == 0.0 || p[2] == 200.0) walls.push_back(n);
        else if (p[1] == 0.0 || p[1] == 10.0) sides.push_back(3 * n + 1);
    }
    const double each = 1.0 / static_cast<double>(c.tets.size() / 10);  // the elements are all alike
    for (std::size_t i = 0; i < c.tets.size(); ++i) share[static_cast<std::size_t>(c.tets[i])] += each * (i % 10 < 4 ? -0.05 : 0.2);
    const auto sag = [&](double mpa, const FeaMaterials& materials) {
        SteadyLoad load{std::vector<double>(c.points.size(), 0.0), {}};
        for (int n = 0; n < nodes; ++n) load.nodal_forces[3 * static_cast<std::size_t>(n)] = mpa * 2000.0 * share[static_cast<std::size_t>(n)];
        auto r = fea_static_solve(c.points, c.tets, 200000.0, 0.3, 250.0, walls, load.nodal_forces, 10, {}, {}, materials, sides, &load);
        REQUIRE_MESSAGE(r.ok, r.error);
        REQUIRE(r.large.has_value());
        return r;
    };
    FeaMaterials two;  // the same material twice
    two.materials = {{200000.0, 0.3, 250.0}, {200000.0, 0.3, 250.0}};
    for (std::size_t e = 0; e < c.tets.size() / 10; ++e) two.elem_material.push_back(static_cast<int>(e % 2));
    struct Exact { double mpa, linear_mm, mm, pull_n; };
    for (const Exact& exact : {Exact{0.00625, 1.42188, 0.89685, 107.929}, Exact{0.05, 11.375, 2.32226, 738.696}}) {
        std::vector<FeaStaticResult> results{sag(exact.mpa, {}), sag(exact.mpa, {}), sag(exact.mpa, two)};
        {
            const FeaIterativeSolverScope iterative(500);
            results.push_back(sag(exact.mpa, {}));
        }
        CHECK(results.back().solver == "CG(two-level)");
        for (const FeaStaticResult& r : results) {
            double pull = 0.0;
            for (const int n : walls)
                if (c.points[3 * static_cast<std::size_t>(n) + 2] == 0.0) pull -= r.large->held_force_n[3 * static_cast<std::size_t>(n) + 2];
            std::printf("strip under %g MPa, %s: %.4f mm, really %.4f (exact %.4f), pull %.2f N (exact %.2f)\n", exact.mpa, r.solver.c_str(), r.max_disp_mm,
                        r.large->share * r.max_disp_mm, exact.mm, pull, exact.pull_n);
            CHECK(r.max_disp_mm == doctest::Approx(exact.linear_mm).epsilon(0.01));
            CHECK(r.large->share * r.max_disp_mm == doctest::Approx(exact.mm).epsilon(0.02));
            CHECK(pull == doctest::Approx(exact.pull_n).epsilon(0.03));
            CHECK(r.large->share == doctest::Approx(results[0].large->share).epsilon(1e-4));
        }
    }
    // A small load needs no second solve and changes nothing.
    const FeaStaticResult little = sag(1e-6, {});
    CHECK(little.large->share == 1.0);
    CHECK(little.large->held_force_n.empty());
}

// Code verification of the FEA kernels against exact solutions of the PDEs.
//
// Method and theory: docs/simulation/SOLVER_VERIFICATION.md. In short, finite element
// theory predicts the RATE at which the error of a correct implementation shrinks
// under refinement: O(h^(k+1)) in displacement (L2) and O(h^k) in strain energy for
// elements of degree k. A wrong coefficient, a swapped node, a missing Jacobian or an
// inconsistent load destroys that rate, so matching it is far stronger evidence than
// agreeing with a handbook number inside a few percent.
//
// Independence: shape functions, quadrature, load vectors and error norms below are
// written here and share no code with core/sim. The exact fields are hand derivations.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <utility>
#include <vector>

#include <Eigen/Dense>

#include "sim/fea_buckling.h"
#include "sim/fea_contact.h"
#include "sim/fea_modal.h"
#include "sim/fea_static.h"
#include "sim/fea_thermal.h"

using namespace chudware::sim;
using Eigen::Matrix3d;
using Eigen::Vector3d;

namespace {

constexpr double kPi = 3.14159265358979323846;
using Map3 = std::function<Vector3d(const Vector3d&)>;

// ── Meshes ───────────────────────────────────────────────────────────────────
struct Mesh {
    int npe = 4;
    std::vector<double> points;
    std::vector<int> elems;
    std::vector<Vector3d> ref;  // position in the unit cube, for face selection
    int nodes() const { return static_cast<int>(points.size() / 3); }
    int count() const { return static_cast<int>(elems.size()) / npe; }
    Vector3d p(int i) const { return {points[3 * i], points[3 * i + 1], points[3 * i + 2]}; }
    std::vector<int> on(int axis, double value) const {
        std::vector<int> out;
        for (int i = 0; i < nodes(); ++i)
            if (std::abs(ref[i][axis] - value) < 1e-12) out.push_back(i);
        return out;
    }
    std::vector<int> boundary() const {
        std::vector<int> out;
        for (int i = 0; i < nodes(); ++i)
            for (int a = 0; a < 3; ++a)
                if (std::abs(ref[i][a]) < 1e-12 || std::abs(ref[i][a] - 1.0) < 1e-12) {
                    out.push_back(i);
                    break;
                }
        return out;
    }
};

// Structured nx*ny*nz grid of the unit cube pushed through `map`. tet10 mid-edge nodes
// are mapped too, so a nonlinear map gives genuinely curved elements.
Mesh make_mesh(int npe, int nx, int ny, int nz, const Map3& map) {
    Mesh m;
    m.npe = npe;
    auto add = [&](const Vector3d& r) {
        const Vector3d x = map(r);
        m.ref.push_back(r);
        m.points.insert(m.points.end(), {x[0], x[1], x[2]});
        return m.nodes() - 1;
    };
    auto id = [&](int i, int j, int k) { return (k * (ny + 1) + j) * (nx + 1) + i; };
    for (int k = 0; k <= nz; ++k)
        for (int j = 0; j <= ny; ++j)
            for (int i = 0; i <= nx; ++i)
                add({double(i) / nx, double(j) / ny, double(k) / nz});
    static const int TET[6][4] = {{0, 1, 2, 6}, {0, 2, 3, 6}, {0, 3, 7, 6},
                                  {0, 7, 4, 6}, {0, 4, 5, 6}, {0, 5, 1, 6}};
    static const int EDGE[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
    std::map<std::pair<int, int>, int> mids;
    for (int k = 0; k < nz; ++k)
        for (int j = 0; j < ny; ++j)
            for (int i = 0; i < nx; ++i) {
                const int c[8] = {id(i, j, k),         id(i + 1, j, k),
                                  id(i + 1, j + 1, k), id(i, j + 1, k),
                                  id(i, j, k + 1),     id(i + 1, j, k + 1),
                                  id(i + 1, j + 1, k + 1), id(i, j + 1, k + 1)};
                if (npe == 8) {
                    m.elems.insert(m.elems.end(), c, c + 8);
                    continue;
                }
                for (const auto& t : TET) {
                    for (int v : t) m.elems.push_back(c[v]);
                    if (npe == 4) continue;
                    for (const auto& e : EDGE) {
                        const int a = c[t[e[0]]], b = c[t[e[1]]];
                        const auto key = std::minmax(a, b);
                        auto it = mids.find(key);
                        if (it == mids.end())
                            it = mids.emplace(key, add(0.5 * (m.ref[a] + m.ref[b]))).first;
                        m.elems.push_back(it->second);
                    }
                }
            }
    return m;
}

Vector3d identity(const Vector3d& r) { return r; }
// Smooth interior distortion that keeps the cube's faces, so the exact domain is
// preserved while every element is irregular (and every tet10 edge is curved).
Vector3d warp(const Vector3d& r) {
    const double sx = std::sin(kPi * r[0]), sy = std::sin(kPi * r[1]), sz = std::sin(kPi * r[2]);
    const double cx = std::cos(kPi * r[0]), cy = std::cos(kPi * r[1]), cz = std::cos(kPi * r[2]);
    return r + sx * sy * sz * Vector3d(0.06 + 0.05 * cy, -0.05 + 0.05 * cz, 0.04 + 0.05 * cx);
}
// Moves every point in ONE direction, for which even the 4-point tet10 rule is exact.
Vector3d bulge(const Vector3d& r) {
    const double b = std::sin(kPi * r[0]) * std::sin(kPi * r[1]) * std::sin(kPi * r[2]);
    return r + b * Vector3d(0.06, -0.05, 0.04);
}

// ── Independent shape functions and quadrature ───────────────────────────────
struct Shape { Eigen::VectorXd N; Eigen::MatrixXd dN; };  // dN: npe x 3, natural

Shape shape(int npe, const Vector3d& q) {
    Shape s{Eigen::VectorXd(npe), Eigen::MatrixXd(npe, 3)};
    if (npe == 8) {
        static const int C[8][3] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0},
                                    {0, 0, 1}, {1, 0, 1}, {1, 1, 1}, {0, 1, 1}};
        for (int n = 0; n < 8; ++n) {
            double f[3], d[3];
            for (int a = 0; a < 3; ++a) {
                f[a] = C[n][a] ? q[a] : 1.0 - q[a];
                d[a] = C[n][a] ? 1.0 : -1.0;
            }
            s.N[n] = f[0] * f[1] * f[2];
            s.dN.row(n) << d[0] * f[1] * f[2], f[0] * d[1] * f[2], f[0] * f[1] * d[2];
        }
        return s;
    }
    const double L[4] = {1 - q.sum(), q[0], q[1], q[2]};
    const Eigen::RowVector3d G[4] = {{-1, -1, -1}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    if (npe == 4) {
        for (int n = 0; n < 4; ++n) { s.N[n] = L[n]; s.dN.row(n) = G[n]; }
        return s;
    }
    static const int E[6][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}};
    for (int n = 0; n < 4; ++n) {
        s.N[n] = 2 * L[n] * L[n] - L[n];
        s.dN.row(n) = (4 * L[n] - 1) * G[n];
    }
    for (int e = 0; e < 6; ++e) {
        const int a = E[e][0], b = E[e][1];
        s.N[4 + e] = 4 * L[a] * L[b];
        s.dN.row(4 + e) = 4 * (L[a] * G[b] + L[b] * G[a]);
    }
    return s;
}

// 5-point Gauss-Legendre on [0,1] (degree 9), written from its closed form.
const std::array<std::pair<double, double>, 5>& gauss5() {
    static const auto rule = [] {
        const double a = std::sqrt(5 - 2 * std::sqrt(10.0 / 7)) / 3;
        const double b = std::sqrt(5 + 2 * std::sqrt(10.0 / 7)) / 3;
        const double wa = (322 + 13 * std::sqrt(70.0)) / 900;
        const double wb = (322 - 13 * std::sqrt(70.0)) / 900;
        std::array<std::pair<double, double>, 5> r{{{-b, wb}, {-a, wa}, {0, 128.0 / 225},
                                                    {a, wa}, {b, wb}}};
        for (auto& p : r) p = {(p.first + 1) / 2, p.second / 2};
        return r;
    }();
    return rule;
}

struct QP { Vector3d q; double w; };
const std::vector<QP>& volume_rule(bool hex) {
    static const auto build = [](bool h) {
        std::vector<QP> out;
        for (auto [u, wu] : gauss5())
            for (auto [v, wv] : gauss5())
                for (auto [t, wt] : gauss5()) {
                    if (h) out.push_back({{u, v, t}, wu * wv * wt});
                    else  // Duffy collapse of the cube onto the tetrahedron
                        out.push_back({{u, (1 - u) * v, (1 - u) * (1 - v) * t},
                                       wu * wv * wt * (1 - u) * (1 - u) * (1 - v)});
                }
        return out;
    };
    static const auto tet = build(false), hexa = build(true);
    return hex ? hexa : tet;
}

struct Point { Vector3d x; Eigen::VectorXd N; Eigen::MatrixXd dN; double dV; };

template <class F>
void integrate(const Mesh& m, F&& f) {
    const auto& rule = volume_rule(m.npe == 8);
    std::vector<Shape> sh;
    for (const auto& q : rule) sh.push_back(shape(m.npe, q.q));
    for (int e = 0; e < m.count(); ++e) {
        const int* el = &m.elems[e * m.npe];
        Eigen::MatrixXd X(3, m.npe);
        for (int n = 0; n < m.npe; ++n) X.col(n) = m.p(el[n]);
        for (std::size_t g = 0; g < rule.size(); ++g) {
            const Matrix3d J = X * sh[g].dN;
            const double det = J.determinant();
            if (!(det > 0.0)) FAIL("test mesh is folded");
            f(el, Point{X * sh[g].N, sh[g].N, sh[g].dN * J.inverse(), det * rule[g].w});
        }
    }
}

// Exact elastic field: displacement, its gradient (row = component), body force.
struct Field {
    std::function<Vector3d(const Vector3d&)> u;
    std::function<Matrix3d(const Vector3d&)> grad;
    std::function<Vector3d(const Vector3d&)> body;
};

struct Material { double E, nu; double lam() const { return E * nu / ((1 + nu) * (1 - 2 * nu)); }
                  double mu() const { return E / (2 * (1 + nu)); } };

Matrix3d stress(const Material& c, const Matrix3d& g) {
    const Matrix3d e = 0.5 * (g + g.transpose());
    return c.lam() * e.trace() * Matrix3d::Identity() + 2 * c.mu() * e;
}
double contract(const Matrix3d& a, const Matrix3d& b) { return a.cwiseProduct(b).sum(); }

std::vector<double> body_load(const Mesh& m, const Field& f) {
    std::vector<double> F(m.points.size(), 0.0);
    integrate(m, [&](const int* el, const Point& p) {
        const Vector3d b = f.body(p.x);
        for (int n = 0; n < m.npe; ++n)
            for (int a = 0; a < 3; ++a) F[3 * el[n] + a] += p.N[n] * b[a] * p.dV;
    });
    return F;
}

// Adds the consistent load of traction(x, outward normal) on the faces lying in the
// reference plane ref[axis] == value.
void add_traction(const Mesh& m, int axis, double value,
                  const std::function<Vector3d(const Vector3d&, const Vector3d&)>& traction,
                  std::vector<double>& F) {
    static const int TF[4][3] = {{0, 1, 2}, {0, 1, 3}, {1, 2, 3}, {0, 2, 3}};
    static const int HF[6][4] = {{0, 1, 2, 3}, {4, 5, 6, 7}, {0, 1, 5, 4},
                                 {1, 2, 6, 5}, {2, 3, 7, 6}, {3, 0, 4, 7}};
    const bool hex = m.npe == 8;
    const Vector3d nat_hex[8] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0},
                                 {0, 0, 1}, {1, 0, 1}, {1, 1, 1}, {0, 1, 1}};
    const Vector3d nat_tet[4] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    for (int e = 0; e < m.count(); ++e) {
        const int* el = &m.elems[e * m.npe];
        Eigen::MatrixXd X(3, m.npe);
        for (int n = 0; n < m.npe; ++n) X.col(n) = m.p(el[n]);
        for (int f = 0; f < (hex ? 6 : 4); ++f) {
            const int* c = hex ? HF[f] : TF[f];
            const int k = hex ? 4 : 3;
            bool on = true;
            for (int i = 0; i < k; ++i) on &= std::abs(m.ref[el[c[i]]][axis] - value) < 1e-12;
            if (!on) continue;
            const Vector3d* nat = hex ? nat_hex : nat_tet;
            const Vector3d o = nat[c[0]], a = nat[c[1]] - o, b = nat[c[k - 1]] - o;
            for (auto [u, wu] : gauss5())
                for (auto [v, wv] : gauss5()) {
                    const double s = hex ? v : (1 - u) * v, w = wu * wv * (hex ? 1 : 1 - u);
                    const Shape sh = shape(m.npe, o + u * a + s * b);
                    const Matrix3d J = X * sh.dN;
                    Vector3d n = (J * a).cross(J * b);
                    const Vector3d x = X * sh.N;
                    if (n.dot(x - X.rowwise().mean()) < 0) n = -n;
                    const Vector3d t = traction(x, n.normalized()) * n.norm() * w;
                    for (int i = 0; i < m.npe; ++i)
                        for (int d = 0; d < 3; ++d) F[3 * el[i] + d] += sh.N[i] * t[d];
                }
        }
    }
}

struct Norms { double l2, energy, exact_energy; };  // relative L2, relative energy
Norms errors(const Mesh& m, const Material& c, const Field& f, const std::vector<double>& u) {
    double e0 = 0, n0 = 0, e1 = 0, n1 = 0;
    integrate(m, [&](const int* el, const Point& p) {
        Vector3d uh = Vector3d::Zero();
        Matrix3d gh = Matrix3d::Zero();
        for (int n = 0; n < m.npe; ++n) {
            const Vector3d un(u[3 * el[n]], u[3 * el[n] + 1], u[3 * el[n] + 2]);
            uh += p.N[n] * un;
            gh += un * p.dN.row(n);
        }
        const Vector3d ue = f.u(p.x);
        const Matrix3d ge = f.grad(p.x), d = gh - ge;
        e0 += (uh - ue).squaredNorm() * p.dV;
        n0 += ue.squaredNorm() * p.dV;
        e1 += contract(stress(c, d), d) * p.dV;
        n1 += contract(stress(c, ge), ge) * p.dV;
    });
    return {std::sqrt(e0 / n0), std::sqrt(e1 / n1), n1};
}

double order(double coarse, double fine, double ratio = 2.0) {
    return std::log(coarse / fine) / std::log(ratio);
}
const char* name(int npe) { return npe == 4 ? "tet4" : npe == 10 ? "tet10" : "hex8"; }

// u = a sin(pi x) sin(pi y) sin(pi z), zero on the cube's surface.
// body = -div sigma = 3 pi^2 mu a phi - (lam + mu) Hess(phi) a.
Field sine_field(const Material& c) {
    const Vector3d a(1.0, -0.7, 0.4);
    auto phi = [](const Vector3d& x) {
        return std::sin(kPi * x[0]) * std::sin(kPi * x[1]) * std::sin(kPi * x[2]);
    };
    auto dphi = [](const Vector3d& x) {
        Vector3d g;
        for (int i = 0; i < 3; ++i) {
            g[i] = kPi;
            for (int j = 0; j < 3; ++j) g[i] *= i == j ? std::cos(kPi * x[j]) : std::sin(kPi * x[j]);
        }
        return g;
    };
    auto hess = [phi](const Vector3d& x) {
        Matrix3d H = -kPi * kPi * phi(x) * Matrix3d::Identity();
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                if (i != j) {
                    H(i, j) = kPi * kPi;
                    for (int k = 0; k < 3; ++k)
                        H(i, j) *= (k == i || k == j) ? std::cos(kPi * x[k]) : std::sin(kPi * x[k]);
                }
        return H;
    };
    return {[=](const Vector3d& x) -> Vector3d { return a * phi(x); },
            [=](const Vector3d& x) -> Matrix3d { return a * dphi(x).transpose(); },
            [=](const Vector3d& x) -> Vector3d {
                return 3 * kPi * kPi * c.mu() * phi(x) * a - (c.lam() + c.mu()) * (hess(x) * a);
            }};
}

// Divergence-free: u = (d psi/dy, -d psi/dx, 0), psi = s(x)s(y)s(z), s = sin^2(pi t).
// The volumetric term vanishes exactly, so the exact solution and the load do not
// depend on lambda and any growth of the error as nu -> 1/2 is volumetric locking.
Field isochoric_field(const Material& c) {
    auto d = [](int k, double t) {
        switch (k) {
            case 0: return std::sin(kPi * t) * std::sin(kPi * t);
            case 1: return kPi * std::sin(2 * kPi * t);
            case 2: return 2 * kPi * kPi * std::cos(2 * kPi * t);
            default: return -4 * kPi * kPi * kPi * std::sin(2 * kPi * t);
        }
    };
    auto D = [d](const Vector3d& x, int i, int j, int k) {
        return d(i, x[0]) * d(j, x[1]) * d(k, x[2]);
    };
    return {[=](const Vector3d& x) { return Vector3d(D(x, 0, 1, 0), -D(x, 1, 0, 0), 0); },
            [=](const Vector3d& x) {
                Matrix3d g;
                g << D(x, 1, 1, 0), D(x, 0, 2, 0), D(x, 0, 1, 1),
                    -D(x, 2, 0, 0), -D(x, 1, 1, 0), -D(x, 1, 0, 1), 0, 0, 0;
                return g;
            },
            [=](const Vector3d& x) {
                return Vector3d(-c.mu() * (D(x, 2, 1, 0) + D(x, 0, 3, 0) + D(x, 0, 1, 2)),
                                c.mu() * (D(x, 3, 0, 0) + D(x, 1, 2, 0) + D(x, 1, 0, 2)), 0);
            }};
}

FeaStaticResult solve(const Mesh& m, const Material& c, const std::vector<int>& fixed,
                      const std::vector<double>& F, const std::vector<int>& rollers = {}) {
    auto r = fea_static_solve(m.points, m.elems, c.E, c.nu, 1e6, fixed, F, m.npe, {}, {}, {}, rollers);
    REQUIRE_MESSAGE(r.ok, r.error);
    return r;
}

int nearest(const Mesh& m, const Vector3d& x) {
    int best = 0;
    for (int i = 1; i < m.nodes(); ++i)
        if ((m.p(i) - x).squaredNorm() < (m.p(best) - x).squaredNorm()) best = i;
    return best;
}

}  // namespace

// ── Linear elasticity ────────────────────────────────────────────────────────

// Irons' patch test, which is necessary for convergence. u = x_i * v is clamped on
// x_i = 0; the three choices of i together exercise all six strain components.
TEST_CASE("elasticity: distorted patches reproduce every constant strain exactly") {
    const Material c{210000.0, 0.3};
    const Vector3d v(1e-3, -7e-4, 5e-4);
    for (int npe : {4, 10, 8})
        for (int axis = 0; axis < 3; ++axis) {
            const Mesh m = make_mesh(npe, 3, 3, 3, npe == 10 ? Map3(bulge) : Map3(warp));
            Matrix3d g = Matrix3d::Zero();
            g.col(axis) = v;
            const Matrix3d s = stress(c, g);
            std::vector<double> F(m.points.size(), 0.0);
            for (int a = 0; a < 3; ++a)
                for (double side : {0.0, 1.0})
                    if (a != axis || side == 1.0)
                        add_traction(m, a, side, [&](const Vector3d&, const Vector3d& n) -> Vector3d {
                            return s * n; }, F);
            const auto r = solve(m, c, m.on(axis, 0.0), F);
            double du = 0, ds = 0;
            for (int i = 0; i < m.nodes(); ++i) {
                const Vector3d e = v * m.p(i)[axis];
                for (int k = 0; k < 3; ++k) du = std::max(du, std::abs(r.displacement[3 * i + k] - e[k]));
                for (auto [got, want] : {std::pair{r.stress_xx[i], s(0, 0)}, {r.stress_yy[i], s(1, 1)},
                                         {r.stress_zz[i], s(2, 2)}, {r.stress_xy[i], s(0, 1)},
                                         {r.stress_yz[i], s(1, 2)}, {r.stress_xz[i], s(0, 2)}})
                    ds = std::max(ds, std::abs(got - want));
            }
            CAPTURE(name(npe)); CAPTURE(axis);
            CHECK(du / v.norm() < 1e-10);
            CHECK(ds / s.norm() < 1e-9);
        }
}

// On generally curved tet10 elements the stiffness integrand is a cubic and the 4-point rule
// is exact only to degree 2, so a constant strain is NOT reproduced exactly. The remainder
// must vanish at least as fast as the element's own error, h^2 in strain energy.
TEST_CASE("elasticity: curved tet10 patch error vanishes at the element's order") {
    const Material c{210000.0, 0.3};
    Matrix3d g;
    g << 1, -0.7, 0.5, 0.3, -0.4, 0.8, -0.2, 0.6, 0.9;
    Field f;
    f.u = [=](const Vector3d& x) -> Vector3d { return g * x; };
    f.grad = [=](const Vector3d&) -> Matrix3d { return g; };
    std::vector<double> e;
    for (int n : {3, 6, 12}) {
        const Mesh m = make_mesh(10, n, n, n, warp);
        std::vector<double> F(m.points.size(), 0.0);
        for (int a = 0; a < 3; ++a)
            for (double side : {0.0, 1.0})
                add_traction(m, a, side, [&](const Vector3d&, const Vector3d& nrm) -> Vector3d {
                    return stress(c, g) * nrm; }, F);
        // Statically determinate 3-2-1 support, then compare strain only (rigid motion is free).
        const int o = nearest(m, {0, 0, 0}), x = nearest(m, {1, 0, 0}), y = nearest(m, {0, 1, 0});
        const auto r = solve(m, c, {o}, F, {3 * x + 1, 3 * x + 2, 3 * y + 2});
        e.push_back(errors(m, c, f, r.displacement).energy);
    }
    std::printf("[order] curved tet10 patch energy error %.3e %.3e %.3e p=%.2f\n", e[0], e[1], e[2],
                order(e[1], e[2]));
    CHECK(order(e[1], e[2]) > 1.8);
    CHECK(e[2] < 1e-3);
}

// P2-exactness: a full quadratic field with its body force and boundary tractions.
TEST_CASE("elasticity: tet10 reproduces a quadratic field exactly on affine elements") {
    const Material c{70000.0, 0.33};
    Matrix3d A;
    A << 2e-3, -1e-3, 5e-4, 7e-4, 1e-3, -6e-4, -4e-4, 8e-4, 1.5e-3;
    // u = x (A X): zero on x = 0.  grad = (A X) e_x^T + x A.
    Field f;
    f.u = [=](const Vector3d& x) -> Vector3d { return x[0] * (A * x); };
    f.grad = [=](const Vector3d& x) -> Matrix3d {
        Matrix3d g = x[0] * A;
        g.col(0) += A * x;
        return g;
    };
    // lap(u) = 2 A.col(0); div u = (A X)_x + x tr A, grad div = A.row(0)^T + tr(A) e_x.
    f.body = [=](const Vector3d&) -> Vector3d {
        return -(c.mu() * 2 * A.col(0) +
                 (c.lam() + c.mu()) * (A.row(0).transpose() + A.trace() * Vector3d::UnitX()));
    };
    Matrix3d shear;
    shear << 1, 0.2, 0.1, 0, 0.9, -0.15, 0, 0, 1.1;
    const Mesh m = make_mesh(10, 2, 2, 2, [=](const Vector3d& r) -> Vector3d {
        Vector3d x = shear * r;
        x[0] = r[0];  // keep the clamped face on x = 0
        return x;
    });
    auto F = body_load(m, f);
    for (int a = 0; a < 3; ++a)
        for (double side : {0.0, 1.0})
            if (a != 0 || side == 1.0)
                add_traction(m, a, side, [&](const Vector3d& x, const Vector3d& n) -> Vector3d {
                    return stress(c, f.grad(x)) * n; }, F);
    const auto r = solve(m, c, m.on(0, 0.0), F);
    const auto e = errors(m, c, f, r.displacement);
    CHECK(e.l2 < 1e-10);
    CHECK(e.energy < 1e-10);
    // Stress of a quadratic field is linear, so nodal recovery must be exact as well.
    double ds = 0;
    for (int i = 0; i < m.nodes(); ++i)
        ds = std::max(ds, std::abs(r.stress_xx[i] - stress(c, f.grad(m.p(i)))(0, 0)));
    CHECK(ds / c.E / A.norm() < 1e-9);
}

TEST_CASE("elasticity: manufactured solution converges at the theoretical order") {
    const Material c{1000.0, 0.3};
    const Field f = sine_field(c);
    for (int npe : {4, 8, 10})
        for (const bool curved : {false, true}) {
            const int k = npe == 10 ? 2 : 1;
            const std::vector<int> levels = npe == 10 ? std::vector<int>{3, 6, 12}
                                                      : std::vector<int>{6, 12, 24};
            std::vector<Norms> e;
            std::vector<double> nodal;
            for (int n : levels) {
                const Mesh m = make_mesh(npe, n, n, n, curved ? Map3(warp) : Map3(identity));
                const auto F = body_load(m, f);
                const auto r = solve(m, c, m.boundary(), F);
                e.push_back(errors(m, c, f, r.displacement));
                double num = 0, den = 0;
                for (int i = 0; i < m.nodes(); ++i) {
                    const Matrix3d s = stress(c, f.grad(m.p(i)));
                    num += std::pow(r.stress_xx[i] - s(0, 0), 2) + std::pow(r.stress_xy[i] - s(0, 1), 2);
                    den += s(0, 0) * s(0, 0) + s(0, 1) * s(0, 1);
                }
                nodal.push_back(std::sqrt(num / den));
                if (!curved && npe != 8) {
                    // Galerkin orthogonality: ||u||^2 - ||u_h||^2 = ||u - u_h||^2.
                    double work = 0;
                    for (std::size_t i = 0; i < F.size(); ++i) work += F[i] * r.displacement[i];
                    CHECK(work < e.back().exact_energy);
                    CHECK((1 - work / e.back().exact_energy) / std::pow(e.back().energy, 2) ==
                          doctest::Approx(1.0).epsilon(1e-3));
                }
            }
            const double p0 = order(e[1].l2, e[2].l2), p1 = order(e[1].energy, e[2].energy),
                         ps = order(nodal[1], nodal[2]);
            std::printf("[order] elasticity %-5s %-8s L2 %.3e p=%.2f (theory %d)  energy %.3e "
                        "p=%.2f (theory %d)  nodal stress %.3e p=%.2f\n", name(npe),
                        curved ? "curved" : "straight", e[2].l2, p0, k + 1, e[2].energy, p1, k,
                        nodal[2], ps);
            CAPTURE(name(npe)); CAPTURE(curved);
            CHECK(p0 > k + 1 - 0.2);
            CHECK(p1 > k - 0.15);
            CHECK(ps > k - 0.2);
        }
}

// Linear tets lock as nu -> 1/2; quadratic tets keep converging. The printed errors are
// the basis of the element guidance in SOLVER_VERIFICATION.md.
TEST_CASE("elasticity: near-incompressible tet10 keeps converging where tet4 locks") {
    for (double nu : {0.3, 0.45, 0.49, 0.499}) {
        const Material c{1000.0, nu};
        const Field f = isochoric_field(c);
        auto l2 = [&](int npe, int n) {
            const Mesh m = make_mesh(npe, n, n, n, identity);
            return errors(m, c, f, solve(m, c, m.boundary(), body_load(m, f)).displacement).l2;
        };
        const double t4 = l2(4, 16), coarse = l2(10, 4), t10 = l2(10, 8);  // t4, t10: same nodes
        std::printf("[locking] nu=%.3f  L2 error tet4 %.2f%%  tet10 %.2f%% p=%.2f\n", nu, 100 * t4,
                    100 * t10, order(coarse, t10));
        CHECK(order(coarse, t10) > 2.0);
        CHECK(t10 < t4 / 5);
    }
}

TEST_CASE("elasticity: Maxwell-Betti reciprocity holds") {
    const Material c{210000.0, 0.3};
    for (int npe : {4, 10, 8}) {
        const Mesh m = make_mesh(npe, 3, 3, 3, warp);
        std::vector<double> f1(m.points.size(), 0.0), f2 = f1;
        add_traction(m, 0, 1.0, [](const Vector3d& x, const Vector3d&) { return Vector3d(x[1], 2, -1); }, f1);
        add_traction(m, 2, 1.0, [](const Vector3d& x, const Vector3d&) { return Vector3d(-1, x[0], 3); }, f2);
        const auto r1 = solve(m, c, m.on(0, 0.0), f1), r2 = solve(m, c, m.on(0, 0.0), f2);
        double a = 0, b = 0;
        for (std::size_t i = 0; i < f1.size(); ++i) {
            a += f1[i] * r2.displacement[i];
            b += f2[i] * r1.displacement[i];
        }
        CHECK(a == doctest::Approx(b).epsilon(1e-10));
    }
}

// Loads that cancel leave no net force to compare the residual with; dividing by it
// reported several percent for an exact solve.
TEST_CASE("elasticity: the equilibrium error stays small when the loads cancel") {
    const Mesh m = make_mesh(10, 3, 3, 3, [](const Vector3d& r) { return r; });
    std::vector<double> F(m.points.size(), 0.0);
    for (double side : {0.0, 1.0})
        add_traction(m, 1, side, [](const Vector3d&, const Vector3d& n) -> Vector3d { return 100.0 * n; }, F);
    const auto r = solve(m, {210000.0, 0.3}, m.on(0, 0.0), F);
    CHECK(std::abs(r.applied_force_n[1]) < 1e-9);
    CHECK(r.equilibrium_error_pct < 1e-6);
}

// A folded element has no valid isoparametric map: |det J| would count its negative
// volume as stiffness. The fold below sits near an edge, where det J is still positive
// at all four stiffness integration points, so checking those alone misses it.
TEST_CASE("elements folded between their integration points are refused") {
    Mesh m = make_mesh(10, 1, 1, 1, identity);
    m.elems.resize(10);
    const int o = m.elems[0], corner = m.elems[1], mid = m.elems[4];
    const Vector3d edge = m.p(corner) - m.p(o);
    auto run = [&](double drag) {
        Mesh q = m;
        double lowest = 1e300;
        for (int k = 0; k < 3; ++k) q.points[3 * mid + k] += drag * edge[k];
        Eigen::MatrixXd X(3, 10);
        for (int n = 0; n < 10; ++n) X.col(n) = q.p(q.elems[n]);
        for (const auto& g : volume_rule(false))
            lowest = std::min(lowest, (X * shape(10, g.q).dN).determinant());
        std::vector<double> F(q.points.size(), 0.0);
        F[3 * m.elems[3] + 2] = 1.0;
        const std::vector<int> fixed{o, corner, m.elems[2]};
        const bool st = fea_static_solve(q.points, q.elems, 1000, 0.3, 100, fixed, F, 10).ok;
        const auto modal = fea_modal_solve(q.points, q.elems, 1000, 0.3, 1.0, fixed, 1, 10);
        // One element is too small for the eigensolver; only the fold verdict matters here.
        const bool md = modal.error.find("inverted") == std::string::npos;
        const bool th = fea_thermal_solve(q.points, q.elems, 1.0, fixed, {0.0, 1.0, 2.0},
                                          std::vector<ThermalFluxLoad>{}, {}, 10).ok;
        return std::array<double, 4>{lowest, double(st), double(th), double(md)};
    };
    const auto good = run(0.1), folded = run(0.3);
    CHECK(good[0] > 0);
    CHECK(good[1] == 1.0);
    CHECK(good[2] == 1.0);
    CHECK(good[3] == 1.0);
    CHECK(folded[0] < 0);
    CHECK(folded[1] == 0.0);
    CHECK(folded[2] == 0.0);
    CHECK(folded[3] == 0.0);
}

// ── Published structural benchmarks (NAFEMS TNSB Rev. 3) ─────────────────────
// Quarter of an elliptic plate: inner ellipse (2, 1), outer ellipse (3.25, 2.75).
TEST_CASE("benchmark: NAFEMS LE1 and LE10 stresses at point D") {
    const Material c{210000.0, 0.3};
    auto geometry = [](double thickness) {
        return [=](const Vector3d& r) {
            const double s = r[0] * (0.4 + 0.6 * r[0]), th = r[1] * kPi / 2;  // graded to the hole
            return Vector3d((2 + 1.25 * s) * std::cos(th), (1 + 1.75 * s) * std::sin(th),
                            thickness * r[2]);
        };
    };
    auto held = [](const Mesh& m, int face_axis, double value, std::vector<int> dofs, std::vector<int>& out) {
        for (int i : m.on(face_axis, value)) for (int d : dofs) out.push_back(3 * i + d);
    };
    {
        const Mesh m = make_mesh(10, 10, 16, 1, geometry(0.1));
        std::vector<double> F(m.points.size(), 0.0);
        add_traction(m, 0, 1.0, [](const Vector3d&, const Vector3d& n) -> Vector3d { return 10 * n; }, F);
        std::vector<int> rollers;
        held(m, 1, 0.0, {1}, rollers);
        held(m, 1, 1.0, {0}, rollers);
        held(m, 2, 0.0, {2}, rollers);
        const double got = solve(m, c, {}, F, rollers).stress_yy[nearest(m, {2, 0, 0})];
        std::printf("[benchmark] LE1  sigma_yy(D) = %.3f MPa (target 92.7)\n", got);
        CHECK(got == doctest::Approx(92.7).epsilon(0.02));
    }
    {
        const Mesh m = make_mesh(10, 8, 12, 4, geometry(0.6));
        std::vector<double> F(m.points.size(), 0.0);
        add_traction(m, 2, 1.0, [](const Vector3d&, const Vector3d& n) -> Vector3d { return -n; }, F);
        std::vector<int> rollers;
        held(m, 1, 0.0, {1}, rollers);
        held(m, 1, 1.0, {0}, rollers);
        held(m, 0, 1.0, {0, 1}, rollers);
        for (int i : m.on(0, 1.0))
            if (std::abs(m.ref[i][2] - 0.5) < 1e-12) rollers.push_back(3 * i + 2);
        const double got = solve(m, c, {}, F, rollers).stress_yy[nearest(m, {2, 0, 0.6})];
        std::printf("[benchmark] LE10 sigma_yy(D) = %.3f MPa (target -5.38)\n", got);
        CHECK(got == doctest::Approx(-5.38).epsilon(0.03));
    }
}

// Thick-walled cylinder under internal pressure (Lame), free ends. sigma_r + sigma_theta is
// constant, so the plane-stress solution is an exact 3-D solution. This one has a truly
// curved, pressure-loaded boundary, which the cube problems do not.
TEST_CASE("elasticity: pressurised cylinder converges to the Lame solution") {
    const Material c{200000.0, 0.3};
    const double a = 20, b = 40, p = 10, A = p * a * a / (b * b - a * a), B = A * b * b;
    auto exact = [=](double r) { return ((1 - c.nu) * A * r + (1 + c.nu) * B / r) / c.E; };
    std::vector<double> eu, es;
    for (int n : {2, 4, 8}) {
        const Mesh m = make_mesh(10, n, 2 * n, 1, [=](const Vector3d& r) {
            const double R = a + (b - a) * r[0], th = r[1] * kPi / 2;
            return Vector3d(R * std::cos(th), R * std::sin(th), 5 * r[2]);
        });
        std::vector<double> F(m.points.size(), 0.0);
        add_traction(m, 0, 0.0, [=](const Vector3d&, const Vector3d& nrm) -> Vector3d { return -p * nrm; }, F);
        std::vector<int> rollers;
        for (int i : m.on(1, 0.0)) rollers.push_back(3 * i + 1);
        for (int i : m.on(1, 1.0)) rollers.push_back(3 * i);
        for (int i : m.on(2, 0.0)) rollers.push_back(3 * i + 2);
        const auto r = solve(m, c, {}, F, rollers);
        double u2 = 0, n2 = 0, s2 = 0, t2 = 0;
        for (int i = 0; i < m.nodes(); ++i) {
            const double R = std::hypot(m.p(i)[0], m.p(i)[1]);
            const double ur = (r.displacement[3 * i] * m.p(i)[0] + r.displacement[3 * i + 1] * m.p(i)[1]) / R;
            const double sr = A - B / (R * R), st = A + B / (R * R);
            const double vm = std::sqrt(sr * sr - sr * st + st * st);
            u2 += std::pow(ur - exact(R), 2); n2 += std::pow(exact(R), 2);
            s2 += std::pow(r.von_mises[i] - vm, 2); t2 += vm * vm;
        }
        eu.push_back(std::sqrt(u2 / n2));
        es.push_back(std::sqrt(s2 / t2));
    }
    std::printf("[order] Lame cylinder tet10  displacement %.3e p=%.2f  von Mises %.3e p=%.2f\n",
                eu[2], order(eu[1], eu[2]), es[2], order(es[1], es[2]));
    CHECK(order(eu[1], eu[2]) > 2.8);
    CHECK(order(es[1], es[2]) > 1.7);
    CHECK(eu[2] < 1e-4);
}

// Stress is reported at nodes. In bending the peak is AT the surface, where an
// element-constant recovery lags by half an element. Records the size of that error.
TEST_CASE("elasticity: extreme-fibre bending stress converges") {
    const Material c{210000.0, 0.0};
    for (int npe : {4, 8, 10}) {
        std::vector<double> err;
        for (int n : {4, 8}) {
            // Pure bending of a 4 x 1 x 1 bar: sigma_xx = 2 (z - 1/2), exact with nu = 0.
            const Mesh m = make_mesh(npe, 4 * n, n, n, [](const Vector3d& r) { return Vector3d(4 * r[0], r[1], r[2]); });
            std::vector<double> F(m.points.size(), 0.0);
            add_traction(m, 0, 1.0, [](const Vector3d& x, const Vector3d&) { return Vector3d(2 * (x[2] - 0.5), 0, 0); }, F);
            std::vector<int> rollers;
            for (int i : m.on(0, 0.0)) rollers.push_back(3 * i);
            for (int i : m.on(1, 0.0)) rollers.push_back(3 * i + 1);
            rollers.push_back(3 * nearest(m, {0, 0, 0.5}) + 2);
            const auto r = solve(m, c, {}, F, rollers);
            err.push_back(r.stress_xx[nearest(m, {2, 0.5, 1})] - 1.0);
        }
        std::printf("[surface stress] %-5s bending peak error %+.2f%% (4 elements deep) %+.2f%% (8)\n",
                    name(npe), 100 * err[0], 100 * err[1]);
        CAPTURE(name(npe));
        CHECK(std::abs(err[1]) <= std::abs(err[0]) + 1e-9);
        if (npe == 10) CHECK(std::abs(err[1]) < 1e-8);
    }
}

// ── J2 plasticity ────────────────────────────────────────────────────────────
// Simple shear is homogeneous: sqrt(3) tau = Y + H p and gamma = tau/G + sqrt(3) p.
// Hertz: a shallow paraboloid of radius R pressed on a block of the same material. Contact
// radius a = (3 F R / 4 E*)^(1/3), peak pressure 3F / (2 pi a^2), approach a^2 / R.
TEST_CASE("contact: pressure under a sphere approaches the Hertz solution") {
    const Material c{200000.0, 0.3};
    const double Es = c.E / (2 * (1 - c.nu * c.nu)), R = 100, a = 2, W = 12;
    const double force = 4 * Es * a * a * a / (3 * R), p0 = 3 * force / (2 * kPi * a * a);
    for (int npe : {4, 10})
        for (const auto& [n, k] : npe == 4 ? std::vector<std::pair<int, int>>{{24, 24}, {24, 16}, {16, 24}, {32, 40}}
                                    : std::vector<std::pair<int, int>>{{12, 12}, {16, 12}, {12, 16}}) {
            // Square pads, graded toward the contact; z runs away from the interface.
            auto pad = [=](double side) {
                return [=](const Vector3d& r) {
                    auto g = [=](double t) { const double u = 2 * t - 1; return W * (0.35 * u + 0.65 * u * u * u); };
                    const double x = g(r[0]), y = g(r[1]), s = r[2] * (0.25 + 0.75 * r[2]);
                    const double crown = side > 0 ? (x * x + y * y) / (2 * R) : 0;
                    return Vector3d(x, y, side * W * s + crown * (1 - s));
                };
            };
            const Mesh top = make_mesh(npe, n, n, 6, pad(1)), low = make_mesh(npe, k, k, 6, pad(-1));
            const int shift = low.nodes();
            std::vector<double> points = low.points;
            points.insert(points.end(), top.points.begin(), top.points.end());
            std::vector<int> elems = low.elems;
            for (int id : top.elems) elems.push_back(id + shift);
            std::vector<double> F(low.points.size(), 0.0), Ft(top.points.size(), 0.0);
            add_traction(top, 2, 1.0, [&](const Vector3d&, const Vector3d&) -> Vector3d {
                return {0, 0, -force / (4 * W * W)}; }, Ft);
            F.insert(F.end(), Ft.begin(), Ft.end());
            ContactCandidateOptions o;
            o.max_gap_mm = 0.1;
            o.closed_fit = false;
            const auto set = fea_contact_candidates(points, elems, npe, c.E, o);
            REQUIRE_MESSAGE(set.error.empty(), set.error);
            FeaContactOptions opt;
            opt.max_iterations = 100;
            opt.interface_h_mm = set.interface_h_mm;
            opt.seat_tolerance_mm = set.seat_limit_mm;
            FeaContactReport rep;
            const auto r = fea_static_solve_contact(points, elems, c.E, c.nu, 1e9, low.on(2, 1.0), F, npe, {},
                                                    set.springs, opt, rep);
            REQUIRE_MESSAGE(r.ok, r.error);
            std::printf("[hertz] %-5s %2d on %-2d h=%.3f active %d  peak %.0f MPa (exact %.0f, %+.1f%%)  "
                        "area %.2f mm2 (exact %.2f)  penetration %.2e mm (approach %.2e)  balance %.4f\n",
                        name(npe), n, k, set.interface_h_mm, rep.active_pairs, rep.groups[0].max_contact_pressure_mpa,
                        p0, 100 * (rep.groups[0].max_contact_pressure_mpa / p0 - 1),
                        rep.groups[0].contact_area_mm2, kPi * a * a, rep.groups[0].max_penetration_mm, a * a / R,
                        rep.groups[0].contact_force_n / force);
            CHECK(rep.groups[0].contact_force_n == doctest::Approx(force).epsilon(1e-3));
            // Elements are 0.27 to 0.85 of the contact radius here. 32 on 40 read 56 % high while the
            // whole of a push was booked on the nearest node instead of the nodes that carry it.
            CHECK(std::abs(rep.groups[0].max_contact_pressure_mpa / p0 - 1) < (n == k ? 0.12 : 0.20));
            CHECK(std::abs(rep.groups[0].contact_area_mm2 / (kPi * a * a) - 1) < 0.35);
        }
}

TEST_CASE("plasticity: simple shear matches the exact J2 hardening solution") {
    const Material c{200000.0, 0.3};
    const double Y = 250, H = 2000, tau = 170;
    const double p = (std::sqrt(3.0) * tau - Y) / H, gamma = tau / c.mu() + std::sqrt(3.0) * p;
    FeaPlasticity law;
    law.enabled = true;
    law.yield_mpa = Y;
    law.hardening_mpa = H;
    law.tol = 1e-9;
    Matrix3d s = Matrix3d::Zero();
    s(0, 1) = s(1, 0) = tau;
    for (int npe : {4, 10, 8}) {
        const Mesh m = make_mesh(npe, 2, 2, 2, npe == 10 ? Map3(bulge) : Map3(warp));
        std::vector<double> F(m.points.size(), 0.0);
        for (int a = 0; a < 3; ++a)
            for (double side : {0.0, 1.0})
                if (a != 1 || side == 1.0)
                    add_traction(m, a, side, [&](const Vector3d&, const Vector3d& n) -> Vector3d { return s * n; }, F);
        FeaContactReport cr;
        FeaPlasticReport pr;
        const auto r = fea_static_solve_plastic(m.points, m.elems, c.E, c.nu, Y, m.on(1, 0.0), F,
                                                npe, {}, {}, {}, law, cr, pr);
        REQUIRE_MESSAGE(r.ok, r.error);
        double du = 0;
        for (int i = 0; i < m.nodes(); ++i)
            du = std::max(du, std::abs(r.displacement[3 * i] - gamma * m.p(i)[1]));
        CAPTURE(name(npe));
        CHECK(du / gamma < 1e-6);
        CHECK(pr.max_equivalent_plastic_strain == doctest::Approx(p).epsilon(1e-6));
    }
}

// ── Eigenproblems ────────────────────────────────────────────────────────────
// With nu = 0, u = (sin(pi x / L), 0, 0) is an exact 3-D mode of a bar clamped at both
// ends: f = sqrt(E/rho) / 2L. Rayleigh-Ritz with consistent mass must approach the
// eigenvalue FROM ABOVE at order 2k.
TEST_CASE("modal: exact 3-D axial mode converges from above at order 2k") {
    const double L = 100, E = 70000, rho = 2.7;  // mm, MPa, g/cm^3
    const double exact = std::sqrt(E * 1e6 / (rho * 1000)) / (2 * L * 1e-3);
    for (int npe : {4, 10}) {
        const int k = npe == 10 ? 2 : 1;
        std::vector<double> err;
        const std::vector<int> levels = npe == 10 ? std::vector<int>{8, 16} : std::vector<int>{12, 24};
        for (int n : levels) {
            const int across = n / 4;
            const Mesh m = make_mesh(npe, n, across, across, [=](const Vector3d& r) {
                return Vector3d(L * r[0], 25 * r[1], 25 * r[2]); });
            auto fixed = m.on(0, 0.0);
            for (int i : m.on(0, 1.0)) fixed.push_back(i);
            const auto r = fea_modal_solve(m.points, m.elems, E, 0.0, rho, fixed, 12, npe);
            REQUIRE_MESSAGE(r.ok, r.error);
            double best = 0, freq = 0;
            for (int q = 0; q < r.n_modes; ++q) {
                double ab = 0, aa = 0, bb = 0;
                for (int i = 0; i < m.nodes(); ++i) {
                    const double e = std::sin(kPi * m.ref[i][0]);
                    ab += e * r.mode_shapes[(q * m.nodes() + i) * 3];
                    bb += e * e;
                    for (int d = 0; d < 3; ++d) aa += std::pow(r.mode_shapes[(q * m.nodes() + i) * 3 + d], 2);
                }
                if (ab * ab / (aa * bb) > best) { best = ab * ab / (aa * bb); freq = r.freqs_hz[q]; }
            }
            REQUIRE(best > 0.95);
            err.push_back(freq / exact - 1);
            CHECK(err.back() > 0);
        }
        const double p = order(err[0], err[1]);
        std::printf("[order] modal %-5s frequency error %.3e p=%.2f (theory %d)\n", name(npe), err[1], p, 2 * k);
        CHECK(p > 2 * k - 0.35);
    }
}

// How strongly a shaken base drives each mode. The clamped-free Euler beam gives
// Gamma * phi(tip) = 1.5660, -0.8679, 0.5089 for bending. The three meshes put most of
// their nodes at the root, evenly, and at the tip: a mass model that counts nodes instead
// of integrating density gets a different answer from each.
TEST_CASE("modal: base-motion participation is exact on unevenly refined meshes") {
    const double L = 200, b = 6, h = 5;
    for (const double grade : {-0.8, 0.0, 0.8}) {
        const Mesh m = make_mesh(10, 24, 2, 2, [=](const Vector3d& r) {
            return Vector3d(L * (r[0] + grade * r[0] * (1 - r[0])), b * r[1], h * r[2]); });
        const auto r = fea_modal_solve(m.points, m.elems, 70000, 0.0, 2.7, m.on(0, 0.0), 6, 10);
        REQUIRE_MESSAGE(r.ok, r.error);
        const int tip = nearest(m, {L, b / 2, h / 2});
        std::vector<double> got;
        for (int q = 0; q < r.n_modes; ++q) {
            const double* phi = &r.mode_shapes[(q * m.nodes() + tip) * 3];
            if (std::abs(phi[2]) > 0.9) got.push_back(r.participation[3 * q + 2] * phi[2]);
        }
        REQUIRE(got.size() >= 2);
        std::printf("[participation] grade %+.1f  bending modes %.4f %.4f (exact 1.5660 -0.8679)\n",
                    grade, got[0], got[1]);
        CHECK(got[0] == doctest::Approx(1.5660).epsilon(0.005));
        CHECK(got[1] == doctest::Approx(-0.8679).epsilon(0.01));
    }
}

// Fixed-free column, nu = 0 so the clamp adds no Poisson constraint. Reference: Euler
// with Engesser's shear correction, P = Pe / (1 + Pe / (5/6 G A)).
TEST_CASE("buckling: column load converges from above to the shear-corrected Euler load") {
    const double L = 100, b = 8, h = 10, E = 210000;
    const double A = b * h, I = h * b * b * b / 12, Pe = kPi * kPi * E * I / (4 * L * L);
    const double ref = Pe / (1 + Pe / (5.0 / 6 * E / 2 * A));
    double prev = 1e300;
    for (int n : {8, 16}) {
        const Mesh m = make_mesh(10, n, 2, 2, [=](const Vector3d& r) { return Vector3d(L * r[0], b * r[1], h * r[2]); });
        std::vector<double> F(m.points.size(), 0.0);
        add_traction(m, 0, 1.0, [&](const Vector3d&, const Vector3d& nrm) -> Vector3d { return -nrm / A; }, F);
        const auto r = fea_buckling_solve(m.points, m.elems, E, 0.0, m.on(0, 0.0), F, 2, 10, 1e6);
        REQUIRE_MESSAGE(r.ok, r.error);
        std::printf("[benchmark] buckling n=%d P=%.2f N, reference %.2f N (%+.3f%%)\n", n,
                    r.load_factors[0], ref, 100 * (r.load_factors[0] / ref - 1));
        CHECK(r.load_factors[0] < prev);
        prev = r.load_factors[0];
    }
    CHECK(prev == doctest::Approx(ref).epsilon(0.005));
}

// ── Heat conduction ──────────────────────────────────────────────────────────
namespace {
double scalar_l2(const Mesh& m, const std::vector<double>& T, const std::function<double(const Vector3d&)>& exact) {
    double e = 0, n = 0;
    integrate(m, [&](const int* el, const Point& p) {
        double t = 0;
        for (int i = 0; i < m.npe; ++i) t += p.N[i] * T[el[i]];
        const double x = exact(p.x);
        e += (t - x) * (t - x) * p.dV;
        n += x * x * p.dV;
    });
    return std::sqrt(e / n);
}
}  // namespace

// T = cos(a x) cosh(a y) + g z is harmonic, with zero flux through x = 0 and y = 0.
// Convection case (g = 0): on x = 1, -k dT/dn = h T holds exactly for h = k a tan(a).
// Flux case: the z faces carry exactly +k g and -k g.
TEST_CASE("thermal: harmonic fields with film and flux boundaries converge at order k+1") {
    const double a = 0.8, k = 3.0;
    for (int npe : {4, 10})
        for (const bool film : {true, false}) {
            const double g = film ? 0.0 : 0.7;
            auto T = [=](const Vector3d& x) { return std::cos(a * x[0]) * std::cosh(a * x[1]) + g * x[2]; };
            std::vector<double> err;
            for (int n : npe == 10 ? std::vector<int>{3, 6} : std::vector<int>{6, 12}) {
                const Mesh m = make_mesh(npe, n, n, n, warp);
                auto fixed = m.on(1, 1.0);
                std::vector<ThermalFluxLoad> flux;
                std::vector<ThermalConvection> conv;
                if (film) {
                    conv.push_back({m.on(0, 1.0), k * a * std::tan(a), 0.0, {}});
                } else {
                    for (int i : m.on(0, 1.0))
                        if (m.ref[i][1] < 1.0 - 1e-12) fixed.push_back(i);
                    flux.push_back({m.on(2, 1.0), k * g, {}, {}});
                    flux.push_back({m.on(2, 0.0), -k * g, {}, {}});
                }
                std::vector<double> temps;
                for (int i : fixed) temps.push_back(T(m.p(i)));
                const auto r = fea_thermal_solve(m.points, m.elems, k, fixed, temps, flux, conv, npe);
                REQUIRE_MESSAGE(r.ok, r.error);
                err.push_back(scalar_l2(m, r.temperature, T));
            }
            const double p = order(err[0], err[1]);
            const int want = npe == 10 ? 3 : 2;
            std::printf("[order] thermal %-5s %-4s L2 %.3e p=%.2f (theory %d)\n", name(npe),
                        film ? "film" : "flux", err[1], p, want);
            CHECK(p > want - 0.2);
        }
}

// T = exp(-t) sin sin sin solves the heat equation when k / (rho cp) = 1 / (3 pi^2).
// The step shrinks as h^(k+1), so space and time must both be right to see the rate.
TEST_CASE("thermal transient: decaying eigenmode converges in space and time together") {
    auto T = [](const Vector3d& x) {
        return std::exp(-1.0) * std::sin(kPi * x[0]) * std::sin(kPi * x[1]) * std::sin(kPi * x[2]);
    };
    for (int npe : {4, 10})
        for (const bool lumped : {false, true}) {
            const int want = npe == 10 ? 3 : 2;
            std::vector<double> err;
            for (int n : npe == 10 ? std::vector<int>{3, 6} : std::vector<int>{6, 12}) {
                const Mesh m = make_mesh(npe, n, n, n, identity);
                ThermalTransientOptions o;
                o.rho_cp = 3 * kPi * kPi;
                o.t_end = 1.0;
                o.dt = npe == 10 ? 1.0 / (2 * n * n * n) : 1.0 / (n * n);
                o.lumped = lumped;
                for (int i = 0; i < m.nodes(); ++i) o.init_temps.push_back(std::exp(1.0) * T(m.p(i)));
                const auto fixed = m.boundary();
                for (int i : fixed) o.init_temps[i] = 0.0;
                const auto r = fea_thermal_transient(m.points, m.elems, 1.0, fixed,
                    std::vector<double>(fixed.size(), 0.0), {}, {}, o, npe);
                REQUIRE_MESSAGE(r.ok, r.error);
                err.push_back(scalar_l2(m, r.frames.back().temperature, T));
            }
            const double p = order(err[0], err[1]);
            std::printf("[order] transient %-5s %-10s L2 %.3e p=%.2f\n", name(npe),
                        lumped ? "lumped" : "consistent", err[1], p);
            // Lumping a quadratic element is a lower-order quadrature: second order.
            CHECK(p > (lumped ? 2 : want) - 0.25);
        }
}

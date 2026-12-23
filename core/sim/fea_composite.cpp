// Small-strain layered solids with unilateral cohesive interfaces and irreversible
// directional softening. No equivalent isotropic material or von Mises reduction.
#include "sim/fea_composite.h"
#include "sim/composite_mesh.h"
#include "mechanical/ply_failure.h"
#include "sim/sim_cancel.h"
#include "sim/supernodal_llt.h"
#include "util/resource_governor.h"

#include <Eigen/Dense>
#include <cstdio>
#include <map>
#include <set>
#include <string_view>

namespace chudware::sim {
namespace composite {
using namespace mechanical::composite_input;
using Mat = Eigen::Matrix3d;
using Six = Eigen::Matrix<double, 6, 1>;
using Elastic = Eigen::Matrix<double, 6, 6>;
using Vector = Eigen::VectorXd;
using Modes = Eigen::Matrix<double, 9, 1>;
using Pair = std::pair<int, int>;
using Sparse = Eigen::SparseMatrix<double>;
constexpr const char* strength[] = {"Xt_mpa", "Xc_mpa",  "Yt_mpa",  "Yc_mpa", "Zt_mpa",
                                    "Zc_mpa", "S12_mpa", "S23_mpa", "S13_mpa"};
constexpr double residual = 1e-8;
constexpr double mesh_error_limit_pct = 15;

json xyz(const Vec& v) { return {v.x(), v.y(), v.z()}; }
json six(const Six& v) { return {v[0], v[1], v[2], v[3], v[4], v[5]}; }

struct Ply {
    Elastic C, compliance;
    std::vector<mechanical::ply_failure::Surface<6>> surfaces;
    Six modulus, thermal;
    Modes strengths, energy = Modes::Zero();
    double angle, density;
};

Ply ply_data(const json& spec, const json& m, double dt) {
    Ply p;
    p.angle = std::remainder(number(spec, "angle_deg"), 360.) * std::acos(-1.) / 180;
    p.density = positive(m, "density_g_cm3");
    p.modulus << positive(m, "E1_mpa"), positive(m, "E2_mpa"), positive(m, "E3_mpa"),
        positive(m, "G12_mpa"), positive(m, "G23_mpa"), positive(m, "G13_mpa");
    Elastic compliance = p.modulus.cwiseInverse().asDiagonal();
    compliance(0, 1) = compliance(1, 0) = -number(m, "nu12") / p.modulus[0];
    compliance(0, 2) = compliance(2, 0) = -number(m, "nu13") / p.modulus[0];
    compliance(1, 2) = compliance(2, 1) = -number(m, "nu23") / p.modulus[1];
    Eigen::LLT<Elastic> llt(compliance);
    if (llt.info() != Eigen::Success || llt.rcond() < 1e-12)
        throw MechError("Invalid 3D orthotropic compliance");
    p.C = llt.solve(Elastic::Identity());
    p.compliance = compliance;
    p.thermal.setZero();
    if (dt != 0)
        p.thermal.head<3>() =
            dt * 1e-6 *
            Vec(number(m, "alpha1_ppm_k"), number(m, "alpha2_ppm_k"), number(m, "alpha3_ppm_k"));
    for (int k = 0; k < 9; ++k) p.strengths[k] = positive(m, strength[k]);
    const auto& x = p.strengths;
    p.surfaces = mechanical::ply_failure::solid(x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7], x[8]);
    if (spec.contains("fracture_n_mm")) {
        label(spec, "damage_source");
        const auto& g = spec.at("fracture_n_mm");
        if (!g.is_array() || g.size() != 9) throw MechError("Expected 9 fracture energies");
        for (int k = 0; k < 9; ++k) {
            if (!g[k].is_number() || !(g[k].get<double>() > 0))
                throw MechError("Expected positive fracture energies");
            p.energy[k] = g[k].get<double>();
        }
    } else if (spec.contains("damage_source"))
        throw MechError("Missing fracture_n_mm");
    return p;
}

// Bilinear envelope in normalized effective stress or separation. Preserve
// the previous converged history, not overshoots of the current iteration.
double soften(double r, double end) {
    if (r <= 1) return 0;
    if (r >= end) return 1;
    return end * (r - 1) / (r * (end - 1));
}

using Bary = Eigen::Vector4d;

// Four-point rule, exact for the quadratic strain energy of a straight-sided ten-node tetrahedron.
Bary gauss(int g) {
    Bary l = Bary::Constant(.1381966011250105);
    l[g] = .5854101966249685;
    return l;
}

// Damage history at one integration point.
struct Point {
    Six damage = Six::Zero(), committed = Six::Zero(), stress = Six::Zero();
    double failed_ratio = 0;

    Elastic stiffness(const Ply& p) const {
        // Symmetric degradation keeps positive strain energy for every mode.
        Six scale = (1 - (1 - residual) * damage.array()).sqrt();
        return scale.asDiagonal() * p.C * scale.asDiagonal();
    }

    Six target(const Ply& p, const Modes& end, const Six& strain) {
        Six effective = p.C * strain;
        stress = stiffness(p) * strain;
        if (!stress.allFinite() || !effective.allFinite()) throw MechError("Nonfinite stress");
        Six next = committed;
        failed_ratio = 0;
        for (int j = 0; j < 6; ++j) {
            const int k = j < 3 ? 2 * j + (effective[j] < 0) : j + 3;
            double r = std::abs(effective[j]) / p.strengths[k];
            if (damage[j] == 1) failed_ratio = std::max(failed_ratio, r);
            if (p.energy[k] > 0) next[j] = std::max(next[j], soften(r, end[k]));
        }
        return next;
    }
};

struct Element {
    using Operator = Eigen::Matrix<double, 6, 30>;
    std::array<int, 10> nodes;
    Eigen::Matrix<double, 3, 4> slope;  // barycentric gradients in ply axes
    double volume;
    Mat frame;
    Modes end = Modes::Zero();
    std::array<Point, 4> points;

    // Ply-axis strain from global displacements. Strain varies linearly over the element.
    Operator B(const Bary& l) const {
        Operator b;
        for (int n = 0; n < 10; ++n) {
            Vec d;
            if (n < 4)
                d = (4 * l[n] - 1) * slope.col(n);
            else {
                const int i = tet_edges[n - 4][0], j = tet_edges[n - 4][1];
                d = 4 * (l[i] * slope.col(j) + l[j] * slope.col(i));
            }
            Eigen::Matrix<double, 6, 3> m;
            m << d[0], 0, 0, 0, d[1], 0, 0, 0, d[2], d[1], d[0], 0, 0, d[2], d[1], d[2], 0, d[0];
            b.middleCols<3>(3 * n) = m * frame.transpose();
        }
        return b;
    }

    Six strain(const Bary& l, const Vector& u) const {
        Eigen::Matrix<double, 30, 1> local;
        for (int n = 0; n < 10; ++n) local.segment<3>(3 * n) = u.segment<3>(3 * nodes[n]);
        return B(l) * local;
    }
};

Element element(const Mesh& mesh, const Solid& cell, const Ply& p, const Vec& reference) {
    Element e;
    const Vec& z = cell.normal;
    Vec x = reference - z.dot(reference) * z;
    if (!(x.norm() > 1e-8)) throw MechError("Reference direction parallel to ply normal");
    x = Eigen::AngleAxisd(p.angle, z) * x.normalized();
    e.frame.col(0) = x;
    e.frame.col(1) = z.cross(x);
    e.frame.col(2) = z;
    std::array<Vec, 4> local;
    for (int i = 0; i < 4; ++i)
        local[i] = e.frame.transpose() * (mesh.points[cell.nodes[i]] - mesh.points[cell.nodes[0]]);
    Mat edges;
    for (int i = 0; i < 3; ++i) edges.col(i) = local[i + 1];
    e.volume = std::abs(edges.determinant()) / 6;
    if (!(e.volume > 1e-15)) throw MechError("Degenerate solid tetrahedron");
    e.slope.rightCols<3>() = edges.inverse().transpose();
    e.slope.col(0) = -e.slope.rightCols<3>().rowwise().sum();
    std::copy(cell.nodes.begin(), cell.nodes.end(), e.nodes.begin());
    std::copy(cell.mids.begin(), cell.mids.end(), e.nodes.begin() + 4);
    Vec span = Vec::Zero();
    for (const auto& a : local)
        for (const auto& v : local) span = span.cwiseMax((a - v).cwiseAbs());
    if (e.volume / span.maxCoeff() / span.maxCoeff() / span.maxCoeff() < 1e-12)
        throw MechError("Sliver tetrahedron. Refine the surface or fix the volume mesh.");
    if (p.energy[0] > 0) {
        // Projected element width for normal cracking, cube-root volume for shear.
        for (int k = 0; k < 9; ++k) {
            int j = k < 6 ? k / 2 : k - 3;
            double length = j < 3 ? span[j] : std::cbrt(e.volume);
            e.end[k] = 2 * p.energy[k] * p.modulus[j] / (length * p.strengths[k] * p.strengths[k]);
            if (!(e.end[k] > 1) || !std::isfinite(e.end[k]))
                throw MechError(std::string("Mesh too coarse for fracture energy at ") + strength[k] +
                                ". Refine or check units.");
        }
    }
    return e;
}

struct Law {
    double K, normal, shear, GI, GII, eta;
    explicit Law(const json& a) {
        fields(a,
               {"plies", "source", "K_n_mm3", "normal_mpa", "shear_mpa", "GI_n_mm", "GII_n_mm", "eta"});
        label(a, "source");
        K = positive(a, "K_n_mm3");
        normal = positive(a, "normal_mpa");
        shear = positive(a, "shear_mpa");
        GI = positive(a, "GI_n_mm");
        GII = positive(a, "GII_n_mm");
        eta = positive(a, "eta");
        if (2 * K * GI <= normal * normal || 2 * K * GII <= shear * shear)
            throw MechError("Interface fracture energy below elastic onset energy");
    }
};

struct Cohesive {
    double committed = 0, damage = 0, opening = 0, slip = 0, onset = 0;
    bool closed = false;
    Vec traction = Vec::Zero();

    Mat stiffness(const Law& law, const Vec& n) const {
        const double d = (1 - residual) * damage;
        Mat k = (1 - d) * Mat::Identity();
        if (closed) k += d * n * n.transpose();
        return law.K * k;
    }

    double target(const Law& law, const Vec& n, const Vec& jump) {
        opening = jump.dot(n);
        slip = (jump - opening * n).norm();
        traction = stiffness(law, n) * jump;
        const double gap = std::max(0., opening);
        const double r = onset = law.K * std::hypot(gap / law.normal, slip / law.shear);
        if (r <= 1) return committed;
        const double delta = std::hypot(gap, slip);
        const double mix = slip * slip / (delta * delta);
        const double energy = law.GI + (law.GII - law.GI) * std::pow(mix, law.eta);
        const double start = delta / r;
        const double end = 2 * energy / (law.K * start * start);
        if (!(end > 1) || !std::isfinite(end))
            throw MechError("Invalid mixed-mode cohesive softening interval");
        return std::max(committed, soften(r, end));
    }
};

// Degree-four quadrature (Dunavant 1985, six points) integrates products of the quadratic
// relative displacements exactly, with independent history at each point.
constexpr int samples = 6;
Vec sample(int g) {
    Vec l = Vec::Constant(g < 3 ? .445948490915965 : .091576213509771);
    l[g % 3] = 1 - 2 * l[g % 3];
    return l;
}
double weight(int g) { return g < 3 ? .223381589678011 : .109951743655322; }

// Quadratic shape functions at three corners, then edges 0-1, 1-2, 2-0.
Six shape(int g) {
    const Vec l = sample(g);
    Six n;
    for (int i = 0; i < 3; ++i) {
        n[i] = l[i] * (2 * l[i] - 1);
        n[3 + i] = 4 * l[i] * l[(i + 1) % 3];
    }
    return n;
}
int node(const Facet& f, int i) { return i < 3 ? f.nodes[i] : f.mids[i - 3]; }

struct Boundary {
    Vec lo, hi;
    int ply = -1;
    Boundary(const json& a, int count) {
        const auto& box = a.at("box_mm");
        if (!box.is_array() || box.size() != 2) throw MechError("Expected box_mm=[min,max]");
        lo = vector3(box[0]);
        hi = vector3(box[1]);
        if ((hi.array() < lo.array()).any()) throw MechError("Reversed boundary box");
        if (a.contains("ply")) ply = integer(a.at("ply"), 1, count) - 1;
    }
    bool contains(const Mesh& m, int i) const {
        const auto& x = m.points[i];
        return (ply < 0 || ply == m.node_ply[i]) && (x.array() >= lo.array()).all() &&
               (x.array() <= hi.array()).all();
    }
};

struct Conditions {
    Vector force, prescribed;
    std::vector<int> free;
    std::vector<std::vector<int>> constraints;
    int count = 0;
    Conditions(const Mesh& m, const json& study, int nply) {
        int dofs = 3 * static_cast<int>(m.points.size());
        free.assign(dofs, 0);
        force = prescribed = Vector::Zero(dofs);
        const auto& fixtures = study.at("constraints");
        if (!fixtures.is_array() || fixtures.empty()) throw MechError("Provide constraints");
        for (const auto& bc : fixtures) {
            fields(bc, {"box_mm", "ply", "displacement_mm"});
            Boundary zone(bc, nply);
            const auto& d = bc.at("displacement_mm");
            if (!d.is_array() || d.size() != 3)
                throw MechError("Expected displacement_mm=[x,y,z] with null for free components");
            auto& group = constraints.emplace_back();
            for (int i = 0; i < dofs / 3; ++i)
                if (zone.contains(m, i))
                    for (int j = 0; j < 3; ++j)
                        if (!d[j].is_null()) {
                            if (!d[j].is_number()) throw MechError("Invalid prescribed displacement");
                            const int k = 3 * i + j;
                            if (free[k] < 0) throw MechError("Overlapping prescribed DOFs");
                            free[k] = -1;
                            prescribed[k] = d[j].get<double>();
                            group.push_back(k);
                        }
            if (group.empty()) throw MechError("Constraint selects no DOFs");
        }
        for (int& i : free)
            if (i >= 0) i = count++;
        if (study.contains("loads")) {
            const auto& loads = study.at("loads");
            if (!loads.is_array()) throw MechError("Expected loads array");
            for (const auto& load : loads) {
                fields(load, {"box_mm", "ply", "force_n", "pressure_mpa"});
                Boundary zone(load, nply);
                bool pressure = load.contains("pressure_mpa");
                if (pressure == load.contains("force_n"))
                    throw MechError("Specify force_n or pressure_mpa");
                std::vector<const Facet*> faces;
                double area = 0;
                for (const auto& f : m.exterior)
                    if (std::all_of(f.nodes.begin(), f.nodes.end(),
                                    [&](int i) { return zone.contains(m, i); })) {
                        area += f.area;
                        faces.push_back(&f);
                    }
                if (!(area > 0)) throw MechError("Load selects no complete exterior triangles");
                bool free_load = false;
                for (auto f : faces) {
                    Vec traction;
                    if (pressure)
                        traction = -number(load, "pressure_mpa") * f->normal;
                    else
                        traction = vector3(load.at("force_n")) / area;
                    // A uniform traction on a quadratic triangle loads the mid nodes only.
                    for (int i : f->mids) {
                        force.segment<3>(3 * i) += traction * (f->area / 3);
                        for (int j = 0; j < 3; ++j)
                            if (free[3 * i + j] >= 0 && traction[j] != 0) free_load = true;
                    }
                }
                if (!free_load) throw MechError("Load entirely constrained or zero");
            }
        }
    }
};

using States = std::array<Cohesive, samples>;

struct Model {
    const Mesh& mesh;
    const std::vector<Ply>& plies;
    Conditions bc;
    std::vector<Element> elements;
    std::vector<Law> laws;
    std::vector<States> interfaces;
    Vector u, reaction;
    SupernodalLLT solver;
    bool analyzed = false;
    json warnings = json::array();
    double artificial_ratio = 0, factor = 0;
    double relative_residual = 0, residual_limit = 1e-7, min_volume = 1e300, max_edge = 0, mass = 0;
    const uint64_t budget = governor::budget_bytes();

    Model(const Mesh& m, const std::vector<Ply>& pl, const json& study)
        : mesh(m), plies(pl), bc(m, study, static_cast<int>(pl.size())), interfaces(m.joints.size()) {
        Vec ref = vector3(study.at("reference"));
        if (!(ref.norm() > 0)) throw MechError("Invalid zero-degree reference");
        ref.normalize();
        elements.reserve(m.solids.size());
        for (auto& cell : m.solids) {
            const auto& p = plies[cell.ply];
            auto& e = elements.emplace_back(element(mesh, cell, p, ref));
            min_volume = std::min(min_volume, e.volume);
            mass += e.volume * p.density / 1000;
            for (int a : cell.nodes)
                for (int b : cell.nodes)
                    max_edge = std::max(max_edge, (m.points[a] - m.points[b]).norm());
        }
        std::map<Pair, Law> table;
        std::set<Pair> used;
        if (study.contains("interfaces")) {
            if (!study.at("interfaces").is_array()) throw MechError("Expected interfaces array");
            for (const auto& spec : study.at("interfaces")) {
                const auto& ids = spec.at("plies");
                if (!ids.is_array() || ids.size() != 2)
                    throw MechError("Expected interface plies=[lower,upper]");
                int a = integer(ids[0], 1, static_cast<int>(pl.size()));
                int b = integer(ids[1], a + 1, static_cast<int>(pl.size()));
                if (!table.emplace(Pair{a - 1, b - 1}, Law(spec)).second)
                    throw MechError("Duplicate interface");
            }
        }
        const auto& specs = study.at("plies");
        for (const auto& [key, law] : table) {
            // Turon et al., Engineering Fracture Mechanics 74 (2007) 1665: K >= 50 E3/t keeps the
            // interface from softening the laminate before it cracks.
            for (int side : {key.first, key.second})
                if (specs[side].contains("thickness_mm")) {
                    const double need = 50 * pl[side].modulus[2] / number(specs[side], "thickness_mm");
                    if (law.K < need) {
                        char text[256];
                        std::snprintf(text, sizeof text,
                                      "Interface %d-%d: K_n_mm3 %.3g is below 50 E3/t = %.3g, so the joint line "
                                      "itself makes the laminate too flexible.",
                                      key.first + 1, key.second + 1, law.K, need);
                        warnings.push_back(text);
                        break;
                    }
                }
        }
        for (const auto& j : m.joints) {
            Pair key{j.lower.ply, j.upper.ply};
            if (!table.count(key))
                throw MechError("Missing cohesive law between plies " + std::to_string(key.first + 1) +
                                " and " + std::to_string(key.second + 1));
            laws.push_back(table.at(key));
            used.insert(key);
        }
        if (used.size() != table.size())
            throw MechError("Interface does not match shared tetrahedral facets");
        if (plies.size() > 1 && used.empty())
            throw MechError("Multiple plies require shared interface facets");

        // Rigid translations and rotations must all be restrained, including for
        // a zero right-hand side where the residual check alone proves nothing.
        Elastic gram = Elastic::Zero();
        for (int i = 0; i < bc.prescribed.size(); ++i)
            if (bc.free[i] < 0) {
                Vec x = (mesh.points[i / 3] - mesh.points.front()) / max_edge;
                Six v;
                v << Vec::Unit(i % 3), x.cross(Vec::Unit(i % 3));
                gram += v * v.transpose();
            }
        Eigen::LLT<Elastic> rank(gram);
        if (rank.info() != Eigen::Success || rank.rcond() < 1e-14)
            throw MechError("Unrestrained rigid motion. Check constraints.");
    }

    void equilibrium(double load) {
        factor = load;
        std::vector<Eigen::Triplet<double>> entries;
        const size_t nnz = 465 * elements.size() + 666 * interfaces.size();
        if (nnz * 48ULL + elements.size() * 4096ULL > budget)
            throw MechError("Insufficient assembly memory");
        entries.reserve(nnz);
        Vector rhs = factor * bc.force;
        auto scatter = [&](int a, int b, const Mat& k) {
            // Lower triangle only.
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j)
                    if (3 * a + i >= 3 * b + j) entries.emplace_back(3 * a + i, 3 * b + j, k(i, j));
        };
        for (size_t i = 0; i < elements.size(); ++i) {
            auto& e = elements[i];
            auto& p = plies[mesh.solids[i].ply];
            Eigen::Matrix<double, 30, 30> ke = Eigen::Matrix<double, 30, 30>::Zero();
            Eigen::Matrix<double, 30, 1> heat = Eigen::Matrix<double, 30, 1>::Zero();
            for (int g = 0; g < 4; ++g) {
                const Element::Operator b = e.B(gauss(g));
                const Eigen::Matrix<double, 30, 6> btc = e.volume / 4 * b.transpose() * e.points[g].stiffness(p);
                ke.noalias() += btc * b;
                heat.noalias() += btc * p.thermal;
            }
            for (int a = 0; a < 10; ++a) {
                rhs.segment<3>(3 * e.nodes[a]) += factor * heat.segment<3>(3 * a);
                for (int b = 0; b < 10; ++b)
                    scatter(e.nodes[a], e.nodes[b], ke.block<3, 3>(3 * a, 3 * b));
            }
        }
        for (size_t i = 0; i < interfaces.size(); ++i) {
            const auto& j = mesh.joints[i];
            const auto& l = j.lower;
            for (int a = 0; a < 6; ++a)
                for (int b = 0; b < 6; ++b) {
                    Mat k = Mat::Zero();
                    for (int g = 0; g < samples; ++g)
                        k += l.area * weight(g) * shape(g)[a] * shape(g)[b] *
                             interfaces[i][g].stiffness(laws[i], l.normal);
                    const int la = node(l, a), lb = node(l, b), ua = node(j.upper, a), ub = node(j.upper, b);
                    scatter(la, lb, k);
                    scatter(ua, ub, k);
                    scatter(la, ub, -k);
                    scatter(ua, lb, -k);
                }
        }
        Sparse full(rhs.size(), rhs.size());
        full.setFromTriplets(entries.begin(), entries.end());
        u = factor * bc.prescribed;
        Vector shifted = rhs - full.selfadjointView<Eigen::Lower>() * u;
        if (bc.count) {
            entries.clear();
            Vector x(bc.count);
            for (int j = 0; j < full.outerSize(); ++j)
                if (bc.free[j] >= 0) {
                    x[bc.free[j]] = shifted[j];
                    for (Sparse::InnerIterator it(full, j); it; ++it) {
                        int row = bc.free[it.row()];
                        if (row >= 0) entries.emplace_back(row, bc.free[j], it.value());
                    }
                }
            Sparse reduced(bc.count, bc.count);
            reduced.setFromTriplets(entries.begin(), entries.end());
            if (!analyzed) {
                if (!solver.analyze(reduced)) throw MechError("Composite symbolic factorization failed");
                if (solver.factor_bytes() * 3 + nnz * 48ULL + elements.size() * 4096ULL > budget)
                    throw MechError("Insufficient factorization memory. Reduce mesh size.");
                analyzed = true;
            }
            if (!solver.factorize(reduced) || !solver.solve_in_place(x.data()) || !x.allFinite())
                throw MechError("Singular or unstable structure. Check supports and ply connectivity.");
            // Two refinement passes recover the digits lost to the stiffness contrast of a thin plate.
            Vector wanted(bc.count);
            for (int i = 0; i < u.size(); ++i)
                if (bc.free[i] >= 0) wanted[bc.free[i]] = shifted[i];
            for (int pass = 0; pass < 2; ++pass) {
                Vector fix = wanted - reduced.selfadjointView<Eigen::Lower>() * x;
                if (!solver.solve_in_place(fix.data()) || !fix.allFinite()) break;
                x += fix;
            }
            for (int i = 0; i < u.size(); ++i)
                if (bc.free[i] >= 0) u[i] = x[bc.free[i]];
        }
        reaction = full.selfadjointView<Eigen::Lower>() * u - rhs;
        double error = 0;
        for (int i = 0; i < u.size(); ++i)
            if (bc.free[i] >= 0) error += reaction[i] * reaction[i];
        const double scale = std::max(1., shifted.norm());
        relative_residual = std::sqrt(error) / scale;
        // Rounding alone leaves about this much out of balance when stiff terms cancel.
        const double rounding = 1e-14 * (full.diagonal().cwiseAbs().cwiseProduct(u.cwiseAbs())).norm() / scale;
        residual_limit = std::clamp(rounding, 1e-7, 1e-5);
        if (!reaction.allFinite() || !std::isfinite(relative_residual))
            throw MechError("Excessive equilibrium residual");
    }

    bool update() {
        double change = 0;
        artificial_ratio = 0;
        for (size_t i = 0; i < elements.size(); ++i) {
            auto& e = elements[i];
            auto& cell = mesh.solids[i];
            auto& p = plies[cell.ply];
            for (int g = 0; g < 4; ++g) {
                auto& q = e.points[g];
                Six target = q.target(p, e.end, e.strain(gauss(g), u) - factor * p.thermal);
                artificial_ratio = std::max(artificial_ratio, residual * q.failed_ratio);
                change = std::max(change, (target - q.damage).cwiseAbs().maxCoeff());
                q.damage = target;
            }
        }
        for (size_t i = 0; i < interfaces.size(); ++i) {
            auto& j = mesh.joints[i];
            for (int g = 0; g < samples; ++g) {
                auto& ip = interfaces[i][g];
                Vec jump = Vec::Zero();
                const Six n = shape(g);
                for (int a = 0; a < 6; ++a)
                    jump += n[a] * (u.segment<3>(3 * node(j.upper, a)) - u.segment<3>(3 * node(j.lower, a)));
                double target = ip.target(laws[i], j.lower.normal, jump);
                if (ip.closed != (ip.opening < 0) && target > 0 && std::abs(ip.opening) > 1e-13)
                    change = 1;
                ip.closed = ip.opening < 0;
                change = std::max(change, std::abs(ip.damage - target));
                ip.damage = target;
                if (ip.damage == 1) {
                    const auto& law = laws[i];
                    artificial_ratio = std::max(
                        artificial_ratio,
                        residual * law.K *
                            std::hypot(std::max(0., ip.opening) / law.normal, ip.slip / law.shear));
                }
            }
        }
        if (change > 1e-9) return false;
        for (auto& e : elements)
            for (auto& q : e.points) q.committed = q.damage;
        for (auto& q : interfaces)
            for (auto& ip : q) ip.committed = ip.damage;
        return true;
    }

    json reactions() const {
        json groups = json::array();
        for (const auto& group : bc.constraints) {
            Vec sum = Vec::Zero();
            for (int k : group) sum[k % 3] += reaction[k];
            groups.push_back(xyz(sum));
        }
        return groups;
    }

    double diagonal() const {
        Vec lo = mesh.points[0], hi = lo;
        for (const auto& x : mesh.points) lo = lo.cwiseMin(x), hi = hi.cwiseMax(x);
        return (hi - lo).norm();
    }

    // Highest demand found so far for one criterion. Index 1 means the first ply or interface fails.
    struct Peak {
        double index = 0;
        const char* mode = "";
        size_t element = 0;
        Bary at = Bary::Zero();
    };
    static constexpr const char* criteria[] = {"max_stress", "tsai_wu", "interlaminar_onset"};

    // Undamaged stress at a point of an element, in ply axes.
    Six effective(size_t i, const Bary& at) const {
        const auto& p = plies[mesh.solids[i].ply];
        return p.C * (elements[i].strain(at, u) - factor * p.thermal);
    }

    // The corners lie on the bottom and top of each ply, where bending stress is highest.
    static Bary probe(int k) { return k < 4 ? gauss(k) : Bary(Bary::Unit(k - 4)); }

    std::vector<std::array<Peak, 3>> demand() const {
        std::vector<std::array<Peak, 3>> out(plies.size());
        for (size_t i = 0; i < elements.size(); ++i) {
            const int ply = mesh.solids[i].ply;
            for (int k = 0; k < 8; ++k) {
                const Bary at = probe(k);
                const Six stress = effective(i, at);
                for (const auto& f : plies[ply].surfaces) {
                    const double index = 1 / f.factor(Six::Zero(), stress);
                    for (int c = 0; c < 3; ++c) {
                        auto& peak = out[ply][c];
                        if (std::string_view(f.criterion) == criteria[c] && index > peak.index)
                            peak = {index, f.mode, i, at};
                    }
                }
            }
        }
        return out;
    }

    Vec position(size_t i, const Bary& at) const {
        Vec x = Vec::Zero();
        for (int k = 0; k < 4; ++k) x += at[k] * mesh.points[mesh.solids[i].nodes[k]];
        return x;
    }

    json failure() const {
        const auto peaks = demand();
        json rows = json::object(), governing = nullptr;
        double worst = 0;
        auto add = [&](const char* name, double index, json where) {
            rows[name] = where;
            rows[name]["index"] = index;
            rows[name]["safety_factor"] = index > 0 ? json(1 / index) : json();
            if (index > worst) {
                worst = index;
                governing = rows[name];
                governing["criterion"] = name;
            }
        };
        for (int c = 0; c < 3; ++c) {
            size_t ply = 0;
            for (size_t p = 1; p < peaks.size(); ++p)
                if (peaks[p][c].index > peaks[ply][c].index) ply = p;
            const auto& peak = peaks[ply][c];
            json where = json::object();
            if (peak.index > 0)
                where = {{"ply", ply + 1}, {"mode", peak.mode}, {"at_mm", xyz(position(peak.element, peak.at))}};
            add(criteria[c], peak.index, where);
        }
        if (!interfaces.empty()) {
            double index = 0;
            json where = json::object();
            for (size_t i = 0; i < interfaces.size(); ++i)
                for (int g = 0; g < samples; ++g)
                    if (interfaces[i][g].onset > index) {
                        index = interfaces[i][g].onset;
                        const auto& l = mesh.joints[i].lower;
                        Vec at = Vec::Zero();
                        for (int a = 0; a < 3; ++a) at += sample(g)[a] * mesh.points[l.nodes[a]];
                        where = {{"plies", {l.ply + 1, mesh.joints[i].upper.ply + 1}}, {"at_mm", xyz(at)}};
                    }
            add("interface_onset", index, where);
        }
        return {{"load_factor", factor}, {"index", worst},
                {"safety_factor", worst > 0 ? json(1 / worst) : json()},
                {"governing", governing}, {"criteria", rows}};
    }

    // Zienkiewicz-Zhu estimate: the energy of the difference between the solved stress and the
    // same stress averaged at each ply node, as a percentage of the total strain energy norm.
    double mesh_error_pct() const {
        std::vector<Six> sum(mesh.points.size(), Six::Zero());
        std::vector<double> volume(mesh.points.size(), 0);
        auto corners = [&](size_t i) {
            Eigen::Matrix<double, 6, 4> c;
            for (int k = 0; k < 4; ++k) c.col(k) = effective(i, Bary::Unit(k));
            return c;
        };
        for (size_t i = 0; i < elements.size(); ++i) {
            const auto c = corners(i);
            for (int k = 0; k < 4; ++k) {
                const int n = elements[i].nodes[k];
                sum[n] += elements[i].volume * c.col(k);
                volume[n] += elements[i].volume;
            }
        }
        double error = 0, energy = 0;
        for (size_t i = 0; i < elements.size(); ++i) {
            const auto& e = elements[i];
            const auto& compliance = plies[mesh.solids[i].ply].compliance;
            const auto c = corners(i);
            Eigen::Matrix<double, 6, 4> smooth;
            for (int k = 0; k < 4; ++k) smooth.col(k) = sum[e.nodes[k]] / volume[e.nodes[k]];
            for (int g = 0; g < 4; ++g) {
                const Six stress = c * gauss(g), gap = smooth * gauss(g) - stress;
                error += e.volume / 4 * gap.dot(compliance * gap);
                energy += e.volume / 4 * stress.dot(compliance * stress);
            }
        }
        return error > 0 ? 100 * std::sqrt(error / (energy + error)) : 0;
    }

    json summary(const json& failing) const {
        double damage = 0, delam = 0, area = 0, disp = 0;
        for (int i = 0; i < u.size(); i += 3) disp = std::max(disp, u.segment<3>(i).norm());
        for (const auto& e : elements)
            for (const auto& q : e.points) damage = std::max(damage, q.damage.maxCoeff());
        for (size_t i = 0; i < interfaces.size(); ++i)
            for (int g = 0; g < samples; ++g) {
                delam = std::max(delam, interfaces[i][g].damage);
                if (interfaces[i][g].damage >= 1) area += mesh.joints[i].lower.area * weight(g);
            }
        return {{"max_displacement_mm", disp},
                {"max_effective_ratio", failing.at("criteria").at("max_stress").at("index")},
                {"safety_factor", failing.at("safety_factor")},
                {"max_ply_damage", damage},    {"max_interface_damage", delam},
                {"separated_area_mm2", area},  {"relative_residual", relative_residual}};
    }

    json report(bool detail) const {
        json out = {{"ok", true},
                    {"schema", "aicad.composite_fea/1"},
                    {"summary", summary(failure())},
                    {"reactions", reactions()},
                    {"mass_g", mass},
                    {"mesh_quality",
                     {{"nodes", mesh.points.size()},
                      {"tet4", elements.size()},
                      {"element", "ten-node tetrahedron"},
                      {"interface_triangles", interfaces.size()},
                      {"min_volume_mm3", min_volume},
                      {"max_edge_mm", max_edge}}},
                    {"provenance",
                     {{"solver", "chudware/fea_composite"},
                      {"governor", {{"budget_bytes", budget}, {"factor_bytes", solver.factor_bytes()}}},
                      {"residual_stiffness_fraction", residual}}}};
        auto& peaks = out["ply_peaks"] = json::array();
        const auto worst = demand();
        std::vector<double> damage(plies.size(), 0);
        for (size_t i = 0; i < elements.size(); ++i) {
            const auto& e = elements[i];
            const int p = mesh.solids[i].ply;
            Six stress = Six::Zero(), harm = Six::Zero();
            for (const auto& q : e.points) {
                stress += q.stress / 4;
                harm = harm.cwiseMax(q.damage);
            }
            damage[p] = std::max(damage[p], harm.maxCoeff());
            if (detail)
                out["elements"].push_back({{"nodes", e.nodes},
                                           {"ply", p + 1},
                                           {"stress_mpa", six(stress)},
                                           {"damage", six(harm)},
                                           {"fiber", xyz(e.frame.col(0))},
                                           {"normal", xyz(e.frame.col(2))}});
        }
        for (size_t p = 0; p < plies.size(); ++p) {
            const auto& peak = worst[p][0];
            const auto& e = elements[peak.element];
            // The integration point nearest the peak carries its damage state.
            Eigen::Index near;
            peak.at.maxCoeff(&near);
            const Six stress = e.points[near].stiffness(plies[p]) *
                               (e.strain(peak.at, u) - factor * plies[p].thermal);
            peaks.push_back({{"ply", p + 1},
                             {"element", peak.element},
                             {"at_mm", xyz(position(peak.element, peak.at))},
                             {"effective_ratio", peak.index},
                             {"tsai_wu_index", worst[p][1].index},
                             {"mode", peak.mode},
                             {"stress_mpa", six(stress)},
                             {"fiber", xyz(e.frame.col(0))},
                             {"normal", xyz(e.frame.col(2))},
                             {"max_damage", damage[p]}});
        }
        if (detail)
            for (size_t i = 0; i < mesh.points.size(); ++i)
                out["nodes"].push_back({{"point_mm", xyz(mesh.points[i])},
                                        {"displacement_mm", xyz(u.segment<3>(3 * i))},
                                        {"reaction_n", xyz(reaction.segment<3>(3 * i))}});
        std::map<Pair, json> joint_peaks;
        for (size_t i = 0; i < interfaces.size(); ++i) {
            const auto& j = mesh.joints[i];
            Pair key{j.lower.ply + 1, j.upper.ply + 1};
            auto& peak = joint_peaks[key];
            for (int g = 0; g < samples; ++g) {
                const auto& ip = interfaces[i][g];
                Vec at = Vec::Zero();
                for (int a = 0; a < 3; ++a) at += sample(g)[a] * mesh.points[j.lower.nodes[a]];
                json row = {{"plies", {key.first, key.second}},
                            {"at_mm", xyz(at)},
                            {"damage", ip.damage},
                            {"onset_ratio", ip.onset},
                            {"opening_mm", ip.opening},
                            {"slip_mm", ip.slip},
                            {"traction_mpa", xyz(ip.traction)}};
                if (peak.is_null() || ip.damage > peak["damage"] ||
                    (ip.damage == peak["damage"] &&
                     ip.traction.norm() > vector3(peak.at("traction_mpa")).norm()))
                    peak = row;
                if (detail) {
                    Vec mean = Vec::Zero();
                    const Six n = shape(g);
                    for (int a = 0; a < 6; ++a)
                        mean += .5 * n[a] *
                                (u.segment<3>(3 * node(j.lower, a)) + u.segment<3>(3 * node(j.upper, a)));
                    row["displacement_mm"] = xyz(mean);
                    out["interface_points"].push_back(std::move(row));
                }
            }
        }
        out["interface_peaks"] = json::array();
        for (auto& item : joint_peaks) out["interface_peaks"].push_back(std::move(item.second));
        return out;
    }
};

json solve(const json& study, const SimCancelToken& token) {
    fields(study, {"mesh", "plies", "reference", "constraints", "loads", "interfaces", "custom_cards",
                   "load_factors", "delta_t_c", "detail", "job_id"});
    check_finite(study);
    const auto& specs = study.at("plies");
    if (!specs.is_array() || specs.empty() || specs.size() > 128)
        throw MechError("Expected 1..128 plies");
    const auto custom = study.value("custom_cards", json::object());
    if (!custom.is_object()) throw MechError("Invalid custom_cards");
    const double dt = study.contains("delta_t_c") ? number(study, "delta_t_c") : 0;
    const auto& mesh = study.at("mesh");
    const bool swept = mesh.contains("triangles");
    json cards = json::object();
    std::vector<Ply> plies;
    for (const auto& spec : specs) {
        fields(spec,
               {"material", "angle_deg", "normal", "thickness_mm", "fracture_n_mm", "damage_source"});
        if (swept ? spec.contains("normal") : spec.contains("thickness_mm"))
            throw MechError("Use thickness_mm for a skin or normal for volume tets");
        auto name = label(spec, "material");
        if (!cards.contains(name)) cards[name] = resolve(name, custom);
        plies.push_back(ply_data(spec, cards.at(name).at("mechanical"), dt));
    }
    for (const auto& item : custom.items())
        if (!cards.contains(item.key()) || !materials::resolve_key(item.key()).empty())
            throw MechError("Unused or shadowing custom card: " + item.key());
    const json factors = study.value("load_factors", json::array({1.}));
    if (!factors.is_array() || factors.empty() || factors.size() > 200)
        throw MechError("Expected 1..200 load factors");
    const auto solid = make_mesh(mesh, specs);
    Model model(solid, plies, study);
    json history = json::array(), failing = nullptr;
    double mesh_error = -1;
    for (const auto& value : factors) {
        if (!value.is_number()) throw MechError("Non-numeric load factor");
        double factor = value.get<double>();
        int iterations = 0;
        while (true) {
            if (token && token->load())
                return {{"ok", false}, {"error", "Composite solve cancelled"}, {"code", "cancelled"}};
            if (++iterations > 100)
                return {{"ok", false},
                        {"code", "nonconvergence"},
                        {"failed_factor", factor},
                        {"history", history},
                        {"error",
                         "Damage iteration did not converge. Reduce increments or use displacement "
                         "control."}};
            model.equilibrium(factor);
            const bool converged = model.update();
            if (converged || model.relative_residual > model.residual_limit) {
                // A fully separated structure can still have a nonsingular numerical
                // stiffness. Refuse apparent equilibrium supported by that floor.
                if (model.artificial_ratio > 1e-4)
                    return {{"ok", false},
                            {"code", "loss_of_capacity"},
                            {"history", history},
                            {"failed_factor", factor},
                            {"error",
                             "Residual stiffness carries significant load after failure. Use "
                             "displacement control."}};
                if (model.relative_residual > model.residual_limit)
                    return {{"ok", false},
                            {"code", "nonconvergence"},
                            {"history", history},
                            {"failed_factor", factor},
                            {"error", "Excessive equilibrium residual"}};
                break;
            }
        }
        // Judge the mesh on the first step that carries load, before any ply softens.
        if (mesh_error < 0 && model.u.cwiseAbs().maxCoeff() > 0) {
            mesh_error = model.mesh_error_pct();
            // Averaging needs neighbours: a few large elements can agree with each other and all be wrong.
            const bool sparse = mesh_error > 1 && model.max_edge > .35 * model.diagonal();
            if (mesh_error > mesh_error_limit_pct || sparse) {
                char text[320];
                std::snprintf(text, sizeof text,
                              "Mesh too coarse: %s (estimated stress error %.0f%%, limit %.0f%%). No stress, "
                              "deflection or safety factor is reported. Raise refinements (or lower "
                              "mesh_size_mm), then layers_per_ply, and run again.",
                              sparse ? "too few elements to judge the result" : "stress jumps between elements",
                              mesh_error, mesh_error_limit_pct);
                return {{"ok", false}, {"code", "mesh_not_converged"}, {"error", text},
                        {"mesh_error_pct", mesh_error}, {"mesh_error_limit_pct", mesh_error_limit_pct},
                        {"tetrahedra", solid.solids.size()}};
            }
        }
        const json now = model.failure();
        if (failing.is_null() || now.at("index") > failing.at("index")) failing = now;
        json step = model.summary(now);
        step["factor"] = factor;
        step["iterations"] = iterations;
        step["reactions"] = model.reactions();
        history.push_back(std::move(step));
    }
    auto out = model.report(study.value("detail", false));
    const double index = failing.at("index").get<double>();
    out["failure"] = failing;
    out["limit_reached"] = index >= 1;
    out["verdict"] = index >= 1 ? "limit_reached" : index > 0 ? "below_checked_limits" : "no_load";
    out["mesh_error_pct"] = std::max(0., mesh_error);
    json not_checked = {"buckling and large deflection", "bearing, pull-through, bolt contact and joints",
                        "impact damage", "fatigue and creep", "moisture and hot/wet strength loss",
                        "ply drops, wrinkles, voids and fiber drape"};
    if (model.interfaces.empty())
        not_checked.push_back("delamination growth: no ply interface is modelled");
    if (dt == 0 && plies.size() > 1) not_checked.push_back("cure stress: delta_t_c is zero");
    out["not_checked"] = not_checked;
    out["warnings"] = model.warnings;
    out["history"] = std::move(history);
    out["materials"] = std::move(cards);
    out["plies"] = specs;
    out["interfaces"] = study.value("interfaces", json::array());
    out["provenance"]["mesher"] = swept ? "layered-triangle-sweep" : "conforming-tet";
    out["provenance"]["reference"] = study.at("reference");
    out["provenance"]["delta_t_c"] = dt;
    out["limitations"] =
        "Small strain, ten-node tetrahedra. Only plies with fracture_n_mm soften. "
        "Separation is limited to declared interfaces. below_checked_limits is not a pass: see "
        "not_checked. Stress at clamped edges, free edges and load edges rises without limit as the mesh "
        "is refined. Check refinement, load steps and material calibration.";
    check_finite(out);
    return out;
}
}  // namespace composite

nlohmann::json fea_run_composite(const nlohmann::json& study) {
    using nlohmann::json;
    try {
        struct Job {
            std::string id;
            SimCancelToken token;
            ~Job() { sim_job_unregister(id, token); }
        };
        auto id = study.value("job_id", std::string{});
        Job job{id, sim_job_register(id)};
        return composite::solve(study, job.token);
    } catch (const mechanical::MechError& e) {
        return {{"ok", false}, {"error", e.what()}};
    } catch (const json::exception& e) {
        return {{"ok", false}, {"code", "invalid_input"}, {"error", e.what()}};
    }
}
}  // namespace chudware::sim

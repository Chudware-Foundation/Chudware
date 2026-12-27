#include "sim/shaken_welds.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

#include "sim/fea_element.h"

namespace chudware::sim {
namespace {

using nlohmann::json;
constexpr double kNone = std::numeric_limits<double>::infinity();
constexpr double kPi = 3.14159265358979323846;
constexpr double kDamage = 0.5;   // that a load of changing strength may do to a weld, IIW-1823-07
constexpr double kMostLife = 1e9; // s, as for the metal
constexpr double kMarginal = 0.9; // of what a weld is allowed, as in a static study

using Six = Eigen::Matrix<double, 6, 1>;

json three(const Eigen::Vector3d& v) { return {six_digits(v.x()), six_digits(v.y()), six_digits(v.z())}; }

// The stress straight across a plane, from xx, yy, zz, xy, yz, xz.
Six across_plane(const Eigen::Vector3d& n) {
    Six out;
    out << n.x() * n.x(), n.y() * n.y(), n.z() * n.z(), 2.0 * n.x() * n.y(), 2.0 * n.y() * n.z(), 2.0 * n.x() * n.z();
    return out;
}

// The worst spot of a weld for cracks.
struct Crack {
    const char* where = "";
    Eigen::Vector3d at = Eigen::Vector3d::Zero();
    double range = 0.0, fat = 0.0;  // MPa; under random shaking the range is that of `sigmas`
    double endures = kNone;         // the range for 10 million cycles over this one
    double cycles = kNone, hz = 0.0;
    double life = kNone;            // s of random shaking, or sweeps of a sine
};

Eigen::Index faces_of(const WeldSpots& weld) { return static_cast<Eigen::Index>(weld.throat.size()) * (weld.butt ? 2 : 1); }

}  // namespace

WeldsWhileShaken welds_while_shaken(std::vector<WeldSpots> spots, const ShakenPart& part) {
    WeldsWhileShaken out;
    out.E_mpa = part.E_mpa;
    Eigen::Index edges = 0, faces = 0;
    std::vector<std::uint8_t> read(part.points.size() / 3, 0);
    for (const WeldSpots& weld : spots) {
        edges += static_cast<Eigen::Index>(weld.edge.size()), faces += faces_of(weld);
        for (const WeldSpots::Edge& e : weld.edge)
            for (const auto& [node, share] : e.stress) read[static_cast<std::size_t>(node)] = 1;
    }
    // Only the elements around the nodes that are read.
    std::vector<int> tets;
    FeaMaterials materials;
    materials.materials = part.materials.materials;
    for (std::size_t e = 0; e < part.tets.size() / 10; ++e) {
        const int* t = &part.tets[e * 10];
        if (std::none_of(t, t + 10, [&](int n) { return read[static_cast<std::size_t>(n)] != 0; })) continue;
        tets.insert(tets.end(), t, t + 10);
        if (!part.materials.elem_material.empty()) materials.elem_material.push_back(part.materials.elem_material[e]);
    }
    const Eigen::Index terms = static_cast<Eigen::Index>(part.freqs_hz.size()) + 1;
    const std::size_t dofs = part.points.size();
    out.edges.setZero(6 * edges, terms);
    out.faces.setZero(3 * faces, terms);
    const auto forces = [&](const double* u) {
        Eigen::VectorXd f(3 * faces);
        Eigen::Index row = 0;
        for (const WeldSpots& weld : spots)
            for (const WeldSpots::Throat& t : weld.throat) {
                const Eigen::Vector3d force = t.force(u), bent = weld.butt ? Eigen::Vector3d(6.0 * t.bending(u) / weld.size * t.normal) : Eigen::Vector3d::Zero();
                f.segment<3>(row) = force + bent, row += 3;
                if (weld.butt) f.segment<3>(row) = force - bent, row += 3;
            }
        return f;
    };
    for (Eigen::Index t = 0; t < terms; ++t) {
        const double* u = t == 0 ? part.steady_shape.data() : part.mode_shapes.data() + static_cast<std::size_t>(t - 1) * dofs;
        out.faces.col(t) = forces(u);
        if (tets.empty()) continue;
        const std::vector<Six> stress = fea_nodal_stress(part.points, tets, part.E_mpa, part.nu, materials, u);
        Eigen::Index row = 0;
        for (const WeldSpots& weld : spots)
            for (const WeldSpots::Edge& e : weld.edge) {
                for (const auto& [node, share] : e.stress) out.edges.block<6, 1>(row, t) += share * stress[static_cast<std::size_t>(node)];
                row += 6;
            }
    }
    if (part.load_shape) out.steady = forces(part.load_shape->data());
    out.spots = std::move(spots);
    return out;
}

double random_weld_life_s(double fatigue_class, double rms_mpa, double per_s) {
    if (!(rms_mpa > 0.0) || !(per_s > 0.0)) return kNone;
    // The peaks a of a narrow band follow Rayleigh, so x = a^2 / (2 rms^2) follows exp(-x), and the range is 2 a. Above the
    // knee of the curve the life falls with its third power, below with its fifth (mechanical::weld_life).
    const double knee = mechanical::weld_life(fatigue_class, 1.0).endures_mpa, widest = 2.0 * std::sqrt(2.0) * rms_mpa;
    const double x = std::pow(knee / widest, 2), root = std::sqrt(x), e = std::exp(-x), half = std::sqrt(kPi) * std::erfc(root);
    // Integrals of x^(3/2) exp(-x) from there on, and of x^(5/2) exp(-x) up to there.
    const double above = 0.75 * half + 1.5 * root * e + x * root * e;
    const double below = std::max(0.0, 15.0 / 8.0 * std::sqrt(kPi) - (2.5 * above + x * x * root * e));
    const double damage = std::pow(widest / fatigue_class, 3) / 2e6 * above + std::pow(widest / knee, 5) / 1e7 * below;
    return damage > 0.0 ? kDamage / (damage * per_s) : kNone;
}

json shaken_welds(const WeldsWhileShaken& welds, const ShakenStress& r, Shaking kind, double sigmas, double lasts,
                  const char* what, std::vector<std::string>& warnings) {
    const auto moment_of = [&](Eigen::Index wave) { return kind == Shaking::Sine && wave >= 0 ? r.waves_hz[static_cast<std::size_t>(wave)] : 0.0; };
    const bool sweeps = kind == Shaking::Sine && !r.waves_cycles.empty(), counted = kind == Shaking::Random || sweeps;
    std::string verdict = "pass";
    const auto lower = [&](const char* to) {
        if (verdict != "fail") verdict = to;
    };
    char text[600];
    json rows = json::array();
    double most_used = 0.0;
    bool coarse = false, tied = false, unknown = false;
    Eigen::Index edge_row = 0, face_row = 0;
    for (const WeldSpots& weld : welds.spots) {
        const Eigen::Index edges = static_cast<Eigen::Index>(weld.edge.size()), faces = faces_of(weld);
        const Eigen::MatrixXcd force = welds.faces.middleRows(face_row, 3 * faces) * r.waves;
        json row = {{"name", weld.name}, {"type", weld.butt ? "butt" : "fillet"}};

        // Its strength, as in a static study.
        double used = -1.0;
        const auto place = [&](Eigen::Index face) -> const WeldSpots::Throat& { return weld.throat[static_cast<std::size_t>(weld.butt ? face / 2 : face)]; };
        const Eigen::VectorXd steady = welds.steady.size() ? Eigen::VectorXd(welds.steady.segment(face_row, 3 * faces)) : Eigen::VectorXd::Zero(3 * faces);
        for (Eigen::Index k = 0; k < faces; ++k) {
            const WeldSpots::Throat& at = place(k);
            const Eigen::Matrix3d across = at.normal * at.normal.transpose();
            const Eigen::Matrix3d as_stress = (weld.butt ? Eigen::Matrix3d(across + std::sqrt(3.0) * (Eigen::Matrix3d::Identity() - across))
                                                         : Eigen::Matrix3d::Identity()) / weld.size;
            const Eigen::Vector3d rest = steady.segment<3>(3 * k);
            const Eigen::MatrixXcd own = force.middleRows(3 * k, 3);
            Eigen::Index wave = -1, any = -1;
            const double beside = longest(as_stress * own, as_stress * rest, kind, sigmas, wave);
            const double stress = weld.butt ? beside : beside / mechanical::kThroat;
            const double share = std::max(stress / weld.allowed, beside / weld.base_allowed);
            if (!(share > used)) continue;
            used = share;
            // Without the bending: what both faces have in common.
            const Eigen::Index other = weld.butt ? k ^ 1 : k;
            const Eigen::MatrixXcd force_only = 0.5 * (own + force.middleRows(3 * other, 3));
            const Eigen::Vector3d rest_only = 0.5 * (rest + Eigen::Vector3d(steady.segment<3>(3 * other)));
            row.update({{"used", six_digits(used)}, {"weld_stress_mpa", six_digits(stress)}, {"weld_allowed_mpa", six_digits(weld.allowed)},
                        {"base_stress_mpa", six_digits(beside)}, {"base_allowed_mpa", six_digits(weld.base_allowed)},
                        {"force_per_length_n_mm", six_digits(longest(force_only, rest_only, kind, sigmas, any))}, {"at_mm", three(at.at)}});
            if (!weld.butt) row["leg_needed_mm"] = six_digits(weld.size * used);
            if (kind == Shaking::Sine) row["at_hz"] = six_digits(moment_of(wave));
        }
        if (faces > 0) tied = true, most_used = std::max(most_used, used);
        if (used > 1.0) {
            lower("fail");
            std::snprintf(text, sizeof text, "weld_overloaded: under %s %s carries %.3g times what it is allowed. %s", what, weld.name.c_str(), used,
                          weld.butt ? "Use a deeper or longer weld, or thicker parts." : "Use a larger leg, or more length.");
            warnings.push_back(text);
        } else if (used > kMarginal) {
            lower("marginal");
        }

        // Its life. One shock tires nothing.
        if (kind != Shaking::Shock && !weld.aluminum && welds.E_mpa < 170000.0) {
            row["note"] = "There are no fatigue data here for welds in this metal, only for steel and aluminum.";
            unknown = true;
        } else if (kind != Shaking::Shock) {
            Crack worst;
            // `mpa` is how far the stress swings to one side: in each wave of a sine, or the root mean square of a random one.
            // `life_sweeps`: how many sweeps the spot stands, if the sine sweeps.
            const auto see = [&](double mpa, double per_s, double fat, const char* where, const Eigen::Vector3d& at, double life_sweeps = kNone) {
                const double range = 2.0 * mpa * (kind == Shaking::Random ? sigmas : 1.0);
                if (!(range > 0.0)) return;
                const mechanical::WeldLife life = mechanical::weld_life(fat, range);
                const double own = kind == Shaking::Random ? random_weld_life_s(fat, mpa, per_s) : life_sweeps;
                const bool sooner = counted ? own < worst.life : life.endures_mpa / range < worst.endures;
                if (sooner) worst = {where, at, range, fat, life.endures_mpa / range, life.cycles, per_s, own};
            };
            // `parts` has a row for each direction that adds to the swing, `rates` the same of what changes per second.
            const auto each = [&](const Eigen::MatrixXcd& parts, const Eigen::MatrixXd& rates, double fat, const char* where, const Eigen::Vector3d& at) {
                if (kind == Shaking::Random) {
                    const double rms = parts.norm();
                    return see(rms, rms > 0.0 ? rates.norm() / rms : 0.0, fat, where, at);
                }
                Eigen::VectorXd swing(parts.cols());
                double damage = 0.0;
                for (Eigen::Index w = 0; w < parts.cols(); ++w) {
                    Eigen::Index only = -1;
                    swing[w] = parts.rows() == 1 ? std::abs(parts(0, w)) : longest(parts.col(w), Eigen::Vector3d::Zero(), kind, sigmas, only);
                    if (!sweeps) see(swing[w], moment_of(w), fat, where, at);
                    else if (swing[w] > 0.0) damage += r.waves_cycles[static_cast<std::size_t>(w)] / mechanical::weld_life(fat, 2.0 * swing[w]).cycles;
                }
                Eigen::Index most = 0;
                if (sweeps && swing.maxCoeff(&most) > 0.0) see(swing[most], moment_of(most), fat, where, at, kDamage / damage);
            };
            const mechanical::WeldClasses classes = mechanical::weld_structural_classes(weld.aluminum, weld.butt);
            const Eigen::MatrixXcd stress = welds.edges.middleRows(edge_row, 6 * edges) * r.waves;
            const Eigen::MatrixXd rate = kind == Shaking::Random ? Eigen::MatrixXd(welds.edges.middleRows(edge_row, 6 * edges) * r.waves_rate) : Eigen::MatrixXd();
            for (Eigen::Index k = 0; k < edges; ++k) {
                const WeldSpots::Edge& e = weld.edge[static_cast<std::size_t>(k)];
                coarse = coarse || e.coarse;
                const double loss = weld_thickness_factor(e.thickness, weld.butt);
                const auto toward = [&](const Eigen::Vector3d& n, double fat, const char* where) {
                    const Six s = across_plane(n);
                    const Eigen::MatrixXcd parts = s.transpose() * stress.middleRows(6 * k, 6);
                    each(parts, rate.size() ? Eigen::MatrixXd(s.transpose() * rate.middleRows(6 * k, 6)) : Eigen::MatrixXd(), fat, where, e.at);
                };
                // A pull within 60 degrees of square to the weld opens its edge.
                for (int degrees = -60; degrees <= 60; degrees += 10) {
                    const double a = degrees * kPi / 180.0;
                    toward(std::cos(a) * e.across + std::sin(a) * e.along, loss * classes.edge, "at the edge of the weld");
                }
                toward(e.along, loss * classes.lengthwise, "across the weld");
            }
            if (!weld.butt || !weld.through) {
                const double throat = weld.size * (weld.butt ? 1.0 : mechanical::kThroat);
                const Eigen::MatrixXd swings = kind == Shaking::Random ? Eigen::MatrixXd(welds.faces.middleRows(face_row, 3 * faces) * r.waves_rate) : Eigen::MatrixXd();
                for (Eigen::Index k = 0; k < faces; ++k)
                    each(force.middleRows(3 * k, 3) / throat, swings.size() ? Eigen::MatrixXd(swings.middleRows(3 * k, 3) / throat) : Eigen::MatrixXd(),
                         classes.throat, "through the weld", place(k).at);
            }
            if (edges == 0) {
                row["note"] = "The stress beside this weld could not be read: the parts are too small there for its size, or the mesh is too coarse.";
                unknown = true;
            }
            if (worst.range > 0.0) {
                json crack = {{"where", worst.where}, {"at_mm", three(worst.at)}, {"stress_range_mpa", six_digits(worst.range)},
                              {"fatigue_class_mpa", six_digits(worst.fat)}, {"endurance_fos", six_digits(std::min(worst.endures, 15.0))}};
                std::string when;
                if (kind == Shaking::Sine) {
                    crack["at_hz"] = six_digits(worst.hz), crack["cycles"] = six_digits(std::min(worst.cycles, 1e12));
                    std::snprintf(text, sizeof text, "after about %.2g cycles, %.2g s at %.4g Hz", worst.cycles, worst.cycles / worst.hz, worst.hz);
                    when = text;
                }
                if (counted) {
                    const double life = std::min(worst.life, kMostLife);
                    crack[sweeps ? "life_sweeps" : "life_s"] = six_digits(life);
                    when = sweeps ? after_sweeps(life) : "after about " + two_digits(life) + " s";
                    if (lasts > 0.0) {
                        crack["life_factor"] = six_digits(life / lasts);
                        std::snprintf(text, sizeof text, ", %s times as %s, and it should last %.0f times as %s", two_digits(life / lasts).c_str(),
                                      sweeps ? "many as there are" : "long as it shakes", kLives, sweeps ? "many" : "long");
                        when += text;
                    }
                }
                row["crack"] = std::move(crack);
                const bool enough = counted && lasts > 0.0 && worst.life >= kLives * lasts;
                if (worst.endures < 1.0 && !enough) {
                    lower(counted && lasts > 0.0 && worst.life < lasts ? "fail" : "marginal");
                    warnings.push_back(std::string("weld_cracks: under ") + what + " " + weld.name + " cracks " + worst.where + " " + when +
                                       ". Make the weld or the parts thicker, or move the weld to where the stress is lower.");
                }
            }
        }
        rows.push_back(std::move(row));
        edge_row += 6 * edges, face_row += 3 * faces;
    }
    if (coarse)
        warnings.push_back("weld_life_coarse: the elements beside a weld are larger than the distance at which its stress is read, so its "
                           "life can be far off. Use elements of at most 0.4 of the plate thickness");
    std::string line = verdict == "fail" ? "The welds are not strong enough." : verdict == "marginal" ? "The welds hold with little margin." : "The welds hold.";
    if (unknown) {
        lower("marginal");
        line += " How long at least one of them lasts is not known.";
    }
    if (tied) {
        std::snprintf(text, sizeof text, " The hardest-worked one uses %.3g %% of what it is allowed.", 100.0 * most_used);
        line += text;
    }
    json not_checked = json::array({"a crack from the root of a weld on one side only", "cracks and other flaws that are there already"});
    if (!tied) not_checked.insert(not_checked.begin(), "the weld itself, because the parts are modelled as one piece");
    return {{"verdict", verdict}, {"headline", line}, {"welds", rows}, {"not_checked", not_checked}};
}

}  // namespace chudware::sim

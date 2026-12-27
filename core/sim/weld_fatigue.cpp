// core/sim/weld_fatigue.cpp — see FeaWelds::sites and weld_lives in fea_welds.h.
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <set>

#include "sim/fea_welds.h"
#include "sim/stress_field.h"

namespace chudware::sim {
namespace {

using mechanical::fmt;
using nlohmann::json;
using Eigen::Vector3d;

// IIW-1823-07: structural stress at the weld edge, read at 0.4 and 1.0 of the thickness (6.2.1.3).
constexpr double kNearRead = 0.4, kFarRead = 1.0;
constexpr double kThickest = 25.0;  // mm; thicker plates are read this close, and lose strength
constexpr std::size_t kStations = 40;  // along one weld

json list(const Vector3d& v) { return {v.x(), v.y(), v.z()}; }
Vector3d vec(const json& v) { return {v[0].get<double>(), v[1].get<double>(), v[2].get<double>()}; }

// 93,000 or 9.2 million: a life is no more exact than that.
std::string cycles_text(double n) {
    if (n >= 1e6) return fmt(n / 1e6, 2) + " million";
    const double unit = std::pow(10.0, std::max(0.0, std::floor(std::log10(std::max(n, 1.0))) - 1.0));
    std::string digits = std::to_string(static_cast<long long>(std::round(n / unit) * unit));
    if (digits.size() > 3) digits.insert(digits.size() - 3, ",");
    return digits.size() > 7 ? "1 million" : digits;
}

Vector3d point_at(const WeldSpec& s, double at, Vector3d& along) {
    std::size_t i = 1;
    while (i + 1 < s.path.size() && at > s.at[i]) ++i;
    along = (s.path[i] - s.path[i - 1]).normalized();
    return s.path[i - 1] + along * (at - s.at[i - 1]);
}

}  // namespace

double weld_thickness_factor(double thickness_mm, bool butt) {
    return thickness_mm > kThickest ? std::pow(kThickest / thickness_mm, butt ? 0.2 : 0.3) : 1.0;
}

std::vector<WeldSpots> FeaWelds::spots(const ContactCandidateSet& pairs) const {
    // The faces of the parts: triangles that belong to one element only.
    struct Triangle {
        std::array<int, 3> corner;
        int opposite, count;
    };
    static constexpr int kFaces[4][4] = {{0, 1, 2, 3}, {0, 1, 3, 2}, {0, 2, 3, 1}, {1, 2, 3, 0}};
    StressField field(points_, elements_, {});
    std::vector<WeldSpots> out;
    for (std::size_t w = 0; w < welds_.size(); ++w) {
        const WeldSpec& s = specs_[w];
        const Weld& weld = welds_[w];
        const double reach = 1.5 * std::max(s.size, weld.h);
        std::map<std::array<int, 3>, Triangle> triangles;
        for (std::size_t e = 0; e < centres_.size(); ++e) {
            const Vector3d& c = centres_[e];
            if ((c - c.cwiseMax(weld.low).cwiseMin(weld.high)).norm() > reach + 2.0 * weld.h || !in_part(weld, e)) continue;
            for (const auto& f : kFaces) {
                const int* t = &elements_[e * stride_];
                const std::array<int, 3> corner{t[f[0]], t[f[1]], t[f[2]]};
                std::array<int, 3> key = corner;
                std::sort(key.begin(), key.end());
                ++triangles.try_emplace(key, Triangle{corner, t[f[3]], 0}).first->second.count;
            }
        }
        const Vector3d room = Vector3d::Constant(s.size + 3.0 * kThickest);
        field.open(weld.low - room, weld.high + room);

        WeldSpots row;
        row.name = s.name, row.butt = s.butt, row.size = s.size, row.aluminum = weld.haz.aluminum, row.tied = !weld.ties.empty();
        row.allowed = allowed(w), row.base_allowed = base_allowed(w);
        double thickest = 0.0;
        const double length = s.at.back(), step = std::max({s.size, weld.h, length / static_cast<double>(kStations)});
        const int steps = std::max(2, static_cast<int>(std::ceil(length / step)));
        for (int k = 0; k <= steps; ++k) {
            const bool first = k == 0, last = k == steps;
            Vector3d along;
            const double at = length * k / steps;
            const Vector3d p = point_at(s, at, along);
            // The plates that meet here, by the directions they face.
            std::vector<std::pair<Vector3d, int>> plates;  // outward normal, a node of the part
            for (const auto& [key, t] : triangles) {
                if (t.count != 1) continue;
                const Vector3d a = field.at(t.corner[0]), b = field.at(t.corner[1]), c = field.at(t.corner[2]);
                const Vector3d middle = (a + b + c) / 3.0;
                if ((middle - p).norm() > reach) continue;
                Vector3d n = (b - a).cross(c - a).normalized();
                if (n.dot(field.at(t.opposite) - a) > 0.0) n = -n;
                if (std::abs(n.dot(p - middle)) > 0.1 * s.size + 0.05 * weld.h || std::abs(n.dot(along)) > 0.2) continue;
                if (std::none_of(plates.begin(), plates.end(), [&](const auto& known) {
                        return known.first.dot(n) > 0.95 && field.part(known.second) == field.part(t.corner[0]);
                    }))
                    plates.push_back({n, t.corner[0]});
            }
            for (const auto& [n, node] : plates) {
                const Vector3d side = n.cross(along).normalized();
                std::vector<std::pair<Vector3d, Vector3d>> ways = {{side, along}, {-side, along}};
                if (first) ways.push_back({-along, side});  // round the end of the weld
                if (last) ways.push_back({along, side});
                for (const auto& [across, line] : ways) {
                    const double small = 0.02 * std::max(weld.h, 0.1 * s.size);
                    // The surface at a distance from the weld line, when that is open to the air.
                    const auto surface = [&, normal = n, d = across](double distance) -> std::optional<Vector3d> {
                        const Vector3d q = p + distance * d;
                        const double most = 0.3 * distance;
                        if (field.inside(q + small * normal) && field.inside(q + most * normal)) return std::nullopt;
                        for (double down = -most; down < most; down += small) {
                            if (!field.inside(q - down * normal)) continue;
                            if (field.inside(q - (down - 2.0 * small) * normal)) return std::nullopt;
                            double out = down - small, in = down;
                            for (int half = 0; half < 8; ++half) {
                                const double middle = 0.5 * (out + in);
                                (field.inside(q - middle * normal) ? in : out) = middle;
                            }
                            return q - in * normal;
                        }
                        return std::nullopt;
                    };
                    const auto beside = surface(1.2 * s.size);
                    if (!beside) continue;  // another part, or the edge of this one
                    double thick = 0.0;
                    const double probe = std::max(0.25 * weld.h, 0.05);
                    while (thick < 3.0 * kThickest && field.inside(*beside - (thick + probe) * n)) thick += probe;
                    double open = thick + probe;
                    for (int half = 0; half < 6; ++half) {
                        const double middle = 0.5 * (thick + open);
                        (field.inside(*beside - middle * n) ? thick : open) = middle;
                    }
                    thick = std::max(thick, small);
                    thickest = std::max(thickest, thick);
                    // A weld through the whole plate has an edge on its back too.
                    const bool back = s.butt && s.size > 0.9 * thick;
                    for (const double depth : back ? std::vector<double>{0.0, thick} : std::vector<double>{0.0}) {
                        NodeShares close, far_off;
                        bool read = false;
                        for (const double t : {std::min(thick, kThickest), 0.5 * std::min(thick, kThickest)}) {
                            const auto a = surface(s.size + kNearRead * t), b = surface(s.size + kFarRead * t);
                            read = a && b && field.read(*a - depth * n, node, close) && field.read(*b - depth * n, node, far_off);
                            if (read) break;
                        }
                        if (!read) {
                            ++row.unread;
                            continue;
                        }
                        constexpr double kOn = kNearRead / (kFarRead - kNearRead);
                        for (auto& [of, share] : close) share *= 1.0 + kOn;
                        for (const auto& [of, share] : far_off) close.push_back({of, -kOn * share});
                        row.edge.push_back({p + s.size * across - depth * n, across, line, thick, kNearRead * thick < 0.5 * weld.h, std::move(close)});
                    }
                }
            }
        }
        if (!weld.ties.empty()) row.throat = throats(w, pairs);
        row.through = !s.butt || s.size > 0.9 * thickest;
        for (std::size_t k = 0; k < points_.size() / 3; ++k) {
            const Vector3d p = field.at(static_cast<int>(k));
            if ((p - p.cwiseMax(weld.low).cwiseMin(weld.high)).norm() > s.size || nearest(w, p).distance > s.size) continue;
            row.nodes.push_back(static_cast<int>(k));
        }
        out.push_back(std::move(row));
    }
    return out;
}

json FeaWelds::sites(const FeaStaticResult& result, const ContactCandidateSet& pairs) const {
    const std::array<const std::vector<double>*, 6> stress = {&result.stress_xx, &result.stress_yy, &result.stress_zz,
                                                              &result.stress_xy, &result.stress_yz, &result.stress_xz};
    json out = json::array();
    for (const WeldSpots& weld : spots(pairs)) {
        json edge = json::array(), throat = json::array();
        for (const WeldSpots::Edge& e : weld.edge) {
            std::vector<double> here(6, 0.0);
            for (const auto& [node, share] : e.stress)
                for (std::size_t k = 0; k < 6; ++k) here[k] += share * (*stress[k])[static_cast<std::size_t>(node)];
            edge.push_back({{"at_mm", list(e.at)}, {"across", list(e.across)}, {"along", list(e.along)}, {"thickness_mm", e.thickness},
                            {"stress", std::move(here)}, {"coarse", e.coarse}});
        }
        for (const WeldSpots::Throat& t : weld.throat)
            throat.push_back({{"at_mm", list(t.at)}, {"force_n_mm", list(t.force(result.displacement.data()))},
                              {"bending_n", list(weld.butt ? Vector3d(t.bending(result.displacement.data()) * t.normal) : Vector3d::Zero())}});
        out.push_back({{"name", weld.name}, {"type", weld.butt ? "butt" : "fillet"}, {"size_mm", weld.size}, {"aluminum", weld.aluminum},
                       {"tied", weld.tied}, {"edge", std::move(edge)}, {"throat", std::move(throat)}, {"nodes", weld.nodes},
                       {"unread", weld.unread}, {"through", weld.through}});
    }
    return out;
}

json weld_lives(const std::vector<WeldState>& states, const std::vector<std::pair<std::size_t, std::size_t>>& ranges, double E_mpa) {
    const json& first = *states.at(0).sites;
    json rows = json::array(), warnings = json::array();
    double shortest = std::numeric_limits<double>::infinity(), endures = shortest;
    std::string where, unread;
    bool coarse = false, missing = false, one_piece = false, butt = false;
    for (std::size_t w = 0; w < first.size(); ++w) {
        const json& weld = first[w];
        const bool aluminum = weld["aluminum"].get<bool>(), is_butt = weld["type"] == "butt";
        json row = {{"name", weld["name"]}, {"type", weld["type"]}};
        if (!aluminum && E_mpa < 170000.0) {
            missing = true;
            row["note"] = "There are no fatigue data here for welds in this metal, only for steel and aluminum.";
            rows.push_back(std::move(row));
            continue;
        }
        butt = butt || is_butt;
        if (weld["unread"].get<int>() > 0 && !weld["edge"].empty())
            unread += (unread.empty() ? "" : " and ") + weld["name"].get<std::string>();
        double life = std::numeric_limits<double>::infinity(), endurance = life;
        std::map<std::string, json> checks;  // the worst spot for each way to crack
        const auto take = [&](double range, double fat, const char* crack, const json& at) {
            if (!(range > 0.0)) return;
            const mechanical::WeldLife found = mechanical::weld_life(fat, range);
            json& check = checks[crack];
            if (check.is_object() && found.cycles >= check["cycles"].get<double>()) return;
            check = {{"crack", crack}, {"at_mm", at}, {"stress_range_mpa", range}, {"fatigue_class_mpa", fat}, {"cycles", found.cycles}};
            if (found.cycles >= life) return;
            life = found.cycles;
            endurance = found.endures_mpa / range;
        };
        const auto& classes = mechanical::weld_structural_classes(aluminum, is_butt);
        for (std::size_t k = 0; k < weld["edge"].size(); ++k) {
            const json& site = weld["edge"][k];
            coarse = coarse || site["coarse"].get<bool>();
            const Vector3d across = vec(site["across"]), along = vec(site["along"]);
            const double thick = site["thickness_mm"].get<double>();
            const double loss = weld_thickness_factor(thick, is_butt);
            for (const auto& [from, to] : ranges) {
                Eigen::Matrix3d change = Eigen::Matrix3d::Zero();
                for (const auto& [state, sign] : {std::pair{from, -1.0}, std::pair{to, 1.0}}) {
                    const json& v = (*states[state].sites)[w]["edge"][k]["stress"];
                    const auto at = [&](int i) { return sign * states[state].factor * v[static_cast<std::size_t>(i)].get<double>(); };
                    Eigen::Matrix3d m;
                    m << at(0), at(3), at(5), at(3), at(1), at(4), at(5), at(4), at(2);
                    change += m;
                }
                // In the plane of the plate. A pull within 60 degrees of square to the weld opens its edge.
                Eigen::Matrix2d plane;
                plane << across.dot(change * across), across.dot(change * along), along.dot(change * across), along.dot(change * along);
                plane(1, 0) = plane(0, 1);
                const Eigen::SelfAdjointEigenSolver<Eigen::Matrix2d> eigen(plane);
                double opens = std::abs(plane(0, 0));
                for (int i = 0; i < 2; ++i)
                    if (std::abs(eigen.eigenvectors().col(i)[0]) >= 0.5) opens = std::max(opens, std::abs(eigen.eigenvalues()[i]));
                take(opens, loss * classes.edge, "at the edge of the weld", site["at_mm"]);
                take(std::abs(plane(1, 1)), loss * classes.lengthwise, "across the weld", site["at_mm"]);
            }
        }
        if (!is_butt || !weld["through"].get<bool>())
            for (std::size_t k = 0; k < weld["throat"].size(); ++k)
                for (const auto& [from, to] : ranges) {
                    const auto change = [&](const char* what) {
                        const auto of = [&](std::size_t state) {
                            return Vector3d(states[state].factor * vec((*states[state].sites)[w]["throat"][k][what]));
                        };
                        return Vector3d(of(to) - of(from));
                    };
                    const double throat = weld["size_mm"].get<double>() * (is_butt ? 1.0 : mechanical::kThroat);
                    const Vector3d even = change("force_n_mm") / throat, bent = 6.0 * change("bending_n") / (throat * throat);
                    take(std::max((even + bent).norm(), (even - bent).norm()), classes.throat, "through the weld", weld["throat"][k]["at_mm"]);
                }
        one_piece = one_piece || (!is_butt && !weld["tied"].get<bool>());
        if (weld["edge"].empty()) {
            missing = true;
            row["note"] = "The stress beside this weld could not be read: the parts are too small there for its size, or the mesh is too coarse.";
        }
        for (auto& [crack, check] : checks) {
            const bool worst = check["cycles"].get<double>() <= life;
            check["cycles"] = std::min(check["cycles"].get<double>(), 1e12);
            if (worst) row.update(check);
            row["checks"].push_back(std::move(check));
        }
        if (std::isfinite(life)) {
            row["endurance_factor"] = std::min(endurance, 1e6);
            if (life < shortest) {
                shortest = life;
                endures = endurance;
                where = weld["name"].get<std::string>();
            }
        }
        rows.push_back(std::move(row));
    }
    if (coarse)
        warnings.push_back("weld_life_coarse: the elements beside a weld are larger than the distance at which its stress is read, "
                           "so its life can be far off. Use elements of at most 0.4 of the plate thickness");
    if (missing)
        warnings.push_back("weld_life_missing: no life can be given for at least one weld. Its row in welds says why");
    json assumptions = {"Welds as they leave the torch: neither ground nor heat treated, and free of large flaws.",
                        "About 98 of 100 such welds last at least this long (IIW-1823-07). A stronger alloy does not help.",
                        "The whole stress range counts, also where it presses, because welding leaves the metal pulled tight.",
                        "No corrosion."};
    if (butt) assumptions.push_back("Butt welds go through the whole thickness and are checked from the back, unless their depth says otherwise.");
    json not_checked = json::array();
    if (!unread.empty())
        not_checked.push_back("places beside " + unread + " where the part ends too close to the weld to read its stress");
    if (one_piece) not_checked.push_back("a crack through the weld itself, because the parts are modelled as one piece");
    for (const char* what : {"a crack from the root of a weld on one side only", "cracks and other flaws that are there already"})
        not_checked.push_back(what);
    json out = {{"welds", rows}, {"assumptions", assumptions}, {"warnings", warnings}, {"not_checked", not_checked}};
    if (std::isfinite(shortest)) {
        out.update({{"cycles", std::min(shortest, 1e12)}, {"endurance_factor", std::min(endures, 1e6)}, {"weld", where}});
        const std::string lasts = endures >= 1.0 ? "more than 10 million" : "about " + cycles_text(shortest);
        out["headline"] = "The first weld to crack is " + where + ", after " + lasts + " cycles.";
    } else {
        out["headline"] = "No life can be given for the welds.";
    }
    return out;
}

}  // namespace chudware::sim

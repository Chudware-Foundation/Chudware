#include "sim/shaken_directions.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>

#include "sim/fea_element.h"

namespace chudware::sim {
namespace {

using nlohmann::json;
using Six = Eigen::Matrix<double, 6, 1>;

constexpr double kMostFos = 15.0;   // as everywhere
constexpr double kLittle = 1.25;    // below this a factor leaves little margin
struct Direction {
    const char *key, *words;
};
constexpr Direction kDirections[6] = {{"1", "stress along 1"}, {"2", "stress along 2"}, {"3", "stress along 3"},
                                      {"12", "shear 1-2"},   {"23", "shear 2-3"},   {"13", "shear 1-3"}};
constexpr int kAt[6][2] = {{0, 0}, {1, 1}, {2, 2}, {0, 1}, {1, 2}, {0, 2}};

Six along(const Eigen::Matrix3d& axes, const Six& s) {
    Eigen::Matrix3d full;
    full << s(0), s(3), s(5), s(3), s(1), s(4), s(5), s(4), s(2);
    const Eigen::Matrix3d own = axes * full * axes.transpose();
    Six out;
    for (int k = 0; k < 6; ++k) out(k) = own(kAt[k][0], kAt[k][1]);
    return out;
}

// A facing is judged by the mean of its two sides. Keeps the nodes on one side and finds what lies across from each.
void pair_up_sides(DirectionsWhileShaken::Body& body, const std::vector<double>& points) {
    const auto own = [&](int node) -> Eigen::Vector3d { return body.is.axes * Eigen::Map<const Eigen::Vector3d>(&points[3 * static_cast<std::size_t>(node)]); };
    double lo = 1e300, hi = -1e300;
    for (const int node : body.nodes) lo = std::min(lo, own(node).z()), hi = std::max(hi, own(node).z());
    std::vector<int> top;
    std::map<std::pair<long, long>, std::vector<int>> cells;
    const double near_mm = 0.02 * (hi - lo);
    Eigen::Vector2d from(1e300, 1e300), to(-1e300, -1e300);
    std::vector<int> bottom;
    for (const int node : body.nodes) {
        const Eigen::Vector3d at = own(node);
        if (hi - at.z() < near_mm) top.push_back(node);
        if (at.z() - lo < near_mm) bottom.push_back(node), from = from.cwiseMin(at.head<2>()), to = to.cwiseMax(at.head<2>());
    }
    const double size = std::max(2.0 * std::sqrt((to - from).prod() / std::max<double>(1.0, static_cast<double>(bottom.size()))), 1e-6);
    const auto cell = [&](const Eigen::Vector3d& at) { return std::pair{std::lround(at.x() / size), std::lround(at.y() / size)}; };
    for (const int node : bottom) cells[cell(own(node))].push_back(node);
    body.nodes.clear();
    for (const int node : top) {
        const Eigen::Vector3d at = own(node);
        const auto [i, j] = cell(at);
        std::vector<std::pair<double, int>> close;
        for (long reach = 1; close.size() < 3 && reach <= 8; reach *= 2) {
            close.clear();
            for (long di = -reach; di <= reach; ++di)
                for (long dj = -reach; dj <= reach; ++dj)
                    if (const auto found = cells.find({i + di, j + dj}); found != cells.end())
                        for (const int other : found->second) close.push_back({(own(other) - at).head<2>().squaredNorm(), other});
        }
        if (close.size() < 3) continue;
        std::partial_sort(close.begin(), close.begin() + 3, close.end());
        std::array<std::pair<int, double>, 3> shares;
        double sum = 0.0;
        for (std::size_t k = 0; k < 3; ++k) sum += shares[k].second = 1.0 / (close[k].first + 1e-6 * size * size), shares[k].first = close[k].second;
        for (auto& share : shares) share.second /= sum;
        body.nodes.push_back(node);
        body.across.push_back(shares);
    }
}

Six stress_at(const DirectionsWhileShaken::Body& body, std::size_t i, const std::vector<Six>& stress) {
    Six here = stress[static_cast<std::size_t>(body.nodes[i])];
    if (!body.across.empty()) {
        here *= 0.5;
        for (const auto& [node, share] : body.across[i]) here += 0.5 * share * stress[static_cast<std::size_t>(node)];
    }
    return along(body.is.axes, here);
}

// How much of the compression at which it wrinkles a facing uses. The two main stresses in its plane go together as in NASA CR-1457,
// equation 2.2-6: the smaller one counts by its third power, and a pull does not help.
double wrinkling_used(const double* stress, double limit, bool signs_known) {
    const double x = signs_known ? stress[0] : -std::abs(stress[0]), y = signs_known ? stress[1] : -std::abs(stress[1]);
    const double mean = (x + y) / 2, around = std::hypot((x - y) / 2, stress[3]);
    const double most = (around - mean) / limit, least = std::max(0.0, -(mean + around) / limit);
    if (!(most > 0.0)) return 0.0;
    double used = most + least;  // of used^3 = most used^2 + least^3, from above
    for (int k = 0; k < 30; ++k) used -= (used * used * (used - most) - least * least * least) / (used * (3 * used - 2 * most));
    return used;
}

// Within half a wave of where it is held a facing cannot wrinkle, so the peak at the end of a clamp is left out there.
void leave_out_the_held_edge(DirectionsWhileShaken::Body& body, const std::vector<double>& points, const std::vector<int>& held) {
    const double reach = body.is.half_wave_mm;
    if (held.empty() || !(reach > 0.0)) return;
    const auto at = [&](int node) { return Eigen::Map<const Eigen::Vector3d>(&points[3 * static_cast<std::size_t>(node)]); };
    const auto cell = [&](const Eigen::Vector3d& p) { return std::array{std::lround(p.x() / reach), std::lround(p.y() / reach), std::lround(p.z() / reach)}; };
    std::map<std::array<long, 3>, std::vector<int>> cells;
    for (const int node : held) cells[cell(at(node))].push_back(node);
    const auto near_held = [&](int node) {
        const auto [i, j, k] = cell(at(node));
        for (long a = -1; a <= 1; ++a)
            for (long b = -1; b <= 1; ++b)
                for (long c = -1; c <= 1; ++c)
                    if (const auto found = cells.find({i + a, j + b, k + c}); found != cells.end())
                        for (const int other : found->second)
                            if ((at(other) - at(node)).squaredNorm() < reach * reach) return true;
        return false;
    };
    std::vector<int> nodes;
    decltype(body.across) across;
    for (std::size_t i = 0; i < body.nodes.size(); ++i)
        if (!near_held(body.nodes[i])) nodes.push_back(body.nodes[i]), across.push_back(body.across[i]);
    if (!nodes.empty()) body.nodes = std::move(nodes), body.across = std::move(across);  // held all over: judge it all the same
}

DirectionsWhileShaken with_nodes(std::vector<DirectionalBody> bodies, const std::vector<double>& points, const std::vector<int>& tets, const std::vector<int>& fixed_nodes) {
    DirectionsWhileShaken out;
    const std::size_t n = points.size() / 3;
    std::vector<std::uint8_t> beside(n, 0);
    for (const int node : fixed_nodes) beside[static_cast<std::size_t>(node)] = 1;
    for (int row = 0; row < 2; ++row) {
        const std::vector<std::uint8_t> before = beside;
        for (std::size_t e = 0; e < tets.size(); e += 10)
            if (std::any_of(&tets[e], &tets[e] + 10, [&](int node) { return before[static_cast<std::size_t>(node)]; }))
                for (std::size_t k = 0; k < 10; ++k) beside[static_cast<std::size_t>(tets[e + k])] = 1;
    }
    std::vector<std::uint8_t> used(n, 0);
    for (const int node : tets) used[static_cast<std::size_t>(node)] = 1;
    for (DirectionalBody& is : bodies) {
        DirectionsWhileShaken::Body body;
        for (int node = is.node_begin; node < is.node_end; ++node)
            if (used[static_cast<std::size_t>(node)]) body.nodes.push_back(node);
        body.is = std::move(is);
        if (body.is.wrinkles_at_mpa > 0.0) {
            std::vector<int> held;
            for (const int node : fixed_nodes)
                if (node >= body.is.node_begin && node < body.is.node_end) held.push_back(node);
            pair_up_sides(body, points);
            leave_out_the_held_edge(body, points, held);
        }
        for (const int node : body.nodes) body.beside.push_back(beside[static_cast<std::size_t>(node)]);
        if (std::all_of(body.beside.begin(), body.beside.end(), [](std::uint8_t b) { return b; })) std::fill(body.beside.begin(), body.beside.end(), 0);
        out.bodies.push_back(std::move(body));
    }
    return out;
}

// How much of its strength a place uses with the stress along all directions together: Hill's rule for materials with
// directions. Where two of the stresses along 1, 2 and 3 pull or push alike, his rule lets each make up for the other. Fibres
// do not break later for it, so that part is left out.
double used_together(const double* stress, const std::array<double, 6>& strength, bool signs_known) {
    double sum = 0.0;
    for (std::size_t k = 0; k < 6; ++k)
        if (strength[k] > 0.0) sum += stress[k] * stress[k] / (strength[k] * strength[k]);
    if (strength[0] > 0.0 && strength[1] > 0.0 && strength[2] > 0.0)
        for (std::size_t k = 0; k < 3; ++k) {
            const std::size_t a = (k + 1) % 3, b = (k + 2) % 3;
            const double both = signs_known ? -stress[a] * stress[b] : std::abs(stress[a] * stress[b]);
            const double share = 1 / (strength[a] * strength[a]) + 1 / (strength[b] * strength[b]) - 1 / (strength[k] * strength[k]);
            sum += std::max(0.0, both) * std::max(0.0, share);
        }
    return std::sqrt(sum);
}

// `most(body, from, count)` gives the highest stress of the six directions at `count` of its nodes. Without `signs_known` they
// are sizes, taken to come at the same moment.
template <class Most>
json judged(const DirectionsWhileShaken& of, const std::vector<double>& points, const char* what, bool signs_known, const Most& most_of,
            std::vector<std::string>& warnings) {
    json rows = json::array(), open = json::array();
    double least = kMostFos, least_raw = kMostFos, raw_mpa = 0.0;
    int raw_node = -1;
    bool all = true, wrinkles = false, cells = false;
    std::string by, raw_by;
    for (const DirectionsWhileShaken::Body& body : of.bodies) {
        struct Top {
            double counted = 0.0, anywhere = 0.0;
            int node = -1, anywhere_node = -1;
        };
        std::array<Top, 7> top;  // the last: how much of the strength all of them use together
        const double limit = body.is.wrinkles_at_mpa;
        const auto known = std::count_if(body.is.strength_mpa.begin(), body.is.strength_mpa.end(), [](double s) { return s > 0.0; });
        constexpr Eigen::Index kNodes = 256;  // at a time: a sine can have thousands of frequencies
        for (Eigen::Index from = 0; from < static_cast<Eigen::Index>(body.nodes.size()); from += kNodes) {
            const Eigen::Index count = std::min(kNodes, static_cast<Eigen::Index>(body.nodes.size()) - from);
            const Eigen::VectorXd most = most_of(body, from, count);
            for (Eigen::Index i = 0; i < count; ++i)
                for (int k = limit > 0.0 ? 6 : 0; k < (known > 1 || limit > 0.0 ? 7 : 6); ++k) {
                    Top& t = top[static_cast<std::size_t>(k)];
                    const double here = limit > 0.0 ? wrinkling_used(&most[6 * i], limit, signs_known) : k == 6 ? used_together(&most[6 * i], body.is.strength_mpa, signs_known) : std::abs(most(6 * i + k));
                    if (t.anywhere_node < 0 || here > t.anywhere) t.anywhere = here, t.anywhere_node = body.nodes[static_cast<std::size_t>(from + i)];
                    if (!body.beside[static_cast<std::size_t>(from + i)] && (t.node < 0 || here > t.counted))
                        t.counted = here, t.node = body.nodes[static_cast<std::size_t>(from + i)];
                }
        }
        if (limit > 0.0) {
            const Top& t = top[6];
            if (t.node < 0) continue;
            const double fos = std::min(kMostFos, 1.0 / std::max(t.counted, 1e-300));
            json row{{"name", body.is.name + ", wrinkling"}, {"body", body.is.name}, {"direction", "wrinkling"}, {"core", body.is.core},
                     {"thickness_mm", six_digits(body.is.thick_mm)}, {"stress_mpa", six_digits(t.counted * limit)},
                     {"raw_stress_mpa", six_digits(t.anywhere * limit)}, {"strength_mpa", six_digits(limit)}, {"fos", six_digits(fos)},
                     {"used", six_digits(t.counted)}};
            for (std::size_t c = 0; c < 3; ++c) row["at_mm"].push_back(six_digits(points[3 * static_cast<std::size_t>(t.node) + c]));
            if (by.empty() || fos < least) least = fos, by = row["name"];
            if (const double raw = 1.0 / std::max(t.anywhere, 1e-300); raw < least_raw)
                least_raw = raw, raw_mpa = t.anywhere * limit, raw_node = t.anywhere_node, raw_by = row["name"];
            rows.push_back(std::move(row));
            wrinkles = true, cells |= body.is.on_cells;
            continue;
        }
        std::string unknown;
        bool any = false;
        for (std::size_t k = 0; k < 6; ++k) {
            if (top[k].node < 0) continue;
            json row{{"name", body.is.name + ", " + kDirections[k].words}, {"body", body.is.name}, {"direction", kDirections[k].key},
                     {"stress_mpa", six_digits(top[k].counted)}, {"raw_stress_mpa", six_digits(top[k].anywhere)}};
            for (std::size_t c = 0; c < 3; ++c) row["at_mm"].push_back(six_digits(points[3 * static_cast<std::size_t>(top[k].node) + c]));
            if (const double strength = body.is.strength_mpa[k]; strength > 0.0) {
                any = true;
                const double fos = std::min(kMostFos, strength / std::max(top[k].counted, 1e-300));
                row["strength_mpa"] = strength;
                row["fos"] = six_digits(fos);
                row["used"] = six_digits(top[k].counted / strength);
                if (by.empty() || fos < least) least = fos, by = row["name"];
                if (const double raw = strength / std::max(top[k].anywhere, 1e-300); raw < least_raw)
                    least_raw = raw, raw_mpa = top[k].anywhere, raw_node = top[k].anywhere_node, raw_by = row["name"];
            } else unknown += (unknown.empty() ? "" : ", ") + std::string(kDirections[k].words);
            rows.push_back(std::move(row));
        }
        if (const Top& t = top[6]; t.node >= 0) {
            json row{{"name", body.is.name + ", all directions together"}, {"body", body.is.name}, {"direction", "all"}};
            for (std::size_t c = 0; c < 3; ++c) row["at_mm"].push_back(six_digits(points[3 * static_cast<std::size_t>(t.node) + c]));
            const double fos = std::min(kMostFos, 1.0 / std::max(t.counted, 1e-300));
            row["fos"] = six_digits(fos);
            row["used"] = six_digits(t.counted);
            row["raw_used"] = six_digits(t.anywhere);
            // Where one direction does nearly all of it, that direction stays the reason.
            if (fos < least) {
                if (fos < 0.98 * least) by = row["name"];
                least = fos;
            }
            if (const double raw = 1.0 / std::max(t.anywhere, 1e-300); raw < least_raw) {
                if (raw < 0.98 * least_raw) raw_by = row["name"], raw_node = t.anywhere_node, raw_mpa = 0.0;
                least_raw = raw;
            }
            rows.push_back(std::move(row));
        }
        all = all && any;
        if (!unknown.empty()) open.push_back(body.is.name + ": " + unknown + (known == 1 ? ", stress along several directions at once" : ""));
    }
    json out{{"stresses", std::move(rows)}};
    if (by.empty()) return out;
    open.push_back("repeated loads");
    if (!wrinkles) open.push_back("wrinkling of thin facings on a soft core");
    else if (cells) open.push_back("dimples in the facings between the cells of a honeycomb");
    const auto facing_of = [](const std::string& name) {  // empty when it is not about wrinkling
        const std::size_t end = name.rfind(", wrinkling");
        return end == std::string::npos ? std::string() : name.substr(0, end);
    };
    const std::string facing = facing_of(by);
    const bool wrinkling = !facing.empty();
    out["fos"] = six_digits(least);
    out["fos_raw"] = six_digits(least_raw);  // the elements beside held faces count too
    out["governed_by"] = by;
    out["all_judged"] = all;  // every body has at least one strength
    out["verdict"] = least < 1.0 ? "fail" : least < kLittle || least_raw < 1.0 || !all ? "marginal" : "pass";
    char text[600];
    std::snprintf(text, sizeof text, least < 1.0 && wrinkling ? "It can wrinkle: the compression is %.2g times what is safe in %s." : least < 1.0 ? "It breaks: the stress is %.2g times the strength in %s." : least >= kMostFos ? "It holds, with a safety factor of 15 or more." :
                  least_raw < 1.0 ? "Away from the held faces it holds, with a safety factor of %.3g in %s. Beside one the stress is higher than the strength." :
                  "It holds, with a safety factor of %.3g in %s.", least < 1.0 ? 1.0 / least : least, (least < 1.0 && wrinkling ? facing : by).c_str());
    out["headline"] = text;
    out["not_checked"] = std::move(open);
    if (least < 1.0 && wrinkling) {
        std::snprintf(text, sizeof text,
                      "facing_wrinkles: under %s the compression in %s is %.2g times what a thin facing on this core takes safely. A thicker "
                      "facing or a stiffer core helps. The limit is the safe design rule of NASA CR-1457. The panels that NASA measured held more. Test yours before you count on that.",
                      what, facing.c_str(), 1.0 / least);
        warnings.push_back(text);
    } else if (least < 1.0) {
        std::snprintf(text, sizeof text, "breaks_along_a_direction: under %s the stress is %.2g times the strength in %s.", what, 1.0 / least, by.c_str());
        warnings.push_back(text);
    } else if (raw_node >= 0 && least_raw < 0.95 * least) {
        const double* at = &points[3 * static_cast<std::size_t>(raw_node)];
        char shows[60];
        if (raw_mpa > 0.0) std::snprintf(shows, sizeof shows, "%.3g MPa", raw_mpa);
        else std::snprintf(shows, sizeof shows, "%.2g times the strength", 1.0 / least_raw);
        std::snprintf(text, sizeof text,
                      "peak excluded near fixtures: under %s the mesh shows %s in %s beside a held face at (%.4g, %.4g, %.4g) mm, a "
                      "safety factor of %.3g. The factor of %.3g leaves that out. %s",
                      what, shows, raw_by.c_str(), at[0], at[1], at[2], least_raw, least,
                      facing_of(raw_by).empty() ? "Such a peak is real where the load goes through the core at the support, as when the facings beside it are not "
                                                  "held. If it stays with a finer mesh, judge the support by it."
                                                : "The support also keeps the facing from wrinkling there, so it counts only if it reaches farther in.");
        warnings.push_back(text);
    }
    return out;
}

}  // namespace

DirectionsWhileShaken directions_while_shaken(std::vector<DirectionalBody> bodies, const ShakenPart& part) {
    const std::size_t n = part.points.size() / 3, terms = part.freqs_hz.size() + 1;
    DirectionsWhileShaken out = with_nodes(std::move(bodies), part.points, part.tets, part.fixed_nodes);
    for (DirectionsWhileShaken::Body& body : out.bodies)
        body.stress.resize(6 * static_cast<Eigen::Index>(body.nodes.size()), static_cast<Eigen::Index>(terms));
    const auto read = [&](const double* u, auto&& to) {
        const std::vector<Six> stress = fea_nodal_stress(part.points, part.tets, part.E_mpa, part.nu, part.materials, u);
        for (DirectionsWhileShaken::Body& body : out.bodies)
            for (std::size_t i = 0; i < body.nodes.size(); ++i)
                to(body).template segment<6>(6 * static_cast<Eigen::Index>(i)) =
                    stress.empty() ? Six(Six::Zero()) : stress_at(body, i, stress);
    };
    for (std::size_t t = 0; t < terms; ++t)
        read(t == 0 ? part.steady_shape.data() : &part.mode_shapes[(t - 1) * 3 * n],
             [&](DirectionsWhileShaken::Body& body) { return body.stress.col(static_cast<Eigen::Index>(t)); });
    if (part.load_shape) {
        for (DirectionsWhileShaken::Body& body : out.bodies) body.steady.resize(body.stress.rows());
        read(part.load_shape->data(), [](DirectionsWhileShaken::Body& body) { return body.steady.head(body.steady.size()); });
    }
    return out;
}

json shaken_directions(const DirectionsWhileShaken& of, const ShakenPart& part, const ShakenStress& r, Shaking kind, double sigmas,
                       const char* what, std::vector<std::string>& warnings) {
    return judged(of, part.points, what, false, [&](const DirectionsWhileShaken::Body& body, Eigen::Index from, Eigen::Index count) {
        const Eigen::MatrixXcd parts = body.stress.middleRows(6 * from, 6 * count) * r.waves;
        Eigen::VectorXd most = largest_swing(parts, kind, sigmas);
        if (body.steady.size() > 0) most += body.steady.segment(6 * from, 6 * count).cwiseAbs();
        return most;
    }, warnings);
}

json loaded_directions(std::vector<DirectionalBody> bodies, const std::vector<double>& points, const std::vector<int>& tets,
                       const std::vector<int>& fixed_nodes, const FeaMaterials& materials, const std::vector<double>& u,
                       std::vector<std::string>& warnings) {
    const DirectionsWhileShaken of = with_nodes(std::move(bodies), points, tets, fixed_nodes);
    const std::vector<Six> stress = fea_nodal_stress(points, tets, 1.0, 0.0, materials, u.data());
    if (stress.empty()) return {};
    return judged(of, points, "the load", true, [&](const DirectionsWhileShaken::Body& body, Eigen::Index from, Eigen::Index count) {
        Eigen::VectorXd most(6 * count);
        for (Eigen::Index i = 0; i < count; ++i)
            most.segment<6>(6 * i) = stress_at(body, static_cast<std::size_t>(from + i), stress);
        return most;
    }, warnings);
}

}  // namespace chudware::sim

// core/sim/fea_welds.cpp — see fea_welds.h.
#include "sim/fea_welds.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <utility>

#include "sim/remote_point.h"

namespace chudware::sim {
namespace {

using mechanical::fmt;
using nlohmann::json;
using Eigen::Vector3d;

// A bent weld is judged in pieces no more curved than this, each nearly straight.
constexpr double kMaxTurn = 45.0 * 3.14159265358979323846 / 180.0;
constexpr double kMarginal = 0.9;  // of what a weld is allowed

// Where the pieces of a weld line start and end, as path lengths.
std::vector<double> pieces(const WeldSpec& s) {
    std::vector<double> cuts{0.0};
    double turned = 0.0;
    for (std::size_t i = 1; i + 1 < s.path.size(); ++i) {
        const Vector3d in = (s.path[i] - s.path[i - 1]).normalized(), out = (s.path[i + 1] - s.path[i]).normalized();
        turned += std::acos(std::clamp(in.dot(out), -1.0, 1.0));
        if (turned > kMaxTurn - 1e-9) {
            cuts.push_back(s.at[i]);
            turned = 0.0;
        }
    }
    cuts.push_back(s.at.back());
    return cuts;
}

}  // namespace

bool parse_welds(const json& welds, std::vector<WeldSpec>& out, std::string& error) {
    out.clear();
    if (welds.is_null()) return true;
    if (!welds.is_array() || welds.empty() || welds.size() > 200) {
        error = "welds must be a list of 1 to 200 welds";
        return false;
    }
    static const std::vector<std::string> known = {"path", "type", "leg_mm", "depth_mm", "thickness_mm", "process",
                                                   "filler_mpa", "haz_yield_mpa", "name"};
    for (std::size_t i = 0; i < welds.size(); ++i) {
        const json& w = welds[i];
        WeldSpec s;
        s.name = "weld " + std::to_string(i + 1);
        const auto fail = [&](const std::string& why) {
            error = s.name + ": " + why;
            return false;
        };
        if (!w.is_object()) return fail("must be an object");
        for (auto it = w.begin(); it != w.end(); ++it)
            if (std::find(known.begin(), known.end(), it.key()) == known.end())
                return fail("unknown field '" + it.key() + "'");
        try {
            s.name = w.value("name", s.name);
            const std::string type = w.value("type", std::string("fillet"));
            if (type != "fillet" && type != "butt") return fail("type must be fillet or butt");
            s.butt = type == "butt";
            const char* size = s.butt ? "depth_mm" : "leg_mm";
            if (!w.contains(size))
                return fail(s.butt ? "needs depth_mm, how deep the weld goes (the plate thickness when welded through)"
                                   : "needs leg_mm, the side of the weld triangle");
            s.size = w[size].get<double>();
            s.thickness = w.value("thickness_mm", s.size);
            s.process = w.value("process", std::string("mig"));
            s.filler = w.value("filler_mpa", 0.0);
            s.haz_yield = w.value("haz_yield_mpa", 0.0);
            if (s.process != "mig" && s.process != "tig" && s.process != "stick")
                return fail("process must be mig, tig or stick");
            for (double v : {s.size, s.thickness})
                if (!(v > 0.0) || !std::isfinite(v)) return fail(std::string(size) + " and thickness_mm must be above zero");
            for (double v : {s.filler, s.haz_yield})
                if (!(v >= 0.0) || !std::isfinite(v)) return fail("filler_mpa and haz_yield_mpa must be above zero");
            const json path = w.value("path", json::array());
            if (!path.is_array() || path.size() < 2 || path.size() > 1000)
                return fail("needs path, two or more points [x, y, z] in mm along the line where the parts meet");
            for (const json& p : path) {
                const auto xyz = p.get<std::vector<double>>();
                if (xyz.size() != 3) return fail("each path point must be [x, y, z] in mm");
                const Vector3d at(xyz[0], xyz[1], xyz[2]);
                if (!at.allFinite()) return fail("each path point must be [x, y, z] in mm");
                if (!s.path.empty() && (at - s.path.back()).norm() < 1e-6) continue;
                s.at.push_back(s.path.empty() ? 0.0 : s.at.back() + (at - s.path.back()).norm());
                s.path.push_back(at);
            }
            if (s.path.size() < 2) return fail("the path has no length");
        } catch (const json::exception& e) {
            return fail(e.what());
        }
        out.push_back(std::move(s));
    }
    return true;
}

FeaWelds::FeaWelds(std::vector<WeldSpec> specs, const std::vector<double>& points, const std::vector<int>& elements,
                   int nodes_per_elem)
    : specs_(std::move(specs)), welds_(specs_.size()), points_(points), elements_(elements),
      stride_(static_cast<std::size_t>(nodes_per_elem)) {
    const std::size_t n = elements_.size() / stride_, corners = stride_ == 8 ? 8 : 4;
    std::vector<double> edge(n);
    double mean = 0.0;
    centres_.reserve(n);
    for (std::size_t e = 0; e < n; ++e) {
        Vector3d c = Vector3d::Zero();
        for (std::size_t k = 0; k < corners; ++k) c += RemotePoint::node(points_, elements_[e * stride_ + k]);
        centres_.push_back(c / static_cast<double>(corners));
        for (std::size_t k = 0; k < 4; ++k)
            edge[e] += (RemotePoint::node(points_, elements_[e * stride_ + k]) -
                        RemotePoint::node(points_, elements_[e * stride_ + (k + 1) % 4])).norm() / 4.0;
        mean += edge[e] / static_cast<double>(n);
    }
    for (std::size_t i = 0; i < specs_.size(); ++i) {
        const WeldSpec& s = specs_[i];
        Weld& w = welds_[i];
        w.low = w.high = s.path[0];
        for (const Vector3d& p : s.path) {
            w.low = w.low.cwiseMin(p);
            w.high = w.high.cwiseMax(p);
        }
        // Element size beside the line, which a locally refined mesh makes smaller than the mean.
        double closest = std::numeric_limits<double>::infinity(), sum = 0.0;
        std::vector<std::pair<double, double>> around;
        for (std::size_t e = 0; e < n; ++e) {
            const double box = (centres_[e] - centres_[e].cwiseMax(w.low).cwiseMin(w.high)).norm();
            if (box > 2.0 * mean + 2.0 * s.size) continue;
            around.push_back({nearest(i, centres_[e]).distance, edge[e]});
            closest = std::min(closest, around.back().first);
        }
        int count = 0;
        for (const auto& [distance, length] : around)
            if (distance <= closest + s.size) {
                sum += length;
                ++count;
            }
        if (count == 0 || closest > 1.5 * sum / count) {
            error_ = s.name + ": its path is not on the parts. Give points in mm on the line where the welded faces meet";
            return;
        }
        w.h = sum / count;
        w.reach = std::max(s.butt ? s.size : 0.5 * s.size, 0.6 * w.h);
    }
}

FeaWelds::Near FeaWelds::nearest(std::size_t weld, const Vector3d& p) const {
    const WeldSpec& s = specs_[weld];
    Near best{std::numeric_limits<double>::infinity(), 0.0};
    for (std::size_t i = 1; i < s.path.size(); ++i) {
        const Vector3d along = s.path[i] - s.path[i - 1];
        const double t = std::clamp((p - s.path[i - 1]).dot(along) / along.squaredNorm(), 0.0, 1.0);
        const double d = (p - s.path[i - 1] - t * along).norm();
        if (d < best.distance) best = {d, s.at[i - 1] + t * along.norm()};
    }
    return best;
}

std::vector<std::size_t> FeaWelds::welds_at(const Vector3d& p) const {
    std::vector<std::pair<double, std::size_t>> near;
    double closest = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < welds_.size(); ++i) {
        const Weld& w = welds_[i];
        if ((p - p.cwiseMax(w.low).cwiseMin(w.high)).norm() > w.reach + 1e-9) continue;
        const double d = nearest(i, p).distance;
        if (d > w.reach + 1e-9) continue;
        near.push_back({d, i});
        closest = std::min(closest, d);
    }
    std::vector<std::size_t> out;
    for (const auto& [d, i] : near)
        if (d <= closest + 0.05 * welds_[i].h) out.push_back(i);
    return out;
}

bool FeaWelds::in_part(const Weld& w, std::size_t element) const {
    return w.parts.empty() ||
           std::find(w.parts.begin(), w.parts.end(),
                     component_[static_cast<std::size_t>(elements_[element * stride_])]) != w.parts.end();
}

std::string FeaWelds::joined(const ContactCandidateSet& pairs, bool separate_parts) {
    component_ = pairs.component;
    for (std::size_t t = 0; t < pairs.bonded.size(); ++t) {
        const std::vector<std::size_t> held_by = welds_at(RemotePoint::node(points_, pairs.bond_ties[t].node));
        for (std::size_t at : held_by) {
            Weld& w = welds_[at];
            w.ties.push_back({t, 1.0 / static_cast<double>(held_by.size())});
            for (int node : {pairs.bonded[t].a, pairs.bonded[t].b}) {
                const int part = component_[static_cast<std::size_t>(node)];
                if (std::find(w.parts.begin(), w.parts.end(), part) == w.parts.end()) w.parts.push_back(part);
            }
        }
    }
    if (separate_parts)
        for (std::size_t i = 0; i < welds_.size(); ++i)
            if (welds_[i].ties.empty())
                return specs_[i].name + ": no two parts meet along its path. Put the path on the line where their faces "
                                        "touch, or raise contact.max_gap_mm if there is a gap between them";
    return "";
}

void FeaWelds::soften(const MaterialOf& material_of, const FeaMaterial& single, FeaMaterials& table) {
    std::map<std::pair<int, double>, uint16_t> made;  // {material before, yield} -> material after
    std::vector<uint16_t> before = table.elem_material;
    before.resize(centres_.size(), 0);
    for (std::size_t i = 0; i < welds_.size(); ++i) {
        Weld& w = welds_[i];
        const WeldSpec& s = specs_[i];
        std::map<int, mechanical::HazStrength> of_part;
        bool first = true;
        for (std::size_t e = 0; e < centres_.size(); ++e) {
            const Vector3d& c = centres_[e];
            // Published zones are at most 40 mm wide; a coarser mesh softens its nearest elements.
            if ((c - c.cwiseMax(w.low).cwiseMin(w.high)).norm() > std::max(60.0, w.h) || !in_part(w, e)) continue;
            const int node = elements_[e * stride_];
            const int part = component_.empty() ? 0 : component_[static_cast<std::size_t>(node)];
            auto known = of_part.find(part);
            if (known == of_part.end()) {
                const mechanical::CalcMaterial m = material_of(node);
                mechanical::HazStrength z = mechanical::haz_strength(m, s.thickness, s.process);
                if (s.haz_yield > 0.0) {
                    z.yield = std::min(s.haz_yield, m.yield);
                    z.estimated = false;
                    z.basis = "Given in the study";
                }
                if (first || z.yield < w.haz.yield) {
                    w.haz = z;
                    w.base_yield = m.yield;
                    w.haz_reach = std::max(mechanical::haz_reach(z, s.size, s.thickness, s.process), 0.75 * w.h);
                    first = false;
                }
                known = of_part.emplace(part, std::move(z)).first;
            }
            const mechanical::HazStrength& z = known->second;
            const double reach = std::max(mechanical::haz_reach(z, s.size, s.thickness, s.process), 0.75 * w.h);
            if (nearest(i, c).distance > reach) continue;
            const FeaMaterial now = table.materials.empty() ? single : table.materials[table.elem_material[e]];
            if (!(z.yield < now.yield_mpa)) continue;
            if (table.materials.empty()) {
                table.materials.push_back(single);
                table.elem_material.assign(centres_.size(), 0);
            }
            const auto [it, added] = made.emplace(std::pair<int, double>{before[e], z.yield},
                                                  static_cast<uint16_t>(table.materials.size()));
            if (added) {
                FeaMaterial softened = now;
                softened.yield_mpa = z.yield;
                table.materials.push_back(softened);
            }
            table.elem_material[e] = it->second;
        }
    }
}

json FeaWelds::report(const FeaStaticResult& result, const ContactCandidateSet& pairs, const FeaMaterials& table,
                      double yield_mpa) const {
    json rows = json::array(), warnings = json::array();
    std::string verdict = "pass";
    const auto lower = [&](const char* to) {
        if (verdict != "fail") verdict = to;
    };
    const auto warn = [&](const std::string& text) {
        if (std::find(warnings.begin(), warnings.end(), json(text)) == warnings.end()) warnings.push_back(text);
    };
    double worst_used = 0.0, worst_beside = std::numeric_limits<double>::infinity();
    bool estimated = false, any_ties = false;
    for (std::size_t i = 0; i < welds_.size(); ++i) {
        const Weld& w = welds_[i];
        const WeldSpec& s = specs_[i];
        const double filler = s.filler > 0.0 ? s.filler : w.haz.filler;
        json row = {{"name", s.name}, {"type", s.butt ? "butt" : "fillet"}, {s.butt ? "depth_mm" : "leg_mm", s.size},
                    {"length_mm", s.at.back()}, {"haz_yield_mpa", w.haz.yield}, {"base_yield_mpa", w.base_yield},
                    {"haz_reach_mm", w.haz_reach}, {"haz_is_estimate", w.haz.estimated}, {"haz_basis", w.haz.basis}};
        estimated = estimated || w.haz.estimated;
        if (!w.haz.caution.empty()) warn(s.name + ": " + w.haz.caution);

        // The load on the weld: what its ties carry, as an even part plus a part that grows
        // towards one end, per piece. That keeps both the force and the moment, and does not
        // depend on how fine the mesh is (a bare node force at a weld end does).
        if (!w.ties.empty()) {
            any_ties = true;
            struct Piece {
                Vector3d force = Vector3d::Zero(), moment = Vector3d::Zero(), normal = Vector3d::Zero();
                int count = 0;
            };
            const std::vector<double> cuts = pieces(s);
            std::map<std::pair<std::size_t, std::pair<int, int>>, Piece> found;  // piece, joined parts
            Vector3d total = Vector3d::Zero();
            for (const auto& [t, share] : w.ties) {
                const auto& tie = pairs.bond_ties[t];
                const ContactSpring& pair = pairs.bonded[t];
                const std::size_t end = t + 1 < pairs.bond_ties.size() ? pairs.bond_ties[t + 1].first : pairs.bond_springs.size();
                Vector3d force = Vector3d::Zero();
                for (std::size_t k = tie.first; k < end; ++k) {
                    const BondSpring& b = pairs.bond_springs[k];
                    if (b.a == tie.node)
                        force += b.k * (RemotePoint::node(result.displacement, b.a) - RemotePoint::node(result.displacement, b.b));
                }
                force *= share;
                if (tie.node == pair.b) force = -force;  // always the first part's pull on the second
                const double at = nearest(i, RemotePoint::node(points_, tie.node)).at;
                std::size_t piece = 0;
                while (piece + 2 < cuts.size() && at > cuts[piece + 1]) ++piece;
                Piece& p = found[{piece, {component_[static_cast<std::size_t>(pair.a)], component_[static_cast<std::size_t>(pair.b)]}}];
                p.force += force;
                p.moment += force * (at - 0.5 * (cuts[piece] + cuts[piece + 1]));
                p.normal += Vector3d(pair.normal[0], pair.normal[1], pair.normal[2]);
                ++p.count;
                total += force;
            }
            double line = 0.0, stress = 0.0;
            for (const auto& [key, p] : found) {
                const double L = cuts[key.first + 1] - cuts[key.first];
                const Vector3d even = p.force / L;
                const Vector3d growing = p.count > 2 ? Vector3d(6.0 * p.moment / (L * L)) : Vector3d::Zero();
                const Vector3d n = p.normal.normalized();
                for (double side : {-1.0, 1.0}) {
                    const Vector3d f = even + side * growing;
                    line = std::max(line, f.norm());
                    const double across = f.dot(n), sliding = (f - across * n).norm();
                    stress = std::max(stress, s.butt ? std::hypot(across, std::sqrt(3.0) * sliding) / s.size
                                                     : f.norm() / (mechanical::kThroat * s.size));
                }
            }
            const double allowed = s.butt ? mechanical::kBasePullAllowed * std::min(filler, w.base_yield)
                                          : mechanical::kWeldAllowed * filler;
            const double base = s.butt ? stress : line / s.size;
            const double base_allowed = (s.butt ? mechanical::kBasePullAllowed : mechanical::kBaseShearAllowed) * w.haz.yield;
            const double used = std::max(stress / allowed, base / base_allowed);
            row.update({{"force_n", total.norm()}, {"force_per_length_n_mm", line}, {"weld_stress_mpa", stress},
                        {"weld_allowed_mpa", allowed}, {"base_stress_mpa", base}, {"base_allowed_mpa", base_allowed},
                        {"used", used}});
            if (!s.butt) row["leg_needed_mm"] = s.size * used;
            worst_used = std::max(worst_used, used);
            if (used > 1.0) {
                lower("fail");
                warn(s.name + " is overloaded" + (s.butt ? ". Use thicker parts or a longer weld." : ". It needs a leg of about " + fmt(std::ceil(2.0 * s.size * used) / 2.0) + " mm, or more length."));
            } else if (used > kMarginal) {
                lower("marginal");
            }
        }

        // The part beside the weld. The first element row is skipped: the stress there grows
        // without limit as the mesh gets finer.
        const double from = std::max(s.size, w.h) + 0.5 * w.h, to = std::max(w.haz_reach, from + 1.5 * w.h);
        double beside = std::numeric_limits<double>::infinity(), stress = 0.0;
        for (std::size_t e = 0; e < centres_.size(); ++e) {
            const Vector3d& c = centres_[e];
            if ((c - c.cwiseMax(w.low).cwiseMin(w.high)).norm() > to || !in_part(w, e)) continue;
            const double d = nearest(i, c).distance, vm = result.element_von_mises[e];
            if (d < from || d > to || !(vm > 0.0)) continue;
            bool at_fixture = false;
            for (std::size_t k = 0; k < stride_; ++k)
                at_fixture = at_fixture || !result.summary_node[static_cast<std::size_t>(elements_[e * stride_ + k])];
            if (at_fixture) continue;
            const double fos = (table.materials.empty() ? yield_mpa : table.materials[table.elem_material[e]].yield_mpa) / vm;
            if (fos < beside) {
                beside = fos;
                stress = vm;
            }
        }
        if (std::isfinite(beside)) {
            row["beside_stress_mpa"] = stress;
            row["beside_safety_factor"] = beside;
            worst_beside = std::min(worst_beside, beside);
            if (beside < 1.0) {
                lower("fail");
                warn("The metal beside " + s.name + " yields. Make the part thicker there, or move the weld to where the stress is lower.");
            } else if (beside < 1.0 / mechanical::kBasePullAllowed) {
                lower("marginal");
            }
        }
        rows.push_back(std::move(row));
    }
    // Without ties the parts are one piece of mesh, and only the metal beside the welds was judged.
    std::string line = verdict == "fail" ? any_ties ? "The welded joint is not strong enough." : "The metal beside the welds is not strong enough."
                                         : std::string(any_ties ? "The welds hold" : "The metal beside the welds holds") +
                                               (verdict == "pass" ? "." : " with little margin.");
    if (any_ties) line += " The hardest-worked weld uses " + fmt(100.0 * worst_used, 3) + " % of what it is allowed.";
    if (std::isfinite(worst_beside)) line += " The metal beside the welds has a safety factor of " + fmt(worst_beside, 3) + ".";
    json assumptions = {"Sound welds without cracks or gaps, and no heat treatment after welding.",
                        "Steady load. For a load that repeats, check the weld_fatigue calculator too.",
                        "The metal beside a weld keeps its stiffness and gets the yield strength of welded metal.",
                        "The stress and warping that a weld leaves as it cools are not included."};
    if (any_ties) assumptions.push_back("Each weld ties the parts along its line.");
    if (any_ties) assumptions.push_back("Contact reaches up to one mesh element past the edge of a part. This study "
                                           "cannot show that a part tips over: check tipping by hand. Use at least 4 elements across a "
                                           "part that bends.");
    if (estimated) assumptions.push_back("The strength beside the welds is an estimate for this metal, not a tested value.");
    json not_checked = json::array();
    if (any_ties) not_checked.push_back("a weld on one side only being bent open");
    else not_checked.push_back("the weld itself, because the parts are modelled as one piece");
    for (const char* what : {"peak stress at the ends and root of a weld", "repeated loads", "cracks and other flaws"})
        not_checked.push_back(what);
    return {{"verdict", verdict}, {"headline", line}, {"welds", rows}, {"warnings", warnings},
            {"assumptions", assumptions}, {"not_checked", not_checked}};
}

}  // namespace chudware::sim

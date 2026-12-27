// core/sim/fea_welds.cpp — see fea_welds.h.
#include "sim/fea_welds.h"

#include <algorithm>
#include <array>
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
            s.thickness_given = w.contains("thickness_mm");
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
        const std::vector<std::size_t> held_by = welds_at(Vector3d::Map(pairs.bonded[t].at.data()));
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

std::vector<int> FeaWelds::under_beads() const {
    const std::size_t n = points_.size() / 3;
    const auto part_of = [&](std::size_t node) { return component_.empty() ? 0 : component_[node]; };
    std::vector<char> covered(n, 0);
    for (std::size_t i = 0; i < welds_.size(); ++i) {
        const Weld& w = welds_[i];
        if (w.ties.empty()) continue;
        for (std::size_t k = 0; k < n; ++k) {
            const Vector3d p = RemotePoint::node(points_, static_cast<int>(k));
            if ((p - p.cwiseMax(w.low).cwiseMin(w.high)).norm() > specs_[i].size || nearest(i, p).distance > specs_[i].size) continue;
            if (w.parts.empty() || std::find(w.parts.begin(), w.parts.end(), part_of(k)) != w.parts.end()) covered[k] = 1;
        }
    }
    std::map<int, std::array<std::size_t, 2>> count;  // per part: covered nodes, all nodes
    for (std::size_t k = 0; k < n; ++k) {
        auto& c = count[part_of(k)];
        c[0] += covered[k] != 0;
        ++c[1];
    }
    std::vector<int> out;
    for (std::size_t k = 0; k < n; ++k)
        if (covered[k] && 2 * count[part_of(k)][0] <= count[part_of(k)][1]) out.push_back(static_cast<int>(k));
    return out;
}

// What the ties of a weld carry, as an even part plus a part that grows towards one end, per piece. That keeps
// both the force and the moment, and does not depend on how fine the mesh is (a bare node force at a weld end does).
// The bending is the moment about the weld line: a bent plate pulls on one side of the weld and presses on the other,
// and those cancel in the force.
std::vector<WeldSpots::Throat> FeaWelds::throats(std::size_t i, const ContactCandidateSet& pairs) const {
    struct Carried {  // for the movement of one node: evenly along the piece, and the moment of that about its middle
        Eigen::Matrix3d force = Eigen::Matrix3d::Zero(), force_moment = Eigen::Matrix3d::Zero();
        Eigen::RowVector3d bending = Eigen::RowVector3d::Zero(), bending_moment = Eigen::RowVector3d::Zero();  // about the weld line
    };
    struct Piece {
        std::map<int, Carried> nodes;
        Vector3d normal = Vector3d::Zero();
        double area = 0.0, depth = 0.0;  // of the tied strip; depth times area
        int count = 0;
    };
    const WeldSpec& s = specs_[i];
    const std::vector<double> cuts = pieces(s);
    std::map<std::pair<std::size_t, std::pair<int, int>>, Piece> found;  // piece, joined parts
    for (const auto& [t, share] : welds_[i].ties) {
        const GluedPiece& pair = pairs.bonded[t];
        const Vector3d where = Vector3d::Map(pair.at.data()), normal = Vector3d::Map(pair.normal.data());
        const double at = nearest(i, where).at;
        std::size_t segment = 1;
        while (segment + 1 < s.path.size() && at > s.at[segment]) ++segment;
        const Vector3d along = (s.path[segment] - s.path[segment - 1]).normalized();
        const double depth = (where - s.path[segment - 1]).dot(normal.cross(along));
        std::size_t piece = 0;
        while (piece + 2 < cuts.size() && at > cuts[piece + 1]) ++piece;
        const double from_middle = at - 0.5 * (cuts[piece] + cuts[piece + 1]);
        Piece& p = found[{piece, {component_[static_cast<std::size_t>(pair.a)], component_[static_cast<std::size_t>(pair.b)]}}];
        for (const auto& [node, k] : pair.pull) {
            const Eigen::Matrix3d force = -share * Eigen::Matrix<double, 3, 3, Eigen::RowMajor>::Map(k.data());  // the first part's pull on the second
            const Eigen::RowVector3d bending = depth * normal.transpose() * force;
            Carried& of = p.nodes[node];
            of.force += force;
            of.force_moment += from_middle * force;
            of.bending += bending;
            of.bending_moment += from_middle * bending;
        }
        p.normal += normal;
        p.area += share * pair.area_mm2;
        p.depth += share * pair.area_mm2 * depth;
        ++p.count;
    }
    std::vector<WeldSpots::Throat> out;
    for (const auto& [key, p] : found) {
        const double L = cuts[key.first + 1] - cuts[key.first], grows = p.count > 2 ? 6.0 / (L * L) : 0.0;
        const Vector3d normal = p.normal.normalized();
        const double middle = p.depth / p.area;
        for (const double side : {-1.0, 1.0}) {
            const double at = side < 0.0 ? cuts[key.first] : cuts[key.first + 1];
            std::size_t k = 1;
            while (k + 1 < s.path.size() && at > s.at[k]) ++k;
            out.push_back({s.path[k - 1] + (s.path[k] - s.path[k - 1]).normalized() * (at - s.at[k - 1]), normal, {}});
            for (const auto& [node, of] : p.nodes)
                out.back().pull.push_back({node, of.force / L + side * grows * of.force_moment,
                                           (of.bending - middle * normal.transpose() * of.force) / L +
                                               side * grows * (of.bending_moment - middle * normal.transpose() * of.force_moment)});
        }
    }
    return out;
}

Vector3d WeldSpots::Throat::force(const double* movement) const {
    Vector3d out = Vector3d::Zero();
    for (const Pull& p : pull) out += p.force * Vector3d::Map(movement + 3 * p.node);
    return out;
}

double WeldSpots::Throat::bending(const double* movement) const {
    double out = 0.0;
    for (const Pull& p : pull) out += p.bending.dot(Vector3d::Map(movement + 3 * p.node));
    return out;
}

// Whether the welds between the same parts leave this one's line, so that they cannot turn about it.
bool FeaWelds::braced(std::size_t i) const {
    const Vector3d from = specs_[i].path.front();
    Vector3d along = Vector3d::Zero();
    for (const Vector3d& p : specs_[i].path)
        if ((p - from).norm() > along.norm()) along = p - from;
    along.normalize();
    for (std::size_t k = 0; k < welds_.size(); ++k) {
        const std::vector<int>& a = welds_[k].parts, & b = welds_[i].parts;
        if (welds_[k].ties.empty() || !std::is_permutation(a.begin(), a.end(), b.begin(), b.end())) continue;
        for (const Vector3d& p : specs_[k].path)
            if ((p - from).cross(along).norm() > 0.5 * specs_[i].size) return true;
    }
    return false;
}

std::vector<double> FeaWelds::hinge_energy(const std::vector<double>& movement, const ContactCandidateSet& pairs, double E_mpa) const {
    // N mm for each mm of weld and radian, over E and the leg squared: a 3 mm bead drawn beside a 6 mm rib on 0.5 mm elements.
    constexpr double kBeadHinge = 0.043;
    std::vector<double> out(welds_.size(), 0.0);
    for (std::size_t i = 0; i < welds_.size(); ++i) {
        const WeldSpec& s = specs_[i];
        if (s.butt || welds_[i].ties.empty() || braced(i)) continue;
        const double length = s.at.back();
        std::vector<double> moment(static_cast<std::size_t>(std::max(1.0, std::floor(length / std::max(2.0 * s.size, 2.0 * welds_[i].h)))), 0.0);
        for (const auto& [t, share] : welds_[i].ties) {
            const Vector3d p = Vector3d::Map(pairs.bonded[t].at.data());
            const double at = nearest(i, p).at;
            std::size_t k = 1;
            while (k + 1 < s.path.size() && at > s.at[k]) ++k;
            const Vector3d along = (s.path[k] - s.path[k - 1]).normalized(), on = s.path[k - 1] + (at - s.at[k - 1]) * along;
            const std::array<double, 3> force = pairs.bonded[t].force_on_a(movement);
            const std::size_t piece = std::min(moment.size() - 1, static_cast<std::size_t>(at / length * static_cast<double>(moment.size())));
            moment[piece] += share * (p - on).cross(Vector3d::Map(force.data())).dot(along);
        }
        const double stiffness = kBeadHinge * E_mpa * s.size * s.size * length / static_cast<double>(moment.size());
        for (const double m : moment) out[i] += 0.5 * m * m / stiffness;
    }
    return out;
}

double FeaWelds::allowed(std::size_t i) const {
    const double filler = specs_[i].filler > 0.0 ? specs_[i].filler : welds_[i].haz.filler;
    return specs_[i].butt ? mechanical::kBasePullAllowed * std::min(filler, welds_[i].base_yield) : mechanical::kWeldAllowed * filler;
}

double FeaWelds::base_allowed(std::size_t i) const {
    return (specs_[i].butt ? mechanical::kBasePullAllowed : mechanical::kBaseShearAllowed) * welds_[i].haz.yield;
}

json FeaWelds::report(const FeaStaticResult& result, const ContactCandidateSet& pairs, const FeaMaterials& table,
                      double yield_mpa, const std::vector<int>& fixed_nodes) const {
    // Two element rings beside a fixture, where the stress is the clamp's and not the weld's.
    std::vector<char> near_fixture(points_.size() / 3, 0);
    for (int n : fixed_nodes) near_fixture[static_cast<std::size_t>(n)] = 1;
    for (int ring = 0; ring < 2; ++ring) {
        std::vector<char> wider = near_fixture;
        for (std::size_t e = 0; e < centres_.size(); ++e) {
            const auto first = elements_.begin() + static_cast<std::ptrdiff_t>(e * stride_), last = first + static_cast<std::ptrdiff_t>(stride_);
            if (std::any_of(first, last, [&](int n) { return near_fixture[static_cast<std::size_t>(n)] != 0; }))
                std::for_each(first, last, [&](int n) { wider[static_cast<std::size_t>(n)] = 1; });
        }
        near_fixture.swap(wider);
    }
    json rows = json::array(), warnings = json::array();
    std::string verdict = "pass";
    const auto lower = [&](const char* to) {
        if (verdict != "fail") verdict = to;
    };
    const auto warn = [&](const std::string& text) {
        if (std::find(warnings.begin(), warnings.end(), json(text)) == warnings.end()) warnings.push_back(text);
    };
    double worst_used = 0.0, worst_beside = std::numeric_limits<double>::infinity();
    bool estimated = false, any_ties = false, thin = false, fillet = false;
    for (std::size_t i = 0; i < welds_.size(); ++i) {
        const Weld& w = welds_[i];
        const WeldSpec& s = specs_[i];
        json row = {{"name", s.name}, {"type", s.butt ? "butt" : "fillet"}, {s.butt ? "depth_mm" : "leg_mm", s.size},
                    {"length_mm", s.at.back()}, {"haz_yield_mpa", w.haz.yield}, {"base_yield_mpa", w.base_yield},
                    {"haz_reach_mm", w.haz_reach}, {"haz_is_estimate", w.haz.estimated}, {"haz_basis", w.haz.basis}};
        estimated = estimated || w.haz.estimated;
        if (!w.haz.caution.empty()) warn(s.name + ": " + w.haz.caution);
        if (!s.thickness_given && w.haz.yield < w.base_yield)
            warn("The thickness of the metal at " + s.name + " is not given, so " + fmt(s.size) + " mm is assumed, the size of the "
                 "weld. Thicker metal can be weaker beside it. Set thickness_mm.");

        if (!w.ties.empty()) {
            any_ties = true;
            Vector3d total = Vector3d::Zero();
            for (const auto& [t, share] : w.ties) {
                const std::array<double, 3> back = pairs.bonded[t].force_on_a(result.displacement);
                total -= share * Vector3d::Map(back.data());
            }
            double line = 0.0, stress = 0.0, bending = 0.0;
            for (const WeldSpots::Throat& load : throats(i, pairs)) {
                const Vector3d f = load.force(result.displacement.data());
                line = std::max(line, f.norm());
                const double across = f.dot(load.normal), sliding = (f - across * load.normal).norm();
                if (!s.butt) {
                    stress = std::max(stress, f.norm() / (mechanical::kThroat * s.size));
                    continue;
                }
                // The highest pull is on one face of the weld, as in the butt weld calculator.
                const double bent = 6.0 * std::abs(load.bending(result.displacement.data())) / (s.size * s.size);
                bending = std::max(bending, bent);
                stress = std::max(stress, std::hypot(std::abs(across) / s.size + bent, std::sqrt(3.0) * sliding / s.size));
            }
            const double allowed = this->allowed(i), base = s.butt ? stress : line / s.size, base_allowed = this->base_allowed(i);
            const double used = std::max(stress / allowed, base / base_allowed);
            row.update({{"force_n", total.norm()}, {"force_per_length_n_mm", line}, {"weld_stress_mpa", stress},
                        {"weld_allowed_mpa", allowed}, {"base_stress_mpa", base}, {"base_allowed_mpa", base_allowed},
                        {"used", used}});
            if (s.butt) row["bending_stress_mpa"] = bending;
            else row["leg_needed_mm"] = s.size * used;
            fillet = fillet || !s.butt;
            worst_used = std::max(worst_used, used);
            if (used > 1.0) {
                lower("fail");
                warn(s.name + " is overloaded" + (s.butt ? ". Use a deeper or longer weld, or thicker parts." : ". It needs a leg of about " + fmt(std::ceil(2.0 * s.size * used) / 2.0) + " mm, or more length."));
            } else if (used > kMarginal) {
                lower("marginal");
                thin = true;
            }
        }

        // The part beside the weld, from the edge of the bead on. A coarse mesh starts one element
        // past the ties: the stress in that row grows without limit as the mesh gets finer. The same
        // goes for the row beside every other weld, often just across a thin part.
        const auto row_ends = [&](std::size_t k) { return std::max(specs_[k].size, welds_[k].reach + welds_[k].h); };
        const double from = row_ends(i), to = std::max(w.haz_reach, from + 1.5 * w.h);
        double beside = std::numeric_limits<double>::infinity(), stress = 0.0;
        for (std::size_t e = 0; e < centres_.size(); ++e) {
            const Vector3d& c = centres_[e];
            if ((c - c.cwiseMax(w.low).cwiseMin(w.high)).norm() > to || !in_part(w, e)) continue;
            const double d = nearest(i, c).distance, vm = result.element_von_mises[e];
            if (d < from || d > to || !(vm > 0.0)) continue;
            bool skip = false;
            for (std::size_t k = 0; k < welds_.size() && !skip; ++k)
                skip = (c - c.cwiseMax(welds_[k].low).cwiseMin(welds_[k].high)).norm() < row_ends(k) && nearest(k, c).distance < row_ends(k);
            for (std::size_t k = 0; k < stride_ && !skip; ++k)
                skip = near_fixture[static_cast<std::size_t>(elements_[e * stride_ + k])] != 0;
            if (skip) continue;
            const double fos = (table.materials.empty() ? yield_mpa : table.materials[table.elem_material[e]].yield_mpa) / vm;
            if (fos < beside) {
                beside = fos;
                stress = vm;
            }
        }
        if (!w.ties.empty()) {
            // What the bead covers is judged by the force on the weld. Say so when the mesh shows more.
            double peak_fos = 1.0;
            std::size_t peak = 0;
            for (std::size_t e = 0; e < centres_.size(); ++e) {
                const Vector3d& c = centres_[e];
                const double vm = result.element_von_mises[e];
                if ((c - c.cwiseMax(w.low).cwiseMin(w.high)).norm() > from || !in_part(w, e) || !(vm > 0.0)) continue;
                const double fos = (table.materials.empty() ? yield_mpa : table.materials[table.elem_material[e]].yield_mpa) / vm;
                if (fos >= peak_fos || nearest(i, c).distance > from) continue;
                peak_fos = fos;
                peak = e;
            }
            if (peak_fos < 1.0) {
                const Vector3d& c = centres_[peak];
                lower("marginal");
                warn("Right at " + s.name + " the mesh shows " + fmt(result.element_von_mises[peak]) + " MPa at [" + fmt(c.x()) + ", " +
                     fmt(c.y()) + ", " + fmt(c.z()) + "], more than the metal yields at. The bead is not in the mesh, so that spot is "
                     "not checked. Draw the bead and solve again, or make the weld larger.");
            }
        }
        // One linear element through a bent part reads about half of the real stress.
        if (stride_ == 4 && s.thickness_given && w.h > 0.75 * s.thickness) {
            lower("marginal");
            warn("The mesh has only about one element through the part at " + s.name + ", which reads bending stress far too low. "
                 "Use elements of about " + fmt(s.thickness / 3.0) + " mm, or mesh_order 2.");
        }
        if (!std::isfinite(beside)) {
            lower("marginal");
            warn("The metal beside " + s.name + " could not be judged, because the mesh is too coarse there. Use elements of about " +
                 fmt(std::max(1.0, 0.5 * s.size)) + " mm.");
        } else {
            row["beside_stress_mpa"] = stress;
            row["beside_safety_factor"] = beside;
            worst_beside = std::min(worst_beside, beside);
            if (beside < 1.0) {
                lower("fail");
                warn("The metal beside " + s.name + " yields. Make the part thicker there, or move the weld to where the stress is lower.");
            } else if (beside < 1.0 / mechanical::kBasePullAllowed) {
                lower("marginal");
                thin = true;
            }
        }
        rows.push_back(std::move(row));
    }
    // Without ties the parts are one piece of mesh, and only the metal beside the welds was judged.
    std::string line = verdict == "fail" ? any_ties ? "The welded joint is not strong enough." : "The metal beside the welds is not strong enough."
                                         : std::string(any_ties ? "The welds hold" : "The metal beside the welds holds") +
                                               (verdict == "pass" ? "." : thin ? " with little margin." : ", apart from a spot that could not be judged.");
    if (any_ties) line += " The hardest-worked weld uses " + fmt(100.0 * worst_used, 3) + " % of what it is allowed.";
    if (std::isfinite(worst_beside)) line += " The metal beside the welds has a safety factor of " + fmt(worst_beside, 3) + ".";
    json assumptions = {"Sound welds without cracks or gaps, and no heat treatment after welding.",
                        "Steady load. For a load that repeats, run a fatigue study with the same welds.",
                        "The metal beside a weld keeps its stiffness and gets the yield strength of welded metal.",
                        "The stress and warping that a weld leaves as it cools are not included."};
    if (any_ties) assumptions.push_back("Each weld ties the parts along its line.");
    if (any_ties) assumptions.push_back("Use at least 4 elements across a part that bends.");
    if (estimated) assumptions.push_back("The strength beside the welds is an estimate for this metal, not a tested value.");
    json not_checked = json::array();
    if (fillet) not_checked.push_back("a fillet weld on one side only being bent open");
    if (!any_ties) not_checked.push_back("the weld itself, because the parts are modelled as one piece");
    for (const char* what : {"peak stress at the ends and root of a weld", "repeated loads", "cracks and other flaws"})
        not_checked.push_back(what);
    return {{"verdict", verdict}, {"headline", line}, {"welds", rows}, {"warnings", warnings},
            {"assumptions", assumptions}, {"not_checked", not_checked}};
}

}  // namespace chudware::sim

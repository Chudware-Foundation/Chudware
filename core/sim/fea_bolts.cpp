// core/sim/fea_bolts.cpp — see fea_bolts.h.
#include "sim/fea_bolts.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <utility>

#include "mechanical/fasteners.h"
#include "sim/remote_point.h"
#include "sim/stress_path.h"

namespace chudware::sim {
namespace {

using nlohmann::json;
constexpr double kPi = 3.14159265358979323846;
// Most nodes per seat in the matrix of a joint that is shaken, with one bolt and at the least with many. The metal gives way
// between those that are left: with 150 of 780 a bolt bends 11 % less and its stress swings 4 % less, with 300 1 % less.
constexpr double kShakenNodes = 1100.0, kSeatNodesInMatrix = 150.0;
// A tight bolt presses flat faces together in a cone from the edge of each seat, 30 degrees wide, and they gape beyond it.
constexpr double kPressedCone = 0.6;

std::string num(double v) { return mechanical::fmt(v, 4); }

std::string at_text(const Eigen::Vector3d& p) {
    return "[" + num(p.x()) + ", " + num(p.y()) + ", " + num(p.z()) + "]";
}

bool read_point(const json& bolt, const char* key, Eigen::Vector3d& out) {
    if (!bolt.contains(key) || !bolt[key].is_array() || bolt[key].size() != 3) return false;
    for (int i = 0; i < 3; ++i) {
        if (!bolt[key][static_cast<std::size_t>(i)].is_number()) return false;
        out[i] = bolt[key][static_cast<std::size_t>(i)].get<double>();
    }
    return out.allFinite();
}

struct Seat {
    RemotePoint all, few;
};

std::optional<Seat> find_seat(const std::vector<double>& points, const std::unordered_set<int>& set,
                                         const FaceWeights& weights, std::size_t in_matrix, const BoltSeat* seat = nullptr,
                                         double* covered = nullptr) {
    if (set.size() < 3) return std::nullopt;
    const std::vector<double> w = weights(set, seat);
    if (covered) *covered = std::min(*covered, std::accumulate(w.begin(), w.end(), 0.0));
    std::vector<int> nodes;
    std::vector<double> area;
    for (int nid : set)
        // A quadratic face that the ring covers in part gives some corners a negative weight.
        if (std::abs(w[static_cast<std::size_t>(nid)]) > 1e-9) nodes.push_back(nid);
    std::sort(nodes.begin(), nodes.end());  // the set's own order is not reproducible
    for (int nid : nodes) area.push_back(w[static_cast<std::size_t>(nid)]);
    const auto all = RemotePoint::build(points, nodes, area, true);
    even_sample(points, nodes, area, in_matrix);
    const auto few = RemotePoint::build(points, nodes, area, true);
    if (!all || !few) return std::nullopt;
    return Seat{*all, *few};
}

// What each contact spring carries: the force pressing it closed and the friction force along it.
struct Contact {
    std::map<int, double> clamp;  // total pressing force per body pair
    std::vector<double> press, gap_mm;
    std::vector<Eigen::Vector3d> grip;
};

Contact read_contact(const std::vector<ContactSpring>& springs, const std::vector<double>& u, double grip_ratio,
                     const FeaContactReport& state) {
    const std::vector<char>& slides = state.slides;
    Contact out;
    out.press.assign(springs.size(), 0.0);
    out.gap_mm.assign(springs.size(), 0.0);
    out.grip.assign(springs.size(), Eigen::Vector3d::Zero());
    for (std::size_t p = 0; p < springs.size(); ++p) {
        const ContactSpring& s = springs[p];
        const Eigen::Vector3d n(s.normal[0], s.normal[1], s.normal[2]);
        Eigen::Vector3d du = Eigen::Vector3d::Zero();
        if (s.opening.empty()) du = RemotePoint::node(u, s.b) - RemotePoint::node(u, s.a);
        for (const auto& [node, weight] : s.opening) du += weight * RemotePoint::node(u, node);
        const double gap = s.gap0_mm + n.dot(du);
        out.gap_mm[p] = gap;
        double& total = out.clamp[s.group];
        if (gap >= 0.0) continue;  // open here
        out.press[p] = -s.k * gap;
        if (!state.friction.empty())
            out.grip[p] = -Eigen::Vector3d::Map(state.friction[p].force_n.data());
        else if (p >= slides.size() || !slides[p])
            out.grip[p] = s.k * grip_ratio * (du - n.dot(du) * n);
        total += out.press[p];
    }
    return out;
}

// The bolt that a contact point is nearest to, and the way there from its axis.
struct Around {
    std::size_t bolt = 0;
    Eigen::Vector3d arm = Eigen::Vector3d::Zero(), axis = Eigen::Vector3d::Zero();
};
Around around_bolt(const std::vector<double>& points, const ContactSpring& s, const std::vector<BoltSpec>& bolts) {
    const Eigen::Vector3d at = s.at ? Eigen::Vector3d(Eigen::Vector3d::Map(s.at->data())) : RemotePoint::node(points, s.a);
    Around out;
    for (std::size_t i = 0; i < bolts.size(); ++i) {
        const Eigen::Vector3d along = (bolts[i].nut - bolts[i].head).normalized();
        const Eigen::Vector3d r = at - bolts[i].head;
        const Eigen::Vector3d away = r - r.dot(along) * along;
        if (i > 0 && away.norm() >= out.arm.norm()) continue;
        out = {i, away, along};
    }
    return out;
}

// Friction each clamped face needs so that nothing slides: the net sideways force and twist the
// load puts on the zone around each bolt. The grip that only balances itself there (the parts
// squash sideways around a tight bolt) moves nothing. Parts pressed together mainly across the
// bolts, like a pin in its hole, are held by their shape and have no entry. clamp_at_bolt gets the force that
// presses each body pair together around each bolt, tightened and in service.
std::map<int, double> friction_needed(const std::vector<double>& points, const std::vector<ContactSpring>& springs,
                                      const std::vector<BoltSpec>& bolts, const Contact& before, const Contact& after,
                                      std::map<int, std::vector<std::array<double, 2>>>& clamp_at_bolt) {
    struct Zone {
        Eigen::Vector3d force = Eigen::Vector3d::Zero();
        double twist = 0.0, press = 0.0, press_arm = 0.0;
    };
    std::map<int, std::vector<Zone>> zones;
    std::map<int, double> across;  // above zero: pressed more across the bolts than along them
    for (std::size_t p = 0; p < springs.size(); ++p) {
        const auto [nearest, arm, axis] = around_bolt(points, springs[p], bolts);
        auto& around = zones[springs[p].group];
        around.resize(bolts.size());
        Zone& z = around[nearest];
        const Eigen::Vector3d added = after.grip[p] - before.grip[p];
        z.force += added;
        z.twist += arm.cross(added).dot(axis);
        z.press += after.press[p];
        auto& clamp = clamp_at_bolt[springs[p].group];
        clamp.resize(bolts.size(), {0.0, 0.0});
        clamp[nearest][0] += before.press[p];
        clamp[nearest][1] += after.press[p];
        const Eigen::Vector3d normal(springs[p].normal[0], springs[p].normal[1], springs[p].normal[2]);
        across[springs[p].group] += (before.press[p] + after.press[p]) * (0.5 - std::abs(normal.dot(axis)));
        z.press_arm += after.press[p] * arm.norm();
    }
    std::map<int, double> need;
    for (const auto& [group, around] : zones)
        for (const Zone& z : around)
            if (!(across[group] > 0.0)) need[group] += std::hypot(z.force.norm(), z.press_arm > 0.0 ? z.twist * z.press / z.press_arm : 0.0);
    return need;
}

}  // namespace

bool parse_bolts(const json& bolts, std::vector<BoltSpec>& out, std::string& error) {
    out.clear();
    if (bolts.is_null()) return true;
    if (!bolts.is_array() || bolts.empty() || bolts.size() > 200) {
        error = "bolts must be a list of 1 to 200 bolts";
        return false;
    }
    static const std::vector<std::string> known = {"head", "nut", "size", "grade", "preload_n", "torque_nm",
                                                   "nut_factor", "tapped", "engagement_mm", "washers", "name"};
    for (std::size_t i = 0; i < bolts.size(); ++i) {
        const json& b = bolts[i];
        const std::string who = "bolt " + std::to_string(i + 1);
        const auto fail = [&](const std::string& why) {
            error = who + ": " + why;
            return false;
        };
        if (!b.is_object()) return fail("must be an object");
        for (auto it = b.begin(); it != b.end(); ++it)
            if (std::find(known.begin(), known.end(), it.key()) == known.end())
                return fail("unknown field '" + it.key() + "'");
        BoltSpec s;
        if (!read_point(b, "head", s.head) || !read_point(b, "nut", s.nut))
            return fail("needs head and nut, each a point [x, y, z] in mm on the bolt axis: the centre of the hole on "
                        "the face under the head, and on the face under the nut (or where the tapped thread starts)");
        try {
            const mechanical::ThreadSize t = mechanical::find_thread(b.value("size", std::string()));
            s.grade = b.value("grade", std::string(t.inch ? "SAE5" : "8.8"));
            const mechanical::BoltGrade g = mechanical::find_grade(s.grade, t.d);
            s.name = b.value("name", who);
            s.size = t.name;
            s.tapped = b.value("tapped", false);
            const bool washers = b.value("washers", true);
            s.d = t.d;
            s.area = t.tensile_area();
            s.proof = g.proof;
            s.seat_radius = 0.5 * (washers ? std::min(t.washer_od, t.bearing_d + 1.6 * t.washer_t) : t.bearing_d);
            s.engagement = b.value("engagement_mm", 1.5 * t.d);
            const double between = (s.nut - s.head).norm();
            if (!(between > 0.2 * t.d)) return fail("head and nut are at the same place");
            if (between > 60.0 * t.d) return fail("head and nut are more than 60 bolt diameters apart; coordinates are in mm");
            if (s.tapped && !(s.engagement > 0.0)) return fail("engagement_mm must be above zero");
            const double washer = washers ? t.washer_t : 0.0;
            const double grip = between + (s.tapped ? washer + 0.5 * t.d : 2.0 * washer);
            const double length = mechanical::standard_bolt_length(
                grip + (s.tapped ? t.d : t.nut_height + 2.0 * t.pitch), t.inch);
            const double unthreaded = length - t.thread_length(length);
            s.k_axial = mechanical::bolt_stiffness(t, g.E, grip, unthreaded);
            // Sideways the shank is a short beam held square at both ends, bending plus shear.
            const double EI = g.E * kPi * std::pow(t.d, 4) / 64.0;
            const double shear = 12.0 * EI / (0.9 * (g.E / 2.6) * t.shank_area() * grip * grip);
            s.k_side = 12.0 * EI / (std::pow(grip, 3) * (1.0 + shear));
            // Turned against each other, its ends bend the shank and the thinner thread one after the other.
            const double shank = std::clamp(unthreaded, 0.0, grip), thin = std::pow(kPi * t.d * t.d / 4.0 / s.area, 2);
            s.k_bend = EI / (shank + (grip - shank) * thin);
            s.k_twist = s.k_bend / 1.3;
            s.length = grip;
            if (b.contains("preload_n") && b.contains("torque_nm")) return fail("give preload_n or torque_nm, not both");
            const double K = b.value("nut_factor", 0.20);
            if (!(K > 0.03) || K > 0.6) return fail("nut_factor must be between 0.03 and 0.6");
            s.preload = b.contains("torque_nm") ? b["torque_nm"].get<double>() * 1000.0 / (K * t.d)
                                                : b.value("preload_n", 0.75 * s.area * s.proof);
        } catch (const mechanical::MechError& e) {
            return fail(e.what());
        } catch (const json::exception& e) {
            return fail(e.what());
        }
        if (!std::isfinite(s.preload) || !(s.preload > 0.0)) return fail("the preload must be above zero");
        {   // as the bolted_joint calculator: Goodman beside the preload, and the limit of the thread's size
            const mechanical::BoltGrade g = mechanical::find_grade(s.grade, s.d);
            s.endurance = std::min(mechanical::thread_endurance(s.d), g.endurance * std::max(0.0, g.ultimate - s.preload / s.area) /
                                                                          (g.ultimate + g.endurance));
        }
        out.push_back(std::move(s));
    }
    return true;
}

MeshLocalRefine finer_seats(const std::vector<BoltSpec>& bolts, double across, double nodes, bool rims) {
    constexpr double kNodesPerCell = 125.0;
    MeshLocalRefine out;
    double area = 0.0, joints = 0.0, joint_radii = 0.0;
    for (const BoltSpec& b : bolts) {
        const double size = b.seat_radius / across;
        out.size_mm = out.size_mm > 0.0 ? std::min(out.size_mm, size) : size;
        area += (b.tapped ? 1.0 : 2.0) * kPi * b.seat_radius * b.seat_radius;
        joints += static_cast<double>(b.joints_mm.size());
        joint_radii += 0.5 * b.d * static_cast<double>(b.joints_mm.size());
    }
    // Two elements of size s go around the hole of radius r on both faces of a joint, 8 pi (r s + s^2) more. The seats
    // give way for them down to 4 elements: a thin joint gains more by it than the stress beside the seat loses.
    const double wanted = out.size_mm, half = 4.0 * kPi * joint_radii, widest = std::max(1.0, across / 4.0) * wanted;
    if (nodes > kSeatNodesStatic) {
        const double needed = 1.000001 * kNodesPerCell * (8.0 * kPi * joints + (area + 2.0 * half * widest) / (widest * widest));
        nodes = joints > 0.0 && needed <= nodes ? std::max(needed, kSeatNodesStatic) : kSeatNodesStatic;
    }
    const double left = nodes / kNodesPerCell - 8.0 * kPi * joints;
    const double shared = left > 0.0 ? (half + std::sqrt(half * half + left * area)) / left : std::numeric_limits<double>::infinity();
    const bool room = joints > 0.0 && shared <= widest;
    out.size_mm = std::max(wanted, room ? shared : std::sqrt(kNodesPerCell * area / nodes));
    out.band_mm = 1.5 * out.size_mm;
    out.max_depth_mm = 3.0 * out.size_mm;
    out.label = "bolt seats";
    for (const BoltSpec& b : bolts) {
        const Eigen::Vector3d axis = (b.nut - b.head).normalized(), u = axis.unitOrthogonal(), v = axis.cross(u);
        const auto ring = [&](const Eigen::Vector3d& centre, double radius, double size, std::vector<double>& points) {
            const int around = std::max(8, static_cast<int>(std::ceil(2.0 * kPi * radius / size)));
            for (int k = 0; k < around; ++k) {
                const double turn = 2.0 * kPi * k / around;
                const Eigen::Vector3d at = centre + radius * (std::cos(turn) * u + std::sin(turn) * v);
                points.insert(points.end(), {at.x(), at.y(), at.z()});
            }
        };
        const auto rings = [&](const Eigen::Vector3d& centre, double upto) {
            for (double radius = 0.5 * b.d; radius < upto; radius += out.size_mm) ring(centre, radius, out.size_mm, out.points);
        };
        rings(b.head, b.seat_radius + out.size_mm);
        if (!b.tapped) rings(b.nut, b.seat_radius + out.size_mm);
        if (room)
            for (double depth : b.joints_mm) {
                rings(b.head + depth * axis, 0.5 * b.d + 0.5 * out.size_mm);
                // Between plates thinner than two bolt diameters the pressure rises steeply towards the hole, and these elements
                // smooth it away: 2 to 4 % low. With halves it is within 1 %. Between thicker ones they already are.
                const double thinner = b.tapped ? depth : std::min(depth, (b.nut - b.head).norm() - depth);
                if (!rims || thinner > 2.0 * b.d) continue;
                out.rim_size_mm = 0.5 * out.size_mm;
                ring(b.head + depth * axis, 0.55 * b.d, out.rim_size_mm, out.rim_points);
            }
    }
    return out;
}

std::size_t seat_nodes_in_matrix(std::size_t bolts, bool shaken) {
    // The entries of the matrix grow with the square of it, so all bolts together get as many as one.
    return static_cast<std::size_t>(shaken ? std::max(kSeatNodesInMatrix, kShakenNodes / std::sqrt(static_cast<double>(std::max<std::size_t>(bolts, 1))))
                                           : kSeatNodesInMatrix);
}

bool seat_bolt(const BoltSpec& spec, const std::vector<double>& points, const FaceWeights& weights, std::size_t in_matrix, FeaBolt& out,
               std::string& error) {
    const Eigen::Vector3d axis = (spec.nut - spec.head).normalized();
    const int n = static_cast<int>(points.size() / 3);
    const double tol = 0.05 * spec.d;
    // The face under a head or nut, square to the bolt. The pressure is even over just the ring that
    // the head covers: whole mesh faces would be a lopsided few on a coarse mesh.
    const auto disc = [&](const Eigen::Vector3d& centre) -> std::optional<Seat> {
        std::unordered_set<int> set;
        for (int i = 0; i < n; ++i)
            if (std::abs((RemotePoint::node(points, i) - centre).dot(axis)) <= tol) set.insert(i);
        const BoltSeat ring{centre, axis, spec.seat_radius};
        return find_seat(points, set, weights, in_matrix, &ring, &out.seat_area);
    };
    const auto wall = [&]() -> std::optional<Seat> {
        std::unordered_set<int> set;
        for (int i = 0; i < n; ++i) {
            const Eigen::Vector3d r = RemotePoint::node(points, i) - spec.nut;
            const double along = r.dot(axis), radius = (r - along * axis).norm();
            if (along >= -tol && along <= spec.engagement + tol && radius >= 0.38 * spec.d && radius <= 0.6 * spec.d)
                set.insert(i);
        }
        return find_seat(points, set, weights, in_matrix);
    };
    const auto missing = [&](const char* what, const Eigen::Vector3d& at) {
        error = spec.name + ": no part surface square to the bolt was found under the " + what + " at " + at_text(at) +
                ". Give the centre of the hole on that outside face, in mm, or use a mesh size of about " +
                num(spec.seat_radius / 2.0) + " mm";
        return false;
    };
    out = FeaBolt{};
    out.seat_area = std::numeric_limits<double>::infinity();
    const auto H = disc(spec.head);
    if (!H) return missing("head", spec.head);
    const auto N = spec.tapped ? wall() : disc(spec.nut);
    if (!N) {
        if (!spec.tapped) return missing("nut", spec.nut);
        error = spec.name + ": no threaded hole wall was found from " + at_text(spec.nut) + " onwards, " +
                num(0.38 * spec.d) + " to " + num(0.6 * spec.d) +
                " mm from the axis. Model the tapped hole at its drill size, and give nut as the point on the axis "
                "where the thread starts";
        return false;
    }
    const Eigen::Vector3d nut_at = spec.nut + (spec.tapped ? 0.5 * std::min(spec.engagement, spec.d) : 0.0) * axis;
    // Side forces are taken at one point, the middle of the grip, so the pair makes no couple.
    const Eigen::Vector3d middle = 0.5 * (spec.head + nut_at);
    const Eigen::Vector3d side1 = axis.unitOrthogonal(), side2 = axis.cross(side1);
    out.preload_n = spec.preload;
    out.k_side = spec.k_side;
    out.k_bend = spec.k_bend;
    out.k_twist = spec.k_twist;
    const auto add = [&](const Seat& seat, double sign, const Eigen::Vector3d& end) {
        for (std::size_t i = 0; i < seat.all.nodes.size(); ++i) {
            const Eigen::Vector3d pull = sign * (seat.all.follow(points, i, end).transpose() * axis);
            out.seat_nodes.push_back(seat.all.nodes[i]);
            out.seat_pull.push_back({pull.x(), pull.y(), pull.z()});
        }
        for (const auto& [rp, to] : {std::pair<const RemotePoint&, BoltRows&>{seat.all, out}, {seat.few, out.few}})
          for (std::size_t i = 0; i < rp.nodes.size(); ++i) {
            to.nodes.push_back(rp.nodes[i]);
            const Eigen::Vector3d rows[] = {sign * (rp.follow(points, i, end).transpose() * axis),
                                            sign * (rp.follow(points, i, middle).transpose() * side1),
                                            sign * (rp.follow(points, i, middle).transpose() * side2),
                                            sign * rp.turn(points, i, side1),
                                            sign * rp.turn(points, i, side2),
                                            sign * rp.turn(points, i, axis)};
            for (std::size_t r = 0; r < to.rows.size(); ++r) to.rows[r].push_back({rows[r].x(), rows[r].y(), rows[r].z()});
        }
    };
    add(*H, -1.0, spec.head);
    add(*N, 1.0, nut_at);
    if (out.few.nodes.size() == out.nodes.size()) out.few = {};
    return true;
}

// The pressure that tightening alone puts on the metal between head and nut, in every direction: the seat also
// pushes metal inwards to the hole. Tension from it, as in a plate that its bolt bends, is no part of this. Up to
// `limits` (MPa per bolt, 0 where the head presses too hard). A tapped hole counts down to where the thread starts.
static std::array<std::vector<double>, 6> find_squeeze(const std::vector<double>& points, const std::vector<BoltSpec>& specs,
                                                       const std::vector<double>& limits, const FeaStaticResult& tightened) {
    const LoadState tight = load_state_of(tightened);
    const std::size_t n = tight.von_mises.size();
    std::array<std::vector<double>, 6> out;
    for (auto& part : out) part.assign(n, 0.0);
    for (std::size_t b = 0; b < specs.size(); ++b) {
        if (!(limits[b] > 0.0)) continue;
        const Eigen::Vector3d span = specs[b].nut - specs[b].head, axis = span.normalized();
        const double tol = 0.05 * specs[b].d;
        for (std::size_t i = 0; i < n; ++i) {
            const Eigen::Vector3d r = RemotePoint::node(points, static_cast<int>(i)) - specs[b].head;
            const double along = r.dot(axis);
            if (along < -tol || along > span.norm() + tol || (r - along * axis).norm() > specs[b].seat_radius + tol) continue;
            const Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> stress(tight.at(i));
            const Eigen::Vector3d press = (-stress.eigenvalues()).cwiseMax(0.0).cwiseMin(limits[b]);
            const Eigen::Matrix3d s = stress.eigenvectors() * press.asDiagonal() * stress.eigenvectors().transpose();
            const double parts[] = {s(0, 0), s(1, 1), s(2, 2), s(0, 1), s(1, 2), s(0, 2)};
            for (std::size_t k = 0; k < 6; ++k) out[k][i] = parts[k];
        }
    }
    return out;
}

bool pressed_by_bolt(const Eigen::Vector3d& at, const std::vector<BoltSpec>& specs) {
    return std::any_of(specs.begin(), specs.end(), [&](const BoltSpec& bolt) {
        const Eigen::Vector3d axis = (bolt.nut - bolt.head).normalized();
        const double along = (at - bolt.head).dot(axis), deep = std::min(along, (bolt.nut - at).dot(axis)), tol = 0.05 * bolt.d;
        return deep >= -tol && (at - bolt.head - along * axis).norm() < bolt.seat_radius + tol + kPressedCone * std::max(deep, 0.0);
    });
}

std::vector<RowSpring> joined_all_over(const TightJoint& joint) {
    std::vector<RowSpring> out = joint.springs;
    for (const TightJoint::Point& p : joint.points) {
        const bool open = p.press_n <= 0.0;
        if (open ? p.apart : !p.slides) continue;
        const Eigen::Vector3d side = p.normal.unitOrthogonal();
        const std::array<Eigen::Vector3d, 3> ways = {side, p.normal.cross(side), p.normal};
        for (std::size_t i = 0; i < (open ? 3u : 2u); ++i) {
            RowSpring spring{{}, p.k};
            for (const auto& [node, weight] : p.opening)
                for (int d = 0; d < 3; ++d) spring.row.emplace_back(3 * node + d, weight * ways[i][d]);
            out.push_back(std::move(spring));
        }
    }
    return out;
}

// `tight` and `now`: the contact before and with the steady loads. `clamped`: the pairs that the bolts clamp. The pull and
// side force of the bolts are left to the caller.
static TightJoint tight_joint(const std::vector<double>& points, const std::vector<ContactSpring>& contact, const FeaContactReport& state,
                              const Contact& tight, const Contact& now, const std::map<int, double>& clamped,
                              const std::vector<BoltSpec>& specs, const std::vector<FeaBolt>& bolts, double friction) {
    TightJoint out;
    std::map<int, int> face_of;
    for (const auto& [group, before] : tight.clamp) {
        if (!(before > 0.0) || !clamped.count(group)) continue;
        face_of[group] = static_cast<int>(out.faces.size());
        out.faces.push_back({group, before, now.clamp.at(group), state.friction.empty() ? friction : 0.0, std::vector<TightJoint::Grip>(specs.size())});
    }
    std::vector<std::vector<double>> press(out.faces.size(), std::vector<double>(specs.size(), 0.0));
    for (std::size_t p = 0; p < contact.size(); ++p) {
        const ContactSpring& s = contact[p];
        out.touching_mm2 += s.area_mm2;
        const auto found = face_of.find(s.group);
        if (!(now.press[p] > 0.0)) {
            if (found != face_of.end() && !s.opening.empty())
                out.points.push_back({s.opening, s.k, Eigen::Vector3d(s.normal[0], s.normal[1], s.normal[2]), Eigen::Vector3d::Zero(), found->second, 0,
                                      -s.k * now.gap_mm[p], s.area_mm2, true, s.gap0_mm > 0.02});
            continue;
        }
        out.pressed_mm2 += s.area_mm2;
        const bool slides = state.friction.empty() ? p < state.slides.size() && state.slides[p] : state.friction[p].slides;
        const std::vector<std::pair<int, double>> opening =
            s.opening.empty() ? std::vector<std::pair<int, double>>{{s.a, -1.0}, {s.b, 1.0}} : s.opening;
        for (int axis = 0; axis < (slides ? 1 : 3); ++axis) {
            RowSpring spring{{}, s.k};
            for (const auto& [node, weight] : opening)
                for (int d = 0; d < 3; ++d)
                    if (const double way = slides ? s.normal[static_cast<std::size_t>(d)] : d == axis ? 1.0 : 0.0; way != 0.0)
                        spring.row.emplace_back(3 * node + d, weight * way);
            out.springs.push_back(std::move(spring));
        }
        if (found == face_of.end()) continue;
        TightJoint::Face& face = out.faces[static_cast<std::size_t>(found->second)];
        const auto [bolt, arm, axis] = around_bolt(points, s, specs);
        TightJoint::Grip& grip = face.grips[bolt];
        const Eigen::Vector3d added = now.grip[p] - tight.grip[p];
        grip.steady_n.head<3>() += added;
        grip.steady_n(3) += arm.cross(added).dot(axis);
        grip.arm_mm += now.press[p] * arm.norm();
        press[static_cast<std::size_t>(found->second)][bolt] += now.press[p];
        if (!state.friction.empty() && face.clamp_n > 0.0) face.friction += s.friction * now.press[p] / face.clamp_n;
        out.points.push_back({opening, s.k, Eigen::Vector3d(s.normal[0], s.normal[1], s.normal[2]), arm, found->second, static_cast<int>(bolt),
                              now.press[p], s.area_mm2, slides});
    }
    for (std::size_t f = 0; f < out.faces.size(); ++f)
        for (std::size_t b = 0; b < specs.size(); ++b) {
            TightJoint::Grip& grip = out.faces[f].grips[b];
            if (press[f][b] > 0.0) grip.arm_mm /= press[f][b];
            grip.steady_n(3) = grip.arm_mm > 0.0 ? grip.steady_n(3) / grip.arm_mm : 0.0;
        }
    for (std::size_t b = 0; b < bolts.size(); ++b) {
        const BoltSpec& s = specs[b];
        FeaBolt seat = bolts[b];
        static_cast<BoltRows&>(seat) = BoltRows(bolts[b].in_matrix());
        seat.few = {};
        out.bolts.push_back({s.name, seat, (s.nut - s.head).normalized(), s.head, 0.0, s.area, s.section_modulus(), s.length, s.proof, s.endurance});
        for (std::size_t r = 0; r < seat.rows.size(); ++r) {
            RowSpring spring{{}, seat.stiffness(r)};
            for (std::size_t i = 0; i < seat.nodes.size(); ++i)
                for (int d = 0; d < 3; ++d) spring.row.emplace_back(3 * seat.nodes[i] + d, seat.rows[r][i][static_cast<std::size_t>(d)]);
            out.springs.push_back(std::move(spring));
        }
    }
    return out;
}

namespace {

struct TightenedOnce {
    std::vector<double> points;
    std::vector<int> fixed_nodes;
    std::vector<double> springs, preloads;
    FeaStaticResult result;
    FeaContactReport report;
    std::vector<std::pair<double, std::vector<char>>> touching;  // for the size of each load
};
thread_local std::unique_ptr<TightenedOnce> tightened_once;
thread_local bool same_joint = false;

double size_of(const std::vector<double>& forces) { return Eigen::Map<const Eigen::VectorXd>(forces.data(), static_cast<Eigen::Index>(forces.size())).norm(); }

}  // namespace

SameJoint::SameJoint() : first_(!same_joint) { same_joint = true; }
SameJoint::~SameJoint() {
    if (!first_) return;
    same_joint = false;
    tightened_once.reset();
}

FeaStaticResult solve_bolted(const std::vector<double>& points, const std::vector<int>& tets, double E_mpa, double nu,
                             double yield_mpa, const std::vector<int>& fixed_nodes,
                             const std::vector<double>& nodal_forces, int nodes_per_elem,
                             const std::vector<BondSpring>& bond_springs,
                             const std::vector<ContactSpring>& contact_springs, FeaContactOptions options,
                             const std::vector<BoltSpec>& specs, std::vector<FeaBolt> bolts, double friction,
                             FeaContactReport& tightened, FeaContactReport& loaded, json& report,
                             const SimCancelToken& cancel_token, const FeaMaterials& materials,
                             const std::vector<int>& roller_dofs, TightJoint* joint) {
    const SteadyLoad* pressed = std::exchange(options.pressed, nullptr);  // tightening is no load
    options.tangential_stabilization = 1.0;  // clamped faces grip; the need for it is checked below
    // With contact.friction they stick and slide as the friction law says instead.
    const bool solved_friction = std::any_of(contact_springs.begin(), contact_springs.end(),
                                             [](const ContactSpring& s) { return s.friction > 0.0; });
    std::vector<double> part_yield;  // of the softest part under each bolt
    if (materials.materials.empty()) {
        part_yield.assign(bolts.size(), yield_mpa);
    } else {
        std::vector<double> at_node(points.size() / 3, std::numeric_limits<double>::infinity());
        for (std::size_t i = 0; i < tets.size(); ++i) {
            double& y = at_node[static_cast<std::size_t>(tets[i])];
            y = std::min(y, materials.materials[materials.elem_material[i / static_cast<std::size_t>(nodes_per_elem)]].yield_mpa);
        }
        for (const FeaBolt& b : bolts) {
            double y = std::numeric_limits<double>::infinity();
            for (int n : b.seat_nodes) y = std::min(y, at_node[static_cast<std::size_t>(n)]);
            part_yield.push_back(y);
        }
    }
    const auto solve = [&](const std::vector<double>& forces, FeaContactReport& state) {
        return fea_static_solve_contact(points, tets, E_mpa, nu, yield_mpa, fixed_nodes, forces, nodes_per_elem,
                                        bond_springs, contact_springs, options, state, cancel_token, materials, bolts,
                                        roller_dofs);
    };
    for (const ContactSpring& s : contact_springs) {
        const auto [nearest, arm, axis] = around_bolt(points, s, specs);
        const Eigen::Vector3d at = s.at ? Eigen::Vector3d(Eigen::Vector3d::Map(s.at->data())) : RemotePoint::node(points, s.a);
        const double deep = std::min((at - specs[nearest].head).dot(axis), (specs[nearest].nut - at).dot(axis));
        const bool clamped = deep > 0.0 && std::abs(Eigen::Vector3d::Map(s.normal.data()).dot(axis)) > 0.9;
        options.touching_start.push_back(s.gap0_mm <= 0.0 && (!clamped || arm.norm() < specs[nearest].seat_radius + kPressedCone * deep));
    }
    const bool has_load = std::any_of(nodal_forces.begin(), nodal_forces.end(), [](double f) { return f != 0.0; });
    const std::vector<double> none(nodal_forces.size(), 0.0);
    FeaStaticResult first;
    std::vector<double> spring_sizes, preloads;
    for (const ContactSpring& s : contact_springs) spring_sizes.insert(spring_sizes.end(), {s.k, s.gap0_mm});
    for (const BoltSpec& s : specs) preloads.insert(preloads.end(), {s.preload, s.k_axial});
    const bool known = has_load && tightened_once && tightened_once->points == points && tightened_once->fixed_nodes == fixed_nodes &&
                       tightened_once->springs == spring_sizes && tightened_once->preloads == preloads;
    if (known) first = tightened_once->result, tightened = tightened_once->report;
    // Tight bolts add their stiffness to the matrix and nothing else but the contact changes, so both solves share one
    // factorization. Each bolt costs one more solution per round, which many bolts do not earn back.
    if (!known && has_load && !solved_friction && bolts.size() <= 12) {
        options.kept = make_kept_factor();
        for (std::size_t i = 0; i < bolts.size(); ++i) bolts[i].k_axial_next = specs[i].k_axial;
        first = solve(none, tightened);
        for (FeaBolt& b : bolts) b.k_axial_next = 0.0;
    }
    if (!first.ok) {
        options.kept.reset();
        first = solve(none, tightened);
    }
    options.touching_start.clear();
    options.pressed = pressed;
    options.tightened_mm = first.displacement;
    loaded = tightened;
    if (!first.ok) {
        first.error += " (while tightening the bolts, before the working loads)";
        return first;
    }
    if (!tightened.converged) return first;
    std::vector<double> squash;
    for (std::size_t i = 0; i < bolts.size(); ++i) {
        const double e = bolts[i].stretch(first.displacement, 0);  // under zero: the parts got thinner
        squash.push_back(-e);
        bolts[i].k_axial = specs[i].k_axial;
        bolts[i].force_n = -specs[i].k_axial * e;
    }
    const Contact tight = read_contact(contact_springs, first.displacement, options.tangential_stabilization, tightened);
    if (solved_friction) options.friction_start = {first.displacement, tightened.friction};
    for (double push : tight.press) options.touching_start.push_back(push > 0.0);  // a load changes few of them
    const double load = size_of(nodal_forces);
    if (known) {
        double nearest = load;  // tight without a load
        for (const auto& [other, touching] : tightened_once->touching)
            if (std::abs(other - load) < nearest) nearest = std::abs(other - load), options.touching_start = touching;
    } else if (same_joint) {
        tightened_once = std::make_unique<TightenedOnce>(TightenedOnce{points, fixed_nodes, spring_sizes, preloads, first, tightened, {}});
    }
    FeaStaticResult last = has_load ? solve(nodal_forces, loaded) : first;
    if (!last.ok) {
        last.error += " (with the bolts tight and the working loads on: the load may have pulled the joint fully open. "
                      "Raise the preload, or use larger or more bolts)";
        return last;
    }

    Contact service = read_contact(contact_springs, last.displacement, options.tangential_stabilization, loaded);
    // A part that is pressed bends further than the linear result says, and with it grows what opens the joint and pulls at its bolts.
    std::vector<double> stands = last.displacement;
    if (counts(last.large, last.buckles_at) && last.large->solved && last.large->share > 1.0) {
        for (std::size_t d = 0; d < stands.size(); ++d) stands[d] += last.large->more_mm[d];
        std::vector<Eigen::Vector3d> grip = std::move(service.grip);  // what that adds sideways comes below
        service = read_contact(contact_springs, stands, options.tangential_stabilization, loaded);
        service.grip = std::move(grip);
    }
    if (same_joint && has_load) {
        std::vector<char> touching;
        for (double push : service.press) touching.push_back(push > 0.0);
        tightened_once->touching.emplace_back(load, std::move(touching));
    }
    std::map<int, std::vector<std::array<double, 2>>> clamp_at_bolt;
    auto needed = friction_needed(points, contact_springs, specs, tight, service, clamp_at_bolt);
    std::map<int, double> pulled_n;  // with solved friction: what a face has to hold with that pull
    // A thin cover that sags also pulls its edge inwards. Friction and bolts have to hold that too.
    if (counts(last.large, last.buckles_at)) {
        Contact pulled = service;
        std::map<int, Eigen::Vector3d> held;  // with solved friction: by each face, the whole
        for (std::size_t p = 0; p < contact_springs.size(); ++p) {
            const ContactSpring& s = contact_springs[p];
            if (!(tight.clamp.at(s.group) > 0.0)) continue;  // it slides where only the load presses it on
            if (!last.large->grip_n.empty()) {  // the whole of it, so without what the tightening left there
                pulled.grip[p] = last.large->grip_n[p];
                held.try_emplace(s.group, Eigen::Vector3d::Zero()).first->second += pulled.grip[p] - tight.grip[p];
                continue;
            }
            if (!(service.press[p] > 0.0) || (!solved_friction && p < loaded.slides.size() && loaded.slides[p])) continue;
            Eigen::Vector3d more = Eigen::Vector3d::Zero();
            for (const std::vector<double>* moved : {&last.large->more_mm, &last.large->linear_mm}) {
                if (moved->empty()) continue;
                if (s.opening.empty()) more += RemotePoint::node(*moved, s.b) - RemotePoint::node(*moved, s.a);
                for (const auto& [node, weight] : s.opening) more += weight * RemotePoint::node(*moved, node);
            }
            const Eigen::Vector3d n(s.normal[0], s.normal[1], s.normal[2]);
            const Eigen::Vector3d force = s.k * options.tangential_stabilization * (more - n.dot(more) * n);
            pulled.grip[p] += force;
            held.try_emplace(s.group, Eigen::Vector3d::Zero()).first->second += force;
        }
        // The shanks carry a little of it, because the faces give a little. Counted as if the faces held that too.
        std::map<int, std::vector<char>> bolts_of;
        for (std::size_t p = 0; p < contact_springs.size(); ++p)
            if (tight.clamp.at(contact_springs[p].group) > 0.0 && tight.press[p] > 0.0) {
                auto& holds = bolts_of[contact_springs[p].group];
                holds.resize(bolts.size());
                holds[around_bolt(points, contact_springs[p], specs).bolt] = 1;
            }
        const auto shanks = [&](int group) {
            double sum = 0.0;
            const auto& holds = bolts_of[group];
            for (std::size_t i = 0; i < holds.size(); ++i)
                if (holds[i]) sum += bolts[i].k_side * std::hypot(bolts[i].stretch(last.large->more_mm, 1), bolts[i].stretch(last.large->more_mm, 2));
            return sum;
        };
        if (solved_friction)
            for (const auto& [group, force] : held) pulled_n[group] = force.norm() + shanks(group);
        std::map<int, std::vector<std::array<double, 2>>> same;
        if (!solved_friction)
            for (const auto& [group, force] : friction_needed(points, contact_springs, specs, tight, pulled, same)) {
                auto& need = needed[group];
                need = std::max(need, force + shanks(group));
            }
    }
    if (joint) *joint = tight_joint(points, contact_springs, loaded, tight, service, needed, specs, bolts, friction);

    json rows = json::array(), faces = json::array(), warnings = json::array();
    std::string verdict = "pass";
    const auto lower = [&](const char* to) {
        if (verdict != "fail") verdict = to;
    };
    double worst_proof = 0.0;
    bool worst_bent = false;
    std::vector<double> squeeze_limits(bolts.size(), 0.0);
    for (std::size_t i = 0; i < bolts.size(); ++i) {
        const BoltSpec& s = specs[i];
        const double tension = s.preload + bolts[i].force_n + bolts[i].k_axial * bolts[i].stretch(stands, 0);
        const Eigen::Vector2d sideways(bolts[i].stretch(stands, 1) - bolts[i].stretch(first.displacement, 1),
                                       bolts[i].stretch(stands, 2) - bolts[i].stretch(first.displacement, 2));
        const double side = s.k_side * sideways.norm();
        const auto now = [&](int row) { return bolts[i].stiffness(static_cast<std::size_t>(row)) * bolts[i].stretch(stands, row); };
        const auto bend = end_moments(s.length, {now(1), now(2)}, {now(3), now(4)});
        const double moment = std::max(bend[0].norm(), bend[1].norm());
        if (joint) joint->bolts[i].pull_n = tension, joint->bolts[i].side_n = s.k_side * sideways, joint->bolts[i].bend_nmm = bend;
        const double proof_load = s.area * s.proof, bending = moment / s.section_modulus();
        const double used = pull_and_bending(tension / proof_load, bending / s.proof);
        const double parts = squash[i] > 0.0 ? s.preload / squash[i] : 0.0;
        json row = {{"name", s.name}, {"size", s.size}, {"grade", s.grade}, {"preload_n", s.preload},
                    {"bolt_force_n", tension}, {"added_by_load_n", tension - s.preload}, {"side_force_n", side},
                    {"bolt_stress_mpa", tension / s.area}, {"bending_moment_nmm", moment}, {"bending_stress_mpa", bending},
                    {"proof_load_n", proof_load}, {"proof_used", tension / proof_load}, {"used_with_bending", used},
                    {"bolt_stiffness_n_per_mm", s.k_axial}, {"parts_stiffness_n_per_mm", parts},
                    {"load_share", parts > 0.0 ? json(s.k_axial / (s.k_axial + parts)) : json(nullptr)}};
        {
            const double pressure = tension / bolts[i].seat_area;
            row["head_pressure_mpa"] = pressure;
            // Like the bolted_joint calculator: metal squeezed under a head is held by the metal around it.
            const double crush = part_yield[i] * bolts[i].ultimate_over_yield;
            row["head_pressure_limit_mpa"] = crush;
            if (pressure <= crush) squeeze_limits[i] = crush;
            if (pressure > crush) {
                lower("marginal");
                warnings.push_back(s.name + " presses on the part with " + num(pressure) + " MPa, more than the " + num(crush) +
                                   " MPa it can take. The head can sink in and the bolt goes loose. Use larger washers or a lower preload.");
            }
        }
        rows.push_back(std::move(row));
        if (used > worst_proof) worst_proof = used, worst_bent = used > 1.01 * tension / proof_load;
        if (used > 1.0) {
            lower("fail");
            warnings.push_back(tension > proof_load
                                   ? s.name + " is pulled past its proof load and would stretch for good. Use a larger or stronger bolt, or more bolts."
                                   : s.name + " is pulled to " + num(100.0 * tension / proof_load) + " % of its proof load and bent with " + num(bending) +
                                         " MPa besides. Together that stretches it for good. Use stiffer parts, or larger or more bolts.");
        } else if (used > 0.95) {
            lower("marginal");
        }
    }
    last.bolt_squeeze = find_squeeze(points, specs, squeeze_limits, first);
    bool other_contact = false;
    double least_kept = 1.0, least_slip = std::numeric_limits<double>::infinity();
    for (const auto& [group, before] : tight.clamp) {
        const double after = service.clamp.at(group);
        if (!(std::max(before, after) > 0.0)) continue;  // never touch
        if (!needed.count(group)) {
            other_contact = true;
            continue;
        }
        double need = needed.at(group), have = friction * after;
        if (solved_friction)
            for (const FeaContactGroup& g : loaded.groups)
                if (g.group == group) {
                    have = g.friction_limit_n;
                    // Sliding as one uses it all up; the numbers meet only to within the solve.
                    need = g.sliding_share >= 0.999 ? have : std::max(0.0, g.sliding_share) * have;
                    if (const auto pull = pulled_n.find(group); pull != pulled_n.end()) need = std::max(need, pull->second);
                }
        const double slip = need > 1e-3 * friction * std::max(before, after) ? have / need : std::numeric_limits<double>::infinity();
        faces.push_back({{"group", group}, {"clamp_tightened_n", before}, {"clamp_in_service_n", after},
                         {"clamp_kept", before > 0.0 ? json(after / before) : json(nullptr)}, {"friction_needed_n", need}, {"friction_available_n", have},
                         {"slip_safety_factor", std::isfinite(slip) ? json(slip) : json(nullptr)}});
        if (before > 0.0) least_kept = std::min(least_kept, after / before);
        least_slip = std::min(least_slip, slip);
    }
    // The clamp of the whole joint can hide that it opens at one bolt while the parts press harder elsewhere.
    std::string least_at;
    for (std::size_t i = 0; i < bolts.size(); ++i) {
        double kept = std::numeric_limits<double>::infinity();
        for (const auto& [group, clamp] : clamp_at_bolt)
            if (needed.count(group) && clamp[i][0] > 0.2 * specs[i].preload) kept = std::min(kept, clamp[i][1] / clamp[i][0]);
        rows[i]["clamp_kept"] = std::isfinite(kept) ? json(kept) : json(nullptr);
        if (kept < least_kept) {
            least_kept = kept;
            if (bolts.size() > 1) least_at = " at " + specs[i].name;
        }
    }
    if (least_kept < 0.05) {
        lower("fail");
        warnings.push_back("The joint opens" + least_at + " under this load: almost no clamp is left. Raise the preload or use larger or more bolts.");
    } else if (least_kept < 0.25) {
        lower("marginal");
        warnings.push_back("Less than a quarter of the clamp is left" + least_at + " under load. Preload scatter could open this joint.");
    }
    if (solved_friction && least_slip <= 1.0) {
        lower("fail");
        warnings.push_back("The parts slide: this sideways load uses up the friction, and the bolts carry the rest in "
                           "shear. Raise the preload, add bolts, or add dowel pins.");
    } else if (least_slip < 1.0) {
        lower("fail");
        warnings.push_back("The parts would slide: friction cannot hold this sideways load, so the stresses here, which assume "
                           "they grip, do not apply. Raise the preload, add bolts, or add dowel pins sized by hand for the "
                           "whole sideways load: this study does not show pins taking over.");
    } else if (least_slip < 1.5) {
        lower("marginal");
    }
    std::string line = verdict == "pass" ? "The bolted joint holds." : verdict == "marginal" ? "The bolted joint holds with little margin."
                                                                                              : "The bolted joint is not strong enough.";
    line += " The hardest-worked bolt uses " + num(100.0 * worst_proof) + " % of its proof load" + (worst_bent ? ", bending included, " : ", ") +
            num(100.0 * std::max(0.0, least_kept)) + " % of the clamp is left" + least_at;
    if (std::isfinite(least_slip)) line += ", and the slip safety factor is " + num(least_slip);
    report = {{"verdict", verdict}, {"headline", line + "."}, {"friction", solved_friction ? json(nullptr) : json(friction)}, {"bolts", rows},
              {"clamped_faces", faces}, {"warnings", warnings},
              {"not_checked", {"side shear in the bolt itself", "stripping of the threads",
                               "repeated loads", "bolts working loose", "tearing at the edge of a hole"}},
              {"assumptions",
               {"Each bolt is a short beam between its head and nut seats, tightened first and loaded second.",
                "Results are for the preload given. Real preload varies by about 30 % with a torque wrench; the "
                "bolted_joint calculator checks the loosest and tightest bolt.",
                "The pressure under a head or nut is even over the ring it covers.",
                "The metal between head and nut may be pressed past its yield strength, because the metal around holds "
                "it in. head_pressure_limit_mpa limits that pressure; the stress from the loads there counts against yield.",
                "With bolts, this study does not check whether a part tips over: check tipping by hand. Use at "
                "least 4 elements across a part that bends."}}};
    if (other_contact && !solved_friction)
        report["not_checked"].push_back("sliding between parts that no bolt clamps, like a pin along its hole");
    return last;
}

}  // namespace chudware::sim

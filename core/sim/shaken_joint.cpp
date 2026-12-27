#include "sim/shaken_joint.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <limits>

namespace chudware::sim {
namespace {

using nlohmann::json;
constexpr double kNone = std::numeric_limits<double>::infinity();
constexpr double kPi = 3.14159265358979323846;
constexpr Eigen::Index kBoltRows = 7;

// Everything here is linear in the movement, so it is known for each term of it: one column each.
struct Terms {
    Eigen::MatrixXd press;  // per point, N: how much harder it is pressed
    Eigen::MatrixXd clamp;  // per face, the sum of that
    Eigen::MatrixXd grip;   // four per face and bolt: the sideways force there, and its twist as a force
    Eigen::MatrixXd bolt;   // seven per bolt: pull and both sides in N, and in N mm the bending at the head and at the nut
};

Terms read_terms(const TightJoint& joint, const ShakenPart& part) {
    const Eigen::Index terms = static_cast<Eigen::Index>(part.freqs_hz.size()) + 1;
    const Eigen::Index points = static_cast<Eigen::Index>(joint.points.size()), faces = static_cast<Eigen::Index>(joint.faces.size()),
                       bolts = static_cast<Eigen::Index>(joint.bolts.size());
    Terms out{Eigen::MatrixXd::Zero(points, terms), Eigen::MatrixXd::Zero(faces, terms), Eigen::MatrixXd::Zero(4 * faces * bolts, terms),
              Eigen::MatrixXd::Zero(kBoltRows * bolts, terms)};
    const std::size_t dofs = part.points.size();
    for (Eigen::Index t = 0; t < terms; ++t) {
        const double* u = t == 0 ? part.steady_shape.data() : part.mode_shapes.data() + static_cast<std::size_t>(t - 1) * dofs;
        for (Eigen::Index p = 0; p < points; ++p) {
            const TightJoint::Point& at = joint.points[static_cast<std::size_t>(p)];
            Eigen::Vector3d opens = Eigen::Vector3d::Zero();
            for (const auto& [node, weight] : at.opening) opens += weight * Eigen::Vector3d::Map(u + 3 * node);
            const double gap = at.normal.dot(opens);
            out.press(p, t) = -at.k * gap;
            if (!(at.press_n > 0.0)) continue;
            out.clamp(at.face, t) -= at.k * gap;
            if (at.slides) continue;
            const Eigen::Vector3d holds = at.k * (opens - gap * at.normal);
            const Eigen::Index row = 4 * (at.face * bolts + at.bolt);
            const double arm = joint.faces[static_cast<std::size_t>(at.face)].grips[static_cast<std::size_t>(at.bolt)].arm_mm;
            out.grip.block<3, 1>(row, t) += holds;
            if (arm > 0.0) out.grip(row + 3, t) += at.arm.cross(holds).dot(joint.bolts[static_cast<std::size_t>(at.bolt)].axis) / arm;
        }
        for (Eigen::Index b = 0; b < bolts; ++b) {
            const TightJoint::Bolt& bolt = joint.bolts[static_cast<std::size_t>(b)];
            Eigen::Matrix<double, 5, 1> carries;
            for (std::size_t r = 0; r < 5; ++r) {
                double e = 0.0;
                for (std::size_t i = 0; i < bolt.seat.nodes.size(); ++i)
                    for (int c = 0; c < 3; ++c) e += bolt.seat.rows[r][i][static_cast<std::size_t>(c)] * u[3 * bolt.seat.nodes[i] + c];
                carries(static_cast<Eigen::Index>(r)) = bolt.seat.stiffness(r) * e;
            }
            const auto bend = end_moments(bolt.length, carries.segment<2>(1), carries.segment<2>(3));
            out.bolt.block<kBoltRows, 1>(kBoltRows * b, t) << carries.head<3>(), bend[0], bend[1];
        }
    }
    return out;
}

struct FaceWorst {
    double clamp_n = kNone, need_n = 0.0, have_n = 0.0, slip = kNone, slip_hz = 0.0;
};
struct BoltWorst {
    double pull_n = 0.0, swing_n = 0.0, side_n = 0.0, bend_nmm = 0.0, swing_mpa = 0.0, used = 0.0;
};

}  // namespace

Eigen::VectorXd largest_swing(const Eigen::MatrixXcd& parts, Shaking kind, double sigmas) {
    if (kind == Shaking::Sine) return parts.cwiseAbs().rowwise().maxCoeff();
    if (kind == Shaking::Random) return sigmas * parts.rowwise().norm();
    return parts.cwiseAbs().rowwise().sum();
}

double longest(const Eigen::MatrixXcd& parts, const Eigen::Vector3d& rest, Shaking kind, double sigmas, Eigen::Index& wave) {
    if (kind != Shaking::Sine) return rest.norm() + (kind == Shaking::Random ? sigmas * parts.norm() : parts.colwise().norm().sum());
    constexpr int kMoments = 72;
    const double short_of = 1.0 / std::cos(kPi / kMoments);  // the most that a swing is missed by between two of them
    double most = 0.0;
    for (Eigen::Index w = 0; w < parts.cols(); ++w)
        for (int i = 0; i < kMoments; ++i) {
            const double now = (rest + (parts.col(w) * std::polar(short_of, 2.0 * kPi * i / kMoments)).real()).norm();
            if (now > most) most = now, wave = w;
        }
    return most;
}

json shaken_joint(const TightJoint& joint, const ShakenPart& part, const ShakenStress& r, Shaking kind, double sigmas,
                  const char* what, std::vector<std::string>& warnings) {
    const Terms terms = read_terms(joint, part);
    const std::size_t faces = joint.faces.size(), bolts = joint.bolts.size();
    std::vector<FaceWorst> face(faces);
    std::vector<BoltWorst> bolt(bolts);
    const auto see_face = [&](std::size_t f, double clamp, double need, double hz) {
        FaceWorst& w = face[f];
        w.clamp_n = std::min(w.clamp_n, clamp);
        const double have = joint.faces[f].friction * std::max(clamp, 0.0);
        const double slip = need > 1e-3 * joint.faces[f].friction * joint.faces[f].tightened_n ? have / need : kNone;
        if (slip < w.slip || (w.slip == kNone && need >= w.need_n)) w.slip = slip, w.need_n = need, w.have_n = have, w.slip_hz = hz;
    };
    const auto see_bolt = [&](std::size_t b, double pull, double side, double bend) {
        const TightJoint::Bolt& of = joint.bolts[b];
        pull += of.pull_n;
        bolt[b].pull_n = std::max(bolt[b].pull_n, pull);
        bolt[b].side_n = std::max(bolt[b].side_n, side);
        bolt[b].bend_nmm = std::max(bolt[b].bend_nmm, bend);
        bolt[b].used = std::max(bolt[b].used, pull_and_bending(pull / of.area_mm2 / of.proof_mpa, bend / of.section_mm3 / of.proof_mpa));
    };
    // The stress in the thread swings with the pull and the bending together, most at one spot of its rim.
    for (std::size_t b = 0; b < bolts; ++b) {
        constexpr int kSpots = 24;
        const TightJoint::Bolt& of = joint.bolts[b];
        Eigen::Matrix<double, Eigen::Dynamic, kBoltRows> rim = Eigen::Matrix<double, Eigen::Dynamic, kBoltRows>::Zero(2 * kSpots, kBoltRows);
        rim.col(0).setConstant(1.0 / of.area_mm2);
        for (int k = 0; k < 2 * kSpots; ++k) {
            const double turn = 2.0 * kPi * k / kSpots;
            rim.block<1, 2>(k, k < kSpots ? 3 : 5) << std::cos(turn) / of.section_mm3, std::sin(turn) / of.section_mm3;
        }
        bolt[b].swing_mpa = largest_swing(rim * terms.bolt.middleRows(static_cast<Eigen::Index>(kBoltRows * b), kBoltRows) * r.waves, kind, sigmas).maxCoeff();
    }
    const auto steady_grip = [&](std::size_t f, std::size_t b) -> const Eigen::Vector4d& { return joint.faces[f].grips[b].steady_n; };

    // The most that the shaking takes off each point or adds to it.
    const Eigen::VectorXd change = largest_swing(terms.press * r.waves, kind, sigmas);
    if (kind == Shaking::Sine) {
        const Eigen::MatrixXcd clamp = terms.clamp * r.waves, grip = terms.grip * r.waves, pull = terms.bolt * r.waves;
        constexpr int kMoments = 72;
        for (Eigen::Index w = 0; w < r.waves.cols(); ++w) {
            const double hz = r.waves_hz[static_cast<std::size_t>(w)];
            for (int m = 0; m < kMoments; ++m) {
                const std::complex<double> turn = std::polar(1.0, 2.0 * kPi * m / kMoments);
                const auto now = [&](const Eigen::MatrixXcd& of, std::size_t row) { return (of(static_cast<Eigen::Index>(row), w) * turn).real(); };
                for (std::size_t f = 0; f < faces; ++f) {
                    double need = 0.0;
                    for (std::size_t b = 0; b < bolts; ++b) {
                        Eigen::Vector4d g = steady_grip(f, b);
                        for (std::size_t k = 0; k < 4; ++k) g(static_cast<Eigen::Index>(k)) += now(grip, 4 * (f * bolts + b) + k);
                        need += g.norm();
                    }
                    see_face(f, joint.faces[f].clamp_n + now(clamp, f), need, hz);
                }
                for (std::size_t b = 0; b < bolts; ++b) {
                    const TightJoint::Bolt& of = joint.bolts[b];
                    const std::size_t row = kBoltRows * b;
                    const auto with = [&](const Eigen::Vector2d& steady, std::size_t at) {
                        return (steady + Eigen::Vector2d(now(pull, row + at), now(pull, row + at + 1))).norm();
                    };
                    see_bolt(b, now(pull, row), with(of.side_n, 1), std::max(with(of.bend_nmm[0], 3), with(of.bend_nmm[1], 5)));
                }
            }
            for (std::size_t b = 0; b < bolts; ++b) bolt[b].swing_n = std::max(bolt[b].swing_n, std::abs(pull(static_cast<Eigen::Index>(kBoltRows * b), w)));
        }
    } else {
        // Random: the parts are independent, so their squares add up. Shock: all may peak at once. The length of a force
        // is taken over all its directions together, and the least clamp with the largest need. So this is never too good.
        const Eigen::MatrixXd parts = r.waves.real();
        const auto most = [&](const Eigen::MatrixXd& of, Eigen::Index row, Eigen::Index rows) {
            const Eigen::MatrixXd each = of.middleRows(row, rows) * parts;
            return kind == Shaking::Random ? sigmas * each.norm() : each.colwise().norm().sum();
        };
        for (std::size_t f = 0; f < faces; ++f) {
            double need = 0.0;
            for (std::size_t b = 0; b < bolts; ++b) need += steady_grip(f, b).norm() + most(terms.grip, static_cast<Eigen::Index>(4 * (f * bolts + b)), 4);
            see_face(f, joint.faces[f].clamp_n - most(terms.clamp, static_cast<Eigen::Index>(f), 1), need, 0.0);
        }
        for (std::size_t b = 0; b < bolts; ++b) {
            const TightJoint::Bolt& of = joint.bolts[b];
            const Eigen::Index row = static_cast<Eigen::Index>(kBoltRows * b);
            const auto with = [&](const Eigen::Vector2d& steady, Eigen::Index at) { return steady.norm() + most(terms.bolt, row + at, 2); };
            bolt[b].swing_n = most(terms.bolt, row, 1);
            see_bolt(b, bolt[b].swing_n, with(of.side_n, 1), std::max(with(of.bend_nmm[0], 3), with(of.bend_nmm[1], 5)));
        }
    }
    struct Area {
        double all = 0.0, turns = 0.0;
        double percent() const { return all > 0.0 ? 100.0 * turns / all : 0.0; }
    };
    std::vector<Area> pressed(faces), open(faces);  // and how much of it comes apart, or meets
    for (std::size_t p = 0; p < joint.points.size(); ++p) {
        const TightJoint::Point& at = joint.points[p];
        Area& area = (at.press_n > 0.0 ? pressed : open)[static_cast<std::size_t>(at.face)];
        area.all += at.area_mm2;
        if (change(static_cast<Eigen::Index>(p)) > std::abs(at.press_n)) area.turns += at.area_mm2;
    }

    std::string verdict = "pass";
    const auto lower = [&](const char* to) {
        if (verdict != "fail") verdict = to;
    };
    char text[500];
    json rows = json::array(), clamped = json::array();
    bool worst_bent = false;
    double worst_proof = 0.0, least_kept = kNone, least_slip = kNone, lifts = 0.0, closes = 0.0;
    for (std::size_t b = 0; b < bolts; ++b) {
        const TightJoint::Bolt& of = joint.bolts[b];
        const double used = bolt[b].used, pulled = bolt[b].pull_n / of.area_mm2 / of.proof_mpa, swing = bolt[b].swing_mpa,
                     bending = bolt[b].bend_nmm / of.section_mm3;
        json row = {{"name", of.name}, {"bolt_force_n", six_digits(bolt[b].pull_n)}, {"added_by_shaking_n", six_digits(bolt[b].swing_n)},
                    {"side_force_n", six_digits(bolt[b].side_n)}, {"bending_stress_mpa", six_digits(bending)}, {"proof_used", six_digits(pulled)},
                    {"used_with_bending", six_digits(used)}, {"swing_stress_mpa", six_digits(swing)}};
        if (used > worst_proof) worst_proof = used, worst_bent = used > 1.01 * pulled;
        if (used > 1.0) {
            lower("fail");
            if (pulled > 1.0)
                std::snprintf(text, sizeof text, "bolt_overloaded: under %s %s is pulled past its proof load and would stretch for good. Use a "
                              "larger or stronger bolt, or more bolts.", what, of.name.c_str());
            else
                std::snprintf(text, sizeof text, "bolt_overloaded: under %s %s is pulled to %.3g %% of its proof load and bent with %.3g MPa besides. "
                              "Together that stretches it for good. Use stiffer parts, or larger or more bolts.", what, of.name.c_str(), 100.0 * pulled, bending);
            warnings.push_back(text);
        } else if (used > 0.95) {
            lower("marginal");
        }
        if (kind != Shaking::Shock) {  // one shock tires nothing
            row["endurance_fos"] = swing > 0.0 ? json(six_digits(std::min(of.endurance_mpa / swing, 15.0))) : json(15.0);
            if (swing > of.endurance_mpa) {
                lower("marginal");
                std::snprintf(text, sizeof text, "bolt_tires: under %s the stress in %s swings by %.3g MPa each way, more than the %.3g MPa its "
                              "thread stands for ever. It cracks after some time. Raise the preload, or use more or longer bolts.",
                              what, of.name.c_str(), swing, of.endurance_mpa);
                warnings.push_back(text);
            }
        }
        rows.push_back(std::move(row));
    }
    for (std::size_t f = 0; f < faces; ++f) {
        const double kept = face[f].clamp_n / joint.faces[f].tightened_n;
        clamped.push_back({{"group", joint.faces[f].group}, {"clamp_left_n", six_digits(std::max(face[f].clamp_n, 0.0))}, {"clamp_kept", six_digits(std::max(kept, 0.0))},
                           {"friction_needed_n", six_digits(face[f].need_n)}, {"friction_available_n", six_digits(face[f].have_n)},
                           {"slip_safety_factor", std::isfinite(face[f].slip) ? json(six_digits(face[f].slip)) : json(nullptr)},
                           {"lifts_off_percent", six_digits(pressed[f].percent())}, {"closes_percent", six_digits(open[f].percent())}});
        if (kind == Shaking::Sine && std::isfinite(face[f].slip)) clamped.back()["slip_at_hz"] = six_digits(face[f].slip_hz);
        least_kept = std::min(least_kept, kept), least_slip = std::min(least_slip, face[f].slip), lifts = std::max(lifts, pressed[f].percent()), closes = std::max(closes, open[f].percent());
    }
    constexpr const char* kThen = "Then the joint is softer and damps more than this study takes it, so its frequencies and stresses no longer hold.";
    if (least_kept < 0.25) {
        lower(least_kept < 0.05 ? "fail" : "marginal");
        std::snprintf(text, sizeof text, "joint_opens: under %s %s of the clamp between the bolted parts is left. %s Raise the preload, or use "
                      "larger or more bolts.", what, least_kept < 0.05 ? "almost nothing" : "less than a quarter", kThen);
        warnings.push_back(text);
    }
    if (least_slip < 1.5) {
        lower(least_slip < 1.0 ? "fail" : "marginal");
        if (least_slip < 1.0) {
            std::snprintf(text, sizeof text, "joint_slips: under %s the bolted parts slide. Friction holds only %.2g times what it would need to. "
                          "%s Raise the preload, add bolts, or add dowel pins.", what, least_slip, kThen);
            warnings.push_back(text);
        }
    }
    // Two thin rings pulled at the rim: when 30 % lifted, they were 2 % softer one way and 1.6 times as stiff the other.
    constexpr double kMostTurning = 25.0;
    if (lifts > kMostTurning || closes > kMostTurning) {
        std::snprintf(text, sizeof text, "joint_moves: under %s the bolted faces do not keep touching in the same places. %.2g %% of what the bolts press "
                      "together comes apart for a moment, and %.2g %% of what stands open meets. The joint is then softer one way and stiffer the "
                      "other, so the frequencies change with the strength of the shaking. Take them as approximate.", what, lifts, closes);
        warnings.push_back(text);
    }
    std::string line = verdict == "pass" ? "The bolted joint holds." : verdict == "marginal" ? "The bolted joint holds with little margin."
                                                                                              : "The bolted joint is not strong enough.";
    std::snprintf(text, sizeof text, " The hardest-worked bolt uses %.4g %% of its proof load%s", 100.0 * worst_proof, worst_bent ? ", bending included" : "");
    line += text;
    if (faces > 0) std::snprintf(text, sizeof text, ", %.4g %% of the clamp is left", 100.0 * std::max(0.0, least_kept)), line += text;
    if (std::isfinite(least_slip)) std::snprintf(text, sizeof text, ", and the slip safety factor is %.4g", least_slip), line += text;
    return {{"verdict", verdict}, {"headline", line + "."}, {"bolts", rows}, {"clamped_faces", clamped}};
}

}  // namespace chudware::sim

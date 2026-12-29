#include "sim/shaking_study.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <tuple>

#include "sim/fixed_face_stress.h"

namespace chudware::sim {
namespace {

using nlohmann::json;

constexpr double kSigmas = 3.0;    // random shaking stays below three times its root mean square 99.7 % of the time
constexpr double kMostFos = 15.0;  // as in a static study
constexpr double kMostLife = 1e9;  // s, thirty years, or sweeps: longer than any shaking

double rounded(double value) { return six_digits(value); }

bool positive(const json& value) { return value.is_number() && std::isfinite(value.get<double>()) && value.get<double>() > 0.0; }

// Frequencies that cover a band.
std::vector<double> band(double low, double high) {
    std::vector<double> out{low, high};
    for (int i = 1; i < 200; ++i) out.push_back(low * std::pow(high / low, i / 200.0));
    return out;
}

// What throws the peak off, in percent: the elements at the highest stresses differ by so much.
double mesh_error_percent(const ShakenStress& r, const std::vector<std::uint8_t>& marked) {
    double peak = 0.0, squares = 0.0;
    int high = 0;
    const auto counts = [&](std::size_t i) { return r.counted[i] && !marked[i]; };
    for (std::size_t i = 0; i < r.von_mises.size(); ++i)
        if (counts(i)) peak = std::max(peak, r.von_mises[i]);
    for (std::size_t i = 0; i < r.von_mises.size(); ++i)
        if (counts(i) && r.von_mises[i] >= 0.9 * peak && std::isfinite(r.scatter[i])) squares += r.scatter[i] * r.scatter[i], ++high;
    if (high == 0 || !(peak > 0.0)) return std::nan("");
    const double error = 100.0 * std::sqrt(squares / high) / peak;
    constexpr double kReadingAtFace = 5.0;  // as in a static study
    return r.held_mpa > peak ? error * r.held_error_gain + kReadingAtFace + curve_error(r.held_curve) + std::max(r.held_forces_error, 0.0) : error;
}

std::string time_text(double s) {
    const auto [size, unit] = s < 120.0 ? std::pair{1.0, "s"} : s < 7200.0 ? std::pair{60.0, "min"} : s < 172800.0 ? std::pair{3600.0, "h"} : std::pair{86400.0, "days"};
    char text[40];
    std::snprintf(text, sizeof text, s / size < 99.5 ? "%.2g %s" : "%.0f %s", s / size, unit);
    return text;
}

// 0 where the steady tension alone breaks the part, which leaves no strength to swing against.
double factor_of(double used) { return used > 1000.0 ? 0.0 : 1.0 / std::max(used, 1.0 / kMostFos); }

// What the sine and the random shaking take of the life of the part, 1 for all of it.
struct Wear {
    struct Source {
        const char* kind;
        std::size_t axis;           // of the directions it is shaken along
        std::vector<double> taken;  // n: 0 where the stress is not counted or not the part's own
        double at_face;             // and at a held face
        int face_node;
    };
    std::vector<Source> sources;
    std::size_t axis = 0;  // whose blocks are being made
    bool complete = true;  // false when one of them has no end or no known life
    bool tires = false;    // one of them is stronger than the material stands for ever
};

// `lasts`: how many seconds random shaking goes on, or how often a sine sweeps. 0 when it is not known.
json block(const ShakenStress& r, const ShakenPart& part, const std::vector<const char*>& factor_keys,
           const LooseTets& loose_tets, const std::vector<InnerEdge>& inner_edges, const char* what, double lasts,
           Wear& wear, std::vector<std::string>& warnings) {
    const std::size_t n = r.von_mises.size();
    const auto place = [&](int node) {
        json at = json::array();
        for (std::size_t k = 0; k < 3; ++k) at.push_back(rounded(part.points[3 * static_cast<std::size_t>(node) + k]));
        return at;
    };
    std::vector<double> stress(n);
    json field = json::array();
    std::size_t highest = 0;  // with the rows beside held faces
    for (std::size_t i = 0; i < n; ++i) {
        field.push_back(rounded(r.von_mises[i]));
        stress[i] = part.unjudged.empty() || !part.unjudged[i] ? r.von_mises[i] : 0.0;
        if (stress[i] > stress[highest]) highest = i;
    }
    json out{{"max_von_mises_mpa", rounded(r.peak_mpa)},
             {"max_von_mises_raw_mpa", rounded(stress[highest])},
             {"max_disp_mm", rounded(r.disp_mm)},
             {"peak_at_mm", place(r.peak_node)},
             {"peak_at_fixed_face", r.peak_node == r.held_node && r.held_mpa > 0.0}};
    if (part.load_shape) out["peak_parts_mpa"] = {{"steady", rounded(r.steady_mpa)}, {"shaking", rounded(r.swing_mpa)}};

    const auto zone = loose_zone(loose_tets, part.tets, 10, n);
    const auto corner = inner_corner_zone(inner_edges, part.points, part.tets, 10, stress);
    std::vector<std::uint8_t> marked(n);
    for (std::size_t i = 0; i < n; ++i)
        marked[i] = static_cast<std::uint8_t>((!zone.empty() && zone[i] ? 1 : 0) | (!corner.edge.empty() && corner.edge[i] >= 0 ? 2 : 0));

    std::vector<SummaryExtreme> extremes = {{"max_von_mises_mpa", &stress, true, &r.counted}};
    std::vector<std::vector<double>> factors(factor_keys.size());
    for (std::size_t s = 0; s < factors.size(); ++s) {
        double least = kMostFos, raw = kMostFos;
        for (std::size_t i = 0; i < n; ++i) {
            factors[s].push_back(factor_of(r.used[s][i]));
            if (r.counted[i]) least = std::min(least, factors[s].back());
            if (part.unjudged.empty() || !part.unjudged[i]) raw = std::min(raw, factors[s].back());
        }
        const double held = factor_of(r.held_used[s]);
        out[factor_keys[s]] = rounded(std::min(least, held));
        out[std::string(factor_keys[s]) + "_raw"] = rounded(raw);
        extremes.push_back({factor_keys[s], &factors[s], false, &r.counted});
        if (r.held_mpa > 0.0) extremes.back().beside = held;
    }
    const bool sweeps = !r.life_sweeps.empty(), sine = !r.waves_hz.empty();
    const char* life_key = sweeps ? "life_sweeps" : "life_s";
    std::array<std::vector<double>, 2> lives;
    for (const auto& [key, of, at_face, life] : {std::tuple{"life_s", &r.life_s, r.held_life_s, &lives[0]},
                                                 std::tuple{"life_sweeps", &r.life_sweeps, r.held_life_sweeps, &lives[1]}}) {
        if (of->empty()) continue;
        double least = kMostLife;
        for (std::size_t i = 0; i < n; ++i) {
            life->push_back(std::min((*of)[i], kMostLife));
            if (r.counted[i]) least = std::min(least, life->back());
        }
        const double held = std::min(at_face, kMostLife);
        out[key] = rounded(std::min(least, held));
        extremes.push_back({key, life, false, &r.counted});
        if (r.held_mpa > 0.0) extremes.back().beside = held;
    }
    if (r.held_mpa > 0.0) extremes.front().beside = r.held_mpa;
    for (SummaryExtreme& x : extremes) {
        x.marked = &marked;
        if (r.held_node >= 0)
            for (std::size_t k = 0; k < 3; ++k) x.beside_at[k] = part.points[3 * static_cast<std::size_t>(r.held_node) + k];
    }
    // About a place of the mesh, not about this shaking: the report tells each once.
    json notes = json::array();
    if (!loose_tets.empty())
        if (const std::string text = mark_loose_extremes(out, zone, part.points, extremes); !text.empty()) notes.push_back(text);
    if (const std::string text = mark_inner_corner(out, corner, inner_edges, part.points, extremes); !text.empty()) notes.push_back(text);
    if (!notes.empty()) out["mesh_notes"] = std::move(notes);

    const double error = mesh_error_percent(r, marked);
    const bool coarse = r.held_too_coarse && r.held_mpa >= r.peak_mpa;
    out["peak_stress_mesh_error_percent"] = coarse || !std::isfinite(error) ? json() : json(rounded(error));
    const auto factor = [&](const char* key) {
        const json own = own_value(out, key);
        return own.is_number() ? own.get<double>() : kMostFos;
    };
    char text[600];
    if (int beside = -1; stress[highest] > 1.05 * r.peak_mpa &&
                         !clamp_was_read(part.points, part.fixed_nodes, r.held_read, highest, part.edge_mm, beside)) {
        const double* at = &part.points[3 * highest];
        std::snprintf(text, sizeof text,
                      "peak excluded near fixtures: under %s the mesh shows %.4g MPa beside a held face at (%.4g, %.4g, "
                      "%.4g) mm, and the reported peak of %.4g MPa leaves that out. The part is too thin behind that face "
                      "to tell how much of it is real and how much the rigid clamp's own error. To be safe, judge that "
                      "spot by max_von_mises_raw_mpa and the factors that end in _raw.",
                      what, stress[highest], at[0], at[1], at[2], r.peak_mpa);
        warnings.push_back(text);
    } else if (const int spot = stressed_beside_clamp(part.tets, stress, part.fixed_nodes, r.counted, r.at_face());
               spot >= 0 && stress[static_cast<std::size_t>(spot)] > 1.05 * r.peak_mpa) {
        const double* at = &part.points[3 * static_cast<std::size_t>(spot)];
        std::snprintf(text, sizeof text,
                      "peak excluded near fixtures: under %s the mesh shows %.4g MPa at (%.4g, %.4g, %.4g) mm, close to a held "
                      "face but not on it. The reported peak of %.4g MPa leaves that out, because so close to a rigid clamp "
                      "the mesh cannot tell a real stress from the clamp's own error. If the part has a hole, a notch or a "
                      "dip there, judge it by that number.",
                      what, stress[static_cast<std::size_t>(spot)], at[0], at[1], at[2], r.peak_mpa);
        warnings.push_back(text);
    }
    if (const double fos = factor("min_fos"); fos < 1.0) {
        std::snprintf(text, sizeof text,
                      "yields_while_shaking: under %s the part yields, with a safety factor of %.2g. The numbers past "
                      "yielding only show that, they are not the real stress.", what, fos);
        warnings.push_back(text);
    } else if (const double cracks = factor("endurance_fos"); cracks < 1e-3) {
        warnings.push_back(std::string("cracks_while_shaking: what stays on the part alone pulls harder than the material's ultimate "
                                       "strength, so under ") + what + " the part cracks. Lower the steady load or the preload of the bolts.");
    } else if (const json life = own_value(out, life_key); cracks < 1.0 && !(lasts > 0.0 && life.is_number() && life.get<double>() >= kLives * lasts)) {
        std::string when = "after some time";
        if (life.is_number())
            when = sweeps ? after_sweeps(life.get<double>())
                          : "after about " + time_text(life.get<double>()) + (sine ? " at the frequency that is worst for it" : "");
        if (life.is_number() && lasts > 0.0) {
            char times[120];
            std::snprintf(times, sizeof times, ", %s times as %s, and it should last %.0f times as %s", two_digits(life.get<double>() / lasts).c_str(),
                          sweeps ? "many as there are" : "long as it shakes", kLives, sweeps ? "many" : "long");
            when += times;
        }
        std::snprintf(text, sizeof text,
                      "cracks_while_shaking: under %s the part does not yield, but the stress is %.2g times what "
                      "its material stands for ever%s. It cracks %s. Lower the stress, or limit how long it "
                      "shakes.", what, 1.0 / cracks, part.load_shape ? " beside the stress that stays" : "", when.c_str());
        warnings.push_back(text);
    }
    if (const json life = own_value(out, life_key); life.is_number() && lasts > 0.0) {
        if (!sweeps) out["duration_s"] = lasts;
        out["life_factor"] = rounded(life.get<double>() / lasts);
    }
    if (const std::vector<double>& life = sweeps ? r.life_sweeps : r.life_s; !life.empty() && lasts > 0.0) {
        Wear::Source source{sine ? "sine" : "random", wear.axis, std::vector<double>(n, 0.0),
                            r.held_mpa > 0.0 ? lasts / (sweeps ? r.held_life_sweeps : r.held_life_s) : 0.0, r.held_node};
        for (std::size_t i = 0; i < n; ++i)
            if (r.counted[i] && !marked[i]) source.taken[i] = lasts / life[i];
        wear.sources.push_back(std::move(source));
        wear.tires = wear.tires || factor("endurance_fos") < 1.0;
    } else if (!sine || life.empty() || factor("endurance_fos") < 1.0) {
        wear.complete = false;
    }
    out["von_mises"] = std::move(field);
    json movement = json::array();
    for (const double u : r.movement) movement.push_back(rounded(u));
    out["movement"] = std::move(movement);
    return out;
}

// The shares that everything takes at one place, added up (Miner), as the "life" of `out`. `axes` has the blocks of each direction,
// and `wear` what they take. `other` tests are taken to have worn the same place.
void add_up_life(json& out, const std::vector<json>& axes, const Wear& wear, double other, const std::vector<double>& points,
                 std::vector<std::string>& warnings) {
    if (!wear.complete || wear.sources.empty()) return;
    double most = -1.0;
    bool tires = wear.tires;
    std::string of = "the part";
    json by, at, by_axis;
    const auto split = [&](auto&& each) {  // each(add) calls add(kind, axis, share)
        std::map<std::string, double> kinds;
        std::vector<double> along(axes.size(), 0.0);
        each([&](const std::string& kind, std::size_t axis, double share) { kinds[kind] += share, along[axis] += share; });
        by = json::object(), by_axis = json::array();
        for (const auto& [kind, share] : kinds) by[kind] = rounded(share);
        for (const double share : along) by_axis.push_back(rounded(share));
    };
    const auto place = [&](int node) {
        json xyz = json::array();
        for (std::size_t k = 0; k < 3; ++k) xyz.push_back(rounded(points[3 * static_cast<std::size_t>(node) + k]));
        return xyz;
    };
    const auto take = [&](auto&& share, int node) {
        double all = 0.0;
        for (const Wear::Source& s : wear.sources) all += share(s);
        if (!(all > most)) return;
        most = all, at = node < 0 ? json() : place(node);
        split([&](auto&& add) {
            for (const Wear::Source& s : wear.sources) add(s.kind, s.axis, share(s));
        });
    };
    for (std::size_t i = 0; i < wear.sources.front().taken.size(); ++i)
        take([&](const Wear::Source& s) { return s.taken[i]; }, static_cast<int>(i));
    const auto face = std::max_element(wear.sources.begin(), wear.sources.end(), [](const auto& a, const auto& b) { return a.at_face < b.at_face; });
    if (face->at_face > 0.0) take([](const Wear::Source& s) { return s.at_face; }, face->face_node);
    // A weld or bolt may crack at another spot of it in each, so its shares are at least what one spot takes.
    struct Share {
        const char* kind;
        std::size_t axis;
        double taken;
        json at;
    };
    std::map<std::string, std::vector<Share>> joints;
    for (std::size_t axis = 0; axis < axes.size(); ++axis)
        for (const char* kind : {"sine", "random"})
            for (const char* of_joint : {"welds", "bolts"})
                for (const json& each : axes[axis].value(kind, json::object()).value(of_joint, json::object()).value(of_joint, json::array())) {
                    const json life = of_joint == std::string("welds") ? each.value("crack", json::object()) : each;
                    const bool tired = life.value("endurance_fos", kMostFos) < 1.0;
                    if (!life.contains("life_factor")) {
                        if (tired) return;  // nobody said when that ends
                        continue;
                    }
                    joints[each.value("name", std::string())].push_back(
                        {kind, axis, 1.0 / std::max(life["life_factor"].get<double>(), 1.0 / kMostLife), life["at_mm"]});
                    tires = tires || tired;
                }
    for (const auto& [name, shares] : joints) {
        double all = 0.0, top = 0.0;
        json spot;
        for (const Share& s : shares) {
            all += s.taken;
            if (s.taken >= top) top = s.taken, spot = s.at;
        }
        if (!(all > most)) continue;
        most = all, of = name, at = spot;
        split([&](auto&& add) {
            for (const Share& s : shares) add(s.kind, s.axis, s.taken);
        });
    }
    const double lives = 1.0 / std::max(most + other, 1.0 / kMostLife);
    const bool enough = lives >= kLives || !(tires || other > 0.0);
    out["life"] = {{"life_factor", rounded(lives)}, {"used", rounded(most)}, {"used_by", by}, {"of", of}, {"at_mm", at}, {"enough", enough}};
    if (axes.size() > 1) out["life"]["used_by_axis"] = by_axis;
    if (other > 0.0) out["life"]["used_before"] = other;
    if (enough || wear.sources.size() + (other > 0.0 ? 1 : 0) < 2) return;
    char text[400];
    std::snprintf(text, sizeof text,
                  "cracks_while_shaking: all the shaking together%s takes %.2g times the life of %s, so it lasts %s times as long as all of it. "
                  "It should last %.0f times as long.", other > 0.0 ? ", with the tests before," : "", most + other, of.c_str(),
                  two_digits(lives).c_str(), kLives);
    warnings.push_back(text);
}

// What a direction is called in a text.
std::string axis_name(const Eigen::Vector3d& d) {
    for (int k = 0; k < 3; ++k)
        if (std::abs(d[k]) > 1.0 - 1e-9) return std::string(1, "XYZ"[k]);
    char text[80];
    std::snprintf(text, sizeof text, "(%.3g, %.3g, %.3g)", d.x(), d.y(), d.z());
    return text;
}

// Every kind of shaking along one direction. `along` follows its name in a text.
json shaken_along(const ShakenAlong& at, const BaseMotion& motion, const std::vector<const char*>& factor_keys, const LooseTets& loose_tets,
                  const std::vector<InnerEdge>& inner_edges, const SimCancelToken& cancel, const std::string& along, const TightJoint* joint,
                  Wear& wear, std::vector<std::string>& warnings) {
    const ShakenPart& part = at.part;
    json out = json::object();
    if (!motion.sweep_hz.empty()) {
        const ShakenStress r = shaken_by_sine(part, motion, cancel);
        if (!r.error.empty()) return json{{"error", r.error}};
        const double sweeps = motion.sweep_oct_min > 0.0 ? motion.sweeps : 0.0;
        json sine = block(r, part, factor_keys, loose_tets, inner_edges, ("the sine" + along).c_str(), sweeps, wear, warnings);
        if (sweeps > 0.0) sine["sweep_oct_min"] = motion.sweep_oct_min, sine["sweeps"] = sweeps;
        if (motion.by_force && motion.levels.empty()) {}
        else if (motion.levels.empty()) sine["accel_g"] = motion.accel_g;
        else sine["levels"] = motion.levels;
        sine["peak_stress_hz"] = rounded(r.at_hz);
        sine["peak_disp_hz"] = rounded(r.disp_at_hz);
        if (joint) sine["bolts"] = shaken_joint(*joint, part, r, Shaking::Sine, 1.0, sweeps, ("the sine" + along).c_str(), warnings);
        if (at.welds) sine["welds"] = shaken_welds(*at.welds, r, Shaking::Sine, 1.0, sweeps, ("the sine" + along).c_str(), warnings);
        if (at.directional) sine["directional"] = shaken_directions(*at.directional, part, r, Shaking::Sine, 1.0, ("the sine" + along).c_str(), warnings);
        sine["supports"] = supports_while_shaken(at.held, r, Shaking::Sine, 1.0);
        out["sine"] = std::move(sine);
    }
    if (!motion.psd.empty()) {
        BaseMotion highest = motion;
        highest.sigmas = kSigmas;
        const ShakenStress r = shaken_at_random(part, highest, cancel);
        if (!r.error.empty()) return json{{"error", r.error}};
        json random = block(r, part, factor_keys, loose_tets, inner_edges, ("the random shaking" + along).c_str(), motion.duration_s, wear, warnings);
        random["sigmas"] = kSigmas;
        random["rms_von_mises_mpa"] = rounded(r.swing_mpa / kSigmas);
        if (joint) random["bolts"] = shaken_joint(*joint, part, r, Shaking::Random, kSigmas, motion.duration_s, ("the random shaking" + along).c_str(), warnings);
        if (at.welds) random["welds"] = shaken_welds(*at.welds, r, Shaking::Random, kSigmas, motion.duration_s, ("the random shaking" + along).c_str(), warnings);
        if (at.directional) random["directional"] = shaken_directions(*at.directional, part, r, Shaking::Random, kSigmas, ("the random shaking" + along).c_str(), warnings);
        random["supports"] = supports_while_shaken(at.held, r, Shaking::Random, kSigmas);
        out["random"] = std::move(random);
    }
    if (!motion.shock.empty()) {
        ShakenPart once = part;  // one shock tires nothing: only yielding counts
        std::vector<const char*> keys;
        if (!factor_keys.empty() && once.strengths.front().ultimate.empty()) keys.push_back(factor_keys.front());
        once.strengths.resize(keys.size());
        const ShakenStress r = shaken_by_shock(once, motion, cancel);
        if (!r.error.empty()) return json{{"error", r.error}};
        Wear none;
        json shock = block(r, once, keys, loose_tets, inner_edges, ("the shock" + along).c_str(), 0.0, none, warnings);
        shock["levels"] = motion.shock;
        shock["q"] = motion.shock_q;
        shock["likely_von_mises_mpa"] = rounded(r.likely_mpa);
        shock["max_accel_g"] = rounded(r.accel_g);
        if (joint) shock["bolts"] = shaken_joint(*joint, part, r, Shaking::Shock, 1.0, 0.0, ("the shock" + along).c_str(), warnings);
        if (at.welds) shock["welds"] = shaken_welds(*at.welds, r, Shaking::Shock, 1.0, 0.0, ("the shock" + along).c_str(), warnings);
        if (at.directional) shock["directional"] = shaken_directions(*at.directional, part, r, Shaking::Shock, 1.0, ("the shock" + along).c_str(), warnings);
        shock["supports"] = supports_while_shaken(at.held, r, Shaking::Shock, 1.0);
        out["shock"] = std::move(shock);
        char text[400];
        double least = 1.0;
        for (const double hz : part.freqs_hz) least = std::min(least, motion.damping_at(hz));
        if (least < 0.999 / (2.0 * motion.shock_q)) {
            std::snprintf(text, sizeof text,
                          "shock_damping: the shock spectrum is for oscillators with Q = %.3g (%.2g %% damping), and the part has "
                          "%.2g %%. It can go further than the spectrum says. Use a spectrum for its own damping.",
                          motion.shock_q, 50.0 / motion.shock_q, 100.0 * least);
            warnings.push_back(text);
        }
        const auto top = std::max_element(motion.shock.begin(), motion.shock.end(), [](const auto& a, const auto& b) { return a[1] < b[1]; });
        if (part.freqs_hz.back() < (*top)[0]) {
            std::snprintf(text, sizeof text,
                          "shock_modes: the shock is strongest from %.4g Hz on, and the last solved mode is at %.4g Hz. What lies above is "
                          "taken to follow the supports. Solve more modes and compare.", (*top)[0], part.freqs_hz.back());
            warnings.push_back(text);
        }
    }
    return out;
}

// Whether `a` is harder on the part than `b`, two blocks of one kind.
bool harder(const json& a, const json& b) {
    const auto least = [](const json& of) {
        json fos = own_value(of, "min_fos");
        const json own = of.value("directional", json::object()).value("fos", json());
        return own.is_number() && !(fos.is_number() && fos.get<double>() <= own.get<double>()) ? own : fos;
    };
    const json fos = least(a), other = least(b);
    if (fos.is_number() && other.is_number() && fos != other) return fos.get<double>() < other.get<double>();
    return a["max_von_mises_mpa"].get<double>() > b["max_von_mises_mpa"].get<double>();
}

}  // namespace

std::string read_base_motion(const json& study, std::optional<BaseMotion>& motion) {
    motion.reset();
    const auto found = study.find("base_motion");
    if (found == study.end() || found->is_null()) return {};
    if (!found->is_object()) return "base_motion must be an object";
    for (const auto& [key, value] : found->items())
        if (key != "direction" && key != "damping" && key != "accel_g" && key != "sweep_hz" && key != "psd" &&
            key != "sine_levels" && key != "shock_levels" && key != "shock_q" && key != "duration_s" &&
            key != "damping_levels" && key != "sweep_oct_min" && key != "sweeps" && key != "life_used" &&
            key != "axes" && key != "response_at" && key != "force")
            return "base_motion has an unknown key: " + key;
    BaseMotion read;
    if (const auto force = found->find("force"); force != found->end() && !force->is_null()) {
        for (const char* key : {"direction", "axes", "accel_g", "shock_levels"})
            if (found->contains(key) && !(*found)[key].is_null())
                return std::string("base_motion.force swings by itself, so base_motion.") + key + " cannot come with it";
        read.by_force = true;
        read.direction = Eigen::Vector3d::UnitX();
    }
    const auto direction_of = [](const json& d, Eigen::Vector3d& to) -> const char* {
        if (!d.is_array() || d.size() != 3) return " needs three numbers";
        for (std::size_t k = 0; k < 3; ++k) {
            if (!d[k].is_number()) return " needs three numbers";
            to[static_cast<Eigen::Index>(k)] = d[k].get<double>();
        }
        const double length = to.norm();
        if (!std::isfinite(length) || !(length > 0.0)) return " has no length";
        to /= length;
        return nullptr;
    };
    if (const auto d = found->find("direction"); d != found->end())
        if (const char* bad = direction_of(*d, read.direction)) return std::string("base_motion.direction") + bad;
    if (const auto axes = found->find("axes"); axes != found->end()) {
        if (found->contains("direction")) return "base_motion takes a direction or axes, not both";
        if (!axes->is_array() || axes->empty() || axes->size() > 3) return "base_motion.axes needs one to three directions";
        read.more_directions.resize(axes->size() - 1);
        for (std::size_t i = 0; i < axes->size(); ++i)
            if (const char* bad = direction_of((*axes)[i], i == 0 ? read.direction : read.more_directions[i - 1]))
                return std::string("each of base_motion.axes is a direction: one of them") + bad;
    }
    if (const auto places = found->find("response_at"); places != found->end() && !places->is_null()) {
        if (!places->is_array() || places->size() > 12) return "base_motion.response_at is a list of at most 12 points [x, y, z] in mm";
        for (const json& at : *places) {
            Eigen::Vector3d point;
            for (std::size_t k = 0; k < 3; ++k) {
                if (!at.is_array() || at.size() != 3 || !at[k].is_number() || !std::isfinite(at[k].get<double>()))
                    return "each point of base_motion.response_at is [x, y, z] in mm";
                point[static_cast<Eigen::Index>(k)] = at[k].get<double>();
            }
            read.response_at.push_back(point);
        }
    }
    if (const auto z = found->find("damping"); z != found->end()) {
        if (!positive(*z) || z->get<double>() >= 1.0) return "base_motion.damping must lie between 0 and 1";
        read.damping = z->get<double>();
    }
    if (const auto a = found->find("accel_g"); a != found->end()) {
        if (!positive(*a)) return "base_motion.accel_g must be positive";
        read.accel_g = a->get<double>();
    }
    if (const auto sweep = found->find("sweep_hz"); sweep != found->end() && !sweep->is_null()) {
        if (!sweep->is_array() || sweep->size() > 10000) return "base_motion.sweep_hz must be a list of at most 10000 frequencies";
        for (const json& f : *sweep) {
            if (!positive(f)) return "base_motion.sweep_hz needs positive frequencies";
            read.sweep_hz.push_back(f.get<double>());
        }
        if (read.sweep_hz.size() == 2 && read.sweep_hz[1] > read.sweep_hz[0]) read.sweep_hz = band(read.sweep_hz[0], read.sweep_hz[1]);
    }
    for (const auto& [name, unit, points] : {std::tuple{"psd", "[Hz, g^2/Hz]", &read.psd}, {"sine_levels", "[Hz, g]", &read.levels},
                                            {"shock_levels", "[Hz, g]", &read.shock}, {"damping_levels", "[Hz, ratio]", &read.damping_levels}}) {
        const auto given = found->find(name);
        if (given == found->end() || given->is_null()) continue;
        const std::string key = std::string("base_motion.") + name;
        if (!given->is_array() || given->size() < 2 || given->size() > 1000) return key + " needs at least two points " + unit;
        for (const json& point : *given) {
            if (!point.is_array() || point.size() != 2 || !positive(point[0]) || !positive(point[1]))
                return "each point of " + key + " is " + unit + ", both positive";
            points->push_back({point[0].get<double>(), point[1].get<double>()});
        }
        std::stable_sort(points->begin(), points->end(), [](const auto& a, const auto& b) { return a[0] < b[0]; });
        if (!(points->back()[0] > points->front()[0])) return key + " covers no frequencies";
    }
    for (std::size_t i = 0; i < read.damping_levels.size(); ++i)
        if (read.damping_levels[i][1] >= 1.0 || (i > 0 && read.damping_levels[i][0] == read.damping_levels[i - 1][0]))
            return "base_motion.damping_levels needs ratios between 0 and 1, one for each frequency";
    if (read.sweep_hz.empty() && !read.levels.empty()) read.sweep_hz = band(read.levels.front()[0], read.levels.back()[0]);
    if (const auto q = found->find("shock_q"); q != found->end() && !q->is_null()) {
        if (!positive(*q) || q->get<double>() < 0.5) return "base_motion.shock_q must be 0.5 or more";
        read.shock_q = q->get<double>();
    }
    if (const auto t = found->find("duration_s"); t != found->end() && !t->is_null()) {
        if (!positive(*t)) return "base_motion.duration_s must be positive";
        read.duration_s = t->get<double>();
    }
    for (const auto& [name, value] : {std::pair{"sweep_oct_min", &read.sweep_oct_min}, {"sweeps", &read.sweeps}})
        if (const auto given = found->find(name); given != found->end() && !given->is_null()) {
            if (!positive(*given)) return std::string("base_motion.") + name + " must be positive";
            *value = given->get<double>();
        }
    if (const auto used = found->find("life_used"); used != found->end() && !used->is_null()) {
        if (!used->is_number() || !std::isfinite(used->get<double>()) || used->get<double>() < 0.0)
            return "base_motion.life_used is the share of its life that other tests have used, 0 or more";
        read.life_used = used->get<double>();
    }
    if (read.sweep_oct_min > 0.0) {
        const auto [low, high] = std::minmax_element(read.sweep_hz.begin(), read.sweep_hz.end());
        if (low == read.sweep_hz.end() || !(*high > *low)) return "the sweep rate (base_motion.sweep_oct_min) needs a sine that runs through a band of frequencies";
    } else if (found->contains("sweeps") && !(*found)["sweeps"].is_null()) {
        return "the number of sweeps (base_motion.sweeps) needs the sweep rate (base_motion.sweep_oct_min)";
    }
    if (read.sweep_hz.empty() && read.psd.empty() && read.shock.empty())
        return "base_motion needs sweep_hz, sine_levels, psd or shock_levels";
    motion = std::move(read);
    return {};
}

double machined_endurance(double endurance_mpa, double ultimate_mpa) {
    // Shigley Eq. 6-18 for a machined surface; 0.85 for the size of a section about 35 mm thick (Eq. 6-19).
    return endurance_mpa * 0.85 * std::min(1.0, 4.51 * std::pow(ultimate_mpa, -0.265));
}

json shaking_report(std::vector<ShakenAlong> axes, const BaseMotion& motion, const std::vector<NodeStrength>& of_node,
                    const LooseTets& loose_tets, const std::vector<InnerEdge>& inner_edges,
                    const SimCancelToken& cancel, std::vector<std::string>& warnings, const TightJoint* joint) {
    std::vector<const char*> factor_keys;  // beside the strengths
    std::vector<Strength> strengths;
    const auto all = [&](auto&& known) { return !of_node.empty() && std::all_of(of_node.begin(), of_node.end(), known); };
    const auto add = [&](const char* key, auto&& value) {
        factor_keys.push_back(key);
        strengths.emplace_back();
        for (const NodeStrength& s : of_node) strengths.back().limit.push_back(value(s));
    };
    if (all([](const NodeStrength& s) { return s.yield_mpa > 0.0; }))
        add("min_fos", [](const NodeStrength& s) { return s.yield_mpa; });
    if (all([](const NodeStrength& s) { return s.endurance_mpa > 0.0 && s.ultimate_mpa > 0.0; })) {
        add("endurance_fos", [](const NodeStrength& s) { return machined_endurance(s.endurance_mpa, s.ultimate_mpa); });
        for (const NodeStrength& s : of_node) strengths.back().ultimate.push_back(s.ultimate_mpa);
    }

    json out = json::object();
    if (axes.size() == 1 && !motion.by_force) out["direction"] = {axes[0].direction.x(), axes[0].direction.y(), axes[0].direction.z()};
    if (motion.damping_levels.empty()) out["damping"] = motion.damping;
    else out["damping_levels"] = motion.damping_levels;
    Wear wear;
    std::vector<json> blocks;
    for (ShakenAlong& at : axes) {
        at.part.strengths = strengths;
        BaseMotion own = motion;
        own.direction = at.direction;
        wear.axis = blocks.size();
        std::vector<std::string> texts;
        json block = shaken_along(at, own, factor_keys, loose_tets, inner_edges, cancel, axes.size() > 1 ? " along " + axis_name(at.direction) : "", joint, wear, texts);
        if (block.contains("error")) return block;
        for (std::string& text : texts)
            if (std::find(warnings.begin(), warnings.end(), text) == warnings.end()) warnings.push_back(std::move(text));
        blocks.push_back(std::move(block));
    }
    std::map<std::string, std::pair<double, std::string>> notes;  // of each kind the one with the highest stress
    for (json& block : blocks)
        for (const char* kind : kShakingKinds) {
            if (!block.contains(kind) || !block[kind].contains("mesh_notes")) continue;
            const double peak = block[kind]["max_von_mises_raw_mpa"];
            for (const json& note : block[kind]["mesh_notes"]) {
                const std::string text = note;
                auto& kept = notes[text.substr(0, text.find(':'))];
                if (kept.second.empty() || peak > kept.first) kept = {peak, text};
            }
            block[kind].erase("mesh_notes");
        }
    for (auto& [code, note] : notes) warnings.push_back(std::move(note.second));
    add_up_life(out, blocks, wear, motion.life_used, axes[0].part.points, warnings);
    if (axes.size() == 1) {
        out.update(blocks[0]);
    } else {
        // The hardest direction of each kind stands for it, with its fields. Of the others only the numbers are kept.
        for (const char* kind : kShakingKinds) {
            if (!blocks[0].contains(kind)) continue;
            std::size_t worst = 0;
            for (std::size_t i = 1; i < blocks.size(); ++i)
                if (harder(blocks[i][kind], blocks[worst][kind])) worst = i;
            const Eigen::Vector3d& d = axes[worst].direction;
            out[kind] = blocks[worst][kind];
            out[kind]["direction"] = {d.x(), d.y(), d.z()};
        }
        out["axes"] = json::array();
        for (std::size_t i = 0; i < blocks.size(); ++i) {
            const Eigen::Vector3d& d = axes[i].direction;
            for (json& block : blocks[i]) block.erase("von_mises"), block.erase("movement");
            blocks[i]["name"] = axis_name(d);
            blocks[i]["direction"] = {d.x(), d.y(), d.z()};
            out["axes"].push_back(std::move(blocks[i]));
        }
    }
    for (const char* kind : kShakingKinds)
        if (out.contains(kind) && !(out[kind]["peak_stress_mesh_error_percent"].is_number() &&
                                    out[kind]["peak_stress_mesh_error_percent"].get<double>() <= 10.0)) {
            warnings.push_back("peak_stress_coarse: the mesh can throw the peak stress under shaking and its safety factor off "
                               "by more than 10 %. Use smaller elements and compare");
            break;
        }
    return out;
}

}  // namespace chudware::sim

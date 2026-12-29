#include "sim/input_scatter.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "sim/fea_bolts.h"
#include "sim/progress.h"
#include "sim/shaking_study.h"

namespace chudware::sim {
namespace {

using nlohmann::json;

constexpr int kShownModes = 6;

struct Input {
    const char* name;
    const char* what;
};
constexpr Input kInputs[] = {
    {"stiffness", "E of a material"},
    {"density", "density of a material"},
    {"strength", "yield, ultimate or endurance strength of a material"},
    {"expansion", "thermal expansion of a material"},
    {"loads", "force, pressure or moment"},
    {"masses", "attached mass"},
    {"shaking", "vibration or shock"},
    {"damping", "damping ratio"},
    {"supports", "support that gives way (stiffness_n_mm of a fixture)"},
    {"friction", "friction coefficient"},
    {"preload", "bolt"},
};

struct Refused : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void scale(json& value, double by) {
    if (value.is_array())
        for (json& v : value) scale(v, by);
    else if (value.is_number())
        value = value.get<double>() * by;
}

int scale_keys(json& target, std::initializer_list<const char*> keys, double by) {
    int found = 0;
    if (!target.is_object()) return found;
    for (const char* key : keys)
        if (const auto it = target.find(key); it != target.end() && !it->is_null()) {
            scale(*it, by);
            ++found;
        }
    return found;
}

int scale_rows(json& study, const char* list, std::initializer_list<const char*> keys, double by) {
    int found = 0;
    if (study.contains(list) && study[list].is_array())
        for (json& row : study[list]) found += scale_keys(row, keys, by);
    return found;
}

// Multiplies one input of the study.
void vary(json& study, const std::string& name, double by) {
    int changed = 0;
    if (name == "stiffness" || name == "density" || name == "strength" || name == "expansion") {
        json& mat = study["material"];
        std::vector<json*> materials;
        if (mat.is_object() && mat.contains("per_body")) {
            for (json& m : mat["per_body"]) materials.push_back(&m);
            if (mat.contains("default")) materials.push_back(&mat["default"]);
        } else materials.push_back(&mat);
        for (json* m : materials)
            changed += name == "stiffness"  ? scale_keys(*m, {"E_mpa", "E1_mpa", "E2_mpa", "E3_mpa", "G12_mpa", "G23_mpa", "G13_mpa"}, by)
                       : name == "density"  ? scale_keys(*m, {"density_g_cm3"}, by)
                       : name == "strength" ? scale_keys(*m, {"yield_mpa", "ultimate_mpa", "endurance_mpa"}, by) +
                                                       (m->contains("strength_mpa") ? scale_keys((*m)["strength_mpa"], {"1", "2", "3", "12", "23", "13"}, by) : 0)
                                            : scale_keys(*m, {"alpha_per_k"}, by);
        if (name == "strength" && study.contains("fatigue"))
            changed += scale_keys(study["fatigue"], {"se_corrected_mpa", "se_base_mpa", "ultimate_mpa", "yield_mpa"}, by);
    } else if (name == "loads") {
        changed = scale_rows(study, "loads", {"vector", "magnitude", "moment"}, by);
    } else if (name == "supports") {
        changed = scale_rows(study, "fixtures", {"stiffness_n_mm"}, by);
    } else if (name == "masses") {
        changed = scale_rows(study, "masses", {"mass_g"}, by);
    } else if (name == "preload") {
        std::vector<BoltSpec> bolts;
        std::string error;
        if (study.contains("bolts") && !parse_bolts(study["bolts"], bolts, error)) throw Refused(error);
        for (std::size_t i = 0; i < bolts.size(); ++i, ++changed) {  // also those tightened to 75 % of proof by default
            study["bolts"][i].erase("torque_nm");
            study["bolts"][i]["preload_n"] = bolts[i].preload * by;
        }
    } else if (name == "friction") {
        changed = scale_keys(study, {"bolt_friction"}, by);
        if (study.contains("contact") && study["contact"].is_object()) {
            json& contact = study["contact"];
            changed += scale_keys(contact, {"friction"}, by);
            if (contact.contains("friction_pairs") && contact["friction_pairs"].is_array())
                for (json& row : contact["friction_pairs"]) {
                    scale(row.at(2), by);
                    ++changed;
                }
        }
        if (changed == 0 && study.contains("bolts") && !study["bolts"].empty()) {
            study["bolt_friction"] = kBoltFriction * by;
            changed = 1;
        }
    } else if (study.contains("base_motion") && study["base_motion"].is_object()) {
        json& motion = study["base_motion"];
        const auto second = [&](const char* list, double factor) {
            if (!motion.contains(list) || !motion[list].is_array()) return;
            for (json& row : motion[list]) {
                scale(row.at(1), factor);
                ++changed;
            }
        };
        if (name == "damping") {
            changed = scale_keys(motion, {"damping"}, by);
            second("damping_levels", by);
            double most = motion.contains("damping") && motion["damping"].is_number() ? motion["damping"].get<double>() : 0.0;
            if (motion.contains("damping_levels"))
                for (const json& row : motion["damping_levels"]) most = std::max(most, row.at(1).get<double>());
            if (most >= 1.0) throw Refused("scatter.damping takes a damping ratio to 1 or more");
        } else if (motion.contains("force")) {
            changed = scale_rows(motion, "force", {"vector", "magnitude", "moment"}, by);  // the levels are shares of it
        } else {
            changed = scale_keys(motion, {"accel_g"}, by);
            second("sine_levels", by);
            second("shock_levels", by);
            second("psd", by * by);  // in g squared
        }
    }
    if (changed == 0)
        for (const Input& input : kInputs)
            if (name == input.name)
                throw Refused("scatter." + name + " has nothing to vary: the study has no " + input.what);
}

struct Row {
    std::string name;
    double value;
};
using Answers = std::vector<Row>;

const double* find(const Answers& rows, const std::string& name) {
    const auto it = std::find_if(rows.begin(), rows.end(), [&](const Row& r) { return r.name == name; });
    return it == rows.end() ? nullptr : &it->value;
}

bool ends_with(const std::string& text, const std::string& end) {
    return text.size() >= end.size() && text.compare(text.size() - end.size(), end.size(), end) == 0;
}
bool is_mode(const std::string& name) { return name.rfind("mode_", 0) == 0; }
bool is_factor(const std::string& name) { return ends_with(name, "fos") || ends_with(name, "factor"); }

const json& part(const json& of, const char* key) {
    static const json none = json::object();
    return of.is_object() && of.contains(key) ? of[key] : none;
}

// A result in words, "Safety factor, random vibration, along X", and its unit.
std::pair<std::string, std::string> called(std::string name) {
    constexpr const char* kWords[][3] = {{"max_von_mises_mpa", "Peak stress", "MPa"},
                                         {"min_fos", "Safety factor", ""},
                                         {"endurance_fos", "Endless-life factor", ""},
                                         {"weld_endurance_fos", "Endless-life factor of the welds", ""},
                                         {"yield_fos", "Safety against yielding", ""},
                                         {"max_cycle_stress_mpa", "Highest stress of the cycle", "MPa"},
                                         {"max_disp_mm", "Movement", "mm"},
                                         {"life_s", "Cracks after", "s"},
                                         {"directional_fos", "Safety factor of cores, plies and thin facings", ""},
                                         {"slip_safety_factor", "Safety against sliding", ""},
                                         {"bolt_used", "Share of a bolt's proof load", ""},
                                         {"weld_used", "Share of a weld's limit", ""},
                                         {"critical_load_factor", "Buckling load factor", ""}};
    if (is_mode(name)) return {"Mode " + name.substr(5, name.size() - 8), "Hz"};
    std::string axis, kind;
    for (const auto& [key, words] : {std::pair{"sine.", ", steady vibration"}, {"random.", ", random vibration"}, {"shock.", ", shock"}})
        if (const auto at = name.find(key); at != std::string::npos && (at == 0 || name[at - 1] == '.')) {
            if (at > 0) axis = ", along " + name.substr(0, at - 1);
            kind = words;
            name.erase(0, at + std::string(key).size());
            break;
        }
    for (const auto& [key, words, unit] : kWords)
        if (name == key) return {words + kind + axis, unit};
    return {name + kind + axis, ""};
}

// Every kind of shaking and what its numbers are called: "sine." or, along several axes, "X.sine.".
std::vector<std::pair<std::string, const json*>> shaken(const json& result) {
    std::vector<std::pair<std::string, const json*>> out;
    const json& shaking = part(result, "shaking");
    const auto add = [&](const std::string& prefix, const json& axis) {
        for (const char* kind : kShakingKinds)
            if (axis.contains(kind) && axis[kind].is_object()) out.push_back({prefix + kind + ".", &axis[kind]});
    };
    if (const json& axes = part(shaking, "axes"); axes.is_array())
        for (const json& axis : axes) add(axis.at("name").get<std::string>() + ".", axis);
    else add("", shaking);
    return out;
}

// How the caller of a fatigue study turns its stress into a life: `theory`, `kf` and `reliability_factor` of study.fatigue.
struct Judged {
    std::string theory;
    double kf, reliability;
};
Judged judged(const json& study) {
    const json& fatigue = part(study, "fatigue");
    return {fatigue.value("theory", std::string("goodman")), fatigue.value("kf", 1.0), fatigue.value("reliability_factor", 1.0)};
}

// The numbers that a decision rests on.
Answers answers(const json& result, const json& study) {
    Answers out;
    const auto keep = [&](const std::string& name, const json& value) {
        if (!value.is_number()) return;
        const double v = value.get<double>();
        // The solver writes 15 for every higher factor and 1e9 s for every longer life, so a change could not be seen there.
        const bool capped = (ends_with(name, "fos") && v >= 15.0) || (ends_with(name, "life_s") && v >= 1e9);
        if (std::isfinite(v) && v != 0.0 && !capped) out.push_back({name, v});
    };
    const auto take = [&](const std::string& prefix, const json& block, std::initializer_list<const char*> keys) {
        for (const char* key : keys)
            if (block.contains(key)) keep(prefix + key, block[key]);
    };
    const auto joints = [&](const std::string& prefix, const json& block) {
        const auto extreme = [&](const json& rows, const char* key, bool lowest) {
            std::optional<double> found;
            if (rows.is_array())
                for (const json& row : rows)
                    if (row.contains(key) && row[key].is_number()) {
                        const double v = row[key].get<double>();
                        found = !found ? v : lowest ? std::min(*found, v) : std::max(*found, v);
                    }
            return found ? json(*found) : json();
        };
        const json& bolts = part(block, "bolts");
        keep(prefix + "slip_safety_factor", extreme(part(bolts.empty() ? part(block, "joint") : bolts, "clamped_faces"),
                                                    "slip_safety_factor", true));
        keep(prefix + "bolt_used", extreme(part(bolts, "bolts"), "used_with_bending", false));
        keep(prefix + "weld_used", extreme(part(part(block, "welds"), "welds"), "used", false));
    };
    if (const json& factor = part(result, "critical_load_factor"); factor.is_number()) keep("critical_load_factor", factor);
    if (result.contains("summary")) {
        take("", result["summary"], {"max_von_mises_mpa", "min_fos", "directional_fos", "max_disp_mm"});
        joints("", result);
        const json& summary = result["summary"];
        if (summary.contains("theories") && !summary.contains("fos_note")) {
            const Judged how = judged(study);
            take("", summary, {"max_cycle_stress_mpa", "yield_fos"});
            const double cyclic = part(summary["theories"], how.theory.c_str()).value("sa_eq_mpa", 0.0) * how.kf;
            if (cyclic > 0.0) keep("endurance_fos", summary.at("se_corrected_mpa").get<double>() * how.reliability / cyclic);
            keep("weld_endurance_fos", part(part(result, "welds"), "endurance_factor"));
        }
    }
    for (const auto& [prefix, block] : shaken(result)) {
        take(prefix, *block, {"max_von_mises_mpa", "min_fos", "endurance_fos", "max_disp_mm", "life_s"});
        joints(prefix, *block);
        if (const json& own = part(part(*block, "directional"), "fos"); own.is_number()) keep(prefix + "directional_fos", own);
    }
    if (const json& hz = part(result, "freqs_hz"); hz.is_array()) {
        int moving = 0, skip = result.value("n_rigid_modes", 0);
        for (const json& f : hz)
            if (f.get<double>() > 0.0 && --skip < 0 && moving < kShownModes) keep("mode_" + std::to_string(++moving) + "_hz", f);
    }
    return out;
}

// The solver's own estimate, in percent, of what its mesh does to those numbers.
std::map<std::string, double> mesh_errors(const json& result) {
    std::map<std::string, double> out;
    if (const json& errors = part(result, "mesh_error_percent"); errors.is_array()) {
        const int rigid = result.value("n_rigid_modes", 0);
        for (int i = 0; i < kShownModes && rigid + i < static_cast<int>(errors.size()); ++i)
            if (const json& e = errors[static_cast<std::size_t>(rigid + i)]; e.is_number())
                out["mode_" + std::to_string(i + 1) + "_hz"] = e.get<double>();
    }
    const auto stress = [&](const std::string& prefix, const json& block) {
        if (const json& e = part(block, "peak_stress_mesh_error_percent"); e.is_number())
            for (const char* key : {"max_von_mises_mpa", "min_fos", "max_cycle_stress_mpa", "yield_fos", "endurance_fos"})
                out[prefix + key] = e.get<double>();
    };
    stress("", part(result, "summary"));
    for (const auto& [prefix, block] : shaken(result)) stress(prefix, *block);
    return out;
}

double rounded(double percent) { return std::round(percent * 100.0) / 100.0 + 0.0; }

// What an input does to one answer, in percent of it, as a parabola through its two ends and 0.
struct Effect {
    double low, high;
    double slope() const { return (high - low) / 2.0; }
    double at(double t) const { return t * (t * (low + high) + (high - low)) / 2.0; }  // t = -1 at the low end, 1 at the high
};

struct Case {
    std::string name;
    double share = 1.0;     // of the solved step that is asked about
    double percent = 0.0;   // 0: a variant
    std::array<json, 2> studies;
    std::array<Answers, 2> found;
};

std::vector<Case> cases_of(const json& study, const json& plain) {
    std::vector<Case> cases;
    if (study.contains("scatter") && !study["scatter"].is_null()) {
        std::string known;
        for (const Input& input : kInputs) known += (known.empty() ? "" : ", ") + std::string(input.name);
        if (!study["scatter"].is_object()) throw Refused("scatter must be percent by input: " + known);
        for (const auto& [name, percent] : study["scatter"].items()) {
            if (std::none_of(std::begin(kInputs), std::end(kInputs), [&](const Input& i) { return name == i.name; }))
                throw Refused("scatter has no input \"" + name + "\"; use " + known);
            if (!percent.is_number() || !(percent.get<double>() > 0.0 && percent.get<double>() < 100.0))
                throw Refused("scatter." + name + " must be a percentage above 0 and below 100");
            Case c{name, 1.0, percent.get<double>(), {plain, plain}, {}};
            vary(c.studies[0], name, 1.0 - c.percent / 100.0);
            vary(c.studies[1], name, 1.0 + c.percent / 100.0);
            cases.push_back(std::move(c));
        }
    }
    if (study.contains("variants") && !study["variants"].is_null()) {
        if (!study["variants"].is_array()) throw Refused("variants must be a list");
        for (const json& v : study["variants"]) {
            const bool whole = v.is_object() && v.contains("name") && v["name"].is_string() && v.contains("low") &&
                               v["low"].is_object() && v.contains("high") && v["high"].is_object() && v.contains("share") &&
                               v["share"].is_number() && v["share"].get<double>() > 0.0 && v["share"].get<double>() <= 1.0;
            if (!whole) throw Refused("each of variants needs name, low, high and a share above 0 and at most 1");
            Case c{v["name"].get<std::string>(), v["share"].get<double>(), 0.0, {v["low"], v["high"]}, {}};
            if (std::any_of(cases.begin(), cases.end(), [&](const Case& o) { return o.name == c.name; }))
                throw Refused("\"" + c.name + "\" is there twice");
            cases.push_back(std::move(c));
        }
    }
    for (Case& c : cases)
        for (json& s : c.studies)
            for (const char* key : {"scatter", "variants", "vtu_path", "export_system_path"}) s.erase(key);
    return cases;
}

}  // namespace

json solve_with_scatter(const json& study, const StudySolver& solve) {
    if (!study.is_object() || (!study.contains("scatter") && !study.contains("variants"))) return solve(study);
    json plain = study;
    plain.erase("scatter");
    plain.erase("variants");
    std::vector<Case> cases;
    try {
        cases = cases_of(study, plain);
    } catch (const std::exception& e) {
        return json{{"ok", false}, {"error", e.what()}};
    }
    if (cases.empty()) return solve(plain);

    const auto scattered = std::count_if(cases.begin(), cases.end(), [](const Case& c) { return c.percent > 0.0; });
    const std::size_t total = 1 + 2 * cases.size() + (scattered > 1 ? 1 : 0);
    std::size_t index = 0;
    struct Counted {
        ~Counted() { clear_progress_solve(); }
    } counted;
    const auto run = [&](const json& s) {
        set_progress_solve(++index, total);
        return solve(s);
    };
    json base = run(plain);
    if (!base.value("ok", false)) return base;

    json failed = json::array();
    const auto nodes = base.value("n_nodes", 0);
    bool other_mesh = false;
    // Its answers, or none when it did not solve. False when the user stopped it.
    const auto solved = [&](const json& s, const std::string& name, const char* end, Answers& out) {
        const json r = run(s);
        if (r.value("ok", false)) {
            out = answers(r, s);
            other_mesh = other_mesh || r.value("n_nodes", 0) != nodes;
            return true;
        }
        const std::string error = r.value("error", std::string("no answer"));
        if (error.find("cancelled") != std::string::npos) {
            base = r;
            return false;
        }
        failed.push_back({{"input", name}, {"end", end}, {"error", error}});
        return true;
    };
    for (Case& c : cases)
        for (std::size_t end = 0; end < 2; ++end) {
            const bool mesh_was = other_mesh;
            if (!solved(c.studies[end], c.name, end == 0 ? "low" : "high", c.found[end])) return base;
            if (c.percent == 0.0) other_mesh = mesh_was;  // a changed part always gets another mesh
            c.studies[end] = nullptr;
        }

    const Answers nominal = answers(base, plain);
    const auto effect = [&](const Case& c, const Row& row) -> std::optional<Effect> {
        const double *low = find(c.found[0], row.name), *high = find(c.found[1], row.name);
        if (!low || !high) return std::nullopt;
        const Effect solved_at{100.0 * (*low / row.value - 1.0), 100.0 * (*high / row.value - 1.0)};
        return Effect{solved_at.at(-c.share), solved_at.at(c.share)};
    };

    // All of `scatter` off at once, each by the part of its scatter that makes the deciding number as bad as the root of
    // the sum of squares says. A solve there shows whether the inputs really add up like that.
    Answers together;
    std::map<std::string, double> steps;
    std::string decides;
    if (scattered > 1 && !nominal.empty()) {
        const Row* row = nullptr;
        for (const Row& r : nominal)
            if (is_factor(r.name) && (!row || r.value < row->value)) row = &r;
        for (const Row& r : nominal)
            if (!row && ends_with(r.name, "max_von_mises_mpa")) row = &r;
        if (!row) row = &nominal.front();
        const double worse = ends_with(row->name, "max_von_mises_mpa") ? 1.0 : -1.0;
        double sum = 0.0;
        for (const Case& c : cases)
            if (const auto e = effect(c, *row); e && c.percent > 0.0) {
                steps[c.name] = worse * e->slope();
                sum += e->slope() * e->slope();
            }
        if (std::sqrt(sum) > 0.01) {
            json s = plain;
            for (auto& [name, step] : steps) {
                step /= std::sqrt(sum);
                for (const Case& c : cases)
                    if (c.name == name) vary(s, name, 1.0 + step * c.percent / 100.0);
            }
            for (const char* key : {"vtu_path", "export_system_path"}) s.erase(key);
            decides = row->name;
            if (!solved(s, "all together", "worse", together)) return base;
        }
    }

    const auto mesh = mesh_errors(base);
    json rows = json::array(), apart = json::array();
    for (const Row& row : nominal) {
        json moves = json::object(), missing = json::array();
        double below = 0.0, above = 0.0, expected = 0.0, most = -1.0;
        std::string from;
        for (const Case& c : cases) {
            const auto e = effect(c, row);
            if (!e) {
                missing.push_back(c.name);
                continue;
            }
            moves[c.name] = {rounded(e->low), rounded(e->high)};
            const double down = std::min({0.0, e->low, e->high}), up = std::max({0.0, e->low, e->high});
            below += down * down;
            above += up * up;
            if (std::max(-down, up) > most) {
                most = std::max(-down, up);
                from = c.name;
            }
            if (const auto step = steps.find(c.name); step != steps.end()) expected += e->at(step->second);
        }
        const auto [label, unit] = called(row.name);
        json out{{"result", row.name}, {"label", label}, {"unit", unit}, {"value", row.value}, {"percent_at_low_and_high", moves}};
        if (const auto e = mesh.find(row.name); e != mesh.end()) {
            out["mesh_error_percent"] = e->second;
            below += e->second * e->second;
            if (!is_mode(row.name)) above += e->second * e->second;  // a coarse mesh only makes a frequency too high
        }
        below = std::sqrt(below);
        above = std::sqrt(above);
        out["range"] = {row.value * std::max(0.0, 1.0 - below / 100.0), row.value * (1.0 + above / 100.0)};
        out["range_percent"] = {rounded(-below), rounded(above)};
        if (!missing.empty()) out["not_known_for"] = missing;
        if (!from.empty()) out["most_from"] = from;
        if (const double* now = decides.empty() ? nullptr : find(together, row.name); now && missing.empty()) {
            const double got = 100.0 * (*now / row.value - 1.0);
            out["percent_together"] = {{"added", rounded(expected)}, {"solved", rounded(got)}};
            if (std::abs(got - expected) > std::max(1.0, 0.25 * std::max(below, above))) apart.push_back(label);
        }
        rows.push_back(std::move(out));
    }

    // Strength moves both ends of an S-N curve alike, so the life hangs on the endless-life factor alone and its range follows
    // from that of the factor. Null: no crack within `endless_above`.
    const auto life = [&](const char* name, const char* label, const char* factor, double endless_above, double power) {
        const auto from = std::find_if(rows.begin(), rows.end(), [&](const json& r) { return r["result"] == factor; });
        if (from == rows.end()) return;
        const auto cycles = [&](const json& f) {
            return f.get<double>() >= 1.0 ? json() : json(std::max(1.0, std::round(endless_above * std::pow(f.get<double>(), power))));
        };
        rows.push_back({{"result", name}, {"label", label}, {"unit", "cycles"}, {"value", cycles((*from)["value"])},
                        {"range", {cycles((*from)["range"][0]), cycles((*from)["range"][1])}}, {"follows", factor},
                        {"endless_above", endless_above}});
    };
    const json& fatigue = part(part(base, "summary"), "theories");
    const Judged how = judged(plain);
    if (!fatigue.empty()) {
        const json& summary = base["summary"];
        const double* yields = find(nominal, "yield_fos");
        if (!yields || *yields >= 1.0)  // an S-N curve holds only for a part that stays elastic
            life("cycles", "Cracks after", "endurance_fos", 1e6,
                 3.0 / std::log10(0.9 * summary.at("sut_mpa").get<double>() / (summary.at("se_corrected_mpa").get<double>() * how.reliability)));
        life("weld_cycles", "A weld cracks after", "weld_endurance_fos", 1e7, 3.0);
    }

    json ranges{{"results", rows},
                {"how", "Each input alone at its low and high end. The range adds them and the mesh error as the root of the sum of "
                        "squares, so it holds for inputs that vary independently, and at the same confidence as the scatter given."},
                {"not_varied", std::string("Every dimension and input not listed, how far real ") +
                                   (study.value("scatter", json::object()).contains("supports") ? "" : "supports and ") +
                                   "joints give way, " + (fatigue.empty() ? "" : "how far the lives of equal parts differ, ") +
                                   "and the assumptions of the study. A range is no comparison with a test."}};
    if (!fatigue.empty()) ranges["judged_by"] = {{"theory", how.theory}, {"kf", how.kf}, {"reliability_factor", how.reliability}};
    if (scattered > 0) ranges["scatter_percent"] = study["scatter"];
    if (study.contains("variants") && study["variants"].is_array() && !study["variants"].empty()) {
        json& changed = ranges["dimensions"] = json::array();
        for (const json& v : study["variants"]) {
            json what = json::object();
            for (const char* key : {"name", "value", "tolerance", "solved_at"})
                if (v.contains(key)) what[key] = v[key];
            changed.push_back(std::move(what));
        }
    }
    if (!decides.empty() && !together.empty()) {
        json off = json::object();
        for (const Case& c : cases)
            if (const auto step = steps.find(c.name); step != steps.end()) off[c.name] = rounded(step->second * c.percent);
        ranges["together"] = {{"worst_for", decides}, {"label", called(decides).first}, {"inputs_percent", off}};
    }
    const auto warn = [&](const std::string& said) {
        if (!base["warnings"].is_array()) base["warnings"] = json::array();
        base["warnings"].push_back(said);
    };
    if (!failed.empty()) {
        warn("ranges_incomplete: " + std::to_string(failed.size()) + " of " + std::to_string(total - 1) +
             " changed studies did not solve, so the ranges leave them out. The first: " + failed[0]["input"].get<std::string>() +
             " at its " + failed[0]["end"].get<std::string>() + " end: " + failed[0]["error"].get<std::string>());
        ranges["failed"] = failed;
    }
    if (other_mesh)
        warn("meshes_differ: not every solve got the same mesh, so part of each change comes from the mesh. Set a mesh size, or "
             "free some memory, and run it again.");
    std::string lost;
    for (const json& r : rows) {
        const auto name = r["result"].get<std::string>();
        const bool used = ends_with(name, "_used");
        if (!used && !is_factor(name)) continue;
        const double value = r["value"].get<double>(), end = r["range"][used ? 1 : 0].get<double>();
        if (used ? value <= 1.0 && end > 1.0 : value >= 1.0 && end < 1.0) {
            char numbers[64];
            std::snprintf(numbers, sizeof numbers, " (%.3g, but %.3g)", value, end);
            lost += (lost.empty() ? "" : "; ") + r["label"].get<std::string>() + numbers;
        }
    }
    if (!lost.empty())
        warn("margin_within_range: these hold as entered, but not at the bad end of their range: " + lost +
             ". Change the part, or find out more exactly what goes in.");
    if (!apart.empty()) {
        std::string names;
        for (const json& n : apart) names += (names.empty() ? "" : "; ") + n.get<std::string>();
        warn("inputs_act_together: with all inputs off at once these moved by something else than the sum of what each input "
             "does alone, so their range is not reliable: " + names + ". Keep more margin there.");
    }
    base["ranges"] = std::move(ranges);
    return base;
}

}  // namespace chudware::sim

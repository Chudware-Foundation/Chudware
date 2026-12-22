// core/hydraulic/keys.h — which keys hydraulic_simulate reads, and what to say about the rest.
//
// A parameter that is not read is worse than a missing one: a misspelled response_ms hides a
// pressure spike and a misspelled rating_bar hides an overload. Every key of a circuit or a
// request is therefore read, known to be descriptive, warned about or refused.
#pragma once

#include <algorithm>
#include <cctype>
#include <set>
#include <string>
#include <vector>

#include "piping/pyutil.h"

namespace chudware::hydraulic::keys {

using pyutil::ojson;
using Names = std::vector<std::string>;

// Pressure ratings, on a component's params or on a hose; the first one present counts.
inline const Names& ratings() {
    static const Names n = {"max_pressure_bar", "pressure_rating_bar", "working_pressure_bar",
                            "rated_pressure_bar", "rating_bar"};
    return n;
}

// Text and catalogue data that never changes a result.
inline bool descriptive(const std::string& key) {
    static const std::set<std::string> n = {
        "name", "label", "tag", "title", "description", "function", "note", "notes", "comment",
        "comments", "remark", "remarks", "sourcing", "manufacturer", "vendor", "supplier",
        "brand", "mpn", "part_number", "model", "model_number", "series", "catalog",
        "catalog_id", "sku", "url", "datasheet", "standard", "quantity", "unit", "category",
        "price", "currency", "color", "material", "weight_kg", "layer", "symbol", "port_size",
        "port_thread", "thread", "fitting", "mounting", "seal_material", "od_mm",
        "bend_radius_mm", "min_pressure_bar", "min_speed_rpm", "metadata"};
    return key.empty() || key[0] == '_' || n.count(key) > 0;
}

// Keys the simulator reads from a component's params (contract §8.3 and §10).
inline Names component_params(const std::string& type) {
    static const Names capacity = {"Kv", "Cv", "orifice_area_mm2", "cd", "rated_flow_lpm",
                                   "rated_dp_bar"};
    Names n;
    if (type == "pump")
        n = {"displacement_cc_rev", "speed_rpm", "flow_lpm", "vol_efficiency", "mech_efficiency",
             "compensator_bar", "compensator_band_bar", "compensator_response_ms"};
    else if (type == "cylinder_linear")
        n = {"bore_mm", "stroke_mm", "rod_mm", "actuator_type", "piston_mass_kg", "friction_n",
             "viscous_ns_m", "dead_volume_ml"};
    else if (type == "cylinder_rotary")
        n = {"displacement_cc_rev", "max_angle_deg", "mech_efficiency", "inertia_kgm2",
             "friction_nm", "dead_volume_ml"};
    else if (type == "motor_hydraulic")
        n = {"displacement_cc_rev", "vol_efficiency", "mech_efficiency", "inertia_kgm2",
             "friction_nm", "max_speed_rpm"};
    else if (type == "valve_directional")
        n = {"ways", "positions", "center_condition", "response_ms", "initial_position"};
    else if (type == "valve_check")
        n = {"cracking_pressure_bar", "opening_band_bar"};
    else if (type == "valve_relief")
        n = {"set_pressure_bar", "override_bar", "rated_flow_lpm", "response_ms"};
    else if (type == "valve_flow_control")
        n = {"set_flow_lpm", "compensator_dp_bar", "reverse_free_flow", "Kv", "Cv",
             "orifice_area_mm2", "cd"};
    else if (type == "accumulator")
        n = {"volume_l", "pre_charge_bar", "polytropic_n", "port_area_mm2", "cd"};
    else if (type == "reservoir")
        n = {"pressure_bar"};
    if (type == "valve_directional" || type == "valve_check" || type == "filter" ||
        type == "heat_exchanger")
        n.insert(n.end(), capacity.begin(), capacity.end());
    n.insert(n.end(), ratings().begin(), ratings().end());
    return n;
}

// Params the contract, the GUI and the templates write that describe the part only.
inline bool component_descriptive(const std::string& type, const std::string& key) {
    if (descriptive(key)) return true;
    if (type == "pump") return key == "pump_type" || key == "max_speed_rpm";
    if (type == "motor_hydraulic") return key == "motor_type";
    if (type == "cylinder_rotary") return key == "actuator_type";
    if (type == "valve_directional") return key == "actuator";
    if (type == "accumulator") return key == "style";
    if (type == "reservoir") return key == "volume_l";
    return false;
}

// flow_lpm is read by the piping handoff, the rest by the simulator.
inline const Names& hose_keys() {
    static const Names n = [] {
        Names v = {"id_mm", "length_mm", "wall_bulk_modulus_bar", "flow_lpm"};
        v.insert(v.end(), ratings().begin(), ratings().end());
        return v;
    }();
    return n;
}

inline std::string lowered(const std::string& s) {
    std::string out;
    for (const unsigned char c : s) out += static_cast<char>(std::tolower(c));
    return out;
}

inline Names words(const std::string& key) {
    Names w(1);
    for (const char c : lowered(key)) {
        if (std::isalnum(static_cast<unsigned char>(c))) w.back() += c;
        else if (!w.back().empty()) w.emplace_back();
    }
    if (w.back().empty()) w.pop_back();
    std::sort(w.begin(), w.end());
    return w;
}

// Damerau-Levenshtein (adjacent swaps count once).
inline int distance(const std::string& a, const std::string& b) {
    std::vector<std::vector<int>> d(a.size() + 1, std::vector<int>(b.size() + 1));
    for (size_t i = 0; i <= a.size(); ++i)
        for (size_t j = 0; j <= b.size(); ++j) {
            if (!i || !j) {
                d[i][j] = static_cast<int>(i + j);
                continue;
            }
            d[i][j] = std::min({d[i - 1][j] + 1, d[i][j - 1] + 1,
                                d[i - 1][j - 1] + (a[i - 1] != b[j - 1])});
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1])
                d[i][j] = std::min(d[i][j], d[i - 2][j - 2] + 1);
        }
    return d[a.size()][b.size()];
}

struct Match {
    std::string name;    // nearest accepted key, empty when nothing is close
    bool same = false;   // the same quantity misspelled, reordered or in another unit
};

inline Match nearest(const std::string& key, const Names& accepted) {
    static const std::set<std::string> units = {
        "bar", "psi", "kpa", "mpa", "pa", "mm", "cm", "m", "in", "inch", "ms", "s", "sec", "min",
        "lpm", "gpm", "m3h", "l", "ml", "cc", "gal", "rpm", "kg", "g", "lb", "n", "kn", "nm", "lbf",
        "cst", "pct", "deg", "rad"};
    const auto stem = [](Names w) {
        w.erase(std::remove_if(w.begin(), w.end(),
                               [](const std::string& s) { return units.count(s) > 0; }),
                w.end());
        return w;
    };
    Match best;
    double best_score = 1e9;
    const std::string k = lowered(key);
    const Names kw = words(key), ks = stem(kw);
    for (const auto& a : accepted) {
        const std::string l = lowered(a);
        const Names aw = words(a), as = stem(aw);
        const int d = distance(k, l);
        const bool same = kw == aw || (!ks.empty() && ks == as) ||
                          d <= (l.size() >= 8 ? 2 : k.size() >= 3 ? 1 : 0);
        const bool part = !ks.empty() && !as.empty() &&
                          (std::includes(kw.begin(), kw.end(), as.begin(), as.end()) ||
                           std::includes(aw.begin(), aw.end(), ks.begin(), ks.end()));
        if (!same && !part && 3 * d > static_cast<int>(l.size())) continue;
        const double score = d + (same ? 0.0 : 100.0);
        if (score < best_score) {
            best_score = score;
            best = {a, same};
        }
    }
    return best;
}

inline std::string list(const Names& n) {
    std::string s;
    for (const auto& k : n) s += (s.empty() ? "" : ", ") + k;
    return s;
}

struct Report {
    std::vector<std::string> refused, warned;
    ojson unknown = ojson::array();  // {owner, key, nearest} of every refused key

    void refuse(const std::string& owner, const std::string& key, const std::string& nearby,
                const std::string& text) {
        refused.push_back(text);
        unknown.push_back(ojson::object(
            {{"owner", owner}, {"key", key}, {"nearest", nearby.empty() ? ojson(nullptr) : ojson(nearby)}}));
    }
};

// Keys of a request object: nothing but notes may go unread there.
inline void check_request(const ojson& obj, const std::string& owner, const Names& accepted,
                          Report& out) {
    if (!obj.is_object()) return;
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        const std::string& key = it.key();
        if (it->is_null() || descriptive(key) ||
            std::find(accepted.begin(), accepted.end(), key) != accepted.end())
            continue;
        const Match m = nearest(key, accepted);
        out.refuse(owner, key, m.name,
                   owner + "." + key + " is not read" +
                       (m.name.empty() ? "" : "; did you mean " + m.name + "?") +
                       " Accepted: " + list(accepted));
    }
}

inline bool given(const ojson& obj, const std::string& key) {
    return obj.is_object() && obj.contains(key) && !obj[key].is_null();
}

// A stored part or hose: what looks like a misspelled accepted key is refused, because the run
// would silently use a default instead; anything else only warns.
inline void check_stored(const ojson& obj, const std::string& owner, const std::string& what,
                         const Names& accepted, bool (*known)(const std::string&, const std::string&),
                         const std::string& type, Report& out) {
    if (!obj.is_object()) return;
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        const std::string& key = it.key();
        if (it->is_null() || known(type, key) ||
            std::find(accepted.begin(), accepted.end(), key) != accepted.end())
            continue;
        const Match m = nearest(key, accepted);
        const std::string head = owner + "." + key + " (" + what + ") is not read by the simulator";
        if (m.same && !given(obj, m.name))
            out.refuse(owner, key, m.name, head + "; did you mean " + m.name + "?");
        else
            out.warned.push_back(head + " and has no effect" +
                                 (m.name.empty() ? "" : "; nearest accepted key: " + m.name));
    }
}

inline void check_component(const ojson& comp, Report& out) {
    const std::string id = comp.value("id", std::string());
    const std::string type = comp.value("type", std::string());
    const Names accepted = component_params(type);
    const ojson prm = comp.value("params", ojson::object());
    check_stored(prm, id, type, accepted, component_descriptive, type, out);
    // Beside params only a rating is read; a parameter left there would be lost.
    static const std::set<std::string> fields = {"id", "type", "position", "angle", "ports",
                                                 "params"};
    for (auto it = comp.begin(); it != comp.end(); ++it) {
        const std::string& key = it.key();
        if (it->is_null() || fields.count(key) || component_descriptive(type, key)) continue;
        if (std::find(ratings().begin(), ratings().end(), key) != ratings().end()) continue;
        const Match m = nearest(key, accepted);
        if (m.name == key) {
            if (!given(prm, key))
                out.refuse(id, key, key, id + "." + key + " (" + type +
                                             ") is outside params, where it is not read; move it "
                                             "to params." + key);
        } else if (m.same) {
            out.warned.push_back(id + "." + key + " (" + type + ") is outside params and is not "
                                 "read by the simulator; the accepted key is params." + m.name);
        }
    }
}

inline void check_hose(const ojson& hose, const std::string& owner, Report& out) {
    static const auto known = [](const std::string&, const std::string& key) {
        return descriptive(key) || key == "id" || key == "net_name" || key == "connections" ||
               key == "params";
    };
    check_stored(hose, owner, "hose", hose_keys(), +known, "", out);
    const ojson prm = hose.value("params", ojson(nullptr));
    if (!prm.is_object()) return;
    ojson nested = ojson::object();
    for (auto it = prm.begin(); it != prm.end(); ++it) {
        const bool rating =
            std::find(ratings().begin(), ratings().end(), it.key()) != ratings().end();
        const bool line = !rating && std::find(hose_keys().begin(), hose_keys().end(), it.key()) !=
                                         hose_keys().end();
        if (line && !it->is_null() && !given(hose, it.key()))
            out.refuse(owner, it.key(), it.key(),
                       owner + ".params." + it.key() + " (hose) is not read there; move it to the "
                                                       "hose itself");
        else if (!line)
            nested[it.key()] = it.value();
    }
    check_stored(nested, owner + ".params", "hose", hose_keys(), +known, "", out);
}

// The pressure rating of a component or hose, bar; 0 when it has none.
inline double rating(const ojson& obj) {
    const auto of = [](const ojson& src) {
        for (const auto& k : ratings())
            if (given(src, k) && src[k].is_number() && src[k].get<double>() > 0.0)
                return src[k].get<double>();
        return 0.0;
    };
    const double own = of(obj);
    return own > 0.0 ? own : of(obj.value("params", ojson::object()));
}

}  // namespace chudware::hydraulic::keys

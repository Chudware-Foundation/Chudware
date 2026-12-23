// Classical laminate theory (NASA RP-1351), engineering shear, tool side at -h/2.
#include "mechanical/composite_input.h"
#include "mechanical/ply_failure.h"
#include "materials/materials.h"

#include <Eigen/Cholesky>
#include <algorithm>
#include <cmath>
#include <limits>
#include <initializer_list>
#include <vector>

namespace chudware::mechanical {
using namespace composite_input;
namespace {
using Vec = Eigen::Vector3d;
using Mat = Eigen::Matrix3d;
using Vec6 = Eigen::Matrix<double, 6, 1>;
using Mat6 = Eigen::Matrix<double, 6, 6>;

Vec loads(const json& obj, const char* key) {
    Vec result = Vec::Zero();
    if (!obj.contains(key)) return result;
    const auto& v = obj.at(key);
    if (!v.is_array() || v.size() != 3) throw MechError(std::string(key) + " needs [x,y,xy]");
    for (int i = 0; i < 3; ++i) {
        if (!v[i].is_number() || !std::isfinite(v[i].get<double>()))
            throw MechError(std::string(key) + " needs finite numbers");
        result[i] = v[i].get<double>();
    }
    return result;
}

json row(const Vec& v) { return {v[0], v[1], v[2]}; }

json matrix(const Mat& m) {
    return {row(m.row(0).transpose()), row(m.row(1).transpose()), row(m.row(2).transpose())};
}

struct Ply {
    std::string id;
    double angle, t, c, s, mass;
    Mat transform, q;
    Vec thermal;
    std::vector<ply_failure::Surface<3>> surfaces;
};

Ply make_ply(const json& spec, const std::string& id, const json& m, double dt) {
    Ply p;
    p.id = id;
    p.angle = number(spec, "angle_deg");
    p.t = positive(spec, "thickness_mm");
    p.mass = positive(m, "density_g_cm3") * p.t;  // kg/m²
    const double rad = std::remainder(p.angle, 360.0) * std::acos(-1.0) / 180;
    p.c = std::cos(rad);
    p.s = std::sin(rad);
    // Avoid rejecting an exact-width roll because cos(90 degrees) rounded above zero.
    if (std::abs(p.c) < 1e-15) p.c = 0;
    if (std::abs(p.s) < 1e-15) p.s = 0;
    const double cc = p.c * p.c, ss = p.s * p.s, cs = p.c * p.s;
    // Global engineering strain -> ply strain. Work conjugacy gives stress back via T^T.
    p.transform << cc, ss, cs, ss, cc, -cs, -2 * cs, 2 * cs, cc - ss;
    const double e1 = positive(m, "E1_mpa"), e2 = positive(m, "E2_mpa");
    const double nu = number(m, "nu12"), d = 1 - nu * nu * e2 / e1;
    if (!(d > 0)) throw MechError("Non-positive plane-stress compliance for " + id);
    p.q << e1 / d, nu * e2 / d, 0, nu * e2 / d, e2 / d, 0, 0, 0, positive(m, "G12_mpa");
    p.surfaces = ply_failure::plane_stress(positive(m, "Xt_mpa"), positive(m, "Xc_mpa"), positive(m, "Yt_mpa"),
                                           positive(m, "Yc_mpa"), positive(m, "S12_mpa"));
    p.thermal.setZero();
    if (dt != 0)
        p.thermal << dt * 1e-6 * number(m, "alpha1_ppm_k"), dt * 1e-6 * number(m, "alpha2_ppm_k"), 0;
    return p;
}

Vec ply_strain(const Ply& p, double z, const Vec6& state, double heated) {
    return p.transform * (state.head<3>() + z * state.tail<3>()) - heated * p.thermal;
}

json face(const Ply& p, const json& m, double z, const Vec6& state) {
    const Vec strain = ply_strain(p, z, state, 1);
    const Vec stress = p.q * strain;
    const char* modes[] = {stress[0] >= 0 ? "Xt_mpa" : "Xc_mpa", stress[1] >= 0 ? "Yt_mpa" : "Yc_mpa",
                           "S12_mpa"};
    Vec ratios;
    for (int i = 0; i < 3; ++i) ratios[i] = std::abs(stress[i]) / number(m, modes[i]);
    Eigen::Index index;
    const double peak = ratios.maxCoeff(&index);
    return {{"z_mm", z},
            {"stress_12_mpa", row(stress)},
            {"mechanical_strain_12", row(strain)},
            {"utilization", peak},
            {"governing_limit", peak == 0 ? json() : json(modes[index])}};
}

json finite_or_null(double x) { return std::isfinite(x) ? json(x) : json(); }

// First-ply failure over both faces of every ply. `loaded` is the response to the mechanical
// loads alone and `heated` to the temperature change alone, so a safety factor scales the loads
// and leaves the thermal stress where it is. load_index scales both together.
json first_ply(const std::vector<Ply>& stack, double h, const Vec6& loaded, const Vec6& heated) {
    json criteria = json::object(), governing = nullptr;
    double least = ply_failure::unlimited, highest = 0;
    for (const char* name : {"max_stress", "tsai_hill", "tsai_wu"}) {
        double factor = ply_failure::unlimited, index = 0;
        json factor_at = nullptr, index_at = nullptr;
        double z = -h / 2;
        for (size_t i = 0; i < stack.size(); ++i) {
            const Ply& p = stack[i];
            for (bool top : {false, true}) {
                const double at = top ? z + p.t : z;
                const Vec load = p.q * ply_strain(p, at, loaded, 0), base = p.q * ply_strain(p, at, heated, 1);
                for (const auto& surface : p.surfaces) {
                    if (std::string(surface.criterion) != name) continue;
                    const json where = {{"ply", i + 1}, {"face", top ? "top" : "bottom"}, {"mode", surface.mode}};
                    const double r = surface.factor(base, load);
                    if (r < factor) factor = r, factor_at = where;
                    const double all = 1 / surface.factor(Vec::Zero(), base + load);
                    if (all > index) index = all, index_at = where;
                }
            }
            z += p.t;
        }
        criteria[name] = {{"safety_factor", finite_or_null(factor)}, {"at", factor_at},
                          {"load_index", index}, {"load_index_at", index_at}};
        if (factor < least) {
            least = factor;
            governing = factor_at;
            governing["criterion"] = name;
        }
        highest = std::max(highest, index);
    }
    return {{"safety_factor", finite_or_null(least)}, {"governing", governing},
            {"load_index", highest}, {"criteria", criteria}};
}

json search(const std::string& query) {
    return {{"category_id", "structural_stock.composites"}, {"query", query}};
}

// One flat rectangular blank per ply, with roll direction along material axis 1.
// Sum independent envelopes so no offcut reuse or nesting efficiency is assumed.
json plan(const json& panel, const json& specs, const std::vector<Ply>& stack, const json& cards,
          double mass, json& schedule) {
    fields(panel, {"length_mm", "width_mm", "trim_mm", "flange_mm", "waste_fraction", "process", "resin",
                   "peak_c", "tool_limit_c", "tool_cte_ppm_k", "tool_delta_c"});
    const auto process = label(panel, "process");
    const bool prepreg = process == "prepreg";
    if (!prepreg && process != "wet_layup" && process != "infusion")
        throw MechError("process must be prepreg, wet_layup or infusion");
    const double l = positive(panel, "length_mm"), w = positive(panel, "width_mm");
    const double trim = number(panel, "trim_mm"), flange = positive(panel, "flange_mm");
    const double waste = number(panel, "waste_fraction");
    if (trim < 0 || waste < 0) throw MechError("Trim and extra waste must be non-negative");
    const double x = l + 2 * trim, y = w + 2 * trim, area = x * y * 1e-6;
    const double tx = x + 2 * flange, ty = y + 2 * flange;
    json tool = {{"length_mm", tx},
                 {"width_mm", ty},
                 {"release_area_m2", tx * ty * 1e-6},
                 {"within_thermal_rating", nullptr}};
    tool["release_search"] = search("mold release");
    if (panel.contains("peak_c") || panel.contains("tool_limit_c")) {
        const double margin = number(panel, "tool_limit_c") - number(panel, "peak_c");
        tool["thermal_margin_c"] = margin;
        tool["within_thermal_rating"] = margin >= 0;
    }
    if (panel.contains("tool_cte_ppm_k") || panel.contains("tool_delta_c")) {
        const double growth = number(panel, "tool_cte_ppm_k") * number(panel, "tool_delta_c") * 1e-6;
        tool["free_growth_mm"] = {tx * growth, ty * growth};
    }

    json stock = json::object();
    double resin = 0;
    for (size_t i = 0; i < stack.size(); ++i) {
        const Ply& p = stack[i];
        const double along = x * std::abs(p.c) + y * std::abs(p.s);
        const double across = x * std::abs(p.s) + y * std::abs(p.c);
        schedule[i]["stock_envelope_mm"] = {along, across};
        // Rotate the actual blank into roll coordinates, keeping +/-theta cuts distinct.
        const auto corner = [&](double u, double v) {
            return json::array({(along + u * p.c + v * p.s) / 2, (across - u * p.s + v * p.c) / 2});
        };
        schedule[i]["cut_polygon_mm"] = {corner(-x, -y), corner(x, -y), corner(x, y), corner(-x, y)};
        const double buy = along * across * 1e-6 * (1 + waste);
        double gsm = p.mass * 1000;
        if (!prepreg) {
            gsm = positive(specs[i], "dry_g_m2");
            if (gsm >= p.mass * 1000)
                throw MechError("dry_g_m2 must be below cured areal mass for " + p.id);
            schedule[i]["dry_g_m2"] = gsm;
            resin += area * (p.mass - gsm / 1000);
        } else if (specs[i].contains("dry_g_m2")) {
            throw MechError("Prepreg already includes resin. Omit dry_g_m2.");
        }
        // Different fabric weights need separate stock even for the same cured material.
        json& options = stock[p.id];
        if (options.is_null()) options = json::array();
        auto item = std::find_if(options.begin(), options.end(),
                                 [gsm](const json& entry) { return entry.at("areal_g_m2") == gsm; });
        if (item == options.end()) {
            const auto query = label(cards.at(p.id), "reinforcement") + (prepreg ? " prepreg" : "");
            options.push_back({{"areal_g_m2", gsm},
                               {"order_m2", 0},
                               {"min_roll_width_mm", 0},
                               {"part_search", search(query)}});
            item = options.end() - 1;
        }
        (*item)["order_m2"] = item->at("order_m2").get<double>() + buy;
        (*item)["min_roll_width_mm"] = std::max(across, item->at("min_roll_width_mm").get<double>());
    }
    json supplies = json::array();
    auto add = [&](const std::string& name, double qty, const char* unit) {
        supplies.push_back(
            {{"part_search", search(name)}, {"quantity", qty * (1 + waste)}, {"unit", unit}});
    };
    add("vacuum bag film", tx * ty * 1e-6, "m2");
    add("vacuum sealant tape", 2 * (tx + ty) * 1e-3, "m");
    add("peel ply", area, "m2");
    if (process == "infusion")
        add("infusion mesh", area, "m2");
    else
        add("breather fabric", tx * ty * 1e-6, "m2");
    if (!prepreg)
        add(label(panel, "resin"), resin, "kg mixed");
    else if (panel.contains("resin"))
        throw MechError("Omit resin for prepreg");
    return {{"inputs", panel},
            {"trimmed_mass_kg", mass * l * w * 1e-6},
            {"blank_mm", {x, y}},
            {"tool", tool},
            {"stock", stock},
            {"supplies", supplies},
            {"note",
             "Vacuum bag estimates. Verify material system, cure ratings, resin uptake, "
             "stock weight, roll width, pleats, seals and process losses before ordering."}};
}

}  // namespace

json composite_layup(const json& params) {
    fields(params, {"plies", "membrane_n_per_mm", "moment_n", "delta_t_c", "stress_free_c", "service_c", "panel",
                    "custom_cards"});
    if (!params.contains("plies") || !params.at("plies").is_array() || params.at("plies").empty() ||
        params.at("plies").size() > 128)
        throw MechError("Provide 1 to 128 plies in tool-to-bag order");
    const auto& specs = params.at("plies");
    const json custom = params.value("custom_cards", json::object());
    if (!custom.is_object()) throw MechError("custom_cards must be an object");
    for (const auto& item : custom.items())
        if (!materials::resolve_key(item.key()).empty())
            throw MechError("Use a distinct custom card id instead of replacing " + item.key());
    const Temperature temperature(params);
    const double dt = temperature.change;
    Vec6 load;
    load << loads(params, "membrane_n_per_mm"), loads(params, "moment_n");

    json cards = json::object();
    std::vector<Ply> stack;
    double h = 0, mass = 0;
    for (const auto& spec : specs) {
        fields(spec, {"material", "angle_deg", "thickness_mm", "dry_g_m2"});
        if (spec.contains("dry_g_m2") && !params.contains("panel"))
            throw MechError("dry_g_m2 requires a wet_layup or infusion panel");
        const std::string name = label(spec, "material");
        const std::string id = custom.contains(name) ? name : materials::resolve_key(name);
        if (id.empty()) throw MechError("Unknown lamina: " + name);
        if (!cards.contains(id)) cards[id] = resolve(id, custom);
        stack.push_back(make_ply(spec, id, cards.at(id).at("mechanical"), dt));
        h += stack.back().t;
        mass += stack.back().mass;
    }

    for (const auto& item : custom.items())
        if (!cards.contains(item.key())) throw MechError("Unused custom card: " + item.key());

    // Solve in z/h coordinates. This keeps bending and membrane blocks similarly
    // scaled even for very thin panels. The last three unknowns are h * curvature.
    Mat6 abd = Mat6::Zero();
    Vec6 rhs = load;
    rhs.tail<3>() /= h;
    double z = -0.5;
    for (const auto& p : stack) {
        const double dz = p.t / h, mid = z + dz / 2;
        const Mat q = p.transform.transpose() * p.q * p.transform;
        abd.topLeftCorner<3, 3>() += p.t * q;
        abd.topRightCorner<3, 3>() += p.t * mid * q;
        abd.bottomRightCorner<3, 3>() += p.t * (mid * mid + dz * dz / 12) * q;
        z += dz;
    }
    abd.bottomLeftCorner<3, 3>() = abd.topRightCorner<3, 3>().transpose();
    if (!abd.allFinite() || !rhs.allFinite()) throw MechError("Overflow in stiffness or load");
    const Eigen::LLT<Mat6> factor(abd);
    if (factor.info() != Eigen::Success || factor.rcond() < 1e-12)
        throw MechError("Ill-conditioned laminate stiffness. Check material units and ply thickness.");
    Vec6 loaded = factor.solve(rhs);
    loaded.tail<3>() /= h;
    // Free expansion of the whole laminate: curvature appears when the stack is not symmetric.
    auto expand = [&](const std::vector<Ply>& plies) {
        Vec6 heat = Vec6::Zero();
        double at = -0.5;
        for (const auto& p : plies) {
            const double dz = p.t / h;
            const Vec thermal = p.transform.transpose() * p.q * p.thermal;
            heat.head<3>() += p.t * thermal;
            heat.tail<3>() += p.t * (at + dz / 2) * thermal;
            at += dz;
        }
        Vec6 out = factor.solve(heat);
        out.tail<3>() /= h;
        return out;
    };
    const Vec6 heated = expand(stack);
    if (!heated.allFinite()) throw MechError("Overflow in thermal strain");
    const Vec6 state = loaded + heated;
    // Effective membrane constants under zero applied moment (free to bend).
    const Mat compliance = factor.solve(Mat6::Identity()).topLeftCorner<3, 3>() * h;
    json schedule = json::array(), critical = nullptr;
    double peak = 0;
    z = -h / 2;
    for (const auto& p : stack) {
        const auto& m = cards.at(p.id).at("mechanical");
        json entry = {{"ply", schedule.size() + 1},     {"material", p.id},
                      {"angle_deg", p.angle},           {"thickness_mm", p.t},
                      {"bottom", face(p, m, z, state)}, {"top", face(p, m, z + p.t, state)}};
        for (auto side : {"bottom", "top"}) {
            const auto& f = entry.at(side);
            const double u = f.at("utilization").get<double>();
            if (u > peak) {
                peak = u;
                critical = {
                    {"ply", entry.at("ply")}, {"face", side}, {"limit", f.at("governing_limit")}};
            }
        }
        schedule.push_back(std::move(entry));
        z += p.t;
    }
    const json failure = first_ply(stack, h, loaded, heated);
    const bool loadless = load.isZero(0) && dt == 0;
    const bool reached = peak >= 1 || failure.at("load_index").get<double>() >= 1 ||
                         (failure.at("safety_factor").is_number() &&
                          failure.at("safety_factor").get<double>() <= 1);
    json not_checked = {
        "delamination and interlaminar stress", "free edges, holes, cut-outs and other stress concentrations",
        "bearing, pull-through and bolted or bonded joints", "buckling and crippling",
        "impact damage and barely visible damage", "fatigue and creep", "moisture and hot/wet strength loss",
        "damage growth after the first ply fails"};
    json warnings = json::array();
    const bool mixed = std::any_of(stack.begin(), stack.end(), [&](const Ply& p) {
        return p.id != stack[0].id || std::abs(p.c * stack[0].s - p.s * stack[0].c) > 1e-9;
    });
    if (dt == 0 && mixed) {
        not_checked.push_back("cure stress: give stress_free_c and service_c");
        std::string text = "Cure stress is left out. Plies at different angles lock in stress when the panel "
                           "cools from cure. Give stress_free_c (near the cure temperature) and service_c.";
        // Show the size of what is missing when the cards can tell.
        const bool known = std::all_of(cards.begin(), cards.end(), [](const json& card) {
            const auto& m = card.at("mechanical");
            return m.contains("alpha1_ppm_k") && m.contains("alpha2_ppm_k");
        });
        if (known) {
            std::vector<Ply> cold;
            for (size_t i = 0; i < stack.size(); ++i)
                cold.push_back(make_ply(specs[i], stack[i].id, cards.at(stack[i].id).at("mechanical"), -100));
            const double index = first_ply(cold, h, Vec6::Zero(), expand(cold)).at("load_index").get<double>();
            text += " For scale, cooling this stack by 100 C uses " +
                    std::to_string(static_cast<int>(100 * index + .5)) + "% of the first-ply limit on its own.";
        }
        warnings.push_back(text);
    }
    const double cooling =
        dt == 0 ? 0 : first_ply(stack, h, Vec6::Zero(), heated).at("load_index").get<double>();
    temperature.warn(warnings, cooling);
    // Thin plates can buckle long before a ply fails, and this section check has no panel size to see it.
    if (load[0] < 0 || load[1] < 0 || load[2] != 0)
        warnings.push_back("In-plane compression or shear is applied and buckling is not checked.");
    for (const auto& card : cards.items()) {
        const auto& m = card.value().at("mechanical");
        if (number(m, "E1_mpa") < 1000 || number(m, "density_g_cm3") > 25)
            warnings.push_back("Check the units of " + card.key() +
                               ": moduli and strengths are in MPa and density in g/cm3.");
    }
    json result = {{"schema", "aicad.composite/1"},
                   {"thickness_mm", h},
                   {"mass_kg_m2", mass},
                   {"density_g_cm3", mass / h},
                   {"A_n_per_mm", matrix(abd.topLeftCorner<3, 3>())},
                   {"B_n", matrix(abd.topRightCorner<3, 3>() * h)},
                   {"D_n_mm", matrix(abd.bottomRightCorner<3, 3>() * h * h)},
                   {"effective",
                    {{"Ex_mpa", 1 / compliance(0, 0)},
                     {"Ey_mpa", 1 / compliance(1, 1)},
                     {"Gxy_mpa", 1 / compliance(2, 2)},
                     {"nu_xy", -compliance(1, 0) / compliance(0, 0)}}},
                   {"membrane_n_per_mm", row(load.head<3>())},
                   {"moment_n", row(load.tail<3>())},
                   {"delta_t_c", dt},
                   {"midplane_strain", row(state.head<3>())},
                   {"curvature_per_mm", row(state.tail<3>())},
                   {"max_utilization", peak},
                   {"critical", critical},
                   {"limit_reached", reached},
                   {"failure", failure},
                   {"verdict", loadless ? "no_load" : reached ? "limit_reached" : "below_checked_limits"},
                   {"not_checked", not_checked},
                   {"warnings", warnings},
                   {"disclaimer",
                    "Linear, perfectly bonded flat laminate. First-ply screening by maximum stress, "
                    "Tsai-Hill and Tsai-Wu. below_checked_limits is not a pass: see not_checked. "
                    "Use configuration-specific test data for design."}};
    if (temperature.held)
        result["cure"] = {{"stress_free_c", temperature.free}, {"service_c", temperature.service},
                          {"delta_t_c", dt}, {"load_index", cooling}};
    if (params.contains("panel"))
        result["manufacturing"] = plan(params.at("panel"), specs, stack, cards, mass, schedule);
    result["plies"] = std::move(schedule);
    result["materials"] = std::move(cards);
    check_finite(result);
    return result;
}
}  // namespace chudware::mechanical

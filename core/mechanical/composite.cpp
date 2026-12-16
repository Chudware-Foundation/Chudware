// Classical laminate theory (NASA RP-1351), engineering shear, tool side at -h/2.
#include "mechanical/mechanical.h"
#include "materials/materials.h"

#include <Eigen/Cholesky>
#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <vector>

namespace chudware::mechanical {
namespace {
using Vec = Eigen::Vector3d;
using Mat = Eigen::Matrix3d;
using Vec6 = Eigen::Matrix<double, 6, 1>;
using Mat6 = Eigen::Matrix<double, 6, 6>;

void fields(const json& obj, std::initializer_list<std::string> allowed) {
    if (!obj.is_object()) throw MechError("Expected an object");
    for (const auto& item : obj.items())
        if (std::find(allowed.begin(), allowed.end(), item.key()) == allowed.end())
            throw MechError("Unknown field: " + item.key());
}

double number(const json& obj, const char* key) {
    if (!obj.contains(key) || !obj.at(key).is_number())
        throw MechError(std::string("missing or non-numeric ") + key);
    const double x = obj.at(key).get<double>();
    if (!std::isfinite(x)) throw MechError(std::string(key) + " must be finite");
    return x;
}

double positive(const json& obj, const char* key) {
    const double x = number(obj, key);
    if (x <= 0) throw MechError(std::string(key) + " must be positive");
    return x;
}

std::string label(const json& obj, const char* key) {
    if (obj.contains(key) && obj.at(key).is_string()) {
        const auto& s = obj.at(key).get_ref<const std::string&>();
        if (s.find_first_not_of(" \t\r\n") != std::string::npos) return s;
    }
    throw MechError(std::string("Missing or empty ") + key);
}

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

json resolve(const std::string& id, const json& custom) {
    if (custom.contains(id)) {
        const auto& card = custom.at(id);
        fields(card, {"mechanical", "source", "condition", "reinforcement"});
        label(card, "source");
        label(card, "condition");
        label(card, "reinforcement");
        if (!card.contains("mechanical") || !card.at("mechanical").is_object())
            throw MechError("Missing mechanical data for " + id);
        return card;
    }
    const json rec = materials::get(id);
    if (!rec.is_object() || rec.value("constitutive_model", "") != "orthotropic_plane_stress")
        throw MechError(
            "Expected a plane-stress lamina, got " + id +
            ". Use ud_carbon_epoxy_55, ud_eglass_epoxy_55, ud_aramid_epoxy_55 or a custom card.");
    if (!rec.contains("mechanical") || !rec.contains("provenance"))
        throw MechError("Incomplete material registry record: " + id);
    const auto& prov = rec.at("provenance");
    return {{"key", id},
            {"mechanical", rec.at("mechanical")},
            {"condition", label(rec, "condition")},
            {"reinforcement", label(rec, "reinforcement")},
            {"source", label(prov, "source")},
            {"url", prov.value("url", json())}};
}

struct Ply {
    std::string id;
    double angle, t, c, s, mass;
    Mat transform, q;
    Vec thermal;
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
    for (auto key : {"Xt_mpa", "Xc_mpa", "Yt_mpa", "Yc_mpa", "S12_mpa"}) positive(m, key);
    p.thermal.setZero();
    if (dt != 0)
        p.thermal << dt * 1e-6 * number(m, "alpha1_ppm_k"), dt * 1e-6 * number(m, "alpha2_ppm_k"), 0;
    return p;
}

json face(const Ply& p, const json& m, double z, const Vec6& state) {
    const Vec strain = p.transform * (state.head<3>() + z * state.tail<3>()) - p.thermal;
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

// json::dump serializes non-finite values as null, which could hide a bad solve.
void check_finite(const json& value) {
    if (value.is_number_float() && !std::isfinite(value.get<double>()))
        throw MechError("Non-finite result. Check dimensions, loads and property units.");
    if (value.is_structured())
        for (const auto& child : value) check_finite(child);
}
}  // namespace

json composite_layup(const json& params) {
    fields(params, {"plies", "membrane_n_per_mm", "moment_n", "delta_t_c", "panel", "custom_cards"});
    if (!params.contains("plies") || !params.at("plies").is_array() || params.at("plies").empty() ||
        params.at("plies").size() > 128)
        throw MechError("Provide 1 to 128 plies in tool-to-bag order");
    const auto& specs = params.at("plies");
    const json custom = params.value("custom_cards", json::object());
    if (!custom.is_object()) throw MechError("custom_cards must be an object");
    for (const auto& item : custom.items())
        if (!materials::resolve_key(item.key()).empty())
            throw MechError("Use a distinct custom card id instead of replacing " + item.key());
    const double dt = params.contains("delta_t_c") ? number(params, "delta_t_c") : 0;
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
        const Vec thermal = p.transform.transpose() * p.q * p.thermal;
        abd.topLeftCorner<3, 3>() += p.t * q;
        abd.topRightCorner<3, 3>() += p.t * mid * q;
        abd.bottomRightCorner<3, 3>() += p.t * (mid * mid + dz * dz / 12) * q;
        rhs.head<3>() += p.t * thermal;
        rhs.tail<3>() += p.t * mid * thermal;
        z += dz;
    }
    abd.bottomLeftCorner<3, 3>() = abd.topRightCorner<3, 3>().transpose();
    if (!abd.allFinite() || !rhs.allFinite()) throw MechError("Overflow in stiffness or load");
    const Eigen::LLT<Mat6> factor(abd);
    if (factor.info() != Eigen::Success || factor.rcond() < 1e-12)
        throw MechError("Ill-conditioned laminate stiffness. Check material units and ply thickness.");
    Vec6 state = factor.solve(rhs);
    state.tail<3>() /= h;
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
                   {"limit_reached", peak >= 1},
                   {"disclaimer",
                    "Linear, perfectly bonded flat laminate. Maximum stress screening only. "
                    "Excludes interactions, delamination, buckling, damage and local load effects. "
                    "Use configuration-specific test data for design."}};
    if (params.contains("panel"))
        result["manufacturing"] = plan(params.at("panel"), specs, stack, cards, mass, schedule);
    result["plies"] = std::move(schedule);
    result["materials"] = std::move(cards);
    check_finite(result);
    return result;
}
}  // namespace chudware::mechanical

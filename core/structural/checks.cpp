// See checks.h.

#include "structural/checks.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <initializer_list>
#include <stdexcept>
#include <utility>

#include "structural/steel.h"
#include "structural/wood.h"

namespace chudware::structural {

const char* kCheckDisclaimer =
    "Preliminary check — not sealed engineering. "
    "Verify with a licensed structural engineer before construction.";

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kSteelE = 200000.0;  // MPa, ANSI/AISC 360-16

// Demand this small a part of capacity is rounding, not load.
constexpr double kNegligible = 1e-6;

struct Demand {
    double tension, compression, shear_y, shear_z, moment_y, moment_z, torsion;
};

Demand demand_of(const nlohmann::json& row) {
    if (!row.contains("axial_n") || !row.contains("moment_nmm")) {
        throw std::invalid_argument("member result is missing force demand channels");
    }
    const double axial = row["axial_n"].get<double>();
    auto channel = [&row](const char* key, double fallback) {
        return std::abs(row.value(key, fallback));
    };
    return {std::max(row.value("axial_max_n", axial), 0.0),
            std::max(-row.value("axial_min_n", axial), 0.0),
            channel("shear_y_n", 0.0),
            channel("shear_z_n", 0.0),
            channel("moment_y_nmm", 0.0),
            channel("moment_z_nmm", row["moment_nmm"].get<double>()),
            channel("torsion_nmm", 0.0)};
}

// The first name whose ratio comes within 1 % of the governing one.
std::string governing(double value, std::initializer_list<std::pair<const char*, double>> limits,
                      const char* otherwise) {
    for (const auto& limit : limits) {
        if (limit.second > 0.0 && limit.second >= 0.99 * value) return limit.first;
    }
    return otherwise;
}

void check_steel(const nlohmann::json& row, const nlohmann::json& section, double fy,
                 const Demand& q, CheckResult& r) {
    const SteelLengths lengths = {
        section.value("length_major_mm", 0.0), section.value("length_minor_mm", 0.0),
        section.value("beam_length_mm", 0.0), section.value("shear_length_mm", 0.0)};
    const SteelStrength c = steel_strength(section, fy, lengths);
    auto missing = [&r](const char* what) { r.missing_checks.emplace_back(what); };

    r.dc_axial = std::max(q.tension, q.compression) / c.yield_n;
    double b1_major = 1.0, b1_minor = 1.0;
    if (q.compression > kNegligible * c.yield_n) {
        if (c.compression_n) {
            r.dc_buckling = q.compression / *c.compression_n;
        } else {
            if (c.column_bound_n > 0.0) r.dc_buckling = q.compression / c.column_bound_n;
            missing("column strength with local and torsional buckling of this section");
        }
        r.dc_axial = std::max(r.dc_axial, r.dc_buckling);
        if (!row.value("stability_analysed", false) &&
            !section.value("ends_laterally_supported", false)) {
            missing("sidesway and second-order effects of the frame on this column");
        }
        if (lengths.column_major > 0.0 && lengths.column_minor > 0.0) {  // Appendix 8, A-8-3 with Cm = 1 and EI* = 0.8 tau_b EI
            const double p = q.compression / (fy * c.area_mm2);
            const double tau = p <= 0.5 ? 1.0 : std::max(4.0 * p * (1.0 - p), 0.0);
            auto amplifier = [&](double inertia, double length) {
                const double pe = kPi * kPi * 0.8 * tau * kSteelE * inertia / (length * length);
                // At its buckling load the member already fails as a column.
                return pe > 0.0 ? 1.0 / (1.0 - std::min(q.compression / pe, 0.99)) : 100.0;
            };
            b1_major = amplifier(c.i_major_mm4, lengths.column_major);
            b1_minor = amplifier(c.i_minor_mm4, lengths.column_minor);
        }
    }
    const double major = q.moment_z * b1_major, minor = q.moment_y * b1_minor;
    r.dc_bending_major = major / c.bending_major_nmm.value_or(c.yield_major_nmm);
    r.dc_bending_minor = minor / c.bending_minor_nmm.value_or(c.yield_minor_nmm);
    r.dc_bending = r.dc_bending_major + r.dc_bending_minor;
    if ((q.moment_z > kNegligible * c.yield_major_nmm && !c.bending_major_nmm) ||
        (q.moment_y > kNegligible * c.yield_minor_nmm && !c.bending_minor_nmm)) {
        missing("lateral-torsional and local buckling in bending");
    }
    if (c.shear_major_n) r.dc_shear = q.shear_y / *c.shear_major_n;
    if (c.shear_minor_n) r.dc_shear = std::max(r.dc_shear, q.shear_z / *c.shear_minor_n);
    if ((q.shear_y > kNegligible * c.yield_n && !c.shear_major_n) ||
        (q.shear_z > kNegligible * c.yield_n && !c.shear_minor_n)) {
        missing("shear");
    }
    if (q.torsion > kNegligible * c.yield_minor_nmm) missing("torsion");

    const double interaction = r.dc_axial >= 0.2 ? r.dc_axial + (8.0 / 9.0) * r.dc_bending  // H1-1a
                                                 : 0.5 * r.dc_axial + r.dc_bending;         // H1-1b
    r.dc_strength = std::max({r.dc_axial, r.dc_bending, r.dc_shear, interaction});
    r.governing_limit = governing(r.dc_strength,
                                  {{"shear_LRFD", r.dc_shear},
                                   {"column_buckling_LRFD", r.dc_buckling},
                                   {"axial_yield_LRFD", r.dc_axial},
                                   {"bending_LRFD", r.dc_bending}},
                                  "combined_axial_bending_LRFD");
}

void check_wood(const nlohmann::json& section, const std::string& material, double cd,
                const Demand& q, CheckResult& r) {
    auto missing = [&r](const char* what) { r.missing_checks.emplace_back(what); };
    if (section.value("shape", std::string()) != "rect" || !section.contains("length_major_mm")) {
        throw std::invalid_argument("wood is checked only as a solid rectangular member");
    }
    const double height = section.at("d"), width = section.at("bf");
    const bool on_edge = height >= width;  // else the member lies flat
    const double b = std::min(height, width), d = std::max(height, width);
    const WoodValues values = wood_values(material, b, d);
    const double major = section["length_major_mm"], minor = section.at("length_minor_mm");
    WoodLoad load;
    load.tension_n = q.tension;
    load.compression_n = q.compression;
    load.moment_edge_nmm = on_edge ? q.moment_z : q.moment_y;
    load.moment_flat_nmm = on_edge ? q.moment_y : q.moment_z;
    load.shear_n = std::hypot(q.shear_y, q.shear_z);
    const WoodRatios w = wood_check(
        values, b, d, on_edge ? major : minor, on_edge ? minor : major,
        wood_beam_effective_length(section.value("beam_length_mm", std::max(major, minor)), d), cd,
        load);
    r.dc_buckling = std::max(w.compression, w.slenderness);
    r.dc_axial = std::max(w.tension, w.compression);
    (on_edge ? r.dc_bending_major : r.dc_bending_minor) =
        load.moment_edge_nmm / (b * d * d / 6.0) / (values.fb * cd * w.cl);
    (on_edge ? r.dc_bending_minor : r.dc_bending_major) =
        load.moment_flat_nmm / (d * b * b / 6.0) / (values.fb * cd);
    r.dc_bending = w.bending;
    r.dc_shear = w.shear;
    r.dc_strength = std::max({w.combined, w.shear, w.slenderness});
    r.governing_limit = governing(r.dc_strength,
                                  {{"shear_ASD_NDS", w.shear},
                                   {"slenderness_NDS", w.slenderness},
                                   {"axial_compression_ASD_NDS", w.compression},
                                   {"axial_tension_ASD_NDS", w.tension},
                                   {"bending_ASD_NDS", w.bending}},
                                  "combined_axial_bending_ASD_NDS");

    if (!wood_grade_known(material)) {
        missing("wood strength for the actual species and grade (No. 2 values used; name the "
                "material df_no2, spf_no2 or cedar_no2 if that is what it is)");
    }
    if (b < 37.0) missing("wood strength for pieces thinner than 2 in nominal");
    if (q.compression > kNegligible * values.fc * b * d &&
        !section.value("ends_laterally_supported", false)) {
        missing("sidesway and second-order effects of the frame on this column");
    }
    if (q.torsion > kNegligible * values.fv * b * b * d) missing("torsion");
}

}  // namespace

double steel_yield_mpa(const std::string& material) {
    std::string key;
    for (char c : material) {
        if (!std::isspace(static_cast<unsigned char>(c))) {
            key.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
    }
    // Only grades with a known yield stress: "steel_1018" is not A36.
    if (key == "steel" || key == "steel_a36" || key == "a36") return 248.0;  // 36 ksi
    if (key == "steel_a992" || key == "a992") return 344.7;                  // 50 ksi
    return 0.0;
}

nlohmann::json CheckResult::to_dict() const {
    return {{"element_id", element_id},
            {"combo", combo},
            {"dc_ratio", dc_ratio},
            {"passed", passed},
            {"governing_limit", governing_limit},
            {"dc_axial", dc_axial},
            {"dc_bending", dc_bending},
            {"dc_bending_major", dc_bending_major},
            {"dc_bending_minor", dc_bending_minor},
            {"dc_strength", dc_strength},
            {"dc_shear", dc_shear},
            {"dc_buckling", dc_buckling},
            {"missing_checks", missing_checks},
            {"disclaimer", kCheckDisclaimer}};
}

CheckResult check_member(const nlohmann::json& member_result, const nlohmann::json& section,
                         const std::string& material, double load_duration) {
    CheckResult r;
    r.element_id = member_result.value("element_id", std::string());
    r.combo = member_result.value("combo", std::string());
    const Demand demand = demand_of(member_result);
    if (const double fy = steel_yield_mpa(material)) {
        check_steel(member_result, section, fy, demand, r);
    } else if (is_wood_material(material)) {
        check_wood(section, material, load_duration, demand, r);
    } else {
        throw std::invalid_argument("no structural strength check is available for material '" +
                                    material + "'");
    }
    r.dc_ratio = r.dc_strength;
    r.passed = r.dc_ratio <= 1.0 && r.missing_checks.empty();
    return r;
}

}  // namespace chudware::structural

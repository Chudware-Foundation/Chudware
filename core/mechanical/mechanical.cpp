// core/mechanical/mechanical.cpp — see mechanical.h. Mirrors
// engine_oracle/mechanical/{gear_check,bearing_life}.py, including the oracle's exact
// validation messages and unrounded float outputs.
#include "mechanical/mechanical.h"

#include "mechanical/design_calc.h"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace chudware {
namespace mechanical {

const char* const kDisclaimer =
    "Preliminary engineering estimate — not a certified analysis. "
    "Verify with a qualified mechanical engineer before use in safety-critical applications.";

namespace {

// Required numeric parameter (the Python MCP signature makes these mandatory).
double req_num(const json& p, const char* key) {
    const auto it = p.find(key);
    if (it == p.end() || !it->is_number())
        throw MechError(std::string("missing or non-numeric required parameter '") + key + "'");
    return it->get<double>();
}

double opt_num(const json& p, const char* key, double dflt) {
    const auto it = p.find(key);
    if (it == p.end() || it->is_null()) return dflt;
    if (it->is_number()) return it->get<double>();
    // Falling back to the default would silently drop what was given.
    throw MechError(std::string("missing or non-numeric value for '") + key + "'");
}

// Optional-None numeric: null/absent -> no value (Python's Optional[float] = None).
bool opt_none_num(const json& p, const char* key, double& out) {
    const auto it = p.find(key);
    if (it == p.end() || it->is_null()) return false;
    out = opt_num(p, key, 0.0);
    return true;
}

std::string opt_str(const json& p, const char* key, const std::string& dflt) {
    const auto it = p.find(key);
    if (it == p.end() || !it->is_string()) return dflt;
    return it->get<std::string>();
}

}  // namespace

DeepGrooveLoad deep_groove_load(double Fr, double Fa, double C0) {
    if (Fa <= 0.0) return {Fr, 1.0, 0.0, 0.0};
    static const double x[] = {0.014, 0.028, 0.056, 0.084, 0.11, 0.17, 0.28, 0.42, 0.56};
    static const double e[] = {0.19, 0.22, 0.26, 0.28, 0.30, 0.34, 0.38, 0.42, 0.44};
    static const double Y[] = {2.30, 1.99, 1.71, 1.55, 1.45, 1.31, 1.15, 1.04, 1.00};
    const double q = std::clamp(Fa / C0, x[0], x[8]);
    int i = 0;
    while (i < 7 && q > x[i + 1]) ++i;
    const double f = (q - x[i]) / (x[i + 1] - x[i]), ee = e[i] + f * (e[i + 1] - e[i]), YY = Y[i] + f * (Y[i + 1] - Y[i]);
    if (Fr > 0.0 && Fa / Fr <= ee) return {Fr, 1.0, 0.0, ee};
    return {std::max(Fr, 0.56 * Fr + YY * Fa), 0.56, YY, ee};
}

SpurMesh spur_mesh(int pinion_teeth, int gear_teeth) {
    // Lengths in modules, along the line of action. Contact past the point where that line touches a
    // base circle is not involute any more: that is interference, and it carries no load properly.
    const double phi = 20 * std::acos(-1.0) / 180, s = std::sin(phi), c = std::cos(phi);
    const double line = (pinion_teeth + gear_teeth) / 2.0 * s;
    const auto reach = [&](int z) {
        const double tip = z / 2.0 + 1, base = z / 2.0 * c;
        return std::min(std::sqrt(tip * tip - base * base), line);
    };
    const double m = static_cast<double>(gear_teeth) / pinion_teeth;
    return {(reach(pinion_teeth) + reach(gear_teeth) - line) / (std::acos(-1.0) * c),
            2 / ((1 + 2 * m) * s * s) * (m + std::sqrt(m * m + (1 + 2 * m) * s * s))};
}

json gear_check(const json& params) {
    const double Wt = req_num(params, "Wt");
    const double module = req_num(params, "module");
    const double face_width = req_num(params, "face_width");
    const double pitch_diameter = req_num(params, "pitch_diameter");
    const double J = req_num(params, "J");
    const double I = req_num(params, "I");
    const double Ko = opt_num(params, "Ko", 1.0);
    const double Kv = opt_num(params, "Kv", 1.0);
    const double Ks = opt_num(params, "Ks", 1.0);
    const double Km = opt_num(params, "Km", 1.0);
    const double KB = opt_num(params, "KB", 1.0);
    const double Cf = opt_num(params, "Cf", 1.0);
    const double Cp = opt_num(params, "Cp", 191.0);

    if (face_width <= 0 || module <= 0 || pitch_diameter <= 0)
        throw MechError("face_width, module, and pitch_diameter must be positive.");
    if (J <= 0 || I <= 0)
        throw MechError("Geometry factors J and I must be positive.");
    if (Wt <= 0)
        throw MechError("Tangential load Wt must be positive.");
    for (const auto& [key, value] : {std::pair{"Ko", Ko}, {"Kv", Kv}, {"Km", Km}, {"KB", KB}})
        if (!(value >= 1.0))
            throw MechError(std::string(key) + " must be at least 1. Older AGMA tables give the dynamic factor as a "
                            "number under 1; enter its reciprocal.");
    if (!(Ks > 0) || !(Cf > 0) || !(Cp > 0)) throw MechError("Ks, Cf and Cp must be positive.");

    // AGMA bending stress (Shigley's Eq. 14-15, SI form).
    const double sigma_b = Wt * Ko * Kv * Ks * (Km * KB / J) / (face_width * module);
    // AGMA contact stress (Shigley's Eq. 14-16, SI form).
    const double under_root = Wt * Ko * Kv * Ks * Km * Cf / (pitch_diameter * face_width * I);
    const double sigma_c = Cp * std::sqrt(under_root);

    double sf_b, sf_c;
    const json sf_b_j = opt_none_num(params, "allowable_bending_stress", sf_b)
                            ? json(sf_b / sigma_b)
                            : json();
    const json sf_c_j = opt_none_num(params, "allowable_contact_stress", sf_c)
                            ? json(sf_c / sigma_c)
                            : json();
    json notes = json::array();
    std::string left;
    for (const char* key : {"Ko", "Kv", "Ks", "Km", "KB", "Cf"}) {
        const auto it = params.find(key);
        if (it == params.end() || it->is_null()) left += (left.empty() ? "" : ", ") + std::string(key);
    }
    if (!left.empty())
        notes.push_back("Not given and taken as 1, the best case: " + left +
                        ". Speed (Kv) and alignment (Km) alone often raise the load by a third or more.");
    if (!sf_b_j.is_null() || !sf_c_j.is_null())
        notes.push_back("The allowable stresses must already carry the life, reliability and temperature factors "
                        "(Shigley Eq. 14-41, 14-42).");
    double mate = 0;
    json ratio, fewest;
    if (opt_none_num(params, "mate_teeth", mate)) {
        const double teeth = pitch_diameter / module;
        const long z = std::lround(teeth);
        if (mate != std::floor(mate) || mate < 1 || mate > 100000) throw MechError("mate_teeth must be a whole number of teeth.");
        if (z < 1 || std::fabs(teeth - z) > 0.02 * teeth)
            throw MechError("pitch_diameter / module is not a whole number of teeth, so the mesh cannot be checked.");
        if (mate < z)
            throw MechError("mate_teeth is less than the teeth of this gear. pitch_diameter must be that of the "
                            "smaller gear, the pinion.");
        const SpurMesh mesh = spur_mesh(static_cast<int>(z), static_cast<int>(mate));
        ratio = mesh.contact_ratio;
        fewest = mesh.min_pinion_teeth;
        if (z < mesh.min_pinion_teeth)
            notes.insert(notes.begin(), "Interference: standard 20 degree full-depth teeth dig into each other here. The pinion has " +
                         std::to_string(z) + " teeth and needs " + std::to_string(static_cast<long>(std::ceil(mesh.min_pinion_teeth))) +
                         " at this ratio, or profile-shifted teeth. The stresses below do not hold for this pair.");
        else if (z < 17)
            notes.push_back("Under 17 teeth a standard pinion cut with a rack or hob is undercut and weaker; J must allow for it.");
    } else {
        notes.push_back("Contact ratio, tooth interference and undercut are not checked. Give mate_teeth to check them "
                        "for standard 20 degree full-depth teeth.");
    }
    notes.push_back("Not checked: scuffing, and the lubricant film. For helical teeth J, I and the transverse module must be helical values.");
    notes.push_back("This is one member of the pair. Run it again for the other gear with its own J and allowable stresses.");

    return {
        {"sigma_bending_MPa", sigma_b},
        {"sigma_contact_MPa", sigma_c},
        {"SF_bending", sf_b_j},
        {"SF_contact", sf_c_j},
        // Contact stress grows with the square root of the load: this one compares with SF_bending.
        {"SF_contact_load", sf_c_j.is_null() ? json() : json(std::pow(sf_c / sigma_c, 2))},
        {"contact_ratio", ratio},
        {"min_pinion_teeth", fewest},
        {"notes", notes},
        {"disclaimer", kDisclaimer},
    };
}

json bearing_life(const json& params) {
    const double C = req_num(params, "C");
    const double Fr = req_num(params, "Fr");
    const double Fa = opt_num(params, "Fa", 0.0);
    const double n_rpm = opt_num(params, "n_rpm", 1000.0);
    const std::string bearing_type = opt_str(params, "bearing_type", "ball");
    double X = opt_num(params, "X", 0.0);
    double Y = opt_num(params, "Y", 0.0);
    const double C0 = opt_num(params, "C0", 0.0);
    const auto given = [&](const char* key) { return params.contains(key) && !params[key].is_null(); };
    const std::string designation = opt_str(params, "bearing_designation", "");

    if (C <= 0)
        throw MechError(
            "Dynamic load rating C must be positive. "
            "Supply C from the bearing manufacturer's datasheet.");
    if (Fr <= 0 && Fa <= 0)
        throw MechError("At least one of Fr (radial) or Fa (axial) must be positive.");
    if (Fr < 0 || Fa < 0) throw MechError("Fr and Fa are magnitudes; give them without a sign.");

    // btype = bearing_type.lower().strip()
    std::string btype = bearing_type;
    const size_t first = btype.find_first_not_of(" \t\n\r\f\v");
    const size_t last = btype.find_last_not_of(" \t\n\r\f\v");
    btype = first == std::string::npos ? "" : btype.substr(first, last - first + 1);
    for (char& ch : btype) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));

    double p;
    if (btype == "ball")
        p = 3.0;
    else if (btype == "roller")
        p = 10.0 / 3.0;
    else
        throw MechError("bearing_type must be 'ball' or 'roller', got '" + bearing_type + "'.");

    double P;
    std::string basis;
    if (Fa > 0 && !(Y > 0)) {
        // Y = 0 would leave the axial load out of the answer.
        if (btype != "ball" || !(C0 > 0))
            throw MechError(
                "missing or non-numeric required parameter 'Y': no life is given, because without the axial "
                "factor Y the axial load Fa would be left out. Give X and Y from the bearing's datasheet" +
                std::string(btype == "ball" ? ", or C0 (static load rating, N) of a deep-groove ball bearing to have them computed."
                                            : "."));
        const DeepGrooveLoad load = deep_groove_load(Fr, Fa, C0);
        P = load.P, X = load.X, Y = load.Y;
        basis = "X and Y computed from Fa/C0 for a deep-groove ball bearing with normal clearance (ISO 281); " +
                std::string(Y > 0 ? "the axial load counts because Fa/Fr is above e = "
                                  : "the axial load does not count because Fa/Fr is not above e = ") + fmt(load.e, 3) +
                ". Other ball bearings need X and Y from their datasheet.";
    } else {
        if (Fa > 0 && Fr > 0 && !given("X"))
            throw MechError("missing or non-numeric required parameter 'X': give the radial factor X that belongs with Y "
                            "in the bearing's datasheet.");
        if (!given("X")) X = 1.0;
        P = X * Fr + Y * Fa;
        basis = Fa > 0 ? "X and Y as given" : "radial load only";
        if (P <= 0)
            throw MechError("Equivalent bearing load P = X*Fr + Y*Fa must be positive.");
        if (P < Fr) {  // ISO 281: below e a radial bearing is loaded as if by Fr alone
            basis += "; X*Fr + Y*Fa = " + fmt(P) + " N is less than Fr, so P = Fr";
            P = Fr;
        }
    }

    const double L10_mrev = std::pow(C / P, p);
    if (n_rpm <= 0)
        throw MechError("Shaft speed n_rpm must be positive.");
    const double L10h = 1000000.0 / (60.0 * n_rpm) * L10_mrev;
    json notes = json::array(), static_factor;
    if (!given("n_rpm")) notes.push_back("Speed was not given, so the hours are for 1000 rpm.");
    if (P > 0.5 * C)
        notes.push_back("The load is over half of C, where the life formula is no longer reliable and gives too long a life.");
    if (btype == "ball" && C0 > 0) {
        static_factor = C0 / std::max(Fr, 0.6 * Fr + 0.5 * Fa);  // ISO 76, deep-groove ball bearing
        if (static_factor.get<double>() < 1.0)
            notes.push_back("The static load is over C0: the balls dent the races. Do not use this bearing at this load.");
    } else {
        notes.push_back("Static load is not checked. Give C0 of a deep-groove ball bearing to have it checked; dents from a "
                        "shock or a load at standstill end a bearing early.");
    }
    notes.push_back("This is the 90 % life: one bearing in ten fails sooner. It assumes clean, sufficient lubrication, good "
                    "alignment, a speed under the bearing's limit and enough load to keep the balls or rollers turning "
                    "(often about 1 % of C).");

    return {
        {"L10_million_rev", L10_mrev},
        {"L10h_hours", L10h},
        {"P_equiv_N", P},
        {"X", X},
        {"Y", Y},
        {"load_basis", basis},
        {"p_exponent", p},
        {"bearing_designation", designation},
        {"static_safety_factor", static_factor},
        {"notes", notes},
        {"disclaimer", kDisclaimer},
    };
}

bool call(const std::string& method, const json& params, json& result, std::string& err) {
    if (method != "gear_check" && method != "bearing_life" && method != "composite_layup" &&
        method != "design_calc" && method != "design_calc_list")
        return false;
    err.clear();
    try {
        json out;
        if (method == "composite_layup")
            out = composite_layup(params);
        else if (method == "design_calc")
            out = design_calc(params);
        else if (method == "design_calc_list")
            out = design_calc_list(params);
        else
            out = method == "gear_check" ? gear_check(params) : bearing_life(params);
        // The MCP wrapper returns {"ok": True, **result.to_dict()}.
        json envelope = {{"ok", true}};
        envelope.update(out);
        result = std::move(envelope);
    } catch (const MechError& e) {
        const std::string msg = e.what();
        if (msg.rfind("missing or non-numeric", 0) == 0)
            result = {{"ok", false}, {"error", msg}, {"code", "invalid_input"}};
        else
            // cad_common._err(): a plain engine exception -> {"ok":false,"error"} (no code).
            result = {{"ok", false}, {"error", msg}};
    } catch (const json::exception& e) {
        result = {{"ok", false}, {"error", std::string("bad parameters: ") + e.what()}, {"code", "invalid_input"}};
    }
    return true;
}

}  // namespace mechanical
}  // namespace chudware

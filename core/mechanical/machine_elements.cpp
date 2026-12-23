// core/mechanical/machine_elements.cpp — design calculators other than bolts (design_calc.h).
// Shigley = Shigley's Mechanical Engineering Design, 10th ed. Units: mm, N, MPa, N*m, rpm, kW.
#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>

#include "mechanical/design_calc.h"

namespace chudware {
namespace mechanical {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kShear = 0.577;  // von Mises shear yield / tensile yield

using Choices = std::vector<std::pair<std::string, std::string>>;

double positive(const CalcInputs& in, const char* key) {
    const double v = in.num(key);
    if (!(v > 0.0)) throw MechError(std::string("'") + key + "' must be above zero");
    return v;
}

double at_least_zero(const CalcInputs& in, const char* key) {
    const double v = in.num(key);
    if (v < 0.0) throw MechError(std::string("'") + key + "' must not be negative");
    return v;
}

std::string outcome(const CalcReport& r, const std::string& good) {
    const json* g = r.governing();
    if (!g) return good;
    const std::string v = r.verdict();
    std::string s = v == "pass" ? good : v == "marginal" ? "Works, but with less margin than asked. " + good : "Not strong enough. " + good;
    s += " Tightest margin: " + (*g)["name"].get<std::string>() + ", safety factor " +
         fmt((*g)["safety_factor"].get<double>(), 3) + " (wants " + fmt((*g)["required"].get<double>(), 3) + ").";
    if (v != "pass") s += " " + (*g)["fix"].get<std::string>();
    return s;
}

// ---- cross-sections ------------------------------------------------------------------------

const Choices kSections = {{"round", "Solid round"}, {"tube", "Round tube"}, {"rectangle", "Solid rectangle"},
                           {"box", "Rectangular tube"}};

struct Section {
    double A = 0, I = 0, c = 0, I_weak = 0, shear_peak = 1.5;  // I about the bending axis; peak/mean shear
};

std::vector<CalcField> section_fields() {
    return {choice_field("section", "Cross-section", "rectangle", kSections, "Shape of the bar cut across its length."),
            number_field("width_mm", "Width or diameter", "length", 20.0, "Outside diameter for round shapes."),
            number_field("height_mm", "Height", "length", 40.0, "In the direction of the load. Not used for round shapes."),
            number_field("wall_mm", "Wall thickness", "length", 3.0, "Tubes only.")};
}

Section read_section(const CalcInputs& in) {
    const std::string kind = in.text("section");
    const double b = positive(in, "width_mm");
    Section s;
    if (kind == "round" || kind == "tube") {
        double di = 0.0;
        if (kind == "tube") {
            const double t = positive(in, "wall_mm");
            if (2 * t >= b) throw MechError("the wall is too thick for this tube");
            di = b - 2 * t;
        }
        s.A = kPi / 4 * (b * b - di * di);
        s.I = s.I_weak = kPi / 64 * (std::pow(b, 4) - std::pow(di, 4));
        s.c = b / 2;
        s.shear_peak = kind == "tube" ? 2.0 : 4.0 / 3.0;
        return s;
    }
    const double h = positive(in, "height_mm");
    double bi = 0.0, hi = 0.0;
    if (kind == "box") {
        const double t = positive(in, "wall_mm");
        if (2 * t >= std::min(b, h)) throw MechError("the wall is too thick for this tube");
        bi = b - 2 * t;
        hi = h - 2 * t;
        s.shear_peak = (b * h - bi * hi) / (2 * t * h) * 1.2;  // the two side walls carry the shear
    }
    s.A = b * h - bi * hi;
    s.I = (b * h * h * h - bi * hi * hi * hi) / 12;
    s.I_weak = std::min(s.I, (h * b * b * b - hi * bi * bi * bi) / 12);
    s.c = h / 2;
    return s;
}

// ---- beam and column -------------------------------------------------------------------------

json run_beam(const CalcInputs& in) {
    const double F = positive(in, "force_n"), L = positive(in, "length_mm");
    const Section s = read_section(in);
    const CalcMaterial m = in.material("material");
    struct Case { const char* id; double M, V, y; const char *me, *ye; };
    // M = kM F L, V = kV F, y = kY F L^3 / (E I); a spread load is given by its total F.
    static const Case cases[] = {
        {"cantilever_end", 1.0, 1.0, 1.0 / 3, "M = F L", "y = F L³ / (3 E I)"},
        {"cantilever_spread", 0.5, 1.0, 1.0 / 8, "M = F L / 2", "y = F L³ / (8 E I)"},
        {"supported_middle", 0.25, 0.5, 1.0 / 48, "M = F L / 4", "y = F L³ / (48 E I)"},
        {"supported_spread", 0.125, 0.5, 5.0 / 384, "M = F L / 8", "y = 5 F L³ / (384 E I)"},
        {"fixed_middle", 0.125, 0.5, 1.0 / 192, "M = F L / 8", "y = F L³ / (192 E I)"},
        {"fixed_spread", 1.0 / 12, 0.5, 1.0 / 384, "M = F L / 12", "y = F L³ / (384 E I)"}};
    const std::string id = in.text("support");
    const Case& c = *std::find_if(std::begin(cases), std::end(cases), [&](const Case& k) { return id == k.id; });
    const double M = c.M * F * L, stress = M * s.c / s.I, shear = s.shear_peak * c.V * F / s.A;
    const double y = c.y * F * L * L * L / (m.E * s.I);
    CalcReport r;
    r.result("deflection_mm", "Deflection", y, "mm", "length", "1/" + fmt(L / y, 3) + " of the length");
    r.result("bending_stress_mpa", "Bending stress", stress, "MPa", "stress");
    r.result("max_force_n", "Load it can carry", F * m.yield / (stress * in.num("safety_factor")), "N", "force", "At the safety factor asked, in bending");
    r.step("Second moment of area", "I", "about the bending axis", s.I, "mm⁴", "Shigley Table A-18");
    r.step("Largest bending moment", c.me, fmt(F) + " N over " + fmt(L) + " mm", M / 1000, "N·m", "Shigley Table A-9");
    r.step("Bending stress", "σ = M c / I", fmt(M) + " x " + fmt(s.c) + " / " + fmt(s.I), stress, "MPa", "Shigley Eq. 3-24");
    r.step("Peak shear stress", "τ = k V / A", fmt(s.shear_peak) + " x " + fmt(c.V * F) + " / " + fmt(s.A), shear, "MPa", "Shigley Table 3-2");
    r.step("Deflection", c.ye, "E = " + fmt(m.E) + " MPa", y, "mm", "Shigley Table A-9");
    const double sf = in.num("safety_factor");
    r.check("bending", "Bending", stress, m.yield, "MPa", sf, "The outer surface of the beam against its yield strength.",
            "Make it taller: doubling the height makes it 4 times stronger and 8 times stiffer.");
    r.check("shear", "Shear", shear, kShear * m.yield, "MPa", sf, "Matters only for short, stubby beams.", "Use a larger section.");
    if (in.has("max_deflection_mm"))
        r.check("deflection", "Deflection limit", y, in.num("max_deflection_mm"), "mm", 1.0, "How much it may bend in use.", "Make it taller or shorter; a stronger alloy is no stiffer.");
    r.assume("A straight, uniform beam that does not twist or buckle sideways. The beam's own weight is not included.");
    if (id.rfind("cantilever", 0) == 0 || id.rfind("fixed", 0) == 0)
        r.assume("The fixed end does not move at all. Real clamps, bolts and welds give a little, so expect more deflection.");
    if (L < 5 * 2 * s.c) r.warn("This beam is short for its height; it will bend more than calculated, because shear also moves it.");
    return r.finish("beam", in, outcome(r, "It bends " + fmt(y, 3) + " mm at " + fmt(stress, 3) + " MPa."));
}

json run_column(const CalcInputs& in) {
    const double F = positive(in, "force_n"), L = positive(in, "length_mm");
    const Section s = read_section(in);
    const CalcMaterial m = in.material("material");
    const std::string ends = in.text("ends");
    // Recommended end-condition constants C, which allow for imperfect ends (Shigley Table 4-2).
    const double C = ends == "free" ? 0.25 : ends == "fixed" ? 1.2 : ends == "one_fixed" ? 1.2 : 1.0;
    const double k = std::sqrt(s.I_weak / s.A), slender = L / k;
    const double limit = std::sqrt(2 * kPi * kPi * C * m.E / m.yield);
    const bool euler = slender > limit;
    const double Pcr = euler ? s.A * C * kPi * kPi * m.E / (slender * slender)
                             : s.A * (m.yield - std::pow(m.yield * slender / (2 * kPi), 2) / (C * m.E));
    CalcReport r;
    r.result("buckling_load_n", "Buckling load", Pcr, "N", "force", euler ? "Long column (Euler)" : "Short column (Johnson)");
    r.result("slenderness", "Slenderness L/k", slender, "", "", "Changes from Johnson to Euler at " + fmt(limit, 3));
    r.step("Radius of gyration, weak direction", "k = √(I / A)", "√(" + fmt(s.I_weak) + " / " + fmt(s.A) + ")", k, "mm", "Shigley 4-12");
    r.step("Buckling load", euler ? "Pcr = A C π² E / (L/k)²" : "Pcr = A [Sy - (Sy L/k / 2π)² / (C E)]",
           "C = " + fmt(C) + ", L/k = " + fmt(slender), Pcr, "N", euler ? "Shigley Eq. 4-44" : "Shigley Eq. 4-48");
    r.check("buckling", "Buckling", F, Pcr, "N", in.num("safety_factor"), "Sudden sideways bowing of a part pushed end to end. It gives no warning.",
            "Shorten it, brace the middle, or use a tube or a thicker section. A stronger alloy does not help a long column.");
    r.check("crush", "Crushing", F / s.A, m.yield, "MPa", in.num("safety_factor"), "Plain compression.", "Use a larger section.");
    r.assume("The load acts through the centre. An off-centre push lowers the buckling load a lot.");
    return r.finish("column", in, outcome(r, "It buckles at about " + fmt(Pcr / 1000, 3) + " kN."));
}

// ---- weld ------------------------------------------------------------------------------------

json run_weld(const CalcInputs& in) {
    const double h = positive(in, "leg_mm"), b = positive(in, "width_mm"), d = positive(in, "depth_mm");
    const double shear = at_least_zero(in, "shear_n"), pull = at_least_zero(in, "tension_n");
    const double M = std::abs(in.num("bending_nm")) * 1000, T = std::abs(in.num("twist_nm")) * 1000;
    if (shear + pull + M + T <= 0.0) throw MechError("give at least one load on the weld");
    // The weld treated as a line: length A, section modulus S, polar J, reach r (Blodgett; Shigley Tables 9-1, 9-2).
    double A = 0, S = 0, J = 0, reach = std::hypot(b, d) / 2;
    const std::string p = in.text("pattern");
    if (p == "one_side") { A = d; S = d * d / 6; J = d * d * d / 12; reach = d / 2; }
    else if (p == "two_sides") { A = 2 * d; S = d * d / 3; J = d * (3 * b * b + d * d) / 6; }
    else if (p == "top_bottom") { A = 2 * b; S = b * d; J = b * (3 * d * d + b * b) / 6; }
    else if (p == "all_around") { A = 2 * (b + d); S = b * d + d * d / 3; J = std::pow(b + d, 3) / 6; }
    else { A = kPi * d; S = kPi * d * d / 4; J = kPi * d * d * d / 4; reach = d / 2; }
    const double sliding = shear / A + T * reach / J, normal = pull / A + M / S, line = std::hypot(sliding, normal);
    const double electrode = in.num("electrode_mpa");
    if (!(electrode > 0.0)) throw MechError("electrode_mpa must be above zero");
    const CalcMaterial m = in.material("material");
    const double throat = line / (0.707 * h), t = positive(in, "thickness_mm");
    CalcReport r;
    const double allow = 0.30 * electrode, base = 0.40 * m.yield;  // AWS D1.1; Shigley Table 9-4
    const double need = std::max(line / (0.707 * allow), line / base);
    const double least = t <= 6.4 ? 3 : t <= 12.7 ? 5 : t <= 19.1 ? 6 : 8;
    r.result("leg_needed_mm", "Weld leg needed", std::max(need, least), "mm", "length", need < least ? "Set by the smallest weld for this thickness" : "Set by the load");
    r.result("throat_stress_mpa", "Stress in the weld", throat, "MPa", "stress");
    r.result("weld_length_mm", "Total weld length", A, "mm", "length");
    r.step("Weld treated as a line", "A, S, J of the pattern", "length " + fmt(A) + " mm, S = " + fmt(S) + " mm²", A, "mm", "Shigley Tables 9-1, 9-2");
    r.step("Sliding force per length", "fs = V/A + T r/J", fmt(shear) + " / " + fmt(A) + (T > 0 ? " + twist" : ""), sliding, "N/mm", "Shigley 9-3");
    r.step("Pull force per length", "fn = N/A + M/S", fmt(pull) + " / " + fmt(A) + (M > 0 ? " + bending" : ""), normal, "N/mm", "Shigley 9-4");
    r.step("Stress on the weld throat", "τ = √(fs² + fn²) / (0.707 h)", fmt(line) + " / (0.707 x " + fmt(h) + ")", throat, "MPa", "Shigley Eq. 9-3");
    r.check("weld", "Weld metal", throat, allow, "MPa", 1.0, "Allowed stress is 30 % of the filler's strength, which already includes a safety factor of about 2.", "Use a longer or larger weld.");
    r.check("base", "Metal beside the weld", line / h, base, "MPa", 1.0, "Allowed shear is 40 % of the part's yield strength.", "Use a longer or larger weld, or stronger parts.");
    r.check("minimum", "Smallest sensible weld", least, h, "mm", 1.0, "A small weld on thick metal cools too fast and cracks.", "Use at least a " + fmt(least) + " mm leg, or preheat.", true);
    if (h > t) r.warn("The weld leg is larger than the part is thick; it cannot be made that size.");
    if (m.key.find("alumin") != std::string::npos) r.warn("Aluminum loses much of its strength beside a weld (6061-T6 drops to about 40 %). Use the as-welded strength.");
    else if (m.E < 150000 || m.E > 230000) r.warn("These allowances are for welded steel. This material needs its own.");
    r.assume("Steady load. A load that repeats many times needs a fatigue check; the toe of a fillet weld is a crack starter.");
    r.assume("Shear, twist and pull peak at the same spot, which is on the safe side.");
    return r.finish("fillet_weld", in, outcome(r, "Use a fillet weld with a " + fmt(std::ceil(std::max(need, least) * 2) / 2) + " mm leg, " + fmt(A, 3) + " mm long in total."));
}

// ---- shaft, key --------------------------------------------------------------------------------

// Fully corrected endurance limit of a steel part in bending (Shigley Eq. 6-8, 6-18, 6-19, 6-20, Table 6-5).
double endurance(double Sut, double d, const std::string& finish, const std::string& reliability, double* ka_out,
                 double* kb_out, double* kc_out) {
    const double base = Sut <= 1400 ? 0.5 * Sut : 700;
    const double a = finish == "ground" ? 1.58 : finish == "machined" ? 4.51 : finish == "hot_rolled" ? 57.7 : 272;
    const double b = finish == "ground" ? -0.085 : finish == "machined" ? -0.265 : finish == "hot_rolled" ? -0.718 : -0.995;
    const double ka = std::min(1.0, a * std::pow(Sut, b));
    const double kb = d <= 2.79 ? 1.0 : d <= 51 ? 1.24 * std::pow(d, -0.107) : 1.51 * std::pow(d, -0.157);
    const double ke = reliability == "50" ? 1.0 : reliability == "90" ? 0.897 : reliability == "99.9" ? 0.753 : 0.814;
    if (ka_out) *ka_out = ka;
    if (kb_out) *kb_out = kb;
    if (kc_out) *kc_out = ke;
    return ka * kb * ke * base;
}

const Choices kFinish = {{"ground", "Ground"}, {"machined", "Machined or cold drawn"}, {"hot_rolled", "Hot rolled"}, {"forged", "As forged"}};
const Choices kReliability = {{"50", "50 % (test average)"}, {"90", "90 %"}, {"99", "99 %"}, {"99.9", "99.9 %"}};

json run_shaft(const CalcInputs& in) {
    double T = at_least_zero(in, "torque_nm") * 1000;
    if (in.num("power_kw") > 0.0) T = in.num("power_kw") * 1e6 * 60 / (2 * kPi * positive(in, "speed_rpm"));
    const double M = at_least_zero(in, "bending_nm") * 1000;
    if (T + M <= 0.0) throw MechError("give a torque, a power with a speed, or a bending moment");
    const CalcMaterial m = in.material("material");
    if (m.E < 150000) throw MechError("this fatigue method is for steel shafts; choose a steel");
    const std::string feature = in.text("feature");
    // First-pass concentration factors for the usual shaft details (Shigley Table 7-1).
    const double Kf = in.has("kf") ? in.num("kf") : feature == "plain" ? 1.0 : feature == "keyway" ? 2.14 : feature == "shoulder" ? 1.7 : feature == "sharp_shoulder" ? 2.7 : 5.0;
    const double Kfs = in.has("kfs") ? in.num("kfs") : feature == "plain" ? 1.0 : feature == "keyway" ? 3.0 : feature == "shoulder" ? 1.5 : feature == "sharp_shoulder" ? 2.2 : 3.0;
    const double n = in.num("safety_factor");
    double ka = 0, kb = 0, ke = 0;
    // Bending reverses once per turn, torque is steady (DE-Goodman, Shigley Eq. 7-7, 7-8).
    const auto sum = [&](double d) {
        const double Se = endurance(m.ultimate, d, in.text("finish"), in.text("reliability"), &ka, &kb, &ke);
        return 2 * Kf * M / Se + std::sqrt(3.0) * Kfs * T / m.ultimate;
    };
    const auto fatigue = [&](double d) { return kPi * d * d * d / (16 * sum(d)); };
    const auto yielding = [&](double d) {
        return m.yield / (16 / (kPi * d * d * d) * std::sqrt(std::pow(2 * Kf * M, 2) + 3 * std::pow(Kfs * T, 2)));
    };
    double lo = 0.1, hi = 5000;  // both factors rise with d
    for (int i = 0; i < 80; ++i) {
        const double mid = std::sqrt(lo * hi);
        (std::min(fatigue(mid), yielding(mid)) < n ? lo : hi) = mid;
    }
    const double need = hi;
    double pick = std::ceil(need);
    for (double s : {6, 8, 10, 12, 15, 17, 20, 25, 30, 35, 40, 45, 50, 55, 60, 65, 70, 75, 80, 85, 90, 95, 100, 110, 120})
        if (s >= need) { pick = s; break; }
    const double d = in.num("diameter_mm", pick);
    if (!(d > 0.0)) throw MechError("diameter_mm must be above zero");
    const double nf = fatigue(d), ny = yielding(d), Se = endurance(m.ultimate, d, in.text("finish"), in.text("reliability"), &ka, &kb, &ke);
    CalcReport r;
    r.result("diameter_needed_mm", "Smallest shaft diameter", need, "mm", "length");
    r.result("diameter_mm", in.has("diameter_mm") ? "Your diameter" : "Diameter to use", d, "mm", "length", in.has("diameter_mm") ? "" : "Next standard bearing bore");
    r.result("torque_nm", "Torque", T / 1000, "N·m", "torque");
    if (in.has("length_mm")) r.result("twist_deg", "Twist over its length", T * positive(in, "length_mm") / (kPi * std::pow(d, 4) / 32 * m.E / (2 * (1 + m.nu))) * 180 / kPi, "°", "", "Under 1° per 20 diameters is stiff");
    if (in.num("power_kw") > 0.0) r.step("Torque from power", "T = P / ω", fmt(in.num("power_kw")) + " kW at " + fmt(in.num("speed_rpm")) + " rpm", T / 1000, "N·m", "Shigley Eq. 3-42");
    r.step("Endurance limit of this shaft", "Se = ka kb ke Se'", fmt(ka) + " x " + fmt(kb) + " x " + fmt(ke) + " x " + fmt(std::min(700.0, 0.5 * m.ultimate)), Se, "MPa", "Shigley Eq. 6-18");
    r.step("Fatigue safety factor", "1/n = 16/(π d³) [2 Kf M / Se + √3 Kfs T / Sut]", "Kf = " + fmt(Kf) + ", Kfs = " + fmt(Kfs), nf, "", "Shigley Eq. 7-7");
    r.step("Yield safety factor", "n = Sy / σ'max", "Sy = " + fmt(m.yield) + " MPa", ny, "", "Shigley Eq. 7-15");
    r.check("fatigue", "Bending fatigue", 1.0, nf, "", n, "Each turn bends the shaft one way and back. Shafts nearly always fail this way.", "Use a thicker shaft, larger fillets, or move the bearings closer to the load.");
    r.check("yield", "Yielding on the first turn", 1.0, ny, "", n, "Permanent bend or twist.", "Use a thicker or stronger shaft.");
    r.assume("The shaft turns, so bending reverses every turn, and the torque is steady. Starts and jams need a higher safety factor.");
    if (!in.has("kf")) r.assume("Stress concentration is the usual first estimate for the detail chosen.");
    r.advise("Check that the shaft is also stiff enough: gears want under 0.1 mm of sideways movement, and bearings under about 0.05° of tilt.");
    return r.finish("shaft", in, outcome(r, in.has("diameter_mm") ? "This load needs at least " + fmt(need, 3) + " mm." : "Use a " + fmt(d) + " mm shaft (at least " + fmt(need, 3) + " mm)."));
}

json run_key(const CalcInputs& in) {
    struct Row { double over, upto, b, h, shaft, hub; };
    static const Row rows[] = {  // DIN 6885-1 / ISO 773
        {6, 8, 2, 2, 1.2, 1.0}, {8, 10, 3, 3, 1.8, 1.4}, {10, 12, 4, 4, 2.5, 1.8}, {12, 17, 5, 5, 3, 2.3},
        {17, 22, 6, 6, 3.5, 2.8}, {22, 30, 8, 7, 4, 3.3}, {30, 38, 10, 8, 5, 3.3}, {38, 44, 12, 8, 5, 3.3},
        {44, 50, 14, 9, 5.5, 3.8}, {50, 58, 16, 10, 6, 4.3}, {58, 65, 18, 11, 7, 4.4}, {65, 75, 20, 12, 7.5, 4.9},
        {75, 85, 22, 14, 9, 5.4}, {85, 95, 25, 14, 9, 5.4}, {95, 110, 28, 16, 10, 6.4}};
    const double d = positive(in, "shaft_diameter_mm"), T = positive(in, "torque_nm") * 1000, n = in.num("safety_factor");
    const Row* k = nullptr;
    for (const Row& row : rows) if (d > row.over && d <= row.upto) k = &row;
    if (!k) throw MechError("standard keys cover shafts over 6 mm up to 110 mm");
    const CalcMaterial key = in.material("key_material"), hub = in.material("hub_material");
    const double F = 2 * T / d, weakest = std::min(key.yield, hub.yield);
    const double shear = F * n / (k->b * kShear * key.yield), crush = 2 * F * n / (k->h * weakest);
    const double need = std::max(shear, crush);
    double pick = std::ceil(need);
    for (double l : {6, 8, 10, 12, 14, 16, 18, 20, 22, 25, 28, 32, 36, 40, 45, 50, 56, 63, 70, 80, 90, 100, 110, 125, 140, 160})
        if (l >= need) { pick = l; break; }
    const double L = in.num("length_mm", pick);
    if (!(L > 0.0)) throw MechError("length_mm must be above zero");
    CalcReport r;
    r.result_text("key", "Key size", fmt(k->b) + " x " + fmt(k->h) + " x " + fmt(L) + " mm");
    r.result("length_needed_mm", "Smallest key length", need, "mm", "length", crush > shear ? "Set by crushing" : "Set by shear");
    r.result("shaft_slot_mm", "Slot depth in the shaft", k->shaft, "mm", "length");
    r.result("hub_slot_mm", "Slot depth in the hub", k->hub, "mm", "length");
    r.step("Force on the key", "F = 2 T / d", "2 x " + fmt(T) + " / " + fmt(d), F, "N", "Shigley 7-7");
    r.step("Length for shear", "L = F n / (b x 0.577 Sy)", fmt(F) + " x " + fmt(n) + " / (" + fmt(k->b) + " x 0.577 x " + fmt(key.yield) + ")", shear, "mm", "Shigley 7-7");
    r.step("Length for crushing", "L = 2 F n / (h Sy)", "2 x " + fmt(F) + " x " + fmt(n) + " / (" + fmt(k->h) + " x " + fmt(weakest) + ")", crush, "mm", "Shigley 7-7");
    r.check("shear", "Key shear", F / (k->b * L), kShear * key.yield, "MPa", n, "The key being cut along the shaft surface.", "Use a longer key or two keys.");
    r.check("crush", "Key and slot crushing", 2 * F / (k->h * L), weakest, "MPa", n, "The sides of the slot being squashed.", "Use a longer key or a stronger hub.");
    if (L > 1.5 * d) r.warn("A key longer than 1.5 shaft diameters does not share load along its length. Use a larger shaft, two keys or a spline.");
    r.assume("Parallel key with square ends. With rounded ends add one key width to the length.");
    r.advise("A key is a cheap fuse: choose it a little weaker than the shaft and the hub.");
    return r.finish("shaft_key", in, outcome(r, "Use a " + fmt(k->b) + " x " + fmt(k->h) + " x " + fmt(L) + " mm key."));
}

// ---- bearing, gears -----------------------------------------------------------------------------

json run_bearing(const CalcInputs& in) {
    struct Row { const char* id; double bore, od, w, C, C0; };
    static const Row rows[] = {  // typical catalogue ratings, kN
        {"608", 8, 22, 7, 3.45, 1.37}, {"6000", 10, 26, 8, 4.75, 1.96}, {"6200", 10, 30, 9, 5.4, 2.36},
        {"6001", 12, 28, 8, 5.4, 2.36}, {"6201", 12, 32, 10, 7.28, 3.1}, {"6002", 15, 32, 9, 5.85, 2.85},
        {"6202", 15, 35, 11, 8.06, 3.75}, {"6003", 17, 35, 10, 6.37, 3.25}, {"6203", 17, 40, 12, 9.95, 4.75},
        {"6004", 20, 42, 12, 9.95, 5.0}, {"6204", 20, 47, 14, 13.5, 6.55}, {"6005", 25, 47, 12, 11.9, 6.55},
        {"6205", 25, 52, 15, 14.8, 7.8}, {"6006", 30, 55, 13, 13.8, 8.3}, {"6206", 30, 62, 16, 20.3, 11.2},
        {"6207", 35, 72, 17, 27, 15.3}, {"6208", 40, 80, 18, 32.5, 19}, {"6209", 45, 85, 19, 35.1, 21.6},
        {"6210", 50, 90, 20, 37.1, 23.2}};
    const double Fr = at_least_zero(in, "radial_n"), Fa = at_least_zero(in, "axial_n"), hours = positive(in, "life_hours"),
                 rpm = positive(in, "speed_rpm"), shock = in.num("shock_factor"), bore = in.num("bore_mm", 0.0);
    if (Fr + Fa <= 0.0) throw MechError("give a radial or an axial load");
    if (!(shock >= 1.0)) throw MechError("shock_factor must be at least 1");
    const double turns = 60 * rpm * hours / 1e6;
    // Static load of a deep-groove ball bearing: P0 = 0.6 Fr + 0.5 Fa, never less than Fr (ISO 76).
    const double P0 = std::max(Fr, 0.6 * Fr + 0.5 * Fa) * shock;
    const Row* best = nullptr;
    double P = 0, need = 0, bestP = 0;
    json options = json::array();
    for (const Row& row : rows) {
        if (bore > 0.0 && row.bore != bore) continue;
        const double p = deep_groove_load(Fr, Fa, row.C0 * 1000).P * shock, c = p * std::cbrt(turns);
        // Pure axial load a deep-groove bearing takes: half of C0, a quarter in the light 60 series and small bores (SKF).
        const double axial = (row.bore <= 12 || row.id[1] == '0' ? 0.25 : 0.5) * row.C0 * 1000;
        const bool ok = row.C * 1000 >= c && row.C0 * 1000 >= P0 && Fa * shock <= axial;
        if (!best) { P = p; need = c; }
        if (!ok) continue;
        options.push_back({{"bearing", row.id}, {"bore_mm", row.bore}, {"od_mm", row.od}, {"width_mm", row.w},
                           {"C_n", row.C * 1000}, {"life_hours", std::pow(row.C * 1000 / p, 3) * 1e6 / (60 * rpm)}});
        if (!best || row.C < best->C) { best = &row; bestP = p; P = p; need = c; }
    }
    CalcReport r;
    if (P <= 0.0) { P = std::max(Fr, 0.56 * Fr + Fa) * shock; need = P * std::cbrt(turns); }
    r.result("rating_needed_n", "Dynamic rating C needed", need, "N", "force", "Compare with C in the bearing's datasheet");
    r.result("equivalent_load_n", "Equivalent load", P, "N", "force");
    r.result("static_load_n", "Static load", P0, "N", "force", "Must stay under C0, or the balls dent the races");
    r.step("Life in turns", "L = 60 n h / 10⁶", "60 x " + fmt(rpm) + " x " + fmt(hours) + " / 10⁶", turns, "million turns", "Shigley Eq. 11-3");
    r.step("Equivalent load", "P = (X Fr + Y Fa) x shock", "Fr = " + fmt(Fr) + ", Fa = " + fmt(Fa) + ", shock " + fmt(shock), P, "N", "Shigley Eq. 11-12");
    r.step("Rating needed", "C = P L^(1/3)", fmt(P) + " x " + fmt(turns) + "^(1/3)", need, "N", "Shigley Eq. 11-3");
    r.step("Static load", "P0 = max(Fr, 0.6 Fr + 0.5 Fa) x shock", "Fr = " + fmt(Fr) + ", Fa = " + fmt(Fa) + ", shock " + fmt(shock), P0, "N", "ISO 76");
    r.data["options"] = options;
    r.assume("Ratings here are typical catalogue values for deep-groove ball bearings. Confirm C and C0 in the datasheet of the bearing you buy.");
    r.assume("Life is the 90 % life: one bearing in ten may fail sooner. It assumes clean grease and good alignment.");
    r.assume("The speed limit and the least load that keeps the balls rolling (about 1 % of C) are not checked. See the datasheet.");
    if (!best) {
        r.warn(bore > 0.0 ? "No listed bearing with this bore lasts that long and carries the static and axial load. Use a larger bore, a roller bearing or two bearings."
                          : "No bearing up to a 50 mm bore lasts that long and carries the static and axial load. Use a roller bearing with C and C0 above the ratings needed.");
        return r.finish("bearing_select", in, "Look for a bearing with a dynamic rating C of at least " + fmt(need / 1000, 3) +
                        " kN and a static rating C0 of at least " + fmt(P0 / 1000, 3) + " kN.");
    }
    const double life = std::pow(best->C * 1000 / bestP, 3) * 1e6 / (60 * rpm);
    r.result_text("bearing", "Smallest that lasts", std::string(best->id) + " (" + fmt(best->bore) + " x " + fmt(best->od) + " x " + fmt(best->w) + " mm)");
    r.result("life_hours", "Its expected life", life, "h", "time");
    r.check("life", "Bearing life", hours, life, "h", 1.0, "Running hours that 90 % of bearings reach.", "Use a larger bearing.");
    r.check("static", "Balls denting the races", P0, best->C0 * 1000, "N", 1.0, "Too much load at standstill or in a shock leaves dents that make the bearing rough and noisy.", "Use a bearing with a larger static rating C0.");
    if (P > 0.5 * best->C * 1000) r.warn("The load is over half the dynamic rating, where the life formula is no longer reliable.");
    return r.finish("bearing_select", in, "Use a " + std::string(best->id) + " bearing: about " + fmt(life, 3) + " hours of life where " + fmt(hours, 3) + " are wanted.");
}

double lewis(int n) {  // form factor Y, 20° full depth (Shigley Table 14-2)
    static const std::pair<int, double> t[] = {
        {12, .245}, {13, .261}, {14, .277}, {15, .290}, {16, .296}, {17, .303}, {18, .309}, {19, .314}, {20, .322},
        {21, .328}, {22, .331}, {24, .337}, {26, .346}, {28, .353}, {30, .359}, {34, .371}, {38, .384}, {43, .397},
        {50, .409}, {60, .422}, {75, .435}, {100, .447}, {150, .460}, {300, .472}, {400, .480}};
    if (n < 12) throw MechError("gears under 12 teeth are not covered; use at least 12, better 17 or more");
    for (std::size_t i = 1; i < std::size(t); ++i)
        if (n <= t[i].first)
            return t[i - 1].second + (t[i].second - t[i - 1].second) * (n - t[i - 1].first) / static_cast<double>(t[i].first - t[i - 1].first);
    return .480;
}

// Bending strength of a steel tooth loaded once per turn, for endless turns, already divided by the
// notch effect of its root so it compares with the Lewis stress (Shigley Ex. 14-2).
double tooth_endurance(const CalcMaterial& steel, int teeth, double module, double width, CalcReport& r, const char* title) {
    const double Y = lewis(teeth), l = 2.25 * module, t = std::sqrt(4 * l * 1.5 * Y * module);
    double ka = 1, kb = 1;
    const double Se = endurance(steel.ultimate, 0.808 * std::sqrt(width * t), "machined", "50", &ka, &kb, nullptr);
    // A tooth bends one way only: with the Gerber line that allows 1.66 times the reversed stress.
    const double base = std::min(700.0, 0.5 * steel.ultimate), q = base / steel.ultimate;
    const double kf = (std::sqrt(1 + 4 * q * q) - 1) / (q * q);
    // Notch factor of a 20° tooth (Shigley Eq. 14-9), root radius from a 0.3 module cutter tip as in AGMA 908.
    const double tip = 0.3 * module, deep = 1.25 * module - tip, root = tip + deep * deep / (teeth * module / 2 + deep);
    const double Kf = 0.18 + std::pow(t / root, 0.156) * std::pow(t / l, 0.45);
    r.step(title, "S = ka kb kf (0.5 Sut) / Kf", fmt(ka) + " x " + fmt(kb) + " x " + fmt(kf) + " x " + fmt(base) + " / " + fmt(Kf),
           Se * kf / Kf, "MPa", "Shigley Ex. 14-2, Eq. 14-9");
    return Se * kf / Kf;
}

json run_gears(const CalcInputs& in) {
    const double m = positive(in, "module_mm"), b = positive(in, "face_width_mm"), rpm = positive(in, "speed_rpm"), sf = in.num("safety_factor");
    const int z1 = in.integer("pinion_teeth"), z2 = in.integer("gear_teeth");
    if (z2 < z1) throw MechError("the pinion is the smaller gear: pinion_teeth must not be more than gear_teeth");
    double T = at_least_zero(in, "torque_nm") * 1000;
    if (in.num("power_kw") > 0.0) T = in.num("power_kw") * 1e6 * 60 / (2 * kPi * rpm);
    if (!(T > 0.0)) throw MechError("give the pinion torque, or the power");
    const CalcMaterial a = in.material("pinion_material"), g = in.material("gear_material");
    const double d1 = m * z1, d2 = m * z2, Wt = 2 * T / d1, v = kPi * d1 * rpm / 60000, Kv = (6.1 + v) / 6.1;
    const double s1 = Kv * Wt / (b * m * lewis(z1)), s2 = Kv * Wt / (b * m * lewis(z2));
    const double phi = 20 * kPi / 180, ratio = static_cast<double>(z2) / z1;
    const double I = std::cos(phi) * std::sin(phi) / 2 * ratio / (ratio + 1);
    const double Cp = std::sqrt(1 / (kPi * ((1 - a.nu * a.nu) / a.E + (1 - g.nu * g.nu) / g.E)));
    const double contact = Cp * std::sqrt(Kv * Wt / (d1 * b * I));
    // Lowest contact strength of the pair for through-hardened grade 1 steel, 2.22 HB + 200 MPa (AGMA 2001
    // as in Shigley Fig. 14-5), with HB = Sut / 3.4. Good for 10 million turns at 99 % reliability.
    const bool steel = a.E > 150000 && g.E > 150000;
    const double pitting = 2.22 * std::min(a.ultimate, g.ultimate) / 3.4 + 200;
    const SpurMesh mesh = spur_mesh(z1, z2);
    const bool clash = z1 < mesh.min_pinion_teeth;
    const std::string fewest = fmt(std::ceil(mesh.min_pinion_teeth));
    CalcReport r;
    r.result("ratio", "Speed ratio", ratio, ": 1", "");
    r.result("centre_distance_mm", "Centre distance", (d1 + d2) / 2, "mm", "length");
    r.result("pinion_pitch_diameter_mm", "Pinion pitch diameter", d1, "mm", "length", "Outside " + fmt(d1 + 2 * m) + " mm");
    r.result("gear_pitch_diameter_mm", "Gear pitch diameter", d2, "mm", "length", "Outside " + fmt(d2 + 2 * m) + " mm");
    r.result("output_speed_rpm", "Output speed", rpm / ratio, "rpm", "speed");
    r.result("output_torque_nm", "Output torque", T * ratio / 1000, "N·m", "torque", "Before losses of about 2 %");
    r.result("tooth_force_n", "Force along the tooth path", Wt, "N", "force");
    r.result("separating_force_n", "Force pushing the shafts apart", Wt * std::tan(phi), "N", "force");
    r.result("contact_stress_mpa", "Tooth surface pressure", contact, "MPa", "stress");
    r.result("contact_ratio", "Contact ratio", mesh.contact_ratio, "", "", "Tooth pairs touching at once, on average. 1.2 or more is wanted");
    r.result("fewest_pinion_teeth", "Fewest small gear teeth", std::ceil(mesh.min_pinion_teeth), "", "", "Fewer at this ratio and the teeth dig into each other");
    r.step("Tooth force", "Wt = 2 T / d", "2 x " + fmt(T) + " / " + fmt(d1), Wt, "N", "Shigley Eq. 13-35");
    r.step("Speed effect", "Kv = (6.1 + V) / 6.1", "V = " + fmt(v) + " m/s", Kv, "", "Shigley Eq. 14-6b");
    r.step("Tooth bending, pinion", "σ = Kv Wt / (b m Y)", "Y = " + fmt(lewis(z1)), s1, "MPa", "Shigley Eq. 14-8");
    r.step("Tooth bending, gear", "σ = Kv Wt / (b m Y)", "Y = " + fmt(lewis(z2)), s2, "MPa", "Shigley Eq. 14-8");
    r.step("Surface pressure", "σc = Cp √(Kv Wt / (d b I))", "Cp = " + fmt(Cp) + ", I = " + fmt(I), contact, "MPa", "Shigley Eq. 14-16");
    r.step("Contact ratio", "mp = (√(ra1² - rb1²) + √(ra2² - rb2²) - C sin φ) / (π m cos φ)", std::to_string(z1) + " and " + std::to_string(z2) + " teeth, 20°", mesh.contact_ratio, "", "Shigley 13-6");
    r.step("Fewest pinion teeth", "z = 2 (R + √(R² + (1 + 2R) sin² φ)) / ((1 + 2R) sin² φ)", "R = " + fmt(ratio), mesh.min_pinion_teeth, "", "Shigley Eq. 13-11");
    // Only when it fails: in a sound pair this count is no strength margin and must not read as the tightest one.
    if (clash) r.check("interference", "Teeth digging into each other", mesh.min_pinion_teeth, z1, "teeth", 1.0, "Below this count the tips of the large gear cut into the roots of the small one.", "Use at least " + fewest + " teeth on the small gear at this ratio, or profile-shifted teeth.");
    if (a.E > 150000) r.check("pinion_fatigue", "Pinion tooth breaking after many turns", s1, tooth_endurance(a, z1, m, b, r, "Endurance strength, pinion"), "MPa", sf, "Each turn bends the tooth once, until a crack at its root breaks it off.", "Use a larger module, a wider gear or a stronger steel.");
    if (g.E > 150000) r.check("gear_fatigue", "Gear tooth breaking after many turns", s2, tooth_endurance(g, z2, m, b, r, "Endurance strength, gear"), "MPa", sf, "Each turn bends the tooth once, until a crack at its root breaks it off.", "Use a larger module, a wider gear or a stronger steel.");
    r.check("pinion_bending", "Pinion tooth bent by one load", s1, a.yield, "MPa", sf, "The load itself bends the tooth for good. This compares with yield strength, not with fatigue.", "Use a larger module, a wider gear or a stronger material.");
    r.check("gear_bending", "Gear tooth bent by one load", s2, g.yield, "MPa", sf, "The load itself bends the tooth for good. This compares with yield strength, not with fatigue.", "Use a larger module, a wider gear or a stronger material.");
    if (steel)
        r.check("wear", "Tooth surfaces pitting", contact, pitting, "MPa", 1.0, "Small craters that spread over the teeth after many turns.", "Harden the teeth, or use a larger module, a wider gear or a harder steel.", true);
    else
        r.warn("Surface wear is checked only when both gears are steel, and tooth fatigue only for a steel gear. They often decide the life of a gear pair. Compare the surface pressure and the tooth bending with the maker's limits.");
    if (z1 < 17 && !clash) r.warn("Under 17 teeth, standard 20° teeth cut with a hob or rack are undercut and weaker than shown. Use 17 or more, or profile-shifted teeth.");
    if (b < 8 * m || b > 16 * m) r.warn("The face width is usually 8 to 16 modules (" + fmt(8 * m) + " to " + fmt(16 * m) + " mm here).");
    if (v > 10) r.warn("At " + fmt(v, 3) + " m/s these need precision-ground or helical gears.");
    if (z1 > 1 && z2 % z1 == 0) r.advise("The same teeth always meet. One tooth more or less on the gear spreads the wear.");
    r.assume("First-pass Lewis check with 20° full-depth teeth cut to ordinary accuracy, one tooth pair carrying the load.");
    if (steel) r.assume("Pitting is judged for unhardened teeth, with hardness estimated from the steel's tensile strength. Case-hardened teeth carry about twice the surface pressure.");
    if (a.E > 150000 || g.E > 150000) r.assume("Tooth fatigue is for machined steel teeth at average strength (half would survive exactly this limit), bent one way only. Teeth of an idler gear, or of a drive that reverses, stand about 1.7 times less.");
    r.assume("Not checked: scuffing (surfaces welding and tearing at high speed or load) and the oil film. Helical gears are not covered.");
    r.assume("Uneven contact along the tooth, overload and tooth size effects are not included; they often raise the load by a third or more. Follow up with gear_check (AGMA).");
    if (clash)
        return r.finish("gear_pair", in, "These standard teeth dig into each other: the small gear needs at least " + fewest +
                                             " teeth at this ratio, or profile-shifted teeth. Fix that first; the strength figures do not hold for this pair.");
    return r.finish("gear_pair", in, outcome(r, "Centre distance " + fmt((d1 + d2) / 2) + " mm, output " + fmt(rpm / ratio, 3) + " rpm at " + fmt(T * ratio / 1000, 3) + " N·m." +
                                                (steel ? "" : " Surface wear is not checked, nor tooth fatigue of a gear that is not steel.")));
}

// ---- spring -------------------------------------------------------------------------------------

// Lowest tensile strength of type 302 class 1 spring wire (ASTM A313/A313M-03 Table 5, SI values).
// No single A/d^m fits it: strength falls much faster in wire over about 2.5 mm.
double stainless_302_strength(double d) {
    static const std::pair<double, double> t[] = {  // up to this diameter in mm, MPa
        {.23, 2240}, {.25, 2205}, {.28, 2190}, {.30, 2180}, {.33, 2165}, {.36, 2150}, {.38, 2135}, {.41, 2125},
        {.43, 2110}, {.46, 2095}, {.51, 2070}, {.56, 2040}, {.61, 2015}, {.66, 2005}, {.71, 1995}, {.79, 1965},
        {.86, 1945}, {.94, 1930}, {1.04, 1895}, {1.14, 1875}, {1.27, 1840}, {1.37, 1825}, {1.47, 1800},
        {1.60, 1780}, {1.78, 1735}, {1.90, 1725}, {2.03, 1695}, {2.21, 1670}, {2.41, 1640}, {2.67, 1600},
        {2.92, 1565}, {3.17, 1530}, {3.43, 1495}, {3.76, 1450}, {4.11, 1415}, {4.50, 1365}, {4.88, 1335},
        {5.26, 1295}, {5.72, 1255}, {6.35, 1205}, {7.06, 1160}, {7.77, 1110}, {8.41, 1070}, {9.19, 1035},
        {10.0, 1000}, {11.12, 965}, {12.70, 930}};
    for (const auto& row : t)
        if (d <= row.first + 1e-9) return row.second;
    return 895;
}

json run_spring(const CalcInputs& in) {
    // Shigley Tables 10-4, 10-5, 10-6 (before set removed); lo and hi are the wire sizes the strength was fitted to.
    struct Wire { const char* id; double A, m, G, allow, lo, hi; };
    static const Wire wires[] = {{"music", 2211, .145, 80000, .45, .10, 6.5}, {"hard_drawn", 1783, .190, 79000, .45, .7, 12.7},
                                 {"oil_tempered", 1855, .187, 77200, .50, .5, 12.7}, {"chrome_silicon", 1974, .108, 77200, .50, 1.6, 9.5},
                                 {"stainless_302", 0, 0, 69000, .35, .1, 12.7}};
    const std::string id = in.text("wire");
    const Wire& w = *std::find_if(std::begin(wires), std::end(wires), [&](const Wire& k) { return id == k.id; });
    const double d = positive(in, "wire_diameter_mm"), od = positive(in, "outside_diameter_mm"), F = positive(in, "force_n");
    const double D = od - d, C = D / d;
    if (!(D > d)) throw MechError("the coil is too small for this wire");
    double Na = in.num("active_coils", 0.0);
    if (in.has("deflection_mm")) Na = std::pow(d, 4) * w.G * positive(in, "deflection_mm") / (8 * D * D * D * F);
    if (!(Na > 0.0)) throw MechError("give active_coils, or the deflection wanted at the load");
    const double k = std::pow(d, 4) * w.G / (8 * D * D * D * Na), y = F / k;
    const double solid = d * (Na + 2), free_len = in.num("free_length_mm", solid + 1.15 * y);
    if (!(free_len > solid)) throw MechError("free_length_mm is shorter than the coils pressed solid (" + fmt(solid) + " mm)");
    const double KB = (4 * C + 2) / (4 * C - 3), tau = KB * 8 * F * D / (kPi * d * d * d);
    const double Sut = w.A > 0 ? w.A / std::pow(d, w.m) : stainless_302_strength(d), Ssy = w.allow * Sut, Fs = k * (free_len - solid);
    CalcReport r;
    r.result("rate_n_per_mm", "Spring rate", k, "N/mm", "");
    r.result("deflection_mm", "Movement at the load", y, "mm", "length");
    r.result("active_coils", "Active coils", Na, "", "", "Plus 2 closed end coils");
    r.result("free_length_mm", "Free length", free_len, "mm", "length");
    r.result("solid_length_mm", "Length fully squashed", solid, "mm", "length");
    r.result("spring_index", "Spring index D/d", C, "", "", "4 to 12 can be made");
    r.step("Spring rate", "k = d⁴ G / (8 D³ Na)", "d = " + fmt(d) + ", D = " + fmt(D) + ", Na = " + fmt(Na), k, "N/mm", "Shigley Eq. 10-9");
    r.step("Wire stress", "τ = KB 8 F D / (π d³)", "KB = " + fmt(KB), tau, "MPa", "Shigley Eq. 10-7");
    if (w.A > 0) r.step("Wire strength", "Sut = A / d^m", fmt(w.A) + " / " + fmt(d) + "^" + fmt(w.m), Sut, "MPa", "Shigley Eq. 10-14");
    else r.step("Wire strength", "Sut = least strength for this diameter", "d = " + fmt(d) + " mm, coiled wire", Sut, "MPa", "ASTM A313/A313M-03 Table 5");
    const double sf = in.num("safety_factor");
    r.check("stress", "Wire stress at the load", tau, Ssy, "MPa", sf, "Past this the spring takes a set and gets shorter.", "Use thicker wire or a smaller coil.");
    r.check("solid", "Wire stress fully squashed", KB * 8 * Fs * D / (kPi * d * d * d), Ssy, "MPa", 1.0, "Springs get pressed solid by accident; they should survive it.", "Shorten the free length or add coils.", true);
    r.check("travel", "Travel before coils touch", y, free_len - solid, "mm", 1.15, "Coils should not clash at the working load.", "Make the spring longer.");
    r.check("buckling", "Bowing sideways", free_len, 5.26 * D, "mm", 1.0, "Long thin springs bow out unless guided.", "Put it over a rod or in a bore, or use a larger coil.", true);
    if (C < 4 || C > 12) r.warn("A spring index of " + fmt(C, 3) + " is hard to wind. Aim for 4 to 12.");
    if (d < w.lo || d > w.hi) r.warn("Strength data for this wire covers " + fmt(w.lo) + " to " + fmt(w.hi) + " mm. At " + fmt(d) + " mm it is a guess.");
    if (Na < 3 || Na > 15) r.warn("Aim for 3 to 15 active coils.");
    r.assume("Round wire, closed and ground ends, flat plates at both ends, steady load. For a load that repeats many times, fatigue is not checked.");
    return r.finish("compression_spring", in, outcome(r, "Rate " + fmt(k, 3) + " N/mm; it moves " + fmt(y, 3) + " mm at " + fmt(F, 3) + " N."));
}

// ---- press fit, fatigue, stress, power screw --------------------------------------------------

json run_press(const CalcInputs& in) {
    const double d = positive(in, "shaft_diameter_mm"), bore = at_least_zero(in, "shaft_bore_mm"), od = positive(in, "hub_diameter_mm"),
                 L = positive(in, "length_mm"), delta = positive(in, "interference_mm"), mu = positive(in, "friction");
    if (!(bore < d && d < od)) throw MechError("sizes must increase: shaft bore, shaft diameter, hub outside diameter");
    const CalcMaterial hub = in.material("hub_material"), sh = in.material("shaft_material");
    const double fo = (od * od + d * d) / (od * od - d * d), fi = (d * d + bore * bore) / (d * d - bore * bore);
    const double p = delta / (d * ((fo + hub.nu) / hub.E + (fi - sh.nu) / sh.E));  // Shigley Eq. 3-56
    const double axial = mu * p * kPi * d * L, torque = axial * d / 2;
    const double hub_vm = p * std::sqrt(fo * fo + fo + 1), shaft_vm = bore > 0 ? p * 2 * d * d / (d * d - bore * bore) : p;
    CalcReport r;
    r.result("pressure_mpa", "Pressure at the fit", p, "MPa", "stress");
    r.result("torque_nm", "Torque before it slips", torque / 1000, "N·m", "torque");
    r.result("press_force_n", "Force to press together", axial, "N", "force");
    if (hub.alpha > 0) r.result("heating_c", "Or heat the hub by", (delta + 0.001 * d) / (hub.alpha * d), "°C", "temp_delta", "Leaves 1 µm per mm of clearance to slide on");
    r.step("Pressure at the fit", "p = δ / (d [(fo + νo)/Eo + (fi - νi)/Ei])", "fo = " + fmt(fo) + ", fi = " + fmt(fi), p, "MPa", "Shigley Eq. 3-56");
    r.step("Slip torque", "T = μ p π d² L / 2", fmt(mu) + " x " + fmt(p) + " x π x " + fmt(d) + "² x " + fmt(L) + " / 2", torque / 1000, "N·m", "Shigley Eq. 7-49");
    r.step("Stress at the hub bore", "σ' = p √(fo² + fo + 1)", "fo = " + fmt(fo), hub_vm, "MPa", "Shigley 3-14, von Mises");
    const double sf = in.num("safety_factor");
    r.check("hub", "Hub splitting", hub_vm, hub.yield, "MPa", sf, "The hub is stretched like a hose under pressure.", "Use less interference or a thicker hub.");
    r.check("shaft", "Shaft crushing", shaft_vm, sh.yield, "MPa", sf, "Matters for hollow shafts.", "Use less interference or a solid shaft.");
    if (in.has("torque_needed_nm")) r.check("slip", "Slipping", in.num("torque_needed_nm"), torque / 1000, "N·m", sf, "Torque the fit must carry.", "Use more interference, a longer hub, or a key.");
    r.assume("Use the interference left after tolerances: check the hub at the largest and slipping at the smallest.");
    r.assume("Pressing smooths the surfaces and loses a few micrometres of grip, which matters on small shafts. That loss, heat, fast spinning and shocks are not included. Friction varies widely, so test a joint that must not slip.");
    if (delta > 0.003 * d) r.warn("This interference is over 3 µm per mm of diameter, which is unusually heavy.");
    return r.finish("press_fit", in, outcome(r, "It holds " + fmt(torque / 1000, 3) + " N·m and needs " + fmt(axial / 1000, 3) + " kN to press on."));
}

json run_fatigue(const CalcInputs& in) {
    double hi = in.num("max_stress_mpa"), lo = in.num("min_stress_mpa");
    if (hi < lo) std::swap(hi, lo);
    const double Kf = positive(in, "kf"), sm = (hi + lo) / 2, sa = Kf * (hi - lo) / 2, n = in.num("safety_factor");
    if (!(sa > 0.0)) throw MechError("the stress does not change, so there is no fatigue; check strength instead");
    const CalcMaterial m = in.material("material");
    const bool steel = m.E > 150000;
    // Pull and push stresses the whole section, so there is no size effect but a lower limit (Shigley 6-9).
    const bool axial = in.text("loading") == "axial";
    double ka = 1, kb = 1, ke = 1, Se = 0;
    CalcReport r;
    if (steel) {
        Se = endurance(m.ultimate, positive(in, "size_mm"), in.text("finish"), in.text("reliability"), &ka, &kb, &ke);
        if (axial) Se *= 0.85 / kb, kb = 1;
        r.step("Endurance limit of this part", "Se = ka kb kc ke x 0.5 Sut", fmt(ka) + " x " + fmt(kb) + " x " + (axial ? "0.85" : "1") + " x " + fmt(ke) + " x " + fmt(std::min(700.0, 0.5 * m.ultimate)), Se, "MPa", "Shigley Eq. 6-18");
    } else if (m.key.find("alumin") != std::string::npos) {
        Se = 0.4 * std::min(m.ultimate, 330.0) * 0.8 * 0.85 * (in.text("reliability") == "50" ? 1.0 : 0.814);
        if (axial) Se *= 0.85;
        r.step("Strength at 5 x 10⁸ cycles", "Sf = 0.4 Sut x finish x size x reliability", "0.4 x " + fmt(std::min(m.ultimate, 330.0)) + " x 0.8 x 0.85", Se, "MPa", "Norton, Machine Design, 6.5");
        r.warn("Aluminum has no endurance limit: it always fails in the end. This is the strength at 500 million cycles.");
    } else {
        throw MechError("fatigue strength is only known here for steels and aluminum alloys");
    }
    const double mean = std::max(sm, 0.0);  // compression does not open cracks; no credit taken
    const double nf = 1 / (sa / Se + mean / m.ultimate), ny = m.yield / std::max(std::abs(sm) + sa, 1e-9);
    r.result("fatigue_factor", "Fatigue safety factor", nf, "", "");
    r.result("alternating_mpa", "Stress swing, each way", sa, "MPa", "stress");
    r.result("mean_mpa", "Average stress", sm, "MPa", "stress");
    r.step("Stress swing and average", "σa = Kf (max - min)/2, σm = (max + min)/2", "σm = " + fmt(sm) + " MPa", sa, "MPa", "Shigley Eq. 6-36");
    r.step("Fatigue safety factor", "1/n = σa/Se + σm/Sut", fmt(sa) + " / " + fmt(Se) + " + " + fmt(mean) + " / " + fmt(m.ultimate), nf, "", "Shigley Eq. 6-46 (Goodman)");
    if (nf < 1 && steel && mean < m.ultimate) {
        // Basquin line from f Sut at 10^3 to Se at 10^6, f = 0.85 (Shigley Eq. 6-14, 6-15).
        const double rev = sa / (1 - mean / m.ultimate), f = 0.85 * m.ultimate, a = f * f / Se, b = -std::log10(f / Se) / 3;
        const double N = rev >= f ? 0.0 : std::pow(rev / a, 1 / b);
        if (N >= 1000) r.result("life_cycles", "Expected life", N, "cycles", "");
        else r.warn("Expected to break within about a thousand cycles.");
    }
    r.check("fatigue", "Cracking from repeated load", 1.0, nf, "", n, "Parts crack under repeated stress well below their strength.", "Use a larger fillet radius, a smoother finish, or more section.");
    r.check("yield", "Yielding at the peak", 1.0, ny, "", n, "Permanent bend on the worst cycle.", "Use more section or a stronger material.");
    r.assume("Enter the stress without the notch, and put the notch in Kf. If the stress comes from FEA at the notch, use Kf = 1.");
    r.assume("No corrosion, welds or plating. Each of these can halve the fatigue strength.");
    return r.finish("fatigue", in, outcome(r, nf < 1 ? "It will crack eventually at this load."
                                         : steel  ? "It should run forever at this load."
                                                  : "It should last 500 million cycles at this load, not forever."));
}

json run_stress(const CalcInputs& in) {
    const double x = in.num("sx_mpa"), y = in.num("sy_mpa"), t = in.num("txy_mpa");
    const CalcMaterial m = in.material("material");
    const double c = (x + y) / 2, R = std::hypot((x - y) / 2, t), p1 = c + R, p2 = c - R;
    const double vm = std::sqrt(x * x - x * y + y * y + 3 * t * t), tmax = (std::max(p1, 0.0) - std::min(p2, 0.0)) / 2;
    CalcReport r;
    r.result("von_mises_mpa", "Von Mises stress", vm, "MPa", "stress");
    r.result("principal_1_mpa", "Largest principal stress", p1, "MPa", "stress");
    r.result("principal_2_mpa", "Smallest principal stress", p2, "MPa", "stress");
    r.result("max_shear_mpa", "Largest shear stress", tmax, "MPa", "stress");
    r.step("Principal stresses", "σ1,2 = (σx+σy)/2 ± √(((σx-σy)/2)² + τ²)", fmt(c) + " ± " + fmt(R), p1, "MPa", "Shigley Eq. 3-13");
    r.step("Von Mises stress", "σ' = √(σx² - σxσy + σy² + 3τ²)", "", vm, "MPa", "Shigley Eq. 5-15");
    const double sf = in.num("safety_factor");
    if (m.key.find("cast_iron") != std::string::npos)
        r.check("brittle", "Cracking (brittle)", std::max(p1, 0.0), m.ultimate, "MPa", sf, "Brittle metals break at the largest pull, with no bending first.", "Lower the stress or use a ductile metal.");
    else
        r.check("yield", "Yielding", vm, m.yield, "MPa", sf, "One number for combined pull, push and shear, compared with the yield strength.", "Use more section or a stronger material.");
    r.assume("Stress on a free surface, so nothing acts through the thickness.");
    return r.finish("combined_stress", in, outcome(r, "Von Mises stress is " + fmt(vm, 3) + " MPa."));
}

json run_screw(const CalcInputs& in) {
    const double F = positive(in, "force_n"), d = positive(in, "diameter_mm"), p = positive(in, "pitch_mm"), mu = positive(in, "friction");
    const int starts = in.integer("starts");
    if (starts < 1 || starts > 20) throw MechError("starts must be 1 to 20");
    if (p >= d) throw MechError("the pitch must be smaller than the diameter");
    const bool ball = in.text("thread") == "ball";
    const double lead = p * starts, dm = d - p / 2, sec = in.text("thread") == "square" || ball ? 1 : 1 / std::cos((in.text("thread") == "acme" ? 14.5 : 15.0) * kPi / 180);
    const double f = ball ? 0.005 : mu, collar = in.num("collar_friction") * at_least_zero(in, "collar_diameter_mm") * F / 2;
    if (kPi * dm <= f * lead * sec) throw MechError("this screw cannot turn: the friction is too high for its lead");
    const double raise = F * dm / 2 * (lead + kPi * f * dm * sec) / (kPi * dm - f * lead * sec) + collar;
    const double lower_t = F * dm / 2 * (kPi * f * dm * sec - lead) / (kPi * dm + f * lead * sec) + collar;
    const double eff = F * lead / (2 * kPi * raise), root = d - p;
    const CalcMaterial m = in.material("material");
    const double sig = 4 * F / (kPi * root * root), tau = 16 * raise / (kPi * root * root * root), vm = std::sqrt(sig * sig + 3 * tau * tau);
    const double nut = in.num("nut_length_mm", 2 * d), press = F / (kPi * dm * p / 2 * nut / p);
    if (!(nut > 0.0)) throw MechError("nut_length_mm must be above zero");
    CalcReport r;
    r.result("raise_torque_nm", "Torque to move the load", raise / 1000, "N·m", "torque");
    r.result("lower_torque_nm", "Torque to move it back", lower_t / 1000, "N·m", "torque", lower_t > 0 ? "It stays put by itself" : "It runs back by itself");
    r.result("efficiency_percent", "Efficiency", 100 * eff, "%", "");
    r.result("travel_per_turn_mm", "Travel per turn", lead, "mm", "length");
    if (in.has("travel_speed_mm_s")) {
        const double n = positive(in, "travel_speed_mm_s") / lead * 60;
        r.result("screw_speed_rpm", "Screw speed", n, "rpm", "speed");
        r.result("power_kw", "Motor power", raise / 1000 * n * 2 * kPi / 60 / 1000, "kW", "power");
    }
    r.step("Torque to raise", "TR = F dm/2 (l + π f dm secα)/(π dm - f l secα) + Tc", "dm = " + fmt(dm) + ", l = " + fmt(lead) + ", f = " + fmt(f), raise / 1000, "N·m", "Shigley Eq. 8-5, 8-6");
    r.step("Efficiency", "e = F l / (2π TR)", fmt(F) + " x " + fmt(lead) + " / (2π x " + fmt(raise) + ")", 100 * eff, "%", "Shigley Eq. 8-4");
    r.step("Stress in the screw core", "σ' = √(σ² + 3τ²)", "σ = " + fmt(sig) + ", τ = " + fmt(tau), vm, "MPa", "Shigley 8-2");
    r.check("core", "Screw strength", vm, m.yield, "MPa", in.num("safety_factor"), "Push or pull plus twist in the core of the screw.", "Use a larger screw.");
    if (!ball) r.check("nut_wear", "Nut thread pressure", press, 10.0, "MPa", 1.0, "About 10 MPa is the limit for a bronze nut on steel moving slowly; plastic nuts allow about half.", "Use a longer nut or a larger screw.", true);
    r.assume("Check a long screw in compression with the Column calculator, using its core diameter of " + fmt(root) + " mm.");
    if (lower_t <= 0) r.warn("The load can push this screw back. Add a brake, or use a finer lead.");
    else if (lower_t < 0.25 * raise) r.warn("It only just holds itself; vibration can make it creep. Add a brake where a drop would hurt someone.");
    return r.finish("power_screw", in, outcome(r, "It takes " + fmt(raise / 1000, 3) + " N·m to move the load at " + fmt(100 * eff, 3) + " % efficiency."));
}

json run_safety(const CalcInputs& in) {
    // Largest of three uncertainty ratings, not their product (Norton, Machine Design, Table 1-3).
    const auto rate = [&](const char* k) {
        const std::string v = in.text(k);
        return v == "tested" ? 1.3 : v == "good" ? 2.0 : v == "fair" ? 3.0 : 5.0;
    };
    const double a = rate("material_data"), b = rate("load_data"), c = rate("model");
    double n = std::max({a, b, c});
    if (in.flag("brittle")) n *= 2;
    const bool people = in.flag("people_at_risk");
    if (people) n = std::max(n, 3.0);
    CalcReport r;
    r.result("safety_factor", "Safety factor to use", n, "", "", in.flag("brittle") ? "Against breaking strength" : "Against yield strength");
    r.step("Largest uncertainty", "n = max(F1, F2, F3)", fmt(a) + ", " + fmt(b) + ", " + fmt(c), std::max({a, b, c}), "", "Norton Table 1-3");
    if (in.flag("brittle")) r.step("Brittle material", "n = 2 n", "no bending before it breaks", n, "", "Norton 1.7");
    if (people) r.warn("Someone could be hurt if this fails. Lifting gear, vehicles, pressure vessels and buildings have legal codes with their own factors (5 or more for lifting). Follow the code and have an engineer check it.");
    r.advise("A larger safety factor covers unknown loads, not a wrong model. Finding out the real load is usually cheaper than more metal.");
    return r.finish("safety_factor", in, "Use a safety factor of " + fmt(n) + ".");
}

}  // namespace

std::vector<CalcDef> machine_element_calcs() {
    std::vector<CalcField> beam = {
        choice_field("support", "How it is held", "cantilever_end",
                     {{"cantilever_end", "Fixed at one end, load at the tip"}, {"cantilever_spread", "Fixed at one end, load spread"},
                      {"supported_middle", "Resting on both ends, load in the middle"}, {"supported_spread", "Resting on both ends, load spread"},
                      {"fixed_middle", "Fixed at both ends, load in the middle"}, {"fixed_spread", "Fixed at both ends, load spread"}},
                     "Pick the picture closest to yours."),
        number_field("force_n", "Total load", "force", json(), "For a spread load, the whole load.", true),
        number_field("length_mm", "Length", "length", json(), "Free length, or distance between supports.", true)};
    std::vector<CalcField> column = {
        number_field("force_n", "Push on the end", "force", json(), "Compression along the length.", true),
        number_field("length_mm", "Length", "length", json(), "Unbraced length.", true),
        choice_field("ends", "Ends", "pinned", {{"pinned", "Both ends can pivot"}, {"one_fixed", "One fixed, one pivots"}, {"fixed", "Both fixed"}, {"free", "One fixed, other free (flagpole)"}}, "How the ends are held.")};
    for (const CalcField& f : section_fields()) { beam.push_back(f); column.push_back(f); }
    for (auto* v : {&beam, &column}) v->push_back(material_field("material", "Material", "steel_a36", "What it is made of."));
    beam.push_back(number_field("max_deflection_mm", "Deflection allowed", "length", json(), "Empty: no limit."));
    beam.push_back(safety_field(1.5));
    column.push_back(safety_field(3.0));

    const CalcField torque = number_field("torque_nm", "Torque", "torque", 0.0, "Or give the power and speed.");
    const CalcField power = number_field("power_kw", "Power", "power", 0.0, "Replaces the torque when above zero.");
    return {
        {"beam", "Beam strength and bend", "Structure", "Stress and deflection of a loaded bar.",
         "A bar, arm, shelf or bracket carries a load sideways.", beam, run_beam},
        {"column", "Column buckling", "Structure", "The push at which a strut suddenly bows out.",
         "A long part is pushed end to end: legs, struts, push rods, lead screws.", column, run_column},
        {"fillet_weld", "Fillet weld size", "Joints", "Weld leg size and length for a load.",
         "Two steel parts are joined with a corner weld.",
         {choice_field("pattern", "Welded where", "two_sides", {{"one_side", "One straight weld"}, {"two_sides", "Both sides (depth runs)"}, {"top_bottom", "Top and bottom (width runs)"}, {"all_around", "All around a rectangle"}, {"circle", "Around a round part"}}, "Which edges are welded."),
          number_field("depth_mm", "Depth or diameter", "length", 50.0, "Weld run in the direction of the sideways load; the diameter for a round part."),
          number_field("width_mm", "Width", "length", 50.0, "Across the load."),
          number_field("leg_mm", "Weld leg", "length", 5.0, "Side of the weld triangle."),
          number_field("thickness_mm", "Thicker part's thickness", "length", 6.0, "Sets the smallest weld that will not crack."),
          number_field("shear_n", "Sideways load", "force", 0.0, "Along the plane of the welds."),
          number_field("tension_n", "Pull", "force", 0.0, "Away from the plate."),
          number_field("bending_nm", "Bending moment", "torque", 0.0, "Prying the part off, load times arm."),
          number_field("twist_nm", "Twisting moment", "torque", 0.0, "Spinning the part on the plate."),
          material_field("material", "Weaker part", "steel_a36", "Material beside the weld."),
          number_field("electrode_mpa", "Filler strength", "stress", 482.0, "E70 rod or ER70S wire is 482 MPa (70 ksi).", false, true)},
         run_weld},
        {"press_fit", "Press fit", "Joints", "Grip, pressing force and hub stress of an interference fit.",
         "A bushing, bearing, gear or hub is pressed onto a shaft.",
         {number_field("shaft_diameter_mm", "Fit diameter", "length", 20.0, "Where the parts touch."),
          number_field("hub_diameter_mm", "Hub outside diameter", "length", 40.0, "Outside of the outer part."),
          number_field("shaft_bore_mm", "Hole in the shaft", "length", 0.0, "0 for a solid shaft."),
          number_field("length_mm", "Fit length", "length", 20.0, "Length in contact."),
          number_field("interference_mm", "Interference", "length", json(), "How much larger the shaft is than the hole, on diameter.", true),
          material_field("hub_material", "Hub", "steel_1045", "Outer part."), material_field("shaft_material", "Shaft", "steel_1045", "Inner part."),
          number_field("friction", "Friction", "ratio", 0.12, "0.12 pressed with oil, 0.15-0.2 heated and dry."),
          number_field("torque_needed_nm", "Torque to carry", "torque", json(), "Empty: only report what it holds."), safety_field(1.5)},
         run_press},
        {"shaft", "Shaft diameter", "Rotating parts", "Smallest shaft for a torque and a bending load.",
         "A turning shaft carries gears, pulleys, wheels or a motor.",
         {torque, power, number_field("speed_rpm", "Speed", "speed", 1500.0, "Needed only with power."),
          number_field("bending_nm", "Bending moment", "torque", 0.0, "From belts, gears or weight: force times its distance from the bearing."),
          material_field("material", "Shaft steel", "steel_1045", "Steel only."),
          choice_field("feature", "Weakest spot", "keyway", {{"plain", "Plain round"}, {"keyway", "Keyway"}, {"shoulder", "Step with a generous fillet"}, {"sharp_shoulder", "Step with a sharp fillet"}, {"ring_groove", "Snap-ring groove"}}, "Stress gathers at slots and corners."),
          choice_field("finish", "Surface", "machined", kFinish, "Rough surfaces crack sooner."),
          choice_field("reliability", "Reliability", "99", kReliability, "Share of shafts that must survive.", true),
          number_field("diameter_mm", "Check this diameter", "length", json(), "Empty: choose one for me."),
          number_field("length_mm", "Length for twist", "length", json(), "Empty: skip the twist angle.", false, true),
          number_field("kf", "Bending notch factor Kf", "ratio", json(), "Replaces the built-in estimate.", false, true),
          number_field("kfs", "Torsion notch factor Kfs", "ratio", json(), "Replaces the built-in estimate.", false, true), safety_field(1.5)},
         run_shaft},
        {"shaft_key", "Shaft key", "Rotating parts", "Standard key size and length for a torque.",
         "A gear, pulley or hub is locked to a shaft with a key.",
         {number_field("shaft_diameter_mm", "Shaft diameter", "length", json(), "Over 6 mm up to 110 mm.", true),
          number_field("torque_nm", "Torque", "torque", json(), "Carried by the key.", true),
          material_field("key_material", "Key", "steel_1018", "Usually a soft steel."), material_field("hub_material", "Hub", "steel_1045", "Part on the shaft."),
          number_field("length_mm", "Check this length", "length", json(), "Empty: choose one for me."), safety_field(2.0)},
         run_key},
        {"bearing_select", "Pick a ball bearing", "Rotating parts", "Smallest ball bearing that lasts the hours you need.",
         "A shaft turns in bearings and you need a size.",
         {number_field("radial_n", "Radial load", "force", json(), "Square to the shaft, on this bearing.", true),
          number_field("axial_n", "Axial load", "force", 0.0, "Along the shaft."),
          number_field("speed_rpm", "Speed", "speed", 1500.0, "Shaft speed."),
          number_field("life_hours", "Life wanted", "time", 10000.0, "Home tool 1000, machine used daily 20000, always on 60000."),
          number_field("bore_mm", "Shaft diameter", "length", json(), "Empty: any bore."),
          number_field("shock_factor", "Shock factor", "ratio", 1.2, "1 smooth, 1.2 to 1.5 gears and belts, 2 to 3 hammering.")},
         run_bearing},
        {"gear_pair", "Spur gear pair", "Rotating parts", "Sizes, forces and tooth strength of two gears.",
         "Two straight-cut gears change speed or torque.",
         {number_field("module_mm", "Module", "length", 2.0, "Tooth size: pitch diameter divided by teeth. Both gears share it."),
          integer_field("pinion_teeth", "Small gear teeth", 18, "17 or more avoids undercut teeth."), integer_field("gear_teeth", "Large gear teeth", 36, "Ratio is large over small."),
          number_field("face_width_mm", "Gear width", "length", 20.0, "8 to 16 times the module."),
          torque, power, number_field("speed_rpm", "Small gear speed", "speed", 1500.0, "Speed of the small gear."),
          material_field("pinion_material", "Small gear", "steel_1045", "Usually the stronger one."), material_field("gear_material", "Large gear", "steel_1045", ""), safety_field(3.0)},
         run_gears},
        {"power_screw", "Lead screw or jack", "Rotating parts", "Torque, efficiency, and whether the load runs back.",
         "A screw moves or lifts a load: jack, vise, press, linear axis.",
         {number_field("force_n", "Load to move", "force", json(), "Along the screw.", true), number_field("diameter_mm", "Screw diameter", "length", 20.0, "Outside."),
          number_field("pitch_mm", "Pitch", "length", 4.0, "Thread to thread."), integer_field("starts", "Starts", 1, "Travel per turn is pitch times starts."),
          choice_field("thread", "Thread", "trapezoidal", {{"trapezoidal", "Trapezoidal (Tr)"}, {"acme", "Acme"}, {"square", "Square"}, {"ball", "Ball screw"}}, "Thread shape."),
          number_field("friction", "Thread friction", "ratio", 0.15, "0.15 oiled steel on bronze. Ignored for ball screws."),
          number_field("collar_friction", "Thrust collar friction", "ratio", 0.0, "0 with a ball thrust bearing.", false, true),
          number_field("collar_diameter_mm", "Collar mean diameter", "length", 0.0, "", false, true),
          number_field("nut_length_mm", "Nut length", "length", json(), "Empty: twice the diameter."),
          number_field("travel_speed_mm_s", "Travel speed, mm/s", "", json(), "Empty: skip the power."),
          material_field("material", "Screw", "steel_1045", ""), safety_field(2.0)},
         run_screw},
        {"compression_spring", "Compression spring", "Springs", "Rate, stress and lengths of a coil spring.",
         "You need a push spring, or want to check one.",
         {choice_field("wire", "Wire", "music", {{"music", "Music wire"}, {"hard_drawn", "Hard drawn"}, {"oil_tempered", "Oil tempered"}, {"chrome_silicon", "Chrome silicon"}, {"stainless_302", "Stainless 302"}}, "Music wire is the usual choice."),
          number_field("wire_diameter_mm", "Wire diameter", "length", 2.0, ""), number_field("outside_diameter_mm", "Outside diameter", "length", 20.0, "Of the coil."),
          number_field("force_n", "Working load", "force", json(), "Push at its shortest working length.", true),
          number_field("deflection_mm", "Movement wanted", "length", json(), "At that load. Sets the number of coils."),
          number_field("active_coils", "Active coils", "", json(), "Use this, or the movement."), number_field("free_length_mm", "Free length", "length", json(), "Empty: choose one for me."), safety_field(1.2)},
         run_spring},
        {"fatigue", "Fatigue life", "Strength", "Whether a part survives a load that repeats.",
         "The stress goes up and down thousands of times or more.",
         {number_field("max_stress_mpa", "Highest stress", "stress", json(), "Pull is positive, push negative.", true), number_field("min_stress_mpa", "Lowest stress", "stress", json(), "Zero for on-off; minus the highest for back and forth.", true),
          material_field("material", "Material", "steel_1045", "Steel or aluminum."), number_field("kf", "Notch factor Kf", "ratio", 1.0, "1 smooth, 1.5 to 3 at holes and corners."),
          choice_field("loading", "Load", "bending", {{"bending", "Bending"}, {"axial", "Pull and push"}}, "Pull and push loads the whole section and cracks it about 15 % sooner."),
          choice_field("finish", "Surface", "machined", kFinish, "Rough surfaces crack sooner."), number_field("size_mm", "Section thickness", "length", 20.0, "Larger parts are a little weaker."),
          choice_field("reliability", "Reliability", "99", kReliability, "Share of parts that must survive.", true), safety_field(1.5)},
         run_fatigue},
        {"combined_stress", "Combined stress", "Strength", "Von Mises and principal stress from pull, push and shear.",
         "A spot sees more than one kind of stress.",
         {number_field("sx_mpa", "Stress in x", "stress", 0.0, "Pull is positive."), number_field("sy_mpa", "Stress in y", "stress", 0.0, "Pull is positive."), number_field("txy_mpa", "Shear stress", "stress", 0.0, ""),
          material_field("material", "Material", "steel_a36", ""), safety_field(1.5)},
         run_stress},
        {"safety_factor", "Safety factor guide", "Strength", "What safety factor to ask for.", "You are not sure how much margin is enough.",
         {choice_field("material_data", "Material strength", "good", {{"tested", "Tested on this batch"}, {"good", "Datasheet value"}, {"fair", "Typical book value"}, {"poor", "Guess"}}, "How well you know it."),
          choice_field("load_data", "Loads", "fair", {{"tested", "Measured"}, {"good", "Well known"}, {"fair", "Estimated"}, {"poor", "Guess"}}, "How well you know them."),
          choice_field("model", "Calculation", "good", {{"tested", "Checked by test"}, {"good", "Fits the real part well"}, {"fair", "Rough match"}, {"poor", "Crude"}}, "How close the calculation is to the real part."),
          bool_field("brittle", "Brittle material", false, "Cast iron, glass, ceramics, hard plastics."), bool_field("people_at_risk", "Failure could hurt someone", false, "")},
         run_safety},
    };
}

}  // namespace mechanical
}  // namespace chudware

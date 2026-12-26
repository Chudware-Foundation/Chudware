// core/mechanical/welds.cpp — weld calculators and the heat-affected zone (welds.h).
// EC9 = EN 1999-1-1 (Eurocode 9). IIW = IIW-1823-07, fatigue design of welded joints.
#include "mechanical/welds.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <iterator>

namespace chudware {
namespace mechanical {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kE = 2.71828182845904523536;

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

// Lower case letters and digits only: "Aluminium 6061-T6" and "aluminum_6061_t6" read alike.
std::string squeezed(const CalcMaterial& m) {
    std::string out;
    for (char c : m.key + m.name)
        if (std::isalnum(static_cast<unsigned char>(c)))
            out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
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

CalcField process_field() {
    return choice_field("process", "Welding process", "mig",
                        {{"mig", "MIG / MAG (wire feed)"}, {"tig", "TIG"}, {"stick", "Stick (rod)"}},
                        "TIG puts in more heat, so aluminum loses more strength.");
}

void tell_haz(CalcReport& r, const CalcMaterial& m, const HazStrength& z) {
    r.step("Strength beside the weld", "heat-affected zone", fmt(m.yield) + " MPa before welding", z.yield, "MPa", z.basis);
    if (!z.caution.empty()) r.warn(z.caution);
    if (z.estimated)
        r.assume("The strength beside the weld is an estimate, not a tested value. Test a sample weld before trusting it.");
    r.assume("No heat treatment after welding.");
}

const char* kind_of(const HazStrength& z) { return z.estimated ? "Estimate" : "Published design value"; }

// ---- fillet ----------------------------------------------------------------------------------

json run_fillet(const CalcInputs& in) {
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
    const CalcMaterial m = in.material("material");
    const double t = positive(in, "thickness_mm");
    const HazStrength z = haz_strength(m, t, in.text("process"));
    const double filler = in.num("electrode_mpa", z.filler);
    if (!(filler > 0.0)) throw MechError("electrode_mpa must be above zero");
    const double throat = line / (kThroat * h);
    CalcReport r;
    const double allow = kWeldAllowed * filler, base = kBaseShearAllowed * z.yield;
    const double need = std::max(line / (kThroat * allow), line / base);
    const double least = t <= 6.4 ? 3 : t <= 12.7 ? 5 : t <= 19.1 ? 6 : 8;
    r.result("leg_needed_mm", "Weld leg needed", std::max(need, least), "mm", "length", need < least ? "Set by the smallest weld for this thickness" : "Set by the load");
    r.result("throat_stress_mpa", "Stress in the weld", throat, "MPa", "stress");
    r.result("weld_length_mm", "Total weld length", A, "mm", "length");
    r.result("haz_yield_mpa", "Yield strength beside the weld", z.yield, "MPa", "stress", kind_of(z));
    r.step("Weld treated as a line", "A, S, J of the pattern", "length " + fmt(A) + " mm, S = " + fmt(S) + " mm²", A, "mm", "Shigley Tables 9-1, 9-2");
    r.step("Sliding force per length", "fs = V/A + T r/J", fmt(shear) + " / " + fmt(A) + (T > 0 ? " + twist" : ""), sliding, "N/mm", "Shigley 9-3");
    r.step("Pull force per length", "fn = N/A + M/S", fmt(pull) + " / " + fmt(A) + (M > 0 ? " + bending" : ""), normal, "N/mm", "Shigley 9-4");
    r.step("Stress on the weld throat", "τ = √(fs² + fn²) / (0.707 h)", fmt(line) + " / (0.707 x " + fmt(h) + ")", throat, "MPa", "Shigley Eq. 9-3");
    tell_haz(r, m, z);
    r.check("weld", "Weld metal", throat, allow, "MPa", 1.0, "Allowed stress is 30 % of the filler's strength, which already includes a safety factor of about 2.", "Use a longer or larger weld.");
    r.check("base", "Metal beside the weld", line / h, base, "MPa", 1.0, "Allowed shear is 40 % of the yield strength left after welding.", "Use a longer or larger weld, or stronger parts.");
    r.check("minimum", "Smallest sensible weld", least, h, "mm", 1.0, "A small weld on thick metal cools too fast and cracks.", "Use at least a " + fmt(least) + " mm leg, or preheat.", true);
    if (h > t) r.warn("The weld leg is larger than the part is thick; it cannot be made that size.");
    r.assume("Steady load. For a load that repeats many times, also run the weld fatigue calculator.");
    r.assume("Shear, twist and pull peak at the same spot, which is on the safe side.");
    return r.finish("fillet_weld", in, outcome(r, "Use a fillet weld with a " + fmt(std::ceil(std::max(need, least) * 2) / 2) + " mm leg, " + fmt(A, 3) + " mm long in total."));
}

// ---- butt ------------------------------------------------------------------------------------

json run_butt(const CalcInputs& in) {
    const double w = positive(in, "width_mm"), t = positive(in, "thickness_mm"), required = positive(in, "safety_factor");
    const double pull = at_least_zero(in, "tension_n"), shear = at_least_zero(in, "shear_n"), M = std::abs(in.num("bending_nm")) * 1000;
    if (pull + shear + M <= 0.0) throw MechError("give at least one load on the weld");
    const double throat = in.num("penetration_mm", t);
    if (!(throat > 0.0) || throat > t) throw MechError("penetration_mm must be above zero and no more than the thickness");
    const CalcMaterial m = in.material("material");
    const HazStrength z = haz_strength(m, t, in.text("process"));
    const auto normal = [&](double depth) { return pull / (w * depth) + 6 * M / (w * depth * depth); };
    const auto combined = [&](double depth) { return std::hypot(normal(depth), std::sqrt(3.0) * shear / (w * depth)); };
    const double weld = combined(throat), beside = combined(t);
    const double metal = std::min(z.filler, m.yield);
    CalcReport r;
    r.result("strength_kept", "Yield strength kept at the weld", 100.0 * z.yield / m.yield, "%", "", kind_of(z));
    r.result("haz_yield_mpa", "Yield strength beside the weld", z.yield, "MPa", "stress");
    r.result("weld_stress_mpa", "Stress in the weld", weld, "MPa", "stress");
    r.result("pull_at_yield_n", "Pull that yields the joint", std::min(z.yield * t, metal * throat) * w, "N", "force", "Straight pull only");
    r.step("Stress across the weld", "σ = F/(w a) + 6M/(w a²)", fmt(pull) + " / (" + fmt(w) + " x " + fmt(throat) + ")" + (M > 0 ? " + bending" : ""), normal(throat), "MPa", "Shigley 9-2");
    r.step("Shear along the weld", "τ = V/(w a)", fmt(shear) + " / (" + fmt(w) + " x " + fmt(throat) + ")", shear / (w * throat), "MPa", "Shigley 9-2");
    r.step("Combined stress", "σ' = √(σ² + 3τ²)", "√(" + fmt(normal(throat)) + "² + 3 x " + fmt(shear / (w * throat)) + "²)", weld, "MPa", "von Mises");
    tell_haz(r, m, z);
    const char* fix = "Use thicker or wider parts, or move the weld to where the load is lower.";
    r.check("haz", "Metal beside the weld", beside, z.yield, "MPa", required, "The strip next to the weld yields first when welding has softened it.", fix);
    r.check("rupture", "Tearing beside the weld", beside, z.ultimate, "MPa", required * 1.2, "The load at which the joint breaks.", fix);
    r.check("weld", "Weld metal", weld, metal, "MPa", required, "The weld is no stronger than its filler or the parts.", throat < t ? "Weld all the way through." : "Use a stronger filler or thicker parts.");
    if (throat < t) r.warn("A weld that does not go all the way through leaves a built-in crack. Never use one where the load repeats or bends the joint open.");
    r.assume("A sound weld without cracks or gaps, inspected.");
    r.assume("Steady load. For a load that repeats many times, also run the weld fatigue calculator.");
    return r.finish("butt_weld", in, outcome(r, "The welded joint keeps about " + fmt(100.0 * z.yield / m.yield, 2) + " % of the metal's yield strength."));
}

// ---- heat-affected zone ------------------------------------------------------------------------

// Time to cool from 800 to 500 C: the larger of the thin and thick plate forms.
double cooling_time(double net_kj, double t, double start) {
    const double a = 1 / (500 - start), b = 1 / (800 - start);
    return std::max((4300 - 4.3 * start) * 1e5 * net_kj * net_kj / (t * t) * (a * a - b * b), (6700 - 5 * start) * net_kj * (a - b));
}

json run_haz(const CalcInputs& in) {
    const CalcMaterial m = in.material("material");
    const double t = positive(in, "thickness_mm"), leg = positive(in, "leg_mm"), start = in.num("preheat_c");
    const std::string process = in.text("process");
    const HazStrength z = haz_strength(m, t, process);
    if (start < -50 || start >= z.critical_c)
        throw MechError("preheat_c must be between -50 and " + fmt(z.critical_c) + " °C for this metal");
    CalcReport r;
    double heat = 0.0;
    if (in.has("volts") || in.has("amps") || in.has("travel_mm_s")) {
        if (!in.has("volts") || !in.has("amps") || !in.has("travel_mm_s"))
            throw MechError("give volts, amps and travel_mm_s together, or none of them");
        heat = positive(in, "volts") * positive(in, "amps") / positive(in, "travel_mm_s") / 1000;
        r.step("Arc heat", "Q = V I / v", fmt(in.num("volts")) + " x " + fmt(in.num("amps")) + " / " + fmt(in.num("travel_mm_s")), heat, "kJ/mm", "EN 1011-1");
    } else {
        heat = fillet_heat_input(leg);
        r.step("Arc heat for this weld size", "Q ≈ 0.0305 h²", "0.0305 x " + fmt(std::min(leg, 8.0)) + "²", heat, "kJ/mm", "Funderburk: leg = √(H/500), inch units");
        r.assume("Heat is estimated from the weld size, from steel welds. Enter volts, amps and travel speed for a better answer.");
    }
    const double eff = arc_efficiency(process), net = heat * eff, by_heat = haz_width(z, net, t, start);
    r.step("Heat that enters the part", "Qnet = η Q", fmt(eff) + " x " + fmt(heat), net, "kJ/mm", "EN 1011-1");
    r.step("Width heated past " + fmt(z.critical_c) + " °C", "1/(Tp−T0) = 4.13 ρc t Y/Qnet + 1/(Tm−T0)", "solved for Y; thick plate uses Tp−T0 = 2Qnet/(π e ρc r²)", by_heat, "mm", "Adams; Rosenthal");
    double reach = by_heat;
    if (z.aluminum) {
        reach = haz_reach(z, leg, t, process);
        r.step("Design width for aluminum", "by thickness and process", fmt(t) + " mm, " + process, reach, "mm", "EC9 6.1.6.3");
    }
    r.result("haz_width_mm", "Width of the changed strip", reach, "mm", "length", z.aluminum ? "Each side, from the weld's centre" : "Each side, from the edge of the weld");
    r.result("haz_yield_mpa", "Yield strength there", z.yield, "MPa", "stress", kind_of(z));
    r.result("haz_ultimate_mpa", "Breaking strength there", z.ultimate, "MPa", "stress");
    r.result("strength_kept", "Yield strength kept", 100 * z.yield / m.yield, "%", "");
    r.result("heat_input_kj_mm", "Arc heat", heat, "kJ/mm", "");
    tell_haz(r, m, z);
    const bool steel = m.E > 185000 && m.E < 215000 && squeezed(m).find("stainless") == std::string::npos;
    if (steel && start < 480) {
        const double cool = cooling_time(net, t, start);
        r.result("cooling_time_s", "Cooling time, 800 to 500 °C", cool, "s", "", "About 5 to 15 s suits most structural steel");
        r.step("Cooling time 800 to 500 °C", "t8/5, larger of the thin and thick plate forms", "Qnet = " + fmt(net) + " kJ/mm, t = " + fmt(t) + " mm, from " + fmt(start) + " °C", cool, "s", "EN 1011-2 Annex D");
        if (cool < 5) r.warn("This weld cools fast, which can leave a hard strip that cracks. Preheat the part or use more heat.");
        if (cool > 15 && z.yield < m.yield) r.warn("This weld cools slowly, which softens strengthened steel further. Use less heat or several small passes.");
    }
    if (in.has("carbon_equivalent")) {
        const double ce = positive(in, "carbon_equivalent");
        const char* say = ce < 0.40 ? "Carbon equivalent under 0.40: normally welds without preheat."
                        : ce <= 0.60 ? "Carbon equivalent 0.40 to 0.60: preheat may be needed, more so on thick parts."
                                     : "Carbon equivalent above 0.60: preheat is needed.";
        r.advise(std::string(say) + " Follow the welding procedure for the exact temperature.");
    }
    if (z.yield < 0.9 * m.yield) {
        r.advise("Put the weld where the load is low, for example away from the middle of a bent beam.");
        r.advise("Make the part thicker near the weld, or bolt it instead: bolting does not soften the metal.");
    }
    return r.finish("weld_haz", in, "Within " + fmt(reach, 2) + " mm of the weld, count on a yield strength of " + fmt(z.yield, 3) + " MPa, " +
                                       fmt(100 * z.yield / m.yield, 2) + " % of what it was" + (z.estimated ? " (an estimate)." : "."));
}

// ---- fatigue -----------------------------------------------------------------------------------

struct Detail {
    const char *id, *label;
    double steel, aluminum;  // FAT: stress range for 2 million cycles, MPa
    const char* number;      // IIW structural detail
    bool throat;             // judged by the stress in the weld itself
};
const Detail kDetails[] = {
    {"tee_fillet", "Corner weld carrying load, crack at its edge", 63, 22, "413", false},
    {"tee_fillet_throat", "Corner weld carrying load, crack through it", 36, 12, "414", true},
    {"tee_full", "T-joint welded all the way through", 71, 25, "412", false},
    {"attachment", "Something welded onto a loaded part", 80, 28, "511", false},
    {"lengthwise", "Weld running along the load", 90, 36, "323", false},
    {"lap", "Overlapping plates, crack in the plate", 63, 22, "611", false},
    {"butt_ground", "Butt weld, ground flat and inspected", 112, 45, "211", false},
    {"butt_checked", "Butt weld, back side inspected", 80, 28, "214", false},
    {"butt_unchecked", "Butt weld from one side, back not inspected", 36, 12, "216", false},
};
constexpr double kKnee = 1e7;  // cycles; slope 3 before it, 5 after it (varying loads)

}  // namespace

WeldLife weld_life(double fat, double range) {
    const double knee = fat * std::cbrt(2e6 / kKnee);
    return {range >= knee ? 2e6 * std::pow(fat / range, 3) : kKnee * std::pow(knee / range, 5), knee};
}

WeldClasses weld_structural_classes(bool aluminum, bool butt) {
    // A corner weld counts as one that carries the load, the lower of its two classes.
    return aluminum ? WeldClasses{butt ? 40.0 : 36.0, 36.0, 12.0} : WeldClasses{butt ? 100.0 : 90.0, 90.0, 36.0};
}

namespace {

json run_weld_fatigue(const CalcInputs& in) {
    const std::string id = in.text("detail");
    const Detail& d = *std::find_if(std::begin(kDetails), std::end(kDetails), [&](const Detail& x) { return id == x.id; });
    const double range = positive(in, "stress_range_mpa"), cycles = positive(in, "cycles"), required = positive(in, "safety_factor");
    const double fat = in.text("metal") == "aluminum" ? d.aluminum : d.steel;
    const double knee = fat * std::cbrt(2e6 / kKnee);
    const double allowed = cycles <= kKnee ? fat * std::cbrt(2e6 / cycles) : knee * std::pow(kKnee / cycles, 0.2);
    const double life = weld_life(fat, range).cycles;
    CalcReport r;
    r.result("life_cycles", "Expected life", life, "cycles", "", "Nearly all such welds last longer");
    r.result("allowed_range_mpa", "Stress range it can take", allowed, "MPa", "stress", "For the cycles you asked for");
    r.result("fatigue_class", "Fatigue class (FAT)", fat, "MPa", "stress", std::string("IIW detail ") + d.number);
    r.step("Fatigue class", "FAT = range for 2 million cycles", d.label, fat, "MPa", std::string("IIW detail ") + d.number);
    r.step("Range for your cycles", cycles <= kKnee ? "Δσ = FAT (2x10⁶/N)^(1/3)" : "Δσ = Δσ(10⁷) (10⁷/N)^(1/5)", "N = " + fmt(cycles), allowed, "MPa", "IIW 3.2");
    r.step("Life at your range", range >= knee ? "N = 2x10⁶ (FAT/Δσ)³" : "N = 10⁷ (Δσ(10⁷)/Δσ)⁵", "Δσ = " + fmt(range) + " MPa", life, "cycles", "IIW 3.2");
    r.check("fatigue", "Fatigue of the weld", range, allowed, "MPa", required, "Repeated loading grows a crack from the weld long before the metal yields.", "Lower the stress with thicker parts or a longer weld, or grind the weld edge smooth.");
    r.assume(std::string("Stress range is highest minus lowest stress in one cycle, ") +
             (d.throat ? "on the weld throat: force / (0.707 x leg x length)." : "in the part beside the weld, without the weld's own stress peak."));
    r.assume("A stronger alloy does not help: welded joints of one metal family share the same fatigue strength.");
    r.assume("No corrosion, which can shorten the life a lot.");
    if (id == "tee_fillet") r.advise("Also run 'crack through it' with the stress on the weld throat; the shorter life counts.");
    return r.finish("weld_fatigue", in, outcome(r, "At this stress range the weld should last about " + fmt(life, 2) + " cycles."));
}

}  // namespace

HazStrength haz_strength(const CalcMaterial& m, double t, const std::string& process) {
    HazStrength z;
    const std::string id = squeezed(m);
    const auto has = [&](const char* s) { return id.find(s) != std::string::npos; };
    const auto any = [&](std::initializer_list<const char*> names) { return std::any_of(names.begin(), names.end(), has); };
    const auto set = [&](double yield, double ultimate, std::string basis) {
        z.yield = std::min(yield, m.yield);
        z.ultimate = std::max(std::min(ultimate, m.ultimate), z.yield);
        z.basis = std::move(basis);
    };
    if (has("alumin") || (m.E > 60000 && m.E < 80000)) {
        z.aluminum = true;
        z.heat_capacity = 0.0027;
        z.critical_c = 250.0;
        z.melting_c = 640.0;
        z.filler = 190.0;  // 5356 wire in 6061
        struct Row {
            const char *alloy, *temper;
            double yield, ultimate;
            bool aged;  // strength comes from heat treatment, not from cold work
            const char* basis;
        };
        static const Row rows[] = {
            {"6061", "t6", 115, 175, true, "EC9 Table 3.2, 6061-T6"},
            {"6082", "t6", 125, 185, true, "EC9 Table 3.2, 6082-T6"},
            {"6063", "t6", 65, 110, true, "EC9 Table 3.2, 6063-T6"},
            {"6063", "t5", 60, 100, true, "EC9 Table 3.2, 6063-T5"},
            {"6060", "t6", 60, 100, true, "EC9 Table 3.2, 6060-T6"},
            {"6005", "t6", 115, 165, true, "EC9 Table 3.2, 6005A-T6"},
            {"7020", "t6", 205, 280, true, "EC9 Table 3.2, 7020-T6"},
            {"5052", "h32", 80, 170, false, "EC9 Table 3.2, 5052-H32"},
            {"3003", "h14", 44, 90, false, "EC9 Table 3.2, 3103-H14, a sister alloy"},
            {"3103", "h14", 44, 90, false, "EC9 Table 3.2, 3103-H14"},
        };
        for (const Row& r : rows) {
            if (!has(r.alloy) || !has(r.temper)) continue;
            const bool tig = process == "tig";
            const double factor = (tig && r.aged ? 0.8 : 1.0) * (t > (tig ? 6.0 : 15.0) ? (r.aged ? 0.8 : 0.9) : 1.0);
            set(factor * r.yield, factor * r.ultimate, std::string(r.basis) + (factor < 1.0 ? ", reduced for this process and thickness" : ""));
            z.estimated = false;
            return z;
        }
        if (has("5083") && has("h111")) {
            set(125, 275, "EC9 Table 3.2, 5083-O/H111: annealed already, so nothing is lost");
            z.estimated = false;
        } else if (any({"7075", "2024"})) {
            set(has("7075") ? 103 : 76, has("7075") ? 228 : 185, "Estimate: annealed strength, the least it can fall to");
            z.weldable = false;
            z.caution = "This aluminum alloy cracks when arc welded. Bolt it, or use 6061 or 5083 for a welded part.";
        } else {
            set(0.4 * m.yield, 0.6 * m.ultimate, "Estimate: 40 % of yield and 60 % of breaking strength, a usual drop for heat-treated aluminum");
        }
        return z;
    }
    if (any({"castiron", "zamak", "lead", "tungsten", "magnesium"})) {
        set(0.5 * m.yield, 0.5 * m.ultimate, "Estimate: half strength, for lack of a published value");
        z.weldable = false;
        z.caution = "This metal is not normally arc welded; it cracks or burns. Bolt it or choose another metal.";
        return z;
    }
    if (any({"52100", "100cr6", "spring", "420j2", "class10", "iso10642", "bezinal"})) {
        set(0.5 * m.yield, 0.5 * m.ultimate, "Estimate: half strength, for lack of a published value");
        z.weldable = false;
        z.caution = "This hardened steel turns brittle beside a weld and cracks. Do not weld it.";
        return z;
    }
    if (has("titanium")) {
        set(0.9 * m.yield, 0.9 * m.ultimate, "Estimate: 90 % of the metal's own strength");
        z.caution = "Titanium needs argon on both sides until it is cool, or the weld turns brittle.";
        return z;
    }
    if (any({"copper", "brass", "bronze"})) {
        z.filler = 200.0;
        set(70.0, 200.0, "Estimate: fully softened copper");
        z.caution = "Copper alloys are usually brazed. Brass gives off zinc fumes when welded.";
        return z;
    }
    if (has("inconel")) {
        set(0.5 * m.yield, 0.7 * m.ultimate, "Estimate: age hardening is lost until the part is aged again");
        return z;
    }
    if (has("stainless")) {
        z.filler = 520.0;  // 308L, 316L
        set(m.yield > 250.0 ? 205.0 : m.yield, 505.0, "Annealed stainless keeps its strength; cold-worked stainless falls back to annealed");
        z.estimated = m.yield > 250.0;
        z.caution = "Use the matching low-carbon filler (308L, 316L), or the strip beside the weld can rust.";
        return z;
    }
    if (m.E < 150000 || m.E > 230000) {
        set(0.5 * m.yield, 0.5 * m.ultimate, "Estimate: half strength, for lack of a published value");
        z.caution = "No weld data for this material. Test a sample weld.";
        return z;
    }
    // Steel loses only what cold drawing or quenching and tempering put in.
    if (any({"1018", "1045"})) {
        const bool medium = has("1045");
        set(medium ? 310 : 220, medium ? 565 : 400, "Estimate: back to hot-rolled strength, the cold work is lost");
        z.critical_c = 550.0;
        if (medium) z.caution = "Medium carbon steel cracks beside the weld unless it is preheated and cooled slowly.";
        return z;
    }
    const bool alloy = any({"4140", "4130", "42crmo4"});
    if (m.yield > 460.0 || has("qt")) {
        set(0.68 * m.yield, 0.68 * m.ultimate, "Estimate: a third lost, the most measured on welded S960 steel");
        z.critical_c = 550.0;
        z.caution = alloy ? "This alloy steel must be preheated and stress relieved, or it cracks beside the weld."
                          : "Strengthened steel softens beside the weld. Keep the heat low and ask the supplier for a welding procedure.";
        return z;
    }
    set(m.yield, m.ultimate, "Structural steel keeps its strength beside a sound weld");
    z.estimated = alloy;
    if (alloy) z.caution = "Preheat this alloy steel unless it is thin; it hardens beside the weld and can crack.";
    if (has("galvanized")) z.caution = "Grind the zinc off before welding: it makes poisonous fumes and holes in the weld.";
    return z;
}

double arc_efficiency(const std::string& process) { return process == "tig" ? 0.6 : 0.8; }  // EN 1011-1

double fillet_heat_input(double leg) {
    const double inch = std::min(leg, 8.0) / 25.4;  // larger welds are made in several passes
    return 500.0 * inch * inch / 25.4;
}

double peak_temperature(const HazStrength& s, double net_kj, double t, double start, double y) {
    const double Q = net_kj * 1000, melt = s.melting_c - start;
    const double thin = 1 / (4.13 * s.heat_capacity * t * y / Q + 1 / melt);
    const double k = 2 * Q / (kPi * kE * s.heat_capacity), r = std::sqrt(k / melt) + y;
    return start + std::max(thin, k / (r * r));
}

double haz_width(const HazStrength& s, double net_kj, double t, double start) {
    const double Q = net_kj * 1000, melt = s.melting_c - start, hot = s.critical_c - start;
    const double k = 2 * Q / (kPi * kE * s.heat_capacity);
    return std::max((1 / hot - 1 / melt) * Q / (4.13 * s.heat_capacity * t), std::sqrt(k / hot) - std::sqrt(k / melt));
}

double haz_reach(const HazStrength& s, double leg, double t, const std::string& process) {
    if (s.aluminum) {  // EC9 6.1.6.3
        const double mig = t <= 6 ? 20 : t <= 12 ? 30 : t <= 25 ? 35 : 40;
        return process == "tig" ? std::max(mig, 30.0) : mig;
    }
    return leg + haz_width(s, arc_efficiency(process) * fillet_heat_input(leg), t, 20.0);
}

std::vector<CalcDef> weld_calcs() {
    std::vector<std::pair<std::string, std::string>> details;
    for (const Detail& d : kDetails) details.push_back({d.id, d.label});
    return {
        {"fillet_weld", "Fillet weld size", "Welds", "Weld leg size and length for a load.",
         "Two parts are joined with a corner weld.",
         {choice_field("pattern", "Welded where", "two_sides", {{"one_side", "One straight weld"}, {"two_sides", "Both sides (depth runs)"}, {"top_bottom", "Top and bottom (width runs)"}, {"all_around", "All around a rectangle"}, {"circle", "Around a round part"}}, "Which edges are welded."),
          number_field("depth_mm", "Depth or diameter", "length", 50.0, "Weld run in the direction of the sideways load; the diameter for a round part."),
          number_field("width_mm", "Width", "length", 50.0, "Across the load."),
          number_field("leg_mm", "Weld leg", "length", 5.0, "Side of the weld triangle."),
          number_field("thickness_mm", "Thicker part's thickness", "length", 6.0, "Sets the smallest weld that will not crack."),
          number_field("shear_n", "Sideways load", "force", 0.0, "Along the plane of the welds."),
          number_field("tension_n", "Pull", "force", 0.0, "Away from the plate."),
          number_field("bending_nm", "Bending moment", "torque", 0.0, "Prying the part off, load times arm."),
          number_field("twist_nm", "Twisting moment", "torque", 0.0, "Spinning the part on the plate."),
          material_field("material", "Weaker part", "steel_a36", "Material beside the weld."), process_field(),
          number_field("electrode_mpa", "Filler strength", "stress", json(), "Empty: the usual filler for this metal (E70 rod or ER70S wire, 482 MPa, for steel).", false, true)},
         run_fillet},
        {"butt_weld", "Butt weld strength", "Welds", "What two plates welded edge to edge can carry.",
         "Two plates, bars or tubes are welded end to end.",
         {number_field("width_mm", "Weld length", "length", 50.0, "Width of the joined plates."),
          number_field("thickness_mm", "Plate thickness", "length", 6.0, "The thinner plate."),
          number_field("tension_n", "Pull", "force", 0.0, "Pulling the plates apart."),
          number_field("bending_nm", "Bending moment", "torque", 0.0, "Folding the plates at the weld."),
          number_field("shear_n", "Sideways load", "force", 0.0, "Sliding the plates along the weld or past each other."),
          material_field("material", "Material", "steel_a36", "Material of the weaker plate."), process_field(),
          number_field("penetration_mm", "Weld depth", "length", json(), "Empty: welded all the way through.", false, true), safety_field(1.67)},
         run_butt},
        {"weld_haz", "Heat-affected zone", "Welds", "How much strength welding takes, and how far from the weld.",
         "Welding aluminum, high-strength steel, or a highly loaded spot.",
         {material_field("material", "Material", "aluminum_6061_t6", "Metal being welded."),
          number_field("thickness_mm", "Thickness", "length", 6.0, "Where it is welded."), process_field(),
          number_field("leg_mm", "Weld leg", "length", 5.0, "Sets the heat when volts and amps are empty."),
          number_field("preheat_c", "Starting temperature (°C)", "", 20.0, "20 without preheat."),
          number_field("volts", "Volts", "", json(), "From the welding machine.", false, true),
          number_field("amps", "Amps", "", json(), "From the welding machine.", false, true),
          number_field("travel_mm_s", "Travel speed (mm/s)", "", json(), "How fast the torch moves.", false, true),
          number_field("carbon_equivalent", "Carbon equivalent", "ratio", json(), "Steel only, from the mill certificate: C + Mn/6 + (Cr+Mo+V)/5 + (Ni+Cu)/15.", false, true)},
         run_haz},
        {"weld_fatigue", "Weld fatigue life", "Welds", "How many load cycles a weld lasts.",
         "A welded part is loaded again and again: vehicles, machines, lifting gear.",
         {choice_field("detail", "Kind of weld", "tee_fillet", std::move(details), "What is welded, and where a crack would start."),
          choice_field("metal", "Metal", "steel", {{"steel", "Steel"}, {"aluminum", "Aluminum"}}, "The exact alloy does not matter here."),
          number_field("stress_range_mpa", "Stress range", "stress", json(), "Highest minus lowest stress in one cycle.", true),
          number_field("cycles", "Cycles needed", "", 1e6, "Load repeats over the life of the part."), safety_field(1.25)},
         run_weld_fatigue},
    };
}

}  // namespace mechanical
}  // namespace chudware

// core/piping/vessel.cpp — ASME VIII-1 pressure-vessel sizing (vessel_size).
// Formulas (all in mm / MPa, corroded condition: R and D grow by CA):
//   shell  UG-27(c)(1) t = PR/(SE − 0.6P)   MAWP = SEt/(R + 0.6t)
//          UG-27(c)(2) t = PR/(2SE + 0.4P)  MAWP = 2SEt/(R − 0.4t)
//          valid for t ≤ R/2 and P ≤ 0.385SE (else Appendix 1-2 → refuse)
//   heads  UG-32(d) 2:1 ellipsoidal t = PD/(2SE − 0.2P)
//          UG-32(f) hemispherical    t = PL/(2SE − 0.2P), L = D/2,
//                                    valid for t ≤ 0.356L and P ≤ 0.665SE
//          UG-32(e) torispherical    t = 0.885PL/(SE − 0.1P), L = D, r = 0.06L
//   UG-16(b) minimum 1.5 mm exclusive of corrosion allowance.
//   UG-99(b) hydrotest = 1.3 · MAWP · (S_test / S_design).
// Design pressure is the gauge pressure at the top of the vessel; the
// static head of the vessel filled with the operating fluid is added to the
// calculation pressure (UG-22(b)) and subtracted back out of the MAWP.
#include "piping/vessel.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace chudware::piping {
namespace {

using pyutil::fmt_f;
using pyutil::jerr;
using pyutil::pyround;

constexpr double kPi = 3.14159265358979323846;
constexpr double kG = 9.80665;                    // m/s²
constexpr double kKsiToMpa = 6.894757293168361;   // 1 ksi in MPa
constexpr double kWaterDensity = 1000.0;          // kg/m³, hydrotest / full-water mass
constexpr double kUg16MinMm = 1.5;                // UG-16(b), exclusive of CA
constexpr double kHydroTempC = 20.0;              // ambient hydrotest temperature
constexpr double kScopeMinKpa = 103.0;            // U-1(c)(2)(h): 15 psi
constexpr double kCarbonCreepC = 425.0;           // II-D graphitization note range
constexpr double kAmbientMaxC = 40.0;             // built-in Sy / E apply up to here
constexpr double kAmbientTableC = 38.0;           // II-D first column: -20 to 100 °F
constexpr double kMsiToMpa = 6894.757293168361;   // 1e6 psi in MPa

// Section II-D Part D Table 1A maximum allowable stress (customary units,
// lower values for austenitic grades where slight deformation matters).
// Below the first temperature the first value applies down to t_min_c.
// Source: BPVC II-D 2023 Table 1A (values identical in the 2021 edition); the
// carbon-steel rows to 800 °F and the austenitic rows also match the II-D values
// reproduced in ASME B31.1-2022 Tables A-1 / A-3, and the creep-range carbon
// steel values match B31.3-2024 Table A-1C (A671 CC70 / A672 A55).
struct StressPoint {
    double t_f;
    double s_ksi;
};

struct VesselMaterial {
    const char* name;
    const char* compact;
    const char* description;
    double density_kgm3;
    double t_min_c;
    bool carbon_steel;
    std::vector<StressPoint> table;
    // Room-temperature data for the external-pressure (buckling) rules only:
    // specified minimum yield (the material specification, = II-D Table Y-1's
    // first column) and Table TM-1 modulus at 70 °F. Above kAmbientMaxC the
    // caller supplies yield_mpa / elastic_modulus_mpa at the design temperature.
    double sy_ksi;
    double e_msi;
};

const std::vector<VesselMaterial>& vessel_materials() {
    static const std::vector<VesselMaterial> k = {
        {"SA-516-70", "SA51670", "carbon steel plate, Grade 70 (K02700)", 7850.0, -29.0, true,
         {{100, 20.0}, {500, 20.0}, {600, 19.4}, {650, 18.8}, {700, 18.1}, {750, 14.8},
          {800, 12.0}, {850, 9.3}, {900, 6.7}, {950, 4.0}, {1000, 2.5}},
         38.0, 29.2},
        {"SA-285-C", "SA285C", "carbon steel plate, Grade C (K02801)", 7850.0, -29.0, true,
         {{100, 15.7}, {500, 15.7}, {600, 15.3}, {650, 14.8}, {700, 14.3}, {750, 13.0},
          {800, 10.8}, {850, 8.7}, {900, 5.9}},
         30.0, 29.2},
        {"SA-240-304", "SA240304", "18Cr-8Ni plate, Type 304 (S30400)", 7930.0, -196.0, false,
         {{100, 20.0}, {200, 16.7}, {300, 15.0}, {400, 13.8}, {500, 12.9}, {600, 12.3},
          {650, 12.0}, {700, 11.7}, {750, 11.5}, {800, 11.2}, {850, 11.0}, {900, 10.8},
          {950, 10.6}, {1000, 10.4}, {1050, 10.1}, {1100, 9.8}, {1150, 7.7}, {1200, 6.1}},
         30.0, 28.3},
        {"SA-240-316", "SA240316", "16Cr-12Ni-2Mo plate, Type 316 (S31600)", 7980.0, -196.0, false,
         {{100, 20.0}, {200, 17.3}, {300, 15.6}, {400, 14.3}, {500, 13.3}, {600, 12.6},
          {650, 12.3}, {700, 12.1}, {750, 11.9}, {800, 11.8}, {850, 11.6}, {900, 11.5},
          {950, 11.4}, {1000, 11.3}, {1050, 11.2}, {1100, 11.1}, {1150, 9.8}, {1200, 7.4}},
         30.0, 28.3},
    };
    return k;
}

std::string supported_materials() {
    std::string s;
    for (const auto& m : vessel_materials()) {
        if (!s.empty()) s += ", ";
        s += m.name;
    }
    return s;
}

// "SA-516 Gr.70", "sa516-70", "SA 240 TP304" → canonical compact key.
std::string compact_material(const std::string& name) {
    std::string k;
    for (unsigned char c : name) {
        if (std::isalnum(c)) k += static_cast<char>(std::toupper(c));
    }
    for (const char* tok : {"GRADE", "GR", "TYPE", "TP"}) {
        const std::string t(tok);
        for (size_t pos = k.find(t); pos != std::string::npos; pos = k.find(t)) k.erase(pos, t.size());
    }
    return k;
}

const VesselMaterial* find_material(const std::string& name) {
    const std::string key = compact_material(name);
    for (const auto& m : vessel_materials()) {
        if (key == m.compact) return &m;
    }
    return nullptr;
}

double c_to_f(double c) { return c * 9.0 / 5.0 + 32.0; }
double f_to_c(double f) { return (f - 32.0) * 5.0 / 9.0; }

// Allowable stress (MPa) at temp_c, or a refusal naming the material.
bool allowable_mpa(const VesselMaterial& m, double temp_c, double& s_out, ojson& err) {
    if (temp_c < m.t_min_c - 1e-9) {
        err = jerr("temperature_below_table",
                   std::string(m.name) + " Table 1A stresses apply down to " + fmt_f(m.t_min_c, 0) +
                       " °C; " + fmt_f(temp_c, 1) +
                       " °C needs a UCS-66/UHA-51 impact-test (MDMT) evaluation");
        return false;
    }
    const double tf = c_to_f(temp_c);
    const auto& tab = m.table;
    if (tf > tab.back().t_f + 1e-9) {
        err = jerr("temperature_above_table",
                   std::string(m.name) + " Table 1A stresses end at " +
                       fmt_f(f_to_c(tab.back().t_f), 0) + " °C; " + fmt_f(temp_c, 1) +
                       " °C is beyond the material's VIII-1 range — choose another material");
        return false;
    }
    if (tf <= tab.front().t_f) {
        s_out = tab.front().s_ksi * kKsiToMpa;
        return true;
    }
    for (size_t i = 0; i + 1 < tab.size(); ++i) {
        if (tf <= tab[i + 1].t_f) {
            const double f = (tf - tab[i].t_f) / (tab[i + 1].t_f - tab[i].t_f);
            s_out = (tab[i].s_ksi + f * (tab[i + 1].s_ksi - tab[i].s_ksi)) * kKsiToMpa;
            return true;
        }
    }
    s_out = tab.back().s_ksi * kKsiToMpa;
    return true;
}

// Standard plate thicknesses (mm, EN 10029 / mill practice).
const std::vector<double>& plate_series() {
    static const std::vector<double> k = {3,  4,  5,  6,  8,  10, 12, 14,  16,  18,  20,
                                          22, 25, 28, 30, 32, 36, 40, 45,  50,  55,  60,
                                          65, 70, 75, 80, 90, 100, 110, 120, 130, 140, 150};
    return k;
}

double round_plate(double t_mm) {
    for (double p : plate_series()) {
        if (p >= t_mm - 1e-9) return p;
    }
    return -1.0;
}

enum class HeadType { Ellipsoidal, Hemispherical, Torispherical };

struct HeadGeom {
    HeadType type;
    const char* name;
    double vol_coeff;   // inside volume = coeff · D³
    double depth_frac;  // inside dish depth = frac · D
    const char* formula;
};

// Standard F&D: crown L = D, knuckle r = 0.06D → depth = D − √((L−r)² − (D/2−r)²).
const double kToriDepth = 1.0 - std::sqrt(0.94 * 0.94 - 0.44 * 0.44);

bool head_geom(const std::string& name, HeadGeom& g) {
    if (name == "ellipsoidal_2_1") {
        g = {HeadType::Ellipsoidal, "ellipsoidal_2_1", kPi / 24.0, 0.25,
             "UG-32(d) t = PD/(2SE - 0.2P)"};
        return true;
    }
    if (name == "hemispherical") {
        g = {HeadType::Hemispherical, "hemispherical", kPi / 12.0, 0.5,
             "UG-32(f) t = PL/(2SE - 0.2P), L = D/2"};
        return true;
    }
    if (name == "torispherical") {
        g = {HeadType::Torispherical, "torispherical", 0.0809, kToriDepth,
             "UG-32(e) t = 0.885PL/(SE - 0.1P), L = D, r = 0.06L"};
        return true;
    }
    return false;
}

// Pressure thickness (mm) for a head of corroded inside diameter d at p (MPa).
double head_t(const HeadGeom& g, double p, double d, double se) {
    switch (g.type) {
        case HeadType::Ellipsoidal: return p * d / (2.0 * se - 0.2 * p);
        case HeadType::Hemispherical: return p * (d / 2.0) / (2.0 * se - 0.2 * p);
        case HeadType::Torispherical: return 0.885 * p * d / (se - 0.1 * p);
    }
    return 0.0;
}

// Head MAWP (MPa) for available thickness t (mm) on corroded diameter d.
double head_mawp(const HeadGeom& g, double t, double d, double se) {
    switch (g.type) {
        case HeadType::Ellipsoidal: return 2.0 * se * t / (d + 0.2 * t);
        case HeadType::Hemispherical: return 2.0 * se * t / (d / 2.0 + 0.2 * t);
        case HeadType::Torispherical: return se * t / (0.885 * d + 0.1 * t);
    }
    return 0.0;
}

// Present-but-invalid numbers refuse; absent/null keeps the default.
bool read_num(const ojson& p, const char* key, double& out, ojson& err) {
    auto it = p.find(key);
    if (it == p.end() || it->is_null()) return true;
    if (!it->is_number() || !std::isfinite(it->get<double>())) {
        err = jerr("invalid_parameter", std::string(key) + " must be a finite number");
        return false;
    }
    out = it->get<double>();
    return true;
}

bool has_num(const ojson& p, const char* key) {
    auto it = p.find(key);
    return it != p.end() && !it->is_null();
}

// ── External pressure: ASME VIII-2 4.4 buckling rules (Division 2 margins) ──
// All in mm / MPa. sy = yield, ey = modulus at the design temperature.

// 4.4.2 design factor from the predicted inelastic buckling stress.
double buckling_fs(double fic, double sy) {
    if (fic <= 0.55 * sy) return 2.0;
    if (fic < sy) return 2.407 - 0.741 * (fic / sy);
    return 1.667;
}

struct Buckling {
    double fhe = 0, fic = 0, fs = 0, fha = 0, pa = 0;  // MPa
    double mx = 0, ch = 0;                             // cylinders only
};

// 4.4.5.1 cylinder, hoop buckling between lines of support L (outside dia do_).
Buckling cylinder_external(double do_, double t, double l, double sy, double ey) {
    Buckling b;
    const double ro = do_ / 2.0;
    b.mx = l / std::sqrt(ro * t);
    const double mx_long = 2.0 * std::pow(do_ / t, 0.94);
    if (b.mx >= mx_long) b.ch = 0.55 * t / do_;
    else if (b.mx > 13.0) b.ch = 1.12 * std::pow(b.mx, -1.058);
    else if (b.mx > 1.5) b.ch = 0.92 / (b.mx - 0.579);
    else b.ch = 1.0;
    b.fhe = 1.6 * b.ch * ey * t / do_;
    const double r = b.fhe / sy;
    if (r >= 2.439) b.fic = sy;
    else if (r > 0.552) b.fic = 0.7 * sy * std::pow(r, 0.4);
    else b.fic = b.fhe;
    b.fs = buckling_fs(b.fic, sy);
    b.fha = b.fic / b.fs;
    b.pa = 2.0 * b.fha * t / do_;
    return b;
}

// 4.4.7.1 sphere (and formed heads as an equivalent sphere of outside radius ro).
Buckling sphere_external(double ro, double t, double sy, double ey) {
    Buckling b;
    b.fhe = 0.075 * ey * t / ro;
    const double r = b.fhe / sy;
    if (r >= 6.25) b.fic = sy;
    else if (r > 1.6) b.fic = 1.31 * sy / (1.15 + sy / b.fhe);
    else if (r > 0.55) b.fic = 0.18 * b.fhe + 0.45 * sy;
    else b.fic = b.fhe;
    b.fs = buckling_fs(b.fic, sy);
    b.fha = b.fic / b.fs;
    b.pa = 2.0 * b.fha * t / ro;
    return b;
}

// Outside radius of the equivalent sphere for a head of nominal thickness tn:
// hemispherical Do/2; 2:1 ellipsoidal K0·Do with K0 = 0.9 (UG-33(d));
// torispherical the outside crown radius (crown L = D inside, UG-33(e)).
double head_equiv_ro(const HeadGeom& g, double di, double tn) {
    const double do_ = di + 2.0 * tn;
    switch (g.type) {
        case HeadType::Hemispherical: return do_ / 2.0;
        case HeadType::Ellipsoidal: return 0.9 * do_;
        case HeadType::Torispherical: return di + tn;
    }
    return do_ / 2.0;
}

ojson buckling_json(const Buckling& b, bool cylinder) {
    ojson o = ojson::object();
    o["allowable_kpa"] = pyround(b.pa * 1000.0, 2);
    o["elastic_buckling_stress_mpa"] = pyround(b.fhe, 2);
    o["inelastic_buckling_stress_mpa"] = pyround(b.fic, 2);
    o["design_factor"] = pyround(b.fs, 3);
    o["allowable_hoop_stress_mpa"] = pyround(b.fha, 2);
    if (cylinder) {
        o["mx"] = pyround(b.mx, 3);
        o["ch"] = pyround(b.ch, 5);
    }
    return o;
}

// ── External pressure: ASME VIII-1 UG-28 / UG-33 ──────────────────────────────
// Factor A is geometry. For a cylinder it is the elastic buckling strain behind
// Fig. G: the long-tube value 1.1/(Do/t)^2, or for a shorter shell the
// Windenburg-Trilling strain 1.30(t/Do)^1.5 / (L/Do - 0.45(t/Do)^0.5), with L/Do
// held to Fig. G's 0.05..50 and A capped at 0.1. A sphere or formed head (as its
// equivalent sphere) has A = 0.125/(Ro/t).
//
// Factor B is the material chart (II-D Subpart 3). On the chart's straight
// line B = A·E/2 exactly, and UG-28 states the elastic results in that form.
// The charts themselves are not built in: the caller passes the points of the
// chart for the material and temperature as factor_b_chart [[A, B MPa], ...];
// a value of A left of the first point is on the straight line, right of the
// last point takes the last B (UG-28(c)(1) step 5). Without a chart only the
// straight line is used, and only while A·E stays at or below 0.55·Sy, the
// proportional limit the VIII-2 4.4 rules take for these materials; past it the
// design is refused rather than guessed.
struct Ug28 {
    double a = 0, b = 0, pa = 0;  // A (strain), B (MPa), allowable (MPa)
    bool elastic = true;          // B taken from the straight line
    bool chart_used = false;
    bool needs_chart = false;     // inelastic and no chart given
};

using BChart = std::vector<std::pair<double, double>>;

void ug28_factor_b(Ug28& u, double ey, double sy, const BChart& chart) {
    const double b_line = u.a * ey / 2.0;
    if (!chart.empty()) {
        u.chart_used = true;
        if (u.a <= chart.front().first) { u.b = b_line; return; }
        u.elastic = false;
        if (u.a >= chart.back().first) { u.b = chart.back().second; return; }
        for (std::size_t i = 1; i < chart.size(); ++i) {
            if (u.a > chart[i].first) continue;
            const auto& [a0, b0] = chart[i - 1];
            const auto& [a1, b1] = chart[i];
            const double f = std::log(u.a / a0) / std::log(a1 / a0);
            u.b = b0 * std::pow(b1 / b0, f);
            return;
        }
    }
    u.b = b_line;
    u.needs_chart = u.a * ey > 0.55 * sy;
}

// UG-28(c): cylinder of outside diameter do_, corroded wall t, length L between
// lines of support. s_allow is the allowable stress at temperature for UG-28(c)(2).
Ug28 ug28_cylinder(double do_, double t, double l, double ey, double sy, double s_allow,
                   const BChart& chart) {
    Ug28 u;
    const double dot = do_ / t;
    const double ld = std::clamp(l / do_, 0.05, 50.0);
    const double a_long = 1.1 / (dot * dot);
    const double den = ld - 0.45 * std::sqrt(1.0 / dot);
    const double a_short = den > 0 ? 1.30 * std::pow(1.0 / dot, 1.5) / den : 0.1;
    u.a = dot < 4.0 ? a_long : std::min(std::max(a_long, a_short), 0.1);
    ug28_factor_b(u, ey, sy, chart);
    if (dot >= 10.0) {
        u.pa = 4.0 * u.b / (3.0 * dot);
    } else {
        const double pa1 = (2.167 / dot - 0.0833) * u.b;
        const double s2 = std::min(2.0 * s_allow, 0.9 * sy);
        const double pa2 = 2.0 * s2 / dot * (1.0 - 1.0 / dot);
        u.pa = std::min(pa1, pa2);
    }
    return u;
}

// UG-28(d) sphere; UG-33 formed heads as the equivalent sphere of outside radius ro.
Ug28 ug28_sphere(double ro, double t, double ey, double sy, const BChart& chart) {
    Ug28 u;
    u.a = 0.125 / (ro / t);
    ug28_factor_b(u, ey, sy, chart);
    u.pa = u.b / (ro / t);
    return u;
}

ojson ug28_json(const Ug28& u) {
    ojson o = ojson::object();
    o["allowable_kpa"] = pyround(u.pa * 1000.0, 2);
    o["factor_a"] = pyround(u.a, 8);
    o["factor_b_mpa"] = pyround(u.b, 3);
    o["factor_b_source"] = u.chart_used ? (u.elastic ? "chart straight line (B = A·E/2, left of the "
                                                       "first factor_b_chart point)"
                                                     : "factor_b_chart")
                                        : "straight line B = A·E/2 (A·E <= 0.55·Sy)";
    return o;
}

// ── Nozzle reinforcement, UG-37 (area replacement) ───────────────────────────
// Set-through nozzle, no inward projection, F = 1, E1 = 1 (opening clear of
// any Category A/B seam). tr is the seamless (E = 1) required thickness of the
// shell or head at the opening, t the available (corroded) wall there.
struct NozzleCtx {
    double p = 0;         // calculation pressure, MPa
    double s_v = 0;       // vessel allowable at design temp, MPa
    double ca = 0;        // corrosion allowance, mm
    double di = 0;        // vessel inside diameter (uncorroded), mm
    double t_shell = 0;   // available shell wall (nominal − CA), mm
    double t_head = 0;    // available head wall (nominal − CA), mm
    double temp_c = 0;
    HeadGeom head{};
    // External pressure (0 = none): the wall UG-28/UG-33 needs at the opening, and the
    // neck wall, as a long tube, for a neck of outside diameter od.
    double pe = 0;        // MPa
    double tr_shell_ext = 0, tr_head_ext = 0;  // mm
    std::function<double(double od)> trn_ext;  // mm
};

// Table UG-45: 87.5 % of the standard pipe wall (ASME B36.10M) of the size at or above od, mm.
double ug45_table_wall(double od) {
    static const std::vector<std::pair<double, double>> k = {
        {10.3, 1.73},  {13.7, 2.24},  {17.1, 2.31},  {21.3, 2.77},  {26.7, 2.87},  {33.4, 3.38},
        {42.2, 3.56},  {48.3, 3.68},  {60.3, 3.91},  {73.0, 5.16},  {88.9, 5.49},  {101.6, 5.74},
        {114.3, 6.02}, {141.3, 6.55}, {168.3, 7.11}, {219.1, 8.18}, {273.0, 9.27}};
    for (const auto& [d, t] : k)
        if (od <= d + 0.5) return 0.875 * t;
    return 0.875 * 9.53;  // DN 300 and larger
}

// The least wall t for which allowable(t) reaches pe; allowable rises with t.
double wall_for_external(double pe, double t_max, const std::function<double(double)>& allowable) {
    double lo = 0.0, hi = t_max;
    for (int i = 0; i < 80; ++i) {
        const double mid = 0.5 * (lo + hi);
        (allowable(mid) < pe ? lo : hi) = mid;
    }
    return hi;
}

ojson size_nozzle(const ojson& n, const NozzleCtx& c, size_t index, ojson& err) {
    if (!n.is_object()) {
        err = jerr("invalid_nozzle", "nozzles[" + std::to_string(index) + "] must be an object");
        return {};
    }
    const std::string tag = "nozzles[" + std::to_string(index) + "]";
    double od = 0, wall = 0, dp = 0, te = 0, leg41 = 0, leg42 = 0, ut = 0;
    if (!has_num(n, "outside_diameter_mm") || !has_num(n, "wall_mm")) {
        err = jerr("invalid_nozzle", tag + " needs outside_diameter_mm and wall_mm (nominal neck wall)");
        return {};
    }
    for (auto [key, ref] : {std::pair<const char*, double*>{"outside_diameter_mm", &od},
                            {"wall_mm", &wall},
                            {"pad_outside_diameter_mm", &dp},
                            {"pad_thickness_mm", &te},
                            {"nozzle_weld_leg_mm", &leg41},
                            {"pad_weld_leg_mm", &leg42},
                            {"mill_undertolerance", &ut}}) {
        if (!read_num(n, key, *ref, err)) {
            err["hint"] = tag + ": " + err.value("hint", std::string());
            return {};
        }
    }
    if (!(od > 0) || !(wall > 0) || wall >= od / 2.0) {
        err = jerr("invalid_nozzle", tag + ": need outside_diameter_mm > 0 and 0 < wall_mm < OD/2");
        return {};
    }
    if (dp < 0 || te < 0 || leg41 < 0 || leg42 < 0 || ut < 0 || ut >= 0.5) {
        err = jerr("invalid_nozzle", tag + ": pad sizes and weld legs must be >= 0, mill_undertolerance in [0, 0.5)");
        return {};
    }
    const bool pad = te > 0;
    if (pad != (dp > 0)) {
        err = jerr("invalid_nozzle", tag + ": a reinforcing pad needs both pad_outside_diameter_mm and pad_thickness_mm");
        return {};
    }
    if (pad && dp <= od) {
        err = jerr("invalid_nozzle", tag + ": pad_outside_diameter_mm must exceed the nozzle outside diameter");
        return {};
    }
    std::string location = "shell";
    if (n.contains("location") && !n["location"].is_null()) {
        if (!n["location"].is_string()) {
            err = jerr("invalid_nozzle", tag + ": location must be 'shell' or 'head'");
            return {};
        }
        location = n["location"].get<std::string>();
    }
    if (location != "shell" && location != "head") {
        err = jerr("invalid_nozzle", tag + ": location must be 'shell' or 'head'");
        return {};
    }
    double s_n = c.s_v;
    std::string nmat;
    if (n.contains("material") && !n["material"].is_null()) {
        if (!n["material"].is_string()) {
            err = jerr("invalid_nozzle", tag + ": material must be a string");
            return {};
        }
        nmat = n["material"].get<std::string>();
        const VesselMaterial* m = find_material(nmat);
        if (m == nullptr) {
            err = jerr("unknown_material", tag + ": material '" + nmat + "' has no Table 1A data here; supported: " +
                                               supported_materials());
            return {};
        }
        if (!allowable_mpa(*m, c.temp_c, s_n, err)) return {};
    }

    const double p = c.p;
    const double tn = wall * (1.0 - ut) - c.ca;                    // available neck wall
    const double d = od - 2.0 * wall + 2.0 * c.ca;                 // corroded finished opening
    const double rn = d / 2.0;
    if (!(tn > 0)) {
        err = jerr("invalid_nozzle", tag + ": wall_mm after mill undertolerance and corrosion allowance is <= 0");
        return {};
    }
    const double d_corr = c.di + 2.0 * c.ca;
    double t = c.t_head;
    const char* tr_basis = "";
    // Seamless wall at the opening for internal pressure q (MPa).
    std::function<double(double q)> wall_for;
    if (location == "shell") {
        wall_for = [&](double q) { return q * (d_corr / 2.0) / (c.s_v - 0.6 * q); };
        t = c.t_shell;
        tr_basis = "UG-27(c)(1), E = 1";
    } else {
        switch (c.head.type) {
            case HeadType::Ellipsoidal:
                wall_for = [&](double q) { return q * 0.9 * d_corr / (2.0 * c.s_v - 0.2 * q); };
                tr_basis = "seamless sphere of radius K1·D, K1 = 0.9 (opening within 0.8D)";
                break;
            case HeadType::Hemispherical:
                wall_for = [&](double q) { return q * (d_corr / 2.0) / (2.0 * c.s_v - 0.2 * q); };
                tr_basis = "UG-32(f), E = 1";
                break;
            case HeadType::Torispherical:
                wall_for = [&](double q) { return q * d_corr / (2.0 * c.s_v - 0.2 * q); };
                tr_basis = "Appendix 1-4(d) with M = 1 (opening in the spherical crown)";
                break;
        }
    }
    const double tr = wall_for(p);
    const double trn = p > 0 ? p * rn / (s_n - 0.6 * p) : 0.0;
    const double fr1 = std::min(s_n / c.s_v, 1.0);
    const double fr2 = fr1;
    const double fr3 = fr1;   // pad and shell are the vessel material
    const double fr4 = 1.0;

    const double a_req = d * tr + 2.0 * tn * tr * (1.0 - fr1);
    auto a1_for = [&](double tr_) {
        const double excess = t - tr_;
        return std::max({d * excess - 2.0 * tn * excess * (1.0 - fr1),
                         2.0 * (t + tn) * excess - 2.0 * tn * excess * (1.0 - fr1), 0.0});
    };
    const double a1 = a1_for(tr);
    auto a2_for = [&](double te_, double trn_) {
        const double neck = std::max(tn - trn_, 0.0);
        return te_ > 0 ? std::min(5.0 * neck * fr2 * t, 2.0 * neck * (2.5 * tn + te_) * fr2)
                       : std::min(5.0 * neck * fr2 * t, 5.0 * neck * fr2 * tn);
    };
    // Reinforcement limit parallel to the wall: max(d, Rn + tn + t) each side of centre.
    const double limit_dia = 2.0 * std::max(d, rn + tn + t);
    auto a5_for = [&](double dp_, double te_) {
        return te_ > 0 ? std::max(std::min(dp_, limit_dia) - d - 2.0 * tn, 0.0) * te_ * fr4 : 0.0;
    };
    const double a2 = a2_for(te, trn);
    const double a41 = leg41 * leg41 * fr3;
    const double a42 = pad ? leg42 * leg42 * fr4 : 0.0;
    const double a5 = a5_for(dp, te);
    const double a_avail = a1 + a2 + a41 + a42 + a5;
    // UG-37(d)(1): under external pressure half the area, with tr the wall UG-28 / UG-33
    // needs there. The neck counts as a long tube, which can only ask for more.
    const double tr_ext = location == "shell" ? c.tr_shell_ext : c.tr_head_ext;
    const double trn_ext = c.pe > 0 && c.trn_ext ? c.trn_ext(od) : 0.0;
    const double a_req_ext = 0.5 * (d * tr_ext + 2.0 * tn * tr_ext * (1.0 - fr1));
    const double a1_ext = c.pe > 0 ? a1_for(tr_ext) : 0.0;
    const double a_avail_ext = a1_ext + a2_for(te, trn_ext) + a41 + a42 + a5;
    const bool area_ok = a_avail >= a_req - 1e-9 && (!(c.pe > 0) || a_avail_ext >= a_req_ext - 1e-9);

    // UG-45: max(ta, tb), tb = min(tb3, max(tb1, tb2)). ta is the neck's own pressure
    // wall, tb1 / tb2 the seamless wall at the opening for the internal / external
    // pressure taken as internal (at least UG-16(b)), tb3 Table UG-45; each plus CA.
    const double tr_e = wall_for(c.pe);
    const double tb12 = std::max({tr, tr_e, kUg16MinMm});
    const double tb3 = ug45_table_wall(od);
    const double t_ug45 = std::max({trn, trn_ext, std::min(tb3, tb12)}) + c.ca;
    const double t_neck_av = wall * (1.0 - ut);
    const bool neck_ok = t_neck_av >= t_ug45 - 1e-9;

    ojson w = ojson::array();
    const double vessel_d = c.di;
    const bool large = vessel_d <= 1524.0 ? (d > vessel_d / 2.0 || d > 508.0)
                                          : (d > vessel_d / 3.0 || d > 1016.0);
    if (large && location == "shell") {
        w.push_back("opening exceeds the UG-36(b)(1) size limits: Appendix 1-7 large-opening rules apply and "
                    "are not evaluated here");
    }
    const double t_nom_wall = t + c.ca;
    const bool exempt = (t_nom_wall <= 10.0 && d <= 89.0) || (t_nom_wall > 10.0 && d <= 60.0);
    if (location == "head" && c.head.type != HeadType::Hemispherical) {
        w.push_back("head opening assumed inside the spherical crown (within 0.8D for a 2:1 head)");
    }
    if (pad && dp > limit_dia + 1e-9) {
        w.push_back("pad extends past the reinforcement limit (" + fmt_f(limit_dia, 1) +
                    " mm diameter); only the area inside it is counted");
    }

    ojson o = ojson::object();
    o["name"] = n.contains("name") && n["name"].is_string() ? n["name"].get<std::string>()
                                                             : "N" + std::to_string(index + 1);
    o["location"] = location;
    if (!nmat.empty()) o["material"] = nmat;
    o["allowable_mpa"] = pyround(s_n, 2);
    o["opening_diameter_mm"] = pyround(d, 3);
    o["tr_mm"] = pyround(tr, 3);
    o["tr_basis"] = tr_basis;
    o["trn_mm"] = pyround(trn, 3);
    o["t_available_mm"] = pyround(t, 3);
    o["tn_available_mm"] = pyround(tn, 3);
    o["area_required_mm2"] = pyround(a_req, 1);
    o["area_available_mm2"] = {{"A1_shell", pyround(a1, 1)}, {"A2_neck", pyround(a2, 1)},
                               {"A41_nozzle_weld", pyround(a41, 1)}, {"A42_pad_weld", pyround(a42, 1)},
                               {"A5_pad", pyround(a5, 1)}, {"total", pyround(a_avail, 1)}};
    if (c.pe > 0) {
        o["external"] = {{"tr_mm", pyround(tr_ext, 3)}, {"trn_mm", pyround(trn_ext, 3)},
                         {"area_required_mm2", pyround(a_req_ext, 1)},
                         {"area_available_mm2", pyround(a_avail_ext, 1)},
                         {"basis", "UG-37(d)(1): half the area, tr from the external-pressure rules"}};
    }
    o["reinforcement_ok"] = area_ok;
    o["ug36_c3_exempt"] = exempt;
    o["neck"] = {{"t_required_ug45_mm", pyround(t_ug45, 3)}, {"t_available_mm", pyround(t_neck_av, 3)},
                 {"standard_wall_mm", pyround(tb3 + c.ca, 3)}, {"ok", neck_ok}};
    o["ok"] = (area_ok || exempt) && neck_ok;

    // A failing opening without a pad: the thinnest standard plate pad of
    // diameter min(2d, limit) that closes the area balance (pad weld not counted).
    if (!area_ok && !pad && !exempt) {
        const double dp_s = std::min(2.0 * d, limit_dia);
        for (double te_s : plate_series()) {
            if (dp_s <= od) break;
            if (te_s > 2.0 * t_nom_wall) break;
            const double total = a1 + a2_for(te_s, trn) + a41 + a5_for(dp_s, te_s);
            const double total_ext = a1_ext + a2_for(te_s, trn_ext) + a41 + a5_for(dp_s, te_s);
            if (total >= a_req && total_ext >= a_req_ext) {
                o["suggested_pad"] = {{"pad_outside_diameter_mm", pyround(dp_s, 0)},
                                      {"pad_thickness_mm", te_s},
                                      {"note", "re-run with this pad and its fillet weld legs to confirm"}};
                break;
            }
        }
        if (!o.contains("suggested_pad")) {
            w.push_back("no pad up to twice the wall thickness closes the area balance: use a thicker neck "
                        "(heavy-wall nozzle) or an insert plate");
        }
    }
    o["warnings"] = w;
    return o;
}

}  // namespace

ojson vessel_size(const ojson& params) {
    if (!params.is_object()) return jerr("invalid_params", "pass a JSON object of vessel parameters");
    ojson err;

    if (!has_num(params, "inner_diameter_mm")) {
        return jerr("missing_inner_diameter", "pass inner_diameter_mm (inside diameter, mm)");
    }
    double di = 0, ltt = 0, vol_req = 0, p_kpa = 0, temp_c = 40.0, ca = 3.0, e = 0.85;
    double rho_fluid = 1000.0, fill = 0.8;
    if (!read_num(params, "inner_diameter_mm", di, err)) return err;
    if (!(di > 0)) return jerr("invalid_inner_diameter", "inner_diameter_mm must be > 0");

    const bool has_len = has_num(params, "tan_tan_length_mm");
    const bool has_vol = has_num(params, "volume_m3");
    if (has_len && has_vol) {
        return jerr("conflicting_length",
                    "pass either tan_tan_length_mm or volume_m3, not both (the other is derived)");
    }
    if (!has_len && !has_vol) {
        return jerr("missing_length", "pass tan_tan_length_mm or volume_m3 (tan-tan length is then solved)");
    }
    if (has_len) {
        if (!read_num(params, "tan_tan_length_mm", ltt, err)) return err;
        if (!(ltt >= 0)) return jerr("invalid_tan_tan_length", "tan_tan_length_mm must be >= 0");
    } else {
        if (!read_num(params, "volume_m3", vol_req, err)) return err;
        if (!(vol_req > 0)) return jerr("invalid_volume", "volume_m3 must be > 0");
    }

    if (!has_num(params, "design_pressure_kpa")) {
        return jerr("missing_design_pressure", "pass design_pressure_kpa (internal gauge pressure at the top, kPa)");
    }
    if (!read_num(params, "design_pressure_kpa", p_kpa, err)) return err;
    if (p_kpa < 0) {
        return jerr("negative_design_pressure",
                    "design_pressure_kpa is the internal gauge pressure (>= 0); give vacuum or other external "
                    "pressure as external_pressure_kpa (full vacuum = 101.3)");
    }
    double p_ext_kpa = 0, l_stiff = 0, sy_in = 0, ey_in = 0;
    if (!read_num(params, "external_pressure_kpa", p_ext_kpa, err)) return err;
    if (p_ext_kpa < 0) return jerr("invalid_external_pressure", "external_pressure_kpa must be >= 0");
    if (!(p_kpa > 0) && !(p_ext_kpa > 0)) {
        return jerr("invalid_design_pressure",
                    "design_pressure_kpa must be > 0, or give external_pressure_kpa for a vacuum-only vessel");
    }
    if (!read_num(params, "stiffener_spacing_mm", l_stiff, err)) return err;
    if (has_num(params, "stiffener_spacing_mm") && !(l_stiff > 0)) {
        return jerr("invalid_stiffener_spacing", "stiffener_spacing_mm must be > 0");
    }
    if (!read_num(params, "yield_mpa", sy_in, err)) return err;
    if (!read_num(params, "elastic_modulus_mpa", ey_in, err)) return err;
    if (has_num(params, "yield_mpa") != has_num(params, "elastic_modulus_mpa") ||
        (has_num(params, "yield_mpa") && !(sy_in > 0 && ey_in > 0))) {
        return jerr("invalid_material_override",
                    "pass both yield_mpa and elastic_modulus_mpa (> 0, at the design temperature) or neither");
    }
    std::string ext_code = "VIII-1";
    if (params.contains("external_code") && !params["external_code"].is_null()) {
        if (!params["external_code"].is_string() ||
            (params["external_code"] != "VIII-1" && params["external_code"] != "VIII-2"))
            return jerr("invalid_external_code", "external_code must be \"VIII-1\" (UG-28, default) or "
                                                 "\"VIII-2\" (4.4 buckling rules)");
        ext_code = params["external_code"].get<std::string>();
    }
    BChart b_chart;
    if (params.contains("factor_b_chart") && !params["factor_b_chart"].is_null()) {
        const ojson& c = params["factor_b_chart"];
        auto bad = [] {
            return jerr("invalid_factor_b_chart",
                        "factor_b_chart must be at least two [A, B_mpa] points read from the II-D Subpart 3 "
                        "external-pressure chart for the material at the design temperature, A strictly "
                        "increasing, A and B > 0");
        };
        if (!c.is_array() || c.size() < 2) return bad();
        for (const ojson& pt : c) {
            if (!pt.is_array() || pt.size() != 2 || !pt[0].is_number() || !pt[1].is_number()) return bad();
            const double a = pt[0].get<double>(), b = pt[1].get<double>();
            if (!(a > 0) || !(b > 0) || !std::isfinite(a) || !std::isfinite(b)) return bad();
            if (!b_chart.empty() && !(a > b_chart.back().first)) return bad();
            b_chart.emplace_back(a, b);
        }
        if (ext_code != "VIII-1")
            return jerr("invalid_factor_b_chart", "factor_b_chart is a UG-28 input; drop it or use "
                                                  "external_code \"VIII-1\"");
    }
    ojson nozzles_in = ojson::array();
    if (params.contains("nozzles") && !params["nozzles"].is_null()) {
        if (!params["nozzles"].is_array()) return jerr("invalid_nozzle", "nozzles must be a list of nozzle objects");
        nozzles_in = params["nozzles"];
    }
    if (!read_num(params, "design_temp_c", temp_c, err)) return err;
    if (!read_num(params, "corrosion_allowance_mm", ca, err)) return err;
    if (ca < 0) return jerr("invalid_corrosion_allowance", "corrosion_allowance_mm must be >= 0");
    if (!read_num(params, "joint_efficiency", e, err)) return err;
    if (!(e > 0 && e <= 1.0)) {
        return jerr("invalid_joint_efficiency",
                    "joint_efficiency must be in (0, 1] (UW-12: 1.0 full RT, 0.85 spot RT, 0.70 none)");
    }
    if (!read_num(params, "fluid_density_kgm3", rho_fluid, err)) return err;
    if (rho_fluid < 0) return jerr("invalid_fluid_density", "fluid_density_kgm3 must be >= 0 (0 = gas service)");
    if (!read_num(params, "fill_fraction", fill, err)) return err;
    if (!(fill >= 0 && fill <= 1.0)) return jerr("invalid_fill_fraction", "fill_fraction must be in [0, 1]");

    std::string mat_name = "SA-516-70";
    if (params.contains("material") && !params["material"].is_null()) {
        if (!params["material"].is_string()) return jerr("invalid_parameter", "material must be a string");
        mat_name = params["material"].get<std::string>();
    }
    const VesselMaterial* mat = find_material(mat_name);
    if (mat == nullptr) {
        return jerr("unknown_material", "material '" + mat_name + "' has no Table 1A data here; supported: " +
                                            supported_materials());
    }

    std::string head_name = "ellipsoidal_2_1";
    if (params.contains("head_type") && !params["head_type"].is_null()) {
        if (!params["head_type"].is_string()) return jerr("invalid_parameter", "head_type must be a string");
        head_name = params["head_type"].get<std::string>();
    }
    HeadGeom head{};
    if (!head_geom(head_name, head)) {
        return jerr("unknown_head_type", "head_type '" + head_name +
                                             "' is not supported; use ellipsoidal_2_1, hemispherical or torispherical");
    }

    std::string orientation = "vertical";
    if (params.contains("orientation") && !params["orientation"].is_null()) {
        if (!params["orientation"].is_string()) return jerr("invalid_parameter", "orientation must be a string");
        orientation = params["orientation"].get<std::string>();
    }
    if (orientation != "vertical" && orientation != "horizontal") {
        return jerr("invalid_orientation", "orientation must be 'vertical' or 'horizontal'");
    }

    double s = 0, s_test = 0;
    if (!allowable_mpa(*mat, temp_c, s, err)) return err;
    if (!allowable_mpa(*mat, std::max(kHydroTempC, mat->t_min_c), s_test, err)) return err;

    // Geometry: inside volume and (if asked) the tan-tan length that yields it.
    const double head_vol_mm3 = head.vol_coeff * di * di * di;
    const double shell_area_mm2 = kPi * di * di / 4.0;
    if (has_vol) {
        const double shell_vol = vol_req * 1e9 - 2.0 * head_vol_mm3;
        if (shell_vol <= 0) {
            return jerr("volume_too_small_for_diameter",
                        "two " + head_name + " heads on ID " + fmt_f(di, 0) + " mm already hold " +
                            fmt_f(2.0 * head_vol_mm3 / 1e9, 4) + " m3 > " + fmt_f(vol_req, 4) +
                            " m3; reduce inner_diameter_mm");
        }
        ltt = shell_vol / shell_area_mm2;
    }
    const double head_depth = head.depth_frac * di;
    const double volume_mm3 = shell_area_mm2 * ltt + 2.0 * head_vol_mm3;

    // UG-22(b) static head: vessel full of the operating fluid, at the bottom.
    const double liquid_h_mm = orientation == "vertical" ? ltt + 2.0 * head_depth : di;
    const double static_kpa = rho_fluid * kG * (liquid_h_mm / 1000.0) / 1000.0;
    const double p_calc = (p_kpa + static_kpa) / 1000.0;  // MPa
    const double se = s * e;

    ojson warnings = ojson::array();

    // ── shell, UG-27(c) ──
    const double r_corr = di / 2.0 + ca;
    if (p_calc > 0.385 * se) {
        return jerr("thick_wall_beyond_ug27",
                    "P = " + fmt_f(p_calc * 1000.0, 1) + " kPa exceeds 0.385SE = " + fmt_f(0.385 * se * 1000.0, 1) +
                        " kPa: the UG-27(c)(1) thin-wall formula is invalid; size with Appendix 1-2 "
                        "thick-shell equations or choose a stronger material / higher joint efficiency");
    }
    const double t_circ = p_calc * r_corr / (se - 0.6 * p_calc);
    const double t_long = p_calc * r_corr / (2.0 * se + 0.4 * p_calc);
    const double t_shell_p = std::max(t_circ, t_long);
    if (t_circ > r_corr / 2.0) {
        return jerr("thick_wall_beyond_ug27",
                    "required shell thickness " + fmt_f(t_circ, 2) + " mm exceeds R/2 = " + fmt_f(r_corr / 2.0, 2) +
                        " mm; UG-27(c)(1) is invalid — use Appendix 1-2");
    }
    if (p_calc > 0.8 * 0.385 * se) {
        warnings.push_back("calculation pressure is " + fmt_f(100.0 * p_calc / (0.385 * se), 0) +
                           "% of the UG-27 thin-wall limit 0.385SE; confirm with Appendix 1-2");
    }
    const double t_shell_req = std::max(t_shell_p, kUg16MinMm) + ca;
    double t_shell_nom = round_plate(t_shell_req);
    if (t_shell_nom < 0) {
        return jerr("plate_beyond_series", "shell needs " + fmt_f(t_shell_req, 2) +
                                               " mm, beyond the 150 mm plate series; reduce diameter or pressure");
    }

    // ── heads, UG-32 ──
    const double d_corr = di + 2.0 * ca;
    if (head.type == HeadType::Hemispherical && p_calc > 0.665 * se) {
        return jerr("thick_head_beyond_ug32",
                    "P exceeds 0.665SE for a hemispherical head; UG-32(f) is invalid — use Appendix 1-3");
    }
    const double t_head_p = head_t(head, p_calc, d_corr, se);
    if (head.type == HeadType::Hemispherical && t_head_p > 0.356 * (d_corr / 2.0)) {
        return jerr("thick_head_beyond_ug32",
                    "hemispherical head thickness exceeds 0.356L; UG-32(f) is invalid — use Appendix 1-3");
    }
    // UG-32: a formed head with t/L below 0.002 can buckle at its knuckle under internal pressure
    // and needs Appendix 1-4(f) as well. Kept at or above that ratio instead (L = crown radius,
    // 0.9D for 2:1).
    const double crown_l = head.type == HeadType::Torispherical ? d_corr : 0.9 * d_corr;
    const double t_head_thin = head.type == HeadType::Hemispherical ? 0.0 : 0.002 * crown_l;
    const double t_head_req = std::max({t_head_p, kUg16MinMm, t_head_thin}) + ca;
    double t_head_nom = round_plate(t_head_req);
    if (t_head_nom < 0) {
        return jerr("plate_beyond_series", "heads need " + fmt_f(t_head_req, 2) +
                                               " mm, beyond the 150 mm plate series; reduce diameter or pressure");
    }

    // ── external pressure / vacuum: VIII-1 UG-28/UG-33 (default) or VIII-2 4.4 ──
    ojson external = nullptr;
    NozzleCtx ctx;
    if (p_ext_kpa > 0) {
        double sy = sy_in, ey = ey_in;
        std::string sy_source = "caller-supplied yield_mpa / elastic_modulus_mpa at the design temperature";
        if (!has_num(params, "yield_mpa")) {
            if (temp_c > kAmbientMaxC) {
                return jerr("external_pressure_needs_material_data",
                            "external-pressure design at " + fmt_f(temp_c, 1) + " °C needs the yield strength and "
                            "modulus at that temperature: pass yield_mpa (II-D Table Y-1) and elastic_modulus_mpa "
                            "(Table TM-1); built-in values cover room temperature only (<= 40 °C)");
            }
            sy = mat->sy_ksi * kKsiToMpa;
            ey = mat->e_msi * kMsiToMpa;
            sy_source = "room-temperature specified minimum yield (material specification) and Table TM-1 "
                        "modulus at 21 °C";
            if (temp_c > kAmbientTableC) {
                warnings.push_back("external-pressure check uses room-temperature yield/modulus (tabulated to 38 °C) "
                                   "at " + fmt_f(temp_c, 1) + " °C; pass yield_mpa/elastic_modulus_mpa for exactness");
            }
        }
        const double pe = p_ext_kpa / 1000.0;
        const double l_ext = has_num(params, "stiffener_spacing_mm") ? l_stiff : ltt + 2.0 * head_depth / 3.0;
        if (!(l_ext > 0)) {
            return jerr("invalid_stiffener_spacing", "the unsupported shell length is zero; pass stiffener_spacing_mm");
        }
        auto next_plate = [](double t) {
            for (double pl : plate_series())
                if (pl > t + 1e-9) return pl;
            return -1.0;
        };
        const bool div1 = ext_code == "VIII-1";
        auto needs_chart = [&](const Ug28& u, const char* part, double tn) {
            return jerr("external_pressure_needs_factor_b_chart",
                        std::string("UG-28 for the ") + part + " at " + fmt_f(tn, 0) + " mm: factor A = " +
                            fmt_f(u.a, 6) + " puts A·E above 0.55·Sy, off the material chart's straight line. "
                            "Pass factor_b_chart, the [A, B MPa] points of the II-D Subpart 3 chart for this "
                            "material at the design temperature, or use external_code \"VIII-2\"");
        };
        const double t_shell_int = t_shell_nom;
        auto shell_b = [&](double tn) { return cylinder_external(di + 2.0 * tn, tn - ca, l_ext, sy, ey); };
        auto shell_u = [&](double tn) {
            return ug28_cylinder(di + 2.0 * tn, tn - ca, l_ext, ey, sy, s, b_chart);
        };
        Buckling bs = shell_b(t_shell_nom);
        Ug28 us = shell_u(t_shell_nom);
        while (div1 ? us.pa < pe : bs.pa < pe) {
            if (div1 && us.needs_chart) return needs_chart(us, "shell", t_shell_nom);
            const double nx = next_plate(t_shell_nom);
            if (nx < 0) {
                return jerr("plate_beyond_series",
                            "no shell plate up to 150 mm carries " + fmt_f(p_ext_kpa, 1) +
                                " kPa external pressure over an unsupported length of " + fmt_f(l_ext, 0) +
                                " mm; add stiffening rings and pass their pitch as stiffener_spacing_mm");
            }
            t_shell_nom = nx;
            bs = shell_b(t_shell_nom);
            us = shell_u(t_shell_nom);
        }
        if (div1 && us.needs_chart) return needs_chart(us, "shell", t_shell_nom);
        // UG-33(a)(1): the head must also hold 1.67·Pe as internal pressure (E = 1).
        const double t_head_ug33 = head_t(head, 1.67 * pe, d_corr, s) + ca;
        const double t_head_int = t_head_nom;
        auto head_b = [&](double tn) { return sphere_external(head_equiv_ro(head, di, tn), tn - ca, sy, ey); };
        auto head_u = [&](double tn) {
            return ug28_sphere(head_equiv_ro(head, di, tn), tn - ca, ey, sy, b_chart);
        };
        Buckling bh = head_b(t_head_nom);
        Ug28 uh = head_u(t_head_nom);
        while ((div1 ? uh.pa < pe : bh.pa < pe) || t_head_nom < t_head_ug33 - 1e-9) {
            if (div1 && uh.needs_chart) return needs_chart(uh, "heads", t_head_nom);
            const double nx = next_plate(t_head_nom);
            if (nx < 0) {
                return jerr("plate_beyond_series", "no head plate up to 150 mm carries " + fmt_f(p_ext_kpa, 1) +
                                                       " kPa external pressure");
            }
            t_head_nom = nx;
            bh = head_b(t_head_nom);
            uh = head_u(t_head_nom);
        }
        if (div1 && uh.needs_chart) return needs_chart(uh, "heads", t_head_nom);
        if (!div1 && (di + 2.0 * t_shell_nom) / (t_shell_nom - ca) > 2000.0) {
            warnings.push_back("shell Do/t > 2000 is outside the VIII-2 4.4.5 buckling rules");
        }
        ctx.pe = pe;
        ctx.tr_shell_ext = wall_for_external(pe, t_shell_nom - ca, [&](double t) {
            return div1 ? shell_u(t + ca).pa : shell_b(t + ca).pa;
        });
        ctx.tr_head_ext = wall_for_external(pe, t_head_nom - ca, [&](double t) {
            return div1 ? head_u(t + ca).pa : head_b(t + ca).pa;
        });
        ctx.trn_ext = [=](double od) {
            return wall_for_external(pe, od / 2.0, [&](double t) {
                return ug28_cylinder(od, t, 50.0 * od, ey, sy, s, b_chart).pa;
            });
        };
        external = ojson::object();
        external["pressure_kpa"] = p_ext_kpa;
        external["code"] = div1 ? "ASME VIII-1 UG-28 / UG-33" : "ASME VIII-2 4.4 (Division 2 design margins)";
        if (div1)
            external["note"] = "Factor A is the closed-form elastic buckling strain behind Fig. G "
                               "(Windenburg-Trilling for short shells, 1.1/(Do/t)^2 for long ones); "
                               "check it against Fig. G of the edition in force before stamping";
        external["unsupported_length_mm"] = pyround(l_ext, 2);
        external["unsupported_length_basis"] = has_num(params, "stiffener_spacing_mm")
                                                   ? "stiffener_spacing_mm"
                                                   : "tan-tan length + 1/3 of each head depth (UG-28(b))";
        external["yield_mpa"] = pyround(sy, 2);
        external["elastic_modulus_mpa"] = pyround(ey, 0);
        external["material_basis"] = sy_source;
        ojson es = div1 ? ug28_json(us) : buckling_json(bs, true);
        if (div1) es["division_2_4_4_allowable_kpa"] = pyround(bs.pa * 1000.0, 2);
        es["t_nominal_mm"] = t_shell_nom;
        es["t_internal_mm"] = t_shell_int;
        es["governed_by_external"] = t_shell_nom > t_shell_int;
        es["formula"] = div1 ? ((di + 2.0 * t_shell_nom) / (t_shell_nom - ca) >= 10.0
                                    ? "UG-28(c)(1) Pa = 4B/(3·Do/t)"
                                    : "UG-28(c)(2) Pa = min((2.167/(Do/t) - 0.0833)·B, 2S/(Do/t)·(1 - 1/(Do/t)))")
                             : "4.4.5.1 Fhe = 1.6·Ch·Ey·t/Do, Pa = 2·Fha·t/Do";
        external["shell"] = es;
        ojson eh = div1 ? ug28_json(uh) : buckling_json(bh, false);
        if (div1) eh["division_2_4_4_allowable_kpa"] = pyround(bh.pa * 1000.0, 2);
        eh["t_nominal_mm"] = t_head_nom;
        eh["t_internal_mm"] = t_head_int;
        eh["t_ug33_a1_mm"] = pyround(t_head_ug33, 3);
        eh["equivalent_sphere_outside_radius_mm"] = pyround(head_equiv_ro(head, di, t_head_nom), 2);
        eh["governed_by_external"] = t_head_nom > t_head_int;
        eh["formula"] = div1 ? "UG-28(d) / UG-33: A = 0.125/(Ro/t), Pa = B/(Ro/t)"
                             : "4.4.7.1 Fhe = 0.075·Ey·t/Ro, Pa = 2·Fha·t/Ro";
        external["heads"] = eh;
        const double pa_s = div1 ? us.pa : bs.pa, pa_h = div1 ? uh.pa : bh.pa;
        external["mawp_external_kpa"] = pyround(std::min(pa_s, pa_h) * 1000.0, 2);
        external["governing"] = pa_s <= pa_h ? "shell" : "heads";
    }

    const double t_shell_av = t_shell_nom - ca;
    const double mawp_shell = std::min(se * t_shell_av / (r_corr + 0.6 * t_shell_av),
                                       2.0 * se * t_shell_av / (r_corr - 0.4 * t_shell_av));
    const double t_head_av = t_head_nom - ca;
    const double mawp_head = head_mawp(head, t_head_av, d_corr, se);
    if (t_head_thin > std::max(t_head_p, kUg16MinMm))
        warnings.push_back("head thickness is set by t/L >= 0.002, which keeps the knuckle clear of "
                           "the thin-head buckling rule of Appendix 1-4(f), not by the UG-32 "
                           "pressure formula (" + fmt_f(t_head_p, 2) + " mm)");
    if (mat->carbon_steel && std::min(t_shell_av, t_head_av) < 2.5)
        warnings.push_back("a wall is under 2.5 mm without its corrosion allowance: UG-16(b)(4) does "
                           "not allow that for carbon steel in compressed air, steam or water service");
    if (mat->carbon_steel && std::max(t_shell_nom, t_head_nom) > 10.0)
        warnings.push_back("carbon steel over 10 mm thick can be brittle well above -29 °C: check the "
                           "minimum design metal temperature against UCS-66 (not evaluated here)");

    // ── MAWP (at the top, net of static head), hydrotest ──
    const bool shell_governs = mawp_shell <= mawp_head;
    const double mawp_kpa = std::min(mawp_shell, mawp_head) * 1000.0 - static_kpa;
    const double lsr = s_test / s;
    const double hydro_kpa = 1.3 * mawp_kpa * lsr;
    const double hydro_bottom_kpa = hydro_kpa + kWaterDensity * kG * (liquid_h_mm / 1000.0) / 1000.0;

    // ── nozzles, UG-37 / UG-45 ──
    ojson nozzles = ojson::array();
    bool nozzles_ok = true;
    if (!nozzles_in.empty()) {
        ctx.p = p_calc;
        ctx.s_v = s;
        ctx.ca = ca;
        ctx.di = di;
        ctx.t_shell = t_shell_av;
        ctx.t_head = t_head_av;
        ctx.temp_c = temp_c;
        ctx.head = head;
        for (size_t i = 0; i < nozzles_in.size(); ++i) {
            ojson nz = size_nozzle(nozzles_in[i], ctx, i, err);
            if (nz.is_null()) return err;
            nozzles_ok = nozzles_ok && nz["ok"].get<bool>();
            nozzles.push_back(std::move(nz));
        }
    }

    // ── masses ──
    const double shell_metal_mm3 = kPi / 4.0 * ((di + 2.0 * t_shell_nom) * (di + 2.0 * t_shell_nom) - di * di) * ltt;
    const double do_head = di + 2.0 * t_head_nom;
    const double head_metal_mm3 = head.vol_coeff * (do_head * do_head * do_head - di * di * di);
    const double steel_kg = (shell_metal_mm3 + 2.0 * head_metal_mm3) * 1e-9 * mat->density_kgm3;
    const double volume_m3 = volume_mm3 * 1e-9;
    const double operating_kg = steel_kg + fill * volume_m3 * rho_fluid;
    const double full_water_kg = steel_kg + volume_m3 * kWaterDensity;

    if (p_kpa < kScopeMinKpa) {
        warnings.push_back("design pressure below 103 kPa (15 psi): outside VIII-1 scope per U-1(c)(2)(h); "
                           "the sizing still applies but code stamping is optional");
    }
    if (mat->carbon_steel && temp_c > kCarbonCreepC) {
        warnings.push_back(std::string(mat->name) +
                           " above 425 °C: allowable is creep-governed and prolonged exposure risks graphitization "
                           "(II-D Table 1A notes)");
    }
    const double slender = ltt / di;
    if (ltt > 0 && (slender < 1.5 || slender > 6.0)) {
        warnings.push_back("tan-tan/ID = " + fmt_f(slender, 2) +
                           " is outside the usual economic range 1.5–6; consider re-proportioning");
    }

    ojson out = ojson::object();
    out["ok"] = true;
    out["code"] = "ASME VIII-1";
    ojson m = ojson::object();
    m["name"] = mat->name;
    m["description"] = mat->description;
    m["allowable_mpa"] = pyround(s, 2);
    m["allowable_test_mpa"] = pyround(s_test, 2);
    m["density_kgm3"] = mat->density_kgm3;
    m["source"] = "ASME BPVC II-D 2023 Table 1A (customary-unit values, linear interpolation)";
    out["material"] = m;
    ojson design = ojson::object();
    design["pressure_kpa"] = p_kpa;
    design["temp_c"] = temp_c;
    design["static_head_kpa"] = pyround(static_kpa, 3);
    design["calc_pressure_kpa"] = pyround(p_calc * 1000.0, 3);
    design["corrosion_allowance_mm"] = ca;
    design["joint_efficiency"] = e;
    design["orientation"] = orientation;
    design["fluid_density_kgm3"] = rho_fluid;
    design["fill_fraction"] = fill;
    out["design"] = design;
    ojson shell = ojson::object();
    shell["inner_diameter_mm"] = di;
    shell["t_pressure_mm"] = pyround(t_shell_p, 3);
    shell["t_required_mm"] = pyround(t_shell_req, 3);
    shell["t_nominal_mm"] = t_shell_nom;
    shell["mawp_kpa"] = pyround(mawp_shell * 1000.0 - static_kpa, 2);
    shell["formula"] = t_circ >= t_long ? "UG-27(c)(1) t = PR/(SE - 0.6P)" : "UG-27(c)(2) t = PR/(2SE + 0.4P)";
    out["shell"] = shell;
    ojson heads = ojson::object();
    heads["type"] = head.name;
    heads["t_pressure_mm"] = pyround(t_head_p, 3);
    if (t_head_thin > 0) heads["t_thin_head_mm"] = pyround(t_head_thin, 3);
    heads["t_required_mm"] = pyround(t_head_req, 3);
    heads["t_nominal_mm"] = t_head_nom;
    heads["mawp_kpa"] = pyround(mawp_head * 1000.0 - static_kpa, 2);
    heads["depth_mm"] = pyround(head_depth, 2);
    heads["volume_each_m3"] = pyround(head_vol_mm3 * 1e-9, 5);
    heads["formula"] = head.formula;
    out["heads"] = heads;
    out["mawp_kpa"] = pyround(mawp_kpa, 2);
    out["governing"] = shell_governs ? "shell" : "heads";
    out["lowest_stress_ratio"] = pyround(lsr, 4);
    out["hydrotest_kpa"] = pyround(hydro_kpa, 2);
    out["hydrotest_bottom_kpa"] = pyround(hydro_bottom_kpa, 2);
    out["volume_m3"] = pyround(volume_m3, 5);
    out["tan_tan_length_mm"] = pyround(ltt, 2);
    out["overall_length_mm"] = pyround(ltt + 2.0 * (head_depth + t_head_nom), 2);
    out["mass_empty_kg"] = pyround(steel_kg, 1);
    out["mass_operating_kg"] = pyround(operating_kg, 1);
    out["mass_full_water_kg"] = pyround(full_water_kg, 1);
    if (!external.is_null()) out["external"] = external;
    if (!nozzles.empty()) {
        out["nozzles"] = nozzles;
        out["nozzles_ok"] = nozzles_ok;
        if (!nozzles_ok) warnings.push_back("one or more nozzles fail UG-37 / UG-45: see nozzles[].ok");
    }
    out["warnings"] = warnings;
    out["hint"] =
        std::string(nozzles.empty() ? "nozzle reinforcement is evaluated when nozzles=[...] is given (UG-37); " : "") +
        "supports (skirt/saddles/legs), wind/seismic, MDMT (UCS-66), stiffening-ring design and head forming "
        "thinning are not evaluated; order heads with minimum thickness after forming >= heads.t_required_mm. "
        "Verify local stresses (nozzle junctions, supports) by FEA: run_fea_static with internal pressure, then "
        "fea_linearize across the wall for VIII-2 Part 5 stress categories";
    out["next_actions"] = ojson::array(
        {"persist the sizing with sim_study_add {type:'vessel', engine:'cpp-industrial', params, results}",
         "size nozzles and connecting lines with piping_route / piping_spec_check"});
    return out;
}

}  // namespace chudware::piping

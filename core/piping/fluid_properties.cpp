// core/piping/fluid_properties.cpp — liquid water from IAPWS-IF97 (density, vapour pressure)
// and IAPWS R12-08 (viscosity); gases from the Lee-Kesler equation of state (density) and
// Sutherland's law with the Jossi-Stiel-Thodos dense-gas term (viscosity).
#include "piping/fluid_properties.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cctype>

namespace chudware::piping {
namespace {

using pyutil::fmt_f;
using pyutil::jerr;
using pyutil::py_float;
using pyutil::py_repr;
using pyutil::pyround;

// Molar mass M (kg/mol), Sutherland viscosity constants (White, "Viscous Fluid Flow" 3rd ed.
// Table 1-2; CRC Handbook; IUPAC 2021 molar masses) and critical temperature (K), pressure (Pa),
// acentric factor and molar volume (m3/mol). Density and viscosity from these are checked
// against NIST Chemistry WebBook tables in core/tests/test_piping.cpp.
struct GasModel { double M, mu_ref, T_ref, S, Tc, Pc, omega, Vc; };
const GasModel* gas_model(const std::string& canon) {
    static const GasModel kAir{0.0289647, 1.716e-5, 273.15, 110.4, 132.53, 3.786e6, 0.0335, 95.7e-6};
    static const GasModel kMethane{0.0160425, 1.024e-5, 273.15, 164.0, 190.564, 4.5992e6, 0.01142, 98.6e-6};
    static const GasModel kNitrogen{0.0280134, 1.663e-5, 273.15, 111.0, 126.192, 3.3958e6, 0.0372, 89.4e-6};
    static const GasModel kCO2{0.0440095, 1.370e-5, 273.15, 222.0, 304.1282, 7.3773e6, 0.22394, 94.1e-6};
    // Pipeline-representative pseudo-gas, G = 0.618: Standing's pseudo-critical point.
    static const GasModel kNaturalGas{0.0179, 1.10e-5, 273.15, 164.0, 202.3, 4.636e6, 0.02, 99.0e-6};
    if (canon == "air") return &kAir;
    if (canon == "methane") return &kMethane;
    if (canon == "nitrogen") return &kNitrogen;
    if (canon == "carbon_dioxide") return &kCO2;
    if (canon == "natural_gas") return &kNaturalGas;
    return nullptr;
}

// Range over which the gas models are offered.
constexpr double kGasTmin = 200.0, kGasTmax = 1000.0, kGasPrMax = 10.0;

// Vapour-phase Z of one Lee-Kesler reference fluid (AIChE Journal 21 (1975) 510): the first
// root met when compressing from the ideal-gas volume.
double lee_kesler_z(double Tr, double Pr, const std::array<double, 12>& c) {
    const auto& [b1, b2, b3, b4, c1, c2, c3, c4, d1, d2, beta, gamma] = c;
    const double B = b1 - b2 / Tr - b3 / (Tr * Tr) - b4 / (Tr * Tr * Tr);
    const double C = c1 - c2 / Tr + c3 / (Tr * Tr * Tr);
    const double D = d1 + d2 / Tr;
    const auto z_of = [&](double V) {
        return 1 + B / V + C / (V * V) + D / std::pow(V, 5) +
               c4 / (Tr * Tr * Tr * V * V) * (beta + gamma / (V * V)) * std::exp(-gamma / (V * V));
    };
    const auto f = [&](double V) { return Pr * V / Tr - z_of(V); };
    double lo = 1.2 * Tr / Pr, hi = lo;
    while (f(lo) > 0 && lo > 0.02) {
        hi = lo;
        lo *= 0.99;
    }
    for (int i = 0; i < 60; ++i) {
        const double mid = 0.5 * (lo + hi);
        (f(mid) > 0 ? hi : lo) = mid;
    }
    return Pr * hi / Tr;
}
double gas_z(const GasModel& g, double T, double P) {
    static constexpr std::array<double, 12> kSimple{
        0.1181193, 0.265728, 0.154790, 0.030323, 0.0236744, 0.0186984,
        0.0, 0.042724, 0.155488e-4, 0.623689e-4, 0.65392, 0.060167};
    static constexpr std::array<double, 12> kReference{
        0.2026579, 0.331511, 0.027655, 0.203488, 0.0313385, 0.0503618,
        0.016901, 0.041577, 0.48736e-4, 0.0740336e-4, 1.226, 0.03754};
    const double Tr = T / g.Tc, Pr = P / g.Pc;
    const double z0 = lee_kesler_z(Tr, Pr, kSimple);
    return z0 + g.omega / 0.3978 * (lee_kesler_z(Tr, Pr, kReference) - z0);
}

// Vapour pressure (Pa) below the critical temperature, Lee-Kesler.
double gas_psat(const GasModel& g, double T) {
    const double Tr = T / g.Tc, ln = std::log(Tr), t6 = std::pow(Tr, 6);
    const double f0 = 5.92714 - 6.09648 / Tr - 1.28862 * ln + 0.169347 * t6;
    const double f1 = 15.2518 - 15.6875 / Tr - 13.4721 * ln + 0.43577 * t6;
    return g.Pc * std::exp(f0 + g.omega * f1);
}

// Sutherland plus the Jossi-Stiel-Thodos dense-gas excess (AIChE Journal 8 (1962) 59).
double gas_mu(const GasModel& g, double T, double rho) {
    const double mu0 = g.mu_ref * std::pow(T / g.T_ref, 1.5) * (g.T_ref + g.S) / (T + g.S);
    const double xi = std::pow(g.Tc, 1.0 / 6) /
                      (std::sqrt(g.M * 1e3) * std::pow(g.Pc / P_ATM, 2.0 / 3));
    const double r = rho / g.M * g.Vc;
    const double s = 0.1023 + r * (0.023364 + r * (0.058533 + r * (-0.040758 + r * 0.0093324)));
    return mu0 + (std::pow(s, 4) - std::pow(0.1023, 4)) / xi * 1e-3;
}

// Liquid water, IAPWS R7-97(2012): region 1 Gibbs energy, valid 273.15-623.15 K up to 100 MPa.
constexpr double kWaterTmax = 623.15, kWaterPmax = 100e6;
double if97_rho1(double T, double P) {
    struct Term { int I, J; double n; };
    static constexpr Term k[] = {  // terms with I = 0 do not enter the volume
        {1, -9, 0.28319080123804e-3},   {1, -7, -0.60706301565874e-3},
        {1, -1, -0.18990068218419e-1},  {1, 0, -0.32529748770505e-1},
        {1, 1, -0.21841717175414e-1},   {1, 3, -0.52838357969930e-4},
        {2, -3, -0.47184321073267e-3},  {2, 0, -0.30001780793026e-3},
        {2, 1, 0.47661393906987e-4},    {2, 3, -0.44141845330846e-5},
        {2, 17, -0.72694996297594e-15}, {3, -4, -0.31679644845054e-4},
        {3, 0, -0.28270797985312e-5},   {3, 6, -0.85205128120103e-9},
        {4, -5, -0.22425281908000e-5},  {4, -2, -0.65171222895601e-6},
        {4, 10, -0.14341729937924e-12}, {5, -8, -0.40516996860117e-6},
        {8, -11, -0.12734301741641e-8}, {8, -6, -0.17424871230634e-9},
        {21, -29, -0.68762131295531e-18}, {23, -31, 0.14478307828521e-19},
        {29, -38, 0.26335781662795e-22}, {30, -39, -0.11947622640071e-22},
        {31, -40, 0.18228094581404e-23}, {32, -41, -0.93537087292458e-25}};
    const double pi = P / 16.53e6, tau = 1386.0 / T;
    double g_pi = 0.0;
    for (const Term& t : k)
        g_pi -= t.n * t.I * std::pow(7.1 - pi, t.I - 1) * std::pow(tau - 1.222, t.J);
    return P / (461.526 * T * pi * g_pi);
}
// Saturation pressure (Pa), IF97 region 4.
double if97_psat(double T) {
    static constexpr double n[] = {0.11670521452767e4,  -0.72421316703206e6, -0.17073846940092e2,
                                   0.12020824702470e5,  -0.32325550322333e7, 0.14915108613530e2,
                                   -0.48232657361591e4, 0.40511340542057e6,  -0.23855557567849,
                                   0.65017534844798e3};
    const double v = T + n[8] / (T - n[9]);
    const double A = v * v + n[0] * v + n[1];
    const double B = n[2] * v * v + n[3] * v + n[4];
    const double C = n[5] * v * v + n[6] * v + n[7];
    return 1e6 * std::pow(2 * C / (-B + std::sqrt(B * B - 4 * A * C)), 4);
}
// Viscosity (Pa·s), IAPWS R12-08 without the critical enhancement (below 2 % here).
double iapws_mu(double T, double rho) {
    struct Term { int i, j; double h; };
    static constexpr Term k[] = {
        {0, 0, 5.20094e-1},  {1, 0, 8.50895e-2},  {2, 0, -1.08374},    {3, 0, -2.89555e-1},
        {0, 1, 2.22531e-1},  {1, 1, 9.99115e-1},  {2, 1, 1.88797},     {3, 1, 1.26613},
        {5, 1, 1.20573e-1},  {0, 2, -2.81378e-1}, {1, 2, -9.06851e-1}, {2, 2, -7.72479e-1},
        {3, 2, -4.89837e-1}, {4, 2, -2.57040e-1}, {0, 3, 1.61913e-1},  {1, 3, 2.57399e-1},
        {0, 4, -3.25372e-2}, {3, 4, 6.98452e-2},  {4, 5, 8.72102e-3},  {3, 6, -4.35673e-3},
        {5, 6, -5.93264e-4}};
    const double Tb = T / 647.096, rb = rho / 322.0;
    const double mu0 = 100 * std::sqrt(Tb) /
                       (1.67752 + 2.20462 / Tb + 0.6366564 / (Tb * Tb) - 0.241605 / (Tb * Tb * Tb));
    double sum = 0.0;
    for (const Term& t : k) sum += t.h * std::pow(1 / Tb - 1, t.i) * std::pow(rb - 1, t.j);
    return 1e-6 * mu0 * std::exp(rb * sum);
}

ojson builtin_props(const std::string& canon, double T, double P) {
    ojson out = ojson::object();
    if (canon == "water") {
        const double Tc = T - T0_C;
        if (Tc < -0.5 || T > kWaterTmax) {
            return jerr("liquid water properties cover 0–350 °C; T=" + fmt_f(Tc, 1) +
                            " °C is out of range",
                        "pass T in kelvin between 273.15 and 623.15");
        }
        T = std::max(T, T0_C);
        if (P > kWaterPmax) return jerr("liquid water properties cover pressures up to 100 MPa");
        const double psat = if97_psat(T);
        if (P < 0.998 * psat) {  // 100 °C at 1 atm counts as liquid
            return jerr("water at " + fmt_f(Tc, 1) + " °C and " + fmt_f(P / 1000, 1) +
                            " kPa absolute is steam, not liquid: its vapour pressure is " +
                            fmt_f(psat / 1000, 1) + " kPa",
                        "pass the line's absolute pressure as P (Pa), above the vapour pressure; "
                        "steam is not modelled");
        }
        const double rho = if97_rho1(T, std::max(P, psat));
        out["rho"] = rho;
        out["mu"] = iapws_mu(T, rho);
        out["pvap"] = psat;
        out["source"] = "IAPWS-IF97 region 1 (rho) and region 4 (pvap); IAPWS R12-08 (mu)";
        return out;
    }
    const GasModel* g = gas_model(canon);
    if (g == nullptr) {
        return jerr("no built-in property model for " + py_repr(canon),
                    "supported: water, air, methane, natural_gas, nitrogen, carbon_dioxide");
    }
    if (T < kGasTmin || T > kGasTmax || P > kGasPrMax * g->Pc) {
        return jerr(canon + " properties cover 200–1000 K up to " +
                        fmt_f(kGasPrMax * g->Pc / 1e6, 0) + " MPa; " + fmt_f(T, 1) + " K and " +
                        fmt_f(P / 1e6, 3) + " MPa is out of range",
                    "pass T in kelvin and P in pascals absolute");
    }
    if (T < g->Tc && P > gas_psat(*g, T)) {
        return jerr(canon + " at " + fmt_f(T - T0_C, 1) + " °C and " + fmt_f(P / 1e6, 2) +
                        " MPa is liquid, not gas: it condenses at " +
                        fmt_f(gas_psat(*g, T) / 1e6, 2) + " MPa",
                    "lower the pressure or raise the temperature; liquefied gas is not modelled");
    }
    const double z = gas_z(*g, T, P);
    const double rho = P * g->M / (z * R_UNIVERSAL * T);
    const double mu = gas_mu(*g, T, rho);
    if (!std::isfinite(rho) || rho <= 0 || !std::isfinite(mu) || mu <= 0)
        return jerr("fluid property calculation overflowed");
    out["rho"] = rho;
    out["mu"] = mu;
    out["pvap"] = nullptr;
    out["source"] = "Lee-Kesler equation of state (rho, Z=" + fmt_f(z, 4) + ", M=" +
                    py_float(g->M) + " kg/mol); Sutherland + Jossi-Stiel-Thodos (mu)";
    out["molar_mass"] = g->M;
    out["Z"] = z;
    return out;
}

}  // namespace

std::string canon_fluid(const std::string& name) {
    std::string key = name;
    // str(name).strip().lower()
    key.erase(key.begin(),
              std::find_if(key.begin(), key.end(),
                           [](unsigned char c) { return !std::isspace(c); }));
    key.erase(std::find_if(key.rbegin(), key.rend(),
                           [](unsigned char c) { return !std::isspace(c); })
                  .base(),
              key.end());
    std::transform(key.begin(), key.end(), key.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    if (key == "water" || key == "h2o") return "water";
    if (key == "air") return "air";
    if (key == "methane" || key == "ch4") return "methane";
    if (key == "natural_gas" || key == "natural gas" || key == "naturalgas" ||
        key == "ng")
        return "natural_gas";
    if (key == "nitrogen" || key == "n2") return "nitrogen";
    if (key == "carbon_dioxide" || key == "carbon dioxide" || key == "co2")
        return "carbon_dioxide";
    return "";
}

GasState gas_state(const std::string& canon, double T, double P) {
    const GasModel* g = gas_model(canon);
    if (g == nullptr) return {};
    const double z = gas_z(*g, T, std::min(P, kGasPrMax * g->Pc));
    return {z, gas_mu(*g, T, P * g->M / (z * R_UNIVERSAL * T))};
}

ojson fluid_properties(const ojson& name, double T, double P, const ojson& prefer) {
    (void)prefer;  // every backend here is the cited built-in model
    const std::string canon =
        name.is_string() ? canon_fluid(name.get<std::string>())
                         : canon_fluid(pyutil::py_str(name));
    if (canon.empty()) {
        return jerr("unknown fluid " + py_repr(name),
                    "supported: water, air, methane, natural_gas, nitrogen, "
                    "carbon_dioxide");
    }
    if (!std::isfinite(T) || T <= 0) {
        return jerr("absolute temperature must be finite and > 0 K (got " +
                        py_float(T) + ")",
                    "pass T in kelvin, e.g. T=293.15 for 20 °C");
    }
    if (!std::isfinite(P) || P <= 0) {
        return jerr("absolute pressure must be finite and > 0 Pa (got " +
                        py_float(P) + ")",
                    "pass P in pascals absolute, e.g. P=101325 for 1 atm");
    }

    ojson props = builtin_props(canon, T, P);
    const std::string backend = "builtin";
    if (props.value("ok", true) == false && props.contains("reason")) {
        return props;  // out-of-range from builtin
    }

    ojson out = ojson::object();
    out["ok"] = true;
    out["name"] = canon;
    out["phase"] = (canon == "water") ? "liquid" : "gas";
    out["T_K"] = pyround(T, 4);
    out["P_Pa"] = pyround(P, 3);
    out["rho"] = props["rho"];
    out["mu"] = props["mu"];
    out["pvap"] = props.value("pvap", ojson(nullptr));
    out["molar_mass"] = props.value("molar_mass", ojson(nullptr));
    if (props.contains("Z")) out["Z"] = props["Z"];
    out["source"] = props["source"];
    out["backend"] = backend;
    return out;
}

ojson resolve_solver_fluid(const ojson& fluid) {
    if (fluid.is_null()) {
        const ojson p = fluid_properties("water", 293.15, P_ATM);
        ojson out = ojson::object();
        out["name"] = "water";
        out["rho"] = p["rho"];
        out["mu"] = p["mu"];
        out["pvap"] = p["pvap"];
        out["phase"] = "liquid";
        out["source"] = p["source"];
        out["backend"] = p["backend"];
        out["T_K"] = 293.15;
        out["P_Pa"] = P_ATM;
        out["molar_mass"] = nullptr;
        return out;
    }
    if (fluid.is_object() && (fluid.contains("rho") || fluid.contains("mu"))) {
        const ojson rho_j = fluid.value("rho", ojson(nullptr));
        const ojson mu_j = fluid.value("mu", ojson(nullptr));
        if (!rho_j.is_number() || !mu_j.is_number() ||
            !std::isfinite(rho_j.get<double>()) ||
            !std::isfinite(mu_j.get<double>()) ||
            rho_j.get<double>() <= 0 || mu_j.get<double>() <= 0) {
            return jerr("custom fluid rho and mu must both be finite numbers > 0",
                        "rho is kg/m3 and dynamic mu is Pa*s");
        }
        for (const char* key : {"pvap", "molar_mass", "T_K", "P_Pa"}) {
            const ojson value = fluid.value(key, ojson(nullptr));
            if (!value.is_null() &&
                (!value.is_number() || !std::isfinite(value.get<double>()))) {
                return jerr(std::string("custom fluid ") + key +
                            " must be a finite number or null");
            }
        }
        if (fluid.value("pvap", ojson(0.0)).is_number() &&
            fluid.value("pvap", ojson(0.0)).get<double>() < 0) {
            return jerr("custom fluid pvap must be >= 0 Pa");
        }
        if (!fluid.value("molar_mass", ojson(nullptr)).is_null() &&
            fluid["molar_mass"].get<double>() <= 0) {
            return jerr("custom fluid molar_mass must be > 0 kg/mol");
        }
        for (const char* key : {"T_K", "P_Pa"}) {
            const ojson value = fluid.value(key, ojson(nullptr));
            if (!value.is_null() && value.get<double>() <= 0) {
                return jerr(std::string("custom fluid ") + key + " must be > 0");
            }
        }
        ojson out = fluid;
        if (!out.contains("name")) out["name"] = "custom";
        if (!out.contains("source")) out["source"] = "caller-supplied rho/mu";
        if (!out.contains("pvap")) out["pvap"] = nullptr;
        if (!out.contains("phase")) out["phase"] = "liquid";
        return out;
    }
    if (fluid.is_object() && fluid.contains("name")) {
        double T = 293.15;
        if (fluid.contains("T") && !fluid["T"].is_null()) {
            if (!fluid["T"].is_number())
                return jerr("fluid T must be a finite number in kelvin");
            T = fluid["T"].get<double>();
        } else if (fluid.contains("T_C") && !fluid["T_C"].is_null()) {
            if (!fluid["T_C"].is_number())
                return jerr("fluid T_C must be a finite number in degrees C");
            T = fluid["T_C"].get<double>() + T0_C;
        }
        double P = P_ATM;
        if (fluid.contains("P") && !fluid["P"].is_null()) {
            if (!fluid["P"].is_number())
                return jerr("fluid P must be a finite absolute pressure in Pa");
            P = fluid["P"].get<double>();
        }
        if (!std::isfinite(T) || !std::isfinite(P))
            return jerr("fluid temperature and pressure must be finite");
        const ojson prefer = fluid.value("prefer", ojson(nullptr));
        const ojson p = fluid_properties(fluid["name"], T, P, prefer);
        if (!p.value("ok", false)) return p;
        ojson out = ojson::object();
        out["name"] = p["name"];
        out["rho"] = p["rho"];
        out["mu"] = p["mu"];
        out["pvap"] = p["pvap"];
        out["phase"] = p["phase"];
        out["source"] = p["source"];
        out["backend"] = p["backend"];
        out["T_K"] = p["T_K"];
        out["P_Pa"] = p["P_Pa"];
        out["molar_mass"] = p["molar_mass"];
        return out;
    }
    return jerr("fluid must be null, {'rho','mu'} or {'name', 'T', 'P'}",
                "e.g. {'name':'air','T':293.15,'P':500000} or "
                "{'rho':998.2,'mu':1.002e-3}");
}

}  // namespace chudware::piping

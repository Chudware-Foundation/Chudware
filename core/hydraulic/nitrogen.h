// core/hydraulic/nitrogen.h — real-gas nitrogen for accumulator sizing.
//
// Benedict-Webb-Rubin equation of state, constants of Cooper & Goldfrank (1967) as printed
// in thermodynamics textbooks. Against the NIST WebBook (223-353 K, 101-301 bar) the
// density is within 1.2 %, and an ideal gas is 10-30 % off in the same range.
#pragma once

#include <cmath>

namespace chudware::hydraulic {

struct Nitrogen {
    // Units: K, kmol/m3, kPa.
    static constexpr double R = 8.314, a = 2.54, A0 = 106.73, b = 0.002328, B0 = 0.04074,
                            c = 7.379e4, C0 = 8.164e5, al = 1.272e-4, g = 0.0053;
    static constexpr double cv0 = 20.8;  // kJ/(kmol K), ideal-gas heat capacity

    static double pressure(double T, double r) {
        const double r2 = r * r, r3 = r2 * r;
        return R * T * r + (B0 * R * T - A0 - C0 / (T * T)) * r2 + (b * R * T - a) * r3 +
               a * al * r3 * r3 + c * r3 / (T * T) * (1.0 + g * r2) * std::exp(-g * r2);
    }
    // Density at a pressure in bar absolute.
    static double density(double T, double p_bar) {
        double lo = 0.0, hi = 40.0;
        for (int i = 0; i < 60; ++i) {
            const double m = 0.5 * (lo + hi);
            (pressure(T, m) < p_bar * 100.0 ? lo : hi) = m;
        }
        return 0.5 * (lo + hi);
    }
    // dT/dr = T (dp/dT) / (r2 cv) along an isentrope.
    static double isentrope_slope(double t, double q) {
        const double q2 = q * q, e = std::exp(-g * q2), t3 = t * t * t;
        const double dpdt = R * q + (B0 * R + 2.0 * C0 / t3) * q2 + b * R * q2 * q -
                            2.0 * c * q2 * q / t3 * (1.0 + g * q2) * e;
        const double cv = cv0 + 6.0 * C0 * q / t3 -
                          6.0 * c / t3 * (1.0 / g - e * (1.0 / g + 0.5 * q2));
        return t * dpdt / (q2 * cv);
    }
    // Temperature after going from density r to r + dr along an isentrope (one RK4 step).
    static double isentrope_step(double T, double r, double dr) {
        const double k1 = isentrope_slope(T, r);
        const double k2 = isentrope_slope(T + 0.5 * dr * k1, r + 0.5 * dr);
        const double k3 = isentrope_slope(T + 0.5 * dr * k2, r + 0.5 * dr);
        const double k4 = isentrope_slope(T + dr * k3, r + dr);
        return T + dr * (k1 + 2.0 * k2 + 2.0 * k3 + k4) / 6.0;
    }
    // Density after expanding from (T, r) to p_bar absolute without heat exchange.
    static double expand_isentropic(double T, double r, double p_bar) {
        const double p = p_bar * 100.0;
        double h = r / 400.0;
        for (int halvings = 0; halvings < 30;) {
            const double t1 = r > h ? isentrope_step(T, r, -h) : T;
            if (r - h <= 0.0 || pressure(t1, r - h) < p) {
                h *= 0.5;
                ++halvings;
                continue;
            }
            T = t1;
            r -= h;
        }
        return r;
    }
};

}  // namespace chudware::hydraulic

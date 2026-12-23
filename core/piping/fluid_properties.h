// core/piping/fluid_properties.h — sourced thermophysical fluid properties.
// Density rho (kg/m3), dynamic viscosity mu (Pa·s) and vapour pressure pvap (Pa) for a named
// fluid at T (K), P (Pa absolute). Liquid water: 273.15-623.15 K, vapour pressure to 100 MPa.
// Gases: 200-1000 K, to ten times the critical pressure, and never past condensation. No value
// is ever fabricated: an unknown fluid or out-of-range state degrades contract-shaped.
#pragma once

#include "piping/pyutil.h"

namespace chudware::piping {

using pyutil::ojson;

inline constexpr double R_UNIVERSAL = 8.314462618;  // J/(mol·K), CODATA 2018
inline constexpr double T0_C = 273.15;              // 0 °C in K
inline constexpr double P_ATM = 101325.0;           // standard atmosphere, Pa
inline constexpr double STD_T = 288.15;             // 15 °C — ISO 13443 standard
inline constexpr double STD_P = P_ATM;

// Compressibility factor and viscosity (Pa·s) of a named gas at T (K), P (Pa absolute); Z = 1 and
// mu = 0 for a name with no gas model. No range check: fluid_properties() does that.
struct GasState { double Z = 1.0, mu = 0.0; };
GasState gas_state(const std::string& canon, double T, double P);

// Canonical fluid name for an alias, or "" when unknown.
std::string canon_fluid(const std::string& name);

// {"ok": true, "name", "phase", "T_K", "P_Pa", "rho", "mu", "pvap",
//  "molar_mass", "Z" (gases), "source", "backend"} or contract-shaped {"ok": false, ...}.
// `prefer` is accepted for interface parity; every backend here is "builtin".
ojson fluid_properties(const ojson& name, double T = 293.15, double P = P_ATM,
                       const ojson& prefer = nullptr);

// Normalise a solver `fluid` argument (null / {rho,mu} / {name,T,P}) into
// {rho, mu, name, source, ...} — or a contract-shaped failure, surfaced
// unchanged by the solver.
ojson resolve_solver_fluid(const ojson& fluid);

}  // namespace chudware::piping

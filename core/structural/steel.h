// Member design strengths to ANSI/AISC 360-16 (LRFD), N, mm and MPa.
//
// Each strength is given only where the section and length fall inside clauses
// this file implements; otherwise it is left empty and the caller must say that
// the check was not made.
#pragma once

#include <optional>

#include <nlohmann/json.hpp>

namespace chudware::structural {

// Unbraced lengths in mm; 0 = not known.
struct SteelLengths {
    double column_major = 0.0, column_minor = 0.0;  // buckling as a column about each axis, K = 1
    double beam = 0.0;   // between braces of the compression flange (Cb = 1); also stops twist
    double shear = 0.0;  // from the largest to zero shear
};

struct SteelStrength {
    double area_mm2 = 0.0, i_major_mm4 = 0.0, i_minor_mm4 = 0.0;
    double yield_n = 0.0;                      // phi Fy Ag
    double yield_major_nmm = 0.0, yield_minor_nmm = 0.0;  // phi Fy S, never exceeds the strength
    std::optional<double> compression_n;       // E3, and E7 for slender walls
    double column_bound_n = 0.0;               // E3 alone: no section is stronger; 0 = length not given
    std::optional<double> bending_major_nmm;   // F2, F3, F7, F8
    std::optional<double> bending_minor_nmm;   // F6, F7, F8
    std::optional<double> shear_major_n;       // G2.1, G4, G5
    std::optional<double> shear_minor_n;       // G6, G4, G5
};

// `section` holds A, Ix, Iy, Sx, Sy and, for shapes with clauses here, "shape":
//   "I"    rolled W or S shape: d, bf, tf, tw, Zx, Zy, J, Cw
//   "box"  rectangular hollow section: d, bf, tw (nominal wall)
//   "tube" round hollow section: d, tw (nominal wall)
//   "rect", "round"  solid bars (compression only)
// Hollow sections are taken as electric-resistance-welded: 0.93 of the nominal
// wall (B4.2).
SteelStrength steel_strength(const nlohmann::json& section, double fy_mpa,
                             const SteelLengths& lengths);

}  // namespace chudware::structural

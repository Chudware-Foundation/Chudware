// Demand/capacity check of one member from the frame solver's results.
//
// Steel: ANSI/AISC 360-16 LRFD (steel.h) with H1-1 interaction and the B1
// amplifier for a member's own bowing. Wood: 2018 NDS ASD (wood.h).
//
// Everything a member needs but does not get here is named in
// CheckResult::missing_checks, and such a member never passes.
#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace chudware::structural {

extern const char* kCheckDisclaimer;  // byte-exact DISCLAIMER

// One member's D/C result (mirrors CheckResult.to_dict()).
struct CheckResult {
    std::string element_id;
    std::string combo;
    double dc_ratio = 0.0;
    bool passed = false;
    std::string governing_limit;
    double dc_axial = 0.0;
    double dc_bending = 0.0;
    double dc_bending_major = 0.0;
    double dc_bending_minor = 0.0;
    double dc_strength = 0.0;
    double dc_shear = 0.0;
    double dc_buckling = 0.0;  // compression / column strength
    std::vector<std::string> missing_checks;

    nlohmann::json to_dict() const;
};

// Yield stress (MPa) of a steel grade the check knows, or 0.
double steel_yield_mpa(const std::string& material);

// Check one analysis row. `section` is what steel.h describes ("shape" may be
// absent), plus "length_major_mm" and "length_minor_mm" (unbraced column length for
// buckling about each axis), "beam_length_mm" (between braces of the compression
// flange) and "shear_length_mm". Whatever cannot be
// checked without them is listed in missing_checks. The row says how sidesway was
// handled: "stability_analysed" or "ends_laterally_supported". `load_duration` is
// the NDS factor CD and only matters for wood.
CheckResult check_member(const nlohmann::json& member_result, const nlohmann::json& section,
                         const std::string& material, double load_duration = 0.9);

}  // namespace chudware::structural

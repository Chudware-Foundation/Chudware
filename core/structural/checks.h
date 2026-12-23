// Demand/Capacity ratio post-processor — C++ port of
// engine_oracle/structural/checks.py: simplified AISC LRFD (steel) and NDS
// ASD (wood) member checks consuming solver output.
//
// Checked, steel (ANSI/AISC 360-16 LRFD): yield under axial force and bending,
// column buckling (E3, member length, K = 1) and web shear of rolled I-shapes
// (G2.1). Checked, wood: reference stresses and the Euler load only.
//
// Everything a member needs but does not get here is named in
// CheckResult::missing_checks, and such a member never passes: lateral-torsional
// buckling, local buckling, sidesway and second-order effects, torsion, and for
// wood the NDS stability, shear and grade/size values.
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
    double dc_shear = 0.0;     // rolled I-shapes, shear along the depth
    double dc_buckling = 0.0;  // compression / column strength
    std::vector<std::string> missing_checks;

    nlohmann::json to_dict() const;
};

double dc_ratio_axial(double force_n, double area_mm2, double fy_mpa, double phi = 0.90);
double dc_ratio_bending(double moment_nmm, double sx_mm3, double fy_mpa, double phi = 0.90);
double dc_ratio_axial_wood(double force_n, double area_mm2, double fc_mpa);
double dc_ratio_bending_wood(double moment_nmm, double sx_mm3, double fb_mpa);

// Design flexural-buckling strength of a steel column with no slender elements,
// ANSI/AISC 360-16 E3, phi = 0.90 (N, mm, MPa).
double steel_column_strength_n(double area_mm2, double radius_of_gyration_mm,
                               double effective_length_mm, double fy_mpa);

// Design shear strength of a rolled I-shape web, ANSI/AISC 360-16 G2.1.
double steel_i_shear_strength_n(double depth_mm, double web_mm, double flange_mm, double fy_mpa);

// Check one analysis row. `section` needs "A" and "Sx"; "Sy", "Ix", "Iy", "E",
// "length_mm", "ends_laterally_supported", "solid" and the rolled I-shape
// dimensions "d", "bf", "tf", "tw" are used when present, and whatever cannot be
// checked without them is listed in missing_checks.
CheckResult check_member(const nlohmann::json& member_result, const nlohmann::json& section,
                         const std::string& material);

}  // namespace chudware::structural

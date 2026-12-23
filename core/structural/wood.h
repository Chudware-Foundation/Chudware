// Sawn-lumber design to the 2018 NDS (allowable stress design), N, mm and MPa.
//
// Reference values: NDS Supplement Tables 4A (2 to 4 in thick) and 4D (5 in and
// thicker), grade No. 2, dry service, normal temperature, not incised.
#pragma once

#include <string>

namespace chudware::structural {

struct WoodValues {
    double fb = 0.0, ft = 0.0, fv = 0.0, fc = 0.0;  // size factor CF included
    double e = 0.0, e_min = 0.0;
};

bool is_wood_material(const std::string& material);

// True for df_no2, spf_no2 and cedar_no2: a species and grade in the tables.
// Any other wood name gets the No. 2 values of its nearest species as an estimate.
bool wood_grade_known(const std::string& material);

// Values for a rectangular piece; the sides may be given in either order.
WoodValues wood_values(const std::string& material, double side_a_mm, double side_b_mm);

struct WoodLoad {
    double tension_n = 0.0, compression_n = 0.0;
    double moment_edge_nmm = 0.0;  // bends the piece across its wide face depth
    double moment_flat_nmm = 0.0;
    double shear_n = 0.0;
};

struct WoodRatios {
    double tension = 0.0, compression = 0.0, bending = 0.0, shear = 0.0, combined = 0.0;
    double cp = 1.0, cl = 1.0;
    double slenderness = 0.0;  // le/d over 50, or RB over 50
};

// `depth` is the wide side. The column lengths are for buckling across the depth and
// across the breadth; `beam_effective_length_mm` is the le of Table 3.3.3; `cd` is the load duration factor.
WoodRatios wood_check(const WoodValues& values, double breadth_mm, double depth_mm,
                      double column_depth_mm, double column_breadth_mm,
                      double beam_effective_length_mm, double cd,
                      const WoodLoad& load);

// Table 3.3.3, footnote 1: any loading of a single span or cantilever.
double wood_beam_effective_length(double unbraced_length_mm, double depth_mm);

}  // namespace chudware::structural

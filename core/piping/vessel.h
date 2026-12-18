// core/piping/vessel.h — ASME Section VIII Division 1 pressure-vessel sizing
// (contract RPC `vessel_size`, contracts/industrial_schema.md). Cylindrical
// shell per UG-27(c)(1)/(c)(2), formed heads per UG-32 (2:1 ellipsoidal,
// hemispherical, standard 6 % torispherical F&D), Section II-D Table 1A
// allowable stresses interpolated in temperature, UG-16(b) minimum
// thickness, corrosion allowance, standard plate rounding, MAWP back-calc
// (governing component, net of static head), UG-99(b) hydrotest, volume and
// masses. Optional external pressure / vacuum per UG-28 / UG-33 (default; Fig. G
// factor A in closed form, factor B from the chart's straight line or a
// caller-supplied factor_b_chart) or the VIII-2 4.4 buckling rules (shell
// 4.4.5.1, heads as equivalent spheres 4.4.7.1), with UG-33(a)(1), and
// nozzle reinforcement per UG-37 area replacement with the UG-45 neck check.
// Pure C++, OCCT-free.
#pragma once

#include "piping/pyutil.h"

namespace chudware::piping {

using pyutil::ojson;

// params: {inner_diameter_mm, tan_tan_length_mm? | volume_m3?,
//          design_pressure_kpa, design_temp_c=40, material="SA-516-70",
//          corrosion_allowance_mm=3, joint_efficiency=0.85,
//          head_type="ellipsoidal_2_1", fluid_density_kgm3=1000,
//          fill_fraction=0.8, orientation="vertical",
//          external_pressure_kpa=0, external_code="VIII-1"|"VIII-2",
//          factor_b_chart?=[[A, B_mpa], ...], stiffener_spacing_mm?, yield_mpa?,
//          elastic_modulus_mpa?, nozzles=[{outside_diameter_mm, wall_mm,
//          location="shell"|"head", pad_outside_diameter_mm?, pad_thickness_mm?,
//          nozzle_weld_leg_mm?, pad_weld_leg_mm?, mill_undertolerance=0,
//          material?, name?}]}
// Success: {ok:true, code:"ASME VIII-1", shell, heads, mawp_kpa,
//           hydrotest_kpa, volume_m3, tan_tan_length_mm, masses, external?,
//           nozzles?, nozzles_ok?, warnings, hint, next_actions}; refusal: {ok:false, reason, hint}.
ojson vessel_size(const ojson& params);

}  // namespace chudware::piping

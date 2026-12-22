// core/hydraulic/solve.h — hydraulic component sizing calculations.
// C++ port of engine_oracle/hydraulic/solve.py: cylinder force/flow/cycle,
// pump displacement/power/torque, accumulator pre-charge (Boyle isothermal),
// valve Kv/Cv flow. Math only, contract-shaped results
// ({"ok": true, ...} / {"ok": false, "reason", "hint"}).
#pragma once

#include "piping/pyutil.h"

namespace chudware::hydraulic {

using pyutil::ojson;

ojson size_cylinder(double bore_mm, double rod_mm, double pressure_bar,
                    double stroke_mm, double velocity_mm_s = 50.0,
                    double efficiency = 0.95, double buckling_length_mm = 0.0);

ojson size_pump(double flow_lpm, double pressure_bar, double efficiency = 0.85,
                double speed_rpm = 1500.0, double vol_efficiency = 0.0);

ojson size_accumulator(double pre_charge_bar, double max_pressure_bar,
                       double min_pressure_bar, double volume_stored_l,
                       double min_temp_c = 20.0, double max_temp_c = 20.0);

ojson valve_flow(double Cv, double pressure_drop_bar, double fluid_sg = 0.87);

}  // namespace chudware::hydraulic

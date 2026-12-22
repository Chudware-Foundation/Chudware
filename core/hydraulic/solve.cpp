// core/hydraulic/solve.cpp — port of engine_oracle/hydraulic/solve.py.
// Physics: cylinder force/flow/area, pump power/pressure, accumulator
// pre-charge, valve Kv flow equation. Hand-calc anchors (from the oracle
// docstrings): 50 mm bore @200 bar → ≈39.27 kN; 10 L/min @200 bar η=0.85 →
// shaft ≈3.922 kW.
#define _USE_MATH_DEFINES  // MSVC needs this before <cmath> for M_PI
#include "hydraulic/solve.h"

#include "hydraulic/nitrogen.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace chudware::hydraulic {
namespace {

using pyutil::jerr;
using pyutil::pyround;
bool all_finite(std::initializer_list<double> values) {
    for (double value : values)
        if (!std::isfinite(value)) return false;
    return true;
}


}  // namespace

ojson size_cylinder(double bore_mm, double rod_mm, double pressure_bar,
                    double stroke_mm, double velocity_mm_s, double efficiency,
                    double buckling_length_mm) {
    if (!all_finite({bore_mm, rod_mm, pressure_bar, stroke_mm, velocity_mm_s, efficiency,
                     buckling_length_mm}))
        return jerr("cylinder sizing inputs must all be finite");
    if (bore_mm <= 0)
        return jerr("bore_mm must be > 0", "typical cylinders 25–500 mm bore");
    if (rod_mm < 0) return jerr("rod_mm must be >= 0", "use 0 for single-acting / rodless");
    if (rod_mm >= bore_mm)
        return jerr("rod_mm must be < bore_mm", "rod diameter must be smaller than bore");
    if (pressure_bar <= 0) return jerr("pressure_bar must be > 0");
    if (stroke_mm <= 0) return jerr("stroke_mm must be > 0");
    if (velocity_mm_s <= 0) return jerr("velocity_mm_s must be > 0");
    if (buckling_length_mm < 0) return jerr("buckling_length_mm must be > 0");
    if (!(0.0 < efficiency && efficiency <= 1.0))
        return jerr("efficiency must be in (0, 1]");

    const double a_bore_m2 = M_PI / 4.0 * std::pow(bore_mm * 1e-3, 2);
    const double a_ann_m2 =
        M_PI / 4.0 * (std::pow(bore_mm * 1e-3, 2) - std::pow(rod_mm * 1e-3, 2));
    const double pressure_pa = pressure_bar * 1e5;
    const double extend_force_kn = a_bore_m2 * pressure_pa * efficiency * 1e-3;
    const double retract_force_kn = a_ann_m2 * pressure_pa * efficiency * 1e-3;
    const double velocity_m_s = velocity_mm_s * 1e-3;
    const double flow_extend_lpm = a_bore_m2 * velocity_m_s * 60.0 * 1000.0;
    const double flow_retract_lpm = a_ann_m2 * velocity_m_s * 60.0 * 1000.0;
    const double cycle_time_s = stroke_mm / velocity_mm_s;
    if (!all_finite({a_bore_m2, a_ann_m2, pressure_pa, extend_force_kn,
                     retract_force_kn, velocity_m_s, flow_extend_lpm,
                     flow_retract_lpm, cycle_time_s})) {
        return jerr("cylinder sizing calculation overflowed");
    }

    ojson out = ojson::object();
    out["ok"] = true;
    out["bore_mm"] = bore_mm;
    out["rod_mm"] = rod_mm;
    out["pressure_bar"] = pressure_bar;
    out["stroke_mm"] = stroke_mm;
    out["velocity_mm_s"] = velocity_mm_s;
    out["efficiency"] = efficiency;
    out["area_bore_cm2"] = pyround(a_bore_m2 * 1e4, 4);
    out["area_annulus_cm2"] = pyround(a_ann_m2 * 1e4, 4);
    out["extend_force_kn"] = pyround(extend_force_kn, 4);
    out["retract_force_kn"] = pyround(retract_force_kn, 4);
    out["flow_extend_lpm"] = pyround(flow_extend_lpm, 4);
    out["flow_retract_lpm"] = pyround(flow_retract_lpm, 4);
    out["cycle_time_s"] = pyround(cycle_time_s, 4);
    // With the pump flow that gives the extend speed, the retracting piston pushes this much
    // out of the cap side: the return line, filter and valve must pass it.
    out["cap_return_flow_lpm"] = pyround(flow_extend_lpm * a_bore_m2 / a_ann_m2, 4);
    ojson warnings = ojson::array();
    if (rod_mm > 0) {
        // Column check of the rod as a pin-ended strut. Pin to pin, an extended cylinder is at
        // least two strokes long; the tube is stiffer than the rod, so using the rod section
        // throughout is on the safe side. Johnson's parabola replaces Euler for short rods.
        constexpr double kE = 206e9, kYield = 355e6, kSafety = 3.5;
        const double d = rod_mm * 1e-3;
        const double len = (buckling_length_mm > 0 ? buckling_length_mm : 2.0 * stroke_mm) * 1e-3;
        const double area = M_PI / 4.0 * d * d;
        const double slender = len / (d / 4.0);
        const double limit = std::sqrt(2.0 * M_PI * M_PI * kE / kYield);
        const double sigma = slender > limit
                                 ? M_PI * M_PI * kE / (slender * slender)
                                 : kYield * (1.0 - 0.5 * std::pow(slender / limit, 2));
        const double push_kn = pressure_pa * a_bore_m2 / 1000.0;
        const double crit_kn = sigma * area / 1000.0;
        const double factor = crit_kn / push_kn;
        ojson buck = ojson::object();
        buck["length_mm"] = pyround(len * 1e3, 3);
        buck["length_assumed"] = !(buckling_length_mm > 0);
        buck["slenderness"] = pyround(slender, 2);
        buck["critical_load_kn"] = pyround(crit_kn, 4);
        buck["push_force_kn"] = pyround(push_kn, 4);
        buck["safety_factor"] = pyround(factor, 3);
        buck["basis"] = "pin-ended solid steel rod, E 206 GPa, yield 355 MPa, Euler/Johnson";
        out["buckling"] = buck;
        if (factor < kSafety)
            warnings.push_back("rod buckling safety factor is " + pyutil::fmt_g(factor, 3) +
                               " over a " + pyutil::fmt_g(len * 1e3, 5) +
                               " mm pin-to-pin length (3.5 is customary); use a thicker rod, "
                               "stiffer mounting or lower pressure");
    }
    out["warnings"] = warnings;
    out["next_actions"] = ojson::array(
        {"confirm pump flow >= flow_extend_lpm to meet velocity target",
         "pass the real extended pin-to-pin length as buckling_length_mm (twice it for a "
         "fixed cylinder with a free rod end)",
         "size the return line and filter for cap_return_flow_lpm"});
    return out;
}

ojson size_pump(double flow_lpm, double pressure_bar, double efficiency,
                double speed_rpm, double vol_efficiency) {
    if (!all_finite({flow_lpm, pressure_bar, efficiency, speed_rpm, vol_efficiency}))
        return jerr("pump sizing inputs must all be finite");
    if (flow_lpm <= 0) return jerr("flow_lpm must be > 0");
    if (pressure_bar <= 0) return jerr("pressure_bar must be > 0");
    if (!(0.0 < efficiency && efficiency <= 1.0))
        return jerr("efficiency must be in (0, 1]");
    if (speed_rpm <= 0) return jerr("speed_rpm must be > 0");
    if (vol_efficiency == 0.0) vol_efficiency = std::max(0.95, efficiency);
    if (!(0.0 < vol_efficiency && vol_efficiency <= 1.0))
        return jerr("vol_efficiency must be in (0, 1]");
    if (vol_efficiency < efficiency)
        return jerr("vol_efficiency must be >= efficiency",
                    "efficiency is the overall figure, volumetric x mechanical");

    // Internal leakage: the pump must sweep more than it delivers.
    const double displacement_cc_rev = flow_lpm * 1000.0 / (speed_rpm * vol_efficiency);
    const double flow_m3s = flow_lpm / 60.0 / 1000.0;
    const double pressure_pa = pressure_bar * 1e5;
    const double power_kw = flow_m3s * pressure_pa / 1000.0;
    const double shaft_power_kw = power_kw / efficiency;
    const double omega_rad_s = 2.0 * M_PI * speed_rpm / 60.0;
    const double torque_nm = shaft_power_kw * 1000.0 / omega_rad_s;
    if (!all_finite({displacement_cc_rev, flow_m3s, pressure_pa, power_kw,
                     shaft_power_kw, omega_rad_s, torque_nm})) {
        return jerr("pump sizing calculation overflowed");
    }

    ojson out = ojson::object();
    out["ok"] = true;
    out["flow_lpm"] = flow_lpm;
    out["pressure_bar"] = pressure_bar;
    out["efficiency"] = efficiency;
    out["vol_efficiency"] = vol_efficiency;
    out["speed_rpm"] = speed_rpm;
    out["displacement_cc_rev"] = pyround(displacement_cc_rev, 4);
    out["hydraulic_power_kw"] = pyround(power_kw, 4);
    out["shaft_power_kw"] = pyround(shaft_power_kw, 4);
    out["torque_nm"] = pyround(torque_nm, 4);
    out["next_actions"] = ojson::array(
        {"select a pump with displacement_cc_rev >= computed value",
         "verify motor shaft power >= shaft_power_kw"});
    return out;
}

ojson size_accumulator(double pre_charge_bar, double max_pressure_bar,
                       double min_pressure_bar, double volume_stored_l, double min_temp_c,
                       double max_temp_c) {
    if (!all_finite({pre_charge_bar, max_pressure_bar, min_pressure_bar, volume_stored_l,
                     min_temp_c, max_temp_c}))
        return jerr("accumulator sizing inputs must all be finite");
    if (pre_charge_bar <= 0) return jerr("pre_charge_bar must be > 0");
    if (min_pressure_bar <= 0) return jerr("min_pressure_bar must be > 0");
    if (max_pressure_bar <= 0) return jerr("max_pressure_bar must be > 0");
    if (volume_stored_l <= 0) return jerr("volume_stored_l must be > 0");
    if (!(pre_charge_bar < min_pressure_bar)) {
        return jerr("pre_charge_bar must be < min_pressure_bar",
                    "nitrogen pre-charge pressure must be below the minimum working "
                    "pressure");
    }
    if (!(min_pressure_bar < max_pressure_bar))
        return jerr("min_pressure_bar must be < max_pressure_bar");
    if (max_pressure_bar > 700.0)
        return jerr("max_pressure_bar must be <= 700", "outside the nitrogen gas data used");
    if (!(-50.0 <= min_temp_c && min_temp_c <= max_temp_c && max_temp_c <= 120.0))
        return jerr("temperatures must satisfy -50 <= min_temp_c <= max_temp_c <= 120");

    // Charged slowly at the gas temperature, then discharged without heat exchange (a fast
    // stroke): the smallest usable volume, so the safe size. Real-gas nitrogen, absolute
    // pressures, pre-charge set at 20 C.
    constexpr double kAtm = 1.01325, kZero = 273.15;
    using N2 = Nitrogen;
    const double filled = N2::density(20.0 + kZero, pre_charge_bar + kAtm);
    double fast = 0.0, slow = 0.0;
    for (const double tc : {min_temp_c, max_temp_c}) {
        const double T = tc + kZero;
        const double r2 = N2::density(T, max_pressure_bar + kAtm);
        const double r1 = N2::density(T, min_pressure_bar + kAtm);
        if (r1 <= filled)
            return jerr("pre-charge reaches min_pressure_bar at max_temp_c",
                        "the bladder would empty before the minimum pressure; lower "
                        "pre_charge_bar");
        const double ra = N2::expand_isentropic(T, r2, min_pressure_bar + kAtm);
        slow = std::max(slow, volume_stored_l / (filled * (1.0 / r1 - 1.0 / r2)));
        fast = std::max(fast, volume_stored_l / (filled * (1.0 / ra - 1.0 / r2)));
    }
    if (!all_finite({fast, slow})) return jerr("accumulator sizing calculation overflowed");

    ojson out = ojson::object();
    out["ok"] = true;
    out["pre_charge_bar"] = pre_charge_bar;
    out["min_pressure_bar"] = min_pressure_bar;
    out["max_pressure_bar"] = max_pressure_bar;
    out["volume_stored_l"] = volume_stored_l;
    out["min_temp_c"] = min_temp_c;
    out["max_temp_c"] = max_temp_c;
    out["total_volume_l"] = pyround(fast, 4);
    out["isothermal_volume_l"] = pyround(slow, 4);
    out["pressure_ratio"] = pyround(max_pressure_bar / pre_charge_bar, 4);
    out["assumption"] =
        "total_volume_l: slow charge, fast (adiabatic) discharge; isothermal_volume_l holds "
        "only when both take many minutes. Real-gas nitrogen, pre-charge set at 20 C";
    out["next_actions"] = ojson::array(
        {"select accumulator with total_volume_l >= computed value",
         "give min_temp_c / max_temp_c if the gas does not stay near 20 C"});
    return out;
}

ojson valve_flow(double Cv, double pressure_drop_bar, double fluid_sg) {
    if (!all_finite({Cv, pressure_drop_bar, fluid_sg}))
        return jerr("valve sizing inputs must all be finite");
    if (Cv <= 0) return jerr("Cv must be > 0", "typical control valves 0.1–500 Cv");
    if (pressure_drop_bar <= 0) return jerr("pressure_drop_bar must be > 0");
    if (fluid_sg <= 0)
        return jerr("fluid_sg must be > 0", "hydraulic oil ≈ 0.87; water = 1.0");

    const double kv = Cv * 0.865;
    const double flow_m3h = kv * std::sqrt(pressure_drop_bar / fluid_sg);
    const double flow_lpm = flow_m3h * 1000.0 / 60.0;
    if (!all_finite({kv, flow_m3h, flow_lpm}))
        return jerr("valve sizing calculation overflowed");

    ojson out = ojson::object();
    out["ok"] = true;
    out["Cv"] = Cv;
    out["Kv"] = pyround(kv, 4);
    out["pressure_drop_bar"] = pressure_drop_bar;
    out["fluid_sg"] = fluid_sg;
    out["flow_m3h"] = pyround(flow_m3h, 4);
    out["flow_lpm"] = pyround(flow_lpm, 4);
    out["next_actions"] =
        ojson::array({"confirm valve Cv rating meets or exceeds required flow at design dP"});
    return out;
}

}  // namespace chudware::hydraulic

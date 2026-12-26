// core/mechanical/welds.h — what welding does to the metal beside it, and weld strength.
// Units: mm, N, MPa, degrees C, kJ/mm. Shared by the weld calculators and study.welds in the FEA.
#pragma once

#include <string>

#include "mechanical/design_calc.h"

namespace chudware {
namespace mechanical {

// The heat-affected zone (HAZ): the strip beside a weld that got hot enough to change. Its
// strength is a published design value where there is one and an estimate everywhere else;
// `estimated` and `basis` say which, and every caller passes them on.
struct HazStrength {
    double yield = 0.0, ultimate = 0.0;
    double critical_c = 727.0;  // the metal is changed where it got hotter than this
    double melting_c = 1500.0;
    double heat_capacity = 0.0044;  // J/(mm^3 K)
    double filler = 482.0;          // tensile strength of the usual filler for this metal, MPa
    bool aluminum = false;
    bool estimated = true;
    bool weldable = true;       // false: do not join this with an ordinary arc weld
    std::string basis;          // where the strength comes from
    std::string caution;        // what a welder must know; empty when there is nothing special
};
// `process` is mig, tig or stick.
HazStrength haz_strength(const CalcMaterial& m, double thickness, const std::string& process);

double arc_efficiency(const std::string& process);
// Arc heat of a single-pass fillet weld with this leg.
double fillet_heat_input(double leg);
// Hottest the metal gets `y` mm from the edge of the melted zone.
double peak_temperature(const HazStrength& s, double net_heat, double thickness, double start_c, double y);
// Width of the changed strip, measured from the edge of the melted zone.
double haz_width(const HazStrength& s, double net_heat, double thickness, double start_c);
// Distance from the weld's own line inside which the metal is taken as softened.
double haz_reach(const HazStrength& s, double leg, double thickness, const std::string& process);

// Fatigue of welds in steel and aluminum, IIW-1823-07. A class is the stress range that nearly all such welds take
// for 2 million cycles, MPa.
struct WeldLife {
    double cycles;
    double endures_mpa;  // the range for 10 million cycles
};
WeldLife weld_life(double fatigue_class, double range_mpa);
struct WeldClasses {
    double edge;        // by the structural stress, table 3.3
    double lengthwise;  // a load along the weld, detail 323
    double throat;      // by the stress in the weld itself, detail 414
};
WeldClasses weld_structural_classes(bool aluminum, bool butt);

inline constexpr double kThroat = 0.707;         // throat / leg of an equal-leg fillet weld
inline constexpr double kWeldAllowed = 0.30;     // of the filler's strength (AWS D1.1; Shigley Table 9-4)
inline constexpr double kBaseShearAllowed = 0.40;  // of yield, shear beside a fillet weld
inline constexpr double kBasePullAllowed = 0.60;   // of yield, across a butt weld

}  // namespace mechanical
}  // namespace chudware

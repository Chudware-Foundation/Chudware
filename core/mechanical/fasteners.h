// core/mechanical/fasteners.h — thread and grade tables, bolted-joint mechanics.
// Units: mm, N, MPa. Shigley = Shigley's Mechanical Engineering Design, 10th ed., Ch. 8.
#pragma once

#include <array>
#include <string>
#include <vector>

#include "mechanical/design_calc.h"

namespace chudware {
namespace mechanical {

struct ThreadSize {
    std::string name;       // "M10", "3/8-16"
    bool inch = false;
    double d = 0.0;         // nominal diameter
    double pitch = 0.0;
    double across_flats = 0.0;
    double bearing_d = 0.0; // washer-face diameter under a hex head
    double clearance = 0.0; // normal-fit hole
    double nut_height = 0.0;
    double washer_od = 0.0, washer_t = 0.0;
    bool common = true;     // easy to buy; what the bolt picker offers

    double tensile_area() const;  // ISO 898-1 / ASME B1.1
    double pitch_d() const { return d - 0.649519 * pitch; }
    double minor_d() const { return d - 1.226869 * pitch; }
    double shank_area() const;
    double tap_drill() const { return d - pitch; }
    double thread_length(double bolt_length) const;  // standard thread length of a bolt this long
};

struct BoltGrade {
    std::string id, label;
    bool inch = false;
    double proof = 0.0, yield = 0.0, ultimate = 0.0;
    double endurance = 0.0;       // fully corrected, rolled threads (Shigley Table 8-17)
    bool endurance_estimated = false;
    double E = 205000.0;
    double cost = 1.0;            // relative, for ranking only
    bool stainless = false;
};

const std::vector<ThreadSize>& thread_sizes();       // coarse series
ThreadSize find_thread(const std::string& text);     // "M10", "M10x1.25", "1/4-28", "#10-24"
// Strength depends on size for 8.8 and SAE 2, so the diameter is part of the question.
BoltGrade find_grade(const std::string& id, double d_mm);
// The common metric bolt for a clearance hole, or for a tapped hole when that is not zero.
// Empty when the hole is smaller than M3 or larger than any in the table.
std::string bolt_for_hole(double clearance_mm, double tapped_mm);
double standard_bolt_length(double at_least, bool inch);

struct JointLayer {
    double t = 0.0, E = 0.0;
};
// Clamped-part stiffness, 30 degree pressure cones from both ends (Shigley Eq. 8-19..8-22).
double member_stiffness(const std::vector<JointLayer>& layers, double d, double bearing_d);
// Bolt stiffness of unthreaded plus threaded grip (Shigley Eq. 8-17).
double bolt_stiffness(const ThreadSize& s, double E, double grip, double unthreaded);
double thread_endurance(double d);  // MPa each way, whatever the grade and preload (VDI 2230)
// Cycles until a thread cracks whose stress swings by `swing` each way, when it stands `endurance` for ever (VDI 2230). Smaller
// swings count too, which matters where larger ones come between them.
inline constexpr double kThreadKnee = 2e6;
double thread_life(double endurance, double swing);

// Shear engagement needed for a tapped thread to outlast `bolt_force` (Shigley 8-5; von Mises).
double strip_engagement(double d, double bolt_force, double tapped_yield);

}  // namespace mechanical
}  // namespace chudware

// core/cam/sheet_metal.h — sheet-metal manufacturing from a developed blank: the
// cutting setup for a laser / plasma / waterjet table and the press-brake bend plan.
//
// OCCT-FREE. The blank arrives as plain data (aicad.sheet_flat/1, see contracts/cam.md):
// the flat outline and holes in the flat XY frame with the sheet at Z = 0..thickness,
// plus one record per bend (centreline, fold side, angle, inner radius, allowance). The
// OCCT adapter (cam/sheet_extract.cpp) produces it from a part's flat pattern; tests and
// agents can also hand it over directly.
//
// Bend math (all mm / degrees, bend angle 0 = flat, 90 = square):
//   OSSB = (R + T) * tan(angle / 2)        outside setback
//   BD   = 2 * OSSB - BA                   bend deduction
//   k    = (BA / angle_rad - R) / T        neutral-fibre position the allowance implies
// Press-brake rules of thumb used by the planner (each one is reported with the plan):
//   air-bend force F = 1.33 * UTS * L * T^2 / V   (N, with UTS in MPa, lengths in mm)
//   V-die opening 6..12 x T; the air-bent inner radius is about 0.16 * V
//   minimum flange (outside dimension) = min_flange_factor * V, default 0.7
#pragma once

#include <string>
#include <vector>

#include "cam/model.h"

namespace chudware {
namespace cam {
namespace sheet {

// One bend of the developed blank, in the flat frame.
struct FlatBend {
    std::string id;            // "B1", "B2", ... in blank order
    std::string feature_id;    // the sheet-metal feature that made the bend ("" unknown)
    Vec2 p0, p1;               // bend centreline (middle of the bend zone), p0 -> p1
    bool up = true;            // the flange folds toward +Z of the flat frame
    double angle = 90.0;       // bend angle (deg), 0 < angle <= 180
    double inner_radius = 0.0; // mm
    double allowance = 0.0;    // developed length of the bend zone (mm)
};

struct FlatBlank {
    double thickness = 0.0;
    std::string material;      // material key as authored ("" unknown)
    std::string cam_material;  // CuttingDB material id for feeds ("" -> steel_mild)
    double uts_mpa = 0.0;      // ultimate tensile strength (0 unknown)
    Path2 outer;               // CCW
    std::vector<Path2> holes;  // CW
    std::vector<FlatBend> bends;

    // Throws std::invalid_argument naming the bad field.
    static FlatBlank from_json(const json&);
    json to_json() const;      // aicad.sheet_flat/1, with the derived bend math filled in
};

double outside_setback(double angle_deg, double inner_radius, double thickness);
double bend_deduction(double angle_deg, double inner_radius, double thickness, double allowance);
double k_factor(double angle_deg, double inner_radius, double thickness, double allowance);

// ── cutting setup ────────────────────────────────────────────────────────────
struct CutOptions {
    MachineKind process = MachineKind::Laser;  // Laser | Plasma | Waterjet
    double margin = 10.0;      // stock = blank bbox grown by this on every side (mm)
    bool etch_bends = false;   // add a low-power marking pass along the bend lines
    double kerf = -1.0;        // < 0: the process default
    int tool_number = 1;
};

// The cutting setup for one blank: a 2D-head machine, a sheet stock, the head tool and
// up to three Cut2D operations (holes inside-compensated first, then the outline
// outside-compensated, then the optional bend-line etch). Ids are left empty.
struct CutSetup {
    Setup setup;
    Tool head;
};
// The cut-head post dialect a new sheet-metal job uses for `process`: grbl_laser,
// mach3_plasma (Z pierce and cut heights, like the setup's) or waterjet.
const char* default_post(MachineKind process);

CutSetup cut_setup(const FlatBlank&, const CutOptions&);

// ── press-brake bend plan ────────────────────────────────────────────────────
// options (all optional): {punch:{height, tip_angle_deg, body_width, profile?},
// die:{v_opening, angle_deg, width, height, profile?}, min_flange_factor,
// press:{max_force_kn, max_length, backgauge_min, backgauge_max}, uts_mpa,
// max_search}. Returns aicad.bend_plan/1 (contracts/cam.md). Throws
// std::invalid_argument on malformed options.
json bend_plan(const FlatBlank&, const json& options);

}  // namespace sheet
}  // namespace cam
}  // namespace chudware

// core/mechanical/mechanical.h — AGMA spur-gear tooth stress + ISO 281 bearing life
// (C++ port of engine_oracle/mechanical/{gear_check,bearing_life}.py).
// Clean-room re-implementation of equations published in open textbooks
// (Shigley's Mechanical Engineering Design, 10th ed., Ch. 14 / Ch. 11) — not a copy
// of AGMA 2001-D04 or ISO 281:2007. PURE: no OCCT, no doc/agent linkage. Envelopes
// byte-identical to services/mcp/mechanical_tools.py.
#pragma once

#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace chudware {
namespace mechanical {

using nlohmann::json;

// Thrown with the exact message of the Python oracle's ValueError.
struct MechError : std::runtime_error { using std::runtime_error::runtime_error; };

// Shared disclaimer (gear_check.py is the single source; byte-exact).
extern const char* const kDisclaimer;

// gear_check: AGMA bending (Shigley Eq. 14-15) + contact (Eq. 14-16) stress, SI
// (mm, N, MPa). Required keys: Wt, module, face_width, pitch_diameter, J, I.
// Optional: Ko/Kv/Ks/Km/KB/Cf (default 1.0), Cp (default 191.0),
// allowable_bending_stress / allowable_contact_stress (null/absent -> SF null).
// Returns {"sigma_bending_MPa","sigma_contact_MPa","SF_bending","SF_contact",
// "SF_contact_load" (its square, the margin on load),"notes","disclaimer"} — raw doubles, unrounded.
// With mate_teeth (teeth of the larger gear) it adds contact_ratio and min_pinion_teeth for standard
// 20 degree full-depth teeth; the pinion's own count is pitch_diameter / module. Otherwise both are null.
// Throws MechError on non-positive geometry/factors/load.
json gear_check(const json& params);

// Two standard 20 degree full-depth spur gears (addendum 1 module) in mesh, pinion_teeth <= gear_teeth.
struct SpurMesh {
    double contact_ratio;     // tooth pairs sharing the load on average, without the part lost to interference
    double min_pinion_teeth;  // fewer at this ratio and the gear tips dig into the pinion (Shigley Eq. 13-11)
};
SpurMesh spur_mesh(int pinion_teeth, int gear_teeth);

// bearing_life: ISO 281 L10 = (C/P)^p million revs; L10h = 1e6/(60*n)*L10.
// Required: C, Fr. Optional: Fa (0), n_rpm (1000), bearing_type ("ball"|"roller"),
// bearing_designation (""). C is NEVER looked up — supply the datasheet value.
// With an axial load, give X and Y from the datasheet, or C0 for a deep-groove ball bearing so
// they are computed; otherwise it throws rather than leave Fa out. P is never less than Fr.
// Throws MechError on C<=0 / no load or a negative one / unknown type / P<=0 / n_rpm<=0.
json bearing_life(const json& params);

// Equivalent load of a deep-groove ball bearing with normal clearance (ISO 281 factors as in
// Shigley Table 11-1, Fa/C0 without f0). Fr, Fa and C0 in one unit.
struct DeepGrooveLoad { double P, X, Y, e; };
DeepGrooveLoad deep_groove_load(double Fr, double Fa, double C0);

// Classical laminate theory and flat panel planning. See contracts/composite.md.
json composite_layup(const json& params);

// ---- single dispatch entry ------------------------------------------------------
// Owns "gear_check", "bearing_life", "composite_layup", "design_calc" and "design_calc_list"
// (design_calc.h). Returns false when the method is not ours.
// The result envelope is the MCP wrapper's {"ok":true, **to_dict()}; oracle
// ValueErrors land as _err()'s {"ok":false,"error"} (no code). Missing/untyped
// required params land as {"ok":false,"error","code":"invalid_input"}. `err` stays
// empty.
bool call(const std::string& method, const json& params, json& result, std::string& err);

}  // namespace mechanical
}  // namespace chudware

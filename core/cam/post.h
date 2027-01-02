// core/cam/post.h — the post-processor: a data-driven NC dialect model + the
// engine that renders a Setup's toolpaths into a controller-specific G-code/M-code
// program. Dialects (GRBL, LinuxCNC, Fanuc, Haas, Mach3, Marlin, Siemens 840D,
// Centroid/Tormach) are PostConfig presets authored clean-room from public G-code
// references — no vendor posts are copied.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "cam/model.h"

namespace chudware {
namespace cam {

// Number formatting for one axis/word class.
struct NumFmt {
    int decimals = 3;
    bool trailing_zeros = true;   // 1.500 vs 1.5
    bool leading_zero = true;     // 0.5 vs .5
    bool plus_sign = false;       // +1.5
};

// A controller dialect. Everything the engine needs to format output is here, so
// adding a controller is data, not code.
struct PostConfig {
    std::string id;            // "grbl", "fanuc", ...
    std::string name;
    std::string description;

    // program framing
    bool program_numbers = false;   // O1234 program id
    bool sequence_numbers = false;  // N10 N20 line numbers
    int seq_start = 10, seq_inc = 10;
    bool percent_wrap = false;      // leading/trailing '%'
    std::string comment_open = "(";
    std::string comment_close = ")";
    bool comments_allowed = true;
    std::string first_line;         // raw line the controller requires first, before %/O (FireControl version tag)
    std::string program_begin;      // raw lines emitted at the very top (after %/O)
    std::string program_end;        // raw lines before M30/%
    // raw line after the program end; "{max_feed}" becomes the fastest feed (FireControl "(PS{max_feed})")
    std::string program_trailer;
    int max_line = 0;               // longest block the controller accepts (GRBL 80); 0 = no limit
    std::string units_metric = "G21";
    std::string units_imperial = "G20";
    std::string abs_mode = "G90";
    std::string plane_xy = "G17";
    std::string plane_xz = "G18";

    // motion
    bool arcs_supported = true;
    bool arcs_ijk = true;           // I/J/K incremental centre vs R radius
    bool arc_full_circle_ijk = true;
    bool r_for_arcs = false;        // emit R instead of IJK
    double max_arc_radius = 0;      // 0 = unlimited; else split big arcs to lines
    bool modal_motion = true;       // omit repeated G0/G1
    bool modal_feed = true;         // omit repeated F
    std::string rapid = "G0";
    std::string linear = "G1";
    std::string cw = "G2";
    std::string ccw = "G3";

    // spindle / coolant
    std::string spindle_cw = "M3";
    std::string spindle_ccw = "M4";
    std::string spindle_off = "M5";
    std::string coolant_flood = "M8";
    std::string coolant_mist = "M7";
    std::string coolant_off = "M9";
    bool spindle_speed_word = true; // S word
    bool wait_for_spindle = false;  // dwell after spindle on
    double spindle_dwell_s = 0;

    // tool change
    std::string tool_change = "M6";     // "" = none (single-tool controllers)
    bool tool_word_before_change = true;// T then M6 (true) vs M6 T (false)
    std::string tool_change_extra;      // e.g. retract macro lines
    // Controllers without a changer (tool_change ""): still emit the T word so the
    // program names its tool, and stop with M5 + M0 before each later tool so the
    // operator swaps it.
    bool manual_tool_change = false;
    bool length_offset = true;          // emit G43 H on tool change
    std::string length_offset_code = "G43";

    // work offsets
    bool work_offset = true;            // emit G54..
    // canned cycles
    bool canned_drill = true;           // use G81/G83/... (false -> long-hand)
    std::string cycle_drill = "G81";
    std::string cycle_peck = "G83";
    std::string cycle_chipbreak = "G73";
    std::string cycle_tap = "G84";
    std::string cycle_rigidtap = "G84";
    std::string cycle_ream = "G85";
    std::string cycle_bore = "G86";
    std::string cycle_cancel = "G80";
    std::string cycle_retract_g98 = "G98";  // return to initial
    std::string cycle_retract_g99 = "G99";  // return to R plane
    std::string dwell = "G4";
    std::string dwell_word = "P";           // P seconds vs P milliseconds
    bool dwell_seconds = true;

    // cutter comp
    bool comp_supported = true;
    std::string comp_left = "G41";
    std::string comp_right = "G42";
    std::string comp_off = "G40";

    // program end
    std::string program_stop = "M30";

    // laser/plasma/waterjet specifics. torch_on/torch_off/mark_on/mark_off may hold
    // several blocks separated by '\n' (e.g. waterjet jet + abrasive valves).
    bool laser_mode = false;            // S = power, M3/M5 gate the beam
    std::string torch_on = "M3";
    std::string torch_off = "M5";
    double power_max = 1000;            // S value at 100% power
    std::string process;                // "" any machine; "laser" | "plasma" | "waterjet": cut-head-only dialect
    bool power_word = true;             // append S<power * power_max> to torch_on when op.power > 0
    bool head_z = true;                 // false: the controller owns torch height, emit no Z words
    bool controller_pierce = false;     // the controller times the pierce: skip G4 pierce dwells
    std::string mark_on;                // marking/etch tool on; "" = torch_on at mark power (lasers only)
    std::string mark_off;               // marking tool off; "" = torch_off
    std::string material_select;        // e.g. "M190": emitted with P<op extra.plasma_material>
    std::string material_wait;          // block after material_select, e.g. "M66 P3 L3 Q1"
    // Torch height control and initial height sensing (plasma with head_z). ihs lines run
    // before each pierce; "{top}" becomes the plate top in program Z. thc_on follows the
    // move to cut height, thc_off precedes torch_off.
    std::string ihs;
    std::string thc_on;
    std::string thc_off;

    // number formats
    NumFmt xyz{3, true, true, false};
    NumFmt feed{1, true, true, false};
    NumFmt rpm{0, false, true, false};
    NumFmt arc{3, true, true, false};

    // turning / lathe (Move::to.x is always an internal radius in mm)
    bool lathe = false;
    bool diameter_mode = true;
    std::string diameter_on = "G7";
    std::string radius_on = "G8";
    std::string css_on = "G96";
    std::string css_off = "G97";
    std::string css_clamp = "G50";
    std::string feed_per_rev = "G95";
    std::string feed_per_min = "G94";
    std::string thread_cycle = "G76";
    bool turn_arc_ik = true;
    // threading canned-cycle form: "linuxcnc" (one-line G76 P Z I J R K Q H, I/J/K in X
    // units), "fanuc2" (two-line G76), "haas" (one-line G76 X Z K D F A P); "" = long-hand only
    std::string thread_style = "linuxcnc";
    std::string thread_longhand = "G33";   // spindle-synchronised move (Fanuc/Haas: G32)
    std::string thread_lead_word = "K";    // lead word on that move (Fanuc/Haas: F)
    std::string rough_cycle;               // "fanuc2" (two-line G71/G70), "haas" (one-line G71/G70), "" none
    std::string rigid_tap;                 // centre-line rigid tap "G33.1" (Z K); "" = long-hand + M4
    bool turret_offset_word = false;       // lathe turret: "T0101" (tool + offset), no M6 / G43

    // 4/5-axis (rotary words are the machine kinematics' axis letters)
    std::string multiaxis;               // "" none | "tcp" | "machine": default output
    std::string tcp_on = "G43.4";        // tool-centre-point control on (+ H<tool>)
    std::string tcp_off = "G49";
    std::string tilt_plane_on;           // 3+2 work plane: "<code> X Y Z I J K" (ZXZ Euler)
    std::string tilt_plane_orient;       // turns the rotaries to the plane (Fanuc G53.1)
    std::string tilt_plane_off = "G69";
    std::string inverse_time = "G93";    // feed = 1/minutes while rotaries move (machine mode)
    std::string safe_retract;            // lines ('\n') that lift Z clear before rotaries turn
    NumFmt rot{3, true, true, false};

    json to_json() const;
    static PostConfig from_json(const json&);
};

// The dialect registry: builtin presets + lookups.
const PostConfig& post_dialect(const std::string& id);  // unknown ids fall back to grbl
bool post_dialect_known(const std::string& id);
std::vector<std::string> post_dialect_ids();
json post_dialects_json();   // [{id,name,description,kinds:[...]}] for the GUI/MCP

// Whether a machine can be posted with a dialect. `errors` refuse the post (a lathe dialect on a
// mill, a plasma dialect on a router, an unknown dialect); `warnings` name what the dialect cannot
// output for this machine (rotary axes, mist coolant, torch height control).
struct PostFit {
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
    bool ok() const { return errors.empty(); }
};
PostFit post_fit(const Machine&, const std::string& dialect_id, const json& overrides = json::object());
// Apply PostConfig field overrides (the keys of PostConfig::to_json); unknown keys are listed in
// `unknown` when given.
void apply_post_overrides(PostConfig&, const json& overrides, std::vector<std::string>* unknown = nullptr);

// Options influencing a post run (overridable from the Job).
struct PostOptions {
    bool sequence_numbers = false;     // force line numbers on
    bool comments = true;
    bool metric = true;
    std::string program_name = "Chudware";
    int program_number = 1000;
    bool separate_files_per_setup = false;
    // 4/5-axis output: "" = the dialect's default; "tcp" (tool tip + angles, the
    // controller's TCP mode), "machine" (joint positions from the kinematics, inverse-
    // time feed) or "plane" (3+2 work-plane cycle where the dialect has one)
    std::string multiaxis_mode;
    double multiaxis_tolerance = 0.01; // machine mode: max tip deviation between joints (mm)
    json overrides = json::object();   // PostConfig field overrides
};

struct PostResult {
    bool ok = true;
    std::string error;
    std::string gcode;                 // the NC program text
    int line_count = 0;
    int tool_changes = 0;
    double est_time_s = 0;             // program_time_s: paths + tool changes + spindle dwells
    std::vector<std::string> warnings;
    json to_json() &&;  // hands the program text over
};

// Post one setup (its operations must already be generated into toolpaths).
// Toolpaths, like the stock and the simulation, are in part coordinates; the posted program is
// in the work coordinates of the operation (or setup, op == nullptr). Lathes only shift Z.
Vec3 to_program(const Setup&, const Operation* op, const Vec3& part_point);

PostResult post_setup(const Setup&, const ToolLibrary&, const std::string& dialect_id,
                      const std::vector<Toolpath>&, const PostOptions& = {});

// The toolpaths of each setup, in order; the caller keeps them.
using SetupPaths = std::vector<std::reference_wrapper<const std::vector<Toolpath>>>;

// Post a whole job (one program, or concatenated setups).
PostResult post_job(const Job&, const SetupPaths& per_setup,
                    const PostOptions& = {});

// What a program does, read from its text: {lines, bounds: {x, y, z: [min, max]}, feed_min,
// feed_max, tool_changes}. Bounds cover the X/Y/Z words of G0/G1 lines, and of every line once one
// of those had an X.
json gcode_digest(const std::string& program);

// ── setup sheet / tool list (HTML + plain text) ──────────────────────────────
struct SheetResult {
    std::string html;
    std::string text;
    json to_json() const;
};
// Spindle spin-up dwell the dialect posts on `machine` (0 when it does not wait or the
// machine has no spindle), for program_time_s.
double post_spindle_dwell_s(const PostConfig& c, const Machine& machine);

SheetResult setup_sheet(const Job&, const SetupPaths& per_setup,
                        const std::string& dialect_id);

}  // namespace cam
}  // namespace chudware

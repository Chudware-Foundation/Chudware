// core/cam/post.cpp — the post-processor: PostConfig dialect presets + the NC
// generator that renders toolpaths into controller G-code, plus the setup sheet.
// Dialect tables are clean-room from public G-code references; no vendor posts copied.
#include "cam/post.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

#include "cam/feeds.h"
#include "cam/kinematics.h"
#include "cam/toolpath.h"
#include "cam/turn/plan.h"

namespace chudware {
namespace cam {

// ───────────────────────────────────────────────────── number formatting ──
static std::string fmt_num(double v, const NumFmt& f) {
    if (std::fabs(v) < 5e-9) v = 0.0;  // kill -0
    // Controller words need a decimal point even when LC_NUMERIC uses a comma.
    char buf[64];
    const auto result = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::fixed, f.decimals);
    if (result.ec != std::errc{}) throw std::range_error("CAM value exceeds NC format range");
    std::string s(buf, result.ptr);
    if (!f.trailing_zeros && s.find('.') != std::string::npos) {
        size_t last = s.find_last_not_of('0');
        if (s[last] == '.') --last;
        s.erase(last + 1);
    }
    // leading zero handling: ".5" vs "0.5"
    if (!f.leading_zero) {
        if (s.rfind("0.", 0) == 0) s.erase(0, 1);
        else if (s.rfind("-0.", 0) == 0) s.erase(1, 1);
    }
    if (f.plus_sign && v >= 0) s = "+" + s;
    return s;
}

// ───────────────────────────────────────────────────── PostConfig JSON ──
json PostConfig::to_json() const {
    return json{{"id", id}, {"name", name}, {"description", description},
                {"program_numbers", program_numbers}, {"sequence_numbers", sequence_numbers},
                {"percent_wrap", percent_wrap}, {"arcs_supported", arcs_supported},
                {"arcs_ijk", arcs_ijk}, {"r_for_arcs", r_for_arcs}, {"canned_drill", canned_drill},
                {"work_offset", work_offset}, {"comp_supported", comp_supported},
                {"laser_mode", laser_mode}, {"lathe", lathe}, {"diameter_mode", diameter_mode},
                {"plane_xz", plane_xz}, {"diameter_on", diameter_on}, {"radius_on", radius_on},
                {"feed_per_rev", feed_per_rev}, {"feed_per_min", feed_per_min},
                {"thread_cycle", thread_cycle}, {"turn_arc_ik", turn_arc_ik},
                {"thread_style", thread_style}, {"thread_longhand", thread_longhand},
                {"thread_lead_word", thread_lead_word}, {"rough_cycle", rough_cycle},
                {"rigid_tap", rigid_tap}, {"turret_offset_word", turret_offset_word},
                {"program_stop", program_stop}, {"tool_change", tool_change},
                {"process", process}, {"torch_on", torch_on}, {"torch_off", torch_off},
                {"power_max", power_max}, {"power_word", power_word}, {"head_z", head_z},
                {"controller_pierce", controller_pierce}, {"mark_on", mark_on},
                {"mark_off", mark_off}, {"material_select", material_select},
                {"material_wait", material_wait},
                {"multiaxis", multiaxis}, {"tcp_on", tcp_on}, {"tcp_off", tcp_off},
                {"tilt_plane_on", tilt_plane_on}, {"tilt_plane_orient", tilt_plane_orient},
                {"tilt_plane_off", tilt_plane_off}, {"inverse_time", inverse_time},
                {"safe_retract", safe_retract},
                {"manual_tool_change", manual_tool_change}, {"wait_for_spindle", wait_for_spindle},
                {"spindle_dwell_s", spindle_dwell_s}, {"coolant_flood", coolant_flood},
                {"coolant_mist", coolant_mist}, {"coolant_off", coolant_off},
                {"dwell_seconds", dwell_seconds}, {"length_offset", length_offset},
                {"max_line", max_line}, {"first_line", first_line},
                {"program_trailer", program_trailer}, {"ihs", ihs}, {"thc_on", thc_on},
                {"thc_off", thc_off}, {"arc_full_circle_ijk", arc_full_circle_ijk}};
}
namespace {
// The fields of `j` that name PostConfig fields, applied onto `c`; every other key goes to `unknown`.
void apply_fields(PostConfig& c, const json& j, std::vector<std::string>* unknown) {
    if (!j.is_object()) return;
    std::vector<std::string> seen;
    auto S = [&](const char* k, std::string& d) {
        seen.push_back(k);
        if (j.contains(k) && j[k].is_string()) d = j[k].get<std::string>();
    };
    auto B = [&](const char* k, bool& d) {
        seen.push_back(k);
        if (j.contains(k) && j[k].is_boolean()) d = j[k].get<bool>();
    };
    auto D = [&](const char* k, double& d, double lo) {
        seen.push_back(k);
        if (j.contains(k) && j[k].is_number()) d = std::max(lo, j[k].get<double>());
    };
    S("id", c.id); S("name", c.name); S("description", c.description);
    B("program_numbers", c.program_numbers); B("sequence_numbers", c.sequence_numbers);
    B("percent_wrap", c.percent_wrap); B("arcs_supported", c.arcs_supported);
    B("arcs_ijk", c.arcs_ijk); B("r_for_arcs", c.r_for_arcs); B("canned_drill", c.canned_drill);
    B("work_offset", c.work_offset); B("comp_supported", c.comp_supported);
    B("laser_mode", c.laser_mode); B("lathe", c.lathe); B("diameter_mode", c.diameter_mode);
    S("program_stop", c.program_stop); S("tool_change", c.tool_change);
    S("plane_xz", c.plane_xz); S("diameter_on", c.diameter_on); S("radius_on", c.radius_on);
    S("css_on", c.css_on); S("css_off", c.css_off); S("css_clamp", c.css_clamp);
    S("feed_per_rev", c.feed_per_rev); S("feed_per_min", c.feed_per_min);
    S("thread_cycle", c.thread_cycle); B("turn_arc_ik", c.turn_arc_ik);
    S("thread_style", c.thread_style); S("thread_longhand", c.thread_longhand);
    S("thread_lead_word", c.thread_lead_word); S("rough_cycle", c.rough_cycle);
    S("rigid_tap", c.rigid_tap); B("turret_offset_word", c.turret_offset_word);
    S("spindle_cw", c.spindle_cw); S("spindle_ccw", c.spindle_ccw); S("spindle_off", c.spindle_off);
    S("coolant_flood", c.coolant_flood); S("coolant_mist", c.coolant_mist); S("coolant_off", c.coolant_off);
    S("comment_open", c.comment_open); S("comment_close", c.comment_close);
    B("comments_allowed", c.comments_allowed);
    S("torch_on", c.torch_on); S("torch_off", c.torch_off);
    S("mark_on", c.mark_on); S("mark_off", c.mark_off);
    S("material_select", c.material_select); S("material_wait", c.material_wait);
    S("first_line", c.first_line); S("program_begin", c.program_begin);
    S("program_end", c.program_end); S("program_trailer", c.program_trailer);
    S("ihs", c.ihs); S("thc_on", c.thc_on); S("thc_off", c.thc_off);
    B("power_word", c.power_word); B("head_z", c.head_z); B("controller_pierce", c.controller_pierce);
    seen.push_back("power_max");
    if (j.contains("power_max") && j["power_max"].is_number() && j["power_max"].get<double>() > 0)
        c.power_max = j["power_max"].get<double>();
    S("multiaxis", c.multiaxis); S("tcp_on", c.tcp_on); S("tcp_off", c.tcp_off);
    S("tilt_plane_on", c.tilt_plane_on); S("tilt_plane_orient", c.tilt_plane_orient);
    S("tilt_plane_off", c.tilt_plane_off); S("inverse_time", c.inverse_time);
    S("safe_retract", c.safe_retract);
    B("manual_tool_change", c.manual_tool_change); B("wait_for_spindle", c.wait_for_spindle);
    D("spindle_dwell_s", c.spindle_dwell_s, 0.0);
    B("dwell_seconds", c.dwell_seconds); S("dwell_word", c.dwell_word);
    B("length_offset", c.length_offset); S("length_offset_code", c.length_offset_code);
    B("tool_word_before_change", c.tool_word_before_change);
    B("arc_full_circle_ijk", c.arc_full_circle_ijk);
    seen.push_back("max_line");
    if (j.contains("max_line") && j["max_line"].is_number_integer())
        c.max_line = std::max(0, j["max_line"].get<int>());
    // r_for_arcs is the switch between the two arc forms
    if (j.contains("r_for_arcs") && j["r_for_arcs"].is_boolean()) c.arcs_ijk = !c.r_for_arcs;
    if (unknown)
        for (auto it = j.begin(); it != j.end(); ++it)
            if (std::find(seen.begin(), seen.end(), it.key()) == seen.end()) unknown->push_back(it.key());
}
}  // namespace

PostConfig PostConfig::from_json(const json& j) {
    PostConfig c;  // overrides applied field-by-field (only those present)
    apply_fields(c, j, nullptr);
    return c;
}

void apply_post_overrides(PostConfig& c, const json& overrides, std::vector<std::string>* unknown) {
    const std::string id = c.id, name = c.name, description = c.description;
    apply_fields(c, overrides, unknown);
    c.id = id; c.name = name; c.description = description;  // an override never renames the dialect
}

// ───────────────────────────────────────────────────── dialect presets ──
namespace {
PostConfig base_mill(const char* id, const char* name, const char* desc) {
    PostConfig c;
    c.id = id; c.name = name; c.description = desc;
    return c;
}

std::vector<PostConfig> build_dialects() {
    std::vector<PostConfig> v;

    // GRBL — hobby CNC/router. No tool changer, no work-offset macro chains, R-less
    // arcs use IJK, no canned cycles (expand to long-hand), comments in ( ).
    {
        PostConfig c = base_mill("grbl", "GRBL", "Grbl 1.1 router/mill (no ATC, no canned cycles)");
        c.program_numbers = false; c.sequence_numbers = false; c.percent_wrap = false;
        c.tool_change = "";          // no changer: T word + M5/M0 pause between tools
        c.manual_tool_change = true;
        // Router spindles (VFD and trim routers) take seconds to reach speed; GRBL does
        // not wait for them, so dwell before the first cut.
        c.wait_for_spindle = true; c.spindle_dwell_s = 3.0;
        c.length_offset = false;
        c.canned_drill = false;      // grbl has no G81/G83 -> long-hand
        c.work_offset = true;
        c.arcs_ijk = true; c.r_for_arcs = false;
        // stock builds compile M7 out (ENABLE_M7), so mist is not posted
        c.coolant_flood = "M8"; c.coolant_mist = ""; c.coolant_off = "M9";
        c.max_line = 80;             // LINE_BUFFER_SIZE: longer blocks halt with error:11
        c.comp_supported = false;    // G40/G41/G42 are not in Grbl 1.1
        v.push_back(c);
        // Carbide Motion (Shapeoko, Nomad): Grbl underneath, but the sender stops at M6 and
        // walks the operator through the change (and the BitSetter, when fitted).
        PostConfig cm = c;
        cm.id = "carbide_motion"; cm.name = "Carbide Motion";
        cm.description = "Carbide 3D Shapeoko/Nomad (Grbl 1.1; Carbide Motion prompts at M6)";
        cm.tool_change = "M6"; cm.manual_tool_change = false;
        v.push_back(cm);
        // grblHAL: Grbl's successor on 32-bit boards. M6 runs its tool-change mode ($341),
        // canned drilling cycles exist (no G84 tapping), M7 is in, lines are long.
        PostConfig gh = c;
        gh.id = "grblhal"; gh.name = "grblHAL";
        gh.description = "grblHAL (M6 tool change, G81/G82/G83/G73 drilling, M7/M8)";
        gh.tool_change = "M6"; gh.manual_tool_change = false;
        gh.canned_drill = true; gh.cycle_tap = ""; gh.cycle_rigidtap = "";
        gh.coolant_mist = "M7"; gh.max_line = 0;
        v.push_back(gh);
        // FluidNC (ESP32): Grbl 1.1 words, no canned cycles; M6 only with an ATC configured,
        // so tools change by pause like Grbl.
        PostConfig fn = c;
        fn.id = "fluidnc"; fn.name = "FluidNC";
        fn.description = "FluidNC (Grbl 1.1 words on ESP32; manual tool change, no canned cycles)";
        fn.coolant_mist = "M7"; fn.max_line = 0;
        v.push_back(fn);
    }
    // LinuxCNC / EMC2 — full canned cycles, IJK arcs, G43, % wrap, O-word optional.
    {
        PostConfig c = base_mill("linuxcnc", "LinuxCNC", "LinuxCNC / EMC2 (full canned cycles)");
        c.percent_wrap = true; c.program_numbers = false; c.sequence_numbers = false;
        c.tool_change = "M6"; c.length_offset = true; c.canned_drill = true;
        c.dwell_seconds = true; c.dwell_word = "P";
        // no standard TCP: joint positions from the machine kinematics, G93 feeds
        c.multiaxis = "machine"; c.safe_retract = "G53 G0 Z0";
        v.push_back(c);
    }
    // Fanuc — industrial standard: O-number, N-lines, %, G43 H, canned cycles, IJK.
    {
        PostConfig c = base_mill("fanuc", "Fanuc", "Fanuc 0i/30i (O-number, N-lines, canned cycles)");
        c.program_numbers = true; c.sequence_numbers = true; c.percent_wrap = true;
        c.tool_change = "M6"; c.tool_word_before_change = true; c.length_offset = true;
        c.canned_drill = true; c.dwell_seconds = false; c.dwell_word = "P";  // P in ms
        // G43.4 tool-centre-point control; G68.2/G53.1 tilted work plane for 3+2
        c.multiaxis = "tcp"; c.tcp_on = "G43.4"; c.tcp_off = "G49";
        c.tilt_plane_on = "G68.2"; c.tilt_plane_orient = "G53.1"; c.tilt_plane_off = "G69";
        c.safe_retract = "G91 G28 Z0\nG90";
        v.push_back(c);
    }
    // Haas — Fanuc-like with Haas niceties (G53 retract handled by program_begin).
    {
        PostConfig c = base_mill("haas", "Haas", "Haas NGC (O-number, N-lines, canned cycles)");
        c.program_numbers = true; c.sequence_numbers = true; c.percent_wrap = true;
        c.tool_change = "M6"; c.length_offset = true; c.canned_drill = true;
        c.program_begin = "G0 G17 G40 G49 G80 G90";
        // G234 tool-centre-point control (UMC-class machines)
        c.multiaxis = "tcp"; c.tcp_on = "G234"; c.tcp_off = "G49";
        c.safe_retract = "G53 G0 Z0";
        v.push_back(c);
    }
    // Mach3 / Mach4 — like LinuxCNC but no %, N optional, canned cycles supported.
    {
        PostConfig c = base_mill("mach3", "Mach3/Mach4", "ArtSoft Mach3/Mach4 (canned cycles, no %)");
        c.percent_wrap = false; c.program_numbers = false; c.sequence_numbers = false;
        c.tool_change = "M6"; c.length_offset = true; c.canned_drill = true;
        c.multiaxis = "machine"; c.safe_retract = "G53 G0 Z0";
        v.push_back(c);
    }
    // Marlin — FFF/laser/diode + hobby router on Marlin firmware. Laser mode: S=power,
    // M3/M5 gate the beam; no canned cycles; mm; G0/G1 only; no work offsets.
    {
        PostConfig c = base_mill("marlin", "Marlin", "Marlin laser/diode + router (G0/G1, laser power S)");
        c.percent_wrap = false; c.program_numbers = false; c.sequence_numbers = false;
        c.tool_change = ""; c.length_offset = false; c.canned_drill = false;
        c.work_offset = false; c.arcs_supported = true; c.arcs_ijk = true;
        c.laser_mode = true; c.torch_on = "M3"; c.torch_off = "M5"; c.power_max = 255;
        c.comment_open = ";"; c.comment_close = "";   // Marlin line comments
        c.spindle_off = "M5"; c.program_stop = "M2";
        v.push_back(c);
    }
    // Siemens 840D / ShopMill — ISO-mode subset: %, N, T="..." D1, M6, CYCLE81/83 macros
    // are richer; we emit ISO-dialect G-code (G-code mode), G54, IJK arcs.
    {
        PostConfig c = base_mill("siemens", "Siemens 840D", "Sinumerik 840D ISO mode (G-code dialect)");
        c.percent_wrap = true; c.program_numbers = false; c.sequence_numbers = true;
        c.tool_change = "M6"; c.tool_word_before_change = true; c.length_offset = true;
        c.length_offset_code = "G43"; c.canned_drill = true;
        c.comment_open = ";"; c.comment_close = "";
        c.multiaxis = "machine"; c.safe_retract = "G53 G0 Z0";
        v.push_back(c);
    }
    // Centroid / Tormach PathPilot (LinuxCNC-derived) — canned cycles, %, G43, IJK.
    {
        PostConfig c = base_mill("centroid", "Centroid/Tormach", "Centroid / Tormach PathPilot (LinuxCNC-based)");
        c.percent_wrap = true; c.program_numbers = false; c.sequence_numbers = false;
        c.tool_change = "M6"; c.length_offset = true; c.canned_drill = true;
        c.multiaxis = "machine"; c.safe_retract = "G53 G0 Z0";
        v.push_back(c);
    }
    // MASSO G3 (Onefinity Elite, MillRight Pro, many router retrofits): the controller applies
    // tool lengths itself (no G43), and G4 P is in milliseconds.
    {
        PostConfig c = base_mill("masso", "MASSO", "MASSO G3 (M6, no G43, G4 P in milliseconds)");
        c.percent_wrap = false; c.tool_change = "M6"; c.length_offset = false;
        c.canned_drill = false; c.dwell_seconds = false;
        c.wait_for_spindle = true; c.spindle_dwell_s = 3.0;
        v.push_back(c);
    }
    // UCCNC (CNC Drive AXBB/UC300 boards): M6 macro, G43 H; G4 P is milliseconds unless the
    // "measure time in seconds" setting is on (override dwell_seconds then).
    {
        PostConfig c = base_mill("uccnc", "UCCNC", "UCCNC (M6 macro, G43 H, G4 P in milliseconds)");
        c.percent_wrap = false; c.tool_change = "M6"; c.length_offset = true;
        c.canned_drill = false; c.dwell_seconds = false;
        v.push_back(c);
    }

    // ── cut-head dialects (single head, no tool changes, no canned cycles) ──
    auto cut_head = [](PostConfig c, const char* process) {
        c.process = process;
        c.tool_change = ""; c.length_offset = false; c.canned_drill = false;
        c.comp_supported = true;  // G40 in the preamble; kerf is computed in the toolpath
        c.coolant_off = "";       // no coolant; the head words gate the process
        return c;
    };
    // GRBL 1.1 laser mode ($32=1): M4 dynamic power scales the beam with actual
    // speed through corners; S0..S1000 (default $30=1000); G0 never fires the beam.
    {
        PostConfig c = cut_head(base_mill("grbl_laser", "GRBL laser",
                                          "Grbl 1.1 laser mode ($32=1): M4 dynamic power, S0-1000, no Z"),
                                "laser");
        c.laser_mode = true; c.torch_on = "M4"; c.torch_off = "M5"; c.power_max = 1000;
        c.head_z = false;
        c.program_begin = "(requires $32=1 laser mode)";
        c.program_stop = "M2";
        v.push_back(c);
    }
    // LinuxCNC QtPlasmaC: the controller owns probing, pierce height/delay, cut
    // height and THC from its material table, so the program carries no Z and no
    // pierce dwell. M3 $0 S1 / M5 $0 run the plasma tool, $1 the scribe (marking);
    // M190 P<n> + M66 P3 L3 Q1 select a material (op extra.plasma_material).
    {
        PostConfig c = cut_head(base_mill("qtplasmac", "LinuxCNC QtPlasmaC",
                                          "LinuxCNC QtPlasmaC plasma (M3 $0 S1, controller height/THC, no Z)"),
                                "plasma");
        c.percent_wrap = false;
        c.program_begin = "G40 G49 G64 P0.1 G80 G92.1 G94 G97";
        c.torch_on = "M3 $0 S1"; c.torch_off = "M5 $0";
        c.mark_on = "M3 $1 S1"; c.mark_off = "M5 $1";
        c.power_word = false; c.head_z = false; c.controller_pierce = true;
        c.material_select = "M190"; c.material_wait = "M66 P3 L3 Q1";
        c.program_end = "M5 $-1";
        c.program_stop = "M2";
        v.push_back(c);
    }
    // Mach3/Mach4 plasma with a THC board: the program carries the pierce and cut
    // standoffs (Z above the plate top) and the pierce dwell; the THC adjusts Z while
    // the torch is on. M3/M5 fire the torch.
    {
        PostConfig c = cut_head(base_mill("mach3_plasma", "Mach3/Mach4 plasma (THC)",
                                          "Mach3/Mach4 plasma: M3/M5 torch, Z pierce/cut heights, G4 pierce dwell"),
                                "plasma");
        c.percent_wrap = false;
        c.torch_on = "M3"; c.torch_off = "M5";
        c.power_word = false;
        v.push_back(c);
    }
    // Generic abrasive waterjet (LinuxCNC-style G-code): M3/M5 open/close the jet,
    // M8/M9 the abrasive feed (water first, abrasive last off); marking/etching runs
    // the jet without abrasive. All four are overridable (torch_on/torch_off/mark_*).
    {
        PostConfig c = cut_head(base_mill("waterjet", "Waterjet",
                                          "Abrasive waterjet: M3/M5 jet, M8/M9 abrasive, G4 pierce dwell"),
                                "waterjet");
        c.percent_wrap = true;
        c.torch_on = "M3\nM8"; c.torch_off = "M9\nM5";
        c.mark_on = "M3"; c.mark_off = "M5";
        c.power_word = false;
        v.push_back(c);
    }
    // Plasma torch on a Grbl router (Shapeoko, X-Carve, LongMill + Hypertherm/Hobart/Cut50):
    // M3/M5 switch the torch through a relay, no arc-OK input and no height control, so the
    // pierce is a fixed dwell. With a floating head on the probe input, the ihs override
    // (e.g. "G91\nG38.2 Z-50 F600\nG38.4 Z5 F100\nG90\nG92 Z{top}") finds the plate first.
    {
        PostConfig c = cut_head(base_mill("grbl_plasma", "GRBL plasma",
                                          "Grbl 1.1 router with a plasma torch: M3/M5 relay, G4 pierce, no THC"),
                                "plasma");
        c.torch_on = "M3 S1000"; c.torch_off = "M5";
        c.power_word = false;
        c.max_line = 80; c.comp_supported = false;
        c.program_begin = "(plasma: needs $32=0; torch relay on the spindle output)";
        c.program_stop = "M2";
        v.push_back(c);
    }
    // Langmuir FireControl (CrossFire tables): Grbl words plus H1/H0 torch height control,
    // probe-based height sensing before every pierce, a version tag on the first line, the
    // fastest feed on the last line, and no single-block full circles.
    {
        PostConfig c = cut_head(base_mill("firecontrol", "Langmuir FireControl",
                                          "Langmuir CrossFire: G38.2 height sensing, H1/H0 THC, (PS) trailer"),
                                "plasma");
        c.first_line = "(v1.6-af)";
        c.program_begin = "G90 G94\nG17\nH0";
        c.torch_on = "M3"; c.torch_off = "M5";
        c.power_word = false;
        c.ihs = "G38.2 Z-127 F5080\nG38.4 Z12.7 F508\nG92 Z{top}";
        c.thc_on = "H1"; c.thc_off = "H0";
        c.arc_full_circle_ijk = false;
        c.comp_supported = false;
        c.program_stop = "M30";
        c.program_trailer = "(PS{max_feed})";
        v.push_back(c);
    }
    // ── lathes: Move::to.x is a radius internally; X is posted as a diameter ──
    // LinuxCNC lathe — G7 diameter mode, G18, G96 S D clamp, one-line G76, G33/G33.1.
    {
        PostConfig c = base_mill("linuxcnc_lathe", "LinuxCNC lathe",
                                 "LinuxCNC lathe (G7 diameter, G76 one-line, G33 long-hand)");
        c.percent_wrap = true; c.tool_change = "M6"; c.length_offset = true;
        c.canned_drill = false; c.dwell_seconds = true;
        c.lathe = true; c.css_clamp = ""; c.thread_style = "linuxcnc";
        c.thread_longhand = "G33"; c.thread_lead_word = "K"; c.rigid_tap = "G33.1";
        v.push_back(c);
    }
    // Fanuc 0i-TF lathe, G-code system A — G90/G91 are turning cycles there, so no modal
    // absolute word; diameter X by parameter; G98/G99 feed modes; T0101 turret words;
    // two-line G76 and G71/G70; G32 long-hand threading.
    {
        PostConfig c = base_mill("fanuc_lathe", "Fanuc lathe",
                                 "Fanuc 0i-TF lathe, G-code system A (G71/G70, two-line G76, T0101)");
        c.program_numbers = true; c.sequence_numbers = true; c.percent_wrap = true;
        c.abs_mode = ""; c.tool_change = ""; c.length_offset = false; c.turret_offset_word = true;
        c.canned_drill = false; c.dwell_word = "X"; c.dwell_seconds = true;
        c.lathe = true; c.diameter_on = ""; c.radius_on = "";
        c.feed_per_rev = "G99"; c.feed_per_min = "G98"; c.css_clamp = "G50";
        c.thread_style = "fanuc2"; c.thread_longhand = "G32"; c.thread_lead_word = "F";
        c.rough_cycle = "fanuc2"; c.rigid_tap = "";
        v.push_back(c);
    }
    // Haas ST lathe — Fanuc-like system A words; one-line G71 and G76; T101 turret words.
    {
        PostConfig c = base_mill("haas_lathe", "Haas lathe",
                                 "Haas ST lathe (G71/G70, one-line G76, G32 long-hand)");
        c.program_numbers = true; c.sequence_numbers = false; c.percent_wrap = true;
        c.abs_mode = ""; c.tool_change = ""; c.length_offset = false; c.turret_offset_word = true;
        c.canned_drill = false; c.dwell_seconds = true;
        c.lathe = true; c.diameter_on = ""; c.radius_on = "";
        c.feed_per_rev = "G99"; c.feed_per_min = "G98"; c.css_clamp = "G50";
        c.thread_style = "haas"; c.thread_longhand = "G32"; c.thread_lead_word = "F";
        c.rough_cycle = "haas"; c.rigid_tap = "";
        v.push_back(c);
    }
    return v;
}

const std::vector<PostConfig>& dialects() {
    static std::vector<PostConfig> v = build_dialects();
    return v;
}
}  // namespace

const PostConfig& post_dialect(const std::string& id) {
    for (auto& c : dialects()) if (c.id == id) return c;
    // default to grbl rather than throw, so a bad id degrades gracefully
    for (auto& c : dialects()) if (c.id == "grbl") return c;
    return dialects().front();
}
std::vector<std::string> post_dialect_ids() {
    std::vector<std::string> ids;
    for (auto& c : dialects()) ids.push_back(c.id);
    return ids;
}
json post_dialects_json() {
    json a = json::array();
    for (auto& c : dialects())
        a.push_back(json{{"id", c.id}, {"name", c.name}, {"description", c.description},
                         {"lathe", c.lathe}, {"laser", c.laser_mode}, {"canned_drill", c.canned_drill},
                         {"process", c.process},
                         {"multiaxis", c.multiaxis}, {"tilt_plane", !c.tilt_plane_on.empty()}});
    return a;
}

json PostResult::to_json() && {
    return json{{"ok", ok}, {"error", error}, {"gcode", std::move(gcode)}, {"line_count", line_count},
                {"tool_changes", tool_changes}, {"est_time_s", est_time_s}, {"warnings", warnings}};
}
json SheetResult::to_json() const { return json{{"html", html}, {"text", text}}; }

double post_spindle_dwell_s(const PostConfig& c, const Machine& machine) {
    const bool head = machine.kind == MachineKind::Laser || machine.kind == MachineKind::Plasma ||
                      machine.kind == MachineKind::Waterjet;
    return (!head && c.wait_for_spindle && c.spindle_dwell_s > 0) ? c.spindle_dwell_s : 0.0;
}

// ───────────────────────────────────────────────────── the NC generator ──
namespace {
struct NcGen {
    PostConfig c;
    PostOptions opt;
    std::string out;
    int seq;
    int lines = 0;
    int tool_changes = 0;
    // modal state
    std::string last_motion;
    double last_feed = -1;
    double max_feed_out = 0;   // fastest F word posted (FireControl's (PS) trailer)
    int last_rpm = -1;
    double dial_rpm = -1;      // speed-dial rpm the operator was last asked to set
    Vec3 pos{1e9, 1e9, 1e9};
    bool beam_on = false;
    bool lathe = false;
    bool diameter = false;
    bool per_rev = false;
    int feed_rpm = 0;
    bool css_active = false;
    int next_label = 9000;   // N labels for canned-cycle profiles when lines are unnumbered
    // rotary state (4/5-axis)
    bool rot_known = false;
    double a1 = 0, a2 = 0;

    NcGen(const PostConfig& cfg, const PostOptions& o) : c(cfg), opt(o), seq(cfg.seq_start) {
        lathe = c.lathe;
        diameter = c.diameter_mode;
    }

    void raw(const std::string& s) { (out += s) += '\n'; ++lines; }
    void blk(const std::string& s) {
        if (s.empty()) return;
        const size_t nl = s.find('\n');
        if (nl != std::string::npos) {  // several blocks (e.g. jet + abrasive valves)
            blk(s.substr(0, nl));
            blk(s.substr(nl + 1));
            return;
        }
        if (c.sequence_numbers || opt.sequence_numbers) {
            ((out += 'N') += std::to_string(seq)) += ' ';
            seq += c.seq_inc;
        }
        (out += s) += '\n';
        ++lines;
    }
    void comment(const std::string& s) {
        if (!c.comments_allowed || !opt.comments) return;
        std::string text = s;
        // a program, setup or tool name cannot end the comment it is written into
        for (char& ch : text) {
            if ((unsigned char)ch < 0x20 || ch == 0x7f) ch = ' ';
            else if (c.comment_close == ")" && ch == '(') ch = '[';
            else if (c.comment_close == ")" && ch == ')') ch = ']';
        }
        // a comment is shortened to fit the controller's line buffer, never wrapped
        if (c.max_line > 0) {
            const size_t frame = c.comment_open.size() + c.comment_close.size() +
                                 ((c.sequence_numbers || opt.sequence_numbers) ? 8 : 0);
            const size_t room = c.max_line > (int)frame ? c.max_line - frame : 0;
            if (text.size() > room) text.resize(room);
        }
        blk(c.comment_open + text + c.comment_close);
    }
    std::string dwell_block(double seconds) const {
        return c.dwell + " " + c.dwell_word + fmt_num(c.dwell_seconds ? seconds : seconds * 1000, c.feed);
    }
    std::string axis(const char* a, double v, const NumFmt& f) { return std::string(a) + fmt_num(v, f); }
    double nc_feed(double feed_mm_min) const {
        return per_rev ? feed_mm_min / feed_rpm : feed_mm_min;
    }
    std::string feed_word(double feed_mm_min) const {
        const NumFmt per_rev_fmt{4, false, true, false};
        return "F" + fmt_num(nc_feed(feed_mm_min), per_rev ? per_rev_fmt : c.feed);
    }

    // emit one linear/rapid move word-set with modal suppression
    void motion(const std::string& g, const Vec3& to, double feed, bool with_feed) {
        std::string line;
        auto word = [&](const std::string& w) {
            if (!line.empty()) line += ' ';
            line += w;
        };
        if (lathe) {
            double xval = diameter ? to.x * 2.0 : to.x;
            if (std::fabs(xval - (diameter ? pos.x * 2.0 : pos.x)) > 5e-7 || pos.x > 1e8) word(axis("X", xval, c.xyz));
            if (std::fabs(to.z - pos.z) > 5e-7 || pos.z > 1e8) word(axis("Z", to.z, c.xyz));
        } else {
            if (std::fabs(to.x - pos.x) > 5e-7 || pos.x > 1e8) word(axis("X", to.x, c.xyz));
            if (std::fabs(to.y - pos.y) > 5e-7 || pos.y > 1e8) word(axis("Y", to.y, c.xyz));
            if (c.head_z && (std::fabs(to.z - pos.z) > 5e-7 || pos.z > 1e8)) word(axis("Z", to.z, c.xyz));
        }
        const bool moved = !line.empty();
        double output_feed = with_feed && feed > 0 ? nc_feed(feed) : 0;
        if (moved && output_feed > 0 && (!c.modal_feed || std::fabs(output_feed - last_feed) > 1e-6)) {
            word(feed_word(feed));
            last_feed = output_feed;
            max_feed_out = std::max(max_feed_out, output_feed);
        }
        pos = to;
        if (!moved) return;  // nothing to say (e.g. a Z-only move on a no-Z dialect)
        if (!(c.modal_motion && g == last_motion)) line = g + " " + line;
        last_motion = g;
        blk(line);
    }

    void arc(const Move& m) {
        // Controllers that drop single-block full circles get two half circles.
        if (!lathe && !c.arc_full_circle_ijk && std::fabs(m.to.x - pos.x) < 5e-7 &&
            std::fabs(m.to.y - pos.y) < 5e-7) {
            Move half = m;
            half.to = {2 * m.center.x - pos.x, 2 * m.center.y - pos.y, (pos.z + m.to.z) * 0.5};
            if (pos.x < 1e8) {
                const Vec3 end = m.to;
                arc_block(half);
                half.to = end;
                arc_block(half);
                return;
            }
        }
        arc_block(m);
    }
    void arc_block(const Move& m) {
        std::string g = m.ccw ? c.ccw : c.cw;
        std::ostringstream b;
        b << g;
        last_motion = g;
        if (lathe) {
            double xval = diameter ? m.to.x * 2.0 : m.to.x;
            b << " " << axis("X", xval, c.xyz) << " " << axis("Z", m.to.z, c.xyz);
            // I/K are radius-valued centre offsets in G18 (+Z right, +X up: ccw = G3)
            if (c.turn_arc_ik)
                b << " " << axis("I", m.center.x - pos.x, c.arc)
                  << " " << axis("K", m.center.z - pos.z, c.arc);
            else
                b << " " << axis("R", std::hypot(pos.x - m.center.x, pos.z - m.center.z), c.arc);
        } else {
            b << " " << axis("X", m.to.x, c.xyz) << " " << axis("Y", m.to.y, c.xyz);
            if (c.head_z && std::fabs(m.to.z - pos.z) > 5e-7) b << " " << axis("Z", m.to.z, c.xyz);
            if (c.r_for_arcs && !c.arcs_ijk) {
                double r = std::hypot(pos.x - m.center.x, pos.y - m.center.y);
                b << " " << axis("R", r, c.arc);
            } else {
                b << " " << axis("I", m.center.x - pos.x, c.arc)
                  << " " << axis("J", m.center.y - pos.y, c.arc);
            }
        }
        double output_feed = m.feed > 0 ? nc_feed(m.feed) : 0;
        if (output_feed > 0 && (!c.modal_feed || std::fabs(output_feed - last_feed) > 1e-6)) {
            b << " " << feed_word(m.feed);
            last_feed = output_feed;
            max_feed_out = std::max(max_feed_out, output_feed);
        }
        blk(b.str());
        pos = m.to;
    }

    void spindle(int rpm, int dir) {
        if (rpm <= 0) return;
        std::ostringstream b;
        if (c.spindle_speed_word) b << "S" << fmt_num(rpm, c.rpm) << " ";
        b << (dir < 0 ? c.spindle_ccw : c.spindle_cw);
        blk(b.str());
        if (c.wait_for_spindle && c.spindle_dwell_s > 0) blk(dwell_block(c.spindle_dwell_s));
        last_rpm = rpm;
    }
    // Coolant is posted only when the machine has it (Machine.has_coolant/has_flood/
    // has_mist); routers default to none, so a job never emits M8 to a dry spindle.
    bool coolant_used = false;
    std::vector<std::string> coolant_skipped;
    void coolant(const std::string& mode, const Machine& mach) {
        if (mode == "off" || mode.empty()) return;
        const bool mist = mode == "mist";
        const bool known = mist || mode == "flood" || mode == "through" || mode == "air";
        if (!known) return;
        const bool have = mach.has_coolant && (mist ? mach.has_mist && !c.coolant_mist.empty()
                                                    : mach.has_flood);
        if (!have) {
            if (std::find(coolant_skipped.begin(), coolant_skipped.end(), mode) == coolant_skipped.end())
                coolant_skipped.push_back(mode);
            return;
        }
        blk(mist ? c.coolant_mist : c.coolant_flood);
        coolant_used = true;
    }
};

// ───────────────────────────────────────────────────── 4/5-axis output ──
bool path_is_multiaxis(const Toolpath& tp, const Operation* op) {
    if (op && op->wcs && !axis_is_vertical(op->wcs->z_dir)) return true;
    if (op && (op->type == OpType::RotaryWrap || op->type == OpType::Rotary4 ||
               op->type == OpType::Swarf || op->type == OpType::MultiAxisFinish))
        return true;
    for (const Move& m : tp.moves)
        if (m.kind != MoveKind::Dwell && m.kind != MoveKind::ToolChange && !axis_is_vertical(m.axis))
            return true;
    return false;
}

// A hand-dialled router cannot take its speed from the S word: tell the operator which dial
// setting to turn to whenever the setting changes. With `pause` a running spindle is stopped
// first and the program waits (M0) for the operator.
void dial_prompt(NcGen& g, const Machine& m, double rpm, bool pause) {
    const auto* d = nearest_speed_dial(m, rpm);
    if (!d || d->second == g.dial_rpm) return;
    g.dial_rpm = d->second;
    if (pause && g.last_rpm > 0) g.blk(g.c.spindle_off);
    char buf[96];
    std::snprintf(buf, sizeof(buf), " set the router speed dial to %g (about %.0f rpm)%s", d->first,
                  d->second, pause ? ", then resume" : "");
    // the pause and the instruction stand even with comments off
    const bool comments = g.opt.comments;
    g.opt.comments = true;
    g.comment(buf);
    g.opt.comments = comments;
    if (pause) g.blk("M0");
}

void emit_lines(NcGen& g, const std::string& lines) {
    std::istringstream in(lines);
    std::string l;
    while (std::getline(in, l)) g.blk(l);
}

// Lift clear and return the rotaries to zero before a 3-axis operation.
void unwind_rotaries(NcGen& g, const Kinematics& k) {
    if (!g.rot_known || (std::fabs(g.a1) < 1e-9 && std::fabs(g.a2) < 1e-9)) return;
    emit_lines(g, g.c.safe_retract);
    std::string b = g.c.rapid + " " + k.primary.letter + fmt_num(0, g.c.rot);
    if (!k.secondary.letter.empty()) b += " " + k.secondary.letter + fmt_num(0, g.c.rot);
    g.blk(b);
    g.last_motion = g.c.rapid;
    g.a1 = g.a2 = 0;
    g.pos = {1e9, 1e9, 1e9};
}

// A pose along the path: tool tip + axis in program coordinates.
struct Pose {
    Vec3 tip, axis;
};

// Emit one operation for a rotary machine. The toolpath is in part coordinates
// with per-move tool axes. Returns false (res.error set) when a pose is out of
// the machine's reach or the dialect cannot express it.
bool emit_multiaxis(NcGen& g, const Setup& setup, const Operation* op, const Toolpath& tp,
                    const Tool* tool, const Kinematics& kin, PostResult& res) {
    const PostConfig& c = g.c;
    const std::string who = "operation " + tp.op_id + ": ";
    auto prog_pt = [&](const Vec3& p) { return to_program(setup, nullptr, p); };
    auto prog_dir = [&](const Vec3& d) {
        const Vec3 a = to_program(setup, nullptr, d), o = to_program(setup, nullptr, {0, 0, 0});
        return normalized(Vec3{a.x - o.x, a.y - o.y, a.z - o.z});
    };
    const double tol = std::max(1e-4, g.opt.multiaxis_tolerance);
    const double op_tol = op ? std::max(op->tolerance, 1e-3) : 0.01;

    // one fixed tilted axis for the whole operation -> a 3+2 candidate
    bool constant = true;
    Vec3 axis0{0, 0, 1};
    bool have_axis = false;
    for (const Move& m : tp.moves) {
        if (m.kind == MoveKind::Dwell || m.kind == MoveKind::ToolChange) continue;
        const Vec3 a = normalized(m.axis);
        if (!have_axis) { axis0 = a; have_axis = true; }
        else if (a.x * axis0.x + a.y * axis0.y + a.z * axis0.z < 1 - 1e-9) constant = false;
    }
    std::string mode = g.opt.multiaxis_mode;
    if (mode.empty()) {
        if (c.multiaxis.empty()) mode = "";
        else if (constant && !c.tilt_plane_on.empty()) mode = "plane";
        else mode = (c.multiaxis == "tcp" && kin.tcp) ? "tcp" : "machine";
    }
    if (c.multiaxis.empty() && mode != "machine") {
        res.error = who + "the " + c.name + " post does not output rotary axes";
        return false;
    }
    if (mode == "plane" && (!constant || c.tilt_plane_on.empty())) {
        res.error = who + (constant ? "the " + c.name + " post has no tilted work-plane cycle"
                                    : "a 3+2 work plane needs one fixed tool axis");
        return false;
    }
    if (mode == "tcp" && !kin.tcp) {
        res.error = who + "TCP output needs a machine whose kinematics declare tcp";
        return false;
    }
    if (mode != "plane" && mode != "tcp" && mode != "machine") {
        res.error = who + "unknown multiaxis_mode '" + mode + "'";
        return false;
    }
    const bool tcp = mode == "tcp";
    const bool head = kin.type == KinematicsType::HeadHead || kin.type == KinematicsType::HeadTable;
    const double tool_len = tool ? tool->overall_length : 0;
    const bool wraps_stock = op && (op->type == OpType::RotaryWrap || op->type == OpType::Rotary4);
    const std::string L1 = kin.primary.letter, L2 = kin.secondary.letter;

    // the rotaries for the first pose, then lift, turn, and come down to it
    Joints prev;
    prev.a1 = g.a1;
    prev.a2 = g.a2;
    bool have_prev = g.rot_known;
    auto rot_words = [&](const Joints& j, bool all) {
        std::string w;
        if (all || std::fabs(j.a1 - g.a1) > 5e-7) w += " " + L1 + fmt_num(j.a1, c.rot);
        if (!L2.empty() && (all || std::fabs(j.a2 - g.a2) > 5e-7)) w += " " + L2 + fmt_num(j.a2, c.rot);
        return w;
    };
    bool tcp_active = false;
    // lift clear, turn the rotaries, and leave XYZ to the next block
    auto reorient = [&](const Joints& j) {
        if (tcp_active) { g.blk(c.tcp_off); tcp_active = false; }
        emit_lines(g, c.safe_retract);
        g.blk(c.rapid + rot_words(j, !g.rot_known));
        g.last_motion = c.rapid;
        g.a1 = j.a1;
        g.a2 = j.a2;
        g.rot_known = true;
        g.pos = {1e9, 1e9, 1e9};
    };

    if (mode == "plane") {
        Frame f = op && op->wcs ? frame_from_wcs(*op->wcs) : make_frame({0, 0, 0}, axis0, {1, 0, 0});
        f.z = axis0;
        f = make_frame(f.o, f.z, f.x);
        IkResult ik = inverse_kinematics(kin, prog_pt(f.o), prog_dir(f.z), have_prev ? &prev : nullptr, true);
        if (!ik.ok) { res.error = who + ik.error; return false; }
        Frame pf = make_frame(prog_pt(f.o), prog_dir(f.z), prog_dir(f.x));
        double ei, ej, ek;
        euler_zxz(pf, ei, ej, ek);
        g.comment(" 3+2 work plane");
        emit_lines(g, c.safe_retract);
        g.blk(c.tilt_plane_on + " X" + fmt_num(pf.o.x, c.xyz) + " Y" + fmt_num(pf.o.y, c.xyz) +
              " Z" + fmt_num(pf.o.z, c.xyz) + " I" + fmt_num(ei, c.rot) + " J" + fmt_num(ej, c.rot) +
              " K" + fmt_num(ek, c.rot));
        g.blk(c.tilt_plane_orient);
        g.a1 = ik.joints.a1;
        g.a2 = ik.joints.a2;
        g.rot_known = true;
        g.pos = {1e9, 1e9, 1e9};
        g.last_motion.clear();
        for (const Move& pm : tp.moves) {
            Move m = pm;
            m.to = f.to_local(pm.to);
            m.center = f.to_local(pm.center);
            switch (m.kind) {
                case MoveKind::Rapid:
                case MoveKind::Retract: g.motion(c.rapid, m.to, 0, false); break;
                case MoveKind::Arc:
                    if (c.arcs_supported) g.arc(m);
                    else g.motion(c.linear, m.to, m.feed, true);
                    break;
                case MoveKind::Dwell:
                    g.blk(c.dwell + " " + c.dwell_word +
                          fmt_num(c.dwell_seconds ? m.dwell_s : m.dwell_s * 1000, c.feed));
                    break;
                case MoveKind::ToolChange: break;
                default: g.motion(c.linear, m.to, m.feed, true); break;
            }
        }
        emit_lines(g, c.safe_retract);
        g.blk(c.tilt_plane_off);
        g.pos = {1e9, 1e9, 1e9};
        g.last_motion.clear();
        return true;
    }

    g.comment(tcp ? " simultaneous multi-axis, tool-centre-point" : " simultaneous multi-axis, joint positions");
    if (!tcp && head && !c.length_offset_code.empty()) g.blk(c.tcp_off);  // positions are the gauge point
    bool inverse = false;
    double last_f = -1;
    Pose cur{};
    bool have_cur = false;
    auto word_line = [&](const std::string& code, const Joints& j, const std::string& feed) {
        std::string b;
        if (!(c.modal_motion && code == g.last_motion)) { b = code; g.last_motion = code; }
        auto add = [&](const std::string& w) { if (!b.empty()) b += " "; b += w; };
        if (std::fabs(j.xyz.x - g.pos.x) > 5e-7 || g.pos.x > 1e8) add("X" + fmt_num(j.xyz.x, c.xyz));
        if (std::fabs(j.xyz.y - g.pos.y) > 5e-7 || g.pos.y > 1e8) add("Y" + fmt_num(j.xyz.y, c.xyz));
        if (std::fabs(j.xyz.z - g.pos.z) > 5e-7 || g.pos.z > 1e8) add("Z" + fmt_num(j.xyz.z, c.xyz));
        const std::string rw = rot_words(j, false);
        if (!rw.empty()) add(rw.substr(1));
        if (!feed.empty()) add(feed);
        if (!b.empty() && b != code) g.blk(b);
        g.pos = j.xyz;
        g.a1 = j.a1;
        g.a2 = j.a2;
        g.rot_known = true;
    };
    auto solve = [&](const Pose& p, const Joints* ref, Joints& out) {
        IkResult ik = inverse_kinematics(kin, p.tip, p.axis, ref, tcp, tool_len);
        if (!ik.ok) { res.error = who + ik.error; return false; }
        out = ik.joints;
        return true;
    };
    auto feed_to = [&](const Pose& to, double feed) -> bool {
        Joints j0 = prev, j1;
        if (!solve(to, &j0, j1)) return false;
        std::vector<std::pair<Pose, Joints>> segs;
        if (tcp) segs.push_back({to, j1});
        else {
            // the controller interpolates joints linearly: split until the tip
            // stays within tolerance of the straight tip path
            std::vector<std::tuple<Pose, Joints, Pose, Joints, int>> stack{{cur, j0, to, j1, 0}};
            std::vector<std::pair<Pose, Joints>> out_rev;
            while (!stack.empty()) {
                auto [pa, ja, pb, jb, depth] = stack.back();
                stack.pop_back();
                Joints jm;
                jm.xyz = {(ja.xyz.x + jb.xyz.x) / 2, (ja.xyz.y + jb.xyz.y) / 2, (ja.xyz.z + jb.xyz.z) / 2};
                jm.a1 = (ja.a1 + jb.a1) / 2;
                jm.a2 = (ja.a2 + jb.a2) / 2;
                Vec3 tip_m, axis_m;
                forward_kinematics(kin, jm, false, tool_len, tip_m, axis_m);
                const Vec3 want{(pa.tip.x + pb.tip.x) / 2, (pa.tip.y + pb.tip.y) / 2, (pa.tip.z + pb.tip.z) / 2};
                const double dev = std::hypot(std::hypot(tip_m.x - want.x, tip_m.y - want.y), tip_m.z - want.z);
                if (dev > tol && depth < 12) {
                    Pose pm{want, normalized({pa.axis.x + pb.axis.x, pa.axis.y + pb.axis.y, pa.axis.z + pb.axis.z})};
                    Joints jmid;
                    if (!solve(pm, &ja, jmid)) return false;
                    stack.push_back({pm, jmid, pb, jb, depth + 1});  // second half after
                    stack.push_back({pa, ja, pm, jmid, depth + 1});
                } else {
                    segs.push_back({pb, jb});
                }
            }
        }
        Pose from = cur;
        Joints jf = j0;
        for (auto& [p, j] : segs) {
            const bool rot_moves = std::fabs(j.a1 - jf.a1) > 1e-7 || std::fabs(j.a2 - jf.a2) > 1e-7;
            std::string fw;
            if (!tcp && rot_moves) {
                const double d = std::hypot(std::hypot(p.tip.x - from.tip.x, p.tip.y - from.tip.y),
                                            p.tip.z - from.tip.z);
                const double travel = d > 1e-6 ? d : std::max(std::fabs(j.a1 - jf.a1), std::fabs(j.a2 - jf.a2));
                if (!inverse) { g.blk(c.inverse_time); inverse = true; last_f = -1; }
                const double fi = feed / std::max(travel, 1e-6);
                fw = "F" + fmt_num(fi, NumFmt{3, true, true, false});
                last_f = -1;
            } else {
                if (inverse) { g.blk(c.feed_per_min); inverse = false; last_f = -1; }
                if (std::fabs(feed - last_f) > 1e-6) { fw = "F" + fmt_num(feed, c.feed); last_f = feed; }
            }
            word_line(c.linear, j, fw);
            from = p;
            jf = j;
        }
        prev = jf;
        cur = to;
        return true;
    };

    for (const Move& pm : tp.moves) {
        if (pm.kind == MoveKind::ToolChange) continue;
        if (pm.kind == MoveKind::Dwell) {
            g.blk(c.dwell + " " + c.dwell_word +
                  fmt_num(c.dwell_seconds ? pm.dwell_s : pm.dwell_s * 1000, c.feed));
            continue;
        }
        const Pose to{prog_pt(pm.to), prog_dir(pm.axis)};
        const bool rapid = pm.kind == MoveKind::Rapid || pm.kind == MoveKind::Retract;
        if (rapid || !have_cur) {
            Joints j;
            if (!solve(to, have_prev ? &prev : nullptr, j)) return false;
            const bool turns = !g.rot_known || std::fabs(j.a1 - g.a1) > 1e-3 ||
                               (!L2.empty() && std::fabs(j.a2 - g.a2) > 1e-3);
            if (inverse) { g.blk(c.feed_per_min); inverse = false; last_f = -1; }
            // turning about the stock's own axis at the clearance radius is safe;
            // any other reorientation lifts clear first
            if (turns && (!wraps_stock || !have_cur)) reorient(j);
            if (tcp && !tcp_active) {
                g.blk(c.tcp_on + " H" + std::to_string(tp.tool_number));
                tcp_active = true;
            }
            if (rapid) {
                word_line(c.rapid, j, "");
            } else {
                last_f = pm.feed;
                word_line(c.linear, j, "F" + fmt_num(pm.feed, c.feed));
            }
            prev = j;
            have_prev = true;
            cur = to;
            have_cur = true;
            continue;
        }
        if (pm.kind == MoveKind::Arc) {
            for (const Vec3& q : arc_chords(cur.tip, to.tip, prog_pt(pm.center), pm.ccw, to.axis, op_tol))
                if (!feed_to({q, to.axis}, pm.feed)) return false;
            continue;
        }
        if (!feed_to(to, pm.feed)) return false;
    }
    if (inverse) g.blk(c.feed_per_min);
    if (tcp_active) g.blk(c.tcp_off);
    g.last_feed = -1;
    return true;
}

// pull the resolved rpm/feed/plunge out of a generated toolpath
void path_speeds(const Toolpath& tp, int& rpm, double& cut_feed, double& plunge_feed) {
    rpm = 0; cut_feed = 0; plunge_feed = 0;
    for (auto& m : tp.moves) {
        if (rpm == 0 && m.spindle_rpm > 0) rpm = m.spindle_rpm;
        if (cut_feed == 0 && (m.kind == MoveKind::Cut || m.kind == MoveKind::Arc) && m.feed > 0) cut_feed = m.feed;
        if (plunge_feed == 0 && m.kind == MoveKind::Plunge && m.feed > 0) plunge_feed = m.feed;
    }
    if (cut_feed == 0) cut_feed = plunge_feed > 0 ? plunge_feed : 300;
    if (plunge_feed == 0) plunge_feed = cut_feed * 0.4;
}

std::string drill_cycle_code(const PostConfig& c, const std::string& cyc) {
    if (cyc == "peck" || cyc == "deep") return c.cycle_peck;
    if (cyc == "chipbreak") return c.cycle_chipbreak;
    if (cyc == "tap" || cyc == "rigidtap") return c.cycle_tap;
    if (cyc == "ream") return c.cycle_ream;
    if (cyc == "bore" || cyc == "backbore") return c.cycle_bore;
    if (cyc == "spot") return "G82";
    return c.cycle_drill;
}

// Express a world-frame point in a work-coordinate-system's local (program) frame:
// p_local = Rᵀ·(p − origin), where R = [x_dir | y_dir | z_dir] is the WCS orientation
// and y_dir = z_dir × x_dir. For an identity WCS (origin 0, axes aligned) this is the
// identity, so unshifted/unrotated offsets pass through unchanged. Used to place canned
// drill points correctly under a per-op work offset (D2).
Vec3 to_wcs_local(const WCS& w, const Vec3& p) {
    const Vec3& x = w.x_dir;
    const Vec3& z = w.z_dir;
    Vec3 y{z.y * x.z - z.z * x.y, z.z * x.x - z.x * x.z, z.x * x.y - z.y * x.x};
    Vec3 d{p.x - w.origin.x, p.y - w.origin.y, p.z - w.origin.z};
    return Vec3{x.x * d.x + x.y * d.y + x.z * d.z,
                y.x * d.x + y.y * d.y + y.z * d.z,
                z.x * d.x + z.y * d.y + z.z * d.z};
}
}  // namespace

Vec3 to_program(const Setup& setup, const Operation* op, const Vec3& p) {
    WCS w = op && op->wcs ? *op->wcs : setup.wcs;
    if (setup.machine.kind == MachineKind::Lathe) return {p.x, p.y, p.z - w.origin.z};
    const double len = std::hypot(w.x_dir.x, w.x_dir.y);
    if (len > 1e-9) w.x_dir = {w.x_dir.x / len, w.x_dir.y / len, 0};
    return to_wcs_local(w, p);
}

// ───────────────────────────────────────────────────── machine / post fit ──
namespace {
bool cut_head_machine(const Machine& m) {
    return m.kind == MachineKind::Laser || m.kind == MachineKind::Plasma || m.kind == MachineKind::Waterjet;
}
PostFit post_fit_config(const Machine& m, const PostConfig& c) {
    PostFit f;
    const std::string kind = to_string(m.kind);
    if (m.kind == MachineKind::Lathe && !c.lathe) f.errors.push_back("turn_dialect_not_lathe");
    if (m.kind != MachineKind::Lathe && c.lathe) f.errors.push_back("turn_dialect_requires_lathe");
    if (!c.process.empty() && !cut_head_machine(m))
        f.errors.push_back("post_dialect_requires_cut_head: " + c.id + " drives a " + c.process + " machine");
    else if (!c.process.empty() && c.process != kind)
        f.errors.push_back("post_dialect_process_mismatch: " + c.id + " is a " + c.process +
                           " dialect but the machine is " + kind);
    // A milling dialect on a cut head gates it with spindle words and no process control;
    // lasers on Marlin (laser_mode) are the one milling dialect made for it.
    if (c.process.empty() && cut_head_machine(m) && !c.laser_mode)
        f.warnings.push_back(std::string("post_dialect_not_cut_head: ") + c.id +
                             " is a milling dialect, so the " + kind +
                             " head is switched by spindle words; post with a " + kind +
                             " dialect (cam_post_dialects)");
    const Kinematics kin = effective_kinematics(m);
    if (has_rotary(kin) && c.multiaxis.empty())
        f.warnings.push_back("post_dialect_no_rotary: " + c.id + " does not output rotary axes, so only "
                             "3-axis operations of this " + kind + " can be posted");
    else if (is_five_axis(kin) && c.multiaxis == "tcp" && !kin.tcp)
        f.warnings.push_back("post_machine_no_tcp: the machine has no tool-centre-point control, so " +
                             c.id + " posts 4/5-axis moves as machine joint positions with inverse-time "
                             "feed; they are valid only for the rotary pivots in the profile");
    return f;
}
}  // namespace

bool post_dialect_known(const std::string& id) {
    const auto ids = post_dialect_ids();
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}

PostFit post_fit(const Machine& m, const std::string& dialect_id, const json& overrides) {
    if (!post_dialect_known(dialect_id)) {
        PostFit f;
        f.errors.push_back("unknown_post_dialect: '" + dialect_id + "' is not a post dialect (cam_post_dialects lists them)");
        return f;
    }
    PostConfig c = post_dialect(dialect_id);
    apply_post_overrides(c, overrides);
    return post_fit_config(m, c);
}

// ──────────────────────────────────────────────────────────── post_setup ──
PostResult post_setup(const Setup& setup, const ToolLibrary& tools, const std::string& dialect_id,
                      const std::vector<Toolpath>& toolpaths, const PostOptions& opt) {
    PostResult res;
    if (!post_dialect_known(dialect_id)) {
        res.ok = false;
        res.error = "unknown_post_dialect: '" + dialect_id + "' is not a post dialect (cam_post_dialects lists them)";
        return res;
    }
    PostConfig c = post_dialect(dialect_id);
    {
        std::vector<std::string> unknown;
        apply_post_overrides(c, opt.overrides, &unknown);
        for (const std::string& k : unknown)
            res.warnings.push_back("post override '" + k + "' is not a post setting; ignored");
    }
    {
        const PostFit fit = post_fit_config(setup.machine, c);
        if (!fit.ok()) {
            res.ok = false;
            res.error = fit.errors.front();
            return res;
        }
        for (const std::string& w : fit.warnings) res.warnings.push_back(w);
    }
    NcGen g(c, opt);
    bool metric = opt.metric;
    const Kinematics kin = effective_kinematics(setup.machine);

    // count distinct tools used
    int multi = 0;
    {
        int prev = -999;
        for (auto& tp : toolpaths) { if (tp.tool_number != prev) ++multi; prev = tp.tool_number; }
    }

    // ── header ──
    if (!c.first_line.empty()) g.raw(c.first_line);
    if (c.percent_wrap) g.raw("%");
    // The program number is the program's name, never a sequenced block.
    if (c.program_numbers) g.raw("O" + std::to_string(opt.program_number % 10000 == 0 ? 1000 : opt.program_number));
    g.comment(" " + opt.program_name + " - " + setup.name);
    g.comment(" post: " + c.name + "  machine: " + setup.machine.name);
    if (!c.program_begin.empty()) g.blk(c.program_begin);
    g.blk(metric ? c.units_metric : c.units_imperial);
    g.blk(c.abs_mode);
    if (g.lathe) {
        g.blk(c.plane_xz);
        g.blk(c.diameter_mode ? c.diameter_on : c.radius_on);
    } else {
        g.blk(c.plane_xy);
    }
    if (c.comp_supported) g.blk(c.comp_off);
    if (c.canned_drill) g.blk(c.cycle_cancel);

    // ── per operation ──
    int last_tool = -999;
    // index operations by id for canned-cycle metadata
    for (const Toolpath& tp : toolpaths) {
        const Operation* op = nullptr;
        for (auto& o : setup.operations) if (o.id == tp.op_id) { op = &o; break; }
        const WCS& frame = op && op->wcs ? *op->wcs : setup.wcs;
        const bool multi = !g.lathe && path_is_multiaxis(tp, op);
        if (multi && !has_rotary(kin)) {
            res.ok = false;
            res.error = "operation " + tp.op_id + ": the toolpath tilts the tool axis, but the "
                        "machine has no rotary axes; use a mill4/mill5 machine or turn the part";
            return res;
        }
        auto tilted = [](const WCS& w) {
            return std::hypot(w.z_dir.x, w.z_dir.y) > 1e-9 || w.z_dir.z <= 0 ||
                   std::fabs(w.x_dir.z) > 1e-9 || std::hypot(w.x_dir.x, w.x_dir.y) < 1e-9;
        };
        if (!g.lathe && (multi ? tilted(setup.wcs) : tilted(frame))) {
            res.ok = false;
            res.error = "operation " + tp.op_id + ": the work coordinate system tilts the "
                        "tool axis; keep the setup's +Z up and tilt the operation's work plane on "
                        "a 4/5-axis machine";
            return res;
        }
        auto in_program = [&](Move m) {
            m.to = to_program(setup, op, m.to);
            m.center = to_program(setup, op, m.center);
            return m;
        };
        int rpm; double cutF, plungeF;
        path_speeds(tp, rpm, cutF, plungeF);
        // A hand-dialled router runs at its dial setting: post that speed, not the request.
        if (rpm > 0)
            if (const auto* d = nearest_speed_dial(setup.machine, rpm)) rpm = (int)std::lround(d->second);
        bool per_rev = op &&
                       op->extra.value("feed_mode", std::string("per_min")) == "per_rev";
        if (per_rev && !g.lathe) {
            res.ok = false;
            res.error = "operation " + tp.op_id + ": G95 requires a lathe post";
            return res;
        }
        if (per_rev && rpm <= 0) {
            res.ok = false;
            res.error = "operation " + tp.op_id + ": G95 requires positive spindle rpm";
            return res;
        }
        // threads and taps post their lead, not these synchronised mm/min feeds
        const bool synced = op && (op->type == OpType::TurnThread ||
                                   (op->type == OpType::TurnDrill && (op->cycle == "tap" || op->cycle == "rigidtap")));
        if (per_rev && !synced) {
            for (const Move& m : tp.moves) {
                if (m.feed <= 0) continue;
                double fpr = m.feed / rpm;
                if (fpr < 0.001 || fpr > 2.0) {
                    res.ok = false;
                    res.error = "operation " + tp.op_id + ": G95 feed outside [0.001, 2.0] mm/rev";
                    return res;
                }
            }
        }
        if (g.per_rev != per_rev) g.last_feed = -1;
        g.per_rev = per_rev;
        g.feed_rpm = rpm;
        // tool change
        if (tp.tool_number != last_tool) {
            const Tool* t = tools.find(tp.tool_number);
            g.comment(t ? (" T" + std::to_string(tp.tool_number) + " " + t->name) : (" T" + std::to_string(tp.tool_number)));
            std::ostringstream tc;
            tc << "T" << tp.tool_number;
            if (c.turret_offset_word) {
                char tw[24];
                std::snprintf(tw, sizeof(tw), "T%02d%02d", tp.tool_number, tp.tool_number);
                g.blk(tw);  // turret station + its geometry/wear offset
                ++g.tool_changes;
            } else if (!c.tool_change.empty()) {
                if (c.tool_word_before_change) { g.blk(tc.str()); g.blk(c.tool_change); }
                else g.blk(c.tool_change + " " + tc.str());
                ++g.tool_changes;
            } else if (c.manual_tool_change) {
                if (last_tool != -999) {
                    // Retract is already done by the previous path; stop the spindle and
                    // pause so the operator changes the tool (and re-zeroes Z).
                    g.blk(c.spindle_off);
                    g.comment(" change to T" + std::to_string(tp.tool_number) + ", set Z zero, resume");
                    dial_prompt(g, setup.machine, rpm, false);
                    g.blk("M0");
                }
                g.blk(tc.str());
                ++g.tool_changes;
            }
            if (c.length_offset && !c.turret_offset_word) g.blk(c.length_offset_code + " H" + std::to_string(tp.tool_number));
            last_tool = tp.tool_number;
            g.last_rpm = -1;  // force respeed
        }
        if (!multi && has_rotary(kin)) unwind_rotaries(g, kin);
        // work offset + spindle + coolant at op start
        if (op) {
            if (c.work_offset) {
                if (frame.offset_sub > 0)  // extended work offset: G54.1 P<n> (D4)
                    g.blk("G" + std::to_string(frame.offset) + ".1 P" + std::to_string(frame.offset_sub));
                else
                    g.blk("G" + std::to_string(frame.offset));
            }
        }
        if (g.lathe && op)
            g.blk(per_rev ? c.feed_per_rev : c.feed_per_min);
        bool head = (setup.machine.kind == MachineKind::Laser || setup.machine.kind == MachineKind::Plasma ||
                     setup.machine.kind == MachineKind::Waterjet);
        if (g.lathe && op && op->surface_speed_mode == "css") {
            if (op->max_turn_rpm <= 0 || op->css <= 0) {
                res.ok = false;
                res.error = "turn_css_requires_speed_and_rpm_clamp";
                return res;
            }
            if (!c.css_clamp.empty())
                g.blk(c.css_clamp + " S" + fmt_num(op->max_turn_rpm, g.c.rpm));
            std::ostringstream css;
            css << c.css_on << " S" << fmt_num(op->css, g.c.rpm);
            if (c.css_clamp.empty()) css << " D" << fmt_num(op->max_turn_rpm, g.c.rpm);
            g.blk(css.str());
            // G96 selects surface-speed control but does not start the spindle.
            g.blk(op->spindle_dir < 0 ? c.spindle_ccw : c.spindle_cw);
            g.last_rpm = rpm;
            g.css_active = true;
        } else if (g.lathe && rpm > 0 && (g.css_active || g.last_rpm < 0)) {
            // Leave surface-speed mode before an S word: under G96 it would be read as m/min.
            g.blk(c.css_off);
            g.css_active = false;
            g.last_rpm = -1;
        }
        if (!head && rpm > 0 && rpm != g.last_rpm) {
            dial_prompt(g, setup.machine, rpm, true);
            g.spindle(rpm, op ? op->spindle_dir : 1);
        }
        if (!head && op) g.coolant(op->coolant, setup.machine);
        if (multi) {
            if (!emit_multiaxis(g, setup, op, tp, tools.find(tp.tool_number), kin, res)) {
                res.ok = false;
                return res;
            }
            continue;
        }

        // Establish milling clearance before traversing to the entry point.
        // The previous XY may belong to another tool or work offset.
        if (!g.lathe && !head && op && !tp.moves.empty() &&
            tp.moves.front().kind == MoveKind::Rapid &&
            std::fabs(in_program(tp.moves.front()).to.z - (op->heights.clearance - frame.origin.z)) < 1e-7) {
            const double z = in_program(tp.moves.front()).to.z;
            g.blk(c.rapid + " " + g.axis("Z", z, c.xyz));
            g.last_motion = c.rapid;
            g.pos = {1e9, 1e9, z};
        }

        // ── drilling canned cycle path ──
        bool drilled_canned = false;
        if (op && op->type == OpType::Drill && c.canned_drill && op->geometry.contains("points") &&
            !drill_cycle_code(c, op->cycle).empty()) {
            std::string code = drill_cycle_code(c, op->cycle);
            double Rp = op->heights.retract - frame.origin.z;
            double Zb = op->heights.bottom - op->tip_through - frame.origin.z;
            double F = g.nc_feed(plungeF);
            g.blk(c.cycle_retract_g99);
            bool first = true;
            for (auto& pj : op->geometry["points"]) {
                const Vec3 p = to_program(setup, op, vec3_from_json(pj));
                std::ostringstream b;
                if (first) {
                    b << code << " X" << fmt_num(p.x, c.xyz) << " Y" << fmt_num(p.y, c.xyz)
                      << " Z" << fmt_num(Zb, c.xyz) << " R" << fmt_num(Rp, c.xyz);
                    if (op->cycle == "peck" || op->cycle == "deep" || op->cycle == "chipbreak")
                        b << " Q" << fmt_num(op->peck > 0 ? op->peck : 1.0, c.xyz);
                    if (op->cycle == "spot" && op->dwell > 0)
                        b << " P" << fmt_num(c.dwell_seconds ? op->dwell : op->dwell * 1000, c.feed);
                    b << " F" << fmt_num(F, per_rev ? NumFmt{4, false, true, false} : c.feed);
                    first = false;
                } else {
                    b << "X" << fmt_num(p.x, c.xyz) << " Y" << fmt_num(p.y, c.xyz);
                }
                g.blk(b.str());
                g.pos = {p.x, p.y, Rp};
            }
            g.blk(c.cycle_cancel);
            drilled_canned = true;
        }

        // ── lathe cycles: threading, centre-line tapping, canned roughing ──
        const double xd = g.diameter ? 2.0 : 1.0;  // X-unit factor (diameter mode)
        const double oz = frame.origin.z;
        const NumFmt lead_fmt{4, false, true, false};
        auto sync_move = [&](const Vec3& to, double lead) {
            std::ostringstream b;
            b << c.thread_longhand << " " << g.axis("X", to.x * xd, c.xyz) << " "
              << g.axis("Z", to.z, c.xyz) << " " << c.thread_lead_word << fmt_num(lead, lead_fmt);
            g.blk(b.str());
            g.pos = to;
            g.last_motion = c.thread_longhand;
            g.last_feed = -1;
        };
        auto emit_plain = [&](const Move& m) {
            if (m.kind == MoveKind::Dwell)
                g.blk(c.dwell + " " + c.dwell_word +
                      fmt_num(c.dwell_seconds ? m.dwell_s : m.dwell_s * 1000, c.feed));
            else if (m.kind == MoveKind::Rapid || m.kind == MoveKind::Retract)
                g.motion(c.rapid, m.to, 0, false);
        };
        if (g.lathe && op && op->type == OpType::TurnThread) {
            if (op->surface_speed_mode == "css") {
                res.ok = false;
                res.error = "operation " + tp.op_id + ": turn_thread_requires_fixed_rpm";
                return res;
            }
            const turn::ThreadPlan plan = turn::plan_thread(*op, setup.stock);
            if (!plan.ok) {
                res.ok = false;
                res.error = "operation " + tp.op_id + ": " + plan.error;
                return res;
            }
            const std::string& style = c.thread_style;
            const bool longhand = op->cycle == "longhand" || style.empty() ||
                                  ((style == "linuxcnc" || style == "haas") && plan.taper != 0) ||
                                  (style == "fanuc2" && !plan.constant_area);
            if (longhand && c.thread_longhand.empty()) {
                res.ok = false;
                res.error = "operation " + tp.op_id + ": turn_thread_cycle_unsupported";
                return res;
            }
            if (longhand) {
                if (op->cycle != "longhand")
                    res.warnings.push_back("operation " + tp.op_id + ": " + c.name +
                                           " has no canned cycle for this thread; posted long-hand");
                for (const Move& part_move : tp.moves) {
                    const Move m = in_program(part_move);
                    if (m.kind == MoveKind::Cut) sync_move(m.to, plan.lead);
                    else emit_plain(m);
                }
            } else {
                const double away = plan.left_hand ? -1.0 : 1.0;
                const double z_end = plan.z_end - oz;
                for (int s = 0; s < plan.starts; ++s) {
                    const double az = plan.approach_z + away * s * plan.pitch - oz;
                    const Vec3 start{plan.drive_r, 0, az};
                    g.motion(c.rapid, start, 0, false);
                    std::ostringstream cy;
                    if (style == "linuxcnc") {
                        cy << c.thread_cycle << " P" << fmt_num(plan.lead, lead_fmt)
                           << " Z" << fmt_num(z_end, c.xyz)
                           << " I" << fmt_num((plan.crest_r - plan.drive_r) * xd, c.arc)
                           << " J" << fmt_num(plan.first_infeed * xd, c.arc);
                        if (plan.constant_area) cy << " R2";
                        cy << " K" << fmt_num(plan.depth * xd, c.arc);
                        if (plan.infeed_angle > 0) cy << " Q" << fmt_num(plan.infeed_angle, lead_fmt);
                        cy << " H" << plan.spring;
                    } else if (style == "fanuc2") {
                        int aa = (int)std::lround(plan.thread_angle);
                        if (aa != 80 && aa != 60 && aa != 55 && aa != 30 && aa != 29) aa = 60;
                        if (plan.infeed_angle <= 0) aa = 0;  // radial infeed
                        const long dmin = std::max(1L, std::lround(std::min(0.05, plan.first_infeed) * 1000));
                        char p1[64];
                        std::snprintf(p1, sizeof(p1), " P%02d00%02d Q%ld R0", std::min(99, plan.spring), aa, dmin);
                        g.blk(c.thread_cycle + p1);
                        cy << c.thread_cycle << " " << g.axis("X", plan.cut_r(plan.z_end, plan.depth) * xd, c.xyz)
                           << " Z" << fmt_num(z_end, c.xyz);
                        if (plan.taper != 0) cy << " R" << fmt_num(-plan.taper, c.arc);
                        cy << " P" << std::lround(plan.depth * 1000)
                           << " Q" << std::lround(plan.first_infeed * 1000)
                           << " F" << fmt_num(plan.lead, lead_fmt);
                    } else {  // haas
                        cy << c.thread_cycle << " " << g.axis("X", plan.cut_r(plan.z_end, plan.depth) * xd, c.xyz)
                           << " Z" << fmt_num(z_end, c.xyz)
                           << " K" << fmt_num(plan.depth, c.arc)
                           << " D" << fmt_num(plan.first_infeed, c.arc)
                           << " F" << fmt_num(plan.lead, lead_fmt)
                           << " A" << (plan.infeed_angle > 0 ? (int)std::lround(plan.thread_angle) : 0)
                           << " P" << (plan.constant_area ? 1 : 3);
                    }
                    g.blk(cy.str());
                    g.pos = start;  // the cycle returns to its start point
                    g.last_motion.clear();
                    g.last_feed = -1;
                }
            }
            drilled_canned = true;
        }
        if (g.lathe && op && op->type == OpType::TurnDrill && (op->cycle == "tap" || op->cycle == "rigidtap")) {
            const Tool* tt = tools.find(tp.tool_number);
            const double pitch = tt && tt->thread_pitch > 0 ? tt->thread_pitch : op->thread_pitch;
            int cuts = 0;
            for (const Move& part_move : tp.moves) {
                const Move m = in_program(part_move);
                if (m.kind != MoveKind::Cut) { emit_plain(m); continue; }
                if (!c.rigid_tap.empty()) {
                    if (cuts++ == 0) {
                        g.blk(c.rigid_tap + " Z" + fmt_num(m.to.z, c.xyz) + " K" + fmt_num(pitch, lead_fmt));
                        g.last_motion.clear();
                    }
                    continue;  // G33.1 reverses and returns by itself
                }
                if (cuts++ == 1) g.blk(op->spindle_dir < 0 ? c.spindle_cw : c.spindle_ccw);  // back out
                sync_move(m.to, pitch);
                if (cuts == 2) g.blk(op->spindle_dir < 0 ? c.spindle_ccw : c.spindle_cw);
            }
            drilled_canned = true;
        }
        if (g.lathe && op && op->type == OpType::TurnRough && op->cycle == "canned") {
            std::string why;
            std::vector<turn::ZR> prof;
            if (c.rough_cycle.empty()) why = c.name + " has no roughing cycle";
            else if (op->back_turn) why = "back-turning has no canned roughing cycle";
            else if (op->geometry.contains("profile"))
                prof = turn::read_profile(op->geometry["profile"], std::max(1e-3, op->tolerance), &why);
            // from the free end toward the chuck: Z must not reverse; X may (G71 type II pockets)
            bool type2 = false;
            if (why.empty()) {
                if (prof.front().z < prof.back().z) std::reverse(prof.begin(), prof.end());
                for (size_t i = 0; i + 1 < prof.size() && why.empty(); ++i) {
                    if (prof[i + 1].z > prof[i].z + 1e-9) why = "the profile reverses in Z (undercut)";
                    const double dr = prof[i + 1].r - prof[i].r;
                    if (op->id_op ? dr > 1e-9 : dr < -1e-9) type2 = true;
                }
            }
            if (!why.empty()) {
                res.warnings.push_back("operation " + tp.op_id + ": canned roughing not posted (" + why +
                                       "); posted long-hand");
            } else {
                double stock_r = setup.stock.radius > 0 ? setup.stock.radius : setup.stock.max.x;
                double prof_hi = 0, z_hi = prof.front().z;
                for (const auto& q : prof) prof_hi = std::max(prof_hi, q.r);
                const double clr = op->turn_clearance > 0 ? op->turn_clearance : 1.0;
                double zlo = 0, zhi = 0;
                if (setup.stock.height > 0) zhi = setup.stock.base.z + setup.stock.height;
                else if (setup.stock.max.z > setup.stock.min.z) zhi = setup.stock.max.z;
                else zhi = z_hi;
                (void)zlo;
                const double bore = op->extra.value("bore_radius", 0.0);
                const double start_r = op->id_op ? std::max(0.0, bore - clr) : std::max(stock_r, prof_hi) + clr;
                const Vec3 start{start_r, 0, std::max(zhi, z_hi) + clr - oz};
                g.motion(c.rapid, start, 0, false);
                const double doc = op->stepdown > 0 ? op->stepdown : 0.5;
                const double stl = std::max(0.0, op->stock_to_leave);
                const std::string F = g.feed_word(cutF);
                const bool numbered = c.sequence_numbers || opt.sequence_numbers;
                const int before = c.rough_cycle == "fanuc2" ? 2 : 1;
                int ns, nf;
                if (numbered) {
                    ns = g.seq + before * c.seq_inc;
                    nf = ns + (int)(prof.size() - 1) * c.seq_inc;
                } else {
                    ns = g.next_label++;
                    nf = g.next_label++;
                }
                std::ostringstream u_w;
                u_w << " U" << fmt_num((op->id_op ? -stl : stl) * xd, c.arc)
                    << " W" << fmt_num(std::max(0.0, op->stock_to_leave_axial), c.arc);
                if (c.rough_cycle == "fanuc2") {
                    g.blk("G71 U" + fmt_num(doc, c.arc) + " R" + fmt_num(std::min(clr, 0.5), c.arc));
                    g.blk("G71 P" + std::to_string(ns) + " Q" + std::to_string(nf) + u_w.str() + " " + F);
                } else {
                    g.blk("G71 P" + std::to_string(ns) + " Q" + std::to_string(nf) + u_w.str() +
                          " D" + fmt_num(doc, c.arc) + " " + F);
                }
                for (size_t i = 0; i < prof.size(); ++i) {
                    std::ostringstream b;
                    const std::string xw = g.axis("X", prof[i].r * xd, c.xyz);
                    const std::string zw = g.axis("Z", prof[i].z - oz, c.xyz);
                    if (i == 0) b << c.rapid << " " << xw << (type2 ? " " + zw : std::string());
                    else b << c.linear << " " << xw << " " << zw << (i == 1 ? " " + F : std::string());
                    const bool label = !numbered && (i == 0 || i + 1 == prof.size());
                    if (label) g.raw("N" + std::to_string(i == 0 ? ns : nf) + " " + b.str());
                    else g.blk(b.str());
                }
                if (op->finish_passes > 0)
                    g.blk("G70 P" + std::to_string(ns) + " Q" + std::to_string(nf));
                g.pos = start;
                g.last_motion.clear();
                g.last_feed = -1;
                drilled_canned = true;
            }
        }
        // ── cut head: beam / torch / jet gating ──
        // The head descends with the beam off and fires at the pierce: at the pierce
        // dwell, at the settle from pierce height to cut height, or at the first feed
        // move. Marking moves (Move::mark) run the marking tool or reduced laser power.
        if (head && !drilled_canned) {
            if (op && !c.material_select.empty() && op->extra.contains("plasma_material") &&
                op->extra["plasma_material"].is_number_integer())
            {
                g.blk(c.material_select + " P" + std::to_string(op->extra["plasma_material"].get<int>()));
                g.blk(c.material_wait);
            }
            bool beam_mark = false;
            bool thc_active = false;
            auto beam_off = [&]() {
                if (!g.beam_on) return;
                if (thc_active) { g.blk(c.thc_off); thc_active = false; }
                g.blk(beam_mark && !c.mark_off.empty() ? c.mark_off : c.torch_off);
                g.beam_on = false;
            };
            auto beam_on = [&](bool mark) -> bool {
                std::string line = c.torch_on;
                double power = op ? op->power : 0;
                if (mark) {
                    if (c.mark_on.empty() && !c.laser_mode) return false;
                    if (!c.mark_on.empty()) line = c.mark_on;
                    // lasers mark at reduced power (op extra.mark_power, default 10%)
                    power = !c.laser_mode ? 0
                          : op && op->extra.contains("mark_power") && op->extra["mark_power"].is_number()
                                ? op->extra["mark_power"].get<double>() : 0.1;
                }
                if (c.power_word && power > 0) line += " S" + fmt_num(power * c.power_max, g.c.rpm);
                g.blk(line);
                g.beam_on = true;
                beam_mark = mark;
                return true;
            };
            MoveKind prev = MoveKind::Rapid;
            for (const Move& part_move : tp.moves) {
                const Move m = in_program(part_move);
                switch (m.kind) {
                    case MoveKind::Rapid:
                    case MoveKind::Retract:
                        beam_off();
                        g.motion(c.rapid, m.to, 0, false);
                        break;
                    case MoveKind::Plunge:
                        // initial height sensing: find the plate before each pierce
                        if (!g.beam_on && prev != MoveKind::Plunge && c.head_z && !c.ihs.empty()) {
                            std::string lines = c.ihs;
                            const double top = (op ? op->heights.top : 0) - frame.origin.z;
                            for (size_t at; (at = lines.find("{top}")) != std::string::npos;)
                                lines.replace(at, 5, fmt_num(top, c.xyz));
                            emit_lines(g, lines);
                            g.pos.z = 1e9;          // the probe left Z where the plate is
                            g.last_motion.clear();  // G38.x is the modal motion now
                            g.last_feed = -1;
                        }
                        if (!g.beam_on && prev == MoveKind::Plunge) beam_on(false);
                        g.motion(c.linear, m.to, m.feed, true);
                        break;
                    case MoveKind::Dwell:
                        if (!g.beam_on) beam_on(false);
                        if (!c.controller_pierce)
                            g.blk(c.dwell + " " + c.dwell_word +
                                  fmt_num(c.dwell_seconds ? m.dwell_s : m.dwell_s * 1000, c.feed));
                        break;
                    case MoveKind::Lead:
                    case MoveKind::Cut:
                    case MoveKind::Arc:
                        if (g.beam_on && beam_mark != m.mark) beam_off();
                        if (!g.beam_on && !beam_on(m.mark)) {
                            res.ok = false;
                            res.error = "operation " + tp.op_id + ": post dialect " + c.id +
                                        " has no marking tool (set mark_on)";
                            return res;
                        }
                        // torch height control takes Z once the torch is down at cut height
                        if (!thc_active && !m.mark && !c.thc_on.empty() &&
                            (m.kind == MoveKind::Cut || m.kind == MoveKind::Arc)) {
                            g.blk(c.thc_on);
                            thc_active = true;
                        }
                        if (m.kind == MoveKind::Arc && c.arcs_supported) g.arc(m);
                        else g.motion(c.linear, m.to, m.feed, true);
                        break;
                    case MoveKind::ToolChange:
                        break;
                }
                prev = m.kind;
            }
            beam_off();
        }

        // ── general move emission ──
        if (!drilled_canned && !head) {
            // Lathe nose-radius compensation in the control: switch on with the lead-in,
            // off with the lead-out (G42 for OD toward the chuck, mirrored for ID/back-turning).
            const bool lathe_comp = g.lathe && op && op->comp_in_control && op->type == OpType::TurnFinish;
            const std::string& comp_code = op && op->back_turn != op->id_op ? c.comp_left : c.comp_right;
            bool comp_on = false;
            for (const Move& part_move : tp.moves) {
                const Move m = in_program(part_move);
                if (lathe_comp && m.kind == MoveKind::Lead) {
                    g.blk(comp_on ? c.comp_off : comp_code);
                    comp_on = !comp_on;
                }
                switch (m.kind) {
                    case MoveKind::Rapid:
                    case MoveKind::Retract:
                        g.motion(c.rapid, m.to, 0, false);
                        break;
                    case MoveKind::Plunge:
                    case MoveKind::Lead:
                    case MoveKind::Cut:
                        g.motion(c.linear, m.to, m.feed, true);
                        break;
                    case MoveKind::Arc:
                        if (c.arcs_supported) g.arc(m);
                        else g.motion(c.linear, m.to, m.feed, true);
                        break;
                    case MoveKind::Dwell:
                        g.blk(c.dwell + " " + c.dwell_word + fmt_num(c.dwell_seconds ? m.dwell_s : m.dwell_s * 1000, c.feed));
                        break;
                    case MoveKind::ToolChange:
                        break;
                }
            }
        }
    }

    // ── footer ──
    if (has_rotary(kin)) unwind_rotaries(g, kin);
    if (setup.machine.kind != MachineKind::Laser &&
        setup.machine.kind != MachineKind::Plasma &&
        setup.machine.kind != MachineKind::Waterjet)
        g.blk(g.c.spindle_off);
    if (g.coolant_used) g.blk(c.coolant_off);
    if (!c.program_end.empty()) g.blk(c.program_end);
    g.blk(c.program_stop);
    if (c.percent_wrap) g.raw("%");
    if (!c.program_trailer.empty()) {
        std::string t = c.program_trailer;
        const size_t at = t.find("{max_feed}");
        if (at != std::string::npos) t.replace(at, 10, fmt_num(g.max_feed_out, c.feed));
        g.raw(t);
    }

    // Tool re-change warning: a tool number that appears in ≥2 non-consecutive
    // op groups within this setup costs extra tool changes.
    {
        std::unordered_map<int, int> groups;
        int prev = -999;
        for (const Toolpath& tp : toolpaths) {
            if (tp.tool_number != prev) {
                ++groups[tp.tool_number];
                prev = tp.tool_number;
            }
        }
        for (const auto& kv : groups) {
            if (kv.second >= 2) {
                res.warnings.push_back(
                    "tool T" + std::to_string(kv.first) + " used in " +
                    std::to_string(kv.second) + " separated op groups — reorder to save " +
                    std::to_string(kv.second - 1) + " tool change(s)");
            }
        }
    }

    for (const std::string& mode : g.coolant_skipped)
        if (mode == "mist" && setup.machine.has_coolant && setup.machine.has_mist)
            res.warnings.push_back("coolant 'mist' not posted: " + c.name + " has no mist code (stock "
                                   "Grbl builds reject M7); set coolant_mist in the post overrides if "
                                   "yours has it");
        else res.warnings.push_back("coolant '" + mode + "' not posted: machine '" + setup.machine.name +
                               "' has no " + (mode == "mist" ? "mist" : "flood") +
                               " coolant (set has_coolant on the machine to enable it)");

    res.gcode = std::move(g.out);
    if (c.max_line > 0) {
        std::istringstream in(res.gcode);
        std::string line;
        int n = 0;
        while (std::getline(in, line)) {
            ++n;
            if ((int)line.size() > c.max_line) {
                res.ok = false;
                res.error = "post_line_too_long: line " + std::to_string(n) + " has " +
                            std::to_string(line.size()) + " characters; " + c.name + " accepts " +
                            std::to_string(c.max_line) + " (raise max_line if your controller allows more)";
                res.gcode.clear();
                return res;
            }
        }
    }
    res.line_count = g.lines;
    res.tool_changes = g.tool_changes;
    res.est_time_s = program_time_s(toolpaths, setup.machine, post_spindle_dwell_s(c, setup.machine));
    return res;
}

PostResult post_job(const Job& job, const SetupPaths& per_setup,
                    const PostOptions& opt) {
    PostResult res;
    double est = 0;
    int lines = 0, tc = 0;
    for (size_t i = 0; i < job.setups.size() && i < per_setup.size(); ++i) {
        PostResult r = post_setup(job.setups[i], job.tools, job.post, per_setup[i], opt);
        if (!r.ok) return r;
        if (i == 0) res.gcode = std::move(r.gcode);
        else res.gcode += r.gcode;
        if (i + 1 < job.setups.size()) res.gcode += '\n';
        est += r.est_time_s; lines += r.line_count; tc += r.tool_changes;
        for (auto& w : r.warnings) res.warnings.push_back(w);
    }
    res.est_time_s = est; res.line_count = lines; res.tool_changes = tc;
    return res;
}

json gcode_digest(const std::string& program) {
    struct Range {
        double low = 0, high = 0;
        bool any = false;
        void add(double v) {
            low = any ? std::min(low, v) : v;
            high = any ? std::max(high, v) : v;
            any = true;
        }
    };
    Range axes[3], feed;
    int lines = 0, tool_changes = 0;
    std::string line;
    const auto digit = [](char ch) { return ch >= '0' && ch <= '9'; };
    const auto in_word = [&](size_t i) {
        return i < line.size() && (digit(line[i]) || (line[i] >= 'A' && line[i] <= 'Z') || line[i] == '_');
    };
    // The end of the digits and points at i.
    const auto number_end = [&](size_t i) {
        while (i < line.size() && (digit(line[i]) || line[i] == '.')) ++i;
        return i;
    };
    // The first `letter` with a number after it: whether there is one, and its value if it reads as one.
    const auto value = [&](char letter, bool sign, Range& range) {
        for (size_t i = line.find(letter); i != std::string::npos; i = line.find(letter, i + 1)) {
            size_t from = i + 1;
            if (sign && from < line.size() && (line[from] == '+' || line[from] == '-')) ++from;
            const size_t end = number_end(from);
            if (end == from) continue;
            if (line[from - 1] == '-') --from;
            double v = 0;
            const auto read = std::from_chars(line.data() + from, line.data() + end, v);
            if (read.ec == std::errc() && read.ptr == line.data() + end) range.add(v);
            return true;
        }
        return false;
    };
    // A whole word of `letter`, any zeros and `last`, as M06 or G1; with `zero` also zeros alone.
    const auto code = [&](char letter, bool zero, char last) {
        for (size_t i = line.find(letter); i != std::string::npos; i = line.find(letter, i + 1)) {
            if (i > 0 && in_word(i - 1)) continue;
            size_t end = i + 1;
            while (end < line.size() && line[end] == '0') ++end;
            const bool zeros = end > i + 1;
            if (end < line.size() && line[end] == last) ++end;
            else if (!zero || !zeros) continue;
            if (!in_word(end)) return true;
        }
        return false;
    };
    for (size_t at = 0; at < program.size(); ++lines) {
        const size_t end = std::min(program.find('\n', at), program.size());
        line.assign(program, at, std::min(program.find_first_of(";(\n", at), end) - at);
        at = end + 1;
        for (char& ch : line)
            if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
        tool_changes += code('M', false, '6');
        value('F', false, feed);
        Range next[3] = {axes[0], axes[1], axes[2]};
        const bool words[3] = {value('X', true, next[0]), value('Y', true, next[1]), value('Z', true, next[2])};
        if (code('G', true, '1') || (axes[0].any && (words[0] || words[1] || words[2])))
            std::copy(next, next + 3, axes);
    }
    const auto pair = [](const Range& r) { return json::array({r.low, r.high}); };
    return json{{"lines", lines}, {"tool_changes", tool_changes}, {"feed_min", feed.low}, {"feed_max", feed.high},
                {"bounds", {{"x", pair(axes[0])}, {"y", pair(axes[1])}, {"z", pair(axes[2])}}}};
}

// ──────────────────────────────────────────────────────── setup sheet ──
SheetResult setup_sheet(const Job& job, const SetupPaths& per_setup,
                        const std::string& dialect_id) {
    SheetResult s;
    std::ostringstream h, t;
    h << "<html><head><meta charset='utf-8'><style>"
         "body{font-family:sans-serif;margin:20px;color:#222}"
         "h1{font-size:20px}h2{font-size:16px;margin-top:18px}"
         "table{border-collapse:collapse;margin:8px 0}td,th{border:1px solid #bbb;padding:4px 8px;font-size:13px}"
         "th{background:#eee}</style></head><body>";
    h << "<h1>Setup Sheet — " << job.name << "</h1>";
    h << "<p>Post: " << post_dialect(dialect_id).name << " &nbsp; Units: " << job.units << "</p>";
    t << "SETUP SHEET — " << job.name << "\n";
    t << "Post: " << post_dialect(dialect_id).name << "   Units: " << job.units << "\n";

    // tool table
    h << "<h2>Tools</h2><table><tr><th>T#</th><th>Type</th><th>Dia</th><th>Flutes</th><th>Name</th></tr>";
    t << "\nTOOLS\n  T#  Type            Dia    Fl  Name\n";
    for (auto& tl : job.tools.tools) {
        h << "<tr><td>" << tl.number << "</td><td>" << to_string(tl.type) << "</td><td>"
          << tl.diameter << "</td><td>" << tl.flutes << "</td><td>" << tl.name << "</td></tr>";
        char b[160];
        std::snprintf(b, sizeof(b), "  %-3d %-15s %-6.2f %-3d %s\n", tl.number, to_string(tl.type),
                      tl.diameter, tl.flutes, tl.name.c_str());
        t << b;
    }
    h << "</table>";

    double total = 0;
    for (size_t i = 0; i < job.setups.size(); ++i) {
        const Setup& su = job.setups[i];
        h << "<h2>" << su.name << " — " << su.machine.name << "</h2>";
        h << "<table><tr><th>#</th><th>Operation</th><th>Type</th><th>T#</th><th>RPM</th>"
             "<th>Feed (mm/min)</th><th>Plunge (mm/min)</th><th>Cut len (mm)</th><th>Time</th></tr>";
        t << "\n" << su.name << " — " << su.machine.name << "\n";
        t << "  #  Operation          Type          T#  RPM     Feed    Plunge  CutLen   Time\n";
        const std::vector<Toolpath>* tps = (i < per_setup.size()) ? &per_setup[i].get() : nullptr;
        int idx = 1;
        for (const Operation& op : su.operations) {
            double clen = 0, tsec = 0, cutF = 0, plungeF = 0;
            int rpm = 0;
            if (tps) for (auto& tp : *tps) if (tp.op_id == op.id) {
                clen = tp.cut_length; tsec = tp.cycle_time_s;
                path_speeds(tp, rpm, cutF, plungeF);
            }
            int mm = (int)(tsec / 60), ss = (int)tsec % 60;
            h << "<tr><td>" << idx << "</td><td>" << op.name << "</td><td>" << to_string(op.type)
              << "</td><td>" << op.tool_number << "</td><td>" << rpm << "</td><td>" << (long)std::lround(cutF)
              << "</td><td>" << (long)std::lround(plungeF) << "</td><td>" << (long)clen << "</td><td>"
              << mm << "m" << ss << "s</td></tr>";
            char b[240];
            std::snprintf(b, sizeof(b), "  %-2d %-18s %-13s %-3d %-7d %-7ld %-7ld %-8ld %dm%02ds\n", idx,
                          op.name.c_str(), to_string(op.type), op.tool_number, rpm, (long)std::lround(cutF),
                          (long)std::lround(plungeF), (long)clen, mm, ss);
            t << b;
            ++idx;
        }
        h << "</table>";
        // Setup total from the shared estimator (tool changes and spindle dwells included),
        // the same figure cam_post and cam_simulate report.
        if (tps) total += program_time_s(*tps, su.machine, post_spindle_dwell_s(post_dialect(dialect_id), su.machine));
    }
    int tm = (int)(total / 60), ts2 = (int)total % 60;
    h << "<p><b>Estimated total machining time: " << tm << "m " << ts2 << "s</b></p></body></html>";
    t << "\nEstimated total machining time: " << tm << "m " << ts2 << "s\n";
    s.html = h.str();
    s.text = t.str();
    return s;
}

}  // namespace cam
}  // namespace chudware

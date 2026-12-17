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
                {"program_stop", program_stop}, {"tool_change", tool_change}};
}
PostConfig PostConfig::from_json(const json& j) {
    PostConfig c;  // overrides applied field-by-field (only those present)
    auto S = [&](const char* k, std::string& d) { if (j.contains(k) && j[k].is_string()) d = j[k].get<std::string>(); };
    auto B = [&](const char* k, bool& d) { if (j.contains(k) && j[k].is_boolean()) d = j[k].get<bool>(); };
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
    return c;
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
        c.tool_change = "";          // single tool; emit M6 only if multi-tool (handled below)
        c.length_offset = false;
        c.canned_drill = false;      // grbl has no G81/G83 -> long-hand
        c.work_offset = true;
        c.arcs_ijk = true; c.r_for_arcs = false;
        c.coolant_flood = "M8"; c.coolant_mist = "M7"; c.coolant_off = "M9";
        v.push_back(c);
    }
    // LinuxCNC / EMC2 — full canned cycles, IJK arcs, G43, % wrap, O-word optional.
    {
        PostConfig c = base_mill("linuxcnc", "LinuxCNC", "LinuxCNC / EMC2 (full canned cycles)");
        c.percent_wrap = true; c.program_numbers = false; c.sequence_numbers = false;
        c.tool_change = "M6"; c.length_offset = true; c.canned_drill = true;
        c.dwell_seconds = true; c.dwell_word = "P";
        v.push_back(c);
    }
    // Fanuc — industrial standard: O-number, N-lines, %, G43 H, canned cycles, IJK.
    {
        PostConfig c = base_mill("fanuc", "Fanuc", "Fanuc 0i/30i (O-number, N-lines, canned cycles)");
        c.program_numbers = true; c.sequence_numbers = true; c.percent_wrap = true;
        c.tool_change = "M6"; c.tool_word_before_change = true; c.length_offset = true;
        c.canned_drill = true; c.dwell_seconds = false; c.dwell_word = "P";  // P in ms
        v.push_back(c);
    }
    // Haas — Fanuc-like with Haas niceties (G53 retract handled by program_begin).
    {
        PostConfig c = base_mill("haas", "Haas", "Haas NGC (O-number, N-lines, canned cycles)");
        c.program_numbers = true; c.sequence_numbers = true; c.percent_wrap = true;
        c.tool_change = "M6"; c.length_offset = true; c.canned_drill = true;
        c.program_begin = "G0 G17 G40 G49 G80 G90";
        v.push_back(c);
    }
    // Mach3 / Mach4 — like LinuxCNC but no %, N optional, canned cycles supported.
    {
        PostConfig c = base_mill("mach3", "Mach3/Mach4", "ArtSoft Mach3/Mach4 (canned cycles, no %)");
        c.percent_wrap = false; c.program_numbers = false; c.sequence_numbers = false;
        c.tool_change = "M6"; c.length_offset = true; c.canned_drill = true;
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
        v.push_back(c);
    }
    // Centroid / Tormach PathPilot (LinuxCNC-derived) — canned cycles, %, G43, IJK.
    {
        PostConfig c = base_mill("centroid", "Centroid/Tormach", "Centroid / Tormach PathPilot (LinuxCNC-based)");
        c.percent_wrap = true; c.program_numbers = false; c.sequence_numbers = false;
        c.tool_change = "M6"; c.length_offset = true; c.canned_drill = true;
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
                         {"lathe", c.lathe}, {"laser", c.laser_mode}, {"canned_drill", c.canned_drill}});
    return a;
}

json PostResult::to_json() const {
    return json{{"ok", ok}, {"error", error}, {"gcode", gcode}, {"line_count", line_count},
                {"tool_changes", tool_changes}, {"est_time_s", est_time_s}, {"warnings", warnings}};
}
json SheetResult::to_json() const { return json{{"html", html}, {"text", text}}; }

// ───────────────────────────────────────────────────── the NC generator ──
namespace {
struct NcGen {
    PostConfig c;
    PostOptions opt;
    std::ostringstream out;
    int seq;
    int lines = 0;
    int tool_changes = 0;
    // modal state
    std::string last_motion;
    double last_feed = -1;
    int last_rpm = -1;
    Vec3 pos{1e9, 1e9, 1e9};
    bool beam_on = false;
    bool lathe = false;
    bool diameter = false;
    bool per_rev = false;
    int feed_rpm = 0;
    bool css_active = false;
    int next_label = 9000;   // N labels for canned-cycle profiles when lines are unnumbered

    NcGen(const PostConfig& cfg, const PostOptions& o) : c(cfg), opt(o), seq(cfg.seq_start) {
        lathe = c.lathe;
        diameter = c.diameter_mode;
    }

    void raw(const std::string& s) { out << s << "\n"; ++lines; }
    void blk(const std::string& s) {
        if (s.empty()) return;
        if (c.sequence_numbers || opt.sequence_numbers) {
            out << "N" << seq << " " << s << "\n";
            seq += c.seq_inc;
        } else {
            out << s << "\n";
        }
        ++lines;
    }
    void comment(const std::string& s) {
        if (!c.comments_allowed || !opt.comments) return;
        blk(c.comment_open + s + c.comment_close);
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
        std::ostringstream b;
        bool first = true;
        if (!(c.modal_motion && g == last_motion)) { b << g; first = false; last_motion = g; }
        auto word = [&](const std::string& w) { if (!first) b << " "; b << w; first = false; };
        if (lathe) {
            double xval = diameter ? to.x * 2.0 : to.x;
            if (std::fabs(xval - (diameter ? pos.x * 2.0 : pos.x)) > 5e-7 || pos.x > 1e8) word(axis("X", xval, c.xyz));
            if (std::fabs(to.z - pos.z) > 5e-7 || pos.z > 1e8) word(axis("Z", to.z, c.xyz));
        } else {
            if (std::fabs(to.x - pos.x) > 5e-7 || pos.x > 1e8) word(axis("X", to.x, c.xyz));
            if (std::fabs(to.y - pos.y) > 5e-7 || pos.y > 1e8) word(axis("Y", to.y, c.xyz));
            if (std::fabs(to.z - pos.z) > 5e-7 || pos.z > 1e8) word(axis("Z", to.z, c.xyz));
        }
        double output_feed = with_feed && feed > 0 ? nc_feed(feed) : 0;
        if (output_feed > 0 && (!c.modal_feed || std::fabs(output_feed - last_feed) > 1e-6)) {
            word(feed_word(feed));
            last_feed = output_feed;
        }
        std::string line = b.str();
        if (!line.empty() && !(line == g)) blk(line);
        pos = to;
    }

    void arc(const Move& m) {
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
            if (std::fabs(m.to.z - pos.z) > 5e-7) b << " " << axis("Z", m.to.z, c.xyz);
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
        if (c.wait_for_spindle && c.spindle_dwell_s > 0) blk(c.dwell + " " + c.dwell_word + fmt_num(c.spindle_dwell_s, c.feed));
        last_rpm = rpm;
    }
    void coolant(const std::string& mode) {
        if (mode == "off" || mode.empty()) return;
        if (mode == "mist") blk(c.coolant_mist);
        else if (mode == "flood" || mode == "through" || mode == "air") blk(c.coolant_flood);
    }
};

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

// ──────────────────────────────────────────────────────────── post_setup ──
PostResult post_setup(const Setup& setup, const ToolLibrary& tools, const std::string& dialect_id,
                      const std::vector<Toolpath>& toolpaths, const PostOptions& opt) {
    PostResult res;
    PostConfig c = post_dialect(dialect_id);
    if (opt.overrides.is_object() && !opt.overrides.empty()) {
        // merge field overrides
        PostConfig ov = PostConfig::from_json(opt.overrides);
        // only string/bool overrides supported via from_json; apply selectively
        if (opt.overrides.contains("canned_drill")) c.canned_drill = ov.canned_drill;
        if (opt.overrides.contains("sequence_numbers")) c.sequence_numbers = ov.sequence_numbers;
        if (opt.overrides.contains("r_for_arcs")) { c.r_for_arcs = ov.r_for_arcs; c.arcs_ijk = !ov.r_for_arcs; }
        if (opt.overrides.contains("lathe")) c.lathe = ov.lathe;
        if (opt.overrides.contains("diameter_mode")) c.diameter_mode = ov.diameter_mode;
        if (opt.overrides.contains("css_clamp")) c.css_clamp = ov.css_clamp;
        if (opt.overrides.contains("turn_arc_ik")) c.turn_arc_ik = ov.turn_arc_ik;
    }
    if (setup.machine.kind == MachineKind::Lathe && !c.lathe) {
        res.ok = false;
        res.error = "turn_dialect_not_lathe";
        return res;
    }
    if (setup.machine.kind != MachineKind::Lathe && c.lathe) {
        res.ok = false;
        res.error = "turn_dialect_requires_lathe";
        return res;
    }
    NcGen g(c, opt);
    bool metric = opt.metric;

    // count distinct tools used
    int multi = 0;
    {
        int prev = -999;
        for (auto& tp : toolpaths) { if (tp.tool_number != prev) ++multi; prev = tp.tool_number; }
    }

    // ── header ──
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
    double est = 0;
    // index operations by id for canned-cycle metadata
    for (const Toolpath& part_tp : toolpaths) {
        est += part_tp.cycle_time_s;
        const Operation* op = nullptr;
        for (auto& o : setup.operations) if (o.id == part_tp.op_id) { op = &o; break; }
        const WCS& frame = op && op->wcs ? *op->wcs : setup.wcs;
        if (!g.lathe && (std::hypot(frame.z_dir.x, frame.z_dir.y) > 1e-9 || frame.z_dir.z <= 0 ||
                         std::fabs(frame.x_dir.z) > 1e-9 ||
                         std::hypot(frame.x_dir.x, frame.x_dir.y) < 1e-9)) {
            res.ok = false;
            res.error = "operation " + part_tp.op_id + ": the work coordinate system tilts the "
                        "tool axis, but toolpaths cut along the part's +Z; turn the part instead";
            return res;
        }
        Toolpath tp = part_tp;
        for (Move& m : tp.moves) {
            m.to = to_program(setup, op, m.to);
            m.center = to_program(setup, op, m.center);
        }
        int rpm; double cutF, plungeF;
        path_speeds(tp, rpm, cutF, plungeF);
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
            }
            if (c.length_offset && !c.turret_offset_word) g.blk(c.length_offset_code + " H" + std::to_string(tp.tool_number));
            last_tool = tp.tool_number;
            g.last_rpm = -1;  // force respeed
        }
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
        if (!head && rpm > 0 && rpm != g.last_rpm) g.spindle(rpm, op ? op->spindle_dir : 1);
        if (!head && op) g.coolant(op->coolant);

        // Establish milling clearance before traversing to the entry point.
        // The previous XY may belong to another tool or work offset.
        if (!g.lathe && !head && op && !tp.moves.empty() &&
            tp.moves.front().kind == MoveKind::Rapid &&
            std::fabs(tp.moves.front().to.z - (op->heights.clearance - frame.origin.z)) < 1e-7) {
            const double z = tp.moves.front().to.z;
            g.blk(c.rapid + " " + g.axis("Z", z, c.xyz));
            g.last_motion = c.rapid;
            g.pos = {1e9, 1e9, z};
        }

        // ── drilling canned cycle path ──
        bool drilled_canned = false;
        if (op && op->type == OpType::Drill && c.canned_drill && op->geometry.contains("points")) {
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
                for (const Move& m : tp.moves) {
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
            for (const Move& m : tp.moves) {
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
        // ── general move emission ──
        if (!drilled_canned) {
            // Lathe nose-radius compensation in the control: switch on with the lead-in,
            // off with the lead-out (G42 for OD toward the chuck, mirrored for ID/back-turning).
            const bool lathe_comp = g.lathe && op && op->comp_in_control && op->type == OpType::TurnFinish;
            const std::string& comp_code = op && op->back_turn != op->id_op ? c.comp_left : c.comp_right;
            bool comp_on = false;
            for (const Move& m : tp.moves) {
                if (lathe_comp && m.kind == MoveKind::Lead) {
                    g.blk(comp_on ? c.comp_off : comp_code);
                    comp_on = !comp_on;
                }
                switch (m.kind) {
                    case MoveKind::Rapid:
                    case MoveKind::Retract:
                        if (head && g.beam_on) { g.blk(c.torch_off); g.beam_on = false; }
                        g.motion(c.rapid, m.to, 0, false);
                        break;
                    case MoveKind::Plunge:
                        if (head && !g.beam_on) {
                            std::ostringstream b; b << c.torch_on;
                            if (op && op->power > 0) b << " S" << fmt_num(op->power * c.power_max, g.c.rpm);
                            g.blk(b.str()); g.beam_on = true;
                            if (op && op->pierce_delay > 0) g.blk(c.dwell + " " + c.dwell_word + fmt_num(op->pierce_delay, c.feed));
                        }
                        g.motion(c.linear, m.to, m.feed, true);
                        break;
                    case MoveKind::Lead:
                    case MoveKind::Cut:
                        if (head && !g.beam_on) { g.blk(c.torch_on); g.beam_on = true; }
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
            if (head && g.beam_on) { g.blk(c.torch_off); g.beam_on = false; }
        }
    }

    // ── footer ──
    if (setup.machine.kind != MachineKind::Laser &&
        setup.machine.kind != MachineKind::Plasma &&
        setup.machine.kind != MachineKind::Waterjet)
        g.blk(g.c.spindle_off);
    g.blk(c.coolant_off);
    if (!c.program_end.empty()) g.blk(c.program_end);
    g.blk(c.program_stop);
    if (c.percent_wrap) g.raw("%");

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

    res.gcode = g.out.str();
    res.line_count = g.lines;
    res.tool_changes = g.tool_changes;
    res.est_time_s = est;
    return res;
}

PostResult post_job(const Job& job, const std::vector<std::vector<Toolpath>>& per_setup,
                    const PostOptions& opt) {
    PostResult res;
    std::ostringstream all;
    double est = 0;
    int lines = 0, tc = 0;
    for (size_t i = 0; i < job.setups.size() && i < per_setup.size(); ++i) {
        PostResult r = post_setup(job.setups[i], job.tools, job.post, per_setup[i], opt);
        if (!r.ok) return r;
        all << r.gcode;
        if (i + 1 < job.setups.size()) all << "\n";
        est += r.est_time_s; lines += r.line_count; tc += r.tool_changes;
        for (auto& w : r.warnings) res.warnings.push_back(w);
    }
    res.gcode = all.str();
    res.est_time_s = est; res.line_count = lines; res.tool_changes = tc;
    return res;
}

// ──────────────────────────────────────────────────────── setup sheet ──
SheetResult setup_sheet(const Job& job, const std::vector<std::vector<Toolpath>>& per_setup,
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
        h << "<table><tr><th>#</th><th>Operation</th><th>Type</th><th>T#</th><th>Cut len (mm)</th><th>Time</th></tr>";
        t << "\n" << su.name << " — " << su.machine.name << "\n";
        t << "  #  Operation          Type          T#  CutLen   Time\n";
        const std::vector<Toolpath>* tps = (i < per_setup.size()) ? &per_setup[i] : nullptr;
        int idx = 1;
        for (const Operation& op : su.operations) {
            double clen = 0, tsec = 0;
            if (tps) for (auto& tp : *tps) if (tp.op_id == op.id) { clen = tp.cut_length; tsec = tp.cycle_time_s; }
            total += tsec;
            int mm = (int)(tsec / 60), ss = (int)tsec % 60;
            h << "<tr><td>" << idx << "</td><td>" << op.name << "</td><td>" << to_string(op.type)
              << "</td><td>" << op.tool_number << "</td><td>" << (long)clen << "</td><td>"
              << mm << "m" << ss << "s</td></tr>";
            char b[200];
            std::snprintf(b, sizeof(b), "  %-2d %-18s %-13s %-3d %-8ld %dm%02ds\n", idx, op.name.c_str(),
                          to_string(op.type), op.tool_number, (long)clen, mm, ss);
            t << b;
            ++idx;
        }
        h << "</table>";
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

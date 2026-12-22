#include "cam/auto_op.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "cam/feeds.h"
#include "cam/library.h"
#include "cam/model.h"
#include "cam/session.h"

namespace chudware {
namespace cam {

namespace {

using Kinds = std::set<std::string>;

bool starts(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

const Kinds kMeshOps = {"adaptive_clear3d", "pocket3d", "parallel3d", "contour3d", "scallop3d",
                        "pencil3d", "radial3d", "spiral_finish3d", "rotary4", "multiaxis_finish"};

// Machine kinds that can run an operation type, and the one a new setup gets.
struct MachineNeed { Kinds kinds; std::string fallback; };
MachineNeed machine_need(const std::string& type, const std::string& process) {
    if (starts(type, "turn_")) return {{"lathe", "millturn"}, "lathe"};
    if (type == "cut2d") return {{"laser", "plasma", "waterjet"}, process.empty() ? "laser" : process};
    if (type == "swarf") return {{"mill5"}, "mill5"};
    if (type == "multiaxis_finish") return {{"mill4", "mill5"}, "mill5"};
    if (type == "rotary_wrap" || type == "rotary4") return {{"mill4", "mill5"}, "mill4"};
    return {{"mill3", "mill4", "mill5", "router", "millturn"}, "mill3"};
}

// Cutters an operation accepts (first = the one added when the job has none).
std::vector<std::string> tool_types(const std::string& type, const std::string& machine, bool vcarve) {
    if (type == "cut2d")
        return {machine == "plasma" ? "plasma_torch" : machine == "waterjet" ? "waterjet_head" : "laser_head"};
    if (type == "drill" || type == "turn_drill") return {"drill"};
    if (type == "thread_mill") return {"thread_mill"};
    if (type == "chamfer2d") return {"chamfer_mill", "vbit", "spot_drill"};
    if (type == "engrave" || type == "trace") {
        if (vcarve) return {"vbit"};
        return {"vbit", "endmill_flat", "endmill_ball"};
    }
    if (type == "face") return {"endmill_flat", "face_mill", "endmill_bull"};
    if (type == "probe") return {"probe"};
    if (type == "turn_groove") return {"grooving_tool"};
    if (type == "turn_thread") return {"threading_tool"};
    if (type == "turn_part") return {"parting_tool"};
    if (starts(type, "turn_")) return {"turning_general"};
    if (type == "multiaxis_finish") return {"endmill_ball"};
    if (type == "parallel3d" || type == "contour3d" || type == "scallop3d" || type == "pencil3d" ||
        type == "radial3d" || type == "spiral_finish3d" || type == "rotary4")
        return {"endmill_ball", "endmill_bull", "endmill_flat"};
    return {"endmill_flat", "endmill_bull", "slot_mill", "endmill_ball"};
}

json default_tool(const std::string& type, double dia) {
    json t{{"type", type}, {"diameter", dia > 0 ? dia : 6.0}, {"flutes", 3}};
    char size[32];
    std::snprintf(size, sizeof size, "%gmm ", t["diameter"].get<double>());
    std::string name = type;
    std::replace(name.begin(), name.end(), '_', ' ');
    if (type == "drill") t["flutes"] = 2;
    else if (type == "endmill_flat") name = "flat endmill";
    else if (type == "endmill_ball") { name = "ball endmill"; t["flutes"] = 2; }
    else if (type == "chamfer_mill") t["tip_angle"] = 90.0;
    else if (type == "vbit") { name = "60 deg V-bit"; t["tip_angle"] = 60.0; t["flutes"] = 1; }
    else if (type == "thread_mill") t["thread_pitch"] = 1.0;
    else if (type == "probe") { name = "touch probe"; t["flutes"] = 0; }
    else if (type == "turning_general") { t["corner_radius"] = 0.4; t["diameter"] = 12.7; t["flutes"] = 1; }
    else if (type == "threading_tool") { t["tip_angle"] = 60.0; t["diameter"] = 9.525; t["flutes"] = 1; }
    else if (type == "grooving_tool" || type == "parting_tool") { t["diameter"] = 3.0; t["flutes"] = 1; }
    else if (type == "laser_head") { t["diameter"] = 0.2; t["flutes"] = 0; }
    else if (type == "plasma_torch") { t["diameter"] = 1.5; t["flutes"] = 0; }
    else if (type == "waterjet_head") { t["diameter"] = 0.9; t["flutes"] = 0; }
    const bool sized = starts(type, "endmill") || type == "drill" || type == "thread_mill" ||
                       type == "chamfer_mill" || type == "vbit";
    t["name"] = (sized ? std::string(size) : std::string()) + name;
    return t;
}

double mm3(double v) { return std::round(v * 1e3) / 1e3; }

[[noreturn]] void no_geometry(const std::string& type, const std::string& why) {
    throw OpError("no_geometry", why, json{{"type", type}});
}

// One operation to add: its geometry, where it stops, and what it needs from its tool.
struct Piece {
    json geometry = json::object();
    json fields = json::object();
    double top = 0, bottom = 0;
    double hole = 0;             // drilled / bored / threaded hole diameter
    std::string as_type;         // the operation type when it differs from the one asked for
};


// Fill the recesses a turning insert cannot dive into when it cuts from the front face toward
// the chuck: walls that drop faster than 5 degrees. Returns whether the profile had none.
bool reachable_profile(json& prof) {
    bool ok = true;
    for (size_t i = 1; i + 1 < prof.size() && ok; ++i) {
        const double dz = std::fabs(prof[i][0].get<double>() - prof[i - 1][0].get<double>());
        const double drop = prof[i - 1][1].get<double>() - prof[i][1].get<double>();
        ok = drop <= 1e-3 || drop <= dz * std::tan(5.0 * 3.14159265358979 / 180.0);
    }
    if (ok) return true;
    json out = json::array({prof[0]});
    double r = prof[0][1];
    for (size_t i = 1; i < prof.size(); ++i) {
        const double z0 = prof[i - 1][0], r0 = prof[i - 1][1], z1 = prof[i][0], r1 = prof[i][1];
        if (r1 <= r) {
            out.push_back({z1, r});
        } else {
            if (r0 < r) out.push_back({z0 + (z1 - z0) * (r - r0) / (r1 - r0), r});
            out.push_back(prof[i]);
            r = r1;
        }
    }
    prof = std::move(out);
    return false;
}

}  // namespace

json cam_auto_operation(const json& params, const ExtractFn& extract) {
    const std::string doc = params.value("doc_id", std::string());
    // A library template brings the recipe (and its cutting data); the part brings the geometry.
    json recipe;
    const std::string template_id = params.value("template", std::string());
    if (!template_id.empty()) recipe = cam_library_get({{"kind", "template"}, {"id", template_id}});
    const std::string type = recipe.is_object()
        ? recipe.at("operation").value("type", std::string()) : params.value("type", std::string());
    // Strict: refuses an unknown type before anything is extracted.
    Operation::from_json(json{{"type", type}});
    const json tree_resp = cam_tree(doc);
    const json tree = tree_resp.at("tree");
    json notes = json::array();

    const std::string process = params.value("process", std::string());
    if (!process.empty() && process != "laser" && process != "plasma" && process != "waterjet")
        throw OpError("invalid_params", "process must be laser, plasma or waterjet", params);
    const bool vcarve = params.value("vcarve", false) && type == "engrave";
    const MachineNeed need = machine_need(type, process);
    const auto suits = [&](const json& setup) {
        const std::string kind = setup.value("machine", std::string());
        if (!process.empty() && type == "cut2d") return kind == process;
        return need.kinds.count(kind) > 0;
    };

    // ── geometry ──
    const bool turning = starts(type, "turn_");
    auto pull = [&](const json& p) {
        json out = extract(p);
        if (!out.is_object()) no_geometry(type, "the part could not be read");
        if (out.contains("error") && out["error"].is_string())
            no_geometry(type, out["error"].get<std::string>());
        return out;
    };
    const json stock = pull({{"kind", "stock"}});
    if (!stock.contains("bbox")) no_geometry(type, "the part has no size");
    const json lo = stock["bbox"]["min"], hi = stock["bbox"]["max"];
    const double zmin = lo[2], zmax = hi[2];
    std::vector<Piece> pieces;
    auto piece = [&](json geometry, double top, double bottom) -> Piece& {
        Piece p;
        p.geometry = std::move(geometry);
        p.top = top;
        p.bottom = bottom;
        pieces.push_back(std::move(p));
        return pieces.back();
    };

    int skipped = 0;
    auto hole_groups = [&] {
        std::map<std::pair<double, double>, json> groups;   // (diameter, bottom) -> points
        const json ex = pull({{"kind", "holes"}});
        for (const json& h : ex.value("holes", json::array())) {
            if (!h.value("top_accessible", false)) { ++skipped; continue; }
            groups[{mm3(h["dia"].get<double>()), mm3(h["z"].get<double>() - h["depth"].get<double>())}]
                .push_back(json::array({h["x"], h["y"], h["z"]}));
        }
        if (groups.empty()) no_geometry(type, "no round holes accessible from +Z in this part");
        return groups;
    };
    auto outline = [&](double z_rel) {
        const json regions = pull({{"kind", "section"}, {"z_rel", z_rel}, {"deflection", 0.1}})
                                 .value("regions", json::array());
        if (regions.empty()) no_geometry(type, "the part has no closed outline at this height");
        return regions;
    };
    auto pockets = [&] {
        const json p = pull({{"kind", "pockets"}, {"deflection", 0.1}}).value("pockets", json::array());
        if (p.empty()) no_geometry(type, "no enclosed pocket with a flat floor in this part");
        return p;
    };

    if (type == "face") {
        piece(json::object(), zmax + 1.0, zmax);
    } else if (kMeshOps.count(type)) {
        const json mesh = pull({{"kind", "mesh"}, {"deflection", 0.1}}).value("mesh", json::object());
        if (mesh.empty()) no_geometry(type, "the part has no surface mesh");
        piece({{"mesh", mesh}}, zmax, zmin);
        if (type == "rotary4") {
            const double cy = 0.5 * (lo[1].get<double>() + hi[1].get<double>());
            const double cz = 0.5 * (zmin + zmax);
            if (std::hypot(cy, cz) > 0.05)
                notes.push_back("the part is not centred on the X axis, which is the rotary axis; "
                                "move it there or the cut will be lopsided");
        }
    } else if (type == "drill" || type == "bore2d" || type == "thread_mill") {
        for (auto& [key, points] : hole_groups()) {
            Piece& p = piece({{"points", points}}, zmax, key.second);
            p.hole = key.first;
            if (type == "thread_mill") p.fields["extra"] = {{"diameter", key.first}};
        }
    } else if (type == "probe") {
        // Touch the middle of the top face: the usual Z zero.
        piece({{"points", json::array({json::array({0.5 * (lo[0].get<double>() + hi[0].get<double>()),
                                                    0.5 * (lo[1].get<double>() + hi[1].get<double>()),
                                                    zmax})})}}, zmax, zmax - 2.0);
    } else if (type == "pocket2d" || type == "adaptive2d" || type == "slot") {
        for (const json& p : pockets())
            piece({{"regions", json::array({p})}}, zmax, p["z"].get<double>());
        if (type == "slot")  // cut the closed outline as a pocket-shaped slot along its middle
            for (Piece& p : pieces) {
                const json& outer = p.geometry["regions"][0]["outer"];
                double x0 = 1e300, x1 = -1e300, y0 = 1e300, y1 = -1e300;
                for (const json& q : outer) {
                    x0 = std::min(x0, q[0].get<double>()); x1 = std::max(x1, q[0].get<double>());
                    y0 = std::min(y0, q[1].get<double>()); y1 = std::max(y1, q[1].get<double>());
                }
                const bool along_x = x1 - x0 >= y1 - y0;
                const double width = along_x ? y1 - y0 : x1 - x0, r = width / 2;
                const double cx = 0.5 * (x0 + x1), cy = 0.5 * (y0 + y1);
                p.geometry = {{"contours", json::array({along_x
                    ? json::array({json::array({x0 + r, cy}), json::array({x1 - r, cy})})
                    : json::array({json::array({cx, y0 + r}), json::array({cx, y1 - r})})})}};
                p.fields["extra"] = {{"width", mm3(width)}};
                p.hole = width;   // the cutter must fit the slot
            }
    } else if (type == "cut2d") {
        json contours = json::array();
        for (const json& r : outline(0.5)) {
            contours.push_back(r["outer"]);
            for (const json& h : r.value("holes", json::array())) contours.push_back(h);
        }
        Piece& p = piece({{"contours", contours}}, zmax, zmin);
        p.fields["comp_side"] = "outside";
    } else if (type == "swarf") {
        const json rails = pull({{"kind", "walls"}}).value("rails", json::array());
        if (rails.empty())
            no_geometry(type, "no drafted or ruled side walls in this part; swarf cutting follows a "
                              "leaning wall with the side of the tool");
        Piece& p = piece({{"rails", rails}}, zmax, zmin);
        p.fields["comp_side"] = "left";   // rails run with the material on their right
    } else if (type == "rotary_wrap") {
        const json wrap = pull({{"kind", "wrap"}});
        if (wrap.value("contours", json::array()).empty())
            no_geometry(type, "no outline on a cylinder about the X axis in this part");
        Piece& p = piece({{"contours", wrap["contours"]}}, 0.0, -wrap.value("depth", 1.0));
        p.fields["extra"] = {{"wrap_radius", wrap["radius"]}};
    } else if (turning) {
        const json ex = pull({{"kind", "profile"}, {"deflection", 0.05}});
        json prof = ex.value("profile", json::array());
        if (prof.size() < 2)
            no_geometry(type, "no turned profile: the part must be round about the Z axis");
        double rmax = 0;
        for (const json& q : prof) rmax = std::max(rmax, q[1].get<double>());
        if (type == "turn_face") {
            piece({{"profile", prof}}, zmax + 1.0, zmax);
        } else if (type == "turn_drill") {
            const json bore = ex.value("bore_profile", json::array());
            if (bore.empty()) no_geometry(type, "no bore on the Z axis in this part");
            double r = 1e300, bottom = zmax;
            for (const json& q : bore) {
                if (q[1].get<double>() > 1e-6) r = std::min(r, q[1].get<double>());
                bottom = std::min(bottom, q[0].get<double>());
            }
            if (r > 1e299) no_geometry(type, "no bore on the Z axis in this part");
            piece(json::object(), zmax, bottom).hole = mm3(2 * r);
        } else if (type == "turn_part") {
            piece({{"points", json::array({json::array({zmin - 3.0, 0.0})})}}, zmax, zmin - 3.0);
        } else if (type == "turn_thread") {
            // The longest straight outside land; metric coarse pitch for its diameter.
            double best = 0, z0 = 0, z1 = 0, r = 0;
            for (size_t i = 1; i < prof.size(); ++i) {
                const double ra = prof[i - 1][1], rb = prof[i][1], za = prof[i - 1][0], zb = prof[i][0];
                if (std::fabs(ra - rb) > 1e-3 || ra < 1.0 || std::fabs(za - zb) <= best) continue;
                best = std::fabs(za - zb); z0 = za; z1 = zb; r = ra;
            }
            if (best < 1.0) no_geometry(type, "no straight outside diameter to thread in this part");
            static const std::vector<std::pair<double, double>> kCoarse = {
                {3, 0.5}, {4, 0.7}, {5, 0.8}, {6, 1.0}, {8, 1.25}, {10, 1.5}, {12, 1.75}, {16, 2.0},
                {20, 2.5}, {24, 3.0}, {30, 3.5}, {36, 4.0}};
            double pitch = 0.4;
            for (const auto& [d, p] : kCoarse) if (2 * r >= d - 0.25) pitch = p;
            char note[120];
            std::snprintf(note, sizeof note, "threading %.4g mm diameter at %.4g mm pitch (metric coarse); "
                          "change it in the operation", 2 * r, pitch);
            notes.push_back(note);
            piece({{"profile", json::array({json::array({z0, r}), json::array({z1, r})})}},
                  std::max(z0, z1), std::min(z0, z1)).fields = {{"thread_pitch", pitch}};
        } else if (type == "turn_groove") {
            // Necks: a land with a larger radius on both sides.
            json grooves = json::array();
            for (size_t i = 1; i < prof.size(); ++i) {
                const double ra = prof[i - 1][1], rb = prof[i][1];
                if (std::fabs(ra - rb) > 1e-3) continue;
                double before = 0, after = 0;
                for (size_t k = 0; k + 1 < i; ++k) before = std::max(before, prof[k][1].get<double>());
                for (size_t k = i + 1; k < prof.size(); ++k) after = std::max(after, prof[k][1].get<double>());
                const double top = std::min(before, after);
                const double za = prof[i - 1][0], zb = prof[i][0];
                if (top < ra + 0.05 || std::fabs(za - zb) < 0.5) continue;
                grooves.push_back({{"z_lo", std::min(za, zb)}, {"z_hi", std::max(za, zb)}, {"bottom_r", ra}});
            }
            if (grooves.empty()) no_geometry(type, "no groove in the outside profile of this part");
            piece({{"grooves", grooves}}, zmax, zmin);
        } else {
            if (type == "turn_finish" && !reachable_profile(prof))
                notes.push_back("recesses behind a larger diameter are left for a Groove operation");
            piece({{"profile", prof}}, zmax, zmin);
        }
    } else if (vcarve) {
        for (const json& p : pockets())
            piece({{"regions", json::array({p})}}, zmax, p["z"].get<double>())
                .fields["extra"] = {{"vcarve", 1}};
    } else {   // contour2d, chamfer2d, engrave, trace
        const bool top_edges = type != "contour2d";
        json regions = outline(top_edges ? 0.999 : 0.5);
        if (type == "contour2d")   // the outline only: a wall inside can stop at a pocket floor
            for (json& r : regions) r["holes"] = json::array();
        json geometry{{"regions", regions}};
        if (type == "trace") {
            json contours = json::array();
            for (const json& r : regions) contours.push_back(r["outer"]);
            geometry = {{"contours", contours}};
        }
        Piece& p = piece(geometry, zmax, type == "contour2d" ? zmin
                                         : type == "chamfer2d" ? zmax - 1.0 : zmax - 0.5);
        if (type == "contour2d") p.fields["comp_side"] = "outside";
    }
    if (type == "thread_mill")
        notes.push_back("threads are cut to the modelled hole diameter; set the major diameter in "
                        "the operation if the hole is modelled at its drill size");
    if (skipped)
        notes.push_back("skipped " + std::to_string(skipped) + " hole(s) not accessible from +Z");

    // ── setup ──
    json batch = json::array();
    const json& setups = tree["setups"];
    std::string setup_id = params.value("setup_id", std::string()), machine;
    bool created = false;
    const json* chosen = nullptr;
    for (const json& s : setups)
        if (s["id"] == setup_id) chosen = &s;
    if (!setup_id.empty() && !chosen)
        throw OpError("unknown_setup", "no such setup: " + setup_id, params);
    if (!chosen || !suits(*chosen)) {
        chosen = nullptr;
        for (const json& s : setups) if (!chosen && suits(s)) chosen = &s;
    }
    json blank;           // the stock this operation cuts
    bool faced = false;   // a Face operation in the setup already brings it down to the part
    if (chosen) {
        if (!setup_id.empty() && (*chosen)["id"] != setup_id)
            notes.push_back("added to " + (*chosen)["name"].get<std::string>() +
                            ": the selected setup's machine cannot run this operation");
        setup_id = (*chosen)["id"];
        machine = (*chosen)["machine"];
        // An allowance stock that was never measured (Add Setup) takes this part's size.
        json st = (*chosen)["stock"];
        if (st.value("type", std::string()) == "box_offset" && st["min"] == st["max"]) {
            const double xy = st.value("off_xy", 0.0);
            st["min"] = {lo[0].get<double>() - xy, lo[1].get<double>() - xy, zmin - st.value("off_zbot", 0.0)};
            st["max"] = {hi[0].get<double>() + xy, hi[1].get<double>() + xy, zmax + st.value("off_ztop", 0.0)};
            batch.push_back({{"op", "set_stock"}, {"setup_id", setup_id}, {"stock", st}});
        }
        blank = st;
        for (const json& o : (*chosen)["operations"]) faced = faced || o["type"] == "face";
    } else {
        machine = need.fallback;
        const char* record = machine == "lathe" ? "lathe_basic" : machine == "mill4" ? "vmc_4th_a"
                             : machine == "mill5" ? "trunnion_5ax" : machine == "mill3" ? "benchtop_vmc" : "";
        json m{{"kind", machine}};
        std::string post = machine == "laser" ? "grbl_laser" : machine == "plasma" ? "mach3_plasma"
                           : machine == "waterjet" ? "waterjet" : "";
        if (const MachineRecord* r = MachineDB::builtin().find_record(record)) {
            m = r->machine.to_json();
            post = r->post_dialect;
        }
        std::string material = "aluminum";
        if (!setups.empty()) material = setups[0]["stock"].value("material", material);
        json st;
        if (turning) {
            // Bar 1 mm over the part all round, faced 1 mm, held 5 mm past the part-off.
            const json& cyl = stock["stock"]["cylinder"];
            double r = cyl["radius"].get<double>() + 1.0;
            st = {{"type", "cylinder"}, {"base", json::array({0, 0, zmin - 8.0})}, {"radius", r},
                  {"height", zmax + 1.0 - (zmin - 8.0)}};
        } else {
            const double side = type == "cut2d" ? 10.0 : 0.0, top = type == "cut2d" ? 0.0 : 1.0;
            st = {{"type", "box_offset"}, {"off_xy", side}, {"off_ztop", top}, {"off_zbot", 0.0},
                  {"min", json::array({lo[0].get<double>() - side, lo[1].get<double>() - side, zmin})},
                  {"max", json::array({hi[0].get<double>() + side, hi[1].get<double>() + side, zmax + top})}};
        }
        st["material"] = material;
        blank = st;
        setup_id = "setup_auto_" + std::to_string(tree_resp["revision"].get<long>() + 1) + "_" +
                   std::to_string(setups.size() + 1);
        batch.push_back({{"op", "add_setup"},
                         {"setup", {{"id", setup_id}, {"name", "Setup" + std::to_string(setups.size() + 1)},
                                    {"machine", m}, {"stock", st}}}});
        created = true;
        bool any_ops = false;
        for (const json& s : setups) any_ops = any_ops || !s["operations"].empty();
        if (!setups.empty() || machine != "mill3")
            notes.push_back("added a " + machine + " setup for this operation");
        const std::string current = tree.value("post", std::string());
        if (!post.empty() && post != current && (machine != "mill3" || setups.empty())) {
            if (!any_ops) {
                if (machine != "mill3") {
                    batch.push_back({{"op", "set_post"}, {"post", post}});
                    notes.push_back("post set to " + post);
                }
            } else {
                notes.push_back("post this setup on its own with a " + machine + " post such as " + post);
            }
        }
    }

    // Facing and roughing start where the stock does, and retracts clear it.
    double stock_top = zmax;
    if (!turning) {
        const std::string kind = blank.value("type", std::string());
        if (kind == "box" || kind == "box_offset")
            stock_top = std::max(zmax, blank["max"][2].get<double>());
        else if (kind == "cylinder")
            stock_top = std::max(zmax, blank["base"][2].get<double>() + blank["height"].get<double>());
        for (Piece& p : pieces) {
            if (type == "face") p.top = std::max(p.top, stock_top);
            else if ((type == "adaptive_clear3d" || type == "pocket3d") && !faced) p.top = stock_top;
        }
    }

    // ── cutters and operations ──
    int next = 1;
    json tools = tree["tools"];
    for (const json& t : tools) next = std::max(next, t["number"].get<int>() + 1);
    const int preferred = params.value("tool_number", 0);
    auto tool_for = [&](const std::string& op_type, const Piece& p) {
        const std::vector<std::string> types = tool_types(op_type, machine, vcarve);
        auto fits = [&](const json& t) {
            const double d = t["diameter"];
            if (op_type == "drill" || op_type == "turn_drill") return std::fabs(d - p.hole) < 0.05;
            if (op_type == "bore2d" || op_type == "thread_mill") return d < p.hole * 0.8;
            if (op_type == "slot") return d <= p.hole + 1e-6;
            return true;
        };
        for (const json& t : tools)
            if (t["number"] == preferred && fits(t) &&
                std::find(types.begin(), types.end(), t["type"].get<std::string>()) != types.end())
                return preferred;
        for (const std::string& want : types)
            for (const json& t : tools)
                if (t["type"] == want && fits(t)) return t["number"].get<int>();
        double dia = 6.0;
        if (op_type == "drill" || op_type == "turn_drill") dia = p.hole;
        else if (p.hole > 0) dia = std::min(6.0, mm3(op_type == "slot" ? p.hole : p.hole * 0.6));
        json tool = default_tool(types.front(), dia);
        tool["number"] = next;
        batch.push_back({{"op", "add_tool"}, {"tool", tool}});
        tools.push_back({{"number", next}, {"type", tool["type"]}, {"diameter", tool["diameter"]}});
        return next++;
    };

    constexpr double kMaxDrill = 13.0;   // mm; a wider hole is bored with an end mill
    const double clearance = type == "rotary_wrap" ? 15.0 : stock_top + 15.0;
    const double retract = type == "rotary_wrap" ? 5.0 : stock_top + 5.0;
    int number = 0, n = 0;
    json op_ids = json::array();
    const json overrides = params.value("operation", json::object());
    json from_template = json::array();   // cam_library_apply calls, after the batch
    if (recipe.is_object()) {
        const json base = recipe["operation"];
        const std::string want = recipe.value("tool_type", std::string());
        double lib_dia = 0;
        const std::string tool_id = recipe.value("tool_id", std::string());
        if (!tool_id.empty())
            lib_dia = cam_library_get({{"kind", "tool"}, {"id", tool_id}}).at("tool").value("diameter", 0.0);
        const bool spot = base.value("cycle", std::string()) == "spot";
        int too_big = 0;
        for (Piece& p : pieces) {
            json op = p.fields;
            if (base.contains("comp_side")) op.erase("comp_side");
            op["heights"] = {{"top", p.top}, {"bottom", spot ? p.top - 1.5 : p.bottom},
                             {"clearance", clearance}, {"retract", retract}};
            if (!p.geometry.empty()) op["geometry"] = p.geometry;
            json call{{"doc_id", doc}, {"kind", "template"}, {"id", template_id}, {"setup_id", setup_id}};
            if (want == "drill") {
                if (p.hole > kMaxDrill) { ++too_big; continue; }
                call["number"] = number = tool_for("drill", p);
            } else if (!want.empty()) {
                for (const json& t : tools)
                    if (t["type"] == want && (number == 0 || t["number"] == preferred)) number = t["number"];
                if (number == 0)
                    throw OpError("invalid_params", "this template needs a " + want +
                                  " in the job's tools; add one first", json{{"tool_type", want}});
                call["number"] = number;
            } else if (!spot && p.hole > 0 && lib_dia >= p.hole + 1e-6) {
                ++too_big;   // the template's cutter does not go in
                continue;
            }
            const std::string id = "op_auto_" + std::to_string(tree_resp["revision"].get<long>() + 1) +
                                   "_" + std::to_string(++n);
            op["id"] = id;
            op.update(overrides);
            op_ids.push_back(id);
            call["operation"] = op;
            from_template.push_back(call);
        }
        if (from_template.empty()) no_geometry(type, "no hole here fits this template's tool");
        if (too_big)
            notes.push_back("skipped " + std::to_string(too_big) + " hole size(s) this template's tool does not fit");
        pieces.clear();
    }
    for (Piece& p : pieces) {
        std::string op_type = type;
        if (type == "drill" && p.hole > kMaxDrill) op_type = "bore2d";
        json op = p.fields;
        op["type"] = op_type;
        op["heights"] = {{"top", p.top}, {"bottom", p.bottom}, {"clearance", clearance}, {"retract", retract}};
        if (op_type == "bore2d") p.geometry["diameter"] = p.hole;
        if (!p.geometry.empty()) op["geometry"] = p.geometry;
        if (op_type == "drill" || op_type == "turn_drill") op["cycle"] = "peck";
        number = tool_for(op_type, p);
        op["tool_number"] = number;
        if (op_type == "thread_mill") {
            for (const json& t : tools)
                if (t["number"] == number && t.contains("detail"))
                    op["thread_pitch"] = std::max(0.0, t["detail"].value("thread_pitch", 0.0));
            if (op.value("thread_pitch", 0.0) <= 0) op["thread_pitch"] = 1.0;
        }
        if (type == "cut2d") op["power"] = machine == "laser" ? 1.0 : 0.0;
        const std::string id = "op_auto_" + std::to_string(tree_resp["revision"].get<long>() + 1) + "_" +
                               std::to_string(++n);
        op["id"] = id;
        op.update(overrides);
        op_ids.push_back(id);
        batch.push_back({{"op", "add_operation"}, {"setup_id", setup_id}, {"operation", op}});
    }
    // Remember the part, so a saved job finds it again.
    if (params.contains("part") && params["part"].is_object() &&
        (!tree["part"].is_object() || tree["part"].empty()))
        batch.push_back({{"op", "set_job"}, {"part", params["part"]}});

    json r;
    const json before = cam_job_json(doc);
    try {
        if (!batch.empty()) r = cam_apply_ops(doc, tree_resp["revision"].get<long>(), batch);
        for (const json& call : from_template) {
            r = cam_library_apply(call);
            number = r.value("tool_number", number);
        }
    } catch (const OpError& e) {
        // Take back whatever was applied before the refused part.
        if (e.code != "stale_revision")
            for (size_t i = 0; i <= from_template.size() && cam_job_json(doc) != before; ++i) cam_undo(doc);
        throw;
    }
    if (!from_template.empty()) {
        r = cam_tree(doc);
        r.erase("path");
        r.erase("dirty");
        r.erase("stats");
    }
    r["setup_id"] = setup_id;
    r["setup_created"] = created;
    r["op_ids"] = op_ids;
    r["tool_number"] = number;
    r["notes"] = notes;
    return r;
}

}  // namespace cam
}  // namespace chudware

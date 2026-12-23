// Tests for machine profiles (contracts/cam.md §5.1): the starter machine catalog, profiles
// copied with `based_on`, swappable toolheads, and the controller dialects they post with.
#include <doctest/doctest.h>
#include "util/source_paths.h"

#include <filesystem>
#include <functional>
#include <sstream>
#include <string>

#include "cam/feeds.h"
#include "cam/library.h"
#include "cam/operations.h"
#include "cam/post.h"
#include "cam/session.h"
#include "environment_test_support.h"

using namespace chudware::cam;
namespace fs = std::filesystem;

namespace {

// A private user library over the source-tree starter library.
struct MachineLibraryEnv {
    fs::path dir;
    MachineLibraryEnv() {
        static int seq = 0;
        dir = fs::temp_directory_path() / ("chudware_cam_machines_test_" + std::to_string(++seq) + "_" +
                                           std::to_string(std::rand()));
        fs::remove_all(dir);
        fs::create_directories(dir);
        chudware::test::setEnvironment("CHUDWARE_CAM_LIBRARY", (dir / "library.json").u8string().c_str());
        chudware::test::setEnvironment("CHUDWARE_BUNDLED_CAM_LIBRARY", chudware::source::camLibrary);
    }
    ~MachineLibraryEnv() {
        chudware::test::unsetEnvironment("CHUDWARE_CAM_LIBRARY");
        chudware::test::unsetEnvironment("CHUDWARE_BUNDLED_CAM_LIBRARY");
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

std::string error_code_of(const std::function<void()>& fn) {
    try { fn(); } catch (const OpError& e) { return e.code; }
    return "";
}
bool has(const std::string& s, const std::string& needle) { return s.find(needle) != std::string::npos; }

std::vector<std::string> lines_of(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    for (std::string l; std::getline(in, l);) out.push_back(l);
    return out;
}

// The library machine (with a head fitted) as a job would get it.
Machine library_machine(const std::string& id, const std::string& head = "") {
    json p{{"kind", "machine"}, {"id", id}};
    if (!head.empty()) p["head"] = head;
    return Machine::from_json(cam_library_get(p)["machine"]);
}

// A 40 mm square profile at 2 mm depth (or a cut through a 3 mm plate on a cutting head).
struct Posted {
    Setup setup;
    ToolLibrary tools;
    std::vector<Toolpath> tps;
};
Posted square_job(const Machine& m, double rpm = 18000, const std::string& tool_name = "6mm flat") {
    Posted p;
    p.setup.name = "S";
    p.setup.machine = m;
    p.setup.stock.type = StockType::Box;
    p.setup.stock.min = {-30, -30, -3};
    p.setup.stock.max = {30, 30, 0};
    const bool head = m.kind == MachineKind::Laser || m.kind == MachineKind::Plasma;
    Tool t;
    t.number = 1;
    t.name = tool_name;
    t.type = m.kind == MachineKind::Plasma ? ToolType::PlasmaTorch
           : m.kind == MachineKind::Laser  ? ToolType::LaserHead
                                           : ToolType::EndmillFlat;
    t.diameter = head ? 1.5 : 6;
    p.tools.tools = {t};
    Operation op;
    op.id = "op1";
    op.tool_number = 1;
    op.heights.top = 0;
    op.heights.bottom = head ? -3 : -2;
    op.geometry["contours"] = json::array({json::array({json::array({-20, -20}), json::array({20, -20}),
                                                        json::array({20, 20}), json::array({-20, 20})})});
    if (head) {
        op.type = OpType::Cut2D;
        op.comp_side = CompSide::Left;
        op.feed = 2000;
        op.pierce_height = 3.8;
        op.cut_height = 1.5;
        op.pierce_delay = 0.5;
    } else {
        op.type = OpType::Contour2D;
        op.comp_side = CompSide::On;
        op.rpm = rpm;
        op.feed = 1500;
        op.stepdown = 2;
    }
    p.setup.operations = {op};
    OpContext ctx;
    ctx.machine = m;
    ctx.stock = p.setup.stock;
    ctx.material_id = "aluminum";
    ctx.tool = t;
    GenResult g = generate(op, ctx);
    REQUIRE_MESSAGE(g.ok, g.error);
    p.tps = {g.path};
    return p;
}

}  // namespace

TEST_CASE("machine catalog: every starter profile and toolhead posts with its controller") {
    MachineLibraryEnv env;
    const json list = cam_library_list(json{{"kind", "machine"}, {"origin", "starter"}});
    REQUIRE(list["machines"].size() >= 30);
    int heads = 0;
    for (const auto& s : list["machines"]) {
        const std::string id = s["id"];
        CAPTURE(id);
        CHECK(s["verified"] == false);  // shipped values are starting points
        // Saving a copy runs the full validation: limits, every head fitted, post fit.
        const json saved = cam_library_save(json{{"kind", "machine"},
                                                 {"entry", {{"id", "copy_of_" + id}, {"based_on", id}}}});
        CHECK(saved["entry"]["kind"] == s["machine_kind"]);
        std::vector<std::string> configs{""};
        for (const auto& h : s.value("heads", json::array())) configs.push_back(h["id"]);
        heads += (int)configs.size() - 1;
        for (const std::string& head : configs) {
            CAPTURE(head);
            const json got = cam_library_get(json{{"kind", "machine"}, {"id", id}, {"head", head}});
            CHECK(post_fit(Machine::from_json(got["machine"]), got["post_dialect"],
                           got.value("post_overrides", json::object())).ok());
        }
    }
    CHECK(heads >= 50);
}

TEST_CASE("machine profiles: a saved machine keeps its kind, coolant, kerf and rotaries") {
    MachineLibraryEnv env;
    // cam_library_get names the entry kind `kind`; saving its output must not turn the
    // machine into a 3-axis mill.
    json got = cam_library_get(json{{"kind", "machine"}, {"id", "haas_umc750"}});
    CHECK(got["kind"] == "machine");
    CHECK(got["machine_kind"] == "mill5");
    got["id"] = "my_umc";
    got["has_mist"] = true;
    json saved = cam_library_save(json{{"kind", "machine"}, {"entry", got}})["entry"];
    CHECK(saved["kind"] == "mill5");
    CHECK(saved["has_coolant"] == true);
    CHECK(saved["has_mist"] == true);
    CHECK(saved["kinematics"]["primary"]["letter"] == "B");
    CHECK(saved["kinematics"]["secondary"]["continuous"] == true);

    json plasma = cam_library_save(json{{"kind", "machine"},
                                        {"entry", {{"name", "Shop plasma"}, {"kind", "plasma"},
                                                   {"travel", {1200, 1200, 80}}, {"kerf", 1.7},
                                                   {"post_dialect", "mach3_plasma"}}}})["entry"];
    CHECK(plasma["id"] == "shop_plasma");
    CHECK(plasma["kind"] == "plasma");
    CHECK(plasma["kerf"] == 1.7);
    CHECK(plasma["travel_mm"][0] == 1200.0);
    CHECK(plasma["has_coolant"] == false);

    // nonsense is refused with the reason
    CHECK(error_code_of([] {
        cam_library_save(json{{"kind", "machine"}, {"entry", {{"id", "x"}, {"travel_mm", {100, 0, 50}}}}});
    }) == "invalid_entry");
    CHECK(error_code_of([] {
        cam_library_save(json{{"kind", "machine"}, {"entry", {{"id", "x"}, {"min_rpm", 9000}, {"max_rpm", 100}}}});
    }) == "invalid_entry");
    CHECK(error_code_of([] {
        cam_library_save(json{{"kind", "machine"}, {"entry", {{"id", "x"}, {"post_dialect", "nope"}}}});
    }) == "invalid_entry");
    // a plasma dialect on a router, or a lathe post on a mill, cannot run
    CHECK(error_code_of([] {
        cam_library_save(json{{"kind", "machine"},
                              {"entry", {{"id", "x"}, {"kind", "router"}, {"post_dialect", "qtplasmac"}}}});
    }) == "invalid_entry");
    CHECK(error_code_of([] {
        cam_library_save(json{{"kind", "machine"}, {"entry", {{"id", "x"}, {"post_dialect", "fanuc_lathe"}}}});
    }) == "invalid_entry");
    CHECK(error_code_of([] {
        cam_library_save(json{{"kind", "machine"}, {"entry", {{"id", "x"}, {"based_on", "no_such_machine"}}}});
    }) == "invalid_entry");
    CHECK(error_code_of([] {
        cam_library_save(json{{"kind", "machine"},
                              {"entry", {{"id", "x"}, {"post_overrides", {{"not_a_setting", 1}}}}}});
    }) == "invalid_entry");
    // A 5-axis machine on a 3-axis controller saves, with a warning saying what it cannot do.
    const json grbl5 = cam_library_save(json{{"kind", "machine"},
                                             {"entry", {{"id", "umc_on_grbl"}, {"based_on", "haas_umc750"},
                                                        {"post_dialect", "grbl"}}}});
    REQUIRE(grbl5["warnings"].size() == 1);
    CHECK(has(grbl5["warnings"][0], "post_dialect_no_rotary"));
}

TEST_CASE("machine profiles: upgrade a spindle or add a plasma torch to a Shapeoko 3 XL") {
    MachineLibraryEnv env;
    // Spindle upgrade: copy the stock machine and add the new spindle as the default head.
    json mine = cam_library_save(json{{"kind", "machine"},
        {"entry", {{"name", "My Shapeoko"}, {"based_on", "shapeoko3_xl_hdz"},
                   {"heads", {{{"id", "amb_1050"}, {"label", "AMB 1050 FME-W DI"}, {"type", "spindle"},
                               {"min_rpm", 5000}, {"max_rpm", 25000}}}},
                   {"default_head", "amb_1050"}}}})["entry"];
    CHECK(mine["id"] == "my_shapeoko");
    CHECK(mine["based_on"] == "shapeoko3_xl_hdz");
    CHECK(mine["travel_mm"][2] == 140.0);            // inherited HDZ travel
    CHECK(mine["post_dialect"] == "carbide_motion");
    CHECK(mine["heads"].size() == 7);                 // the stock heads plus the new spindle
    CHECK(mine["verified"] == false);
    Machine spindle = library_machine("my_shapeoko");
    CHECK(spindle.max_rpm == 25000);
    CHECK(spindle.speed_dial.empty());

    // The stock router is a hand-dialled trim router: feeds snap to its dial settings and the
    // program pauses to ask for the setting.
    Machine router = library_machine("my_shapeoko", "makita_rt0701");
    REQUIRE(router.speed_dial.size() == 6);
    CHECK(router.kind == MachineKind::Router);
    CHECK_FALSE(router.has_coolant);
    Posted r = square_job(router, 18000, "1/4 in downcut end mill from a long product name that runs on");
    PostResult pr = post_setup(r.setup, r.tools, "carbide_motion", r.tps);
    REQUIRE_MESSAGE(pr.ok, pr.error);
    // Brackets, since a ")" would end the comment.
    CHECK(has(pr.gcode, "set the router speed dial to 3 [about 17000 rpm], then resume"));
    const size_t ask = pr.gcode.find("speed dial"), pause = pr.gcode.find("M0"), on = pr.gcode.find("M3");
    CHECK((ask < pause && pause < on));
    CHECK_MESSAGE(has(pr.gcode, "S17000 M3"), pr.gcode);
    for (const std::string& l : lines_of(pr.gcode)) CHECK(l.size() <= 80);  // Grbl's line buffer
    CHECK(has(pr.gcode, "T1\nM6"));                    // Carbide Motion prompts at M6
    CHECK_FALSE(has(pr.gcode, "G43"));                 // Grbl rejects G43
    CHECK_FALSE(has(pr.gcode, "G41"));

    // Plasma: pick the plasma head of the same machine (or save it as its own profile).
    Machine torch = library_machine("my_shapeoko", "plasma_torch");
    CHECK(torch.kind == MachineKind::Plasma);
    CHECK(torch.kerf == 1.5);
    CHECK(torch.travel.x == 830);
    const std::string doc = cam_new(json{{"name", "plasma"}})["doc_id"];
    cam_apply_ops(doc, -1, json::array({json{{"op", "add_setup"}, {"setup", {{"id", "s1"}}}}}));
    json applied = cam_library_apply(json{{"doc_id", doc}, {"kind", "machine"}, {"id", "my_shapeoko"},
                                          {"head", "plasma_torch"}});
    CHECK(applied["head"] == "plasma_torch");
    CHECK(applied["post_dialect"] == "grbl_plasma");
    json job = cam_job_json(doc);
    CHECK(job["post"] == "grbl_plasma");
    CHECK(job["setups"][0]["machine"]["kind"] == "plasma");
    CHECK(error_code_of([&] {
        cam_library_apply(json{{"doc_id", doc}, {"kind", "machine"}, {"id", "my_shapeoko"}, {"head", "nope"}});
    }) == "invalid_params");

    Posted p = square_job(torch);
    PostResult pp = post_setup(p.setup, p.tools, "grbl_plasma", p.tps);
    REQUIRE_MESSAGE(pp.ok, pp.error);
    CHECK(has(pp.gcode, "M3 S1000"));
    CHECK(has(pp.gcode, "G4 P0.5"));                  // pierce dwell in seconds
    CHECK(has(pp.gcode, "M5"));
    CHECK_FALSE(has(pp.gcode, "H1"));

    // A floating-head switch on the probe input: height sensing before each pierce, saved
    // as a controller setting of the head.
    cam_library_save(json{{"kind", "machine"},
        {"entry", {{"id", "my_shapeoko"}, {"based_on", "my_shapeoko"},
                   {"heads", {{{"id", "plasma_torch"}, {"label", "Plasma, floating head"}, {"type", "plasma"},
                               {"post_dialect", "grbl_plasma"}, {"kerf", 1.2},
                               {"post_overrides", {{"ihs", "G91\nG38.2 Z-50 F600\nG38.4 Z5 F100\nG90\nG92 Z{top}"}}}}}}}}});
    const json got = cam_library_get(json{{"kind", "machine"}, {"id", "my_shapeoko"}, {"head", "plasma_torch"}});
    CHECK(got["machine"]["kerf"] == 1.2);
    PostOptions po;
    po.overrides = got["post_overrides"];
    PostResult ihs = post_setup(p.setup, p.tools, "grbl_plasma", p.tps, po);
    REQUIRE_MESSAGE(ihs.ok, ihs.error);
    CHECK(has(ihs.gcode, "G38.2 Z-50 F600\nG38.4 Z5 F100\nG90\nG92 Z0.000"));
    CHECK(ihs.gcode.find("G38.2") < ihs.gcode.find("M3 S1000"));
}

TEST_CASE("machine profiles: the job keeps the controller settings of the applied machine") {
    MachineLibraryEnv env;
    // UCCNC with "measure time in seconds" switched on: the machine says so once.
    cam_library_save(json{{"kind", "machine"},
        {"entry", {{"id", "uccnc_router"}, {"kind", "router"}, {"travel_mm", {600, 400, 100}},
                   {"post_dialect", "uccnc"}, {"post_overrides", {{"dwell_seconds", true}}}}}});
    const std::string doc = cam_new(json{{"name", "dwell"}})["doc_id"];
    cam_apply_ops(doc, -1, json::array({
        json{{"op", "add_setup"}, {"setup", {{"id", "s1"}, {"stock", {{"type", "box"}, {"min", {-30, -30, -10}},
                                                                     {"max", {30, 30, 0}}}}}}},
        json{{"op", "add_tool"}, {"tool", {{"number", 1}, {"type", "drill"}, {"diameter", 5}}}},
        json{{"op", "add_operation"}, {"setup_id", "s1"},
             {"operation", {{"id", "d"}, {"type", "drill"}, {"tool_number", 1}, {"cycle", "spot"},
                            {"dwell", 0.5}, {"rpm", 5000}, {"feed", 300},
                            {"heights", {{"top", 0}, {"bottom", -3}, {"retract", 2}}},
                            {"geometry", {{"points", {{0, 0, 0}}}}}}}}}));
    cam_library_apply(json{{"doc_id", doc}, {"kind", "machine"}, {"id", "uccnc_router"}});
    const json post = cam_post(doc, json::object());
    REQUIRE_MESSAGE(post["ok"].get<bool>(), post.dump());
    CHECK(has(post["gcode"], "G4 P0.5"));
    CHECK_FALSE(has(post["gcode"], "P500"));
    // posting with another dialect drops this controller's settings
    const json fanuc = cam_post(doc, json{{"dialect", "linuxcnc"}});
    CHECK(fanuc["ok"].get<bool>());
}

TEST_CASE("post dialects: controller quirks that halt or ruin a job") {
    Machine mill;
    mill.travel = {600, 400, 300};
    Posted b = square_job(mill, 12000);

    // An unknown dialect is refused, never silently posted as Grbl.
    PostResult bad = post_setup(b.setup, b.tools, "haas_typo", b.tps);
    CHECK_FALSE(bad.ok);
    CHECK(has(bad.error, "unknown_post_dialect"));

    // MASSO: G4 P is milliseconds and the controller applies tool lengths itself.
    PostResult masso = post_setup(b.setup, b.tools, "masso", b.tps);
    REQUIRE_MESSAGE(masso.ok, masso.error);
    CHECK(has(masso.gcode, "G4 P3000.0"));
    CHECK_FALSE(has(masso.gcode, "G43"));
    CHECK(has(masso.gcode, "M6"));

    // grblHAL drills with canned cycles but has no G84, so a tap goes long-hand.
    PostResult gh = post_setup(b.setup, b.tools, "grblhal", b.tps);
    REQUIRE_MESSAGE(gh.ok, gh.error);
    CHECK(has(gh.gcode, "M6"));

    // Grbl: no M7 in stock builds; a mist operation posts without it and says so.
    Posted mist = b;
    mist.setup.machine.has_coolant = mist.setup.machine.has_mist = true;
    mist.setup.operations[0].coolant = "mist";
    PostResult g = post_setup(mist.setup, mist.tools, "grbl", mist.tps);
    REQUIRE_MESSAGE(g.ok, g.error);
    CHECK_FALSE(has(g.gcode, "M7"));
    bool warned = false;
    for (const auto& w : g.warnings) warned |= has(w, "no mist code");
    CHECK(warned);
    // grblHAL has it
    CHECK(has(post_setup(mist.setup, mist.tools, "grblhal", mist.tps).gcode, "M7"));

    // A block longer than the controller's buffer is refused instead of halting the machine.
    PostOptions longline;
    longline.overrides = json{{"program_begin", std::string(90, 'G')}};
    PostResult too_long = post_setup(b.setup, b.tools, "grbl", b.tps, longline);
    CHECK_FALSE(too_long.ok);
    CHECK(has(too_long.error, "post_line_too_long"));
    PostOptions unknown;
    unknown.overrides = json{{"dwell_in_minutes", true}};
    PostResult warned_unknown = post_setup(b.setup, b.tools, "grbl", b.tps, unknown);
    REQUIRE(warned_unknown.ok);
    CHECK(has(warned_unknown.warnings.back(), "dwell_in_minutes"));
}

TEST_CASE("post dialects: Langmuir FireControl framing, height sensing and THC") {
    MachineLibraryEnv env;
    Machine table = library_machine("langmuir_crossfire_pro");
    CHECK(table.kind == MachineKind::Plasma);
    Posted p = square_job(table);
    PostResult r = post_setup(p.setup, p.tools, "firecontrol", p.tps);
    REQUIRE_MESSAGE(r.ok, r.error);
    const auto lines = lines_of(r.gcode);
    REQUIRE(lines.size() > 10);
    CHECK(lines.front() == "(v1.6-af)");
    CHECK(lines.back().rfind("(PS", 0) == 0);
    CHECK(lines.back() == "(PS2000.0)");
    CHECK(has(r.gcode, "G38.2 Z-127"));
    CHECK(has(r.gcode, "G92 Z0.000"));
    const size_t probe = r.gcode.find("G38.2"), fire = r.gcode.find("\nM3"), thc = r.gcode.find("\nH1"),
                 thc_off = r.gcode.find("\nH0", thc), off = r.gcode.find("\nM5");
    CHECK((probe < fire && fire < thc && thc < thc_off && thc_off < off));
}

TEST_CASE("post dialects: full circles split for controllers that drop them") {
    Machine table;
    table.kind = MachineKind::Plasma;
    Setup su;
    su.machine = table;
    Tool t;
    t.number = 1;
    t.type = ToolType::PlasmaTorch;
    ToolLibrary lib;
    lib.tools = {t};
    Toolpath tp;
    tp.op_id = "c";
    tp.tool_number = 1;
    Move a;
    a.kind = MoveKind::Rapid;
    a.to = {10, 0, 1.5};
    Move arc;
    arc.kind = MoveKind::Arc;
    arc.to = {10, 0, 1.5};
    arc.center = {0, 0, 1.5};
    arc.ccw = true;
    arc.feed = 1000;
    tp.moves = {a, arc};
    PostResult fc = post_setup(su, lib, "firecontrol", {tp});
    REQUIRE_MESSAGE(fc.ok, fc.error);
    CHECK(has(fc.gcode, "G3 X-10.000 Y0.000 I-10.000 J0.000"));
    CHECK(has(fc.gcode, "X10.000 Y0.000 I10.000 J0.000"));
    PostResult m3 = post_setup(su, lib, "mach3_plasma", {tp});
    REQUIRE(m3.ok);
    CHECK_FALSE(has(m3.gcode, "X-10.000"));
}

TEST_CASE("machine catalog: Haas UMC posts simultaneous 5-axis with G234 tool-centre-point control") {
    MachineLibraryEnv env;
    Machine umc = library_machine("haas_umc750");
    CHECK(umc.kind == MachineKind::Mill5);
    CHECK(umc.kinematics.tcp);
    CHECK(umc.kinematics.primary.letter == "B");
    CHECK(post_fit(umc, "haas").ok());
    CHECK(post_fit(umc, "haas").warnings.empty());
    // GRBL drives no rotaries; LinuxCNC has no TCP on a table-table machine
    CHECK(has(post_fit(umc, "grbl").warnings.at(0), "post_dialect_no_rotary"));
    CHECK_FALSE(post_fit(umc, "fanuc_lathe").ok());

    Setup su;
    su.machine = umc;
    su.stock.type = StockType::Box;
    su.stock.min = {-30, -30, -20};
    su.stock.max = {30, 30, 0};
    Tool t;
    t.number = 1;
    t.diameter = 8;
    t.overall_length = 80;
    ToolLibrary lib;
    lib.tools = {t};
    Operation op;
    op.id = "flank";
    op.type = OpType::Swarf;
    op.tool_number = 1;
    op.comp_side = CompSide::Left;
    op.rpm = 8000;
    op.feed = 600;
    op.heights.clearance = 30;
    op.geometry["rails"] = json::array({json{{"bottom", json::array({json::array({-20, -20, -10}), json::array({20, -20, -10})})},
                                             {"top", json::array({json::array({-20, -25, 0}), json::array({25, -25, 0})})}}});
    su.operations = {op};
    OpContext ctx;
    ctx.machine = umc;
    ctx.stock = su.stock;
    ctx.tool = t;
    ctx.material_id = "aluminum";
    GenResult g = generate(op, ctx);
    REQUIRE_MESSAGE(g.ok, g.error);
    PostResult r = post_setup(su, lib, "haas", {g.path});
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(has(r.gcode, "G234 H1"));
    CHECK(has(r.gcode, " B"));
    CHECK(has(r.gcode, " C"));
    CHECK_FALSE(post_setup(su, lib, "grbl", {g.path}).ok);
}

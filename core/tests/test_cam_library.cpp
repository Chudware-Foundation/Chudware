// Tests for the machining library (core/cam/library.*, contracts/cam.md §11): the starter
// library, the user store, search, open-format readers/writers and applying entries to a job.
#include <doctest/doctest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>

#include <miniz.h>

#include "cam/feeds.h"
#include "cam/library.h"
#include "cam/session.h"
#include "environment_test_support.h"

#ifndef CHUDWARE_TEST_CAM_LIBRARY
#define CHUDWARE_TEST_CAM_LIBRARY "core/data/cam/library.json"
#endif
#ifndef CHUDWARE_TOOL_LIBRARY_FIXTURES
#define CHUDWARE_TOOL_LIBRARY_FIXTURES "testdata/fixtures/mfg/tool_library"
#endif

using namespace chudware::cam;
namespace fs = std::filesystem;

namespace {

std::string fixture(const std::string& rel) { return std::string(CHUDWARE_TOOL_LIBRARY_FIXTURES) + "/" + rel; }

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// A private user library + the source-tree starter library for one test.
struct LibraryEnv {
    fs::path dir;
    fs::path user;
    LibraryEnv() {
        static int seq = 0;
        dir = fs::temp_directory_path() / ("chudware_cam_library_test_" + std::to_string(++seq) + "_" +
                                           std::to_string(std::rand()));
        fs::remove_all(dir);
        fs::create_directories(dir);
        user = dir / "user" / "library.json";
        chudware::test::setEnvironment("CHUDWARE_CAM_LIBRARY", user.u8string().c_str());
        chudware::test::setEnvironment("CHUDWARE_BUNDLED_CAM_LIBRARY", CHUDWARE_TEST_CAM_LIBRARY);
    }
    ~LibraryEnv() {
        chudware::test::unsetEnvironment("CHUDWARE_CAM_LIBRARY");
        chudware::test::unsetEnvironment("CHUDWARE_BUNDLED_CAM_LIBRARY");
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

const json* find_id(const json& arr, const std::string& id) {
    for (const auto& e : arr) if (e.value("id", std::string()) == id) return &e;
    return nullptr;
}
bool any_contains(const json& warnings, const std::string& needle) {
    for (const auto& w : warnings) if (w.get<std::string>().find(needle) != std::string::npos) return true;
    return false;
}
std::string error_code_of(const std::function<void()>& fn) {
    try { fn(); } catch (const OpError& e) { return e.code; }
    return "";
}

}  // namespace

TEST_CASE("cam library: Tool insert/head round-trip and stay absent when empty") {
    Tool t;
    CHECK_FALSE(t.to_json().contains("insert"));
    CHECK_FALSE(t.to_json().contains("head"));
    t.type = ToolType::TurningGeneral;
    t.insert = json{{"iso", "CNMG 120408"}, {"nose_radius_mm", 0.8}};
    t.head = json{{"process", "plasma"}};
    Tool back = Tool::from_json(t.to_json());
    CHECK(back.insert["iso"] == "CNMG 120408");
    CHECK(back.head["process"] == "plasma");
}

TEST_CASE("cam library: feeds use tool cutting data by material id, group, then default") {
    Machine m;
    m.max_rpm = 30000;
    m.max_feed = 20000;
    Operation op;
    op.type = OpType::Pocket2D;
    Tool t;
    t.diameter = 6;
    t.flutes = 3;
    Feeds base = compute_feeds(m, t, op, "steel_mild");
    t.cutting_overrides = json{{"steel", {{"vc", 150.0}, {"fz", 0.035}}}};
    Feeds grp = compute_feeds(m, t, op, "steel_mild");
    CHECK(grp.rpm == doctest::Approx(150.0 * 1000.0 / (M_PI * 6.0)));
    CHECK(grp.feed == doctest::Approx(grp.rpm * 0.035 * 3));
    CHECK(grp.rpm != doctest::Approx(base.rpm));
    // An exact material id wins over the group.
    t.cutting_overrides["steel_mild"] = json{{"vc", 100.0}};
    CHECK(compute_feeds(m, t, op, "steel_mild").rpm == doctest::Approx(100.0 * 1000.0 / (M_PI * 6.0)));
    // "default" applies to any material without its own row.
    t.cutting_overrides = json{{"default", {{"fz", 0.02}}}};
    CHECK(compute_feeds(m, t, op, "aluminum").fz == doctest::Approx(0.02));
    // fpr drives drill feed per rev.
    Tool d;
    d.type = ToolType::Drill;
    d.diameter = 6.8;
    d.cutting_overrides = json{{"default", {{"fpr", 0.12}}}};
    Feeds df = compute_feeds(m, d, op, "aluminum");
    CHECK(df.feed == doctest::Approx(df.rpm * 0.12));
}

TEST_CASE("cam library: starter library lists every kind and validates as user entries") {
    LibraryEnv env;
    json all = cam_library_list(json::object());
    CHECK(all["schema"] == "aicad.cam_library/1");
    CHECK(all["warnings"].empty());
    CHECK(all["counts"]["tools"].get<int>() >= 60);
    CHECK(all["counts"]["holders"].get<int>() >= 5);
    CHECK(all["counts"]["templates"].get<int>() >= 15);
    CHECK(all["counts"]["machines"].get<int>() >= 5);  // MachineDB built-ins
    for (const char* id : {"endmill_flat_6", "endmill_ball_6", "drill_6_8", "tap_m12", "center_drill_a2_5",
                           "face_mill_50", "thread_mill_m8x1_25", "insert_cnmg_120408", "insert_dnmg_150608",
                           "insert_vnmg_160404", "grooving_insert_3", "threading_insert_16er_a60",
                           "parting_blade_3", "boring_bar_16", "laser_head", "plasma_torch", "waterjet_head"})
        CHECK_MESSAGE(find_id(all["tools"], id) != nullptr, id);
    json cnmg = cam_library_get(json{{"kind", "tool"}, {"id", "insert_cnmg_120408"}});
    CHECK(cnmg["origin"] == "starter");
    CHECK(cnmg["tool"]["insert"]["iso"] == "CNMG 120408");
    CHECK(cnmg["tool"]["insert"]["nose_radius_mm"] == 0.8);
    json plasma = cam_library_get(json{{"kind", "tool"}, {"id", "plasma_torch"}});
    CHECK(plasma["tool"]["head"]["consumables"].size() >= 4);

    // Every starter entry passes the same validation a user save does.
    for (const char* kind : {"holders", "tools", "templates"}) {
        json raw = json::parse(slurp(CHUDWARE_TEST_CAM_LIBRARY));
        for (const auto& e : raw[kind]) {
            json r = cam_library_save(json{{"kind", kind}, {"entry", e}});
            CHECK_MESSAGE(r["origin"] == "user", e["id"]);
        }
    }
    CHECK(cam_library_list(json{{"origin", "starter"}})["counts"]["tools"] == 0);  // all shadowed
}

TEST_CASE("cam library: user store save / get / shadow / delete") {
    LibraryEnv env;
    json entry{{"name", "My 5mm 4FL"},
               {"tags", {"favourite"}},
               {"holder_id", "er16_collet_chuck"},
               {"tool", {{"type", "endmill_flat"}, {"diameter", 5.0}, {"flutes", 4}}},
               {"cutting_data", {{"aluminum", {{"vc", 280.0}, {"fz", 0.04}}}}}};
    json saved = cam_library_save(json{{"kind", "tool"}, {"entry", entry}});
    CHECK(saved["id"] == "my_5mm_4fl");
    CHECK(fs::exists(env.user));
    json got = cam_library_get(json{{"kind", "tool"}, {"id", "my_5mm_4fl"}});
    CHECK(got["origin"] == "user");
    CHECK(got["tool"]["flutes"] == 4);
    CHECK(got["cutting_data"]["aluminum"]["vc"] == 280.0);
    Tool t = library_tool("my_5mm_4fl");
    CHECK(t.holder_diameter == doctest::Approx(28.0));
    CHECK(t.cutting_overrides["aluminum"]["fz"] == 0.04);

    // Shadow a starter entry, then delete the user copy: the starter one returns.
    json shadow = cam_library_get(json{{"kind", "tool"}, {"id", "endmill_flat_6"}});
    shadow["name"] = "Shop 6mm";
    cam_library_save(json{{"kind", "tool"}, {"entry", shadow}});
    CHECK(cam_library_get(json{{"kind", "tool"}, {"id", "endmill_flat_6"}})["name"] == "Shop 6mm");
    json del = cam_library_delete(json{{"kind", "tool"}, {"id", "endmill_flat_6"}});
    CHECK(del["now_visible"] == "starter");
    CHECK(error_code_of([] { cam_library_delete(json{{"kind", "tool"}, {"id", "endmill_flat_6"}}); }) == "read_only");
    CHECK(error_code_of([] { cam_library_get(json{{"kind", "tool"}, {"id", "nope"}}); }) == "unknown_entry");

    // Validation refuses wrong data instead of storing a silent substitute.
    CHECK(error_code_of([] {
        cam_library_save(json{{"kind", "tool"}, {"entry", {{"id", "x"}, {"tool", {{"type", "ballnose"}, {"diameter", 6}}}}}});
    }) == "invalid_entry");
    CHECK(error_code_of([] {
        cam_library_save(json{{"kind", "tool"}, {"entry", {{"id", "x"}, {"tool", {{"type", "drill"}, {"diameter", 0}}}}}});
    }) == "invalid_entry");
    CHECK(error_code_of([] {
        cam_library_save(json{{"kind", "tool"}, {"entry", {{"id", "x"}, {"tool", {{"type", "drill"}, {"diameter", 5}}},
                                                              {"cutting_data", {{"unobtainium", {{"vc", 1}}}}}}}});
    }) == "invalid_entry");
    CHECK(error_code_of([] {
        cam_library_save(json{{"kind", "template"}, {"entry", {{"id", "t"}, {"operation", {{"type", "pocket"}}}}}});
    }) == "invalid_entry");
    CHECK(error_code_of([] {
        cam_library_save(json{{"kind", "widget"}, {"entry", json::object()}});
    }) == "invalid_params");

    // A malformed user file is never overwritten.
    { std::ofstream(env.user, std::ios::binary | std::ios::trunc) << "{ not json"; }
    CHECK(error_code_of([&] { cam_library_save(json{{"kind", "tool"}, {"entry", entry}}); }) == "parse_error");
    CHECK(slurp(env.user) == "{ not json");
    json listed = cam_library_list(json{{"kind", "tool"}});
    CHECK_FALSE(listed["warnings"].empty());
    CHECK(listed["counts"]["tools"].get<int>() >= 60);  // the starter layer still lists
}

TEST_CASE("cam library: search by words, type, diameter and material") {
    LibraryEnv env;
    json r = cam_library_search(json{{"query", "ball"}, {"diameter", 6}});
    REQUIRE(r["results"].size() == 1);
    CHECK(r["results"][0]["id"] == "endmill_ball_6");
    r = cam_library_search(json{{"kind", "tool"}, {"type", "drill"}, {"diameter_min", 6}, {"diameter_max", 8.5}});
    CHECK(r["total"] == 4);  // 6, 6.8, 8, 8.5
    r = cam_library_search(json{{"query", "cnmg 120408"}});
    CHECK(find_id(r["results"], "insert_cnmg_120408") != nullptr);
    r = cam_library_search(json{{"kind", "template"}, {"material", "stainless_304"}});
    CHECK(find_id(r["results"], "adaptive_rough_6") != nullptr);
    CHECK(find_id(r["results"], "face_50") == nullptr);
    r = cam_library_search(json{{"query", "m8"}, {"kind", "tool"}, {"limit", 1}});
    CHECK(r["results"].size() == 1);
    CHECK(r["truncated"] == true);
    CHECK(error_code_of([] { cam_library_search(json{{"type", "spoon"}}); }) == "invalid_params");
}

// The starter tools carry no cutting data of their own, so a 6 mm search for aluminium came back
// with no results and no word why; an unknown material passed silently the same way.
TEST_CASE("cam library: a material filter that empties the search says why") {
    LibraryEnv env;
    json r = cam_library_search(json{{"kind", "tool"}, {"diameter", 6}, {"material", "aluminum"}});
    CHECK(r["total"] == 0);
    REQUIRE(r["warnings"].size() == 1);
    const std::string why = r["warnings"][0];
    CHECK(why.find("cutting database") != std::string::npos);
    const json all = cam_library_search(json{{"kind", "tool"}, {"diameter", 6}});
    CHECK(why.find(" " + std::to_string(all["total"].get<int>()) + " match") != std::string::npos);
    // A filter that finds entries adds nothing.
    r = cam_library_search(json{{"kind", "template"}, {"material", "stainless_304"}});
    CHECK(r["total"].get<int>() > 0);
    CHECK(r["warnings"].empty());
    CHECK(error_code_of([] { cam_library_search(json{{"material", "unobtainium"}}); }) == "invalid_params");
}

TEST_CASE("cam library: Fusion 360 tool library reader") {
    json lib = library_from_fusion360(json::parse(slurp(fixture("fusion_library.json"))));
    const json& tools = lib["tools"];
    REQUIRE(tools.size() == 4);  // the lollipop mill has no equivalent
    CHECK(any_contains(lib["warnings"], "lollipop mill"));
    CHECK(any_contains(lib["warnings"], "Unobtainium"));
    CHECK(any_contains(lib["warnings"], "'XYZ' ignored"));
    const json& em = tools[0];
    CHECK(em["tool"]["type"] == "endmill_flat");
    CHECK(em["tool"]["number"] == 3);
    CHECK(em["tool"]["flutes"] == 3);
    CHECK(em["tool"]["shoulder_length"] == 15.0);
    CHECK(em["tool"]["holder_diameter"] == 28.0);
    CHECK(em["tool"]["holder_length"] == 45.0);
    CHECK(em["holder_id"] == "er16_test_holder");
    CHECK(em["cutting_data"]["aluminum"]["vc"] == 250.0);
    CHECK(em["cutting_data"]["aluminum"]["stepdown"] == 12.0);
    CHECK(em["cutting_data"]["steel"]["fz"] == 0.03);
    CHECK(em["vendor"] == "Generic");
    const json& drill = tools[1];
    CHECK(drill["tool"]["tip_angle"] == 118.0);
    CHECK(drill["tool"]["tool_material"] == "hss");
    CHECK(drill["cutting_data"]["default"]["fpr"] == 0.12);
    CHECK(tools[2]["tool"]["tip_angle"] == 90.0);  // TA is per side
    const json& ball = tools[3];
    CHECK(ball["tool"]["diameter"].get<double>() == doctest::Approx(6.35));
    CHECK(ball["tool"]["corner_radius"].get<double>() == doctest::Approx(3.175));
    CHECK(lib["holders"].size() == 2);
    CHECK(find_id(lib["holders"], "bt30_er32_standalone") != nullptr);
    // Garbage is a warning, never a crash.
    json junk = library_from_fusion360(json{{"nothing", 1}});
    CHECK(junk["tools"].empty());
    CHECK_FALSE(junk["warnings"].empty());
    json mixed = library_from_fusion360(json{{"data", {1, "x", json{{"type", "drill"}}}}});
    CHECK(mixed["tools"].empty());
}

TEST_CASE("cam library: LinuxCNC tool table reader") {
    json mill = library_from_linuxcnc(slurp(fixture("linuxcnc_mill.tbl")), "mm");
    const json& t = mill["tools"];
    REQUIRE(t.size() == 6);
    CHECK(t[0]["tool"]["type"] == "endmill_flat");
    CHECK(t[0]["offsets"]["z"] == 35.12);
    CHECK(t[1]["tool"]["type"] == "endmill_ball");
    CHECK(t[1]["tool"]["corner_radius"] == 1.5);
    CHECK(t[2]["tool"]["type"] == "drill");
    CHECK(t[3]["tool"]["type"] == "tap");
    CHECK(t[3]["tool"]["pocket"] == 4);
    CHECK(t[4]["tool"]["type"] == "endmill_flat");
    CHECK(t[5]["tool"]["type"] == "spot_drill");
    CHECK(any_contains(mill["warnings"], "no P word"));
    CHECK(any_contains(mill["warnings"], "imported as endmill_flat"));
    CHECK(any_contains(mill["warnings"], "field 'K' ignored"));
    CHECK(any_contains(mill["warnings"], "unreadable word 'Dabc'"));
    json inch = library_from_linuxcnc("T1 P1 D0.25 ;1/4 flat end mill\n", "inch");
    CHECK(inch["tools"][0]["tool"]["diameter"].get<double>() == doctest::Approx(6.35));

    json lathe = library_from_linuxcnc(slurp(fixture("linuxcnc_lathe.tbl")), "mm");
    REQUIRE(lathe["tools"].size() == 3);
    const json& od = lathe["tools"][0]["tool"];
    CHECK(od["type"] == "turning_general");
    CHECK(od["insert"]["nose_radius_mm"] == 0.4);
    CHECK(od["insert"]["orientation_code"] == 3);
    CHECK(od["insert"]["front_angle"] == 95.0);
    CHECK(lathe["tools"][1]["tool"]["type"] == "boring_bar_id");
    CHECK(lathe["tools"][2]["tool"]["type"] == "grooving_tool");
}

TEST_CASE("cam library: FreeCAD toolbit and library import resolves ../Bit") {
    LibraryEnv env;
    json r = cam_library_import(json{{"path", fixture("freecad/Library/Default.fctl")}, {"save", false}});
    CHECK(r["format"] == "freecad");
    const json& tools = r["entries"]["tools"];
    REQUIRE(tools.size() == 3);
    CHECK(tools[0]["tool"]["type"] == "endmill_flat");
    CHECK(tools[0]["tool"]["number"] == 1);
    CHECK(tools[0]["tool"]["flute_length"] == 20.0);
    CHECK(tools[0]["cutting_data"]["default"]["fz"] == 0.04);
    CHECK(tools[1]["tool"]["tip_angle"] == 118.0);
    CHECK(tools[2]["tool"]["type"] == "endmill_bull");
    CHECK(tools[2]["tool"]["corner_radius"].get<double>() == doctest::Approx(3.175 - 1.5875));
    CHECK(any_contains(r["warnings"], "flycutter"));
    CHECK(any_contains(r["warnings"], "missing_bit.fctb"));
    CHECK(any_contains(r["warnings"], "SpindlePower"));
    CHECK_FALSE(fs::exists(env.user));  // save=false writes nothing
}

TEST_CASE("cam library: import saves with unique ids, export round-trips every format") {
    LibraryEnv env;
    json imp = cam_library_import(json{{"path", fixture("fusion_library.json")}, {"id_prefix", "f360_"}});
    CHECK(imp["format"] == "fusion360");
    CHECK(imp["saved"] == true);
    CHECK(imp["imported"].size() == 6);  // 4 tools + 2 holders
    json em = cam_library_get(json{{"kind", "tool"}, {"id", "f360_6mm_3fl_square_end_mill"}});
    CHECK(em["holder_id"] == "f360_er16_test_holder");
    CHECK(em["source"] == "fusion360:a1b2c3d4-0000-4000-8000-000000000001");
    // Importing again keeps both copies (no silent overwrite).
    json again = cam_library_import(json{{"path", fixture("fusion_library.json")}, {"id_prefix", "f360_"}});
    CHECK(find_id(again["imported"], "f360_6mm_3fl_square_end_mill_2") != nullptr);

    const json ids = {"endmill_flat_6", "endmill_ball_6", "drill_6_8", "tap_m8", "chamfer_mill_6_90",
                      "endmill_bull_10_r10"};
    // A re-imported tool keeps the geometry of the library tool with the same name.
    auto same_tool = [&](const json& b) {
        for (const auto& id : ids) {
            json orig = cam_library_get(json{{"kind", "tool"}, {"id", id}});
            if (orig["name"] != b["name"]) continue;
            Tool o = Tool::from_json(orig["tool"]), n = Tool::from_json(b["tool"]);
            return o.type == n.type && std::fabs(o.diameter - n.diameter) < 1e-9 &&
                   std::fabs(o.tip_angle - n.tip_angle) < 1e-9 &&
                   std::fabs(o.corner_radius - n.corner_radius) < 1e-9 &&
                   std::fabs(o.thread_pitch - n.thread_pitch) < 1e-9 && o.flutes == n.flutes;
        }
        return false;
    };
    auto reimport = [&](const fs::path& p) {
        json r = cam_library_import(json{{"path", p.u8string()}, {"save", false}});
        return r["entries"]["tools"];
    };
    for (const char* ext : {".json", ".tools"}) {
        fs::path p = env.dir / (std::string("fusion_out") + ext);
        json ex = cam_library_export(json{{"path", p.u8string()}, {"format", "fusion360"}, {"ids", ids}});
        CHECK(ex["count"] == 6);
        json back = reimport(p);
        REQUIRE(back.size() == 6);
        for (const auto& b : back) CHECK_MESSAGE(same_tool(b), b["name"]);
    }
    fs::path tbl = env.dir / "out.tbl";
    json ex = cam_library_export(json{{"path", tbl.u8string()},
                                     {"ids", {"endmill_flat_6", "drill_6_8", "insert_cnmg_120408"}}});
    CHECK(ex["format"] == "linuxcnc");
    CHECK(any_contains(ex["warnings"], "orientation_code"));
    json back = reimport(tbl);
    REQUIRE(back.size() == 3);
    CHECK(back[0]["tool"]["diameter"] == 6.0);
    CHECK(back[1]["tool"]["type"] == "drill");  // the remark carries the type
    CHECK(back[1]["tool"]["diameter"] == 6.8);

    fs::path fctl = env.dir / "fc" / "Shop.fctl";
    ex = cam_library_export(json{{"path", fctl.u8string()}, {"ids", ids}});
    CHECK(ex["format"] == "freecad");
    back = reimport(fctl);
    REQUIRE(back.size() == 6);
    for (const auto& b : back) CHECK_MESSAGE(same_tool(b), b["name"]);

    fs::path native = env.dir / "shop.json";
    ex = cam_library_export(json{{"path", native.u8string()}, {"ids", {"endmill_flat_6", "adaptive_rough_6"}}});
    json doc = json::parse(slurp(native));
    CHECK(doc["schema"] == "aicad.cam_library/1");
    CHECK(doc["tools"].size() == 1);
    CHECK(doc["holders"].size() == 1);  // the tool's holder travels with it
    CHECK(doc["templates"].size() == 1);
    CHECK(error_code_of([&] { cam_library_export(json{{"path", (env.dir / "x.bin").u8string()}, {"format", "dxf"}}); })
          == "invalid_params");
}

TEST_CASE("cam library: Fusion .tools zip import") {
    LibraryEnv env;
    const std::string data = slurp(fixture("fusion_library.json"));
    const fs::path zip_path = env.dir / "lib.tools";
    mz_zip_archive zip{};
    REQUIRE(mz_zip_writer_init_file(&zip, zip_path.u8string().c_str(), 0));
    REQUIRE(mz_zip_writer_add_mem(&zip, "tools.json", data.data(), data.size(), MZ_BEST_COMPRESSION));
    mz_zip_writer_finalize_archive(&zip);
    mz_zip_writer_end(&zip);
    json r = cam_library_import(json{{"path", zip_path.u8string()}, {"save", false}});
    CHECK(r["format"] == "fusion360");
    CHECK(r["entries"]["tools"].size() == 4);
    const fs::path bad = env.dir / "bad.tools";
    { std::ofstream(bad, std::ios::binary) << "not a zip"; }
    CHECK(error_code_of([&] { cam_library_import(json{{"path", bad.u8string()}}); }) == "io_error");
}

TEST_CASE("cam library: apply tools, holders, machines and templates to a job") {
    LibraryEnv env;
    const std::string doc = cam_new(json{{"name", "lib"}})["doc_id"];
    cam_apply_ops(doc, -1, json::array({json{{"op", "add_setup"},
                                             {"setup", {{"id", "s1"}, {"stock", {{"material", "steel_mild"}}}}}}}));
    json r = cam_library_apply(json{{"doc_id", doc}, {"kind", "tool"}, {"id", "endmill_flat_6"}});
    CHECK(r["number"] == 1);
    json job = cam_job_json(doc);
    REQUIRE(job["tools"]["tools"].size() == 1);
    CHECK(job["tools"]["tools"][0]["holder_diameter"] == 28.0);  // ER16 envelope
    CHECK(error_code_of([&] {
        cam_library_apply(json{{"doc_id", doc}, {"kind", "tool"}, {"id", "drill_6_8"}, {"number", 1}});
    }) == "exists");
    r = cam_library_apply(json{{"doc_id", doc}, {"kind", "tool"}, {"id", "drill_6_8"}, {"number", 5}});
    CHECK(r["number"] == 5);

    // Feeds for a library tool without adding it.
    json lf = cam_feeds(doc, json{{"library_tool", "endmill_ball_6"}});
    CHECK(lf["rpm"].get<double>() > 0);

    // Template: adds its op on T1 (reused) with steel feeds from the template.
    r = cam_library_apply(json{{"doc_id", doc}, {"kind", "template"}, {"id", "adaptive_rough_6"},
                               {"operation", {{"geometry", {{"regions", json::array()}}}}}});
    CHECK(r["tool_number"] == 1);
    CHECK(r["material"] == "steel_mild");
    job = cam_job_json(doc);
    CHECK(job["tools"]["tools"].size() == 2);
    const json& op = job["setups"][0]["operations"][0];
    CHECK(op["type"] == "adaptive2d");
    CHECK(op["stepover"] == 0.6);
    CHECK(op["rpm"].get<double>() == doctest::Approx(150.0 * 1000.0 / (M_PI * 6.0)));
    CHECK(op["feed"].get<double>() == doctest::Approx(op["rpm"].get<double>() * 0.035 * 3));
    CHECK(op["id"] == r["op_id"]);

    // Tool-type constrained template needs a matching job tool.
    CHECK(error_code_of([&] {
        cam_library_apply(json{{"doc_id", doc}, {"kind", "template"}, {"id", "peck_drill"}});
    }) == "invalid_params");
    CHECK(error_code_of([&] {
        cam_library_apply(json{{"doc_id", doc}, {"kind", "template"}, {"id", "peck_drill"}, {"number", 1}});
    }) == "invalid_params");
    r = cam_library_apply(json{{"doc_id", doc}, {"kind", "template"}, {"id", "peck_drill"}, {"number", 5}});
    CHECK(r["tool_number"] == 5);

    // Holder onto an existing tool; machine onto the setup (and its post).
    cam_library_apply(json{{"doc_id", doc}, {"kind", "holder"}, {"id", "er32_collet_chuck"}, {"number", 5}});
    job = cam_job_json(doc);
    CHECK(job["tools"]["tools"][1]["holder_diameter"] == 50.0);
    r = cam_library_apply(json{{"doc_id", doc}, {"kind", "machine"}, {"id", "haas_vf2"}});
    job = cam_job_json(doc);
    CHECK(job["setups"][0]["machine"]["max_rpm"] == 8100.0);
    CHECK(job["post"] == "haas");

    // 2D head template: consumable sets kerf and heights.
    const std::string cut = cam_new(json{{"name", "plasma"}})["doc_id"];
    cam_apply_ops(cut, -1, json::array({json{{"op", "add_setup"}, {"setup", {{"id", "s1"}}}}}));
    r = cam_library_apply(json{{"doc_id", cut}, {"kind", "template"}, {"id", "plasma_cut_profile"}});
    CHECK(r["consumable"] == "45A");
    job = cam_job_json(cut);
    CHECK(job["setups"][0]["operations"][0]["kerf_override"] == 1.5);
    CHECK(job["setups"][0]["operations"][0]["pierce_height"] == 3.8);
    CHECK(error_code_of([&] {
        cam_library_apply(json{{"doc_id", cut}, {"kind", "template"}, {"id", "plasma_cut_profile"},
                               {"consumable", "400A"}});
    }) == "invalid_params");
    cam_close(doc);
    cam_close(cut);
}

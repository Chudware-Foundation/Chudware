// Tests for cutter and stock editing (contracts/cam.md §16): job tools and stocks are checked
// before they enter a job, cam_tree carries full tool detail, and stocks are reusable library
// entries.
#include <doctest/doctest.h>
#include "util/source_paths.h"

#include <filesystem>
#include <functional>
#include <string>

#include "cam/library.h"
#include "cam/session.h"
#include "environment_test_support.h"

using namespace chudware::cam;
namespace fs = std::filesystem;

namespace {

struct StockLibraryEnv {
    fs::path dir;
    StockLibraryEnv() {
        static int seq = 0;
        dir = fs::temp_directory_path() / ("chudware_cam_editors_test_" + std::to_string(++seq) + "_" +
                                           std::to_string(std::rand()));
        fs::remove_all(dir);
        fs::create_directories(dir);
        chudware::test::setEnvironment("CHUDWARE_CAM_LIBRARY", (dir / "library.json").u8string().c_str());
        chudware::test::setEnvironment("CHUDWARE_BUNDLED_CAM_LIBRARY", chudware::source::camLibrary);
    }
    ~StockLibraryEnv() {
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

// A job with one setup whose stock is the 100x60x20 part (centred, top at Z0) plus allowances.
std::string allowance_job() {
    json r = cam_new(json{{"name", "editors"}, {"post", "grbl"}});
    const std::string doc = r["doc_id"];
    cam_apply_ops(doc, -1, json::array({json{
        {"op", "add_setup"},
        {"setup", {{"id", "su1"}, {"name", "Setup1"}, {"machine", {{"kind", "mill3"}}},
                   {"stock", {{"type", "box_offset"}, {"off_xy", 2.0}, {"off_ztop", 1.0}, {"off_zbot", 0.0},
                              {"min", {-52, -32, -20}}, {"max", {52, 32, 1}}, {"material", "aluminum"}}}}}}}));
    return doc;
}

}  // namespace

TEST_CASE("cutter editor: job tools are checked before they enter a job") {
    Tool t;
    t.number = 3;
    t.diameter = 6;
    CHECK(tool_problem(t).empty());
    t.number = 0;
    CHECK(tool_problem(t).find("tool number") != std::string::npos);
    t.number = 3;
    t.corner_radius = 4;
    CHECK(tool_problem(t).find("corner radius") != std::string::npos);
    t.corner_radius = 0;
    t.flute_length = 80;
    t.overall_length = 60;
    CHECK(tool_problem(t).find("flute length is longer") != std::string::npos);
    t.flute_length = 20;
    t.holder_diameter = -1;
    CHECK(tool_problem(t).find("holder diameter") != std::string::npos);

    json r = cam_new(json{{"name", "tools"}});
    const std::string doc = r["doc_id"];
    cam_apply_ops(doc, -1, json::array({json{{"op", "add_tool"},
        {"tool", {{"number", 1}, {"type", "endmill_flat"}, {"diameter", 6}, {"name", "6mm"}}}}}));
    CHECK(error_code_of([&] {
        cam_apply_ops(doc, -1, json::array({json{{"op", "add_tool"},
            {"tool", {{"number", 2}, {"type", "endmill_ball"}, {"diameter", 0}}}}}));
    }) == "invalid_tool");
    CHECK(error_code_of([&] {
        cam_apply_ops(doc, -1, json::array({json{{"op", "update_tool"}, {"number", 1},
            {"tool", {{"corner_radius", 5}}}}}));
    }) == "invalid_tool");

    // An edit that passes lands whole, and the tree shows every field the editor needs.
    cam_apply_ops(doc, -1, json::array({json{{"op", "update_tool"}, {"number", 1},
        {"tool", {{"type", "endmill_bull"}, {"corner_radius", 0.5}, {"flute_length", 18},
                  {"holder_diameter", 40}, {"holder_length", 50}}}}}));
    json tool = cam_tree(doc)["tree"]["tools"][0];
    CHECK(tool["type"] == "endmill_bull");
    REQUIRE(tool.contains("detail"));
    CHECK(tool["detail"]["corner_radius"] == 0.5);
    CHECK(tool["detail"]["flute_length"] == 18.0);
    CHECK(tool["detail"]["holder_diameter"] == 40.0);
    CHECK(tool["detail"]["number"] == 1);
}

TEST_CASE("stock editor: stocks are checked before they enter a job") {
    Stock s;
    s.type = StockType::Box;
    s.min = {0, 0, 0};
    s.max = {10, 10, 0};
    CHECK(stock_problem(s).find("no size in Z") != std::string::npos);
    s.max.z = 5;
    CHECK(stock_problem(s).empty());
    s.off_ztop = -1;
    CHECK(stock_problem(s).find("off_ztop") != std::string::npos);
    Stock unresolved;  // box_offset with no extent yet: sized from the part later
    CHECK(stock_problem(unresolved).empty());
    Stock bar;
    bar.type = StockType::Cylinder;
    CHECK(stock_problem(bar).find("radius") != std::string::npos);

    const std::string doc = allowance_job();
    CHECK(error_code_of([&] {
        cam_apply_ops(doc, -1, json::array({json{{"op", "set_stock"}, {"setup_id", "su1"},
            {"stock", {{"type", "box"}, {"min", {0, 0, 0}}, {"max", {-5, 10, 10}}}}}}));
    }) == "invalid_stock");
    CHECK(error_code_of([&] {
        cam_apply_ops(doc, -1, json::array({json{{"op", "update_setup"}, {"setup_id", "su1"},
            {"stock", {{"type", "cylinder"}, {"radius", 0}, {"height", 10}}}}}));
    }) == "invalid_stock");
}

TEST_CASE("stock library: save a blank or an allowance and reuse it on another job") {
    StockLibraryEnv env;
    json saved = cam_library_save(json{{"kind", "stock"},
        {"entry", {{"name", "6061 plate 120x80x25"},
                   {"stock", {{"type", "box"}, {"min", {-60, -40, -25}}, {"max", {60, 40, 0}},
                              {"material", "aluminum"}}}}}});
    CHECK(saved["id"] == "6061_plate_120x80x25");
    CHECK(error_code_of([&] {
        cam_library_save(json{{"kind", "stock"}, {"entry", {{"name", "bad"},
            {"stock", {{"type", "box"}, {"min", {0, 0, 0}}, {"max", {0, 10, 10}}}}}}});
    }) == "invalid_entry");
    CHECK(error_code_of([&] {
        cam_library_save(json{{"kind", "stock"}, {"entry", {{"name", "sim"},
            {"stock", {{"type", "from_solid"}}}}}});
    }) == "invalid_entry");
    cam_library_save(json{{"kind", "stock"}, {"entry", {{"name", "Router allowance"},
        {"stock", {{"type", "box_offset"}, {"off_xy", 5}, {"off_ztop", 0.5}, {"off_zbot", 0},
                   {"material", "wood_soft"}}}}}});

    json listed = cam_library_list(json{{"kind", "stock"}});
    REQUIRE(listed["stocks"].size() == 2);
    json plate = listed["stocks"][0];
    CHECK(plate["stock_type"] == "box");
    CHECK(plate["size"][0] == 120.0);

    const std::string doc = allowance_job();
    json applied = cam_library_apply(json{{"doc_id", doc}, {"kind", "stock"}, {"id", "6061_plate_120x80x25"}});
    CHECK(applied["setup_id"] == "su1");
    json st = cam_tree(doc)["tree"]["setups"][0]["stock"];
    CHECK(st["type"] == "box");
    CHECK(st["max"][0] == 60.0);

    // The allowance is re-measured from the part: the job's 100x60x20 part, now with 5 mm
    // around and 0.5 mm on top.
    const std::string doc2 = allowance_job();
    cam_library_apply(json{{"doc_id", doc2}, {"kind", "stock"}, {"id", "router_allowance"}});
    st = cam_tree(doc2)["tree"]["setups"][0]["stock"];
    CHECK(st["type"] == "box_offset");
    CHECK(st["material"] == "wood_soft");
    CHECK(st["min"][0] == -55.0);
    CHECK(st["max"][1] == 35.0);
    CHECK(st["min"][2] == -20.0);
    CHECK(st["max"][2] == 0.5);

    // With nothing to measure the part from, an allowance stock is refused.
    json r = cam_new(json{{"name", "empty"}});
    const std::string doc3 = r["doc_id"];
    cam_apply_ops(doc3, -1, json::array({json{{"op", "add_setup"},
        {"setup", {{"id", "su1"}, {"stock", {{"type", "box"}, {"min", {0, 0, 0}}, {"max", {10, 10, 10}}}}}}}}));
    CHECK(error_code_of([&] {
        cam_library_apply(json{{"doc_id", doc3}, {"kind", "stock"}, {"id", "router_allowance"}});
    }) == "invalid_op");
}

// cam_auto_operation: every operation type the engine knows gets a setup, a cutter and
// geometry it can generate from (contracts/cam.md §17). Extraction is faked here.
#include <doctest/doctest.h>

#include <functional>
#include <set>
#include <string>

#include "cam/auto_op.h"
#include "cam/session.h"

using namespace chudware::cam;
using nlohmann::json;

namespace {

json square(double x0, double y0, double x1, double y1) {
    return json::array({{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}});
}

// A 60 x 40 x 20 block (top at Z0) with a pocket, holes, a leaning wall, and, for turning
// and rotary types, the matching round part.
json fake_part(const json& p) {
    const std::string kind = p.at("kind");
    json out{{"bbox", {{"min", {-30, -20, -20}}, {"max", {30, 20, 0}}}}};
    if (kind == "stock") {
        out["stock"] = {{"box", out["bbox"]},
                        {"cylinder", {{"base", {0, 0, -20}}, {"radius", 10}, {"height", 20}}}};
    } else if (kind == "mesh") {
        // a block narrowing toward the top, so every 3D operation has walls and stock to cut
        out["mesh"] = {{"verts", {-30, -20, -20, 30, -20, -20, 30, 20, -20, -30, 20, -20,
                                  -20, -10, 0, 20, -10, 0, 20, 10, 0, -20, 10, 0}},
                       {"tris", {0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4,
                                 1, 2, 6, 1, 6, 5, 2, 3, 7, 2, 7, 6, 3, 0, 4, 3, 4, 7}}};
    } else if (kind == "section") {
        out["regions"] = json::array({{{"outer", square(-30, -20, 30, 20)},
                                       {"holes", json::array({square(-5, -5, 5, 5)})}}});
    } else if (kind == "pockets") {
        out["pockets"] = json::array({{{"outer", square(-20, -6, 20, 6)}, {"holes", json::array()}, {"z", -4.0}}});
    } else if (kind == "holes") {
        out["holes"] = json::array({
            {{"x", 20}, {"y", 10}, {"z", 0}, {"dia", 5}, {"depth", 20}, {"top_accessible", true}},
            {{"x", -20}, {"y", 10}, {"z", 0}, {"dia", 20}, {"depth", 8}, {"top_accessible", true}},
            {{"x", 0}, {"y", 0}, {"z", -20}, {"dia", 4}, {"depth", 5}, {"top_accessible", false}}});
    } else if (kind == "profile") {
        out["profile"] = json::array({{0, 0}, {0, 10}, {-8, 10}, {-8, 7}, {-12, 7}, {-12, 10}, {-20, 10}});
        out["bore_profile"] = json::array({{0, 3}, {-15, 3}, {-15, 0}});
    } else if (kind == "walls") {
        out["rails"] = json::array({{{"bottom", {{30, -20, -20}, {30, 20, -20}}},
                                     {"top", {{27, -20, 0}, {27, 20, 0}}}}});
    } else if (kind == "wrap") {
        out["radius"] = 15.0;
        out["depth"] = 2.0;
        out["contours"] = json::array({square(-5, -4, 5, 4)});
    }
    return out;
}

std::string error_code(const std::function<void()>& fn) {
    try { fn(); } catch (const OpError& e) { return e.code; }
    return "";
}

}  // namespace

TEST_CASE("auto operation: every operation type generates on a fresh job") {
    const json types = cam_op_types()["op_types"];
    REQUIRE(types.size() > 25);
    for (const json& t : types) {
        const std::string type = t["id"];
        CAPTURE(type);
        const std::string doc = cam_new(json{{"name", type}})["doc_id"];
        const json r = cam_auto_operation({{"doc_id", doc}, {"type", type}}, fake_part);
        CHECK(r["setup_created"] == true);
        REQUIRE(!r["op_ids"].empty());
        const json gen = cam_generate(doc, json::object());
        json errors = json::array();
        for (const json& w : gen["warnings"]) if (w.contains("error")) errors.push_back(w);
        CHECK_MESSAGE(errors.empty(), type << ": " << errors.dump());
        CHECK(gen["toolpaths"].size() == r["op_ids"].size());
        // The whole call is one undo step.
        cam_undo(doc);
        CHECK(cam_tree(doc)["tree"]["setups"].empty());
        CHECK(cam_tree(doc)["tree"]["tools"].empty());
        cam_close(doc);
    }
}

TEST_CASE("auto operation: v-carving takes a V-bit and the pockets") {
    const std::string doc = cam_new(json{{"name", "carve"}})["doc_id"];
    const json r = cam_auto_operation({{"doc_id", doc}, {"type", "engrave"}, {"vcarve", true}}, fake_part);
    const json op = r["tree"]["setups"][0]["operations"][0];
    CHECK(op["detail"]["extra"]["vcarve"] == 1);
    CHECK(r["tree"]["tools"][0]["type"] == "vbit");
    const json gen = cam_generate(doc, json::object());
    CHECK(gen["toolpaths"].size() == 1);
    cam_close(doc);
}

TEST_CASE("auto operation: a setup and cutter that fit are reused") {
    const std::string doc = cam_new(json{{"name", "mix"}})["doc_id"];
    cam_auto_operation({{"doc_id", doc}, {"type", "face"}}, fake_part);
    json r = cam_auto_operation({{"doc_id", doc}, {"type", "contour2d"}}, fake_part);
    CHECK(r["setup_created"] == false);
    CHECK(r["tree"]["setups"].size() == 1);
    CHECK(r["tree"]["tools"].size() == 1);
    CHECK(r["tree"]["setups"][0]["operations"][1]["detail"]["comp_side"] == "outside");
    const std::string mill = r["setup_id"];
    // Turning cannot run on the mill that is selected: it gets a lathe setup and says so.
    r = cam_auto_operation({{"doc_id", doc}, {"type", "turn_rough"}, {"setup_id", mill}}, fake_part);
    CHECK(r["setup_created"] == true);
    CHECK(r["tree"]["setups"][1]["machine"] == "lathe");
    CHECK(r["tree"]["setups"][1]["stock"]["type"] == "cylinder");
    CHECK(r["tree"]["post"] == "grbl");   // the milled setup keeps its post
    CHECK(r["notes"].dump().find("linuxcnc_lathe") != std::string::npos);
    // Later turning reuses it, even with the mill still selected.
    r = cam_auto_operation({{"doc_id", doc}, {"type", "turn_finish"}, {"setup_id", mill}}, fake_part);
    CHECK(r["setup_created"] == false);
    CHECK(r["tree"]["setups"][1]["operations"].size() == 2);
    cam_close(doc);
}

TEST_CASE("auto operation: roughing starts at the stock top unless a Face operation is there") {
    const std::string doc = cam_new(json{{"name", "tall"}})["doc_id"];
    // 5 mm of stock over the part, whose top is Z0.
    const json stock{{"type", "box_offset"}, {"off_ztop", 5.0}, {"min", {-30, -20, -20}}, {"max", {30, 20, 5}}};
    cam_apply_ops(doc, -1, json::array({{{"op", "add_setup"},
                                        {"setup", {{"id", "s1"}, {"machine", {{"kind", "mill3"}}}, {"stock", stock}}}}}));
    auto heights = [&](const char* type) {
        const json r = cam_auto_operation({{"doc_id", doc}, {"type", type}, {"setup_id", "s1"}}, fake_part);
        return r["tree"]["setups"][0]["operations"].back()["detail"]["heights"];
    };
    const json rough = heights("adaptive_clear3d");
    CHECK(rough["top"].get<double>() == doctest::Approx(5.0));
    CHECK(rough["retract"].get<double>() == doctest::Approx(10.0));   // clear of the stock
    CHECK(heights("face")["top"].get<double>() == doctest::Approx(5.0));
    CHECK(heights("pocket3d")["top"].get<double>() == doctest::Approx(0.0));
    cam_close(doc);
}

TEST_CASE("auto operation: holes are grouped by size and wide ones are bored") {
    const std::string doc = cam_new(json{{"name", "holes"}})["doc_id"];
    const json r = cam_auto_operation({{"doc_id", doc}, {"type", "drill"}}, fake_part);
    const json ops = r["tree"]["setups"][0]["operations"];
    REQUIRE(ops.size() == 2);
    CHECK(ops[0]["type"] == "drill");
    CHECK(ops[1]["type"] == "bore2d");
    CHECK(r["notes"].dump().find("skipped 1 hole") != std::string::npos);
    cam_close(doc);
}

TEST_CASE("auto operation: a part without the geometry leaves the job alone") {
    const std::string doc = cam_new(json{{"name", "none"}})["doc_id"];
    const long before = cam_tree(doc)["revision"];
    auto bare = [](const json& p) {
        json out{{"bbox", {{"min", {0, 0, 0}}, {"max", {10, 10, 10}}}}};
        if (p.at("kind") == "stock")
            out["stock"] = {{"cylinder", {{"base", {5, 5, 0}}, {"radius", 5}, {"height", 10}}}};
        return out;
    };
    for (const char* type : {"drill", "pocket2d", "swarf", "rotary_wrap", "turn_rough", "contour2d"})
        CHECK(error_code([&] { cam_auto_operation({{"doc_id", doc}, {"type", type}}, bare); }) == "no_geometry");
    CHECK(error_code([&] { cam_auto_operation({{"doc_id", doc}, {"type", "face"}, {"setup_id", "x"}}, bare); }) ==
          "unknown_setup");
    CHECK(cam_tree(doc)["revision"] == before);
    CHECK(cam_tree(doc)["tree"]["setups"].empty());
    cam_close(doc);
}

TEST_CASE("cam_tree carries each operation's parameters and redo is a new revision") {
    const std::string doc = cam_new(json{{"name", "detail"}})["doc_id"];
    json r = cam_auto_operation({{"doc_id", doc}, {"type", "parallel3d"},
                                 {"operation", {{"stepover", 0.7}, {"feed", 900}}}}, fake_part);
    const json detail = r["tree"]["setups"][0]["operations"][0]["detail"];
    CHECK(detail["stepover"] == doctest::Approx(0.7));
    CHECK(detail["feed"] == doctest::Approx(900));
    CHECK(detail["heights"]["bottom"] == doctest::Approx(-20));
    CHECK(detail["geometry"]["mesh"] == 12);   // counted, not copied
    const long undone = cam_undo(doc)["revision"];
    CHECK(cam_redo(doc)["revision"].get<long>() > undone);
    cam_close(doc);
}

TEST_CASE("cam_auto_operation puts a library template on the part's geometry") {
    const std::string doc = cam_new(json{{"name", "tpl"}})["doc_id"];
    json r = cam_auto_operation({{"doc_id", doc}, {"template", "adaptive_rough_6"}}, fake_part);
    REQUIRE(r["op_ids"].size() == 1);
    const json op = r["tree"]["setups"][0]["operations"][0]["detail"];
    CHECK(op["type"] == "adaptive2d");
    CHECK(op["stepover"] == doctest::Approx(0.6));
    CHECK(op["feed"].get<double>() > 0);                    // the template's own cutting data
    CHECK(op["heights"]["bottom"] == doctest::Approx(-4));  // this part's pocket floor
    CHECK(cam_generate(doc, json::object())["warnings"].empty());

    // Each hole size gets its own drill; the 20 mm bore is no drilling job.
    r = cam_auto_operation({{"doc_id", doc}, {"template", "peck_drill"}}, fake_part);
    CHECK(r["op_ids"].size() == 1);
    CHECK(r["notes"].dump().find("does not fit") != std::string::npos);

    // A refused template leaves the job as it was.
    const json before = cam_job_json(doc);
    CHECK(error_code([&] { cam_auto_operation({{"doc_id", doc}, {"template", "rigid_tap"}}, fake_part); }) ==
          "invalid_params");
    CHECK(cam_job_json(doc) == before);
    cam_close(doc);
}

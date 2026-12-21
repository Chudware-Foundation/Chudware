#include "document_test_helpers.h"
#include <doctest/doctest.h>
#include "doc/assembly.h"
#include "doc/document.h"
#include "doc/picks.h"
#include "doc/selectors.h"
#include "doc/validate.h"
#include "doc/session.h"

#include <BRep_Builder.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepTools.hxx>
#include <BRepBuilderAPI_MakePolygon.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <TopoDS_Shell.hxx>
#include <TopoDS_Solid.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepGProp.hxx>
#include <GProp_GProps.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Shape.hxx>
#include <gp_Pnt.hxx>
#include <TopAbs_ShapeEnum.hxx>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace document_test;

// WASHER via the DOCUMENT OP PATH (resolve_profile_faces), the path the GUI + MCP use —
// distinct from test_profile_extrude's low-level faces_from_solved_sketch coverage. Two
// concentric circles + extrude must yield an ANNULAR prism, both for an untargeted profile
// (whole-sketch material faces) and for the default TARGETED selector the guide emits
// ({"centroid":[0,0],"hint_index":0}). Regression for "washer extrudes as a solid disc"
// through the op path (all_region_faces + centroid pick).
TEST_CASE("op-path: two concentric circles extrude to an annular washer (untargeted + targeted)") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const double R = 10.0, r = 4.0, D = 5.0;
    const double expected = PI * (R * R - r * r) * D;   // annular ring
    const double full_disc = PI * R * R * D;

    auto build = [&](const json& profile) -> double {
        json nr = doc_new("part", "OpWasher");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "WS"},
                 {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.top"}}}}}},
            json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
                 {"entity", {{"type", "circle"}, {"center", json::array({0, 0})}, {"radius", R}}}},
            json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
                 {"entity", {{"type", "circle"}, {"center", json::array({0, 0})}, {"radius", r}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "WB"},
                 {"params", {{"mode", "boss"}, {"end", "blind"}, {"depth", dimv(D)}}},
                 {"refs", {{"profile", profile}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        for (const auto& fst : resp["rebuild"]["feature_status"])
            CHECK_MESSAGE(fst.value("ok", false), "feature " << fst.value("id", std::string())
                          << " failed: " << fst.value("error", json(nullptr)).dump());
        return resp.value("volume", 0.0);
    };

    // Untargeted: bare region selector (whole-sketch material faces).
    {
        json profile = json::array({json{{"kind", "region"}, {"sketch", "$0"}}});
        double vol = build(profile);
        MESSAGE("untargeted washer vol=" << vol << " (expected " << expected << ")");
        CHECK(vol == doctest::Approx(expected).epsilon(0.02));
        CHECK(vol < full_disc * 0.99);
    }
    // Targeted with the guide's default seed centroid[0,0]/hint_index 0 -> must pick the
    // material washer (larger area), NOT the void inner disc and NOT a solid outer disc.
    {
        json profile = json::array({json{{"kind", "region"}, {"sketch", "$0"},
                                         {"centroid", json::array({0, 0})}, {"hint_index", 0}}});
        double vol = build(profile);
        MESSAGE("targeted washer vol=" << vol << " (expected " << expected << ")");
        CHECK(vol == doctest::Approx(expected).epsilon(0.02));
        CHECK(vol < full_disc * 0.99);
    }
}

TEST_CASE("loft preserves the selected cross section, including inner contours") {
    using namespace chudware::doc;
    const std::string doc = doc_new("part", "LoftSections").at("doc_id");
    auto add = [&](const std::string& type, const json& params, const json& refs) {
        return doc_apply_ops(doc, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", type}, {"name", type},
                {"params", params}, {"refs", refs}}}}
        }), false);
    };
    auto sketch = [&](double z, const json& entities) {
        const auto made = add("sketch", {{"offset", z}, {"entities", entities},
                              {"constraints", json::array()}}, {{"plane", "plane.top"}});
        REQUIRE_MESSAGE(made.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                        made.at("rebuild").dump());
        return json{{"kind", "region"}, {"sketch", made.at("id_map").at("$0")}};
    };
    const json ring = json::array({circle("e1", 0, 0, 10), circle("e2", 0, 0, 4)});
    const json pair = json::array({circle("e1", -8, 0, 2), circle("e2", 8, 0, 3)});
    json sections;
    double expected = 0;
    bool ruled = false;
    std::string mode = "boss", error;

    SUBCASE("three ruled washer sections") {
        ruled = true;
        sections = {sketch(0, ring), sketch(15, ring), sketch(40, ring)};
        expected = 40 * 84 * PI;
    }
    SUBCASE("cut leaves the center plug") {
        add("cylinder", {{"radius", 16}, {"height", 40}, {"at", {0, 0, 20}}}, json::object());
        mode = "cut";
        sections = {sketch(5, ring), sketch(45, ring)};
        expected = (40 * 256 - 35 * 84) * PI;
    }
    SUBCASE("holes drawn in reverse order") {
        const json a = circle("e1", 0, 0, 10);
        sections = {sketch(0, {a, circle("e2", -4, 0, 2), circle("e3", 4, 0, 2)}),
                    sketch(40, {a, circle("e2", 4, 0, 2), circle("e3", -4, 0, 2)})};
        expected = 40 * 92 * PI;
    }
    // Agent-built propeller blades (web demo, 2026-12-17) lofted one-loop airfoil
    // sections with the guide's {"centroid":[0,0],"hint_index":0} pick. The loft
    // once ignored the centroid; the files must keep rebuilding.
    SUBCASE("one-loop sections away from the template centroid") {
        for (double z : {0.0, 20.0, 40.0}) {
            json s = sketch(z, json::array({circle("e1", 30, 30, 2)}));
            s["centroid"] = {0, 0};
            s["hint_index"] = 0;
            sections.push_back(s);
        }
        expected = 40 * 4 * PI;
    }
    SUBCASE("a far pick in a sketch with several regions still fails") {
        sections = {sketch(0, pair), sketch(40, pair)};
        for (auto& s : sections) {
            s["centroid"] = {0, 30};
            s["hint_index"] = 0;
        }
        error = "outside the region nearest";
    }
    SUBCASE("second region of each sketch") {
        sections = {sketch(0, pair), sketch(40, pair)};
        for (auto& s : sections) s["index"] = 1;
        expected = 40 * 9 * PI;
    }
    SUBCASE("whole sketch with multiple regions") {
        sections = {sketch(0, pair), sketch(40, pair)};
        error = "one closed region";
    }
    SUBCASE("missing inner profile") {
        sections = {sketch(0, ring), sketch(40, json::array({ring[0]}))};
        error = "same number of holes";
    }
    SUBCASE("ambiguous hole alignment") {
        const json a = circle("e1", 0, 0, 10);
        sections = {sketch(0, {a, circle("e2", -4, 0, 2), circle("e3", 4, 0, 2)}),
                    sketch(40, {a, circle("e2", 0, 4, 2), circle("e3", 0, -4, 2)})};
        error = "ambiguous hole alignment";
    }
    SUBCASE("a planar face of the first body") {
        add("cylinder", {{"radius", 10}, {"height", 2}, {"at", {0, 0, 1}}}, json::object());
        const json face = doc_query(doc, {{"of", "face"}, {"side", "top"}}).at("matches").at(0);
        add("cylinder", {{"radius", 2}, {"height", 2}, {"merge", false},
                         {"at", {40, 0, 1}}}, json::object());
        sections = {face, sketch(42, json::array({ring[0]}))};
        expected = (42 * 100 + 2 * 4) * PI;
    }
    SUBCASE("a drilled face retains its original owner and its new hole") {
        add("cylinder", {{"radius", 10}, {"height", 2}, {"at", {0, 0, 1}}}, json::object());
        add("cylinder", {{"radius", 4}, {"height", 4}, {"mode", "cut"},
                         {"at", {0, 0, 1}}}, json::object());
        const json face = doc_query(doc, {{"of", "face"}, {"side", "top"}}).at("matches").at(0);
        sections = {face, sketch(42, ring)};
        expected = 42 * 84 * PI;
    }
    SUBCASE("an ambiguous face query") {
        add("cylinder", {{"radius", 10}, {"height", 2}}, json::object());
        sections = {json{{"of", "face"}}, sketch(42, ring)};
        error = "one planar face";
    }
    const auto result = add("loft", {{"mode", mode}, {"ruled", ruled}}, {{"sections", sections}});
    const auto& status = result.at("rebuild").at("feature_status").back();
    if (error.empty()) {
        REQUIRE_MESSAGE(status.at("ok").get<bool>(), status.dump());
        CHECK(doc_eval_mass(doc, 0).at("volume_mm3").get<double>() ==
              doctest::Approx(expected).epsilon(1e-6));
        const json check = doc_eval_check(doc, 0);
        for (const auto& issue : check.at("issues")) {
            CHECK(issue.at("severity") != "error");
            CHECK(issue.at("kind") != "free_edges");
        }
    } else {
        CHECK_FALSE(status.at("ok").get<bool>());
        CHECK_MESSAGE(status.at("error").dump().find(error) != std::string::npos, status.dump());
    }
    doc_close(doc);
}

// The demo propellers: one-loop sections off the origin, picked with the guide's
// template centroid, lofted and patterned. Saved, reopened and force-rebuilt, every
// feature must build again with the same volume.
TEST_CASE("a lofted, patterned part rebuilds after save and reopen") {
    using namespace chudware::doc;
    const std::string doc = doc_new("part", "LoftReload").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (doc + "-loft.step+");
    std::string reopened;
    struct Cleanup {
        std::filesystem::path path;
        std::string& reopened;
        ~Cleanup() {
            try { if (!reopened.empty()) doc_close(reopened); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{path, reopened};
    auto add = [&](const json& feature) {
        const auto made = doc_apply_ops(doc, -1, json::array({
            {{"op", "add_feature"}, {"feature", feature}}}), false);
        const auto& status = made.at("rebuild").at("feature_status").back();
        REQUIRE_MESSAGE(status.at("ok").get<bool>(), status.dump());
        return made.at("id_map").at("$0").get<std::string>();
    };
    json sections = json::array();
    for (double x : {5.0, 25.0, 45.0}) {
        const std::string id = add({{"type", "sketch"}, {"name", "Section"},
            {"params", {{"offset", x}, {"constraints", json::array()},
                        {"entities", json::array({circle("e1", 3, -6, 1.5)})}}},
            {"refs", {{"plane", "plane.right"}}}});
        sections.push_back({{"kind", "region"}, {"sketch", id},
                            {"centroid", {0, 0}}, {"hint_index", 0}});
    }
    const std::string blade = add({{"type", "loft"}, {"name", "Blade"},
                                   {"params", {{"mode", "boss"}}},
                                   {"refs", {{"sections", sections}}}});
    add({{"type", "circular_pattern"}, {"name", "Blades"},
         {"params", {{"angle", 360}, {"count", 3}, {"equal_spacing", true}}},
         {"refs", {{"axis", {{"kind", "datum"}, {"feature", "axis.z"}}},
                   {"features", json::array({blade})}}}});
    const double volume = doc_eval_mass(doc, 0).at("volume_mm3").get<double>();
    CHECK(volume > 40 * 2.25 * PI * (1 - 1e-6));
    doc_save(doc, path.string());
    REQUIRE(doc_close(doc));

    reopened = doc_open(path.string()).at("doc_id").get<std::string>();
    const json rebuilt = doc_rebuild(reopened);
    const json& statuses = rebuilt.contains("rebuild") ? rebuilt.at("rebuild").at("feature_status")
                                                       : rebuilt.at("feature_status");
    for (const auto& status : statuses)
        CHECK_MESSAGE(status.at("ok").get<bool>(), status.dump());
    CHECK(doc_eval_mass(reopened, 0).at("volume_mm3").get<double>() ==
          doctest::Approx(volume).epsilon(1e-9));
}

// A THIN-walled tube: its bore disc has a LARGER area than its wall, so "larger area" picked
// the bore. Both the default centre pick and a pick on the wall must take the wall (HERC
// BOM01a upper arm swept a 19 x 1.6 mm tube profile into a solid rod, 2026-11-15).
TEST_CASE("op-path: a thin tube profile picked at its centre or on its wall is the wall") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const double R = 9.5, r = 7.9, D = 5.0;
    const double wall = PI * (R * R - r * r) * D;
    auto build = [&](double cu) -> double {
        json nr = doc_new("part", "OpTube");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "TS"},
                 {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.top"}}}}}},
            json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
                 {"entity", {{"type", "circle"}, {"center", json::array({40, 0})}, {"radius", R}}}},
            json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
                 {"entity", {{"type", "circle"}, {"center", json::array({40, 0})}, {"radius", r}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "TB"},
                 {"params", {{"mode", "boss"}, {"end", "blind"}, {"depth", dimv(D)}}},
                 {"refs", {{"profile", json::array({json{{"kind", "region"}, {"sketch", "$0"},
                     {"centroid", json::array({cu, 0})}, {"hint_index", 0}}})}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        return resp.value("volume", 0.0);
    };
    CHECK(build(40.0) == doctest::Approx(wall).epsilon(0.02));   // the shared centre
    CHECK(build(48.7) == doctest::Approx(wall).epsilon(0.02));   // a point on the wall
}

// Reverse direction (params.flip): extrude along -plane.normal so the solid sits on the
// opposite side of the sketch plane. Regression for the GUI "Reverse direction does nothing"
// report — engine must actually flip, not just toggle a checkbox.
TEST_CASE("op-path: extrude flip puts solid on the opposite side of the sketch plane") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_bbox;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const double R = 8.0, D = 20.0;

    auto z_span = [&](bool flip) -> std::pair<double, double> {
        json nr = doc_new("part", flip ? "FlipY" : "FlipN");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Sk"},
                 {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.top"}}}}}},
            json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
                 {"entity", {{"type", "circle"}, {"center", json::array({0, 0})}, {"radius", R}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Ex"},
                 {"params", {{"mode", "boss"}, {"end", "blind"}, {"depth", dimv(D)},
                             {"flip", flip}}},
                 {"refs", {{"profile", json::array({json{{"kind", "region"}, {"sketch", "$0"}}})}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        for (const auto& fst : resp["rebuild"]["feature_status"])
            CHECK_MESSAGE(fst.value("ok", false), "feature " << fst.value("id", std::string())
                          << " failed: " << fst.value("error", json(nullptr)).dump());
        json bb = doc_bbox(id);
        REQUIRE(bb.contains("min"));
        REQUIRE(bb.contains("max"));
        return {bb["min"][2].get<double>(), bb["max"][2].get<double>()};
    };

    auto [z0, z1] = z_span(false);
    auto [zf0, zf1] = z_span(true);
    MESSAGE("no-flip Z=[" << z0 << "," << z1 << "] flip Z=[" << zf0 << "," << zf1 << "]");
    // plane.top is Z=0; no-flip grows +Z, flip grows -Z.
    CHECK(z1 > 0.5 * D);
    CHECK(z0 > -1.0);                 // sketch face near 0, solid mostly positive
    CHECK(zf0 < -0.5 * D);
    CHECK(zf1 < 1.0);                 // solid mostly negative
    CHECK(z1 - z0 == doctest::Approx(D).epsilon(0.05));
    CHECK(zf1 - zf0 == doctest::Approx(D).epsilon(0.05));
}

// Wave 3 Evaluate: blank PART docs default to Aluminium 6061-T6. The key MUST be the sim/GUI
// key `alu_6061` (engine/sim/materials.json + kPhysicalMaterials) — the same key the FeatureManager
// "set material" writes and that FEA/mass/appearance resolve. Assemblies stay material-free.
TEST_CASE("blank part defaults material key to alu_6061 (6061-T6 aluminum)") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_tree;
    json nr = doc_new("part", "DefaultMat");
    const std::string id = nr.at("doc_id").get<std::string>();
    json tree = doc_tree(id);
    REQUIRE(tree.contains("tree"));
    const json& mat = tree["tree"]["material"];
    REQUIRE(mat.is_object());
    REQUIRE(mat.contains("key"));
    CHECK(mat["key"].get<std::string>() == "alu_6061");

    // Density path: a 10×10×10 mm cube at 2.70 g/cm³ → mass = 2.70 g.
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_eval_mass;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    json ops = json::array({
        json{{"op", "add_feature"},
             {"feature",
              {{"type", "box"},
               {"name", "Cube"},
               {"params",
                {{"length", dimv(10)}, {"width", dimv(10)}, {"height", dimv(10)}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    for (const auto& fst : resp["rebuild"]["feature_status"])
        CHECK_MESSAGE(fst.value("ok", false),
                      "feature " << fst.value("id", std::string())
                                << " failed: " << fst.value("error", json(nullptr)).dump());
    const double density = 2.70;  // g/cm³ — Aluminium 6061-T6
    json m = doc_eval_mass(id, 0, density);
    CHECK(m.value("volume_mm3", 0.0) == doctest::Approx(1000.0).epsilon(1e-6));
    // mass_g = volume_mm3 * density_g_cm3 * 1e-3  → 1000 * 2.70 * 1e-3 = 2.70
    CHECK(m.value("mass_g", 0.0) == doctest::Approx(2.70).epsilon(1e-6));
}

// Wave 3 Evaluate: section props accept an arbitrary {origin,normal} plane
// (not only named datums), returning area_mm2 > 0 and finite Ixx/Iyy.
TEST_CASE("eval_section_props accepts origin+normal plane on a box") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_eval_section_props;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    json nr = doc_new("part", "SectionPlane");
    const std::string id = nr.at("doc_id").get<std::string>();
    // 40×30×20 box centred at origin → mid-plane cut z=0 is a 40×30 rectangle.
    json ops = json::array({
        json{{"op", "add_feature"},
             {"feature",
              {{"type", "box"},
               {"name", "Blk"},
               {"params",
                {{"length", dimv(40)},
                 {"width", dimv(30)},
                 {"height", dimv(20)}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    for (const auto& fst : resp["rebuild"]["feature_status"])
        CHECK_MESSAGE(fst.value("ok", false),
                      "feature " << fst.value("id", std::string())
                                << " failed: " << fst.value("error", json(nullptr)).dump());

    const json plane = {{"origin", json::array({0.0, 0.0, 0.0})},
                        {"normal", json::array({0.0, 0.0, 1.0})}};
    json sp = doc_eval_section_props(id, plane);
    REQUIRE(sp.contains("area_mm2"));
    REQUIRE(sp.contains("Ixx"));
    REQUIRE(sp.contains("Iyy"));
    const double area = sp["area_mm2"].get<double>();
    const double Ixx = sp["Ixx"].get<double>();
    const double Iyy = sp["Iyy"].get<double>();
    MESSAGE("section area=" << area << " Ixx=" << Ixx << " Iyy=" << Iyy);
    CHECK(area > 0.0);
    CHECK(area == doctest::Approx(40.0 * 30.0).epsilon(0.02));
    CHECK(std::isfinite(Ixx));
    CHECK(std::isfinite(Iyy));
    CHECK(Ixx > 0.0);
    CHECK(Iyy > 0.0);
}

TEST_CASE("eval_section_props includes a first-body-only intersection and distinguishes no intersection") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "SectionFirstBody").at("doc_id");
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 40.0}, {"width", 30.0}, {"height", 20.0},
                        {"centered", true}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Cylinder"},
            {"params", {{"radius", 8.0}, {"height", 30.0}, {"mode", "new"},
                        {"centered", true}, {"at", {70.0, 0.0, 0.0}}}}}}}
    }), false);
    for (const auto& status : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    const json section = doc_eval_section_props(id, "plane.right");
    CHECK(section.at("area_mm2").get<double>() == doctest::Approx(600.0));
    for (int axis = 0; axis < 3; ++axis)
        CHECK(section.at("centroid")[axis].get<double>() == doctest::Approx(0.0).epsilon(1e-8));
    CHECK(section.at("Ixx").get<double>() == doctest::Approx(20000.0));
    CHECK(section.at("Iyy").get<double>() == doctest::Approx(45000.0));
    CHECK(section.at("Ixy").get<double>() == doctest::Approx(0.0).epsilon(1e-8));

    const json empty = doc_eval_section_props(id,
        {{"origin", {100.0, 0.0, 0.0}}, {"normal", {1.0, 0.0, 0.0}}});
    for (const char* key : {"area_mm2", "Ixx", "Iyy", "Ixy"})
        CHECK(empty.at(key).get<double>() == 0.0);
    for (int axis = 0; axis < 3; ++axis)
        CHECK(empty.at("centroid")[axis].get<double>() == 0.0);
    CHECK(doc_close(id));
}

TEST_CASE("eval_section_props aggregates disjoint areas centroid and signed centroidal inertia") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "SectionDisjoint").at("doc_id");
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "A"},
            {"params", {{"length", 4.0}, {"width", 6.0}, {"height", 10.0},
                        {"centered", true}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "B"},
            {"params", {{"length", 8.0}, {"width", 3.0}, {"height", 10.0},
                        {"centered", true}, {"mode", "new"}, {"at", {20.0, 12.0, 0.0}}}}}}}
    }), false);
    for (const auto& status : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    const json section = doc_eval_section_props(id, "plane.top");
    CHECK(section.at("area_mm2").get<double>() == doctest::Approx(48.0));
    CHECK(section.at("centroid")[0].get<double>() == doctest::Approx(10.0));
    CHECK(section.at("centroid")[1].get<double>() == doctest::Approx(6.0));
    CHECK(section.at("centroid")[2].get<double>() == doctest::Approx(0.0).epsilon(1e-8));
    CHECK(section.at("Ixx").get<double>() == doctest::Approx(1818.0));
    CHECK(section.at("Iyy").get<double>() == doctest::Approx(4960.0));
    CHECK(section.at("Ixy").get<double>() == doctest::Approx(-2880.0));
    CHECK(doc_close(id));
}

TEST_CASE("eval_section_props preserves annular holes and an independent island inside the bore") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "SectionAnnulus").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + ".brep");
    BRepAlgoAPI_Cut tube(BRepPrimAPI_MakeCylinder(10.0, 5.0).Shape(),
                        BRepPrimAPI_MakeCylinder(4.0, 5.0).Shape());
    REQUIRE(tube.IsDone());
    REQUIRE(BRepTools::Write(tube.Shape(), path.string().c_str()));
    const json imported = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "import"}, {"name", "Tube"},
            {"params", {{"source_path", path.string()}, {"format", "brep"}}}}}}
    }), false);
    for (const auto& status : imported.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    const json top_plane = {{"origin", {0.0, 0.0, 2.5}}, {"normal", {0.0, 0.0, 1.0}}};
    const json annulus = doc_eval_section_props(id, top_plane);
    CHECK(annulus.at("area_mm2").get<double>() == doctest::Approx(84.0 * PI));
    CHECK(annulus.at("Ixx").get<double>() == doctest::Approx(2436.0 * PI));
    CHECK(annulus.at("Iyy").get<double>() == doctest::Approx(2436.0 * PI));
    CHECK(annulus.at("Ixy").get<double>() == doctest::Approx(0.0).epsilon(1e-7));
    const json lengthwise = doc_eval_section_props(id, "plane.right");
    CHECK(lengthwise.at("area_mm2").get<double>() == doctest::Approx(60.0));
    CHECK(lengthwise.at("centroid")[1].get<double>() == doctest::Approx(0.0).epsilon(1e-8));
    CHECK(lengthwise.at("centroid")[2].get<double>() == doctest::Approx(2.5));
    CHECK(lengthwise.at("Ixx").get<double>() == doctest::Approx(125.0));
    CHECK(lengthwise.at("Iyy").get<double>() == doctest::Approx(3120.0));

    const json added = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Island"},
            {"params", {{"radius", 2.0}, {"height", 5.0}, {"mode", "new"},
                        {"centered", true}, {"at", {0.0, 0.0, 2.5}}}}}}}
    }), false);
    for (const auto& status : added.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    const json island = doc_eval_section_props(id, top_plane);
    CHECK(island.at("area_mm2").get<double>() == doctest::Approx(88.0 * PI));
    CHECK(island.at("Ixx").get<double>() == doctest::Approx(2440.0 * PI));
    CHECK(island.at("Iyy").get<double>() == doctest::Approx(2440.0 * PI));
    CHECK(island.at("centroid")[2].get<double>() == doctest::Approx(2.5));
    CHECK(doc_close(id));
    std::filesystem::remove(path);
}

TEST_CASE("eval_section_props classifies coplanar step branches as material with a hole") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "SectionCoplanarStep").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + ".brep");
    // At z=0 the pocket floor meets the outer wall in degree-three section
    // vertices. Those extra coplanar edges are not an open material boundary.
    BRepAlgoAPI_Cut step(
        BRepPrimAPI_MakeBox(gp_Pnt(-5.0, -5.0, -5.0), 10.0, 10.0, 10.0).Shape(),
        BRepPrimAPI_MakeBox(gp_Pnt(0.0, -3.0, 0.0), 5.0, 6.0, 5.0).Shape());
    REQUIRE(step.IsDone());
    BRepAlgoAPI_Cut bored(step.Shape(),
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(-2.5, 0.0, -5.0), gp_Dir(0, 0, 1)),
                                1.0, 10.0).Shape());
    REQUIRE(bored.IsDone());
    REQUIRE(BRepCheck_Analyzer(bored.Shape()).IsValid());
    REQUIRE(BRepTools::Write(bored.Shape(), path.string().c_str()));
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "import"}, {"name", "Step"},
            {"params", {{"source_path", path.string()}, {"format", "brep"}}}}}}
    }), false);
    for (const auto& status : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    for (double z : {-1.0, 0.0, 1.0}) {
        const json section = doc_eval_section_props(id,
            {{"origin", {0.0, 0.0, z}}, {"normal", {0.0, 0.0, 1.0}}});
        CHECK(section.at("area_mm2").get<double>() ==
              doctest::Approx((z > 0.0 ? 70.0 : 100.0) - PI));
        CHECK(section.at("centroid")[2].get<double>() == doctest::Approx(z).epsilon(1e-8));
    }
    CHECK(doc_close(id));
    std::filesystem::remove(path);
}

TEST_CASE("eval_measure refuses a retired selector and names nearest live geometry") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "MeasureRetiredSid").at("doc_id");
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 4.0}, {"width", 6.0}, {"height", 10.0}}}}}}
    }), false);
    for (const auto& status : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    try {
        (void)doc_eval_measure(id, json::array({
            {{"sid", "F000000"}, {"kind", "face"}, {"centroid", {0.0, 0.0, 5.0}}}}));
        FAIL("retired SID must not silently measure a neighbouring face");
    } catch (const OpError& error) {
        CHECK(error.detail.at("candidate_basis") == "centroid_distance");
        const auto& nearest = error.detail.at("live_selectors").at(0);
        CHECK(nearest.at("centroid") == json::array({0.0, 0.0, 5.0}));
        const json measured = doc_eval_measure(id, json::array({nearest}));
        CHECK(measured.at("area").get<double>() == doctest::Approx(24.0));
    }
    CHECK(doc_close(id));
}

TEST_CASE("eval_section_props uses rotated nested assembly world geometry") {
    using namespace chudware::doc;
    const std::string part = doc_new("part", "SectionNestedSource").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / part;
    std::filesystem::create_directories(dir);
    const auto part_path = dir / "source.step+";
    const auto nested_path = dir / "nested.step+";
    const json built = doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 4.0}, {"width", 6.0}, {"height", 10.0},
                        {"centered", true}}}}}}
    }), false);
    for (const auto& status : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    doc_save(part, part_path.string());
    const std::string nested = doc_new("assembly", "SectionNested").at("doc_id");
    doc_apply_ops(nested, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true}},
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true}, {"transform", {1.0,0.0,0.0,20.0, 0.0,1.0,0.0,12.0,
                                        0.0,0.0,1.0,0.0, 0.0,0.0,0.0,1.0}}}
    }), false);
    doc_save(nested, nested_path.string());
    const std::string root = doc_new("assembly", "SectionWorld").at("doc_id");
    doc_apply_ops(root, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", nested_path.string()}}},
         {"fixed", true}, {"transform", {0.0,-1.0,0.0,100.0, 1.0,0.0,0.0,200.0,
                                        0.0,0.0,1.0,300.0, 0.0,0.0,0.0,1.0}}}
    }), false);
    const json section = doc_eval_section_props(root,
        {{"origin", {0.0, 0.0, 300.0}}, {"normal", {0.0, 0.0, 1.0}},
         {"xdir", {1.0, 0.0, 0.0}}});
    CHECK(section.at("area_mm2").get<double>() == doctest::Approx(48.0));
    CHECK(section.at("centroid")[0].get<double>() == doctest::Approx(94.0));
    CHECK(section.at("centroid")[1].get<double>() == doctest::Approx(210.0));
    CHECK(section.at("centroid")[2].get<double>() == doctest::Approx(300.0));
    CHECK(section.at("Ixx").get<double>() == doctest::Approx(4864.0));
    CHECK(section.at("Iyy").get<double>() == doctest::Approx(1872.0));
    CHECK(section.at("Ixy").get<double>() == doctest::Approx(2880.0));
    CHECK(doc_close(root));
    CHECK(doc_close(nested));
    CHECK(doc_close(part));
    std::filesystem::remove_all(dir);
}

TEST_CASE("eval_section_props names an open body the plane cuts and skips one it misses") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "SectionOpenBody").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + ".brep");
    BRepBuilderAPI_MakePolygon boundary;
    boundary.Add(gp_Pnt(30.0, -10.0, -10.0));
    boundary.Add(gp_Pnt(30.0, 10.0, -10.0));
    boundary.Add(gp_Pnt(30.0, 10.0, 10.0));
    boundary.Add(gp_Pnt(30.0, -10.0, 10.0));
    boundary.Close();
    BRepBuilderAPI_MakeFace face(boundary.Wire());
    REQUIRE(face.IsDone());
    REQUIRE(BRepTools::Write(face.Face(), path.string().c_str()));
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 4.0}, {"width", 6.0}, {"height", 10.0},
                        {"centered", true}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "import"}, {"name", "OpenSurface"},
            {"params", {{"source_path", path.string()}, {"format", "brep"}}}}}}
    }), false);
    for (const auto& status : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    // The sheet lies at x=30, so the right plane cuts only the closed block.
    CHECK(doc_eval_section_props(id, "plane.right").at("area_mm2").get<double>() ==
          doctest::Approx(60.0));
    try {
        (void)doc_eval_section_props(id, "plane.top");
        FAIL("a plane through an open body must not produce a partial area or a successful zero");
    } catch (const OpError& error) {
        CHECK(error.code == "section_failed");
        CHECK(error.detail.at("reason") == "body_not_closed_solid");
        CHECK(error.detail.at("body_id") == 2);
        CHECK(error.detail.at("free_edges").at("count") == 4);
        CHECK(error.detail.at("free_edges").at("crossing_plane") == 2);
        CHECK(error.detail.at("free_edges").at("sids").size() == 4);
    }
    CHECK(doc_close(id));
    std::filesystem::remove(path);
}

TEST_CASE("eval_section_props sections a closed shell and refuses a solid with free edges") {
    using namespace chudware::doc;
    // The coplanar-step body: z=0 holds the pocket floor and x=0 holds the pocket wall.
    BRepAlgoAPI_Cut step(
        BRepPrimAPI_MakeBox(gp_Pnt(-5.0, -5.0, -5.0), 10.0, 10.0, 10.0).Shape(),
        BRepPrimAPI_MakeBox(gp_Pnt(0.0, -3.0, 0.0), 5.0, 6.0, 5.0).Shape());
    REQUIRE(step.IsDone());
    BRepAlgoAPI_Cut bored(step.Shape(),
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(-2.5, 0.0, -5.0), gp_Dir(0, 0, 1)),
                                1.0, 10.0).Shape());
    REQUIRE(bored.IsDone());
    TopExp_Explorer shells(bored.Shape(), TopAbs_SHELL);
    REQUIRE(shells.More());
    const TopoDS_Shell closed_skin = TopoDS::Shell(shells.Current());

    // Drop the bottom face (z=-5) and keep the SOLID wrapper: free edges inside a SOLID.
    BRep_Builder builder;
    TopoDS_Shell open_skin;
    builder.MakeShell(open_skin);
    for (TopExp_Explorer f(closed_skin, TopAbs_FACE); f.More(); f.Next()) {
        GProp_GProps props;
        BRepGProp::SurfaceProperties(f.Current(), props);
        if (std::abs(props.CentreOfMass().Z() + 5.0) > 1e-9) builder.Add(open_skin, f.Current());
    }
    TopoDS_Solid open_solid;
    builder.MakeSolid(open_solid);
    builder.Add(open_solid, open_skin);

    auto import_doc = [](const std::string& name, const TopoDS_Shape& shape,
                         std::filesystem::path& path) {
        const std::string doc = doc_new("part", name).at("doc_id");
        path = std::filesystem::temp_directory_path() / (doc + ".brep");
        REQUIRE(BRepTools::Write(shape, path.string().c_str()));
        const json built = doc_apply_ops(doc, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "import"}, {"name", name},
                {"params", {{"source_path", path.string()}, {"format", "brep"}}}}}}
        }), false);
        for (const auto& status : built.at("rebuild").at("feature_status"))
            REQUIRE_MESSAGE(status.value("ok", false), status.dump());
        return doc;
    };
    const json floor_plane = {{"origin", {0.0, 0.0, 0.0}}, {"normal", {0.0, 0.0, 1.0}}};
    const json wall_plane = {{"origin", {0.0, 0.0, 0.0}}, {"normal", {1.0, 0.0, 0.0}}};

    std::filesystem::path skin_path;
    const std::string skin = import_doc("SectionClosedSkin", closed_skin, skin_path);
    CHECK(doc_eval_section_props(skin, floor_plane).at("area_mm2").get<double>() ==
          doctest::Approx(100.0 - PI));
    CHECK(doc_eval_section_props(skin, wall_plane).at("area_mm2").get<double>() ==
          doctest::Approx(100.0));
    CHECK(doc_close(skin));
    std::filesystem::remove(skin_path);

    std::filesystem::path open_path;
    const std::string open = import_doc("SectionOpenSolid", open_solid, open_path);
    for (const json& plane : {floor_plane, wall_plane}) {
        try {
            (void)doc_eval_section_props(open, plane);
            FAIL("a solid with free edges must not report a classified area");
        } catch (const OpError& error) {
            CHECK(error.code == "section_failed");
            CHECK(error.detail.at("reason") == "body_not_closed_solid");
            CHECK(error.detail.at("body_id") == 1);
            CHECK(error.detail.at("free_edges").at("count").get<int>() > 0);
        }
    }
    const json missed = doc_eval_section_props(open,
        {{"origin", {0.0, 0.0, 20.0}}, {"normal", {0.0, 0.0, 1.0}}});
    CHECK(missed.at("area_mm2").get<double>() == 0.0);
    CHECK(doc_close(open));
    std::filesystem::remove(open_path);
}


// ============================================================================
// op_add_feature TOTAL HOIST + CLOSED-VOCABULARY regression tests
// (core/doc/session_ops.cpp::op_add_feature).
//
// op_add_feature used to copy only type/name/suppressed/params/refs/folder into the
// stored feature and hoist a hand-maintained WHITELIST of options (mode, merge,
// centered, at, at_offset, offset, body, copy, positions) into params. EVERY other
// top-level key was SILENTLY DROPPED, so each newly-invented option repeated the same
// wrong-geometry-with-no-error bug once (W1's `positions`, T-1's `body`, ...). Two
// contracts replaced that whitelist:
//
//   (a) TOTAL HOIST — every NON-STRUCTURAL top-level key is hoisted into params
//       (structural = type/name/id/suppressed/params/refs/folder), with an existing
//       params entry always winning. The flat and the nested spelling are therefore
//       equivalent for every feature type, present and future.
//   (b) NO SILENT DROPS — a key outside the PRIMITIVE closed vocabulary (box|cylinder|
//       sphere|cone|torus only) and the always-wrong dialect keys (placement, boolean,
//       operation, before, after) on ANY feature type are rejected with
//       OpError("invalid_op") carrying the canonical spelling. Non-primitives keep the
//       PERMISSIVE hoist — re-tightening that into a second whitelist is exactly the
//       whack-a-mole that dropped `transform` + `translate`.
// ============================================================================

namespace {

// The document's world AABB centre — the observable that proves a placement/move
// actually happened rather than being dropped and quietly no-op'ing.
json doc_center(const std::string& doc_id) {
    return chudware::doc::doc_bbox(doc_id).at("center");
}

// Apply `ops` and return the OpError message. An EMPTY string means the batch did NOT
// throw (every rejection message below is non-empty), so callers assert on !empty().
std::string apply_err(const std::string& doc_id, const json& ops) {
    try {
        chudware::doc::doc_apply_ops(doc_id, -1, ops, false);
    } catch (const chudware::doc::OpError& e) {
        return std::string(e.what());
    }
    return std::string();
}

json feature_count_tree(const std::string& doc_id) {
    return chudware::doc::doc_tree(doc_id).at("tree").at("features");
}

}  // namespace

// (a) TOTAL HOIST, generic. `translate` was NEVER in the old whitelist, so a transform
//     written flat used to lose its motion entirely: the feature stored a bare
//     {type, body} and recorded the body at its current pose. Both spellings must now
//     produce byte-identical geometry — and it must be the MOVED geometry.
TEST_CASE("hoist: flat transform body+translate equals the params-nested spelling") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const double S = 10.0, DX = 25.0;

    // The SAME 10mm cube and the SAME +25X move, written the two ways.
    auto build = [&](const char* name, const json& xform) -> std::string {
        json nr = doc_new("part", name);
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "box"}, {"name", "Blk"},
                     {"params", {{"length", dimv(S)}, {"width", dimv(S)},
                                 {"height", dimv(S)}}}}}},
            json{{"op", "add_feature"}, {"feature", xform}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        for (const json& st : resp.at("rebuild").at("feature_status"))
            CHECK_MESSAGE(st.value("ok", false),
                          name << " feature failed: " << status_err(st));
        return id;
    };

    const std::string flat = build("HoistFlatXform",
        json{{"type", "transform"}, {"name", "Move"},
             {"body", "$0"}, {"translate", json::array({DX, 0.0, 0.0})}});
    const std::string nested = build("HoistNestedXform",
        json{{"type", "transform"}, {"name", "Move"},
             {"params", {{"body", "$0"}, {"translate", json::array({DX, 0.0, 0.0})}}}});

    const json cf = doc_center(flat), cn = doc_center(nested);
    MESSAGE("flat centre=" << cf.dump() << "  nested centre=" << cn.dump());
    // Same feature, two spellings -> identical placement.
    for (int k = 0; k < 3; ++k)
        CHECK(near_abs(cf[k].get<double>(), cn[k].get<double>(), 1e-9));
    // ...and the move REALLY happened: a dropped translate leaves the cube at the origin,
    // which would make the equality above pass for the wrong reason.
    CHECK(near_abs(cf[0].get<double>(), DX, 1e-6));
    CHECK(near_abs(cf[1].get<double>(), 0.0, 1e-6));
    CHECK(near_abs(cf[2].get<double>(), 0.0, 1e-6));
}

// (b) TOTAL HOIST, precedence. params is the CANONICAL home, so when the same key is
//     spelled both ways the params value is the one applied and the top-level duplicate
//     is discarded (never merged, never last-write-wins).
TEST_CASE("hoist: a params entry beats the same key at the feature top level") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const double S = 10.0;

    json nr = doc_new("part", "HoistPrecedence");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "Blk"},
                 {"params", {{"length", dimv(S)}, {"width", dimv(S)}, {"height", dimv(S)}}}}}},
        // `translate` spelled BOTH ways with DIFFERENT, distinguishable motions: params
        // says +40Z, the top level says +100X. The cube must rise, not slide.
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "transform"}, {"name", "Move"},
                 {"translate", json::array({100.0, 0.0, 0.0})},
                 {"params", {{"body", "$0"},
                             {"translate", json::array({0.0, 0.0, 40.0})}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    for (const json& st : resp.at("rebuild").at("feature_status"))
        CHECK_MESSAGE(st.value("ok", false), "feature failed: " << status_err(st));

    // The stored feature keeps the params value verbatim — the top-level one is dropped.
    const json& feats = resp.at("tree").at("features");
    REQUIRE(feats.size() == 2);
    CHECK(feats[1].at("params").at("translate") == json::array({0.0, 0.0, 40.0}));

    const json c = doc_center(id);
    MESSAGE("precedence centre=" << c.dump() << " (params +40Z must win over top-level +100X)");
    CHECK(near_abs(c[0].get<double>(), 0.0, 1e-6));   // the top-level 100 was NOT applied
    CHECK(near_abs(c[1].get<double>(), 0.0, 1e-6));
    CHECK(near_abs(c[2].get<double>(), 40.0, 1e-6));  // the params 40 WAS applied
}

// (c) A PRIMITIVE has a small CLOSED vocabulary, so an unrecognised key is a typo and is
//     rejected outright — with the offender NAMED and the whole accept-list quoted, so
//     the model can fix it in one turn instead of shipping silently-wrong geometry.
TEST_CASE("primitive vocabulary: an unknown key on a cylinder is rejected, never ignored") {
    using chudware::doc::doc_new;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    json nr = doc_new("part", "PrimUnknownKey");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "cylinder"}, {"name", "Boss"},
                 {"params", {{"radius", dimv(5)}, {"height", dimv(10)}}},
                 {"zzz_typo", json::array({1, 2, 3})}}}},
    });
    const std::string msg = apply_err(id, ops);
    MESSAGE("primitive unknown key: " << msg);
    REQUIRE_MESSAGE(!msg.empty(),
                    "an unknown key on a primitive must throw OpError, not be ignored");
    CHECK(msg.find("zzz_typo") != std::string::npos);            // names the offender
    CHECK(msg.find("A cylinder accepts:") != std::string::npos);  // ...and the vocabulary
    CHECK(msg.find("at_offset") != std::string::npos);
    CHECK(msg.find("centered") != std::string::npos);
    CHECK(msg.find("merge") != std::string::npos);
    // The rejected batch is a clean no-op: no half-built feature is left behind.
    CHECK(feature_count_tree(id).empty());
}

// (d) The DIALECT keys models actually invent. Each error must name the key AND spell out
//     its canonical replacement — a live run burned three turns on placement+boolean being
//     inert (the cylinder built at the origin, buried, "boss added no material").
TEST_CASE("primitive dialect: placement/boolean are rejected with the canonical spelling") {
    using chudware::doc::doc_new;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    SUBCASE("placement -> at + axis") {
        json nr = doc_new("part", "DialectPlacement");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "cylinder"}, {"name", "Spout"},
                     {"params", {{"radius", dimv(5)}, {"height", dimv(20)}}},
                     {"placement", {{"origin", json::array({200.0, 0.0, 40.0})},
                                    {"direction", json::array({1.0, 0.0, 0.0})}}}}}},
        });
        const std::string msg = apply_err(id, ops);
        MESSAGE("placement: " << msg);
        REQUIRE_MESSAGE(!msg.empty(), "placement on a primitive must be rejected");
        CHECK(msg.find("placement") != std::string::npos);
        CHECK(msg.find("at:[x,y,z]") != std::string::npos);    // the position fix
        CHECK(msg.find("axis:[x,y,z]") != std::string::npos);  // the direction fix
        CHECK(feature_count_tree(id).empty());
    }

    SUBCASE("boolean -> mode + merge") {
        json nr = doc_new("part", "DialectBoolean");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "cylinder"}, {"name", "Spout"},
                     {"params", {{"radius", dimv(5)}, {"height", dimv(20)}}},
                     {"boolean", "union"}}}},
        });
        const std::string msg = apply_err(id, ops);
        MESSAGE("boolean: " << msg);
        REQUIRE_MESSAGE(!msg.empty(), "boolean on a primitive must be rejected");
        CHECK(msg.find("boolean") != std::string::npos);
        CHECK(msg.find("mode:\"boss\"") != std::string::npos);
        CHECK(msg.find("mode:\"cut\"") != std::string::npos);
        CHECK(msg.find("merge:false") != std::string::npos);
        CHECK(feature_count_tree(id).empty());
    }
}

// (e) The dialect check is TYPE-INDEPENDENT: `placement` is wrong on a fillet too, even
//     though a fillet keeps the permissive open-ended param set. The message must NOT
//     claim a fixed accept-list for a non-primitive (that clause is primitives-only).
TEST_CASE("dialect keys are type-independent: placement on a fillet is rejected too") {
    using chudware::doc::doc_new;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    json nr = doc_new("part", "DialectFillet");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "Blk"},
                 {"params", {{"length", dimv(20)}, {"width", dimv(20)},
                             {"height", dimv(20)}}}}}},
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "fillet"}, {"name", "Rnd"},
                 {"params", {{"radius", dimv(2)}}},
                 {"refs", {{"edges", json::array({json{{"of", "edge"}}})}}},
                 {"placement", {{"origin", json::array({0.0, 0.0, 0.0})}}}}}},
    });
    const std::string msg = apply_err(id, ops);
    MESSAGE("fillet placement: " << msg);
    REQUIRE_MESSAGE(!msg.empty(), "placement must be rejected on a NON-primitive too");
    CHECK(msg.find("fillet") != std::string::npos);
    CHECK(msg.find("placement") != std::string::npos);
    CHECK(msg.find("at:[x,y,z]") != std::string::npos);
    // Primitives-only clause: a fillet's params are open-ended, so no accept-list.
    CHECK(msg.find("accepts:") == std::string::npos);
    // Atomic rejection — even the good box from op 0 was not kept.
    CHECK(feature_count_tree(id).empty());
}

// Unknown keys are rejected on the default direct-call path, while GUI/import
// callers can preserve legacy keys and still hoist the supported options.
TEST_CASE("hoist: unknown non-primitive keys are strict by default but GUI-permissive") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const double S = 10.0, DX = 7.0;
    const char* kNote = "annotation the transform compiler never reads";

    json nr = doc_new("part", "PermissiveHoist");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "Blk"},
                 {"params", {{"length", dimv(S)}, {"width", dimv(S)}, {"height", dimv(S)}}}}}},
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "transform"}, {"name", "Move"},
                 {"body", "$0"}, {"translate", json::array({DX, 0.0, 0.0})},
                 {"zzz_note", kNote}}}},
    });
    // A direct doc_apply_ops call defaults to the strict agent/MCP policy; GUI
    // and import callers explicitly pass reject_unknown=false.
    std::string rejection;
    try {
        (void)doc_apply_ops(id, -1, ops, false);
        FAIL_CHECK("unknown transform key must be rejected by default");
    } catch (const chudware::doc::OpError& e) {
        rejection = e.what();
    }
    CHECK(rejection.find("zzz_note") != std::string::npos);
    CHECK(feature_count_tree(id).empty());
    json resp;
    REQUIRE_NOTHROW(resp = doc_apply_ops(id, -1, ops, false,
                                        /*with_tess=*/true, /*reject_unknown=*/false));
    for (const json& st : resp.at("rebuild").at("feature_status"))
        CHECK_MESSAGE(st.value("ok", false), "feature failed: " << status_err(st));

    // Hoisted (not dropped, not rejected) and inert.
    const json& feats = resp.at("tree").at("features");
    REQUIRE(feats.size() == 2);
    CHECK(feats[1].at("params").value("zzz_note", std::string()) == std::string(kNote));
    // ...and the real option beside it still moved the body.
    const json c = doc_center(id);
    CHECK(near_abs(c[0].get<double>(), DX, 1e-6));
    CHECK(near_abs(c[1].get<double>(), 0.0, 1e-6));
    CHECK(near_abs(c[2].get<double>(), 0.0, 1e-6));
    CHECK(chudware::doc::doc_close(id));
}

// (g) `before`/`after` order the OP, not the feature. Inside "feature" they are inert
//     (the insert silently appends), so they are rejected with the message that names
//     their real home — while the LEGITIMATE spelling beside "op" keeps working.
TEST_CASE("add_feature: before/after belong beside \"op\", not inside \"feature\"") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const double S = 10.0;

    json nr = doc_new("part", "OpOrderKeys");
    const std::string id = nr.at("doc_id").get<std::string>();
    json base = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "First"},
                 {"params", {{"length", dimv(S)}, {"width", dimv(S)}, {"height", dimv(S)}}}}}},
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "Last"},
                 {"params", {{"length", dimv(S)}, {"width", dimv(S)}, {"height", dimv(S)},
                             {"at", json::array({60.0, 0.0, 0.0})}, {"merge", false}}}}}},
    });
    json bresp = doc_apply_ops(id, -1, base, false);
    for (const json& st : bresp.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.value("ok", false), "base feature failed: " << status_err(st));
    const std::string f_last = bresp.at("id_map").at("$1").get<std::string>();

    // (1) INSIDE "feature" -> rejected, and the message points at the right home.
    for (const char* k : {"before", "after"}) {
        json bad_feat = json{{"type", "cylinder"}, {"name", "Nope"},
                             {"params", {{"radius", dimv(3)}, {"height", dimv(10)},
                                         {"merge", false}}}};
        bad_feat[k] = f_last;
        const std::string msg =
            apply_err(id, json::array({json{{"op", "add_feature"}, {"feature", bad_feat}}}));
        MESSAGE("'" << std::string(k) << "' inside feature: " << msg);
        REQUIRE_MESSAGE(!msg.empty(),
                        "'" << std::string(k) << "' inside \"feature\" must be rejected");
        CHECK(msg.find(k) != std::string::npos);
        CHECK(msg.find("beside \"op\"") != std::string::npos);
        CHECK(msg.find("not inside \"feature\"") != std::string::npos);
    }
    REQUIRE(feature_count_tree(id).size() == 2);  // neither rejection inserted anything

    // (2) The LEGITIMATE placement — beside "op" — still orders the insertion.
    json good = json::array({
        json{{"op", "add_feature"}, {"before", f_last}, {"feature",
            json{{"type", "cylinder"}, {"name", "Middle"},
                 {"params", {{"radius", dimv(3)}, {"height", dimv(10)},
                             {"at", json::array({30.0, 0.0, 0.0})}, {"merge", false}}}}}},
    });
    json okresp = doc_apply_ops(id, -1, good, false);
    for (const json& st : okresp.at("rebuild").at("feature_status"))
        CHECK_MESSAGE(st.value("ok", false), "insert failed: " << status_err(st));
    const json& feats = okresp.at("tree").at("features");
    REQUIRE(feats.size() == 3);
    CHECK(feats[0].value("name", std::string()) == "First");
    CHECK(feats[1].value("name", std::string()) == "Middle");  // inserted BEFORE Last
    CHECK(feats[2].value("name", std::string()) == "Last");
}

// ============================================================================
// SHAPE NORMALIZATION (validate.cpp::normalize_feature_shape)
//
// The validator used to be stricter than the compiler in two places, and a live
// Opus run lost a whole batch to both at once while following cad_guide('sketch')
// to the letter:
//     features[1](f2).params.mode: required for extrude
//     features[1](f2).refs.profile: must be a non-empty list
// It had written refs:{"profile":"$0"} — the shape every model writes — and had
// omitted `mode`, which the compiler reads with a default on every feature type
// that "requires" it.
//
// The normalization is deliberately SILENT (see the comment at its call site in
// session_ops.cpp), and that is only defensible while it stays behaviour-neutral.
// The equivalence assertions below ARE that justification: if one ever fails,
// the rewrite has become a semantic guess and must start reporting itself.
// ============================================================================

namespace {

// A square sketch of side `s` on plane.top, as an add_feature op.
json square_sketch_op(double s) {
    const double h = s / 2.0;
    json ents = json::array();
    const double xs[4] = {h, -h, -h, h};
    const double ys[4] = {h, h, -h, -h};
    for (int i = 0; i < 4; ++i)
        ents.push_back(json{{"type", "line"},
                            {"p1", json::array({xs[i], ys[i]})},
                            {"p2", json::array({xs[(i + 1) % 4], ys[(i + 1) % 4]})}});
    return json{{"op", "add_feature"}, {"feature",
        json{{"type", "sketch"}, {"name", "Sq"},
             {"params", {{"entities", ents}, {"constraints", json::array()}}},
             {"refs", {{"plane", "plane.top"}}}}}};
}

double doc_volume(const std::string& doc_id) {
    const json bb = chudware::doc::doc_bbox(doc_id);
    const json& mn = bb.at("min");
    const json& mx = bb.at("max");
    return (mx[0].get<double>() - mn[0].get<double>()) *
           (mx[1].get<double>() - mn[1].get<double>()) *
           (mx[2].get<double>() - mn[2].get<double>());
}

}  // namespace

TEST_CASE("shape: a scalar in a list-form ref slot equals the one-element list") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    // The SAME extrude, profile written scalar vs list. Same solid, or the
    // wrap changed meaning and must stop being silent.
    double vols[2] = {0.0, 0.0};
    for (int variant = 0; variant < 2; ++variant) {
        const std::string id = doc_new("part", "wrapcmp").at("doc_id").get<std::string>();
        json ops = json::array({square_sketch_op(20.0)});
        json refs = json::object();
        refs["profile"] = (variant == 0) ? json("$0") : json::array({"$0"});
        ops.push_back(json{{"op", "add_feature"}, {"feature",
            json{{"type", "extrude"}, {"name", "Body"},
                 {"params", {{"mode", "new"}, {"depth", dimv(5)}}},
                 {"refs", refs}}}});
        json r = doc_apply_ops(id, -1, ops, false);
        for (const json& st : r.at("rebuild").at("feature_status"))
            REQUIRE_MESSAGE(st.value("ok", false),
                            "variant " << variant << " failed: " << status_err(st));
        vols[variant] = doc_volume(id);
    }
    CHECK(vols[0] > 1.0);
    CHECK(vols[0] == doctest::Approx(vols[1]));
}

TEST_CASE("shape: `mode` is NOT defaulted here — the echoing layer owns it") {
    using chudware::doc::doc_new;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const std::string id = doc_new("part", "modeowner").at("doc_id").get<std::string>();

    // An earlier draft of normalize_feature_shape also filled required params the
    // compiler already defaults. It was removed on purpose: cad_doc_tools.py fills
    // `mode` too, and a default living in two layers with two different values
    // ("new" here, "boss" there) is exactly the drift that bites later. Python
    // owns it because Python can ECHO the choice back to the model as
    // `interpreted`, and boss-vs-new is a real design decision — silently picking
    // one is only acceptable when it cannot change the geometry, and this can.
    //
    // So the kernel must still REJECT a bare extrude. If this ever starts passing,
    // someone has re-added a silent semantic default here and the two layers are
    // fighting again.
    const std::string msg = apply_err(id, json::array({square_sketch_op(20.0),
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "extrude"}, {"name", "Body"},
                 {"params", {{"depth", dimv(5)}}},
                 {"refs", {{"profile", "$0"}}}}}}}));
    REQUIRE_MESSAGE(!msg.empty(), "the kernel must not silently choose boss vs new");
    CHECK(msg.find("mode") != std::string::npos);
    // ...but the SHAPE half still ran: the scalar profile was wrapped, so the only
    // complaint left is the mode, never "profile must be a non-empty list".
    CHECK(msg.find("profile") == std::string::npos);
}

TEST_CASE("shape: the Opus sketch+extrude batch builds a solid") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    const std::string id = doc_new("part", "opusstar").at("doc_id").get<std::string>();

    // The live batch, with the SHAPE defects the model actually made: op-level
    // `type`/`refs` and no "feature" wrapper, "plane.top" exactly as
    // cad_guide('sketch') mandates, and a scalar `profile`. All three are this
    // normalizer's job and all three are asserted here.
    //
    // The model ALSO omitted `mode` and wrote params {"distance":4,
    // "symmetric":true} where the compiler reads {"depth":…,"mid_plane":…}. Those
    // are param-level dialect, not shape, and are deliberately NOT fixed in the
    // kernel: per the house split they are rewritten in
    // services/mcp/cad_doc_tools.py, where every rewrite is echoed back to the
    // model as `interpreted` — and where the end-to-end verbatim batch is
    // asserted. Canonical param names below so this case tests exactly one thing.
    const double pts[8][4] = {{50, 0, 9.9, 9.9},    {9.9, 9.9, 0, 50},
                              {0, 50, -9.9, 9.9},   {-9.9, 9.9, -50, 0},
                              {-50, 0, -9.9, -9.9}, {-9.9, -9.9, 0, -50},
                              {0, -50, 9.9, -9.9},  {9.9, -9.9, 50, 0}};
    json ops = json::array({json{{"op", "add_feature"}, {"type", "sketch"},
                                 {"refs", {{"plane", "plane.top"}}}}});
    for (const auto& p : pts)
        ops.push_back(json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
                           {"entity", {{"type", "line"},
                                       {"p1", json::array({p[0], p[1]})},
                                       {"p2", json::array({p[2], p[3]})}}}});
    ops.push_back(json{{"op", "add_feature"}, {"type", "extrude"},
                       {"refs", {{"profile", "$0"}}},
                       {"params", {{"mode", "new"}, {"depth", 4}, {"mid_plane", true}}}});

    json r = doc_apply_ops(id, -1, ops, false);
    for (const json& st : r.at("rebuild").at("feature_status"))
        CHECK_MESSAGE(st.value("ok", false), "opus batch: " << status_err(st));
    CHECK(doc_volume(id) > 1.0);
}

TEST_CASE("shape: normalization does not paper over a genuinely empty list slot") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const std::string id = doc_new("part", "emptyslot").at("doc_id").get<std::string>();

    // "I named the slot and gave it nothing" is a real error, not a shape
    // mismatch — wrapping must not invent a profile here.
    const std::string msg = apply_err(id, json::array({square_sketch_op(20.0),
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "extrude"}, {"name", "Body"},
                 {"params", {{"mode", "new"}, {"depth", dimv(5)}}},
                 {"refs", {{"profile", json::array()}}}}}}}));
    REQUIRE_MESSAGE(!msg.empty(), "an empty profile list must still be rejected");
    CHECK(msg.find("profile") != std::string::npos);
}

TEST_CASE("shape: an explicit mode is never overwritten by the default") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const std::string id = doc_new("part", "modekeep").at("doc_id").get<std::string>();

    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "Base"},
                 {"params", {{"length", dimv(40)}, {"width", dimv(40)}, {"height", dimv(20)}}}}}},
        square_sketch_op(10.0),
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "extrude"}, {"name", "Slot"},
                 {"params", {{"mode", "cut"}, {"depth", dimv(30)}}},
                 {"refs", {{"profile", "$1"}}}}}},
    });
    json r = doc_apply_ops(id, -1, ops, false);
    for (const json& st : r.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.value("ok", false), "cut batch: " << status_err(st));
    // The stored feature must still say "cut" — the fill only ever adds.
    const json& feats = r.at("tree").at("features");
    REQUIRE(feats.size() == 3);
    CHECK(feats[2].at("params").at("mode").get<std::string>() == "cut");
}

TEST_CASE("shape: a bare QUERY object in a list slot is left alone") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const std::string id = doc_new("part", "shellquery").at("doc_id").get<std::string>();

    // The scalar-to-list wrap must fire for STRINGS only. An earlier revision
    // wrapped objects too, which sent shell's remove:{"of":"face","side":"top"}
    // through the list-selector resolver instead of the query resolver: it
    // answered "no candidates of matching kind", the batch rolled back, and the
    // document came out empty. A silent rewrite is only allowed while it cannot
    // change the build, so this pins the boundary.
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "B"},
                 {"params", {{"length", dimv(40)}, {"width", dimv(40)},
                             {"height", dimv(40)}}}}}},
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "shell"}, {"name", "Hollow"},
                 {"params", {{"thickness", dimv(2)}, {"outward", false}}},
                 {"refs", {{"remove", {{"of", "face"}, {"side", "top"}}}}}}}},
    });
    json r = doc_apply_ops(id, -1, ops, false);
    for (const json& st : r.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.value("ok", false), "shell: " << status_err(st));
    CHECK(doc_volume(id) > 1.0);
}

// ============================================================================
// REF-SLOT ALIASES + TEACHING unknown-slot errors
//
// A live claude-sonnet-5 run burned 3 batch retries (and 8 of 13 tool calls
// overall) on:
//     features[1](f2).refs.faces: unknown ref slot for shell
// shell's only slot is `remove`, but `faces` is the slot name nearly every
// other feature uses — a predictable miss that the old error gave no way to
// recover from. Two fixes, pinned below: normalize_feature_shape renames the
// obvious synonym onto the single declared slot (with a note, like every other
// rewrite), and the unknown-slot error names what the feature DOES accept.
// ============================================================================

TEST_CASE("shape: shell refs.faces is aliased to remove and builds (the live-run miss)") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const std::string id = doc_new("part", "shellalias").at("doc_id").get<std::string>();

    // The exact op shape the model wrote: a face QUERY object under "faces"
    // instead of "remove". Before the alias this batch was rejected at
    // validation three times in a row; now it must build the hollowed box.
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"}, {"name", "B"},
                 {"params", {{"length", dimv(40)}, {"width", dimv(40)},
                             {"height", dimv(40)}}}}}},
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "shell"}, {"name", "Hollow"},
                 {"params", {{"thickness", dimv(2)}, {"outward", false}}},
                 {"refs", {{"faces", json::array({{{"of", "face"}, {"side", "top"}}})}}}}}},
    });
    json r = doc_apply_ops(id, -1, ops, false);
    for (const json& st : r.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.value("ok", false), "shell alias batch: " << status_err(st));
    CHECK(doc_volume(id) > 1.0);
    // The stored feature was rewritten: refs.remove exists, refs.faces is gone,
    // and the one-element query list was unwrapped to the bare query object the
    // compiler's query resolver consumes.
    const json& feats = r.at("tree").at("features");
    REQUIRE(feats.size() == 2);
    CHECK(feats[1].at("refs").at("remove") == json({{"of", "face"}, {"side", "top"}}));
    CHECK(!feats[1].at("refs").contains("faces"));

    // ...and BOTH rewrites REPORT themselves, exactly like the other
    // normalizations: one note for the slot rename, one for the query unwrap.
    json feat = json{{"type", "shell"},
                     {"refs", {{"faces", json::array({{{"of", "face"}, {"side", "top"}}})}}}};
    const std::vector<std::string> notes = chudware::doc::normalize_feature_shape(feat);
    REQUIRE(notes.size() == 2);
    CHECK(notes[0].find("refs.faces") != std::string::npos);
    CHECK(notes[0].find("refs.remove") != std::string::npos);
    CHECK(notes[1].find("bare query") != std::string::npos);
    CHECK(feat.at("refs").at("remove") == json({{"of", "face"}, {"side", "top"}}));

    // A string value still gets the list wrap AFTER the rename (remove is a
    // SelList slot): the rename and the wrap compose too.
    json feat_str = json{{"type", "shell"},
                         {"refs", {{"faces", "$0"}}}};
    const std::vector<std::string> sn = chudware::doc::normalize_feature_shape(feat_str);
    REQUIRE(sn.size() == 2);
    CHECK(feat_str.at("refs").at("remove") == json::array({"$0"}));
}

TEST_CASE("shape: ref-slot aliases never shadow or clobber") {
    // (c) An existing CORRECT `remove` is untouched — no note, no new keys.
    json good = json{{"type", "shell"},
                     {"refs", {{"remove", json::array({"$0"})}}}};
    const std::vector<std::string> n1 = chudware::doc::normalize_feature_shape(good);
    CHECK(n1.empty());
    CHECK(good.at("refs").at("remove") == json::array({"$0"}));
    CHECK(!good.at("refs").contains("faces"));

    // (d) BOTH `faces` and `remove` present: the alias must NOT fire. Keeping
    // one of two values would be a semantic guess; `remove` wins by being
    // declared, `faces` stays put (and the teaching validator error names it),
    // and no data is dropped.
    json both = json{{"type", "shell"},
                     {"refs", {{"faces", json::array({"$1"})},
                               {"remove", json::array({"$0"})}}}};
    const std::vector<std::string> n2 = chudware::doc::normalize_feature_shape(both);
    CHECK(n2.empty());
    CHECK(both.at("refs").at("remove") == json::array({"$0"}));
    CHECK(both.at("refs").at("faces") == json::array({"$1"}));

    // The alias never shadows a name the feature already declares (guard, plus
    // none of the table's alias strings is a declared slot of its feature).
    // A multi-slot feature (extrude) is never aliased at all: `faces` is left
    // for the teaching error because guessing between 6 slots is unsafe.
    json multi = json{{"type", "extrude"},
                      {"refs", {{"profile", json::array({"$0"})},
                                {"faces", json::array({"$0"})}}}};
    const std::vector<std::string> n3 = chudware::doc::normalize_feature_shape(multi);
    CHECK(n3.empty());
    CHECK(multi.at("refs").contains("faces"));
}

TEST_CASE("validate: unknown ref slot names every accepted slot") {
    auto canon_doc = [](json feats) {
        json canon;
        canon["schema"] = "aicad.part/1";
        canon["id"] = "doc1";
        canon["name"] = "UnknownSlot";
        canon["units"] = json{{"system", "MMGS"}};
        canon["features"] = feats;
        return canon;
    };
    auto find_err = [](const std::vector<std::string>& errs, const std::string& needle) {
        for (const auto& e : errs)
            if (e.find(needle) != std::string::npos) return e;
        return std::string();
    };

    // (b) A genuinely unknown slot on a MULTI-slot feature: the error must name
    // every accepted slot, comma-separated, in declaration order.
    {
        json canon = canon_doc(json::array({
            json{{"id", "f1"}, {"type", "box"}, {"name", "Base"}, {"suppressed", false},
                 {"params", {{"length", 40}, {"width", 30}, {"height", 10}}}},
            json{{"id", "f2"}, {"type", "extrude"}, {"name", "Boss"}, {"suppressed", false},
                 {"params", {{"mode", "new"}}},
                 {"refs", {{"profile", json::array({"f1"})}, {"bogus", "f1"}}}},
        }));
        const std::vector<std::string> errs = chudware::doc::validate_document(canon);
        const std::string e = find_err(errs, "unknown ref slot");
        REQUIRE_MESSAGE(!e.empty(), "bogus slot must be rejected; errs:");
        for (const auto& x : errs) MESSAGE("  " << x);
        CHECK(e.find("features[1](f2).refs.bogus: unknown ref slot for extrude — "
                     "extrude accepts refs: profile, up_to, up_to2, start_ref, "
                     "end_ref, end2_ref") != std::string::npos);
    }

    // The live-run case verbatim (validate_document sees the doc BEFORE any
    // session-side aliasing): shell.refs.faces must now say the slot is `remove`.
    {
        json canon = canon_doc(json::array({
            json{{"id", "f1"}, {"type", "box"}, {"name", "Base"}, {"suppressed", false},
                 {"params", {{"length", 40}, {"width", 30}, {"height", 10}}}},
            json{{"id", "f2"}, {"type", "shell"}, {"name", "Hollow"}, {"suppressed", false},
                 {"params", {{"thickness", 2}}},
                 {"refs", {{"faces", json::array({"f1"})}}}},
        }));
        const std::vector<std::string> errs = chudware::doc::validate_document(canon);
        const std::string e = find_err(errs, "unknown ref slot");
        REQUIRE_MESSAGE(!e.empty(), "shell refs.faces must be rejected at raw validation");
        for (const auto& x : errs) MESSAGE("  " << x);
        CHECK(e.find("unknown ref slot for shell — shell accepts refs: remove") !=
              std::string::npos);
    }

    // The 2026-08-04 holster run authored this geometry as params.profile. The MCP
    // ref-slot migration then moved the globally ref-shaped key into refs.profile
    // before validation, losing the source-container provenance. The validator must
    // therefore name the slot neutrally and teach the canonical geometry container.
    {
        json sketch =
            json{{"id", "f1"}, {"type", "sketch"}, {"name", "HolsterOutline"},
                 {"suppressed", false},
                 {"params",
                  {{"profile",
                    json::array({
                        {{"kind", "line"}, {"from", {-6, 0}}, {"to", {132, 0}}},
                        {{"kind", "line"}, {"from", {132, 0}}, {"to", {132, 95}}},
                    })},
                   {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.top"}}}};
        REQUIRE(sketch.at("params").contains("profile"));
        sketch["refs"]["profile"] = sketch["params"]["profile"];
        sketch["params"].erase("profile");

        const std::vector<std::string> errs =
            chudware::doc::validate_document(canon_doc(json::array({sketch})));
        const std::string e = find_err(errs, "unknown ref slot");
        REQUIRE_MESSAGE(!e.empty(), "params.profile geometry must get a teaching rejection");
        for (const auto& x : errs) MESSAGE("  " << x);
        CHECK(e ==
              "features[0](f1): unknown ref slot for sketch ('profile') — "
              "sketch accepts refs: plane, offset; sketch entity geometry belongs in "
              "params.entities, e.g. "
              "{\"type\":\"line\",\"p1\":[0,0],\"p2\":[10,0]}");
        CHECK(e.find(".refs.profile") == std::string::npos);
        CHECK(e.find("params.entities") != std::string::npos);
    }

    // A feature with NO ref slots says so explicitly instead of listing nothing.
    {
        json canon = canon_doc(json::array({
            json{{"id", "f1"}, {"type", "box"}, {"name", "Base"}, {"suppressed", false},
                 {"params", {{"length", 40}, {"width", 30}, {"height", 10}}}},
            json{{"id", "f2"}, {"type", "transform"}, {"name", "Move"}, {"suppressed", false},
                 {"params", json::object()},
                 {"refs", {{"bogus", "f1"}}}},
        }));
        const std::vector<std::string> errs = chudware::doc::validate_document(canon);
        const std::string e = find_err(errs, "unknown ref slot");
        REQUIRE_MESSAGE(!e.empty(), "transform refs must be rejected");
        for (const auto& x : errs) MESSAGE("  " << x);
        CHECK(e.find("unknown ref slot for transform — transform takes no refs") !=
              std::string::npos);
    }
}

// ---------------------------------------------------------------------------------------
// The "four-rung ladder": a live copilot run tried to fillet "the vertical edges" of a
// keychain body four times, and each rejection revealed exactly ONE more constraint --
//   1. {"query":"..."}              -> refs.edges: must be a non-empty list
//   2. ["the vertical edges"]       -> [0]: neither a reserved datum, a feature id, nor "$N"
//   3. [{"query":"..."}]            -> [0].kind: not in [body,datum,edge,...]
//   4. [{"kind":"edge","query":..}] -> [0].centroid: must be [x,y,z]
// -- so the model learned one rung per turn, never reached a writable form, and the turn
// died. The engine has accepted {"of":"edge","parallel":"z"} in this exact slot the whole
// time (picks.cpp resolve_geom_query, and parse_axis_vec even reads parallel:"vertical"),
// but NO rejection mentioned that queries exist. Every rung must now name the full grammar,
// including the query form and its keys, so one rejection is enough.
TEST_CASE("validate: a rejected selector slot teaches the whole grammar, incl. queries") {
    auto fillet_doc = [](json edges) {
        json canon;
        canon["schema"] = "aicad.part/1";
        canon["id"] = "doc1";
        canon["name"] = "Keychain";
        canon["units"] = json{{"system", "MMGS"}};
        canon["features"] = json::array({
            json{{"id", "f1"}, {"type", "box"}, {"name", "Body"}, {"suppressed", false},
                 {"params", {{"length", 40}, {"width", 20}, {"height", 4}}},
                 {"refs", json::object()}},
            json{{"id", "f2"}, {"type", "fillet"}, {"name", "Round"}, {"suppressed", false},
                 {"params", {{"radius", 2}}},
                 {"refs", {{"edges", edges}}}},
        });
        return canon;
    };
    auto edge_err = [&](json edges) {
        for (const auto& e : chudware::doc::validate_document(fillet_doc(edges)))
            if (e.find("refs.edges") != std::string::npos) return e;
        return std::string();
    };
    // Every rejection must carry the query form AND its key vocabulary -- the two things
    // that were missing from all four live messages.
    auto teaches_query = [](const std::string& e) {
        CHECK(e.find("\"of\":\"edge\",\"parallel\":\"z\"") != std::string::npos);
        CHECK(e.find("query keys: of(face|edge, default face)") != std::string::npos);
        CHECK(e.find("perpendicular, normal, axis, radius, pick, near, count, index") != std::string::npos);
        CHECK(e.find("describe_part") != std::string::npos);
    };

    SUBCASE("rung 1: a bare object in a list slot") {
        const std::string e = edge_err(json{{"query", "the vertical edges"}});
        REQUIRE_MESSAGE(!e.empty(), "an object in refs.edges must be rejected");
        MESSAGE(e);
        CHECK(e.find("must be a non-empty list") != std::string::npos);
        teaches_query(e);
    }
    SUBCASE("rung 2: a prose string element") {
        const std::string e = edge_err(json::array({"the vertical edges"}));
        REQUIRE_MESSAGE(!e.empty(), "a prose string element must be rejected");
        MESSAGE(e);
        CHECK(e.find("is neither a reserved datum, a feature id, nor a same-batch") !=
              std::string::npos);
        teaches_query(e);
    }
    SUBCASE("rung 3: an object element that is not a query") {
        const std::string e = edge_err(json::array({json{{"query", "the vertical edges"}}}));
        REQUIRE_MESSAGE(!e.empty(), "a non-query object element must be rejected");
        MESSAGE(e);
        CHECK(e.find(".kind: ") != std::string::npos);
        CHECK(e.find("not in") != std::string::npos);
        teaches_query(e);
    }
    SUBCASE("rung 4: a half-built topology selector the model cannot finish") {
        const std::string e = edge_err(
            json::array({json{{"kind", "edge"}, {"query", "the vertical edges"}}}));
        REQUIRE_MESSAGE(!e.empty(), "a centroid-less edge selector must be rejected");
        MESSAGE(e);
        // No longer "give me a centroid" -- a model cannot measure one.
        CHECK(e.find("incomplete engine topology selector") != std::string::npos);
        CHECK(e.find("only the engine can measure") != std::string::npos);
        CHECK(e.find("query_geometry") != std::string::npos);
        teaches_query(e);
    }
    // Accept behaviour is UNCHANGED: the form the messages now teach was always valid and
    // must stay valid. (Guards the whole change against becoming a strictness regression.)
    SUBCASE("the taught form validates clean") {
        const json canon =
            fillet_doc(json::array({json{{"of", "edge"}, {"parallel", "z"}}}));
        const std::vector<std::string> errs = chudware::doc::validate_document(canon);
        for (const auto& x : errs) MESSAGE("  " << x);
        CHECK(errs.empty());
    }
}

// A mates[i].refs[j].selector rejection taught the generic selector grammar (queries,
// datum names, f<N>, "$<N>"), and none of those can be stored in a mate ref: the stored ref
// is resolved by assembly.cpp::selector_to_mategeom, which reads only a face/edge/vertex
// topology selector. Live c250: a model followed that grammar and failed again. The mate
// ref rejection must teach the {component, query} / {component, sid} operand that
// asm_mate and add_features resolve, and a real engine selector must still validate.
TEST_CASE("validate: a rejected mate ref teaches the mate operand, not the selector grammar") {
    const json face_sel = {{"kind", "face"}, {"sid", "F2bb10f"}, {"surf", "plane"},
                           {"centroid", {0.0, 0.0, 5.0}}, {"axis", {0.0, 0.0, 1.0}},
                           {"hint_index", 0}, {"owner_feature", nullptr}};
    auto asm_doc = [&](json ref0) {
        const json ident = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        json canon;
        canon["schema"] = "aicad.asm/1";
        canon["id"] = "asm1";
        canon["name"] = "Pair";
        canon["units"] = json{{"system", "MMGS"}};
        canon["components"] = json::array();
        for (const char* k : {"k1", "k2"})
            canon["components"].push_back({{"id", k}, {"name", k}, {"source", {{"path", "p.step+"}}},
                                           {"transform", ident}, {"fixed", false},
                                           {"suppressed", false}});
        canon["mates"] = json::array({{{"id", "m1"}, {"type", "coincident"}, {"align", "aligned"},
                                       {"suppressed", false}, {"value", nullptr},
                                       {"refs", json::array({ref0, {{"component", "k2"},
                                                                    {"selector", face_sel}}})}}});
        canon["features"] = json::array();
        return canon;
    };
    auto ref0_err = [&](json ref0) {
        for (const auto& e : chudware::doc::validate_document(asm_doc(ref0)))
            if (e.rfind("mates[0].refs[0]", 0) == 0) return e;
        return std::string();
    };
    auto teaches_mate_operand = [](const std::string& e) {
        CHECK(e.find("{\"component\":\"k1\",\"query\":") != std::string::npos);
        CHECK(e.find("asm_mate") != std::string::npos);
        // The generic grammar names forms a mate ref can never store.
        CHECK(e.find("a selector slot accepts") == std::string::npos);
        CHECK(e.find("same-batch") == std::string::npos);
    };

    SUBCASE("an unresolved {component, query} ref names the unresolved query") {
        const std::string e = ref0_err(
            {{"component", "k1"}, {"query", {{"of", "face"}, {"side", "top"}}}});
        REQUIRE_MESSAGE(!e.empty(), "a ref without a selector must be rejected");
        MESSAGE(e);
        CHECK(e.find("'query'") != std::string::npos);
        teaches_mate_operand(e);
    }
    SUBCASE("a query written in the selector slot names the query key") {
        const std::string e = ref0_err(
            {{"component", "k1"}, {"selector", {{"of", "face"}, {"side", "top"}}}});
        REQUIRE_MESSAGE(!e.empty(), "a query in the selector slot must be rejected");
        MESSAGE(e);
        CHECK(e.find("Put the query in 'query'") != std::string::npos);
        teaches_mate_operand(e);
    }
    SUBCASE("a ref that is a JSON string is rejected with the mate operand") {
        const std::string e = ref0_err("{\"component\":\"k1\",\"query\":{\"of\":\"face\"}}");
        REQUIRE_MESSAGE(!e.empty(), "a string ref must be rejected");
        MESSAGE(e);
        teaches_mate_operand(e);
    }
    SUBCASE("a half-built topology selector keeps the mate tail") {
        const std::string e = ref0_err(
            {{"component", "k1"}, {"selector", {{"kind", "face"}, {"sid", "F2bb10f"}}}});
        REQUIRE_MESSAGE(!e.empty(), "a centroid-less face selector must be rejected");
        MESSAGE(e);
        CHECK(e.find("incomplete engine topology selector") != std::string::npos);
        teaches_mate_operand(e);
    }
    SUBCASE("an engine face selector validates clean") {
        CHECK(ref0_err({{"component", "k1"}, {"selector", face_sel}}).empty());
    }
}

// ---------------------------------------------------------------------------
// doc_new: resume-or-mint is ATOMIC.
//
// Live 2026-07-29, run-42508173312214: the run trace holds exactly ONE
// new_part("lexus_f_keychain") and the GUI grew THREE tabs (lexus_f_keychain,
// ...2, ...3). The name check and the mint were two separate visits to the
// session registry, and services/mcp new_part made the check in a doc_list call
// of its own — so when the user retried a request whose first worker was still
// inside its 5-minute timeout, both attempts reached the ONE machine-wide
// chudware-hostd, both saw the name free, and both minted. unique_doc_name then
// renamed the losers, and every mint fans out doc.opened.
//
// A SEQUENTIAL test cannot cover this: the old code was already correct whenever
// the first mint had committed. The defect lives only in the window between the
// check and the mint, so the test has to put several callers inside it.
TEST_CASE("doc_new(resume_if_open) is atomic under concurrent same-name callers") {
    using chudware::doc::doc_list;
    using chudware::doc::doc_new;

    constexpr int kThreads = 8;
    const std::string name = "AtomicMintRace";
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::string> ids(kThreads);
    std::vector<std::string> errs(kThreads);
    std::vector<std::thread> ts;
    ts.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i)
        ts.emplace_back([&, i] {
            ready.fetch_add(1);
            while (!go.load()) std::this_thread::yield();  // all inside the window together
            try {
                ids[i] = doc_new("part", name, /*resume_if_open=*/true)
                             .value("doc_id", std::string());
            } catch (const std::exception& e) {
                errs[i] = e.what();
            }
        });
    while (ready.load() < kThreads) std::this_thread::yield();
    go.store(true);
    for (auto& t : ts) t.join();

    for (int i = 0; i < kThreads; ++i) {
        CHECK_MESSAGE(errs[i].empty(), "thread " << i << ": " << errs[i]);
        REQUIRE_MESSAGE(!ids[i].empty(), "thread " << i << " got no doc_id");
        CHECK_MESSAGE(ids[i] == ids[0],
                      "concurrent doc_new(resume_if_open) minted a second document: "
                          << ids[i] << " != " << ids[0]);
    }
    // And the registry really holds ONE: a uniquified loser would show up as
    // "AtomicMintRace2" here even though its caller had already returned.
    //
    // `doc_list()` MUST be bound to a named value first. Iterating
    // `doc_list().at("docs")` directly is UB under C++17 (this target is -std=c++17):
    // the range expression is a reference INTO the returned temporary, so only that
    // reference is lifetime-extended and the json itself dies before the first
    // iteration. It read as an empty list, so this check counted 0 and looked like the
    // atomic mint had failed when it had not. (C++23 P2718R0 extends the temporary;
    // C++17 does not.)
    const json listed = doc_list();
    int in_series = 0;
    for (const json& d : listed.at("docs"))
        if (d.value("name", std::string()).rfind(name, 0) == 0) ++in_series;
    CHECK(in_series == 1);
}

TEST_CASE("doc_new without resume_if_open still uniquifies (the fresh=True path)") {
    using chudware::doc::doc_new;
    const std::string name = "AtomicMintFresh";
    const json a = doc_new("part", name);
    const json b = doc_new("part", name);  // no opt-in: a DELIBERATE second document
    CHECK(a.at("name").get<std::string>() == name);
    CHECK(b.at("name").get<std::string>() == name + "2");
    CHECK(a.at("doc_id").get<std::string>() != b.at("doc_id").get<std::string>());
    CHECK_FALSE(b.value("reused", false));
}

// The BUILT/UNBUILT split: resuming a same-named
// part is right for the respawn case, but inheriting a stranger's HALF-BUILT body
// silently is worse than a duplicate tab — twelve sibling tests once died on "boss
// added no material (it is buried inside the body)" because of it. The resume is
// therefore allowed for both, and feature_count travels with it so the caller can
// tell the agent what it resumed onto.
TEST_CASE("a resumed document reports the feature count it carries") {
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_new;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    const std::string name = "AtomicMintResume";
    const json first = doc_new("part", name, /*resume_if_open=*/true);
    const std::string id = first.at("doc_id").get<std::string>();
    CHECK_FALSE(first.value("reused", false));  // nothing open yet: this one MINTED

    const json unbuilt = doc_new("part", name, /*resume_if_open=*/true);
    CHECK(unbuilt.value("reused", false));
    CHECK(unbuilt.at("doc_id").get<std::string>() == id);
    CHECK(unbuilt.at("feature_count").get<int>() == 0);

    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
             {"params", {{"length", dimv(30)}, {"width", dimv(20)}, {"height", dimv(10)}}}}}},
    });
    REQUIRE(doc_apply_ops(id, -1, ops, false).value("volume", 0.0) ==
            doctest::Approx(6000.0).epsilon(0.02));

    const json built = doc_new("part", name, /*resume_if_open=*/true);
    CHECK(built.value("reused", false));
    CHECK(built.at("doc_id").get<std::string>() == id);
    CHECK(built.at("feature_count").get<int>() == 1);  // the count MUST travel
    CHECK(built.at("revision").get<long>() > 0);
}

// A part is never resumed as an assembly (or the reverse): the kinds are different
// documents with different schemas, so a name collision across them must still mint.
TEST_CASE("doc_new(resume_if_open) never resumes across document kinds") {
    using chudware::doc::doc_new;
    const std::string name = "AtomicMintKind";
    const json part = doc_new("part", name, /*resume_if_open=*/true);
    const json asmb = doc_new("assembly", name, /*resume_if_open=*/true);
    CHECK_FALSE(asmb.value("reused", false));
    CHECK(asmb.at("doc_id").get<std::string>() != part.at("doc_id").get<std::string>());
}

// run-138660919763973 (the "mudbucket" 3-tab bug): TWO open documents were both named
// "mudbucket" and new_part("mudbucket") minted a THIRD called "mudbucket2". Any number
// of name matches must resume, never mint, and the one picked must be the MOST BUILT —
// resuming the empty twin silently strands the user's seven features in a tab the agent
// then ignores.
//
// Two docs can legitimately share a name even though doc_new uniquifies: import_part and
// the recovery path set doc["name"] directly, and doc_set_name renames after the fact.
// This reproduces that state the same way, via doc_set_name.
//
// The ranking used to live in a Python helper (_best_open_doc in cad_doc_tools.py) that
// the atomic-mint change deleted, because a check-then-mint in Python cannot be made
// race-free against a shared daemon. It is engine behaviour now, so it is pinned here.
TEST_CASE("doc_new(resume_if_open) resumes the MOST BUILT of several same-name docs") {
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_new;
    using chudware::doc::doc_set_name;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    const std::string name = "AtomicMintRank";
    // The BUILT one, minted first.
    const std::string built_id =
        doc_new("part", name, /*resume_if_open=*/true).at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
             {"params", {{"length", dimv(30)}, {"width", dimv(20)}, {"height", dimv(10)}}}}}},
    });
    REQUIRE(doc_apply_ops(built_id, -1, ops, false).value("volume", 0.0) ==
            doctest::Approx(6000.0).epsilon(0.02));

    // An EMPTY twin that ends up sharing the name, exactly as an import/recovery would.
    const std::string empty_id =
        doc_new("part", name + "Twin", /*resume_if_open=*/false).at("doc_id").get<std::string>();
    doc_set_name(empty_id, name);
    REQUIRE(empty_id != built_id);

    const json resumed = doc_new("part", name, /*resume_if_open=*/true);
    CHECK(resumed.value("reused", false));                       // resumed, never minted
    CHECK(resumed.at("doc_id").get<std::string>() == built_id);  // the BUILT one
    CHECK(resumed.at("doc_id").get<std::string>() != empty_id);
    CHECK(resumed.at("feature_count").get<int>() == 1);
    // And no third document was bred for the name.
    const json listed = chudware::doc::doc_list();
    int in_series = 0;
    for (const json& d : listed.at("docs"))
        if (d.value("name", std::string()).rfind(name, 0) == 0) ++in_series;
    CHECK(in_series == 2);  // the built one + the renamed twin, and nothing new
}

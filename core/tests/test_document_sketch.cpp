#include "document_test_helpers.h"
#include <doctest/doctest.h>
#include "doc/assembly.h"
#include "doc/document.h"
#include "doc/picks.h"
#include "doc/request_cancel.h"
#include "doc/selectors.h"
#include "doc/validate.h"
#include "doc/session.h"
#include "doc/stepplus.h"
#include "doc/asm_disk_cache.h"
#include "util/sha256.h"

#include <BRepPrimAPI_MakeSphere.hxx>
#include <BRepTools.hxx>
#include <BRepBuilderAPI_MakePolygon.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepPrimAPI_MakePrism.hxx>
#include <gp_Vec.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepGProp.hxx>
#include <GProp_GProps.hxx>
#include <TopoDS_Shape.hxx>
#include <gp_Pnt.hxx>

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

namespace {
struct DogfoodSketch {
    std::string doc;
    std::string sketch;
};

DogfoodSketch dogfood_sketch(const json& entities, const json& constraints,
                              bool automatic = false) {
    using namespace chudware::doc;
    DogfoodSketch d;
    d.doc = doc_new("part", "DogfoodSketchTruth").at("doc_id");
    if (!automatic) doc_set_meta(d.doc, "sketch.auto_coincident", false);
    const json built = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Sketch"},
            {"params", {{"entities", entities}, {"constraints", constraints}}},
            {"refs", {{"plane", "plane.top"}}}}}}
    }), false);
    REQUIRE_MESSAGE(built.at("rebuild").at("feature_status")[0].at("ok").get<bool>(),
                    built.dump());
    d.sketch = built.at("id_map").at("$0").get<std::string>();
    return d;
}

const json& dogfood_feature(const json& tree, const std::string& id) {
    for (const json& f : tree.at("features"))
        if (f.value("id", std::string()) == id) return f;
    throw std::runtime_error("sketch feature missing from test tree");
}

const json& dogfood_entity(const json& overview, const std::string& id) {
    for (const json& e : overview.at("entities"))
        if (e.value("id", std::string()) == id) return e;
    throw std::runtime_error("sketch entity missing from overview");
}
}  // namespace

TEST_CASE("equation curves give the same region and extruded volume") {
    using namespace chudware::doc;
    json curve{{"id", "e1"}, {"type", "eq_curve"}, {"construction", false}};
    json entities = json::array();
    double area = 36 * PI;
    SUBCASE("parametric ellipse preserves the sampling parameter") {
        curve.update({{"xt", "12*cos(t)"}, {"yt", "3*sin(t)"}, {"t1", 0.0}, {"t2", 2 * PI}});
    }
    SUBCASE("explicit parabola and chord") {
        curve.update({{"yx", "x^2/8"}, {"x1", -8.0}, {"x2", 8.0}});
        entities.push_back(line("e2", 8, 8, -8, 8));
        area = 256.0 / 3;
    }
    entities.push_back(curve);
    DogfoodSketch d = dogfood_sketch(entities, json::array());
    const json regions = doc_sketch_regions(d.doc, d.sketch).at("regions");
    REQUIRE(regions.size() == 1);
    CHECK(regions[0].at("area").get<double>() == doctest::Approx(area).epsilon(1e-6));
    const json profile = {{"kind", "region"}, {"sketch", d.sketch}};
    const json result = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Boss"},
            {"params", {{"depth", 5.0}, {"mode", "boss"}, {"end", "blind"}}},
            {"refs", {{"profile", json::array({profile})}}}}}}
    }), false);
    REQUIRE_MESSAGE(result.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                    result.at("rebuild").dump());
    CHECK(doc_eval_mass(d.doc, 0).at("volume_mm3").get<double>() ==
          doctest::Approx(5 * area).epsilon(1e-6));
    doc_close(d.doc);
}

TEST_CASE("sketch probe uses a feature id without disturbing another active sketch") {
    using namespace chudware::doc;
    DogfoodSketch d = dogfood_sketch(json::array({line("e1", 0, 0, 10, 0)}), json::array());
    const json added = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"},
            {"params", {{"entities", json::array({line("e2", 0, 0, 20, 0)})},
                        {"constraints", json::array()}}},
            {"refs", {{"plane", "plane.top"}}}}}}
    }), false);
    const std::string other = added.at("id_map").at("$0");
    const auto active = doc_sketch_enter(d.doc, d.sketch);
    const auto session = active.at("session_id").get<std::uint64_t>();
    const auto probe = doc_sketch_probe(d.doc, other,
        {{"add_constraint", {{"type", "horizontal"}, {"refs", {"e2"}}}}});
    CHECK(probe.at("ok").get<bool>());
    CHECK(probe.at("dof_after").get<int>() < probe.at("dof_before").get<int>());
    CHECK_FALSE(probe.at("would_over_define").get<bool>());
    CHECK(doc_sketch_solve(d.doc, d.sketch, session).at("session_id") == session);
    doc_close(d.doc);
}

TEST_CASE("sketch deletion rejects unknown ids and reports cascaded constraint ids") {
    using namespace chudware::doc;
    DogfoodSketch d = dogfood_sketch(json::array({line("e1", 0, 0, 10, 0)}),
                                    json::array({rel("c1", "horizontal", {"e1"})}));
    CHECK_THROWS_AS(doc_apply_ops(d.doc, -1, json::array({
        {{"op", "sketch_delete_entity"}, {"sketch", d.sketch}, {"id", "e999"}}
    }), false), OpError);
    CHECK_THROWS_AS(doc_apply_ops(d.doc, -1, json::array({
        {{"op", "sketch_delete_constraint"}, {"sketch", d.sketch}, {"id", "c999"}}
    }), false), OpError);
    const auto removed = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "sketch_delete_entity"}, {"sketch", d.sketch}, {"id", "e1"}}
    }), false);
    REQUIRE(removed.contains("op_reports"));
    REQUIRE(removed["op_reports"].size() == 1);
    CHECK(removed["op_reports"][0]["dropped_constraints"] == json::array({"c1"}));
    doc_close(d.doc);
}

TEST_CASE("deleting a circular pattern master reports all linked angular constraints") {
    using namespace chudware::doc;
    const json circle{{"id", "e1"}, {"type", "circle"}, {"center", {5, 0}},
                      {"radius", 1}, {"construction", false}};
    DogfoodSketch d = dogfood_sketch(json::array({circle}), json::array());
    const auto patterned = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "sketch_pattern_entities"}, {"sketch", d.sketch}, {"entities", {"e1"}},
         {"mode", "circular"}, {"center", {0, 0}}, {"count", 4}, {"angle", 90}}
    }), false);
    const auto& constraints = dogfood_feature(patterned.at("tree"), d.sketch).at("params").at("constraints");
    std::string master;
    std::vector<std::string> followers;
    for (const auto& c : constraints)
        if (c.value("type", std::string()) == "rotate_point") {
            if (c.contains("angle_ref")) followers.push_back(c.at("id").get<std::string>());
            else master = c.at("id").get<std::string>();
        }
    REQUIRE_FALSE(master.empty());
    REQUIRE(followers.size() == 2);
    const auto removed = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "sketch_delete_constraint"}, {"sketch", d.sketch}, {"id", master}}
    }), false);
    REQUIRE(removed.contains("op_reports"));
    const json& dropped = removed["op_reports"][0]["dropped_constraints"];
    CHECK(std::find(dropped.begin(), dropped.end(), json(master)) != dropped.end());
    for (const auto& follower : followers)
        CHECK(std::find(dropped.begin(), dropped.end(), json(follower)) != dropped.end());
    CHECK(doc_sketch_health(d.doc, d.sketch).at("skipped_constraints").empty());
    doc_close(d.doc);
}

TEST_CASE("dogfood: partially dependent symmetry is essential, whole redundancy is trialled") {
    using namespace chudware::doc;
    const json points = json::array({
        {{"id", "e1"}, {"type", "point"}, {"p", {-1.0, 1.0}}, {"construction", false}},
        {{"id", "e2"}, {"type", "point"}, {"p", {1.0, 1.0}}, {"construction", false}}
    });
    DogfoodSketch d = dogfood_sketch(points, json::array({
        rel("c1", "horizontal", {"e1", "e2"}),
        rel("c2", "symmetric", {"e1", "e2", "axis.v"}),
        rel("c3", "horizontal", {"e1", "e2"})
    }));
    const json health = doc_sketch_health(d.doc, d.sketch);
    bool partial = false, safe_duplicate = false;
    for (const json& row : health.at("partial_dependencies"))
        if (row.at("id") == "c2" && row.at("dof_added_by_removal") == 1) partial = true;
    for (const json& row : health.at("redundant")) {
        CHECK(row.at("id") != "c2");
        if (row.at("id") == "c3" && row.at("removal_preserves_dof_and_geometry") == true)
            safe_duplicate = true;
    }
    CHECK_MESSAGE(partial, health.dump());
    CHECK_MESSAGE(safe_duplicate, health.dump());
    for (const json& item : health.at("advisory"))
        for (const json& fix : item.at("candidate_fixes")) {
            const bool deletes_c2 = fix.value("action", std::string()) == "delete_constraint" &&
                fix.value("params", json::object()).value("id", std::string()) == "c2";
            CHECK_FALSE(deletes_c2);
        }
    const int before = health.at("dof");
    doc_sketch_enter(d.doc, d.sketch);
    const auto trial = doc_sketch_probe(d.doc, d.sketch,
        json{{"delete_constraint", {{"id", "c2"}}}});
    CHECK(trial.at("dof_after").get<int>() == before + 1);
    doc_close(d.doc);
}

TEST_CASE("dogfood: whole-line symmetry reports partial dependency without losing its other rows") {
    using namespace chudware::doc;
    DogfoodSketch d = dogfood_sketch(json::array({
        line("e1", 2, 1, 4, 3), line("e2", -4, 3, -2, 1)
    }), json::array({
        rel("c1", "horizontal", {"e1.p2", "e2.p1"}),
        rel("c2", "symmetric", {"e1", "e2", "axis.v"})
    }));
    const json health = doc_sketch_health(d.doc, d.sketch);
    bool partial = false;
    for (const json& row : health.at("partial_dependencies"))
        if (row.at("id") == "c2" && row.at("dof_added_by_removal") == 3) partial = true;
    CHECK_MESSAGE(partial, health.dump());
    for (const json& row : health.at("redundant")) CHECK(row.at("id") != "c2");
    doc_sketch_enter(d.doc, d.sketch);
    const auto probe = doc_sketch_probe(d.doc, d.sketch,
        json{{"delete_constraint", {{"id", "c2"}}}});
    CHECK(probe.at("dof_after").get<int>() == health.at("dof").get<int>() + 3);
    doc_close(d.doc);
}

TEST_CASE("dogfood: sketch fillet drives its radius and refuses fixed corner atomically") {
    using namespace chudware::doc;
    const json entities = json::array({line("e1", 0, 0, 10, 0), line("e2", 10, 0, 10, 10)});
    bool fixed = false;
    SUBCASE("driven radius") {}
    SUBCASE("fixed endpoint conflicts") { fixed = true; }
    json constraints = json::array({rel("c1", "coincident", {"e1.p2", "e2.p1"})});
    if (fixed) constraints.push_back(rel("c2", "fix", {"e1.p2"}));
    DogfoodSketch d = dogfood_sketch(entities, constraints);
    const json before = doc_tree(d.doc);
    const json op{{"op", "sketch_fillet"}, {"sketch", d.sketch},
                  {"e1", "e1"}, {"e2", "e2"}, {"radius", 1.0}};
    if (fixed) {
        CHECK_THROWS_AS(doc_apply_ops(d.doc, -1, json::array({op}), false), OpError);
        CHECK(doc_tree(d.doc) == before);
    } else {
        const json result = doc_apply_ops(d.doc, -1, json::array({op}), false);
        REQUIRE(result.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
        const std::string arc = result.at("id_map").at("$0");
        const json overview = doc_sketch_overview(d.doc, d.sketch);
        CHECK(dogfood_entity(overview, arc).at("radius").get<double>() ==
              doctest::Approx(1.0).epsilon(1e-7));
        bool radius_dimension = false;
        for (const json& c : dogfood_feature(result.at("tree"), d.sketch).at("params").at("constraints"))
            if (c.value("type", std::string()) == "radius" &&
                c.at("refs") == json::array({arc}) && !c.value("driven", false))
                radius_dimension = c.at("value").at("value") == 1.0;
        CHECK(radius_dimension);
    }
    doc_close(d.doc);
}

TEST_CASE("rounding or chamfering a dimensioned rectangle keeps its size and place") {
    using namespace chudware::doc;
    std::string kind = "sketch_fillet", size = "radius";
    double area = 50.0 * 30.0 - (4.0 - PI) * 16.0;
    SUBCASE("fillet") {}
    SUBCASE("chamfer") { kind = "sketch_chamfer"; size = "distance"; area = 50.0 * 30.0 - 32.0; }
    json constraints = json::array({
        rel("c1", "coincident", {"e1.p2", "e2.p1"}), rel("c2", "coincident", {"e2.p2", "e3.p1"}),
        rel("c3", "coincident", {"e3.p2", "e4.p1"}), rel("c4", "coincident", {"e4.p2", "e1.p1"}),
        rel("c5", "horizontal", {"e1"}), rel("c6", "vertical", {"e2"}),
        rel("c7", "horizontal", {"e3"}), rel("c8", "vertical", {"e4"})});
    json width = rel("c9", "distance", {"e1"}), height = rel("c10", "distance", {"e2"});
    width["value"] = {{"value", 50.0}, {"expr", nullptr}};
    height["value"] = {{"value", 30.0}, {"expr", nullptr}};
    constraints.push_back(width);
    constraints.push_back(height);
    double x0 = 0.0, y0 = 0.0;
    SUBCASE("a corner on the origin") { constraints.push_back(rel("c11", "coincident", {"e1.p1", "origin"})); }
    SUBCASE("centred by its midpoints") {
        x0 = -25.0; y0 = -15.0;
        constraints.push_back(rel("c11", "point_on", {"e1.mid", "axis.v"}));
        constraints.push_back(rel("c12", "point_on", {"e4.mid", "axis.h"}));
    }
    DogfoodSketch d = dogfood_sketch(json::array({
        line("e1", x0, y0, x0 + 50, y0), line("e2", x0 + 50, y0, x0 + 50, y0 + 30),
        line("e3", x0 + 50, y0 + 30, x0, y0 + 30), line("e4", x0, y0 + 30, x0, y0)}), constraints);
    json ops = json::array();
    for (const auto& [a, b] : std::vector<std::pair<std::string, std::string>>{
             {"e1", "e2"}, {"e2", "e3"}, {"e3", "e4"}, {"e4", "e1"}})
        ops.push_back({{"op", kind}, {"sketch", d.sketch}, {"e1", a}, {"e2", b}, {size, 4.0}});
    const json result = doc_apply_ops(d.doc, -1, ops, false);
    REQUIRE(result.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    const json regions = doc_sketch_regions(d.doc, d.sketch);
    REQUIRE_MESSAGE(regions.at("regions").size() == 1, regions.dump());
    CHECK(regions.at("regions")[0].at("area").get<double>() == doctest::Approx(area).epsilon(1e-6));
    const json overview = doc_sketch_overview(d.doc, d.sketch);
    const json bottom = dogfood_entity(overview, "e1");
    CHECK(bottom.at("p1")[0].get<double>() == doctest::Approx(x0 + 4.0));
    CHECK(bottom.at("p2")[0].get<double>() == doctest::Approx(x0 + 46.0));
    CHECK(bottom.at("p1")[1].get<double>() == doctest::Approx(y0));
    // The dimension still drives the overall width.
    const json wider = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "sketch_set_dim"}, {"sketch", d.sketch}, {"id", "c9"}, {"value", 60.0}}}), false);
    REQUIRE(wider.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    CHECK(doc_sketch_regions(d.doc, d.sketch).at("regions")[0].at("area").get<double>() ==
          doctest::Approx(area + 300.0).epsilon(1e-6));
    doc_close(d.doc);
}

TEST_CASE("dogfood: clockwise and counterclockwise arc-line loops report their regions") {
    using namespace chudware::doc;
    bool ccw = true;
    SUBCASE("CCW") {}
    SUBCASE("CW") { ccw = false; }
    const json arc{{"id", "e1"}, {"type", "arc"}, {"center", {0, 0}}, {"radius", 2.0},
                   {"start", ccw ? 0.0 : 180.0}, {"end", ccw ? 180.0 : 0.0},
                   {"ccw", ccw}, {"construction", false}};
    const json chord = ccw ? line("e2", -2, 0, 2, 0) : line("e2", 2, 0, -2, 0);
    DogfoodSketch d = dogfood_sketch(json::array({arc, chord}), json::array());
    const json regions = doc_sketch_regions(d.doc, d.sketch);
    REQUIRE_MESSAGE(regions.at("regions").size() == 1, regions.dump());
    CHECK(regions.at("regions")[0].at("area").get<double>() == doctest::Approx(2.0 * PI).epsilon(1e-6));
    doc_close(d.doc);
}

TEST_CASE("a reported region index and centroid select the same face on rebuild") {
    using namespace chudware::doc;
    double r = 4, offset = 0;
    bool wall = false, stale = false;
    SUBCASE("washer bore") {}
    SUBCASE("thin tube bore") { r = 9; }
    SUBCASE("thin tube wall") { r = 9; wall = true; }
    SUBCASE("wall with its centroid inside an offset hole") { offset = 1; wall = true; }
    SUBCASE("stale wall index falls back to the bore centroid") { offset = 1; stale = true; }
    DogfoodSketch d = dogfood_sketch(json::array({
        circle("e1", 20, 0, 10), circle("e2", 20, offset, r)}), json::array());
    const json regions = doc_sketch_regions(d.doc, d.sketch).at("regions");
    REQUIRE(regions.size() == 2);
    const int i = regions[0].at("is_material").get<bool>() == wall ? 0 : 1;
    const json profile = {{"kind", "region"}, {"sketch", d.sketch},
                          {"index", regions[stale ? 1 - i : i].at("index")},
                          {"centroid", regions[i].at("centroid")}};
    const json result = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Boss"},
            {"params", {{"depth", 5.0}, {"mode", "boss"}, {"end", "blind"}}},
            {"refs", {{"profile", json::array({profile})}}}}}}
    }), false);
    REQUIRE_MESSAGE(result.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                    result.at("rebuild").dump());
    const double area = PI * (wall ? 100 - r * r : r * r);
    CHECK(doc_eval_mass(d.doc, 0).at("volume_mm3").get<double>() ==
          doctest::Approx(5 * area).epsilon(1e-7));
    doc_close(d.doc);
}

TEST_CASE("sketch regions and the extruded part agree on curved cutouts") {
    using namespace chudware::doc;
    json e = {{"type", "ellipse"}, {"center", {2.0, 1.0}}, {"rx", 3.0}, {"ry", 8.0}, {"rot", 37.0}};
    double cut = PI * 3 * 8;
    bool insert = false;
    SUBCASE("rotated ellipse with its major axis along local Y") {}
    SUBCASE("pick the inside of the ellipse") { insert = true; }
    SUBCASE("straight slot") {
        e = {{"type", "slot"}, {"p1", {-10, 1}}, {"p2", {10, 1}}, {"width", 6}};
        cut = 20 * 6 + PI * 9;
    }
    SUBCASE("arc slot") {
        e = {{"type", "arc_slot"}, {"center", {0, 0}}, {"radius", 10}, {"width", 4},
             {"a0", 0}, {"a1", 90}};
        cut = 24 * PI;
    }
    e["id"] = "e5";
    e["construction"] = false;
    DogfoodSketch d = dogfood_sketch(json::array({
        line("e1", -20, -15, 20, -15), line("e2", 20, -15, 20, 15),
        line("e3", 20, 15, -20, 15), line("e4", -20, 15, -20, -15), e}), json::array());
    const json regions = doc_sketch_regions(d.doc, d.sketch).at("regions");
    REQUIRE(regions.size() == 2);
    json profile = {{"kind", "region"}, {"sketch", d.sketch}};
    for (const auto& r : regions) {
        const bool material = r.at("is_material");
        CHECK(r.at("area").get<double>() == doctest::Approx(material ? 1200 - cut : cut));
        CHECK(r.at("holes").size() == (material ? 1 : 0));
        CHECK_FALSE(r.at("tris").empty());
        if (!material) {
            CHECK(r.at("outer").size() > 8);
            if (insert) {
                profile["centroid"] = r.at("centroid");
                profile["index"] = r.at("index");
            }
        }
    }
    const json result = doc_apply_ops(d.doc, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Boss"},
            {"params", {{"depth", 5.0}, {"mode", "boss"}, {"end", "blind"}}},
            {"refs", {{"profile", json::array({profile})}}}}}}
    }), false);
    REQUIRE_MESSAGE(result.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                    result.at("rebuild").dump());
    CHECK(doc_eval_mass(d.doc, 0).at("volume_mm3").get<double>() ==
          doctest::Approx(5 * (insert ? cut : 1200 - cut)).epsilon(1e-7));
    const json check = doc_eval_check(d.doc, 0);
    for (const auto& issue : check.at("issues")) {
        CHECK(issue.at("severity") != "error");
        CHECK(issue.at("kind") != "free_edges");
    }
    doc_close(d.doc);
}

TEST_CASE("a sketch offset given as an expression is read from the document's equations") {
    // It was read from a destroyed temporary: sketch calls on such a sketch crashed or hung.
    using namespace chudware::doc;
    const std::string id = doc_new("part", "ExpressionOffset").at("doc_id");
    const json made = doc_apply_ops(id, -1, json::array({
        {{"op", "eq_set"}, {"name", "standoff"}, {"expr", "60"}},
        {{"op", "eq_set"}, {"name", "plate_t"}, {"expr", "4"}},
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"refs", {{"plane", "plane.top"}}},
            {"params", {{"entities", json::array({line("e1", 0, 0, 10, 0)})},
                        {"constraints", json::array()},
                        {"offset", "standoff - plate_t / 2"}}}}}}}), false);
    const std::string sketch = made.at("id_map").at("$2");
    for (int i = 0; i < 20; ++i) {
        const json overview = doc_sketch_overview(id, sketch);
        CHECK(overview.at("plane_frame")[11].get<double>() == doctest::Approx(58.0));
        CHECK(doc_sketch_health(id, sketch).contains("dof"));
    }
    doc_close(id);
}

TEST_CASE("a transform follows the variables in its move, axis and pivot") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "ExpressionMove").at("doc_id");
    const json made = doc_apply_ops(id, -1, json::array({
        {{"op", "eq_set"}, {"name", "reach"}, {"expr", "40"}},
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "transform"}, {"params",
            {{"translate", {{{"value", 40}, {"expr", "reach"}}, "reach / 4", 5}}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "transform"}, {"params",
            {{"rotate", {0, 0, 1}}, {"angle", 180}, {"pivot", {"reach", 0, 0}}}}}}},
    }), false);
    // The half turn about x = reach leaves the box's own x and flips its y.
    const auto centre = [&](double x, double y) {
        const json found = doc_query(id, {{"of", "face"}, {"side", "top"}, {"near", {x, y, 10}}});
        REQUIRE(found.at("count") == 1);
        const json at = found.at("matches")[0].at("centroid");
        CHECK(at[0].get<double>() == doctest::Approx(x));
        CHECK(at[1].get<double>() == doctest::Approx(y));
        CHECK(at[2].get<double>() == doctest::Approx(10.0));
    };
    centre(40, -10);
    doc_apply_ops(id, made.at("revision").get<long>(), json::array({
        {{"op", "eq_set"}, {"name", "reach"}, {"expr", "60"}}}), false);
    centre(60, -15);
    doc_close(id);
}

TEST_CASE("a near pick written with variables follows them when the part is resized") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "NearExpression").at("doc_id");
    const json corner{{"of", "edge"}, {"parallel", "z"}, {"count", 1},
                      {"near", json::array({"L/2", {{"expr", "W/2"}}, 0})}};
    const auto dim = [](const char* expr) { return json{{"value", 0}, {"expr", expr}}; };
    const auto fillet = [](const json& edge) {
        return json{{"op", "add_feature"}, {"feature", {{"type", "fillet"},
            {"params", {{"radius", 2.0}}}, {"refs", {{"edges", json::array({edge})}}}}}};
    };
    doc_apply_ops(id, -1, json::array({
        {{"op", "eq_set"}, {"name", "L"}, {"expr", "20"}},
        {{"op", "eq_set"}, {"name", "W"}, {"expr", "10"}},
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", dim("L")}, {"width", dim("W")}, {"height", 8.0},
                        {"mode", "new"}}}}}}}), false);
    // Reading a query takes the same form as storing one.
    const json before = doc_query(id, corner);
    REQUIRE(before.at("count") == 1);
    CHECK(before.at("matches")[0].at("centroid")[0].get<double>() == doctest::Approx(10.0));

    const json built = doc_apply_ops(id, -1, json::array({fillet(corner)}), false);
    const std::string blend = built.at("id_map").at("$0");
    const auto round_x = [&] {
        const json q = doc_query(id, json{{"of", "face"}, {"surf", "cylinder"}});
        REQUIRE(q.at("count") == 1);
        const json c = q.at("matches")[0].at("centroid");
        CHECK(c[1].get<double>() > 0.0);
        return c[0].get<double>();
    };
    CHECK(round_x() == doctest::Approx(9.3).epsilon(0.02));
    doc_apply_ops(id, -1, json::array({{{"op", "eq_set"}, {"name", "L"}, {"expr", "60"}}}), false);
    CHECK(round_x() == doctest::Approx(29.3).epsilon(0.02));
    // Only an evaluated pick can move to the opposite corner.
    json mirrored = corner;
    mirrored["near"][0] = "side*L/2";
    doc_apply_ops(id, -1, json::array({
        {{"op", "eq_set"}, {"name", "side"}, {"expr", "1"}},
        {{"op", "edit_feature"}, {"id", blend}, {"refs", {{"edges", json::array({mirrored})}}}}}), false);
    CHECK(round_x() == doctest::Approx(29.3).epsilon(0.02));
    doc_apply_ops(id, -1, json::array({{{"op", "eq_set"}, {"name", "side"}, {"expr", "-1"}}}), false);
    CHECK(round_x() == doctest::Approx(-29.3).epsilon(0.02));

    // The variable name is what the reader needs when one is missing.
    json unknown = corner;
    unknown["near"][0] = "Lenght/2";
    std::string error;
    try { doc_query(id, unknown); } catch (const std::exception& e) { error = e.what(); }
    CHECK(error.find("Lenght") != std::string::npos);
    doc_close(id);
}

TEST_CASE("dogfood: query plane is the historical back face and an unresolved plane errors") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "DogfoodBackPlane").at("doc_id");
    const auto box_op = [](double x, double y) {
        return json{{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 10.0}, {"width", 20.0}, {"height", 8.0},
                        {"at", {x, y, 0.0}}, {"centered", false}, {"mode", "new"}}}}}};
    };
    doc_apply_ops(id, -1, json::array({box_op(0, 0)}), false);
    const json face_query{{"of", "face"}, {"side", "back"}};
    const json back = doc_query(id, face_query);
    REQUIRE(back.at("count") == 1);
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"},
            {"params", {{"entities", json::array({line("e1", 0, 0, 1, 0)})},
                        {"constraints", json::array()}}},
            {"refs", {{"plane", face_query}}}}}},
        box_op(100, 100)
    }), false);
    const std::string sketch = built.at("id_map").at("$0");
    const json frame = doc_sketch_overview(id, sketch).at("plane_frame");
    const json centroid = back.at("matches")[0].at("centroid");
    for (int axis = 0; axis < 3; ++axis)
        CHECK(std::abs(frame[axis * 4 + 3].get<double>() - centroid[axis].get<double>()) < 1e-6);
    CHECK(std::abs(frame[6].get<double>() - 1.0) < 1e-6);
    const auto saved = std::filesystem::temp_directory_path() /
        ("chudware-back-plane-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".step+");
    doc_save(id, saved.string());
    const json reopened = doc_open(saved.string());
    const std::string reopened_id = reopened.at("doc_id");
    CHECK(reopened.at("cache").at("features_executed") == 0);
    const json reopened_frame = doc_sketch_overview(reopened_id, sketch).at("plane_frame");
    for (int i = 0; i < 16; ++i)
        CHECK(std::abs(reopened_frame[i].get<double>() - frame[i].get<double>()) < 1e-8);
    doc_close(reopened_id);
    std::filesystem::remove(saved);
    json damaged = doc_tree(id).at("tree");
    for (json& f : damaged["features"])
        if (f.value("id", std::string()) == sketch)
            f["refs"]["plane"] = {{"of", "face"}, {"side", "not_a_side"}};
    const std::string broken = doc_open_embedded(damaged).at("doc_id");
    CHECK_THROWS_AS(doc_sketch_overview(broken, sketch), OpError);
    doc_close(broken);
    doc_close(id);
}

TEST_CASE("dogfood: trig dimensions use globals and reject unknown names and calls") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "DogfoodTrig").at("doc_id");
    doc_set_meta(id, "sketch.auto_coincident", false);
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "eq_set"}, {"name", "R"}, {"expr", "10"}},
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"},
            {"params", {{"entities", json::array({circle("e1", 0, 0, 1)})},
                        {"constraints", json::array({dim("c1", "radius", {"e1"}, 1.0,
                                                         "R*cos(60)+tan(45)")})}}},
            {"refs", {{"plane", "plane.top"}}}}}}
    }), false);
    const std::string sketch = built.at("id_map").at("$1");
    CHECK(dogfood_entity(doc_sketch_overview(id, sketch), "e1").at("radius").get<double>() ==
          doctest::Approx(6.0).epsilon(1e-7));
    const json before = doc_tree(id);
    for (const char* expr : {"missing+1", "not_a_function(30)"}) {
        CHECK_THROWS_AS(doc_apply_ops(id, -1, json::array({
            {{"op", "sketch_set_dim"}, {"sketch", sketch}, {"id", "c1"}, {"expr", expr}}
        }), false), OpError);
        CHECK(doc_tree(id) == before);
    }
    doc_close(id);
}

TEST_CASE("dogfood: concentric centers stay linked and real profile corners still auto-close") {
    using namespace chudware::doc;
    DogfoodSketch d = dogfood_sketch(json::array({
        circle("e1", 0, 0, 3), circle("e2", 0, 0, 2),
        line("e3", 10, 0, 15, 0), line("e4", 15, 0, 15, 5)
    }), json::array({
        rel("c1", "concentric", {"e1", "e2"}),
        rel("c2", "coincident", {"e1.center", "e2.center"})
    }), true);
    doc_apply_ops(d.doc, -1, json::array({
        {{"op", "sketch_delete_constraint"}, {"sketch", d.sketch}, {"id", "c2"}}
    }), false);
    const json tree = doc_tree(d.doc);
    bool corner = false;
    for (const json& c : dogfood_feature(tree.at("tree"), d.sketch).at("params").at("constraints")) {
        if (c.value("type", std::string()) != "coincident") continue;
        CHECK_FALSE(c.at("refs") == json::array({"e1.center", "e2.center"}));
        CHECK_FALSE(c.at("refs") == json::array({"e2.center", "e1.center"}));
        if (c.at("refs") == json::array({"e3.p2", "e4.p1"}) ||
            c.at("refs") == json::array({"e4.p1", "e3.p2"})) corner = true;
    }
    CHECK(corner);
    doc_close(d.doc);
}

TEST_CASE("dogfood: open sketch advice follows actual profile or path usage") {
    using namespace chudware::doc;
    DogfoodSketch d = dogfood_sketch(json::array({line("e1", 0, 0, 5, 0)}), json::array());
    const json unknown = doc_sketch_health(d.doc, d.sketch);
    CHECK(unknown.at("closure").at("usage") == "unknown");
    for (const json& item : unknown.at("hints"))
        CHECK(item.value("action", std::string()) != "coincident");
    for (const char* type : {"rib", "extrude"}) {
        json doc = doc_tree(d.doc).at("tree");
        doc["features"].push_back({{"id", "f99"}, {"type", type}, {"name", "Consumer"},
            {"params", json::object()}, {"refs", {{"profile", json::array({d.sketch})}}}});
        const std::string session = doc_open_embedded(doc).at("doc_id");
        const json health = doc_sketch_health(session, d.sketch);
        const bool closed = std::string(type) == "extrude";
        CHECK(health.at("closure").at("usage") == (closed ? "closed_profile" : "open_path"));
        bool closure_action = false;
        for (const json& item : health.at("hints"))
            if (item.value("action", std::string()) == "coincident") closure_action = true;
        CHECK(closure_action == closed);
        doc_close(session);
    }
    doc_close(d.doc);
}

TEST_CASE("dogfood: pole edges are not tiny but genuine short edges remain visible") {
    using namespace chudware::doc;
    const auto path = std::filesystem::temp_directory_path() /
        ("chudware-dogfood-sphere-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".brep");
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeSphere(5.0).Shape(), path.string().c_str()));
    const std::string sphere = doc_import_file(path.string(), "", false, "brep").at("doc_id");
    const json census = doc_eval_solid_health(sphere, 0);
    REQUIRE(census.at("bodies")[0].at("degenerate_edges").get<int>() > 0);
    const json sphere_check = doc_eval_check(sphere, 0);
    for (const json& issue : sphere_check.at("issues"))
        CHECK(issue.value("kind", std::string()) != "tiny_edges");
    doc_close(sphere);
    std::filesystem::remove(path);
    const std::string id = doc_new("part", "DogfoodShortEdge").at("doc_id");
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 5.0}, {"width", 0.005}, {"height", 5.0}, {"mode", "new"}}}}}}
    }), false);
    bool tiny = false;
    const json short_edge_check = doc_eval_check(id, 0);
    for (const json& issue : short_edge_check.at("issues"))
        if (issue.value("kind", std::string()) == "tiny_edges") tiny = true;
    CHECK(tiny);
    doc_close(id);
}

TEST_CASE("dogfood: clearance near threshold is uncertain, not definitely below") {
    using namespace chudware::doc;
    double gap = 0.199999993;
    bool below = false;
    SUBCASE("uncertainty band") {}
    SUBCASE("genuine violation") { gap = 0.199; below = true; }
    const std::string id = doc_new("part", "DogfoodClearance").at("doc_id");
    auto box_op = [](double x) {
        return json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}, {"centered", false},
             {"mode", "new"}, {"at", {x, 0.0, 0.0}}}}}}};
    };
    doc_apply_ops(id, -1, json::array({box_op(0), box_op(10 + gap)}), false);
    const json report = doc_eval_interference(id, {{"min_clearance_mm", 0.2},
                                                   {"clearance_mode", "threshold"}});
    REQUIRE_MESSAGE(report.at("clearances").size() == 1, report.dump());
    const json& c = report.at("clearances")[0];
    CHECK(c.at("clearance_tolerance_mm").get<double>() == doctest::Approx(1e-6));
    CHECK(c.at("clearance_status") == (below ? "below" : "within_tolerance"));
    CHECK(c.at("warning") == (below ? "below min clearance" : "within min clearance tolerance"));
    if (!below) CHECK(report.at("summary").get<std::string>().find("uncertain") != std::string::npos);
    doc_close(id);
}

TEST_CASE("dogfood: STL metadata names its mesh checks; a mesh has no B-rep round trip") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "DogfoodStlStages").at("doc_id");
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}, {"mode", "new"}}}}}}
    }), false);
    const auto path = std::filesystem::temp_directory_path() /
        ("chudware-dogfood-stl-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".stl");
    const json result = doc_export_file(id, path.string(), "stl");
    CHECK(result.at("validated") == true);
    CHECK(result.at("bytes").is_number_unsigned());
    CHECK(result.at("validation_stages").at("source_solid_manifold_edges").at("status") == "passed");
    CHECK(result.at("validation_stages").at("serialized_facet_collapse").at("status") == "passed");
    CHECK(result.at("validation_stages").at("source_solid_facet_incidence_and_orientation").at("status") == "passed");
    CHECK(result.at("validation_stages").at("brep_round_trip").at("status") == "not_applicable");
    CHECK_FALSE(result.contains("validation_skipped"));
    doc_close(id);
    std::filesystem::remove(path);
}

// Two exactly tangent hole features leave one edge shared by four faces. The build says so
// on the feature that made it, and every mesh format refuses the body naming both holes,
// while STEP keeps the exact B-rep.
TEST_CASE("tangent bores: hole warns at build time and every mesh export refuses by feature") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "TangentBores").at("doc_id");
    auto hole = [](const char* name, double x) {
        return json{{"op", "add_feature"}, {"feature", {{"type", "hole"}, {"name", name},
            {"params", {{"style", "simple"}, {"diameter", 4.0}, {"end", "through_all"},
                        {"positions", json::array({json::array({x, 0.0})})}}},
            {"refs", {{"face", {{"of", "face"}, {"side", "top"}}}}}}}};
    };
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Plate"}, {"params",
            {{"length", 40.0}, {"width", 20.0}, {"height", 5.0}, {"mode", "new"}}}}}},
        hole("BoreA", -2.0), hole("BoreB", 2.0)}), false);
    const json& status = built.at("rebuild").at("feature_status");
    for (const json& st : status) REQUIRE_MESSAGE(st.value("ok", false), st.dump());
    const std::string bore_b = status.at(2).value("id", std::string());
    bool warned = false;
    for (const json& f : status)
        if (f.value("id", std::string()) == bore_b && f.value("warning", json()).is_string())
            warned = f["warning"].get<std::string>().find("non-manifold") != std::string::npos;
    CHECK(warned);
    const auto dir = std::filesystem::temp_directory_path() /
        ("chudware-tangent-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    for (const char* fmt : {"stl", "obj", "3mf", "ply", "glb"}) {
        CAPTURE(fmt);
        try {
            doc_export_file(id, (dir / (std::string("p.") + fmt)).string(), fmt);
            FAIL("mesh export of a non-manifold body must be refused");
        } catch (const OpError& e) {
            const std::string what = e.what();
            CHECK(what.find("non-manifold") != std::string::npos);
            CHECK(what.find("BoreA") != std::string::npos);
            CHECK(what.find("BoreB") != std::string::npos);
            CHECK(e.detail.at("features").size() == 2);
        }
    }
    CHECK(doc_export_file(id, (dir / "p.step").string(), "step").at("validated") == true);
    doc_close(id);
    std::filesystem::remove_all(dir);
}

TEST_CASE("large persisted cache members match portable SHA-256 and reject altered bytes") {
    using namespace chudware::doc;
    const auto path = std::filesystem::temp_directory_path() /
        ("chudware-cache-digest-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".step+");
    const std::string id = doc_new("part", "CacheDigest").at("doc_id");
    doc_save(id, path.string());
    CHECK(doc_close(id));
    auto saved = stepplus_open(path.string());
    std::string bytes(131073, '\0');
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<char>(i % 253);
    stepplus_save(saved.doc, path.string(), {{"cache.aicm", bytes}});
    auto loaded = stepplus_open(path.string());
    std::filesystem::remove(path);
    REQUIRE(loaded.extra.at("cache.aicm") == bytes);
    const auto envelope = json::parse(loaded.extra.at("cache.provenance"));
    CHECK(envelope.at("manifest").at("members").at("cache.aicm") ==
          chudware::util::sha256_hex(bytes));
    REQUIRE(stepplus_cache_verified(loaded.doc, loaded.extra));
    loaded.extra.at("cache.aicm").back() ^= 1;
    CHECK_FALSE(stepplus_cache_verified(loaded.doc, loaded.extra));
}

TEST_CASE("detached open reuses authored display cache after a unique-name change") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "DetachedWarmCache").at("doc_id");
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 20.0}, {"height", 30.0}, {"mode", "new"}}}}}}
    }), false);
    const auto root = std::filesystem::temp_directory_path();
    const std::string token = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto original = root / ("chudware-detached-source-" + token + ".step+");
    const auto legacy = root / ("chudware-detached-display-" + token + ".step+");
    const auto changed = root / ("chudware-detached-changed-" + token + ".step+");
    doc_save(id, original.string());
    auto saved = stepplus_open(original.string());
    REQUIRE(saved.extra.count("cache.json") == 1);
    REQUIRE(saved.extra.count("cache.aicm") == 1);
    REQUIRE(saved.extra.count("cache.brep") == 1);
    saved.extra.erase("cache.ckpt");
    REQUIRE(stepplus_cache_verified(saved.doc, saved.extra));
    stepplus_save(saved.doc, legacy.string(), saved.extra);
    // Leave the original session open: detached recovery must give its copy a
    // distinct name without invalidating the saved geometry.
    const json reopened = doc_open(legacy.string(), false, true);
    const std::string detached = reopened.at("doc_id");
    CHECK(reopened.at("tree").at("name") != saved.doc.at("name"));
    CHECK_MESSAGE(reopened.at("cache_hit") == true, reopened.dump());
    CHECK(reopened.at("warm") == true);
    CHECK(reopened.at("cache").at("features_executed") == 0);
    CHECK(reopened.at("volume").get<double>() == doctest::Approx(6000.0));
    CHECK(reopened.at("cache").at("hydrated_from") == "cache.brep");
    TopoDS_Shape flat;
    json flat_metadata;
    try {
        doc_flat_export_snapshot(detached, flat, flat_metadata);
        FAIL("legacy display cache must not trigger a hidden flat-pattern rebuild");
    } catch (const OpError& error) {
        CHECK(error.code == "flat_pattern_metadata_unavailable");
    }
    CHECK(doc_activate(detached).at("rebuild").at("doc_status").at("features_executed") == 0);
    doc_close(detached);
    // The original hash check still rejects authored geometry changes.
    saved.doc["features"][0]["params"]["length"] = 11.0;
    stepplus_save(saved.doc, changed.string(), saved.extra);
    const json changed_open = doc_open(changed.string(), false, true);
    CHECK(changed_open.at("cache_hit") == false);
    CHECK(changed_open.at("cache_miss_reason") == "doc_hash");
    CHECK(changed_open.at("volume").get<double>() == doctest::Approx(6600.0));
    doc_close(changed_open.at("doc_id").get<std::string>());
    doc_close(id);
    std::filesystem::remove(original);
    std::filesystem::remove(legacy);
    std::filesystem::remove(changed);
}

TEST_CASE("reuse-open of one file never waits on another busy document") {
    // A large assembly can hold its document lock for minutes (rebuild, picks). Opening a
    // different file must not wait for it just to check whether its own path is open.
    using namespace chudware::doc;
    using Clock = std::chrono::steady_clock;
    const std::string busy = doc_new("part", "BusyDoc").at("doc_id");
    const std::string seed = doc_new("part", "OpenTarget").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (seed + "-busy-open");
    std::filesystem::create_directories(dir);
    const auto busy_path = dir / "busy.step+";
    const auto path = dir / "target.step+";
    std::vector<std::string> ids{busy};
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string>& ids;
        ~Cleanup() {
            for (const auto& id : ids) try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, ids};
    doc_save(busy, busy_path.string());
    doc_save(seed, path.string());
    REQUIRE(doc_close(seed));

    struct Barrier {
        std::atomic<bool> held{false};
        std::atomic<bool> release{false};
    } barrier;
    std::thread holder([&] {
        with_doc_lock_for_testing(busy, [](void* context) {
            auto& state = *static_cast<Barrier*>(context);
            const auto deadline = Clock::now() + std::chrono::seconds(10);
            state.held.store(true, std::memory_order_release);
            while (!state.release.load(std::memory_order_acquire) && Clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }, &barrier);
    });
    struct Join {
        Barrier& barrier;
        std::thread& holder;
        ~Join() {
            barrier.release.store(true, std::memory_order_release);
            if (holder.joinable()) holder.join();
        }
    } join{barrier, holder};
    const auto ready_deadline = Clock::now() + std::chrono::seconds(1);
    while (!barrier.held.load(std::memory_order_acquire) && Clock::now() < ready_deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE(barrier.held.load(std::memory_order_acquire));

    const auto opened_at = Clock::now();
    const json opened = doc_open(path.string(), false, false, false, true);
    CHECK(Clock::now() - opened_at < std::chrono::seconds(5));  // the holder keeps it 10 s
    ids.push_back(opened.at("doc_id"));
    const json again = doc_open(path.string(), false, false, false, true);
    CHECK(again.at("reused") == true);
    CHECK(again.at("doc_id") == opened.at("doc_id"));
}

TEST_CASE("close refuses a foreground operation and an unpreserved metadata change") {
    using namespace chudware::doc;
    const std::string id = doc_new("assembly", "BusyClose").at("doc_id");
    struct Barrier {
        std::promise<void> entered;
        std::promise<void> release;
    } barrier;
    auto holder = std::async(std::launch::async, [&] {
        with_doc_lock_for_testing(id, [](void* context) {
            auto& b = *static_cast<Barrier*>(context);
            b.entered.set_value();
            b.release.get_future().wait_for(std::chrono::seconds(10));
        }, &barrier);
    });
    REQUIRE(barrier.entered.get_future().wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    try {
        doc_close(id);
        FAIL_CHECK("a foreground edit must keep the session open");
    } catch (const OpError& e) {
        CHECK(e.code == "doc_busy");
    }
    barrier.release.set_value();
    holder.get();
    const long metadata = doc_set_name(id, "Renamed").at("metadata_revision");
    try {
        doc_close(id, -1, metadata - 1);
        FAIL_CHECK("an older snapshot must not retire a renamed document");
    } catch (const OpError& e) {
        CHECK(e.code == "stale_revision");
    }
    CHECK(doc_close(id, -1, metadata));
}

TEST_CASE("open and close of one file never wait on another file's open or save") {
    // Path binding is serialized per file. A save (or a cache-missing rebuild inside doc_open)
    // of one part held a process-wide lock, so opening/closing any other part waited it out.
    using namespace chudware::doc;
    using Clock = std::chrono::steady_clock;
    const std::string busy = doc_new("part", "BusySave").at("doc_id");
    const std::string seed = doc_new("part", "FreeTarget").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (seed + "-busy-save");
    std::filesystem::create_directories(dir);
    const auto busy_path = dir / "busy.step+";
    const auto path = dir / "target.step+";
    std::vector<std::string> ids{busy};
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string>& ids;
        ~Cleanup() {
            for (const auto& id : ids) try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, ids};
    doc_save(busy, busy_path.string());
    doc_save(seed, path.string());
    REQUIRE(doc_close(seed));

    std::atomic<bool> held{false};
    std::atomic<bool> release{false};
    std::pair<std::atomic<bool>*, std::atomic<bool>*> flags_ctx{&held, &release};
    std::thread holder([&] {
        with_doc_lock_for_testing(busy, [](void* context) {
            auto& flags = *static_cast<std::pair<std::atomic<bool>*, std::atomic<bool>*>*>(context);
            const auto deadline = Clock::now() + std::chrono::seconds(10);
            flags.first->store(true, std::memory_order_release);
            while (!flags.second->load(std::memory_order_acquire) && Clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }, &flags_ctx);
    });
    std::thread saver;
    struct Join {
        std::atomic<bool>& release;
        std::thread& holder;
        std::thread& saver;
        ~Join() {
            release.store(true, std::memory_order_release);
            if (holder.joinable()) holder.join();
            if (saver.joinable()) saver.join();
        }
    } join{release, holder, saver};
    const auto ready_deadline = Clock::now() + std::chrono::seconds(1);
    while (!held.load(std::memory_order_acquire) && Clock::now() < ready_deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE(held.load(std::memory_order_acquire));
    // The save takes busy.step+'s path lock, then blocks on the held document.
    saver = std::thread([&] { try { doc_save(busy, busy_path.string()); } catch (...) {} });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    const auto opened_at = Clock::now();
    const json opened = doc_open(path.string(), false, false, false, true);
    const std::string opened_id = opened.at("doc_id");
    CHECK(doc_close(opened_id));
    CHECK(Clock::now() - opened_at < std::chrono::seconds(5));  // the holder keeps it 10 s
}

// A render behind an edit that never ended waited half an hour, until the engine restarted.
TEST_CASE("a caller can stop waiting for a document that another operation holds") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "Busy Part").at("doc_id");
    struct Close {
        const std::string& id;
        ~Close() { request_cancel = {}; try { doc_close(id); } catch (...) {} }
    } close{id};
    std::atomic<bool> held{false}, release{false};
    std::pair<std::atomic<bool>*, std::atomic<bool>*> flags{&held, &release};
    std::thread holder([&] {
        with_doc_lock_for_testing(id, [](void* context) {
            auto& f = *static_cast<std::pair<std::atomic<bool>*, std::atomic<bool>*>*>(context);
            f.first->store(true);
            for (int i = 0; i < 10000 && !f.second->load(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }, &flags);
    });
    while (!held.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    request_cancel = {[](void* user) {
        return std::chrono::steady_clock::now() >= *static_cast<decltype(until)*>(user) ? kRequestWaitedEnough : 0;
    }, &until, false};
    std::string code;
    try { doc_tree(id); } catch (const OpError& error) { code = error.code; }
    release.store(true);
    holder.join();
    CHECK(code == "doc_busy");
    // The time is up, but nothing holds the document now: the read goes through.
    CHECK_NOTHROW(doc_tree(id));
}

TEST_CASE("native path reuse, guarded save and in-place cached reload") {
    using namespace chudware::doc;
    const std::string seed = doc_new("part", "ReuseSeed").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (seed + "-path-reuse");
    std::filesystem::create_directories(dir);
    const auto path = dir / "source.step+";
    const auto alias = dir / "alias.step+";
    std::vector<std::string> ids{seed};
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string>& ids;
        ~Cleanup() {
            for (const auto& id : ids) try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, ids};
    doc_apply_ops(seed, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}, {"mode", "new"}}}}}}
    }), false);
    const json first_save = doc_save(seed, path.string());
    CHECK(first_save.at("saved_revision") == doc_tree(seed).at("revision"));
    REQUIRE(doc_close(seed));
    std::error_code link_error;
    std::filesystem::create_hard_link(path, alias, link_error);
    const std::string alternate = link_error ? path.string() : alias.string();
    std::promise<void> start;
    const std::shared_future<void> gate = start.get_future().share();
    std::vector<std::future<json>> opens;
    for (int i = 0; i < 8; ++i) {
        const std::string input = path.string();
        opens.push_back(std::async(std::launch::async, [gate, input] {
            gate.wait();
            return doc_open(input, false, false, false, true);
        }));
    }
    start.set_value();
    std::string shared;
    for (auto& future : opens) {
        const json opened = future.get();
        const std::string id = opened.at("doc_id");
        if (shared.empty()) { shared = id; ids.push_back(id); }
        CHECK(id == shared);
    }
    const json changed_meta = doc_set_meta(shared, "edited", true);
    const json reused = doc_open(alternate, false, false, false, true);
    CHECK(reused.at("reused") == true);
    CHECK(reused.at("doc_id") == shared);
    CHECK(reused.at("metadata_revision") == changed_meta.at("metadata_revision"));

    const std::string other = doc_new("part", "OtherWriter").at("doc_id");
    ids.push_back(other);
    doc_apply_ops(other, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 25.0}, {"width", 10.0}, {"height", 10.0}, {"mode", "new"}}}}}}
    }), false);
    const json refused = doc_save(other, path.string());
    CHECK(refused.at("ok") == false);
    CHECK(refused.at("code") == "path_bound_to_other_doc");
    CHECK(refused.at("other_doc_id") == shared);
    const long old_revision = doc_tree(shared).at("revision");
    const json forced = doc_save(other, path.string(), false, true);
    CHECK(forced.at("saved_revision") == doc_tree(other).at("revision"));
    const json stale = doc_reload(shared, old_revision + 1, -1);
    CHECK(stale.at("ok") == false);
    CHECK(stale.at("code") == "stale_revision");
    const json reloaded = doc_reload(shared);
    CHECK(reloaded.at("doc_id") == shared);
    CHECK(reloaded.at("revision").get<long>() > old_revision);
    CHECK(reloaded.at("warm") == true);
    CHECK(reloaded.at("cache").at("features_executed") == 0);
    CHECK(reloaded.at("volume").get<double>() == doctest::Approx(2500.0));
}

TEST_CASE("featureless studies and metadata survive recovery with correct undo") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "StudyOnly").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + "-study-recovery.step+");
    std::string recovered;
    struct Cleanup {
        std::string id;
        std::string& recovered;
        std::filesystem::path path;
        ~Cleanup() {
            try { if (!recovered.empty()) doc_close(recovered); } catch (...) {}
            try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{id, recovered, path};
    const json meta = doc_set_meta(id, "owner", "design");
    CHECK(meta.at("metadata_revision").get<long>() > 0);
    const json meta_only = doc_list();
    for (const auto& row : meta_only.at("docs"))
        if (row.value("doc_id", std::string()) == id) CHECK(row.at("empty") == false);
    const json renamed = doc_set_name(id, "  StudyOnlyRenamed  ");
    CHECK(renamed.at("metadata_revision").get<long>() > meta.at("metadata_revision").get<long>());
    const json same_name = doc_set_name(id, "StudyOnlyRenamed");
    CHECK(same_name.at("metadata_revision") == renamed.at("metadata_revision"));
    const json added = doc_sim_study_add(id, {{"name", "thermal"}, {"type", "thermal"}});
    const std::string study = added.at("study_id");
    bool found = false;
    const json listed = doc_list();
    for (const auto& row : listed.at("docs"))
        if (row.value("doc_id", std::string()) == id) {
            CHECK(row.at("empty") == false);
            found = true;
        }
    REQUIRE(found);
    const json snapshot = doc_save(id, path.string(), true);
    CHECK(snapshot.at("saved_revision") == added.at("revision"));
    CHECK(snapshot.at("cache").at("skipped_reason") == "empty_geometry");
    const json opened = doc_open(path.string(), false, true, true);
    recovered = opened.at("doc_id").get<std::string>();
    CHECK(doc_sim_study_list(recovered).at("studies").size() == 1);
    CHECK(doc_get_meta(recovered, "owner").at("value") == "design");
    doc_undo(id);
    CHECK(doc_sim_study_list(id).at("studies").empty());
    doc_redo(id);
    REQUIRE(doc_sim_study_list(id).at("studies").size() == 1);
    doc_sim_study_delete(id, study);
    CHECK(doc_sim_study_list(id).at("studies").empty());
    doc_undo(id);
    CHECK(doc_sim_study_list(id).at("studies").size() == 1);
}

TEST_CASE("a document closes while others are created and listed") {
    using namespace chudware::doc;
    std::atomic<bool> done{false};
    std::atomic<int> refused{0};
    std::thread reader([&] { while (!done.load()) doc_list(); });
    std::vector<std::thread> owners;
    for (int t = 0; t < 4; ++t)
        owners.emplace_back([&] {
            for (int i = 0; i < 300; ++i) {
                const std::string id = doc_new("part", "ClosedMeanwhile").at("doc_id");
                try { doc_close(id); }
                catch (const OpError&) { ++refused; }
            }
        });
    for (auto& owner : owners) owner.join();
    done.store(true);
    reader.join();
    CHECK(refused.load() == 0);
}

TEST_CASE("assembly recovery retains the captured unsaved source revision") {
    using namespace chudware::doc;
    const std::string part = doc_new("part", "RecoverySource").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (part + "-assembly-recovery");
    std::filesystem::create_directories(dir);
    const auto part_path = dir / "source.step+";
    const auto assembly_path = dir / "assembly.step+";
    const auto snapshot_path = dir / "snapshot.step+";
    std::vector<std::string> ids{part};
    auto close_when_idle = [](const std::string& id) {
        for (int attempt = 0; attempt < 3000; ++attempt) {
            try { return doc_close(id); }
            catch (const OpError& e) {
                if (e.code != "doc_busy") throw;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        return false;
    };
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string>& ids;
        const decltype(close_when_idle)& close;
        ~Cleanup() {
            for (const auto& id : ids) try { close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, ids, close_when_idle};
    const json built = doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}}
    }), false);
    const std::string feature = built.at("id_map").at("$0");
    doc_save(part, part_path.string());
    const std::string assembly = doc_new("assembly", "RecoveryAssembly", false, dir.string()).at("doc_id");
    ids.push_back(assembly);
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", "./source.step+"}}}, {"fixed", true}}
    }), false);
    doc_save(assembly, assembly_path.string());
    const json edited = doc_apply_ops(part, -1, json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 20.0}}}}
    }), false);
    doc_activate(assembly);
    const json snapshot = doc_save(assembly, snapshot_path.string(), true);
    REQUIRE(snapshot.at("cache").at("source_revisions").size() == 1);
    CHECK(snapshot.at("cache").at("source_revisions")[0].at("revision") == edited.at("revision"));
    CHECK(snapshot.at("cache").at("source_revisions")[0].at("solved") == true);
    REQUIRE(close_when_idle(assembly));
    REQUIRE(close_when_idle(part));
    const json opened = doc_open(snapshot_path.string(), false, true, true);
    const std::string restored = opened.at("doc_id");
    ids.push_back(restored);
    CHECK_MESSAGE(opened.at("cache_hit") == true, opened.dump());
    render::DocMesh mesh;
    std::string error;
    REQUIRE_MESSAGE(render::loadAicmFile(opened.at("tess").at("aicm_path"), mesh, error), error);
    REQUIRE(mesh.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(mesh.bodies[0], lo, hi);
    CHECK(hi[0] - lo[0] == doctest::Approx(20.0));
    const json bodies = doc_asm_world_bodies(restored, false, false);
    REQUIRE(bodies.at("bodies").size() == 1);
    CHECK(bodies.at("bodies")[0].at("bbox").at("size")[0].get<double>() ==
          doctest::Approx(20.0).epsilon(1e-5));
}

TEST_CASE("recovered native document binds only its original path and known disk stamp") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "RecoveryBound").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (id + "-recovery-binding");
    std::filesystem::create_directories(dir);
    const auto original = dir / "original.step+";
    const auto snapshot = dir / "snapshot.step+";
    std::vector<std::string> ids{id};
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string>& ids;
        ~Cleanup() {
            for (const auto& id : ids) try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, ids};
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}}
    }), false);
    const std::string feature = built.at("id_map").at("$0");
    doc_save(id, original.string());
    auto row_for = [](const std::string& doc_id) {
        const json list = doc_list();
        for (const auto& row : list.at("docs"))
            if (row.value("doc_id", std::string()) == doc_id) return row;
        return json();
    };
    const json base = row_for(id).at("file_stamp");
    REQUIRE(base.is_object());
    doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 15.0}}}}
    }), false);
    doc_save(id, snapshot.string(), true);
    const json collision = doc_open(snapshot.string(), false, true, true, false,
                                    original.string(), base);
    CHECK(collision.at("ok") == false);
    CHECK(collision.at("code") == "path_bound_to_other_doc");
    REQUIRE(doc_close(id));
    const json opened = doc_open(snapshot.string(), false, true, true, false,
                                 original.string(), base);
    const std::string restored = opened.at("doc_id");
    ids.push_back(restored);
    CHECK(opened.at("warm") == true);
    CHECK(opened.at("cache").at("features_executed") == 0);
    CHECK(row_for(restored).at("path") == original.string());
    CHECK(row_for(restored).at("file_stamp") == base);
    doc_save(restored, "");
    REQUIRE(doc_close(restored));
    const json old_base = doc_open(snapshot.string(), false, true, true, false,
                                   original.string(), base);
    const std::string conflict = old_base.at("doc_id");
    ids.push_back(conflict);
    CHECK(row_for(conflict).at("path") == original.string());
    CHECK(row_for(conflict).at("file_stamp").is_null());
    const json refused = doc_save(conflict, "");
    CHECK(refused.at("ok") == false);
    CHECK(refused.at("code") == "disk_changed");
    const json stale_consent = doc_save(conflict, "", false, false, true, base);
    CHECK(stale_consent.at("code") == "disk_changed");
    const json approved = doc_save(conflict, "", false, false, true, refused.at("observed_stamp"));
    CHECK(approved.at("saved_revision") == doc_tree(conflict).at("revision"));
    REQUIRE(std::filesystem::remove(original));
    const json recreated = doc_save(conflict, "");
    CHECK(recreated.at("saved_revision") == doc_tree(conflict).at("revision"));
    REQUIRE(std::filesystem::exists(original));
    // A changed bound file does not prevent saving to a different existing path.
    std::filesystem::remove(original);
    std::filesystem::copy_file(snapshot, original);
    const json save_as = doc_save(conflict, snapshot.string());
    CHECK(save_as.at("saved_revision") == doc_tree(conflict).at("revision"));
}

TEST_CASE("warm reopen re-meshes saved solved bodies when the display cache is absent") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "MeshBudget").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + "-mesh-budget.step+");
    std::string reopened;
    struct Cleanup {
        std::string id;
        std::string& reopened;
        std::filesystem::path path;
        ~Cleanup() {
            try { if (!reopened.empty()) doc_close(reopened); } catch (...) {}
            try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{id, reopened, path};
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 20.0}, {"height", 30.0}, {"mode", "new"}}}}}}
    }), false);
    doc_save(id, path.string());
    REQUIRE(doc_close(id));
    auto stored = stepplus_open(path.string());
    REQUIRE(stored.extra.erase("cache.aicm") == 1);
    REQUIRE(stored.extra.count("cache.ckpt") == 1);
    REQUIRE(stored.extra.count("cache.brep") == 1);
    stepplus_save(stored.doc, path.string(), stored.extra);
    const json opened = doc_open(path.string());
    reopened = opened.at("doc_id").get<std::string>();
    CHECK(opened.at("cache_hit") == false);
    CHECK(opened.at("warm") == true);
    CHECK(opened.at("cache").at("hydrated_from") == "cache.brep");
    CHECK(opened.at("cache").at("features_executed") == 0);
    CHECK(opened.at("volume").get<double>() == doctest::Approx(6000.0));
}

TEST_CASE("clean rebuild writes only guarded build state") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "RebuildWriteback").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + "-rebuild-writeback.step+");
    struct Cleanup {
        std::string id;
        std::filesystem::path path;
        ~Cleanup() {
            try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{id, path};
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}, {"mode", "new"}}}}}}
    }), false);
    doc_save(id, path.string());
    const json authored = stepplus_read_document(path.string());
    const json clean = doc_rebuild(id);
    CHECK(clean.at("cache").at("writeback").at("written") == true);
    CHECK(stepplus_read_document(path.string()) == authored);
    const auto stamp = stepplus_file_stamp(path.string());
    doc_set_meta(id, "human_edit", true);
    const json dirty = doc_rebuild(id);
    CHECK_FALSE(dirty.contains("cache"));
    CHECK(stepplus_file_stamp(path.string()) == stamp);
    CHECK(stepplus_read_document(path.string()) == authored);
}


// ---------------------------------------------------------------------------------------
// Op validation and the exact basis. The metadata / edit ops used to default every missing
// or mistyped field and answer ok having done nothing (or the opposite of what was asked);
// they now refuse with an OpError and leave the document untouched. The ops reply also
// carries a B-rep-exact basis, because the triangulated `volume` cannot resolve a small edit.
namespace {

using chudware::doc::OpError;

struct OpvPart {
    std::string id;
    std::string box;
    json built;
    explicit OpvPart(const char* name) {
        using namespace chudware::doc;
        id = doc_new("part", name).at("doc_id").get<std::string>();
        built = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Stock"},
                {"params", {{"length", 40}, {"width", 30}, {"height", 20},
                            {"centered", false}, {"at", {0, 0, 0}}}}}}},
        }), false);
        REQUIRE(built.at("rebuild").at("ok").get<bool>());
        box = built.at("id_map").at("$0").get<std::string>();
    }
    ~OpvPart() {
        try { chudware::doc::doc_close(id); } catch (...) {}
    }
    json tree() const { return chudware::doc::doc_tree(id).at("tree"); }
    // Keep the tree alive while iterating its features: tree().at(...) would
    // otherwise refer to a subobject of a destroyed temporary.
    json feature(const std::string& fid) const {
        const json t = tree();
        for (const json& f : t.at("features"))
            if (f.at("id") == fid) return f;
        return json();
    }
    std::vector<std::string> order() const {
        std::vector<std::string> ids;
        const json t = tree();
        for (const json& f : t.at("features")) ids.push_back(f.at("id").get<std::string>());
        return ids;
    }
    json apply(const json& ops, bool with_tess = true) const {
        return chudware::doc::doc_apply_ops(id, -1, ops, false, with_tess);
    }
    // The op is refused with an OpError and the document (revision included) is untouched.
    std::string refused(const json& op) const {
        const json before = chudware::doc::doc_tree(id);
        std::string message;
        try {
            apply(json::array({op}));
            FAIL_CHECK("op was accepted: " << op.dump());
        } catch (const OpError& e) {
            message = e.what();
        }
        CHECK(chudware::doc::doc_tree(id) == before);
        return message;
    }
};

}  // namespace

TEST_CASE("set_suppressed needs a boolean value and never defaults to unsuppress") {
    OpvPart p("OpvSuppress");
    p.apply(json::array({{{"op", "set_suppressed"}, {"id", p.box}, {"value", true}}}));
    CHECK(p.feature(p.box).at("suppressed") == true);
    // Each of these used to UNSUPPRESS the feature and answer ok.
    p.refused({{"op", "set_suppressed"}, {"id", p.box}});
    p.refused({{"op", "set_suppressed"}, {"id", p.box}, {"suppressed", false}});
    p.refused({{"op", "set_suppressed"}, {"id", p.box}, {"value", "false"}});
    p.refused({{"op", "set_suppressed"}, {"value", false}});
    CHECK(p.feature(p.box).at("suppressed") == true);
    p.apply(json::array({{{"op", "set_suppressed"}, {"id", p.box}, {"value", false}}}));
    CHECK(p.feature(p.box).at("suppressed") == false);
}

TEST_CASE("edit_feature refuses op-level keys it would silently drop") {
    OpvPart p("OpvEditStray");
    const json edit = {{"op", "edit_feature"}, {"id", p.box}, {"params", {{"height", 25}}}};
    for (const json& stray : {json{{"radius", 5}}, json{{"suppressed", true}},
                              json{{"before", p.box}}, json{{"after", p.box}},
                              json{{"type", "cylinder"}}, json{{"length", 50}}}) {
        json op = edit;
        op.update(stray);
        const std::string message = p.refused(op);
        CHECK(message.find(stray.begin().key()) != std::string::npos);
    }
    p.refused({{"op", "edit_feature"}, {"id", p.box}, {"params", "height=25"}});
    p.refused({{"op", "edit_feature"}, {"id", p.box}, {"name", 7}});
    // A `type` that only restates the feature is harmless; params/refs/name still apply.
    p.apply(json::array({{{"op", "edit_feature"}, {"id", p.box}, {"type", "box"},
                          {"name", "Renamed"}, {"params", {{"height", 25}}}}}));
    CHECK(p.feature(p.box).at("name") == "Renamed");
}

TEST_CASE("add_feature and reorder_feature honour an op-level after anchor") {
    OpvPart p("OpvAfter");
    auto block = [](const char* name, double x) -> json {
        return {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", name},
            {"params", {{"length", 10}, {"width", 10}, {"height", 10},
                        {"at", {x, 0, 0}}, {"mode", "new"}}}}}};
    };
    const json two = p.apply(json::array({block("A", 100), block("B", 200)}));
    const std::string a = two.at("id_map").at("$0"), b = two.at("id_map").at("$1");
    using Order = std::vector<std::string>;
    CHECK(p.order() == Order{p.box, a, b});

    json add_c = block("C", 300);
    add_c["after"] = p.box;
    const json with_c = p.apply(json::array({add_c}));
    const std::string c = with_c.at("id_map").at("$0");
    CHECK(p.order() == Order{p.box, c, a, b});

    p.apply(json::array({{{"op", "reorder_feature"}, {"id", b}, {"after", p.box}}}));
    CHECK(p.order() == Order{p.box, b, c, a});
    p.apply(json::array({{{"op", "reorder_feature"}, {"id", a}, {"before", b}}}));
    CHECK(p.order() == Order{p.box, a, b, c});

    // Two anchors, or an anchor that names no other feature, used to append silently.
    json both = block("D", 400);
    both["before"] = p.box;
    both["after"] = p.box;
    p.refused(both);
    json missing = block("D", 400);
    missing["after"] = "f999";
    p.refused(missing);
    p.refused({{"op", "reorder_feature"}, {"id", a}, {"after", "f999"}});
    p.refused({{"op", "reorder_feature"}, {"id", a}, {"after", a}});
    CHECK(p.order() == Order{p.box, a, b, c});
}

TEST_CASE("set_appearance refuses input it cannot apply instead of leaking or ignoring it") {
    OpvPart p("OpvAppearance");
    const json base = {{"op", "set_appearance"}, {"id", "b1"}};
    auto with = [&](const json& extra) {
        json op = base;
        op.update(extra);
        return op;
    };
    p.refused(with({{"color", "#ff0000"}}));                         // ignored before
    p.refused(with({{"color", {1, 0}}}));
    p.refused(with({{"color", {1, 0, 0, 1}}}));
    p.refused(with({{"color", {1, 0, "x"}}}));                       // raw type_error before
    p.refused(with({{"color", {1, 0, 0}}, {"metallic", "shiny"}}));
    p.refused(with({{"roughness", true}}));
    p.refused(base);                                                 // sets nothing
    p.refused({{"op", "set_appearance"}, {"color", {1, 0, 0}}});    // no body id
    p.apply(json::array({with({{"color", {2.0, 0.5, -1.0}}, {"metallic", 0.3}})}));
    CHECK(p.tree().at("appearances").at("b1") ==
          json{{"color", {1.0, 0.5, 0.0}}, {"metallic", 0.3}});
    p.apply(json::array({with({{"color", nullptr}})}));
    CHECK_FALSE(p.tree().contains("appearances"));
}

TEST_CASE("rename, eq_set, eq_delete, set_units and set_material refuse bad input") {
    OpvPart p("OpvMetadata");
    auto global_names = [&] {
        std::vector<std::string> names;
        const json t = p.tree();
        if (t.contains("equations"))
            for (const json& g : t.at("equations").at("globals"))
                names.push_back(g.at("name").get<std::string>());
        return names;
    };

    p.refused({{"op", "rename"}, {"id", p.box}});
    p.refused({{"op", "rename"}, {"id", p.box}, {"name", ""}});
    p.refused({{"op", "rename"}, {"id", p.box}, {"name", 42}});
    p.refused({{"op", "rename"}, {"name", "Base"}});
    p.apply(json::array({{{"op", "rename"}, {"id", p.box}, {"name", "Base"}}}));
    CHECK(p.feature(p.box).at("name") == "Base");

    p.refused({{"op", "eq_set"}, {"name", ""}, {"expr", "1"}});
    p.refused({{"op", "eq_set"}, {"name", 7}, {"expr", "1"}});
    p.refused({{"op", "eq_set"}, {"name", "W"}});
    p.refused({{"op", "eq_set"}, {"name", "W"}, {"expr", true}});
    p.refused({{"op", "eq_set"}, {"name", "W"}, {"expr", ""}});
    p.apply(json::array({{{"op", "eq_set"}, {"name", "W"}, {"expr", "10"}},
                         {{"op", "eq_set"}, {"name", "D"}, {"expr", 12.5}}}));
    CHECK(global_names() == std::vector<std::string>{"W", "D"});
    CHECK(p.tree().at("equations").at("globals")[1].at("expr") == "12.5");
    p.refused({{"op", "eq_delete"}, {"name", "Missing"}});
    p.refused({{"op", "eq_delete"}});
    p.apply(json::array({{{"op", "eq_delete"}, {"name", "W"}}}));
    CHECK(global_names() == std::vector<std::string>{"D"});

    p.refused({{"op", "set_units"}});
    p.refused({{"op", "set_units"}, {"system", "mm"}});
    p.refused({{"op", "set_units"}, {"system", "IPS"}, {"units", "in"}});
    p.apply(json::array({{{"op", "set_units"}, {"system", "IPS"}}}));
    CHECK(p.tree().at("units").at("system") == "IPS");
    p.apply(json::array({{{"op", "set_units"}, {"system", "MMGS"}}}));
    CHECK(p.tree().at("units").at("system") == "MMGS");

    p.refused({{"op", "set_material"}, {"key", "unobtanium-9000"}});
    p.refused({{"op", "set_material"}, {"id", "b1"}, {"key", "unobtanium-9000"}});
    p.refused({{"op", "set_material"}});
    p.refused({{"op", "set_material"}, {"key", 7}});
    p.refused({{"op", "set_material"}, {"key", "alu_6061"}, {"colour", "red"}});
    p.refused({{"op", "set_material"}, {"key", "alu_6061"}, {"identity_only", "yes"}});
    p.apply(json::array({{{"op", "set_material"}, {"key", "steel_1045"}}}));
    CHECK(p.tree().at("material") == json{{"key", "steel_1045"}});
    // A designation the registry lacks is stored only when the caller says so.
    p.apply(json::array({{{"op", "set_material"}, {"key", "unobtanium-9000"},
                          {"identity_only", true}}}));
    CHECK(p.tree().at("material") == json{{"key", "unobtanium-9000"}});
}

TEST_CASE("a global equation that cannot evaluate is reported in the reply, not swallowed") {
    OpvPart p("OpvBadGlobal");
    const json reply = p.apply(json::array({
        {{"op", "eq_set"}, {"name", "Broken"}, {"expr", "1/0"}},
        {{"op", "eq_set"}, {"name", "Fine"}, {"expr", "2*3"}},
    }));
    CHECK(reply.at("rebuild").at("ok").get<bool>());  // a warning, not a failed build
    REQUIRE(reply.contains("equation_errors"));
    REQUIRE(reply.at("equation_errors").size() == 1);
    CHECK(reply.at("equation_errors")[0].at("name") == "Broken");
    CHECK(reply.at("equation_errors")[0].at("expr") == "1/0");
    REQUIRE(reply.at("warnings").is_array());
    CHECK(std::any_of(reply.at("warnings").begin(), reply.at("warnings").end(), [](const json& w) {
        return w.is_string() && w.get<std::string>().rfind("equation_unevaluated", 0) == 0;
    }));
    const json fixed = p.apply(json::array({{{"op", "eq_set"}, {"name", "Broken"}, {"expr", "4"}}}));
    CHECK_FALSE(fixed.contains("equation_errors"));
}

TEST_CASE("opens and imports skip exact statistics on request, and saves never force them") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "OpenWithoutExact").at("doc_id");
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 20.0}, {"height", 30.0}, {"mode", "new"}}}}}}
    }), false, /*with_tess=*/true, /*reject_unknown=*/true, /*sketch_session=*/0,
        /*with_exact=*/false);
    REQUIRE(built.at("rebuild").at("ok").get<bool>());
    CHECK_FALSE(built.contains("exact"));
    const auto root = std::filesystem::temp_directory_path();
    const std::string token = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto path = root / ("chudware-open-without-exact-" + token + ".step+");
    const auto cold = root / ("chudware-open-without-exact-cold-" + token + ".step+");
    doc_save(id, path.string());
    const auto step = root / ("chudware-open-without-exact-" + token + ".step");
    doc_export_step(id, step.string());
    doc_close(id);
    const json lean_import = doc_import_file(step.string(), "", false, "", {{"with_exact", false}});
    CHECK_FALSE(lean_import.contains("exact"));
    doc_close(lean_import.at("doc_id").get<std::string>());
    const json full_import = doc_import_file(step.string(), "", false, "");
    REQUIRE(full_import.contains("exact"));
    CHECK(full_import.at("exact").at("volume_mm3").get<double>() == doctest::Approx(6000.0));
    doc_close(full_import.at("doc_id").get<std::string>());
    std::filesystem::remove(step);
    // Nothing had computed the statistics, so the save did not pay for them.
    auto saved = stepplus_open(path.string());
    REQUIRE(saved.extra.count("cache.json") == 1);
    CHECK_FALSE(json::parse(saved.extra.at("cache.json")).at("response").contains("exact"));

    // A warm open that opts out carries none; one that asks gets them from the hydrated bodies.
    const json lean = doc_open(path.string(), false, false, false, false, {}, nullptr, {},
                               /*with_exact=*/false);
    CHECK_MESSAGE(lean.at("cache_hit") == true, lean.dump());
    CHECK_FALSE(lean.contains("exact"));
    doc_close(lean.at("doc_id").get<std::string>());
    const json full = doc_open(path.string());
    CHECK_MESSAGE(full.at("cache_hit") == true, full.dump());
    REQUIRE(full.contains("exact"));
    CHECK(full.at("exact").at("volume_mm3").get<double>() == doctest::Approx(6000.0));
    CHECK(full.at("exact").at("face_count") == 6);
    doc_close(full.at("doc_id").get<std::string>());

    // A cold open that opts out rebuilds, writes its cache back, and still skips them.
    for (const char* name : {"cache.json", "cache.aicm", "cache.brep", "cache.ckpt"})
        saved.extra.erase(name);
    stepplus_save(saved.doc, cold.string(), saved.extra);
    const json rebuilt = doc_open(cold.string(), false, false, false, false, {}, nullptr, {},
                                  /*with_exact=*/false);
    CHECK(rebuilt.at("cache_hit") == false);
    CHECK_FALSE(rebuilt.contains("exact"));
    CHECK(rebuilt.at("cache").at("writeback").at("reason") == "scheduled");
    drain_background_tasks();
    auto written = stepplus_open(cold.string());
    REQUIRE(written.extra.count("cache.json") == 1);
    CHECK_FALSE(json::parse(written.extra.at("cache.json")).at("response").contains("exact"));
    doc_close(rebuilt.at("doc_id").get<std::string>());
    std::filesystem::remove(path);
    std::filesystem::remove(cold);
}

TEST_CASE("the ops reply carries B-rep-exact volume and bounds that resolve a small fillet") {
    using namespace chudware::doc;
    OpvPart p("OpvExact");
    REQUIRE(p.built.contains("exact"));
    const json& exact = p.built.at("exact");
    CHECK(exact.at("basis") == "brep_exact");
    CHECK(std::abs(exact.at("volume_mm3").get<double>() - 24000.0) < 1e-6);
    const json& size = exact.at("bbox").at("size");
    CHECK(std::abs(size[0].get<double>() - 40.0) < 1e-6);
    CHECK(std::abs(size[1].get<double>() - 30.0) < 1e-6);
    CHECK(std::abs(size[2].get<double>() - 20.0) < 1e-6);
    CHECK(exact.at("face_count") == 6);
    CHECK(exact.at("solid_count") == 1);

    // A 0.2 mm round on one 30 mm edge removes (1 - pi/4) r^2 L = 0.2575 mm^3 — far below the
    // display triangulation's error on a 24000 mm^3 body, but exact on the B-rep basis.
    const json edge = {{"kind", "edge"}, {"centroid", {40, 15, 20}},
                       {"surf", "line"}, {"axis", {0, 1, 0}}};
    const json rounded = p.apply(json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "Edge"},
            {"params", {{"radius", 0.2}}}, {"refs", {{"edges", json::array({edge})}}}}}},
    }));
    REQUIRE(rounded.at("rebuild").at("ok").get<bool>());
    const double removed = (1.0 - M_PI / 4.0) * 0.2 * 0.2 * 30.0;
    const double delta = 24000.0 - rounded.at("exact").at("volume_mm3").get<double>();
    CHECK(delta == doctest::Approx(removed).epsilon(1e-4));
    CHECK(rounded.at("exact").at("face_count") == 7);

    // doc_activate serves the retained compile with the same basis.
    CHECK(doc_activate(p.id).at("exact") == rounded.at("exact"));
    // Replies that skip tessellation do not pay for it.
    const json lean = p.apply(json::array({{{"op", "rename"}, {"id", p.box}, {"name", "Lean"}}}),
                              /*with_tess=*/false);
    CHECK_FALSE(lean.contains("exact"));
}

TEST_CASE("exact bounds follow bodies that are added, moved and deleted beside unchanged ones") {
    using namespace chudware::doc;
    OpvPart p("OpvBounds");  // a 40 x 30 x 20 box from the origin
    const auto spans = [](const json& reply, double x0, double x1, double z1) {
        const json& box = reply.at("exact").at("bbox");
        CHECK(box.at("min")[0].get<double>() == doctest::Approx(x0));
        CHECK(box.at("max")[0].get<double>() == doctest::Approx(x1));
        CHECK(box.at("max")[2].get<double>() == doctest::Approx(z1));
    };
    const auto added = [&](double x, double height) {
        return p.apply(json::array({{{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", height}, {"mode", "new"},
                        {"centered", false}, {"at", {x, 0.0, 0.0}}}}}}}}));
    };
    const json low = added(-50, 50);
    spans(low, -50, 40, 50);
    const json high = added(100, 5);
    spans(high, -50, 110, 50);
    const std::string last = high.at("id_map").begin().value();
    spans(p.apply(json::array({{{"op", "edit_feature"}, {"id", last},
                                {"params", {{"at", {200.0, 0.0, 0.0}}}}}})), -50, 210, 50);
    // The last body now takes the place of the deleted one.
    const std::string middle = low.at("id_map").begin().value();
    spans(p.apply(json::array({{{"op", "delete_feature"}, {"id", middle}}})), 0, 210, 20);
    spans(doc_undo(p.id), -50, 210, 50);
}

TEST_CASE("the ops reply flags a BRepCheck-invalid body in exact.invalid_bodies") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    OpvPart p("OpvInvalidBody");
    CHECK(p.built.at("exact").at("invalid_bodies").empty());  // a sound box is clean

    // A figure-eight prism: its crossing side faces make a SOLID that imports (the import
    // feature does not validate) but fails BRepCheck. This is a public-op construction, not
    // a test hook: add_feature{import} of a .brep.
    BRepBuilderAPI_MakePolygon bowtie;
    bowtie.Add(gp_Pnt(100.0, 0.0, 0.0));
    bowtie.Add(gp_Pnt(140.0, 20.0, 0.0));
    bowtie.Add(gp_Pnt(140.0, 0.0, 0.0));
    bowtie.Add(gp_Pnt(100.0, 5.0, 0.0));
    bowtie.Close();
    REQUIRE(bowtie.IsDone());
    const TopoDS_Shape folded = BRepPrimAPI_MakePrism(
        BRepBuilderAPI_MakeFace(bowtie.Wire()).Face(), gp_Vec(0.0, 0.0, 10.0)).Shape();
    REQUIRE_FALSE(folded.IsNull());
    REQUIRE_FALSE(BRepCheck_Analyzer(folded).IsValid());
    const fs::path brep_path = fs::temp_directory_path() / "chudware_exact_invalid_body.brep";
    REQUIRE(BRepTools::Write(folded, brep_path.string().c_str()));

    const json reply = p.apply(json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "import"}, {"name", "Folded"},
            {"params", {{"source_path", brep_path.string()}, {"format", "brep"}}}}}},
    }));
    std::error_code ec;
    fs::remove(brep_path, ec);
    REQUIRE(reply.at("rebuild").at("ok").get<bool>());
    const json& bad = reply.at("exact").at("invalid_bodies");
    REQUIRE(bad.is_array());
    REQUIRE(bad.size() == 1);
    const std::size_t index = bad[0].get<std::size_t>();
    CHECK(reply.at("exact").at("solid_count").get<int>() == 2);  // box + folded prism
    CHECK(index < 2);

    // A boss away from the crossing brings only sound faces, but the body it joins stays bad,
    // whether the boss is new or edited.
    const json grown = p.apply(json::array({{{"op", "add_feature"}, {"feature", {{"type", "box"},
        {"params", {{"length", 10.0}, {"width", 6.0}, {"height", 4.0}, {"mode", "boss"},
                    {"centered", false}, {"at", {135.0, 6.0, 3.0}}}}}}}}));
    REQUIRE(grown.at("rebuild").at("ok").get<bool>());
    CHECK(grown.at("exact").at("solid_count").get<int>() == 2);
    CHECK(grown.at("exact").at("invalid_bodies").size() == 1);
    const std::string boss = grown.at("id_map").at("$0").get<std::string>();
    const json longer = p.apply(json::array({{{"op", "edit_feature"}, {"id", boss},
                                              {"params", {{"length", 12.0}}}}}));
    CHECK(longer.at("exact").at("invalid_bodies").size() == 1);
    p.apply(json::array({{{"op", "delete_feature"}, {"id", boss}}}));

    // Removing the offender clears the flag (the pass is per compile result, not sticky).
    const json cleared = p.apply(json::array({{{"op", "delete_feature"},
        {"id", reply.at("id_map").at("$0").get<std::string>()}}}));
    CHECK(cleared.at("exact").at("invalid_bodies").empty());
}

TEST_CASE("a fillet radius the geometry cannot take is reported as an auto-adjustment") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "OpvFilletAdjust").at("doc_id").get<std::string>();
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Strip"},
            {"params", {{"length", 40}, {"width", 0.7}, {"height", 20},
                        {"centered", false}, {"at", {0, 0, 0}}}}}}},
    }), false);
    REQUIRE(built.at("rebuild").at("ok").get<bool>());
    const double requested = 3.0;
    const json edge = {{"kind", "edge"}, {"centroid", {20, 0, 20}},
                       {"surf", "line"}, {"axis", {1, 0, 0}}};
    const json reply = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "Round"},
            {"params", {{"radius", requested}}}, {"refs", {{"edges", json::array({edge})}}}}}},
    }), false);
    const json& rows = reply.at("rebuild").at("feature_status");
    const json& row = rows.at(rows.size() - 1);
    REQUIRE_MESSAGE(row.value("ok", false), row.dump());
    const json& fil = row.at("data").at("fillet");
    CHECK(fil.at("adjustment") != "none");
    CHECK(fil.at("requested").at("radius") == requested);
    const double applied = fil.at("effective").at("radius").get<double>();
    CHECK(applied > 0.0);
    CHECK(applied < 0.7);  // the strip is 0.7 mm thick
    CHECK((requested - applied) / requested > 0.5);  // the >50% "RADIUS CHANGED" regime
    try { doc_close(id); } catch (...) {}
}

TEST_CASE("closed feature parameter vocabularies reject unread keys")
{
    using namespace chudware::doc;
    const auto schemas = feature_param_keys();
    REQUIRE(!schemas.empty());
    for (const auto& [type, keys] : schemas) {
        INFO(type);
        CHECK(unknown_feature_params(type, json::object()).empty());
        CHECK_FALSE(unknown_feature_params(type, json{{"invented_parameter_xyz", 1}}).empty());
        for (const auto& key : keys)
            CHECK(unknown_feature_params(type, json{{key, 1}}).empty());
    }
}

TEST_CASE("saved SCAD features tolerate legacy params while new mutations reject them") {
    using namespace chudware::doc;
    const json params = {{"source", "cube(1);"}, {"legacy_unused", 7}};
    const json doc = {
        {"schema", "aicad.part/1"}, {"id", "doc1"}, {"name", "Legacy SCAD"},
        {"units", {{"system", "MMGS"}}},
        {"features", json::array({json{{"id", "f1"}, {"type", "scad"}, {"name", "SCAD"},
                                       {"suppressed", false}, {"params", params}, {"refs", json::object()}}})}
    };
    const auto errors = validate_document(doc);
    for (const auto& error : errors) MESSAGE(error);
    CHECK(errors.empty());
    CHECK_FALSE(unknown_feature_params("scad", params).empty());

    OpvPart p("UnknownScadParam");
    const std::string message = p.refused(
        {{"op", "add_feature"}, {"feature", {{"type", "scad"}, {"params", params}}}});
    CHECK(message.find("legacy_unused") != std::string::npos);
}

TEST_CASE("GUI legacy feature keys remain editable while agent mutations reject them") {
    using namespace chudware::doc;
    OpvPart p("FeatureKeyOrigin");
    const json edit = {{"op", "edit_feature"}, {"id", p.box},
                       {"params", {{"legacy_unused", 7}}}};
    const json gui = doc_apply_ops(p.id, -1, json::array({edit}), false,
                                   /*with_tess=*/false, /*reject_unknown=*/false);
    CHECK(gui.at("rebuild").at("ok").get<bool>());
    CHECK(p.feature(p.box).at("params").at("legacy_unused") == 7);
    const std::string message = p.refused(edit);
    CHECK(message.find("legacy_unused") != std::string::npos);

    const json ref_edit = {{"op", "edit_feature"}, {"id", p.box},
                           {"refs", {{"legacy_slot", "axis.x"}}}};
    const json gui_ref = doc_apply_ops(p.id, -1, json::array({ref_edit}), false,
                                       /*with_tess=*/false, /*reject_unknown=*/false);
    CHECK(gui_ref.at("rebuild").at("ok").get<bool>());
    const std::string ref_message = p.refused(ref_edit);
    CHECK(ref_message.find("legacy_slot") != std::string::npos);
}

TEST_CASE("thread start reference is an allowed reference slot") {
    using namespace chudware::doc;
    const json doc = {
        {"schema", "aicad.part/1"}, {"id", "doc1"}, {"name", "Thread refs"},
        {"units", {{"system", "MMGS"}}},
        {"features", json::array({json{
            {"id", "f1"}, {"type", "thread"}, {"name", "Thread"}, {"suppressed", false},
            {"params", json::object()},
            {"refs", {{"target_face", {{"kind", "face"}, {"surf", "cylinder"}}},
                      {"from", "plane.top"}}}
        }})}
    };
    const auto errors = validate_document(doc);
    for (const auto& error : errors)
        CHECK(error.find("unknown ref slot for thread") == std::string::npos);
}

TEST_CASE("complex feature reader parameters remain accepted by mutation validation") {
    using namespace chudware::doc;
    const std::map<std::string, std::vector<std::string>> consumed = {
        {"extrude", {"depth", "end", "flip", "draft", "draft_outward", "depth2", "end2"}},
        {"hole", {"style", "end", "depth", "diameter", "cbore_d", "cbore_depth",
                  "csink_d", "csink_angle", "world_points"}},
        {"thread", {"size", "major_dia", "pitch", "length", "starts", "handedness",
                    "style", "form", "turns", "flip"}},
        {"sm_edge_flange", {"angle", "length", "radius", "k_factor", "position", "flip"}},
        {"weld_member", {"profile", "size", "thickness", "w", "h", "od", "leg", "tw", "tf",
                         "justify", "angle", "trim_corners", "joint"}},
        {"linear_pattern", {"count1", "spacing1", "count2", "spacing2", "seed"}},
    };
    for (const auto& [type, keys] : consumed) {
        for (const auto& key : keys) {
            INFO(type << "." << key);
            CHECK(unknown_feature_params(type, json{{key, 1}}).empty());
        }
    }
}

// ---------------------------------------------------------------- HERC rover audit (body addressing)
namespace {
json herc_feat(const char* id, const char* type, json params, json refs = json::object()) {
    return json{{"id", id}, {"type", type}, {"name", id}, {"suppressed", false},
                {"params", std::move(params)}, {"refs", std::move(refs)}};
}
json herc_doc(json feats) {
    return json{{"schema", "aicad.part/1"}, {"id", "doc1"}, {"name", "Herc"},
                {"units", {{"system", "MMGS"}}}, {"features", std::move(feats)}};
}
const chudware::doc::FeatureStatus* herc_status(const CompileResult& r, const std::string& id) {
    for (const auto& s : r.statuses)
        if (s.id == id) return &s;
    return nullptr;
}
}  // namespace

TEST_CASE("transform names the live owner of a consumed body and lists live bodies") {
    // f2 fuses into f1 (default merge), consuming it: f1's live owner is f2.
    const json doc = herc_doc(json::array({
        herc_feat("f1", "box", {{"length", 20}, {"width", 20}, {"height", 20}}),
        herc_feat("f2", "box", {{"length", 20}, {"width", 20}, {"height", 20},
                                {"at", {10, 0, 0}}}),
        herc_feat("f3", "transform", {{"body", "f1"}, {"translate", {0, 0, 50}}}),
    }));
    const CompileResult r = compile_document(doc, json::object());
    const auto* st = herc_status(r, "f3");
    REQUIRE(st);
    CHECK_FALSE(st->ok);
    INFO(st->error);
    CHECK(st->error.find("live body owner 'f2'") != std::string::npos);
    CHECK(st->error.find("params.body:\"f2\"") != std::string::npos);

    json bad = doc;
    bad["features"][2]["params"]["body"] = "b1";
    const CompileResult rb = compile_document(bad, json::object());
    const auto* sb = herc_status(rb, "f3");
    REQUIRE(sb);
    CHECK_FALSE(sb->ok);
    INFO(sb->error);
    CHECK(sb->error.find("not a feature id") != std::string::npos);
    CHECK(sb->error.find("Live bodies (newest first): 'f2'") != std::string::npos);
}

TEST_CASE("refs.body on transform points at params.body") {
    const json doc = herc_doc(json::array({
        herc_feat("f1", "box", {{"length", 20}, {"width", 20}, {"height", 20}}),
        herc_feat("f2", "transform", {{"translate", {5, 0, 0}}}, {{"body", "f1"}}),
    }));
    const auto errs = chudware::doc::validate_document(doc);
    bool hinted = false;
    for (const auto& e : errs)
        if (e.find("transform takes no refs") != std::string::npos &&
            e.find("put it in params.body") != std::string::npos)
            hinted = true;
    CHECK(hinted);
}

TEST_CASE("cut warnings: another body in the tool's path, explicit cut target, splits") {
    // Two separate cubes on X; a long X-axis rod cut passes through both.
    auto two_cubes_and_rod = [](json rod_extra) {
        json rod = {{"radius", 2}, {"height", 100}, {"axis", {1, 0, 0}}, {"at", {20, 0, 0}},
                    {"mode", "cut"}};
        for (auto it = rod_extra.begin(); it != rod_extra.end(); ++it) rod[it.key()] = it.value();
        return herc_doc(json::array({
            herc_feat("f1", "box", {{"length", 20}, {"width", 20}, {"height", 20}}),
            herc_feat("f2", "box", {{"length", 20}, {"width", 20}, {"height", 20},
                                    {"at", {40, 0, 0}}, {"merge", false}}),
            herc_feat("f3", "cylinder", rod),
        }));
    };
    {
        const CompileResult r = compile_document(two_cubes_and_rod(json::object()),
                                                 json::object());
        const auto* st = herc_status(r, "f3");
        REQUIRE(st);
        REQUIRE_MESSAGE(st->ok, st->error);
        INFO(st->warning);
        CHECK(st->warning.find("passes through live body 'f1'") != std::string::npos);
    }
    {
        const CompileResult r = compile_document(two_cubes_and_rod({{"body", "f1"}}),
                                                 json::object());
        const auto* st = herc_status(r, "f3");
        REQUIRE(st);
        REQUIRE_MESSAGE(st->ok, st->error);
        INFO(st->warning);
        CHECK(st->warning.find("passes through live body 'f2'") != std::string::npos);
        CHECK(r.body_count == 2);
    }
    {
        const CompileResult r = compile_document(two_cubes_and_rod({{"body", "f9"}}),
                                                 json::object());
        const auto* st = herc_status(r, "f3");
        REQUIRE(st);
        CHECK_FALSE(st->ok);
        CHECK(st->error.find("is not a live body") != std::string::npos);
    }
    {
        // A slab through the middle of a bar divides it into two solids.
        const json doc = herc_doc(json::array({
            herc_feat("f1", "box", {{"length", 40}, {"width", 10}, {"height", 10}}),
            herc_feat("f2", "box", {{"length", 2}, {"width", 50}, {"height", 50},
                                    {"mode", "cut"}}),
        }));
        const CompileResult r = compile_document(doc, json::object());
        const auto* st = herc_status(r, "f2");
        REQUIRE(st);
        REQUIRE_MESSAGE(st->ok, st->error);
        INFO(st->warning);
        CHECK(st->warning.find("cut split body 'f1' into 2") != std::string::npos);
    }
}

TEST_CASE("a chain of cuts measures each body's exact volume once") {
    constexpr int kCuts = 8;
    json features = json::array(
        {herc_feat("f0", "box", {{"length", 100}, {"width", 20}, {"height", 10}})});
    for (int i = 0; i < kCuts; ++i)
        features.push_back(herc_feat(("c" + std::to_string(i)).c_str(), "cylinder",
                                     {{"radius", 2}, {"height", 30},
                                      {"at", {-42 + 12 * i, 0, 0}}, {"mode", "cut"}}));
    const auto integrals = [] {
        return chudware::doc::compile_cache_stats()
            .at("volume_integrals").get<long long>();
    };
    const long long before = integrals();
    const CompileResult r = compile_document(herc_doc(features), json::object());
    const long long measured = integrals() - before;
    REQUIRE(r.ok);
    MESSAGE("exact volume integrals for ", kCuts, " cuts: ", measured);
    // The box, then each cut's tool and result. A cut's target is the previous result.
    CHECK(measured == 1 + 2 * kCuts);

    GProp_GProps props;
    BRepGProp::VolumeProperties(r.shapes.at(0), props);
    CHECK(props.Mass() == doctest::Approx(100.0 * 20.0 * 10.0 - kCuts * M_PI * 4.0 * 10.0)
                              .epsilon(1e-9));
    for (const auto& st : r.statuses) CHECK(st.warning.empty());
}

TEST_CASE("an appended cut reuses the previous compile's exact volume of its target") {
    json features = json::array(
        {herc_feat("f0", "box", {{"length", 100}, {"width", 20}, {"height", 10}}),
         herc_feat("c0", "cylinder", {{"radius", 2}, {"height", 30}, {"at", {-30, 0, 0}},
                                      {"mode", "cut"}})});
    const auto integrals = [] {
        return chudware::doc::compile_cache_stats()
            .at("volume_integrals").get<long long>();
    };
    auto cache = chudware::doc::make_compile_cache();
    REQUIRE(compile_document(herc_doc(features), json::object(), cache.get()).ok);
    features.push_back(herc_feat("c1", "cylinder", {{"radius", 2}, {"height", 30},
                                                    {"at", {30, 0, 0}}, {"mode", "cut"}}));
    const long long before = integrals();
    const CompileResult r = compile_document(herc_doc(features), json::object(), cache.get());
    REQUIRE(r.ok);
    // Only the new tool and the new result: the target is the last compile's result.
    CHECK(integrals() - before == 2);
    CHECK(r.volume == doctest::Approx(100.0 * 20.0 * 10.0 - 2 * M_PI * 4.0 * 10.0));
}

TEST_CASE("a rejected batch names the edited feature that broke a downstream one") {
    OpvPart p("RejectedCause");
    // A hole near the +X end of the 40 mm stock...
    const json added = p.apply(json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Bore"},
            {"params", {{"radius", 3}, {"height", 100}, {"at", {35, 15, 10}},
                        {"mode", "cut"}}}}}}}));
    REQUIRE(added.at("rebuild").at("ok").get<bool>());
    const std::string bore = added.at("id_map").at("$0").get<std::string>();
    // ...then shorten the stock so the bore misses; set_units keeps the batch out of
    // the auto-rollback policy, so it is rejected atomically.
    const json r = p.apply(json::array({
        {{"op", "edit_feature"}, {"id", p.box}, {"params", {{"length", 20}}}},
        {{"op", "set_units"}, {"system", "MMGS"}}}));
    REQUIRE(r.contains("rejected_tree"));
    REQUIRE(r.contains("rejected_cause"));
    CHECK(r["rejected_cause"][0]["broken"] == bore);
    CHECK(r["rejected_cause"][0]["changed_upstream"].get<std::string>().find(p.box) == 0);
    bool prefixed = false;
    for (const json& row : r.at("rebuild").at("feature_status"))
        if (row.value("id", std::string()) == bore)
            prefixed = row.value("error", std::string()).find(
                           "broken by this batch's change to " + p.box) == 0;
    CHECK(prefixed);
}

// Cold assembly loads read solved nested bodies and component display meshes from the
// persistent content-keyed cache (doc/asm_disk_cache). Entries are checksummed, size-capped,
// and keyed so a part edit below a nested assembly selects new entries, never the old ones.
TEST_CASE("asm disk cache: round-trips, rejects corruption, evicts, and keys by content") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() /
        ("chudware-asm-cache-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto set_env = [](const char* name, const std::string& value) {
#ifdef _WIN32
        _putenv_s(name, value.c_str());
#else
        if (value.empty()) ::unsetenv(name); else ::setenv(name, value.c_str(), 1);
#endif
    };
    set_env("CHUDWARE_ASM_CACHE_DIR", (dir / "store").string());
    REQUIRE(asm_disk_cache::directory() == (dir / "store").string());

    std::string payload;
    CHECK_FALSE(asm_disk_cache::get("mesh", "k1", payload));
    asm_disk_cache::put("mesh", "k1", "hello");
    REQUIRE(asm_disk_cache::get("mesh", "k1", payload));
    CHECK(payload == "hello");
    CHECK_FALSE(asm_disk_cache::get("nested", "k1", payload));  // kinds never alias
    // A flipped payload byte fails the checksum and reads as a miss.
    for (const auto& entry : fs::directory_iterator(dir / "store")) {
        std::fstream f(entry.path(), std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(-70, std::ios::end);
        f.put('X');
    }
    CHECK_FALSE(asm_disk_cache::get("mesh", "k1", payload));

    // Size cap: entries over a quarter of it are refused; the oldest are evicted.
    set_env("CHUDWARE_ASM_CACHE_MAX_MB", "1");
    asm_disk_cache::put("mesh", "huge", std::string(400 * 1024, 'h'));
    CHECK_FALSE(asm_disk_cache::get("mesh", "huge", payload));
    for (int i = 0; i < 12; ++i)
        asm_disk_cache::put("mesh", "e" + std::to_string(i), std::string(200 * 1024, 'a' + i));
    CHECK(asm_disk_cache::total_bytes() <= 1024u * 1024u);
    REQUIRE(asm_disk_cache::get("mesh", "e11", payload));
    CHECK(payload == std::string(200 * 1024, 'a' + 11));
    set_env("CHUDWARE_ASM_CACHE_MAX_MB", "");
    fs::remove_all(dir / "store");

    // Mesh encoding round-trips a real tessellation; truncation is rejected.
    const std::string part = doc_new("part", "AsmCacheSource").at("doc_id");
    const auto box = [&](double length) {
        return json::array({{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", length}, {"width", 20.0}, {"height", 30.0},
                        {"centered", false}}}}}}});
    };
    const std::string block = doc_apply_ops(part, -1, box(10.0), false).at("id_map").at("$0");
    const auto bodies = doc_tessellate_bodies(part);
    REQUIRE(bodies.size() == 1);
    const std::string encoded = asm_disk_cache::encode_body(bodies[0]);
    aicm::AicmBody decoded;
    REQUIRE(asm_disk_cache::decode_body(encoded, decoded));
    CHECK(decoded.pos.vec() == bodies[0].pos.vec());
    CHECK(decoded.idx.vec() == bodies[0].idx.vec());
    CHECK(decoded.faces.size() == bodies[0].faces.size());
    CHECK(decoded.edge_pts.vec() == bodies[0].edge_pts.vec());
    CHECK_FALSE(asm_disk_cache::decode_body(encoded.substr(0, encoded.size() - 1), decoded));

    // A nested assembly stores its solved bodies and each component's mesh.
    fs::create_directories(dir);
    const auto part_path = dir / "source.step+";
    const auto nested_path = dir / "nested.step+";
    doc_save(part, part_path.string());
    const auto translation = [](double x) {
        return json::array({1.0,0.0,0.0,x, 0.0,1.0,0.0,0.0, 0.0,0.0,1.0,0.0, 0.0,0.0,0.0,1.0});
    };
    const std::string nested = doc_new("assembly", "AsmCacheNested").at("doc_id");
    doc_apply_ops(nested, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true}, {"transform", translation(0)}},
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true}, {"transform", translation(40)}}
    }), false);
    doc_save(nested, nested_path.string());
    CHECK(doc_close(nested));
    const auto entries = [&] {
        std::size_t n = 0;
        std::error_code ec;
        for (fs::directory_iterator it(dir / "store", ec), end; !ec && it != end; it.increment(ec)) ++n;
        return n;
    };
    const auto root_extent = [&]() {
        const std::string root = doc_new("assembly", "AsmCacheRoot").at("doc_id");
        doc_apply_ops(root, -1, json::array({
            {{"op", "asm_insert_component"}, {"source", {{"path", nested_path.string()}}},
             {"fixed", true}, {"transform", translation(0)}}
        }), false);
        const json world = doc_asm_world_bodies(root, true, false);
        double max_x = -1e300;
        for (const json& b : world.at("bodies"))
            max_x = std::max(max_x, b.at("bbox").at("max")[0].get<double>());
        CHECK(doc_close(root));
        return max_x;
    };
    CHECK(root_extent() == doctest::Approx(50.0));
    const std::size_t first = entries();
    CHECK(first >= 2);  // "nested" solved bodies + the nested component's display mesh

    // Editing the part below the nested assembly changes every key above it.
    doc_apply_ops(part, -1, json::array({{{"op", "edit_feature"}, {"id", block},
        {"params", {{"length", 15.0}}}}}), false);
    doc_save(part, part_path.string());
    CHECK(root_extent() == doctest::Approx(55.0));
    CHECK(entries() > first);

    CHECK(doc_close(part));
    set_env("CHUDWARE_ASM_CACHE_DIR", "");
    std::error_code ec;
    fs::remove_all(dir, ec);
}

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

TEST_CASE("a read-only file's build state is refused before it is written") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "ReadOnlyWriteback").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + "-read-only.step+");
    std::string reopened;
    struct Cleanup {
        std::string id;
        std::string& reopened;
        std::filesystem::path path;
        ~Cleanup() {
            try { doc_close(id); } catch (...) {}
            if (!reopened.empty()) try { doc_close(reopened); } catch (...) {}
            SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{id, reopened, path};
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"params",
            {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}, {"mode", "new"}}}}}}
    }), false);
    doc_save(id, path.string());
    REQUIRE(doc_close(id));
    // No build state in the file: the open rebuilds and would write it back.
    stepplus_save(stepplus_open(path.string()).doc, path.string(), {});
    REQUIRE(SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY));
    const auto stamp = stepplus_file_stamp(path.string());
    CHECK(stamp.read_only);
    const auto started = std::chrono::steady_clock::now();
    const json opened = doc_open(path.string());
    const auto elapsed = std::chrono::steady_clock::now() - started;
    reopened = opened.at("doc_id").get<std::string>();
    CHECK(opened.at("cache_hit") == false);
    CHECK(opened.at("cache").at("writeback").at("written") == false);
    CHECK(opened.at("cache").at("writeback").at("reason") == "io_error: file is read-only");
    CHECK(stepplus_file_stamp(path.string()) == stamp);
    // The publish retry for a briefly locked file used to wait out its full 2 s here.
    CHECK(elapsed < std::chrono::milliseconds(1500));
}
#endif

TEST_CASE("a document's id is made from its name and never given out twice") {
    using namespace chudware::doc;
    const auto id_of = [](const std::string& name) {
        const std::string id = doc_new("part", name).at("doc_id");
        CHECK(doc_close(id));
        return id;
    };
    CHECK(id_of("Id Test: Camera Eye") == "doc-id-test-camera-eye");
    CHECK(id_of("Id Test: Camera Eye") == "doc-id-test-camera-eye-2");
    CHECK(id_of("Id_Test  camera/EYE") == "doc-id-test-camera-eye-3");
    CHECK(id_of("\xE9\x83\xA8\xE5\x93\x81").rfind("doc-untitled", 0) == 0);
    CHECK(id_of(std::string(200, 'x')) == "doc-" + std::string(40, 'x'));
}

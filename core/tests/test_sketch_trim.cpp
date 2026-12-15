// Regression tests for sketch power-trim (op sketch_trim / sketchgeom::split_entity).
//
// THE BUGS (reported from the live sketcher — "swasi_test", DOF 1 -> DOF 12):
//   1. OVER-TRIM. The engine's op_sketch_trim gathered its cutter set from the REAL
//      entities only (`!construction`), while the GUI power-trim preview (sketch_mode.cpp
//      trimDoomedSpan) cuts against EVERY entity, construction included. So the preview
//      would highlight a short doomed span (cut at a construction line) while the engine,
//      blind to that construction cutter, trimmed the whole entity away — preview != result.
//   2. DOF EXPLOSION. op_sketch_trim called drop_constraints_touching(eid), nuking EVERY
//      constraint that referenced the trimmed entity — tangency, coincidence, horizontal —
//      even the ones anchored to endpoints the trim kept. A well-defined sketch (DOF 1)
//      sprang loose (DOF 12) the instant you trimmed a free tip.
//
// THE FIX (session.cpp op_sketch_trim + sketch_geom.cpp split_entity_ex):
//   * Cutters now include construction geometry, matching the preview (the preview is spec).
//   * Constraints are RE-ANCHORED by geometry onto the surviving spans instead of dropped:
//     whole-entity direction/centre refs stay on the survivor (co-geometric), endpoint refs
//     follow whichever survivor still carries that point, and only refs whose point vanished
//     with the removed span are dropped.
//   * New `keep_construction` op flag re-emits the trimmed-away span as construction geometry
//     (still defined against its neighbours) instead of deleting it.
#include <doctest/doctest.h>

#include <cmath>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "doc/session.h"       // doc_new / doc_apply_ops / doc_sketch_overview (the op path)
#include "doc/sketch_geom.h"   // split_entity_ex (the pure geometry the op sits on)

using json = nlohmann::json;
using chudware::doc::doc_apply_ops;
using chudware::doc::doc_new;
using chudware::doc::doc_sketch_overview;
namespace sg = chudware::doc::sketchgeom;

namespace {

json line(const char* id, double x1, double y1, double x2, double y2, bool con = false) {
    return json{{"id", id}, {"type", "line"}, {"p1", {x1, y1}}, {"p2", {x2, y2}},
                {"construction", con}};
}
json geom_line(double x1, double y1, double x2, double y2) {
    return json{{"type", "line"}, {"p1", {x1, y1}}, {"p2", {x2, y2}}};
}
json arc(const char* id, double cx, double cy, double r, double a0, double a1, bool ccw = true) {
    return json{{"id", id}, {"type", "arc"}, {"center", {cx, cy}}, {"radius", r},
                {"start", a0}, {"end", a1}, {"ccw", ccw}, {"construction", false}};
}
json point(const char* id, double x, double y) {
    return json{{"id", id}, {"type", "point"}, {"p", {x, y}}, {"construction", false}};
}

// Create a part with one top-plane sketch carrying `entities`/`constraints`; return doc_id
// and (via out param) the assigned sketch feature id.
std::string make_sketch(const char* name, const json& entities, const json& constraints,
                        std::string& fid_out) {
    json nr = doc_new("part", name);
    std::string doc_id = nr.at("doc_id").get<std::string>();
    json ops = json::array({json{{"op", "add_feature"}, {"feature",
        json{{"type", "sketch"}, {"name", "S"},
             {"params", {{"entities", entities}, {"constraints", constraints}}},
             {"refs", {{"plane", "plane.top"}}}}}}});
    json r = doc_apply_ops(doc_id, -1, ops, false);
    fid_out = r.at("id_map").at("$0").get<std::string>();
    return doc_id;
}

json feature_of(const json& tree, const std::string& fid) {
    for (const auto& f : tree.at("features"))
        if (f.value("id", std::string()) == fid) return f;
    return json(nullptr);
}
const json* find_ent(const json& params, const std::string& id) {
    for (const auto& e : params.at("entities"))
        if (e.value("id", std::string()) == id) return &e;
    return nullptr;
}
// Does any constraint reference the exact handle `h` (e.g. "e1", "e1.p2")?
bool has_ref(const json& params, const std::string& h) {
    for (const auto& c : params.at("constraints"))
        if (c.contains("refs"))
            for (const auto& r : c["refs"])
                if (r.is_string() && r.get<std::string>() == h) return true;
    return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// Geometry: split_entity_ex surfaces both survivors and the doomed span
// ---------------------------------------------------------------------------

TEST_CASE("geom: split_entity_ex drops the clicked span and reports the removed one") {
    json target = geom_line(0, 0, 10, 0);
    std::vector<json> cutters = {geom_line(6, -1, 6, 1)};  // crosses target at t=0.6
    sg::SplitResult res = sg::split_entity_ex(target, cutters, 8.0, 0.0);  // click on [6,10]

    REQUIRE_FALSE(res.whole);
    REQUIRE(res.survivors.size() == 1);
    CHECK(res.survivors[0]["p1"][0].get<double>() == doctest::Approx(0.0));
    CHECK(res.survivors[0]["p2"][0].get<double>() == doctest::Approx(6.0));  // cut, not past it
    REQUIRE(res.removed.has_value());
    CHECK((*res.removed)["p1"][0].get<double>() == doctest::Approx(6.0));
    CHECK((*res.removed)["p2"][0].get<double>() == doctest::Approx(10.0));
}

TEST_CASE("geom: no interior crossing => whole entity doomed, removed carries a copy") {
    json target = geom_line(0, 0, 10, 0);
    sg::SplitResult res = sg::split_entity_ex(target, {}, 5.0, 0.0);
    CHECK(res.whole);
    CHECK(res.survivors.empty());
    REQUIRE(res.removed.has_value());
    CHECK((*res.removed)["p2"][0].get<double>() == doctest::Approx(10.0));
}

// ---------------------------------------------------------------------------
// Op: over-trim fix — construction geometry acts as a trim boundary (bug #1)
// ---------------------------------------------------------------------------

TEST_CASE("op: a construction line is a valid trim boundary (no over-trim past it)") {
    std::string fid;
    json ents = json::array({
        line("e1", 0, 0, 10, 0),            // the real line we trim
        line("e2", 6, -2, 6, 2, /*con=*/true),  // construction cutter at x=6
    });
    std::string doc_id = make_sketch("TrimConCutter", ents, json::array(), fid);

    json trim = json::array({json{{"op", "sketch_trim"}, {"sketch", fid},
        {"entity", "e1"}, {"point", json::array({8.0, 0.0})}}});  // click the [6,10] span
    json r = doc_apply_ops(doc_id, -1, trim, false);

    json skf = feature_of(r.at("tree"), fid);
    REQUIRE(skf.is_object());
    const json& params = skf.at("params");
    const json* e1 = find_ent(params, "e1");
    REQUIRE_MESSAGE(e1 != nullptr, "e1 must survive — the construction line should have cut it, "
                                   "not let the whole line be trimmed away");
    CHECK(e1->at("p2")[0].get<double>() == doctest::Approx(6.0));  // trimmed exactly at x=6
}

// ---------------------------------------------------------------------------
// Op: constraint preservation / DOF (bug #2 — the DOF-1 -> DOF-12 regression)
// ---------------------------------------------------------------------------

TEST_CASE("op: trimming a free tip preserves the surviving span's relations and DOF") {
    std::string fid;
    json ents = json::array({
        line("e1", 0, 0, 20, 0),      // trimmed; p1 pinned, direction pinned, p2 free
        line("e2", 10, -5, 10, 5),    // cutter at x=10 (untouched by the trim)
    });
    json cons = json::array({
        json{{"id", "c1"}, {"type", "horizontal"}, {"refs", json::array({"e1"})}},
        json{{"id", "c2"}, {"type", "coincident"}, {"refs", json::array({"e1.p1", "origin"})}},
    });
    std::string doc_id = make_sketch("TrimDof", ents, cons, fid);

    int dof_before = doc_sketch_overview(doc_id, fid).at("dof").get<int>();

    json trim = json::array({json{{"op", "sketch_trim"}, {"sketch", fid},
        {"entity", "e1"}, {"point", json::array({15.0, 0.0})}}});  // trim the [10,20] tip
    json r = doc_apply_ops(doc_id, -1, trim, false);
    json skf = feature_of(r.at("tree"), fid);
    REQUIRE(skf.is_object());
    const json& params = skf.at("params");

    // The survivor kept id e1, cut back to x=10.
    const json* e1 = find_ent(params, "e1");
    REQUIRE(e1 != nullptr);
    CHECK(e1->at("p2")[0].get<double>() == doctest::Approx(10.0));
    // Both relations survive: the whole-entity horizontal and the pinned start point.
    CHECK(has_ref(params, "e1"));      // horizontal(e1) kept — span is co-geometric
    CHECK(has_ref(params, "e1.p1"));   // coincident(e1.p1, origin) kept — that point survived

    // DOF is preserved (the old blind constraint-drop spiked it). e2 is untouched so its DOF
    // cancels; e1's free tip stays free before and after -> identical whole-sketch DOF.
    int dof_after = doc_sketch_overview(doc_id, fid).at("dof").get<int>();
    CHECK(dof_after == dof_before);
}

TEST_CASE("op: a constraint anchored to the trimmed-away endpoint is dropped, not kept") {
    std::string fid;
    // e1 spans [0,20]; its p2 at (20,0) is pinned coincident to a point entity. Trimming the
    // [10,20] tip removes that endpoint, so ONLY that constraint should fall away.
    json ents = json::array({
        line("e1", 0, 0, 20, 0),
        line("e2", 10, -5, 10, 5),
        json{{"id", "e3"}, {"type", "point"}, {"p", {20, 0}}, {"construction", false}},
    });
    json cons = json::array({
        json{{"id", "c1"}, {"type", "horizontal"}, {"refs", json::array({"e1"})}},
        json{{"id", "c2"}, {"type", "coincident"}, {"refs", json::array({"e1.p2", "e3"})}},
    });
    std::string doc_id = make_sketch("TrimDropTip", ents, cons, fid);

    json trim = json::array({json{{"op", "sketch_trim"}, {"sketch", fid},
        {"entity", "e1"}, {"point", json::array({15.0, 0.0})}}});
    json r = doc_apply_ops(doc_id, -1, trim, false);
    json skf = feature_of(r.at("tree"), fid);
    REQUIRE(skf.is_object());
    const json& params = skf.at("params");

    CHECK(has_ref(params, "e1"));            // whole-entity horizontal survives
    CHECK_FALSE(has_ref(params, "e1.p2"));   // the trimmed-tip coincidence is gone
}

// ---------------------------------------------------------------------------
// Op: keep_construction option
// ---------------------------------------------------------------------------

TEST_CASE("op: keep_construction re-emits the doomed span as construction geometry") {
    std::string fid;
    json ents = json::array({
        line("e1", 0, 0, 10, 0),
        line("e2", 6, -2, 6, 2),
    });
    std::string doc_id = make_sketch("TrimKeepCon", ents, json::array(), fid);

    json trim = json::array({json{{"op", "sketch_trim"}, {"sketch", fid},
        {"entity", "e1"}, {"point", json::array({8.0, 0.0})},
        {"keep_construction", true}}});
    json r = doc_apply_ops(doc_id, -1, trim, false);
    json skf = feature_of(r.at("tree"), fid);
    REQUIRE(skf.is_object());
    const json& params = skf.at("params");

    // e1 survives as the real span [0,6]; the doomed [6,10] span is kept as a NEW construction
    // line rather than deleted.
    const json* e1 = find_ent(params, "e1");
    REQUIRE(e1 != nullptr);
    CHECK_FALSE(e1->value("construction", false));
    bool found_con_span = false;
    for (const auto& e : params.at("entities")) {
        if (e.value("id", std::string()) == "e1" || e.value("id", std::string()) == "e2") continue;
        if (e.value("type", std::string()) == "line" && e.value("construction", false)) {
            double a = e.at("p1")[0].get<double>(), b = e.at("p2")[0].get<double>();
            if (std::min(a, b) == doctest::Approx(6.0) && std::max(a, b) == doctest::Approx(10.0))
                found_con_span = true;
        }
    }
    CHECK_MESSAGE(found_con_span, "the trimmed-away [6,10] span should remain as construction");
}

// ---------------------------------------------------------------------------
// Op: the REPORTED "swasi_test" scenario — an ARC overshooting a CONSTRUCTION cutter,
// carrying a tangent (whole-entity) + a start coincidence. This is the exact shape from
// the screenshots (DOF 1 -> DOF 12); the line tests above never touch the arc code path
// (partition_arc / the arc branch of handle_point / span_ends) nor whole-entity tangent.
// ---------------------------------------------------------------------------

TEST_CASE("op: arc trimmed past a construction cutter keeps tangent+start relations, DOF stable") {
    std::string fid;
    // Quarter arc, radius 10, centre origin, 0deg (10,0) -> 90deg (0,10), ccw.
    // A VERTICAL CONSTRUCTION line at x=6 crosses it at 53.13deg (6,8) — the only interior
    // crossing. Old code excluded construction => no crossing => the whole arc was deleted and
    // its relations nuked (the DOF spike). A VERTICAL line at x=10 is tangent at the kept start.
    json ents = json::array({
        arc("e1", 0, 0, 10, 0, 90),
        line("e2", 6, -12, 6, 12, /*con=*/true),   // construction cutter
        point("e3", 10, 0),                         // pins the arc start
        line("e4", 10, -6, 10, 6),                  // tangent to the arc at its start (10,0)
    });
    json cons = json::array({
        json{{"id", "c1"}, {"type", "coincident"}, {"refs", json::array({"e1.center", "origin"})}},
        json{{"id", "c2"}, {"type", "coincident"}, {"refs", json::array({"e1.start", "e3"})}},
        json{{"id", "c3"}, {"type", "tangent"}, {"refs", json::array({"e4", "e1"})}},
    });
    std::string doc_id = make_sketch("TrimArcCon", ents, cons, fid);
    int dof_before = doc_sketch_overview(doc_id, fid).at("dof").get<int>();

    // Click the overshoot span (53.13deg..90deg), around 70deg = (3.42, 9.40).
    json trim = json::array({json{{"op", "sketch_trim"}, {"sketch", fid},
        {"entity", "e1"}, {"point", json::array({3.42, 9.40})}}});
    json r = doc_apply_ops(doc_id, -1, trim, false);
    json skf = feature_of(r.at("tree"), fid);
    REQUIRE(skf.is_object());
    const json& params = skf.at("params");

    // The arc SURVIVES (old code whole-deleted it) and was cut at the construction crossing.
    const json* e1 = find_ent(params, "e1");
    REQUIRE_MESSAGE(e1 != nullptr, "the arc must survive — the construction line should cut it");
    CHECK(e1->value("start", -1.0) == doctest::Approx(0.0));
    CHECK(e1->value("end", -1.0) == doctest::Approx(53.1301).epsilon(1e-3));  // cut at x=6, not 90

    // Its relations are preserved by geometry: the whole-entity tangent and the kept start
    // coincidence survive; nothing referenced the trimmed-away 90deg tip so nothing else drops.
    CHECK(has_ref(params, "e1"));        // tangent(e4, e1) — whole-entity, co-geometric survivor
    CHECK(has_ref(params, "e1.start"));  // coincident(e1.start, e3) — that point survived
    CHECK(has_ref(params, "e1.center")); // coincident(e1.center, origin) — centre unchanged

    // DOF does not spike: the trimmed 90deg tip was free, so trimming it leaves the whole-sketch
    // DOF unchanged (the old blind constraint-drop is exactly what sent DOF 1 -> 12).
    int dof_after = doc_sketch_overview(doc_id, fid).at("dof").get<int>();
    CHECK(dof_after == dof_before);
}

TEST_CASE("op: rectangle batch resolves edge handles and rejects partial geometry") {
    std::string fid;
    const std::string doc_id = make_sketch("AtomicRectangle", json::array(), json::array(), fid);
    chudware::doc::doc_set_meta(doc_id, "sketch.auto_coincident", false);
    json ops = json::array();
    const double corners[4][2] = {{0, 0}, {20, 0}, {20, 10}, {0, 10}};
    const char* hv[4] = {"horizontal", "vertical", "horizontal", "vertical"};
    for (int i = 0; i < 4; ++i) {
        json cs = json::array({json{{"type", hv[i]}, {"refs", {"$self"}}}});
        if (i) cs.push_back({{"type", "coincident"},
                             {"refs", {"$" + std::to_string(i - 1) + ".p2", "$self.p1"}}});
        if (i == 3) cs.push_back({{"type", "coincident"}, {"refs", {"$self.p2", "$0.p1"}}});
        const int j = (i + 1) % 4;
        ops.push_back({{"op", "sketch_add_entity"}, {"sketch", fid},
                       {"entity", {{"type", "line"}, {"p1", {corners[i][0], corners[i][1]}},
                                   {"p2", {corners[j][0], corners[j][1]}}}},
                       {"constraints", cs}});
    }
    ops.push_back({{"op", "sketch_add_constraint"}, {"sketch", fid},
                   {"constraint", {{"type", "equal"}, {"refs", {"$0", "$2"}}}}});
    const json r = doc_apply_ops(doc_id, -1, ops, false, false);
    const json& ids = r.at("id_map");
    const json skf = feature_of(r.at("tree"), fid);
    REQUIRE_MESSAGE(skf.is_object(), r.dump().substr(0, 900));
    const json& params = skf.at("params");
    REQUIRE(params.at("entities").size() == 4);
    REQUIRE(params.at("constraints").size() == 9);
    for (int i = 0; i < 4; ++i)
        CHECK(find_ent(params, ids.at("$" + std::to_string(i)).get<std::string>()) != nullptr);
    CHECK(has_ref(params, ids.at("$3").get<std::string>() + ".p2"));
    CHECK(has_ref(params, ids.at("$0").get<std::string>() + ".p1"));
    for (const auto& c : params.at("constraints"))
        for (const auto& h : c.at("refs"))
            CHECK(h.get<std::string>().find('$') == std::string::npos);

    const int revision = r.at("revision").get<int>();
    json bad = json::array({
        json{{"op", "sketch_add_entity"}, {"sketch", fid},
             {"entity", {{"type", "line"}, {"p1", {30, 0}}, {"p2", {40, 0}}}}},
        json{{"op", "sketch_add_entity"}, {"sketch", fid},
             {"entity", {{"type", "line"}, {"p1", {40, 0}}, {"p2", "invalid"}}}}});
    CHECK_THROWS_AS(doc_apply_ops(doc_id, -1, bad, false, false), chudware::doc::OpError);
    const json after = chudware::doc::doc_tree(doc_id);
    CHECK(after.at("revision").get<int>() == revision);
    CHECK(feature_of(after.at("tree"), fid).at("params").at("entities").size() == 4);
}

TEST_CASE("op: straight slot batch resolves arc center and endpoint handles") {
    std::string fid;
    const std::string doc_id = make_sketch("AtomicSlot", json::array(), json::array(), fid);
    chudware::doc::doc_set_meta(doc_id, "sketch.auto_coincident", false);
    json ops = json::array({
        json{{"op", "sketch_add_entity"}, {"sketch", fid},
             {"entity", {{"type", "line"}, {"p1", {0, 2}}, {"p2", {20, 2}}}}},
        json{{"op", "sketch_add_entity"}, {"sketch", fid},
             {"entity", {{"type", "line"}, {"p1", {0, -2}}, {"p2", {20, -2}}}}},
        json{{"op", "sketch_add_entity"}, {"sketch", fid},
             {"entity", {{"type", "arc"}, {"center", {0, 0}}, {"radius", 2},
                         {"start", 90}, {"end", -90}, {"ccw", true}}}},
        json{{"op", "sketch_add_entity"}, {"sketch", fid},
             {"entity", {{"type", "arc"}, {"center", {20, 0}}, {"radius", 2},
                         {"start", -90}, {"end", 90}, {"ccw", true}}}},
        json{{"op", "sketch_add_entity"}, {"sketch", fid},
             {"entity", {{"type", "line"}, {"construction", true},
                         {"p1", {0, 0}}, {"p2", {20, 0}}}}}
    });
    auto con = [&](const char* type, const char* a, const char* b) {
        ops.push_back({{"op", "sketch_add_constraint"}, {"sketch", fid},
                       {"constraint", {{"type", type}, {"refs", {a, b}}}}});
    };
    con("coincident", "$0.p1", "$2.start");
    con("coincident", "$0.p2", "$3.end");
    con("coincident", "$1.p1", "$2.end");
    con("coincident", "$1.p2", "$3.start");
    con("coincident", "$4.p1", "$2.center");
    con("coincident", "$4.p2", "$3.center");
    con("equal", "$2", "$3");
    con("tangent", "$0", "$2");
    con("tangent", "$0", "$3");
    con("tangent", "$1", "$2");
    con("tangent", "$1", "$3");
    const json r = doc_apply_ops(doc_id, -1, ops, false, false);
    const json& ids = r.at("id_map");
    const json skf = feature_of(r.at("tree"), fid);
    REQUIRE_MESSAGE(skf.is_object(), r.dump().substr(0, 900));
    const json& params = skf.at("params");
    REQUIRE(params.at("entities").size() == 5);
    REQUIRE(params.at("constraints").size() == 11);
    CHECK(has_ref(params, ids.at("$2").get<std::string>() + ".center"));
    CHECK(has_ref(params, ids.at("$3").get<std::string>() + ".end"));
    CHECK(has_ref(params, ids.at("$4").get<std::string>() + ".p1"));
    for (const auto& c : params.at("constraints"))
        for (const auto& h : c.at("refs"))
            CHECK(h.get<std::string>().find('$') == std::string::npos);
}

TEST_CASE("geom: offset inside a circle cannot exceed its radius") {
    const json c = {{"type", "circle"}, {"center", {0, 0}}, {"radius", 5.0}};
    CHECK_THROWS_AS(sg::offset_chain({c}, 6.0, 0.0, 0.0), sg::GeomError);
    const auto valid = sg::offset_chain({c}, 2.0, 0.0, 0.0);
    REQUIRE(valid.size() == 1);
    CHECK(valid[0].at("radius").get<double>() == doctest::Approx(3.0));
}

TEST_CASE("op: offset connects a line chain to its source with driving distance") {
    std::string fid;
    const std::string doc = make_sketch("ParametricOffset",
        json::array({line("e1", 0, 0, 10, 0), line("e2", 10, 0, 10, 10)}),
        json::array({{{"id", "c1"}, {"type", "fix"}, {"refs", {"e1"}}},
                     {{"id", "c2"}, {"type", "fix"}, {"refs", {"e2"}}}}), fid);
    const json result = doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_offset"}, {"sketch", fid}, {"entities", {"e1", "e2"}},
         {"distance", {{"value", 3.0}, {"expr", "1+2"}}}, {"side", {5, 5}}}
    }), false);
    const json params = feature_of(result.at("tree"), fid).at("params");
    int parallel = 0, driven = 0, equal = 0;
    std::string master;
    for (const auto& c : params.at("constraints")) {
        parallel += c.at("type") == "parallel";
        equal += c.at("type") == "equal";
        if (c.at("type") == "distance" && c.at("value").at("expr") == "1+2") {
            ++driven;
            master = c.at("id").get<std::string>();
        }
    }
    CHECK(parallel == 2);
    CHECK(driven == 1);
    CHECK(equal == 1);
    REQUIRE_FALSE(master.empty());
    doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_set_dim"}, {"sketch", fid}, {"id", master}, {"value", 4}}
    }), false);
    const json overview = doc_sketch_overview(doc, fid);
    const auto* first = find_ent(overview, result.at("id_map").at("$0").get<std::string>());
    const auto* second = find_ent(overview, result.at("id_map").at("$0#1").get<std::string>());
    REQUIRE(first != nullptr);
    REQUIRE(second != nullptr);
    CHECK(first->at("p1")[1].get<double>() == doctest::Approx(4.0).epsilon(1e-6));
    CHECK(second->at("p1")[0].get<double>() == doctest::Approx(6.0).epsilon(1e-6));
    const json health = chudware::doc::doc_sketch_health(doc, fid);
    CHECK_MESSAGE(health.at("skipped_constraints").empty(), health.dump());
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: linear pattern retains expression spacing and source relations") {
    std::string fid;
    const std::string doc = make_sketch("ParametricLinearPattern",
        json::array({line("e1", 0, 0, 2, 0)}),
        json::array({{{"id", "c1"}, {"type", "fix"}, {"refs", {"e1"}}}}), fid);
    const json result = doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_pattern_entities"}, {"sketch", fid}, {"entities", {"e1"}},
         {"mode", "linear"}, {"dir", {1, 0}}, {"count", 3},
         {"spacing", {{"value", 5.0}, {"expr", "2+3"}}}}
    }), false);
    const json params = feature_of(result.at("tree"), fid).at("params");
    const auto* first = find_ent(params, result.at("id_map").at("$0").get<std::string>());
    const auto* second = find_ent(params, result.at("id_map").at("$0#1").get<std::string>());
    REQUIRE(first != nullptr);
    REQUIRE(second != nullptr);
    CHECK(first->at("p1")[0].get<double>() == doctest::Approx(5.0));
    CHECK(second->at("p1")[0].get<double>() == doctest::Approx(10.0));
    int dims = 0, equal = 0;
    std::string master;
    for (const auto& c : params.at("constraints")) {
        if (c.at("type") == "distance" && c.at("value").at("expr") == "2+3") {
            ++dims;
            master = c.at("id").get<std::string>();
        }
        if (c.at("type") == "equal") ++equal;
    }
    CHECK(dims == 1);
    CHECK(equal == 3);
    REQUIRE_FALSE(master.empty());
    doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_set_dim"}, {"sketch", fid}, {"id", master}, {"value", 7}}
    }), false);
    const json overview = doc_sketch_overview(doc, fid);
    const auto* moved_first = find_ent(overview, result.at("id_map").at("$0").get<std::string>());
    const auto* moved_second = find_ent(overview, result.at("id_map").at("$0#1").get<std::string>());
    REQUIRE(moved_first != nullptr);
    REQUIRE(moved_second != nullptr);
    CHECK(moved_first->at("p1")[0].get<double>() == doctest::Approx(7.0).epsilon(1e-6));
    CHECK(moved_second->at("p1")[0].get<double>() == doctest::Approx(14.0).epsilon(1e-6));
    const json health = chudware::doc::doc_sketch_health(doc, fid);
    CHECK_MESSAGE(health.at("skipped_constraints").empty(), health.dump());
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: circular full turn defaults to equal spacing instead of stacking") {
    std::string fid;
    const json circle{{"id", "e1"}, {"type", "circle"}, {"center", {5, 0}},
                      {"radius", 1}, {"construction", false}};
    const std::string doc = make_sketch("ParametricCircularPattern", json::array({circle}),
                                         json::array(), fid);
    const json result = doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_pattern_entities"}, {"sketch", fid}, {"entities", {"e1"}},
         {"mode", "circular"}, {"center", {0, 0}}, {"count", 4},
         {"angle", {{"value", 360.0}, {"expr", "360"}}}}
    }), false);
    const json params = feature_of(result.at("tree"), fid).at("params");
    const auto* first = find_ent(params, result.at("id_map").at("$0").get<std::string>());
    REQUIRE(first != nullptr);
    CHECK(first->at("center")[0].get<double>() == doctest::Approx(0.0).epsilon(1e-7));
    CHECK(first->at("center")[1].get<double>() == doctest::Approx(5.0));
    int angular = 0;
    for (const auto& c : params.at("constraints"))
        if (c.at("type") == "rotate_point" && c.at("value").at("expr") == "(360)/4") ++angular;
    CHECK(angular == 3);
    const json health = chudware::doc::doc_sketch_health(doc, fid);
    CHECK_MESSAGE(health.at("skipped_constraints").empty(), health.dump());
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: circular pattern master angle updates every linked copy") {
    std::string fid;
    const json circle{{"id", "e1"}, {"type", "circle"}, {"center", {5, 0}},
                      {"radius", 1}, {"construction", false}};
    const json fixed{{"id", "c1"}, {"type", "fix"}, {"refs", {"e1"}}};
    const std::string doc = make_sketch("PatternMaster", json::array({circle}), json::array({fixed}), fid);
    const json result = doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_pattern_entities"}, {"sketch", fid}, {"entities", {"e1"}},
         {"mode", "circular"}, {"center", {0, 0}}, {"count", 4}, {"angle", 90}}
    }), false);
    const json params = feature_of(result.at("tree"), fid).at("params");
    std::string master, follower;
    for (const json& c : params.at("constraints")) {
        if (c.at("type") != "rotate_point") continue;
        if (c.contains("angle_ref")) follower = c.at("id").get<std::string>();
        else master = c.at("id").get<std::string>();
    }
    REQUIRE_FALSE(master.empty());
    REQUIRE_FALSE(follower.empty());
    const json rejected_probe = chudware::doc::doc_sketch_probe(
        doc, fid, json{{"set_dim", {{"id", follower}, {"value", 30}}}});
    CHECK_FALSE(rejected_probe.at("ok").get<bool>());
    const json master_probe = chudware::doc::doc_sketch_probe(
        doc, fid, json{{"set_dim", {{"id", master}, {"value", 60}}}});
    CHECK(master_probe.at("ok").get<bool>());
    CHECK_MESSAGE(master_probe.at("skipped").empty(), master_probe.dump());
    const json delete_probe = chudware::doc::doc_sketch_probe(
        doc, fid, json{{"delete_constraint", {{"id", master}}}});
    CHECK(delete_probe.at("ok").get<bool>());
    CHECK(delete_probe.at("deleted_constraints").size() == 3);
    CHECK_THROWS_AS(doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_set_dim"}, {"sketch", fid}, {"id", follower}, {"value", 30}}
    }), false), chudware::doc::OpError);
    const json updated = doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_set_dim"}, {"sketch", fid}, {"id", master}, {"value", 60}}
    }), false);
    const json updated_params = feature_of(updated.at("tree"), fid).at("params");
    for (const json& c : updated_params.at("constraints"))
        if (c.value("angle_ref", std::string()) == master) CHECK(c.at("value").at("value") == 60);
    const json overview = doc_sketch_overview(doc, fid);
    const auto* last = find_ent(overview, result.at("id_map").at("$0#2").get<std::string>());
    REQUIRE_MESSAGE(last != nullptr, overview.dump());
    CHECK(last->at("center")[0].get<double>() == doctest::Approx(-5.0).epsilon(1e-6));
    CHECK(last->at("center")[1].get<double>() == doctest::Approx(0.0).epsilon(1e-6));
    const json health = chudware::doc::doc_sketch_health(doc, fid);
    CHECK(health.at("angle_links").size() == 2);
    CHECK_MESSAGE(health.at("skipped_constraints").empty(), health.dump());
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: circular pattern rejects coincident copies") {
    bool centered = false;
    SUBCASE("full turn per step") {}
    SUBCASE("circle at center") { centered = true; }
    std::string fid;
    const json circle{{"id", "e1"}, {"type", "circle"}, {"center", {centered ? 0 : 5, 0}},
                      {"radius", 1}, {"construction", false}};
    const std::string doc = make_sketch("OverlappingPattern", json::array({circle}),
                                         json::array(), fid);
    const json op{{"op", "sketch_pattern_entities"}, {"sketch", fid}, {"entities", {"e1"}},
                  {"mode", "circular"}, {"center", {0, 0}}, {"count", 4},
                  {"angle", centered ? 90 : 360}, {"equal_spacing", false}};
    CHECK_THROWS_AS(doc_apply_ops(doc, -1, json::array({op}), false), chudware::doc::OpError);
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: explicit sketch constraint retains authored expression") {
    std::string fid;
    const std::string doc = make_sketch("ExpressionDimensions",
        json::array({line("e1", 0, 0, 10, 0), line("e2", 10, 0, 10, 10)}),
        json::array(), fid);
    const json result = doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_add_constraint"}, {"sketch", fid},
         {"constraint", {{"type", "length"}, {"refs", {"e1"}},
                         {"value", {{"value", 10.0}, {"expr", "5+5"}}}}}}
    }), false);
    bool found = false;
    const json params = feature_of(result.at("tree"), fid).at("params");
    for (const auto& c : params.at("constraints"))
        if (c.at("type") == "length") found = c.at("value").at("expr") == "5+5";
    CHECK(found);
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: fillet and chamfer keep dimensional expressions") {
    bool fillet = true;
    SUBCASE("fillet") {}
    SUBCASE("chamfer") { fillet = false; }
    std::string fid;
    const std::string doc = make_sketch("ExpressionCorner",
        json::array({line("e1", 0, 0, 10, 0), line("e2", 10, 0, 10, 10)}),
        json::array(), fid);
    json op{{"op", fillet ? "sketch_fillet" : "sketch_chamfer"}, {"sketch", fid},
            {"e1", "e1"}, {"e2", "e2"}};
    op[fillet ? "radius" : "distance"] = {{"value", 1.0}, {"expr", "0.5+0.5"}};
    const json result = doc_apply_ops(doc, -1, json::array({op}), false);
    int dims = 0;
    const json params = feature_of(result.at("tree"), fid).at("params");
    for (const auto& c : params.at("constraints"))
        if (c.contains("value") && c.at("value").at("expr") == "0.5+0.5") ++dims;
    CHECK(dims == (fillet ? 1 : 2));
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: move and rotate retain expressions on copies and in-place transforms") {
    bool rotate = false, copy_flag = true;
    SUBCASE("move copy") {}
    SUBCASE("rotate copy") { rotate = true; }
    SUBCASE("move in place") { copy_flag = false; }
    SUBCASE("rotate in place") { rotate = true; copy_flag = false; }
    std::string fid;
    const json circle{{"id", "e1"}, {"type", "circle"}, {"center", {5, 0}},
                      {"radius", 1}, {"construction", false}};
    const std::string doc = make_sketch("ExpressionTransform", json::array({circle}),
                                         json::array(), fid);
    json op{{"op", rotate ? "sketch_rotate" : "sketch_move"}, {"sketch", fid},
            {"entities", {"e1"}}, {"copy", copy_flag}};
    if (rotate) {
        op["cx"] = 0; op["cy"] = 0;
        op["angle"] = {{"value", 90.0}, {"expr", "45+45"}};
    } else {
        op["dx"] = {{"value", 2.0}, {"expr", "1+1"}}; op["dy"] = 0;
    }
    const json result = doc_apply_ops(doc, -1, json::array({op}), false);
    const json params = feature_of(result.at("tree"), fid).at("params");
    bool found = false;
    for (const auto& c : params.at("constraints"))
        if (c.contains("value") && c.at("value").at("expr").is_string() &&
            c.at("value").at("expr").get<std::string>().find(rotate ? "45+45" : "1+1") != std::string::npos)
            found = true;
    CHECK(found);
    const auto* copy = find_ent(params, result.at("id_map").at("$0").get<std::string>());
    REQUIRE(copy != nullptr);
    CHECK(copy->at("center")[0].get<double>() == doctest::Approx(rotate ? 0.0 : 7.0).epsilon(1e-7));
    CHECK(copy->at("center")[1].get<double>() == doctest::Approx(rotate ? 5.0 : 0.0).epsilon(1e-7));
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: pattern spacing re-solves when a driving global changes") {
    std::string fid;
    const json circle{{"id", "e1"}, {"type", "circle"}, {"center", {0, 0}},
                      {"radius", 1}, {"construction", false}};
    const json fixed{{"id", "c1"}, {"type", "fix"}, {"refs", {"e1"}}};
    const std::string doc = make_sketch("PatternGlobal", json::array({circle}),
                                         json::array({fixed}), fid);
    doc_apply_ops(doc, -1, json::array({{{"op", "eq_set"}, {"name", "Pitch"}, {"expr", "5"}}}), false);
    const json result = doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_pattern_entities"}, {"sketch", fid}, {"entities", {"e1"}},
         {"mode", "linear"}, {"dir", {1, 0}}, {"count", 2},
         {"spacing", {{"value", 5.0}, {"expr", "Pitch"}}}}
    }), false);
    const std::string copy = result.at("id_map").at("$0");
    doc_apply_ops(doc, -1, json::array({{{"op", "eq_set"}, {"name", "Pitch"}, {"expr", "8"}}}), false);
    const json overview = doc_sketch_overview(doc, fid);
    const auto* entity = find_ent(overview, copy);
    REQUIRE_MESSAGE(entity != nullptr, overview.dump());
    CHECK(entity->at("center")[0].get<double>() == doctest::Approx(8.0).epsilon(1e-6));
    CHECK(entity->at("center")[1].get<double>() == doctest::Approx(0.0).epsilon(1e-6));
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: fillet reports its clamped numeric radius") {
    double requested = 15.0;
    SUBCASE("upper bound") {}
    SUBCASE("lower bound") { requested = 0.0; }
    std::string fid;
    const std::string doc = make_sketch("ClampedFillet",
        json::array({line("e1", 0, 0, 10, 0), line("e2", 10, 0, 10, 10)}),
        json::array(), fid);
    const json result = doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_fillet"}, {"sketch", fid}, {"e1", "e1"}, {"e2", "e2"},
         {"radius", requested}}
    }), false);
    REQUIRE(result.contains("op_reports"));
    bool found = false;
    for (const auto& report : result.at("op_reports")) {
        if (report.value("op", std::string()) != "sketch_fillet") continue;
        CHECK(report.at("requested_radius") == requested);
        const double applied = report.at("applied_radius").get<double>();
        CHECK(applied > 0.0);
        if (requested > 0) CHECK(applied < requested);
        found = true;
    }
    CHECK(found);
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: fillet clamps a driving expression without discarding it") {
    std::string fid;
    const std::string doc = make_sketch("ExpressionClampedFillet",
        json::array({line("e1", 0, 0, 10, 0), line("e2", 10, 0, 10, 10)}),
        json::array(), fid);
    const json op{{"op", "sketch_fillet"}, {"sketch", fid}, {"e1", "e1"}, {"e2", "e2"},
                  {"radius", {{"value", 15.0}, {"expr", "10+5"}}}};
    const json result = doc_apply_ops(doc, -1, json::array({op}), false);
    REQUIRE(result.contains("op_reports"));
    const json& report = result.at("op_reports").front();
    CHECK(report.at("requested_radius") == 15.0);
    CHECK(report.at("applied_radius").get<double>() < 15.0);
    CHECK(report.at("bounds_basis") == "corner geometry at operation time");
    const json params = feature_of(result.at("tree"), fid).at("params");
    bool found = false;
    for (const json& c : params.at("constraints"))
        if (c.at("type") == "radius" && c.at("value").at("expr").is_string())
            found = c.at("value").at("expr").get<std::string>().find("min(max((10+5),1e-6),") == 0;
    CHECK(found);
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: centered circle rotation follows subsequent source movement") {
    std::string fid;
    const json circle{{"id", "e1"}, {"type", "circle"}, {"center", {0, 0}},
                      {"radius", 1}, {"construction", false}};
    const std::string doc = make_sketch("CenteredRotate", json::array({circle}), json::array(), fid);
    const json rotated = doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_rotate"}, {"sketch", fid}, {"entities", {"e1"}}, {"copy", true},
         {"cx", 0}, {"cy", 0}, {"angle", {{"value", 90}, {"expr", "45+45"}}}}
    }), false);
    const std::string copy = rotated.at("id_map").at("$0");
    doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_move"}, {"sketch", fid}, {"entities", {"e1"}}, {"dx", 2}, {"dy", 0}}
    }), false);
    const json overview = doc_sketch_overview(doc, fid);
    const auto* entity = find_ent(overview, copy);
    REQUIRE_MESSAGE(entity != nullptr, overview.dump());
    CHECK(entity->at("center")[0].get<double>() == doctest::Approx(0.0).epsilon(1e-6));
    CHECK(entity->at("center")[1].get<double>() == doctest::Approx(2.0).epsilon(1e-6));
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: rotation expression remains driving across the angle branch") {
    std::string fid;
    const json circle{{"id", "e1"}, {"type", "circle"}, {"center", {5, 0}},
                      {"radius", 1}, {"construction", false}};
    const json fixed{{"id", "c1"}, {"type", "fix"}, {"refs", {"e1"}}};
    const std::string doc = make_sketch("RotationGlobal", json::array({circle}), json::array({fixed}), fid);
    doc_apply_ops(doc, -1, json::array({{{"op", "eq_set"}, {"name", "Turn"}, {"expr", "90"}}}), false);
    const json rotated = doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_rotate"}, {"sketch", fid}, {"entities", {"e1"}}, {"copy", true},
         {"cx", 0}, {"cy", 0}, {"angle", {{"value", 90}, {"expr", "Turn"}}}}
    }), false);
    const std::string copy = rotated.at("id_map").at("$0");
    doc_apply_ops(doc, -1, json::array({{{"op", "eq_set"}, {"name", "Turn"}, {"expr", "270"}}}), false);
    const json overview = doc_sketch_overview(doc, fid);
    const auto* entity = find_ent(overview, copy);
    REQUIRE_MESSAGE(entity != nullptr, overview.dump());
    CHECK(entity->at("center")[0].get<double>() == doctest::Approx(0.0).epsilon(1e-6));
    CHECK(entity->at("center")[1].get<double>() == doctest::Approx(-5.0).epsilon(1e-6));
    chudware::doc::doc_close(doc);
}

TEST_CASE("sketch validates linked angle masters") {
    const std::string doc = doc_new("part", "InvalidAngleLink").at("doc_id");
    json master{{"id", "c1"}, {"type", "rotate_point"}, {"refs", {"e1", "e2", "e3"}},
                {"value", {{"value", 90}, {"expr", nullptr}}}};
    json follower{{"id", "c2"}, {"type", "rotate_point"}, {"refs", {"e1", "e2", "e3"}},
                  {"value", {{"value", 90}, {"expr", nullptr}}}, {"angle_ref", "c1"}};
    SUBCASE("missing master") { follower["angle_ref"] = "c9"; }
    SUBCASE("self reference") { follower["angle_ref"] = "c2"; }
    SUBCASE("wrong master type") {
        master = {{"id", "c1"}, {"type", "coincident"}, {"refs", {"e1", "e2"}}};
    }
    SUBCASE("cycle") { master["angle_ref"] = "c2"; }
    SUBCASE("different mirrored value") { follower["value"]["value"] = 45; }
    SUBCASE("driven master") { master["driven"] = true; }
    const json feature{{"type", "sketch"},
        {"params", {{"entities", json::array({point("e1", 0, 0), point("e2", 1, 0), point("e3", 0, 0)})},
                    {"constraints", json::array({master, follower})}}},
        {"refs", {{"plane", "plane.top"}}}};
    CHECK_THROWS_AS(doc_apply_ops(doc, -1, json::array({{{"op", "add_feature"}, {"feature", feature}}}),
                                  false), chudware::doc::OpError);
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: pasted linked rotations reference the pasted master") {
    bool include_master = true;
    SUBCASE("master and follower included") {}
    SUBCASE("master omitted") { include_master = false; }
    std::string fid;
    const json fixed{{"id", "c1"}, {"type", "fix"}, {"refs", {"e9"}}};
    const std::string doc = make_sketch("PasteRotationLinks",
        json::array({point("e9", 20, 20)}), json::array({fixed}), fid);
    const json value{{"value", 90}, {"expr", nullptr}};
    json bundle{{"entities", json::array({point("e1", 1, 0), point("e2", 0, 1),
                                                 point("e3", 0, 0), point("e4", 0, 1)})},
                      {"constraints", json::array({
                          {{"id", "c10"}, {"type", "rotate_point"}, {"refs", {"e1", "e2", "e3"}},
                           {"value", value}},
                          {{"id", "c11"}, {"type", "rotate_point"}, {"refs", {"e1", "e4", "e3"}},
                           {"value", value}, {"angle_ref", "c10"}}
                      })}};
    if (!include_master) bundle["constraints"].erase(bundle["constraints"].begin());
    const json result = doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_paste_entities"}, {"sketch", fid}, {"entities_bundle", bundle},
         {"offset_x", 10}, {"offset_y", 0}}
    }), false);
    const json params = feature_of(result.at("tree"), fid).at("params");
    std::string master, linked;
    for (const auto& c : params.at("constraints")) {
        if (c.at("type") != "rotate_point") continue;
        if (c.contains("angle_ref")) linked = c.at("angle_ref").get<std::string>();
        else master = c.at("id").get<std::string>();
    }
    if (include_master) {
        CHECK_FALSE(master.empty());
        CHECK(linked == master);
        CHECK(linked != "c10");
    } else {
        CHECK(master.empty());
        CHECK(linked.empty());
    }
    CHECK(chudware::doc::doc_sketch_health(doc, fid).at("skipped_constraints").empty());
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: editing move distance keeps copied line rigid") {
    std::string fid;
    const json fixed{{"id", "c1"}, {"type", "fix"}, {"refs", {"e1"}}};
    const std::string doc = make_sketch("LinkedMove", json::array({line("e1", 0, 0, 2, 0)}),
                                         json::array({fixed}), fid);
    const json result = doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_move"}, {"sketch", fid}, {"entities", {"e1"}}, {"copy", true},
         {"dx", 5}, {"dy", 0}}
    }), false);
    const json params = feature_of(result.at("tree"), fid).at("params");
    std::string master;
    int dimensions = 0, equal = 0;
    for (const json& c : params.at("constraints")) {
        if (c.at("type") == "signed_distance") {
            ++dimensions;
            if (c.at("axis") == "h") master = c.at("id").get<std::string>();
        }
        if (c.at("type") == "equal_offset") ++equal;
    }
    REQUIRE(dimensions == 2);
    CHECK(equal == 2);
    REQUIRE_FALSE(master.empty());
    doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_set_dim"}, {"sketch", fid}, {"id", master}, {"value", 7}}
    }), false);
    const json overview = doc_sketch_overview(doc, fid);
    const auto* copy = find_ent(overview, result.at("id_map").at("$0").get<std::string>());
    REQUIRE_MESSAGE(copy != nullptr, overview.dump());
    CHECK(copy->at("p1")[0].get<double>() == doctest::Approx(7.0).epsilon(1e-6));
    CHECK(copy->at("p2")[0].get<double>() == doctest::Approx(9.0).epsilon(1e-6));
    CHECK(copy->at("p1")[1].get<double>() == doctest::Approx(0.0).epsilon(1e-6));
    CHECK(copy->at("p2")[1].get<double>() == doctest::Approx(0.0).epsilon(1e-6));
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: move expression passes through zero and reverses without shear") {
    std::string fid;
    const json fixed{{"id", "c1"}, {"type", "fix"}, {"refs", {"e1"}}};
    const std::string doc = make_sketch("SignedMove", json::array({line("e1", 0, 0, 2, 0)}),
                                         json::array({fixed}), fid);
    doc_apply_ops(doc, -1, json::array({{{"op", "eq_set"}, {"name", "Shift"}, {"expr", "0"}}}), false);
    const json result = doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_move"}, {"sketch", fid}, {"entities", {"e1"}}, {"copy", true},
         {"dx", {{"value", 0}, {"expr", "Shift"}}}, {"dy", 0}}
    }), false);
    const std::string id = result.at("id_map").at("$0");
    for (const auto& [expression, expected] :
         std::vector<std::pair<std::string, double>>{{"-3", -3}, {"4", 4}}) {
        const json update = doc_apply_ops(doc, -1, json::array({
            {{"op", "eq_set"}, {"name", "Shift"}, {"expr", expression}}
        }), false);
        REQUIRE_MESSAGE(!update.contains("rejected_tree"), update.dump());
        const json overview = doc_sketch_overview(doc, fid);
        REQUIRE_MESSAGE(!overview.at("solve_rejected").get<bool>(), overview.dump());
        const auto* copy = find_ent(overview, id);
        REQUIRE_MESSAGE(copy != nullptr, overview.dump());
        CHECK(copy->at("p1")[0].get<double>() == doctest::Approx(expected).epsilon(1e-6));
        CHECK(copy->at("p2")[0].get<double>() == doctest::Approx(expected + 2).epsilon(1e-6));
    }
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: in-place circle transforms preserve editable radius") {
    bool rotate = false;
    SUBCASE("move") {}
    SUBCASE("rotate") { rotate = true; }
    std::string fid;
    const json circle{{"id", "e1"}, {"type", "circle"}, {"center", {5, 0}},
                      {"radius", 1}, {"construction", false}};
    const json radius{{"id", "c1"}, {"type", "radius"}, {"refs", {"e1"}},
                      {"value", {{"value", 1}, {"expr", nullptr}}}};
    const std::string doc = make_sketch("EditableCircleTransform", json::array({circle}),
                                         json::array({radius}), fid);
    json op{{"op", rotate ? "sketch_rotate" : "sketch_move"}, {"sketch", fid},
            {"entities", {"e1"}}};
    if (rotate) { op["cx"] = 0; op["cy"] = 0; op["angle"] = 90; }
    else { op["dx"] = 2; op["dy"] = 0; }
    doc_apply_ops(doc, -1, json::array({op}), false);
    doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_set_dim"}, {"sketch", fid}, {"id", "c1"}, {"value", 2}}
    }), false);
    const json overview = doc_sketch_overview(doc, fid);
    const auto* result = find_ent(overview, "e1");
    REQUIRE_MESSAGE(result != nullptr, overview.dump());
    CHECK(result->at("radius").get<double>() == doctest::Approx(2.0).epsilon(1e-7));
    CHECK(result->at("center")[0].get<double>() == doctest::Approx(rotate ? 0.0 : 7.0).epsilon(1e-6));
    CHECK(result->at("center")[1].get<double>() == doctest::Approx(rotate ? 5.0 : 0.0).epsilon(1e-6));
    CHECK(chudware::doc::doc_sketch_health(doc, fid).at("skipped_constraints").empty());
    chudware::doc::doc_close(doc);
}

TEST_CASE("op: in-place line and arc transforms retain editable size dimensions") {
    bool rotate = false, curved = false;
    SUBCASE("move line") {}
    SUBCASE("rotate line") { rotate = true; }
    SUBCASE("move arc") { curved = true; }
    SUBCASE("rotate arc") { rotate = true; curved = true; }
    std::string fid;
    const json entity = curved ? arc("e1", 5, 0, 1, 0, 90, true) : line("e1", 5, 0, 7, 0);
    const json size{{"id", "c1"}, {"type", curved ? "radius" : "length"}, {"refs", {"e1"}},
                    {"value", {{"value", curved ? 1 : 2}, {"expr", nullptr}}}};
    const std::string doc = make_sketch("EditableTransformSize", json::array({entity}),
                                         json::array({size}), fid);
    json op{{"op", rotate ? "sketch_rotate" : "sketch_move"}, {"sketch", fid},
            {"entities", {"e1"}}};
    if (rotate) { op["cx"] = 0; op["cy"] = 0; op["angle"] = 90; }
    else { op["dx"] = 2; op["dy"] = 0; }
    doc_apply_ops(doc, -1, json::array({op}), false);
    doc_apply_ops(doc, -1, json::array({
        {{"op", "sketch_set_dim"}, {"sketch", fid}, {"id", "c1"}, {"value", curved ? 2 : 4}}
    }), false);
    const json overview = doc_sketch_overview(doc, fid);
    const auto* result = find_ent(overview, "e1");
    REQUIRE_MESSAGE(result != nullptr, overview.dump());
    if (curved) {
        CHECK(result->at("radius").get<double>() == doctest::Approx(2.0).epsilon(1e-6));
        CHECK(result->at("center")[0].get<double>() == doctest::Approx(rotate ? 0.0 : 7.0).epsilon(1e-6));
        CHECK(result->at("center")[1].get<double>() == doctest::Approx(rotate ? 5.0 : 0.0).epsilon(1e-6));
    } else {
        const json& a = result->at("p1");
        const json& b = result->at("p2");
        CHECK(std::hypot(a[0].get<double>() - b[0].get<double>(),
                         a[1].get<double>() - b[1].get<double>()) == doctest::Approx(4.0).epsilon(1e-6));
        CHECK(a[0].get<double>() == doctest::Approx(rotate ? 0.0 : 7.0).epsilon(1e-6));
        CHECK(a[1].get<double>() == doctest::Approx(rotate ? 5.0 : 0.0).epsilon(1e-6));
    }
    CHECK(chudware::doc::doc_sketch_health(doc, fid).at("skipped_constraints").empty());
    chudware::doc::doc_close(doc);
}

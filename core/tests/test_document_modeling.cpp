#include "document_test_helpers.h"
#include <doctest/doctest.h>
#include "doc/assembly.h"
#include "doc/document.h"
#include "doc/picks.h"
#include "doc/selectors.h"
#include "doc/validate.h"
#include "doc/session.h"
#include "doc/session_analysis_internal.h"
#include "doc/stepplus.h"
#include "geom/text.h"
#include "util/aicm_handoff.h"
#include "util/portable_ref.h"

#include <BRepAdaptor_Surface.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepGProp.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <GProp_GProps.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopLoc_Location.hxx>
#include <TopoDS_Shape.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>
#include <TopAbs_ShapeEnum.hxx>
#include <Standard_Version.hxx>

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

// N2. NO COMMITTED SOLID MAY HAVE NEGATIVE VOLUME. A deep feature tree (the bug's
//     trigger was a bolt_circle of AccessHoles on a front face, ~30 features deep)
//     once silently committed a B-rep with INVERTED shell orientation: VolumeProperties
//     reported a NEGATIVE mass, yet every feature said ok:true and check.issues was [].
//     The post-compile sanity guard (compile_document) now validates+heals or fails
//     loudly. The INVARIANT is the regression: the total volume AND every surviving
//     body's volume must be finite and >= 0 — never the old -89753 mm^3 corruption.
TEST_CASE("N2: a deep tree never silently commits a negative-volume solid") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_rebuild;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    json nr = doc_new("part", "NegVolGuard");
    const std::string id = nr.at("doc_id").get<std::string>();
    // sketch(rect) -> extrude a plate -> bolt_circle of holes on a FACE (the bug trigger),
    // then dress it with fillets + a chamfer so the tree is several modifying features deep.
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Plate"},
             {"params", {{"length", dimv(80)}, {"width", dimv(60)}, {"height", dimv(12)}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "bolt_circle"}, {"name", "AccessHoles"},
             {"params", {{"diameter", dimv(5)}, {"pcd", dimv(40)}, {"count", dimv(6)},
                         {"end", "through_all"}}},
             {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "chamfer"}, {"name", "Edges"},
             {"params", {{"length", dimv(1.0)}}},
             {"refs", {{"edges", json{{"of", "edge"}, {"side", "+z"}}}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);

    // Every feature compiled (the guard heals or errors — it must not leave junk).
    const json& fs = resp.at("rebuild").at("feature_status");
    for (const auto& s : fs)
        CHECK_MESSAGE(s.value("ok", false),
                      "feature " << s.value("id", "?") << " failed: " << status_err(s));

    // THE INVARIANT: the committed volume is finite and strictly positive (a holed plate
    // has real material) — never the negative corruption the guard exists to prevent.
    const double vol = resp.value("volume", 0.0);
    MESSAGE("N2 deep-tree committed volume = " << vol << " mm^3");
    CHECK(std::isfinite(vol));
    CHECK(vol > 0.0);
    // A 80x60x12 plate (57600) minus six Ø5 through bores, less a small chamfer ring.
    CHECK(vol < 80.0 * 60.0 * 12.0);
    CHECK(vol > 80.0 * 60.0 * 12.0 - 6.0 * 3.14159265 * 2.5 * 2.5 * 12.0 - 5000.0);
}

// A2. A ZERO-MOTION transform (translate:[0,0,0], no rotation) is a harmless NO-OP that
//     SUCCEEDS — it records the body at its current pose (explicitly placing an at-origin
//     component for assembly). It must NOT error "transform: no motion ..." (the old
//     rejection was a deadlock trigger via the rollback). The body survives unchanged.
TEST_CASE("weldment plates honor omitted styles and keep polygonal gussets valid") {
    using namespace chudware::doc;
    const std::string doc = doc_new("part", "Plate").at("doc_id");
    auto member = [&](int x, int y) {
        const auto made = doc_apply_ops(doc, -1, json::array({
            {{"op", "add_feature"}, {"feature", {
                {"type", "sketch"}, {"name", "Path"}, {"refs", {{"plane", "plane.top"}}},
                {"params", {{"entities", {line("e1", 0, 0, x, y)}}, {"constraints", json::array()}}}
            }}},
            {{"op", "add_feature"}, {"feature", {
                {"type", "weld_member"}, {"name", "Tube"}, {"refs", {{"sketch", "$0"}}},
                {"params", {{"profile", "square_tube"}, {"size", 30}, {"thickness", 3}}}
            }}}
        }), false);
        REQUIRE_MESSAGE(made.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                        made.at("rebuild").dump());
    };
    member(100, 0);
    json params = json::object(), refs;
    std::string type;
    double expected = 0;
    int count = 0;
    SUBCASE("default cap covers the complete end of a hollow tube") {
        type = "weld_end_cap";
        const auto faces = doc_query(doc, {{"of", "face"}, {"surf", "plane"}}).at("matches");
        for (const auto& f : faces)
            if (f.at("centroid").at(0).get<double>() > 99) refs["face"] = f;
        REQUIRE(refs.contains("face"));
        count = 2;
        expected = 32400 + 30 * 30 * 5;
    }
    SUBCASE("gusset between two perpendicular members") {
        member(0, 100);
        type = "weld_gusset";
        params = {{"d1", 30}, {"d2", 40}};
        const auto faces = doc_query(doc, {{"of", "face"}, {"surf", "plane"}}).at("matches");
        for (const auto& f : faces)
            if (f.at("centroid").at(2).get<double>() > 14) refs["faces"].push_back(f);
        REQUIRE(refs.at("faces").size() == 2);
        count = 3;
        SUBCASE("default triangle") { expected = 64800 + 30 * 40 * 5 / 2; }
        SUBCASE("polygon with cut corner") {
            params["type"] = "polygonal";
            expected = 64800 + (30 * 40 - 21 * 28 / 2) * 5;
        }
        SUBCASE("reversed face order with the legacy subtype field") {
            params["hem_type"] = "polygonal";
            std::swap(refs["faces"][0], refs["faces"][1]);
            expected = 64800 + (40 * 30 - 28 * 21 / 2) * 5;
        }
    }
    const auto built = doc_apply_ops(doc, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", type}, {"name", "Plate"},
                                             {"params", params}, {"refs", refs}}}}
    }), false);
    const auto& status = built.at("rebuild").at("feature_status").back();
    REQUIRE_MESSAGE(status.at("ok").get<bool>(), status.dump());
    const auto mass = doc_eval_mass(doc, 0);
    CHECK(mass.at("body_count") == count);
    CHECK(mass.at("volume_mm3").get<double>() == doctest::Approx(expected));
    const auto check = doc_eval_check(doc, count);
    for (const auto& issue : check.at("issues")) {
        CHECK(issue.at("severity") != "error");
        CHECK(issue.at("kind") != "free_edges");
    }
    doc_close(doc);
}

TEST_CASE("A2: a zero-motion transform succeeds as an at-origin no-op") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    json nr = doc_new("part", "ZeroXform");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
             {"params", {{"length", dimv(10)}, {"width", dimv(10)}, {"height", dimv(10)}}}}}},
        // translate:[0,0,0], no rotate/angle -> zero motion. Must SUCCEED (Bug A2).
        json{{"op", "add_feature"}, {"feature", {{"type", "transform"}, {"name", "AtOrigin"},
             {"params", {{"translate", json::array({0, 0, 0})}}}}}},
    });
    json resp;
    CHECK_NOTHROW(resp = doc_apply_ops(id, -1, ops, false));
    const json& fs = resp.at("rebuild").at("feature_status");
    REQUIRE(fs.size() == 2);
    for (const auto& s : fs)
        CHECK_MESSAGE(s.value("ok", false),
                      "feature " << s.value("id", "?") << " failed: " << status_err(s));
    // The body is unchanged — a 10mm cube, volume 1000, still exactly one body.
    CHECK(resp.value("volume", 0.0) == doctest::Approx(1000.0).epsilon(0.02));
}

// N4. A FEATURE MIRROR resolves a same-batch seed reference the way extrude/loft/sweep
//     do. Here the mirror reflects the seed CUT (a hole) across the YZ plane and re-bores
//     the reflected hole -> the plate loses material on BOTH sides. The seed is referenced
//     by its feature id within the same compile, exactly the path that used to reject the
//     mirror's features ref. (compile_document takes resolved fN ids directly, mirroring
//     what the session hands it after "$<index>" resolution.)
TEST_CASE("N4: a feature mirror resolves its same-batch seed and bores both sides") {
    const double W = 80.0, H = 40.0, D = 12.0, R = 5.0;
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", W}, {"width", H}, {"height", D}},
        // a single hole on the +X side of centre (the seed cut).
        json{{"id", "h1"}, {"type", "hole"}, {"diameter", 2.0 * R}, {"end", "through_all"},
             {"face", json{{"of", "face"}, {"side", "top"}}},
             {"positions", json::array({json::array({20.0, 0.0})})}},
        // mirror the seed CUT across the YZ plane (x=0) -> a second hole at x=-20.
        json{{"id", "mir"}, {"type", "mirror"}, {"seed", "h1"},
             {"plane_point", json::array({0, 0, 0})},
             {"plane_normal", json::array({1, 0, 0})}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        CHECK_MESSAGE(s.ok, "feature " << s.id << " failed: " << s.error);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    // Both bores removed material: volume = plate - TWO through holes (within tolerance).
    const double bore = PI * R * R * D;
    MESSAGE("N4 mirror volume = " << r.volume << " (plate=" << (W * H * D)
            << " two-bores=" << (2 * bore) << ")");
    CHECK(r.volume == doctest::Approx(W * H * D - 2.0 * bore).epsilon(0.02));
}

TEST_CASE("patterns and mirror copy every listed feature, in build order") {
    // A plate, a boss on it and a bore through both. Copying boss + bore must leave every
    // copied boss bored, whichever of the two is listed first.
    const double plate = 200.0 * 200.0 * 10.0, boss = PI * 64.0 * 12.0, bore = PI * 9.0 * 22.0;
    auto build = [&](const char* type, const json& params, json refs, const json& listed) {
        refs["features"] = listed;
        json doc;
        doc["features"] = json::array({
            json{{"id", "plate"}, {"type", "box"}, {"params", {{"length", 200}, {"width", 200},
                 {"height", 10}, {"centered", false}, {"at", {-100, -100, 0}}}}},
            json{{"id", "s1"}, {"type", "sketch"}, {"params", {{"offset", 10}, {"entities",
                 {{{"id", "e1"}, {"type", "circle"}, {"center", {40, 0}}, {"radius", 8}}}}}},
                 {"refs", {{"plane", "plane.top"}}}},
            json{{"id", "boss"}, {"type", "extrude"}, {"params", {{"mode", "boss"},
                 {"end", "blind"}, {"depth", 12}}}, {"refs", {{"profile", {"s1"}}}}},
            json{{"id", "bore"}, {"type", "cylinder"}, {"params", {{"radius", 3}, {"height", 22},
                 {"centered", false}, {"at", {40, 0, 0}}, {"mode", "cut"}}}},
            json{{"id", "copy"}, {"type", type}, {"params", params}, {"refs", refs}},
        });
        return compile_document(doc, json::object());
    };
    for (const json& listed : {json{"boss", "bore"}, json{"bore", "boss"},
                               json{"boss", "bore", "boss"}}) {
        CAPTURE(listed.dump());
        const auto check = [&](const CompileResult& r, int copies) {
            for (const auto& s : r.statuses) CHECK_MESSAGE(s.ok, s.id << " " << s.error);
            // r.volume comes from the display mesh, so measure the exact solid.
            REQUIRE(r.shapes.size() == 1);
            CHECK(exact_shape_volume(r.shapes[0]) ==
                  doctest::Approx(plate + copies * (boss - bore)).epsilon(1e-9));
        };
        check(build("mirror", json::object(), {{"plane", "plane.right"}}, listed), 2);
        check(build("linear_pattern", {{"count1", 3}, {"spacing1", -25}},
                    {{"dir1", "axis.x"}}, listed), 3);
        check(build("circular_pattern", {{"count", 4}, {"angle", 360}},
                    {{"axis", "axis.z"}}, listed), 4);
    }
    // A listed feature with nothing to copy is an error, wherever it is in the list.
    const CompileResult bad =
        build("mirror", json::object(), {{"plane", "plane.right"}}, {"boss", "s1"});
    REQUIRE_FALSE(bad.ok);
    CHECK(bad.statuses.back().error.find("'s1' has no patternable geometry") != std::string::npos);
}

TEST_CASE("boolean takes several tool bodies and can keep them") {
    auto cube = [](const char* id, double x, double size) {
        return json{{"id", id}, {"type", "box"}, {"merge", false}, {"at", {x, 0, 0}},
                    {"length", size}, {"width", size}, {"height", size}};
    };
    auto body = [](const char* id) { return json{{"kind", "body"}, {"owner_feature", id}}; };
    // A 40 cube, with 10 cubes centred on two opposite faces: each is half inside.
    auto cache = chudware::doc::make_compile_cache();
    auto build = [&](const char* op, const json& targets, const json& tools, bool keep,
                     double offset = 20.0) {
        json refs{{"targets", targets}};
        if (!tools.empty()) refs["tools"] = tools;
        return compile_document({{"features", {cube("main", 0, 40), cube("left", -offset, 10),
            cube("right", offset, 10),
            {{"id", "out"}, {"type", "boolean"}, {"params", {{"op", op}, {"keep_tools", keep}}},
             {"refs", refs}}}}}, json::object(), cache.get());
    };
    const json main = json::array({body("main")});
    const json both = json::array({body("left"), body("right")});

    const CompileResult cut = build("subtract", main, both, false);
    REQUIRE(cut.ok);
    CHECK(cut.volume == doctest::Approx(63000.0));
    const CompileResult kept = build("subtract", main, both, true);
    REQUIRE(kept.ok);
    CHECK(kept.volume == doctest::Approx(65000.0));
    const CompileResult joined = build("combine", main, both, false);
    REQUIRE(joined.ok);
    CHECK(joined.volume == doctest::Approx(65000.0));
    const json targets = json::array({body("main"), body("left")});
    const json right = json::array({body("right")});
    const CompileResult listed = build("combine", targets, right, false);
    REQUIRE(listed.ok);
    CHECK(listed.volume == doctest::Approx(65000.0));

    // Keeping the right-hand tool must not also retain the second target.
    auto check_kept = [](const CompileResult& r, double result_volume) {
        REQUIRE(r.ok);
        REQUIRE(r.bodies_info.size() == 2);
        CHECK(r.bodies_info[0].name == "right");
        CHECK(r.bodies_info[1].name == "out");
        CHECK(r.volume == doctest::Approx(result_volume + 1000.0));
    };
    const CompileResult combined = build("combine", targets, right, true);
    check_kept(combined, 65000.0);
    CHECK(combined.features_reused == 3);
    CHECK(combined.features_executed == 1);
    const auto all = json::array({body("main"), body("left"), body("right")});
    const auto no_tools = json::array();
    const auto combined_targets = build("combine", all, no_tools, true);
    REQUIRE(combined_targets.ok);
    CHECK(combined_targets.body_count == 1);
    CHECK(combined_targets.volume == doctest::Approx(65000.0));
    CHECK_FALSE(build("combine", json::array({body("main"), body("main")}), no_tools, false).ok);
    CHECK_FALSE(build("subtract", all, no_tools, false).ok);
    CHECK_FALSE(build("intersect", all, no_tools, false).ok);
    // Move the small cubes together so they share an 8 x 10 x 10 block.
    check_kept(build("intersect", targets, right, true, 1.0), 800.0);
    for (const char* op : {"combine", "intersect", "subtract"}) {
        const CompileResult conflict = build(op, targets, both, true);
        REQUIRE_FALSE(conflict.ok);
        CHECK(conflict.statuses.back().error.find("'left' is listed as both") != std::string::npos);
    }

    // Subtracting one body from two makes two results: each small cube loses its inner half.
    const CompileResult two = build("subtract", both, main, false);
    REQUIRE(two.ok);
    CHECK(two.body_count == 2);
    CHECK(two.volume == doctest::Approx(1000.0));
    CHECK_FALSE(build("subtract", both, both, false).ok);
}

TEST_CASE("adding to bodies that overlap each other keeps all of them") {
    // Two crossed bars stay separate bodies until a post touches both. One case used to
    // return a broken solid and the other lost a bar without saying so.
    auto box = [](const char* id, double l, double w, double h, double z, const char* mode) {
        return json{{"id", id}, {"type", "box"}, {"length", l}, {"width", w}, {"height", h},
                    {"at", {0, 0, z}}, {"mode", mode}};
    };
    auto turn = [](const char* id, const char* body, double angle) {
        return json{{"id", id}, {"type", "transform"}, {"body", body},
                    {"params", {{"rotate", {0, 0, 1}}, {"angle", angle}}}};
    };
    auto build = [&](const json& post) {
        return compile_document({{"features", {
            box("a", 152, 20, 9, 0, "new"), turn("a45", "a", 45),
            box("b", 152, 20, 9, 0, "new"), turn("b45", "b", -45), post}}}, json::object());
    };
    const double bars = 2 * 152 * 20 * 9 - 20 * 20 * 9;
    const CompileResult small = build(box("post", 10, 10, 20, -9, "add"));
    REQUIRE(small.ok);
    CHECK(small.body_count == 1);
    CHECK(small.volume == doctest::Approx(bars + 10 * 10 * 14.5));
    const CompileResult wide = build(box("post", 42, 100, 26, -9, "add"));
    REQUIRE(wide.ok);
    CHECK(wide.body_count == 1);
    // Each of the four bar ends keeps what lies more than 21 mm out in x, and the bars stand
    // 0.5 mm above the post in between.
    const double inside = 20 * 21 * std::sqrt(2.0);
    CHECK(wide.volume == doctest::Approx(42 * 100 * 26 + 4 * 9 * (20 * 76 - inside) +
                                         0.5 * (4 * inside - 20 * 20)));
}

TEST_CASE("multi-body subtract skips distant tools but cuts every overlapping pair") {
    auto block = [](const char* id, double x, double length) {
        return json{{"id", id}, {"type", "box"}, {"merge", false}, {"at", {x, 0, 0}},
                    {"length", length}, {"width", length}, {"height", length}};
    };
    // Two 20 mm cubes each lose half a 4 mm tool. Another target misses
    // both cutters and must remain intact, in its original position in the list.
    auto build = [&](const json& tools) {
        return compile_document({{"features", {
            block("a", 0, 20), block("b", 50, 20), block("c", 100, 20),
            block("tool1", 10, 4), block("tool2", 60, 4),
            {{"id", "out"}, {"type", "boolean"}, {"params", {{"op", "subtract"}}},
             {"refs", {{"targets", {"a", "c", "b"}}, {"tools", tools}}}}
        }}}, json::object());
    };
    const auto result = build({"tool2", "tool1"});
    REQUIRE(result.ok);
    REQUIRE(result.bodies_info.size() == 3);
    CHECK(result.bodies_info[0].volume == doctest::Approx(7968.0));
    CHECK(result.bodies_info[1].volume == doctest::Approx(8000.0));
    CHECK(result.bodies_info[2].volume == doctest::Approx(7968.0));
    CHECK_FALSE(build({"tool1", "unknown"}).ok);
}

TEST_CASE("multi-body subtract keeps a shallow cut into a revolved spline") {
    // OCCT's box of this tilted dome ends at x = 317.808, inside its real surface.
    // The tool starts just past that and still removes a sliver of about 1300 mm^3.
    auto line = [](const char* id, json p1, json p2) {
        return json{{"id", id}, {"type", "line"}, {"construction", false}, {"p1", p1}, {"p2", p2}};
    };
    auto block = [](const char* id, double x, double size) {
        return json{{"id", id}, {"type", "box"}, {"merge", false}, {"at", {x, 0, 0}},
                    {"length", size}, {"width", size}, {"height", size}};
    };
    const json profile = json::array({
        line("e1", {0, 0}, {150, 0}),
        {{"id", "e2"}, {"type", "spline"}, {"construction", false},
         {"points", {{150, 0}, {270, 100}, {300, 200}, {240, 300}, {120, 400}}}},
        line("e3", {120, 400}, {0, 400}), line("e4", {0, 400}, {0, 0})});
    auto dome = [&](const json& targets, const json& tools) {
        const auto r = compile_document({{"features", {
            {{"id", "sk"}, {"type", "sketch"}, {"plane", "front"}, {"entities", profile},
             {"constraints", json::array()}},
            {{"id", "rev"}, {"type", "revolve"}, {"profile", "sk"}, {"angle", 360.0},
             {"axis", {{"kind", "datum"}, {"feature", "axis.z"}}}},
            {{"id", "dome"}, {"type", "transform"}, {"body", "rev"},
             {"rotate", {{"axis", {1, 1, 1}}, {"angle", 10.0}}}},
            block("far", 5000, 10), block("tool", 317.82 + 500, 1000), block("tool2", 5005, 4),
            {{"id", "out"}, {"type", "boolean"}, {"params", {{"op", "subtract"}}},
             {"refs", {{"targets", targets}, {"tools", tools}}}}
        }}}, json::object());
        REQUIRE(r.ok);
        for (const auto& body : r.bodies_info)
            if (body.name.rfind("out", 0) == 0) return body;  // the first target's result
        FAIL("the subtract made no body");
        return chudware::doc::BodyInfo{};
    };
    const auto one = dome({"dome"}, {"tool"});
    REQUIRE(one.n_faces == 4);  // the dome's three faces and the new flat
    for (const auto& body : {dome({"dome", "far"}, {"tool"}), dome({"dome"}, {"tool", "tool2"})}) {
        CHECK(body.n_faces == one.n_faces);
        CHECK(body.volume == doctest::Approx(one.volume).epsilon(1e-9));
    }
}

TEST_CASE("a boss that reaches a revolved spline past OCCT's sampled box merges into it") {
    // The dome of "multi-body subtract keeps a shallow cut into a revolved spline": OCCT's
    // sampled box of it ends at x = 317.808, inside the real surface. A boss starting
    // at 317.82 still overlaps a sliver of the dome, so it must join it, not stand apart.
    auto line = [](const char* id, json p1, json p2) {
        return json{{"id", id}, {"type", "line"}, {"construction", false}, {"p1", p1}, {"p2", p2}};
    };
    const json profile = json::array({
        line("e1", {0, 0}, {150, 0}),
        {{"id", "e2"}, {"type", "spline"}, {"construction", false},
         {"points", {{150, 0}, {270, 100}, {300, 200}, {240, 300}, {120, 400}}}},
        line("e3", {120, 400}, {0, 400}), line("e4", {0, 400}, {0, 0})});
    auto build = [&](bool boss) {
        json features = {
            {{"id", "sk"}, {"type", "sketch"}, {"plane", "front"}, {"entities", profile},
             {"constraints", json::array()}},
            {{"id", "rev"}, {"type", "revolve"}, {"profile", "sk"}, {"angle", 360.0},
             {"axis", {{"kind", "datum"}, {"feature", "axis.z"}}}},
            {{"id", "dome"}, {"type", "transform"}, {"body", "rev"},
             {"rotate", {{"axis", {1, 1, 1}}, {"angle", 10.0}}}},
            {{"id", "boss"}, {"type", "box"}, {"at", {317.82 + 500, 0, 0}},
             {"length", 1000}, {"width", 1000}, {"height", 1000}}};
        if (!boss) features[3]["merge"] = false;
        return compile_document({{"features", features}}, json::object());
    };
    const auto merged = build(true);
    REQUIRE_MESSAGE(merged.ok, (merged.statuses.empty() ? std::string() : merged.statuses.back().error));
    const auto apart = build(false);
    REQUIRE(apart.ok);
    REQUIRE(apart.body_count == 2);
    CHECK(merged.body_count == 1);
    // The union counts the shared sliver once.
    CHECK(merged.volume < apart.volume - 1.0);
}

TEST_CASE("mirror reflects the picked body, not the latest one") {
    auto build = [](const json& bodies) {
        auto box = [](const char* id, double x, double size) {
            return json{{"id", id}, {"type", "box"}, {"merge", false}, {"at", {x, 0, 0}},
                        {"length", size}, {"width", size}, {"height", size}};
        };
        return compile_document({{"features", {box("small", 20, 10), box("large", 60, 20),
            {{"id", "copy"}, {"type", "mirror"}, {"params", json::object()},
             {"refs", {{"plane", "plane.right"}, {"bodies", bodies}}}}}}}, json::object());
    };
    const json small{{"kind", "body"}, {"owner_feature", "small"}};
    const json large{{"kind", "body"}, {"owner_feature", "large"}};
    const CompileResult r = build(json::array({small}));
    for (const auto& s : r.statuses) CHECK_MESSAGE(s.ok, s.id << " " << s.error);
    CHECK(r.volume == doctest::Approx(2 * 1000.0 + 8000.0));
    const CompileResult both = build(json::array({small, large}));
    REQUIRE(both.ok);
    CHECK(both.volume == doctest::Approx(2 * 1000.0 + 2 * 8000.0));
}

// N4 (normalize alignment). The mirror's `refs.features` maps to a single `seed` whether
// given as a LIST [id] OR a bare id string — symmetric with how `profile` accepts either
// shape. normalize_feature is the document-side seed mapping the bug asked to align; both
// canonical shapes must produce an identical compiled body. (The same-batch "$<index>"
// rewrite to "fN" happens upstream in the session, so by compile time the ref is an fN.)
TEST_CASE("N4: mirror refs.features maps a list and a bare id to the same seed") {
    const double W = 80.0, H = 40.0, D = 12.0, R = 5.0;
    auto build = [&](const json& features_ref) -> CompileResult {
        json doc;
        doc["features"] = json::array({
            json{{"id", "f1"}, {"type", "box"}, {"name", "Plate"},
                 {"params", {{"length", W}, {"width", H}, {"height", D}}}, {"refs", json::object()}},
            json{{"id", "f2"}, {"type", "hole"}, {"name", "Seed"},
                 {"params", {{"diameter", 2.0 * R}, {"end", "through_all"},
                             {"positions", json::array({json::array({20.0, 0.0})})}}},
                 {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}},
            // The mirror references its seed through refs.features in the shape under test.
            json{{"id", "f3"}, {"type", "mirror"}, {"name", "Both"},
                 {"params", {{"plane_point", json::array({0, 0, 0})},
                             {"plane_normal", json::array({1, 0, 0})}}},
                 {"refs", {{"features", features_ref}}}},
        });
        return compile_document(doc, json::object());
    };

    const double bore = PI * R * R * D;
    const double want = W * H * D - 2.0 * bore;  // plate minus the seed + its mirror

    // (a) refs.features as a LIST [ "f2" ] (the canonical pattern/mirror shape).
    CompileResult ra = build(json::array({"f2"}));
    for (const auto& s : ra.statuses) CHECK_MESSAGE(s.ok, "list: " << s.id << " " << s.error);
    REQUIRE(ra.ok);
    CHECK(ra.volume == doctest::Approx(want).epsilon(0.02));

    // (b) refs.features as a BARE id string "f2" — must resolve to the SAME seed (Bug N4).
    CompileResult rb = build(json("f2"));
    for (const auto& s : rb.statuses) CHECK_MESSAGE(s.ok, "bare: " << s.id << " " << s.error);
    REQUIRE(rb.ok);
    CHECK(rb.volume == doctest::Approx(want).epsilon(0.02));

    // Both shapes produce the identical body volume.
    CHECK(ra.volume == doctest::Approx(rb.volume).epsilon(1e-6));
}

// N4 (validation gate). Validate_document must accept a "$<N>" same-batch placeholder in
// refs.features (the gate that blocked mirror/pattern from seeding an earlier-batch feature
// until the session resolved it). We test the raw validate path so this is independent of
// whether the session has run placeholder resolution.
TEST_CASE("N4: validate_document accepts same-batch placeholder in refs.features") {
    json canon;
    canon["schema"] = "aicad.part/1";
    canon["id"] = "doc1";
    canon["name"] = "PlaceholderFeat";
    canon["units"] = json{{"system", "MMGS"}};
    canon["features"] = json::array({
        json{{"id", "f1"}, {"type", "box"}, {"name", "Block"}, {"suppressed", false},
             {"params", {{"length", 40}, {"width", 30}, {"height", 10}}},
             {"refs", json::object()}},
        json{{"id", "f2"}, {"type", "hole"}, {"name", "Seed"}, {"suppressed", false},
             {"params", {{"style", "simple"}, {"end", "through_all"}}},
             {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}},
        // refs.features contains a same-batch "$1" placeholder — must NOT be rejected as
        // "not a feature id" (Bug N4).
        json{{"id", "f3"}, {"type", "mirror"}, {"name", "Mir"}, {"suppressed", false},
             {"params", json::object()},
             {"refs", {{"plane", "plane.right"}, {"features", json::array({"$1"})}}}},
    });
    std::vector<std::string> verrs = chudware::doc::validate_document(canon);
    for (const auto& e : verrs) MESSAGE("N4 placeholder validation error: " << e);
    // No error should reference refs.features (the placeholder gate).
    bool feat_gate_fired = false;
    for (const auto& e : verrs) {
        if (e.find("refs.features") != std::string::npos &&
            e.find("not a feature id") != std::string::npos) {
            feat_gate_fired = true;
        }
    }
    CHECK_MESSAGE(!feat_gate_fired, "FeatList gate rejected a valid $<N> placeholder");
}

// N5. refs.offset on a sketch feature must be RECOGNIZED (not "unknown ref slot for sketch").
// The sketch compiler already reads `offset` from refs or params; the validation
// gate was missing the slot declaration. The slot is optional, so an absent refs.offset is
// also fine.
TEST_CASE("N5: validate_document accepts refs.offset on a sketch feature") {
    json canon;
    canon["schema"] = "aicad.part/1";
    canon["id"] = "doc1";
    canon["name"] = "SketchOffset";
    canon["units"] = json{{"system", "MMGS"}};
    // A sketch with refs.offset set to a numeric dim — must NOT emit "unknown ref slot".
    json offset_dim = json{{"value", 5.0}, {"expr", nullptr}};
    canon["features"] = json::array({
        json{{"id", "f1"}, {"type", "sketch"}, {"name", "Prof"}, {"suppressed", false},
             {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
             {"refs", {{"plane", "plane.top"}, {"offset", offset_dim}}}},
    });
    std::vector<std::string> verrs = chudware::doc::validate_document(canon);
    for (const auto& e : verrs) MESSAGE("N5 sketch offset validation error: " << e);
    bool unknown_slot = false;
    for (const auto& e : verrs) {
        if (e.find("offset") != std::string::npos &&
            e.find("unknown ref slot") != std::string::npos) {
            unknown_slot = true;
        }
    }
    CHECK_MESSAGE(!unknown_slot, "refs.offset on sketch was rejected as unknown slot (Bug N5)");
}

// ============================================================================
// B6 class — "no feature may VANISH or silently empty the document". Each of
// these asserts the CORE PRINCIPLE: a feature that cannot build valid geometry
// must appear in feature_status with ok:false + a clear message AND leave the
// prior body intact — never disappear from the status / never reduce the doc to
// "no bodies" silently. (The per-branch guards plus the systemic backstop in
// compile_document's per-feature loop enforce this.)
// ============================================================================

// B6-2: an oversize all-edge cube fillet must correct the size while
// preserving all twelve rounds and the valid surviving solid.
TEST_CASE("B6-2: oversize all-edges fillet corrects to a sound rounded cube") {
    const double S = 10.0;
    json doc;
    doc["features"] = json::array({
        json{{"id", "cube"}, {"type", "box"}, {"length", S}, {"width", S}, {"height", S}},
        // "all edges" query + radius 8 (> half the 10mm edge) -> infeasible everywhere.
        json{{"id", "fil"}, {"type", "fillet"}, {"body", "cube"}, {"radius", 8.0},
             {"edges", json{{"of", "edge"}}}},
    });
    CompileResult r = compile_document(doc, json::object());

    const auto* fil = status_of(r, "fil");
    REQUIRE(fil != nullptr);
    REQUIRE_MESSAGE(fil->ok, fil->error);
    const json& report = fil->data.at("fillet");
    const double radius = report.at("effective").at("radius").get<double>();
    CHECK(report.at("requested").at("radius") == 8.0);
    CHECK(report.at("adjustment") == "upper");
    CHECK(report.at("selected_edges") == 12);
    CHECK(report.at("covered_edges") == 12);
    CHECK(radius > 0.0);
    CHECK(radius < 8.0);
    REQUIRE(radius <= S / 2.0 + 1e-5);
    REQUIRE(r.body_count == 1);
    REQUIRE(r.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(r.shapes.front()).IsValid());
    CHECK(genuine_free_edges(r.shapes.front()) == 0);
    const double core = S - 2 * radius;
    const double expected = core * core * core + 6 * radius * core * core +
                            3 * M_PI * radius * radius * core +
                            (4.0 * M_PI / 3.0) * radius * radius * radius;
    CHECK(exact_shape_volume(r.shapes.front()) == doctest::Approx(expected).epsilon(1e-4));
    CHECK(r.volume < S * S * S);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(dm.bodies[0], lo, hi);
    CHECK((hi[0] - lo[0]) == doctest::Approx(S).epsilon(1e-3));
    CHECK((hi[2] - lo[2]) == doctest::Approx(S).epsilon(1e-3));
}

TEST_CASE("oversize multi-edge fillet reports its clamped radius") {
    const double requested = 100.0;
    const json doc{{"features", json::array({
        json{{"id", "stock"}, {"type", "box"}, {"length", 40.0}, {"width", 6.0}, {"height", 20.0}},
        json{{"id", "round"}, {"type", "fillet"}, {"body", "stock"}, {"radius", requested},
             {"dir", json::array({0, 0, 1})}},
    })}};
    const CompileResult result = compile_document(doc, json::object());
    const auto* round = status_of(result, "round");
    REQUIRE(round != nullptr);
    REQUIRE_MESSAGE(round->ok, round->error);
    const json& report = round->data.at("fillet");
    const double effective = report.at("effective").at("radius").get<double>();
    CHECK(report.at("requested").at("radius") == requested);
    CHECK(report.at("requested").at("radius2").is_null());
    CHECK(report.at("effective").at("radius2").is_null());
    CHECK(report.at("adjustment") == "upper");
    CHECK(report.at("selected_edges") == 4);
    CHECK(report.at("covered_edges") == 4);
    CHECK(report.at("probes").get<int>() > 1);
    CHECK(effective > 0.0);
    CHECK(effective < 3.0);
    REQUIRE(result.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(result.shapes.front()).IsValid());
    CHECK(genuine_free_edges(result.shapes.front()) == 0);
}

// B6-3: a sweep along a NEAR-STRAIGHT spline path must NEVER silently destroy the
// body. It either builds a valid pipe (volume ~= profile_area * path_length) OR
// errors clearly — but the sweep feature must ALWAYS be present in feature_status,
// and the document must never come back empty with no error.
TEST_CASE("B6-3: sweep on a near-straight spline path never silently vanishes") {
    const double R = 2.0, Hh = 24.0;
    // Profile: circle r=2 on Top.
    json prof;
    prof["id"] = "prof"; prof["type"] = "sketch"; prof["plane"] = "top";
    prof["entities"] = json::array({circle("e1", 0, 0, R)});
    prof["constraints"] = json::array({
        rel("c1", "fix", {"e1.center"}),
        dim("c2", "radius", {"e1"}, R),
    });
    // Path: a near-straight spline up +Z with a tiny lateral wiggle (the degenerate-ish
    // case that used to fold MakePipe / drop the body). On Front, so it lifts to world +Z.
    json path;
    path["id"] = "path"; path["type"] = "sketch"; path["plane"] = "front";
    path["entities"] = json::array({
        json{{"id", "e1"}, {"type", "spline"}, {"construction", false},
             {"points", json::array({json::array({0.0, 0.0}), json::array({0.01, 8.0}),
                                     json::array({0.0, 16.0}), json::array({0.01, Hh})})}},
    });
    path["constraints"] = json::array();

    json doc;
    doc["features"] = json::array({
        prof, path,
        json{{"id", "sw"}, {"type", "sweep"}, {"profile", "prof"}, {"path", "path"}},
    });
    CompileResult r = compile_document(doc, json::object());

    // The sweep status must be present (never vanished).
    const chudware::doc::FeatureStatus* sw = status_of(r, "sw");
    REQUIRE_MESSAGE(sw != nullptr, "sweep feature vanished from feature_status (B6-3 bug)");
    if (sw->ok) {
        // A valid pipe: ~one body, volume close to pi*R^2*Hh (a real swept tube, not a
        // collapsed/zero-volume shape silently committed).
        REQUIRE_MESSAGE(r.body_count >= 1, "ok sweep produced no body (B6-3 vanish)");
        const double expect = 3.14159265 * R * R * Hh;
        MESSAGE("B6-3 sweep volume=" << r.volume << " (expect ~" << expect << ")");
        CHECK(r.volume == doctest::Approx(expect).epsilon(0.05));
    } else {
        // If the kernel could not build it, the failure is LOUD and the doc is not left
        // silently empty by a no-error vanish.
        MESSAGE("B6-3 sweep error (acceptable, clear): " << sw->error);
        CHECK_FALSE(sw->error.empty());
    }
}

// B6-4: a PRIMITIVE boss (cylinder mode:"boss") landing ON an existing box must FUSE
// material into it — the volume increases by pi*r^2*h. It must NOT be a silent no-op
// (the symptom: volume unchanged, no error). cut already worked; boss must mirror it.
TEST_CASE("B6-4: cylinder mode:boss on a box fuses and increases the volume") {
    const double L = 20.0, W = 20.0, Hbox = 10.0;  // box centred on origin, top at z=+5
    const double cr = 3.0, ch = 8.0;               // boss cylinder
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", Hbox}},
        // A cylinder boss whose base sits ON the box top face (z = +Hbox/2) and rises
        // above it -> real added material (centered:false puts the base at `at`).
        json{{"id", "boss"}, {"type", "cylinder"}, {"radius", cr}, {"height", ch},
             {"mode", "boss"}, {"centered", false}, {"at", json::array({0, 0, Hbox / 2.0})}},
    });
    CompileResult r = compile_document(doc, json::object());

    const chudware::doc::FeatureStatus* boss = status_of(r, "boss");
    REQUIRE_MESSAGE(boss != nullptr, "boss feature vanished from feature_status (B6-4)");
    REQUIRE_MESSAGE(boss->ok, "cylinder boss failed to fuse: " << boss->error);
    REQUIRE(r.body_count == 1);  // fused into ONE body, not a 2nd disjoint cylinder

    // The fused volume EXCEEDS the bare box by the cylinder's volume (pi*r^2*h) — the
    // boss added material rather than silently no-op'ing.
    const double box_vol = L * W * Hbox;
    const double cyl_vol = 3.14159265 * cr * cr * ch;
    MESSAGE("B6-4 boss fuse: total=" << r.volume << " box=" << box_vol
            << " +cyl=" << cyl_vol);
    CHECK(r.volume > box_vol + 1.0);  // material was added (not unchanged)
    CHECK(r.volume == doctest::Approx(box_vol + cyl_vol).epsilon(0.02));
}

// Owner attribution through MODIFYING ops. A face a later feature only trims, splits or
// merges keeps its creating feature; the later feature owns only what it GENERATES. Before
// op histories were traced, faces were matched by exact TShape identity, and UnifySameDomain /
// BRepFilletAPI rebuild every face — so the last dress-up feature owned the whole body
// (box+boss+chamfer came back {chamfer: 11}; the user's turntable: one chamfer owned 89 faces).
namespace {
struct OwnedFace {
    GeomAbs_SurfaceType type;
    gp_Dir normal;  // planes only
};
std::map<std::string, std::vector<OwnedFace>> owned_faces(const CompileResult& r) {
    std::map<std::string, std::vector<OwnedFace>> out;
    for (auto it = r.owner_map.begin(); it != r.owner_map.end(); ++it) {
        for (const json& bf : it.value().at("faces")) {
            const int body = bf[0].get<int>(), idx = bf[1].get<int>();
            TopTools_IndexedMapOfShape faces;
            TopExp::MapShapes(r.shapes.at(static_cast<std::size_t>(body - 1)), TopAbs_FACE, faces);
            BRepAdaptor_Surface s(TopoDS::Face(faces.FindKey(idx)));
            OwnedFace f{s.GetType(), gp_Dir(0, 0, 1)};
            if (f.type == GeomAbs_Plane) f.normal = s.Plane().Axis().Direction();
            out[it.key()].push_back(f);
        }
    }
    return out;
}
bool axis_aligned(const gp_Dir& d) {
    return std::abs(std::abs(d.X()) - 1) < 1e-9 || std::abs(std::abs(d.Y()) - 1) < 1e-9 ||
           std::abs(std::abs(d.Z()) - 1) < 1e-9;
}
int face_total(const CompileResult& r) {
    int n = 0;
    for (const TopoDS_Shape& s : r.shapes) {
        TopTools_IndexedMapOfShape faces;
        TopExp::MapShapes(s, TopAbs_FACE, faces);
        n += faces.Extent();
    }
    return n;
}
json owner_box_boss() {
    // 20x20x10 box centred on the origin (top at z=+5) + a r3 x 8 cylinder boss on top.
    return json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", 20.0}, {"width", 20.0}, {"height", 10.0}},
        json{{"id", "boss"}, {"type", "cylinder"}, {"radius", 3.0}, {"height", 8.0},
             {"mode", "boss"}, {"centered", false}, {"at", json::array({0, 0, 5.0})}},
    });
}
}  // namespace

TEST_CASE("owner map: a chamfer owns only its bevel faces; box and boss keep theirs") {
    json doc;
    doc["features"] = owner_box_boss();
    doc["features"].push_back(json{{"id", "ch"}, {"type", "chamfer"}, {"length", 1.0},
                                   {"edges", json{{"of", "edge"}, {"side", "-z"}}}});
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.shapes.size() == 1);
    auto owned = owned_faces(r);
    // Box: its 6 faces (4 sides + bottom trimmed by the bevel, top split by the boss).
    CHECK(owned["blk"].size() == 6);
    // Boss: the cylinder wall + its top cap; its base merged into the box top.
    REQUIRE(owned["boss"].size() == 2);
    CHECK(std::count_if(owned["boss"].begin(), owned["boss"].end(), [](const OwnedFace& f) {
              return f.type == GeomAbs_Cylinder;
          }) == 1);
    // Chamfer: exactly the 4 bevels on the bottom rim, each a tilted plane.
    REQUIRE(owned["ch"].size() == 4);
    for (const OwnedFace& f : owned["ch"]) {
        CHECK(f.type == GeomAbs_Plane);
        CHECK_FALSE(axis_aligned(f.normal));
    }
    CHECK(owned.size() == 3);
    CHECK(face_total(r) == 12);
}

TEST_CASE("owner map: a fillet on the boss rim owns the round; the boss keeps its wall and cap") {
    json doc;
    doc["features"] = owner_box_boss();
    doc["features"].push_back(json{{"id", "fl"}, {"type", "fillet"}, {"radius", 1.0},
                                   {"edges", json{{"of", "edge"}, {"side", "+z"}}}});
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    auto owned = owned_faces(r);
    CHECK(owned["blk"].size() == 6);
    // The fillet trims the boss wall and cap; both stay the boss's.
    REQUIRE(owned["boss"].size() == 2);
    CHECK(std::count_if(owned["boss"].begin(), owned["boss"].end(), [](const OwnedFace& f) {
              return f.type == GeomAbs_Cylinder;
          }) == 1);
    // The round itself: one toroidal blend face.
    REQUIRE(owned["fl"].size() == 1);
    CHECK(owned["fl"][0].type == GeomAbs_Torus);
    CHECK(face_total(r) == 9);
}

TEST_CASE("owner map: a cut owns its bore wall; a later chamfer does not take the box") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", 20.0}, {"width", 20.0}, {"height", 10.0}},
        // Through-bore: a centred r3 x 20 cylinder straddles the whole 10 mm box height.
        json{{"id", "bore"}, {"type", "cylinder"}, {"radius", 3.0}, {"height", 20.0},
             {"mode", "cut"}},
    });
    {
        CompileResult r = compile_document(doc, json::object());
        REQUIRE(r.ok);
        auto owned = owned_faces(r);
        CHECK(owned["blk"].size() == 6);  // top and bottom pierced, still the box's
        REQUIRE(owned["bore"].size() == 1);
        CHECK(owned["bore"][0].type == GeomAbs_Cylinder);
    }
    doc["features"].push_back(json{{"id", "ch"}, {"type", "chamfer"}, {"length", 1.0},
                                   {"edges", json{{"of", "edge"}, {"side", "-z"}}}});
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    auto owned = owned_faces(r);
    CHECK(owned["blk"].size() == 6);
    REQUIRE(owned["bore"].size() == 1);
    CHECK(owned["bore"][0].type == GeomAbs_Cylinder);
    // Every chamfer face is a bevel (a tilted plane on the outer rim or a cone on the bore rim).
    REQUIRE(!owned["ch"].empty());
    for (const OwnedFace& f : owned["ch"])
        CHECK((f.type == GeomAbs_Cone || (f.type == GeomAbs_Plane && !axis_aligned(f.normal))));
    CHECK(static_cast<int>(owned["blk"].size() + owned["bore"].size() + owned["ch"].size()) ==
          face_total(r));
}

// ============================================================================
// W1 / E10 regression tests
// ============================================================================

// W1: a `positions` field placed at the FEATURE TOP LEVEL (outside params) for a
//     hole must be HOISTED into params by op_add_feature, not silently dropped.
//     When dropped the feature built only ONE hole at the face centre; after the hoist
//     it must cut N distinct bores (volume loss proportional to N).
TEST_CASE("W1: top-level positions on hole feature produces N holes (not just 1)") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    // A 60×60×20 plate.  Two holes: [u,v]=(-15,0) and (+15,0) on the top face.
    // Each hole is 10mm diameter, through_all (depth=20).  Volume lost = 2 * pi*5^2*20.
    const double L = 60.0, W = 60.0, H = 20.0, R = 5.0;
    const double plate_vol = L * W * H;
    const double bore_vol  = 3.14159265 * R * R * H;  // one bore

    json nr = doc_new("part", "W1TopLevelPositions");
    const std::string id = nr.at("doc_id").get<std::string>();

    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"},
                 {"params", {{"length", dimv(L)}, {"width", dimv(W)}, {"height", dimv(H)}}}}}},
        // positions placed at the FEATURE TOP LEVEL — Bug W1 path.
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "hole"},
                 {"params", {{"style", "simple"}, {"end", "through_all"},
                             {"diameter", dimv(2.0 * R)}}},
                 // positions at the FEATURE TOP LEVEL (NOT inside params) — Bug W1 path:
                 {"positions", json::array({json::array({-15.0, 0.0}),
                                           json::array({ 15.0, 0.0})})},
                 {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    const json& fs = resp.at("rebuild").at("feature_status");
    for (const auto& s : fs)
        CHECK_MESSAGE(status_err(s).empty(), "W1 feature failed: " << status_err(s));

    const double vol = resp.value("volume", 0.0);
    MESSAGE("W1 top-level positions: vol=" << vol
            << " plate=" << plate_vol << " -2bores=" << (plate_vol - 2.0 * bore_vol));
    // Two bores must be cut; if only one is cut the volume is off by ~bore_vol.
    CHECK(vol == doctest::Approx(plate_vol - 2.0 * bore_vol).epsilon(0.03));
}

// E10: a numeric body index passed as `body` (e.g. body:2) must produce a CLEAR,
//      actionable error rather than silently moving the wrong (current/last) body.
//      The error message must mention the advice to use a feature id like 'f3'.
TEST_CASE("E10: numeric body index in transform gives a clear actionable error") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    json nr = doc_new("part", "E10NumericBodyIndex");
    const std::string id = nr.at("doc_id").get<std::string>();

    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "box"},
                 {"params", {{"length", dimv(10)}, {"width", dimv(10)}, {"height", dimv(10)}}}}}},
        // body:2 is a numeric index — not a valid feature id.
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "transform"},
                 {"body", 2},
                 {"translate", json::array({5.0, 0.0, 0.0})}}}},
    });
    // A numeric body index is unresolvable, so the atomic batch is REJECTED. doc_apply_ops
    // RETURNS an in-band rejection (rc 0, no throw — the batch-atomicity contract): the
    // transform feature's status is ok:false carrying a clear, actionable error (rather than
    // silently moving the wrong body). The pre-batch tree is left untouched.
    json resp;
    CHECK_NOTHROW(resp = doc_apply_ops(id, -1, ops, false));
    json fs = resp.at("rebuild").at("feature_status");
    // Some feature in the batch failed -> the response is a rejection (not every status ok).
    bool any_failed = false;
    std::string transform_err;
    for (const json& st : fs)
        if (!st.value("ok", true)) {
            any_failed = true;
            if (st.contains("error") && st["error"].is_string())
                transform_err = st["error"].get<std::string>();
        }
    MESSAGE("E10 numeric body error: " << transform_err);
    CHECK_MESSAGE(any_failed,
        "E10: numeric body:2 should reject the batch (feature_status ok:false)");
    // The error must be actionable — mention a feature id like 'f3'.
    CHECK((transform_err.find("f3") != std::string::npos ||
           transform_err.find("feature id") != std::string::npos));
}

// ===========================================================================
// 12. THREAD feature: a one-op helical ISO-60° thread cut on a cylindrical face.
//     (a) An M8 EXTERNAL thread on a Ø8 x 20 cylinder builds a single VALID solid
//         whose volume is REDUCED from the plain cylinder. (b) Explicit COSMETIC mode
//         succeeds without changing the geometry.
// ===========================================================================

// A small helper: total solid volume of a CompileResult's surviving shapes.
static double total_shape_volume(const CompileResult& r) {
    double v = 0.0;
    for (const TopoDS_Shape& s : r.shapes) {
        if (s.IsNull()) continue;
        GProp_GProps g;
        BRepGProp::VolumeProperties(s, g);
        v += g.Mass();
    }
    return v;
}

TEST_CASE("vertex chamfer cuts only the selected box corner") {
    const double side = 20.0, setback = 2.0;
    const json base_feature{{"id", "blk"}, {"type", "box"},
                            {"length", side}, {"width", side}, {"height", side}};
    json doc{{"features", json::array({base_feature})}};
    CompileResult base = compile_document(doc, json::object());
    REQUIRE(base.ok);
    REQUIRE(base.shapes.size() == 1);
    TopTools_IndexedMapOfShape base_faces;
    TopExp::MapShapes(base.shapes.front(), TopAbs_FACE, base_faces);

    const json vertex = chudware::doc::make_pick_selector(
        base.shapes.front(), "vertex", 1, std::nullopt);
    REQUIRE(vertex.is_object());
    doc["features"].push_back(
        json{{"id", "ch"}, {"type", "chamfer"},
             {"params", {{"type", "vertex"}, {"length", setback}}},
             {"refs", {{"vertices", json::array({vertex})}}}});
    CompileResult cut = compile_document(doc, json::object());
    const auto* status = status_of(cut, "ch");
    REQUIRE(status != nullptr);
    REQUIRE_MESSAGE(status->ok, status->error);
    REQUIRE(cut.shapes.size() == 1);
    TopTools_IndexedMapOfShape cut_faces;
    TopExp::MapShapes(cut.shapes.front(), TopAbs_FACE, cut_faces);
    CHECK(cut_faces.Extent() == base_faces.Extent() + 1);
    CHECK(total_shape_volume(base) - total_shape_volume(cut) ==
          doctest::Approx(setback * setback * setback / 6.0).epsilon(1e-4));
    CHECK(BRepCheck_Analyzer(cut.shapes.front()).IsValid());

    const json second = chudware::doc::make_pick_selector(
        base.shapes.front(), "vertex", 2, std::nullopt);
    REQUIRE(second.is_object());
    doc["features"][1]["refs"]["vertices"].push_back(second);
    CompileResult two_corners = compile_document(doc, json::object());
    const auto* two_status = status_of(two_corners, "ch");
    REQUIRE(two_status != nullptr);
    REQUIRE_MESSAGE(two_status->ok, two_status->error);
    REQUIRE(two_corners.shapes.size() == 1);
    TopTools_IndexedMapOfShape two_faces;
    TopExp::MapShapes(two_corners.shapes.front(), TopAbs_FACE, two_faces);
    CHECK(two_faces.Extent() == base_faces.Extent() + 2);
    CHECK(total_shape_volume(base) - total_shape_volume(two_corners) ==
          doctest::Approx(2.0 * setback * setback * setback / 6.0).epsilon(1e-4));

    doc["features"][1]["params"]["length"] = side;
    CompileResult too_long = compile_document(doc, json::object());
    const auto* too_long_status = status_of(too_long, "ch");
    REQUIRE(too_long_status != nullptr);
    CHECK_FALSE(too_long_status->ok);
    CHECK(too_long_status->error.find("shorter than every incident edge") !=
          std::string::npos);
}

TEST_CASE("distance-angle chamfer measures its leg on the selected face") {
    const json base_feature{{"id", "blk"}, {"type", "box"},
                            {"length", 20.0}, {"width", 20.0}, {"height", 20.0}};
    json doc{{"features", json::array({base_feature})}};
    CompileResult base = compile_document(doc, json::object());
    REQUIRE(base.ok);
    REQUIRE(base.shapes.size() == 1);
    const TopoDS_Shape& shape = base.shapes.front();
    TopTools_IndexedMapOfShape edges, faces;
    TopExp::MapShapes(shape, TopAbs_EDGE, edges);
    TopExp::MapShapes(shape, TopAbs_FACE, faces);
    TopTools_IndexedDataMapOfShapeListOfShape edge_faces;
    TopExp::MapShapesAndAncestors(shape, TopAbs_EDGE, TopAbs_FACE, edge_faces);
    REQUIRE(edge_faces.Contains(edges(1)));
    REQUIRE_FALSE(edge_faces.FindFromKey(edges(1)).IsEmpty());
    const int face_index = faces.FindIndex(edge_faces.FindFromKey(edges(1)).First());
    REQUIRE(face_index > 0);
    const json edge_sel = chudware::doc::make_pick_selector(shape, "edge", 1, std::nullopt);
    const json face_sel =
        chudware::doc::make_pick_selector(shape, "face", face_index, std::nullopt);
    REQUIRE(edge_sel.is_object());
    REQUIRE(face_sel.is_object());
    auto run = [&](const char* subtype, double angle, bool with_face) {
        json params{{"type", subtype}, {"length", 2.0}};
        if (angle > 0.0) params["angle"] = angle;
        json refs{{"edges", json::array({edge_sel})}};
        if (with_face) refs["reference_face"] = face_sel;
        doc["features"].push_back(
            json{{"id", "ch"}, {"type", "chamfer"}, {"params", params}, {"refs", refs}});
        CompileResult result = compile_document(doc, json::object());
        doc["features"].erase(doc["features"].size() - 1);
        return result;
    };
    CompileResult symmetric = run("symmetric", 0.0, false);
    CompileResult forty_five = run("distance_angle", 45.0, true);
    CompileResult thirty = run("distance_angle", 30.0, true);
    CompileResult default_face = run("distance_angle", 45.0, false);
    for (const CompileResult* result : {&symmetric, &forty_five, &thirty, &default_face}) {
        const auto* status = status_of(*result, "ch");
        REQUIRE(status != nullptr);
        REQUIRE_MESSAGE(status->ok, status->error);
        REQUIRE(result->shapes.size() == 1);
    }
    CHECK(total_shape_volume(forty_five) ==
          doctest::Approx(total_shape_volume(symmetric)).epsilon(1e-5));
    CHECK(total_shape_volume(default_face) ==
          doctest::Approx(total_shape_volume(forty_five)).epsilon(1e-5));
    CHECK(std::abs(total_shape_volume(thirty) - total_shape_volume(forty_five)) > 1.0);

    // Both supporting faces have been trimmed. Their live ids must yield the
    // original input selectors, including when editing a non-45 degree bevel.
    CHECK_FALSE(status_of(symmetric, "ch")->data.contains("chamfer_reference_faces"));
    for (const auto* result : {&default_face, &forty_five, &thirty}) {
        const auto& data = status_of(*result, "ch")->data;
        REQUIRE(data.contains("chamfer_reference_faces"));
        const auto& refs = data.at("chamfer_reference_faces");
        REQUIRE(refs.size() == 2);
        CHECK(refs[0].at("face_id") != refs[1].at("face_id"));
        bool found = false;
        for (const auto& ref : refs) {
            const auto& input = ref.at("selector");
            const int face_id = ref.at("face_id").get<int>();
            const auto live = chudware::doc::make_pick_selector(
                result->shapes.front(), "face", face_id, std::nullopt);
            REQUIRE(live.is_object());
            CHECK(live.at("normal") == input.at("normal"));
            CHECK(live.at("area_or_len").get<double>() < input.at("area_or_len").get<double>());
            CHECK(input.at("area_or_len").get<double>() == doctest::Approx(400.0));
            found |= input == face_sel;
        }
        CHECK(found);
        CHECK_FALSE(data.contains("reference_rebinds"));
    }
}

TEST_CASE("unsupported dress variants and missing sizes refuse by name") {
    const json base{{"id", "blk"}, {"type", "box"},
                    {"length", 20.0}, {"width", 20.0}, {"height", 20.0}};
    auto refusal = [&](json feature, const std::string& expected) {
        json doc{{"features", json::array({base, feature})}};
        CompileResult r = compile_document(doc, json::object());
        const auto* status = status_of(r, "bad");
        REQUIRE(status != nullptr);
        CHECK_FALSE(status->ok);
        CHECK(status->error.find(expected) != std::string::npos);
        CHECK(r.body_count == 1);
    };
    refusal(json{{"id", "bad"}, {"type", "fillet"},
                 {"params", {{"type", "full_round"}}}},
            "fillet type 'full_round' is not supported");
    refusal(json{{"id", "bad"}, {"type", "fillet"},
                 {"params", {{"type", "face"}}}},
            "fillet type 'face' is not supported");
    refusal(json{{"id", "bad"}, {"type", "draft"},
                 {"params", {{"mode", "parting_line"}}}},
            "draft mode 'parting_line' is not supported");
    refusal(json{{"id", "bad"}, {"type", "draft"},
                 {"params", {{"mode", "step"}}}},
            "draft mode 'step' is not supported");
    refusal(json{{"id", "bad"}, {"type", "fillet"}}, "missing required radius");
    refusal(json{{"id", "bad"}, {"type", "chamfer"}}, "missing required distance/length");
}

TEST_CASE("thread: M8 external cut reduces a Ø8x20 cylinder's volume to a valid solid") {
    // Base: a Ø8 (radius 4) x 20 cylinder. find_metric("M8") -> major 8, pitch 1.25.
    const double R = 4.0, H = 20.0;
    // The cylindrical (lateral) face, addressed in plain words by surface kind.
    const json cyl_face = json{{"of", "face"}, {"surf", "cylindrical"}};

    // (a) the PLAIN cylinder volume, for the material-removed comparison.
    double plain_vol = 0.0;
    {
        json doc;
        doc["features"] = json::array({
            json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", R}, {"height", H}},
        });
        CompileResult r = compile_document(doc, json::object());
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        plain_vol = total_shape_volume(r);
        CHECK(plain_vol == doctest::Approx(PI * R * R * H).epsilon(0.02));
    }

    // (b) the THREADED cylinder: M8 external, 18mm of thread run.
    json doc;
    doc["features"] = json::array({
        json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", R}, {"height", H}},
        json{{"id", "thr"}, {"type", "thread"}, {"size", "M8"}, {"length", 18.0},
             {"style", "external"}, {"mode", "cut"}, {"target_face", cyl_face}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    const chudware::doc::FeatureStatus* thr = status_of(r, "thr");
    REQUIRE(thr != nullptr);
    CHECK(thr->ok);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);           // the threaded body REPLACES the cylinder

    // The surviving threaded body is a valid solid.
    REQUIRE(r.shapes.size() == 1);
    REQUIRE_FALSE(r.shapes[0].IsNull());
    CHECK(BRepCheck_Analyzer(r.shapes[0]).IsValid());

    const double threaded_vol = total_shape_volume(r);
    MESSAGE("M8 thread: plain_vol=" << plain_vol << " threaded_vol=" << threaded_vol);
    // A real helical cut removes material, but leaves a substantial shaft.
    CHECK(threaded_vol < plain_vol - 1e-3);
    CHECK(threaded_vol > 0.5 * plain_vol);
}

TEST_CASE("thread: cosmetic mode succeeds with no geometry change") {
    const double R = 4.0, H = 20.0;
    const json cyl_face = json{{"of", "face"}, {"surf", "cylindrical"}};
    json doc;
    doc["features"] = json::array({
        json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", R}, {"height", H}},
        json{{"id", "thr"}, {"type", "thread"}, {"size", "M8"}, {"length", 18.0},
             {"mode", "cosmetic"}, {"target_face", cyl_face}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    const chudware::doc::FeatureStatus* thr = status_of(r, "thr");
    REQUIRE(thr != nullptr);
    CHECK(thr->ok);
    CHECK(thr->error.empty());
    // Cosmetic mode is intentionally a lightweight representation.
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    REQUIRE(r.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(r.shapes[0]).IsValid());
    // Volume is the UNTOUCHED cylinder (no geometry change).
    const double v = total_shape_volume(r);
    MESSAGE("cosmetic thread: volume=" << v << " (plain=" << PI * R * R * H << ")");
    CHECK(v == doctest::Approx(PI * R * R * H).epsilon(0.02));
}

TEST_CASE("thread: draft flags are provisional proxies, not real geometry success") {
    const char* flag = "preview";
    SUBCASE("preview") {}
    SUBCASE("draft") { flag = "draft"; }
    json doc{{"features", json::array({
        json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", 6.0}, {"height", 10.0}},
        json{{"id", "thr"}, {"type", "thread"}, {"size", "M12"}, {"mode", "cut"},
             {"turns", 1}, {"target_face", {{"of", "face"}, {"surf", "cylindrical"}}}}
    })}};
    doc["features"][1][flag] = true;
    const CompileResult preview = compile_document(doc, json::object());
    REQUIRE(preview.ok);
    REQUIRE(preview.body_count == 1);
    const double plain = PI * 6.0 * 6.0 * 10.0;
    CHECK(total_shape_volume(preview) < plain - 1e-4);

    // Without the proxy flag the same cap cannot cover the requested run.
    doc["features"][1].erase(flag);
    const CompileResult final = compile_document(doc, json::object());
    const auto* status = status_of(final, "thr");
    REQUIRE(status != nullptr);
    CHECK_FALSE(status->ok);
    CHECK_FALSE(status->error.empty());
    CHECK_FALSE(final.ok);
    REQUIRE(final.body_count == 1);
    CHECK(total_shape_volume(final) == doctest::Approx(plain).epsilon(1e-5));
}

TEST_CASE("thread: final M12 apply replaces the preview with a real cut") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "ThreadFinalCut").at("doc_id");
    struct Close {
        std::string id;
        ~Close() { doc_close(id); }
    } close{id};
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    const json cylinder = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"},
            {"params", {{"radius", 6.0}, {"height", 10.0}, {"centered", true}}}}}}
    }), false);
    REQUIRE(cylinder.at("rebuild").at("ok").get<bool>());
    const double plain = doc_eval_mass(id, 0).at("volume_mm3").get<double>();
    REQUIRE(plain == doctest::Approx(PI * 6.0 * 6.0 * 10.0).epsilon(1e-5));

    // Use the same native face-pick selector as the interactive editor.
    json face;
    for (int i = 1; i <= 3; ++i) {
        const json selector = doc_resolve_pick(id, 1, "face", i).at("selector");
        if (selector.value("surf", std::string()) == "cylinder") {
            face = selector;
            break;
        }
    }
    REQUIRE(face.is_object());
    const json preview = doc_apply_ops(id, cylinder.at("revision").get<long>(), json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "thread"}, {"name", "Thread"},
            {"params", {{"size", "M12"}, {"mode", "cut"}, {"style", "external"},
                        {"turns", 3}, {"preview", true}}},
            {"refs", {{"target_face", face}}}}}}
    }), false);
    REQUIRE_MESSAGE(preview.at("rebuild").at("ok").get<bool>(),
                    status_err(preview.at("rebuild").at("feature_status").back()));
    const std::string thread = preview.at("id_map").at("$0");
    const double proxy = doc_eval_mass(id, 0).at("volume_mm3").get<double>();
    REQUIRE(proxy < plain - 1e-4);

    // A preview can be displayed with a restrictive turn cap, but removing the
    // flag must run real geometry and reject an insufficient cap atomically.
    const json invalid = doc_apply_ops(id, preview.at("revision").get<long>(), json::array({
        {{"op", "edit_feature"}, {"id", thread}, {"params", {{"preview", nullptr}, {"turns", 1}}}}
    }), false);
    REQUIRE(invalid.contains("rejected_tree"));
    CHECK_FALSE(invalid.at("rebuild").at("ok").get<bool>());
    const json& invalid_status = invalid.at("rebuild").at("feature_status").back();
    CHECK_FALSE(invalid_status.at("ok").get<bool>());
    CHECK_FALSE(status_err(invalid_status).empty());
    CHECK(invalid.at("revision") == preview.at("revision"));
    CHECK(invalid.at("tree") == preview.at("tree"));
    CHECK(invalid.at("tess") == preview.at("tess"));
    CHECK(doc_eval_mass(id, 0).at("volume_mm3").get<double>() == doctest::Approx(proxy));

    // A final edit clears the transient proxy and the optional turn cap, and
    // supplies the custom dimensions used by the property manager.
    const json final = doc_apply_ops(id, preview.at("revision").get<long>(), json::array({
        {{"op", "edit_feature"}, {"id", thread},
            {"params", {{"size", nullptr}, {"turns", nullptr}, {"preview", nullptr},
                        {"custom_size", true}, {"major_dia", dimv(12.0)},
                        {"pitch", dimv(1.75)}, {"full_length", true},
                        {"mode", "cut"}, {"style", "external"}, {"form", "v"},
                        {"handedness", "right"}, {"starts", 1}, {"flip", false}}}}
    }), false);
    const json& status = final.at("rebuild").at("feature_status").back();
    REQUIRE_MESSAGE(status.at("ok").get<bool>(), status_err(status));
    REQUIRE(final.at("rebuild").at("ok").get<bool>());
    REQUIRE_FALSE(final.contains("rejected_tree"));
    const json& params = final.at("tree").at("features").back().at("params");
    CHECK_FALSE(params.contains("preview"));
    CHECK_FALSE(params.contains("turns"));
    CHECK_FALSE(params.contains("size"));
    REQUIRE_FALSE(final.at("tess").at("aicm_path").get<std::string>().empty());
    const double actual = doc_eval_mass(id, 0).at("volume_mm3").get<double>();
    CHECK(actual < plain - 1e-4);
    CHECK(actual > 0.5 * plain);
    CHECK(std::abs(actual - proxy) > 1e-4);
}

TEST_CASE("thread: failed real operations preserve native state and history") {
    using namespace chudware::doc;
    const char* mode = "cut";
    SUBCASE("cut") {}
    SUBCASE("raised") { mode = "raised"; }
    const std::string id = doc_new("part", "RejectedThread").at("doc_id");
    const std::string foreign = doc_new("part", "ThreadForeign").at("doc_id");
    struct Close {
        std::string first, second;
        ~Close() { doc_close(first); doc_close(second); }
    } close{id, foreign};

    const json cylinder = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"},
            {"params", {{"radius", 6.0}, {"height", 10.0}, {"centered", true}}}}}}
    }), false);
    REQUIRE(cylinder.at("rebuild").at("ok").get<bool>());
    const std::string cylinder_id = cylinder.at("id_map").at("$0");
    const json changed = doc_apply_ops(id, cylinder.at("revision").get<long>(), json::array({
        {{"op", "edit_feature"}, {"id", cylinder_id}, {"params", {{"height", 12.0}}}}
    }), false);
    REQUIRE(changed.at("rebuild").at("ok").get<bool>());
    const json before = doc_undo(id);  // retain a redo entry while testing rejection
    const json prior_tree = doc_tree(id);
    REQUIRE(prior_tree.at("tree") == cylinder.at("tree"));
    const json peer = doc_apply_ops(foreign, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 3.0}, {"width", 4.0}, {"height", 5.0}}}}}}
    }), false);
    REQUIRE(peer.at("rebuild").at("ok").get<bool>());
    const json peer_tree = doc_tree(foreign);
    const auto bytes_at = [](const std::string& uri) {
        chudware::aicm_handoff::Mapping mapping;
        std::string error;
        REQUIRE_MESSAGE(chudware::aicm_handoff::map(uri, mapping, error), error);
        const std::vector<uint8_t> bytes(mapping.data, mapping.data + mapping.size);
        chudware::aicm_handoff::unmap(mapping);
        return bytes;
    };
    const std::string uri = before.at("tess").at("aicm_path");
    const std::string peer_uri = peer.at("tess").at("aicm_path");
    REQUIRE_FALSE(uri.empty());
    REQUIRE_FALSE(peer_uri.empty());
    const auto original_mesh = bytes_at(uri);
    const auto peer_mesh = bytes_at(peer_uri);
    const double original_volume = doc_eval_mass(id, 0).at("volume_mm3").get<double>();

    // A positive but sub-tolerance pitch reaches the real geometry builder and
    // cannot form a thread. Change earlier geometry in the same candidate so
    // publishing its partial mesh would be observable.
    const json candidate = json::array({
        {{"op", "edit_feature"}, {"id", cylinder_id}, {"params", {{"height", 11.0}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "thread"}, {"name", "Bad thread"},
            {"params", {{"major_dia", 12.0}, {"pitch", 1e-7},
                        {"mode", mode}, {"style", "external"}}},
            {"refs", {{"target_face", {{"of", "face"}, {"surf", "cylinder"}}}}}}}}
    });
    const json predicted = doc_dry_run_ops(id, candidate);
    CHECK_FALSE(predicted.at("ok").get<bool>());
    CHECK(predicted.at("source_revision") == prior_tree.at("revision"));
    const json& predicted_status = predicted.at("rebuild").at("feature_status").back();
    CHECK_FALSE(predicted_status.at("ok").get<bool>());
    CHECK_FALSE(status_err(predicted_status).empty());
    CHECK(doc_tree(id) == prior_tree);
    const json rejected = doc_apply_ops(id, prior_tree.at("revision").get<long>(), candidate, false);
    REQUIRE(rejected.contains("rejected_tree"));
    CHECK_FALSE(rejected.at("rebuild").at("ok").get<bool>());
    const json& failure = rejected.at("rebuild").at("feature_status").back();
    CHECK_FALSE(failure.at("ok").get<bool>());
    CHECK_FALSE(status_err(failure).empty());
    CHECK(failure.at("id") == rejected.at("rejected_tree").at("features").back().at("id"));
    CHECK(rejected.at("rejected_tree").at("features").back().at("type") == "thread");
    CHECK(rejected.at("revision") == prior_tree.at("revision"));
    CHECK(rejected.at("tree") == prior_tree.at("tree"));
    CHECK(rejected.at("tess") == before.at("tess"));
    CHECK(bytes_at(uri) == original_mesh);
    CHECK(doc_tree(id) == prior_tree);
    CHECK(doc_eval_mass(id, 0).at("volume_mm3").get<double>() == doctest::Approx(original_volume));
    const json active = doc_activate(id);
    CHECK(active.at("revision") == prior_tree.at("revision"));
    CHECK(active.at("tess") == before.at("tess"));
    CHECK(bytes_at(active.at("tess").at("aicm_path")) == original_mesh);

    CHECK(doc_tree(foreign) == peer_tree);
    CHECK(bytes_at(peer_uri) == peer_mesh);
    CHECK(doc_activate(foreign).at("tess") == peer.at("tess"));
    CHECK(doc_undo(foreign).at("tree").at("features").empty());
    CHECK(doc_redo(foreign).at("tree") == peer_tree.at("tree"));
    CHECK(doc_redo(id).at("tree") == changed.at("tree"));
    CHECK(doc_undo(id).at("tree") == prior_tree.at("tree"));
    CHECK(doc_undo(id).at("tree").at("features").empty());
}

// ===========================================================================
// 13. TEXT feature: a one-op emboss/engrave of a string onto a PLANAR face.
//     (a) An ENGRAVE on a box's top face leaves a single VALID solid whose volume is
//         REDUCED (a recessed mark removes material). (b) An EMBOSS ADDS material
//         (raised mark). Either may gracefully fall back (body unchanged + "unmarked"
//         warning) if no font is available or the boolean is degenerate — the part is
//         never broken. The bundled Rubik (assets/fonts, found from the checkout) is the
//         default font, so the real path is exercised on every platform.
// ===========================================================================

// The default font must be the BUNDLED Rubik found from the checkout, not whatever system font
// the Unix scan hits first. ctest runs with cwd = the build dir (not the repo root), and an image
// whose only system fonts are variable fonts marked nothing ("detached bodies" -> unmarked).
TEST_CASE("text: the font resolver finds the bundled fonts from a checkout build tree") {
    namespace fs = std::filesystem;
    const fs::path regular(::geom::resolve_font_path(""));
    CHECK(regular.filename().string() == "Rubik-Regular.ttf");
    CHECK(fs::is_regular_file(regular));
    CHECK(fs::path(::geom::resolve_font_path("bold")).filename().string() == "Rubik-Bold.ttf");
    CHECK(fs::path(::geom::resolve_font_path("mono")).filename().string() ==
          "JetBrainsMono-Regular.ttf");
}

// Resolution order: an explicit CHUDWARE_DIST font directory outranks every install-relative and
// source-checkout location, and an absent dist dir falls through to the bundled fonts.
TEST_CASE("text: CHUDWARE_DIST outranks the install-relative and checkout font dirs") {
    namespace fs = std::filesystem;
    const fs::path dist = fs::temp_directory_path() /
        ("chudware-font-dist-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dist / "assets" / "fonts");
    { std::ofstream(dist / "assets" / "fonts" / "Rubik-Regular.ttf") << "stub"; }
    const char* previous = std::getenv("CHUDWARE_DIST");
    const std::string saved = previous ? previous : "";
    const auto set_dist = [](const std::string& value) {
#ifdef _WIN32
        _putenv_s("CHUDWARE_DIST", value.c_str());
#else
        if (value.empty()) ::unsetenv("CHUDWARE_DIST"); else ::setenv("CHUDWARE_DIST", value.c_str(), 1);
#endif
    };
    set_dist(dist.string());
    const fs::path picked(::geom::resolve_font_path(""));
    set_dist((dist / "missing").string());  // dist dir without fonts: fall through
    const fs::path fallthrough(::geom::resolve_font_path(""));
    set_dist(saved);
    std::error_code ec;
    fs::remove_all(dist, ec);
    CHECK(picked == dist / "assets" / "fonts" / "Rubik-Regular.ttf");
    CHECK(fallthrough.filename().string() == "Rubik-Regular.ttf");
    CHECK(fallthrough != picked);
}

TEST_CASE("text: engrave on a box top face removes material to a valid solid") {
    const double L = 40.0, W = 30.0, Hh = 20.0;
    const json top_face = json{{"of", "face"}, {"side", "top"}};

    const double plain_vol = L * W * Hh;
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", Hh}},
        json{{"id", "txt"}, {"type", "text"}, {"text", "A1"}, {"height", 6.0},
             {"depth", 1.5}, {"mode", "engrave"}, {"target_face", top_face}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    const chudware::doc::FeatureStatus* tx = status_of(r, "txt");
    REQUIRE(tx != nullptr);
    CHECK(tx->ok);                        // the text feature ran (mark or graceful fallback)
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);           // the marked body REPLACES the box
    REQUIRE(r.shapes.size() == 1);
    REQUIRE_FALSE(r.shapes[0].IsNull());
    CHECK(BRepCheck_Analyzer(r.shapes[0]).IsValid());

    const double marked_vol = total_shape_volume(r);
    MESSAGE("engrave: plain_vol=" << plain_vol << " marked_vol=" << marked_vol
            << " warning='" << tx->warning << "'");
    if (tx->warning.find("unmarked") != std::string::npos) {
        // Graceful fallback (no font / degenerate boolean): the box is unchanged.
        CHECK(marked_vol == doctest::Approx(plain_vol).epsilon(1e-3));
    } else {
        // The engrave cut a recess: volume DOWN, but only a sliver (a 6mm-tall 2-char
        // mark 1.5mm deep is a tiny fraction of a 40x30x20 block).
        CHECK(marked_vol < plain_vol - 1e-3);
        CHECK(marked_vol > 0.95 * plain_vol);
    }
}

TEST_CASE("text: emboss on a box top face adds material to a valid solid") {
    const double L = 40.0, W = 30.0, Hh = 20.0;
    const json top_face = json{{"of", "face"}, {"side", "top"}};
    const double plain_vol = L * W * Hh;
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", Hh}},
        json{{"id", "txt"}, {"type", "text"}, {"text", "OK"}, {"height", 6.0},
             {"depth", 1.0}, {"mode", "emboss"}, {"target_face", top_face}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    const chudware::doc::FeatureStatus* tx = status_of(r, "txt");
    REQUIRE(tx != nullptr);
    CHECK(tx->ok);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    REQUIRE(r.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(r.shapes[0]).IsValid());

    const double marked_vol = total_shape_volume(r);
    MESSAGE("emboss: plain_vol=" << plain_vol << " marked_vol=" << marked_vol
            << " warning='" << tx->warning << "'");
    if (tx->warning.find("unmarked") != std::string::npos) {
        CHECK(marked_vol == doctest::Approx(plain_vol).epsilon(1e-3));
    } else {
        CHECK(marked_vol > plain_vol + 1e-3);     // raised mark ADDS material
        CHECK(marked_vol < 1.05 * plain_vol);
    }
}

TEST_CASE("text: an emboss that overhangs the face is rejected (no detached letters)") {
    // A string far wider than its target face: the off-face glyph prisms fuse onto nothing
    // and would survive as SEPARATE floating solids. The feature must DETECT the body got
    // disconnected (solid count rose) and fall back to the clean part — never ship detached
    // letter bodies as a "successful" emboss.
    const double L = 18.0, W = 9.0, Hh = 8.0;
    const json top_face = json{{"of", "face"}, {"side", "top"}};
    const double plain_vol = L * W * Hh;
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", Hh}},
        json{{"id", "txt"}, {"type", "text"}, {"text", "OVERHANGING"}, {"height", 6.0},
             {"depth", 1.2}, {"mode", "emboss"}, {"target_face", top_face}},
    });
    CompileResult r = compile_document(doc, json::object());
    const chudware::doc::FeatureStatus* tx = status_of(r, "txt");
    REQUIRE(tx != nullptr);
    CHECK(tx->ok);                       // ran (graceful fallback is still ok=true)
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);          // exactly ONE body — no detached letters
    REQUIRE(r.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(r.shapes[0]).IsValid());
    // The body is the clean, UNMARKED box (fallback) — its volume is unchanged.
    const double v = total_shape_volume(r);
    MESSAGE("overhang emboss: vol=" << v << " plain=" << plain_vol
            << " warning='" << tx->warning << "'");
    CHECK(v == doctest::Approx(plain_vol).epsilon(1e-3));
    // Count the solids in the result: must be exactly one (the guard's whole point).
    int nsolids = 0;
    for (TopExp_Explorer ex(r.shapes[0], TopAbs_SOLID); ex.More(); ex.Next()) ++nsolids;
    CHECK(nsolids == 1);
}

// Side-face reading direction (regression). On a VERTICAL face a planar face's parametric X axis
// often points along world Z, which laid the text out VERTICALLY and overflowed a short wall — e.g.
// "Chudware" on a 60x10 front face came out detached -> "overhang"/unmarked fallback. The handler now
// overrides xdir to the horizontal in-plane direction (with "up" toward +Z) for any non-horizontal
// face, so a string that fits the face WIDTH marks cleanly even when far taller than the face HEIGHT.
TEST_CASE("text: emboss on a vertical FRONT face reads horizontally (not off the short axis)") {
    const double L = 60.0, W = 30.0, Hh = 10.0;       // front face = 60 (x) x 10 (z): wide but short
    const json front_face = json{{"of", "face"}, {"side", "front"}};
    const double plain_vol = L * W * Hh;
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", Hh}},
        json{{"id", "txt"}, {"type", "text"}, {"text", "Chudware"}, {"height", 5.0},
             {"depth", 0.8}, {"mode", "emboss"}, {"target_face", front_face}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    const chudware::doc::FeatureStatus* tx = status_of(r, "txt");
    REQUIRE(tx != nullptr);
    CHECK(tx->ok);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    REQUIRE(r.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(r.shapes[0]).IsValid());
    const double marked_vol = total_shape_volume(r);
    MESSAGE("front emboss: plain_vol=" << plain_vol << " marked_vol=" << marked_vol
            << " warning='" << tx->warning << "'");
    // The fix: "Chudware" (~25 mm wide) fits the 60 mm face WIDTH and must not overhang the 10 mm
    // height. With the old vertical xdir it overflowed -> "overhang"/"unmarked"; now it marks.
    CHECK(tx->warning.find("overhang") == std::string::npos);
    CHECK(tx->warning.find("unmarked") == std::string::npos);
    CHECK(marked_vol > plain_vol + 1e-3);   // raised mark ADDS material (proves the mark landed)
    CHECK(marked_vol < 1.05 * plain_vol);
}

// Boolean operand guard: a default-mode ("boss") primitive FUSES into the running body and
// consumes it, so a later explicit boolean that names the consumed feature would silently
// operate on the MERGED body (common(A, A∪B) = A) and return a plausible-but-wrong solid. The
// handler now errors loudly and points at merge:false. The correct form (merge:false keeps the
// second box separate) intersects to the true overlap.
TEST_CASE("boolean: a consumed (auto-merged) operand errors instead of a silent wrong solid") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "ba"}, {"type", "box"}, {"length", 40}, {"width", 40}, {"height", 40}},
        // default mode "boss" -> fuses into ba and CONSUMES ba.
        json{{"id", "bb"}, {"type", "box"}, {"length", 40}, {"width", 40}, {"height", 40},
             {"at", json::array({20, 0, 0})}},
        json{{"id", "cmn"}, {"type", "boolean"}, {"op", "common"}, {"a", "ba"}, {"b", "bb"}},
    });
    CompileResult r = compile_document(doc, json::object());
    const chudware::doc::FeatureStatus* st = status_of(r, "cmn");
    REQUIRE(st != nullptr);
    CHECK_FALSE(st->ok);                                   // not a silent success
    CHECK(st->error.find("merge") != std::string::npos);  // tells the caller to use merge:false
}

TEST_CASE("boolean: a moved operand names its last transform without merge advice") {
    json doc;
    doc["features"] = json::array({
        {{"id", "a"}, {"type", "box"}, {"length", 40}, {"width", 40}, {"height", 40}},
        {{"id", "b"}, {"type", "box"}, {"length", 40}, {"width", 40}, {"height", 40},
         {"merge", false}},
        {{"id", "move1"}, {"type", "transform"}, {"body", "b"}, {"translate", {10,0,0}}},
        {{"id", "move2"}, {"type", "transform"}, {"body", "move1"}, {"translate", {10,0,0}}},
        {{"id", "cmn"}, {"type", "boolean"}, {"op", "common"}, {"a", "a"}, {"b", "b"}},
    });
    const auto r = compile_document(doc, json::object());
    const auto* st = status_of(r, "cmn");
    REQUIRE(st != nullptr);
    CHECK_FALSE(st->ok);
    CHECK(st->error.find("current body 'move2'") != std::string::npos);
    CHECK(st->error.find("merge") == std::string::npos);
}

TEST_CASE("boolean: common of two merge:false boxes intersects to the true overlap") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "ba"}, {"type", "box"}, {"length", 40}, {"width", 40}, {"height", 40}},
        json{{"id", "bb"}, {"type", "box"}, {"length", 40}, {"width", 40}, {"height", 40},
             {"at", json::array({20, 0, 0})}, {"merge", false}},  // separate body
        json{{"id", "cmn"}, {"type", "boolean"}, {"op", "common"}, {"a", "ba"}, {"b", "bb"}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    // A=[-20,20]³ ∩ B=[0,40]³ = [0,20]×[-20,20]×[-20,20] = 20*40*40 = 32000 mm³.
    CHECK(total_shape_volume(r) == doctest::Approx(32000.0).epsilon(1e-3));
}

// Wave-2 evaluate: doc_eval_measure on a face ref must carry anchor [x,y,z] (surface
// centroid) and a non-empty outer-wire polyline (world mm, <=128 pts).
TEST_CASE("eval_measure: face ref carries anchor and polyline") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_eval_measure;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    json nr = doc_new("part", "MeasureFace");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"},
             {"feature",
              {{"type", "box"},
               {"name", "Block"},
               {"params",
                {{"length", dimv(40)},
                 {"width", dimv(20)},
                 {"height", dimv(10)},
                 {"centered", false},
                 {"at", json::array({0.0, 0.0, 0.0})}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    for (const auto& fst : resp["rebuild"]["feature_status"])
        REQUIRE_MESSAGE(fst.value("ok", false),
                        "feature " << fst.value("id", std::string())
                                  << " failed: " << fst.value("error", json(nullptr)).dump());

    // Top face of a box at z=10, centroid ~(20,10,10).
    json m = doc_eval_measure(id, json::array({json{{"of", "face"}, {"side", "top"}}}));
    REQUIRE_MESSAGE(m.value("kind", std::string()) == "area",
                    "expected kind=area, got: " << m.dump());
    REQUIRE(m.contains("anchor"));
    REQUIRE(m["anchor"].is_array());
    REQUIRE(m["anchor"].size() == 3);
    CHECK(m["anchor"][0].get<double>() == doctest::Approx(20.0).epsilon(1e-3));
    CHECK(m["anchor"][1].get<double>() == doctest::Approx(10.0).epsilon(1e-3));
    CHECK(m["anchor"][2].get<double>() == doctest::Approx(10.0).epsilon(1e-3));
    REQUIRE(m.contains("polyline"));
    REQUIRE(m["polyline"].is_array());
    CHECK_MESSAGE(m["polyline"].size() >= 4,
                  "outer wire polyline should have at least 4 pts, got: " << m.dump());
    CHECK(m["polyline"].size() <= 128);
    for (const auto& p : m["polyline"]) {
        REQUIRE(p.is_array());
        REQUIRE(p.size() == 3);
    }
}

TEST_CASE("whole-body picks distinguish split pieces and follow the surviving Boolean result") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "BodyPicks").at("doc_id");
    const json split = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Stock"},
            {"params", {{"length", 40.0}, {"width", 20.0}, {"height", 10.0}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "split"}, {"name", "Halves"},
            {"params", {{"keep", "both"}}}, {"refs", {{"tool", "plane.right"}}}}}}
    }), false);
    REQUIRE(split.at("tess").at("bodies").size() == 2);
    const long revision = split.at("revision");
    const std::string halves = split.at("id_map").at("$1");
    const json a = doc_resolve_pick(id, 1, "body", 1, revision).at("selector");
    const json b = doc_resolve_pick(id, 2, "body", 1, revision).at("selector");
    CHECK(a.at("kind") == "body");
    CHECK(a.at("owner_feature") == halves + "#0");
    CHECK(b.at("owner_feature") == halves + "#1");
    CHECK(a.at("hint_index") == 0);
    CHECK(b.at("hint_index") == 1);
    CHECK(doc_resolve_pick(id, 1, "body", 0).at("selector") == a);
    CHECK(doc_resolve_pick(id, 1, "body", 6).at("selector") == a);
    for (int bad_id : {-1, 0, 3})
        CHECK_THROWS_AS(doc_resolve_pick(id, bad_id, "body", 1), OpError);

    const json joined = doc_apply_ops(id, revision, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "boolean"}, {"name", "Rejoin"},
            {"params", {{"op", "combine"}}}, {"refs", {{"targets", {a}}, {"tools", {b}}}}}}}
    }), false);
    REQUIRE(joined.at("tess").at("bodies").size() == 1);
    CHECK(joined.at("volume").get<double>() == doctest::Approx(8000.0));
    CHECK(doc_resolve_pick(id, 1, "body", 1).at("selector").at("owner_feature") ==
          joined.at("id_map").at("$0"));
    // Body 1 still exists but now denotes a different solid.
    try {
        doc_resolve_pick(id, 1, "body", 1, revision);
        FAIL("stale body pick must throw");
    } catch (const OpError& error) {
        CHECK(error.code == "stale_revision");
        CHECK(error.detail.at("current_revision") == joined.at("revision"));
    }
    CHECK(doc_close(id));
}

TEST_CASE("eval_measure binds picked nonlast bodies and refuses invalid owners") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "MeasureOwners").at("doc_id");
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Small"},
            {"params", {{"radius", 3.0}, {"height", 12.0}, {"centered", false},
                        {"mode", "new"}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Large"},
            {"params", {{"radius", 7.0}, {"height", 25.0}, {"centered", false},
                        {"at", {100.0, 0.0, 0.0}}, {"mode", "new"}}}}}}
    }), false);
    for (const auto& status : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.value("ok", false), status.dump());
    json small, large, seam;
    for (int body = 1; body <= 2; ++body) {
        for (int edge = 1; edge <= 3; ++edge) {
            const json selector = doc_resolve_pick(id, body, "edge", edge).at("selector");
            const json ref{{"body_id", body}, {"selector", selector}};
            if (selector.value("surf", std::string()) == "circle" &&
                std::abs(selector.at("centroid")[2].get<double>()) < 1e-6) {
                (body == 1 ? small : large) = ref;
            } else if (body == 1 && selector.value("surf", std::string()) == "line") {
                seam = ref;
            }
        }
    }
    REQUIRE(small.is_object());
    REQUIRE(large.is_object());
    REQUIRE(seam.is_object());
    const json radius = doc_eval_measure(id, json::array({small}));
    CHECK(radius.at("radius").get<double>() == doctest::Approx(3.0));
    CHECK(radius.at("length").get<double>() == doctest::Approx(6.0 * std::acos(-1.0)));
    CHECK(doc_eval_measure(id, json::array({seam})).at("length").get<double>() ==
          doctest::Approx(12.0));
    CHECK(doc_eval_measure(id, json::array({small, large})).at("distance").get<double>() ==
          doctest::Approx(90.0));
    // A legacy readback still addresses its own geometry, not the final cylinder.
    CHECK(doc_eval_measure(id, json::array({small.at("selector")})).at("radius").get<double>() ==
          doctest::Approx(3.0));
    json wrong_owner = small;
    wrong_owner["body_id"] = 2;
    CHECK_THROWS(doc_eval_measure(id, json::array({wrong_owner})));
    for (int bad_id : {0, -1, 999}) {
        json invalid = small;
        invalid["body_id"] = bad_id;
        CHECK_THROWS(doc_eval_measure(id, json::array({invalid})));
        CHECK_THROWS(doc_resolve_pick(id, bad_id, "edge", 1));
    }
    CHECK_THROWS(doc_resolve_pick(id, 1, "edge", 999));
    json stale = small;
    stale["selector"]["sid"] = "E000000";
    CHECK_THROWS(doc_eval_measure(id, json::array({stale, large})));
    CHECK(doc_close(id));
}

TEST_CASE("assembly pick owner lookup restores the component's saved build, not a cold compile") {
    // Right-clicking a component resolves which of its part's features owns the face.
    // That lookup compiled the part from scratch (every feature, fillet self-intersection
    // checks included) while holding the assembly, so Open Part queued behind it.
    using namespace chudware::doc;
    const std::string part = doc_new("part", "OwnerSource").at("doc_id");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / part;
    std::filesystem::create_directories(dir);
    const auto part_path = dir / "owner_source.step+";
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string> ids;
        ~Cleanup() {
            for (const auto& id : ids) try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, {part}};
    doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Base"},
            {"params", {{"length", 40.0}, {"width", 20.0}, {"height", 10.0},
                        {"centered", false}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Boss"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 30.0},
                        {"centered", false}, {"mode", "add"}}}}}}
    }), false);
    doc_save(part, part_path.string());
    const std::string asm_id = doc_new("assembly", "OwnerAsm").at("doc_id");
    cleanup.ids.push_back(asm_id);
    doc_apply_ops(asm_id, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true},
         {"transform", json::array({1.0,0.0,0.0,0.0, 0.0,1.0,0.0,0.0,
                                    0.0,0.0,1.0,0.0, 0.0,0.0,0.0,1.0})}}
    }), false);

    const auto executed = [] {
        return compile_cache_stats().at("features_executed").get<long long>();
    };
    const long long before = executed();
    std::set<std::string> owners;
    for (int face = 1; face <= 12; ++face) {
        json reply;
        try { reply = doc_resolve_pick(asm_id, 1, "face", face); } catch (...) { break; }
        if (reply.contains("owner_feature")) owners.insert(reply.at("owner_feature").get<std::string>());
    }
    CHECK(executed() == before);  // every feature came from cache.ckpt
    CHECK(owners.size() == 2);    // Base and Boss both own faces
}

TEST_CASE("assembly references stay portable across machines and folders") {
    // A project laid out proj/asm/top.step+ -> proj/parts/block.step+ must open after the
    // folder is copied elsewhere (another user, another OS).
    using namespace chudware::doc;
    const std::string part = doc_new("part", "PortableBlock").at("doc_id");
    const auto root = std::filesystem::temp_directory_path() / (part + "-portable");
    const auto proj = root / "proj";
    std::filesystem::create_directories(proj / "parts");
    std::filesystem::create_directories(proj / "asm");
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string> ids;
        ~Cleanup() {
            for (const auto& id : ids) try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{root, {part}};
    doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}}
    }), false);
    const auto part_path = proj / "parts" / "block.step+";
    doc_save(part, part_path.string());
    const std::string assembly = doc_new("assembly", "PortableTop").at("doc_id");
    cleanup.ids.push_back(assembly);
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}}, {"fixed", true}}
    }), false);
    const auto assembly_path = proj / "asm" / "top.step+";
    doc_save(assembly, assembly_path.string());

    SUBCASE("a sibling folder is saved as a relative reference") {
        const auto stored = stepplus_open(assembly_path.string());
        CHECK(stored.doc.at("components")[0].at("source").at("path") == "../parts/block.step+");
    }
    SUBCASE("another machine's absolute reference is re-rooted on open") {
        auto stored = stepplus_open(assembly_path.string());
        stored.doc["components"][0]["source"]["path"] = "/home/someone/Desktop/PROJ/parts/block.step+";
        stepplus_save(stored.doc, assembly_path.string(), {});
        REQUIRE(doc_close(assembly));
        cleanup.ids.pop_back();
        const std::string reopened = doc_open(assembly_path.string()).at("doc_id");
        cleanup.ids.push_back(reopened);
        CHECK(doc_asm_world_bodies(reopened).at("bodies").size() == 1);
        // The next save writes the portable form.
        doc_save(reopened, assembly_path.string());
        CHECK(stepplus_open(assembly_path.string()).doc.at("components")[0].at("source").at("path") ==
              "../parts/block.step+");
    }
}

TEST_CASE("relocateComponentRef prefers the nearest folder and never matches a bare name upward") {
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / "chudware-relocate-ref";
    fs::remove_all(root);
    fs::create_directories(root / "proj" / "parts");
    fs::create_directories(root / "proj" / "asm");
    std::ofstream(root / "proj" / "parts" / "a.step+") << "x";
    std::ofstream(root / "b.step+") << "x";
    const auto base = root / "proj" / "asm";
    CHECK(chudware::util::relocateComponentRef("/home/me/PROJ/parts/a.step+", base) ==
          root / "proj" / "parts" / "a.step+");
    CHECK(chudware::util::relocateComponentRef("C:\\work\\proj\\parts\\a.step+", base) ==
          root / "proj" / "parts" / "a.step+");
    CHECK(chudware::util::relocateComponentRef("/home/me/b.step+", base).empty());
    // A stale relative reference is found the same way (contracts/doc_ops.md §45).
    CHECK(chudware::util::relocateComponentRef("../parts/a.step+", base) ==
          root / "proj" / "parts" / "a.step+");
    fs::remove_all(root);
}

TEST_CASE("assembly dependency rows are stored relative to the assembly folder") {
    namespace fs = std::filesystem;
    using chudware::doc::asm_fingerprint_path;
    const auto project = fs::temp_directory_path() / "chudware-fingerprint-path" / "proj";
    // A sibling folder is the usual layout (asm/ beside parts/): the row must not carry
    // this machine's absolute path, or the saved assembly never matches anywhere else.
    CHECK(asm_fingerprint_path(project / "asm" / "a.step+", project / "asm") == "a.step+");
    CHECK(asm_fingerprint_path(project / "parts" / "sub" / "a.step+", project / "asm") ==
          "../parts/sub/a.step+");
    // No assembly folder, or nothing shared but the filesystem root: absolute.
    const auto outside = project.root_path() / "elsewhere" / "a.step+";
    CHECK(asm_fingerprint_path(outside, {}) == outside.string());
    CHECK(asm_fingerprint_path(outside, project.root_path() / "other") == outside.string());
}

TEST_CASE("a cache built by another maintenance release of the same OCCT still serves") {
    using chudware::doc::stepplus_cache_engine_matches;
    const std::string key = chudware::doc::stepplus_cache_engine_key();
    CHECK(key.find(";occt=" OCC_VERSION_COMPLETE) == std::string::npos);
    CHECK(stepplus_cache_engine_matches(key));
    CHECK(stepplus_cache_engine_matches(key + ".1"));
    CHECK(stepplus_cache_engine_matches(key + ".12"));
    CHECK_FALSE(stepplus_cache_engine_matches(key + "."));
    CHECK_FALSE(stepplus_cache_engine_matches(key + "1"));
    CHECK_FALSE(stepplus_cache_engine_matches(key + ".1.2"));
    CHECK_FALSE(stepplus_cache_engine_matches("chudware-geomcache/0;occt=" OCC_VERSION_COMPLETE));
}

TEST_CASE("a recovered unsaved part revision in an assembly reuses the file's checkpoints") {
    // A daemon autosave keeps an unsaved part edit inside the assembly's recovery manifest.
    // Without an authenticating cache.json (an unconverged assembly writes none) its embedded
    // geometry is ignored, and opening the assembly compiled that revision cold: every feature
    // again, fillet checks included (55 s for a real part).
    using namespace chudware::doc;
    const std::string part = doc_new("part", "RecoveredSource").at("doc_id");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / part;
    std::filesystem::create_directories(dir);
    const auto part_path = dir / "recovered_source.step+";
    const auto asm_path = dir / "recovered.step+";
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string> ids;
        ~Cleanup() {
            for (const auto& id : ids) try { doc_close(id); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, {part}};
    doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Base"},
            {"params", {{"length", 40.0}, {"width", 20.0}, {"height", 10.0},
                        {"centered", false}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Boss"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 30.0},
                        {"centered", false}, {"mode", "add"}}}}}}
    }), false);
    doc_save(part, part_path.string());
    const std::string boss = doc_tree(part).at("tree").at("features").at(1).at("id");
    doc_apply_ops(part, -1, json::array({
        {{"op", "edit_feature"}, {"id", boss}, {"params", {{"height", 25.0}}}}}), false);

    const std::string asm_id = doc_new("assembly", "Recovered").at("doc_id");
    cleanup.ids.push_back(asm_id);
    doc_apply_ops(asm_id, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true},
         {"transform", json::array({1.0,0.0,0.0,0.0, 0.0,1.0,0.0,0.0,
                                    0.0,0.0,1.0,0.0, 0.0,0.0,0.0,1.0})}}
    }), false);
    doc_save(asm_id, asm_path.string(), /*preserve_path=*/true);  // the recovery snapshot
    REQUIRE(doc_close(asm_id));
    REQUIRE(doc_close(part));  // the edit now exists only in the recovery manifest
    cleanup.ids.clear();
    {
        StepPlusDoc file = stepplus_open(asm_path.string());
        REQUIRE(file.extra.count("recovery/assembly_sources.json"));
        file.extra.erase("cache.json");  // as written for an unconverged assembly
        // Make the recovered revision one this process never compiled (a fresh daemon has
        // no in-memory component cache): Boss 20 high, re-hashed wherever it is referenced.
        json manifest = json::parse(file.extra.at("recovery/assembly_sources.json"));
        REQUIRE(manifest.at("sources").size() == 1);
        json& row = manifest["sources"][0];
        row["document"]["features"][1]["params"]["height"] = 20.0;
        const std::string old_hash = row.at("doc_hash");
        const std::string new_hash = stepplus_doc_hash(row.at("document"));
        row["doc_hash"] = new_hash;
        std::function<void(json&)> rehash = [&](json& j) {
            if (j.is_string() && j.get<std::string>() == old_hash) j = new_hash;
            else if (j.is_structured()) for (auto& child : j) rehash(child);
        };
        rehash(file.doc);
        file.extra["recovery/assembly_sources.json"] = manifest.dump();
        stepplus_save(file.doc, asm_path.string(), file.extra);
    }

    const auto executed = [] {
        return compile_cache_stats().at("features_executed").get<long long>();
    };
    const long long before = executed();
    const std::string opened = doc_open(asm_path.string()).at("doc_id");
    cleanup.ids.push_back(opened);
    // The recovered revision (Boss 20 high) is what the assembly shows ...
    const json mass = doc_eval_mass(opened, 1);
    CHECK(mass.at("volume_mm3").get<double>() ==
          doctest::Approx(40.0 * 20.0 * 10.0 + 10.0 * 10.0 * 10.0));
    // ... and only that edited feature ran; Base came from the part file's cache.ckpt.
    CHECK(executed() - before == 1);
}

TEST_CASE("eval_measure preserves repeated nested assembly pick identity and world placement") {
    using namespace chudware::doc;
    const std::string part = doc_new("part", "MeasureNestedSource").at("doc_id");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / part;
    std::filesystem::create_directories(dir);
    const auto part_path = dir / "source.step+";
    const auto nested_path = dir / "nested.step+";
    doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 10.0}, {"width", 20.0}, {"height", 30.0},
                        {"centered", false}}}}}}
    }), false);
    doc_save(part, part_path.string());
    const auto translation = [](double x, double y, double z) {
        return json::array({1.0,0.0,0.0,x, 0.0,1.0,0.0,y, 0.0,0.0,1.0,z, 0.0,0.0,0.0,1.0});
    };
    const std::string nested = doc_new("assembly", "MeasureNested").at("doc_id");
    doc_apply_ops(nested, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true}, {"transform", translation(0, 0, 0)}},
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true}, {"transform", translation(40, 0, 0)}}
    }), false);
    doc_save(nested, nested_path.string());
    const std::string root = doc_new("assembly", "MeasureRepeatedNested").at("doc_id");
    doc_apply_ops(root, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", nested_path.string()}}},
         {"fixed", true}, {"transform", {0.0,-1.0,0.0,100.0, 1.0,0.0,0.0,200.0,
                                        0.0,0.0,1.0,300.0, 0.0,0.0,0.0,1.0}}},
        {{"op", "asm_insert_component"}, {"source", {{"path", nested_path.string()}}},
         {"fixed", true}, {"transform", translation(500, 0, 0)}}
    }), false);
    // Two equal, coplanar top faces survive on the rotated nested instance.
    // A side word does not authorize silently choosing one of them.
    CHECK_THROWS(doc_eval_measure(root, json::array({json{{"of", "face"}, {"side", "top"}}})));
    const auto vertex_ref = [&](int body, const json& point) {
        for (int vertex = 1; vertex <= 16; ++vertex) {
            json selector = doc_resolve_pick(root, body, "vertex", vertex).at("selector");
            if (selector.at("centroid") == point)
                return json{{"body_id", body}, {"selector", std::move(selector)}};
        }
        return json();
    };
    const json a = vertex_ref(1, {0.0, 0.0, 0.0});
    const json b = vertex_ref(2, {0.0, 0.0, 0.0});
    const json far_corner = vertex_ref(1, {50.0, 20.0, 30.0});
    REQUIRE(a.is_object());
    REQUIRE(b.is_object());
    REQUIRE(far_corner.is_object()); // unique vertex map, not per-face occurrence IDs
    REQUIRE(a["selector"]["sid"] == b["selector"]["sid"]);
    const json pa = doc_eval_measure(root, json::array({a}));
    const json pc = doc_eval_measure(root, json::array({far_corner}));
    const json expected_a = {100.0, 200.0, 300.0};
    const json expected_corner = {80.0, 250.0, 330.0};
    for (int axis = 0; axis < 3; ++axis) {
        CHECK(pa.at("points")[0][axis].get<double>() ==
              doctest::Approx(expected_a[axis].get<double>()));
        CHECK(pc.at("points")[0][axis].get<double>() ==
              doctest::Approx(expected_corner[axis].get<double>()));
    }
    CHECK(doc_eval_measure(root, json::array({a, b})).at("distance").get<double>() ==
          doctest::Approx(std::sqrt(290000.0)));
    // A LOCAL instance selector with no owner is not silently matched in world space.
    CHECK_THROWS(doc_eval_measure(root, json::array({a.at("selector")})));
    CHECK(doc_close(root));
    CHECK(doc_close(nested));
    CHECK(doc_close(part));
    std::filesystem::remove_all(dir);
}

TEST_CASE("measured faces are kept per placed body and never answer for a moved or edited one") {
    using namespace chudware::doc;
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(10.0, 20.0, 30.0).Shape();
    gp_Trsf shift;
    shift.SetTranslation(gp_Vec(100.0, 0.0, 0.0));
    const TopoDS_Shape moved = box.Moved(TopLoc_Location(shift));
    const auto top = [](const TopoDS_Shape& body) {
        const json match = resolve_geom_query(body, {{"of", "face"}, {"side", "top"}}).selectors.at(0);
        return json{{"of", "face"}, {"sid", match.at("sid")}};
    };
    session_detail::MeasuredFacesCache known;
    for (int again = 0; again < 2; ++again)
        for (const TopoDS_Shape& body : {box, moved})
            CHECK(session_detail::measure_resolve_ref(top(body), body, false, &known)
                      .IsSame(session_detail::measure_resolve_ref(top(body), body, false)));
    CHECK(known.bodies.size() == 2);
    CHECK(known.faces == 12);
    CHECK_THROWS(session_detail::measure_resolve_ref(top(box), moved, false, &known));

    // The same through a document: old references are refused, and new ones read the new geometry.
    const std::string part = doc_new("part", "MeasureMovedSource").at("doc_id");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / part;
    std::filesystem::create_directories(dir);
    const auto path = dir / "block.step+";
    const auto block = [&](const char* op, double height) {
        json edit{{"op", op}};
        const json params{{"length", 10.0}, {"width", 20.0}, {"height", height}, {"centered", false}};
        if (std::string(op) == "add_feature")
            edit["feature"] = {{"type", "box"}, {"name", "Block"}, {"params", params}};
        else
            edit.update({{"id", "f1"}, {"params", params}});
        doc_apply_ops(part, -1, json::array({edit}), false);
        doc_save(part, path.string());
    };
    block("add_feature", 30.0);
    const auto at = [](double x, double z) {
        return json::array({1.0, 0.0, 0.0, x, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, z, 0.0, 0.0, 0.0, 1.0});
    };
    const std::string root = doc_new("assembly", "MeasureMoved").at("doc_id");
    doc_apply_ops(root, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", path.string()}}}, {"transform", at(0, 0)}},
        {{"op", "asm_insert_component"}, {"source", {{"path", path.string()}}}, {"transform", at(0, 50)}},
    }), false);
    const auto face = [&](int body, const char* side) {
        const json match = doc_query(root, {{"of", "face"}, {"side", side}, {"body_id", body}})
                               .at("matches").at(0);
        return json{{"of", "face"}, {"body_id", body}, {"sid", match.at("sid")}};
    };
    const auto gap = [&](const json& below, const json& above) {
        return doc_eval_measure(root, json::array({below, above})).at("distance").get<double>();
    };
    const json below = face(1, "top"), above = face(2, "bottom");
    CHECK(gap(below, above) == doctest::Approx(20.0));
    CHECK(gap(below, above) == doctest::Approx(20.0));
    const json tree = doc_tree(root);
    const json second = (tree.contains("tree") ? tree.at("tree") : tree).at("components").at(1).at("id");
    doc_apply_ops(root, -1, json::array({
        {{"op", "asm_edit_component"}, {"id", second}, {"transform", at(0, 70)}}}), false);
    CHECK_THROWS(gap(below, above));
    CHECK(gap(below, face(2, "bottom")) == doctest::Approx(40.0));
    block("edit_feature", 45.0);
    CHECK_THROWS(gap(below, face(2, "bottom")));
    CHECK(gap(face(1, "top"), face(2, "bottom")) == doctest::Approx(25.0));
    CHECK(doc_close(root));
    CHECK(doc_close(part));
    std::filesystem::remove_all(dir);
}

// An assembly face/edge pick names the feature that owns it INSIDE the component's own part
// (owner_feature), so the host can highlight the nested component feature row. It must agree
// with the part's own owner_map for the same face/edge.
TEST_CASE("assembly doc_resolve_pick reports the component part's owning feature") {
    using namespace chudware::doc;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    const std::string part = doc_new("part", "OwnerSource").at("doc_id");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / part;
    std::filesystem::create_directories(dir);
    const auto part_path = dir / "owned.step+";
    const json built = doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", dimv(10)}, {"width", dimv(20)}, {"height", dimv(30)},
                        {"centered", false}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Boss"},
            {"params", {{"radius", dimv(3)}, {"height", dimv(8)}, {"mode", "boss"},
                        {"centered", false}, {"at", json::array({5.0, 10.0, 30.0})}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "chamfer"}, {"name", "Bevel"},
            {"params", {{"length", dimv(1.0)}}},
            {"refs", {{"edges", json{{"of", "edge"}, {"side", "-z"}}}}}}}},
    }), false);
    for (const json& st : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), st.dump());
    doc_save(part, part_path.string());
    // The part's own answer: owner per face/edge topo id of its single body.
    std::map<std::pair<std::string, int>, std::string> expected;
    for (auto it = built.at("owner_map").begin(); it != built.at("owner_map").end(); ++it)
        for (const char* kind : {"faces", "edges"})
            for (const json& bt : it.value().at(kind))
                expected[{kind, bt[1].get<int>()}] = it.key();

    const std::string root = doc_new("assembly", "OwnerAsm").at("doc_id");
    doc_apply_ops(root, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true},
         {"transform", json::array({0.0, -1.0, 0.0, 100.0, 1.0, 0.0, 0.0, 0.0,
                                    0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0})}},
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true},
         {"transform", json::array({1.0, 0.0, 0.0, 300.0, 0.0, 1.0, 0.0, 0.0,
                                    0.0, 0.0, 1.0, 50.0, 0.0, 0.0, 0.0, 1.0})}},
    }), false);
    std::set<std::string> seen;
    int faces = 0;
    for (const auto& [key, owner] : expected) {
        const std::string kind = key.first == "faces" ? "face" : "edge";
        const json reply = doc_resolve_pick(root, 1, kind, key.second);
        REQUIRE_MESSAGE(reply.contains("owner_feature"), kind << " " << key.second);
        CHECK(reply.at("owner_feature").get<std::string>() == owner);
        CHECK(reply.at("component").is_string());
        if (kind == "face") {
            ++faces;
            seen.insert(owner);
        }
    }
    // A second copy of the part reports the same owners.
    for (const auto& [key, owner] : expected) {
        const std::string kind = key.first == "faces" ? "face" : "edge";
        CHECK(doc_resolve_pick(root, 2, kind, key.second).at("owner_feature") == owner);
    }
    CHECK(faces == 12);          // 6 box + 2 boss + 4 bevels
    CHECK(seen.size() == 3);     // Block, Boss and Bevel each own faces
    // A body pick names the component only.
    CHECK_FALSE(doc_resolve_pick(root, 1, "body", 0).contains("owner_feature"));
    CHECK(doc_close(root));
    CHECK(doc_close(part));
    std::filesystem::remove_all(dir);
}

// Disjoint additive features stay independent, and mass evaluation reports both bodies
// with their combined volume, centre of mass, and per-body breakdown.
TEST_CASE("eval_mass counts independent disjoint additive bodies") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_eval_mass;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    json nr = doc_new("part", "DisjointFuse");
    const std::string id = nr.at("doc_id").get<std::string>();

    // C2 is 100 mm away: add/boss must leave both bodies independent.
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "C1"},
             {"params", {{"radius", dimv(10)}, {"height", dimv(30)}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "C2"},
             {"params", {{"radius", dimv(10)}, {"height", dimv(30)},
                         {"at", json::array({100, 0, 0})}, {"mode", "boss"}, {"merge", true}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    for (const auto& fst : resp["rebuild"]["feature_status"])
        CHECK_MESSAGE(fst.value("ok", false), "feature " << fst.value("id", std::string())
                      << " failed: " << fst.value("error", json(nullptr)).dump());
    // The compile `volume` stat is mesh-based (BRepGProp UseTriangulation over the just-
    // tessellated body — a documented display/stats approximation, see compile_document),
    // so assert it with the same 2% tolerance the other compile-stat volume checks in this
    // file use. The EXACT analytic volume contract is doc_eval_mass below (exact
    // VolumeProperties), still checked at 1e-3.
    CHECK(resp.value("volume", 0.0) == doctest::Approx(2.0 * PI * 10.0 * 10.0 * 30.0).epsilon(0.02));

    // ...but eval_mass now sees the two PHYSICAL bodies.
    json m = doc_eval_mass(id, 0, 7.85);
    CHECK(m.value("body_count", -1) == 2);
    REQUIRE(m.contains("bodies"));
    REQUIRE(m["bodies"].size() == 2);

    // The combined total is unchanged: volume = sum of two identical cylinders.
    const double one_cyl = PI * 10.0 * 10.0 * 30.0;
    CHECK(m.value("volume_mm3", 0.0) == doctest::Approx(2.0 * one_cyl).epsilon(1e-3));
    // Each per-body entry is one cylinder, and they sit ~100mm apart in X.
    double sum = 0.0, xmin = 1e9, xmax = -1e9;
    for (const auto& b : m["bodies"]) {
        sum += b.value("volume_mm3", 0.0);
        const double cx = b["com"][0].get<double>();
        xmin = std::min(xmin, cx);
        xmax = std::max(xmax, cx);
    }
    CHECK(sum == doctest::Approx(m.value("volume_mm3", 0.0)).epsilon(1e-9));
    CHECK((xmax - xmin) == doctest::Approx(100.0).epsilon(1e-3));

    // A per-body query (body_id=2) now selects a SINGLE cylinder, not the whole compound.
    json b2 = doc_eval_mass(id, 2, 7.85);
    CHECK(b2.value("body_count", -1) == 1);
    CHECK(b2.value("volume_mm3", 0.0) == doctest::Approx(one_cyl).epsilon(1e-3));
}

// P2 (eval_mass-after-open diagnostic): a document whose only body-producing feature
// FAILS to rebuild on open — e.g. an `import` whose source file is gone and that carries
// NO baked geometry — compiles to zero bodies. eval_mass must then explain WHY, naming the
// broken feature, instead of the bare "document has no bodies to evaluate" (which reads
// like a phantom "eval lost the body right after open" bug — it is really a rebuild
// failure). This is the ONLY way to reach the enriched message: doc_apply_ops REVERTS a
// failed feature (so it never persists), so the broken feature can only arrive via a
// reopened .step+. We craft exactly that on disk via stepplus_save, then reopen it.
TEST_CASE("eval_mass on a reopened doc with a failed-rebuild feature names the culprit") {
    using chudware::doc::doc_open;
    using chudware::doc::doc_eval_mass;
    namespace fs = std::filesystem;

    // A self-contained part doc whose single feature is an import pointing at a file that
    // does not exist, with no embedded_brep -> the import compiler throws on rebuild.
    json doc;
    doc["schema"] = "aicad.part/1";
    doc["id"] = "broken";
    doc["name"] = "BrokenImport";
    doc["units"] = json{{"system", "MMGS"}};
    doc["features"] = json::array({
        json{{"id", "f1"}, {"type", "import"}, {"name", "GhostPart"}, {"suppressed", false},
             {"params", {{"source_path", "C:/no/such/dir/ghost-part-xyz.step"},
                         {"format", "step"}}},
             {"refs", json::object()}},
    });

    const std::string path =
        (fs::temp_directory_path() / "chudware_broken_import_eval.step+").string();
    chudware::doc::stepplus_save(doc, path, {});

    // doc_open succeeds (a malformed feature is non-fatal) but compiles to no bodies; the
    // open response carries volume 0 and a rebuild warning — NOT a real volume.
    json opened = doc_open(path, false);
    const std::string oid = opened.at("doc_id").get<std::string>();
    CHECK(opened.value("volume", -1.0) == doctest::Approx(0.0));

    bool threw = false;
    std::string msg;
    try {
        doc_eval_mass(oid, 0, 7.85);
    } catch (const chudware::doc::OpError& e) {
        threw = true;
        msg = e.what();
    }
    REQUIRE_MESSAGE(threw, "eval_mass on a no-body doc must throw");
    MESSAGE("eval_mass diagnostic: " << msg);
    // The hardened message NAMES the broken feature + its type + the rebuild error, so the
    // failure is self-explaining (vs. the bare "document has no bodies to evaluate").
    CHECK(msg.find("failed to rebuild") != std::string::npos);
    CHECK(msg.find("import") != std::string::npos);
    CHECK(msg.find("f1") != std::string::npos);

    std::error_code ec;
    fs::remove(path, ec);  // best-effort cleanup
}

// ===========================================================================
// 14. Extrude with a planar model face as its `profile` (contracts/feature_params.md).
// ===========================================================================

namespace {

// Compiles the features after f1, a 40 x 30 x 20 box centred on the origin.
CompileResult compile_faces(std::vector<json> features) {
    features.insert(features.begin(),
                    json{{"id", "f1"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0},
                         {"height", 20.0}, {"centered", true}});
    return compile_document(json{{"units", "mm"}, {"features", features}}, json::object());
}

json face_extrude(const char* id, json profile, json params) {
    return json{{"id", id}, {"type", "extrude"}, {"params", std::move(params)},
                {"refs", {{"profile", std::move(profile)}}}};
}

json picked_face(const char* owner, std::vector<double> centroid, std::vector<double> axis,
                 const char* surf = "plane") {
    return json{{"kind", "face"}, {"owner_feature", owner}, {"surf", surf},
                {"centroid", std::move(centroid)}, {"axis", std::move(axis)}};
}

double sound_volume(const CompileResult& r, const char* id) {
    const auto* st = status_of(r, id);
    REQUIRE(st != nullptr);
    INFO(st->error);
    REQUIRE(st->ok);
    const TopoDS_Shape& shape = r.shapes.back();
    CHECK(BRepCheck_Analyzer(shape).IsValid());
    return exact_shape_volume(shape);
}

}  // namespace

TEST_CASE("extrude face: a boss grows away from any side of the body") {
    struct Side { std::vector<double> centroid, axis; double area; };
    // Both orientations of every box axis: the kernel stores half of these faces reversed.
    for (const Side& side : {Side{{0, 0, 10}, {0, 0, 1}, 1200}, Side{{0, 0, -10}, {0, 0, -1}, 1200},
                             Side{{20, 0, 0}, {1, 0, 0}, 600}, Side{{-20, 0, 0}, {-1, 0, 0}, 600},
                             Side{{0, 15, 0}, {0, 1, 0}, 800}, Side{{0, -15, 0}, {0, -1, 0}, 800}}) {
        CAPTURE(side.axis);
        const auto r = compile_faces({face_extrude(
            "f2", json::array({picked_face("f1", side.centroid, side.axis)}),
            {{"mode", "boss"}, {"depth", 5.0}})});
        CHECK(sound_volume(r, "f2") == doctest::Approx(24000.0 + 5.0 * side.area));
        CHECK(r.shapes.size() == 1);
        double lo[3], hi[3];
        shape_bbox(r.shapes.back(), lo, hi);
        const double half[3] = {20, 15, 10};
        for (int k = 0; k < 3; ++k) {
            CHECK(near_abs(hi[k], half[k] + (side.axis[k] > 0 ? 5.0 : 0.0)));
            CHECK(near_abs(lo[k], -half[k] - (side.axis[k] < 0 ? 5.0 : 0.0)));
        }
    }
}

TEST_CASE("extrude face: a cut goes into the body, and a query names the face") {
    for (const json& profile : {json::array({picked_face("f1", {20, 0, 0}, {1, 0, 0})}),
                                json{{"of", "face"}, {"side", "right"}}}) {
        CAPTURE(profile.dump());
        const auto r = compile_faces({face_extrude(
            "f2", profile, {{"mode", "cut"}, {"depth", 5.0}})});
        CHECK(sound_volume(r, "f2") == doctest::Approx(24000.0 - 5.0 * 600.0));
        double lo[3], hi[3];
        shape_bbox(r.shapes.back(), lo, hi);
        CHECK(near_abs(hi[0], 15.0));
        CHECK(near_abs(lo[0], -20.0));
    }
}

TEST_CASE("extrude face: a cut from a floor with material above it goes into the floor") {
    // A 6 mm slot open to +x, leaving 7 mm of floor and 7 mm of roof.
    const json slot = {{"id", "f2"}, {"type", "box"}, {"length", 20.0}, {"width", 30.0},
                       {"height", 6.0}, {"centered", true}, {"mode", "cut"},
                       {"at", {10.0, 0.0, 0.0}}};
    const json floor = json::array({picked_face("f2", {10, 0, -3}, {0, 0, 1})});

    // 8 mm reaches through the floor one way and into the roof the other.
    const auto cut = compile_faces({slot, face_extrude(
        "f3", floor, {{"mode", "cut"}, {"depth", 8.0}})});
    CHECK(sound_volume(cut, "f3") == doctest::Approx(20400.0 - 600.0 * 7.0));

    const auto flipped = compile_faces({slot, face_extrude(
        "f3", floor, {{"mode", "cut"}, {"depth", 8.0}, {"flip", true}})});
    CHECK(sound_volume(flipped, "f3") == doctest::Approx(20400.0 - 600.0 * 2.0));
}

TEST_CASE("extrude face: draft, thin and two-direction cuts go into the body") {
    const json top = json::array({picked_face("f1", {0, 0, 10}, {0, 0, 1})});
    const auto removed = [&](json params) {
        params["mode"] = "cut";
        params["depth"] = 5.0;
        return 24000.0 - sound_volume(compile_faces({face_extrude("f2", top, params)}), "f2");
    };
    CHECK(removed({{"draft", 45.0}}) ==
          doctest::Approx(5.0 / 6.0 * (1200.0 + 4.0 * 35.0 * 25.0 + 600.0)));
    CHECK(removed({{"thin", true}, {"thin_thickness", 2.0}}) ==
          doctest::Approx(5.0 * (1200.0 - 36.0 * 26.0)));
    CHECK(removed({{"end2", "blind"}, {"depth2", 2.0}}) == doctest::Approx(1200.0 * 5.0));
}

TEST_CASE("extrude face: holes, draft, thin walls and separate bodies follow the face") {
    const json bore = {{"id", "f2"}, {"type", "cylinder"}, {"mode", "cut"}, {"radius", 5.0},
                       {"height", 40.0}, {"centered", true}};
    const json top = json::array({picked_face("f2", {0, 0, 10}, {0, 0, 1})});
    const double ring = 1200.0 - PI * 25.0;

    const auto boss = compile_faces({bore, face_extrude(
        "f3", top, {{"mode", "boss"}, {"depth", 5.0}})});
    CHECK(sound_volume(boss, "f3") == doctest::Approx(ring * 25.0));

    const auto separate = compile_faces({bore, face_extrude(
        "f3", top, {{"mode", "boss"}, {"depth", 5.0}, {"merge", false}})});
    CHECK(sound_volume(separate, "f3") == doctest::Approx(ring * 5.0));
    CHECK(separate.shapes.size() == 2);

    // Both ends of every axis again: a wall offset must not depend on the stored orientation.
    for (double z : {10.0, -10.0}) {
        CAPTURE(z);
        const json face = json::array({picked_face("f1", {0, 0, z}, {0, 0, z / 10.0})});
        const auto thin = compile_faces({face_extrude(
            "f2", face, {{"mode", "boss"}, {"depth", 5.0}, {"thin", true},
                         {"thin_thickness", 2.0}})});
        CHECK(sound_volume(thin, "f2") == doctest::Approx(24000.0 + 5.0 * (1200.0 - 36.0 * 26.0)));

        const auto draft = compile_faces({face_extrude(
            "f2", face, {{"mode", "boss"}, {"depth", 5.0}, {"draft", 45.0}})});
        // Frustum: 40 x 30 at the face, 30 x 20 at 5 mm.
        CHECK(sound_volume(draft, "f2") ==
              doctest::Approx(24000.0 + 5.0 / 6.0 * (1200.0 + 4.0 * 35.0 * 25.0 + 600.0)));
    }
}

TEST_CASE("extrude face: the picked body is the one that is cut, also after it was merged") {
    const json far_box = {{"id", "f2"}, {"type", "box"}, {"length", 10.0}, {"width", 10.0},
                          {"height", 10.0}, {"mode", "new"}, {"at", {100.0, 0.0, 0.0}}};
    const auto cut = compile_faces({far_box, face_extrude(
        "f3", json::array({picked_face("f1", {0, 0, 10}, {0, 0, 1})}),
        {{"mode", "cut"}, {"depth", 5.0}})});
    CHECK(sound_volume(cut, "f3") == doctest::Approx(1200.0 * 15.0));
    CHECK(cut.shapes.size() == 2);

    // f1 is consumed by the first boss; its left face now belongs to the merged body.
    const auto merged = compile_faces({
        face_extrude("f2", json::array({picked_face("f1", {0, 0, 10}, {0, 0, 1})}),
                     {{"mode", "boss"}, {"depth", 5.0}}),
        face_extrude("f3", json::array({picked_face("f1", {-20, 0, 2.5}, {-1, 0, 0})}),
                     {{"mode", "boss"}, {"depth", 2.0}})});
    CHECK(sound_volume(merged, "f3") == doctest::Approx(42.0 * 30.0 * 25.0));
}

TEST_CASE("extrude face: curved, mixed and non-coplanar profiles say what to pick") {
    const json rod = {{"id", "f2"}, {"type", "cylinder"}, {"mode", "boss"}, {"radius", 5.0},
                      {"height", 60.0}, {"centered", true}};
    const auto error_of = [](const CompileResult& r, const char* id) {
        const auto* st = status_of(r, id);
        REQUIRE(st != nullptr);
        CHECK_FALSE(st->ok);
        return st->error;
    };
    const json params = {{"mode", "boss"}, {"depth", 5.0}};
    const json top = picked_face("f1", {0, 0, 10}, {0, 0, 1});

    const std::string curved = error_of(compile_faces({rod, face_extrude(
        "f3", json{{"of", "face"}, {"surf", "cylinder"}}, params)}), "f3");
    CAPTURE(curved);
    CHECK(curved.find("flat face") != std::string::npos);

    const std::string mixed = error_of(compile_faces({
        sketch_feature("f2", "top", rect_entities(0, 0, 5, 5)),
        face_extrude("f3", json::array({json{{"kind", "region"}, {"sketch", "f2"}}, top}),
                     params)}), "f3");
    CAPTURE(mixed);
    CHECK(mixed.find("not both") != std::string::npos);

    const std::string bent = error_of(compile_faces({face_extrude(
        "f2", json::array({top, picked_face("f1", {20, 0, 0}, {1, 0, 0})}), params)}), "f2");
    CAPTURE(bent);
    CHECK(bent.find("same plane") != std::string::npos);
}

TEST_CASE("extrude face: editing the body an extruded face sits on rebuilds the extrude") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "FaceExtrude").at("doc_id").get<std::string>();
    json built = doc_apply_ops(id, 0, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 40.0}, {"width", 30.0}, {"height", 20.0}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "extrude"},
            {"params", {{"mode", "boss"}, {"depth", 5.0}, {"merge", false}}},
            {"refs", {{"profile", json::array({json{{"of", "face"}, {"side", "top"}}})}}}}}}}),
        false);
    REQUIRE_MESSAGE(built.at("rebuild").at("ok").get<bool>(), built.at("rebuild").dump());
    CHECK(doc_eval_mass(id, 0).at("volume_mm3").get<double>() == doctest::Approx(1200.0 * 25.0));
    const std::string box = built.at("tree").at("features").at(0).at("id").get<std::string>();
    built = doc_apply_ops(id, built.at("revision").get<long>(), json::array({
        {{"op", "edit_feature"}, {"id", box}, {"params", {{"length", 50.0}}}}}), false);
    REQUIRE_MESSAGE(built.at("rebuild").at("ok").get<bool>(), built.at("rebuild").dump());
    CHECK(doc_eval_mass(id, 0).at("volume_mm3").get<double>() == doctest::Approx(1500.0 * 25.0));
}

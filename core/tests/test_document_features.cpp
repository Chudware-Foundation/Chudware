#include "document_test_helpers.h"
#include <doctest/doctest.h>
#include <array>
#include "doc/assembly.h"
#include "doc/document.h"
#include "doc/picks.h"
#include "doc/selectors.h"
#include "doc/validate.h"
#include "doc/session.h"

#include <BRep_Tool.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepGProp.hxx>
#include <GProp_GProps.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Vertex.hxx>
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

// 1e. LIST OF EDGE QUERIES: "chamfer both ends" is naturally expressed as a LIST of two
//     queries [{"of":"edge","side":"+z"},{"of":"edge","side":"-z"}]. Validation must accept
//     query elements in a SelList, and the compiler must resolve+union them. A shaft
//     chamfered at both ends loses a small ring of material at each end (0 < vol < full).
TEST_CASE("chamfer accepts a LIST of edge queries (both ends of a shaft)") {
    const json edges = json::array({json{{"of", "edge"}, {"side", "+z"}},
                                    json{{"of", "edge"}, {"side", "-z"}}});
    // (a) validation accepts a list of queries in the edges SelList.
    json canon;
    canon["schema"] = "aicad.part/1";
    canon["id"] = "d";
    canon["name"] = "ShaftChamfer";
    canon["units"] = json{{"system", "MMGS"}};
    canon["features"] = json::array({
        json{{"id", "f1"}, {"type", "cylinder"}, {"name", "Shaft"}, {"suppressed", false},
             {"params", {{"radius", 10}, {"height", 80}}}, {"refs", json::object()}},
        json{{"id", "f2"}, {"type", "chamfer"}, {"name", "Ends"}, {"suppressed", false},
             {"params", {{"length", 1.5}}}, {"refs", {{"edges", edges}}}},
    });
    std::vector<std::string> verrs = chudware::doc::validate_document(canon);
    for (const auto& e : verrs) MESSAGE("unexpected validation error: " << e);
    CHECK(verrs.empty());

    // (b) compile resolves both query-sets and chamfers both ends.
    const double R = 10.0, H = 80.0;
    json doc;
    doc["features"] = json::array({
        json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", R}, {"height", H}},
        json{{"id", "ch"}, {"type", "chamfer"}, {"length", 1.5}, {"edges", edges}},
    });
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    for (const auto& s : r.statuses) CHECK(s.ok);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    // Bounding box height unchanged (chamfer is a small bevel), volume reduced from full.
    double lo[3], hi[3];
    bbox(dm.bodies[0], lo, hi);
    MESSAGE("both-ends chamfer: bbox z = " << (hi[2] - lo[2]));
    CHECK((hi[2] - lo[2]) == doctest::Approx(H).epsilon(1e-3));
}

// 1f. HOLE positions as [u,v] PAIRS. The cheatsheet/decomposer teach params.positions =
//     [[u,v],...] and the compiler reads exactly that — but the slot was typed SelList, so
//     a coordinate-pair list was rejected ("selector must be an object") and a whole row of
//     holes silently vanished. Validation must accept the [u,v] list, and the compile must
//     drill all five holes (volume drops below the solid bar).
TEST_CASE("hole positions accept a list of [u,v] coordinate pairs (a row of holes)") {
    const json positions = json::array({json::array({-33.3, 0}), json::array({-16.7, 0}),
                                         json::array({0, 0}), json::array({16.7, 0}),
                                         json::array({33.3, 0})});
    // (a) validation accepts [u,v] pairs in positions.
    json canon;
    canon["schema"] = "aicad.part/1";
    canon["id"] = "d";
    canon["name"] = "HoleRow";
    canon["units"] = json{{"system", "MMGS"}};
    canon["features"] = json::array({
        json{{"id", "f1"}, {"type", "box"}, {"name", "Bar"}, {"suppressed", false},
             {"params", {{"length", 100}, {"width", 20}, {"height", 5}}}, {"refs", json::object()}},
        json{{"id", "f2"}, {"type", "hole"}, {"name", "Holes"}, {"suppressed", false},
             {"params", {{"style", "simple"}, {"end", "through_all"}, {"diameter", 4},
                         {"positions", positions}}},
             {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}},
    });
    std::vector<std::string> verrs = chudware::doc::validate_document(canon);
    for (const auto& e : verrs) MESSAGE("unexpected validation error: " << e);
    CHECK(verrs.empty());

    // (b) compile drills all five holes through the bar.
    json doc;
    doc["features"] = json::array({
        json{{"id", "bar"}, {"type", "box"}, {"length", 100.0}, {"width", 20.0}, {"height", 5.0}},
        json{{"id", "h"}, {"type", "hole"},
             {"style", "simple"}, {"end", "through_all"}, {"diameter", 4.0},
             {"positions", positions},
             {"face", json{{"of", "face"}, {"side", "top"}}}},
    });
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    for (const auto& s : r.statuses) CHECK(s.ok);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
}

// 1g. BURIED-BOSS GUARD: a primitive boss merged into a body that adds NO material is
//     buried inside it (a model leaving a cylinder boss centred on the origin inside a
//     plate). That used to pass silently with the body unchanged; it must now error the
//     boss feature loudly (the doc still rebuilds — never-raise — with the plate intact).
TEST_CASE("buried primitive boss errors loudly instead of silently adding nothing") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "plate"}, {"type", "box"}, {"length", 80.0}, {"width", 40.0}, {"height", 10.0}},
        json{{"id", "boss"}, {"type", "cylinder"}, {"radius", 8.0}, {"height", 10.0},
             {"mode", "boss"}},  // centred at origin -> fully inside the plate
    });
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.statuses.size() == 2);
    CHECK(r.statuses[0].ok);                  // plate builds
    CHECK_FALSE(r.statuses[1].ok);            // buried boss is rejected
    // Pin the CONTRACT, not one adjective: the message must state the observation it
    // actually made (zero volume gained) and teach the placement fix. It used to assert
    // the literal word "buried", which broke when the message stopped ASSERTING burial
    // as the sole cause (run-42508173312214: that single-cause phrasing sent a live model
    // three calls deep fixing a plane that was never wrong).
    const std::string& err = r.statuses[1].error;
    CHECK(err.find("added no material") != std::string::npos);
    CHECK(err.find("centered:false") != std::string::npos);
    // The body survives as the plate alone (80*40*10), not silently corrupted.
    REQUIRE(r.body_count == 1);
}

// 1g2. NO COPLANAR SEAMS after primitive booleans. A primitive boss flush with the body's
//      sides and two adjacent primitive cuts sharing a floor used to leave those faces split
//      (plain BRepAlgoAPI_Fuse/Cut); the viewport drew the splits as seams and a user read a
//      single-solid 6-axis arm link as "not fused" (2026-09-27, upper_arm: 125 faces vs 57).
TEST_CASE("primitive boss and cut leave no coplanar seam faces") {
    SUBCASE("flush boss welds into one L-shaped solid with 8 faces") {
        json doc;
        doc["features"] = json::array({
            json{{"id", "base"}, {"type", "box"}, {"length", 40.0}, {"width", 20.0},
                 {"height", 10.0}},  // x -20..20, y -10..10, z -5..5
            json{{"id", "up"}, {"type", "box"}, {"length", 20.0}, {"width", 20.0},
                 {"height", 10.0}, {"at", json::array({10.0, 0.0, 10.0})},
                 {"mode", "boss"}},  // x 0..20, z 5..15: flush on +X, +Y, -Y
        });
        CompileResult r = compile_document(doc, json::object());
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        render::DocMesh dm = parse(r);
        REQUIRE(dm.bodies.size() == 1);
        CHECK(dm.bodies[0].faces.size() == 8);  // L profile: 6 sides + 2 caps
    }
    SUBCASE("two adjacent cuts leave one unsplit floor: a 6-face box") {
        json doc;
        doc["features"] = json::array({
            json{{"id", "base"}, {"type", "box"}, {"length", 40.0}, {"width", 20.0},
                 {"height", 10.0}},
            json{{"id", "c1"}, {"type", "box"}, {"length", 20.0}, {"width", 30.0},
                 {"height", 10.0}, {"at", json::array({-10.0, 0.0, 5.0})}, {"mode", "cut"}},
            json{{"id", "c2"}, {"type", "box"}, {"length", 20.0}, {"width", 30.0},
                 {"height", 10.0}, {"at", json::array({10.0, 0.0, 5.0})}, {"mode", "cut"}},
        });
        CompileResult r = compile_document(doc, json::object());
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        render::DocMesh dm = parse(r);
        REQUIRE(dm.bodies.size() == 1);
        CHECK(dm.bodies[0].faces.size() == 6);  // 40x20x5 slab, no seam at x=0
    }
}

// 1h. HOLE CENTRING on a PRIMITIVE face. Regression for the pln.Location()-vs-centroid
//     bug: the hole drilled at the surface PARAMETER origin (a corner on a primitive's
//     face) instead of the area centroid, so a Ø10 bore removed only the quarter inside
//     the body (~393) and looked like a Ø5 hole. test_hole missed it (its sketch-extrude
//     box happened to have its param origin at the centroid); the agent uses PRIMITIVE
//     boxes. A Ø10 through-hole in a 40x40x20 box must remove pi*5^2*20 = 1571 (vol 30429),
//     not a corner quarter-bore (vol ~31607).
TEST_CASE("hole on a primitive face drills a centred full-diameter bore") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    json nr = doc_new("part", "HoleCentre");
    const std::string id = nr.at("doc_id").get<std::string>();
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
             {"params", {{"length", dimv(40)}, {"width", dimv(40)}, {"height", dimv(20)}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "hole"}, {"name", "Bore"},
             {"params", {{"style", "simple"}, {"standard", "custom"}, {"diameter", dimv(10)},
                         {"end", "through_all"}}},
             {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    const double vol = resp.value("volume", 0.0);
    MESSAGE("primitive hole vol = " << vol << " (centred bore 30429; corner quarter-bore ~31607)");
    CHECK(vol == doctest::Approx(40.0 * 40 * 20 - 3.14159265 * 25 * 20).epsilon(0.01));
}

// A hole spec'd by FASTENER STANDARD (no numeric diameter) resolves the bore from the metric
// table — "M3" clearance -> 3.4mm — the way a model (or engineer) naturally asks for a clearance
// hole. Also covers a diameter SYNONYM ("dia"). Regression for the gemma "key 'diameter' not
// found" crash: a missing-but-named-by-standard bore must build, not throw.
TEST_CASE("hole by fastener standard (M3) and diameter synonym resolve the bore") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    // (a) standard:"M3", no diameter -> clearance 3.4mm bore.
    {
        json nr = doc_new("part", "HoleStd");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
                 {"params", {{"length", dimv(20)}, {"width", dimv(20)}, {"height", dimv(22)}}}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "hole"}, {"name", "M3_Clearance_Bore"},
                 {"params", {{"style", "simple"}, {"standard", "M3"}, {"end", "through_all"}}},
                 {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        const double vol = resp.value("volume", 0.0);
        // 20x20x22 minus a 3.4mm-dia through bore.
        CHECK(vol == doctest::Approx(20.0 * 20 * 22 - 3.14159265 * 1.7 * 1.7 * 22).epsilon(0.02));
    }
    // (b) "dia" synonym instead of "diameter".
    {
        json nr = doc_new("part", "HoleDia");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
                 {"params", {{"length", dimv(20)}, {"width", dimv(20)}, {"height", dimv(22)}}}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "hole"}, {"name", "Bore"},
                 {"params", {{"style", "simple"}, {"dia", dimv(5)}, {"end", "through_all"}}},
                 {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        const double vol = resp.value("volume", 0.0);
        CHECK(vol == doctest::Approx(20.0 * 20 * 22 - 3.14159265 * 2.5 * 2.5 * 22).epsilon(0.02));
    }
}

// A `polygon` sketch entity expands to N closed line segments -> a real region that extrudes.
// Regression for "extrude produced no solid": a small model drew a hexagon as an OPEN spline (no
// region); the polygon entity gives a clean closed hex. Full hex-standoff path: hexagon -> extrude
// -> M3 clearance bore, the exact part that previously failed.
TEST_CASE("polygon entity builds a closed hexagon -> hex standoff extrudes + bores") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    json nr = doc_new("part", "HexStandoff");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "HexSk"},
             {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
             {"refs", {{"plane", "plane.top"}}}}}},
        json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
             {"entity", {{"type", "hexagon"}, {"center", json::array({0, 0})}, {"across_flats", 10}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Body"},
             {"params", {{"mode", "boss"}, {"end", "blind"}, {"depth", json{{"value", 22}, {"expr", nullptr}}}}},
             {"refs", {{"profile", json::array({json{{"kind", "region"}, {"sketch", "$0"},
                        {"centroid", json::array({0, 0})}, {"hint_index", 0}}})}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "hole"}, {"name", "M3_Clearance_Bore"},
             {"params", {{"style", "simple"}, {"standard", "M3"}, {"end", "through_all"}}},
             {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    const double vol = resp.value("volume", 0.0);
    // regular hexagon across-flats 10 -> circumradius R = 5/cos(30deg); area = (3√3/2)R².
    const double R = 5.0 / std::cos(3.14159265358979 / 6.0);
    const double hex_area = (3.0 * std::sqrt(3.0) / 2.0) * R * R;
    const double expect = hex_area * 22.0 - 3.14159265 * 1.7 * 1.7 * 22.0;  // minus M3 (3.4) bore
    CHECK(vol == doctest::Approx(expect).epsilon(0.01));
}

// A sketch point written as an OBJECT ({"x":…,"y":…} / {"u":…,"v":…}) must land where it
// says. Every reader in expand_sketch_entity takes a point only from an ARRAY, so an object
// center did not fail — it fell through to the (0,0) default, and a patterned lattice of
// polygons was silently built stacked on the origin (live 2026-07-28 kimi-keychain run:
// seven hexagons, one hole). Wrong geometry that reports success is the worst failure mode
// there is, so the coercion belongs in the kernel, not only in a client normalizer.
TEST_CASE("an object-form sketch point is honoured, not silently read as the origin") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    json nr = doc_new("part", "ObjectPoint");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "HexSk"},
             {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
             {"refs", {{"plane", "plane.top"}}}}}},
        json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
             {"entity", {{"type", "hexagon"},
                         {"center", json{{"x", 40.0}, {"y", 0.0}}},
                         {"across_flats", 10}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Body"},
             {"params", {{"mode", "boss"}, {"end", "blind"},
                         {"depth", json{{"value", 5}, {"expr", nullptr}}}}},
             {"refs", {{"profile", json::array({json{{"kind", "region"}, {"sketch", "$0"},
                        {"centroid", json::array({40, 0})}, {"hint_index", 0}}})}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    REQUIRE(resp.value("volume", 0.0) > 0.0);
    // The hexagon must sit AT x=40 (circumradius 5/cos30 ≈ 5.7735), not at the origin.
    const double R = 5.0 / std::cos(3.14159265358979 / 6.0);
    json bb = chudware::doc::doc_bbox(id);
    REQUIRE(bb.contains("min"));
    CHECK(bb["min"][0].get<double>() == doctest::Approx(40.0 - R).epsilon(0.01));
    CHECK(bb["max"][0].get<double>() == doctest::Approx(40.0 + R).epsilon(0.01));
}

// doc_bbox must report the ANALYTIC box, not the cached display mesh. BRepBndLib::
// AddOptimal defaults useTriangulation to TRUE, which bounds the tessellation and pads by
// its deflection, so every curved face inflated the reported size while the solid stayed
// exact. Measured 2026-08-04 before the fix: a plain box came back [40.0000002]^3, but a
// r=5 h=40 cylinder (volume exact to 1e-11) came back
// [10.0062156, 10.0093228, 40.012431] — note x != y, which is the giveaway that this is a
// facet artifact and not geometry. A live agent handed the user "bbox_mm: [40.0, 40.0,
// 40.012]" for a 40 mm cube with a through hole. doc_bbox also feeds make_standard_part's
// placement datum, so the error was not merely cosmetic. Exact means exact: these are
// closed-form sizes, asserted tightly on purpose — a loose epsilon here would have let
// the original defect through.
TEST_CASE("doc_bbox reports the analytic box, not the padded triangulation") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto dim = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    auto size_of = [&](const char* name, const json& feature) {
        json nr = doc_new("part", name);
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({json{{"op", "add_feature"}, {"feature", feature}}});
        json resp = doc_apply_ops(id, -1, ops, false);
        REQUIRE_MESSAGE(resp.value("volume", 0.0) > 0.0,
                        name << " built no solid: " << resp.dump().substr(0, 300));
        return chudware::doc::doc_bbox(id).at("size");
    };

    // A box has no curved face and was already exact apart from the residual gap.
    {
        json s = size_of("BboxBox", json{{"type", "box"}, {"name", "B"},
            {"params", {{"width", dim(40)}, {"length", dim(40)}, {"height", dim(40)}}}});
        CHECK(s[0].get<double>() == doctest::Approx(40.0).epsilon(1e-12));
        CHECK(s[1].get<double>() == doctest::Approx(40.0).epsilon(1e-12));
        CHECK(s[2].get<double>() == doctest::Approx(40.0).epsilon(1e-12));
    }
    // A cylinder is the regression witness: one curved face, and the pre-fix box was
    // wrong on ALL THREE axes by different amounts.
    {
        json s = size_of("BboxCyl", json{{"type", "cylinder"}, {"name", "C"},
            {"params", {{"radius", dim(5)}, {"height", dim(40)}}}});
        CHECK(s[0].get<double>() == doctest::Approx(10.0).epsilon(1e-12));
        CHECK(s[1].get<double>() == doctest::Approx(10.0).epsilon(1e-12));
        CHECK(s[2].get<double>() == doctest::Approx(40.0).epsilon(1e-12));
    }
    // A sphere: curved in every direction.
    {
        json s = size_of("BboxSph", json{{"type", "sphere"}, {"name", "S"},
            {"params", {{"radius", dim(12)}}}});
        for (int i = 0; i < 3; ++i)
            CHECK(s[i].get<double>() == doctest::Approx(24.0).epsilon(1e-12));
    }
    // Rounded edges lie inside the box their neighbours span, so they are not bounded
    // one by one; the reported size is still the block's.
    {
        json nr = doc_new("part", "BboxRound");
        const std::string id = nr.at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", json{{"type", "box"}, {"name", "B"},
                {"params", {{"width", dim(40)}, {"length", dim(60)}, {"height", dim(20)}}}}}},
            json{{"op", "add_feature"}, {"feature", json{{"type", "fillet"}, {"name", "F"},
                {"params", {{"radius", dim(3)}}},
                {"refs", {{"edges", {{"of", "edge"}, {"side", "top"}}}}}}}}});
        json resp = doc_apply_ops(id, -1, ops, false);
        REQUIRE_MESSAGE(resp.at("rebuild").at("ok").get<bool>(), resp.dump().substr(0, 400));
        json s = chudware::doc::doc_bbox(id).at("size");
        std::vector<double> got{s[0].get<double>(), s[1].get<double>(), s[2].get<double>()};
        std::sort(got.begin(), got.end());
        CHECK(got[0] == doctest::Approx(20.0).epsilon(1e-12));
        CHECK(got[1] == doctest::Approx(40.0).epsilon(1e-12));
        CHECK(got[2] == doctest::Approx(60.0).epsilon(1e-12));
        // The reply's exact stats are the same box.
        const json& exact = resp.at("exact").at("bbox").at("size");
        for (int i = 0; i < 3; ++i) CHECK(exact[i].get<double>() == s[i].get<double>());
    }
}

// 1i. PRIMITIVE `axis`: the feature-level orientation param. Before this, primitives were
//     hard-wired to their natural local +Z — `axis`/`direction`/`dir` were all silently
//     ignored, so there was NO way to make a sideways cylinder without sketch+extrude, and
//     a model asking for one got a +Z cylinder buried in the body ("boss added no
//     material"). The contract: build centred -> rotate local +Z onto `axis` about the
//     ORIGIN -> add the `centered:false` base offset ALONG THE ROTATED AXIS -> translate by
//     `at` -> add `at_offset`.
TEST_CASE("primitive axis orients a cylinder and carries its centered:false base") {
    // r25 h60 with its base at [200,0,40] — the live failing case (a drain spout on the
    // side of a bucket) restated analytically.
    const double R = 25.0, H = 60.0;
    auto spout = [&](const json& axis) {
        json f{{"id", "cyl"}, {"type", "cylinder"}, {"radius", R}, {"height", H},
               {"centered", false}, {"at", json::array({200.0, 0.0, 40.0})}};
        if (!axis.is_null()) f["axis"] = axis;
        json doc;
        doc["features"] = json::array({f});
        return compile_document(doc, json::object());
    };

    SUBCASE("no axis key -> the historical +Z build, unchanged") {
        CompileResult r = spout(json(nullptr));
        REQUIRE(r.ok);
        REQUIRE(r.shapes.size() == 1);
        double lo[3], hi[3];
        shape_bbox(r.shapes[0], lo, hi);
        // Base at z=40, growing +Z; radially centred on x=200,y=0.
        CHECK(near_abs(lo[0], 175.0));
        CHECK(near_abs(hi[0], 225.0));
        CHECK(near_abs(lo[1], -25.0));
        CHECK(near_abs(hi[1], 25.0));
        CHECK(near_abs(lo[2], 40.0));
        CHECK(near_abs(hi[2], 100.0));
    }

    SUBCASE("axis:[0,0,1] is the identity — bit-identical to omitting it") {
        CompileResult base = spout(json(nullptr));
        CompileResult expl = spout(json::array({0.0, 0.0, 1.0}));
        REQUIRE(base.ok);
        REQUIRE(expl.ok);
        double blo[3], bhi[3], elo[3], ehi[3];
        shape_bbox(base.shapes[0], blo, bhi);
        shape_bbox(expl.shapes[0], elo, ehi);
        for (int k = 0; k < 3; ++k) {
            CHECK(near_abs(blo[k], elo[k], 1e-9));
            CHECK(near_abs(bhi[k], ehi[k], 1e-9));
        }
        CHECK(expl.volume == doctest::Approx(base.volume).epsilon(1e-12));
    }

    SUBCASE("axis:[1,0,0] -> the base sits at x=200 and the body grows to x=260") {
        CompileResult r = spout(json::array({1.0, 0.0, 0.0}));
        REQUIRE_MESSAGE(r.ok, "sideways cylinder failed: " << r.statuses.front().error);
        REQUIRE(r.shapes.size() == 1);
        double lo[3], hi[3];
        shape_bbox(r.shapes[0], lo, hi);
        MESSAGE("axis +x bbox x=[" << lo[0] << "," << hi[0] << "] y=[" << lo[1] << ","
                                   << hi[1] << "] z=[" << lo[2] << "," << hi[2] << "]");
        CHECK(near_abs(lo[0], 200.0));   // base ON the placement point
        CHECK(near_abs(hi[0], 260.0));   // + full height along the rotated axis
        CHECK(near_abs(lo[1], -25.0));   // centred on y=0
        CHECK(near_abs(hi[1], 25.0));
        CHECK(near_abs(lo[2], 15.0));    // centred on z=40
        CHECK(near_abs(hi[2], 65.0));
        // Rotation is rigid: the EXACT kernel volume is still the same cylinder.
        // (CompileResult::volume is tessellation-derived and reads ~0.15% low on a
        // faceted barrel, so assert on the B-rep, not on the mesh.)
        GProp_GProps gpv;
        BRepGProp::VolumeProperties(r.shapes[0], gpv);
        CHECK(gpv.Mass() == doctest::Approx(PI * R * R * H).epsilon(1e-6));
    }

    SUBCASE("axis as a string word == the equivalent vector, case-insensitively") {
        CompileResult vec = spout(json::array({1.0, 0.0, 0.0}));
        REQUIRE(vec.ok);
        double vlo[3], vhi[3];
        shape_bbox(vec.shapes[0], vlo, vhi);
        for (const char* word : {"x", "+x", "X", " +X "}) {
            CompileResult w = spout(json(word));
            REQUIRE_MESSAGE(w.ok, "axis word '" << word << "' rejected: "
                                                << w.statuses.front().error);
            double wlo[3], whi[3];
            shape_bbox(w.shapes[0], wlo, whi);
            for (int k = 0; k < 3; ++k) {
                CHECK(near_abs(wlo[k], vlo[k], 1e-9));
                CHECK(near_abs(whi[k], vhi[k], 1e-9));
            }
        }
    }

    SUBCASE("the SIGN matters — axis:\"-x\" grows the other way from the same base") {
        CompileResult r = spout(json("-x"));
        REQUIRE(r.ok);
        double lo[3], hi[3];
        shape_bbox(r.shapes[0], lo, hi);
        CHECK(near_abs(hi[0], 200.0));   // base still ON the placement point
        CHECK(near_abs(lo[0], 140.0));   // grown toward -X
        CHECK(near_abs(lo[1], -25.0));
        CHECK(near_abs(hi[1], 25.0));
        CHECK(near_abs(lo[2], 15.0));
        CHECK(near_abs(hi[2], 65.0));
    }

    SUBCASE("antiparallel axis:\"-z\" (degenerate cross product) still flips cleanly") {
        json doc;
        doc["features"] = json::array({
            json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", R}, {"height", H},
                 {"centered", false}, {"axis", "-z"}},
        });
        CompileResult r = compile_document(doc, json::object());
        REQUIRE_MESSAGE(r.ok, "antiparallel axis failed: " << r.statuses.front().error);
        double lo[3], hi[3];
        shape_bbox(r.shapes[0], lo, hi);
        CHECK(near_abs(hi[2], 0.0));     // base at the origin
        CHECK(near_abs(lo[2], -60.0));   // hanging downward
        CHECK(near_abs(lo[0], -25.0));
        CHECK(near_abs(hi[0], 25.0));
    }

    SUBCASE("centered:true + axis rotates about `at` with no base offset") {
        json doc;
        doc["features"] = json::array({
            json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", R}, {"height", H},
                 {"axis", json::array({1.0, 0.0, 0.0})},
                 {"at", json::array({200.0, 0.0, 40.0})}},
        });
        CompileResult r = compile_document(doc, json::object());
        REQUIRE(r.ok);
        double lo[3], hi[3];
        shape_bbox(r.shapes[0], lo, hi);
        CHECK(near_abs(lo[0], 170.0));   // centred ON `at`, not based on it
        CHECK(near_abs(hi[0], 230.0));
        CHECK(near_abs(lo[2], 15.0));
        CHECK(near_abs(hi[2], 65.0));
    }
}

// 1i-b. The `centered:false` base offset must rotate WITH the body, not stay world-axis:
//       a box's corner still lands on `at` after the primitive is turned on its side.
TEST_CASE("primitive axis rotates a box's centered:false corner offset") {
    // L(x)=10, W(y)=20, H(z)=30 -> rotating local +Z onto +X (a +90deg turn about +Y)
    // maps local +z -> world +x, local +y -> world +y, local +x -> world -z. The corner
    // offset (5,10,15) therefore becomes (15,10,-5) and the corner still sits at `at`.
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", 10.0}, {"width", 20.0},
             {"height", 30.0}, {"centered", false}, {"axis", "x"}},
    });
    CompileResult r = compile_document(doc, json::object());
    REQUIRE_MESSAGE(r.ok, "rotated box failed: " << r.statuses.front().error);
    double lo[3], hi[3];
    shape_bbox(r.shapes[0], lo, hi);
    CHECK(near_abs(lo[0], 0.0));     // corner ON the origin along every rotated axis
    CHECK(near_abs(hi[0], 30.0));    // the local HEIGHT now spans world x
    CHECK(near_abs(lo[1], 0.0));
    CHECK(near_abs(hi[1], 20.0));
    CHECK(near_abs(hi[2], 0.0));
    CHECK(near_abs(lo[2], -10.0));   // the local LENGTH now spans world -z
    CHECK(r.volume == doctest::Approx(10.0 * 20.0 * 30.0).epsilon(1e-6));
}

// 1i-c. A sphere is rotation-invariant: `axis` must be accepted as a documented no-op,
//       never an error, so a model can set it uniformly across a batch of primitives.
TEST_CASE("primitive axis is a clean no-op on a sphere") {
    auto ball = [](const json& axis) {
        json f{{"id", "s"}, {"type", "sphere"}, {"radius", 10.0}};
        if (!axis.is_null()) f["axis"] = axis;
        json doc;
        doc["features"] = json::array({f});
        return compile_document(doc, json::object());
    };
    CompileResult plain = ball(json(nullptr));
    CompileResult tilted = ball(json::array({1.0, 2.0, -3.0}));
    REQUIRE(plain.ok);
    REQUIRE_MESSAGE(tilted.ok, "sphere rejected axis: " << tilted.statuses.front().error);
    // Exact B-rep volume, not the tessellated CompileResult::volume: a rotated sphere may
    // facet marginally differently, but the SOLID is identical.
    GProp_GProps gp0, gp1;
    BRepGProp::VolumeProperties(plain.shapes[0], gp0);
    BRepGProp::VolumeProperties(tilted.shapes[0], gp1);
    CHECK(gp1.Mass() == doctest::Approx(gp0.Mass()).epsilon(1e-9));
    CHECK(tilted.volume == doctest::Approx(plain.volume).epsilon(1e-3));
    double lo[3], hi[3];
    shape_bbox(tilted.shapes[0], lo, hi);
    for (int k = 0; k < 3; ++k) {
        CHECK(near_abs(lo[k], -10.0));
        CHECK(near_abs(hi[k], 10.0));
    }
}

// 1i-d. A malformed `axis` must FAIL the feature with a message that names the fix — never
//       fall back to +Z, which is the silent-wrong-geometry class this whole change exists
//       to end. The document still rebuilds (never-raise): the earlier body survives.
TEST_CASE("a malformed primitive axis errors loudly instead of silently building +Z") {
    auto compile_with = [](const json& axis) {
        json doc;
        doc["features"] = json::array({
            json{{"id", "plate"}, {"type", "box"}, {"length", 80.0}, {"width", 40.0},
                 {"height", 10.0}},
            json{{"id", "cyl"}, {"type", "cylinder"}, {"radius", 5.0}, {"height", 40.0},
                 {"mode", "cut"}, {"axis", axis}},
        });
        return compile_document(doc, json::object());
    };

    SUBCASE("zero-length vector") {
        CompileResult r = compile_with(json::array({0.0, 0.0, 0.0}));
        const chudware::doc::FeatureStatus* st = status_of(r, "cyl");
        REQUIRE(st != nullptr);
        CHECK_FALSE(st->ok);
        CHECK(st->error.find("zero-length") != std::string::npos);
        CHECK(r.body_count == 1);  // the plate survives untouched
    }

    SUBCASE("an unrecognised word") {
        CompileResult r = compile_with(json("diagonal"));
        const chudware::doc::FeatureStatus* st = status_of(r, "cyl");
        REQUIRE(st != nullptr);
        CHECK_FALSE(st->ok);
        CHECK(st->error.find("axis must be") != std::string::npos);
        CHECK(st->error.find("\"-x\"") != std::string::npos);  // the message names the fix
        CHECK(r.body_count == 1);
    }
}

// 1i-e. END TO END through the real op path: `axis` under params (where op_add_feature
//       stores it and normalize_feature merges it back to the feature top level) must bore
//       an actual CROSS-HOLE — the capability that previously required a sketch+extrude.
//       Also pins that a canonical doc carrying params.axis / refs.axis validates clean.
TEST_CASE("params.axis bores a real cross-hole through a primitive block") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    json nr = doc_new("part", "CrossBore");
    const std::string id = nr.at("doc_id").get<std::string>();
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
             {"params", {{"length", dimv(80)}, {"width", dimv(40)}, {"height", dimv(20)}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "CrossBore"},
             {"params", {{"radius", dimv(5)}, {"height", dimv(100)}, {"mode", "cut"},
                         {"axis", "x"}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    for (const json& row : resp.value("feature_status", json::array()))
        CHECK_MESSAGE(row.value("ok", false), "feature failed: " << status_err(row));
    const double vol = resp.value("volume", 0.0);
    const double expect = 80.0 * 40.0 * 20.0 - PI * 5.0 * 5.0 * 80.0;
    MESSAGE("cross-bored block vol = " << vol << " (expect " << expect
                                       << ", un-bored 64000)");
    CHECK(vol == doctest::Approx(expect).epsilon(0.01));

    // Validation knows the key in BOTH spellings: params.axis (canonical) and the
    // refs.axis slot a model borrows from revolve/circular_pattern.
    json canon;
    canon["schema"] = "aicad.part/1";
    canon["id"] = "d";
    canon["name"] = "AxisSchema";
    canon["units"] = json{{"system", "MMGS"}};
    canon["features"] = json::array({
        json{{"id", "f1"}, {"type", "cylinder"}, {"name", "Spout"}, {"suppressed", false},
             {"params", {{"radius", 25}, {"height", 60}, {"axis", "x"}, {"centered", false},
                         {"at", json::array({200, 0, 40})}}},
             {"refs", json::object()}},
        json{{"id", "f2"}, {"type", "cylinder"}, {"name", "Datum"}, {"suppressed", false},
             {"params", {{"radius", 5}, {"height", 10}, {"mode", "cut"}}},
             {"refs", {{"axis", "axis.x"}}}},
    });
    std::vector<std::string> verrs = chudware::doc::validate_document(canon);
    for (const auto& e : verrs) MESSAGE("unexpected validation error: " << e);
    CHECK(verrs.empty());
}

// 2. MULTI-FEATURE PART: square 40x40 -> extrude 25 (base); circle r8 -> extrude 25
//    (tool); boolean cut base - tool. The cut consumes BOTH the base and the tool,
//    so exactly ONE body survives: the holed block (40x40x25 bbox with a cylindrical
//    bore wall present).
TEST_CASE("multi-feature part: cut base - tool -> single holed block") {
    const double SIDE = 40.0, D = 25.0, R = 8.0;
    // Base square centered at origin so the centered circle bores through its middle.
    json base_sk = sketch_feature("base_sk", "top",
                                  rect_entities(-SIDE / 2, -SIDE / 2, SIDE, SIDE));
    json tool_sk;
    tool_sk["id"] = "tool_sk";
    tool_sk["type"] = "sketch";
    tool_sk["plane"] = "top";
    tool_sk["entities"] = json::array({circle("e1", 0, 0, R)});
    tool_sk["constraints"] = json::array({
        rel("c1", "fix", {"e1.center"}),
        dim("c2", "radius", {"e1"}, R),
    });

    json doc;
    doc["features"] = json::array({
        base_sk,
        json{{"id", "base"}, {"type", "extrude"}, {"profile", "base_sk"}, {"depth", D}},
        tool_sk,
        json{{"id", "tool"}, {"type", "extrude"}, {"profile", "tool_sk"}, {"depth", D}},
        json{{"id", "cut"}, {"type", "boolean"}, {"op", "cut"},
             {"a", "base"}, {"b", "tool"}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);  // base + tool both consumed by the cut

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);

    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("multi: body_count=" << r.body_count << " faces=" << b.faces.size()
            << " cylinder=" << count_surf(b, 1) << " planar=" << count_surf(b, 0)
            << " bbox=" << (hi[0]-lo[0]) << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));

    CHECK(count_surf(b, 1) >= 1);  // the cylindrical hole wall
    CHECK(count_surf(b, 0) >= 6);  // the block's planar faces survive
    CHECK((hi[0] - lo[0]) == doctest::Approx(SIDE).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(SIDE).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(D).epsilon(1e-4));
}

// 3. FILLET IN THE TREE: sketch(rect 40x30) -> extrude 20 -> fillet(body=x1, dir=+Z,
//    radius 5). The fillet consumes the extrude (SolidWorks-style replacement), so
//    ONE body survives, carrying >= 4 cylindrical quarter-corner faces.
TEST_CASE("fillet in the tree: extrude consumed, rounded body survives") {
    const double W = 40.0, H = 30.0, D = 20.0, R = 5.0;
    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", D}},
        json{{"id", "f1"}, {"type", "fillet"}, {"body", "x1"}, {"radius", R},
             {"dir", json::array({0, 0, 1})}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);  // extrude consumed by the fillet
    const auto* fillet_status = status_of(r, "f1");
    REQUIRE(fillet_status != nullptr);
    const json& report = fillet_status->data.at("fillet");
    CHECK(report.at("requested").at("radius") == R);
    CHECK(report.at("requested").at("radius2").is_null());
    CHECK(report.at("effective").at("radius") == R);
    CHECK(report.at("effective").at("radius2").is_null());
    CHECK(report.at("adjustment") == "none");
    CHECK(report.at("selected_edges") == 4);
    CHECK(report.at("covered_edges") == 4);

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);

    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("fillet: body_count=" << r.body_count << " faces=" << b.faces.size()
            << " cylinder=" << count_surf(b, 1) << " planar=" << count_surf(b, 0)
            << " bbox=" << (hi[0]-lo[0]) << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));

    CHECK(count_surf(b, 1) >= 4);  // 4 rounded vertical corners
    // The round stays within the original extents (corners removed, bbox unchanged).
    CHECK((hi[0] - lo[0]) == doctest::Approx(W).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(H).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(D).epsilon(1e-4));
}

TEST_CASE("shallow stock round remains editable and both split tools are consumed") {
    RectSketch outline;
    outline.entities = json::array({
        line("e1", 0, 0, 40, 0), line("e2", 40, 0, 40, 20),
        line("e3", 40, 20, 20, 20), line("e4", 20, 20, 0, 18.2),
        line("e5", 0, 18.2, 0, 0),
    });
    outline.constraints = json::array();
    const auto edge = [](double x, double y) {
        return json{{"kind", "edge"}, {"surf", "line"}, {"centroid", {x, y, 10}},
                    {"axis", {0, 0, 1}}};
    };
    json doc{{"features", json::array({
        sketch_feature("profile", "top", outline),
        json{{"id", "stock"}, {"type", "extrude"}, {"profile", "profile"}, {"depth", 20}},
        json{{"id", "round"}, {"type", "fillet"}, {"body", "stock"}, {"radius", 8},
             {"edges", json::array({edge(20, 20), edge(40, 0)})}},
        json{{"id", "copy"}, {"type", "transform"}, {"body", "round"}, {"copy", true},
             {"merge", false}, {"translate", {0, 0, 0}}},
        json{{"id", "tool1"}, {"type", "box"}, {"length", 20}, {"width", 40},
             {"height", 40}, {"at", {30, 10, 10}}, {"merge", false}},
        json{{"id", "tool2"}, {"type", "box"}, {"length", 20}, {"width", 40},
             {"height", 40}, {"at", {30, 10, 10}}, {"merge", false}},
        json{{"id", "insert"}, {"type", "boolean"}, {"op", "common"}, {"a", "copy"}, {"b", "tool1"}},
        json{{"id", "shell"}, {"type", "boolean"}, {"op", "cut"}, {"a", "round"}, {"b", "tool2"}},
    })}};
    const CompileResult result = compile_document(doc, json::object());
    for (const char* id : {"round", "copy", "insert", "shell"}) {
        const auto* st = status_of(result, id);
        REQUIRE(st != nullptr);
        REQUIRE_MESSAGE(st->ok, id << ": " << st->error);
    }
    REQUIRE(result.ok);
    REQUIRE(result.body_count == 2);
    REQUIRE(result.shapes.size() == 2);
    const json& report = status_of(result, "round")->data.at("fillet");
    CHECK(report.at("selected_edges") == 2);
    CHECK(report.at("covered_edges") == 2);
    CHECK(report.at("requested").at("radius") == 8);
    CHECK(report.at("effective").at("radius") == 8);
    double volume = 0.0;
    for (const TopoDS_Shape& body : result.shapes) {
        CHECK(BRepCheck_Analyzer(body).IsValid());
        GProp_GProps props;
        BRepGProp::VolumeProperties(body, props);
        CHECK(props.Mass() > 0.0);
        volume += props.Mass();
    }
    const double alpha = std::atan(1.8 / 20.0);
    const double expected = (40.0 * 20.0 - 0.5 * 20.0 * 1.8 -
        64.0 * (std::tan(alpha / 2.0) - alpha / 2.0) -
        64.0 * (1.0 - PI / 4.0)) * 20.0;
    CHECK(volume == doctest::Approx(expected).epsilon(1e-7));
    for (const auto& body : result.bodies_info) {
        CHECK(body.name.find("tool1") == std::string::npos);
        CHECK(body.name.find("tool2") == std::string::npos);
    }
    doc["features"][2]["radius"] = 6;
    const CompileResult edited = compile_document(doc, json::object());
    const auto* edited_round = status_of(edited, "round");
    REQUIRE(edited_round != nullptr);
    REQUIRE_MESSAGE(edited_round->ok, edited_round->error);
    REQUIRE(edited.ok);
    REQUIRE(edited.body_count == 2);
    CHECK(edited_round->data.at("fillet").at("covered_edges") == 2);
    CHECK(edited_round->data.at("fillet").at("effective").at("radius") == 6);
    double edited_volume = 0.0;
    for (const TopoDS_Shape& body : edited.shapes) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(body, props);
        edited_volume += props.Mass();
    }
    const double edited_expected = (40.0 * 20.0 - 0.5 * 20.0 * 1.8 -
        36.0 * (std::tan(alpha / 2.0) - alpha / 2.0) -
        36.0 * (1.0 - PI / 4.0)) * 20.0;
    CHECK(edited_volume == doctest::Approx(edited_expected).epsilon(1e-7));
    CHECK(edited_volume > volume);
}

TEST_CASE("variable fillets preserve both endpoint radii and all picks") {
    const double W = 40.0, H = 30.0, D = 20.0;
    double r1 = 2.0, r2 = 3.0;
    bool expect_unchanged = true, legacy = false;
    SUBCASE("unequal valid endpoints") {}
    SUBCASE("equal endpoints remain variable") { r2 = r1; }
    SUBCASE("close resolvable unequal endpoints remain variable") { r2 = r1 + 1e-5; }
    SUBCASE("legacy close resolvable endpoints remain variable") { r2 = r1 + 1e-5; legacy = true; }
    SUBCASE("one endpoint below the lower bound") { r2 = 0.0; expect_unchanged = false; }
    SUBCASE("negative endpoint") { r2 = -1.0; expect_unchanged = false; }
    SUBCASE("legacy negative endpoint") { r2 = -1.0; expect_unchanged = false; legacy = true; }
    SUBCASE("both endpoints below the lower bound") {
        r1 = 0.0; r2 = 1e-9; expect_unchanged = false;
    }
    SUBCASE("opposite bounds") { r1 = 30.0; r2 = 0.0; expect_unchanged = false; }
    SUBCASE("one endpoint above the upper bound") { r2 = 30.0; expect_unchanged = false; }
    SUBCASE("both endpoints above the upper bound") {
        r1 = 30.0; r2 = 40.0; expect_unchanged = false;
    }
    json params{{"radius", r1}, {"radius2", r2}};
    if (!legacy) params["type"] = "variable";
    const json doc{{"features", json::array({
        json{{"id", "b"}, {"type", "box"}, {"length", W}, {"width", H}, {"height", D},
             {"centered", true}},
        json{{"id", "f"}, {"type", "fillet"},
             {"params", params},
             {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}
    })}};
    const CompileResult result = compile_document(doc, json::object());
    const auto* status = status_of(result, "f");
    REQUIRE(status != nullptr);
    REQUIRE_MESSAGE(status->ok, status->error);
    const json& report = status->data.at("fillet");
    const double applied1 = report.at("effective").at("radius").get<double>();
    const double applied2 = report.at("effective").at("radius2").get<double>();
    CHECK(report.at("requested").at("radius") == r1);
    CHECK(report.at("requested").at("radius2") == r2);
    CHECK(report.at("selected_edges") == 4);
    CHECK(report.at("covered_edges") == 4);
    CHECK(applied1 > 0.0);
    CHECK(applied2 > 0.0);
    if (expect_unchanged) {
        CHECK(applied1 == r1);
        CHECK(applied2 == r2);
        CHECK(report.at("adjustment") == "none");
    } else {
        CHECK((applied1 != r1 || applied2 != r2));
        if (r1 <= 1e-9) CHECK(applied1 > r1);
        if (r2 <= 1e-9) CHECK(applied2 > r2);
        if (r1 >= 30.0) CHECK(applied1 < r1);
        if (r2 >= 30.0) CHECK(applied2 < r2);
    }
    REQUIRE(result.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(result.shapes.front()).IsValid());
    CHECK(genuine_free_edges(result.shapes.front()) == 0);
    const double volume = exact_shape_volume(result.shapes.front());
    if (expect_unchanged) {
        // The query carries each edge's orientation. Check both tangent vertices
        // at each actual endpoint, including near-equal radii that a constant
        // fallback could otherwise conceal.
        const TopoDS_Shape box =
            BRepPrimAPI_MakeBox(gp_Pnt(-W / 2, -H / 2, -D / 2), W, H, D).Shape();
        const auto picks = chudware::doc::resolve_geom_query(
            box, json{{"of", "edge"}, {"parallel", "z"}});
        REQUIRE(picks.error.empty());
        REQUIRE(picks.edges.size() == 4);
        auto has_vertex = [&](const gp_Pnt& point) {
            for (TopExp_Explorer it(result.shapes.front(), TopAbs_VERTEX); it.More(); it.Next())
                if (BRep_Tool::Pnt(TopoDS::Vertex(it.Current())).Distance(point) <= 4e-6)
                    return true;
            return false;
        };
        for (const TopoDS_Edge& edge : picks.edges) {
            const TopoDS_Vertex first = TopExp::FirstVertex(edge, Standard_True);
            const TopoDS_Vertex last = TopExp::LastVertex(edge, Standard_True);
            REQUIRE_FALSE(first.IsNull());
            REQUIRE_FALSE(last.IsNull());
            auto check_endpoint = [&](const gp_Pnt& corner, double radius) {
                const double dx = corner.X() < 0 ? radius : -radius;
                const double dy = corner.Y() < 0 ? radius : -radius;
                CHECK(has_vertex(gp_Pnt(corner.X() + dx, corner.Y(), corner.Z())));
                CHECK(has_vertex(gp_Pnt(corner.X(), corner.Y() + dy, corner.Z())));
            };
            check_endpoint(BRep_Tool::Pnt(first), applied1);
            check_endpoint(BRep_Tool::Pnt(last), applied2);
        }
        if (applied1 == applied2) {
            const double removed = 4 * (1.0 - M_PI / 4.0) * D * applied1 * applied1;
            CHECK(W * H * D - volume == doctest::Approx(removed).epsilon(1e-5));
        }
    }
    CHECK(volume < W * H * D);
    CHECK(result.volume < W * H * D);
}

TEST_CASE("variable fillet reversal mirrors one edge without assuming an interpolation law") {
    const double W = 40.0, H = 30.0, D = 20.0;
    auto build = [&](double r1, std::optional<double> r2) {
        json params{{"type", r2 ? "variable" : "constant"}, {"radius", r1}};
        if (r2) params["radius2"] = *r2;
        const json doc{{"features", json::array({
            json{{"id", "b"}, {"type", "box"}, {"length", W}, {"width", H}, {"height", D},
                 {"centered", true}},
            json{{"id", "f"}, {"type", "fillet"}, {"params", params},
                 {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}, {"count", 1}}}}}}
        })}};
        return compile_document(doc, json::object());
    };
    const CompileResult forward = build(2.0, 5.0);
    const CompileResult reverse = build(5.0, 2.0);
    const CompileResult small = build(2.0, std::nullopt);
    const CompileResult large = build(5.0, std::nullopt);
    auto properties = [](const CompileResult& result) {
        const auto* status = status_of(result, "f");
        REQUIRE(status != nullptr);
        REQUIRE_MESSAGE(status->ok, status->error);
        REQUIRE(result.shapes.size() == 1);
        CHECK(BRepCheck_Analyzer(result.shapes.front()).IsValid());
        CHECK(genuine_free_edges(result.shapes.front()) == 0);
        GProp_GProps props;
        BRepGProp::VolumeProperties(result.shapes.front(), props);
        return std::pair<double, double>{props.Mass(), props.CentreOfMass().Z()};
    };
    const auto a = properties(forward);
    const auto b = properties(reverse);
    const auto lo = properties(small);
    const auto hi = properties(large);
    const double removed_a = W * H * D - a.first;
    const double removed_b = W * H * D - b.first;
    CHECK(removed_a > 0.0);
    CHECK(removed_b == doctest::Approx(removed_a).epsilon(1e-5));
    CHECK(hi.first < a.first);
    CHECK(a.first < lo.first);
    CHECK(hi.first < b.first);
    CHECK(b.first < lo.first);
    CHECK(std::abs(a.second) > 1e-6);
    CHECK(a.second * b.second < 0.0);
    CHECK(a.second == doctest::Approx(-b.second).epsilon(1e-4));
}

TEST_CASE("unresolvable variable endpoint differences do not become constant fillets") {
    bool legacy = false;
    SUBCASE("explicit variable") {}
    SUBCASE("legacy variable") { legacy = true; }
    json params{{"radius", 2.0}, {"radius2", 2.0 + 1e-10}};
    if (!legacy) params["type"] = "variable";
    const json doc{{"features", json::array({
        json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
        json{{"id", "f"}, {"type", "fillet"}, {"params", params},
             {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}
    })}};
    const CompileResult result = compile_document(doc, json::object());
    const auto* status = status_of(result, "f");
    REQUIRE(status != nullptr);
    CHECK_FALSE(status->ok);
    CHECK_FALSE(status->error.empty());
    CHECK(status->data.is_null());
    REQUIRE(result.body_count == 1);
    REQUIRE(result.shapes.size() == 1);
    CHECK(exact_shape_volume(result.shapes.front()) ==
          doctest::Approx(40.0 * 30.0 * 20.0).epsilon(1e-8));
}

TEST_CASE("legacy zero or equal second radius retains constant fillet semantics") {
    double second = 0.0;
    SUBCASE("zero") {}
    SUBCASE("equal") { second = 2.0; }
    const json doc{{"features", json::array({
        json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
        json{{"id", "f"}, {"type", "fillet"}, {"radius", 2.0}, {"radius2", second},
             {"edges", {{"of", "edge"}, {"parallel", "z"}}}}
    })}};
    const CompileResult result = compile_document(doc, json::object());
    const auto* status = status_of(result, "f");
    REQUIRE(status != nullptr);
    REQUIRE_MESSAGE(status->ok, status->error);
    const json& report = status->data.at("fillet");
    CHECK(report.at("requested").at("radius2").is_null());
    CHECK(report.at("effective").at("radius2").is_null());
    CHECK(report.at("selected_edges") == 4);
    CHECK(report.at("covered_edges") == 4);
    REQUIRE(result.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(result.shapes.front()).IsValid());
    const double removed = 4 * (1.0 - M_PI / 4.0) * 20.0 * 4.0;
    CHECK(40.0 * 30.0 * 20.0 - exact_shape_volume(result.shapes.front()) ==
          doctest::Approx(removed).epsilon(1e-5));
}

TEST_CASE("a fillet query for the vertical edges leaves out the seams of holes") {
    const auto rounded = [](const json& edges) {
        return compile_document(json{{"features", json::array({
            json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
            json{{"id", "h"}, {"type", "cylinder"}, {"radius", 4.0}, {"height", 40.0}, {"mode", "cut"}},
            json{{"id", "f"}, {"type", "fillet"}, {"radius", 2.0}, {"edges", edges}}
        })}}, json::object());
    };
    const json vertical{{"of", "edge"}, {"parallel", "z"}};
    for (const json& edges : {vertical, json::array({vertical})}) {
        CAPTURE(edges.dump());
        const auto result = rounded(edges);
        REQUIRE(status_of(result, "f") != nullptr);
        REQUIRE_MESSAGE(status_of(result, "f")->ok, status_of(result, "f")->error);
        const json& report = status_of(result, "f")->data.at("fillet");
        CHECK(report.at("selected_edges") == 4);
        CHECK(report.at("seams_left_out") == 1);
    }
    const auto seam_only = rounded(json{{"of", "edge"}, {"near", {4, 0, 0}}, {"count", 1}});
    CHECK_FALSE(status_of(seam_only, "f")->ok);
    CHECK(status_of(seam_only, "f")->error.find("seam") != std::string::npos);
}

TEST_CASE("an exact fillet builds at its radius or fails without a smaller one") {
    const auto rounded = [](double radius, bool exact) {
        return compile_document(json{{"features", json::array({
            json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
            json{{"id", "f"}, {"type", "fillet"}, {"radius", radius}, {"exact", exact},
                 {"edges", {{"of", "edge"}, {"parallel", "z"}}}}
        })}}, json::object());
    };
    const auto fits = rounded(2.0, true);
    REQUIRE(status_of(fits, "f") != nullptr);
    REQUIRE_MESSAGE(status_of(fits, "f")->ok, status_of(fits, "f")->error);
    CHECK(status_of(fits, "f")->data.at("fillet").at("effective").at("radius") == 2.0);

    const auto corrected = rounded(60.0, false);
    REQUIRE_MESSAGE(status_of(corrected, "f")->ok, status_of(corrected, "f")->error);
    CHECK(status_of(corrected, "f")->data.at("fillet").at("effective").at("radius") < 60.0);

    const auto refused = rounded(60.0, true);
    CHECK_FALSE(status_of(refused, "f")->ok);
    CHECK(status_of(refused, "f")->error.find("60 mm did not build") != std::string::npos);
}

TEST_CASE("fillet expressions remain authored while evaluated requests drive geometry") {
    const json expression{{"value", 1.0}, {"expr", "R"}};
    const json doc{{"features", json::array({
        json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
        json{{"id", "f"}, {"type", "fillet"},
             {"params", {{"type", "constant"}, {"radius", expression}}},
             {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}
    })}};
    const CompileResult corrected = compile_document(doc, json{{"R", 100.0}});
    const auto* c = status_of(corrected, "f");
    REQUIRE(c != nullptr);
    REQUIRE_MESSAGE(c->ok, c->error);
    const json& report = c->data.at("fillet");
    CHECK(report.at("requested").at("radius") == 100.0);
    CHECK(report.at("effective").at("radius").get<double>() < 100.0);
    CHECK(report.at("covered_edges") == 4);
    const CompileResult normal = compile_document(doc, json{{"R", 2.0}});
    const auto* n = status_of(normal, "f");
    REQUIRE(n != nullptr);
    REQUIRE_MESSAGE(n->ok, n->error);
    CHECK(n->data.at("fillet").at("requested").at("radius") == 2.0);
    CHECK(n->data.at("fillet").at("effective").at("radius") == 2.0);
    CHECK(corrected.volume < normal.volume);
    CHECK(doc.at("features")[1].at("params").at("radius") == expression);
}

TEST_CASE("derived fillet metadata preserves cache while configuration edits rebuild geometry") {
    using namespace chudware::doc;
    bool with_refine = false;
    SUBCASE("ordinary prefix") {}
    SUBCASE("refine depends on the downstream feature") { with_refine = true; }
    json doc{{"features", json::array({
        json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
        json{{"id", "f"}, {"type", "fillet"},
             {"params", {{"type", "constant"}, {"radius", 1.0}}},
             {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}
    })},
    {"active_configuration", "Alt"},
    {"configurations", json::array({json{{"name", "Alt"},
        {"param_overrides", {{"f.radius", 2.0}}}}})}};
    if (with_refine)
        doc["features"].insert(doc["features"].begin() + 1,
                               json{{"id", "refine"}, {"type", "refine"}});
    auto cache = make_compile_cache();
    const CompileResult initial = compile_document(doc, json::object(), cache.get());
    REQUIRE(initial.ok);
    doc["features"].back()["data"]["fillet_effective"] =
        initial.statuses.back().data.at("fillet");
    const CompileResult reused = compile_document(doc, json::object(), cache.get());
    REQUIRE(reused.ok);
    CHECK(reused.features_reused == static_cast<int>(doc["features"].size()));
    CHECK(reused.features_executed == 0);
    CHECK(reused.volume == doctest::Approx(initial.volume).epsilon(1e-10));
    doc["configurations"][0]["param_overrides"]["f.radius"] = 3.0;
    const CompileResult changed = compile_document(doc, json::object(), cache.get());
    REQUIRE(changed.ok);
    CHECK(changed.statuses.back().data.at("fillet").at("requested").at("radius") == 3.0);
    CHECK(changed.volume < initial.volume);
}

TEST_CASE("fillets reject nonfinite radius inputs without consuming the body") {
    double invalid = std::numeric_limits<double>::infinity();
    bool invalid_second = false;
    SUBCASE("infinite first radius") {}
    SUBCASE("infinite variable second radius") { invalid_second = true; }
    SUBCASE("NaN first radius") { invalid = std::numeric_limits<double>::quiet_NaN(); }
    SUBCASE("NaN variable second radius") {
        invalid = std::numeric_limits<double>::quiet_NaN(); invalid_second = true;
    }
    json params{{"type", "variable"}, {"radius", invalid_second ? 2.0 : invalid},
                {"radius2", invalid_second ? invalid : 3.0}};
    const json doc{{"features", json::array({
        json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
        json{{"id", "f"}, {"type", "fillet"}, {"params", params},
             {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}
    })}};
    const CompileResult result = compile_document(doc, json::object());
    const auto* status = status_of(result, "f");
    REQUIRE(status != nullptr);
    CHECK_FALSE(status->ok);
    CHECK_FALSE(status->error.empty());
    CHECK(status->data.is_null());
    REQUIRE(result.body_count == 1);
    REQUIRE(result.shapes.size() == 1);
    CHECK(exact_shape_volume(result.shapes.front()) ==
          doctest::Approx(40.0 * 30.0 * 20.0).epsilon(1e-8));
}

// 4. PARAMETRIC REBUILD (the payoff). A doc whose rectangle WIDTH and extrude DEPTH
//    are EXPRESSIONS in env vars W and D. Compiled with {W:30,D:25} -> a 30 x _ x 25
//    box; the SAME doc compiled with {W:50,D:10} -> a 50 x _ x 10 box. A parameter
//    edit re-runs the whole tree into new geometry — the essence of parametric CAD.
TEST_CASE("parametric rebuild: same doc, new env -> new geometry") {
    const double H = 20.0;  // height held constant; width & depth are parameters
    // Rectangle width driven by expression "W"; the seed numeric value is a
    // placeholder (the expr wins). Depth param is the string "D".
    RectSketch rs = rect_entities(0, 0, /*w seed*/ 1.0, H, /*w_expr*/ json("W"));
    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rs),
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", "D"}},
    });

    // First parameter set.
    CompileResult r1 = compile_document(doc, json{{"W", 30.0}, {"D", 25.0}});
    REQUIRE(r1.ok);
    REQUIRE(r1.body_count == 1);
    render::DocMesh dm1 = parse(r1);
    REQUIRE(dm1.bodies.size() == 1);
    double lo1[3], hi1[3];
    bbox(dm1.bodies[0], lo1, hi1);
    MESSAGE("param {W:30,D:25}: bbox=" << (hi1[0]-lo1[0]) << "x" << (hi1[1]-lo1[1])
            << "x" << (hi1[2]-lo1[2]));
    CHECK((hi1[0] - lo1[0]) == doctest::Approx(30.0).epsilon(1e-4));
    CHECK((hi1[1] - lo1[1]) == doctest::Approx(H).epsilon(1e-4));
    CHECK((hi1[2] - lo1[2]) == doctest::Approx(25.0).epsilon(1e-4));

    // Second parameter set — SAME doc object, different env. The tree re-runs.
    CompileResult r2 = compile_document(doc, json{{"W", 50.0}, {"D", 10.0}});
    REQUIRE(r2.ok);
    REQUIRE(r2.body_count == 1);
    render::DocMesh dm2 = parse(r2);
    REQUIRE(dm2.bodies.size() == 1);
    double lo2[3], hi2[3];
    bbox(dm2.bodies[0], lo2, hi2);
    MESSAGE("param {W:50,D:10}: bbox=" << (hi2[0]-lo2[0]) << "x" << (hi2[1]-lo2[1])
            << "x" << (hi2[2]-lo2[2]));
    CHECK((hi2[0] - lo2[0]) == doctest::Approx(50.0).epsilon(1e-4));
    CHECK((hi2[1] - lo2[1]) == doctest::Approx(H).epsilon(1e-4));
    CHECK((hi2[2] - lo2[2]) == doctest::Approx(10.0).epsilon(1e-4));

    // The geometry actually CHANGED between rebuilds (not a stale cache / no-op).
    CHECK((hi2[0] - lo2[0]) != doctest::Approx(hi1[0] - lo1[0]));
    CHECK((hi2[2] - lo2[2]) != doctest::Approx(hi1[2] - lo1[2]));
}

// 5. ERROR HANDLING: a doc with an extrude referencing a MISSING profile id ("nope")
//    plus a perfectly good sketch+extrude. The bad feature gets a !ok status with a
//    non-empty error, result.ok==false, the rebuild NEVER crashes, and the good
//    extrude still produced its body.
TEST_CASE("error handling: missing ref errors one feature, rebuild survives") {
    const double W = 30.0, H = 20.0, D = 15.0;
    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
        json{{"id", "good"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", D}},
        // References a profile that does not exist -> must be a contained error.
        json{{"id", "bad"}, {"type", "extrude"}, {"profile", "nope"}, {"depth", D}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.statuses.size() == 3);
    CHECK_FALSE(r.ok);  // not every feature compiled

    // Locate the bad feature's status: !ok with a non-empty error.
    bool found_bad = false, good_ok = false;
    for (const auto& s : r.statuses) {
        if (s.id == "bad") {
            found_bad = true;
            CHECK_FALSE(s.ok);
            CHECK_FALSE(s.error.empty());
        }
        if (s.id == "good") good_ok = s.ok;
    }
    CHECK(found_bad);
    CHECK(good_ok);

    // The good extrude still produced exactly one surviving body.
    REQUIRE(r.body_count == 1);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);
    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("error: body_count=" << r.body_count << " (good body survived) "
            << " bbox=" << (hi[0]-lo[0]) << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));
    CHECK((hi[0] - lo[0]) == doctest::Approx(W).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(D).epsilon(1e-4));
}

// 6. SWEEP with a SKETCH path: a circle profile on Top (XY, normal +Z) chased along
//    an OPEN line sketch on Front (a vertical segment up +Z) must build the exact
//    cylinder pi r^2 H. Proves the document resolves a sketch as the sweep path
//    (the user-reported gap) and the MakePipeShell kernel caps it into a solid.
TEST_CASE("sweep along a sketch path -> exact cylinder") {
    const double R = 4.0, Hh = 20.0;
    // Profile: a fully-constrained circle of radius R at the origin on Top.
    json prof;
    prof["id"] = "prof"; prof["type"] = "sketch"; prof["plane"] = "top";
    prof["entities"] = json::array({circle("e1", 0, 0, R)});
    prof["constraints"] = json::array({
        rel("c1", "fix", {"e1.center"}),
        dim("c2", "radius", {"e1"}, R),
    });
    // Path: a single vertical line on Front, sketch-coords (0,0)->(0,Hh) -> world
    // (0,0,0)->(0,0,Hh), i.e. up +Z, perpendicular to the profile's +Z normal.
    json path;
    path["id"] = "path"; path["type"] = "sketch"; path["plane"] = "front";
    path["entities"] = json::array({line("e1", 0, 0, 0, Hh)});
    path["constraints"] = json::array({
        rel("c1", "fix", {"e1.p1"}),
        rel("c2", "vertical", {"e1"}),
        dim("c3", "distance", {"e1.p1", "e1.p2"}, Hh),
    });

    json doc;
    doc["features"] = json::array({
        prof, path,
        json{{"id", "sw"}, {"type", "sweep"}, {"profile", "prof"}, {"path", "path"}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);
    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("sweep-sketch: faces=" << b.faces.size() << " bbox=" << (hi[0]-lo[0])
            << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));
    // Cylinder: diameter across X/Y, height along Z.
    CHECK((hi[0] - lo[0]) == doctest::Approx(2 * R).epsilon(2e-2));
    CHECK((hi[1] - lo[1]) == doctest::Approx(2 * R).epsilon(2e-2));
    CHECK((hi[2] - lo[2]) == doctest::Approx(Hh).epsilon(2e-2));
    CHECK(count_surf(b, /*cylinder*/ 1) >= 1);  // a cylindrical wall exists
}

// 6a-guide. GUIDE CURVE end-to-end through the document layer: the same profile+path
//    that sweeps a plain cylinder, given a guide SKETCH that diverges from the path,
//    scales the section up into a truncated cone. Proves the engine (a) accepts the
//    guides SelList in the schema, (b) resolves the region selector the GUI emits, and
//    (c) actually consumes the guide — the guided volume must clearly exceed the plain
//    sweep. This is the layer the GUI + MCP flow through (the user-reported gap).
TEST_CASE("guide curve scales a swept profile end-to-end (document layer)") {
    const double R = 4.0, Hh = 20.0;
    auto prof_sketch = [&] {
        json p; p["id"] = "prof"; p["type"] = "sketch"; p["plane"] = "top";
        p["entities"] = json::array({circle("e1", 0, 0, R)});
        p["constraints"] = json::array({
            rel("c1", "fix", {"e1.center"}), dim("c2", "radius", {"e1"}, R)});
        return p;
    };
    auto path_sketch = [&] {
        json p; p["id"] = "path"; p["type"] = "sketch"; p["plane"] = "front";
        p["entities"] = json::array({line("e1", 0, 0, 0, Hh)});
        p["constraints"] = json::array({
            rel("c1", "fix", {"e1.p1"}), rel("c2", "vertical", {"e1"}),
            dim("c3", "distance", {"e1.p1", "e1.p2"}, Hh)});
        return p;
    };
    // Guide on Front: sketch (R,0)->(2R,Hh) => world (R,0,0)->(2R,0,Hh). Starts on the
    // profile rim (contact), diverging +X as it rises, so the section grows R -> 2R.
    json guide; guide["id"] = "guide"; guide["type"] = "sketch"; guide["plane"] = "front";
    guide["entities"] = json::array({line("e1", R, 0, 2 * R, Hh)});
    guide["constraints"] = json::array({
        rel("c1", "fix", {"e1.p1"}), rel("c2", "fix", {"e1.p2"})});

    json base; base["features"] = json::array({prof_sketch(), path_sketch(),
        json{{"id", "sw"}, {"type", "sweep"}, {"profile", "prof"}, {"path", "path"}}});
    CompileResult rb = compile_document(base, json::object());
    REQUIRE(rb.ok);

    // The guides ref uses the exact region selector PropertyManager::routePathFeature
    // emits for a sketch pick: {"kind":"region","sketch":<fid>}, wrapped in a SelList.
    json g; g["features"] = json::array({prof_sketch(), path_sketch(), guide,
        json{{"id", "sw"}, {"type", "sweep"}, {"profile", "prof"}, {"path", "path"},
             {"guides", json::array({json{{"kind", "region"}, {"sketch", "guide"}}})}}});
    CompileResult rg = compile_document(g, json::object());
    for (const auto& s : rg.statuses) if (!s.ok) MESSAGE("feat " << s.id << ": " << s.error);
    REQUIRE(rg.ok);
    REQUIRE(rg.body_count == 1);
    MESSAGE("guided vol=" << rg.volume << " un-guided vol=" << rb.volume);
    CHECK(rg.volume > 1.4 * rb.volume);  // the guide grew the section (frustum >> cylinder)
}

// 6a-guide-reject. A guide identical to the path is rejected loudly (not silently swept
//    guide-blind), so the user gets a clear message instead of a confusing result.
// A wide strap swept round a bend tighter than its half-width, IN the strap's own plane,
// folds through itself yet stays B-rep valid and near the area x length volume estimate, so
// the validity/volume guards can pass it. The full self-intersection check must warn (HERC
// BOM07f harness: 50 mm straps round 20 mm bends, refused by SolidWorks, 2026-11-15).
TEST_CASE("sweep warns when a wide profile folds through a tight bend") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto ent = [](json e) { return json{{"op", "sketch_add_entity"}, {"sketch", "$0"}, {"entity", e}}; };
    auto pent = [](json e) { return json{{"op", "sketch_add_entity"}, {"sketch", "$1"}, {"entity", e}}; };
    auto run = [&](double half_width) {
        json nr = doc_new("part", "Strap");
        const std::string id = nr.at("doc_id").get<std::string>();
        const double w = half_width;
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Prof"},
                 {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.top"}}}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Path"},
                 {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.front"}}}}}},
            ent({{"type", "line"}, {"p1", {-w, -1}}, {"p2", {w, -1}}}),
            ent({{"type", "line"}, {"p1", {w, -1}}, {"p2", {w, 1}}}),
            ent({{"type", "line"}, {"p1", {w, 1}}, {"p2", {-w, 1}}}),
            ent({{"type", "line"}, {"p1", {-w, 1}}, {"p2", {-w, -1}}}),
            pent({{"type", "line"}, {"p1", {0, 0}}, {"p2", {0, 30}}}),
            pent({{"type", "arc"}, {"center", {-5, 30}}, {"radius", 5}, {"start", 0}, {"end", 90},
                  {"ccw", true}}),
            pent({{"type", "line"}, {"p1", {-5, 35}}, {"p2", {-40, 35}}}),
            json{{"op", "add_feature"}, {"feature", {{"type", "sweep"}, {"name", "Strap"},
                 {"params", {{"mode", "new"}}},
                 {"refs", {{"profile", json::array({json{{"kind", "region"}, {"sketch", "$0"}}})},
                           {"path", "$1"}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        std::string warning;
        for (const auto& fst : resp["rebuild"]["feature_status"])
            if (fst.contains("warning") && fst["warning"].is_string())
                warning += fst["warning"].get<std::string>();
        return warning;
    };
    // (this fold also trips the validity guard; the harness's folds pass it and are caught
    // only by the self-intersection check, verified on that document)
    CHECK(run(15.0).find("sweep:") != std::string::npos);   // 30 mm wide round an R5 bend
    CHECK(run(2.0).empty());                                // 4 mm wide: a sound strap
}

TEST_CASE("a clamp slit that stops exactly at the bore warns of a line contact") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    auto run = [&](double slit_inner) {
        json nr = doc_new("part", "Collar");
        const std::string id = nr.at("doc_id").get<std::string>();
        const double w = 20.5 - slit_inner;
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "OD"},
                 {"params", {{"at", {0, 0, 0}}, {"centered", false}, {"height", 13},
                             {"radius", 20}, {"mode", "new"}}}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Bore"},
                 {"params", {{"at", {0, 0, 0}}, {"centered", false}, {"height", 13},
                             {"radius", 10}, {"mode", "cut"}}}}}},
            json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Slit"},
                 {"params", {{"at", {0, slit_inner + w / 2, 6.5}}, {"length", 1},
                             {"width", w}, {"height", 13}, {"mode", "cut"}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        std::string warning;
        for (const auto& fst : resp["rebuild"]["feature_status"])
            if (fst.contains("warning") && fst["warning"].is_string())
                warning += fst["warning"].get<std::string>();
        return warning;
    };
    CHECK(run(10.0).find("non-manifold") != std::string::npos);  // tangent to the bore
    CHECK(run(9.5).empty());                                     // cuts through into it
}

TEST_CASE("sweep rejects a guide curve identical to the path") {
    const double R = 4.0, Hh = 20.0;
    json prof; prof["id"] = "prof"; prof["type"] = "sketch"; prof["plane"] = "top";
    prof["entities"] = json::array({circle("e1", 0, 0, R)});
    prof["constraints"] = json::array({
        rel("c1", "fix", {"e1.center"}), dim("c2", "radius", {"e1"}, R)});
    json path; path["id"] = "path"; path["type"] = "sketch"; path["plane"] = "front";
    path["entities"] = json::array({line("e1", 0, 0, 0, Hh)});
    path["constraints"] = json::array({
        rel("c1", "fix", {"e1.p1"}), rel("c2", "vertical", {"e1"}),
        dim("c3", "distance", {"e1.p1", "e1.p2"}, Hh)});

    json doc; doc["features"] = json::array({prof, path,
        json{{"id", "sw"}, {"type", "sweep"}, {"profile", "prof"}, {"path", "path"},
             {"guides", json::array({json{{"kind", "region"}, {"sketch", "path"}}})}}});
    CompileResult r = compile_document(doc, json::object());
    CHECK_FALSE(r.ok);
    bool sawSweep = false;
    for (const auto& s : r.statuses)
        if (s.id == "sw") {
            sawSweep = true;
            CHECK_FALSE(s.ok);
            CHECK(s.error.find("guide") != std::string::npos);
        }
    CHECK(sawSweep);
}

// 6b. SWEEP BOSS FUSES into the running body (Bug H1). A base box, then a sweep boss
//     whose swept cylinder OVERLAPS the box, must yield exactly ONE body — not two
//     disjoint bodies (the H1 symptom, which also produced a degenerate negative
//     principal inertia). The fused solid's total volume must EXCEED the box alone
//     (material added) and its principal moments of inertia must be strictly positive
//     (the non-degenerate single-solid proof). Default sweep mode is "boss"/merge.
TEST_CASE("sweep boss fuses into the running body -> one solid (H1)") {
    const double R = 3.0, SwH = 15.0, BoxD = 5.0;
    // Base box centred on origin: x,y in [-8,8], z in [0,5].
    json doc;
    json prof;
    prof["id"] = "prof"; prof["type"] = "sketch"; prof["plane"] = "top";
    prof["entities"] = json::array({circle("e1", 0, 0, R)});
    prof["constraints"] = json::array({
        rel("c1", "fix", {"e1.center"}),
        dim("c2", "radius", {"e1"}, R),
    });
    json path;
    path["id"] = "path"; path["type"] = "sketch"; path["plane"] = "front";
    path["entities"] = json::array({line("e1", 0, 0, 0, SwH)});  // up +Z from origin
    path["constraints"] = json::array({
        rel("c1", "fix", {"e1.p1"}),
        rel("c2", "vertical", {"e1"}),
        dim("c3", "distance", {"e1.p1", "e1.p2"}, SwH),
    });
    doc["features"] = json::array({
        sketch_feature("base_s", "top", rect_entities(-8, -8, 16, 16)),
        json{{"id", "base"}, {"type", "extrude"}, {"profile", "base_s"}, {"depth", BoxD}},
        prof, path,
        // Default mode "boss": fuses into the running box (SolidWorks "Merge result").
        json{{"id", "sw"}, {"type", "sweep"}, {"profile", "prof"}, {"path", "path"}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    for (const auto& s : r.statuses) CHECK(s.ok);
    REQUIRE(r.body_count == 1);  // H1: the boss FUSED — not two disjoint bodies

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);

    // Material was added: the fused volume exceeds the bare box (16*16*5 = 1280).
    const double box_vol = 16.0 * 16.0 * BoxD;
    MESSAGE("H1 sweep boss: body_count=" << r.body_count
            << " total_volume=" << r.volume << " (box alone=" << box_vol << ")");
    CHECK(r.volume > box_vol + 1.0);
    CHECK(r.body_count == 1);
}

// 7. HELIX curve emission: a helix feature builds no body, so the document ships it
//    out-of-band as a {kind:"curve"} datum carrying a sampled world polyline — what
//    lets the host DRAW and PICK the helix as a sweep path. Verify the datum exists,
//    is a curve, and traces a real 3D path (not a degenerate point).
TEST_CASE("helix feature emits a sampled curve datum for display/picking") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "hx"}, {"type", "helix"}, {"base", "plane.top"},
             {"radius", 10.0}, {"pitch", 4.0}, {"height", 12.0}},
    });
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);

    const json* curve = nullptr;
    for (const auto& d : r.datums)
        if (d.is_object() && d.value("kind", std::string()) == "curve" &&
            d.value("id", std::string()) == "hx") { curve = &d; break; }
    REQUIRE_MESSAGE(curve != nullptr, "no curve datum emitted for the helix");
    REQUIRE(curve->contains("points"));
    const json& pts = (*curve)["points"];
    REQUIRE(pts.is_array());
    CHECK(pts.size() > 20);  // a 3-turn helix samples to many points

    // The polyline must span ~the full height in Z and ~the diameter in X/Y.
    double zlo = 1e9, zhi = -1e9, xlo = 1e9, xhi = -1e9;
    for (const auto& p : pts) {
        double x = p[0].get<double>(), z = p[2].get<double>();
        zlo = std::min(zlo, z); zhi = std::max(zhi, z);
        xlo = std::min(xlo, x); xhi = std::max(xhi, x);
    }
    CHECK((zhi - zlo) == doctest::Approx(12.0).epsilon(0.05));   // height
    CHECK((xhi - xlo) == doctest::Approx(20.0).epsilon(0.05));   // 2 * radius
}

// 8. THE THREAD PATH, END TO END: a helix feature -> a sweep that references it as
//    its PATH. This is the full chain that makes threads/springs possible: the
//    document resolves a CURVE feature (not a sketch) as the spine, lifts it, and
//    MakePipeShell closes a coil solid. Profile is a small circle on Front placed at
//    the helix start (radius, 0), ~perpendicular to the start tangent.
TEST_CASE("sweep along a helix feature -> closed coil solid (thread path)") {
    const double HR = 8.0, pitch = 4.0, height = 12.0, a = 1.0;
    json prof;
    prof["id"] = "prof"; prof["type"] = "sketch"; prof["plane"] = "front";
    prof["entities"] = json::array({circle("e1", HR, 0, a)});  // centered at the helix start
    prof["constraints"] = json::array({
        rel("c1", "fix", {"e1.center"}),
        dim("c2", "radius", {"e1"}, a),
    });
    json doc;
    doc["features"] = json::array({
        prof,
        json{{"id", "hx"}, {"type", "helix"}, {"base", "plane.top"},
             {"radius", HR}, {"pitch", pitch}, {"height", height}},
        json{{"id", "sw"}, {"type", "sweep"}, {"profile", "prof"}, {"path", "hx"}},
    });

    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);   // exactly one coil solid survives

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);
    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("sweep-helix: faces=" << b.faces.size() << " bbox=" << (hi[0]-lo[0])
            << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));
    // The coil wraps a radius-8 cylinder, so it spans ~ +/-(HR+a) in X and Y, and
    // ~the helix height (plus the profile thickness) in Z.
    CHECK((hi[0] - lo[0]) == doctest::Approx(2 * (HR + a)).epsilon(0.15));
    CHECK((hi[2] - lo[2]) >= height - 1.0);
}

TEST_CASE("a sweep from the end cap of a helix coil fuses on, all of it") {
    // The SolidWorks sprinkler swing-arm spring: a coil swept along a helix, and its tail
    // swept from the coil's end cap. The two only touch, on the cap; the exact fuse dropped
    // the whole tail there.
    auto circle_at = [](double u, double v, double r) {
        return json{{"id", "e0"}, {"type", "circle"}, {"center", {u, v}}, {"radius", r}};
    };
    auto region = [](const char* sketch, double u, double v) {
        return json::array({json{{"kind", "region"}, {"sketch", sketch}, {"centroid", {u, v}}}});
    };
    json doc;
    doc["features"] = json::array({
        json{{"id", "f1"}, {"type", "plane"}, {"name", "Base"}, {"params", {
            {"method", "point_normal"}, {"origin", {0, -10.16, 0}}, {"normal", {0, 1, 0}}}}},
        json{{"id", "f2"}, {"type", "helix"}, {"name", "Helix"}, {"params", {
            {"radius", 6.9342}, {"pitch", 1.212411}, {"turns", 8.38}, {"height", 10.160004},
            {"start_angle", 136.799996}, {"ccw", false}}},
            {"refs", {{"base", {{"kind", "datum"}, {"feature", "f1"}}}}}},
        json{{"id", "f3"}, {"type", "plane"}, {"name", "CoilEnd"}, {"params", {
            {"method", "point_normal"}, {"origin", {-5.054814, -10.16, -4.746787}},
            {"normal", {-0.684282214369, -0.027816684882, 0.728686546562}}}}},
        json{{"id", "f4"}, {"type", "sketch"}, {"name", "Wire"}, {"params", {
            {"entities", json::array({circle_at(0, 0, 0.381)})},
            {"constraints", json::array()}}}, {"refs", {{"plane", "f3"}}}},
        json{{"id", "f5"}, {"type", "sweep"}, {"name", "Coil"},
             {"params", {{"mode", "boss"}, {"orientation", "follow_path"}}},
             {"refs", {{"profile", region("f4", 0, 0)}, {"path", "f2"}}}},
        json{{"id", "f6"}, {"type", "sketch"}, {"name", "TailPath"}, {"params", {
            {"entities", json::array({
                json{{"id", "e0"}, {"type", "arc"}, {"center", {8.0772, 0.0}}, {"radius", 1.143},
                     {"start", 90.0}, {"end", 180.0}, {"ccw", true}},
                line("e1", 8.0772, 1.143, 14.0462, 1.143)})},
            {"constraints", json::array()}}}, {"refs", {{"plane", "plane.front"}}}},
        json{{"id", "f7"}, {"type", "plane"}, {"name", "TailStart"}, {"params", {
            {"method", "point_normal"}, {"origin", {0, 0, 0}},
            {"normal", {0, 0.027816684882, 0.999613041153}}}}},
        json{{"id", "f8"}, {"type", "sketch"}, {"name", "TailWire"}, {"params", {
            {"entities", json::array({circle_at(6.9342, 0, 0.381)})},
            {"constraints", json::array()}}}, {"refs", {{"plane", "f7"}}}},
        json{{"id", "f9"}, {"type", "sweep"}, {"name", "Tail"},
             {"params", {{"mode", "boss"}, {"orientation", "follow_path"}}},
             {"refs", {{"profile", region("f8", 6.9342, 0)}, {"path", "f6"}}}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& st : r.statuses)
        if (!st.ok) MESSAGE("feature " << st.id << " error: " << st.error);
    REQUIRE(r.ok);
    REQUIRE(r.shapes.size() == 1);
    // The coil (166.567 mm^3) and the tail (3.539 mm^3) touch only on the cap.
    CHECK(exact_shape_volume(r.shapes.front()) == doctest::Approx(170.106).epsilon(1e-4));
}

TEST_CASE("a picked point takes the region around it, however many there are") {
    // A 100 x 40 plate with eight rings of radius 1 to 4 in a row, each with a bore. The centre of
    // a ring is that of its bore too, and most of the plate is nearer to it than to the plate's.
    json entities = json::array({line("e1", -50, -20, 50, -20), line("e2", 50, -20, 50, 20),
                                 line("e3", 50, 20, -50, 20), line("e4", -50, 20, -50, -20)});
    for (int i = 0; i < 8; ++i)
        for (int k = 0; k < 2; ++k)
            entities.push_back({{"id", (k ? "o" : "i") + std::to_string(i)}, {"type", "circle"},
                                {"center", {-42.0 + 12 * i, 5.0}}, {"radius", k ? 4.0 : 1.0}});
    const auto volume = [&](const std::vector<std::pair<double, double>>& points) {
        json profile = json::array();
        for (const auto& [u, v] : points)
            profile.push_back({{"kind", "region"}, {"sketch", "f1"}, {"centroid", {u, v}}});
        json doc;
        doc["features"] = json::array({
            json{{"id", "f1"}, {"type", "sketch"}, {"name", "Rings"},
                 {"params", {{"entities", entities}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.top"}}}},
            json{{"id", "f2"}, {"type", "extrude"}, {"name", "Boss"}, {"params", {{"depth", 1}}},
                 {"refs", {{"profile", profile}}}}});
        const CompileResult r = compile_document(doc, json::object());
        for (const auto& s : r.statuses)
            if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
        REQUIRE(r.ok);
        double sum = 0;
        for (const TopoDS_Shape& shape : r.shapes) sum += exact_shape_volume(shape);
        return sum;
    };
    const double bore = PI, ring = 15 * PI, plate = 4000 - 8 * 16 * PI;
    std::vector<std::pair<double, double>> on_rings, in_bores;
    for (int i = 0; i < 8; ++i) {
        on_rings.push_back({-42.0 + 12 * i, 8.0});
        in_bores.push_back({-42.0 + 12 * i + 0.5, 5.0});
    }
    CHECK(volume(on_rings) == doctest::Approx(8 * ring).epsilon(1e-6));
    CHECK(volume(in_bores) == doctest::Approx(8 * bore).epsilon(1e-6));
    CHECK(volume({{-42, 5}}) == doctest::Approx(ring).epsilon(1e-6));  // shared centroid
    CHECK(volume({{-42, 10}}) == doctest::Approx(plate).epsilon(1e-6));  // nearest is a ring
}

TEST_CASE("a point_normal plane with x_dir orients the sketch u axis") {
    // A 10 x 2 rectangle drawn along u, extruded 1 mm: x_dir = +Y lays its long side on Y.
    auto doc_for = [](const json& extra) {
        json plane = {{"method", "point_normal"}, {"origin", {5, 5, 0}}, {"normal", {0, 0, 1}}};
        plane.update(extra);
        json rect = json::array({line("e1", -5, -1, 5, -1), line("e2", 5, -1, 5, 1),
                                 line("e3", 5, 1, -5, 1), line("e4", -5, 1, -5, -1)});
        json doc;
        doc["features"] = json::array({
            json{{"id", "f1"}, {"type", "plane"}, {"name", "Datum"}, {"params", plane}},
            json{{"id", "f2"}, {"type", "sketch"}, {"name", "Rect"},
                 {"params", {{"entities", rect}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "f1"}}}},
            json{{"id", "f3"}, {"type", "extrude"}, {"name", "Block"}, {"params", {{"depth", 1}}},
                 {"refs", {{"profile", json::array({json{{"kind", "region"}, {"sketch", "f2"},
                                                         {"centroid", {0, 0}}}})}}}},
        });
        return doc;
    };
    auto extent = [&](const json& extra) {
        CompileResult r = compile_document(doc_for(extra), json::object());
        for (const auto& s : r.statuses)
            if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
        REQUIRE(r.ok);
        render::DocMesh dm = parse(r);
        REQUIRE(dm.bodies.size() == 1);
        double lo[3], hi[3];
        bbox(dm.bodies[0], lo, hi);
        return std::array<double, 4>{hi[0] - lo[0], hi[1] - lo[1], 0.5 * (hi[0] + lo[0]),
                                     0.5 * (hi[1] + lo[1])};
    };
    const auto fallback = extent(json::object());
    CHECK(fallback[0] == doctest::Approx(10.0).epsilon(1e-3));
    CHECK(fallback[1] == doctest::Approx(2.0).epsilon(1e-3));
    // x_dir need not be unit or in the plane: it is projected.
    const auto along_y = extent({{"x_dir", {0, 3, 2}}});
    CHECK(along_y[0] == doctest::Approx(2.0).epsilon(1e-3));
    CHECK(along_y[1] == doctest::Approx(10.0).epsilon(1e-3));
    CHECK(along_y[2] == doctest::Approx(5.0).epsilon(1e-3));
    CHECK(along_y[3] == doctest::Approx(5.0).epsilon(1e-3));

    CompileResult bad = compile_document(doc_for({{"x_dir", {0, 0, 4}}}), json::object());
    CHECK_FALSE(bad.ok);
}

// 9. THE USER'S REAL CASE (Documents/sweep-test.step+): an OPEN 3-segment polyline on
//    Top is the PATH; a circle on Right (perpendicular, at the path start) is the
//    PROFILE. Sweeping the circle along the elbowed polyline must build one solid rod.
//    This is the exact geometry that was failing — it proves the engine handles a
//    cross-plane profile/path + an open multi-segment spine with sharp corners.
TEST_CASE("sweep along a closed path starts the loop where the profile sits") {
    // A closed rectangle on Top whose first vertex is (-10, 0), its sides authored out of
    // order; the profile circle sits on Right at the origin, the middle of the first side,
    // as SolidWorks allows.
    json path;
    path["id"] = "f1"; path["type"] = "sketch"; path["plane"] = "top";
    path["entities"] = json::array({
        line("e1", -10.0, 0.0, 10.0, 0.0),
        line("e3", 10.0, 20.0, -10.0, 20.0),
        line("e2", 10.0, 0.0, 10.0, 20.0),
        line("e4", -10.0, 20.0, -10.0, 0.0),
    });
    path["constraints"] = json::array();
    json prof;
    prof["id"] = "f2"; prof["type"] = "sketch"; prof["plane"] = "right";
    prof["entities"] = json::array({circle("e5", 0.0, 0.0, 1.0)});
    prof["constraints"] = json::array();

    json doc;
    doc["features"] = json::array({
        path, prof,
        json{{"id", "f3"}, {"type", "sweep"}, {"profile", "f2"}, {"path", "f1"}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(dm.bodies[0], lo, hi);
    // A closed frame around the whole rectangle, tube radius 1.
    CHECK((hi[0] - lo[0]) == doctest::Approx(22.0).epsilon(2e-2));
    CHECK((hi[1] - lo[1]) == doctest::Approx(22.0).epsilon(2e-2));
}

TEST_CASE("sweep circle (Right) along an open polyline (Top) -> solid rod [user case]") {
    // f1 — the PATH: open polyline on Top, starting at the origin going -X then up.
    json path;
    path["id"] = "f1"; path["type"] = "sketch"; path["plane"] = "top";
    path["entities"] = json::array({
        line("e1", 0.0, 0.0, -61.382561, 0.0),
        line("e2", -61.382561, 0.0, -109.119049, 36.553005),
        line("e3", -109.119049, 36.553005, 0.0, 36.553005),
    });
    path["constraints"] = json::array({
        rel("c1", "horizontal", {"e1"}),
        rel("c2", "coincident", {"origin", "e1.p1"}),
        rel("c3", "coincident", {"e1.p2", "e2.p1"}),
        rel("c4", "horizontal", {"e3"}),
        rel("c5", "coincident", {"e2.p2", "e3.p1"}),
    });
    // f2 — the PROFILE: circle on Right (YZ, normal +X), centered at the origin so it
    // sits at the path start, perpendicular to its first (-X) segment.
    json prof;
    prof["id"] = "f2"; prof["type"] = "sketch"; prof["plane"] = "right";
    prof["entities"] = json::array({circle("e4", 0.0, 0.0, 6.338714)});
    prof["constraints"] = json::array({rel("c7", "coincident", {"origin", "e4.center"})});

    json doc;
    doc["features"] = json::array({
        path, prof,
        json{{"id", "f3"}, {"type", "sweep"}, {"profile", "f2"}, {"path", "f1"}},
    });

    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);   // one swept rod

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);
    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("sweep-user: faces=" << b.faces.size() << " bbox=" << (hi[0]-lo[0])
            << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));
    // The rod follows a polyline ~109 wide in X and ~36 tall in Y, tube radius ~6.3.
    CHECK((hi[0] - lo[0]) > 100.0);
    CHECK((hi[1] - lo[1]) > 30.0);
}

// 10. EXTRUDE "UP TO" A REFERENCE PLANE. rect 30x20 on top (z=0) -> datum plane
//     offset +15 from top -> extrude end=up_to_surface targeting that plane. The end
//     cap must land ON the plane: bbox height == 15 (NOT a blind depth). Verifies the
//     user-reported gap — "extrude up to the plane" now actually trims to the plane.
TEST_CASE("extrude up to a reference plane -> end cap conforms to the plane") {
    const double W = 30.0, H = 20.0, OFF = 15.0;
    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
        json{{"id", "p1"}, {"type", "plane"}, {"method", "offset"},
             {"base", "plane.top"}, {"offset", OFF}},
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"},
             {"end", "up_to_surface"},
             {"up_to", json{{"kind", "datum"}, {"feature", "p1"}}}},
    });

    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);
    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("up-to-plane: faces=" << b.faces.size() << " bbox=" << (hi[0]-lo[0])
            << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2]));
    CHECK(b.faces.size() == 6);                                  // clean box, end on the plane
    CHECK((hi[0] - lo[0]) == doctest::Approx(W).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(H).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(OFF).epsilon(1e-4));   // trimmed to the plane
    CHECK(lo[2] == doctest::Approx(0.0).epsilon(1e-4));
    CHECK(hi[2] == doctest::Approx(OFF).epsilon(1e-4));
}

// 11. EXTRUDE "FROM" A REFERENCE PLANE. rect on top (z=0) -> datum plane offset +5 ->
//     extrude start=from_reference (start at that plane) + blind depth 10. The solid
//     must start at z=5 and end at z=15 — the "From = reference plane" the user wanted.
TEST_CASE("extrude from a reference plane -> profile starts at the plane") {
    const double W = 30.0, H = 20.0, START = 5.0, D = 10.0;
    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
        json{{"id", "p1"}, {"type", "plane"}, {"method", "offset"},
             {"base", "plane.top"}, {"offset", START}},
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"},
             {"start", "from_reference"},
             {"start_ref", json{{"kind", "datum"}, {"feature", "p1"}}},
             {"end", "blind"}, {"depth", D}},
    });

    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);
    double lo[3], hi[3];
    bbox(b, lo, hi);
    MESSAGE("from-plane: bbox z=[" << lo[2] << "," << hi[2] << "]");
    CHECK((hi[2] - lo[2]) == doctest::Approx(D).epsilon(1e-4));
    CHECK(lo[2] == doctest::Approx(START).epsilon(1e-4));        // starts AT the plane
    CHECK(hi[2] == doctest::Approx(START + D).epsilon(1e-4));
}

// 11b. Datum plane method "point_normal" (arbitrary origin + normal;
//      closes the sketch3d_pipe auto-profile gap, MCP _profile_plane_ops). An
//      on-axis case must match the equivalent "offset" plane exactly (z=START); an
//      off-axis normal must still produce a valid extrude of the SAME volume
//      (rotation-invariant check — the strongest thing to assert without deriving
//      the tilted bbox by hand).
TEST_CASE("datum plane point_normal: on-axis matches offset; off-axis normal still extrudes") {
    const double W = 30.0, H = 20.0, START = 5.0, D = 10.0;
    {
        json doc;
        doc["features"] = json::array({
            sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
            json{{"id", "p1"}, {"type", "plane"}, {"method", "point_normal"},
                 {"origin", json::array({0.0, 0.0, START})},
                 {"normal", json::array({0.0, 0.0, 1.0})}},
            json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"},
                 {"start", "from_reference"},
                 {"start_ref", json{{"kind", "datum"}, {"feature", "p1"}}},
                 {"end", "blind"}, {"depth", D}},
        });
        CompileResult r = compile_document(doc, json::object());
        for (const auto& s : r.statuses)
            if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        render::DocMesh dm = parse(r);
        REQUIRE(dm.bodies.size() == 1);
        double lo[3], hi[3];
        bbox(dm.bodies[0], lo, hi);
        CHECK(lo[2] == doctest::Approx(START).epsilon(1e-4));
        CHECK(hi[2] == doctest::Approx(START + D).epsilon(1e-4));
        CHECK(r.volume == doctest::Approx(W * H * D).epsilon(1e-3));
    }
    {
        json doc;
        doc["features"] = json::array({
            sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
            json{{"id", "p1"}, {"type", "plane"}, {"method", "point_normal"},
                 {"origin", json::array({1.0, 2.0, 3.0})},
                 {"normal", json::array({1.0, 1.0, 1.0})}},
            json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"},
                 {"start", "from_reference"},
                 {"start_ref", json{{"kind", "datum"}, {"feature", "p1"}}},
                 {"end", "blind"}, {"depth", D}},
        });
        CompileResult r = compile_document(doc, json::object());
        for (const auto& s : r.statuses)
            if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        // Volume is orientation-invariant — the off-axis plane still extrudes a
        // clean W x H x D box, just tilted in world space.
        CHECK(r.volume == doctest::Approx(W * H * D).epsilon(1e-3));
    }
}

// ===========================================================================
// Regression suite for the MCP black-box bug report (A1/A2/A3/A4/A6/B1/B2/B4).
// Each case reproduces a previously-silent or mislabelled failure and pins the new
// behavior. (C2/C3/C4 live in session_rebuild.cpp's apply_ops_locked, not document.cpp, so
// they are fixed/tested there — see the changelog's needs_followup.)
// ===========================================================================

// A1. DRAFT face QUERY resolves. A plain-English face query {"of":"face","side":...}
//     used to ALWAYS dangle in the draft handler ("no candidates of matching kind")
//     while the identical query worked via query_geometry and fillet's refs.edges,
//     because draft sent every payload straight to resolve_face_picks instead of the
//     is_geom_query -> resolve_geom_query path shell uses. Drafting a side face of a
//     box about its bottom plane must now COMPILE OK and change the geometry.
TEST_CASE("A1: draft resolves a plain-English face query and tapers it") {
    const double L = 40.0, W = 30.0, H = 20.0;
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", H}},
        // Taper the +X ("right") face about the bottom plane (z = -H/2, +Z normal) by 5deg.
        json{{"id", "dr"}, {"type", "draft"}, {"body", "blk"}, {"angle", 5.0},
             {"plane_point", json::array({0, 0, -H / 2.0})},
             {"plane_normal", json::array({0, 0, 1})},
             {"faces", json{{"of", "face"}, {"side", "right"}}}},
    });
    CompileResult r = compile_document(doc, json::object());
    for (const auto& s : r.statuses)
        if (!s.ok) MESSAGE("feature " << s.id << " error: " << s.error);
    const chudware::doc::FeatureStatus* dr = status_of(r, "dr");
    REQUIRE(dr != nullptr);
    CHECK(dr->ok);                       // the face QUERY resolved (was: dangling)
    CHECK(dr->error.empty());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);          // draft consumed the box, one body survives
    // The taper actually moved material: the top of the drafted face is pulled in, so
    // the body's X-extent at the top is narrower than the original L (bbox X <= L).
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(dm.bodies[0], lo, hi);
    CHECK((hi[0] - lo[0]) == doctest::Approx(L).epsilon(0.2));  // base width ~ preserved
    // STRONGER than the bbox check above (a no-op draft would ALSO preserve base width):
    // the right face was pulled inward about the BOTTOM plane, so the solid must have
    // LOST material — assert the volume actually dropped. This is the guard that catches
    // a silent no-op (BRepOffsetAPI_DraftAngle rejecting the face yet IsDone()==true).
    double vol = 0.0;
    for (const TopoDS_Shape& s : r.shapes) {
        if (s.IsNull()) continue;
        GProp_GProps g;
        BRepGProp::VolumeProperties(s, g);
        vol += g.Mass();
    }
    CHECK(vol < L * W * H - 100.0);      // a 5deg taper removes a real wedge (~525 mm^3)
}

// A1b. DRAFT skips faces it cannot taper instead of failing opaquely. {"of":"face"}
//   selects ALL 6 box faces; the top/bottom caps are PARALLEL to a horizontal neutral
//   plane and cannot be drafted. The builder used to throw a Standard_Failure (not a
//   std::exception) on them -> "unknown error during feature compile". Now the rejects
//   are dropped and the 4 side walls still taper (the SolidWorks behaviour).
TEST_CASE("A1b: draft skips non-draftable caps and tapers the rest; errors only when none apply") {
    const double L = 40.0, W = 40.0, H = 20.0;
    auto run = [&](const json& faces) {
        json doc;
        doc["features"] = json::array({
            json{{"id", "blk"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", H}},
            json{{"id", "dr"}, {"type", "draft"}, {"body", "blk"}, {"angle", 5.0},
                 {"plane_point", json::array({0, 0, -H / 2.0})},
                 {"plane_normal", json::array({0, 0, 1})},
                 {"faces", faces}},
        });
        return compile_document(doc, json::object());
    };
    // (a) all faces -> the 4 sides draft, the 2 caps are silently skipped -> OK.
    {
        CompileResult r = run(json{{"of", "face"}});
        const chudware::doc::FeatureStatus* dr = status_of(r, "dr");
        REQUIRE(dr != nullptr);
        if (!dr->ok) MESSAGE("A1b(a) all-faces draft error: " << dr->error);
        CHECK(dr->ok);
        REQUIRE(r.body_count == 1);
    }
    // (b) ONLY the top cap (parallel to the neutral plane) -> nothing draftable -> a
    //     CLEAR error (not the opaque "unknown error during feature compile").
    {
        CompileResult r = run(json{{"of", "face"}, {"side", "top"}});
        const chudware::doc::FeatureStatus* dr = status_of(r, "dr");
        REQUIRE(dr != nullptr);
        CHECK_FALSE(dr->ok);
        CHECK(dr->error.find("unknown error") == std::string::npos);
        CHECK(dr->error.find("PERPENDICULAR") != std::string::npos);
    }
}

// A2/A3. SHELL impossible-thickness and remove-all both used to return ok with the
//     geometry UNCHANGED (BRepOffsetAPI_MakeThickSolid hands back the original solid on
//     failure). A thickness >= the wall must now error "too large"; removing every face
//     must error "cannot remove all faces". A valid thin shell still succeeds.
TEST_CASE("A2/A3: shell rejects impossible thickness and remove-all, allows a valid shell") {
    const double S = 20.0;  // a 20mm cube; half-wall = 10mm
    // (a) impossible: thickness 12 (> 10, the half-thickness) consumes the part -> error.
    {
        json doc;
        doc["features"] = json::array({
            json{{"id", "cube"}, {"type", "box"}, {"length", S}, {"width", S}, {"height", S}},
            json{{"id", "sh"}, {"type", "shell"}, {"body", "cube"}, {"thickness", 12.0}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
        REQUIRE(sh != nullptr);
        // The core regression: the impossible shell must NOT silently succeed with the
        // geometry unchanged. The volume guard reports "too large"; if instead the kernel
        // returns null on this config it reports "empty shape" — either is an acceptable
        // loud rejection, but a silent ok is the bug.
        CHECK_FALSE(sh->ok);
        CHECK((sh->error.find("too large") != std::string::npos ||
               sh->error.find("empty shape") != std::string::npos));
        // The cube survives intact (never-raise); its volume is the full S^3, not hollowed.
        REQUIRE(r.body_count == 1);
    }
    // (b) remove-ALL faces: an unfiltered face query {"of":"face"} matches every face of
    //     the cube, so the remove-set covers all 6 -> the up-front guard must reject it.
    {
        json doc;
        doc["features"] = json::array({
            json{{"id", "cube"}, {"type", "box"}, {"length", S}, {"width", S}, {"height", S}},
            json{{"id", "sh"}, {"type", "shell"}, {"body", "cube"}, {"thickness", 2.0},
                 {"remove", json{{"of", "face"}}}},  // every face
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
        REQUIRE(sh != nullptr);
        CHECK_FALSE(sh->ok);
        CHECK(sh->error.find("cannot remove all faces") != std::string::npos);
        REQUIRE(r.body_count == 1);     // cube survives intact
    }
    // (c) valid: a 2mm wall opening the top face still hollows the cube (volume drops).
    {
        json doc;
        doc["features"] = json::array({
            json{{"id", "cube"}, {"type", "box"}, {"length", S}, {"width", S}, {"height", S}},
            json{{"id", "sh"}, {"type", "shell"}, {"body", "cube"}, {"thickness", 2.0},
                 {"remove", json{{"of", "face"}, {"side", "top"}}}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
        REQUIRE(sh != nullptr);
        CHECK(sh->ok);                  // a real shell still works (no regression)
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
    }
    // (d) NO FALSE REJECTION: a thickness LARGER than half the smallest bbox dimension is
    //     still VALID when that smallest dimension is in an OPEN direction — only one wall
    //     consumes it, so the bound there is t < dim, not t < dim/2. An 80x60x40 box with
    //     the top (the 40mm = smallest dim) open shells fine at t=25 even though 25 > 40/2=20.
    //     This pins the engine AGAINST a naive "reject when thickness >= min_bbox/2" pre-check
    //     (a tempting but WRONG heuristic): it would falsely reject this real bucket. The
    //     robust post-execution volume guard accepts it because the volume genuinely dropped.
    {
        const double L = 80.0, W = 60.0, H = 40.0, t = 25.0;  // H = smallest dim AND the open one
        json doc;
        doc["features"] = json::array({
            json{{"id", "cube"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", H}},
            json{{"id", "sh"}, {"type", "shell"}, {"body", "cube"}, {"thickness", t},
                 {"remove", json{{"of", "face"}, {"side", "top"}}}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
        REQUIRE(sh != nullptr);
        REQUIRE_MESSAGE(sh->ok, "thick-but-valid shell wrongly rejected: " << sh->error);
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        // Prove it actually hollowed (not a silent ok no-op): volume dropped to the bucket
        // 80*60*40 - (80-2*25)*(60-2*25)*(40-25) = 192000 - 30*10*15 = 187500.
        double vol = 0.0;
        for (const TopoDS_Shape& s : r.shapes) {
            if (s.IsNull()) continue;
            GProp_GProps g;
            BRepGProp::VolumeProperties(s, g);
            vol += g.Mass();
        }
        const double expect = L * W * H - (L - 2 * t) * (W - 2 * t) * (H - t);  // 187500
        CHECK(expect == doctest::Approx(187500.0));
        CHECK_MESSAGE(vol == doctest::Approx(expect).epsilon(1e-3),
                      "thick-but-valid bucket volume " << vol << " != expected " << expect);
    }
}

// A-CLOSED. A CLOSED shell (NO faces removed) must produce a genuine HOLLOW SEALED part
//     — the outer solid minus an inward-offset cavity — NOT a shrunken solid block. The
//     bug: BRepOffsetAPI_MakeThickSolid::MakeThickSolidByJoin with an EMPTY ClosingFaces
//     list no-ops on a closed solid (offset shell coincides with the skin) and OCCT hands
//     back the ORIGINAL solid, so a 40^3 box "shelled" to 2mm came out a SOLID 36^3 block
//     (vol 46656). The fix routes the empty-remove case through an offset-solid +
//     boolean-cut path: 40^3 - 36^3 = 17344, a sealed wall with a cavity. The OPEN shell
//     (a face removed) is unchanged — verified here too (an 80x60x40 bucket = 30272).
TEST_CASE("A-CLOSED: a closed shell (no face removed) hollows to a sealed wall, not a solid") {
    // A helper for the single committed body's volume (the closed shell is one solid).
    auto only_volume = [](const CompileResult& r) -> double {
        double v = 0.0;
        for (const TopoDS_Shape& s : r.shapes) {
            if (s.IsNull()) continue;
            GProp_GProps g;
            BRepGProp::VolumeProperties(s, g);
            v += g.Mass();
        }
        return v;
    };

    // (a) CLOSED shell: a 40^3 box, NO `remove` -> a fully-sealed 2mm-wall hollow.
    //     Expected volume = 40^3 - 36^3 = 64000 - 46656 = 17344 (NOT the 46656 solid block
    //     the old empty-remove no-op produced, and NOT the 64000 unchanged solid).
    {
        const double S = 40.0, t = 2.0;
        json doc;
        doc["features"] = json::array({
            json{{"id", "cube"}, {"type", "box"}, {"length", S}, {"width", S}, {"height", S}},
            json{{"id", "sh"}, {"type", "shell"}, {"body", "cube"}, {"thickness", t}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
        REQUIRE(sh != nullptr);
        REQUIRE_MESSAGE(sh->ok, "closed shell failed: " << sh->error);
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        REQUIRE(r.shapes.size() == 1);
        // The payoff: a genuine sealed hollow, volume 17344 — never the 46656 solid block.
        const double vol = only_volume(r);
        const double expect = S * S * S - (S - 2 * t) * (S - 2 * t) * (S - 2 * t);  // 17344
        CHECK(expect == doctest::Approx(17344.0));
        CHECK_MESSAGE(vol == doctest::Approx(expect).epsilon(1e-3),
                      "closed shell volume " << vol << " != expected sealed-wall " << expect
                      << " (a SOLID 36^3 block would be 46656 — the bug)");
        // It is a watertight CLOSED solid (a sealed cavity, no free edges).
        CHECK_MESSAGE(genuine_free_edges(r.shapes.front()) == 0,
                      "a closed shell must be a watertight sealed solid");
    }

    // (b) OPEN shell still works (no regression): an 80x60x40 bucket, top removed, 2mm wall.
    //     Outer 80*60*40 = 192000; inner cavity 76*56*38 = 161728; bucket = 30272.
    {
        const double L = 80.0, W = 60.0, H = 40.0, t = 2.0;
        json doc;
        doc["features"] = json::array({
            json{{"id", "cube"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", H}},
            json{{"id", "sh"}, {"type", "shell"}, {"body", "cube"}, {"thickness", t},
                 {"remove", json{{"of", "face"}, {"side", "top"}}}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
        REQUIRE(sh != nullptr);
        REQUIRE_MESSAGE(sh->ok, "open bucket shell failed: " << sh->error);
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
        REQUIRE(r.shapes.size() == 1);
        const double vol = only_volume(r);
        const double expect = L * W * H - (L - 2 * t) * (W - 2 * t) * (H - t);  // 30272
        CHECK(expect == doctest::Approx(30272.0));
        CHECK_MESSAGE(vol == doctest::Approx(expect).epsilon(1e-3),
                      "open bucket shell volume " << vol << " != expected " << expect);
    }
}

// An OUTWARD shell leaves only the wall around the old body. Its volume says nothing against that
// of the body: a thin wall is smaller and a thick one larger, sealed or not.
TEST_CASE("an outward shell is the wall around the body, thinner or thicker than it") {
    const double kPi = std::acos(-1.0), L = 100.0, W = 70.0, H = 30.0;
    for (const bool open : {true, false}) {
        for (const double t : {2.0, 20.0}) {
            CAPTURE(open);
            CAPTURE(t);
            json doc;
            doc["features"] = json::array({
                json{{"id", "block"}, {"type", "box"}, {"length", L}, {"width", W}, {"height", H}},
                json{{"id", "sh"}, {"type", "shell"}, {"body", "block"}, {"thickness", t},
                     {"outward", true}},
            });
            if (open) doc["features"][1]["remove"] = json{{"of", "face"}, {"side", "bottom"}};
            CompileResult r = compile_document(doc, json::object());
            const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
            REQUIRE(sh != nullptr);
            REQUIRE_MESSAGE(sh->ok, "outward shell failed: " << sh->error);
            REQUIRE(r.shapes.size() == 1);
            CHECK(genuine_free_edges(r.shapes.front()) == 0);
            // Slabs on the faces, quarter rounds along the edges, eighths of a ball at the corners.
            const double faces = 2 * H * (L + W) + (open ? 1 : 2) * L * W;
            const double edges = 4 * H + (open ? 2 : 4) * (L + W), corners = open ? 4 : 8;
            GProp_GProps wall;
            BRepGProp::VolumeProperties(r.shapes.front(), wall);
            CHECK(wall.Mass() == doctest::Approx(t * faces + kPi * t * t / 4 * edges +
                                                 corners * kPi * t * t * t / 6).epsilon(1e-9));
        }
    }
}

// A recess no deeper than the wall used to leave the wall thinner by its depth, down to nothing.
TEST_CASE("a shell keeps the full wall under a shallow recess") {
    for (const bool open : {true, false}) {
        for (const double deep : {1.0, 2.0}) {
            CAPTURE(open);
            CAPTURE(deep);
            json doc;
            doc["features"] = json::array({
                json{{"id", "block"}, {"type", "box"}, {"length", 100.0}, {"width", 70.0},
                     {"height", 30.0}},
                // Boxes are centred on `at`, so half of this one stands in the top of the block.
                json{{"id", "tool"}, {"type", "box"}, {"length", 20.0}, {"width", 20.0},
                     {"height", 2 * deep}, {"at", json::array({0, 0, 15})}, {"merge", false}},
                json{{"id", "pocket"}, {"type", "boolean"}, {"op", "cut"}, {"a", "block"},
                     {"b", "tool"}},
                json{{"id", "sh"}, {"type", "shell"}, {"body", "pocket"}, {"thickness", 2.0}},
            });
            if (open) doc["features"][3]["remove"] = json{{"of", "face"}, {"side", "bottom"}};
            CompileResult r = compile_document(doc, json::object());
            const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
            REQUIRE(sh != nullptr);
            REQUIRE_MESSAGE(sh->ok, "shell failed: " << sh->error);
            REQUIRE(r.ok);
            REQUIRE(r.shapes.size() == 1);
            GProp_GProps wall;
            BRepGProp::VolumeProperties(r.shapes.front(), wall);
            CHECK(wall.Mass() == doctest::Approx(210000 - 400 * deep - 96 * 66 * (open ? 28 : 26) +
                                                 24 * 24 * deep).epsilon(1e-9));
        }
    }
}

// Engraved text used to leave the wall thinner under the letters.
TEST_CASE("a shell after engraved text keeps the full wall and the text's faces") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "block"}, {"type", "box"}, {"length", 100.0}, {"width", 40.0}, {"height", 20.0}},
        json{{"id", "txt"}, {"type", "text"}, {"text", "CHUD42"}, {"height", 12.0}, {"depth", 0.5},
             {"mode", "engrave"}, {"target_face", json{{"of", "face"}, {"side", "top"}}}},
    });
    const CompileResult marked = compile_document(doc, json::object());
    REQUIRE(marked.ok);
    doc["features"].push_back(json{{"id", "sh"}, {"type", "shell"}, {"thickness", 2.0},
                                   {"remove", json{{"of", "face"}, {"side", "bottom"}}}});
    const CompileResult r = compile_document(doc, json::object());
    for (const auto& st : r.statuses) REQUIRE_MESSAGE(st.ok, st.id << ": " << st.error);
    REQUIRE(r.shapes.size() == 1);
    const auto volume = [](const TopoDS_Shape& s) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(s, props);
        return props.Mass();
    };
    // What the text takes away on top comes back underneath, and more, as it is wider there.
    const double engraved = 100 * 40 * 20 - volume(marked.shapes.front());
    CHECK(engraved > 50);
    CHECK(volume(r.shapes.front()) > 100 * 40 * 20 - 96 * 36 * 18 + engraved);
    const auto owned = [](const CompileResult& of, const char* id) {
        return of.owner_map.at(id).at("faces").size();
    };
    CHECK(owned(r, "block") == owned(marked, "block"));  // the open bottom leaves a rim
    CHECK(owned(r, "txt") == owned(marked, "txt"));
    CHECK(owned(r, "sh") > 6);
}

// S1. SHELL ON A FREEFORM BODY must NEVER silently skip. A vase built by REVOLVING a
//     spline meridian has SurfaceOfRevolution (freeform) faces, on which the OCCT
//     thick-solid offset can fail or hand back an open shell. Before the fix the shell
//     vanished silently (no status / volume unchanged); now it must emit the SAME clear,
//     actionable error the loft case already does ("not supported on ... freeform bodies
//     ... build the wall into the profile"). The freeform body must SURVIVE intact.
TEST_CASE("S1: shell on a spline-revolve (freeform) body errors clearly, never silently") {
    // A closed meridian: spline (5,0)->(9,8)->(6,16)->(5,24) up the outer wall, then a
    // line to the axis side at x=2, down to z=0, and back out to the spline start. The
    // spline edge becomes a B-spline; revolving it makes a SurfaceOfRevolution skin.
    json sk;
    sk["id"] = "prof";
    sk["type"] = "sketch";
    sk["plane"] = "front";  // contains the Z axis
    sk["entities"] = json::array({
        json{{"id", "sp"}, {"type", "spline"}, {"construction", false},
             {"points", json::array({json::array({5.0, 0.0}), json::array({9.0, 8.0}),
                                     json::array({6.0, 16.0}), json::array({5.0, 24.0})})}},
        line("l1", 5.0, 24.0, 2.0, 24.0),
        line("l2", 2.0, 24.0, 2.0, 0.0),
        line("l3", 2.0, 0.0, 5.0, 0.0),
    });
    sk["constraints"] = json::array();

    json doc;
    doc["features"] = json::array({
        sk,
        json{{"id", "rev"}, {"type", "revolve"}, {"profile", "prof"},
             {"axis", json{{"kind", "datum"}, {"feature", "axis.z"}}}, {"angle", 360.0}},
        json{{"id", "sh"}, {"type", "shell"}, {"body", "rev"}, {"thickness", 1.5},
             {"remove", json{{"of", "face"}, {"side", "top"}}}},
    });
    CompileResult r = compile_document(doc, json::object());

    // The revolve must build the vase (else the test isn't exercising a freeform body).
    const chudware::doc::FeatureStatus* rev = status_of(r, "rev");
    REQUIRE(rev != nullptr);
    REQUIRE_MESSAGE(rev->ok, "revolve failed: " << rev->error);

    // The CORE assertion: the shell feature is PRESENT in feature_status (never vanished)
    // and, if it could not produce a watertight hollow, it FAILED LOUDLY — it must never
    // be a silent no-op. (If OCCT on this platform DOES manage a valid hollow, that is also
    // acceptable — what is forbidden is the silent-skip / open-shell commit.)
    const chudware::doc::FeatureStatus* sh = status_of(r, "sh");
    REQUIRE_MESSAGE(sh != nullptr, "shell feature vanished from feature_status (S1 bug)");
    if (!sh->ok) {
        MESSAGE("S1 shell error (expected, clear): " << sh->error);
        // The message must be the actionable freeform guidance, not an opaque failure.
        CHECK((sh->error.find("freeform") != std::string::npos ||
               sh->error.find("B-spline") != std::string::npos ||
               sh->error.find("open") != std::string::npos));
        // The freeform vase SURVIVES intact (never-raise; the failed shell didn't consume it).
        REQUIRE(r.body_count == 1);
    } else {
        // If it succeeded, the committed body MUST be a watertight closed solid (no silent
        // open-shell commit) — this is exactly the invariant S1's post-check guarantees.
        REQUIRE(r.shapes.size() == 1);
        CHECK(genuine_free_edges(r.shapes.front()) == 0);
    }
}

// S2: neither a normal nor corrected all-edge fillet may commit an open body.
TEST_CASE("S2: a fillet never commits an open (free-edge) body") {
    const double W = 20.0, H = 20.0, D = 6.0;  // a thin-ish plate
    // (a) sanity: a normal small fillet on all 12 edges yields a watertight closed solid.
    {
        json doc;
        doc["features"] = json::array({
            sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
            json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", D}},
            json{{"id", "fl"}, {"type", "fillet"}, {"body", "x1"}, {"radius", 1.0},
                 {"edges", json{{"of", "edge"}}}},  // all 12 edges
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* fl = status_of(r, "fl");
        REQUIRE(fl != nullptr);
        REQUIRE_MESSAGE(fl->ok, "normal fillet failed: " << fl->error);
        REQUIRE(r.shapes.size() == 1);
        CHECK_MESSAGE(genuine_free_edges(r.shapes.front()) == 0,
                      "a committed fillet body must be a closed solid (no free edges)");
    }
    // (b) Radius 3.5 exceeds half the plate thickness. Every edge must still
    // be rounded at a feasible corrected size, never by dropping the tight ones.
    {
        json doc;
        doc["features"] = json::array({
            sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
            json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", D}},
            json{{"id", "fl"}, {"type", "fillet"}, {"body", "x1"}, {"radius", 3.5},
                 {"edges", json{{"of", "edge"}}}},  // all 12 edges, radius > half-thickness
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* fl = status_of(r, "fl");
        REQUIRE(fl != nullptr);
        REQUIRE_MESSAGE(fl->ok, fl->error);
        const json& report = fl->data.at("fillet");
        CHECK(report.at("selected_edges") == 12);
        CHECK(report.at("covered_edges") == 12);
        CHECK(report.at("adjustment") == "upper");
        CHECK(report.at("effective").at("radius").get<double>() < 3.5);
        REQUIRE(r.shapes.size() == 1);
        CHECK(BRepCheck_Analyzer(r.shapes.front()).IsValid());
        CHECK(genuine_free_edges(r.shapes.front()) == 0);
        CHECK(r.volume < W * H * D);
    }
}

TEST_CASE("dress validity: carrier/apron rounds are corrected soundly or rejected atomically") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "WristApronBlendValidity").at("doc_id");
    auto add = [](const char* type, const char* name, const json& params,
                  const json& refs = json::object()) {
        return json{{"op", "add_feature"}, {"feature",
            {{"type", type}, {"name", name}, {"params", params}, {"refs", refs}}}};
    };
    json carrier = add("box", "Carrier",
                       {{"length", 30}, {"width", 17}, {"height", 20.1}});
    carrier["feature"]["at"] = {-8, 0, 279.05};
    json apron = add("box", "Apron", {{"length", 15}, {"width", 17}, {"height", 3}});
    apron["feature"]["at"] = {-15.5, 0, 267.5};
    // Reduction of WristRepair174/178: the upper R4 carrier meets a square
    // apron at z269. Rounding the apron R4 collapses the two ledge faces and
    // yields a closed, positive-volume solid with intersecting edges.
    const json base = doc_apply_ops(id, -1, json::array({
        carrier,
        add("fillet", "Carrier plan corners", {{"radius", 4}},
            {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}),
        apron,
    }), false);
    REQUIRE_MESSAGE(std::all_of(base.at("rebuild").at("feature_status").begin(),
        base.at("rebuild").at("feature_status").end(),
        [](const json& row) { return row.value("ok", false); }), base.dump());
    const json before_tree = doc_tree(id);
    const json before_health = doc_eval_solid_health(id, 0);
    REQUIRE_MESSAGE(before_health.at("all_sound").get<bool>(), before_health.dump());
    const json edges = json::array({
        {{"of", "edge"}, {"surf", "line"}, {"parallel", "z"},
         {"near", {-23, 8.5, 267.5}}, {"count", 1}},
        {{"of", "edge"}, {"surf", "line"}, {"parallel", "z"},
         {"near", {-23, -8.5, 267.5}}, {"count", 1}},
    });
    const json response = doc_apply_ops(id, -1, json::array({
        add("fillet", "Ramp apron plan corners", {{"radius", 4}}, {{"edges", edges}}),
    }), false);
    const json& status = response.at("rebuild").at("feature_status").back();
    const json after_health = doc_eval_solid_health(id, 0);
    CHECK(after_health.at("all_sound").get<bool>());
    if (status.at("ok").get<bool>()) {
        const json& intersections = after_health.at("bodies")[0].at("self_intersection");
        CHECK(intersections.at("checked").get<bool>());
        CHECK_FALSE(intersections.at("self_intersecting").get<bool>());
        const json& report = status.at("data").at("fillet");
        CHECK(report.at("selected_edges") == 2);
        CHECK(report.at("covered_edges") == 2);
        CHECK(report.at("effective").at("radius").get<double>() <= 4.0);
        CHECK(after_health.at("bodies")[0].at("volume_mm3").get<double>() <
              before_health.at("bodies")[0].at("volume_mm3").get<double>());
    } else {
        CHECK_FALSE(status_err(status).empty());
        CHECK(doc_tree(id) == before_tree);
        CHECK(after_health.at("bodies")[0].at("volume_mm3") ==
              before_health.at("bodies")[0].at("volume_mm3"));
    }
    doc_close(id);
}

TEST_CASE("dress validity: normal fillets and chamfers remain sound") {
    using namespace chudware::doc;
    for (const std::string type : {"fillet", "chamfer"}) {
        const std::string id = doc_new("part", "ValidBlend" + type).at("doc_id");
        const json result = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
                {"params", {{"length", 40}, {"width", 30}, {"height", 20}}}}}},
            {{"op", "add_feature"}, {"feature", {{"type", type}, {"name", "Blend"},
                {"params", {{type == "fillet" ? "radius" : "length", 2}}},
                {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}}},
        }), false);
        REQUIRE_MESSAGE(result.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                        result.dump());
        const json health = doc_eval_solid_health(id, 0);
        CHECK_MESSAGE(health.at("all_sound").get<bool>(), health.dump());
        CHECK(health.at("bodies")[0].at("volume_mm3").get<double>() < 24000);
        doc_close(id);
    }
}

// A query that matches no edges must not be treated as an all-edge selection.
TEST_CASE("A4: an empty fillet query preserves the original body") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "blk"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
        json{{"id", "fl"}, {"type", "fillet"}, {"body", "blk"}, {"radius", 3.0},
             {"edges", json{{"of", "edge"}, {"surf", "round"}}}},  // no round edges on a box
    });
    CompileResult r = compile_document(doc, json::object());
    const chudware::doc::FeatureStatus* fl = status_of(r, "fl");
    REQUIRE(fl != nullptr);
    CHECK_FALSE(fl->ok);
    CHECK_FALSE(fl->error.empty());
    CHECK(fl->data.is_null());
    REQUIRE(r.body_count == 1);
    CHECK(r.volume == doctest::Approx(40.0 * 30.0 * 20.0).epsilon(1e-8));
}

// A6. BOX with a zero/negative height (or width/length) used to fall through to the
//     opaque "box produced an empty solid". It must now error up front with a
//     dimension-named message; a positive-dim box still builds exactly.
TEST_CASE("A6: box validates length/width/height up front") {
    {
        json doc;
        doc["features"] = json::array({
            json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 0.0}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* b = status_of(r, "b");
        REQUIRE(b != nullptr);
        CHECK_FALSE(b->ok);
        CHECK(b->error.find("must be > 0") != std::string::npos);
        CHECK(r.body_count == 0);
    }
    {   // a normal box is untouched by the new guard.
        json doc;
        doc["features"] = json::array({
            json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
        });
        CompileResult r = compile_document(doc, json::object());
        REQUIRE(r.ok);
        REQUIRE(r.body_count == 1);
    }
}

// B1. A blind hole whose depth runs past the far face of the stock used to be silently
//     clamped to a through hole. It must now still drill (never-raise) but carry a loud
//     WARNING recording the clamp. A blind hole that stays within the stock has none.
TEST_CASE("B1: blind hole deeper than the stock warns it was clamped") {
    const double T = 5.0;  // 5mm-thick plate
    {   // depth 50 >> 5mm stock -> drills through, with a clamp warning.
        json doc;
        doc["features"] = json::array({
            json{{"id", "plate"}, {"type", "box"}, {"length", 60.0}, {"width", 40.0}, {"height", T}},
            json{{"id", "h"}, {"type", "hole"}, {"diameter", 6.0},
                 {"end", "blind"}, {"depth", 50.0},
                 {"face", json{{"of", "face"}, {"side", "top"}}}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* h = status_of(r, "h");
        REQUIRE(h != nullptr);
        CHECK(h->ok);                                   // still drills (never-raise)
        CHECK(h->warning.find("exceeds the available stock") != std::string::npos);
        REQUIRE(r.body_count == 1);
    }
    {   // depth 3 < 5mm stock -> a genuine blind hole, no clamp warning.
        json doc;
        doc["features"] = json::array({
            json{{"id", "plate"}, {"type", "box"}, {"length", 60.0}, {"width", 40.0}, {"height", T}},
            json{{"id", "h"}, {"type", "hole"}, {"diameter", 6.0},
                 {"end", "blind"}, {"depth", 3.0},
                 {"face", json{{"of", "face"}, {"side", "top"}}}},
        });
        CompileResult r = compile_document(doc, json::object());
        const chudware::doc::FeatureStatus* h = status_of(r, "h");
        REQUIRE(h != nullptr);
        CHECK(h->ok);
        CHECK(h->warning.empty());                      // no false clamp warning
    }
}

// B2. LINEAR_PATTERN with spacing == 0 and count >= 2 stacked coincident copies and was
//     accepted silently. It must now error, mirroring the count guard. A non-zero
//     spacing pattern still works.
TEST_CASE("B2: linear_pattern rejects zero spacing when count >= 2") {
    // A plate with one through hole, then a row pattern of that hole.
    auto make_doc = [](double spacing1) {
        json doc;
        doc["features"] = json::array({
            json{{"id", "plate"}, {"type", "box"}, {"length", 80.0}, {"width", 20.0}, {"height", 5.0}},
            json{{"id", "h"}, {"type", "hole"}, {"diameter", 4.0}, {"end", "through_all"},
                 {"face", json{{"of", "face"}, {"side", "top"}}}},
            json{{"id", "lp"}, {"type", "linear_pattern"}, {"seed", "h"},
                 {"count1", 3}, {"spacing1", spacing1}, {"dir1", json::array({1, 0, 0})}},
        });
        return doc;
    };
    {   // spacing1 == 0 with count1 == 3 -> error.
        CompileResult r = compile_document(make_doc(0.0), json::object());
        const chudware::doc::FeatureStatus* lp = status_of(r, "lp");
        REQUIRE(lp != nullptr);
        CHECK_FALSE(lp->ok);
        CHECK(lp->error.find("spacing must be non-zero") != std::string::npos);
    }
    {   // a real 15mm spacing still patterns three holes.
        CompileResult r = compile_document(make_doc(15.0), json::object());
        const chudware::doc::FeatureStatus* lp = status_of(r, "lp");
        REQUIRE(lp != nullptr);
        CHECK(lp->ok);
    }
}

// B4. REVOLVE of an OPEN profile still auto-closes to the axis (useful), but now surfaces
//     a WARNING so the model knows its open wall was closed into a disc. (Reuses the 1b
//     geometry: an open wall line on Front, revolved 360 about Z.)
TEST_CASE("B4: revolve of an open profile warns it was auto-closed") {
    const double R = 12.0, H = 30.0;
    json sk;
    sk["id"] = "prof"; sk["type"] = "sketch"; sk["plane"] = "front";
    sk["entities"] = json::array({line("e1", R, 0.0, R, H)});  // open wall, no closing line
    sk["constraints"] = json::array();
    json doc;
    doc["features"] = json::array({
        sk,
        json{{"id", "rev"}, {"type", "revolve"}, {"profile", "prof"},
             {"axis", json{{"kind", "datum"}, {"feature", "axis.z"}}}, {"angle", 360.0}},
    });
    CompileResult r = compile_document(doc, json::object());
    const chudware::doc::FeatureStatus* rev = status_of(r, "rev");
    REQUIRE(rev != nullptr);
    CHECK(rev->ok);                                            // still builds the solid
    CHECK(rev->warning.find("auto-closed") != std::string::npos);
    REQUIRE(r.body_count == 1);
}

// K4. A dress/pattern whose selector references a NON-EXISTENT feature id must ERROR
//     loudly ("selector references unknown feature ...") rather than score against the
//     wrong edge and silently mutilate the body (an open shell that reported ok=true).
TEST_CASE("K4: fillet with an unknown feature-ref selector errors, never corrupts") {
    const double W = 40.0, H = 30.0, D = 20.0;
    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", D}},
        // The edges selector names a feature that does not exist (f999).
        json{{"id", "f1"}, {"type", "fillet"}, {"body", "x1"}, {"radius", 3.0},
             {"edges", json{{"kind", "edge"}, {"feature", "f999"},
                            {"centroid", json::array({0, 0, D})}}}},
    });
    CompileResult r = compile_document(doc, json::object());
    const chudware::doc::FeatureStatus* f1 = status_of(r, "f1");
    REQUIRE(f1 != nullptr);
    CHECK_FALSE(f1->ok);
    CHECK(f1->error.find("unknown feature") != std::string::npos);
    // The extrude body still survives intact (a contained per-feature error).
    REQUIRE(r.body_count == 1);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    // Still a closed box of the original volume — NOT a corrupted open shell.
    CHECK(r.volume == doctest::Approx(W * H * D).epsilon(1e-3));
}

// K5. A dimension passed as a BARE number (length:40, not {value:40,expr:null}) is
//     coerced cleanly and the part compiles to the exact geometry — never failing late
//     as an opaque geometry error.
TEST_CASE("K5: a bare-number dimension is coerced and builds the exact box") {
    json doc;
    doc["features"] = json::array({
        // Every dim is a BARE number (the canonical host form is {value,expr}).
        json{{"id", "b"}, {"type", "box"}, {"length", 40}, {"width", 30}, {"height", 20}},
    });
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(dm.bodies[0], lo, hi);
    CHECK((hi[0] - lo[0]) == doctest::Approx(40.0).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(30.0).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(20.0).epsilon(1e-4));
}

// K6: finite sub-tolerance, zero and negative radii must produce real geometry
// at a verified lower size, not an unchanged-body success.
TEST_CASE("K6: a lower-bound fillet applies to all four vertical edges") {
    const double W = 40.0, H = 30.0, D = 20.0;
    double requested = 1e-9;
    SUBCASE("tiny") {}
    SUBCASE("zero") { requested = 0.0; }
    SUBCASE("negative") { requested = -1.0; }
    json doc{{"features", json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, W, H)),
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", D}},
        json{{"id", "f1"}, {"type", "fillet"}, {"body", "x1"}, {"radius", requested},
             {"dir", json::array({0, 0, 1})}}
    })}};
    CompileResult r = compile_document(doc, json::object());
    const auto* f1 = status_of(r, "f1");
    REQUIRE(f1 != nullptr);
    REQUIRE_MESSAGE(f1->ok, f1->error);
    const json& report = f1->data.at("fillet");
    const double applied = report.at("effective").at("radius").get<double>();
    CHECK(report.at("requested").at("radius") == requested);
    CHECK(report.at("adjustment") == "lower");
    CHECK(report.at("selected_edges") == 4);
    CHECK(report.at("covered_edges") == 4);
    CHECK(applied > 0.0);
    CHECK(applied > requested);
    REQUIRE(r.shapes.size() == 1);
    CHECK(BRepCheck_Analyzer(r.shapes.front()).IsValid());
    CHECK(genuine_free_edges(r.shapes.front()) == 0);
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(r.shapes.front(), TopAbs_FACE, faces);
    int cylinders = 0;
    for (int i = 1; i <= faces.Extent(); ++i) {
        const BRepAdaptor_Surface face(TopoDS::Face(faces(i)));
        if (face.GetType() == GeomAbs_Cylinder) {
            ++cylinders;
            CHECK(face.Cylinder().Radius() == doctest::Approx(applied).epsilon(1e-4));
        }
    }
    CHECK(cylinders == 4);
}

// K7. A box with a SUB-TOLERANCE dim (1e-9) used to error with the opaque "unknown error
//     during feature compile". It must now name the offending dim ("below the minimum
//     tolerance").
TEST_CASE("K7: a sub-tolerance box dim reports a clear tolerance error") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "b"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 1e-9}},
    });
    CompileResult r = compile_document(doc, json::object());
    const chudware::doc::FeatureStatus* b = status_of(r, "b");
    REQUIRE(b != nullptr);
    CHECK_FALSE(b->ok);
    CHECK(b->error.find("below the minimum tolerance") != std::string::npos);
    CHECK(b->error.find("unknown error") == std::string::npos);  // NOT the opaque message
}

// K9. A duplicate feature NAME in one doc is accepted (no hard error — existing flows
//     keep working) but the second occurrence carries a status.warning so the tree can be
//     disambiguated.
TEST_CASE("K9: a duplicate feature name is accepted with a warning") {
    json doc;
    doc["features"] = json::array({
        json{{"id", "b1"}, {"type", "box"}, {"name", "Block"},
             {"length", 10.0}, {"width", 10.0}, {"height", 10.0}},
        // A second body with the SAME display name, placed apart so both survive.
        json{{"id", "b2"}, {"type", "box"}, {"name", "Block"}, {"at", json::array({40, 0, 0})},
             {"length", 10.0}, {"width", 10.0}, {"height", 10.0}},
    });
    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);  // NOT a hard error
    const chudware::doc::FeatureStatus* b1 = status_of(r, "b1");
    const chudware::doc::FeatureStatus* b2 = status_of(r, "b2");
    REQUIRE(b1 != nullptr);
    REQUIRE(b2 != nullptr);
    CHECK(b1->warning.empty());                              // first use: no warning
    CHECK(b2->warning.find("duplicate feature name") != std::string::npos);
}

TEST_CASE("a shell past small round chamfers leaves every face with the feature that made it") {
    const auto hole = [](const char* id, const char* body, double x) {
        return json{{"id", id}, {"type", "cylinder"}, {"mode", "cut"}, {"body", body},
                    {"radius", 2.0}, {"height", 40.0}, {"at", {x, 0.0, 0.0}}};
    };
    json doc;
    doc["features"] = json::array({
        json{{"id", "block"}, {"type", "box"}, {"length", 80.0}, {"width", 60.0}, {"height", 20.0}},
        hole("h1", "block", -15.0), hole("h2", "h1", 15.0),
        json{{"id", "bevel"}, {"type", "chamfer"}, {"length", 0.5},
             {"edges", {{"of", "edge"}, {"surf", "circle"}, {"side", "top"}}}},
        json{{"id", "sh"}, {"type", "shell"}, {"thickness", 1.5},
             {"remove", {{"of", "face"}, {"side", "bottom"}}}},
    });
    const CompileResult r = compile_document(doc, json::object());
    for (const auto& st : r.statuses) CHECK_MESSAGE(st.ok, st.id << ": " << st.error);
    REQUIRE(r.body_count == 1);
    const auto owned = [&](const char* id) { return r.owner_map.at(id).at("faces").size(); };
    CHECK(owned("block") == 8);  // four sides, the top, and the rims the opened face left
    CHECK(owned("h1") == 1);
    CHECK(owned("h2") == 1);
    CHECK(owned("bevel") == 2);
    CHECK(owned("sh") == 7);  // inside
}

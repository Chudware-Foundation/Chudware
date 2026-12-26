#include "document_test_helpers.h"
#include <doctest/doctest.h>
#include "doc/assembly.h"
#include "doc/document.h"
#include "doc/picks.h"
#include "doc/selectors.h"
#include "doc/session.h"
#include "doc/stepplus.h"
#include "geom/dress.h"
#include "doc/native_policy.h"

#include <BRep_Tool.hxx>
#include <BRep_Builder.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakeCone.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepAlgoAPI_BuilderAlgo.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <TopLoc_Location.hxx>
#include <BRepTools.hxx>
#include <TopoDS_Compound.hxx>
#include <BRepBuilderAPI_MakePolygon.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepPrimAPI_MakePrism.hxx>
#include <gp_Vec.hxx>
#include <TopoDS_Shell.hxx>
#include <TopoDS_Solid.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepGProp.hxx>
#include <GProp_GProps.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Face.hxx>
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

// ---------------------------------------------------------------------------
// REGION MODEL AGREEMENT + HONEST ZERO-VOLUME DIAGNOSIS.
// Live run run-42508173312214 ("lexus_f_keychain", 2026-07-29). Its f4 sketch is the
// three OVERLAPPING rectangles below (an "F"). Measured at that commit: the readback
// narrated `Closure: CLOSED (3 material regions)` (it counted closed LOOPS) while the
// extruder resolved hint_index 0 to the whole 264 mm^2 UNION (dvol 528 mm^3 at 2 mm).
// The model believed the readback, asked for regions 1 and 2, and both re-extruded the
// already-consumed union -> zero volume delta -> a message that ASSERTED a single
// cause ("primitives are centred on the origin ... not plane.top"). None of that
// applied; the model then burned three calls editing a plane that was never wrong.
namespace {

// The three rectangles of that run's f4, as sketch_add_entity ops on sketch "$0".
// r1 = 6x18 = 108, r2 = 22x6 = 132, r3 = 16x6 = 96 mm^2. Pairwise overlaps
// r1&r2 = 36, r1&r3 = 36, r2&r3 = 0  ->  UNION = 264 mm^2. All three share the
// x=10 edge, so they are ONE connected material region.
constexpr double kFUnionAreaMm2 = 264.0;

json f_profile_rect_ops() {
    auto rect = [](double x1, double y1, double x2, double y2) {
        return json{{"op", "sketch_add_entity"}, {"sketch", "$0"},
                    {"entity", json{{"type", "rectangle"},
                                    {"corner1", json::array({x1, y1})},
                                    {"corner2", json::array({x2, y2})}}}};
    };
    return json::array({rect(10, -6, 16, 12), rect(10, 6, 32, 12), rect(10, -1, 26, 5)});
}

// new part -> sketch on plane.top carrying the F profile -> extrude it with `profile`.
// Returns the doc_apply_ops response (the extrude is the LAST feature_status row).
json build_f_profile_doc(const char* name, const json& profile, double depth) {
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_new;
    const std::string id = doc_new("part", name).at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature",
            json{{"type", "sketch"}, {"name", "FSketch"},
                 {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.top"}}}}}},
    });
    for (const json& r : f_profile_rect_ops()) ops.push_back(r);
    ops.push_back(json{{"op", "add_feature"}, {"feature",
        json{{"type", "extrude"}, {"name", "FBoss"},
             {"params", {{"mode", "boss"}, {"end", "blind"},
                         {"depth", json{{"value", depth}, {"expr", nullptr}}}}},
             {"refs", {{"profile", profile}}}}}});
    json resp = doc_apply_ops(id, -1, ops, false);
    resp["_doc_id"] = id;
    return resp;
}

json region_selector(int hint) {
    return json::array({json{{"kind", "region"}, {"sketch", "$0"}, {"hint_index", hint}}});
}

}  // namespace

// (1) The two region models must AGREE: whatever count the readback narrates,
// hint_index 0..N-1 must each resolve. Three overlapping loops = ONE material region,
// and hint_index 0 is that region = the full union the extruder already builds.
TEST_CASE("region model: 3 overlapping loops are ONE material region (readback == hint_index)") {
    using chudware::doc::doc_sketch_health;
    const double depth = 2.0;
    json resp = build_f_profile_doc("FRegionAgree", region_selector(0), depth);
    for (const auto& fst : resp.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(fst.value("ok", false), "feature " << fst.value("id", std::string())
                        << " failed: " << status_err(fst));

    // The readback side: the number the agent reads as "CLOSED (N material regions)".
    const std::string sketch_fid = resp.at("id_map").at("$0").get<std::string>();
    json health = doc_sketch_health(resp.at("_doc_id").get<std::string>(), sketch_fid);
    REQUIRE(health.at("closure").contains("material_regions"));
    const int narrated = health["closure"]["material_regions"].get<int>();
    MESSAGE("narrated material regions = " << narrated);
    CHECK(narrated == 1);  // was 3 (one per closed LOOP) at run-42508173312214

    // The extruder side: hint_index 0 is the whole unioned profile, not one rectangle
    // and not the 336 mm^2 naive sum of the three.
    const double vol = resp.value("volume", 0.0);
    MESSAGE("hint_index 0 volume = " << vol << " (union expects "
            << kFUnionAreaMm2 * depth << ")");
    CHECK(vol == doctest::Approx(kFUnionAreaMm2 * depth).epsilon(0.005));

    // Every index the readback advertises must resolve. N == 1 -> exactly index 0.
    for (int k = 0; k < narrated; ++k) {
        json r = build_f_profile_doc("FRegionIdx", region_selector(k), depth);
        const json& rows = r.at("rebuild").at("feature_status");
        CHECK_MESSAGE(rows.back().value("ok", false),
                      "hint_index " << k << " was advertised but does not resolve: "
                      << status_err(rows.back()));
    }
}

// (2) An out-of-range hint_index gets its OWN error naming the sketch, the index asked
// for and the count available — it must NEVER degrade into the zero-volume message
// (which is what sent run-42508173312214's model chasing a phantom plane bug).
TEST_CASE("region model: an out-of-range hint_index names the sketch, index and count") {
    for (int bad : {1, 2, 99}) {
        json resp = build_f_profile_doc("FRegionOOR", region_selector(bad), 2.0);
        const json& rows = resp.at("rebuild").at("feature_status");
        const std::string err = status_err(rows.back());
        REQUIRE_MESSAGE(!rows.back().value("ok", true),
                        "hint_index " << bad << " must be rejected, not silently unioned");
        MESSAGE("hint_index " << bad << " -> " << err);
        CHECK(err.find("hint_index " + std::to_string(bad)) != std::string::npos);
        CHECK(err.find("does not exist") != std::string::npos);
        CHECK(err.find("1 connected material region") != std::string::npos);
        // Decisively NOT the zero-volume story.
        CHECK(err.find("added no material") == std::string::npos);
        CHECK(err.find("plane.top") == std::string::npos);
    }
}

// (3) The zero-volume boss message must report the OBSERVATION and list the causes,
// never assert the centred-primitive/plane.top one as fact — and when an earlier
// feature already extruded the same sketch it must NAME that feature.
TEST_CASE("zero-volume boss: reports what was observed, not one asserted cause") {
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_new;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    auto sketch_op = [](const char* nm) {
        return json{{"op", "add_feature"}, {"feature",
            json{{"type", "sketch"}, {"name", nm},
                 {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
                 {"refs", {{"plane", "plane.top"}}}}}};
    };
    auto rect_op = [](const char* sk, double x1, double y1, double x2, double y2) {
        return json{{"op", "sketch_add_entity"}, {"sketch", sk},
                    {"entity", json{{"type", "rectangle"},
                                    {"corner1", json::array({x1, y1})},
                                    {"corner2", json::array({x2, y2})}}}};
    };
    auto boss_op = [&](const char* nm, const char* sk, double d) {
        return json{{"op", "add_feature"}, {"feature",
            json{{"type", "extrude"}, {"name", nm},
                 {"params", {{"mode", "boss"}, {"end", "blind"}, {"depth", dimv(d)}}},
                 {"refs", {{"profile", json::array({json{{"kind", "region"},
                                                         {"sketch", sk}}})}}}}}};
    };

    SUBCASE("no earlier consumer: observation + a LIST of causes, plane.top kept as one") {
        // Body z 0..10 from a 40x40 base; then a small boss on plane.top (z=0, the
        // body's BOTTOM face) extruded upward -> entirely inside the body.
        const std::string id = doc_new("part", "BuriedBoss").at("doc_id").get<std::string>();
        json ops = json::array({sketch_op("Base"), rect_op("$0", 0, 0, 40, 40),
                                boss_op("Body", "$0", 10.0), sketch_op("Inner")});
        ops.push_back(rect_op("$3", 10, 10, 20, 20));
        ops.push_back(boss_op("Buried", "$3", 3.0));
        json resp = doc_apply_ops(id, -1, ops, false);
        const json& rows = resp.at("rebuild").at("feature_status");
        const std::string err = status_err(rows.back());
        REQUIRE_MESSAGE(!rows.back().value("ok", true), "a buried boss must fail loudly");
        MESSAGE("buried boss -> " << err);
        // The OBSERVATION, stated as such.
        CHECK(err.find("lies entirely within the existing body") != std::string::npos);
        // The causes are OFFERED, not asserted...
        CHECK(err.find("Plausible causes") != std::string::npos);
        // ...and the mid-plane/centred-primitive hint is still among them, because it
        // IS the right diagnosis for the case this guard was originally written for.
        CHECK(err.find("plane.top") != std::string::npos);
        CHECK(err.find("centred on the origin") != std::string::npos);
        // The old text asserted the cause with no alternatives — it must be gone.
        CHECK(err.find("(it is buried inside the body —") == std::string::npos);
    }

    SUBCASE("earlier consumer: names the feature that already extruded the sketch") {
        // The run-42508173312214 shape: the SAME sketch extruded twice. The second boss
        // can add nothing, and the id of the first is the decisive fact.
        const std::string id = doc_new("part", "DoubleBoss").at("doc_id").get<std::string>();
        json ops = json::array({sketch_op("Base"), rect_op("$0", 0, 0, 40, 40),
                                boss_op("First", "$0", 10.0), boss_op("Second", "$0", 10.0)});
        json resp = doc_apply_ops(id, -1, ops, false);
        const json& rows = resp.at("rebuild").at("feature_status");
        const std::string err = status_err(rows.back());
        REQUIRE_MESSAGE(!rows.back().value("ok", true), "re-extruding a consumed region fails");
        MESSAGE("re-extruded profile -> " << err);
        CHECK(err.find("ALREADY extruded by") != std::string::npos);
        CHECK(err.find("\"First\"") != std::string::npos);  // names the earlier feature
        // The decisive fact REPLACES the speculative list — no plane story here.
        CHECK(err.find("plane.top") == std::string::npos);
    }
}

// ===========================================================================
// `heal` — the RECORDED ShapeFix repair (core/doc/document_repair.cpp).
//
// The live defect: an imported STEP frame spine failed check_geometry_health with
// bad_orientation_of_subshape, and because no repair op existed the agent tried
// booleans, BREP round-trips and STL sewing in turn. Reproduced exactly here by
// reversing ONE face inside a box's shell — the same BRepCheck verdict, on geometry
// whose volume is known to the last decimal.
//
// The corruption is measurable in two independent ways, and the test pins both: the
// reversal makes BRepCheck report the shape INVALID, and it makes OCCT's volume
// integral read 16000 mm^3 instead of the true 24000 — i.e. any mass/CG/inertia
// number quoted off the broken body is 33% wrong. A real repair must clear the
// BRepCheck verdict AND restore the exact analytic volume; a "repair" that rebuilt,
// sewed or dropped geometry would miss 24000.
TEST_CASE("heal: ShapeFix repairs a reversed-face solid and records the evidence") {
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_new;
    namespace fs = std::filesystem;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    const double LX = 20.0, LY = 30.0, LZ = 40.0;
    const double NOMINAL = LX * LY * LZ;  // 24000 mm^3
    auto volume_of = [](const TopoDS_Shape& s) {
        GProp_GProps p;
        BRepGProp::VolumeProperties(s, p);
        return p.Mass();
    };

    // A fresh box with face #k of its shell stored REVERSED. Fresh every call: the
    // builder edits the shared TShape, so reusing one box would stack corruptions.
    auto broken_box = [&](int k) -> TopoDS_Shape {
        TopoDS_Shape box = BRepPrimAPI_MakeBox(LX, LY, LZ).Shape();
        TopExp_Explorer sh(box, TopAbs_SHELL);
        REQUIRE(sh.More());
        TopoDS_Shell shell = TopoDS::Shell(sh.Current());
        // A shell owned by a solid is FROZEN; TopoDS_Builder raises TopoDS_FrozenShape
        // on Add/Remove until the free flag is set.
        shell.Free(Standard_True);
        int i = 0;
        for (TopExp_Explorer fe(shell, TopAbs_FACE); fe.More(); fe.Next(), ++i) {
            if (i != k) continue;
            const TopoDS_Face face = TopoDS::Face(fe.Current());
            BRep_Builder bb;
            bb.Remove(shell, face);
            bb.Add(shell, face.Reversed());
            return box;
        }
        return TopoDS_Shape();
    };

    // Reverse the first face. Every face of the box behaves identically (verified: each
    // reversal costs exactly V/3 of the integral), so there is no special one to hunt for
    // — but the reversal MUST actually break the shape, or the test would prove nothing.
    const TopoDS_Shape broken = broken_box(0);
    REQUIRE(!broken.IsNull());
    REQUIRE_MESSAGE(!BRepCheck_Analyzer(broken).IsValid(),
                    "reversing a face must make the solid BRep-invalid");
    const double BROKEN_VOL = volume_of(broken);
    REQUIRE_MESSAGE(std::abs(BROKEN_VOL - NOMINAL) > 1.0,
                    "the reversed face must also corrupt the measured volume, got "
                        << BROKEN_VOL);

    const fs::path brep_path =
        fs::temp_directory_path() / "chudware_heal_reversed_face.brep";
    REQUIRE(BRepTools::Write(broken, brep_path.string().c_str()));

    // --- the defect really survives the import, and heal clears it -------------
    {
        const std::string id = doc_new("part", "HealReversedFace").at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "import"}, {"name", "Spine"},
                     {"params", {{"source_path", brep_path.string()}, {"format", "brep"}}}}}},
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "heal"}, {"name", "Heal"}, {"params", json::object()}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        const json& rows = resp.at("rebuild").at("feature_status");
        REQUIRE(rows.size() == 2);
        REQUIRE_MESSAGE(rows[0].value("ok", false),
                        "the broken .brep must import: " << status_err(rows[0]));
        REQUIRE_MESSAGE(rows[1].value("ok", false),
                        "heal must succeed: " << status_err(rows[1]));

        const json data = rows[1].at("data");
        REQUIRE_MESSAGE(data.is_object(), "heal must record its result: " << rows[1].dump());
        MESSAGE("heal record -> " << data.dump());

        // The defect arrived intact (nothing upstream quietly fixed it) and it is the
        // orientation defect the live run hit, named, not a bare "invalid".
        CHECK_FALSE(data.at("before").at("valid").get<bool>());
        const json& before_issues = data.at("before").at("issues");
        REQUIRE(before_issues.is_array());
        CHECK(before_issues.size() >= 1);
        bool named_orientation = false;
        for (const json& s : before_issues)
            if (s.get<std::string>().find("orientation") != std::string::npos)
                named_orientation = true;
        CHECK_MESSAGE(named_orientation,
                      "before.issues must name the orientation defect: "
                          << before_issues.dump());

        // The repair itself.
        CHECK(data.at("after").at("valid").get<bool>());
        CHECK(data.at("after").at("issues").empty());
        CHECK(data.at("fixed").get<bool>());
        // The recorded volumes ARE the evidence: the broken body measured wrong, and the
        // healed one is the exact analytic box (1e-6, not a loose epsilon — a repair that
        // rebuilt/sewed/dropped geometry would not land on 24000).
        CHECK(std::abs(data.at("volume_before").get<double>() - BROKEN_VOL) < 1e-6);
        CHECK(std::abs(data.at("volume_after").get<double>() - NOMINAL) < 1e-6);

        // The healed body REPLACED the input: one surviving body, still one solid.
        json bbox = chudware::doc::doc_bbox(id);
        CHECK(bbox.at("max")[0].get<double>() == doctest::Approx(LX));
        CHECK(bbox.at("max")[2].get<double>() == doctest::Approx(LZ));
    }

    // --- control: heal on an ALREADY-VALID body claims no fix and changes nothing --
    // Without this, a verdict hard-coded to "fixed" would pass the case above.
    {
        const std::string id = doc_new("part", "HealHealthyBox").at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "box"}, {"name", "Blk"},
                     {"params", {{"length", dimv(LX)}, {"width", dimv(LY)},
                                 {"height", dimv(LZ)}}}}}},
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "heal"}, {"name", "Heal"}, {"params", json::object()}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        const json& rows = resp.at("rebuild").at("feature_status");
        REQUIRE(rows.size() == 2);
        REQUIRE_MESSAGE(rows[1].value("ok", false),
                        "heal on a sound body must succeed: " << status_err(rows[1]));
        const json data = rows[1].at("data");
        REQUIRE(data.is_object());
        CHECK(data.at("before").at("valid").get<bool>());
        CHECK(data.at("after").at("valid").get<bool>());
        CHECK_FALSE(data.at("fixed").get<bool>());  // nothing was wrong: nothing was "fixed"
        CHECK(data.at("volume_after").get<double>() == doctest::Approx(NOMINAL));
    }

    std::error_code ec;
    fs::remove(brep_path, ec);
}

// ===========================================================================
// `heal` escalation ladder — the part ShapeFix cannot do (core/doc/document_repair.cpp).
//
// ShapeFix cleared the single-reversed-face box above, and on the live body it did
// NOTHING: the CD-100 Stage 5 frame spine imported with 144 of its 344 edges traversed
// the SAME way by both adjacent faces, and a five-point tolerance ladder (1e-7 … 0.1 mm)
// either changed nothing or, at 0.1 mm, invented three new defect kinds. So the op takes
// EXPLICIT escalations (`sew_tolerance_mm`, `fix_orientation`, `rebuild_solid`,
// `unify_faces`), records exactly which ones ran, and REFUSES when the result costs
// material. This case pins those three properties on geometry whose volume and area are
// known analytically, plus the refusal — the guard is the only reason a caller can trust
// a repair it cannot see.
TEST_CASE("heal: the escalation options are explicit, recorded, and refuse a lossy repair") {
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_new;
    namespace fs = std::filesystem;

    const double LX = 20.0, LY = 30.0, LZ = 40.0;
    const double NOMINAL = LX * LY * LZ;                                    // 24000 mm^3
    const double AREA = 2.0 * (LX * LY + LX * LZ + LY * LZ);                // 5200 mm^2

    // A box with EVERY OTHER face of its shell stored reversed: three of the six faces
    // disagree with their neighbours, so half of the box's 12 edges are traversed the
    // same way by both adjacent faces — the live spine's defect, at a scale where the
    // right answer is a known constant.
    auto broken_box = [&]() -> TopoDS_Shape {
        TopoDS_Shape box = BRepPrimAPI_MakeBox(LX, LY, LZ).Shape();
        TopExp_Explorer sh(box, TopAbs_SHELL);
        REQUIRE(sh.More());
        TopoDS_Shell shell = TopoDS::Shell(sh.Current());
        shell.Free(Standard_True);  // a solid-owned shell is frozen against Add/Remove
        std::vector<TopoDS_Shape> flip;
        int i = 0;
        for (TopExp_Explorer fe(shell, TopAbs_FACE); fe.More(); fe.Next(), ++i)
            if (i % 2 == 0) flip.push_back(fe.Current());
        BRep_Builder bb;
        for (const TopoDS_Shape& f : flip) {
            bb.Remove(shell, f);
            bb.Add(shell, f.Reversed());
        }
        return box;
    };

    const TopoDS_Shape broken = broken_box();
    REQUIRE_MESSAGE(!BRepCheck_Analyzer(broken).IsValid(),
                    "three reversed faces must make the solid BRep-invalid");
    // Three mutually-adjacent reversed faces: their three shared edges agree again, the
    // six edges they share with an unreversed neighbour do not.
    const int BAD_EDGES = 6;
    {
        GProp_GProps p;
        BRepGProp::VolumeProperties(broken, p);
        REQUIRE_MESSAGE(std::abs(p.Mass() - NOMINAL) > 1.0,
                        "the reversals must corrupt the volume READING, got " << p.Mass());
    }
    const fs::path broken_path =
        fs::temp_directory_path() / "chudware_heal_ladder_broken.brep";
    REQUIRE(BRepTools::Write(broken, broken_path.string().c_str()));

    auto import_op = [](const fs::path& p) {
        return json{{"op", "add_feature"},
                    {"feature", json{{"type", "import"},
                                     {"name", "Spine"},
                                     {"params", {{"source_path", p.string()},
                                                 {"format", "brep"}}}}}};
    };
    auto heal_op = [](const json& params) {
        return json{{"op", "add_feature"},
                    {"feature", json{{"type", "heal"}, {"name", "Heal"},
                                     {"params", params}}}};
    };

    // --- fix_orientation: topology only, so not one surface may move ----------------
    {
        const std::string id =
            doc_new("part", "HealOrient").at("doc_id").get<std::string>();
        json resp = doc_apply_ops(id, -1, json::array({
            import_op(broken_path),
            heal_op(json{{"fix_orientation", true}, {"sew_tolerance_mm", 0.01}})}), false);
        const json& rows = resp.at("rebuild").at("feature_status");
        REQUIRE(rows.size() == 2);
        REQUIRE_MESSAGE(rows[1].value("ok", false),
                        "fix_orientation heal must succeed: " << status_err(rows[1]));
        const json data = rows[1].at("data");
        MESSAGE("fix_orientation record -> " << data.dump());

        // The defect arrived and left.
        CHECK(data.at("before").at("bad_edges").get<int>() == BAD_EDGES);
        CHECK(data.at("after").at("bad_edges").get<int>() == 0);
        CHECK(data.at("after").at("valid").get<bool>());
        CHECK(data.at("fixed").get<bool>());

        // Every option the caller passed, and every one it did not, is on the record —
        // a repair nobody can see is only auditable if the recipe is written down.
        CHECK(data.at("fix_orientation").get<bool>());
        CHECK(data.at("sew_tolerance_mm").get<double>() == doctest::Approx(0.01));
        CHECK_FALSE(data.at("rebuild_solid").get<bool>());
        CHECK_FALSE(data.at("unify_faces").get<bool>());
        CHECK_FALSE(data.at("fix_small_edges").get<bool>());
        CHECK(data.at("max_volume_change_pct").get<double>() == doctest::Approx(0.5));
        REQUIRE_MESSAGE(data.contains("orientation"),
                        "fix_orientation must report its flood fill: " << data.dump());
        CHECK(data.at("orientation").at("conflicts").get<int>() == 0);

        // A flag-only repair rebuilds no geometry: the analytic area survives EXACTLY,
        // and the healed reading is the true 24000 the broken integral missed.
        CHECK(std::abs(data.at("after").at("area_mm2").get<double>() - AREA) < 1e-9);
        CHECK(std::abs(data.at("volume_after").get<double>() - NOMINAL) < 1e-6);
        // The budget is judged on orientation-normalized volume, so the broken input's
        // wrong-signed reading cannot masquerade as drift (nor hide any).
        CHECK_FALSE(data.at("volume_reading_trustworthy_before").get<bool>());
        CHECK(std::abs(data.at("material_volume_before").get<double>() - NOMINAL) < 1e-6);
        CHECK(std::abs(data.at("material_change_pct").get<double>()) < 1e-9);
    }

    // --- rebuild_solid + fuzzy + unify_faces: geometry re-derived, part unchanged ----
    {
        const std::string id =
            doc_new("part", "HealRebuild").at("doc_id").get<std::string>();
        json resp = doc_apply_ops(id, -1, json::array({
            import_op(broken_path),
            heal_op(json{{"rebuild_solid", true}, {"rebuild_fuzzy_mm", 0.01},
                         {"unify_faces", true}})}), false);
        const json& rows = resp.at("rebuild").at("feature_status");
        REQUIRE(rows.size() == 2);
        REQUIRE_MESSAGE(rows[1].value("ok", false),
                        "rebuild_solid heal must succeed: " << status_err(rows[1]));
        const json data = rows[1].at("data");
        MESSAGE("rebuild_solid record -> " << data.dump());
        CHECK(data.at("after").at("valid").get<bool>());
        CHECK(std::abs(data.at("volume_after").get<double>() - NOMINAL) < 1e-6);
        // One enclosed cell, nothing thrown away — and unify_faces put the box back to
        // six faces instead of the split set an intersection leaves behind.
        REQUIRE(data.contains("rebuild"));
        CHECK(data.at("rebuild").at("lumps").get<int>() == 1);
        CHECK(data.at("rebuild").at("discarded_volume_mm3").get<double>() ==
              doctest::Approx(0.0));
        CHECK(data.at("after").at("faces").get<int>() == 6);
        CHECK(data.at("rebuild_fuzzy_mm").get<double>() == doctest::Approx(0.01));
        // The narrowest face of the result, reported because a rebuild can hand back a
        // VALID solid carrying a strip no mesher can resolve (body 47's came out 0.011 mm
        // wide and polymesh refused the fill at every element size). On the box it is the
        // 20x30 face's mean width, 2*600/100 = 12 mm exactly — the metric measures real
        // width, not a face count.
        CHECK(data.at("rebuild").at("narrowest_face_mm").get<double>() ==
              doctest::Approx(12.0).epsilon(1e-9));
    }

    // --- the refusal: a repair that would cost material fails and changes nothing ---
    // ONE solid whose two shells enclose DISJOINT regions — exactly what a rebuild
    // silently reduces to its biggest lump. 1000 mm^3 of the 25000 is 4%, eight times the
    // 0.5% budget, so the feature must FAIL and leave the imported body as it was.
    {
        BRep_Builder bb;
        TopoDS_Solid two;
        bb.MakeSolid(two);
        for (const TopoDS_Shape& box :
             {BRepPrimAPI_MakeBox(LX, LY, LZ).Shape(),
              BRepPrimAPI_MakeBox(gp_Pnt(100.0, 0.0, 0.0), 10.0, 10.0, 10.0).Shape()}) {
            TopExp_Explorer se(box, TopAbs_SHELL);
            REQUIRE(se.More());
            bb.Add(two, se.Current());
        }
        const fs::path two_path =
            fs::temp_directory_path() / "chudware_heal_two_lumps.brep";
        REQUIRE(BRepTools::Write(two, two_path.string().c_str()));

        const std::string id =
            doc_new("part", "HealRefuse").at("doc_id").get<std::string>();
        json imported = doc_apply_ops(id, -1, json::array({import_op(two_path)}), false);
        REQUIRE(imported.at("rebuild").at("feature_status")[0].value("ok", false));
        const json bbox_before = chudware::doc::doc_bbox(id);

        json resp = doc_apply_ops(id, -1,
                                  json::array({heal_op(json{{"rebuild_solid", true}})}), false);
        const json& rows = resp.at("rebuild").at("feature_status");
        const json row = rows.back();
        REQUIRE_FALSE_MESSAGE(row.value("ok", false),
                              "heal must REFUSE to reduce the part to its biggest lump: "
                                  << row.dump());
        const std::string err = row.value("error", std::string());
        CHECK_MESSAGE(err.find("REFUSED") != std::string::npos,
                      "the refusal must say so: " << err);
        CHECK_MESSAGE(err.find("budget") != std::string::npos,
                      "the refusal must quote the budget it broke: " << err);
        // …and the numbers the verdict was made on survive the failure, so the caller can
        // judge it without re-running anything.
        REQUIRE(row.at("data").is_object());
        CHECK(row.at("data").at("rebuild").at("lumps").get<int>() == 2);
        CHECK(row.at("data").at("rebuild").at("discarded_volume_mm3").get<double>() ==
              doctest::Approx(1000.0));

        // The body was left UNTOUCHED: the far lump is still in the document's envelope.
        const json bbox_after = chudware::doc::doc_bbox(id);
        CHECK(bbox_after.at("max")[0].get<double>() ==
              doctest::Approx(bbox_before.at("max")[0].get<double>()));
        CHECK(bbox_after.at("max")[0].get<double>() >= 109.0);

        std::error_code ec2;
        fs::remove(two_path, ec2);
    }

    std::error_code ec;
    fs::remove(broken_path, ec);
}

// ===========================================================================
// eval_solid_health `self_intersection` — the census field that used to be a
// hard-coded {checked:false, "this engine has no such test"} disclaimer and is now a real
// BOPAlgo_CheckerSI run (core/doc/session_evaluate.cpp::doc_eval_solid_health).
//
// Two things have to be true at once and neither is provable from the other:
//   * a clean solid must come back checked:true / self_intersecting:false — a check that
//     silently declines, or that flags every body, is useless;
//   * a solid whose own skin passes through itself must come back self_intersecting:true,
//     even though its TOPOLOGY census is spotless: closed, manifold, zero free edges,
//     positive volume. That gap is the entire reason the field exists — a watertight
//     verdict is topological and cannot see a self-piercing skin.
//
// The fixture is a PRISM OVER AN ASYMMETRIC FIGURE-EIGHT PROFILE: the bowtie wire
// (0,0)-(40,20)-(40,0)-(0,5) crosses itself at (8,4), so two of the four side faces of the
// prism cross. Asymmetric on purpose: the symmetric bowtie's two lobes have equal and
// opposite signed area, so its volume integrates to exactly 0 and the body would be
// unsound for that reason alone. These lobes are 320 and 20 mm^2, giving +3000 mm^3.
//
// It is built with OCCT directly and imported as a .brep because no feature op will emit
// one: extrude REJECTS a self-intersecting profile ("extrude produced a zero-volume solid
// — the profile is self-intersecting"), sweep rejects a self-intersecting sweep, draft
// refuses, and surf_thicken fails on a folded wall. The nearest public-API construction —
// two crossing surf_planar panels knit into one body — is a SURFACE body; that case is
// covered by services/mcp/test_geom_health.py.
//
// `sound` is asserted false here as a contract guard, NOT as an isolation of the new term:
// every self-intersecting solid OCCT will build is also BRepCheck-invalid (the crossing
// wire makes the cap face invalid), and probing revolve-across-axis, a tight pipe-shell
// elbow and an over-offset thick solid produced no valid counter-example. So the term
// cannot be isolated by any constructible fixture; what the assertion pins is that such a
// body never reads as sound.
TEST_CASE("eval_solid_health: self-intersection is really computed, and it costs soundness") {
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_eval_solid_health;
    using chudware::doc::doc_new;
    namespace fs = std::filesystem;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    // --- control: a plain box is CHECKED and clean ------------------------------
    {
        const std::string id =
            doc_new("part", "SelfIntersectCleanBox").at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "box"}, {"name", "Blk"},
                     {"params", {{"length", dimv(20.0)}, {"width", dimv(30.0)},
                                 {"height", dimv(40.0)}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        REQUIRE_MESSAGE(resp.at("rebuild").at("feature_status")[0].value("ok", false),
                        "the control box must build: "
                            << status_err(resp.at("rebuild").at("feature_status")[0]));
        const json health = doc_eval_solid_health(id, 0);
        const json& si = health.at("bodies")[0].at("self_intersection");
        MESSAGE("clean box self_intersection -> " << si.dump());
        REQUIRE_MESSAGE(si.at("checked").get<bool>(),
                        "the check must RUN on a plain box: " << si.dump());
        CHECK_FALSE(si.at("self_intersecting").get<bool>());
        CHECK(si.at("interference_count").get<int>() == 0);
        CHECK(si.at("kinds").empty());
        CHECK(si.at("elapsed_ms").get<double>() >= 0.0);
        CHECK(health.at("bodies")[0].at("sound").get<bool>());
        CHECK(health.at("all_sound").get<bool>());
        CHECK(si.at("reused_solids") == 0);
        // The finished check serves the next call, but not a solid that has changed.
        const auto reused = [&] {
            return doc_eval_solid_health(id, 0)["bodies"][0]["self_intersection"]["reused_solids"];
        };
        CHECK(reused() == 1);
        doc_apply_ops(id, -1, json::array({
            json{{"op", "edit_feature"}, {"id", "f1"},
                 {"params", {{"length", dimv(25.0)}}}},
        }), false);
        CHECK(reused() == 0);
    }

    // --- the figure-eight prism: two side faces cross ---------------------------
    BRepBuilderAPI_MakePolygon bowtie;
    bowtie.Add(gp_Pnt(0.0, 0.0, 0.0));
    bowtie.Add(gp_Pnt(40.0, 20.0, 0.0));
    bowtie.Add(gp_Pnt(40.0, 0.0, 0.0));
    bowtie.Add(gp_Pnt(0.0, 5.0, 0.0));
    bowtie.Close();
    REQUIRE(bowtie.IsDone());
    const TopoDS_Face cap = BRepBuilderAPI_MakeFace(bowtie.Wire()).Face();
    REQUIRE(!cap.IsNull());
    const TopoDS_Shape folded = BRepPrimAPI_MakePrism(cap, gp_Vec(0.0, 0.0, 10.0)).Shape();
    REQUIRE(!folded.IsNull());
    {
        TopTools_IndexedMapOfShape somap;
        TopExp::MapShapes(folded, TopAbs_SOLID, somap);
        REQUIRE_MESSAGE(somap.Extent() == 1,
                        "the fixture must be a SOLID, or the census below means nothing");
        GProp_GProps vp;
        BRepGProp::VolumeProperties(folded, vp);
        REQUIRE_MESSAGE(vp.Mass() > 1.0,
                        "the lobes must NOT cancel — signed volume was " << vp.Mass());
    }

    const fs::path brep_path =
        fs::temp_directory_path() / "chudware_self_intersecting_prism.brep";
    REQUIRE(BRepTools::Write(folded, brep_path.string().c_str()));

    {
        const std::string id =
            doc_new("part", "SelfIntersectPrism").at("doc_id").get<std::string>();
        json ops = json::array({
            json{{"op", "add_feature"}, {"feature",
                json{{"type", "import"}, {"name", "Folded"},
                     {"params", {{"source_path", brep_path.string()},
                                 {"format", "brep"}}}}}},
        });
        json resp = doc_apply_ops(id, -1, ops, false);
        const json& rows = resp.at("rebuild").at("feature_status");
        REQUIRE_MESSAGE(rows[0].value("ok", false),
                        "the folded .brep must import: " << status_err(rows[0]));

        const json health = doc_eval_solid_health(id, 0);
        const json& body = health.at("bodies")[0];
        const json& si = body.at("self_intersection");
        MESSAGE("folded prism self_intersection -> " << si.dump());
        REQUIRE_MESSAGE(si.at("checked").get<bool>(),
                        "the check must RUN on the folded prism: " << si.dump());
        CHECK(si.at("self_intersecting").get<bool>());
        CHECK(si.at("interference_count").get<int>() >= 1);
        CHECK_FALSE(si.at("kinds").empty());
        // The topology census is spotless and the volume is positive: nothing in the
        // watertight verdict could have caught this. Only the geometric check does.
        CHECK(body.at("free_edges").at("count").get<int>() == 0);
        CHECK(body.at("non_manifold_edges").at("count").get<int>() == 0);
        CHECK(body.at("volume_positive").get<bool>());
        CHECK(body.at("watertight").get<bool>());
        CHECK_FALSE(body.at("sound").get<bool>());
        CHECK_FALSE(health.at("all_sound").get<bool>());

        const json again = doc_eval_solid_health(id, 0);
        const json& kept = again.at("bodies")[0].at("self_intersection");
        CHECK(kept.at("reused_solids") == 1);
        CHECK(kept.at("interference_count") == si.at("interference_count"));
        CHECK(kept.at("kinds") == si.at("kinds"));
        CHECK_FALSE(again.at("all_sound").get<bool>());
    }

    std::error_code ec;
    fs::remove(brep_path, ec);
}

TEST_CASE("eval_solid_health: every placed copy reports what checking it alone reports") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    BRepBuilderAPI_MakePolygon bowtie;
    bowtie.Add(gp_Pnt(0.0, 0.0, 0.0));
    bowtie.Add(gp_Pnt(40.0, 20.0, 0.0));
    bowtie.Add(gp_Pnt(40.0, 0.0, 0.0));
    bowtie.Add(gp_Pnt(0.0, 5.0, 0.0));
    bowtie.Close();
    const fs::path folder = fs::temp_directory_path() / "chudware_health_copies";
    fs::create_directories(folder);
    const std::string sound = (folder / "sound.brep").string();
    const std::string folded = (folder / "folded.brep").string();
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(4.0, 5.0, 6.0).Shape(), sound.c_str()));
    REQUIRE(BRepTools::Write(
        BRepPrimAPI_MakePrism(BRepBuilderAPI_MakeFace(bowtie.Wire()).Face(),
                              gp_Vec(0.0, 0.0, 10.0)).Shape(), folded.c_str()));

    const std::string id = doc_new("assembly", "HealthCopies").at("doc_id");
    json ops = json::array();
    for (int i = 0; i < 6; ++i)
        ops.push_back({{"op", "asm_insert_component"}, {"fixed", true},
                       {"source", {{"path", i % 2 ? folded : sound}}},
                       {"transform", {1, 0, 0, 60.0 * i, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}});
    doc_apply_ops(id, -1, ops, false);

    const json health = doc_eval_solid_health(id, 0);
    REQUIRE(health.at("bodies").size() == 6);
    CHECK_FALSE(health.at("all_sound").get<bool>());
    const auto report = [](json body) {
        body.at("self_intersection").erase("elapsed_ms");
        body.at("self_intersection").erase("reused_solids");
        return body;
    };
    for (int i = 0; i < 6; ++i) {
        CAPTURE(i);
        const json& body = health.at("bodies")[i];
        CHECK(body.at("sound") == (i % 2 == 0));
        CHECK(report(body) ==
              report(doc_eval_solid_health(id, body.at("body_id")).at("bodies")[0]));
        if (i > 1) CHECK(body.at("self_intersection").at("reused_solids") == 1);
    }
    REQUIRE(doc_close(id));
    std::error_code ec;
    fs::remove_all(folder, ec);
}

namespace {

json mate_surface_selector(const TopoDS_Shape& shape, const std::string& surface,
                           bool inner = false) {
    const auto faces = chudware::doc::describe_faces(shape);
    int i = 0;
    json selector;
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next(), ++i) {
        if (faces[i].surf != surface) continue;
        if (inner && ex.Current().Orientation() != TopAbs_REVERSED) continue;
        REQUIRE_MESSAGE(selector.is_null(), "mate fixture must identify one analytic face");
        selector = chudware::doc::make_selector(faces[i]);
    }
    REQUIRE_FALSE(selector.is_null());
    return selector;
}

std::vector<double> mate_pose(const gp_Trsf& pose) {
    std::vector<double> values(16, 0.0);
    values[15] = 1.0;
    for (int row = 1; row <= 3; ++row)
        for (int col = 1; col <= 4; ++col)
            values[(row - 1) * 4 + col - 1] = pose.Value(row, col);
    return values;
}

TopoDS_Face placed_mate_face(const chudware::doc::AsmBodyOut& body,
                            GeomAbs_SurfaceType surface, bool inner = false) {
    const TopoDS_Shape world = chudware::doc::placed_world_shape(body);
    for (TopExp_Explorer ex(world, TopAbs_FACE); ex.More(); ex.Next()) {
        const TopoDS_Face face = TopoDS::Face(ex.Current());
        if (inner && face.Orientation() != TopAbs_REVERSED) continue;
        if (BRepAdaptor_Surface(face).GetType() == surface) return face;
    }
    REQUIRE_MESSAGE(false, "placed assembly lost its analytic mating face");
    return {};
}

}  // namespace

TEST_CASE("native assembly: unchanged mate face survives source history edits and reload") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    // Unique per run: concurrent runs of this suite must not delete each other's parts.
    const auto dir = fs::temp_directory_path() /
        ("chudware_mate_source_rebuild-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); }
    } cleanup{dir};
    // Finish the component build-state write-backs these compiles start before the parts
    // are removed, also when a check fails. One still running at exit can deadlock it on
    // Windows: exit holds the CRT's exit lock while a static destructor waits for the
    // write-back, and the write-back's OCCT code waits on that lock to register a static.
    struct DrainWritebacks {
        ~DrainWritebacks() { chudware::doc::drain_background_tasks(); }
    } drain_writebacks;

    json part = {
        {"schema", "aicad.part/1"}, {"id", "mate-source"}, {"name", "MateSource"},
        {"units", {{"system", "MMGS"}}},
        {"features", json::array({
            {{"id", "f1"}, {"name", "Box"}, {"type", "box"}, {"suppressed", false},
             {"params", {{"length", 20.0}, {"width", 10.0}, {"height", 10.0},
                         {"centered", false}, {"mode", "new"}}},
             {"refs", json::object()}}
        })}
    };
    const auto original = compile_document(part, json::object());
    REQUIRE(original.ok);
    REQUIRE(original.shapes.size() == 1);
    json selector;
    for (const auto& face : describe_faces(original.shapes[0]))
        if (face.surf == "plane" && std::abs(face.centroid.x()) < 1e-6)
            selector = make_selector(face);
    REQUIRE(selector.is_object());
    selector["owner_feature"] = "f1";
    // Typed SHA-256 source signatures produced by the MCP mate author for the
    // fixed document above (context excludes id/features).
    selector["_mate_source_state"] = {
        {"context", "237492482039a05cc3f1b5552c90ae73bd553831352a6b6724277211a6ea7501"},
        {"features", json::array({
            "020c7cc03354b263446af25b25ab21d0960b59c754c502abeb1e0ce2ed7fe503"})}
    };
    const fs::path fixed_path = dir / "fixed.step+";
    const fs::path moving_path = dir / "moving.step+";
    stepplus_save(part, fixed_path.string(), {});
    stepplus_save(part, moving_path.string(), {});
    json assembly = {
        {"schema", "aicad.asm/1"},
        {"components", json::array({
            {{"id", "fixed"}, {"source", {{"path", fixed_path.string()}}}, {"fixed", true}},
            {{"id", "moving"}, {"source", {{"path", moving_path.string()}}}, {"fixed", false},
             {"transform", {1,0,0,40, 0,1,0,0, 0,0,1,0, 0,0,0,1}}}
        })},
        {"mates", json::array({
            {{"id", "m1"}, {"type", "coincident"}, {"align", "aligned"}, {"refs", json::array({
                {{"component", "fixed"}, {"selector", selector}},
                {{"component", "moving"}, {"selector", selector}}
            })}}
        })}
    };
    // Every mate and component outcome, so a failure on a gate says why.
    auto outcome = [](const auto& result) {
        std::string text;
        for (const auto& mate : result.mate_status)
            text += "mate " + mate.id + ": " + mate.status + " (" + mate.reason + ")\n";
        for (const auto& component : result.component_status)
            if (component.error) text += "component " + component.id + ": " + *component.error + "\n";
        return text;
    };
    const auto initial = compile_assembly(assembly);
    REQUIRE_MESSAGE(initial.converged, outcome(initial));
    REQUIRE(initial.mate_status.size() == 1);
    CHECK_MESSAGE(initial.mate_status[0].status == "ok", outcome(initial));

    // A real cut on the opposite side of the block changes feature provenance,
    // but not the mated x=0 face. Reload it from the replaced source container.
    part["features"].push_back({
        {"id", "f2"}, {"name", "Unrelated cut"}, {"type", "cylinder"}, {"suppressed", false},
        {"params", {{"radius", 1.0}, {"height", 4.0}, {"centered", false},
                    {"at", {15.0, 5.0, 8.0}}, {"mode", "cut"}}},
        {"refs", json::object()}
    });
    const auto changed = compile_document(part, json::object());
    REQUIRE(changed.ok);
    REQUIRE(changed.shapes.size() == 1);
    bool exact_face_found = false;
    for (const auto& face : describe_faces(changed.shapes[0])) {
        const json current = make_selector(face);
        if (current["sid"] != selector["sid"]) continue;
        exact_face_found = true;
        for (const char* key : {"kind", "surf", "centroid", "axis", "area_or_len",
                                "normal", "concavity", "radius", "axis_point"})
            CHECK(current[key] == selector[key]);
    }
    REQUIRE(exact_face_found);
    const auto stamp = fs::last_write_time(moving_path);
    stepplus_save(part, moving_path.string(), {});
    fs::last_write_time(moving_path, stamp + std::chrono::seconds(2));
    const auto rebuilt = compile_assembly(assembly);
    REQUIRE_MESSAGE(rebuilt.converged, outcome(rebuilt));
    REQUIRE(rebuilt.mate_status.size() == 1);
    CHECK_MESSAGE(rebuilt.mate_status[0].status == "ok", outcome(rebuilt));
    CHECK(rebuilt.mate_geometry.at("m1").size() == 2);

    // Owner hints may change, but a same-SID face with changed geometry must
    // never be accepted on the strength of the short SID alone.
    assembly["mates"][0]["refs"][1]["selector"]["owner_feature"] = "old-owner";
    const auto renamed_owner = compile_assembly(assembly);
    REQUIRE_MESSAGE(renamed_owner.converged, outcome(renamed_owner));
    assembly["mates"][0]["refs"][1]["selector"]["sid"] = "Fnot-a-current-sid";
    const auto changed_sid = compile_assembly(assembly);
    REQUIRE(changed_sid.mate_status.size() == 1);
    CHECK_MESSAGE(changed_sid.mate_status[0].status == "unresolved", outcome(changed_sid));
    CHECK_MESSAGE(changed_sid.mate_status[0].reason.find("stored SID") != std::string::npos,
                  outcome(changed_sid));
    // The SID alone is not proof. A same-SID face whose plane is unchanged and whose
    // area drifted a little (a blend trimming its boundary) is accepted, reported and
    // refreshed; one whose area changed a lot is held for review, not remapped.
    assembly["mates"][0]["refs"][1]["selector"]["sid"] = selector["sid"];
    assembly["mates"][0]["refs"][1]["selector"]["area_or_len"] =
        selector["area_or_len"].get<double>() + 0.01;
    const auto drifted = compile_assembly(assembly);
    REQUIRE(drifted.mate_status.size() == 1);
    CHECK_MESSAGE(drifted.mate_status[0].status == "ok", outcome(drifted));
    REQUIRE(drifted.mate_status[0].reference_drift.size() == 1);
    CHECK(drifted.mate_status[0].reference_drift[0]["ref"] == 1);
    CHECK(drifted.refreshed_selectors.at("m1").at(1)["area_or_len"] == selector["area_or_len"]);
    assembly["mates"][0]["refs"][1]["selector"]["area_or_len"] =
        selector["area_or_len"].get<double>() * 1.5;
    const auto changed_fingerprint = compile_assembly(assembly);
    REQUIRE(changed_fingerprint.mate_status.size() == 1);
    CHECK_MESSAGE(changed_fingerprint.mate_status[0].status == "unresolved",
                  outcome(changed_fingerprint));
    CHECK(changed_fingerprint.mate_status[0].needs_review);
    CHECK_MESSAGE(changed_fingerprint.mate_status[0].reason.find("needs review") != std::string::npos,
                  outcome(changed_fingerprint));
    CHECK_MESSAGE(changed_fingerprint.mate_status[0].reason.find("area changed 150 -> 100") !=
                      std::string::npos,
                  outcome(changed_fingerprint));

    // Two distinct coincident solids have the same SID and full fingerprint;
    // neither may be chosen as an automatic remap.
    assembly["mates"][0]["refs"][1]["selector"] = selector;
    TopoDS_Compound duplicate;
    BRep_Builder builder;
    builder.MakeCompound(duplicate);
    builder.Add(duplicate, original.shapes[0]);
    BRepBuilderAPI_Copy copy(original.shapes[0]);
    builder.Add(duplicate, copy.Shape());
    const auto ambiguous_path = dir / "ambiguous.brep";
    REQUIRE(BRepTools::Write(duplicate, ambiguous_path.string().c_str()));
    assembly["components"][1]["source"]["path"] = ambiguous_path.string();
    const auto ambiguous = compile_assembly(assembly);
    REQUIRE(ambiguous.mate_status.size() == 1);
    CHECK(ambiguous.mate_status[0].status == "unresolved");
    CHECK(ambiguous.mate_status[0].reason.find("multiple distinct subshapes") != std::string::npos);
}

TEST_CASE("native assembly: a mate face trimmed by a later feature resolves on drift") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() /
        ("chudware_mate_drift-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); }
    } cleanup{dir};
    struct DrainWritebacks {
        ~DrainWritebacks() { chudware::doc::drain_background_tasks(); }
    } drain_writebacks;

    // Two plates stacked by coinciding the bottom plate's top face with the top
    // plate's underside. A hole later drilled through the bottom plate's top face,
    // centred on it, trims that face (the agent's fillet case) without moving its
    // plane or centroid, so its SID is unchanged.
    json plate = {
        {"schema", "aicad.part/1"}, {"id", "plate"}, {"name", "Plate"},
        {"units", {{"system", "MMGS"}}},
        {"features", json::array({
            {{"id", "f1"}, {"name", "Box"}, {"type", "box"}, {"suppressed", false},
             {"params", {{"length", 40.0}, {"width", 40.0}, {"height", 5.0},
                         {"centered", false}, {"mode", "new"}}},
             {"refs", json::object()}}
        })}
    };
    auto face_at = [](const TopoDS_Shape& shape, double z, double nz) {
        for (const auto& face : describe_faces(shape))
            if (face.surf == "plane" && std::abs(face.centroid.z() - z) < 1e-6 &&
                face.rep_dir && face.rep_dir->z() * nz > 0.5)
                return make_selector(face);
        return json();
    };
    const auto original = compile_document(plate, json::object());
    REQUIRE(original.ok);
    const json top = face_at(original.shapes[0], 5.0, 1.0);
    const json bottom = face_at(original.shapes[0], 0.0, -1.0);
    REQUIRE(top.is_object());
    REQUIRE(bottom.is_object());
    const fs::path base_path = dir / "base.step+";
    const fs::path lid_path = dir / "lid.step+";
    stepplus_save(plate, base_path.string(), {});
    stepplus_save(plate, lid_path.string(), {});
    json assembly = {
        {"schema", "aicad.asm/1"},
        {"components", json::array({
            {{"id", "base"}, {"source", {{"path", base_path.string()}}}, {"fixed", true}},
            {{"id", "lid"}, {"source", {{"path", lid_path.string()}}}, {"fixed", false},
             {"transform", {1,0,0,0, 0,1,0,0, 0,0,1,7, 0,0,0,1}}}
        })},
        {"mates", json::array({
            {{"id", "m1"}, {"type", "coincident"}, {"align", "aligned"}, {"refs", json::array({
                {{"component", "base"}, {"selector", top}},
                {{"component", "lid"}, {"selector", bottom}}
            })}}
        })}
    };
    auto outcome = [](const auto& result) {
        std::string text;
        for (const auto& mate : result.mate_status)
            text += "mate " + mate.id + ": " + mate.status + " (" + mate.reason + ")\n";
        return text;
    };
    auto drill = [&](double radius) {
        json changed = plate;
        changed["features"].push_back({
            {"id", "f2"}, {"name", "Hole"}, {"type", "cylinder"}, {"suppressed", false},
            {"params", {{"radius", radius}, {"height", 10.0}, {"centered", false},
                        {"at", {20.0, 20.0, -2.0}}, {"mode", "cut"}}},
            {"refs", json::object()}});
        const auto stamp = fs::last_write_time(base_path);
        stepplus_save(changed, base_path.string(), {});
        fs::last_write_time(base_path, stamp + std::chrono::seconds(2));
    };
    const auto initial = compile_assembly(assembly);
    REQUIRE_MESSAGE(initial.converged, outcome(initial));
    CHECK(initial.mate_status.at(0).reference_drift.empty());

    drill(2.0);  // 1600 -> 1587.4 mm2, -0.8 %
    const auto trimmed = compile_assembly(assembly);
    REQUIRE_MESSAGE(trimmed.converged, outcome(trimmed));
    REQUIRE(trimmed.mate_status.size() == 1);
    CHECK_MESSAGE(trimmed.mate_status[0].status == "ok", outcome(trimmed));
    REQUIRE(trimmed.mate_status[0].reference_drift.size() == 1);
    const json& row = trimmed.mate_status[0].reference_drift[0];
    CHECK(row["component"] == "base");
    CHECK(row["sid"] == top["sid"]);
    CHECK(row["area_or_len"]["stored"].get<double>() == doctest::Approx(1600.0));
    CHECK(row["area_or_len"]["current"].get<double>() ==
          doctest::Approx(1600.0 - M_PI * 4.0).epsilon(1e-4));
    const json refreshed = trimmed.refreshed_selectors.at("m1").at(0);
    CHECK(refreshed["sid"] == top["sid"]);
    CHECK(refreshed["area_or_len"].get<double>() ==
          doctest::Approx(row["area_or_len"]["current"].get<double>()));
    CHECK(trimmed.transforms.at("lid")[11] == doctest::Approx(5.0));

    // The refreshed fingerprint matches exactly: no drift is reported any more.
    json refreshed_assembly = assembly;
    refreshed_assembly["mates"][0]["refs"][0]["selector"] = refreshed;
    const auto again = compile_assembly(refreshed_assembly);
    CHECK_MESSAGE(again.mate_status.at(0).status == "ok", outcome(again));
    CHECK(again.mate_status.at(0).reference_drift.empty());

    // A hole that removes a quarter of the face is no longer a drift: held for review
    // with its old and new areas, never silently remapped.
    drill(11.0);
    const auto gutted = compile_assembly(assembly);
    REQUIRE(gutted.mate_status.size() == 1);
    CHECK_MESSAGE(gutted.mate_status[0].status == "unresolved", outcome(gutted));
    CHECK(gutted.mate_status[0].needs_review);
    CHECK_MESSAGE(gutted.mate_status[0].reason.find("needs review") != std::string::npos,
                  outcome(gutted));
    CHECK_MESSAGE(gutted.mate_status[0].reason.find("area changed 1600 -> ") != std::string::npos,
                  outcome(gutted));
}

TEST_CASE("native assembly: partially trimmed hub bores mate on their true axes") {
    using namespace chudware::doc;
    bool conical = false;
    SUBCASE("partial cylindrical bore") {}
    SUBCASE("partial conical bore") { conical = true; }
    const std::string surface = conical ? "cone" : "cylinder";
    const GeomAbs_SurfaceType type = conical ? GeomAbs_Cone : GeomAbs_Cylinder;
    const double height = 18.0, sweep = 2.0 * PI / 3.0;
    const TopoDS_Shape outer = conical
        ? BRepPrimAPI_MakeCone(20.0, 18.0, height, sweep).Shape()
        : BRepPrimAPI_MakeCylinder(20.0, height, sweep).Shape();
    const TopoDS_Shape bore = conical
        ? BRepPrimAPI_MakeCone(8.0, 6.0, height).Shape()
        : BRepPrimAPI_MakeCylinder(8.0, height).Shape();
    TopoDS_Shape shaft = conical
        ? BRepPrimAPI_MakeCone(7.8, 5.8, height).Shape()
        : BRepPrimAPI_MakeCylinder(7.8, height).Shape();
    BRepAlgoAPI_Cut cut(outer, bore);
    REQUIRE(cut.IsDone());
    TopoDS_Shape hub = cut.Shape();
    REQUIRE(BRepCheck_Analyzer(hub).IsValid());

    // The imported bodies and their assembly placement have DIFFERENT local frames.
    gp_Trsf local;
    local.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(1, 0, 0)), 0.4);
    local.SetTranslationPart(gp_Vec(35, -22, 80));
    hub = hub.Moved(TopLoc_Location(local));
    shaft = shaft.Moved(TopLoc_Location(local));
    const json hub_face = mate_surface_selector(hub, surface, true);
    const json shaft_face = mate_surface_selector(shaft, surface);
    gp_Trsf anchor;
    anchor.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(0, 1, 0)), 0.3);
    anchor.SetTranslationPart(gp_Vec(100, 200, 30));
    gp_Trsf initial = anchor;
    initial.SetTranslationPart(gp_Vec(102, 197, 31));

    const auto dir = std::filesystem::temp_directory_path();
    const auto hub_path = dir / ("chudware_mate_partial_" + surface + "_hub.brep");
    const auto shaft_path = dir / ("chudware_mate_partial_" + surface + "_shaft.brep");
    REQUIRE(BRepTools::Write(hub, hub_path.string().c_str()));
    REQUIRE(BRepTools::Write(shaft, shaft_path.string().c_str()));
    const json assembly{
        {"schema", "aicad.asm/1"},
        {"components", json::array({
            {{"id", "shaft"}, {"source", {{"path", shaft_path.string()}}},
             {"fixed", true}, {"transform", mate_pose(anchor)}},
            {{"id", "hub"}, {"source", {{"path", hub_path.string()}}},
             {"fixed", false}, {"transform", mate_pose(initial)}}
        })},
        {"mates", json::array({
            {{"id", "bore_axis"}, {"type", "concentric"}, {"align", "aligned"},
             {"refs", json::array({
                 {{"component", "shaft"}, {"selector", shaft_face}},
                 {{"component", "hub"}, {"selector", hub_face}}
             })}}
        })}
    };
    const AssemblyResult result = compile_assembly(assembly);
    REQUIRE(result.converged);
    CHECK(result.dof == 2);  // sliding along, and spinning about, the common axis
    REQUIRE(result.bodies.size() == 2);
    const BRepAdaptor_Surface shaft_surface(placed_mate_face(result.bodies[0], type));
    const BRepAdaptor_Surface hub_surface(placed_mate_face(result.bodies[1], type, true));
    const gp_Ax1 shaft_axis = conical ? shaft_surface.Cone().Axis()
                                    : shaft_surface.Cylinder().Axis();
    const gp_Ax1 hub_axis = conical ? hub_surface.Cone().Axis()
                                  : hub_surface.Cylinder().Axis();
    const gp_Vec direction(shaft_axis.Direction());
    CHECK(direction.Crossed(gp_Vec(hub_axis.Direction())).Magnitude() < 1e-6);
    CHECK(gp_Vec(shaft_axis.Location(), hub_axis.Location())
              .Crossed(direction).Magnitude() < 1e-5);
    std::error_code ec;
    std::filesystem::remove(hub_path, ec);
    std::filesystem::remove(shaft_path, ec);
}

TEST_CASE("native assembly: spherical caps coincide at centers without locking rotation") {
    using namespace chudware::doc;
    const TopoDS_Shape outer = BRepPrimAPI_MakeSphere(12.0, PI / 6.0, PI / 2.0).Shape();
    const TopoDS_Shape cavity = BRepPrimAPI_MakeSphere(10.0).Shape();
    BRepAlgoAPI_Cut cut(outer, cavity);
    REQUIRE(cut.IsDone());
    gp_Trsf local;
    local.SetTranslation(gp_Vec(20, -30, 40));
    const TopoDS_Shape socket = cut.Shape().Moved(TopLoc_Location(local));
    const TopoDS_Shape ball = BRepPrimAPI_MakeSphere(9.8, 0.0, PI / 2.0).Shape();
    REQUIRE(BRepCheck_Analyzer(socket).IsValid());
    const json socket_face = mate_surface_selector(socket, "sphere", true);
    const json ball_face = mate_surface_selector(ball, "sphere");

    const auto dir = std::filesystem::temp_directory_path();
    const auto socket_path = dir / "chudware_mate_spherical_socket.brep";
    const auto ball_path = dir / "chudware_mate_spherical_cap.brep";
    REQUIRE(BRepTools::Write(socket, socket_path.string().c_str()));
    REQUIRE(BRepTools::Write(ball, ball_path.string().c_str()));
    gp_Trsf anchor;
    anchor.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(0, 1, 0)), 0.3);
    anchor.SetTranslationPart(gp_Vec(100, 200, 30));
    const gp_Pnt center = gp_Pnt(20, -30, 40).Transformed(anchor);
    for (double angle : {0.0, 0.45}) {
        gp_Trsf initial;
        initial.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(1, 2, 3)), angle);
        initial.SetTranslationPart(gp_Vec(center.X() + 2.0, center.Y() - 3.0,
                                         center.Z() + 1.0));
        json assembly{
            {"schema", "aicad.asm/1"},
            {"components", json::array({
                {{"id", "socket"}, {"source", {{"path", socket_path.string()}}},
                 {"fixed", true}, {"transform", mate_pose(anchor)}},
                {{"id", "ball"}, {"source", {{"path", ball_path.string()}}},
                 {"fixed", false}, {"transform", mate_pose(initial)}}
            })},
            {"mates", json::array({
                {{"id", "ball_center"}, {"type", "coincident"},
                 {"refs", json::array({
                     {{"component", "socket"}, {"selector", socket_face}},
                     {{"component", "ball"}, {"selector", ball_face}}
                 })}}
            })}
        };
        const AssemblyResult result = compile_assembly(assembly);
        REQUIRE(result.converged);
        CHECK(result.dof == 3);
        REQUIRE(result.bodies.size() == 2);
        const gp_Pnt socket_center = BRepAdaptor_Surface(
            placed_mate_face(result.bodies[0], GeomAbs_Sphere, true)).Sphere().Location();
        const gp_Pnt ball_center = BRepAdaptor_Surface(
            placed_mate_face(result.bodies[1], GeomAbs_Sphere)).Sphere().Location();
        CHECK(socket_center.Distance(ball_center) < 1e-5);
        const auto& solved = result.transforms.at("ball");
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 3; ++col)
                CHECK(std::abs(solved[row * 4 + col] - initial.Value(row + 1, col + 1)) < 1e-6);

        // A missing spherical surface must not turn into a valid guessed center.
        assembly["mates"][0]["refs"][1]["selector"]["centroid"] = {1e9, 1e9, 1e9};
        const AssemblyResult dangling = compile_assembly(assembly);
        CHECK_FALSE(dangling.converged);
        REQUIRE(dangling.mate_status.size() == 1);
        CHECK(dangling.mate_status[0].status == "unresolved");
    }
    std::error_code ec;
    std::filesystem::remove(socket_path, ec);
    std::filesystem::remove(ball_path, ec);
}

TEST_CASE("native assembly: a dangling extra mate ref is named in the mate reason") {
    using namespace chudware::doc;
    const TopoDS_Shape socket = BRepPrimAPI_MakeSphere(12.0, 0.0, PI / 2.0).Shape();
    const TopoDS_Shape ball = BRepPrimAPI_MakeSphere(9.8, 0.0, PI / 2.0).Shape();
    const json socket_face = mate_surface_selector(socket, "sphere");
    const json ball_face = mate_surface_selector(ball, "sphere");
    json missing_face = ball_face;
    missing_face["centroid"] = {1e9, 1e9, 1e9};

    const auto dir = std::filesystem::temp_directory_path();
    const auto socket_path = dir / "chudware_mate_extra_ref_socket.brep";
    const auto ball_path = dir / "chudware_mate_extra_ref_ball.brep";
    REQUIRE(BRepTools::Write(socket, socket_path.string().c_str()));
    REQUIRE(BRepTools::Write(ball, ball_path.string().c_str()));
    const json assembly{
        {"schema", "aicad.asm/1"},
        {"components", json::array({
            {{"id", "socket"}, {"source", {{"path", socket_path.string()}}}, {"fixed", true}},
            {{"id", "ball"}, {"source", {{"path", ball_path.string()}}}, {"fixed", false}}
        })},
        {"mates", json::array({
            {{"id", "ball_center"}, {"type", "coincident"},
             {"refs", json::array({
                 {{"component", "socket"}, {"selector", socket_face}},
                 {{"component", "ball"}, {"selector", ball_face}},
                 {{"component", "ball"}, {"selector", missing_face}},
                 {{"component", "ghost"}, {"selector", ball_face}}
             })}}
        })}
    };
    const AssemblyResult result = compile_assembly(assembly);
    CHECK_FALSE(result.converged);
    REQUIRE(result.mate_status.size() == 1);
    const AsmMateStatus& status = result.mate_status[0];
    CHECK(status.status == "unresolved");
    CHECK(status.dangling_refs == std::vector<std::string>{"refs[2]", "refs[3]"});
    // The first two refs resolved, so the reason names only the dangling extras.
    CHECK(status.reason.find("refs[0]") == std::string::npos);
    CHECK(status.reason.find("refs[1]") == std::string::npos);
    CHECK(status.reason.find("refs[2] face") != std::string::npos);
    CHECK(status.reason.find("did not resolve on component 'ball'") != std::string::npos);
    CHECK(status.reason.find("asm_mate") != std::string::npos);
    CHECK(status.reason.find("refs[3] component 'ghost' is not in the solve") !=
          std::string::npos);
    std::error_code ec;
    std::filesystem::remove(socket_path, ec);
    std::filesystem::remove(ball_path, ec);
}

TEST_CASE("native assembly: a lock holds its components after its picked face is gone") {
    using namespace chudware::doc;
    const TopoDS_Shape block = BRepPrimAPI_MakeSphere(12.0, 0.0, PI / 2.0).Shape();
    const json face = mate_surface_selector(block, "sphere");
    json missing_face = face;
    missing_face["centroid"] = {1e9, 1e9, 1e9};
    const auto path = std::filesystem::temp_directory_path() / "chudware_lock_stale_face.brep";
    REQUIRE(BRepTools::Write(block, path.string().c_str()));

    std::vector<double> pose{1, 0, 0, 40, 0, 1, 0, -5, 0, 0, 1, 7, 0, 0, 0, 1};
    json assembly{
        {"schema", "aicad.asm/1"},
        {"components", json::array({
            {{"id", "base"}, {"source", {{"path", path.string()}}}, {"fixed", true}},
            {{"id", "cap"}, {"source", {{"path", path.string()}}}, {"fixed", false},
             {"transform", pose}}
        })},
        {"mates", json::array({
            {{"id", "hold"}, {"type", "lock"},
             {"refs", json::array({
                 {{"component", "base"}, {"selector", face}},
                 {{"component", "cap"}, {"selector", missing_face}}
             })}}
        })}
    };
    const AssemblyResult held = compile_assembly(assembly);
    CHECK(held.converged);
    CHECK(held.dof == 0);
    REQUIRE(held.mate_status.size() == 1);
    CHECK(held.mate_status[0].status == "ok");
    REQUIRE(held.transforms.at("cap").size() == 16);
    for (int i = 0; i < 16; ++i)
        CHECK(held.transforms.at("cap")[i] == doctest::Approx(pose[i]).epsilon(1e-9));

    // A lock to a component that is not there still has nothing to hold.
    assembly["mates"][0]["refs"][1]["component"] = "ghost";
    const AssemblyResult ghost = compile_assembly(assembly);
    REQUIRE(ghost.mate_status.size() == 1);
    CHECK(ghost.mate_status[0].status == "unresolved");

    std::error_code ec;
    std::filesystem::remove(path, ec);
}

TEST_CASE("measure and solid health agree that an internal imprint edge keeps a body closed") {
    using namespace chudware::doc;
    // A general fuse of a box and an edge inside its top face imprints that edge as an
    // INTERNAL edge of the face: one ancestor face, no skin boundary use.
    TopTools_ListOfShape args;
    args.Append(BRepPrimAPI_MakeBox(40.0, 30.0, 10.0).Shape());
    args.Append(BRepBuilderAPI_MakeEdge(gp_Pnt(10, 10, 10), gp_Pnt(30, 20, 10)).Edge());
    BRepAlgoAPI_BuilderAlgo imprint;
    imprint.SetArguments(args);
    imprint.Build();
    REQUIRE(imprint.IsDone());
    TopExp_Explorer solids(imprint.Shape(), TopAbs_SOLID);
    REQUIRE(solids.More());
    const TopoDS_Shape body = solids.Current();
    int internal_uses = 0;
    for (TopExp_Explorer f(body, TopAbs_FACE); f.More(); f.Next())
        for (TopExp_Explorer e(f.Current(), TopAbs_EDGE); e.More(); e.Next())
            if (e.Current().Orientation() == TopAbs_INTERNAL) ++internal_uses;
    REQUIRE(internal_uses == 1);

    const auto path = std::filesystem::temp_directory_path() / "chudware_imprint_closed_solid.brep";
    REQUIRE(BRepTools::Write(body, path.string().c_str()));
    const std::string id = doc_new("part", "ImprintedBox").at("doc_id").get<std::string>();
    doc_import_file(path.string(), id, false, "brep");

    const json health = doc_eval_solid_health(id, 1);
    REQUIRE(health.at("bodies").size() == 1);
    const json& census = health["bodies"][0];
    CHECK(census.at("edges") == 13);  // 12 box edges + the imprint
    CHECK(census.at("free_edges").at("count") == 0);
    CHECK(census.at("is_watertight") == true);

    // measure_part reads closed_solid from doc_eval_mass; it must not call this body open.
    const json mass = doc_eval_mass(id, 0, 7.85);
    CHECK_FALSE(mass.contains("closed_solid"));
    CHECK_FALSE(mass.contains("warning"));
    CHECK(mass.value("volume_mm3", 0.0) == doctest::Approx(12000.0).epsilon(1e-9));
    doc_close(id);
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

// servo_bracket_L Chamfer1: an earlier boss left a boolean imprint INTERNAL to an ear face, the
// closure check read it as a free edge in every chamfer result, and the chamfer of the ear
// relief's end edge failed at any distance with "could not construct a valid closed blend ...
// size feasibility is undetermined". Every chamfer type shares that check.
TEST_CASE("chamfer feature: a relief edge chamfers on a body carrying an internal imprint edge") {
    using namespace chudware::doc;
    // 40 x 30 x 10 block with an edge imprinted INTO its top face (INTERNAL to that face).
    TopTools_ListOfShape args;
    args.Append(BRepPrimAPI_MakeBox(40.0, 30.0, 10.0).Shape());
    args.Append(BRepBuilderAPI_MakeEdge(gp_Pnt(10, 10, 10), gp_Pnt(30, 20, 10)).Edge());
    BRepAlgoAPI_BuilderAlgo imprint;
    imprint.SetArguments(args);
    imprint.Build();
    REQUIRE(imprint.IsDone());
    TopExp_Explorer solids(imprint.Shape(), TopAbs_SOLID);
    REQUIRE(solids.More());
    const TopoDS_Shape block = solids.Current();
    int internal_uses = 0;
    for (TopExp_Explorer f(block, TopAbs_FACE); f.More(); f.Next())
        for (TopExp_Explorer e(f.Current(), TopAbs_EDGE); e.More(); e.Next())
            if (e.Current().Orientation() == TopAbs_INTERNAL) ++internal_uses;
    REQUIRE(internal_uses == 1);
    const auto path = std::filesystem::temp_directory_path() / "chudware_imprint_relief_chamfer.brep";
    REQUIRE(BRepTools::Write(block, path.string().c_str()));

    const auto value = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    struct Variant { const char* label; json params; double removed_mm3; };
    const std::vector<Variant> variants = {
        {"symmetric 2 x 2", {{"type", "symmetric"}, {"length", value(2.0)}}, 4.0},
        {"asymmetric 2 x 1",
         {{"type", "asymmetric"}, {"length", value(2.0)}, {"length2", value(1.0)}}, 2.0},
        {"distance-angle 2 at 45", {{"type", "distance_angle"}, {"length", value(2.0)},
                                    {"angle", value(45.0)}}, 4.0},
    };
    for (const Variant& variant : variants) {
        INFO(variant.label);
        const std::string id = doc_new("part", "ImprintRelief").at("doc_id").get<std::string>();
        doc_import_file(path.string(), id, false, "brep");
        // A 2 x 2 mm relief slot open at x = 0 and the bottom: its ceiling (z = 2) meets the
        // x = 0 wall along a 2 mm edge, the shallow-relief configuration of the user's part.
        const json slot = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Relief"},
                {"params", {{"at", {-1, 12, -1}}, {"centered", false}, {"length", 26},
                            {"width", 2}, {"height", 3}, {"mode", "cut"}}}}}}
        }), false);
        REQUIRE_MESSAGE(slot.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                        slot.dump());
        const double before = doc_eval_mass(id, 0, 7.85).value("volume_mm3", 0.0);
        CHECK(before == doctest::Approx(12000.0 - 25.0 * 2.0 * 2.0).epsilon(1e-9));

        const json response = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "chamfer"}, {"name", "Bevel"},
                {"params", variant.params},
                {"refs", {{"edges", json::array({
                    {{"of", "edge"}, {"parallel", "y"}, {"near", {0, 13, 2}}, {"count", 1}}
                })}}}}}}
        }), false);
        const json& status = response.at("rebuild").at("feature_status").back();
        CHECK_MESSAGE(status.at("ok").get<bool>(), status.dump());
        CHECK((!status.contains("warning") || status["warning"].is_null() ||
               status["warning"] == ""));
        const double after = doc_eval_mass(id, 0, 7.85).value("volume_mm3", 0.0);
        CHECK(before - after == doctest::Approx(variant.removed_mm3).epsilon(1e-6));
        const json health = doc_eval_solid_health(id, 1);
        CHECK(health.at("bodies")[0].at("is_watertight") == true);
        doc_close(id);
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

namespace {
struct DocumentRootPolicyFixture {
    // Rooted RPCs use canonical OS paths, not the temp directory's OS alias.
    std::filesystem::path dir = std::filesystem::canonical(std::filesystem::temp_directory_path()) /
        ("chudware_document_root_" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::path root = dir / "work";
    std::string previous_root;
    std::string previous_state;
    bool previous_configured = false;

    DocumentRootPolicyFixture() {
        auto& config = chudware::doc::native_policy::configuration();
        {
            std::lock_guard<std::mutex> lock(config.mutex);
            previous_root = config.root;
            previous_state = config.state;
            previous_configured = config.configured;
        }
        REQUIRE(std::filesystem::create_directories(root));
        chudware::doc::native_policy::configure(root.string(), (dir / "state").string());
    }
    ~DocumentRootPolicyFixture() {
        auto& config = chudware::doc::native_policy::configuration();
        {
            std::lock_guard<std::mutex> lock(config.mutex);
            config.root = previous_root;
            config.state = previous_state;
            config.configured = previous_configured;
        }
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};
}

TEST_CASE("native root references admit workspace files and refuse escapes") {
    DocumentRootPolicyFixture fixture;
    namespace policy = chudware::doc::native_policy;
    CHECK(policy::rooted());
    CHECK(policy::resolve_reference("nested/part.brep") ==
          (fixture.root / "nested" / "part.brep").string());
    CHECK(policy::resolve_reference("part.brep", (fixture.root / "nested").string()) ==
          (fixture.root / "nested" / "part.brep").string());

    for (const std::string& reference : std::vector<std::string>{
             "../part.brep", "nested/../../part.brep", (fixture.root / "part.brep").string(),
             std::string("part.brep\0suffix", 16), "nested\\part.brep", "C:part.brep"}) {
        CAPTURE(reference);
        CHECK_THROWS_AS(policy::resolve_reference(reference), std::invalid_argument);
    }
    CHECK_THROWS_AS(policy::resolve_reference("part.brep", fixture.dir.string()),
                    std::invalid_argument);
#ifndef _WIN32
    std::filesystem::create_directory_symlink(fixture.dir, fixture.root / "outside");
    CHECK_THROWS_AS(policy::resolve_reference("outside/part.brep"), std::invalid_argument);
#endif
}

TEST_CASE("native rooted assembly loads relative geometry and refuses escaped sources") {
    DocumentRootPolicyFixture fixture;
    const auto part = fixture.root / "part.brep";
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(4.0, 5.0, 6.0).Shape();
    REQUIRE(BRepTools::Write(box, part.string().c_str()));
    const auto outside = fixture.dir / "outside.brep";
    REQUIRE(BRepTools::Write(box, outside.string().c_str()));
    json assembly{
        {"schema", "aicad.asm/1"},
        {"components", json::array({
            {{"id", "box"}, {"source", {{"path", "part.brep"}}}, {"fixed", true}}
        })},
        {"mates", json::array()}
    };
    const auto accepted = chudware::doc::compile_assembly(assembly);
    REQUIRE(accepted.component_status.size() == 1);
    REQUIRE(accepted.component_status[0].ok);
    REQUIRE(accepted.bodies.size() == 1);

    std::vector<std::string> refused{
        "../outside.brep", outside.string(), part.string(),
        std::string("part.brep\0suffix", 16)
    };
#ifndef _WIN32
    std::filesystem::create_symlink(outside, fixture.root / "escape.brep");
    refused.push_back("escape.brep");
#endif
    for (const auto& source : refused) {
        CAPTURE(source);
        assembly["components"][0]["source"]["path"] = source;
        const auto result = chudware::doc::compile_assembly(assembly);
        REQUIRE(result.component_status.size() == 1);
        CHECK_FALSE(result.component_status[0].ok);
        CHECK(result.component_status[0].error.has_value());
        CHECK(result.bodies.empty());
    }
}

TEST_CASE("rooted assembly fingerprints traverse resolved internal paths without relaxing admission") {
    using namespace chudware::doc;
    DocumentRootPolicyFixture fixture;
    const auto part = fixture.root / "part.brep";
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(4.0, 5.0, 6.0).Shape(),
                            part.string().c_str()));
    const json child{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "box"}, {"source", {{"path", "part.brep"}}}, {"fixed", true}}
    })}};
    stepplus_save(child, (fixture.root / "child.step+").string(), {});
    json root{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "child"}, {"source", {{"path", "child.step+"}}}, {"fixed", true}}
    })}};

    // An unsaved rooted assembly has no base_dir, so its internal fingerprint
    // rows use absolute OS paths even though the authored references are relative.
    const json fingerprints = asm_component_fingerprints(root, {});
    REQUIRE(fingerprints.size() == 2);
    CHECK(asm_fingerprints_match(root, {}, fingerprints));
    CHECK(compile_assembly(root).bodies.size() == 1);
    const auto based = asm_component_fingerprints(root, fixture.root.string());
    REQUIRE(based.size() == 2);
    CHECK(asm_fingerprints_match(root, fixture.root.string(), based));
    REQUIRE(std::filesystem::remove(part));
    CHECK_FALSE(asm_fingerprints_match(root, {}, fingerprints));
    CHECK_FALSE(asm_fingerprints_match(root, fixture.root.string(), based));

    for (const auto& forbidden : std::vector<std::string>{
             (fixture.root / "child.step+").string(), "../child.step+"}) {
        root["components"][0]["source"]["path"] = forbidden;
        CHECK_THROWS_AS(asm_component_fingerprints(root, {}), std::invalid_argument);
    }
}


TEST_CASE("rooted baked imports retain relative provenance and reopen warm") {
    using namespace chudware::doc;
    DocumentRootPolicyFixture fixture;
    const auto source = fixture.root / "source.brep";
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(4.0, 5.0, 6.0).Shape(),
                            source.string().c_str()));
    const json imported = doc_import_file(source.string(), "", false, "brep");
    const std::string id = imported.at("doc_id");
    CHECK(doc_tree(id).at("tree").at("features")[0].at("params").at("source_path") ==
          "source.brep");
    const auto saved = fixture.root / "nested" / "import.step+";
    std::filesystem::create_directories(saved.parent_path());
    doc_save(id, saved.string());
    REQUIRE(doc_close(id));
    const json opened = doc_open(saved.string());
    CHECK(opened.at("cache_trust") == "verified");
    CHECK(opened.at("cache").at("features_executed") == 0);
    CHECK(opened.at("volume").get<double>() == doctest::Approx(120.0));
    REQUIRE(doc_close(opened.at("doc_id").get<std::string>()));
    const auto key = fixture.dir / "state" / "cache-provenance.key";
    REQUIRE(std::filesystem::file_size(key) == 32);
#ifndef _WIN32
    CHECK((std::filesystem::status(key).permissions() & std::filesystem::perms::mask) ==
          (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
#endif

    for (const std::string& refused : std::vector<std::string>{
             "../source.brep", source.string(), std::string("source.brep\0suffix", 18)}) {
        auto stored = stepplus_open(saved.string());
        stored.doc["features"][0]["params"]["source_path"] = refused;
        const auto poison = fixture.root / "poison.step+";
        stepplus_save(stored.doc, poison.string(), stored.extra);
        CHECK_THROWS(doc_open(poison.string()));
    }
}

// Live 2026-12-17 (web demo cell): every autosave of an assembly saved under drone_v2/
// failed with "native reference must be workspace-relative": the snapshot goes to the
// daemon's private directory, outside the workspace, and its component references were
// rebased onto it. It keeps the authored references and reopens bound to the original.
TEST_CASE("rooted assembly recovery snapshots outside the workspace keep their references") {
    using namespace chudware::doc;
    DocumentRootPolicyFixture fixture;
    const auto folder = fixture.root / "drone_v2";
    std::filesystem::create_directories(folder);
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(4.0, 5.0, 6.0).Shape(),
                            (folder / "arm.brep").string().c_str()));
    const std::string assembly = doc_new("assembly", "Drone").at("doc_id");
    const auto original = folder / "drone.step+";
    doc_save(assembly, original.string());
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", "arm.brep"}}}, {"fixed", true}},
    }), false);
    doc_save(assembly, original.string());
    CHECK(stepplus_open(original.string()).doc.at("components")[0].at("source").at("path") ==
          "arm.brep");
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", "arm.brep"}}}},
    }), false);

    const auto autosave = fixture.dir / "state" / "hostd_autosave" / "snapshot.step+";
    std::filesystem::create_directories(autosave.parent_path());
    const json snapshot = doc_save(assembly, autosave.string(), /*preserve_path=*/true);
    CHECK(snapshot.at("cache").at("skipped_reason") == "outside_workspace");
    const json stored = stepplus_open(autosave.string()).doc;
    REQUIRE(stored.at("components").size() == 2);
    for (const json& component : stored.at("components"))
        CHECK(component.at("source").at("path") == "arm.brep");
    REQUIRE(doc_close(assembly));

    const json recovered = doc_open(autosave.string(), false, /*detach_path=*/true,
                                    /*recovered=*/true, false, original.string());
    const std::string id = recovered.at("doc_id");
    const json tree = doc_tree(id);
    REQUIRE(tree.at("tree").at("components").size() == 2);
    const json rebuilt = doc_apply_ops(id, -1, json::array(), false);
    CHECK(rebuilt.at("rebuild").at("converged") == true);
    REQUIRE(rebuilt.at("rebuild").at("components").size() == 2);
    for (const json& status : rebuilt.at("rebuild").at("components"))
        CHECK(status.value("ok", false));
    REQUIRE(doc_close(id));
}

TEST_CASE("rooted native ops reject unsafe references atomically before storing them") {
    using namespace chudware::doc;
    DocumentRootPolicyFixture fixture;
    const auto source = fixture.root / "own.brep";
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(4.0, 5.0, 6.0).Shape(),
                            source.string().c_str()));
    const std::string assembly = doc_new("assembly", "RootedAdmission").at("doc_id");
    const auto accepted = doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", "own.brep"}}}, {"fixed", true}},
    }), false);
    REQUIRE(accepted.at("tree").at("components").size() == 1);
    CHECK(accepted.at("rebuild").at("converged") == true);
    const std::string component = accepted.at("tree").at("components")[0].at("id");
    const auto before = doc_tree(assembly);
    std::vector<std::string> unsafe{
        "../own.brep", source.string(), std::string("own.brep\0suffix", 15)};
#ifndef _WIN32
    std::filesystem::create_directory_symlink(fixture.dir / "absent", fixture.root / "foreign-link");
    std::filesystem::create_symlink(fixture.dir / "absent.brep", fixture.root / "dangling.brep");
    unsafe.push_back("foreign-link/same.step+");
    unsafe.push_back("dangling.brep");
#endif
    for (const auto& path : unsafe) {
        CAPTURE(path);
        CHECK_THROWS_AS(doc_apply_ops(assembly, -1, json::array({
            {{"op", "asm_insert_component"}, {"source", {{"path", path}}}},
        }), false), OpError);
        CHECK(doc_tree(assembly) == before);
        CHECK_THROWS_AS(doc_apply_ops(assembly, -1, json::array({
            {{"op", "asm_edit_component"}, {"id", component}, {"source", {{"path", path}}}},
        }), false), OpError);
        CHECK(doc_tree(assembly) == before);
    }
    REQUIRE(doc_close(assembly));
    const std::string part = doc_import_file(source.string(), "", false, "brep").at("doc_id");
    const auto initial_part = doc_tree(part);
    const std::string feature = initial_part.at("tree").at("features")[0].at("id");
    const json copied = doc_apply_ops(part, initial_part.at("revision"), json::array({
        {{"op", "copy_feature"}, {"id", feature}}
    }), false, false);
    CHECK(copied.at("id_map").at("$bundle").at("features").at("$0").at("type") == "import");
    CHECK(copied.at("revision") == initial_part.at("revision"));
    CHECK(copied.at("tree") == initial_part.at("tree"));
    CHECK(doc_tree(part) == initial_part);
    for (const auto& path : unsafe) {
        CHECK_THROWS_AS(doc_apply_ops(part, -1, json::array({
            {{"op", "edit_feature"}, {"id", feature}, {"params", {{"source_path", path}}}},
        }), false), OpError);
        CHECK(doc_tree(part) == initial_part);
        // A copy mixed with a mutation must still pass rooted admission for
        // the entire candidate; it is not a read-only batch.
        try {
            doc_apply_ops(part, initial_part.at("revision"), json::array({
                {{"op", "copy_feature"}, {"id", feature}},
                {{"op", "edit_feature"}, {"id", feature}, {"params", {{"source_path", path}}}}
            }), false, false);
            FAIL("copy plus unsafe reference must be refused");
        } catch (const OpError& error) {
            CHECK(error.code == "invalid_op");
            CHECK(error.detail.at("reason") == "unsafe native reference");
        }
        CHECK(doc_tree(part) == initial_part);
    }
    REQUIRE(doc_close(part));
}

namespace {
struct RefineSplitFixture {
    std::filesystem::path path;
    TopoDS_Shape split;
    RefineSplitFixture() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("chudware_refine_split_" + std::to_string(stamp) + ".brep");
        BRepAlgoAPI_Fuse fuse(BRepPrimAPI_MakeBox(10, 10, 10).Shape(),
                              BRepPrimAPI_MakeBox(gp_Pnt(10, 0, 0), 10, 10, 10).Shape());
        REQUIRE(fuse.IsDone());
        split = fuse.Shape();  // deliberately do not run the automatic boolean unifier
        REQUIRE(BRepCheck_Analyzer(split).IsValid());
        REQUIRE(BRepTools::Write(split, path.string().c_str()));
    }
    ~RefineSplitFixture() {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
    json feature() const {
        return {{"id", "f1"}, {"type", "import"},
                {"params", {{"source_path", path.string()}, {"format", "brep"}}}};
    }
    json import_op() const {
        return {{"op", "add_feature"}, {"feature",
            {{"type", "import"}, {"name", "Split body"},
             {"params", {{"source_path", path.string()}, {"format", "brep"}}}}}};
    }
};

int refine_count(const TopoDS_Shape& shape, TopAbs_ShapeEnum kind) {
    TopTools_IndexedMapOfShape map;
    TopExp::MapShapes(shape, kind, map);
    return map.Extent();
}


double refine_difference(const TopoDS_Shape& a, const TopoDS_Shape& b) {
    TopTools_ListOfShape args, tools;
    args.Append(a);
    tools.Append(b);
    BRepAlgoAPI_Cut cut;
    cut.SetArguments(args);
    cut.SetTools(tools);
    cut.SetNonDestructive(Standard_True);
    cut.Build();
    REQUIRE(cut.IsDone());
    REQUIRE_FALSE(cut.HasErrors());
    REQUIRE_FALSE(cut.Shape().IsNull());
    GProp_GProps props;
    BRepGProp::VolumeProperties(cut.Shape(), props);
    return std::abs(props.Mass());
}

int refine_face_at(const TopoDS_Shape& body, double x, double z) {
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(body, TopAbs_FACE, faces);
    for (int i = 1; i <= faces.Extent(); ++i) {
        GProp_GProps props;
        BRepGProp::SurfaceProperties(faces.FindKey(i), props);
        const gp_Pnt p = props.CentreOfMass();
        if (std::abs(p.X() - x) < 1e-7 && std::abs(p.Z() - z) < 1e-7)
            return i;
    }
    return 0;
}

int refine_edge_at(const TopoDS_Shape& body, double x, double z) {
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(body, TopAbs_EDGE, edges);
    for (int i = 1; i <= edges.Extent(); ++i) {
        GProp_GProps props;
        BRepGProp::LinearProperties(edges.FindKey(i), props);
        const gp_Pnt p = props.CentreOfMass();
        if (std::abs(p.X() - x) < 1e-7 && std::abs(p.Z() - z) < 1e-7)
            return i;
    }
    return 0;
}
}  // namespace

TEST_CASE("refine unifies a split solid without mutating cached input or material") {
    using namespace chudware::doc;
    RefineSplitFixture fixture;
    json doc = {{"features", json::array({fixture.feature()})}};
    auto cache = make_compile_cache();
    const auto baseline = compile_document(doc, json::object(), cache.get());
    REQUIRE_MESSAGE(baseline.ok, baseline.statuses[0].error);
    REQUIRE(baseline.shapes.size() == 1);
    const TopoDS_Shape input = baseline.shapes[0];
    const int faces = refine_count(input, TopAbs_FACE);
    const int edges = refine_count(input, TopAbs_EDGE);
    REQUIRE(faces > 6);
    REQUIRE(edges > 12);
    BRepBuilderAPI_Copy copy(input, Standard_True, Standard_False);
    REQUIRE(copy.IsDone());
    const TopoDS_Shape original = copy.Shape();
    REQUIRE_FALSE(original.IsNull());
    TopTools_IndexedMapOfShape input_faces, input_edges;
    TopExp::MapShapes(input, TopAbs_FACE, input_faces);
    TopExp::MapShapes(input, TopAbs_EDGE, input_edges);
    std::vector<double> face_tolerances, edge_tolerances;
    for (int i = 1; i <= input_faces.Extent(); ++i)
        face_tolerances.push_back(BRep_Tool::Tolerance(TopoDS::Face(input_faces(i))));
    for (int i = 1; i <= input_edges.Extent(); ++i)
        edge_tolerances.push_back(BRep_Tool::Tolerance(TopoDS::Edge(input_edges(i))));

    doc["features"].push_back({{"id", "f2"}, {"type", "refine"},
                                {"params", {{"body", "f1"}}}});
    const auto refined = compile_document(doc, json::object(), cache.get());
    const auto* status = status_of(refined, "f2");
    REQUIRE(status != nullptr);
    REQUIRE_MESSAGE(status->ok, status->error);
    REQUIRE(refined.shapes.size() == 1);
    const auto& data = status->data;
    CHECK(data.at("attempted") == true);
    CHECK(data.at("changed") == true);
    CHECK(data.at("before").at("faces") == faces);
    CHECK(data.at("before").at("edges") == edges);
    CHECK(data.at("after").at("faces") == 6);
    CHECK(data.at("after").at("edges") == 12);
    CHECK(data.at("before").at("solids") == 1);
    CHECK(data.at("after").at("solids") == 1);
    CHECK(data.at("after").at("valid") == true);
    CHECK(BRepCheck_Analyzer(refined.shapes[0]).IsValid());
    double old_lo[3], old_hi[3], new_lo[3], new_hi[3];
    shape_bbox(original, old_lo, old_hi);
    shape_bbox(refined.shapes[0], new_lo, new_hi);
    for (int i = 0; i < 3; ++i) {
        CHECK(std::abs(old_lo[i] - new_lo[i]) < 1e-7);
        CHECK(std::abs(old_hi[i] - new_hi[i]) < 1e-7);
    }
    for (TopExp_Explorer ex(refined.shapes[0], TopAbs_FACE); ex.More(); ex.Next())
        CHECK(BRepAdaptor_Surface(TopoDS::Face(ex.Current())).GetType() == GeomAbs_Plane);
    CHECK(refine_difference(input, refined.shapes[0]) < 1e-9);
    CHECK(refine_difference(refined.shapes[0], input) < 1e-9);
    CHECK(data.at("material_difference_mm3").at("removed").get<double>() < 1e-9);
    CHECK(data.at("material_difference_mm3").at("added").get<double>() < 1e-9);
    for (const char* direction : {"removed", "added"}) {
        const auto& check = data.at("material_difference_checks").at(direction);
        CHECK(check.at("done") == true);
        CHECK(check.at("has_errors") == false);
        CHECK(check.at("has_warnings") == false);
        CHECK(check.at("result_null") == false);
        CHECK(check.at("result_valid") == true);
    }
    auto check_input_unchanged = [&](const TopoDS_Shape& shape) {
        CHECK(BRepCheck_Analyzer(shape).IsValid());
        TopTools_IndexedMapOfShape current_faces, current_edges;
        TopExp::MapShapes(shape, TopAbs_FACE, current_faces);
        TopExp::MapShapes(shape, TopAbs_EDGE, current_edges);
        CHECK(current_faces.Extent() == faces);
        CHECK(current_edges.Extent() == edges);
        for (int i = 1; i <= input_faces.Extent(); ++i) {
            CHECK(current_faces.Contains(input_faces(i)));
            CHECK(BRep_Tool::Tolerance(TopoDS::Face(input_faces(i))) == face_tolerances[i - 1]);
        }
        for (int i = 1; i <= input_edges.Extent(); ++i) {
            CHECK(current_edges.Contains(input_edges(i)));
            CHECK(BRep_Tool::Tolerance(TopoDS::Edge(input_edges(i))) == edge_tolerances[i - 1]);
        }
        double lo[3], hi[3];
        shape_bbox(shape, lo, hi);
        for (int i = 0; i < 3; ++i) {
            CHECK(std::abs(lo[i] - old_lo[i]) < 1e-7);
            CHECK(std::abs(hi[i] - old_hi[i]) < 1e-7);
        }
        CHECK(refine_difference(shape, original) < 1e-9);
        CHECK(refine_difference(original, shape) < 1e-9);
    };
    check_input_unchanged(input);

    // An edit/undo using the same incremental cache must restore the untouched prefix.
    doc["features"].erase(doc["features"].begin() + 1);
    const auto restored = compile_document(doc, json::object(), cache.get());
    REQUIRE(restored.ok);
    REQUIRE(restored.shapes.size() == 1);
    CHECK(restored.shapes[0].IsSame(input));
    check_input_unchanged(restored.shapes[0]);
    // The restored history remains editable: adding refine again still produces
    // the real unified solid rather than replaying the removed result.
    doc["features"].push_back({{"id", "f2"}, {"type", "refine"},
                                {"params", {{"body", "f1"}}}});
    const auto rebuilt = compile_document(doc, json::object(), cache.get());
    const auto* rebuilt_status = status_of(rebuilt, "f2");
    REQUIRE(rebuilt_status != nullptr);
    REQUIRE_MESSAGE(rebuilt_status->ok, rebuilt_status->error);
    CHECK(rebuilt_status->data.at("changed") == true);
    REQUIRE(rebuilt.shapes.size() == 1);
    CHECK(refine_count(rebuilt.shapes[0], TopAbs_FACE) == 6);
    CHECK(refine_count(rebuilt.shapes[0], TopAbs_EDGE) == 12);
}

TEST_CASE("refine remains an editable feature through downstream edits and undo") {
    using namespace chudware::doc;
    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineUndo").at("doc_id");
    const auto imported = doc_apply_ops(id, -1, json::array({
        fixture.import_op(), {{"op", "set_material"}, {"key", "pla"}}
    }), false);
    REQUIRE(imported.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    const std::string source_id = imported.at("id_map").at("$0");
    const auto path = std::filesystem::temp_directory_path() / (id + "_refine.step+");
    doc_save(id, path.string());  // bake the import before building the editable suffix
    const double mass = doc_eval_mass(id, 0).at("mass_g").get<double>();
    const auto refined = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature",
            {{"type", "refine"}, {"name", "Refine"},
             {"params", json::object()}, {"refs", {{"body", source_id}}}}}}
    }), false);
    const auto& status = refined.at("rebuild").at("feature_status").back();
    REQUIRE_MESSAGE(status.at("ok").get<bool>(), status_err(status));
    CHECK(status.at("data").at("changed") == true);
    CHECK(doc_eval_mass(id, 0).at("mass_g").get<double>() == doctest::Approx(mass));
    const auto refined_id = refined.at("id_map").at("$0");
    const auto moved = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature",
            {{"type", "transform"}, {"name", "Move"},
             {"params", {{"body", refined_id}, {"translate", {2.0, 0.0, 0.0}}}}}}}
    }), false);
    const std::string move_id = moved.at("id_map").at("$0");
    REQUIRE(moved.at("rebuild").at("feature_status").back().at("ok").get<bool>());
    const auto edited = doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", move_id}, {"params", {{"translate", {5.0, 0.0, 0.0}}}}}
    }), false);
    REQUIRE(edited.at("rebuild").at("feature_status")[1].at("ok").get<bool>());
    CHECK(edited.at("tree").at("features")[1].at("type") == "refine");
    CHECK(edited.at("tree").at("features")[2].at("params").at("translate")[0] == 5.0);
    const auto undone_edit = doc_undo(id);
    CHECK(undone_edit.at("tree").at("features")[1].at("type") == "refine");
    CHECK(undone_edit.at("tree").at("features")[2].at("params").at("translate")[0] == 2.0);
    const auto undone_move = doc_undo(id);
    CHECK(undone_move.at("tree").at("features").size() == 2);
    CHECK(undone_move.at("tree").at("features")[1].at("type") == "refine");
    const auto undone_refine = doc_undo(id);
    CHECK(undone_refine.at("tree").at("features").size() == 1);
    CHECK(undone_refine.at("tree").at("material").at("key") == "pla");
    doc_redo(id);  // restore refine
    doc_redo(id);  // restore the downstream transform
    doc_redo(id);  // restore its edit
    const json saved = doc_save(id, path.string());
    CHECK(saved.at("cache").at("checkpoints").at("full_result") == true);
    doc_close(id);
    const json reopened = doc_open(path.string());
    CHECK(reopened.at("cache").at("features_executed") == 0);
    const std::string reopened_id = reopened.at("doc_id");
    CHECK(doc_tree(reopened_id).at("tree").at("features")[1].at("type") == "refine");
    CHECK(doc_eval_mass(reopened_id, 0).at("mass_g").get<double>() == doctest::Approx(mass));
    doc_close(reopened_id);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST_CASE("refine is honest about no change and rejects unsafe finish and references") {
    using namespace chudware::doc;
    SUBCASE("a plain box has an editable no-change result") {
        json doc = {{"features", json::array({
            {{"id", "f1"}, {"type", "box"}, {"length", 10}, {"width", 10}, {"height", 10}}
        })}};
        auto cache = make_compile_cache();
        const auto before = compile_document(doc, json::object(), cache.get());
        REQUIRE(before.ok);
        doc["features"].push_back({{"id", "f2"}, {"type", "refine"}});
        const auto after = compile_document(doc, json::object(), cache.get());
        const auto* st = status_of(after, "f2");
        REQUIRE(st != nullptr);
        REQUIRE_MESSAGE(st->ok, st->error);
        CHECK(st->data.at("attempted") == true);
        CHECK(st->data.at("changed") == false);
        CHECK_FALSE(st->warning.empty());
        CHECK(after.shapes[0].IsSame(before.shapes[0]));
        CHECK(refine_difference(before.shapes[0], after.shapes[0]) < 1e-9);
        CHECK(refine_difference(after.shapes[0], before.shapes[0]) < 1e-9);
    }
    SUBCASE("a finish on a face that would merge is refused atomically") {
        RefineSplitFixture fixture;
        const std::string id = doc_new("part", "RefineFinish").at("doc_id");
        const auto imported = doc_apply_ops(id, -1, json::array({fixture.import_op()}), false);
        REQUIRE(imported.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
        const auto input = compile_document(doc_tree(id).at("tree"), json::object());
        REQUIRE(input.ok);
        const int face = refine_face_at(input.shapes.at(0), 5.0, 10.0);
        REQUIRE(face > 0);
        const json selector = doc_resolve_pick(id, 1, "face", face).at("selector");
        doc_apply_ops(id, -1, json::array({
            {{"op", "set_appearance"}, {"id", "b1"}, {"faces", json::array({selector})},
             {"color", {1.0, 0.0, 0.0}}}
        }), false);
        const json before = doc_tree(id);
        const auto rejected = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
        }), false);
        const auto& st = rejected.at("rebuild").at("feature_status").back();
        CHECK_FALSE(st.at("ok").get<bool>());
        CHECK(status_err(st).find("finish") != std::string::npos);
        CHECK(st.at("data").at("changed") == false);
        CHECK(doc_tree(id) == before);
        doc_close(id);
    }
    SUBCASE("a newly added ambiguous downstream edge reference invalidates a cached refine") {
        RefineSplitFixture fixture;
        json doc = {{"features", json::array({fixture.feature()})}};
        auto cache = make_compile_cache();
        const auto before = compile_document(doc, json::object(), cache.get());
        REQUIRE(before.ok);
        TopTools_IndexedMapOfShape edges;
        TopExp::MapShapes(before.shapes[0], TopAbs_EDGE, edges);
        json seam;
        for (int i = 1; i <= edges.Extent(); ++i) {
            const TopoInfo info = edge_info(TopoDS::Edge(edges.FindKey(i)), i - 1);
            if (std::abs(info.centroid.x() - 10.0) < 1e-7 &&
                std::abs(info.centroid.z() - 10.0) < 1e-7) {
                seam = make_pick_selector(before.shapes[0], "edge", i, std::nullopt);
                break;
            }
        }
        REQUIRE(seam.is_object());
        doc["features"].push_back({{"id", "f2"}, {"type", "refine"}});
        const auto safe = compile_document(doc, json::object(), cache.get());
        REQUIRE_MESSAGE(status_of(safe, "f2")->ok, status_of(safe, "f2")->error);
        doc["features"].push_back({{"id", "f3"}, {"type", "fillet"}, {"radius", 1.0},
                                   {"edges", json::array({seam})}});
        const auto rejected = compile_document(doc, json::object(), cache.get());
        const auto* st = status_of(rejected, "f2");
        REQUIRE(st != nullptr);
        CHECK_FALSE(st->reused);
        CHECK_FALSE(st->ok);
        CHECK(st->error.find("topology reference") != std::string::npos);
        CHECK(st->data.at("changed") == false);
    }
}

TEST_CASE("refine preserves an unchanged face finish and permits a post-refine reference") {
    using namespace chudware::doc;
    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefinePreservesFinish").at("doc_id");
    const auto imported = doc_apply_ops(id, -1, json::array({fixture.import_op()}), false);
    REQUIRE(imported.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    const auto source = compile_document(doc_tree(id).at("tree"), json::object());
    REQUIRE(source.ok);
    const int end_face = refine_face_at(source.shapes.at(0), 0.0, 5.0);
    REQUIRE(end_face > 0);
    const json end_pick = doc_resolve_pick(id, 1, "face", end_face).at("selector");
    doc_apply_ops(id, -1, json::array({
        {{"op", "set_appearance"}, {"id", "b1"}, {"faces", json::array({end_pick})},
         {"color", {1.0, 0.0, 0.0}}}
    }), false);
    const auto refined = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    const auto& st = refined.at("rebuild").at("feature_status").back();
    REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    REQUIRE(st.at("data").at("changed").get<bool>());
    const auto rendered = doc_tessellate_bodies(id);
    REQUIRE(rendered.size() == 1);
    int red_faces = 0;
    for (const auto& region : rendered[0].appearance_regions)
        if (region.color[0] == doctest::Approx(1.0) &&
            region.color[1] == doctest::Approx(0.0) &&
            region.color[2] == doctest::Approx(0.0))
            red_faces += static_cast<int>(region.face_count);
    CHECK(red_faces == 1);

    // This merged top face exists only after refine; a real downstream datum
    // deliberately authored against that output is not a stale input reference.
    const auto result = compile_document(doc_tree(id).at("tree"), json::object());
    REQUIRE(result.ok);
    const int top = refine_face_at(result.shapes.at(0), 10.0, 10.0);
    REQUIRE(top > 0);
    const json top_pick = doc_resolve_pick(id, 1, "face", top).at("selector");
    const auto datum = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature",
            {{"type", "point"}, {"name", "Top centre"},
             {"params", {{"method", "center"}}}, {"refs", {{"target", top_pick}}}}}}
    }), false);
    for (const auto& row : datum.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(row.at("ok").get<bool>(), status_err(row));
    CHECK(datum.at("tree").at("features")[1].at("type") == "refine");
    doc_close(id);
}

TEST_CASE("refine refuses invalid input without repairing or committing it") {
    using namespace chudware::doc;
    TopoDS_Shape broken = BRepPrimAPI_MakeBox(20, 30, 40).Shape();
    TopExp_Explorer shells(broken, TopAbs_SHELL);
    REQUIRE(shells.More());
    TopoDS_Shell shell = TopoDS::Shell(shells.Current());
    shell.Free(Standard_True);
    TopExp_Explorer faces(shell, TopAbs_FACE);
    REQUIRE(faces.More());
    const TopoDS_Face face = TopoDS::Face(faces.Current());
    BRep_Builder builder;
    builder.Remove(shell, face);
    builder.Add(shell, face.Reversed());
    REQUIRE_FALSE(BRepCheck_Analyzer(broken).IsValid());

    const std::string id = doc_new("part", "RefineInvalid").at("doc_id");
    const auto path = std::filesystem::temp_directory_path() / (id + "_refine_invalid.brep");
    REQUIRE(BRepTools::Write(broken, path.string().c_str()));
    const auto imported = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature",
            {{"type", "import"}, {"params", {{"source_path", path.string()}, {"format", "brep"}}}}}}
    }), false);
    REQUIRE(imported.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    const json before = doc_tree(id);
    const auto rejected = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    const auto& st = rejected.at("rebuild").at("feature_status").back();
    CHECK_FALSE(st.at("ok").get<bool>());
    CHECK(st.at("data").at("attempted") == false);
    CHECK(st.at("data").at("changed") == false);
    CHECK(status_err(st).find("valid solid") != std::string::npos);
    CHECK(doc_tree(id) == before);
    doc_close(id);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST_CASE("refine cache rechecks finishes rather than replaying an unsafe result") {
    using namespace chudware::doc;
    RefineSplitFixture fixture;
    json doc = {{"features", json::array({fixture.feature()})}};
    auto cache = make_compile_cache();
    const auto input = compile_document(doc, json::object(), cache.get());
    REQUIRE(input.ok);
    const int split_face = refine_face_at(input.shapes[0], 5.0, 10.0);
    REQUIRE(split_face > 0);
    json selector = make_pick_selector(input.shapes[0], "face", split_face, std::nullopt);
    REQUIRE(selector.is_object());
    selector.erase("hint_index");
    selector.erase("owner_feature");
    for (const char* key : {"axis_point", "major_radius", "minor_radius", "torus_axis", "torus_center"})
        selector.erase(key);
    doc["features"].push_back({{"id", "f2"}, {"type", "refine"}});
    const auto refined = compile_document(doc, json::object(), cache.get());
    REQUIRE_MESSAGE(status_of(refined, "f2")->ok, status_of(refined, "f2")->error);
    doc["face_appearances"]["b1"]["old-face"] =
        {{"selector", selector}, {"appearance", {{"color", {1.0, 0.0, 0.0}}}}};
    const auto rejected = compile_document(doc, json::object(), cache.get());
    const auto* st = status_of(rejected, "f2");
    REQUIRE(st != nullptr);
    CHECK_FALSE(st->reused);
    CHECK_FALSE(st->ok);
    CHECK(st->error.find("finish") != std::string::npos);
    CHECK(st->data.at("changed") == false);
}

TEST_CASE("refine targets the current multibody solid without reassigning materials") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "RefineMultibody").at("doc_id");
    const auto before = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "One"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Two"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0},
                        {"at", {30.0, 0.0, 0.0}}, {"merge", false}}}}}},
        {{"op", "set_material"}, {"id", "b1"}, {"key", "steel_1045"}},
        {{"op", "set_material"}, {"id", "b2"}, {"key", "pla"}}
    }), false);
    const std::string first = before.at("id_map").at("$0");
    const json original_mass = doc_eval_mass(id, 0);
    REQUIRE(original_mass.at("bodies").size() == 2);
    const auto result = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    const auto& st = result.at("rebuild").at("feature_status").back();
    REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    CHECK(st.at("data").at("changed") == false);
    const json refined_mass = doc_eval_mass(id, 0);
    CHECK(refined_mass.at("bodies")[0].at("material") == original_mass.at("bodies")[0].at("material"));
    CHECK(refined_mass.at("bodies")[1].at("material") == original_mass.at("bodies")[1].at("material"));
    CHECK(refined_mass.at("mass_g") == original_mass.at("mass_g"));

    const json snapshot = doc_tree(id);
    const auto rejected = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature",
            {{"type", "refine"}, {"params", {{"body", first}}}}}}
    }), false);
    CHECK_FALSE(rejected.at("rebuild").at("feature_status").back().at("ok").get<bool>());
    CHECK(status_err(rejected.at("rebuild").at("feature_status").back()).find("reorder") !=
          std::string::npos);
    CHECK(doc_tree(id) == snapshot);
    doc_close(id);
}

TEST_CASE("refine checks the same query domains and readback fields as downstream fillets") {
    using namespace chudware::doc;
    json query{{"of", "edge"}, {"parallel", "x"}, {"side", "top"}};
    SUBCASE("lowercase query with centroid readback") {
        query["centroid"] = {5.0, 0.0, 10.0};
    }
    SUBCASE("uppercase domain without query kind") { query["of"] = "EDGE"; }
    SUBCASE("uppercase domain with centroid readback") {
        query["of"] = "EDGE";
        query["centroid"] = {5.0, 0.0, 10.0};
    }

    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineQueryGuard").at("doc_id");
    const auto imported = doc_apply_ops(id, -1, json::array({fixture.import_op()}), false);
    REQUIRE(imported.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    const json old_picks = doc_query(id, query);
    REQUIRE(old_picks.at("count").get<int>() > 1);
    const auto refined = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    REQUIRE_MESSAGE(refined.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                    status_err(refined.at("rebuild").at("feature_status").back()));
    REQUIRE(refined.at("rebuild").at("feature_status").back().at("data").at("changed").get<bool>());
    const json new_picks = doc_query(id, query);
    CHECK(old_picks.at("count").get<int>() > new_picks.at("count").get<int>());

    const json before = doc_tree(id);
    const auto rejected = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"params", {{"radius", 0.5}}},
                                                 {"refs", {{"edges", query}}}}}}
    }), false);
    const auto& st = rejected.at("rebuild").at("feature_status")[1];
    CHECK_FALSE(st.at("ok").get<bool>());
    CHECK(st.at("data").at("candidate_changed") == true);
    CHECK(st.at("data").at("changed") == false);
    CHECK(status_err(st).find("topology reference") != std::string::npos);
    CHECK(doc_tree(id) == before);
    CHECK(doc_tessellate_bodies(id).size() == 1);
    doc_close(id);
}

TEST_CASE("refine permits a uniquely preserved uppercase edge query") {
    using namespace chudware::doc;
    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineSafeQuery").at("doc_id");
    const auto imported = doc_apply_ops(id, -1, json::array({fixture.import_op()}), false);
    REQUIRE(imported.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    const json query{{"of", "EDGE"}, {"parallel", "z"}, {"near", {0.0, 0.0, 5.0}},
                     {"centroid", {0.0, 0.0, 5.0}}};
    REQUIRE(doc_query(id, query).at("count") == 1);
    const auto refined = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    REQUIRE(refined.at("rebuild").at("feature_status").back().at("data").at("changed").get<bool>());
    REQUIRE(doc_query(id, query).at("count") == 1);
    const auto dressed = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"params", {{"radius", 0.5}}},
                                                 {"refs", {{"edges", query}}}}}}
    }), false);
    for (const auto& st : dressed.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    CHECK(doc_tessellate_bodies(id).size() == 1);
    CHECK(dressed.at("volume").get<double>() < 2000.0);
    doc_close(id);
}

TEST_CASE("no-change refine never resurrects an explicit old source body") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "RefineConsumption").at("doc_id");
    const auto built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 20.0}, {"width", 20.0}, {"height", 20.0}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    const std::string source = built.at("id_map").at("$0");
    const std::string refined = built.at("id_map").at("$1");
    REQUIRE(built.at("rebuild").at("feature_status")[1].at("ok").get<bool>());
    REQUIRE(built.at("rebuild").at("feature_status")[1].at("data").at("changed") == false);
    REQUIRE(doc_tessellate_bodies(id).size() == 1);

    SUBCASE("unsupported modifier of the original is refused atomically") {
        const json before = doc_tree(id);
        const auto rejected = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "shell"},
                {"params", {{"thickness", 1.0}, {"body", source}}}}}}
        }), false);
        const auto& st = rejected.at("rebuild").at("feature_status")[1];
        CHECK_FALSE(st.at("ok").get<bool>());
        CHECK(st.at("data").at("candidate_changed") == false);
        CHECK(st.at("data").at("changed") == false);
        CHECK(status_err(st).find("superseded source body") != std::string::npos);
        CHECK(doc_tree(id) == before);
        CHECK(doc_tessellate_bodies(id).size() == 1);
        CHECK(doc_eval_mass(id, 1).at("volume_mm3").get<double>() == doctest::Approx(8000.0));
    }
    SUBCASE("a body-selector spelling of the old source is also refused") {
        const json before = doc_tree(id);
        const json body{{"kind", "body"}, {"owner_feature", source}};
        const auto rejected = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "shell"},
                {"params", {{"thickness", 1.0}, {"body", body}}}}}}
        }), false);
        const auto& st = rejected.at("rebuild").at("feature_status")[1];
        CHECK_FALSE(st.at("ok").get<bool>());
        CHECK(status_err(st).find("superseded source body") != std::string::npos);
        CHECK(doc_tree(id) == before);
        CHECK(doc_tessellate_bodies(id).size() == 1);
    }
    SUBCASE("modifier of the refine result consumes the correct body") {
        const auto shell = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "shell"},
                {"params", {{"thickness", 1.0}, {"body", refined}}}}}}
        }), false);
        for (const auto& st : shell.at("rebuild").at("feature_status"))
            REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
        CHECK(doc_tessellate_bodies(id).size() == 1);
        CHECK(doc_eval_mass(id, 1).at("volume_mm3").get<double>() == doctest::Approx(2168.0));
    }
    SUBCASE("transform follows the original source through refine") {
        const auto moved = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "transform"},
                {"params", {{"body", source}, {"translate", {30.0, 0.0, 0.0}}}}}}}
        }), false);
        for (const auto& st : moved.at("rebuild").at("feature_status"))
            REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
        CHECK(doc_tessellate_bodies(id).size() == 1);
        CHECK(doc_eval_mass(id, 1).at("volume_mm3").get<double>() == doctest::Approx(8000.0));
        CHECK(doc_bbox(id).at("center")[0].get<double>() == doctest::Approx(30.0));
    }
    doc_close(id);
}

TEST_CASE("refine rejects an old ancestor target even after an in-place transform") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "RefineAncestorConsumption").at("doc_id");
    const auto built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 20.0}, {"width", 20.0}, {"height", 20.0}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "transform"},
            {"params", {{"body", "$0"}, {"translate", {5.0, 0.0, 0.0}}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    for (const auto& st : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    const std::string source = built.at("id_map").at("$0");
    const json before = doc_tree(id);
    const auto rejected = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "shell"},
            {"params", {{"thickness", 1.0}, {"body", source}}}}}}
    }), false);
    const auto& st = rejected.at("rebuild").at("feature_status")[2];
    CHECK_FALSE(st.at("ok").get<bool>());
    CHECK(status_err(st).find("superseded source body") != std::string::npos);
    CHECK(doc_tree(id) == before);
    CHECK(doc_tessellate_bodies(id).size() == 1);
    doc_close(id);
}

TEST_CASE("changed refine also guards old-source consumers but permits lineage-aware transforms") {
    using namespace chudware::doc;
    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineChangedConsumption").at("doc_id");
    const auto built = doc_apply_ops(id, -1, json::array({
        fixture.import_op(),
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    const std::string source = built.at("id_map").at("$0");
    REQUIRE(built.at("rebuild").at("feature_status")[1].at("data").at("changed").get<bool>());
    SUBCASE("old-source shell is refused") {
        const json before = doc_tree(id);
        const auto rejected = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "shell"},
                {"params", {{"thickness", 1.0}, {"body", source}}}}}}
        }), false);
        const auto& st = rejected.at("rebuild").at("feature_status")[1];
        CHECK_FALSE(st.at("ok").get<bool>());
        CHECK(st.at("data").at("candidate_changed") == true);
        CHECK(status_err(st).find("superseded source body") != std::string::npos);
        CHECK(doc_tree(id) == before);
    }
    SUBCASE("old-source transform operates on refined topology") {
        const auto moved = doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "transform"},
                {"params", {{"body", source}, {"translate", {30.0, 0.0, 0.0}}}}}}}
        }), false);
        for (const auto& st : moved.at("rebuild").at("feature_status"))
            REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
        const auto result = compile_document(doc_tree(id).at("tree"), json::object());
        REQUIRE(result.ok);
        REQUIRE(result.shapes.size() == 1);
        CHECK(refine_count(result.shapes[0], TopAbs_FACE) == 6);
        CHECK(result.volume == doctest::Approx(2000.0));
    }
    doc_close(id);
}

TEST_CASE("refine checks face finishes using final multibody order") {
    using namespace chudware::doc;
    bool merged_face = false;
    SUBCASE("a merged face finish is refused after an earlier body moves") { merged_face = true; }
    SUBCASE("an unchanged end face finish survives that same reordering") {}

    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineFinalFinishOrder").at("doc_id");
    const auto built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0},
                        {"at", {-30.0, 0.0, 0.0}}}}}}},
        fixture.import_op(),
        {{"op", "add_feature"}, {"feature", {{"type", "transform"},
            {"params", {{"body", "$0"}, {"translate", {0.0, 0.0, 20.0}}}}}}}
    }), false);
    for (const auto& st : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    const std::string source = built.at("id_map").at("$1");
    const std::string move = built.at("id_map").at("$2");
    const auto compiled = compile_document(doc_tree(id).at("tree"), json::object());
    REQUIRE(compiled.ok);
    REQUIRE(compiled.shapes.size() == 2);
    // The earlier box was moved last, so the split import is now final b1.
    const int face = merged_face ? refine_face_at(compiled.shapes[0], 5.0, 10.0)
                                 : refine_face_at(compiled.shapes[0], 0.0, 5.0);
    REQUIRE(face > 0);
    const json pick = doc_resolve_pick(id, 1, "face", face).at("selector");
    const auto painted = doc_apply_ops(id, -1, json::array({
        {{"op", "set_appearance"}, {"id", "b1"}, {"faces", json::array({pick})},
         {"color", {1.0, 0.0, 0.0}}}
    }), false);
    for (const auto& st : painted.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    const auto red_faces = [](const aicm::AicmBody& body) {
        int n = 0;
        for (const auto& region : body.appearance_regions)
            if (region.color[0] == doctest::Approx(1.0) &&
                region.color[1] == doctest::Approx(0.0) &&
                region.color[2] == doctest::Approx(0.0))
                n += static_cast<int>(region.face_count);
        return n;
    };
    const auto before_render = doc_tessellate_bodies(id);
    REQUIRE(before_render.size() == 2);
    REQUIRE(red_faces(before_render[0]) == 1);
    const json before = doc_tree(id);
    const auto attempt = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"before", move}, {"feature",
            {{"type", "refine"}, {"params", json::object()}, {"refs", {{"body", source}}}}}}
    }), false);
    const auto& st = attempt.at("rebuild").at("feature_status")[2];
    if (merged_face) {
        CHECK_FALSE(st.at("ok").get<bool>());
        CHECK(st.at("data").at("candidate_changed") == true);
        CHECK(st.at("data").at("changed") == false);
        CHECK(status_err(st).find("finish") != std::string::npos);
        CHECK(doc_tree(id) == before);
    } else {
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
        CHECK(st.at("data").at("changed") == true);
        const auto after_render = doc_tessellate_bodies(id);
        REQUIRE(after_render.size() == 2);
        CHECK(red_faces(after_render[0]) == 1);
        CHECK(red_faces(after_render[1]) == 0);
        const auto after = compile_document(doc_tree(id).at("tree"), json::object());
        REQUIRE(after.ok);
        CHECK(refine_count(after.shapes[0], TopAbs_FACE) == 6);
        CHECK(after.volume == doctest::Approx(3000.0));
    }
    doc_close(id);
}

TEST_CASE("refine respects real associative Convert Entities face and edge sources") {
    using namespace chudware::doc;
    bool edge = false;
    bool merged = false;
    SUBCASE("unchanged end face remains associated") {}
    SUBCASE("unchanged end edge remains associated") { edge = true; }
    SUBCASE("merged face source is refused") { merged = true; }
    SUBCASE("merged edge source is refused") { edge = true; merged = true; }

    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineConvertedSource").at("doc_id");
    const auto imported = doc_apply_ops(id, -1, json::array({fixture.import_op()}), false);
    REQUIRE(imported.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    const auto source = compile_document(doc_tree(id).at("tree"), json::object());
    REQUIRE(source.ok);
    REQUIRE(source.shapes.size() == 1);
    const int index = edge
        ? (merged ? refine_edge_at(source.shapes[0], 5.0, 10.0)
                  : refine_edge_at(source.shapes[0], 0.0, 5.0))
        : (merged ? refine_face_at(source.shapes[0], 5.0, 10.0)
                  : refine_face_at(source.shapes[0], 0.0, 5.0));
    REQUIRE(index > 0);
    const std::string kind = edge ? "edge" : "face";
    const json pick = doc_resolve_pick(id, 1, kind, index).at("selector");
    const auto sketched = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"},
            {"params", {{"entities", json::array()}, {"constraints", json::array()}}},
            {"refs", {{"plane", merged ? "plane.top" : "plane.right"}}}}}}
    }), false);
    REQUIRE_MESSAGE(sketched.at("rebuild").at("feature_status").back().at("ok").get<bool>(),
                    status_err(sketched.at("rebuild").at("feature_status").back()));
    const std::string sketch = sketched.at("id_map").at("$0");
    const auto converted = doc_apply_ops(id, -1, json::array({
        {{"op", "sketch_convert"}, {"sketch", sketch},
         {"refs", json::array({json{{"kind", kind}, {"selector", pick}}})}}
    }), false);
    for (const auto& st : converted.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    const json& before_sketch = converted.at("tree").at("features")[1];
    const json& before_refs = before_sketch.at("params").at("external_refs");
    REQUIRE(before_refs.size() == 1);
    REQUIRE(before_refs[0].at("source").at("kind") == kind);
    REQUIRE(before_refs[0].at("source").at("selector").is_object());
    REQUIRE_FALSE(before_refs[0].value("stale", true));
    const json entity_ids = before_refs[0].at("entity_ids");
    REQUIRE(entity_ids.size() == (edge ? 1u : 4u));
    const json before = doc_tree(id);

    const auto attempt = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"before", sketch}, {"feature",
            {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    const auto& st = attempt.at("rebuild").at("feature_status")[1];
    if (merged) {
        CHECK_FALSE(st.at("ok").get<bool>());
        CHECK(st.at("data").at("candidate_changed") == true);
        CHECK(st.at("data").at("changed") == false);
        CHECK(status_err(st).find("topology reference") != std::string::npos);
        CHECK(doc_tree(id) == before);
    } else {
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
        CHECK(st.at("data").at("changed") == true);
        for (const auto& row : attempt.at("rebuild").at("feature_status"))
            REQUIRE_MESSAGE(row.at("ok").get<bool>(), status_err(row));
        const json& after_sketch = attempt.at("tree").at("features")[2];
        const json& after_ref = after_sketch.at("params").at("external_refs")[0];
        CHECK_FALSE(after_ref.value("stale", true));
        CHECK(after_ref.at("entity_ids") == entity_ids);
        CHECK(after_sketch.at("params").at("entities").size() == entity_ids.size());
        const auto result = compile_document(doc_tree(id).at("tree"), json::object());
        REQUIRE(result.ok);
        REQUIRE(result.shapes.size() == 1);
        CHECK(refine_count(result.shapes[0], TopAbs_FACE) == 6);
        CHECK(result.volume == doctest::Approx(2000.0));
    }
    doc_close(id);
}

TEST_CASE("refine accepts all default-face query spellings on an unchanged end face") {
    using namespace chudware::doc;
    json query{{"kind", "query"}, {"side", "left"}, {"centroid", {0.0, 5.0, 5.0}}};
    SUBCASE("omitted domain") {}
    SUBCASE("null domain") { query["of"] = nullptr; }
    SUBCASE("empty domain") { query["of"] = ""; }
    SUBCASE("uppercase domain") { query["of"] = "FACE"; }
    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineDefaultFaceQuery").at("doc_id");
    const auto built = doc_apply_ops(id, -1, json::array({
        fixture.import_op(),
        {{"op", "add_feature"}, {"feature", {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    REQUIRE_MESSAGE(built.at("rebuild").at("feature_status")[1].at("ok").get<bool>(),
                    status_err(built.at("rebuild").at("feature_status")[1]));
    REQUIRE(built.at("rebuild").at("feature_status")[1].at("data").at("changed").get<bool>());
    REQUIRE(doc_query(id, query).at("count") == 1);
    const auto shell = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "shell"},
            {"params", {{"thickness", 1.0}}}, {"refs", {{"remove", query}}}}}}
    }), false);
    for (const auto& st : shell.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    CHECK(doc_tessellate_bodies(id).size() == 1);
    CHECK(shell.at("volume").get<double>() < 2000.0);
    doc_close(id);
}

TEST_CASE("refine preserves final finishes through a zero-motion transform or copy") {
    using namespace chudware::doc;
    bool copy = false;
    SUBCASE("in-place transform") {}
    SUBCASE("separate copied body") { copy = true; }
    RefineSplitFixture fixture;
    const std::string id = doc_new("part", "RefineIdentityFinish").at("doc_id");
    const auto built = doc_apply_ops(id, -1, json::array({
        fixture.import_op(),
        {{"op", "add_feature"}, {"feature", {{"type", "transform"},
            {"params", {{"body", "$0"}, {"copy", copy}}}}}}
    }), false);
    for (const auto& st : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    const std::string move = built.at("id_map").at("$1");
    const int ordinal = copy ? 2 : 1;
    const auto baseline = compile_document(doc_tree(id).at("tree"), json::object());
    REQUIRE(baseline.ok);
    REQUIRE(baseline.shapes.size() == static_cast<std::size_t>(ordinal));
    const int face = refine_face_at(baseline.shapes[ordinal - 1], 0.0, 5.0);
    REQUIRE(face > 0);
    const json pick = doc_resolve_pick(id, ordinal, "face", face).at("selector");
    doc_apply_ops(id, -1, json::array({
        {{"op", "set_appearance"}, {"id", "b" + std::to_string(ordinal)},
         {"faces", json::array({pick})}, {"color", {1.0, 0.0, 0.0}}}
    }), false);
    const auto attempt = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"before", move}, {"feature",
            {{"type", "refine"}, {"params", json::object()}}}}
    }), false);
    for (const auto& st : attempt.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(st.at("ok").get<bool>(), status_err(st));
    CHECK(attempt.at("rebuild").at("feature_status")[1].at("data").at("changed") == true);
    const auto bodies = doc_tessellate_bodies(id);
    REQUIRE(bodies.size() == static_cast<std::size_t>(ordinal));
    int red_faces = 0;
    for (const auto& region : bodies[ordinal - 1].appearance_regions)
        if (region.color[0] == doctest::Approx(1.0) &&
            region.color[1] == doctest::Approx(0.0) &&
            region.color[2] == doctest::Approx(0.0))
            red_faces += static_cast<int>(region.face_count);
    CHECK(red_faces == 1);
    doc_close(id);
}

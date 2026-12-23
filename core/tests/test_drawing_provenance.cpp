// Drawing provenance (core/doc/drawing.cpp hlr_project): every projected line and circle in
// drawing_get names the model edge it was drawn from — body ordinal, TopExp edge id and the
// stable sid — in exactly doc_query's numbering, so an agent holding a sid can find its
// projection. Built on a 100x10x40 upright plate with four identical Ø6 holes drilled along Y:
// the four holes project as four EQUAL circles in the front view, the case a size match cannot
// tell apart.
#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <array>
#include <cmath>
#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakePolygon.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakePrism.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <Bnd_Box.hxx>
#include <TopoDS_Shape.hxx>
#include <BRep_Builder.hxx>
#include <BRepAdaptor_Curve.hxx>
#include <IntCurvesFace_ShapeIntersector.hxx>
#include <TopExp.hxx>
#include <gp_Vec.hxx>
#include <TopoDS_Face.hxx>
#include <TopExp_Explorer.hxx>
#include <BRep_Tool.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <gp.hxx>
#include <gp_Circ.hxx>
#include <gp_Lin.hxx>
#include <gp_XY.hxx>

#include "doc/annot_draw.h"
#include "doc/drawing.h"
#include "doc/drawing_session.h"
#include "doc/export2d.h"
#include "doc/session.h"
#include "doc/stepplus.h"

using json = nlohmann::json;
namespace doc = chudware::doc;

namespace {
json dimv(double v) { return json{{"value", v}, {"expr", nullptr}}; }

constexpr std::array<double, 4> kHoleX = {-36.0, -12.0, 12.0, 36.0};

std::string make_cross_hole_plate() {
    json nr = doc::doc_new("part", "CrossHolePlate");
    const std::string id = nr.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Plate"},
             {"params", {{"length", dimv(100)}, {"width", dimv(10)}, {"height", dimv(40)}}}}}},
    });
    for (std::size_t i = 0; i < kHoleX.size(); ++i)
        ops.push_back(json{{"op", "add_feature"},
                           {"feature", {{"type", "cylinder"}, {"name", "Hole" + std::to_string(i + 1)},
                                        {"params", {{"radius", dimv(3)}, {"height", dimv(20)},
                                                    {"at", json::array({kHoleX[i], 0.0, 0.0})},
                                                    {"axis", json::array({0, 1, 0})},
                                                    {"mode", "cut"}}}}}});
    doc::doc_apply_ops(id, -1, ops, false);
    return id;
}

// Returns a pointer INTO `full`: iterate the stored array by reference, never a
// json::value() copy (a pointer into that temporary dangles once the loop ends).
const json* find_view(const json& full, const std::string& view_id) {
    for (const json& sheet : full.at("sheets")) {
        if (!sheet.contains("views")) continue;
        for (const json& view : sheet.at("views"))
            if (view.value("view_id", std::string()) == view_id) return &view;
    }
    return nullptr;
}
}  // namespace

TEST_CASE("drawing_get carries body + TopExp edge id + doc_query sid on every projected edge") {
    const std::string src = make_cross_hole_plate();
    json created = doc::drawing_new(json::object(), json::object(), "Provenance", src);
    const std::string did = created.at("doc_id").get<std::string>();
    const double px = 150.0, py = 150.0;
    json av = doc::drawing_add_view(did, "base", "front", "s1", json(1.0),
                                    json::array({px, py}), json(nullptr));
    const std::string vid = av.at("view_id").get<std::string>();

    // doc_query's own numbering: (body, topo) -> sid for every edge, and the four hole walls.
    std::map<std::pair<int, int>, std::string> edge_sid;
    // Bind the reply first: ranging over doc_query(...).at(...) would iterate a reference into
    // a temporary that dies before the loop body runs.
    const json edges = doc::doc_query(src, json{{"of", "edge"}});
    for (const json& m : edges.at("matches"))
        edge_sid[{m.at("body").get<int>(), m.at("topo").get<int>()}] = m.at("sid").get<std::string>();
    json walls = doc::doc_query(src, json{{"of", "face"}, {"surf", "cylinder"}}).at("matches");
    REQUIRE(walls.size() == kHoleX.size());
    std::vector<std::pair<double, std::string>> wall_sids;
    for (const json& m : walls)
        wall_sids.emplace_back(m.at("centroid")[0].get<double>(), m.at("sid").get<std::string>());
    std::sort(wall_sids.begin(), wall_sids.end());

    const json full = doc::drawing_get(did);
    const json* view = find_view(full, vid);
    REQUIRE(view != nullptr);

    // Every polyline has an aligned source record, and on this all-sharp-edge part every one
    // of them names a real model edge whose sid is the one doc_query hands out.
    for (const char* layer : {"visible", "hidden"}) {
        const json& pls = view->at(layer);
        const json& srcs = view->at(std::string(layer) + "_src");
        REQUIRE(srcs.size() == pls.size());
        for (const json& s : srcs) {
            REQUIRE(s.is_object());
            CHECK(s.at("kind") == "edge");
            const auto key = std::make_pair(s.at("body").get<int>(), s.at("edge_id").get<int>());
            REQUIRE(edge_sid.count(key) == 1);
            CHECK(s.at("sid") == edge_sid.at(key));
        }
    }

    // Each hole's wall sid reaches exactly one visible circle, centred on THAT hole's model x.
    const json& arcs = view->at("arcs");
    REQUIRE(arcs.size() == 2 * kHoleX.size());  // front rim + back rim per through hole
    for (std::size_t k = 0; k < kHoleX.size(); ++k) {
        const std::string& wall = wall_sids[k].second;
        std::set<std::pair<long, long>> centres;
        int visible = 0;
        for (const json& arc : arcs) {
            const json& s = arc.at("src");
            REQUIRE(s.is_object());
            const auto key = std::make_pair(s.at("body").get<int>(), s.at("edge_id").get<int>());
            CHECK(s.at("sid") == edge_sid.at(key));
            const json& faces = s.at("face_sids");
            if (std::find(faces.begin(), faces.end(), json(wall)) == faces.end()) continue;
            const double cx = arc.at("center")[0].get<double>();
            const double cy = arc.at("center")[1].get<double>();
            CHECK(std::fabs((cx - px) - kHoleX[k]) < 1e-6);
            CHECK(std::fabs(arc.at("radius").get<double>() - 3.0) < 1e-6);
            centres.insert({std::lround(cx * 1e4), std::lround(cy * 1e4)});
            if (arc.at("layer") == "visible") ++visible;
        }
        CHECK(centres.size() == 1);
        CHECK(visible == 1);
    }

    CHECK(doc::drawing_close(did));
    CHECK(doc::doc_close(src));
}

TEST_CASE("lines worked out together draw the same views at any scale") {
    const TopoDS_Shape block = BRepPrimAPI_MakeBox(40.0, 30.0, 20.0).Shape();
    const TopoDS_Shape ball = BRepPrimAPI_MakeSphere(gp_Pnt(30.0, 10.0, 20.0), 9.0).Shape();
    const std::vector<TopoDS_Shape> bodies = {BRepAlgoAPI_Cut(block, ball).Shape(), ball};
    const auto topology = doc::index_source_topology(bodies);
    const std::vector<std::string> views = {"front", "top", "right", "iso", "back", "left",
                                            "nowhere"};
    for (int round = 0; round < 2; ++round) {
        const auto lines = doc::hide_lines(bodies, views, &topology);
        REQUIRE(lines.size() == views.size());
        CHECK(lines.back() == nullptr);
        for (std::size_t i = 0; i + 1 < views.size(); ++i) {
            REQUIRE(lines[i]);
            for (const double scale : {0.5, 2.0})
                for (const bool hidden : {true, false}) {
                    const auto view = [&](const doc::ViewLines* ready) {
                        return doc::project_view(bodies, views[i], scale, {5.0, 7.0}, hidden, "v1",
                                                 &topology, ready);
                    };
                    const json alone = view(nullptr);
                    CHECK_FALSE(alone["visible"].empty());
                    CHECK(view(lines[i].get()) == alone);
                }
        }
    }
}

TEST_CASE("bodies hide each other's lines and their own") {
    // From the front (looking along +Y): a plate 40 wide and 20 high, 5 thick, with a blind
    // hole of radius 4 from behind. Behind it a rod of radius 3 sticks out 10 on both sides.
    const TopoDS_Shape hole =
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 5, 10), gp_Dir(0, -1, 0)), 4.0, 3.0).Shape();
    const TopoDS_Shape plate =
        BRepAlgoAPI_Cut(BRepPrimAPI_MakeBox(gp_Pnt(-20, 0, 0), 40.0, 5.0, 20.0).Shape(), hole).Shape();
    const TopoDS_Shape rod =
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(-30, 20, 10), gp_Dir(1, 0, 0)), 3.0, 60.0).Shape();
    const std::vector<TopoDS_Shape> bodies = {plate, rod};
    const json front = doc::project_view(bodies, "front", 1.0, {0.0, 0.0}, true, "v1");
    REQUIRE(front["error"].is_null());

    const auto length = [](const json& view, const char* layer, int body, bool inside_plate) {
        double sum = 0.0;
        const json& lines = view[layer];
        for (std::size_t i = 0; i < lines.size(); ++i) {
            if (view[std::string(layer) + "_src"][i].value("body", 0) != body) continue;
            for (std::size_t k = 1; k < lines[i].size(); ++k) {
                const double ax = lines[i][k - 1][0], ay = lines[i][k - 1][1];
                const double bx = lines[i][k][0], by = lines[i][k][1];
                if ((std::abs(0.5 * (ax + bx)) < 20.0) == inside_plate)
                    sum += std::hypot(bx - ax, by - ay);
            }
        }
        return sum;
    };
    // The rod's two outlines show 10 mm on each side; its ends are 6 mm
    // high, and the far half of each lies behind the near half.
    CHECK(length(front, "visible", 2, true) < 0.2);
    CHECK(length(front, "hidden", 2, true) >= 79.8);
    CHECK(length(front, "visible", 2, false) >= 51.8);
    CHECK(length(front, "hidden", 2, false) < 12.2);
    // The hole opens at the back only.
    for (const json& arc : front["arcs"])
        if (std::abs(arc["radius"].get<double>() - 4.0) < 1e-6) CHECK(arc["layer"] == "hidden");
    CHECK(length(front, "hidden", 1, true) > 2.0 * 3.14159 * 4.0 - 0.2);

    // From behind, the rod runs in front of the plate and across its hole.
    const json back = doc::project_view(bodies, "back", 1.0, {0.0, 0.0}, true, "v2");
    REQUIRE(back["error"].is_null());
    CHECK(length(back, "visible", 2, true) >= 79.8);
    CHECK(length(back, "hidden", 2, true) < 0.2);
}

TEST_CASE("the groove between two merged tubes is drawn") {
    // The tubes barely overlap, so the groove is only about 16 degrees wide.
    const auto tube = [](double x) {
        return BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(x, 0, 0), gp_Dir(0, 0, 1)), 5.0, 50.0).Shape();
    };
    const TopoDS_Shape pair = BRepAlgoAPI_Fuse(tube(-4.95), tube(4.95)).Shape();
    const json front = doc::project_view({pair}, "front", 1.0, {0.0, 0.0}, true, "v1");
    REQUIRE(front["error"].is_null());
    double groove = 0.0;
    for (const json& line : front["visible"]) {
        const double ax = line.front()[0], ay = line.front()[1];
        const double bx = line.back()[0], by = line.back()[1];
        if (std::abs(ax) < 0.01 && std::abs(bx) < 0.01) groove += std::abs(by - ay);
    }
    CHECK(groove >= 49.8);
}

TEST_CASE("the floor of a groove finer than the hiding mesh is drawn") {
    // A bar 200 long, with a groove along its front whose floor is 0.03 wide.
    BRepBuilderAPI_MakePolygon profile;
    for (const auto& [y, z] : {std::pair{0.0, 0.0}, {20.0, 0.0}, {20.0, 20.0}, {0.0, 20.0},
                               {0.0, 10.4}, {5.0, 10.015}, {5.0, 9.985}, {0.0, 9.6}})
        profile.Add(gp_Pnt(-100.0, y, z));
    profile.Close();
    const TopoDS_Shape bar =
        BRepPrimAPI_MakePrism(BRepBuilderAPI_MakeFace(profile.Wire()).Face(), gp_Vec(200, 0, 0)).Shape();
    const json front = doc::project_view({bar}, "front", 1.0, {0.0, 0.0}, true, "v1");
    REQUIRE(front["error"].is_null());
    double floor = 0.0;
    for (const json& line : front["visible"]) {
        const double ay = line.front()[1], by = line.back()[1];
        if (std::abs(ay - 10.0) < 0.02 && std::abs(by - 10.0) < 0.02)
            floor += std::abs(line.back()[0].get<double>() - line.front()[0].get<double>());
    }
    CHECK(floor >= 399.0);
}

TEST_CASE("drawing diameter follows its model edge and reports deletion as stale") {
    const std::string src = make_cross_hole_plate();
    const json tree = doc::doc_tree(src).at("tree");
    const std::string hole = tree.at("features").at(1).at("id");
    const std::string did = doc::drawing_new(json::object(), json::object(), "Associative", src)
                                .at("doc_id");
    const std::string vid = doc::drawing_add_view(
        did, "base", "front", "s1", 1.0, json::array({150.0, 150.0}), nullptr).at("view_id");
    const json created = doc::drawing_add_dim(
        did, vid, "diameter_dim", json::array({117.0, 150.0}), nullptr, nullptr, nullptr,
        nullptr, nullptr);
    const std::string ann_id = created.at("annotation").at("id");
    auto annotation = [&](const json& drawing) -> json {
        const json* view = find_view(drawing, vid);
        if (!view) return nullptr;
        for (const auto& ann : view->at("annotations"))
            if (ann.value("id", std::string()) == ann_id) return ann;
        return nullptr;
    };
    json first = annotation(doc::drawing_get(did));
    REQUIRE(first.is_object());
    CHECK_FALSE(first.at("stale").get<bool>());
    CHECK(first.at("value").get<double>() == doctest::Approx(6.0));
    doc::doc_apply_ops(src, -1, json::array({
        json{{"op", "edit_feature"}, {"id", hole}, {"params", {{"radius", dimv(4)}}}}
    }), false);
    json edited = annotation(doc::drawing_get(did));
    REQUIRE(edited.is_object());
    CHECK_FALSE(edited.at("stale").get<bool>());
    CHECK(edited.at("value").get<double>() == doctest::Approx(8.0));
    doc::doc_apply_ops(src, -1, json::array({
        json{{"op", "delete_feature"}, {"id", hole}}
    }), false);
    json deleted = annotation(doc::drawing_get(did));
    REQUIRE(deleted.is_object());
    CHECK(deleted.at("stale").get<bool>());
    CHECK(deleted.contains("stale_reason"));
    const auto& draw = deleted.at("draw");
    REQUIRE(draw.at("texts").size() == 1);
    CHECK(draw.at("texts").at(0).at("text") == "STALE");
    CHECK(draw.at("pick").size() == 2);
    CHECK(draw.at("segments").empty());
    CHECK(draw.at("tris").empty());
    CHECK(draw.at("arcs").empty());

    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / ("stale-annotation-" + did + "-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(fs::create_directory(dir));
    const auto existing = dir / "drawing.pdf";
    { std::ofstream(existing) << "preserve"; }
    for (const std::string fmt : {"pdf", "dxf", "dwg", "svg"}) {
        CAPTURE(fmt);
        const auto target = dir / ("drawing." + fmt);
        try {
            doc::export_drawing(did, target.u8string(), fmt);
            FAIL_CHECK("export accepted a lost annotation");
        } catch (const doc::OpError& error) {
            CHECK(error.code == "export_failed");
            CHECK(error.detail.at("sheet_id") == "s1");
            CHECK(error.detail.at("view_id") == vid);
            CHECK(error.detail.at("annotation_id") == ann_id);
            CHECK(error.detail.at("reason") == deleted.at("stale_reason"));
        }
        if (fmt != "pdf") CHECK_FALSE(fs::exists(target));
    }
    std::string previous;
    std::ifstream(existing) >> previous;
    CHECK(previous == "preserve");

    doc::drawing_add_sheet(did, "A3", "Independent");
    doc::drawing_add_view(did, "base", "top", "s2", 1.0,
                          json::array({150.0, 150.0}), nullptr);
    const auto svg = (dir / "drawing.svg").u8string();
    CHECK_THROWS_AS(doc::export_drawing(did, svg, "svg"), doc::OpError);
    CHECK_FALSE(fs::exists(dir / "drawing_s1.svg"));
    CHECK_FALSE(fs::exists(dir / "drawing_s2.svg"));
    CHECK(doc::export_drawing_selected(did, svg, "svg", "s2").at("page_count") == 1);
    CHECK(fs::file_size(dir / "drawing.svg") > 0);
    doc::drawing_remove_annotation(did, vid, ann_id);
    CHECK(doc::export_drawing(did, existing.u8string(), "pdf").at("page_count") == 2);
    CHECK(fs::file_size(existing) > previous.size());
    fs::remove(existing);
    fs::remove(dir / "drawing.svg");
    fs::remove(dir);
    CHECK(doc::drawing_close(did));
    CHECK(doc::doc_close(src));
}

TEST_CASE("free paper dimensions remain printable when they have no model reference") {
    const json paper{{"kind", "linear_dim"}, {"stale", true}, {"text", "25"},
                     {"a", {10, 10}}, {"b", {35, 10}}, {"pos", {22, 20}}};
    CHECK_FALSE(doc::lost_annotation_reference(paper));
    const auto draw = doc::compile_annotation(paper, "MMGS");
    REQUIRE_FALSE(draw.at("texts").empty());
    CHECK(draw.at("texts").at(0).at("text") == "25");
    json linked = paper;
    linked["feature_ref"] = "hole1";
    CHECK(doc::lost_annotation_reference(linked));
}

TEST_CASE("a section view's cut pieces keep the source edge they were cut from") {
    const std::string src = make_cross_hole_plate();
    json created = doc::drawing_new(json::object(), json::object(), "Provenance Section", src);
    const std::string did = created.at("doc_id").get<std::string>();
    json av = doc::drawing_add_view(did, "base", "front", "s1", json(1.0),
                                    json::array({150.0, 150.0}), json(nullptr));
    const std::string vid = av.at("view_id").get<std::string>();
    // A horizontal cut through the hole axes (sheet y of the model's z = 0) halves every rim.
    json sec = doc::drawing_add_section(did, vid, json(nullptr),
                                        json::array({json::array({80.0, 150.0}),
                                                     json::array({220.0, 150.0})}),
                                        json(nullptr), json(nullptr), json::array({150.0, 60.0}),
                                        "s1", json(false), json::object());
    const std::string sid_view = sec.at("view_id").get<std::string>();

    std::set<std::string> edge_sids, face_sids;
    const json edges = doc::doc_query(src, json{{"of", "edge"}});
    for (const json& m : edges.at("matches"))
        edge_sids.insert(m.at("sid").get<std::string>());
    const json faces = doc::doc_query(src, json{{"of", "face"}});
    for (const json& m : faces.at("matches"))
        face_sids.insert(m.at("sid").get<std::string>());

    const json full = doc::drawing_get(did);
    const json* view = find_view(full, sid_view);
    REQUIRE(view != nullptr);
    const json& srcs = view->at("visible_src");
    REQUIRE(srcs.size() == view->at("visible").size());
    int traced = 0, cut = 0;
    for (const json& s : srcs) {
        REQUIRE(s.is_object());
        CHECK(s.at("body") == 1);
        if (s.at("kind") == "section") {  // an edge the cut generated on its plane
            ++cut;
            CHECK(face_sids.count(s.at("sid").get<std::string>()) == 1);
            continue;
        }
        ++traced;
        CHECK(edge_sids.count(s.at("sid").get<std::string>()) == 1);
    }
    CHECK(traced > 0);
    CHECK(cut > 0);

    // Reading the sheet again reuses the cut; an edited part is cut again.
    const auto lines = [&] {
        const json sheet = doc::drawing_get(did);
        const json* v = find_view(sheet, sid_view);
        return v ? v->at("visible") : json();
    };
    const json before = view->at("visible");
    CHECK(lines() == before);
    const std::string hole = doc::doc_tree(src).at("tree").at("features").at(1).at("id");
    doc::doc_apply_ops(src, -1, json::array({
        json{{"op", "edit_feature"}, {"id", hole}, {"params", {{"radius", dimv(4)}}}}
    }), false);
    const json after = lines();
    CHECK_FALSE(after.empty());
    CHECK(after != before);

    CHECK(doc::drawing_close(did));
    CHECK(doc::doc_close(src));
}

// A detail view used to drop the parent's analytic circles, so a hole inside it was only
// polyline pieces: diameter dimensions refused it as "seen edge-on" and nothing it carried
// could follow the model (prop guard drawing, web demo 2026-12-17).
// A 100 x 10 x 40 plate with four holes, and a block in front of it that can be moved over any
// part of its lower front edge. The plate itself never changes, so neither may its dimensions.
namespace {
struct CoveredPlate {
    std::string part, block, drawing, view;
    CoveredPlate() {
        part = make_cross_hole_plate();
        const json added = doc::doc_apply_ops(part, -1, json::array({json{{"op", "add_feature"},
            {"feature", {{"type", "box"}, {"name", "Block"},
                         {"params", {{"length", dimv(20)}, {"width", dimv(10)}, {"height", dimv(30)},
                                     {"at", json::array({80, -40, -20})}, {"mode", "new"}}}}}}}), false);
        block = added.at("tree").at("features").back().at("id");
        drawing = doc::drawing_new(json::object(), json::object(), "Covered", part).at("doc_id");
        view = add_view("front", 150.0);
    }
    ~CoveredPlate() { doc::drawing_close(drawing); doc::doc_close(part); }
    std::string add_view(const std::string& side, double y) {
        return doc::drawing_add_view(drawing, "base", side, "s1", 1.0, json::array({150.0, y}),
                                     nullptr).at("view_id");
    }
    std::string add(const char* type, json a, json b = nullptr, json text = nullptr) {
        return doc::drawing_add_dim(drawing, view, type, a, b, nullptr, nullptr, nullptr, text)
            .at("annotation").at("id");
    }
    void move_block(double x, double z = -20.0, double length = 20.0) {
        doc::doc_apply_ops(part, -1, json::array({json{{"op", "edit_feature"}, {"id", block},
            {"params", {{"at", json::array({x, -40, z})}, {"length", dimv(length)}}}}}), false);
    }
    json get(const std::string& id) {
        const json full = doc::drawing_get(drawing);
        for (const json& ann : find_view(full, view)->at("annotations"))
            if (ann.at("id") == id) return ann;
        FAIL("annotation is gone");
        return {};
    }
};
void check_at(const json& ann, double x, double y) {
    CHECK_FALSE(ann.value("stale", false));
    CHECK(ann.at("a")[0].get<double>() == doctest::Approx(x));
    CHECK(ann.at("a")[1].get<double>() == doctest::Approx(y));
}
}  // namespace

TEST_CASE("annotations stay on their edge whatever covers it") {
    CoveredPlate p;
    const std::string dim = p.add("linear_dim", json::array({100.0, 130.0}), json::array({200.0, 130.0}));
    const std::string note = p.add("note", json::array({190.0, 130.0}), nullptr, "edge");
    const std::string balloon = doc::drawing_add_callout(
        p.drawing, p.view, "balloon", json::array({110.0, 130.0}), json{{"item", 1}})
        .at("annotation").at("id");
    const std::string finish = doc::drawing_add_surface_finish(
        p.drawing, p.view, json{{"a", json::array({120.0, 130.0})}, {"ra", 1.6}}).at("annotation").at("id");
    const std::string weld = doc::drawing_add_weld(
        p.drawing, p.view, json{{"a", json::array({180.0, 130.0})}, {"weld_type", "fillet"}})
        .at("annotation").at("id");
    // One corner, the other, the middle, all of it, nothing.
    const std::vector<std::pair<double, double>> places = {
        {45.0, 20.0}, {-45.0, 20.0}, {0.0, 20.0}, {0.0, 130.0}, {80.0, 20.0}};
    for (const auto& [x, length] : places) {
        CAPTURE(x);
        CAPTURE(length);
        p.move_block(x, -20.0, length);
        const json d = p.get(dim);
        check_at(d, 100.0, 130.0);
        CHECK(d.at("value").get<double>() == doctest::Approx(100.0));
        CHECK(d.at("text") == "100");
        check_at(p.get(note), 190.0, 130.0);
        check_at(p.get(balloon), 110.0, 130.0);
        check_at(p.get(finish), 120.0, 130.0);
        check_at(p.get(weld), 180.0, 130.0);
    }
    // Turned to the back, the same model points are on the other side of the sheet.
    doc::drawing_set_view(p.drawing, p.view, 2.0, nullptr, "back", nullptr);
    const json d = p.get(dim);
    check_at(d, 250.0, 110.0);
    CHECK(d.at("value").get<double>() == doctest::Approx(100.0));
    check_at(p.get(note), 70.0, 110.0);
}

TEST_CASE("a dimension to where an edge disappears follows that, and never guesses") {
    CoveredPlate p;
    p.move_block(45.0);  // covers the edge from x = 35
    const std::string dim = p.add("linear_dim", json::array({100.0, 130.0}), json::array({185.0, 130.0}));
    CHECK(p.get(dim).at("value").get<double>() == doctest::Approx(85.0));
    p.move_block(45.0, -20.0, 40.0);
    CHECK(p.get(dim).at("value").get<double>() == doctest::Approx(75.0));
    p.move_block(0.0);  // two ends now
    CHECK(p.get(dim).at("stale") == true);
    p.move_block(80.0);  // nothing covers the edge: there is no such point
    const json lost = p.get(dim);
    CHECK(lost.at("stale") == true);
    CHECK(lost.at("value").get<double>() == doctest::Approx(85.0));
    CHECK(lost.at("draw").at("texts")[0].dump().find("STALE") != std::string::npos);
    const std::filesystem::path out = std::filesystem::temp_directory_path() / "chudware_stale_dim";
    for (const char* format : {"pdf", "dxf", "svg"})
        CHECK_THROWS(doc::export_drawing(p.drawing, out.string() + "." + format, format));
}

TEST_CASE("the rim of a round part seen from the side is measured whole") {
    CoveredPlate p;
    doc::doc_apply_ops(p.part, -1, json::array({json{{"op", "add_feature"}, {"feature",
        {{"type", "cylinder"}, {"name", "Disc"}, {"params", {{"radius", dimv(30)}, {"height", dimv(10)},
            {"at", json::array({0, 0, -60})}, {"axis", json::array({0, 0, 1})}, {"mode", "new"}}}}}}}), false);
    // Its lower rim runs from (120, 85) to (180, 85).
    const std::string dim = p.add("linear_dim", json::array({120.0, 85.0}), json::array({180.0, 85.0}));
    for (const double x : {30.0, 0.0, 80.0}) {
        CAPTURE(x);
        p.move_block(x, -70.0);
        const json d = p.get(dim);
        check_at(d, 120.0, 85.0);
        CHECK(d.at("value").get<double>() == doctest::Approx(60.0));
    }
    doc::drawing_set_view(p.drawing, p.view, nullptr, nullptr, "back", nullptr);
    check_at(p.get(dim), 180.0, 85.0);
}

TEST_CASE("ordinate dimensions follow what they were placed on, or say so") {
    CoveredPlate p;
    // From the plate's lower left corner to its lower right one, and to the hole at x = 12.
    doc::drawing_add_ordinate_dimensions(p.drawing, p.view, json{{"origin", json::array({100.0, 130.0})},
        {"points", json::array({json::array({200.0, 130.0}), json::array({162.0, 150.0})})}, {"axis", "x"}});
    const auto check = [&](double corner, double hole) {
        CHECK_FALSE(p.get("a1").value("stale", false));
        CHECK(p.get("a1").at("value").get<double>() == doctest::Approx(corner));
        CHECK_FALSE(p.get("a2").value("stale", false));
        CHECK(p.get("a2").at("value").get<double>() == doctest::Approx(hole));
    };
    check(100.0, 62.0);
    for (const double x : {45.0, -45.0, 0.0}) {
        p.move_block(x);
        check(100.0, 62.0);
    }
    p.move_block(80.0);
    const std::string plate = doc::doc_tree(p.part).at("tree").at("features")[0].at("id");
    const auto lengthen = [&](double length) {
        doc::doc_apply_ops(p.part, -1, json::array({json{{"op", "edit_feature"}, {"id", plate},
            {"params", {{"length", dimv(length)}}}}}), false);
    };
    lengthen(100.5);
    json ann = p.get("a1");
    CHECK((ann.value("stale", false) || ann.at("value").get<double>() == doctest::Approx(100.5)));
    lengthen(160.0);
    ann = p.get("a1");
    CHECK((ann.value("stale", false) || ann.at("value").get<double>() == doctest::Approx(160.0)));
    lengthen(100.0);
    check(100.0, 62.0);

    // One from before 0.4.0 has no anchors: it is marked once the corner it was on is gone.
    json older = doc::drawing_get(p.drawing).at("tree");
    for (json& old : older["sheets"][0]["views"][0]["annotations"])
        for (const char* key : {"model_anchors", "stale", "held"}) old.erase(key);
    const std::string did = doc::register_restored_drawing(older, p.part).at("doc_id");
    const auto first = [&] { return doc::drawing_get(did).at("sheets")[0].at("views")[0].at("annotations")[0]; };
    CHECK_FALSE(doc::lost_annotation_reference(first()));
    lengthen(160.0);
    CHECK(doc::lost_annotation_reference(first()));
    try {
        doc::export_drawing(did, (std::filesystem::temp_directory_path() / "chudware_old_ordinate.pdf").string(),
                            "pdf");
        FAIL("exported a value the model no longer has");
    } catch (const doc::OpError& e) {
        const std::string said = e.what();
        CAPTURE(said);
        CHECK(said.find("ordinate dimension \"100\" in the front view on Sheet 1") != std::string::npos);
        CHECK(e.detail.at("annotations").size() >= 1);
    }
    CHECK(doc::drawing_close(did));
}

TEST_CASE("automatic dimensions never show what the model no longer has") {
    const std::string part = doc::doc_new("part", "Flange").at("doc_id");
    json ops = json::array({json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Plate"},
        {"params", {{"length", dimv(100)}, {"width", dimv(60)}, {"height", dimv(10)}}}}}}});
    const std::vector<std::array<double, 2>> around = {{20, 0}, {0, 20}, {-20, 0}, {0, -20}};
    for (const auto& at : around)
        ops.push_back(json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Hole"},
            {"params", {{"radius", dimv(3)}, {"height", dimv(40)}, {"at", json::array({at[0], at[1], 0})},
                        {"axis", json::array({0, 0, 1})}, {"mode", "cut"}}}}}});
    doc::doc_apply_ops(part, -1, ops, false);
    const json features = doc::doc_tree(part).at("tree").at("features");
    const std::string drawing = doc::drawing_make(part, json::object()).at("doc_id");
    const auto shown = [&](const std::string& did) {
        std::multiset<std::string> texts;
        const json full = doc::drawing_get(did);
        for (const json& view : full.at("sheets")[0].at("views"))
            for (const json& ann : view.at("annotations")) {
                const std::string text = ann.value("text", std::string());
                if (!text.empty()) texts.insert(doc::lost_annotation_reference(ann) ? "STALE" : text);
            }
        return texts;
    };
    const auto before = shown(drawing);
    for (const char* text : {"100", "60", "10", "\u230040", "4\u00d7 \u23006"}) CHECK(before.count(text) == 1);
    json older = doc::drawing_get(drawing).at("tree");  // as 0.3.11 wrote it
    for (json& view : older["sheets"][0]["views"])
        for (json& ann : view["annotations"])
            for (const char* key : {"count_auto", "pitch_holes", "held"}) ann.erase(key);
    const std::string old = doc::register_restored_drawing(older, part).at("doc_id");
    CHECK(shown(old) == before);

    // A longer plate, and one hole off the circle.
    doc::doc_apply_ops(part, -1, json::array({
        json{{"op", "edit_feature"}, {"id", features[0].at("id")}, {"params", {{"length", dimv(130)}}}},
        json{{"op", "edit_feature"}, {"id", features[1].at("id")},
             {"params", {{"at", json::array({30, 0, 0})}}}}}), false);
    for (const std::string& did : {drawing, old}) {
        const auto after = shown(did);
        CHECK(after.count("130") == 1);
        CHECK(after.count("60") == 1);
        CHECK(after.count("100") == 0);
        CHECK(after.count("\u230040") == 0);
    }
    // Back on the circle, but one hole fewer.
    doc::doc_apply_ops(part, -1, json::array({
        json{{"op", "edit_feature"}, {"id", features[1].at("id")},
             {"params", {{"at", json::array({20, 0, 0})}}}},
        json{{"op", "delete_feature"}, {"id", features[2].at("id")}}}), false);
    for (const std::string& did : {drawing, old}) CHECK(shown(did).count("4\u00d7 \u23006") == 0);
    CHECK(doc::drawing_close(old));
    CHECK(doc::drawing_close(drawing));
    CHECK(doc::doc_close(part));
}

TEST_CASE("annotations on edges that share a place are right at once and after reopening") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("chudware_drawing_shared_" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    const std::string part = doc::doc_new("part", "Block").at("doc_id");
    doc::doc_apply_ops(part, -1, json::array({json{{"op", "add_feature"}, {"feature",
        {{"type", "box"}, {"name", "Block"}, {"params", {{"length", dimv(40)}, {"width", dimv(10)},
                                                         {"height", dimv(30)}}}}}}}), false);
    const std::string block = (dir / "block.step+").string();
    doc::doc_save(part, block);
    doc::doc_close(part);
    const std::string assembly = doc::doc_new("assembly", "Row").at("doc_id");
    // Side by side with gaps smaller than a pick's reach, and one behind another.
    for (const auto& at : std::vector<std::array<double, 2>>{{0, 0}, {40.02, 0}, {80.05, 0}, {0.01, 10}})
        doc::doc_apply_ops(assembly, -1, json::array({json{{"op", "asm_insert_component"},
            {"source", {{"path", block}}}, {"fixed", true},
            {"transform", json::array({1, 0, 0, at[0], 0, 1, 0, at[1], 0, 0, 1, 0, 0, 0, 0, 1})}}}), false);
    const std::string saved = (dir / "row.step+").string();
    doc::doc_save(assembly, saved);
    const std::string drawing = doc::drawing_make(assembly, json::object()).at("doc_id");
    const json sheets = doc::drawing_get(drawing).at("sheets");
    int placed = 0;
    for (const json& view : sheets[0].at("views")) {
        json points = json::array();
        for (const json& line : view.at("visible"))
            for (const json& end : {line.front(), line.back()})
                points.push_back(json::array({end[0].get<double>() + 0.015, end[1].get<double>() - 0.01}));
        if (points.empty()) continue;
        const std::string vid = view.at("view_id");
        for (const char* axis : {"x", "y"})
            doc::drawing_add_ordinate_dimensions(drawing, vid,
                {{"origin", points[0]}, {"points", points}, {"axis", axis}});
        const json& line = view["visible"][0];
        doc::drawing_add_dim(drawing, vid, "aligned_dim", line.front(), line.back(),
                             nullptr, nullptr, nullptr, nullptr);
        doc::drawing_add_callout(drawing, vid, "balloon", line.front(), json{{"item", 1}});
        placed += 2 * static_cast<int>(points.size()) + 2;
    }
    REQUIRE(placed > 100);
    const auto values = [](const std::string& did) {
        std::map<std::string, double> out;
        const json full = doc::drawing_get(did);
        for (const json& view : full.at("sheets")[0].at("views"))
            for (const json& ann : view.at("annotations")) {
                const std::string name = view.value("view_id", "") + "/" + ann.value("id", "");
                CAPTURE(name);
                CHECK_FALSE(doc::lost_annotation_reference(ann));
                if (ann.contains("value") && ann["value"].is_number()) out[name] = ann["value"];
            }
        return out;
    };
    const auto before = values(drawing);
    const std::string file = (dir / "row_drawing.step+").string();
    doc::drawing_save_standalone(drawing, file);
    CHECK(doc::drawing_close(drawing));
    CHECK(doc::doc_close(assembly));  // the drawing opens its own copy, and finds the parts
    const std::string reopened = doc::drawing_open_standalone(file).at("drawing_id");
    CHECK_FALSE(doc::drawing_get(reopened).at("sheets")[0].at("views")[0].at("visible").empty());
    const auto after = values(reopened);
    REQUIRE(after.size() == before.size());
    for (const auto& [name, value] : before) {
        CAPTURE(name);
        CHECK(after.at(name) == doctest::Approx(value));
    }
    CHECK(doc::drawing_close(reopened));
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST_CASE("only views that show the overall size are given one") {
    const std::string part = doc::doc_new("part", "Plate").at("doc_id");
    doc::doc_apply_ops(part, -1, json::array({json{{"op", "add_feature"}, {"feature",
        {{"type", "box"}, {"name", "Plate"}, {"params", {{"length", dimv(100)}, {"width", dimv(60)},
                                                         {"height", dimv(10)}}}}}}}), false);
    const std::string did = doc::drawing_new(json::object(), json::object(), "", part).at("doc_id");
    const auto view = [&](const char* way) {
        return doc::drawing_add_view(did, "base", way, "s1", 1.0, json::array({150.0, 150.0}), nullptr)
            .at("view_id").get<std::string>();
    };
    const std::string top = view("top"), iso = view("iso");
    const std::string detail = doc::drawing_add_detail(did, top, json::array({200.0, 180.0}), 8.0, 2.0, "A",
        json::array({300.0, 200.0}), "s1", nullptr).at("view_id");
    const auto sizes = [&](const std::string& vid) {
        std::vector<json> out;
        const json full = doc::drawing_get(did);
        for (const json& ann : find_view(full, vid)->at("annotations"))
            if (ann.at("type") == "linear_dim") out.push_back(ann);
        return out;
    };
    for (const std::string& vid : {top, iso, detail}) doc::drawing_model_items(did, vid);
    CHECK(sizes(top).size() == 2);
    CHECK(sizes(iso).empty());
    CHECK(sizes(detail).empty());
    // Earlier versions gave those two views the size of their picture.
    json older = doc::drawing_get(did).at("tree");
    for (json& v : older["sheets"][0]["views"])
        if (v.at("id") != top)
            v["annotations"].push_back({{"id", "a90"}, {"type", "linear_dim"}, {"auto", true}, {"stale", true},
                {"a", {100, 100}}, {"b", {213, 100}}, {"pos", {150, 90}}, {"value", 113.1}, {"text", "113.1"}});
    CHECK(doc::drawing_close(did));
    const std::string old = doc::register_restored_drawing(older, part).at("doc_id");
    const json full = doc::drawing_get(old);
    for (const json& v : full.at("sheets")[0].at("views"))
        for (const json& ann : v.at("annotations"))
            CHECK(doc::lost_annotation_reference(ann) == (v.at("view_id") != top));
    CHECK(doc::drawing_close(old));
    CHECK(doc::doc_close(part));
}

TEST_CASE("a round outline is measured to where it really ends") {
    const auto feature = [](const char* type, json params) {
        return json{{"op", "add_feature"}, {"feature", {{"type", type}, {"name", type}, {"params", params}}}};
    };
    const auto disc = [&](json axis) {
        return feature("cylinder", {{"radius", dimv(30)}, {"height", dimv(10)},
                                    {"at", {0, 0, 0}}, {"axis", std::move(axis)}});
    };
    const auto block = [&](double x, double y, double z, double width, double height, const char* mode) {
        return feature("box", {{"length", dimv(30)}, {"width", dimv(width)}, {"height", dimv(height)},
                               {"at", {x, y, z}}, {"mode", mode}});
    };
    const json sketch{{"type", "sketch"}, {"id", "f1"}, {"refs", {{"plane", "plane.front"}}}, {"params",
        {{"constraints", json::array()}, {"entities", json::array({
            json{{"id", "sp"}, {"type", "spline"}, {"points", {{0, 0}, {41, 13}, {27, 38}, {-9, 31}}}},
            json{{"id", "l"}, {"type", "line"}, {"p1", {-9, 31}}, {"p2", {0, 0}}}})}}}};
    const json extrude{{"type", "extrude"}, {"refs", {{"profile", "f1"}}},
                       {"params", {{"depth", dimv(10)}, {"mode", "new"}}}};
    const std::vector<std::pair<const char*, json>> parts = {
        {"cut", json::array({disc({0, 1, 0}), block(27, 0, 24, 40, 9.3, "cut")})},
        {"covered", json::array({disc({0, 1, 0}), block(35, -30, 0, 10, 30, "new"),
                                 block(7, -30, 27, 10, 6, "new")})},
        {"tilted", json::array({disc({0.3, 0.5, 0.8})})},
        {"spline", json::array({json{{"op", "add_feature"}, {"feature", sketch}},
                                json{{"op", "add_feature"}, {"feature", extrude}}})}};
    for (const auto& [name, ops] : parts) {
        CAPTURE(name);
        const std::string part = doc::doc_new("part", name).at("doc_id");
        doc::doc_apply_ops(part, -1, ops, false);
        std::vector<TopoDS_Shape> shapes;
        json owners;
        const long revision = doc::doc_tree(part).at("revision");
        REQUIRE(doc::doc_live_part_shapes(part, revision, shapes, owners));
        REQUIRE_FALSE(shapes.empty());
        Bnd_Box box;
        for (const TopoDS_Shape& shape : shapes) BRepBndLib::AddOptimal(shape, box, false, false);
        std::array<double, 6> b{};
        box.Get(b[0], b[1], b[2], b[3], b[4], b[5]);
        const std::string did = doc::drawing_new(json::object(), json::object(), "", part).at("doc_id");
        for (const double scale : {1.0, 0.2, 0.1})
            for (const bool hidden : {true, false}) {
                CAPTURE(scale);
                CAPTURE(hidden);
                const std::string vid = doc::drawing_add_view(did, "base", "front", "s1", scale,
                    json::array({150.0, 150.0}), hidden).at("view_id");
                doc::drawing_model_items(did, vid);
                const json full = doc::drawing_get(did);
                const json& view = *find_view(full, vid);
                double across = 0.0, up = 0.0;
                for (const json& ann : view.at("annotations"))
                    if (ann.at("type") == "linear_dim")
                        (ann.at("a")[0] == ann.at("b")[0] ? up : across) = ann.at("value");
                CHECK(std::fabs(across - (b[3] - b[0])) < 1e-3);
                CHECK(std::fabs(up - (b[5] - b[2])) < 1e-3);
                // A dimension placed by hand starts and ends on the points of the drawn lines.
                double left = 1e9, right = -1e9;
                for (const json& line : view.at("visible"))
                    for (const json& at : line) {
                        left = std::min(left, at[0].get<double>());
                        right = std::max(right, at[0].get<double>());
                    }
                CHECK(std::fabs((right - left) / scale - (b[3] - b[0])) < 1e-3);
            }
        CHECK(doc::drawing_close(did));
        CHECK(doc::doc_close(part));
    }
}

TEST_CASE("bolted plates count each place once at every scale") {
    json ops = json::array();
    // Two plates, one behind the other, whose four holes miss each other by 0.0006 mm.
    for (const double miss : {0.0, 0.0006}) {
        const double y = miss == 0.0 ? 0.0 : 20.0;
        ops.push_back({{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Plate"}, {"params",
            {{"length", dimv(100)}, {"width", dimv(10)}, {"height", dimv(40)}, {"at", {0, y, 0}},
             {"mode", "new"}}}}}});
        for (const double x : kHoleX)
            ops.push_back({{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Hole"},
                {"params", {{"radius", dimv(3)}, {"height", dimv(12)}, {"at", {x + miss, y, 0}},
                            {"axis", {0, 1, 0}}, {"mode", "cut"}}}}}});
    }
    const std::string part = doc::doc_new("part", "Bolted").at("doc_id");
    doc::doc_apply_ops(part, -1, ops, false);
    const std::string did = doc::drawing_new(json::object(), json::object(), "", part).at("doc_id");
    for (const double scale : {5.0, 1.0, 0.2, 0.1}) {
        CAPTURE(scale);
        const std::string vid = doc::drawing_add_view(did, "base", "front", "s1", scale,
                                                      json::array({150.0, 150.0}), true).at("view_id");
        doc::drawing_model_items(did, vid);
        const std::string callout = doc::drawing_add_callout(did, vid, "hole",
            json::array({150.0 + 39.0 * scale, 150.0}), json::object()).at("annotation").at("id");
        const json full = doc::drawing_get(did);
        int counts = 0;
        for (const json& ann : find_view(full, vid)->at("annotations"))
            if (ann.value("kind", "") == "diameter_dim" || ann.at("id") == callout) {
                CHECK(ann.at("count") == 4);
                ++counts;
            }
        CHECK(counts == 2);
    }
    CHECK(doc::drawing_close(did));
    CHECK(doc::doc_close(part));
}

TEST_CASE("a covered line ends exactly where the part above it begins") {
    const auto feature = [](const char* type, json params) {
        return json{{"op", "add_feature"}, {"feature", {{"type", type}, {"name", type}, {"params", params}}}};
    };
    const std::string part = doc::doc_new("part", "Covered").at("doc_id");
    // Above a 100 x 60 plate: a cylinder over its lower edge and a ball over its upper one.
    doc::doc_apply_ops(part, -1, json::array({
        feature("box", {{"length", dimv(100)}, {"width", dimv(60)}, {"height", dimv(10)}}),
        feature("cylinder", {{"radius", dimv(7)}, {"height", dimv(10)}, {"at", {13.3, -28, 40}},
                             {"axis", {0, 0, 1}}, {"mode", "new"}}),
        feature("sphere", {{"radius", dimv(9)}, {"at", {-20, 31, 40}}, {"mode", "new"}})}), false);
    const std::string did = doc::drawing_new(json::object(), json::object(), "", part).at("doc_id");
    const std::string vid = doc::drawing_add_view(did, "base", "top", "s1", 1.0,
                                                  json::array({150.0, 150.0}), nullptr).at("view_id");
    const json full = doc::drawing_get(did);
    const auto ends_at = [&](double x, double y) {
        double nearest = 1e9;
        for (const json& line : find_view(full, vid)->at("visible"))
            if (line.size() == 2)
                for (const json& at : line)
                    nearest = std::min(nearest, std::hypot(at[0].get<double>() - 150.0 - x,
                                                           at[1].get<double>() - 150.0 - y));
        return nearest;
    };
    const double cylinder = std::sqrt(49.0 - 4.0), ball = std::sqrt(81.0 - 1.0);
    for (const double side : {-1.0, 1.0}) {
        CHECK(ends_at(13.3 + side * cylinder, -30.0) < 1e-4);
        CHECK(ends_at(-20.0 + side * ball, 30.0) < 1e-4);
    }
    CHECK(doc::drawing_close(did));
    CHECK(doc::doc_close(part));
}

// Compares, along every edge of `bodies`, what the top view draws with what rays from the viewer
// reach. Returns the places where they disagree.
std::vector<std::string> wrongly_drawn(const std::vector<TopoDS_Shape>& bodies) {
    std::vector<std::string> wrong;
    BRep_Builder builder;
    TopoDS_Compound all;
    builder.MakeCompound(all);
    for (const TopoDS_Shape& body : bodies) builder.Add(all, body);
    IntCurvesFace_ShapeIntersector rays;
    rays.Load(all, 1e-7);
    // An edge touches its own faces, so the rays start on a tiny ring around it.
    const auto reached = [&](const gp_Pnt& p, double off) {
        for (int i = 0; i < 12; ++i) {
            const double turn = 0.13 + i * M_PI / 6.0;
            const gp_Pnt from(p.X() + off * std::cos(turn), p.Y() + off * std::sin(turn), p.Z() + 0.5 * off);
            rays.Perform(gp_Lin(from, gp::DZ()), 0.0, 1e5);
            if (rays.NbPnt() == 0) return true;
        }
        return false;
    };
    const json view = doc::project_view(bodies, "top", 1.0, {0.0, 0.0}, true, "v1");
    REQUIRE(view.value("error", json()).is_null());
    for (std::size_t b = 0; b < bodies.size(); ++b) {
        TopTools_IndexedMapOfShape edges;
        TopExp::MapShapes(bodies[b], TopAbs_EDGE, edges);
        for (int e = 1; e <= edges.Extent(); ++e) {
            if (BRep_Tool::Degenerated(TopoDS::Edge(edges(e)))) continue;
            const BRepAdaptor_Curve curve(TopoDS::Edge(edges(e)));
            const double first = curve.FirstParameter(), last = curve.LastParameter();
            // A view leaves these out: edges seen as a point, and the seams of round faces.
            gp_Pnt middle;
            gp_Vec along_edge;
            curve.D1(0.5 * (first + last), middle, along_edge);
            if (along_edge.IsParallel(gp::DZ(), 1e-9)) continue;
            bool seam = false;
            for (TopExp_Explorer face(bodies[b], TopAbs_FACE); face.More(); face.Next())
                seam = seam || BRep_Tool::IsClosed(TopoDS::Edge(edges(e)), TopoDS::Face(face.Current()));
            if (seam) continue;
            // So is an edge right below another one, such as the foot of an upright wall.
            const auto below_another = [&](const gp_Pnt& p) {
                for (int other = 1; other <= edges.Extent(); ++other) {
                    if (other == e) continue;
                    if (BRep_Tool::Degenerated(TopoDS::Edge(edges(other)))) continue;
                    const BRepAdaptor_Curve above(TopoDS::Edge(edges(other)));
                    if (above.GetType() == GeomAbs_Circle && above.Circle().Axis().Direction().IsParallel(gp::DZ(), 1e-9)) {
                        const gp_Pnt c = above.Circle().Location();
                        if (c.Z() > p.Z() + 1e-6 &&
                            std::fabs(std::hypot(p.X() - c.X(), p.Y() - c.Y()) - above.Circle().Radius()) < 1e-6)
                            return true;
                    }
                    if (above.GetType() != GeomAbs_Line) continue;
                    const gp_Pnt a = above.Value(above.FirstParameter()), c = above.Value(above.LastParameter());
                    const gp_XY from(a.X(), a.Y()), along(c.X() - a.X(), c.Y() - a.Y());
                    if (along.Modulus() < 1e-9) continue;
                    const gp_XY here(p.X() - from.X(), p.Y() - from.Y());
                    const double t = here.Dot(along) / along.SquareModulus();
                    if (t > -1e-9 && t < 1.0 + 1e-9 && std::fabs(here.Crossed(along)) < 1e-6 * along.Modulus() &&
                        a.Z() + t * (c.Z() - a.Z()) > p.Z() + 1e-6) return true;
                }
                return false;
            };
            // How far `p` is from what is drawn of this edge, and from the ends of that.
            const auto drawn = [&](const gp_Pnt& p) {
                double off = 1e9, end = 1e9;
                for (std::size_t i = 0; i < view["visible"].size(); ++i) {
                    const json& src = view["visible_src"][i];
                    if (!src.is_object() || src.value("kind", "") != "edge" ||
                        src.value("body", 0) != static_cast<int>(b) + 1 || src.value("edge_id", 0) != e) continue;
                    const json& line = view["visible"][i];
                    const auto at = [&](std::size_t k) {
                        return gp_XY(line[k][0].get<double>(), line[k][1].get<double>());
                    };
                    const gp_XY here(p.X(), p.Y());
                    for (std::size_t k = 1; k < line.size(); ++k) {
                        const gp_XY along = at(k) - at(k - 1);
                        const double t = std::clamp((here - at(k - 1)).Dot(along) /
                                                    std::max(along.SquareModulus(), 1e-24), 0.0, 1.0);
                        off = std::min(off, (here - at(k - 1) - along * t).Modulus());
                    }
                    end = std::min({end, (here - at(0)).Modulus(), (here - at(line.size() - 1)).Modulus()});
                }
                return std::make_pair(off, end);
            };
            for (int i = 1; i < 4000; ++i) {
                const gp_Pnt p = curve.Value(first + (last - first) * i / 4000);
                const auto [off, end] = drawn(p);
                const bool seen = reached(p, 1e-3);
                if ((off < 1e-3) == seen || end < 5e-3 || seen != reached(p, 2e-5) || below_another(p)) continue;
                wrong.push_back("body " + std::to_string(b + 1) + " edge " + std::to_string(e) + " at " +
                                std::to_string(p.X()) + " " + std::to_string(p.Y()) +
                                (seen ? " is hidden" : " is shown"));
            }
        }
    }
    return wrong;
}

TEST_CASE("every stretch of a line is drawn exactly where rays from the viewer reach it") {
    const auto box = [](gp_Pnt from, gp_Pnt to) { return TopoDS_Shape(BRepPrimAPI_MakeBox(from, to).Shape()); };
    const auto rod = [](gp_Pnt from, gp_Dir along, double radius, double length) {
        return TopoDS_Shape(BRepPrimAPI_MakeCylinder(gp_Ax2(from, along), radius, length).Shape());
    };
    const auto check = [](const std::vector<TopoDS_Shape>& bodies) {
        const std::vector<std::string> wrong = wrongly_drawn(bodies);
        CHECK(wrong.size() == 0);
        if (!wrong.empty()) MESSAGE(wrong.front() << " ... " << wrong.back());
    };
    const TopoDS_Shape plate = box({0, 0, 0}, {200, 80, 10});
    SUBCASE("a rod's side crosses it at a shallow angle") {
        const double lean = 0.02;
        check({plate, rod({-20, -6.0, 40}, gp_Dir(std::cos(lean), std::sin(lean), 0), 5.0, 240)});
    }
    SUBCASE("only the last bit of an arc seen edge-on is covered") {
        check({plate, rod({100, 20, 20}, gp_Dir(0, 1, 0), 6.0, 30), box({105.93, 10, 40}, {120, 60, 45})});
    }
    SUBCASE("something narrower than a sample covers it") {
        check({plate, box({50.01, -5, 30}, {50.05, 90, 31})});
    }
    SUBCASE("it shows for less than a sample between two others") {
        check({plate, box({20, -5, 30}, {60, 90, 31}), box({60.05, -5, 30}, {90, 90, 31})});
    }
    SUBCASE("it runs into a round part") {
        check({plate, rod({70, -20, 6}, gp_Dir(0, 1, 0), 13.0, 130)});
    }
    SUBCASE("a ball and an upright rod stand over its ends") {
        check({plate, TopoDS_Shape(BRepPrimAPI_MakeSphere(gp_Pnt(3, 1, 40), 7.0).Shape()),
               rod({199, 79, 40}, gp_Dir(0, 0, 1), 3.0, 5)});
    }
}

TEST_CASE("a hole callout keeps its count when something covers a hole") {
    CoveredPlate p;
    const std::string callout = doc::drawing_add_callout(
        p.drawing, p.view, "hole", json::array({117.0, 150.0}), json::object()).at("annotation").at("id");
    CHECK(p.get(callout).at("count") == 4);
    p.move_block(47.0, 0.0);  // half of the hole at x = 36
    json ann = p.get(callout);
    CHECK_FALSE(ann.value("stale", false));
    CHECK(ann.at("count") == 4);
    p.move_block(-46.0, 0.0);  // half of the hole the callout points at
    ann = p.get(callout);
    CHECK_FALSE(ann.value("stale", false));
    CHECK(ann.at("value").get<double>() == doctest::Approx(6.0));
    CHECK(ann.at("count") == 4);
    p.move_block(36.0, 0.0);  // all of the hole at x = 36
    ann = p.get(callout);
    CHECK((ann.value("stale", false) || ann.at("count") == 4));
}

TEST_CASE("section and detail dimensions stay on their edge") {
    CoveredPlate p;
    // Looking at the plate past the block; the cut removes a slice of the block's front.
    p.view = doc::drawing_add_section(
        p.drawing, p.view, json{{"normal", json::array({0, -1, 0})}, {"point", json::array({0, -42, 0})}},
        nullptr, nullptr, 1.0, json::array({150.0, 60.0}), "s1", nullptr).at("view_id");
    const json before = doc::drawing_get(p.drawing);
    const json* section = find_view(before, p.view);
    REQUIRE(section != nullptr);
    json lower;
    for (const json& line : section->at("visible"))
        if (line.size() == 2 && std::fabs(line[0][1].get<double>() - 40.0) < 1e-6 &&
            std::fabs(line[1][1].get<double>() - 40.0) < 1e-6 &&
            std::fabs(std::fabs(line[0][0].get<double>() - line[1][0].get<double>()) - 100.0) < 1e-6)
            lower = line;
    REQUIRE(lower.is_array());
    const std::string in_section = p.add("linear_dim", lower[0], lower[1]);
    const std::string cut = p.view;
    const std::string front = before.at("sheets")[0].at("views")[0].at("view_id");
    p.view = doc::drawing_add_detail(p.drawing, front, json::array({195.0, 130.0}), 12.0, 2.0, nullptr,
                                     json::array({300.0, 80.0}), "s1", nullptr).at("view_id");
    // The plate's corner at (200, 130) is at (310, 80) in the detail.
    const std::string detail = p.view;
    const std::string in_detail = p.add("note", json::array({310.0, 80.0}), nullptr, "corner");
    for (const double x : {45.0, 0.0, 80.0}) {
        CAPTURE(x);
        p.move_block(x);
        p.view = cut;
        const json d = p.get(in_section);
        CHECK_FALSE(d.value("stale", false));
        CHECK(d.at("value").get<double>() == doctest::Approx(100.0));
        p.view = detail;
        const json n = p.get(in_detail);
        if (!n.value("stale", false)) check_at(n, 310.0, 80.0);
        else CHECK(x == 45.0);  // the detail shows nothing of that edge
    }
}

TEST_CASE("assembly annotations follow their component and ignore what covers it") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("chudware_drawing_components_" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    const auto place = [](double x, double y, double z) {
        return json::array({1, 0, 0, x, 0, 1, 0, y, 0, 0, 1, z, 0, 0, 0, 1});
    };
    const auto box = [&](const char* name, double length, double height) {
        const std::string id = doc::doc_new("part", name).at("doc_id");
        doc::doc_apply_ops(id, -1, json::array({json{{"op", "add_feature"}, {"feature",
            {{"type", "box"}, {"name", name}, {"params", {{"length", dimv(length)}, {"width", dimv(10)},
                                                          {"height", dimv(height)}}}}}}}), false);
        const fs::path path = dir / (std::string(name) + ".step+");
        doc::doc_save(id, path.string());
        doc::doc_close(id);
        return path.string();
    };
    const std::string assembly = doc::doc_new("assembly", "Covered").at("doc_id");
    for (const auto& [path, transform] : {std::pair{box("plate", 100, 40), place(0, 0, 0)},
                                          std::pair{box("cover", 20, 30), place(80, -40, -5)}})
        doc::doc_apply_ops(assembly, -1, json::array({json{{"op", "asm_insert_component"},
            {"source", {{"path", path}}}, {"transform", transform}, {"fixed", true}}}), false);
    const std::string did = doc::drawing_new(json::object(), json::object(), "", assembly).at("doc_id");
    const std::string vid = doc::drawing_add_view(did, "base", "front", "s1", 1.0,
                                                  json::array({150.0, 150.0}), nullptr).at("view_id");
    doc::drawing_add_dim(did, vid, "linear_dim", json::array({100.0, 130.0}), json::array({200.0, 130.0}),
                         nullptr, nullptr, nullptr, nullptr);
    doc::drawing_add_callout(did, vid, "balloon", json::array({180.0, 130.0}), json{{"item", 1}});
    const auto check = [&](const char* moved, const json& transform, double dx, double dy) {
        doc::doc_apply_ops(assembly, -1, json::array({json{{"op", "asm_edit_component"}, {"id", moved},
                                                           {"transform", transform}}}), false);
        const json full = doc::drawing_get(did);
        const json& anns = find_view(full, vid)->at("annotations");
        check_at(anns[0], 100.0 + dx, 130.0 + dy);
        CHECK(anns[0].at("value").get<double>() == doctest::Approx(100.0));
        check_at(anns[1], 180.0 + dx, 130.0 + dy);
    };
    check("k2", place(45, -40, -5), 0, 0);
    check("k2", place(0, -40, -5), 0, 0);
    check("k1", place(30, 0, 0), 30, 0);
    check("k1", place(5, 0, 7), 5, 7);
    CHECK(doc::drawing_close(did));
    CHECK(doc::doc_close(assembly));
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST_CASE("a drawing saved before 0.4.0 finds its points on the whole edge") {
    CoveredPlate p;
    p.add("linear_dim", json::array({100.0, 130.0}), json::array({200.0, 130.0}));
    p.add("note", json::array({190.0, 130.0}), nullptr, "edge");
    p.move_block(45.0);
    json older = doc::drawing_get(p.drawing).at("tree");
    for (json& ann : older["sheets"][0]["views"][0]["annotations"])
        for (json& anchor : ann.at("model_anchors")) {
            REQUIRE(anchor.is_object());
            json& at = anchor.contains("line") ? anchor["line"] : anchor;
            REQUIRE(at.erase("edge_fraction") == 1);
        }
    const std::string did = doc::register_restored_drawing(older, p.part).at("doc_id");
    const json full = doc::drawing_get(did);
    const json& anns = full.at("sheets")[0].at("views")[0].at("annotations");
    check_at(anns[0], 100.0, 130.0);
    CHECK(anns[0].at("value").get<double>() == doctest::Approx(100.0));
    check_at(anns[1], 190.0, 130.0);
    CHECK(doc::drawing_close(did));
}

TEST_CASE("a detail view keeps the circles it encloses and dimensions them associatively") {
    const std::string src = make_cross_hole_plate();
    const json tree = doc::doc_tree(src).at("tree");
    const std::string hole = tree.at("features").at(1).at("id");
    const std::string did = doc::drawing_new(json::object(), json::object(), "Detail", src)
                                .at("doc_id");
    const std::string vid = doc::drawing_add_view(
        did, "base", "front", "s1", 1.0, json::array({150.0, 150.0}), nullptr).at("view_id");
    // Hole 1 (model x = -36) projects at sheet (114, 150), radius 3; magnify it 2x.
    const double dx = 300.0, dy = 80.0;
    const std::string det = doc::drawing_add_detail(
        did, vid, json::array({114.0, 150.0}), 6.0, json(2.0), json(nullptr),
        json::array({dx, dy}), "s1", json(nullptr)).at("view_id");
    auto detail_view = [&](const json& full) { return find_view(full, det); };
    {
        const json full = doc::drawing_get(did);
        const json* view = detail_view(full);
        REQUIRE(view != nullptr);
        int rims = 0;
        for (const json& arc : view->at("arcs")) {
            CHECK(arc.at("src").is_object());
            CHECK(std::hypot(arc.at("center")[0].get<double>() - dx,
                             arc.at("center")[1].get<double>() - dy) < 1e-6);
            CHECK(arc.at("radius").get<double>() == doctest::Approx(6.0));
            ++rims;
        }
        CHECK(rims == 2);  // front + back rim of the through hole; the other holes lie outside
    }
    const std::string dim_id = doc::drawing_add_dim(
        did, det, "diameter_dim", json::array({dx + 6.0, dy}), nullptr, nullptr, nullptr,
        nullptr, nullptr).at("annotation").at("id");
    const double c45 = std::sqrt(0.5);
    const std::string note_id = doc::drawing_add_dim(
        did, det, "note", json::array({dx + 6.0 * c45, dy + 6.0 * c45}), nullptr, nullptr,
        nullptr, json::array({dx + 20.0, dy + 20.0}), json("PILOT")).at("annotation").at("id");
    auto annotation = [&](const json& full, const std::string& id) -> json {
        const json* view = detail_view(full);
        if (!view) return nullptr;
        for (const auto& ann : view->at("annotations"))
            if (ann.value("id", std::string()) == id) return ann;
        return nullptr;
    };
    json full = doc::drawing_get(did);
    json dim = annotation(full, dim_id);
    REQUIRE(dim.is_object());
    CHECK_FALSE(dim.at("stale").get<bool>());
    CHECK(dim.at("value").get<double>() == doctest::Approx(6.0));
    json note = annotation(full, note_id);
    REQUIRE(note.is_object());
    CHECK(note.at("model_anchors").contains("leader"));

    doc::doc_apply_ops(src, -1, json::array({
        json{{"op", "edit_feature"}, {"id", hole}, {"params", {{"radius", dimv(4)}}}}
    }), false);
    full = doc::drawing_get(did);
    dim = annotation(full, dim_id);
    REQUIRE(dim.is_object());
    CHECK_FALSE(dim.at("stale").get<bool>());
    CHECK(dim.at("value").get<double>() == doctest::Approx(8.0));
    // The note's leader follows the ring outwards (sheet radius 4 x 2 = 8), its text with it.
    note = annotation(full, note_id);
    REQUIRE(note.is_object());
    CHECK(std::hypot(note.at("a")[0].get<double>() - dx, note.at("a")[1].get<double>() - dy) ==
          doctest::Approx(8.0));
    CHECK(note.at("pos")[0].get<double>() == doctest::Approx(dx + 20.0 + 2.0 * c45));

    CHECK(doc::drawing_close(did));
    CHECK(doc::doc_close(src));
}

// The prop guard's clamp: a boss with a pilot hole through it, mirrored. The mirror owns both
// rims of the copy, and they share one centre, so after the boss radius changed a diameter on
// the copy could not tell its rim from the pilot's and went stale (web demo, 2026-12-17).
TEST_CASE("a diameter on a mirrored boss follows its radius past the concentric pilot rim") {
    const std::string src = make_cross_hole_plate();
    const json tree = doc::doc_tree(src).at("tree");
    const std::string plate = tree.at("features").at(0).at("id");
    std::vector<std::string> holes;
    for (std::size_t i = 1; i < tree.at("features").size(); ++i)
        holes.push_back(tree.at("features").at(i).at("id"));
    json ops = json::array();
    for (const std::string& id : holes) ops.push_back(json{{"op", "delete_feature"}, {"id", id}});
    ops.push_back(json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Boss"},
        {"params", {{"radius", dimv(5)}, {"height", dimv(4)}, {"at", json::array({30.0, -9.0, 0.0})},
                    {"axis", json::array({0, 1, 0})}}}}}});
    ops.push_back(json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Pilot"},
        {"params", {{"radius", dimv(1.5)}, {"height", dimv(30)}, {"at", json::array({30.0, -15.0, 0.0})},
                    {"axis", json::array({0, 1, 0})}, {"mode", "cut"}}}}}});
    doc::doc_apply_ops(src, -1, ops, false);
    const json built = doc::doc_tree(src).at("tree").at("features");
    REQUIRE(built.size() == 3);
    const std::string boss = built.at(1).at("id"), pilot = built.at(2).at("id");
    doc::doc_apply_ops(src, -1, json::array({json{{"op", "add_feature"}, {"feature", {
        {"type", "mirror"}, {"name", "Copy"},
        {"params", {{"plane_point", json::array({0, 0, 0})}, {"plane_normal", json::array({1, 0, 0})}}},
        {"refs", {{"features", json::array({boss, pilot})}}}}}}}), false);
    CHECK(plate == built.at(0).at("id"));

    const std::string did = doc::drawing_new(json::object(), json::object(), "Mirror", src)
                                .at("doc_id");
    const std::string vid = doc::drawing_add_view(
        did, "base", "front", "s1", 1.0, json::array({150.0, 150.0}), nullptr).at("view_id");
    // The copy sits at model x = -30: its boss rim is the r5 circle about sheet (120, 150).
    const std::string ann_id = doc::drawing_add_dim(
        did, vid, "diameter_dim", json::array({125.0, 150.0}), nullptr, nullptr, nullptr,
        nullptr, nullptr).at("annotation").at("id");
    auto annotation = [&]() -> json {
        const json full = doc::drawing_get(did);
        const json* view = find_view(full, vid);
        if (!view) return nullptr;
        for (const auto& ann : view->at("annotations"))
            if (ann.value("id", std::string()) == ann_id) return ann;
        return nullptr;
    };
    json first = annotation();
    REQUIRE(first.is_object());
    CHECK_FALSE(first.at("stale").get<bool>());
    CHECK(first.at("value").get<double>() == doctest::Approx(10.0));
    CHECK(first.at("model_anchors").at("arc").at("selector").at("owner_feature") != boss);

    doc::doc_apply_ops(src, -1, json::array({
        json{{"op", "edit_feature"}, {"id", boss}, {"params", {{"radius", dimv(4)}}}}
    }), false);
    json edited = annotation();
    REQUIRE(edited.is_object());
    CHECK_FALSE(edited.at("stale").get<bool>());
    CHECK(edited.at("value").get<double>() == doctest::Approx(8.0));

    CHECK(doc::drawing_close(did));
    CHECK(doc::doc_close(src));
}

namespace {
// A ⌀100.1 x 12 ring with a 1.6 mm wall about Z: the prop guard's duct.
std::string make_ring() {
    const std::string id = doc::doc_new("part", "Ring").at("doc_id").get<std::string>();
    doc::doc_apply_ops(id, -1, json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Outer"},
             {"params", {{"radius", dimv(50.05)}, {"height", dimv(12)},
                         {"at", json::array({0.0, 0.0, 0.0})}, {"axis", json::array({0, 0, 1})}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Bore"},
             {"params", {{"radius", dimv(48.45)}, {"height", dimv(40)},
                         {"at", json::array({0.0, 0.0, -14.0})}, {"axis", json::array({0, 0, 1})},
                         {"mode", "cut"}}}}}},
    }), false);
    return id;
}

json midpoint(const json& line) {
    return json::array({(line[0][0].get<double>() + line[1][0].get<double>()) / 2.0,
                        (line[0][1].get<double>() + line[1][1].get<double>()) / 2.0});
}
}  // namespace

// A section's cut-plane lines carried no model identity, so a dimension between them was
// stale the moment it was made and face-pair dimensions found no witness lines.
TEST_CASE("section cut-plane lines name their source face and dimension associatively") {
    const std::string src = make_ring();
    const json tree = doc::doc_tree(src).at("tree");
    const std::string outer = tree.at("features").at(0).at("id");
    std::map<std::string, double> cylinder_radius;
    std::vector<std::pair<double, std::string>> planes;  // (centroid z, sid)
    std::set<std::string> face_sids;
    const json faces = doc::doc_query(src, json{{"of", "face"}});
    for (const json& m : faces.at("matches")) {
        face_sids.insert(m.at("sid").get<std::string>());
        if (m.value("surf", std::string()) == "cylinder")
            cylinder_radius[m.at("sid").get<std::string>()] = m.at("radius").get<double>();
        else if (m.value("surf", std::string()) == "plane")
            planes.emplace_back(m.at("centroid")[2].get<double>(), m.at("sid").get<std::string>());
    }
    REQUIRE(planes.size() == 2);
    std::sort(planes.begin(), planes.end());

    const std::string did = doc::drawing_new(json::object(), json::object(), "Ring", src)
                                .at("doc_id");
    const std::string vid = doc::drawing_add_view(
        did, "base", "front", "s1", 1.0, json::array({150.0, 150.0}), nullptr).at("view_id");
    const std::string sec = doc::drawing_add_section(
        did, vid, json(nullptr), json::array({json::array({150.0, 100.0}), json::array({150.0, 200.0})}),
        json(nullptr), json(nullptr), json::array({300.0, 150.0}), "s1", json(false),
        json::object()).at("view_id");

    // Every cut-plane line names the face it was cut from; per wall: outer, bore, top, bottom.
    json full = doc::drawing_get(did);
    const json* view = find_view(full, sec);
    REQUIRE(view != nullptr);
    std::map<std::string, std::vector<json>> by_face;
    const json& lines = view->at("visible");
    const json& srcs = view->at("visible_src");
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (!srcs[i].is_object() || srcs[i].at("kind") != "section") continue;
        CHECK(face_sids.count(srcs[i].at("sid").get<std::string>()) == 1);
        if (lines[i].size() == 2) by_face[srcs[i].at("sid").get<std::string>()].push_back(lines[i]);
    }
    std::string outer_sid, bore_sid;
    for (const auto& [sid, r] : cylinder_radius) (r > 49.0 ? outer_sid : bore_sid) = sid;
    REQUIRE(by_face[outer_sid].size() == 2);
    REQUIRE(by_face[bore_sid].size() == 2);
    REQUIRE(by_face[planes.front().second].size() == 2);
    REQUIRE(by_face[planes.back().second].size() == 2);
    auto rightmost = [](const std::vector<json>& ls) {
        return *std::max_element(ls.begin(), ls.end(), [](const json& a, const json& b) {
            return midpoint(a)[0].get<double>() < midpoint(b)[0].get<double>();
        });
    };

    // Wall thickness between the outer and bore cut lines of the right-hand wall.
    const json wall = doc::drawing_add_dim(
        did, sec, "linear_dim", midpoint(rightmost(by_face[outer_sid])),
        midpoint(rightmost(by_face[bore_sid])), nullptr, nullptr, nullptr, nullptr)
                          .at("annotation");
    CHECK_FALSE(wall.at("stale").get<bool>());
    CHECK(wall.at("value").get<double>() == doctest::Approx(1.6));
    // The ring height between its two planar end faces, as add_dimension's face pair sends it.
    const json height = doc::drawing_add_dim(
        did, sec, "linear_dim", midpoint(rightmost(by_face[planes.front().second])),
        midpoint(rightmost(by_face[planes.back().second])), nullptr, nullptr, nullptr, nullptr,
        json{{"a", planes.front().second}, {"b", planes.back().second},
             {"faces", json::array({planes.front().second, planes.back().second})}})
                            .at("annotation");
    CHECK_FALSE(height.at("stale").get<bool>());
    CHECK(height.at("value").get<double>() == doctest::Approx(12.0));

    doc::doc_apply_ops(src, -1, json::array({
        json{{"op", "edit_feature"}, {"id", outer}, {"params", {{"radius", dimv(51.05)}}}}
    }), false);
    full = doc::drawing_get(did);
    view = find_view(full, sec);
    REQUIRE(view != nullptr);
    for (const json& ann : view->at("annotations")) {
        CAPTURE(ann.dump());
        CHECK_FALSE(ann.at("stale").get<bool>());
        if (ann.at("id") == wall.at("id")) CHECK(ann.at("value").get<double>() == doctest::Approx(2.6));
        if (ann.at("id") == height.at("id")) CHECK(ann.at("value").get<double>() == doctest::Approx(12.0));
    }

    CHECK(doc::drawing_close(did));
    CHECK(doc::doc_close(src));
}

TEST_CASE("failed source rebuild cannot project an unconsumed tool as drawing geometry") {
    const std::string src = make_cross_hole_plate();
    const json valid = doc::doc_tree(src).at("tree");
    const std::string drawing = doc::drawing_new(json::object(), json::object(),
                                                  "Failed source", src).at("doc_id");
    const auto view = doc::drawing_add_view(drawing, "base", "front", "s1", json(1.0),
                                             json::array({150.0, 150.0}), json(nullptr));
    const json before = doc::drawing_get(drawing);
    json broken = valid;
    const std::string base = broken.at("features").at(0).at("id");
    broken["features"].push_back({
        {"id", "f90"}, {"type", "box"}, {"name", "StandaloneTool"}, {"suppressed", false},
        {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 20.0},
                    {"at", {0, 0, 0}}, {"merge", false}}}, {"refs", json::object()}});
    broken["features"].push_back({
        {"id", "f91"}, {"type", "boolean"}, {"name", "FailedBoolean"}, {"suppressed", false},
        {"params", {{"op", "subtract"}}},
        {"refs", {{"targets", json::array({base})}, {"tools", json::array({"f999"})}}}});

    doc::drawing_set_source(drawing, broken, json::object());
    try {
        doc::drawing_get(drawing);
        FAIL("a failed source must not project its partial tool solids");
    } catch (const doc::OpError& error) {
        CHECK(error.code == "rebuild_failed");
        CHECK(error.detail.at("reason") == "feature_failed");
    }
    CHECK_THROWS_AS(doc::drawing_add_view(drawing, "base", "top", "s1", json(1.0),
                                          json::array({100.0, 100.0}), json(nullptr)),
                    doc::OpError);
    CHECK_THROWS_AS(doc::drawing_set_view(drawing, view.at("view_id"), json(2.0),
                                          json(nullptr), json(nullptr), json(nullptr)),
                    doc::OpError);
    // Failed projection/edit attempts leave existing views and revision untouched;
    // restoring a complete source gives back the same projection.
    doc::drawing_set_source(drawing, valid, json::object());
    const json after = doc::drawing_get(drawing);
    CHECK(after.at("revision") == before.at("revision"));
    CHECK(after.at("tree").at("sheets") == before.at("tree").at("sheets"));
    const std::string view_id = view.at("view_id");
    const json* prior_view = find_view(before, view_id);
    const json* restored_view = find_view(after, view_id);
    REQUIRE(prior_view != nullptr);
    REQUIRE(restored_view != nullptr);
    for (const char* layer : {"visible", "hidden", "arcs"})
        CHECK(restored_view->at(layer) == prior_view->at(layer));
    CHECK(doc::drawing_close(drawing));
    CHECK(doc::doc_close(src));
}

namespace {
namespace fs = std::filesystem;

struct HistoryDrawingSource {
    std::string id;
    std::string datum;
    json built;
    fs::path archive;
    fs::path directory;
    std::vector<std::string> drawings;

    HistoryDrawingSource() {
        id = doc::doc_new("part", "DrawingHistorySource").at("doc_id").get<std::string>();
        built = doc::doc_apply_ops(id, -1, json::array({
            json{{"op", "add_feature"}, {"feature", {
                {"type", "box"}, {"name", "Base"},
                {"params", {{"length", dimv(20)}, {"width", dimv(20)}, {"height", dimv(10)}}}}}},
            json{{"op", "add_feature"}, {"feature", {
                {"type", "plane"}, {"name", "UnusedDatum"},
                {"params", {{"method", "offset"}, {"offset", 10.0}}},
                {"refs", {{"base", "plane.top"}}}}}}
        }), false);
        datum = built.at("id_map").at("$1").get<std::string>();
        doc::doc_clear_history(id);
        const std::string unique = id + "-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count());
        archive = fs::temp_directory_path() / ("drawing-history-" + unique + ".draw+");
        directory = fs::temp_directory_path() / ("drawing-history-" + unique + "-directory");
    }

    ~HistoryDrawingSource() {
        for (const auto& drawing : drawings) {
            try { doc::drawing_close(drawing); } catch (...) {}
        }
        try { doc::doc_close(id); } catch (...) {}
        std::error_code ec;
        fs::remove(archive, ec);
        fs::remove(directory, ec);
    }
};

bool has_history_fix(const json& report, const char* list, const std::string& id) {
    for (const auto& fix : report.at(list))
        for (const auto& feature : fix.at("feature_ids"))
            if (feature == id) return true;
    return false;
}

bool history_safe(const HistoryDrawingSource& source) {
    return has_history_fix(doc::doc_eval_model_history(source.id), "safe_fixes", source.datum);
}

bool source_dirty(const std::string& id) {
    const json docs = doc::doc_list();
    for (const auto& entry : docs.at("docs"))
        if (entry.at("doc_id") == id) return entry.at("dirty").get<bool>();
    throw std::runtime_error("source document is not open");
}
}  // namespace

TEST_CASE("live and saved standalone drawings protect their source history") {
    HistoryDrawingSource source;
    const json before = doc::doc_tree(source.id);
    const long revision = before.at("revision").get<long>();
    const bool dirty = source_dirty(source.id);
    REQUIRE(history_safe(source));
    CHECK(doc::doc_dep_query(source.id, "drawing").at("dependents").empty());
    CHECK_THROWS(doc::doc_undo(source.id));

    // Both fail after a source was associated, without leaving an invisible drawing.
    CHECK_THROWS(doc::register_restored_drawing(
        json{{"schema", "aicad.drawing/1"}, {"name", 17}, {"sheets", json::array()}},
        source.id));
    CHECK_THROWS(doc::drawing_make(source.id, json{{"projection", 17}}));
    CHECK(doc::doc_dep_query(source.id, "drawing").at("dependents").empty());
    REQUIRE(history_safe(source));

    const json created =
        doc::drawing_new(json::object(), json::object(), "Source drawing", source.id);
    const std::string drawing = created.at("doc_id").get<std::string>();
    source.drawings.push_back(drawing);
    const json dependents = doc::doc_dep_query(source.id, "drawing").at("dependents");
    REQUIRE(dependents.size() == 1);
    CHECK(dependents[0].at("dep_doc_id") == drawing);
    CHECK(dependents[0].at("linked_revision") == revision);
    CHECK_FALSE(history_safe(source));
    CHECK_THROWS(doc::doc_apply_ops(source.id, revision, json::array({
        {{"op", "simplify_history"}, {"features", json::array({source.datum})}}
    }), false));
    CHECK(doc::doc_tree(source.id).at("tree") == before.at("tree"));
    CHECK(doc::doc_tree(source.id).at("revision") == revision);
    CHECK_THROWS(doc::doc_undo(source.id));

    const json saved = doc::drawing_save_standalone(drawing, source.archive.string());
    CHECK(saved.at("path") == source.archive.string());
    const auto archive =
        doc::editable_container_open(source.archive.string(), "aicad.draw+/", ".draw+");
    REQUIRE(archive.extra.count("source/document.json") == 1);
    const json embedded = json::parse(archive.extra.at("source/document.json"));
    CHECK(embedded.at("features") == before.at("tree").at("features"));
    CHECK(doc::doc_live_source(source.id).at("path").is_null());
    CHECK(source_dirty(source.id) == dirty);
    CHECK(doc::doc_tree(source.id).at("tree") == before.at("tree"));
    CHECK(doc::doc_tree(source.id).at("revision") == revision);

    CHECK(doc::drawing_close(drawing));
    CHECK(doc::doc_dep_query(source.id, "drawing").at("dependents").empty());
    const json published_report = doc::doc_eval_model_history(source.id);
    CHECK_FALSE(has_history_fix(published_report, "safe_fixes", source.datum));
    CHECK(has_history_fix(published_report, "blocked_fixes", source.datum));
    CHECK_THROWS(doc::doc_apply_ops(source.id, revision, json::array({
        {{"op", "simplify_history"}, {"features", json::array({source.datum})}}
    }), false));
    const json no_op = doc::doc_apply_ops(source.id, revision,
        json::array({{{"op", "simplify_history"}}}), false);
    CHECK(no_op.at("tree") == before.at("tree"));
    CHECK(no_op.at("revision") == revision);
    CHECK(doc::doc_tree(source.id).at("tree") == before.at("tree"));
    CHECK(doc::doc_tree(source.id).at("revision") == revision);
    CHECK(source_dirty(source.id) == dirty);
    CHECK_THROWS(doc::doc_undo(source.id));

    // Reopening without a saved .step+ creates an already-public embedded source.
    const json opened = doc::drawing_open_standalone(source.archive.string());
    CHECK(opened.at("source_state") == "embedded_opened");
    const std::string reopened_drawing = opened.at("drawing_id").get<std::string>();
    const std::string reopened_source = opened.at("source_doc_id").get<std::string>();
    source.drawings.push_back(reopened_drawing);
    CHECK_FALSE(has_history_fix(doc::doc_eval_model_history(reopened_source),
                                "safe_fixes", source.datum));
    CHECK(doc::doc_dep_query(reopened_source, "drawing").at("dependents").size() == 1);
    CHECK(doc::drawing_close(reopened_drawing));
    CHECK(doc::doc_live_source(reopened_source).is_null());
    CHECK(doc::doc_dep_query(reopened_source, "drawing").at("dependents").empty());

    const json reopened = doc::drawing_open_standalone(source.archive.string());
    const std::string replacement_drawing = reopened.at("drawing_id").get<std::string>();
    const std::string replaced_source = reopened.at("source_doc_id").get<std::string>();
    source.drawings.push_back(replacement_drawing);
    doc::drawing_set_source(replacement_drawing, before.at("tree"), json::object());
    CHECK(doc::doc_live_source(replaced_source).is_null());
    CHECK(doc::doc_dep_query(replaced_source, "drawing").at("dependents").empty());
    CHECK(doc::drawing_close(replacement_drawing));
}

TEST_CASE("failed standalone save does not publish source history") {
    HistoryDrawingSource source;
    REQUIRE(history_safe(source));
    const std::string drawing =
        doc::drawing_new(json::object(), json::object(), "", source.id)
            .at("doc_id").get<std::string>();
    source.drawings.push_back(drawing);
    CHECK_FALSE(history_safe(source));
    const json before = doc::drawing_get(drawing);
    fs::create_directories(source.directory);
    CHECK_THROWS(doc::drawing_save_standalone(drawing, source.directory.string()));
    const json after = doc::drawing_get(drawing);
    CHECK(after.at("tree") == before.at("tree"));
    CHECK(after.at("revision") == before.at("revision"));
    CHECK(doc::doc_dep_query(source.id, "drawing").at("dependents").size() == 1);
    CHECK(doc::drawing_close(drawing));
    CHECK(doc::doc_dep_query(source.id, "drawing").at("dependents").empty());
    CHECK(history_safe(source));
    CHECK(doc::doc_live_source(source.id).at("path").is_null());
    CHECK_THROWS(doc::doc_undo(source.id));
}

TEST_CASE("drawing source replacement, restoration and source close balance dependencies") {
    HistoryDrawingSource source;
    const json created =
        doc::drawing_new(json::object(), json::object(), "", source.id);
    const std::string drawing = created.at("doc_id").get<std::string>();
    source.drawings.push_back(drawing);
    CHECK_FALSE(history_safe(source));

    const std::string other =
        doc::doc_new("part", "OtherDrawingSource").at("doc_id").get<std::string>();
    const json other_tree = doc::doc_tree(other).at("tree");
    CHECK(doc::doc_close(other));
    doc::drawing_set_source(drawing, other_tree, json::object());
    CHECK(doc::doc_dep_query(source.id, "drawing").at("dependents").empty());
    REQUIRE(history_safe(source));

    const std::string restored =
        doc::register_restored_drawing(created.at("drawing"), source.id)
            .at("doc_id").get<std::string>();
    source.drawings.push_back(restored);
    CHECK_FALSE(history_safe(source));
    CHECK(doc::doc_dep_query(source.id, "drawing").at("dependents").size() == 1);
    CHECK(doc::drawing_close(restored));
    REQUIRE(history_safe(source));

    const std::string closing =
        doc::register_restored_drawing(created.at("drawing"), source.id)
            .at("doc_id").get<std::string>();
    source.drawings.push_back(closing);
    CHECK(doc::doc_close(source.id));
    CHECK(doc::doc_dep_query(source.id, "drawing").at("dependents").empty());
    const json frozen = doc::drawing_get(closing);
    CHECK(frozen.at("source_state") == "closed");
    CHECK(frozen.at("source_missing") == true);
    CHECK(doc::drawing_close(closing));
    CHECK(doc::drawing_close(drawing));
}

TEST_CASE("racing standalone save and drawing close cannot expose saved source history") {
    for (int attempt = 0; attempt < 4; ++attempt) {
        HistoryDrawingSource source;
        const std::string drawing =
            doc::drawing_new(json::object(), json::object(), "", source.id)
                .at("doc_id").get<std::string>();
        source.drawings.push_back(drawing);
        const long revision = source.built.at("revision").get<long>();
        const json cleanup_ops = json::array({
            {{"op", "simplify_history"}, {"features", json::array({source.datum})}}
        });
        std::atomic<bool> start{false};
        bool saved = false;
        bool closed = false;
        bool cleaned = false;
        std::exception_ptr save_error, close_error, cleanup_error;
        std::thread saver([&] {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            try {
                doc::drawing_save_standalone(drawing, source.archive.string());
                saved = true;
            } catch (...) {
                save_error = std::current_exception();
            }
        });
        std::thread closer([&] {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            try {
                closed = doc::drawing_close(drawing);
            } catch (...) {
                close_error = std::current_exception();
            }
        });
        std::thread cleaner([&] {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            try {
                doc::doc_apply_ops(source.id, revision, cleanup_ops, false);
                cleaned = true;
            } catch (...) {
                cleanup_error = std::current_exception();
            }
        });
        start.store(true, std::memory_order_release);
        saver.join();
        closer.join();
        cleaner.join();
        CHECK_FALSE(close_error);
        CHECK(closed);
        if (save_error) {
            try {
                std::rethrow_exception(save_error);
            } catch (const doc::OpError& error) {
                CHECK(error.code == "unknown_doc");
            } catch (...) {
                FAIL("unexpected error from racing drawing save");
            }
        }
        if (cleanup_error) {
            try {
                std::rethrow_exception(cleanup_error);
            } catch (const doc::OpError& error) {
                CHECK(error.code == "invalid_op");
            } catch (...) {
                FAIL("unexpected error from racing history cleanup");
            }
        }
        if (saved) CHECK_FALSE(cleaned);
        CHECK(doc::doc_dep_query(source.id, "drawing").at("dependents").empty());
        CHECK(history_safe(source) == (!saved && !cleaned));
    }
}

TEST_CASE("drawings restored with a part close with it unless a client holds them") {
    HistoryDrawingSource source;
    const std::string drawing =
        doc::drawing_new(json::object(), json::object(), "", source.id)
            .at("doc_id").get<std::string>();
    source.drawings.push_back(drawing);
    const fs::path part = source.archive.parent_path() / (source.archive.stem().string() + ".step+");
    struct RemovePart {
        fs::path path;
        ~RemovePart() { std::error_code ec; fs::remove(path, ec); }
    } remove_part{part};
    doc::doc_save(source.id, part.string());
    CHECK(doc::drawing_close(drawing));
    source.drawings.clear();
    const std::size_t baseline = doc::drawing_list().at("drawings").size();

    // Opening and closing the part restores and drops its drawing every time: before,
    // each cycle left one more session with a frozen copy of the part and its views.
    for (int cycle = 0; cycle < 4; ++cycle) {
        const json opened = doc::doc_open(part.string());
        REQUIRE(opened.at("drawings").size() == 1);
        CHECK(doc::drawing_list().at("drawings").size() == baseline + 1);
        CHECK(doc::doc_close(opened.at("doc_id").get<std::string>()));
        CHECK(doc::drawing_list().at("drawings").size() == baseline);
    }

    // A drawing a client has used (any RPC naming it) survives with its stale view.
    const json opened = doc::doc_open(part.string());
    const std::string held = opened.at("drawings").at(0).at("doc_id").get<std::string>();
    doc::drawing_note_client_use(held);
    CHECK(doc::doc_close(opened.at("doc_id").get<std::string>()));
    REQUIRE(doc::drawing_list().at("drawings").size() == baseline + 1);
    const json frozen = doc::drawing_get(held);
    CHECK(frozen.at("source_state") == "closed");
    CHECK(frozen.at("source_missing") == true);
    CHECK(doc::drawing_close(held));
}

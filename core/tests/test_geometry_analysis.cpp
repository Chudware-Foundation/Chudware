#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <ctime>

#include <BRepAlgoAPI_Common.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <BRepBuilderAPI_MakeVertex.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepPrimAPI_MakeCone.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <BRepPrimAPI_MakeTorus.hxx>
#include <BRep_Builder.hxx>
#include <Bnd_Box.hxx>
#include <TopLoc_Location.hxx>
#include <TopoDS_Compound.hxx>
#include <gp_Ax2.hxx>
#include <gp_Circ.hxx>
#include <gp_Pln.hxx>
#include <gp_Mat.hxx>
#include <gp_Trsf.hxx>
#include <gp_XYZ.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepFilletAPI_MakeFillet.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakePrism.hxx>
#include <BRepPrimAPI_MakeRevol.hxx>
#include <Geom_BezierCurve.hxx>
#include <TColgp_Array1OfPnt.hxx>
#include <gp_Ax1.hxx>
#include <gp_Vec.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_ListIteratorOfListOfShape.hxx>
#include <TopoDS.hxx>
#include <gp_Pnt.hxx>

#include "geom/geometry_analysis.h"
#include "geom/optimal_box.h"

using nlohmann::json;

static json analyze(const TopoDS_Shape& shape, json options = json::object()) {
    return chudware::geom::geometry_analysis(
        {shape}, {1}, {::geom::optimal_box(shape, false)}, options)["bodies"][0];
}

static bool has(const json& body, const char* kind) {
    for (const auto& row : body["findings"])
        if (row["kind"] == kind) return true;
    return false;
}

// A plate with side x side round holes, the last of them `shift` mm off its place.
static TopoDS_Shape holed_plate(int side, double shift = 0) {
    const double pitch = 8, size = pitch * side;
    BRepBuilderAPI_MakeFace face(gp_Pln(gp::XOY()), 0, size, 0, size);
    for (int i = 0; i < side * side; ++i) {
        const gp_Pnt at(pitch * (i % side + 0.5) - (i + 1 == side * side ? shift : 0),
                        pitch * (i / side + 0.5), 0);
        const gp_Circ hole(gp_Ax2(at, -gp::DZ()), 2);
        face.Add(BRepBuilderAPI_MakeWire(BRepBuilderAPI_MakeEdge(hole)).Wire());
    }
    return BRepPrimAPI_MakePrism(face.Face(), gp_Vec(0, 0, 6)).Shape();
}

TEST_CASE("a plate with many holes is analyzed in less time than the kernel's full check takes") {
    const TopoDS_Shape plate = holed_plate(30);
    const Bnd_Box box = ::geom::optimal_box(plate, false);
    json body;
    const auto fastest = [](const auto& run) {
        double best = 1e9;
        for (int i = 0; i < 2; ++i) {
            const std::clock_t from = std::clock();
            run();
            best = std::min(best, double(std::clock() - from) / CLOCKS_PER_SEC);
        }
        return best;
    };
    const double ours = fastest([&] {
        body = chudware::geom::geometry_analysis({plate}, {1}, {box}, json::object())["bodies"][0];
    });
    const double full = fastest([&] { REQUIRE(BRepCheck_Analyzer(plate).IsValid()); });
    CHECK(body["brep_valid"] == true);
    CAPTURE(ours);
    CAPTURE(full);
    CHECK(ours < 0.8 * full);

    const TopoDS_Shape crossing = holed_plate(30, 5);
    CHECK_FALSE(BRepCheck_Analyzer(crossing).IsValid());
    const json bad = analyze(crossing);
    CHECK(bad["brep_valid"] == false);
    CHECK(has(bad, "brep_invalid"));
}

TEST_CASE("a clean solid has no default geometry findings; tiny step has selectable small entities") {
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(10, 10, 10).Shape();
    const auto clean = analyze(box);
    CHECK(clean["brep_valid"] == true);
    CHECK(clean["findings"].empty());

    BRepAlgoAPI_Fuse fuse(box,
        BRepPrimAPI_MakeBox(gp_Pnt(9.995, 2, 2), 0.01, 1, 1).Shape());
    fuse.Build();
    REQUIRE(fuse.IsDone());
    const auto stepped = analyze(fuse.Shape());
    CHECK(has(stepped, "short_edge"));
    CHECK(has(stepped, "small_face"));
    TopTools_IndexedMapOfShape faces, edges;
    TopExp::MapShapes(fuse.Shape(), TopAbs_FACE, faces);
    TopExp::MapShapes(fuse.Shape(), TopAbs_EDGE, edges);
    for (const auto& row : stepped["findings"]) {
        const int face = row["face_id"], edge = row["edge_id"];
        CHECK(face >= 0);
        CHECK(edge >= 0);
        CHECK(face <= faces.Extent());
        CHECK(edge <= edges.Extent());
    }
}

TEST_CASE("a cylindrical face counts both seam uses in its perimeter but reports the edge once") {
    const TopoDS_Shape sleeve = BRepPrimAPI_MakeCylinder(2, 10).Face();
    json options = {{"min_face_area", 0}, {"min_edge_length", 11}, {"sliver_ratio", 0.08},
                    {"gap_tol", 0}};
    const auto report = analyze(sleeve, options);
    const auto& rows = report.at("findings");
    REQUIRE(rows.size() == 4);
    CHECK(rows[0]["kind"] == "sliver_face");
    const double circumference = 4 * std::acos(-1.0);
    const double perimeter = 2 * (circumference + 10);
    CHECK(rows[0]["value"].get<double>() == doctest::Approx(10 * circumference / (perimeter * perimeter)));
    int short_edges = 0, open_edges = 0;
    for (const auto& row : rows) {
        if (row["kind"] == "short_edge") {
            ++short_edges;
            CHECK(row["value"].get<double>() == doctest::Approx(10));
        }
        if (row["kind"] == "open_edge") ++open_edges;
    }
    CHECK(short_edges == 1);
    CHECK(open_edges == 2);

    options["sliver_ratio"] = 0;
    CHECK(has(analyze(sleeve, options), "short_edge"));
    options["min_edge_length"] = 0;
    const auto boundaries = analyze(sleeve, options);
    REQUIRE(boundaries["findings"].size() == 2);
    for (const auto& row : boundaries["findings"]) CHECK(row["kind"] == "open_edge");
}

TEST_CASE("explicit G1 inspection distinguishes sharp corners from fillet tangencies") {
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(10, 10, 10).Shape();
    const json options = {{"include_discontinuities", true}};
    CHECK(has(analyze(box, options), "non_g1_edge"));

    TopExp_Explorer exp(box, TopAbs_EDGE);
    REQUIRE(exp.More());
    BRepFilletAPI_MakeFillet fillet(box);
    fillet.Add(2.0, TopoDS::Edge(exp.Current()));
    fillet.Build();
    REQUIRE(fillet.IsDone());
    const auto result = analyze(fillet.Shape(), options);
    TopTools_IndexedMapOfShape edge_ids;
    TopExp::MapShapes(fillet.Shape(), TopAbs_EDGE, edge_ids);
    TopTools_IndexedDataMapOfShapeListOfShape edge_faces;
    TopExp::MapShapesAndAncestors(fillet.Shape(), TopAbs_EDGE, TopAbs_FACE, edge_faces);
    int tangent_edges = 0;
    for (int i = 1; i <= edge_faces.Extent(); ++i) {
        const auto& fs = edge_faces.FindFromIndex(i);
        if (fs.Extent() != 2) continue;
        bool cylinder = false, plane = false;
        for (TopTools_ListIteratorOfListOfShape it(fs); it.More(); it.Next()) {
            const auto surf = BRepAdaptor_Surface(TopoDS::Face(it.Value())).GetType();
            cylinder |= surf == GeomAbs_Cylinder;
            plane |= surf == GeomAbs_Plane;
        }
        if (!cylinder || !plane) continue;
        const int edge_id = edge_ids.FindIndex(edge_faces.FindKey(i));
        bool flagged = false;
        for (const auto& finding : result["findings"])
            flagged |= finding["kind"] == "non_g1_edge" && finding["edge_id"] == edge_id;
        if (!flagged) ++tangent_edges;
    }
    CHECK(tangent_edges >= 2);
    CHECK(has(result, "non_g1_edge")); // remaining sharp box corners
}

TEST_CASE("optimal box equals OCCT's for curved, nested, turned and loose geometry") {
    const auto cut = [](const TopoDS_Shape& a, const TopoDS_Shape& b) {
        return TopoDS_Shape(BRepAlgoAPI_Cut(a, b).Shape());
    };
    TopoDS_Shape part = BRepPrimAPI_MakeBox(gp_Pnt(-20, -15, -10), 40, 30, 20).Shape();
    for (int k = 0; k < 4; ++k)  // curved faces well inside the part
        part = cut(part, BRepPrimAPI_MakeSphere(gp_Pnt(-12 + 8 * k, 0, 0), 3).Shape());
    part = cut(part, BRepPrimAPI_MakeTorus(gp_Ax2(gp_Pnt(0, 0, 10), gp_Dir(0, 0, 1)), 8, 2).Shape());
    BRep_Builder builder;
    TopoDS_Compound all;
    builder.MakeCompound(all);
    builder.Add(all, part);
    builder.Add(all, BRepPrimAPI_MakeTorus(gp_Ax2(gp_Pnt(30, 0, 0), gp_Dir(1, 2, 3)), 9, 3).Shape());
    builder.Add(all, BRepPrimAPI_MakeCone(gp_Ax2(gp_Pnt(0, 40, 0), gp_Dir(1, 1, 0)), 6, 0, 11).Shape());
    TopoDS_Compound loose;  // an edge and a vertex on no face reach furthest
    builder.MakeCompound(loose);
    builder.Add(loose, all);
    builder.Add(loose, BRepBuilderAPI_MakeEdge(gp_Circ(gp_Ax2(gp_Pnt(0, 0, 70), gp_Dir(1, 0, 1)), 5)).Shape());
    builder.Add(loose, BRepBuilderAPI_MakeVertex(gp_Pnt(-90, 1, 2)).Shape());
    // A curved face whose loose edges reach past a slightly larger one.
    TopoDS_Compound sloppy;
    builder.MakeCompound(sloppy);
    const TopoDS_Shape rod = BRepPrimAPI_MakeCylinder(5, 20).Face();
    for (TopExp_Explorer it(rod, TopAbs_EDGE); it.More(); it.Next())
        builder.UpdateEdge(TopoDS::Edge(it.Current()), 0.01);
    builder.Add(sloppy, rod);
    builder.Add(sloppy, BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, -0.005), gp_Dir(0, 0, 1)),
                                                 5.005, 20.01).Face());
    // Slanted holes end in ellipses, cone sectors in lines and arcs.
    TopoDS_Shape drilled = BRepPrimAPI_MakeCone(gp_Ax2(gp_Pnt(0, 0, 0), gp_Dir(0, 1, 3)), 14, 6, 9, 4.0).Shape();
    for (int k = 0; k < 3; ++k)
        drilled = cut(drilled, BRepPrimAPI_MakeCylinder(
            gp_Ax2(gp_Pnt(-6 + 5 * k, -3, -20), gp_Dir(0.2 * k, 0.1, 1)), 1.5, 50).Shape());
    // Revolved and extruded splines: inside the part, reaching past it, and alone.
    TColgp_Array1OfPnt poles(1, 4);
    poles.SetValue(1, gp_Pnt(4, 0, -3));
    poles.SetValue(2, gp_Pnt(9, 0, -1));
    poles.SetValue(3, gp_Pnt(1, 0, 1));
    poles.SetValue(4, gp_Pnt(6, 0, 4));
    const TopoDS_Shape wave = BRepBuilderAPI_MakeEdge(new Geom_BezierCurve(poles)).Shape();
    TopoDS_Compound swept;
    builder.MakeCompound(swept);
    builder.Add(swept, BRepPrimAPI_MakeRevol(wave, gp_Ax1(gp_Pnt(1, 0, 0), gp_Dir(0, 0.2, 1)), 2.5).Shape());
    builder.Add(swept, BRepPrimAPI_MakePrism(wave, gp_Vec(1, 7, 2)).Shape());
    TopoDS_Compound inside;
    builder.MakeCompound(inside);
    builder.Add(inside, part);
    builder.Add(inside, swept);
    builder.Add(inside, swept.Moved(TopLoc_Location([] {
        gp_Trsf t;
        t.SetTranslation(gp_Vec(16, 9, 7));
        return t;
    }())));
    for (const TopoDS_Shape& shape : {TopoDS_Shape(swept), TopoDS_Shape(inside), part, TopoDS_Shape(all), TopoDS_Shape(loose),
                                      TopoDS_Shape(sloppy), drilled})
        for (int turn = 0; turn < 6; ++turn)
            for (const bool tolerance : {false, true}) {
                CAPTURE(turn);
                CAPTURE(tolerance);
                gp_Trsf t;
                t.SetRotation(gp_Ax1(gp_Pnt(3, 1, 2), gp_Dir(1, 0.3 * turn, 2)), 0.7 * turn);
                const TopoDS_Shape placed = shape.Moved(TopLoc_Location(t));
                Bnd_Box expected;
                BRepBndLib::AddOptimal(placed, expected, Standard_False, tolerance);
                double e[6], g[6];
                expected.Get(e[0], e[1], e[2], e[3], e[4], e[5]);
                ::geom::optimal_box(placed, tolerance).Get(g[0], g[1], g[2], g[3], g[4], g[5]);
                // OCCT finds how far a sphere or torus reaches by a search that stops within
                // about 5e-7 mm.
                const bool round = !shape.IsSame(swept) && !shape.IsSame(sloppy);
                for (int k = 0; k < 6; ++k) {
                    if (round) CHECK(std::abs(g[k] - e[k]) <= 1e-6);
                    else if (tolerance) CHECK(g[k] == e[k]);
                    else CHECK(std::abs(g[k] - e[k]) <= 2e-7);
                }
            }
    CHECK(::geom::optimal_box(TopoDS_Shape(), true).IsVoid());
}

TEST_CASE("optimal box of rounded parts is their true size") {
    const auto check = [](const TopoDS_Shape& shape, const std::array<double, 6>& size) {
        double g[6];
        ::geom::optimal_box(shape, false).Get(g[0], g[1], g[2], g[3], g[4], g[5]);
        for (int k = 0; k < 6; ++k) {
            CAPTURE(k);
            CHECK(std::abs(g[k] - size[k]) < 1e-9);
        }
    };
    // A block with every edge rounded is a smaller block grown by the radius.
    const TopoDS_Shape block = BRepPrimAPI_MakeBox(gp_Pnt(-10, -6, -4), 20, 12, 8).Shape();
    BRepFilletAPI_MakeFillet fillet(block);
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(block, TopAbs_EDGE, edges);
    for (int i = 1; i <= edges.Extent(); ++i) fillet.Add(2.0, TopoDS::Edge(edges(i)));
    const TopoDS_Shape rounded = fillet.Shape();
    const TopoDS_Shape ring = BRepPrimAPI_MakeTorus(9, 3).Shape();
    const TopoDS_Shape ball = BRepPrimAPI_MakeSphere(5).Shape();
    // Its far side is an edge; the other sides are the ball's own.
    const TopoDS_Shape cap =
        BRepAlgoAPI_Common(ball, BRepPrimAPI_MakeBox(gp_Pnt(-9, -9, -9), 12, 18, 18).Shape()).Shape();
    for (int turn = 0; turn < 8; ++turn)
        for (const bool mirrored : {false, true}) {
            CAPTURE(turn);
            CAPTURE(mirrored);
            gp_Trsf t, mirror;
            t.SetRotation(gp_Ax1(gp_Pnt(3, 1, 2), gp_Dir(1, 0.3 * turn, 2)), 0.7 * turn);
            if (mirrored) mirror.SetMirror(gp_Ax2(gp_Pnt(1, 2, 3), gp_Dir(1, 1, 2)));
            const gp_Trsf at = mirror * t;
            const auto placed = [&](const TopoDS_Shape& s) { return s.Moved(TopLoc_Location(at)); };
            const gp_XYZ middle = at.TranslationPart();
            const gp_Mat axes = at.VectorialPart();
            std::array<double, 6> block_size, ring_size, ball_size, cap_size;
            for (int k = 0; k < 3; ++k) {
                const double x = std::abs(axes(k + 1, 1)), y = std::abs(axes(k + 1, 2)),
                             z = std::abs(axes(k + 1, 3)), across = std::hypot(x, y);
                for (const int side : {-1, 1}) {
                    const std::size_t i = side < 0 ? k : k + 3;
                    block_size[i] = middle.Coord(k + 1) + side * (8 * x + 4 * y + 2 * z + 2);
                    ring_size[i] = middle.Coord(k + 1) + side * (9 * across + 3);
                    ball_size[i] = middle.Coord(k + 1) + side * 5;
                    const double towards = side * axes(k + 1, 1);  // the cut side is at x = 3
                    cap_size[i] = middle.Coord(k + 1) +
                                  side * (5 * towards <= 3 ? 5.0
                                                           : 3 * towards + 4 * std::hypot(y, z));
                }
            }
            check(placed(rounded), block_size);
            check(placed(ring), ring_size);
            check(placed(ball), ball_size);
            check(placed(cap), cap_size);
        }
}

TEST_CASE("geometry analysis of many bodies equals each body analysed alone, in order") {
    std::vector<TopoDS_Shape> bodies;
    std::vector<int> ids;
    std::vector<Bnd_Box> boxes;
    for (int i = 0; i < 30; ++i) {
        const double thin = i % 3 == 0 ? 0.01 : 4.0;  // every third body has small faces
        bodies.push_back(i == 7 ? TopoDS_Shape()
                                : BRepPrimAPI_MakeBox(20.0 + i, thin, 5.0).Shape());
        ids.push_back(100 + i);
        boxes.emplace_back();
        if (!bodies[i].IsNull()) BRepBndLib::AddOptimal(bodies[i], boxes[i], false, false);
    }
    const nlohmann::json options{{"min_face_area", 1.0}, {"min_edge_length", 0.1}};
    const auto all = chudware::geom::geometry_analysis(bodies, ids, boxes, options);
    auto alone = nlohmann::json::array();
    std::size_t findings = 0;
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        const auto one =
            chudware::geom::geometry_analysis({bodies[i]}, {ids[i]}, {boxes[i]}, options);
        for (const auto& body : one.at("bodies")) {
            findings += body.at("findings").size();
            alone.push_back(body);
        }
    }
    CHECK(alone.size() == 29);
    CHECK(findings > 0);
    CHECK(all.at("bodies") == alone);
    // A bad option is still refused when many bodies are analysed at once.
    CHECK_THROWS_AS(chudware::geom::geometry_analysis(bodies, ids, boxes, {{"gap_tol", "wide"}}),
                    std::invalid_argument);
}

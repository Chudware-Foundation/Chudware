// A5 milestone verification: the HOLE feature compiler (core/doc/document.cpp) —
// which drills simple / counterbore / countersink hole(s) into a referenced solid at
// position(s) on a FACE-SELECTOR-resolved planar face by building a cylinder/cbore/
// csink tool per position (geom/hole.cpp: make_hole_tool), unioning them, and cutting
// the union from the body. The SolidWorks Hole Wizard multi-position behaviour in the
// simplified id-ref model (no thread tables / cosmetic threads / grid / sketch
// positions), ported from engine/doc/features/hole.py.
//
// It follows the EXACT round-trip discipline of test_mirror.cpp / test_pattern.cpp:
// compile a document, parse the resulting AICM with the HOST loader
// (host/src/render/aicm_loader = the contract oracle), and assert TIGHT, ANALYTIC
// invariants on the parsed body (planar / cylindrical / conical face counts, bbox
// extents, mesh VOLUME from the tessellation) plus the CompileResult bookkeeping. The
// bore wall / csink cone are CURVED, so mesh_volume is APPROXIMATE (tessellated
// polygon) — we use a LOOSE epsilon (0.03) on volume and lean on the EXACT face-count
// + bbox invariants as the primary proof. The assertions ARE the product — they are
// NOT weakened to pass.
//
// The target face comes from a +Z FACE SELECTOR harvested off a reference box's
// topology (describe_faces + make_selector), proving the selector -> kernel-face ->
// drill-plane path drives a real bore. The orientation WATCH-POINT: a wrong outward-
// normal would point the drill OUT of the solid, the cut would remove nothing, and the
// material-removed guard would throw — every case below verifies material was removed.
#include <doctest/doctest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include <BRepAdaptor_Surface.hxx>
#include <BRepGProp.hxx>
#include <GProp_GProps.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <gp_Cone.hxx>

#include "doc/document.h"
#include "doc/selectors.h"
#include "geom/booleans.h"
#include "geom/features.h"
#include "geom/hole.h"
#include "aicm_loader.h"  // host loader (host/src/render on the include path)

using json = nlohmann::json;
using chudware::doc::CompileResult;
using chudware::doc::compile_document;

namespace {

constexpr double PI = 3.14159265358979323846;

// ---- sketch DSL (copied from test_mirror.cpp) ------------------------------
json line(const char* id, double x1, double y1, double x2, double y2) {
    return json{{"id", id}, {"type", "line"}, {"construction", false},
                {"p1", json::array({x1, y1})}, {"p2", json::array({x2, y2})}};
}
json rel(const char* id, const char* type, std::vector<const char*> refs) {
    json r = json::array();
    for (auto s : refs) r.push_back(s);
    return json{{"id", id}, {"type", type}, {"refs", r}};
}
json dim(const char* id, const char* type, std::vector<const char*> refs,
         double value, const json& expr = json(nullptr)) {
    json r = json::array();
    for (auto s : refs) r.push_back(s);
    json val = json{{"value", value}, {"expr", expr}};
    return json{{"id", id}, {"type", type}, {"refs", r}, {"value", val}, {"driven", false}};
}

// Build a fully-constrained rectangle (min corner at x0,y0; width w, height h).
struct RectSketch {
    json entities;
    json constraints;
};
RectSketch rect_entities(double x0, double y0, double w, double h,
                         const json& w_expr = json(nullptr),
                         const json& h_expr = json(nullptr)) {
    RectSketch s;
    s.entities = json::array({
        line("e1", x0, y0, x0 + w, y0),
        line("e2", x0 + w, y0, x0 + w, y0 + h),
        line("e3", x0 + w, y0 + h, x0, y0 + h),
        line("e4", x0, y0 + h, x0, y0),
    });
    s.constraints = json::array({
        rel("c1", "coincident", {"e1.p2", "e2.p1"}),
        rel("c2", "coincident", {"e2.p2", "e3.p1"}),
        rel("c3", "coincident", {"e3.p2", "e4.p1"}),
        rel("c4", "coincident", {"e4.p2", "e1.p1"}),
        rel("c5", "horizontal", {"e1"}),
        rel("c6", "horizontal", {"e3"}),
        rel("c7", "vertical", {"e2"}),
        rel("c8", "vertical", {"e4"}),
        rel("c9", "fix", {"e1.p1"}),
        dim("c10", "distance", {"e1.p1", "e1.p2"}, w, w_expr),
        dim("c11", "distance", {"e2.p1", "e2.p2"}, h, h_expr),
    });
    return s;
}

json sketch_feature(const char* id, const char* plane, const RectSketch& rs) {
    return json{{"id", id}, {"type", "sketch"}, {"plane", plane},
                {"entities", rs.entities}, {"constraints", rs.constraints}};
}

// ---- AICM inspection helpers (identical contract to test_mirror.cpp) --------
void check_common(const render::BodyMesh& b) {
    CHECK(b.pos.size() == 3ull * b.n_verts);
    CHECK(b.nrm.size() == 3ull * b.n_verts);
    CHECK(b.idx.size() == 3ull * b.n_tris);
    for (uint32_t i : b.idx) CHECK(i < b.n_verts);
    uint32_t running = 0;
    for (const render::FaceRange& f : b.faces) {
        CHECK(f.first_tri == running);
        running += f.tri_count;
    }
    CHECK(running == b.n_tris);
}

void bbox(const render::BodyMesh& b, double lo[3], double hi[3]) {
    for (int k = 0; k < 3; ++k) {
        lo[k] = std::numeric_limits<double>::max();
        hi[k] = -std::numeric_limits<double>::max();
    }
    for (uint32_t v = 0; v < b.n_verts; ++v) {
        for (int k = 0; k < 3; ++k) {
            double c = b.pos[3ull * v + k];
            if (c < lo[k]) lo[k] = c;
            if (c > hi[k]) hi[k] = c;
        }
    }
}

int count_surf(const render::BodyMesh& b, uint8_t surf_type) {
    int n = 0;
    for (const render::FaceRange& f : b.faces)
        if (f.surf_type == surf_type) ++n;
    return n;
}

// Mesh volume by the signed-tetrahedra (divergence) formula (copied from
// test_mirror.cpp): V = (1/6) * |sum over triangles of v0 . (v1 x v2)|. EXACT for
// planar-faceted solids; APPROXIMATE for curved (cylinder/cone) faces — the tessellated
// polygon slightly UNDER-estimates a convex curved wall, hence a loose epsilon on the
// drilled-volume checks. fabs() guards an overall orientation flip.
double mesh_volume(const render::BodyMesh& b) {
    double six_v = 0.0;
    for (uint32_t t = 0; t < b.n_tris; ++t) {
        const uint32_t i0 = b.idx[3ull * t + 0];
        const uint32_t i1 = b.idx[3ull * t + 1];
        const uint32_t i2 = b.idx[3ull * t + 2];
        const double v0[3] = {b.pos[3ull * i0 + 0], b.pos[3ull * i0 + 1], b.pos[3ull * i0 + 2]};
        const double v1[3] = {b.pos[3ull * i1 + 0], b.pos[3ull * i1 + 1], b.pos[3ull * i1 + 2]};
        const double v2[3] = {b.pos[3ull * i2 + 0], b.pos[3ull * i2 + 1], b.pos[3ull * i2 + 2]};
        const double cx = v1[1] * v2[2] - v1[2] * v2[1];
        const double cy = v1[2] * v2[0] - v1[0] * v2[2];
        const double cz = v1[0] * v2[1] - v1[1] * v2[0];
        six_v += v0[0] * cx + v0[1] * cy + v0[2] * cz;
    }
    return std::fabs(six_v) / 6.0;
}

render::DocMesh parse(const CompileResult& r) {
    render::DocMesh doc;
    std::string err;
    bool ok = render::parseAicm(r.aicm.data(), r.aicm.size(), doc, err);
    REQUIRE_MESSAGE(ok, "host loader rejected AICM: " << err);
    return doc;
}

// Harvest the +Z face selector off a reference box [0,W]x[0,H]x[0,D]: describe_faces
// enumerates a box's 6 faces once each, so we pick the planar face whose centroid.z
// sits at D (the +Z face) with an axis essentially +/-Z, and make_selector it. The
// returned selector resolves the SAME +Z (top) face on a rebuilt box of the same size.
// NOTE: the +Z face centroid is (W/2, H/2, D), so a face-local position (u,v)=(0,0)
// drills the BODY CENTRE (the bore passes through the block's central axis).
json plus_z_face_selector(double W, double H, double D) {
    TopoDS_Shape box = geom::make_box(W, H, D);
    std::vector<chudware::doc::TopoInfo> infos = chudware::doc::describe_faces(box);
    for (const chudware::doc::TopoInfo& info : infos) {
        if (!info.axis.has_value()) continue;
        if (std::abs(info.axis->z()) < 0.999) continue;     // not a +/-Z-normal face
        if (std::abs(info.centroid.z() - D) > 1e-6) continue; // not the +Z (z=D) face
        return chudware::doc::make_selector(info);
    }
    return json(nullptr);  // not found (the test REQUIREs a real selector)
}

}  // namespace

// (a) SIMPLE THROUGH HOLE. Body box 40x40x20 (sketch rect 0,0,40,40 on top -> extrude
//     20), then hole{body:x1, face:<+Z selector>, style:simple, diameter:10}. One
//     central through-bore. Material removed = pi*r^2*h = pi*25*20 = 30429 mm^3, so the
//     drilled volume = 32000 - 30429 = 1571... wait: remaining = 32000 - PI*25*20.
TEST_CASE("hole simple through: one central bore, cyl wall present, material removed") {
    json face_sel = plus_z_face_selector(40.0, 40.0, 20.0);
    REQUIRE(face_sel.is_object());

    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, 40, 40)),
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", 20.0}},
        json{{"id", "h"}, {"type", "hole"}, {"body", "x1"}, {"face", face_sel},
             {"style", "simple"}, {"diameter", 10.0}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    CHECK(r.statuses.size() == 3);
    for (const auto& s : r.statuses) CHECK(s.ok);

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);

    double lo[3], hi[3];
    bbox(b, lo, hi);
    const double vol = mesh_volume(b);
    const double expected = 40.0 * 40.0 * 20.0 - PI * 25.0 * 20.0;  // ~30429
    MESSAGE("hole simple through: body_count=" << r.body_count
            << " faces=" << b.faces.size() << " planar=" << count_surf(b, 0)
            << " cyl=" << count_surf(b, 1) << " cone=" << count_surf(b, 2)
            << " bbox=" << (hi[0]-lo[0]) << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2])
            << " volume=" << vol << " (expected ~" << expected << ")");

    CHECK(count_surf(b, 1) >= 1);   // the cylindrical bore wall
    CHECK(count_surf(b, 0) >= 6);   // the box's planar faces (2 with a hole) survive
    CHECK(count_surf(b, 2) == 0);   // no cone for a simple hole
    CHECK((hi[0] - lo[0]) == doctest::Approx(40.0).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(40.0).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(20.0).epsilon(1e-4));
    CHECK(vol < 32000.0);  // material was removed
    CHECK(vol == doctest::Approx(expected).epsilon(0.03));
}

// (b) CBORE THROUGH. Body box 40x40x30 (extrude 30), then hole{face:<+Z>, style:cbore,
//     diameter:8, cbore_d:16, cbore_depth:6}. Removed = cbore pocket pi*8^2*6 +
//     remaining bore pi*4^2*(30-6) = pi*64*6 + pi*16*24. Remaining vol = 48000 - that.
TEST_CASE("hole cbore through: counterbore + bore walls, material removed") {
    json face_sel = plus_z_face_selector(40.0, 40.0, 30.0);
    REQUIRE(face_sel.is_object());

    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, 40, 40)),
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", 30.0}},
        json{{"id", "h"}, {"type", "hole"}, {"body", "x1"}, {"face", face_sel},
             {"style", "cbore"}, {"diameter", 8.0},
             {"cbore_d", 16.0}, {"cbore_depth", 6.0}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    CHECK(r.statuses.size() == 3);
    for (const auto& s : r.statuses) CHECK(s.ok);

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);

    double lo[3], hi[3];
    bbox(b, lo, hi);
    const double vol = mesh_volume(b);
    const double removed = PI * 64.0 * 6.0 + PI * 16.0 * 24.0;  // ~2413
    const double expected = 48000.0 - removed;                  // ~45587
    MESSAGE("hole cbore through: body_count=" << r.body_count
            << " faces=" << b.faces.size() << " planar=" << count_surf(b, 0)
            << " cyl=" << count_surf(b, 1) << " cone=" << count_surf(b, 2)
            << " bbox=" << (hi[0]-lo[0]) << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2])
            << " volume=" << vol << " (expected ~" << expected << ")");

    CHECK(count_surf(b, 1) >= 2);   // cbore wall + bore wall
    CHECK((hi[0] - lo[0]) == doctest::Approx(40.0).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(40.0).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(30.0).epsilon(1e-4));
    CHECK(vol < 48000.0);  // material was removed
    CHECK(vol == doctest::Approx(expected).epsilon(0.03));
}

// (c) CSINK THROUGH. Body box 40x40x20, then hole{face:<+Z>, style:csink, diameter:8,
//     csink_d:16, csink_angle:90}. The csink cone (surf_type 2) + the bore cylinder
//     (surf_type 1) + material-removed are the load-bearing proofs; the cone∪cylinder
//     analytic volume is messy so we do NOT assert an exact drilled volume.
TEST_CASE("hole csink through: conical countersink + bore, material removed") {
    json face_sel = plus_z_face_selector(40.0, 40.0, 20.0);
    REQUIRE(face_sel.is_object());

    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, 40, 40)),
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", 20.0}},
        json{{"id", "h"}, {"type", "hole"}, {"body", "x1"}, {"face", face_sel},
             {"style", "csink"}, {"diameter", 8.0},
             {"csink_d", 16.0}, {"csink_angle", 90.0}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    CHECK(r.statuses.size() == 3);
    for (const auto& s : r.statuses) CHECK(s.ok);

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);

    double lo[3], hi[3];
    bbox(b, lo, hi);
    const double vol = mesh_volume(b);
    MESSAGE("hole csink through: body_count=" << r.body_count
            << " faces=" << b.faces.size() << " planar=" << count_surf(b, 0)
            << " cyl=" << count_surf(b, 1) << " cone=" << count_surf(b, 2)
            << " bbox=" << (hi[0]-lo[0]) << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2])
            << " volume=" << vol << " (< 32000 expected)");

    CHECK(count_surf(b, 2) >= 1);   // the conical countersink face
    CHECK(count_surf(b, 1) >= 1);   // the cylindrical bore wall
    CHECK((hi[0] - lo[0]) == doctest::Approx(40.0).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(40.0).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(20.0).epsilon(1e-4));
    CHECK(vol < 32000.0);  // material was removed
}

// (d) MULTI-POSITION SIMPLE. Body box 40x40x20, then hole{face:<+Z>, style:simple,
//     diameter:10, positions:[[-10,-10],[10,-10],[-10,10],[10,10]]}. Four disjoint
//     through-bores (centres 20 apart in the face frame, comfortably inside the 40x40
//     face). Removed = 4*pi*25*20; remaining = 32000 - that.
TEST_CASE("hole multi-position simple: four disjoint bores, material removed") {
    json face_sel = plus_z_face_selector(40.0, 40.0, 20.0);
    REQUIRE(face_sel.is_object());

    json doc;
    doc["features"] = json::array({
        sketch_feature("s1", "top", rect_entities(0, 0, 40, 40)),
        json{{"id", "x1"}, {"type", "extrude"}, {"profile", "s1"}, {"depth", 20.0}},
        json{{"id", "h"}, {"type", "hole"}, {"body", "x1"}, {"face", face_sel},
             {"style", "simple"}, {"diameter", 10.0},
             {"positions", json::array({
                 json::array({-10.0, -10.0}), json::array({10.0, -10.0}),
                 json::array({-10.0, 10.0}),  json::array({10.0, 10.0})})}},
    });

    CompileResult r = compile_document(doc, json::object());
    REQUIRE(r.ok);
    REQUIRE(r.body_count == 1);
    CHECK(r.statuses.size() == 3);
    for (const auto& s : r.statuses) CHECK(s.ok);

    render::DocMesh dm = parse(r);
    REQUIRE(dm.bodies.size() == 1);
    const render::BodyMesh& b = dm.bodies[0];
    check_common(b);

    double lo[3], hi[3];
    bbox(b, lo, hi);
    const double vol = mesh_volume(b);
    const double expected = 32000.0 - 4.0 * PI * 25.0 * 20.0;  // ~25717
    MESSAGE("hole multi-position: body_count=" << r.body_count
            << " faces=" << b.faces.size() << " planar=" << count_surf(b, 0)
            << " cyl=" << count_surf(b, 1) << " cone=" << count_surf(b, 2)
            << " bbox=" << (hi[0]-lo[0]) << "x" << (hi[1]-lo[1]) << "x" << (hi[2]-lo[2])
            << " volume=" << vol << " (expected ~" << expected << ")");

    CHECK(count_surf(b, 1) >= 4);   // 4 disjoint bore walls
    CHECK((hi[0] - lo[0]) == doctest::Approx(40.0).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(40.0).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(20.0).epsilon(1e-4));
    CHECK(vol < 32000.0);  // material was removed
    CHECK(vol == doctest::Approx(expected).epsilon(0.03));
}

TEST_CASE("make_hole_tool rejects non-positive shaft dims") {
    geom::HoleDims dims;
    dims.diameter = 0.0;
    dims.depth = 10.0;
    TopoDS_Shape tool = geom::make_hole_tool(Eigen::Vector3d::Zero(), Eigen::Vector3d::UnitZ(),
                                             geom::HoleStyle::Simple, dims);
    CHECK(tool.IsNull());

    dims.diameter = 8.0;
    dims.depth = 0.0;
    tool = geom::make_hole_tool(Eigen::Vector3d::Zero(), Eigen::Vector3d::UnitZ(),
                                geom::HoleStyle::Simple, dims);
    CHECK(tool.IsNull());
}

TEST_CASE("make_hole_tool drill point opens along its own axis") {
    // A drill point built from the shaft end had a negative semi-angle; a boolean against an
    // imported copy of the same cone (positive semi-angle, the STEP/Parasolid form) crashed in
    // OCCT's face-face intersection. The tip cone must open toward the mouth.
    geom::HoleDims dims;
    dims.diameter = 12.0;
    dims.depth = 20.0;
    dims.tip_angle_deg = 118.0;
    const TopoDS_Shape tool = geom::make_hole_tool(Eigen::Vector3d(0, 0, 100),
                                                   -Eigen::Vector3d::UnitZ(),
                                                   geom::HoleStyle::Simple, dims);
    REQUIRE_FALSE(tool.IsNull());
    int cones = 0;
    for (TopExp_Explorer ex(tool, TopAbs_FACE); ex.More(); ex.Next()) {
        BRepAdaptor_Surface s(TopoDS::Face(ex.Current()));
        if (s.GetType() != GeomAbs_Cone) continue;
        ++cones;
        const gp_Cone c = s.Cone();
        CHECK(c.SemiAngle() > 0.0);
        CHECK(c.SemiAngle() == doctest::Approx(59.0 * PI / 180.0).epsilon(1e-9));
        CHECK(c.Axis().Direction().Z() == doctest::Approx(1.0));  // apex below, opening up
        const double tip_h = 6.0 / std::tan(59.0 * PI / 180.0);
        CHECK(c.Apex().Z() == doctest::Approx(80.0 - tip_h).epsilon(1e-9));
    }
    CHECK(cones == 1);
}

TEST_CASE("make_hole_tools places the same tool at every hole") {
    geom::HoleDims dims;
    dims.diameter = 5.0;
    dims.depth = 12.0;
    dims.cbore_d = 9.0;
    dims.cbore_depth = 3.0;
    dims.csink_d = 10.0;
    dims.csink_lift = 0.05;
    const std::vector<Eigen::Vector3d> at{{0.1, 0.2, 10.05}, {31.7, -4.3, 10.05}, {-20.0, 55.5, 8.0}};
    const auto volume = [](const TopoDS_Shape& s) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(s, props);
        return props;
    };
    for (const geom::HoleStyle style :
         {geom::HoleStyle::Simple, geom::HoleStyle::Cbore, geom::HoleStyle::Csink}) {
        for (const double tip : {0.0, 118.0}) {
            dims.tip_angle_deg = tip;
            const Eigen::Vector3d drill(0.0, 0.6, -0.8);
            const std::vector<TopoDS_Shape> tools = geom::make_hole_tools(at, drill, style, dims);
            REQUIRE(tools.size() == at.size());
            for (std::size_t i = 0; i < at.size(); ++i) {
                const TopoDS_Shape alone = geom::make_hole_tool(at[i], drill, style, dims);
                const GProp_GProps a = volume(tools[i]), b = volume(alone);
                CHECK(a.Mass() == doctest::Approx(b.Mass()).epsilon(1e-12));
                CHECK(a.CentreOfMass().Distance(b.CentreOfMass()) < 1e-9);
            }
        }
    }
    dims.diameter = 0.0;
    CHECK(geom::make_hole_tools(at, -Eigen::Vector3d::UnitZ(), geom::HoleStyle::Csink, dims).empty());
}

TEST_CASE("combine_tools collects tools that lie apart and fuses the others") {
    geom::HoleDims dims;
    dims.diameter = 6.0;
    dims.depth = 10.0;
    const auto tools = [&](double pitch) {
        return geom::make_hole_tools({{0, 0, 0}, {pitch, 0, 0}, {2 * pitch, 0, 0}},
                                     -Eigen::Vector3d::UnitZ(), geom::HoleStyle::Simple, dims);
    };
    const auto solids = [](const TopoDS_Shape& s) {
        std::vector<TopoDS_Shape> found;
        for (TopExp_Explorer ex(s, TopAbs_SOLID); ex.More(); ex.Next()) found.push_back(ex.Current());
        return found;
    };
    const std::vector<TopoDS_Shape> apart = tools(6.5);
    const std::vector<TopoDS_Shape> kept = solids(geom::combine_tools(apart));
    REQUIRE(kept.size() == 3);
    for (std::size_t i = 0; i < 3; ++i) CHECK(kept[i].IsSame(apart[i]));

    CHECK(solids(geom::combine_tools(tools(4.0))).size() == 1);       // overlapping
    CHECK(solids(geom::combine_tools({apart[0], apart[0]})).size() == 1);  // the same place twice
    // A compound among the tools is looked into.
    CHECK(solids(geom::combine_tools({geom::combine_tools({apart[0], apart[1]}), apart[2]})).size() == 3);
    CHECK(geom::combine_tools({}).IsNull());
}

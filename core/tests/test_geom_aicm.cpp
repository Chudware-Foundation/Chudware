// Wave 2 verification: OCCT shape -> geom::tessellate_body -> aicm::write_aicm ->
// render::parseAicm round-trip through the loader the GUI ships
// (host/src/render/aicm_loader): if it accepts our bytes and the geometry invariants
// hold, the C++ emitter is byte-compatible with the format the host consumes.
//
// Invariants are OCCT-version-INDEPENDENT (counts/ranges/coverage/bbox), NOT a byte
// compare against the hand-authored contracts/fixtures/box.aicm.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <BRepAdaptor_CompCurve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepGProp.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRepOffsetAPI_MakePipe.hxx>
#include <BRepOffsetAPI_MakePipeShell.hxx>
#include <BRepOffsetAPI_ThruSections.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakePrism.hxx>
#include <BRepTools.hxx>
#include <BRepTools_WireExplorer.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <GProp_GProps.hxx>
#include <GeomAPI_Interpolate.hxx>
#include <GeomAPI_PointsToBSpline.hxx>
#include <Geom_BSplineCurve.hxx>
#include <IMeshTools_Parameters.hxx>
#include <Poly_PolygonOnTriangulation.hxx>
#include <Poly_Triangulation.hxx>
#include <Poly_TriangulationParameters.hxx>
#include <TColgp_Array1OfPnt.hxx>
#include <TColgp_HArray1OfPnt.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_ListIteratorOfListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <gp_Ax2.hxx>
#include <gp_Circ.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>

#include "geom/aicm.h"
#include "geom/delabella.h"
#include "geom/features.h"
#include "geom/sweep_triangulate.h"
#include "geom/curves.h"
#include "geom/tessellate.h"
#include "util/thread_pool.h"
#include "aicm_loader.h"  // host loader (host/src/render on the include path)

namespace {

// Tessellate `shape` -> AICM bytes -> parse with the HOST loader. Asserts the host
// accepts it and yields exactly one body; returns the parsed DocMesh + raw bytes.
struct Loaded {
    render::DocMesh doc;
    std::vector<uint8_t> bytes;
};

Loaded roundtrip(const TopoDS_Shape& shape, const std::string& name,
                 const float color[3]) {
    aicm::AicmBody body = geom::tessellate_body(shape, 1, name, color);
    std::vector<aicm::AicmBody> bodies{body};
    std::vector<uint8_t> bytes = aicm::write_aicm(bodies);

    render::DocMesh doc;
    std::string err;
    bool ok = render::parseAicm(bytes.data(), bytes.size(), doc, err);
    REQUIRE_MESSAGE(ok, "host loader rejected AICM: " << err);
    return {std::move(doc), std::move(bytes)};
}

// Structural invariants shared by every body (independent of the source shape).
void check_common(const render::BodyMesh& b) {
    // Geometry array sizes are self-consistent.
    CHECK(b.pos.size() == 3ull * b.n_verts);
    CHECK(b.nrm.size() == 3ull * b.n_verts);
    CHECK(b.idx.size() == 3ull * b.n_tris);

    // Every triangle index is in range.
    for (uint32_t i : b.idx) CHECK(i < b.n_verts);

    // Face ranges are contiguous, in order, and cover exactly all triangles.
    uint32_t running = 0;
    for (const render::FaceRange& f : b.faces) {
        CHECK(f.first_tri == running);
        running += f.tri_count;
    }
    CHECK(running == b.n_tris);

    // Every edge polyline stays within the edge_pts array.
    const uint32_t total_pts = static_cast<uint32_t>(b.edge_pts.size() / 3);
    for (const render::EdgeSegment& e : b.edges) {
        CHECK(e.first_pt + e.pt_count <= total_pts);
    }
}

// Axis-aligned bbox of the triangle vertices, expected to equal the requested dims.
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

}  // namespace

TEST_CASE("single-worker and part-parallel meshing preserve display geometry") {
    auto& pool = chudware::pool::shared();
    struct Restore {
        int workers;
        ~Restore() { chudware::pool::shared().set_max_workers(workers); }
    } restore{pool.max_workers()};
    const auto mesh = [](bool curved) {
        const float color[3] = {0.6f, 0.7f, 0.8f};
        const TopoDS_Shape shape = curved ? BRepPrimAPI_MakeCylinder(5, 10).Shape()
                                          : geom::make_box(20, 10, 6);
        return aicm::write_aicm({geom::tessellate_body(shape, 1, "Part", color)});
    };
    pool.set_max_workers(1);
    const auto flat = mesh(false), curved = mesh(true);
    REQUIRE_FALSE(flat.empty());
    REQUIRE_FALSE(curved.empty());
    pool.set_max_workers(2);
    CHECK(mesh(false) == flat);
    CHECK(mesh(true) == curved);
    std::vector<std::vector<uint8_t>> batch(8);
    pool.parallel_for(8, [&](int i) { batch[i] = mesh(i % 2 != 0); });
    for (int i = 0; i < 8; ++i) CHECK(batch[i] == (i % 2 ? curved : flat));
}

TEST_CASE("box tessellation round-trips through the host AICM loader") {
    const double DX = 20.0, DY = 10.0, DZ = 6.0;
    const float color[3] = {0.71f, 0.76f, 0.82f};
    Loaded ld = roundtrip(geom::make_box(DX, DY, DZ), "Body1", color);

    CHECK(ld.doc.version == 1);
    REQUIRE(ld.doc.bodies.size() == 1);
    const render::BodyMesh& b = ld.doc.bodies[0];

    // Header / identity round-trip.
    CHECK(b.body_id == 1);
    CHECK(b.name == "Body1");
    CHECK(b.color[0] == doctest::Approx(0.71f));
    CHECK(b.color[1] == doctest::Approx(0.76f));
    CHECK(b.color[2] == doctest::Approx(0.82f));

    check_common(b);

    // Report the exact OCCT 7.9.3 tessellation stats for this box.
    uint32_t total_edge_pts = static_cast<uint32_t>(b.edge_pts.size() / 3);
    MESSAGE("box stats: n_verts=" << b.n_verts << " n_tris=" << b.n_tris
            << " faces=" << b.faces.size() << " edges=" << b.edges.size()
            << " brep_verts=" << b.brep_verts.size()
            << " total_edge_pts=" << total_edge_pts);

    // A box: 6 planar faces, 12 edges, 8 B-rep vertices, >= 12 tris.
    CHECK(b.faces.size() == 6);
    for (const render::FaceRange& f : b.faces) CHECK(f.surf_type == 0);  // plane
    CHECK(b.edges.size() == 12);
    for (const render::EdgeSegment& e : b.edges) CHECK(e.pt_count >= 2);
    CHECK(b.brep_verts.size() == 8);
    CHECK(b.n_tris >= 12);

    // Watertight bbox equals the requested dims (min corner at origin).
    double lo[3], hi[3];
    bbox(b, lo, hi);
    CHECK(lo[0] == doctest::Approx(0.0).epsilon(1e-4));
    CHECK(lo[1] == doctest::Approx(0.0).epsilon(1e-4));
    CHECK(lo[2] == doctest::Approx(0.0).epsilon(1e-4));
    CHECK((hi[0] - lo[0]) == doctest::Approx(DX).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(DY).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(DZ).epsilon(1e-4));

    // Every per-vertex normal is unit length.
    for (uint32_t v = 0; v < b.n_verts; ++v) {
        double nx = b.nrm[3ull * v + 0];
        double ny = b.nrm[3ull * v + 1];
        double nz = b.nrm[3ull * v + 2];
        CHECK(std::sqrt(nx * nx + ny * ny + nz * nz) == doctest::Approx(1.0).epsilon(1e-3));
    }
}

TEST_CASE("extruded rectangle round-trips through the host AICM loader") {
    const double W = 12.0, H = 8.0, D = 5.0;
    const float color[3] = {0.4f, 0.5f, 0.6f};
    Loaded ld = roundtrip(geom::extrude_rect(W, H, D), "Extrude1", color);

    REQUIRE(ld.doc.bodies.size() == 1);
    const render::BodyMesh& b = ld.doc.bodies[0];

    CHECK(b.name == "Extrude1");
    check_common(b);

    // A prism of a rectangle is a box: 6 faces, 12 edges, 8 vertices.
    CHECK(b.faces.size() == 6);
    for (const render::FaceRange& f : b.faces) CHECK(f.surf_type == 0);  // plane
    CHECK(b.edges.size() == 12);
    CHECK(b.brep_verts.size() == 8);
    CHECK(b.n_tris >= 12);

    double lo[3], hi[3];
    bbox(b, lo, hi);
    CHECK((hi[0] - lo[0]) == doctest::Approx(W).epsilon(1e-4));
    CHECK((hi[1] - lo[1]) == doctest::Approx(H).epsilon(1e-4));
    CHECK((hi[2] - lo[2]) == doctest::Approx(D).epsilon(1e-4));
}

TEST_CASE("a rigid placement detaches coordinates and leaves the shared component intact") {
    aicm::AicmBody original;
    original.pos = {1, 2, 3, 4, 1, 0, 0, 5, 1};
    original.idx = {0, 1, 2};
    original.nrm = {.36f, .48f, .8f, .48f, .36f, .8f, .8f, .48f, .36f};
    original.edge_pts = {1, 2, 3, 4, 1, 0};
    original.verts = {{1, {1, 2, 3}}};
    const auto local_bytes = aicm::write_aicm({original});
    gp_Trsf t;
    t.SetValues(0, -1, 0, 4, 1, 0, 0, 5, 0, 0, 1, 6);
    auto placed = original;
    geom::transform_body_rigid(placed, t);
    auto expected = original;
    expected.pos = {2, 6, 9, 3, 9, 6, -1, 5, 7};
    expected.nrm = {-.48f, .36f, .8f, -.36f, .48f, .8f, -.48f, .8f, .36f};
    expected.edge_pts = {2, 6, 9, 3, 9, 6};
    expected.verts = {{1, {2, 6, 9}}};
    CHECK(placed.idx.data() == original.idx.data());
    CHECK(aicm::write_aicm({placed}) == aicm::write_aicm({expected}));
    CHECK(aicm::write_aicm({original}) == local_bytes);
}

TEST_CASE("write_aicm is deterministic (byte-identical on repeat)") {
    const float color[3] = {0.71f, 0.76f, 0.82f};
    aicm::AicmBody body =
        geom::tessellate_body(geom::make_box(20.0, 10.0, 6.0), 1, "Body1", color);
    std::vector<aicm::AicmBody> bodies{body};

    std::vector<uint8_t> a = aicm::write_aicm(bodies);
    std::vector<uint8_t> c = aicm::write_aicm(bodies);
    CHECK(a == c);
    CHECK(!a.empty());
}

namespace {

struct MeshCounts {
    long faces = 0, unmeshed = 0, nodes = 0, tris = 0;
    double area = 0.0;
};

MeshCounts mesh_counts(const TopoDS_Shape& shape) {
    MeshCounts c;
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next()) {
        ++c.faces;
        TopLoc_Location loc;
        const Handle(Poly_Triangulation) tri =
            BRep_Tool::Triangulation(TopoDS::Face(ex.Current()), loc);
        if (tri.IsNull()) { ++c.unmeshed; continue; }
        c.nodes += tri->NbNodes();
        c.tris += tri->NbTriangles();
        for (int i = 1; i <= tri->NbTriangles(); ++i) {
            int n1, n2, n3;
            tri->Triangle(i).Get(n1, n2, n3);
            c.area += 0.5 * gp_Vec(tri->Node(n1), tri->Node(n2))
                               .Crossed(gp_Vec(tri->Node(n1), tri->Node(n3))).Magnitude();
        }
    }
    return c;
}

// Largest distance between the nodes two faces hold for one shared edge; `broken`
// counts the edges whose faces disagree on the node count or hold no polygon at all.
double shared_edge_gap(const TopoDS_Shape& shape, int& broken) {
    TopTools_IndexedDataMapOfShapeListOfShape edge_faces;
    TopExp::MapShapesAndAncestors(shape, TopAbs_EDGE, TopAbs_FACE, edge_faces);
    double gap = 0.0;
    broken = 0;
    for (int i = 1; i <= edge_faces.Extent(); ++i) {
        const TopoDS_Edge edge = TopoDS::Edge(edge_faces.FindKey(i));
        if (BRep_Tool::Degenerated(edge)) continue;
        std::vector<std::vector<gp_Pnt>> sides;
        for (TopTools_ListIteratorOfListOfShape it(edge_faces.FindFromIndex(i)); it.More(); it.Next()) {
            TopLoc_Location loc;
            const Handle(Poly_Triangulation) tri =
                BRep_Tool::Triangulation(TopoDS::Face(it.Value()), loc);
            const Handle(Poly_PolygonOnTriangulation) poly =
                tri.IsNull() ? Handle(Poly_PolygonOnTriangulation)()
                             : BRep_Tool::PolygonOnTriangulation(edge, tri, loc);
            if (poly.IsNull()) { ++broken; continue; }
            std::vector<gp_Pnt> pts;
            for (int k = 1; k <= poly->NbNodes(); ++k)
                pts.push_back(tri->Node(poly->Node(k)).Transformed(loc.Transformation()));
            sides.push_back(std::move(pts));
        }
        for (std::size_t s = 1; s < sides.size(); ++s) {
            if (sides[s].size() != sides[0].size()) { ++broken; continue; }
            for (std::size_t k = 0; k < sides[s].size(); ++k)
                gap = std::max(gap, sides[s][k].Distance(sides[0][k]));
        }
    }
    return gap;
}

// `count` through holes of diameter `dia` on a pitch circle, as one cutting tool.
TopoDS_Shape hole_ring(double pcd, int count, double dia) {
    BRep_Builder builder;
    TopoDS_Compound tools;
    builder.MakeCompound(tools);
    const double pi = std::acos(-1.0);
    for (int k = 0; k < count; ++k) {
        const double a = 2.0 * pi * k / count;
        const gp_Pnt at(100.0 + 0.5 * pcd * std::cos(a), 100.0 + 0.5 * pcd * std::sin(a), -5.0);
        builder.Add(tools, BRepPrimAPI_MakeCylinder(gp_Ax2(at, gp::DZ()), 0.5 * dia, 30.0).Shape());
    }
    return tools;
}

// A pocket whose sides touch eight of the holes around it.
TopoDS_Shape plate_with_touching_pocket() {
    BRep_Builder builder;
    TopoDS_Compound tools;
    builder.MakeCompound(tools);
    for (int i = 0; i < 12; ++i)
        for (int k = 0; k < 12; ++k)
            builder.Add(tools, BRepPrimAPI_MakeCylinder(
                gp_Ax2(gp_Pnt(12.0 + 16.0 * i, 12.0 + 16.0 * k, -5.0), gp::DZ()), 4.0, 30.0).Shape());
    const TopoDS_Shape plate = BRepAlgoAPI_Cut(geom::make_box(200.0, 200.0, 20.0), tools).Shape();
    return BRepAlgoAPI_Cut(plate, BRepPrimAPI_MakeBox(gp_Pnt(80.0, 80.0, 10.0), 40.0, 40.0, 20.0).Shape()).Shape();
}

}  // namespace

// A plate face bounded by a few thousand nodes takes the planar fast path. It must be
// indistinguishable from BRepMesh's own result in everything but triangle connectivity:
// same nodes, same triangle count, same area, and edges shared with the hole walls
// carrying the same nodes on both sides.
TEST_CASE("a perforated plate meshes like BRepMesh, and an edit re-meshes only what changed") {
    TopoDS_Shape plate = geom::make_box(200.0, 200.0, 20.0);
    for (int ring = 0; ring < 4; ++ring) {
        plate = BRepAlgoAPI_Cut(plate, hole_ring(40.0 + 30.0 * ring, 10 + 4 * ring, 4.0)).Shape();
        // Mesh after every cut, as each edit of a document does.
        const geom::DisplayDeflections d =
            geom::display_deflections(geom::DisplayQuality::Fine, plate);
        geom::mesh_body(plate, d.lin, d.ang);
    }
    const geom::DisplayDeflections d = geom::display_deflections(geom::DisplayQuality::Fine, plate);

    TopoDS_Shape reference = BRepBuilderAPI_Copy(plate, Standard_True, Standard_False).Shape();
    IMeshTools_Parameters params;
    params.Deflection = d.lin;
    params.Angle = d.ang;
    BRepMesh_IncrementalMesh mesher(reference, params);

    const MeshCounts got = mesh_counts(plate), want = mesh_counts(reference);
    CHECK(got.faces == 6 + 64);
    CHECK(got.unmeshed == 0);
    CHECK(got.nodes == want.nodes);
    CHECK(got.tris == want.tris);
    CHECK(got.area == doctest::Approx(want.area).epsilon(1e-9));
    int broken = 0;
    CHECK(shared_edge_gap(plate, broken) < 1e-9);
    CHECK(broken == 0);

    // The top and bottom faces did take the fast path: only it stores normals.
    int with_normals = 0;
    std::vector<Handle(Poly_Triangulation)> before;
    for (TopExp_Explorer ex(plate, TopAbs_FACE); ex.More(); ex.Next()) {
        TopLoc_Location loc;
        before.push_back(BRep_Tool::Triangulation(TopoDS::Face(ex.Current()), loc));
        if (before.back()->HasNormals()) ++with_normals;
    }
    CHECK(with_normals == 2);

    // Meshing the same body again keeps every triangulation.
    geom::mesh_body(plate, d.lin, d.ang);
    std::size_t at = 0;
    for (TopExp_Explorer ex(plate, TopAbs_FACE); ex.More(); ex.Next(), ++at) {
        TopLoc_Location loc;
        CHECK(BRep_Tool::Triangulation(TopoDS::Face(ex.Current()), loc) == before[at]);
    }

    // One more ring: the hole walls of the earlier rings keep theirs.
    TopoDS_Shape edited = BRepAlgoAPI_Cut(plate, hole_ring(160.0, 26, 4.0)).Shape();
    const geom::DisplayDeflections de =
        geom::display_deflections(geom::DisplayQuality::Fine, edited);
    geom::mesh_body(edited, de.lin, de.ang);
    int kept = 0;
    for (TopExp_Explorer ex(edited, TopAbs_FACE); ex.More(); ex.Next()) {
        TopLoc_Location loc;
        const Handle(Poly_Triangulation) tri =
            BRep_Tool::Triangulation(TopoDS::Face(ex.Current()), loc);
        REQUIRE(!tri.IsNull());
        for (const Handle(Poly_Triangulation)& old : before)
            if (old == tri) { ++kept; break; }
    }
    CHECK(kept >= 64);
    CHECK(shared_edge_gap(edited, broken) < 1e-9);
    CHECK(broken == 0);

    // The display packet built over those faces is one the host loader accepts.
    const float color[3] = {0.71f, 0.76f, 0.82f};
    Loaded ld = roundtrip(edited, "Plate", color);
    REQUIRE(ld.doc.bodies.size() == 1);
    check_common(ld.doc.bodies[0]);
    CHECK(ld.doc.bodies[0].faces.size() == 6 + 64 + 26);
}

// The kernel took seconds for such a face, and the sweep refused it.
TEST_CASE("a plate whose pocket touches holes meshes like BRepMesh") {
    const TopoDS_Shape plate = plate_with_touching_pocket();
    const geom::DisplayDeflections d = geom::display_deflections(geom::DisplayQuality::Fine, plate);
    TopoDS_Shape reference = BRepBuilderAPI_Copy(plate, Standard_True, Standard_False).Shape();
    geom::mesh_body(plate, d.lin, d.ang);
    IMeshTools_Parameters params;
    params.Deflection = d.lin;
    params.Angle = d.ang;
    BRepMesh_IncrementalMesh mesher(reference, params);

    const MeshCounts got = mesh_counts(plate), want = mesh_counts(reference);
    CHECK(got.unmeshed == 0);
    CHECK(got.nodes == want.nodes);
    CHECK(got.tris == want.tris);
    int broken = 0;
    CHECK(shared_edge_gap(plate, broken) < 1e-9);
    CHECK(broken == 0);
    int large = 0;
    TopExp_Explorer kernel(reference, TopAbs_FACE);
    for (TopExp_Explorer ex(plate, TopAbs_FACE); ex.More(); ex.Next(), kernel.Next()) {
        if (ex.Current().NbChildren() < 100) continue;
        ++large;
        CHECK(mesh_counts(ex.Current()).area ==
              doctest::Approx(mesh_counts(kernel.Current()).area).epsilon(1e-9));
        TopLoc_Location loc;
        CHECK(BRep_Tool::Triangulation(TopoDS::Face(ex.Current()), loc)->HasNormals());  // not the kernel's
    }
    CHECK(large == 2);
}

TEST_CASE("the sweep follows rings that meet at corners and survives those that touch elsewhere") {
    using Ring = std::vector<std::array<double, 2>>;
    const auto covered = [](const std::vector<Ring>& rings, std::size_t& count) {
        Ring at;
        for (const Ring& ring : rings) at.insert(at.end(), ring.begin(), ring.end());
        const std::vector<uint32_t> tris = geom::sweep_triangulate(rings);
        count = tris.size() / 3;
        double area = 0.0;
        for (std::size_t i = 0; i < tris.size(); i += 3) {
            const auto &a = at[tris[i]], &b = at[tris[i + 1]], &c = at[tris[i + 2]];
            const double twice = (b[0] - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (b[1] - a[1]);
            CHECK(twice > 0.0);
            area += 0.5 * twice;
        }
        return area;
    };
    const auto diamond = [](double x, double y) { return Ring{{x - 2, y}, {x, y - 2}, {x + 2, y}, {x, y + 2}}; };
    const Ring outline{{-10, -10}, {10, -10}, {10, 10}, {-10, 10}};
    std::size_t count = 0;
    // Four diamonds in a closed ring, with a piece of the plate left standing inside it.
    CHECK(covered({outline, diamond(2, 2), diamond(-2, 2), diamond(-2, -2), diamond(2, -2)}, count) ==
          doctest::Approx(400.0 - 4 * 8.0));
    CHECK(count == 20 - 2 + 2 * 4 - 2 * 4);
    // A pocket with a corner at each hole that touches it.
    const Ring pocket{{-4, -4}, {0, -4}, {4, -4}, {4, 0}, {4, 4}, {0, 4}, {-4, 4}, {-4, 0}};
    CHECK(covered({outline, pocket, diamond(6, 0), diamond(0, 6), diamond(-6, 0), diamond(0, -6)}, count) ==
          doctest::Approx(400.0 - 64.0 - 4 * 8.0));
    CHECK(count == 28 - 2 + 2 * 5 - 2 * 4);
    // Without them it may give up. It read freed memory.
    const Ring bare{{-4, -4}, {4, -4}, {4, 4}, {-4, 4}};
    const double area = covered({outline, bare, diamond(6, 0), diamond(0, 6), diamond(-6, 0), diamond(0, -6)}, count);
    CHECK((count == 0 || area == doctest::Approx(400.0 - 64.0 - 4 * 8.0)));
}

// Undo may return to a body whose large flat meshes were taken off: they have to come back to
// the last bit, or the body would be displayed and saved differently than before.
TEST_CASE("the mesh of a large flat face can be taken off and made again exactly") {
    TopoDS_Shape plate;
    SUBCASE("holes apart") {
        plate = BRepAlgoAPI_Cut(geom::make_box(200.0, 200.0, 20.0), hole_ring(150.0, 60, 4.0)).Shape();
    }
    SUBCASE("holes that touch a pocket") { plate = plate_with_touching_pocket(); }
    const geom::DisplayDeflections d = geom::display_deflections(geom::DisplayQuality::Fine, plate);
    geom::mesh_body(plate, d.lin, d.ang);

    // Every number of the face's mesh, and of its edges' nodes on it.
    const auto contents = [](const TopoDS_Face& face) {
        std::vector<double> out;
        TopLoc_Location loc;
        const Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
        if (tri.IsNull()) return out;
        out = {tri->Deflection(), tri->Parameters()->Deflection(), tri->Parameters()->Angle(),
               static_cast<double>(tri->MeshPurpose())};
        for (int i = 1; i <= tri->NbNodes(); ++i) {
            const gp_Pnt at = tri->Node(i);
            const gp_Pnt2d uv = tri->UVNode(i);
            const gp_Dir normal = tri->HasNormals() ? tri->Normal(i) : gp::DZ();
            out.insert(out.end(), {at.X(), at.Y(), at.Z(), uv.X(), uv.Y(), normal.X(), normal.Y(),
                                   normal.Z()});
        }
        for (int i = 1; i <= tri->NbTriangles(); ++i) {
            int a, b, c;
            tri->Triangle(i).Get(a, b, c);
            out.insert(out.end(), {double(a), double(b), double(c)});
        }
        for (TopExp_Explorer ex(face, TopAbs_EDGE); ex.More(); ex.Next()) {
            const Handle(Poly_PolygonOnTriangulation) polygon =
                BRep_Tool::PolygonOnTriangulation(TopoDS::Edge(ex.Current()), tri, loc);
            REQUIRE(!polygon.IsNull());
            out.push_back(polygon->Deflection());
            for (int i = 1; i <= polygon->NbNodes(); ++i)
                out.insert(out.end(), {double(polygon->Node(i)), polygon->Parameters()->Value(i)});
        }
        return out;
    };

    std::vector<TopoDS_Face> faces;
    std::vector<std::vector<double>> before;
    std::vector<geom::FlatMesh> flat;
    for (TopExp_Explorer ex(plate, TopAbs_FACE); ex.More(); ex.Next()) {
        faces.push_back(TopoDS::Face(ex.Current()));
        before.push_back(contents(faces.back()));
        if (auto mesh = geom::FlatMesh::describe(faces.back())) flat.push_back(*mesh);
    }
    REQUIRE(flat.size() >= 2);  // top and bottom, and the floor of the pocket
    for (const bool triangles : {true, false, true}) {
        for (geom::FlatMesh& mesh : flat) {
            CHECK(mesh.on());
            mesh.take_off();
            CHECK_FALSE(mesh.on());
            CHECK(mesh.triangle_bytes() > 0);
            if (!triangles) mesh.drop_triangles();
        }
        int off = 0;
        for (const TopoDS_Face& face : faces) off += contents(face).empty();
        CHECK(off == static_cast<int>(flat.size()));
        std::vector<geom::FlatMesh*> all;
        for (geom::FlatMesh& mesh : flat) all.push_back(&mesh);
        geom::FlatMesh::put_back(all);
        for (std::size_t i = 0; i < faces.size(); ++i) CHECK(contents(faces[i]) == before[i]);
    }
}

// The wall of an extruded spline profile is a surface of extrusion, not a B-spline surface.
// OCCT's Delabella mesher left such a wall without triangles, so the part showed a hole.
TEST_CASE("the walls of an extruded spline profile are meshed") {
    Handle(TColgp_HArray1OfPnt) through = new TColgp_HArray1OfPnt(1, 5);
    through->SetValue(1, gp_Pnt(40, 0, 0));
    through->SetValue(2, gp_Pnt(30, 14, 0));
    through->SetValue(3, gp_Pnt(18, 9, 0));
    through->SetValue(4, gp_Pnt(6, 16, 0));
    through->SetValue(5, gp_Pnt(0, 0, 0));
    GeomAPI_Interpolate spline(through, Standard_False, 1e-7);
    spline.Perform();
    REQUIRE(spline.IsDone());
    BRepBuilderAPI_MakeWire wire(BRepBuilderAPI_MakeEdge(gp_Pnt(0, 0, 0), gp_Pnt(40, 0, 0)).Edge(),
                                 BRepBuilderAPI_MakeEdge(spline.Curve()).Edge());
    const TopoDS_Shape prism =
        BRepPrimAPI_MakePrism(BRepBuilderAPI_MakeFace(wire.Wire()).Face(), gp_Vec(0, 0, 30));

    const geom::DisplayDeflections d = geom::display_deflections(geom::DisplayQuality::Fine, prism);
    geom::mesh_body(prism, d.lin, d.ang);

    const MeshCounts got = mesh_counts(prism);
    CHECK(got.faces == 4);
    CHECK(got.unmeshed == 0);
    GProp_GProps exact;
    BRepGProp::SurfaceProperties(prism, exact);
    CHECK(got.area == doctest::Approx(exact.Mass()).epsilon(1e-3));
    int broken = 0;
    CHECK(shared_edge_gap(prism, broken) < 1e-9);
    CHECK(broken == 0);
}

// A hole that touches the sides of a block leaves corners whose points are on one circle. On some
// of them rounding breaks the hull Delabella finds the triangles with. OCCT's mesher then crashed,
// which left the face without triangles, or it never came back.
TEST_CASE("the corners beside a hole that touches the sides are meshed") {
    for (const double at : {0.1, 1.3, 12.1, 50.1}) {
        CAPTURE(at);
        const gp_Pnt corner(at - 4, at - 4, -6);
        const gp_Ax2 axis(gp_Pnt(at, at, -20), gp::DZ());
        const TopoDS_Shape block = BRepAlgoAPI_Cut(BRepPrimAPI_MakeBox(corner, 8, 8, 12).Shape(),
                                                   BRepPrimAPI_MakeCylinder(axis, 4, 40).Shape());
        geom::mesh_body(block);

        const MeshCounts got = mesh_counts(block);
        CHECK(got.faces > 4);
        CHECK(got.unmeshed == 0);
        GProp_GProps exact;
        BRepGProp::SurfaceProperties(block, exact);
        CHECK(got.area == doctest::Approx(exact.Mass()).epsilon(1e-3));
        int broken = 0;
        CHECK(shared_edge_gap(block, broken) < 1e-9);
        CHECK(broken == 0);
    }
}

// Where the hull holds, the triangles cover the box; the near-circular ones may overlap, which
// BRepMesh repairs when it puts the edges in.
TEST_CASE("a broken hull is reported before any triangle") {
    int refused = 0;
    for (int seed = 0; seed < 3000; ++seed) {
        // The corner beside a quarter circle, and the box the mesher puts around it.
        const int steps = 4 + seed % 61;
        const double radius = 1.0 + 0.0027 * seed, at = 0.1 * (seed % 97);
        std::vector<double> xy{at, at};
        for (int k = 0; k <= steps; ++k) {
            const double turn = 0.5 * std::acos(-1.0) * k / steps;
            xy.insert(xy.end(), {at + radius - radius * std::cos(turn),
                                 at + radius - radius * std::sin(turn)});
        }
        const double low = at - 0.1 * radius, high = at + 1.1 * radius;
        xy.insert(xy.end(), {low, low, high, low, high, high, low, high});
        for (double& v : xy) v = (v - low) / (high - low) - 0.5;

        double area = 0.0;
        std::size_t count = 0;
        const bool done = geom::delaunay_triangles(xy, [&](int a, int b, int c) {
            const double ux = xy[2 * b] - xy[2 * a], uy = xy[2 * b + 1] - xy[2 * a + 1];
            const double vx = xy[2 * c] - xy[2 * a], vy = xy[2 * c + 1] - xy[2 * a + 1];
            area += 0.5 * (uy * vx - ux * vy);
            ++count;
        });
        if (done) {
            CHECK(area > 1.0 - 1e-9);
        } else {
            ++refused;
            CHECK(count == 0);
        }
    }
    CHECK(refused > 0);
    CHECK(refused < 1000);  // 67 on Linux, 309 where long double is no wider than double
}

// A wing bends tightly around its nose and not at all along its span. Scaling both directions
// alike cut the span as finely as the nose: about a hundred times the triangles needed.
TEST_CASE("a lofted wing gets few triangles and stays within the display tolerance") {
    auto profile = [](double chord, double y) {
        TColgp_Array1OfPnt points(1, 41);
        for (int i = 1; i <= 41; ++i) {
            const double t = (i - 21) / 20.0, x = t * t;  // tail, nose, tail
            const double half = 0.6 * (0.2969 * std::sqrt(x) - 0.1260 * x - 0.3516 * x * x +
                                       0.2843 * x * x * x - 0.1015 * x * x * x * x);
            points.SetValue(i, gp_Pnt(chord * x, y, chord * (t < 0 ? -half : half)));
        }
        const TopoDS_Edge skin =
            BRepBuilderAPI_MakeEdge(GeomAPI_PointsToBSpline(points, 3, 8, GeomAbs_C2, 1e-5).Curve());
        const TopoDS_Edge tail = BRepBuilderAPI_MakeEdge(points.Last(), points.First());
        return BRepBuilderAPI_MakeWire(skin, tail).Wire();
    };
    BRepOffsetAPI_ThruSections loft(Standard_True, Standard_True);
    loft.AddWire(profile(26.0, 0.0));
    loft.AddWire(profile(20.0, 220.0));
    loft.Build();
    REQUIRE(loft.IsDone());
    const TopoDS_Shape wing = loft.Shape();
    const geom::DisplayDeflections d = geom::display_deflections(geom::DisplayQuality::Fine, wing);
    geom::mesh_body(wing, d.lin, d.ang);

    const MeshCounts got = mesh_counts(wing);
    CHECK(got.unmeshed == 0);
    CHECK(got.tris < 20000);
    double worst = 0.0;
    for (TopExp_Explorer ex(wing, TopAbs_FACE); ex.More(); ex.Next()) {
        const TopoDS_Face face = TopoDS::Face(ex.Current());
        const BRepAdaptor_Surface surface(face);
        TopLoc_Location loc;
        const Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
        REQUIRE(!tri.IsNull());
        REQUIRE(tri->HasUVNodes());
        for (int i = 1; i <= tri->NbTriangles(); ++i) {
            int n[3];
            tri->Triangle(i).Get(n[0], n[1], n[2]);
            gp_XYZ centre(0, 0, 0);
            gp_XY uv(0, 0);
            for (const int k : n) {
                centre += tri->Node(k).Transformed(loc).XYZ() / 3.0;
                uv += tri->UVNode(k).XY() / 3.0;
            }
            worst = std::max(worst, surface.Value(uv.X(), uv.Y()).Distance(gp_Pnt(centre)));
        }
    }
    CHECK(worst < 1.5 * d.lin);
    int broken = 0;
    CHECK(shared_edge_gap(wing, broken) < 1e-9);
    CHECK(broken == 0);
    MESSAGE("wing: " << got.tris << " triangles, worst " << worst / d.lin << " of tolerance");
}

// The reported volume is measured on this mesh, so a swept tube must not come out much thinner
// than a cylinder, which loses 0.04 %. It used to lose 0.28 %.
TEST_CASE("a swept tube keeps its volume with few triangles") {
    TColgp_Array1OfPnt points(1, 4);
    points.SetValue(1, gp_Pnt(0, 0, 0));
    points.SetValue(2, gp_Pnt(0, 10, 120));
    points.SetValue(3, gp_Pnt(0, 40, 240));
    points.SetValue(4, gp_Pnt(0, 60, 380));
    const Handle(Geom_BSplineCurve) path = GeomAPI_PointsToBSpline(points, 3, 8, GeomAbs_C2, 1e-5).Curve();
    gp_Pnt start;
    gp_Vec along;
    path->D1(path->FirstParameter(), start, along);
    const TopoDS_Wire spine = BRepBuilderAPI_MakeWire(BRepBuilderAPI_MakeEdge(path).Edge()).Wire();
    const TopoDS_Wire ring = BRepBuilderAPI_MakeWire(
        BRepBuilderAPI_MakeEdge(gp_Circ(gp_Ax2(start, gp_Dir(along)), 8.0)).Edge()).Wire();
    const TopoDS_Shape tube = BRepOffsetAPI_MakePipe(spine, BRepBuilderAPI_MakeFace(ring).Face()).Shape();
    const geom::DisplayDeflections d = geom::display_deflections(geom::DisplayQuality::Fine, tube);
    geom::mesh_body(tube, d.lin, d.ang);

    const MeshCounts got = mesh_counts(tube);
    CHECK(got.unmeshed == 0);
    CHECK(got.tris < 35000);
    GProp_GProps meshed, exact;
    BRepGProp::VolumeProperties(tube, meshed, Standard_False, Standard_False, Standard_True);
    BRepGProp::VolumeProperties(tube, exact, 1e-7);
    const double off = meshed.Mass() / exact.Mass() - 1.0;
    CHECK(std::abs(off) < 1.5e-3);
    MESSAGE("tube: " << got.tris << " triangles, volume off by " << off);
}

// A coil bends the wire a little and the wire's own round a lot. Following the edges inside such
// a face saves few triangles one way and costs many the other: the spring of a shock came to twice as many.
TEST_CASE("a coil spring gets no more triangles than from BRepMesh") {
    const TopoDS_Wire spine = geom::make_helix(12.0, 60.0, 20.0, 0.0, 0.0, false);
    gp_Pnt start;
    gp_Vec along;
    BRepAdaptor_CompCurve(spine).D1(0.0, start, along);
    const TopoDS_Wire ring = BRepBuilderAPI_MakeWire(
        BRepBuilderAPI_MakeEdge(gp_Circ(gp_Ax2(start, gp_Dir(along)), 3.0)).Edge()).Wire();
    const TopoDS_Shape coil = BRepOffsetAPI_MakePipe(spine, BRepBuilderAPI_MakeFace(ring).Face()).Shape();
    const geom::DisplayDeflections d = geom::display_deflections(geom::DisplayQuality::Fine, coil);
    IMeshTools_Parameters params;
    params.Deflection = d.lin;
    params.Angle = d.ang;
    BRepMesh_IncrementalMesh plain(coil, params);
    const MeshCounts before = mesh_counts(coil);
    BRepTools::Clean(coil);
    geom::mesh_body(coil, d.lin, d.ang);

    const MeshCounts got = mesh_counts(coil);
    CHECK(got.unmeshed == 0);
    CHECK(got.tris <= before.tris);
    MESSAGE("coil: " << got.tris << " triangles, BRepMesh " << before.tris);
}

// One tight kink along a thin tube once set the scale for all of it: the mesher then cut the way
// around the tube ever finer, and a routed harness never finished building.
TEST_CASE("a kinked thin tube gets no more triangles than from BRepMesh") {
    Handle(TColgp_HArray1OfPnt) through = new TColgp_HArray1OfPnt(1, 5);
    through->SetValue(1, gp_Pnt(0, 0, 0));
    through->SetValue(2, gp_Pnt(0.2065, -0.0059, 0));
    through->SetValue(3, gp_Pnt(0.4413, -1.2512, 0));
    through->SetValue(4, gp_Pnt(1.2863, 1.3049, 0));
    through->SetValue(5, gp_Pnt(3.4006, -1.1439, 0));
    GeomAPI_Interpolate spline(through, Standard_False, 1e-7);
    spline.Perform();
    REQUIRE(spline.IsDone());
    const Handle(Geom_BSplineCurve) path = spline.Curve();
    gp_Pnt start;
    gp_Vec along;
    path->D1(path->FirstParameter(), start, along);
    BRepOffsetAPI_MakePipeShell pipe(BRepBuilderAPI_MakeWire(BRepBuilderAPI_MakeEdge(path).Edge()).Wire());
    pipe.Add(BRepBuilderAPI_MakeWire(
                 BRepBuilderAPI_MakeEdge(gp_Circ(gp_Ax2(start, gp_Dir(along)), 0.103528)).Edge()).Wire());
    pipe.Build();
    REQUIRE(pipe.IsDone());
    const TopoDS_Shape tube = pipe.Shape();
    const geom::DisplayDeflections d = geom::display_deflections(geom::DisplayQuality::Fine, tube);
    IMeshTools_Parameters params;
    params.Deflection = d.lin;
    params.Angle = d.ang;
    BRepMesh_IncrementalMesh plain(tube, params);
    const MeshCounts before = mesh_counts(tube);
    BRepTools::Clean(tube);
    geom::mesh_body(tube, d.lin, d.ang);

    const MeshCounts got = mesh_counts(tube);
    CHECK(got.unmeshed == 0);
    CHECK(got.tris <= before.tris);
    MESSAGE("kinked tube: " << got.tris << " triangles, BRepMesh " << before.tris);
}

// An imported mesh is a face per triangle, each with the triangle it came from. The kernel keeps
// those too, but only after modelling every face and edge: two gigabytes for 230,000 triangles.
TEST_CASE("the faces of an imported mesh keep their triangles without being meshed") {
    const auto with_triangles = [](bool normals) {
        const TopoDS_Shape box = BRepPrimAPI_MakeBox(10.0, 20.0, 30.0).Shape();
        for (TopExp_Explorer ex(box, TopAbs_FACE); ex.More(); ex.Next()) {
            std::vector<gp_Pnt> corners;
            for (BRepTools_WireExplorer w(BRepTools::OuterWire(TopoDS::Face(ex.Current()))); w.More(); w.Next())
                corners.push_back(BRep_Tool::Pnt(w.CurrentVertex()));
            REQUIRE(corners.size() == 4);
            Handle(Poly_Triangulation) tri = new Poly_Triangulation(4, 2, Standard_False, normals);
            for (int i = 0; i < 4; ++i) {
                tri->SetNode(i + 1, corners[i]);
                if (normals) tri->SetNormal(i + 1, gp_Dir(0, 0, 1));
            }
            tri->SetTriangle(1, Poly_Triangle(1, 2, 3));
            tri->SetTriangle(2, Poly_Triangle(1, 3, 4));
            BRep_Builder().UpdateFace(TopoDS::Face(ex.Current()), tri);
        }
        return box;
    };
    const auto triangles = [](const TopoDS_Shape& shape) {
        std::vector<const Poly_Triangulation*> out;
        for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next()) {
            TopLoc_Location loc;
            out.push_back(BRep_Tool::Triangulation(TopoDS::Face(ex.Current()), loc).get());
        }
        return out;
    };
    IMeshTools_Parameters params;
    params.Deflection = 0.1;
    params.Angle = 0.35;
    int meshed = 0;
    const auto mesher = [&](const TopoDS_Shape& part, const IMeshTools_Parameters& asked) {
        for (TopExp_Explorer ex(part, TopAbs_FACE); ex.More(); ex.Next()) ++meshed;
        BRepMesh_IncrementalMesh run(part, asked);
    };

    const TopoDS_Shape imported = with_triangles(true);
    const auto before = triangles(imported);
    geom::mesh_with_flat_faces_apart(imported, params, mesher);
    CHECK(meshed == 0);
    CHECK(triangles(imported) == before);
    const TopoDS_Shape asked_kernel = with_triangles(true);
    const auto kept = triangles(asked_kernel);
    BRepMesh_IncrementalMesh kernel(asked_kernel, params);
    CHECK(triangles(asked_kernel) == kept);

    // Triangles without normals are nobody's import, so the mesher still decides about them.
    geom::mesh_with_flat_faces_apart(with_triangles(false), params, mesher);
    CHECK(meshed == 6);
}

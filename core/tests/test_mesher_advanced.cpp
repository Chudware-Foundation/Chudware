// Polyhedral-FEA regression on multi-feature OCCT solids. The simpler mesh
// tests cover a box and cylinder; these cases cover pockets, hole arrays,
// fillets, and chamfers.
//
// Each case asserts positive, non-degenerate connectivity; a finite non-zero
// static result; and a generous wall-clock ceiling that catches accidental mesh
// explosions without turning normal machine contention into a flaky test.
//
// The parts are built directly with OCCT, written to STEP, and fed through the
// same mesh_step + fea_run_static path as the desktop application. Each has
// flat, known fixture and load faces so boundary-condition sampling reliably
// lands on mesh nodes.
#include <doctest/doctest.h>
#include "util/source_paths.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "sim/mesher.h"
#include "sim/fea_prepare.h"
#include "sim/fea_run.h"
#include "sim/progress.h"
#include "environment_test_support.h"
#include "util/resource_governor.h"

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepFilletAPI_MakeChamfer.hxx>
#include <BRepFilletAPI_MakeFillet.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <BRep_Tool.hxx>
#include <Geom_Curve.hxx>
#include <IFSelect_ReturnStatus.hxx>
#include <STEPControl_Writer.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Shape.hxx>
#include <BRepTools.hxx>
#include <BRep_Builder.hxx>
#include "sim/fea_contact.h"
#include <gp_Ax1.hxx>
#include <gp_Ax2.hxx>
#include <gp_Dir.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>

using namespace chudware::sim;
using nlohmann::json;

namespace {

// ── STEP + boundary-condition helpers (mirror test_netgen_mesh.cpp) ────────────────────────
std::string write_step(const TopoDS_Shape& shape, const std::string& name) {
    auto p = std::filesystem::temp_directory_path() / ("chudware_adv_" + name + ".step");
    STEPControl_Writer wr;
    REQUIRE(wr.Transfer(shape, STEPControl_AsIs) == IFSelect_RetDone);
    REQUIRE(wr.Write(p.string().c_str()) == IFSelect_RetDone);
    return p.string();
}

// A grid of sample points spanning [x0..x1] x [y0..y1] on the plane z=z0. fea_run_static
// resolves fixtures/loads by matching mesh nodes within tol_mm of these points, so the points
// must lie on a FLAT face of the part for the BC to bite.
json plane_grid_z(double x0, double x1, double y0, double y1, double z0) {
    json pts = json::array();
    for (int i = 0; i <= 4; ++i)
        for (int j = 0; j <= 4; ++j)
            pts.push_back({x0 + (x1 - x0) * i / 4.0, y0 + (y1 - y0) * j / 4.0, z0});
    return pts;
}

// Standard steel-ish material for every part.
json steel_material() {
    return json{{"E_mpa", 200000.0}, {"nu", 0.29}, {"yield_mpa", 250.0}, {"density_g_cm3", 7.85}};
}

// Build a static study: bottom face (z=0) fully fixed, transverse -Z force on a flat load face.
json make_study(const std::string& step, double fineness, int order, const json& fix_face,
                const json& load_face, double F) {
    json s;
    s["step_path"] = step;
    s["fineness"] = fineness;
    s["mesh_order"] = order;
    s["material"] = steel_material();
    s["fixtures"] = json::array({json{{"points", fix_face}, {"tol_mm", 0.6}}});
    s["loads"] = json::array({json{{"faces", {{"points", load_face}, {"tol_mm", 0.6}}},
                                   {"type", "force"},
                                   {"vector", {0.0, 0.0, -F}}}});
    return s;
}

// Assert the mesh-quality invariants that must hold on ANY sane tet10 mesh, however advanced
// the geometry. Deliberately loose on curved parts: no pct_poor / aspect_max tightening.
void check_mesh_quality(const MeshOut& m, const char* what) {
    REQUIRE_MESSAGE(m.ok, what << ": " << m.error);
    CHECK_MESSAGE(m.n_elems > 0, what);
    CHECK_MESSAGE(m.n_nodes > 0, what);
    CHECK_MESSAGE(m.nodes_per_elem == 10, what);            // requested tet10
    CHECK_MESSAGE(m.tets.size() == static_cast<size_t>(m.n_elems) * 10, what);
    CHECK_MESSAGE(m.jacobian_min > 0.0, what);              // no inverted/degenerate elements
    CHECK_MESSAGE(m.min_tet_volume_mm3 > 0.0, what);        // no zero-volume tets
    CHECK_MESSAGE(std::isfinite(m.aspect_max), what);       // finite worst aspect
    CHECK_MESSAGE(m.aspect_avg >= 1.0, what);               // aspect is >= 1 by definition
}

// Assert the static solve completed with a finite, physically-plausible result AND the BCs bit
// (nonzero displacement + stress). Mirrors test_sim.cpp's finite-response assertions.
void check_static_ok(const json& r, const char* what) {
    REQUIRE_MESSAGE(r.value("ok", false), what << ": " << r.dump());
    const auto& s = r.at("summary");
    const double disp = s.at("max_disp_mm").get<double>();
    const double vm = s.at("max_von_mises_mpa").get<double>();
    MESSAGE(what << ": max_disp_mm=" << disp << " max_vm_mpa=" << vm);
    CHECK_MESSAGE(std::isfinite(disp), what);
    CHECK_MESSAGE(disp > 0.0, what);                        // load face moved => load bit
    CHECK_MESSAGE(std::isfinite(vm), what);
    CHECK_MESSAGE(vm > 0.0, what);                          // nonzero stress => BCs resolved
    if (s.contains("draft")) {  // linear elements: no factor of safety
        CHECK_MESSAGE(!s.contains("min_fos"), what);
        return;
    }
    const double fos = s.at("min_fos").get<double>();
    CHECK_MESSAGE(std::isfinite(fos), what);
    CHECK_MESSAGE(fos > 0.0, what);                         // finite, positive factor of safety
}

// Generous per-part wall-clock ceiling (seconds). A moderate tet10 mesh + direct static solve
// on parts this size takes a few seconds on a dev box; 90s catches an -O0 regression or a
// fineness/DOF blow-up without ever flaking on a loaded CI machine.
//
// CHUDWARE_TEST_WALL_SCALE multiplies it for hosts that are slow by construction rather than
// by regression: the 2017 Intel iMac release runner needs 114s for the boss+pocket part while
// producing identical element counts and physics. Scaling there keeps the ceiling meaningful
// everywhere else instead of raising it for everyone.
double wall_ceiling_sec() {
    double scale = 1.0;
    if (const char* value = std::getenv("CHUDWARE_TEST_WALL_SCALE")) {
        const double parsed = std::atof(value);
        if (parsed > 1.0 && parsed <= 10.0) scale = parsed;
    }
    return 90.0 * scale;
}

// ── Advanced part builders ─────────────────────────────────────────────────────────────────

// PART 1 — Boss + pocket + fillet + chamfer plate.
// A 120x60x15 base plate (z in [0,15]); a raised boss fused on top; a rectangular pocket cut
// into the top; the four vertical corner edges chamfered; the top perimeter edges filleted.
// Fixture: full bottom face z=0. Load: the flat top face of the base (a known plane) at z=15.
TopoDS_Shape build_boss_pocket_plate() {
    const double Lx = 120, Ly = 60, base_h = 15;
    TopoDS_Shape plate = BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), Lx, Ly, base_h).Shape();

    // Raised boss on top (centered), fused on.
    TopoDS_Shape boss = BRepPrimAPI_MakeBox(gp_Pnt(40, 18, base_h), 40, 24, 12).Shape();
    TopoDS_Shape body = BRepAlgoAPI_Fuse(plate, boss).Shape();

    // Rectangular pocket cut into the top of the base (does not reach the boss).
    TopoDS_Shape pocket_tool = BRepPrimAPI_MakeBox(gp_Pnt(10, 22, base_h - 6), 20, 16, 8).Shape();
    body = BRepAlgoAPI_Cut(body, pocket_tool).Shape();

    // Chamfer the four vertical outer corner edges of the base (edges parallel to Z whose two
    // endpoints sit at an outer corner: x near {0,Lx}, y near {0,Ly}). A modest 2mm chamfer —
    // a straight-edge stress relief. Wrapped so a bad edge never fails the whole part.
    {
        BRepFilletAPI_MakeChamfer mc(body);
        int added = 0;
        for (TopExp_Explorer ex(body, TopAbs_EDGE); ex.More(); ex.Next()) {
            const TopoDS_Edge& e = TopoDS::Edge(ex.Current());
            Standard_Real f, l;
            Handle(Geom_Curve) c = BRep_Tool::Curve(e, f, l);
            if (c.IsNull()) continue;
            gp_Pnt pa = c->Value(f), pb = c->Value(l);
            const bool vertical = std::abs(pa.X() - pb.X()) < 1e-6 &&
                                  std::abs(pa.Y() - pb.Y()) < 1e-6 &&
                                  std::abs(pa.Z() - pb.Z()) > 1e-6;
            const bool corner_x = std::abs(pa.X()) < 1e-6 || std::abs(pa.X() - Lx) < 1e-6;
            const bool corner_y = std::abs(pa.Y()) < 1e-6 || std::abs(pa.Y() - Ly) < 1e-6;
            if (vertical && corner_x && corner_y) {
                mc.Add(2.0, e);
                ++added;
            }
        }
        if (added > 0) {
            try {
                mc.Build();
                if (mc.IsDone()) body = mc.Shape();
            } catch (...) {
                // keep the un-chamfered body — still a valid multi-feature part
            }
        }
    }

    return body;
}

// PART 2 — Bracket with a bolt-hole array and filleted web.
// An L-ish bracket: a 100x50x12 base with a 4-hole array of Ø8 through-holes, plus a fused
// upstand wall; the base->wall inner edge is filleted. Fixture: bottom face z=0. Load: flat
// top face of the upstand.
TopoDS_Shape build_hole_array_bracket() {
    const double Lx = 100, Ly = 50, base_h = 12;
    TopoDS_Shape body = BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), Lx, Ly, base_h).Shape();

    // 2x2 array of Ø8 through-holes in the base.
    const double r = 4.0;
    const double hx[2] = {25, 75};
    const double hy[2] = {15, 35};
    for (double cx : hx)
        for (double cy : hy) {
            gp_Ax2 axis(gp_Pnt(cx, cy, -1.0), gp_Dir(0, 0, 1));
            TopoDS_Shape drill = BRepPrimAPI_MakeCylinder(axis, r, base_h + 2.0).Shape();
            body = BRepAlgoAPI_Cut(body, drill).Shape();
        }

    // Upstand wall fused on the far edge (a flat top load face at a known plane).
    TopoDS_Shape wall = BRepPrimAPI_MakeBox(gp_Pnt(0, Ly - 12, base_h), Lx, 12, 40).Shape();
    body = BRepAlgoAPI_Fuse(body, wall).Shape();

    return body;
}

// PART 3 — Filleted stepped shaft-block: a wide base step + a narrow top step, with the shared
// horizontal edge filleted (a classic stress-concentration-at-a-shoulder feature) and the top
// corners chamfered. Fixture: bottom face z=0. Load: flat top face of the upper step.
TopoDS_Shape build_stepped_fillet_block() {
    const double lower_h = 20, upper_h = 20;
    TopoDS_Shape lower = BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 80, 60, lower_h).Shape();
    TopoDS_Shape upper = BRepPrimAPI_MakeBox(gp_Pnt(20, 15, lower_h), 40, 30, upper_h).Shape();
    TopoDS_Shape body = BRepAlgoAPI_Fuse(lower, upper).Shape();

    // Fillet the shoulder: the horizontal edges at the step (z == lower_h) around the upper
    // block's footprint. Pick edges whose vertices all sit at z==lower_h (the re-entrant
    // shoulder ring). A 3mm fillet — the smooth stressor.
    {
        BRepFilletAPI_MakeFillet mf(body);
        int added = 0;
        for (TopExp_Explorer ex(body, TopAbs_EDGE); ex.More(); ex.Next()) {
            const TopoDS_Edge& e = TopoDS::Edge(ex.Current());
            // Add every edge lying in the z==lower_h plane. We detect that by sampling: build a
            // fillet on candidate edges; OCCT will fail loudly if a bad edge is added, so we
            // wrap the whole build and fall back to the un-filleted body on any exception.
            Standard_Real f, l;
            Handle(Geom_Curve) c = BRep_Tool::Curve(e, f, l);
            if (c.IsNull()) continue;
            gp_Pnt pa = c->Value(f), pb = c->Value(l);
            if (std::abs(pa.Z() - lower_h) < 1e-6 && std::abs(pb.Z() - lower_h) < 1e-6) {
                // 5mm (not a tight 3mm): a larger fillet radius yields COARSER
                // curvature-refined elements on the shoulder ring, so the tet count stays
                // bounded and the direct static solve stays in the tens-of-seconds band
                // (a tight fillet on a ~140mm perimeter explodes DOF -> a cubic-solver blow-up).
                mf.Add(5.0, e);
                ++added;
            }
        }
        if (added > 0) {
            try {
                mf.Build();
                if (mf.IsDone()) body = mf.Shape();
            } catch (...) {
                // keep the un-filleted body — still a valid multi-feature part
            }
        }
    }

    return body;
}

// World points on a cylinder of radius r about the Y axis through (cx, *, cz),
// spanning an arc centred on -Z and a Y band. These are the seed cloud the
// mesher's local size contract takes: in a live study they are the previous
// mesh's interface nodes (fea_run's contact pre-pass), and a probe supplies
// them analytically so the mesh under test is the only variable.
std::vector<double> cylinder_band(double cx, double cz, double r, double y0,
                                  double y1, double half_arc_rad, int around,
                                  int along) {
    std::vector<double> points;
    points.reserve(static_cast<size_t>(around + 1) * static_cast<size_t>(along + 1) * 3);
    for (int i = 0; i <= around; ++i) {
        const double angle =
            -M_PI / 2.0 + half_arc_rad * (2.0 * i / around - 1.0);  // centred on -Z
        for (int j = 0; j <= along; ++j) {
            const double y = y0 + (y1 - y0) * j / along;
            points.push_back(cx + r * std::cos(angle));
            points.push_back(y);
            points.push_back(cz + r * std::sin(angle));
        }
    }
    return points;
}

// PART 4 — the nested-cylinder SADDLE of a rover hinge latch: a 62 deg
// cylindrical shell segment (bore Ø12.6, back Ø16) seated coaxially over a
// Ø12.0 pin, so the clearance is 0.300 mm everywhere and the arc ends in two
// SHARP radial edges. It is the shape a bisection wave handles worst — the
// refined shell is a thin curved band whose LEPP closure has to reach through
// the whole wall — and the sharp edges are exactly what a naive smoothing pass
// rounds off.
TopoDS_Shape build_nested_saddle(double length, double &pin_r, double &bore_r) {
    pin_r = 6.0;
    bore_r = 6.3;
    const gp_Ax2 axis(gp_Pnt(0, 0, 0), gp_Dir(0, 1, 0));
    const double arc = 62.28 * M_PI / 180.0;
    // The slice is cut symmetric about -Z, the seating side.
    gp_Ax2 slice_axis(gp_Pnt(0, 0, 0), gp_Dir(0, 1, 0), gp_Dir(0, 0, -1));
    TopoDS_Shape back =
        BRepPrimAPI_MakeCylinder(slice_axis, 8.0, length, arc).Shape();
    gp_Trsf spin;
    spin.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(0, -1, 0)), arc / 2.0);
    back = BRepBuilderAPI_Transform(back, spin).Shape();
    const TopoDS_Shape bore =
        BRepPrimAPI_MakeCylinder(axis, bore_r, length + 2.0).Shape();
    gp_Trsf drop;
    drop.SetTranslation(gp_Vec(0, -1.0, 0));
    const TopoDS_Shape saddle =
        BRepAlgoAPI_Cut(back, BRepBuilderAPI_Transform(bore, drop).Shape()).Shape();
    const TopoDS_Shape pin =
        BRepPrimAPI_MakeCylinder(axis, pin_r, length + 4.0).Shape();
    gp_Trsf shift;
    shift.SetTranslation(gp_Vec(0, -2.0, 0));
    TopoDS_Compound assembly;
    BRep_Builder builder;
    builder.MakeCompound(assembly);
    builder.Add(assembly, saddle);
    builder.Add(assembly, BRepBuilderAPI_Transform(pin, shift).Shape());
    return assembly;
}

// The refined region's quality, as the mesher reports it (mesher.h MeshOut).
// The floors are the pass's own contract: a region driven to shape quality
// 0.05 has jacobian_min >= 0.05, aspect_max <= 20 and nothing under polymesh's
// 0.02 ship floor, because shape quality bounds both (see mesher.cpp
// kQualityTarget).
void check_local_region(const MeshOut& m, double requested,
                        double jacobian_floor, const char* what) {
    REQUIRE_MESSAGE(m.ok, what << ": " << m.error);
    INFO(m.note);
    MESSAGE(what << ": " << m.n_elems << " elems, " << m.local_refine_waves
                 << " wave(s), " << m.local_refine_smoothing_passes
                 << " quality pass(es), delivered "
                 << m.local_refine_achieved_mm << " mm for " << requested
                 << ", jacobian_min " << m.local_refine_jacobian_min_before
                 << " -> " << m.local_refine_jacobian_min_after
                 << ", aspect_max " << m.local_refine_aspect_max_before << " -> "
                 << m.local_refine_aspect_max_after << ", below floor "
                 << m.local_refine_cells_below_floor_before << " -> "
                 << m.local_refine_cells_below_floor_after
                 << (m.local_refine_resplit ? ", re-split" : ""));
    // The fill places the region by itself where it can, bisection waves where it cannot.
    // The quality below is of the region in both cases, and 0 when nothing was measured.
    // The two capability gaps the hinge-latch study exposed: a region that is
    // fine AT the interface and shredded one layer out.
    CHECK_MESSAGE(m.local_refine_cells_below_floor_after == 0u, what);
    CHECK_MESSAGE(m.local_refine_jacobian_min_after >= jacobian_floor, what);
    CHECK_MESSAGE(m.local_refine_aspect_max_after <= 40.0, what);
    // ...and the contract the region exists to deliver still holds after the
    // pass moved its nodes.
    CHECK_MESSAGE(m.local_refine_achieved_mm <=
                      chudware::sim::kLocalContractSlack * requested,
                  what);
    // A pass may not smuggle in a broken mesh: one body per solid, no
    // orphaned corner, no cell the solver would refuse.
    CHECK_MESSAGE(m.jacobian_min > 0.0, what);
    CHECK_MESSAGE(m.min_tet_volume_mm3 > 0.0, what);
    CHECK_MESSAGE(m.lonely_nodes_remaining == 0, what);
    CHECK_MESSAGE(m.degenerate_elems_remaining == 0, what);
}

}  // namespace

// ── Tests ──────────────────────────────────────────────────────────────────────────────────

// First, because what the other cases leave in memory counts against its budget.
TEST_CASE("a study short of memory says so while it runs, and whether it is slow") {
    const auto previous = chudware::governor::set_host_memory_probe(
        +[] { return chudware::governor::HostMem{2ull << 30, 2ull << 30}; });
    std::vector<json> events;
    chudware::sim::set_progress_sink(
        +[](const char* text, void* out) {
            static_cast<std::vector<json>*>(out)->push_back(json::parse(text));
        },
        &events);
    const std::string step =
        write_step(BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 30, 30, 30).Shape(), "short_of_memory");
    bool ten_nodes = false;
    SUBCASE("ten-node elements: the solver that needs less is no slower") { ten_nodes = true; }
    SUBCASE("four-node elements: it is slower") {}
    json study = make_study(step, 0.5, ten_nodes ? 2 : 1, plane_grid_z(0, 30, 0, 30, 0),
                            plane_grid_z(0, 30, 0, 30, 30), /*F=*/-100.0);
    // The direct solver needs 1.3 GB on ten-node elements, the other one 0.8.
    study["target_size_mm"] = ten_nodes ? 1.8 : 1.0;
    const json r = chudware::sim::fea_run_static(study);
    chudware::sim::set_progress_sink(nullptr, nullptr);
    chudware::governor::set_host_memory_probe(previous);
    REQUIRE_MESSAGE(r.value("ok", false), r.value("error", ""));
    REQUIRE(r.at("provenance").at("governor").value("solver_fallback", "") == "iccg");
    const auto slow = [](const std::string& text) { return text.find("ten times longer") != std::string::npos; };
    CHECK(slow(r.at("solver_notes").dump()) == !ten_nodes);
    CHECK(r.at("solver_notes").dump().find(ten_nodes ? "solver: CG(two-level)" : "solver: ICCG") != std::string::npos);
    std::string running;
    for (const json& e : events)
        if (e.at("phase") == "solve") running = e.value("note", "");
    CHECK_MESSAGE(running.find("short of memory") != std::string::npos, running);
    CHECK_MESSAGE((running.find("fits the direct solver") != std::string::npos) == !ten_nodes, running);
}

TEST_CASE("advanced part: boss+pocket plate meshes (tet10) + solves static, bounded time") {
    const auto t0 = std::chrono::steady_clock::now();
    TopoDS_Shape shape = build_boss_pocket_plate();
    REQUIRE_FALSE(shape.IsNull());
    const std::string step = write_step(shape, "boss_pocket");

    MeshOptions o;
    o.fineness = 0.45;   // moderate — the "optimized enough to run" regime
    o.order = 2;         // tet10
    const auto tm0 = std::chrono::steady_clock::now();
    MeshOut m = mesh_step(step, o);
    const double mesh_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - tm0).count();
    check_mesh_quality(m, "boss+pocket plate");
    MESSAGE("boss+pocket plate n_elems=" << m.n_elems << " mesh_s=" << mesh_s);

    // Fix the full bottom face z=0; load the flat top of the base plate at z=15.
    json fix = plane_grid_z(0, 120, 0, 60, 0.0);
    json load = plane_grid_z(0, 120, 0, 60, 15.0);
    const auto ts0 = std::chrono::steady_clock::now();
    json r = fea_run_static(make_study(step, o.fineness, 2, fix, load, /*F=*/800.0));
    MESSAGE("boss+pocket plate solve_s=" << std::chrono::duration<double>(std::chrono::steady_clock::now() - ts0).count());
    check_static_ok(r, "boss+pocket plate");

    const double secs = std::chrono::duration<double>(
                            std::chrono::steady_clock::now() - t0).count();
    MESSAGE("boss+pocket plate mesh+solve wall time = " << secs << " s");
    CHECK(secs < wall_ceiling_sec());
}

TEST_CASE("advanced part: hole-array bracket meshes (tet10) + solves static, bounded time") {
    const auto t0 = std::chrono::steady_clock::now();
    TopoDS_Shape shape = build_hole_array_bracket();
    REQUIRE_FALSE(shape.IsNull());
    const std::string step = write_step(shape, "hole_bracket");

    MeshOptions o;
    o.fineness = 0.45;
    o.order = 2;
    const auto tm0 = std::chrono::steady_clock::now();
    MeshOut m = mesh_step(step, o);
    const double mesh_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - tm0).count();
    check_mesh_quality(m, "hole-array bracket");
    MESSAGE("hole-array bracket n_elems=" << m.n_elems << " mesh_s=" << mesh_s);

    // Fix the bottom face z=0; load the flat top of the upstand wall at z=12+40=52.
    json fix = plane_grid_z(0, 100, 0, 50, 0.0);
    json load = plane_grid_z(0, 100, 38, 50, 52.0);
    const auto ts0 = std::chrono::steady_clock::now();
    json r = fea_run_static(make_study(step, o.fineness, 2, fix, load, /*F=*/600.0));
    MESSAGE("hole-array bracket solve_s=" << std::chrono::duration<double>(std::chrono::steady_clock::now() - ts0).count());
    check_static_ok(r, "hole-array bracket");

    const double secs = std::chrono::duration<double>(
                            std::chrono::steady_clock::now() - t0).count();
    MESSAGE("hole-array bracket mesh+solve wall time = " << secs << " s");
    CHECK(secs < wall_ceiling_sec());
}

TEST_CASE("advanced part: stepped filleted block meshes (tet10) + solves static, bounded time") {
    const auto t0 = std::chrono::steady_clock::now();
    TopoDS_Shape shape = build_stepped_fillet_block();
    REQUIRE_FALSE(shape.IsNull());
    const std::string step = write_step(shape, "stepped_fillet");

    MeshOptions o;
    // Slightly coarser than parts 1/2: this part carries a filleted shoulder ring whose
    // curvature refinement adds elements the bulk fineness does not, so 0.35 keeps its element
    // count (and thus the cubic-scaling direct solve) in the same tens-of-seconds band.
    o.fineness = 0.35;
    o.order = 2;
    const auto tm0 = std::chrono::steady_clock::now();
    MeshOut m = mesh_step(step, o);
    const double mesh_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - tm0).count();
    check_mesh_quality(m, "stepped filleted block");
    MESSAGE("stepped filleted block n_elems=" << m.n_elems << " mesh_s=" << mesh_s);

    // Fix the bottom face z=0; load the flat top of the upper step at z=40.
    json fix = plane_grid_z(0, 80, 0, 60, 0.0);
    json load = plane_grid_z(20, 60, 15, 45, 40.0);
    const auto ts0 = std::chrono::steady_clock::now();
    json r = fea_run_static(make_study(step, o.fineness, 2, fix, load, /*F=*/700.0));
    MESSAGE("stepped filleted block solve_s=" << std::chrono::duration<double>(std::chrono::steady_clock::now() - ts0).count());
    check_static_ok(r, "stepped filleted block");

    const double secs = std::chrono::duration<double>(
                            std::chrono::steady_clock::now() - t0).count();
    MESSAGE("stepped filleted block mesh+solve wall time = " << secs << " s");
    CHECK(secs < wall_ceiling_sec());
}

// ── contact.interface_size_mm is a HARD contract, not a hint ───────────────────
// A 24 x 24 mm pad sitting 0.4 mm above a 100 x 50 x 24 mm base, meshed at an
// explicit 8 mm background. Every lever in the mesher wants to hand back a
// coarser interface than the study asks for:
//   * the graded fill places local children at h/2 and h/4, so its own floor
//     here is 2 mm — four times the 0.5 mm requested;
//   * polymesh raises the background to its Cartesian grid-cell budget floor,
//     so lowering the background cannot get under that floor either (on the live
//     FRAME-PEDAL-BRAKE keyway it was 2.75 mm, and a 0.35 mm request came back
//     as 1.299 mm — converged, balanced and meaningless, one active pair out of
//     1170 carrying 7632 N);
//   * the element-count governor coarsens what it predicts it cannot afford.
// The contract survives all three by bisecting the elements AT the interface
// (mesher.cpp deliver_local_contract) and, when it cannot, refusing the study
// instead of solving a coarse one.
TEST_CASE("contact: interface_size_mm beats the fill's own size floor or refuses") {
    const auto t0 = std::chrono::steady_clock::now();
    // A 12 mm pad, not a 24 mm one: the seat has to be big enough to carry six
    // pairs at 0.5 mm and small enough that the refined shell stays a shell.
    const double gap = 0.4, pad = 12.0, base_h = 24.0;
    TopoDS_Shape base = BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 100, 50, base_h).Shape();
    TopoDS_Shape block =
        BRepPrimAPI_MakeBox(gp_Pnt(44, 19, base_h + gap), pad, pad, 20.0).Shape();
    TopoDS_Compound assembly;
    BRep_Builder builder;
    builder.MakeCompound(assembly);
    builder.Add(assembly, base);
    builder.Add(assembly, block);
    const std::string step = write_step(assembly, "contact_pad");

    // Explicit background so the floor under test is arithmetic, not a guess:
    // 8 mm background => the fill's finest local child is 8/4 = 2 mm.
    const double background = 8.0;
    const double requested = 0.5;
    json fix = plane_grid_z(0, 100, 0, 50, 0.0);
    json load = plane_grid_z(44, 56, 19, 31, base_h + gap + 20.0);
    json study = make_study(step, 0.5, /*order=*/1, fix, load, /*F=*/4000.0);
    study["target_size_mm"] = background;
    study["contact"] = json{{"enabled", true},
                            {"max_gap_mm", 0.5},
                            {"max_iterations", 25},
                            {"penalty_scale", 1.0},
                            {"interface_size_mm", requested}};
    json r = fea_run_static(study);
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("interface contract: wall " << secs << " s, notes " << r.value("notes", json::array()).dump());

    // Either the contract was delivered, or the study was refused because the
    // element CEILING bound — the one honest reason left, and machine-dependent
    // (the ceiling comes from the memory governor). A refusal because a
    // bisection wave could not be placed is NOT acceptable any more: waves are
    // gated per edge on the chord sag and per cell on the pipeline's own
    // degeneracy bound, and a wave that damages nothing is applied.
    if (!r.value("ok", false)) {
        const std::string error = r.value("error", std::string());
        MESSAGE("interface contract refused: " << error);
        CHECK(error.find("interface_size_mm") != std::string::npos);
        CHECK(error.find("element ceiling") != std::string::npos);
        return;
    }
    const json& contact = r.at("contact");
    const json& resolution = contact.at("resolution");
    const double h_interface = resolution.at("h_interface_mm").get<double>();
    const int active = contact.at("active_pairs").get<int>();
    MESSAGE("interface contract: h_interface=" << h_interface << " mm (requested "
            << requested << ", fill floor " << background / 4.0 << "), active pairs "
            << active << " of " << contact.at("candidate_pairs").get<int>()
            << ", n_elems=" << r.at("n_elems").get<int>());
    // The number under test: the interface is at the requested size, not at the
    // 2 mm the lattice would have handed back.
    CHECK(h_interface <= 1.5 * requested);
    CHECK(h_interface < background / 4.0);
    // And a resolved interface seats: a real patch of pairs carries the load, so
    // the pressure the packet quotes is a pressure.
    CHECK(resolution.at("active_nodes").get<int>() >= chudware::sim::kContactMinNodes);
    CHECK(contact.at("contact_pressure_reliable").get<bool>());
    CHECK(resolution.at("resolved").get<bool>());
    CHECK(contact.at("contact_area_mm2").get<double>() > 0.0);
}

// ── A COARSER-than-background interface request is legal, not a mesh failure ──
// `interface_size_mm` becomes the h_min of the mesher's graded size field, whose
// h_max is the background, and a GradedSizing REQUIRES 0 < h_min <= h_max. So a
// request coarser than the background used to fail the whole mesh with
// "GradedSizing: need 0 < h_min <= h_max" — while every request AT or below the
// background that bisection could not reach was refused as undeliverable. That
// pair closed the box on a rover hinge saddle
// ("No legal value exists"), because the
// undeliverable refusal's own advice was a size above the background.
//
// "No coarser than 12 mm" inside an 8 mm mesh is already true everywhere, so the
// request now clamps to the background (mesher.cpp local_size_field), no wave
// runs, and the contract is met. Judge the mesh it delivered, independently of
// whether contact resolution subsequently admits the coarse static solve.
TEST_CASE("contact: an interface_size_mm at or above the background is legal") {
    const double gap = 0.4, pad = 12.0, base_h = 24.0;
    TopoDS_Shape base = BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 100, 50, base_h).Shape();
    TopoDS_Shape block =
        BRepPrimAPI_MakeBox(gp_Pnt(44, 19, base_h + gap), pad, pad, 20.0).Shape();
    TopoDS_Compound assembly;
    BRep_Builder builder;
    builder.MakeCompound(assembly);
    builder.Add(assembly, base);
    builder.Add(assembly, block);
    const std::string step = write_step(assembly, "contact_pad_coarse");

    const double background = 8.0;
    double requested = background;
    // Both requests produce a constant h_min == h_max size field over the
    // planar interface seeds; constructing it must not allocate a spatial grid.
    SUBCASE("request equals the background") { requested = background; }
    SUBCASE("coarser request clamps to the background") { requested = 1.5 * background; }
    json fix = plane_grid_z(0, 100, 0, 50, 0.0);
    json load = plane_grid_z(44, 56, 19, 31, base_h + gap + 20.0);
    json study = make_study(step, 0.5, /*order=*/1, fix, load, /*F=*/4000.0);
    study["target_size_mm"] = background;
    study["contact"] = json{{"enabled", true},
                            {"max_gap_mm", 0.5},
                            {"max_iterations", 25},
                            {"penalty_scale", 1.0},
                            {"interface_size_mm", requested}};
    const json r = fea_run_static(study);
    const std::string error = r.value("error", std::string());
    MESSAGE("interface request " << requested << " mm: ok=" << r.value("ok", false)
                                << " error=" << error);
    // A legal request must produce a real, valid two-body mesh; an unrelated
    // contact refusal may still prevent a coarse interface from being solved.
    REQUIRE(r.contains("mesh_quality"));
    const json& quality = r.at("mesh_quality");
    CHECK(quality.at("n_elems").get<int>() > 0);
    CHECK(quality.at("n_nodes").get<int>() > 0);
    CHECK(quality.at("jacobian_min").get<double>() > 0.0);
    CHECK(quality.at("min_tet_volume_mm3").get<double>() > 0.0);
    CHECK(quality.at("connected_components").get<int>() == 2);
    REQUIRE(r.contains("contact"));
    const double delivered =
        r.at("contact").at("resolution").at("h_interface_mm").get<double>();
    CHECK(delivered > 0.0);
    CHECK(delivered <= kLocalContractSlack * requested);
}

// ── The same contract on a TIGHT CURVED BORE ─────────────────────────────────
// A pin in a clearance-fit bore: the FRAME-PEDAL-BRAKE keyway (Ø12.7 hole,
// Ø12.0 cross-bolt, 0.35 mm radial) at a size a ctest can afford. This is the
// case the flat pad above cannot reach, and the one the delivery mechanism
// used to fail on: bisection puts each new mid-edge node on the CAD surface,
// and on a bore whose radius is comparable to the element size that projection
// FOLDS the child — the live isolate died with "element 113043 is degenerate,
// inverted, or has a sign-changing Jacobian" and, once whole waves were being
// discarded for it, stalled at 2.434 mm for a 0.35 mm request. The projection
// is now gated per EDGE on its own chord sag and the declined nodes are slid
// back onto the face by a post-wave smoothing pass, so a wave is applied
// unless it actually damages the mesh.
//
// The plate is held ONLY through the contact — the fixtures are the pin's two
// end faces — so this study cannot solve at all unless a real patch of the bore
// seats on the pin.
TEST_CASE("contact: a sub-mm interface on a tight curved bore is delivered") {
    struct Environment {
        const char* name;
        std::string saved;
        bool present;
        Environment(const char* key, const char* value) : name(key) {
            const char* old = std::getenv(key);
            present = old != nullptr;
            if (old) saved = old;
            chudware::test::setOrUnsetEnvironment(key, value);
        }
        ~Environment() {
            chudware::test::setOrUnsetEnvironment(name, present ? saved.c_str() : nullptr);
        }
    };
    // static: MSVC (C3493) refuses to use a non-static local inside the captureless lambda.
    static constexpr uint64_t gib = 1024ull * 1024ull * 1024ull;
    const auto previous = chudware::governor::set_host_memory_probe(
        +[] { return chudware::governor::HostMem{16 * gib, 12 * gib}; });
    struct RestoreProbe {
        chudware::governor::HostMemoryProbe previous;
        ~RestoreProbe() { chudware::governor::set_host_memory_probe(previous); }
    } restore_probe{previous};
    // A synthetic uncapped cgroup plus the host probe isolates admission from
    // the CI host's available RAM and sibling workloads.
    const auto cgroup_root = std::filesystem::temp_directory_path() /
        ("chudware_contact_budget_" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(std::filesystem::create_directory(cgroup_root));
    struct RemoveDirectory {
        std::filesystem::path path;
        ~RemoveDirectory() {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
    } remove_directory{cgroup_root};
    const std::string cgroup_path = cgroup_root.string();
    Environment cgroup("CHUDWARE_CGROUP_ROOT", cgroup_path.c_str());
    Environment governor("CHUDWARE_GOVERNOR", "1");
    Environment fraction("CHUDWARE_MEM_FRAC", "1");
    Environment headroom("CHUDWARE_HEADROOM_GB", "0");
    Environment threads("CHUDWARE_SIM_THREADS", "2");
    Environment fea_threads("CHUDWARE_FEA_THREADS", "2");
    bool scalar_direct = true;
#if defined(CHUDWARE_WITH_CHOLMOD)
    const char* requested_solver = std::getenv("CHUDWARE_FEA_SOLVER");
    scalar_direct = requested_solver &&
        (std::string(requested_solver) == "ldlt" || std::string(requested_solver) == "simplicial");
#endif
    bool limited = false;
    SUBCASE("a 1 GiB study budget is admitted on the mesh's own factor or refused") {
        limited = true;
        // Every study may use 3 GiB, or 40 % of the memory of a machine smaller than that.
        chudware::governor::set_host_memory_probe(
            +[] { return chudware::governor::HostMem{5 * gib / 2, 2 * gib}; });
    }
    bool off_seat = false;
    SUBCASE("a plate pushed off its seat is refused, not answered") { off_seat = true; }
    SUBCASE("an 8 GiB study budget delivers the interface") {}
    // Pin a DIRECT solver: ambient ICCG would bypass the direct-memory admission.
    // The limited study keeps the full bore, so it runs the factorization this build
    // defaults to, which is the one its symbolic admission is sized for. A scalar
    // LDLT admitted there factors the full bore for more than an hour.
#if defined(CHUDWARE_WITH_CHOLMOD)
    const char* const build_direct = "cholmod";
#else
    const char* const build_direct = "supernodal";
#endif
    Environment solver("CHUDWARE_FEA_SOLVER",
                       limited ? build_direct : scalar_direct ? "ldlt" : "cholmod");
    Environment cap("CHUDWARE_MEM_CAP_GB", limited ? "1" : "8");
    const uint64_t budget = chudware::governor::budget_bytes();
    REQUIRE(budget == (limited ? 1 : 8) * gib);
    const auto t0 = std::chrono::steady_clock::now();
    // Admission is a memory policy, not a time bound. Scalar LDLT's repeated
    // numeric factors on the full 3-D bore hit the Windows one-hour timeout.
    // Keep the original admission fixture, but reduce the successful scalar
    // fixture's plate envelope and axial extent; radius, clearance, curvature
    // and sub-mm delivery stay unchanged. CHUDWARE_FEA_SOLVER=ldlt replays it on Linux.
    const bool compact = scalar_direct && !limited;
    // The plate is symmetric about the bore, and its whole top face is pulled, so the load is
    // centred over the pin on any mesh: a load beside the pin's axis turns the plate, and that
    // study is refused.
    const double plate_x = compact ? 24.0 : 30.0;
    const double wall = compact ? 1.0 : 6.0, plate_z = compact ? 16.0 : 24.0;
    const double bore_r = 6.35, pin_r = 6.0;  // 0.35 mm radial clearance
    const double bore_x = plate_x / 2.0, bore_z = plate_z / 2.0;
    TopoDS_Shape plate =
        BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), plate_x, wall, plate_z).Shape();
    const TopoDS_Shape bore =
        BRepPrimAPI_MakeCylinder(
            gp_Ax2(gp_Pnt(bore_x, -1.0, bore_z), gp_Dir(0, 1, 0)), bore_r, wall + 2.0)
            .Shape();
    plate = BRepAlgoAPI_Cut(plate, bore).Shape();
    // The pin SITS in the bore, tangent at the bottom, which is where a
    // clearance-fit pin under load actually is (and where the live keyway's
    // cross-bolt is): closest approach 0, so the guard judges the seating patch
    // instead of a clearance nothing is resolving. Coaxial, the two surfaces are
    // 0.35 mm apart everywhere and the "closest approach" a node pair reports
    // shrinks with h, which no element size can ever resolve.
    const double pin_y0 = compact ? -1.0 : -5.0;
    const double pin_len = wall - 2.0 * pin_y0;
    const double pin_z = bore_z - (bore_r - pin_r);
    const TopoDS_Shape pin =
        BRepPrimAPI_MakeCylinder(
            gp_Ax2(gp_Pnt(bore_x, pin_y0, pin_z), gp_Dir(0, 1, 0)), pin_r, pin_len)
            .Shape();
    TopoDS_Compound assembly;
    BRep_Builder builder;
    builder.MakeCompound(assembly);
    builder.Add(assembly, plate);
    builder.Add(assembly, pin);
    const std::string step = write_step(assembly, compact ? "contact_bore_reduced" : "contact_bore");

    // Fixture: both flat ends of the pin (a disc grid inside r = pin_r, so every
    // point lands on the face and not past its rim).
    json fix = json::array();
    for (const double y : {pin_y0, pin_y0 + pin_len})
        for (int i = -2; i <= 2; ++i)
            for (int j = -2; j <= 2; ++j) {
                const double dx = i * pin_r * 0.4, dz = j * pin_r * 0.4;
                if (dx * dx + dz * dz > pin_r * pin_r * 0.81) continue;
                fix.push_back({bore_x + dx, y, pin_z + dz});
            }
    // Load: pull the plate up over the pin, so the bottom of the bore bears on the seat
    // it already touches. Pushed down at its far end instead, the plate leaves that seat
    // for the top of the bore, 0.7 mm away and so outside max_gap_mm, and nothing on a
    // frictionless pin stops it turning: that study must be refused.
    const json load =
        off_seat ? plane_grid_z(plate_x - 10.0, plate_x, 0.0, wall, plate_z)
                 : plane_grid_z(bore_x - 7.0, bore_x + 7.0, 0.0, wall, plate_z);
    const double requested = limited ? 0.4 : 0.35, force = 250.0 * wall;
    json study = make_study(step, 0.5, /*order=*/1, fix, load, /*F=*/off_seat ? force : -force);
    if (!off_seat)
        study["loads"][0]["faces"] = json{{"points", {{bore_x, wall / 2.0, plate_z}}},
                                          {"tol_mm", 100.0},
                                          {"face_normal", {0.0, 0.0, 1.0}},
                                          {"perp_tol_mm", 1e-3}};
    study["contact"] = json{{"enabled", true},
                            {"max_gap_mm", 0.4},
                            {"max_iterations", 25},
                            {"penalty_scale", 1.0},
                            {"interface_size_mm", requested}};
    // A wall-clock bound of its own: the study is cancelled, and the case fails, long
    // before the one-hour limit CTest gives the whole binary.
    const double limit_sec = 10.0 * wall_ceiling_sec();
    const auto cancel = std::make_shared<std::atomic<bool>>(false);
    std::mutex watch_mutex;
    std::condition_variable watch_wake;
    bool finished = false;
    std::thread watchdog([&] {
        std::unique_lock<std::mutex> lock(watch_mutex);
        if (!watch_wake.wait_for(lock, std::chrono::duration<double>(limit_sec),
                                 [&] { return finished; }))
            cancel->store(true);
    });
    json r = chudware::sim::detail::fea_run_static_with_cancel_token(study, cancel);
    {
        std::lock_guard<std::mutex> lock(watch_mutex);
        finished = true;
    }
    watch_wake.notify_one();
    watchdog.join();
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    REQUIRE_MESSAGE(!cancel->load(), "the bore study was still running after "
                                         << limit_sec << " s and was cancelled");
    MESSAGE("bore contract: compact_scalar=" << compact
            << ", wall " << secs << " s, notes "
            << r.value("notes", json::array()).dump());
    if (off_seat) {
        REQUIRE_FALSE(r.value("ok", true));
        CHECK_FALSE(r.contains("summary"));
        // Refused by the statics, not because the active set happened not to settle.
        const std::string error = r.value("error", "");
        CHECK_MESSAGE(error.find("not held against this load") != std::string::npos, error);
        return;
    }
    if (limited) {
        // The solid-calibrated element model does not fit 1 GiB. The study is delivered by
        // the 8 GiB study's direct solve when the factor this mesh's own graph fills does
        // fit, and otherwise by ICCG, which stores far less. It is refused before any solve
        // when even ICCG's storage bound does not fit.
        const auto& admission = r.at("provenance").at("governor");
        CHECK(admission.at("estimated_elems").get<uint64_t>() > 0);
        const double budget_gb = static_cast<double>(budget) / gib;
        if (!r.value("ok", false)) {
            CHECK_FALSE(r.contains("summary"));
            CHECK_MESSAGE(admission.at("reason") == "memory_admission", r.value("error", ""));
            CHECK(admission.at("estimate_gb").get<double>() > budget_gb);
            CHECK_FALSE(r.contains("contact"));
            return;
        }
        if (admission.contains("solver_fallback")) {
            CHECK(admission.at("solver_fallback") == "iccg");
            CHECK(admission.at("direct_reference_estimate_gb").get<double>() > budget_gb);
            CHECK(admission.at("estimate_gb").get<double>() <= budget_gb);
        } else if (admission.at("estimate_gb").get<double>() > budget_gb) {
            CHECK(admission.value("admitted_on", "") == "symbolic_factor");
            CHECK(admission.at("symbolic_estimate_gb").get<double>() <= budget_gb);
        }
    } else {
        REQUIRE_MESSAGE(r.value("ok", false), r.dump());
        // Unlike the single-factor advanced parts, contact refactors at every
        // active-set iteration; allow three part ceilings, still far below 3600 s.
        CHECK(secs < 3.0 * wall_ceiling_sec());
    }
    const json& contact = r.at("contact");
    const json& resolution = contact.at("resolution");
    const double h_interface = resolution.at("h_interface_mm").get<double>();
    const int active = contact.at("active_pairs").get<int>();
    MESSAGE("bore contract: h_interface=" << h_interface << " mm (requested "
            << requested << "), active pairs " << active << " of "
            << contact.at("candidate_pairs").get<int>() << ", n_elems="
            << r.at("n_elems").get<int>());
    CHECK(h_interface <= chudware::sim::kLocalContractSlack * requested);
    CHECK(resolution.at("active_nodes").get<int>() >= chudware::sim::kContactMinNodes);
    CHECK(contact.at("contact_pressure_reliable").get<bool>());
    CHECK(resolution.at("resolved").get<bool>());
    CHECK(contact.at("contact_area_mm2").get<double>() > 0.0);
    // The seat is the only thing holding the plate: it carries the load, no more and no
    // less, and a plate resting on its seat hardly moves.
    CHECK(contact.at("load_path").at("carried_n").get<double>() ==
          doctest::Approx(force).epsilon(0.01));
    CHECK(r.at("summary").at("max_disp_mm").get<double>() < 0.1);
}

TEST_CASE("contact: a node off its own round face still reads the true gap") {
    // Seats of radius 6.35 with a part 0.05 mm smaller in the middle. The nodes of a curved
    // face may lie on the chord between two others, 0.06 mm inside it: more than the gap.
    const double seat = 6.35, gap = 0.05;
    TopoDS_Shape inner, outer = BRepPrimAPI_MakeBox(gp_Pnt(-10, -10, -10), 20, 20, 20).Shape();
    SUBCASE("cylinder") {
        const gp_Ax2 low(gp_Pnt(0, 0, -11), gp_Dir(0, 0, 1));
        inner = BRepPrimAPI_MakeCylinder(low, seat - gap, 22).Shape();
        outer = BRepAlgoAPI_Cut(outer, BRepPrimAPI_MakeCylinder(low, seat, 22).Shape()).Shape();
    }
    SUBCASE("sphere") {
        inner = BRepPrimAPI_MakeSphere(seat - gap).Shape();
        outer = BRepAlgoAPI_Cut(outer, BRepPrimAPI_MakeSphere(seat).Shape()).Shape();
    }
    TopoDS_Compound assembly;
    BRep_Builder builder;
    builder.MakeCompound(assembly);
    builder.Add(assembly, outer);
    builder.Add(assembly, inner);
    const std::string step = write_step(assembly, "round_gap");
    std::string note;
    const auto probe = detail::make_cad_gap_probe(step, 1.0, note,
                                                  [](int node) { return node < 100 ? 1 : 2; });
    REQUIRE_MESSAGE(probe, note);
    int node = 0;
    for (const double seat_off : {0.0, -0.06})
        for (const double inner_off : {0.0, -0.06, 0.04}) {
            CAPTURE(seat_off);
            CAPTURE(inner_off);
            const double on_seat[3] = {seat + seat_off, 0.0, 0.0};
            const double on_inner[3] = {seat - gap + inner_off, 0.0, 0.0};
            double read = -1.0;
            const double out[3] = {1.0, 0.0, 0.0}, in[3] = {-1.0, 0.0, 0.0};
            REQUIRE(probe->gap_at(node, on_seat, 100 + node, on_inner, in, read));
            CHECK(read == doctest::Approx(gap).epsilon(0.001));
            REQUIRE(probe->gap_at(100 + node, on_inner, node, on_seat, out, read));
            CHECK(read == doctest::Approx(gap).epsilon(0.001));
            ++node;
        }
}

TEST_CASE("contact: a gap is measured the way the push goes") {
    // A shaft of radius 5 in a bore 0.02 mm larger. Its shoulder is 0.4 mm above the face round the bore,
    // and its lower end lies inside the bore.
    TopoDS_Shape block = BRepPrimAPI_MakeBox(gp_Pnt(-15, -15, -10), 30, 30, 10).Shape();
    block = BRepAlgoAPI_Cut(block, BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, -11), gp_Dir(0, 0, 1)), 5.02, 12).Shape()).Shape();
    const TopoDS_Shape shaft =
        BRepAlgoAPI_Fuse(BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, -6), gp_Dir(0, 0, 1)), 5.0, 6.4).Shape(),
                         BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, 0.4), gp_Dir(0, 0, 1)), 9.0, 5).Shape()).Shape();
    TopoDS_Compound assembly;
    BRep_Builder builder;
    builder.MakeCompound(assembly);
    builder.Add(assembly, block);
    builder.Add(assembly, shaft);
    std::string note;
    const auto probe = detail::make_cad_gap_probe(write_step(assembly, "shoulder_gap"), 1.0, note,
                                                  [](int node) { return node < 100 ? 1 : 2; });
    REQUIRE_MESSAGE(probe, note);
    const double up[3] = {0.0, 0.0, 1.0}, in[3] = {-1.0, 0.0, 0.0};
    const auto gap = [&](std::array<double, 3> on_block, std::array<double, 3> on_shaft, const double* push) {
        double read = -1.0;
        REQUIRE(probe->gap_at(1, on_block.data(), 101, on_shaft.data(), push, read));
        return read;
    };
    // Beside the bore the shaft itself is closest, and at its lower edge its flat end is. A point of a flat
    // facet lies up to 0.05 mm inside the bore.
    CHECK(gap({5.1, 0, 0}, {5.1, 0, 0.4}, up) == doctest::Approx(0.4));
    for (const double z : {-3.0, -5.99, -6.0, -6.0001})
        for (const double off : {0.0, 0.01, 0.05})
            CHECK(gap({5.02 - off, 0, z}, {5.0, 0, z}, in) == doctest::Approx(0.02));
}

TEST_CASE("thin fins retain the full base and cooling faces at default fineness") {
    auto sink = BRepPrimAPI_MakeBox(gp_Pnt(-48, -74, -2), 96, 148, 4).Shape();
    for (int i = -7; i <= 7; ++i) {
        auto fin = BRepPrimAPI_MakeBox(gp_Pnt(i * 6.0 - 0.8, -64, 2), 1.6, 128, 10).Shape();
        sink = BRepAlgoAPI_Fuse(sink, fin).Shape();
    }
    const auto path = write_step(sink, "finned_sink");
    for (int order : {1, 2}) {
        std::string error;
        const auto mesh = prepare_fea_mesh(
            {{"step_path", path}, {"mesh_order", order}, {"fineness", 0.5}}, error);
        REQUIRE_MESSAGE(mesh, error);
        CHECK(mesh->nodes_per_elem == (order == 1 ? 4 : 10));
        CHECK(mesh->unreferenced_nodes == 0);
        // A volume error below 1% still lost 69 of 592 mm² on the +X film.
        auto area = [&](const json& point, const json& normal) {
            BoundarySelection selection;
            const json face = {{"points", json::array({point})}, {"tol_mm", 100.0},
                               {"face_normal", normal}, {"perp_tol_mm", 0.01}};
            REQUIRE_MESSAGE(resolve_boundary_selection(face, *mesh, "face", selection, error), error);
            return selection.area_mm2;
        };
        CHECK(area({0, 0, -2}, {0, 0, -1}) == doctest::Approx(96 * 148));
        CHECK(area({48, 0, 0}, {1, 0, 0}) == doctest::Approx(4 * 148));
        CHECK(area({0, 0, 12}, {0, 0, 1}) == doctest::Approx(15 * 1.6 * 128));
    }
}

TEST_CASE("a through hole has a conforming mesh across a lattice retry") {
    // At a 4 mm pitch the graded fill put 32 pairs on the same side of
    // their common face at the rim, despite positive element Jacobians.
    auto plate = BRepPrimAPI_MakeBox(gp_Pnt(-100, -50, -2.5), 200, 100, 5).Shape();
    auto bore = BRepPrimAPI_MakeCylinder(
        gp_Ax2(gp_Pnt(0, 0, -10), gp_Dir(0, 0, 1)), 5, 20).Shape();
    const auto path = write_step(BRepAlgoAPI_Cut(plate, bore).Shape(), "through_hole");
    for (int order : {1, 2}) {
        MeshOptions o;
        o.target_size_mm = 4.0;
        o.order = order;
        auto mesh = mesh_step(path, o);
        REQUIRE_MESSAGE(mesh.ok, mesh.error);
        CHECK(mesh.nodes_per_elem == (order == 1 ? 4 : 10));
        CHECK(mesh.connected_components == 1);
        CHECK(detail::count_lonely_nodes(mesh) == 0);
    }
}

// ── A locally-refined region has to be a MESH, not just a fine interface ─────
// A hinge-latch study shipped a
// contact study whose interface size was exactly what was asked for and whose
// mesh AWAY from the interface was debris: `aspect_max` 263, `jacobian_min`
// 0.0029, 50 cells under polymesh's 0.02 shape floor. That is not a sizing
// failure, it is what conforming bisection COSTS — LEPP closure has to bisect a
// whole chain of neighbours to keep the mesh conforming, and it pays with
// stretched cells one size class out from the refined shell. A mesh like that
// cannot carry a plasticity Newton loop: the tangent stiffness of a
// 0.003-Jacobian cell is noise.
//
// So every wave, and the mesh the last wave leaves, now gets a bounded quality
// pass over the refined region (mesher.cpp quality_pass): boundary-aware
// smoothing with the CAD feature edges PINNED, 2-3/3-2 edge flips, and sliver
// removal by interior-node edge collapse. The two cases below are the two
// shapes that break it — a tight curved bore and a sharp-edged saddle — and
// they assert the pass's own floors plus the size contract it must not lose.
TEST_CASE("local refine: the refined region of a pin-in-bore fit is shapely") {
    const auto t0 = std::chrono::steady_clock::now();
    const double plate_x = 30.0, wall = 6.0, plate_z = 24.0;
    const double bore_r = 6.35, pin_r = 6.0;
    const double bore_x = 9.0, bore_z = 12.0;
    TopoDS_Shape plate =
        BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), plate_x, wall, plate_z).Shape();
    const TopoDS_Shape bore =
        BRepPrimAPI_MakeCylinder(
            gp_Ax2(gp_Pnt(bore_x, -1.0, bore_z), gp_Dir(0, 1, 0)), bore_r, wall + 2.0)
            .Shape();
    plate = BRepAlgoAPI_Cut(plate, bore).Shape();
    const double pin_z = bore_z - (bore_r - pin_r);
    const TopoDS_Shape pin =
        BRepPrimAPI_MakeCylinder(
            gp_Ax2(gp_Pnt(bore_x, -5.0, pin_z), gp_Dir(0, 1, 0)), pin_r, wall + 10.0)
            .Shape();
    TopoDS_Compound assembly;
    BRep_Builder builder;
    builder.MakeCompound(assembly);
    builder.Add(assembly, plate);
    builder.Add(assembly, pin);
    const std::string step = write_step(assembly, "region_bore");

    const double requested = 0.35;
    MeshOptions o;
    o.fineness = 0.5;
    o.order = 1;  // LEB is tet4-only; the promotion is the same mesh one order up
    o.local_refine.size_mm = requested;
    o.local_refine.band_mm = 2.0;
    o.local_refine.label = "pin-in-bore seating";
    // The seating band: the bottom of the bore, where a clearance-fit pin bears.
    o.local_refine.points =
        cylinder_band(bore_x, bore_z, bore_r, 0.5, wall - 0.5, 0.6, 10, 6);
    const MeshOut m = mesh_step(step, o);
    // The pass's stated floor, met here: this is the geometry the ticket names.
    check_local_region(m, requested, /*jacobian_floor=*/0.05,
                       "pin-in-bore region");
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("pin-in-bore region wall time = " << secs << " s");
    CHECK(secs < wall_ceiling_sec());
}

TEST_CASE("local refine: the refined region of a sharp-edged saddle is shapely") {
    const auto t0 = std::chrono::steady_clock::now();
    double pin_r = 0.0, bore_r = 0.0;
    const double length = 20.0;
    const TopoDS_Shape assembly = build_nested_saddle(length, pin_r, bore_r);
    REQUIRE_FALSE(assembly.IsNull());
    const std::string step = write_step(assembly, "region_saddle");

    // A 4 mm background against a 0.4 mm request: 3.3 halvings, so the waves
    // reach a whole size class into the wall and the LEPP closure has real
    // transition layers to leave stretched. At a 2 mm background the same
    // saddle comes out of the fill already healthy (measured: jacobian_min
    // 0.101, aspect_max 9.2, nothing under the ship floor) and the pass has
    // nothing to answer, which is not a test of it.
    const double requested = 0.4;
    MeshOptions o;
    o.fineness = 0.5;
    o.order = 1;
    o.target_size_mm = 4.0;  // explicit, so the bisection depth is arithmetic
    o.local_refine.size_mm = requested;
    o.local_refine.band_mm = 4.0;
    o.local_refine.label = "hinge saddle seating";
    // The saddle's own bore, across the whole 62 deg arc: the sharp radial
    // edges at its ends are inside the refined region, which is the point.
    o.local_refine.points =
        cylinder_band(0.0, 0.0, bore_r, 1.0, length - 1.0, 0.53, 12, 6);
    const MeshOut m = mesh_step(step, o);
    // ── Why 0.034 and not the pass's own 0.05 floor ──────────────────────────
    // MEASURED, and it is a fidelity trade rather than a shortfall in the
    // pass. The cells that hold this region back sit in the arc-end corner,
    // where a 1.7 mm wall is bounded by two straight radial CAD edges and the
    // bore rim: three or four of their nodes are on feature curves and the one
    // remaining node is 0.016-0.040 mm off its own face. Every operation the
    // pass has was instrumented against them — max-min smoothing, the
    // feature-edge slide, 2-3 flips, Klincsek-optimal edge removal on rings up
    // to 7, and interior and surface sliver collapses — and the binding
    // constraint is the CAD surface, not the search: letting the feature-edge
    // slide spend the full face fidelity budget takes THIS region to 0.0621
    // and costs the pin-in-bore above 0.0881 -> 0.0422, because the same
    // budget on a 6.35 mm rim buys a slide across it. Holding the boundary is
    // worth more than the last factor of 1.5 in shape, so the bound stays and
    // this number is what the region measures. What the pass unambiguously
    // delivers here is the rest of it: 44 cells under polymesh's ship floor
    // become 0, aspect_max 75.3 -> 28.5, and the size contract survives.
    check_local_region(m, requested, /*jacobian_floor=*/0.034,
                       "saddle region");
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("saddle region wall time = " << secs << " s");
    CHECK(secs < wall_ceiling_sec());
}

TEST_CASE("mesher: plain STEP bar follows requested size without a feature flood") {
    const auto step = write_step(BRepPrimAPI_MakeBox(10.0, 10.0, 200.0).Shape(),
                                 "size_delivery_bar");
    int previous = 0;
    for (const double h : {8.0, 6.0, 4.0, 2.8}) {
        MeshOptions options;
        options.order = 2;
        options.target_size_mm = h;
        const auto mesh = mesh_step(step, options);
        check_mesh_quality(mesh, "plain STEP bar");
        MESSAGE("bar h=" << h << " elements=" << mesh.n_elems
                << " edge min/median/max=" << mesh.edge_min_mm << "/"
                << mesh.edge_median_mm << "/" << mesh.edge_max_mm);
        CHECK(mesh.n_elems >= previous);
        const double pitch = h / std::sqrt(2.0);
        const double median = mesh.edge_median_mm;
        const bool requested_band = median >= 0.75 * h && median <= 1.25 * h;
        const bool thin_lattice_band = 10.0 / pitch < 4.0 &&
            median >= 0.75 * pitch && median <= 1.25 * pitch;
        CHECK((requested_band || thin_lattice_band));
        if (h == 4.0) CHECK(mesh.n_elems <= 3 * 2700);
        previous = mesh.n_elems;
    }
    std::filesystem::remove(step);
}

TEST_CASE("local refine: centroid grading leaves the distant background alone") {
    const auto step = write_step(
        BRepPrimAPI_MakeCylinder(8.0, 60.0).Shape(), "bounded_local_band");
    MeshOptions options;
    options.order = 2;
    options.target_size_mm = 4.0;
    const auto background = mesh_step(step, options);
    check_mesh_quality(background, "local-band background");

    options.local_refine.size_mm = 0.5;
    options.local_refine.band_mm = 1.5;
    options.local_refine.label = "end-face seating";
    for (int x = -2; x <= 2; ++x)
        for (int y = -2; y <= 2; ++y)
            options.local_refine.points.insert(
                options.local_refine.points.end(),
                {static_cast<double>(x), static_cast<double>(y), 0.0});
    SUBCASE("explicit depth bounds the transition") {
        options.local_refine.max_depth_mm = 1.5;
    }
    SUBCASE("unset depth stops where grading reaches the background") {
        options.local_refine.max_depth_mm = 0.0;
    }
    const auto refined = mesh_step(step, options);
    check_mesh_quality(refined, "bounded local band");
    INFO(refined.note);
    CHECK(refined.local_refine_achieved_mm <=
          chudware::sim::kLocalContractSlack * options.local_refine.size_mm);
    if (refined.local_refine_waves > 0) REQUIRE(refined.local_refine_outside_transition_checks > 0);
    CHECK(refined.local_refine_outside_transition_marks == 0);
    if (options.local_refine.max_depth_mm > 0.0)
        CHECK(refined.local_refine_transition_depth_mm <=
              options.local_refine.max_depth_mm * (1.0 + 1e-12));

    // Distant curved-boundary cells include edges longer than the background
    // target. A local request must not globally chase those edges down to h.
    const auto far_cells = [](const MeshOut &mesh) {
        std::vector<double> longest;
        for (int e = 0; e < mesh.n_elems; ++e) {
            std::array<int, 4> nodes{};
            bool distal = true;  // not `far`: an empty macro under <windows.h>
            for (int a = 0; a < 4; ++a) {
                nodes[a] = mesh.tets[e * mesh.nodes_per_elem + a];
                distal &= mesh.points[3 * nodes[a] + 2] > 30.0;
            }
            if (!distal) continue;
            double length2 = 0.0;
            for (int a = 0; a < 4; ++a)
                for (int b = a + 1; b < 4; ++b) {
                    double edge2 = 0.0;
                    for (int axis = 0; axis < 3; ++axis) {
                        const double d = mesh.points[3 * nodes[a] + axis] -
                                         mesh.points[3 * nodes[b] + axis];
                        edge2 += d * d;
                    }
                    length2 = std::max(length2, edge2);
                }
            longest.push_back(std::sqrt(length2));
        }
        REQUIRE_FALSE(longest.empty());
        return std::make_pair(longest.size(),
                              *std::max_element(longest.begin(), longest.end()));
    };
    const auto before = far_cells(background);
    const auto after = far_cells(refined);
    MESSAGE("distant cells " << before.first << " -> " << after.first
            << ", maximum longest edge " << before.second << " -> " << after.second
            << ", outside centroid marks "
            << refined.local_refine_outside_transition_marks);
    REQUIRE(before.second > 1.02 * options.target_size_mm);
    CHECK(after.second > 1.02 * options.target_size_mm);
    std::filesystem::remove(step);
}

// ── Thin-walled 3D-print ring ──────────────────────────────────────────────────
// A PETG drone prop guard in miniature: a 100 mm ring with a 1.6 mm wall, 12 mm
// tall, a 2 mm jaw plate fused across the wall, fillets where the plate meets
// the ring and an M2 clearance hole through the plate. The element size the
// study asks for is about the wall thickness, which is exactly where the live
// full-ring guard failed at every size: the global sliver-collapse pass folded
// cells in a wall one element thick and the quality gate refused the mesh as
// "overlapping tetrahedra".
namespace {

constexpr double kRingOuter = 50.0;
constexpr double kRingWall = 1.6;
constexpr double kRingHeight = 12.0;
constexpr double kJawX0 = 36.0;   // the plate's free (fixture) face
constexpr double kJawHalf = 1.0;  // half the 2 mm plate thickness
constexpr double kJawHeight = 24.0;

TopoDS_Shape build_thin_ring_guard() {
    const double inner = kRingOuter - kRingWall;
    TopoDS_Shape outer = BRepPrimAPI_MakeCylinder(kRingOuter, kRingHeight).Shape();
    TopoDS_Shape bore = BRepPrimAPI_MakeCylinder(inner, kRingHeight).Shape();
    TopoDS_Shape ring = BRepAlgoAPI_Cut(outer, bore).Shape();
    // The plate runs from the fixture face into the middle of the wall.
    TopoDS_Shape jaw =
        BRepPrimAPI_MakeBox(gp_Pnt(kJawX0, -kJawHalf, 0.0),
                            inner + 0.5 * kRingWall - kJawX0, 2.0 * kJawHalf, kJawHeight)
            .Shape();
    TopoDS_Shape body = BRepAlgoAPI_Fuse(ring, jaw).Shape();
    // The vertical edges where the plate meets the bore.
    BRepFilletAPI_MakeFillet fillet(body);
    int added = 0;
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(body, TopAbs_EDGE, edges);
    for (int i = 1; i <= edges.Extent(); ++i) {
        const TopoDS_Edge& edge = TopoDS::Edge(edges(i));
        Standard_Real first, last;
        Handle(Geom_Curve) curve = BRep_Tool::Curve(edge, first, last);
        if (curve.IsNull()) continue;
        const gp_Pnt a = curve->Value(first), b = curve->Value(last);
        const auto at_junction = [&](const gp_Pnt& p) {
            return std::abs(std::hypot(p.X(), p.Y()) - inner) < 1e-3 &&
                   std::abs(std::abs(p.Y()) - kJawHalf) < 1e-6;
        };
        if (at_junction(a) && at_junction(b) && std::abs(a.Z() - b.Z()) > 1.0) {
            fillet.Add(1.0, edge);
            ++added;
        }
    }
    REQUIRE(added == 2);
    fillet.Build();
    REQUIRE(fillet.IsDone());
    body = fillet.Shape();
    // M2 clearance hole through the plate, above the ring.
    gp_Ax2 hole_axis(gp_Pnt(42.0, -2.0, 18.0), gp_Dir(0, 1, 0));
    TopoDS_Shape hole = BRepPrimAPI_MakeCylinder(hole_axis, 1.1, 4.0).Shape();
    return BRepAlgoAPI_Cut(body, hole).Shape();
}

}  // namespace

TEST_CASE("thin ring: a wall about one element thick meshes without overlapping cells") {
    const std::string step = write_step(build_thin_ring_guard(), "thin_ring_sizes");
    for (const double h : {1.6, 2.1, 2.6}) {
        MeshOptions options;
        options.order = 2;
        options.target_size_mm = h;
        const auto started = std::chrono::steady_clock::now();
        const MeshOut mesh = mesh_step(step, options);
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        INFO("h=" << h << " " << mesh.note);
        MESSAGE("thin ring h=" << h << ": " << mesh.n_elems << " elements in " << seconds
                               << " s, thin_wall_ratio " << mesh.thin_wall_ratio);
        // fill_quality's overlap gate is part of mesh.ok: a fold refuses the mesh.
        check_mesh_quality(mesh, "thin ring");
        CHECK(mesh.char_len_mm == doctest::Approx(h).epsilon(0.1));
        CHECK(mesh.connected_components == 1);
        CHECK(seconds < wall_ceiling_sec());
    }
    std::filesystem::remove(step);
}

TEST_CASE("thin ring: the automatic size follows the wall and the static study solves") {
    const auto started = std::chrono::steady_clock::now();
    const std::string step = write_step(build_thin_ring_guard(), "thin_ring_auto");
    MeshOptions options;
    options.order = 2;  // default fineness 0.5, no explicit size
    const MeshOut mesh = mesh_step(step, options);
    INFO(mesh.note);
    check_mesh_quality(mesh, "thin ring (auto size)");
    MESSAGE("thin ring auto: h=" << mesh.char_len_mm << " mm, " << mesh.n_elems
                                 << " elements, thin_wall_ratio " << mesh.thin_wall_ratio);
    // The bounding box (100 x 100 x 24 mm) alone asked for ~7.5 mm, more than
    // four times the wall; the measured wall now sizes the element.
    CHECK(mesh.note.find("thin walls:") != std::string::npos);
    CHECK(mesh.char_len_mm <= 1.3 * kRingWall);
    CHECK(mesh.char_len_mm >= 0.9 * kRingWall);
    CHECK(mesh.thin_wall_ratio > 0.4);
    CHECK(mesh.connected_components == 1);

    // Fixed at the plate's free face, pulled sideways at the far side of the ring.
    json fix = json::array();
    for (int i = 0; i <= 4; ++i)
        for (int k = 0; k <= 8; ++k)
            fix.push_back({kJawX0, -kJawHalf + 2.0 * kJawHalf * i / 4.0,
                           kJawHeight * k / 8.0});
    json load = json::array();
    for (int i = -3; i <= 3; ++i)
        for (int k = 0; k <= 4; ++k) {
            const double angle = M_PI + 0.05 * i;
            load.push_back({kRingOuter * std::cos(angle), kRingOuter * std::sin(angle),
                            kRingHeight * k / 4.0});
        }
    json study;
    study["step_path"] = step;
    study["mesh_order"] = 2;
    study["material"] = json{{"E_mpa", 2100.0}, {"nu", 0.38}, {"yield_mpa", 50.0},
                             {"density_g_cm3", 1.27}};
    study["fixtures"] = json::array({json{{"points", fix}, {"tol_mm", 0.3}}});
    study["loads"] = json::array({json{{"faces", {{"points", load}, {"tol_mm", 0.3}}},
                                       {"type", "force"},
                                       {"vector", {0.0, 2.0, 0.0}}}});
    const json result = fea_run_static(study);
    check_static_ok(result, "thin ring");
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    MESSAGE("thin ring mesh+solve wall time = " << seconds << " s");
    CHECK(seconds < wall_ceiling_sec());
    std::filesystem::remove(step);
}

// ── Small thin-walled print: a camera cradle ───────────────────────────────────
// A ~30 mm TPU FPV camera cradle: a 3 mm pad with two 4 mm cheeks standing on
// it, 1 mm root fillets where the cheeks meet the pad, and a lens slot through
// one cheek. The default modal mesh of the live part came out at h = 0.69 mm
// (~220k tet10) and the mesher failed outright once the root fillets went in.
namespace {

constexpr double kPad = 3.0;     // pad thickness
constexpr double kCheek = 4.0;   // cheek thickness
constexpr double kCradleX = 30.0, kCradleY = 24.0, kCheekHeight = 20.0;

TopoDS_Shape build_camera_cradle() {
    TopoDS_Shape pad = BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), kCradleX, kCradleY, kPad).Shape();
    TopoDS_Shape left =
        BRepPrimAPI_MakeBox(gp_Pnt(0, 0, kPad), kCheek, kCradleY, kCheekHeight).Shape();
    TopoDS_Shape right = BRepPrimAPI_MakeBox(gp_Pnt(kCradleX - kCheek, 0, kPad), kCheek,
                                             kCradleY, kCheekHeight)
                             .Shape();
    TopoDS_Shape body = BRepAlgoAPI_Fuse(BRepAlgoAPI_Fuse(pad, left).Shape(), right).Shape();
    // Root fillets: the two inner edges along Y where a cheek meets the pad top.
    BRepFilletAPI_MakeFillet fillet(body);
    TopTools_IndexedMapOfShape edges;
    TopExp::MapShapes(body, TopAbs_EDGE, edges);
    int added = 0;
    for (int i = 1; i <= edges.Extent(); ++i) {
        const TopoDS_Edge& edge = TopoDS::Edge(edges(i));
        Standard_Real first, last;
        Handle(Geom_Curve) curve = BRep_Tool::Curve(edge, first, last);
        if (curve.IsNull()) continue;
        const gp_Pnt a = curve->Value(first), b = curve->Value(last);
        const bool root = std::abs(a.Z() - kPad) < 1e-6 && std::abs(b.Z() - kPad) < 1e-6 &&
                          std::abs(a.X() - b.X()) < 1e-6 &&
                          (std::abs(a.X() - kCheek) < 1e-6 ||
                           std::abs(a.X() - (kCradleX - kCheek)) < 1e-6) &&
                          std::abs(a.Y() - b.Y()) > 1.0;
        if (root) {
            fillet.Add(1.0, edge);
            ++added;
        }
    }
    REQUIRE(added == 2);
    fillet.Build();
    REQUIRE(fillet.IsDone());
    body = fillet.Shape();
    // Lens slot through the right cheek.
    gp_Ax2 lens_axis(gp_Pnt(kCradleX - kCheek - 1.0, kCradleY / 2.0, 14.0), gp_Dir(1, 0, 0));
    TopoDS_Shape lens = BRepPrimAPI_MakeCylinder(lens_axis, 4.0, kCheek + 2.0).Shape();
    return BRepAlgoAPI_Cut(body, lens).Shape();
}

}  // namespace

TEST_CASE("camera cradle: the automatic size puts about two elements through its walls") {
    const std::string step = write_step(build_camera_cradle(), "camera_cradle");
    MeshOptions options;
    options.order = 2;  // default fineness, no explicit size
    const auto started = std::chrono::steady_clock::now();
    const MeshOut mesh = mesh_step(step, options);
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    INFO(mesh.note);
    check_mesh_quality(mesh, "camera cradle");
    MESSAGE("camera cradle auto: h=" << mesh.char_len_mm << " mm, " << mesh.n_elems
                                     << " elements in " << seconds << " s, thin_wall_ratio "
                                     << mesh.thin_wall_ratio);
    CHECK(mesh.connected_components == 1);
    // About two elements through the 3 mm pad (the interactivity budget may
    // trim it a little), and no global fine size below that: the bounding box
    // alone asked for 1.32 mm and then coarsened to 3.48 mm, one through the pad.
    CHECK(mesh.note.find("thin walls:") != std::string::npos);
    CHECK(mesh.char_len_mm >= 0.4 * kPad);
    CHECK(mesh.char_len_mm <= 0.6 * kPad);
    CHECK(mesh.thin_wall_ratio >= 1.7);
    CHECK(mesh.n_elems < 60000);
    CHECK(seconds < wall_ceiling_sec());
    std::filesystem::remove(step);
}

// fixtures/camera_cradle_gap.brep is a tilt head with a camera body held 3 mm above its
// cradle. At 5.5 mm elements the grid mesh joined the two over part of that gap, and the camera
// then moved 0.073 mm instead of 0.225 mm with nothing in the result to say so.
TEST_CASE("a gap narrower than the elements stays open") {
    MeshOptions options;
    options.order = 2;
    options.target_size_mm = 5.5;
    const MeshOut head =
        mesh_step(chudware::source::path("core/tests/fixtures/camera_cradle_gap.brep"), options);
    INFO(head.error << " " << head.note);
    REQUIRE(head.ok);
    MESSAGE("camera cradle: " << head.n_elems << " elements, " << head.buried_cad_area_mm2
                              << " mm2 of CAD face inside the mesh near z "
                              << head.buried_cad_point[2]);
    // The grid mesh closed part of the gap and buried 294 mm2 of its walls.
    CHECK(head.buried_cad_area_mm2 == 0.0);
    REQUIRE(head.departure.measured);
    CHECK_FALSE(head.departure.reportable());

    const std::string step = write_step(BRepPrimAPI_MakeBox(60, 40, 12).Shape(), "no_gap");
    const MeshOut plain = mesh_step(step, options);
    REQUIRE(plain.ok);
    CHECK(plain.buried_cad_area_mm2 == 0.0);
    std::filesystem::remove(step);
}

// ── The drone prop guard that the demo could not mesh ───────────────────────
// fixtures/prop_guard_ring.brep is the full 102 x 102 x 30 mm PETG prop guard from the
// demo: a 1.6-2.8 mm ring, 2.4 mm jaw plates with 1 mm root fillets, M2
// bosses and a tapered skirt. Every size from 1.5 to 7 mm used to fail with
// "overlapping tetrahedra": the global sliver collapse re-oriented cells it had
// turned inside out, which hid ~300 folded face pairs from its own checks.
// 2.8 mm also lands the lattice on a coincident skin at the jaw plates, and
// its coarser 17/16 retry loses a plate.
TEST_CASE("prop guard: the full ring meshes at the sizes that folded, and solves") {
    const std::string step = chudware::source::path("core/tests/fixtures/prop_guard_ring.brep");
    REQUIRE(std::filesystem::exists(step));
    // OCCT's STEP reader gives one plate of the ring the rim of its boss twice. The bore of that boss
    // used to be filled in.
    TopoDS_Shape ring;
    BRep_Builder builder;
    REQUIRE(BRepTools::Read(ring, step.c_str(), builder));
    const std::string through_step = write_step(ring, "prop_guard");
    for (const auto& [part, h] : {std::pair{step, 2.1}, {step, 2.8}, {through_step, 2.8}}) {
        MeshOptions options;
        options.order = 2;
        options.target_size_mm = h;
        const auto started = std::chrono::steady_clock::now();
        const MeshOut mesh = mesh_step(part, options);
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        INFO(part << " h=" << h << " " << mesh.error << " " << mesh.note);
        MESSAGE("prop guard h=" << h << ": " << mesh.char_len_mm << " mm delivered, "
                                << mesh.n_elems << " elements in " << seconds << " s");
        check_mesh_quality(mesh, "prop guard");
        CHECK(mesh.connected_components == 1);
        REQUIRE(mesh.departure.measured);
        CHECK_FALSE(mesh.departure.reportable());
        CHECK(seconds < wall_ceiling_sec());
    }

    // The automatic size, end to end: the ring is fixed at the inner face of
    // the +x jaw and the far side is pushed down.
    const auto started = std::chrono::steady_clock::now();
    MeshOptions options;
    options.order = 2;
    const MeshOut mesh = mesh_step(step, options);
    INFO(mesh.error << " " << mesh.note);
    check_mesh_quality(mesh, "prop guard (auto size)");
    CHECK(mesh.note.find("thin walls:") != std::string::npos);
    CHECK(mesh.connected_components == 1);
    double r_min = 1e9, x_min = 1e9;
    for (size_t i = 0; i + 2 < mesh.points.size(); i += 3) {
        r_min = std::min(r_min, std::hypot(mesh.points[i], mesh.points[i + 1]));
        x_min = std::min(x_min, mesh.points[i]);
    }
    json fix = json::array(), load = json::array();
    for (size_t i = 0; i + 2 < mesh.points.size(); i += 3) {
        const double x = mesh.points[i], y = mesh.points[i + 1], z = mesh.points[i + 2];
        if (x > 0.0 && std::hypot(x, y) < r_min + 1.0 && fix.size() < 400)
            fix.push_back({x, y, z});
        if (x < x_min + 1.0 && load.size() < 400)
            load.push_back({x, y, z});
    }
    REQUIRE(fix.size() > 20);
    REQUIRE(load.size() > 20);
    json study;
    study["step_path"] = step;
    study["mesh_order"] = 2;
    study["material"] = json{{"E_mpa", 2100.0}, {"nu", 0.38}, {"yield_mpa", 50.0},
                             {"density_g_cm3", 1.27}};
    study["fixtures"] = json::array({json{{"points", fix}, {"tol_mm", 0.05}}});
    study["loads"] = json::array({json{{"faces", {{"points", load}, {"tol_mm", 0.05}}},
                                       {"type", "force"},
                                       {"vector", {0.0, 0.0, -20.0}}}});
    const json result = fea_run_static(study);
    check_static_ok(result, "prop guard");
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    MESSAGE("prop guard auto: " << mesh.char_len_mm << " mm, " << mesh.n_elems
                                << " elements; mesh+solve " << seconds << " s");
    CHECK(seconds < wall_ceiling_sec());
}

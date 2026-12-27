// Polyhedral-FEA quality regression on a curved STEP body. It pins positive
// Jacobians, bounded shape metrics, and meaningful circumferential resolution
// at product defaults.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

#include "sim/fea_prepare.h"
#include "sim/fea_run.h"
#include "sim/mesher.h"

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <IFSelect_ReturnStatus.hxx>
#include <STEPControl_Writer.hxx>
#include <TopoDS_Shape.hxx>

using namespace chudware::sim;

namespace {

// Cylinder geometry (mm): axis = global Z, base circle centred on the origin (the default
// BRepPrimAPI_MakeCylinder frame), radius R, height H.
constexpr double R = 10.0, H = 40.0;
constexpr double kTwoPi = 6.283185307179586;

std::string write_cylinder(double r, double h, const std::string& name) {
    TopoDS_Shape cyl = BRepPrimAPI_MakeCylinder(r, h).Shape();
    auto p = std::filesystem::temp_directory_path() / name;
    STEPControl_Writer wr;
    REQUIRE(wr.Transfer(cyl, STEPControl_AsIs) == IFSelect_RetDone);
    REQUIRE(wr.Write(p.string().c_str()) == IFSelect_RetDone);
    return p.string();
}

// Count how many of `n_sectors` angular sectors around the cylinder axis (Z) contain at least
// one node on/near the curved wall (radius >= 0.9*r). A faceted "rough" cylinder fills only a
// handful of sectors (one per facet); an even, well-resolved wall fills nearly all of them. The
// axis passes through (0,0), so a node's circumferential angle is atan2(y, x).
int circumferential_sectors(const std::vector<double>& pts, double r, int n_sectors) {
    std::vector<char> hit(static_cast<size_t>(n_sectors), 0);
    const double wall = 0.9 * r;
    for (size_t i = 0; i + 2 < pts.size(); i += 3) {
        const double x = pts[i], y = pts[i + 1];
        const double rad = std::sqrt(x * x + y * y);
        if (rad < wall) continue;  // skip interior / near-axis nodes (angle ill-defined)
        double a = std::atan2(y, x);   // (-pi, pi]
        if (a < 0.0) a += kTwoPi;      // [0, 2pi)
        int b = static_cast<int>(a / kTwoPi * n_sectors);
        if (b < 0) b = 0;
        if (b >= n_sectors) b = n_sectors - 1;
        hit[static_cast<size_t>(b)] = 1;
    }
    int c = 0;
    for (char h : hit) c += h ? 1 : 0;
    return c;
}

}  // namespace

// ── Headline: a cylinder meshes EVENLY at the product-default settings ─────────────────────
TEST_CASE("cylinder meshes evenly with healthy boundary resolution") {
  const std::string step = write_cylinder(R, H, "chudware_mq_cyl.step");

  MeshOptions o;
  o.fineness = 0.5;
  o.order = 1;
  MeshOut m = mesh_step(step, o);
  REQUIRE_MESSAGE(m.ok, m.error);
  CHECK(m.nodes_per_elem == 4);

  // A non-trivial tet count — a "rough" few-element mesh would be orders
  // smaller (a ~20x40 cylinder at 1.4mm elements is tens of thousands of tets;
  // 500 is a floor with huge margin).
  CHECK(m.n_elems > 500);
  CHECK(m.n_nodes > 0);
  CHECK(m.tets.size() == static_cast<size_t>(m.n_elems) * 4);

  // No inverted / degenerate elements; real positive volumes everywhere.
  CHECK(m.jacobian_min > 0.0);
  CHECK(m.min_tet_volume_mm3 > 0.0);

  CHECK(std::isfinite(m.aspect_max));
  CHECK(m.aspect_avg >= 1.0);
  CHECK(m.aspect_avg < 4.0);
  CHECK(m.aspect_max < 20.0);
  CHECK(m.pct_poor < 5.0);

  const int sectors = circumferential_sectors(m.points, R, 36);
  MESSAGE("circumferential sectors filled (of 36) = " << sectors);
  CHECK(sectors >= 24);
}

TEST_CASE("finer sizing increases curved-boundary resolution") {
  const std::string step = write_cylinder(R, H, "chudware_mq_cyl_fine.step");

  MeshOptions coarse;
  coarse.fineness = 0.0;
  coarse.order = 1;
  MeshOptions fine = coarse;
  fine.fineness = 0.8;

  MeshOut coarse_mesh = mesh_step(step, coarse);
  MeshOut fine_mesh = mesh_step(step, fine);
  REQUIRE_MESSAGE(coarse_mesh.ok, coarse_mesh.error);
  REQUIRE_MESSAGE(fine_mesh.ok, fine_mesh.error);

  // Nodes on the bottom circle. Counting filled sectors over the whole height does not tell:
  // the rows of a coarse wall are staggered, so together they fill nearly every sector too.
  const auto rim = [](const MeshOut& mesh) {
    int count = 0;
    for (size_t i = 0; i + 2 < mesh.points.size(); i += 3)
      count += std::abs(mesh.points[i + 2]) < 1e-6 &&
               std::abs(std::hypot(mesh.points[i], mesh.points[i + 1]) - R) < 1e-5;
    return count;
  };
  CHECK(rim(coarse_mesh) >= 12);
  CHECK(rim(fine_mesh) > rim(coarse_mesh));
  CHECK(fine_mesh.n_elems > coarse_mesh.n_elems);
  CHECK(coarse_mesh.jacobian_min > 0.0);
  CHECK(fine_mesh.jacobian_min > 0.0);
}

TEST_CASE("invalid mesh controls fail before STEP parsing") {
    MeshOptions options;
    options.fineness = std::numeric_limits<double>::quiet_NaN();
    MeshOut result = mesh_step("/path/that/must/not/be/read.step", options);
    CHECK_FALSE(result.ok);
    CHECK(result.error.find("fineness") != std::string::npos);

    options = MeshOptions{};
    options.order = 3;
    result = mesh_step("/path/that/must/not/be/read.step", options);
    CHECK_FALSE(result.ok);
    CHECK(result.error.find("order") != std::string::npos);

    options = MeshOptions{};
    options.min_size_mm = 2.0;
    options.max_size_mm = 1.0;
    std::string error;
    CHECK_FALSE(validate_mesh_options(options, error));
    CHECK(error.find("min_size_mm") != std::string::npos);
}

// ── The hanging-fragment dissolve may not delete the domain ────────────────────────────────
// detail::repair_lonely_nodes drops face-connected fragments that touch the rest of the mesh
// at two corners or fewer, because such a fragment rotates about that node or edge at zero
// strain energy. Two bodies fused at a single NODE are two such fragments — each hangs off
// the other by exactly one corner — and the "the fragment IS the mesh" carve-out spares
// neither, so the unguarded rule marked EVERY element and returned an empty mesh: a
// diagnosable mechanism traded for a mesh nobody can solve or read. The repair must refuse,
// leave the mesh byte-identical, and report the mechanism it did not repair.
TEST_CASE("the hanging-fragment dissolve refuses to delete the whole mesh") {
    MeshOut mesh;
    mesh.nodes_per_elem = 4;
    // Two unit tets sharing exactly ONE node (index 3), and nothing else.
    mesh.points = {0.0, 0.0, 0.0,  1.0, 0.0, 0.0,  0.0, 1.0, 0.0,  0.0, 0.0, 1.0,
                   1.0, 0.0, 2.0,  0.0, 1.0, 2.0,  0.0, 0.0, 2.0};
    mesh.tets = {0, 1, 2, 3,  3, 4, 5, 6};
    mesh.n_nodes = 7;
    mesh.n_elems = 2;
    const std::vector<int> before = mesh.tets;

    const int dropped = detail::repair_lonely_nodes(mesh);
    CHECK(dropped == 0);
    CHECK(mesh.tets == before);              // the mesh is returned untouched
    CHECK(mesh.n_elems == 2);
    CHECK(mesh.hanging_elems_dropped == 0);
    CHECK(mesh.dropped_volume_mm3 == 0.0);
    // …and the mechanism is REPORTED, which is what makes the solve refuse and name it.
    CHECK(mesh.lonely_nodes_remaining > 0);
    CHECK(mesh.note.find("dissolve refused") != std::string::npos);
}

TEST_CASE("repair without hanging nodes still removes debris and reports loose tets") {
  MeshOut m;
  // Two cells share a face. A third touches three of their corners but no
  // face. Only the tiny, disconnected fourth cell should be removed.
  m.points = {0, 0, 0,  1, 0, 0,  0, 1, 0,  0, 0, 1,  -1, 0, -1,  -1, -1, 0,
              2, 0, 0,  2.001, 0, 0,  2, .001, 0,  2, 0, .001};
  m.tets = {0, 1, 2, 3,  0, 2, 1, 4,  0, 3, 4, 5,  6, 7, 8, 9};
  const std::vector<std::array<int, 4>> loose = {{0, 3, 4, 5}};
  REQUIRE(detail::count_lonely_nodes(m) == 0);
  CHECK(m.single_element_nodes == 5);
  REQUIRE(detail::repair_lonely_nodes(m) == 0);
  CHECK(m.debris_components_dissolved == 1);
  CHECK(m.debris_elems_dropped == 1);
  CHECK(m.debris_volume_mm3 > 0.0);
  CHECK(m.n_elems == 3);
  CHECK(m.single_element_nodes == 1);
  CHECK(m.loose_tets == loose);

  // A second pass keeps the classification and resets the removal counters.
  const auto kept = m.tets;
  REQUIRE(detail::repair_lonely_nodes(m) == 0);
  CHECK(m.tets == kept);
  CHECK(m.debris_components_dissolved == 0);
  CHECK(m.debris_elems_dropped == 0);
  CHECK(m.debris_volume_mm3 == 0.0);
  CHECK(m.single_element_nodes == 1);
  CHECK(m.loose_tets == loose);
}

TEST_CASE("adjacent tetrahedra must be on opposite sides regardless of winding") {
  MeshOut m;
  m.nodes_per_elem = 4;
  m.points = {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, .25, .25, -.5};
  m.tets = {0, 1, 2, 3, 1, 2, 0, 4};
  REQUIRE(detail::fill_quality(m));
  CHECK(detail::count_lonely_nodes(m) == 0);
  std::swap(m.tets[5], m.tets[7]);
  CHECK(detail::count_lonely_nodes(m) == 0);

  // Both cells still have finite, nonzero volume, but the second now projects
  // into the first. Dropping it would change the domain.
  m.points.back() = .5;
  REQUIRE(detail::fill_quality(m));
  CHECK(detail::count_lonely_nodes(m) == -1);
  CHECK(m.error.find("overlapping tetrahedra") != std::string::npos);
  const auto original = m.tets;
  CHECK(detail::repair_lonely_nodes(m) == -1);
  CHECK(m.tets == original);
}

TEST_CASE("an insulated plate rim preserves the linear temperature field") {
  // Both ends fixed, wall insulated. Inclined boundary triangles at the rim
  // used to double the peak flux even when total heat flow was nearly exact.
  const std::string step = write_cylinder(24.0, 2.0, "chudware_mq_disk.step");
  using nlohmann::json;
  const auto cap = [](double z, double temp) {
    return json{{"points", {{24., 0., z}, {0., 24., z}, {-24., 0., z}, {0., -24., z}}},
                {"tol_mm", 25.}, {"face_normal", {0., 0., z == 0. ? -1. : 1.}},
                {"perp_tol_mm", 1e-6}, {"temp_c", temp}};
  };
  const json study{{"step_path", step}, {"mesh_order", 2}, {"fineness", .6},
                   {"material", {{"k_w_mk", .2}}},
                   {"fixtures", json::array({cap(0., 20.), cap(2., 60.)})},
                   {"loads", json::array()}};
  const json result = fea_run_thermal(study);
  REQUIRE_MESSAGE(result.value("ok", false), result.value("error", ""));
  CHECK(result.at("flux_max_w_m2").get<double>() ==
        doctest::Approx(.2 * (60. - 20.) / .002).epsilon(1e-7));
  CHECK(result.at("mesh_quality").at("quadratic_fallback_elems").get<int>() == 0);
}

TEST_CASE("a swept plate follows a tilted bore and leaves eccentric holes alone") {
  const gp_Pnt p(13., -7., 19.);
  const gp_Dir axis(0., .6, .8);
  const gp_Ax2 base(p, axis);
  const auto disk = BRepPrimAPI_MakeCylinder(base, 12., 2.).Shape();
  for (double offset : {0., 2.}) {
    const gp_Ax2 drill(p.Translated(gp_Vec(offset, -.6, -.8)), axis);
    const auto hole = BRepPrimAPI_MakeCylinder(drill, 4., 4.).Shape();
    const auto shape = BRepAlgoAPI_Cut(disk, hole).Shape();
    const auto path = std::filesystem::temp_directory_path() /
                      (offset == 0 ? "chudware_mq_ring.step" : "chudware_mq_offset.step");
    STEPControl_Writer writer;
    REQUIRE(writer.Transfer(shape, STEPControl_AsIs) == IFSelect_RetDone);
    REQUIRE(writer.Write(path.string().c_str()) == IFSelect_RetDone);
    MeshOptions options;
    options.order = 2;
    options.target_size_mm = 1.6;
    const MeshOut m = mesh_step(path.string(), options);
    REQUIRE_MESSAGE(m.ok, m.error);
    CHECK((m.note.find("swept circular plate") != std::string::npos) == (offset == 0));
    if (offset != 0) continue;
    CHECK(m.connected_components == 1);
    int rim[2][2]{};
    bool outside = false;
    for (int i = 0; i < m.n_nodes; ++i) {
      const double x = m.points[3 * i] - p.X(), y = m.points[3 * i + 1] - p.Y();
      const double z = m.points[3 * i + 2] - p.Z();
      const double r = std::hypot(x, .8 * y - .6 * z);
      const double t = .6 * y + .8 * z;
      if (r < 4 - 1e-6 || r > 12 + 1e-6 || t < -1e-6 || t > 2 + 1e-6) outside = true;
      for (int j = 0; j < 2; ++j)
        for (int k = 0; k < 2; ++k)
          if (std::abs(r - (4 + 8 * j)) < 1e-6 && std::abs(t - 2 * k) < 1e-6)
            ++rim[j][k];
    }
    CHECK_FALSE(outside);
    for (const auto &ring : rim)
      for (int count : ring)
        CHECK(count >= 24);
  }
}

TEST_CASE("pressure covers a tube bore from rim to rim") {
  const auto stock = BRepPrimAPI_MakeCylinder(30., 90.).Shape();
  const auto hole = BRepPrimAPI_MakeCylinder(
      gp_Ax2(gp_Pnt(0, 0, -1), gp_Dir(0, 0, 1)), 15., 92.).Shape();
  const auto path = std::filesystem::temp_directory_path() / "chudware_mq_tube.step";
  STEPControl_Writer writer;
  REQUIRE(writer.Transfer(BRepAlgoAPI_Cut(stock, hole).Shape(), STEPControl_AsIs) ==
          IFSelect_RetDone);
  REQUIRE(writer.Write(path.string().c_str()) == IFSelect_RetDone);

  using nlohmann::json;
  const json bore{
      {"points", {{15., 0., 45.}}}, {"tol_mm", 60.}, {"perp_tol_mm", 1e-5},
      {"surface", {{"type", "cylinder"}, {"radius", 15.},
                   {"origin", {0., 0., 0.}}, {"axis", {0., 0., 1.}}}}};
  // A cut lattice truncated the pressure surface near the end caps. On
  // a quadratic mesh the incomplete wall carried a spurious lateral load.
  for (int order : {1, 2}) {
    const json study{{"step_path", path.string()}, {"mesh_order", order},
                     {"target_size_mm", 9.5}};
    std::string error;
    const auto mesh = prepare_fea_mesh(study, error);
    REQUIRE_MESSAGE(mesh, error);
    BoundarySelection selected;
    REQUIRE_MESSAGE(resolve_boundary_selection(bore, *mesh, "bore", selected, error), error);
    const double exact = kTwoPi * 15 * 90;
    CHECK(std::abs(selected.area_mm2 / exact - 1) < (order == 1 ? .002 : .00001));
    MechanicalLoadVector loads;
    REQUIRE_MESSAGE(resolve_mechanical_load_case(
        json::array({{{"type", "pressure"}, {"faces", bore}, {"magnitude", 20.}}}),
        *mesh, loads, error), error);
    for (double f : loads.resultant_n)
      CHECK(std::abs(f) < 1e-6);
  }
}

TEST_CASE("a flat plate resolves the axial stress at a circular through hole") {
  // Same analytical benchmark and error band as vv_fea_crosscheck.py.
  // At a gross 10 MPa the unbounded-plate reference is 30 MPa. A lattice
  // with a handful of nodes near the rim returned only 20.38 MPa.
  const auto blank =
      BRepPrimAPI_MakeBox(gp_Pnt(-100, -50, -2.5), 200, 100, 5).Shape();
  const auto hole = BRepPrimAPI_MakeCylinder(
      gp_Ax2(gp_Pnt(0, 0, -10), gp_Dir(0, 0, 1)), 5, 20).Shape();
  const auto path = std::filesystem::temp_directory_path() / "chudware_mq_bore.step";
  STEPControl_Writer writer;
  REQUIRE(writer.Transfer(BRepAlgoAPI_Cut(blank, hole).Shape(), STEPControl_AsIs) ==
          IFSelect_RetDone);
  REQUIRE(writer.Write(path.string().c_str()) == IFSelect_RetDone);

  MeshOptions o;
  o.order = 1;
  o.target_size_mm = 6;
  const MeshOut mesh = mesh_step(path.string(), o);
  REQUIRE_MESSAGE(mesh.ok, mesh.error);
  REQUIRE(mesh.connected_components == 1);
  using nlohmann::json;
  const auto end = [](double x) {
    return json{{"points", {{x, -50, -2.5}, {x, 50, -2.5}, {x, 50, 2.5}, {x, -50, 2.5}}},
                {"tol_mm", 51.}, {"face_normal", {x > 0 ? 1. : -1., 0., 0.}},
                {"perp_tol_mm", 1e-6}};
  };
  const json study{
      {"step_path", path.string()}, {"mesh_order", o.order},
      {"target_size_mm", o.target_size_mm},
      {"material", {{"E_mpa", 200000.}, {"nu", .3}, {"yield_mpa", 250.},
                    {"density_g_cm3", 7.85}}},
      {"fixtures", json::array({end(-100)})},
      {"loads", json::array({json{{"type", "force"}, {"faces", end(100)},
                                  {"vector", {5000., 0., 0.}}}})}};
  const auto result = fea_run_static(study);
  REQUIRE_MESSAGE(result.value("ok", false), result.value("error", ""));
  const auto &axial = result.at("stress_xx");
  REQUIRE(axial.size() == static_cast<size_t>(mesh.n_nodes));
  double peak = 0, far_sum = 0;
  int rim_nodes = 0, far_nodes = 0;
  for (int i = 0; i < mesh.n_nodes; ++i) {
    const double x = mesh.points[3 * i], y = mesh.points[3 * i + 1];
    if (std::abs(std::hypot(x, y) - 5) < 1e-6) {
      peak = std::max(peak, axial.at(i).get<double>());
      ++rim_nodes;
    }
    if (std::abs(x) >= 50 && std::abs(x) <= 75) {
      far_sum += axial.at(i).get<double>();
      ++far_nodes;
    }
  }
  REQUIRE(rim_nodes >= 24);
  REQUIRE(far_nodes > 0);
  CHECK(std::abs(peak / 30.0 - 1) < .10);
  CHECK(std::abs(peak / 30.3 - 1) < .10);
  CHECK(std::abs(far_sum / far_nodes / 10.0 - 1) < .01);
}

TEST_CASE("four mounting bores retain their clamped walls under a transverse load") {
  using nlohmann::json;
  auto lid = BRepPrimAPI_MakeBox(gp_Pnt(-30, -20, 0), 60, 40, 2.4).Shape();
  auto supports = json::array();
  for (double x : {-24., 24.})
    for (double y : {-14., 14.}) {
      const auto drill = BRepPrimAPI_MakeCylinder(
          gp_Ax2(gp_Pnt(x, y, -1), gp_Dir(0, 0, 1)), 1.7, 6.).Shape();
      lid = BRepAlgoAPI_Cut(lid, drill).Shape();
      supports.push_back({{"points", {{x + 1.7, y, 1.2}}}, {"tol_mm", 4.}, {"perp_tol_mm", 1e-6},
                          {"surface", {{"type", "cylinder"}, {"radius", 1.7},
                                       {"origin", {x, y, 0.}}, {"axis", {0., 0., 1.}}}}});
    }
  const auto path = std::filesystem::temp_directory_path() / "chudware_mq_mounts.step";
  STEPControl_Writer writer;
  REQUIRE(writer.Transfer(lid, STEPControl_AsIs) == IFSelect_RetDone);
  REQUIRE(writer.Write(path.string().c_str()) == IFSelect_RetDone);
  const json top{{"points", {{0., 0., 2.4}}}, {"tol_mm", 40.},
                 {"face_normal", {0., 0., 1.}}, {"perp_tol_mm", 1e-6}};
  const json study{
      {"step_path", path.string()}, {"mesh_order", 2}, {"target_size_mm", 2.4},
      {"material", {{"E_mpa", 2300.}, {"nu", .35}, {"yield_mpa", 40.}, {"density_g_cm3", 1.04}}},
      {"fixtures", supports},
      {"loads", json::array({json{{"type", "force"}, {"faces", top},
                                  {"vector", {0., 0., -20.}}}})}};
  std::string error;
  const auto mesh = prepare_fea_mesh(study, error);
  REQUIRE_MESSAGE(mesh, error);
  for (const auto &support : supports) {
    BoundarySelection selected;
    REQUIRE_MESSAGE(resolve_boundary_selection(support, *mesh, "mount", selected, error), error);
    const double area = kTwoPi * 1.7 * 2.4;
    CHECK(std::abs(selected.area_mm2 / area - 1) < 1e-5);
  }
  const auto result = fea_run_static(study);
  REQUIRE_MESSAGE(result.value("ok", false), result.value("error", ""));
  // Independently meshed quarter model, fully integrated C3D20 bricks.
  // 48 and 64 elements around the bore gave 0.049033 and 0.049077 mm.
  const double deflection = result.at("summary").at("max_disp_mm").get<double>();
  CHECK(std::abs(deflection / .049077 - 1) < .01);
}

TEST_CASE("a sparse pattern keeps its undrilled corner and a partial hole keeps its floor") {
  const gp_Ax2 frame(gp_Pnt(25, -97, 60), gp_Dir(2, -3, 6), gp_Dir(3, 2, 0));
  const gp_Vec x(frame.XDirection()), y(frame.YDirection()), z(frame.Direction());
  for (bool blind : {false, true}) {
    auto plate = BRepPrimAPI_MakeBox(frame, 72., 48., 3.).Shape();
    for (double u : {8., 60.})
      for (double v : {10., 39.}) {
        if (u == 60. && v == 39.) continue;
        const auto a = frame.Location().Translated(u * x + v * y - z);
        const double length = blind && u == 8. && v == 10. ? 2.5 : 5.;
        const auto cut = BRepPrimAPI_MakeCylinder(
            gp_Ax2(a, frame.Direction(), frame.XDirection()), 3., length).Shape();
        plate = BRepAlgoAPI_Cut(plate, cut).Shape();
      }
    const auto path = std::filesystem::temp_directory_path() /
                      (blind ? "chudware_mq_mixed.step" : "chudware_mq_sparse.step");
    STEPControl_Writer writer;
    REQUIRE(writer.Transfer(plate, STEPControl_AsIs) == IFSelect_RetDone);
    REQUIRE(writer.Write(path.string().c_str()) == IFSelect_RetDone);
    MeshOptions o;
    o.order = 2;
    o.target_size_mm = 3.;
    const auto mesh = mesh_step(path.string(), o);
    REQUIRE_MESSAGE(mesh.ok, mesh.error);
    CHECK((mesh.note.find("swept rectangular plate") != std::string::npos) == !blind);
    CHECK(mesh.connected_components == 1);
    CHECK(mesh.jacobian_min > 0);
    double absent = 1e9, first = 1e9;
    for (int i = 0; i < mesh.n_nodes; ++i) {
      const auto *p = &mesh.points[3 * i];
      const gp_Vec d(frame.Location(), gp_Pnt(p[0], p[1], p[2]));
      absent = std::min(absent, std::hypot(d.Dot(x) - 60, d.Dot(y) - 39));
      first = std::min(first, std::hypot(d.Dot(x) - 8, d.Dot(y) - 10));
    }
    CHECK(absent < 2.);
    if (blind)
      CHECK(first < 2.);
    else
      CHECK(first == doctest::Approx(3.).epsilon(1e-6));
  }
}

TEST_CASE("an offset bore follows the tilted plate and a blind cut keeps its floor") {
  const gp_Ax2 frame(gp_Pnt(-197.784, 377.48, -220.52), gp_Dir(2, -3, 6),
                     gp_Dir(3, 2, 0));
  const gp_Vec x(frame.XDirection()), y(frame.YDirection()), z(frame.Direction());
  const auto blank = BRepPrimAPI_MakeBox(frame, 96, 60, 4).Shape();
  const auto axis = frame.Location().Translated(21.3 * x + 14.6 * y);
  for (bool blind : {false, true}) {
    const auto drill = BRepPrimAPI_MakeCylinder(
        gp_Ax2(axis.Translated(-z), frame.Direction(), frame.XDirection()),
        5, blind ? 3 : 6).Shape();
    const auto file = std::filesystem::temp_directory_path() /
                      (blind ? "chudware_mq_blind.step" : "chudware_mq_tilt.step");
    STEPControl_Writer writer;
    REQUIRE(writer.Transfer(BRepAlgoAPI_Cut(blank, drill).Shape(), STEPControl_AsIs) ==
            IFSelect_RetDone);
    REQUIRE(writer.Write(file.string().c_str()) == IFSelect_RetDone);
    MeshOptions o;
    o.order = 2;
    o.target_size_mm = 3.5;
    const MeshOut mesh = mesh_step(file.string(), o);
    REQUIRE_MESSAGE(mesh.ok, mesh.error);
    const bool swept = mesh.note.find("swept rectangular plate") != std::string::npos;
    CHECK(swept == !blind);
    double min_r = 1e9;
    int low = 0, high = 0;
    for (int i = 0; i < mesh.n_nodes; ++i) {
      const auto *p = &mesh.points[3 * i];
      const gp_Vec delta(axis, gp_Pnt(p[0], p[1], p[2]));
      const double r = std::hypot(delta.Dot(x), delta.Dot(y));
      min_r = std::min(min_r, r);
      if (std::abs(r - 5) > 1e-6) continue;
      if (std::abs(delta.Dot(z)) < 1e-6) ++low;
      if (std::abs(delta.Dot(z) - 4) < 1e-6) ++high;
    }
    if (blind) {
      CHECK(min_r < 4);
    } else {
      CHECK(min_r == doctest::Approx(5.0).epsilon(1e-6));
      CHECK(low >= 48);
      CHECK(high >= 48);
    }
  }
}

TEST_CASE("a quadratic edge can turn inside out beyond every Gauss point") {
  MeshOut m;
  m.nodes_per_elem = 10;
  m.points = {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1,
              .76, 0, 0, .5, .5, 0, 0, .5, 0, 0, 0, .5, 0, .5, .5, .5, 0, .5};
  m.tets = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
  // det J = 1 + 1.04 (L0 - L1): above 0.53 at all integration points,
  // but -0.04 at the second corner.
  CHECK_FALSE(detail::fill_quality(m));
  CHECK(m.error.find("Jacobian") != std::string::npos);
  REQUIRE(detail::repair_folded_quadratic(m) == 1);
  CHECK(m.points[12] == doctest::Approx(.5));
  CHECK(detail::fill_quality(m));
  CHECK(detail::repair_folded_quadratic(m) == 0);

  // Preserve a safe curved edge, for either corner winding.
  m.points[13] = -.05;
  REQUIRE(detail::fill_quality(m));
  std::swap(m.tets[1], m.tets[2]);
  std::swap(m.tets[4], m.tets[6]);
  std::swap(m.tets[8], m.tets[9]);
  CHECK(detail::fill_quality(m));
  CHECK(detail::repair_folded_quadratic(m) == 0);
  CHECK(m.points[13] == doctest::Approx(-.05));
}

TEST_CASE("a shared face can have at most two owners") {
  MeshOut m;
  m.nodes_per_elem = 4;
  m.points = {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, .25, .25, -.5, 0, 0, -2};
  m.tets = {0, 1, 2, 3, 0, 2, 1, 4, 0, 2, 1, 5};
  REQUIRE(detail::fill_quality(m));
  CHECK(detail::count_lonely_nodes(m) == -1);
  CHECK(m.error.find("more than two") != std::string::npos);
}

// ── Loaded-area check (#78) ──────────────────────────────────────────────────────────
// A 1-D wall (20 x 10 x 10 mm, Kuhn tets) held at 100 C on x=0 and cooled by a film on
// x=20. The faceset states the CAD area of the cooled face. When it matches the mesh, the
// film is applied as given; when the mesh covers only part of the CAD face, h is scaled so
// h*A matches the CAD face, and the reply reports and warns; a mesh that covers too little
// of the face is refused.
TEST_CASE("steady thermal rescales a film to the CAD area of the loaded face") {
  using nlohmann::json;
  const double L = 20.0, W = 10.0;
  const int nx = 8, ny = 4, nz = 4;
  json pts = json::array(), tets = json::array(), hot = json::array(), cold = json::array();
  auto nid = [&](int i, int j, int k) { return (i * (ny + 1) + j) * (nz + 1) + k; };
  for (int i = 0; i <= nx; ++i)
    for (int j = 0; j <= ny; ++j)
      for (int k = 0; k <= nz; ++k) {
        const json p = {L * i / nx, W * j / ny, W * k / nz};
        for (const auto& c : p) pts.push_back(c);
        if (i == 0) hot.push_back(p);
        if (i == nx) cold.push_back(p);
      }
  const int paths[6][4][3] = {
      {{0,0,0},{1,0,0},{1,1,0},{1,1,1}}, {{0,0,0},{1,0,0},{1,0,1},{1,1,1}},
      {{0,0,0},{0,1,0},{1,1,0},{1,1,1}}, {{0,0,0},{0,1,0},{0,1,1},{1,1,1}},
      {{0,0,0},{0,0,1},{1,0,1},{1,1,1}}, {{0,0,0},{0,0,1},{0,1,1},{1,1,1}}};
  for (int ci = 0; ci < nx; ++ci)
    for (int cj = 0; cj < ny; ++cj)
      for (int ck = 0; ck < nz; ++ck)
        for (const auto& path : paths)
          for (const auto& d : path) tets.push_back(nid(ci + d[0], cj + d[1], ck + d[2]));
  const double k = 20.0, h = 500.0, t_hot = 100.0, t_amb = 20.0;
  auto run = [&](double cad_area, double h_given) {
    json cold_faces = {{"points", cold}, {"tol_mm", 1e-6}};
    if (cad_area > 0.0) cold_faces["cad_area_mm2"] = cad_area;
    const json study{
        {"points", pts}, {"tets", tets}, {"nodes_per_elem", 4},
        {"material", {{"k_w_mk", k}}},
        {"fixtures", json::array({{{"points", hot}, {"tol_mm", 1e-6}, {"temp_c", t_hot}}})},
        {"loads", json::array({{{"faces", cold_faces}, {"type", "convection"},
                                {"h", h_given}, {"t_amb_c", t_amb}}})}};
    return fea_run_thermal(study);
  };
  // Series resistance per unit area: T_cold = T_amb + q/h_eff.
  auto cold_face_temp = [&](double h_eff) {
    const double q = (t_hot - t_amb) / (L / 1000.0 / k + 1.0 / h_eff);
    return t_amb + q / h_eff;
  };
  const double mesh_area = W * W;

  const json exact = run(mesh_area, h);
  REQUIRE_MESSAGE(exact.value("ok", false), exact.dump());
  CHECK(exact.at("temperature_min_c").get<double>() ==
        doctest::Approx(cold_face_temp(h)).epsilon(1e-6));
  CHECK(exact.at("mesh_quality").at("load_area").at(0).at("load_scale").get<double>() == 1.0);
  CHECK_FALSE(exact.contains("warnings"));

  // The CAD face is 10 % larger than what the mesh carries: h scales by 1.1.
  const json short_mesh = run(1.1 * mesh_area, h);
  REQUIRE_MESSAGE(short_mesh.value("ok", false), short_mesh.dump());
  const json& check = short_mesh.at("mesh_quality").at("load_area").at(0);
  CHECK(check.at("coverage").get<double>() == doctest::Approx(1.0 / 1.1).epsilon(1e-4));
  CHECK(check.at("load_scale").get<double>() == doctest::Approx(1.1).epsilon(1e-5));
  CHECK(short_mesh.at("temperature_min_c").get<double>() ==
        doctest::Approx(cold_face_temp(1.1 * h)).epsilon(1e-6));
  REQUIRE(short_mesh.contains("warnings"));
  CHECK(short_mesh.at("warnings").at(0).get<std::string>() ==
        "Load 1: the mesh covers 90.9 % of the CAD face, so the heat transfer coefficient was "
        "scaled by 1.100 to keep the total. A smaller element size follows the face more closely.");
  // The summary keeps the requested h and names the scale.
  CHECK(short_mesh.at("flux_summary").at(0).at("h_w_m2k").get<double>() ==
        doctest::Approx(h).epsilon(1e-12));

  CHECK(check.at("reliable").get<bool>());
  CHECK_FALSE(short_mesh.at("mesh_quality").contains("load_area_unreliable"));

  // Half the face meshed (#78's mirror-plane fin read 48.8 %): still scaled to the CAD
  // total, but flagged as unreliable, first in the warnings, naming coverage and remedy.
  const json half_mesh = run(2.0 * mesh_area, h);
  REQUIRE_MESSAGE(half_mesh.value("ok", false), half_mesh.dump());
  const json& half = half_mesh.at("mesh_quality").at("load_area").at(0);
  CHECK(half.at("load_scale").get<double>() == doctest::Approx(2.0).epsilon(1e-5));
  CHECK_FALSE(half.at("reliable").get<bool>());
  CHECK(half_mesh.at("mesh_quality").at("load_area_unreliable").get<int>() == 1);
  const std::string loud = half_mesh.at("warnings").at(0).get<std::string>();
  CHECK(loud ==
        "Temperatures near load 1 are not reliable: the mesh covers 50.0 % of the CAD face, so it "
        "has the wrong shape there. The heat transfer coefficient was scaled by 2.000 to keep the "
        "total. Run again with a smaller element size.");

  // Under a quarter of the face meshed: refused, naming the remedy.
  const json refused = run(5.0 * mesh_area, h);
  CHECK_FALSE(refused.value("ok", true));
  CHECK(refused.value("error", "").find("under load 1 is 20.0%") != std::string::npos);
  CHECK(refused.value("error", "").find("cannot represent the loaded face") != std::string::npos);
  CHECK(refused.value("error", "").find("mesh_size_mm") != std::string::npos);

  // No CAD area (an inline faceset): no check, the film is applied as given.
  const json unchecked = run(0.0, h);
  REQUIRE_MESSAGE(unchecked.value("ok", false), unchecked.dump());
  CHECK_FALSE(unchecked.at("mesh_quality").contains("load_area"));
}

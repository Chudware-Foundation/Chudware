// Thin-wall tet10 regression: a graded quadratic mesh on a tube whose wall is
// thinner than the element size must still SOLVE.
//
// Live defect (a vehicle tube frame, release case): an explicit sizes_mm ladder on a
// O60.325 x 4.000 mm wall tube refused with
//   "fea_static: invalid or folded quadratic boundary face"
// so the release evidence had to be produced at tet4 — a stiff, lower-bound
// displacement. Cause: promote_to_quadratic + project_quadratic_boundary_mids
// pushes each free-surface mid-edge node onto the exact BRep, and when the
// element size is comparable to the wall thickness / curvature radius that
// projection folds a handful of elements (sign-changing quadratic Jacobian, or a
// reversed tri6 face the consistent-load quadrature then refuses).
//
// The fix is element-local: detail::repair_folded_quadratic reverts ONLY the
// folded elements' mid nodes to their straight-edge midpoints and reports the
// count as mesh_quality.quadratic_fallback_elems. Nothing downgrades the mesh.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <IFSelect_ReturnStatus.hxx>
#include <STEPControl_Writer.hxx>
#include <gp_Ax2.hxx>
#include <gp_Dir.hxx>
#include <gp_Pnt.hxx>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "sim/fea_run.h"
#include "sim/fea_static.h"
#include "sim/mesher.h"

using namespace chudware::sim;
using nlohmann::json;

namespace {

// The real tube-frame section: O60.325 mm OD, 4.000 mm wall.
constexpr double kOuterRadius = 60.325 / 2.0;
constexpr double kWall = 4.0;
constexpr double kInnerRadius = kOuterRadius - kWall;
constexpr double kLength = 120.0;
// Deliberately coarser than the wall: this is the regime the projection folds.
constexpr double kTargetSize = 6.0;

std::string write_tube_step(double outer_radius = kOuterRadius, double wall = kWall, double length = kLength) {
  const TopoDS_Shape outer =
      BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1)),
                               outer_radius, length)
          .Shape();
  const TopoDS_Shape bore =
      BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, -1.0), gp_Dir(0, 0, 1)),
                               outer_radius - wall, length + 2.0)
          .Shape();
  const TopoDS_Shape tube = BRepAlgoAPI_Cut(outer, bore).Shape();
  const auto path =
      std::filesystem::temp_directory_path() / "chudware_tet10_thin_tube.step";
  STEPControl_Writer writer;
  REQUIRE(writer.Transfer(tube, STEPControl_AsIs) == IFSelect_RetDone);
  REQUIRE(writer.Write(path.string().c_str()) == IFSelect_RetDone);
  return path.string();
}

// Sample the annular end face densely enough that the geometric faceset pick
// lands on every ring node at this element size.
json ring_samples(double z) {
  json points = json::array();
  for (int a = 0; a < 72; ++a) {
    const double theta = 2.0 * M_PI * a / 72.0;
    for (int i = 0; i <= 4; ++i) {
      const double r = kInnerRadius + kWall * i / 4.0;
      points.push_back({r * std::cos(theta), r * std::sin(theta), z});
    }
  }
  return points;
}

} // namespace

TEST_CASE("tet10 survives mid-edge projection on a 4 mm tube wall") {
  const std::string step = write_tube_step();

  MeshOptions options;
  options.order = 2;
  options.target_size_mm = kTargetSize;
  const MeshOut mesh = mesh_step(step, options);
  REQUIRE_MESSAGE(mesh.ok, mesh.error);
  CHECK(mesh.nodes_per_elem == 10);
  // This wall folded elements while the mesh was filled from a grid. The mesh that starts from
  // the edges of the part folds none here. test_mesh_quality.cpp checks the fallback itself.
  CHECK(mesh.quadratic_fallback_elems < mesh.n_elems / 100);

  MESSAGE("thin-wall tet10: n_elems=" << mesh.n_elems << " quadratic_fallback_elems="
                                      << mesh.quadratic_fallback_elems);
  constexpr double force = 5000.0;  // N, axial
  const json study{
      {"step_path", step},
      {"mesh_order", 2},
      {"target_size_mm", kTargetSize},
      {"material",
       {{"E_mpa", 68900.0},
        {"nu", 0.33},
        {"yield_mpa", 276.0},
        {"density_g_cm3", 2.7}}},
      {"fixtures",
       json::array({json{{"points", ring_samples(0.0)}, {"tol_mm", 1.5}}})},
      {"loads", json::array({json{
                    {"faces", {{"points", ring_samples(kLength)}, {"tol_mm", 1.5}}},
                    {"type", "force"},
                    {"vector", {0.0, 0.0, -force}}}})}};

  const json result = fea_run_static(study);
  REQUIRE_MESSAGE(result.value("ok", false), result.dump());

  const json& quality = result.at("mesh_quality");
  CHECK(quality.at("order").get<int>() == 2);
  CHECK(quality.at("quadratic_fallback_elems").get<int>() ==
        mesh.quadratic_fallback_elems);
  // The solve is only evidence if it balances: reaction must return the load.
  // applied/reaction_force_n are 3-vectors in N.
  const json& reactions = result.at("reactions");
  const auto magnitude = [](const json& v) {
    double sum = 0.0;
    for (const auto& c : v) sum += c.get<double>() * c.get<double>();
    return std::sqrt(sum);
  };
  CHECK(magnitude(reactions.at("applied_force_n")) ==
        doctest::Approx(force).epsilon(0.01));
  CHECK(magnitude(reactions.at("reaction_force_n")) ==
        doctest::Approx(force).epsilon(0.02));
  CHECK(reactions.at("equilibrium_error_pct").get<double>() < 2.0);

  // Axial compression of a tube: delta = F*L/(A*E). A fallback mesh is still a
  // quadratic mesh, so it must stay in the analytic band rather than reading
  // like the stiff tet4 lower bound.
  const double area =
      M_PI * (kOuterRadius * kOuterRadius - kInnerRadius * kInnerRadius);
  const double expected = force * kLength / (area * 68900.0);
  const double displacement = result["summary"]["max_disp_mm"].get<double>();
  CHECK(displacement > 0.0);
  CHECK(displacement == doctest::Approx(expected).epsilon(0.03));
}

// Flügge, Stresses in Shells: a long tube under pressure p widens by w = p R^2 / (E t) away from its ends. Clamped at z = 0
// it bends there, and the wall follows w (1 - e^(-b z) (cos b z + sin b z)) with b^4 = 3 (1 - nu^2) / (R t)^2.
TEST_CASE("a tube with a wall far thinner than its elements bends at a clamp as shell theory says") {
  constexpr double E = 2e5, nu = 0.3, p = 0.1, length = 60.0;
  // The error falls with the square of the element size: 2.2 % at 3 mm, 1.0 % at 2 mm, 0.5 % at 1.4 mm (181,440 elements).
  for (const auto [wall, size, allowed] : {std::array{2.0, 5.0, 0.015}, std::array{0.5, 3.0, 0.025},
                                           std::array{0.5, 2.0, 0.0125}, std::array{0.2, 1.8, 0.025}}) {
    CAPTURE(wall);
    const double outer = 100.0 + wall / 2, inner = 100.0 - wall / 2;
    MeshOptions options;
    options.order = 2;
    options.target_size_mm = size;
    const std::string step = write_tube_step(outer, wall, length);
    const MeshOut mesh = mesh_step(step, options);
    std::filesystem::remove(step);
    REQUIRE_MESSAGE(mesh.ok, mesh.error);
    CHECK_MESSAGE(mesh.note.find("rings fitted to a thin round wall") != std::string::npos, mesh.note);
    REQUIRE(mesh.nodes_per_elem == 10);

    const auto& x = mesh.points;
    const auto radius = [&](int n) { return std::hypot(x[3 * n], x[3 * n + 1]); };
    std::vector<int> held;
    double lowest = 1e30, highest = 0.0;
    for (int n = 0; n < static_cast<int>(x.size() / 3); ++n) {
      lowest = std::min(lowest, radius(n));
      highest = std::max(highest, radius(n));
      if (std::abs(x[3 * n + 2]) < 1e-6) held.push_back(n);
    }
    CHECK(lowest > inner - 0.065 * wall);  // a side between two nodes of the bore, left straight
    CHECK(highest < outer + 1e-6);
    // An even pressure on a six-node triangle pushes on its middle nodes alone, a third each.
    std::vector<double> forces(x.size(), 0.0);
    constexpr int faces[4][6] = {{0, 1, 2, 4, 5, 6}, {0, 1, 3, 4, 9, 7}, {1, 2, 3, 5, 8, 9}, {0, 2, 3, 6, 8, 7}};
    double area = 0.0, farthest = 0.0;
    for (std::size_t e = 0; e < mesh.tets.size(); e += 10)
      for (const auto& face : faces) {
        const int a = mesh.tets[e + face[0]], b = mesh.tets[e + face[1]], c = mesh.tets[e + face[2]];
        if (std::max({radius(a), radius(b), radius(c)}) > inner + 1e-6) continue;
        const double u[3] = {x[3 * b] - x[3 * a], x[3 * b + 1] - x[3 * a + 1], x[3 * b + 2] - x[3 * a + 2]};
        const double v[3] = {x[3 * c] - x[3 * a], x[3 * c + 1] - x[3 * a + 1], x[3 * c + 2] - x[3 * a + 2]};
        const double one = 0.5 * std::hypot(u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]);
        area += one;
        for (int i = 3; i < 6; ++i) {
          const int n = mesh.tets[e + face[i]];
          farthest = std::max(farthest, radius(n));
          for (int d = 0; d < 2; ++d) forces[3 * n + d] += p * one / 3.0 * x[3 * n + d] / radius(n);
        }
      }
    REQUIRE(farthest < inner + 1e-6);  // every loaded node is on the bore
    REQUIRE(area == doctest::Approx(2 * M_PI * inner * length).epsilon(0.002));  // the whole bore, and nothing else

    const FeaStaticResult out = fea_static_solve(x, mesh.tets, E, nu, 1e3, held, forces, 10);
    REQUIRE_MESSAGE(out.ok, out.error);
    double off = 0.0, where = 0.0;
    const double wide = p * inner * 100.0 / (E * wall), bend = std::pow(3 * (1 - nu * nu), 0.25) / std::sqrt(100.0 * wall);
    for (std::size_t n = 0; n < x.size() / 3; ++n) {
      const int i = static_cast<int>(n);
      const double z = bend * x[3 * n + 2];
      const double moved = (out.displacement[3 * n] * x[3 * n] + out.displacement[3 * n + 1] * x[3 * n + 1]) / radius(i);
      if (const double o = std::abs(moved / wide - (1 - std::exp(-z) * (std::cos(z) + std::sin(z)))); o > off) off = o, where = z;
    }
    MESSAGE("wall " << wall << " mm, " << mesh.tets.size() / 10 << " elements: at most " << 100 * off << " % of the widening off, at bz = " << where);
    CHECK(off < allowed);
  }
}

TEST_CASE("a very thin tube with a flange gets rings of elements too") {
  constexpr double wall = 0.25, bore = 100.0, height = 40.0, rim = 108.0, thick = 6.0;
  const auto rod = [](double x, double radius, double low, double high) {
    return BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(x, 0, low), gp_Dir(0, 0, 1)), radius, high - low).Shape();
  };
  const auto write = [](const TopoDS_Shape& shape) {
    const auto path = std::filesystem::temp_directory_path() / "chudware_thin_flanged_tube.step";
    STEPControl_Writer writer;
    REQUIRE(writer.Transfer(shape, STEPControl_AsIs) == IFSelect_RetDone);
    REQUIRE(writer.Write(path.string().c_str()) == IFSelect_RetDone);
    return path.string();
  };
  const TopoDS_Shape outside = BRepAlgoAPI_Fuse(rod(0, bore + wall, 0, height), rod(0, rim, 0, thick)).Shape();
  MeshOptions options;
  options.order = 2;
  options.inner_corner_ratio = 4.0;
  const MeshOut mesh = mesh_step(write(BRepAlgoAPI_Cut(outside, rod(0, bore, -1, height + 1)).Shape()), options);
  REQUIRE_MESSAGE(mesh.ok, mesh.error);
  CHECK_MESSAGE(mesh.note.find("rings fitted to a thin round wall") != std::string::npos, mesh.note);
  CHECK(mesh.connected_components == 1);
  // Finer elements beside the flange once stood up to half a wall away from it, and the thinned wall buckled far too soon.
  double off = 0.0, lowest = height;
  for (std::size_t e = 0; e < mesh.tets.size(); e += 10)
    for (int i = 0; i < 4; ++i) {
      const double* p = &mesh.points[3 * mesh.tets[e + i]];
      if (p[2] < thick + 1e-6) continue;
      const double r = std::hypot(p[0], p[1]);
      off = std::max(off, std::min(std::abs(r - bore), std::abs(r - bore - wall)));
      lowest = std::min(lowest, p[2] - thick);
    }
  CHECK(off < 1e-9);
  CHECK(lowest < 0.5);  // the layers get thinner towards the flange
  double volume = 0.0;
  for (std::size_t e = 0; e < mesh.tets.size(); e += 10) {
    const double* p[4];
    for (int i = 0; i < 4; ++i) p[i] = &mesh.points[3 * mesh.tets[e + i]];
    double a[3], b[3], c[3];
    for (int d = 0; d < 3; ++d) a[d] = p[1][d] - p[0][d], b[d] = p[2][d] - p[0][d], c[d] = p[3][d] - p[0][d];
    volume += std::abs(a[0] * (b[1] * c[2] - b[2] * c[1]) - a[1] * (b[0] * c[2] - b[2] * c[0]) + a[2] * (b[0] * c[1] - b[1] * c[0])) / 6.0;
  }
  const double exact = M_PI * ((rim * rim - bore * bore) * thick + (std::pow(bore + wall, 2) - bore * bore) * (height - thick));
  CHECK(volume == doctest::Approx(exact).epsilon(5e-4));
}

TEST_CASE("finer elements beside a flange stay on a round wall") {
  constexpr double wall = 2.0, bore = 100.0, height = 60.0, thick = 8.0;
  const auto rod = [](double radius, double low, double high) {
    return BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0, 0, low), gp_Dir(0, 0, 1)), radius, high - low).Shape();
  };
  const TopoDS_Shape solid = BRepAlgoAPI_Cut(BRepAlgoAPI_Fuse(rod(bore + wall, 0, height), rod(bore + 12, 0, thick)).Shape(), rod(bore, -1, height + 1)).Shape();
  const auto path = std::filesystem::temp_directory_path() / "chudware_flanged_tube.step";
  STEPControl_Writer writer;
  REQUIRE(writer.Transfer(solid, STEPControl_AsIs) == IFSelect_RetDone);
  REQUIRE(writer.Write(path.string().c_str()) == IFSelect_RetDone);
  MeshOptions options;
  options.order = 2;
  options.inner_corner_ratio = 4.0;
  const MeshOut mesh = mesh_step(path.string(), options);
  std::filesystem::remove(path);
  REQUIRE_MESSAGE(mesh.ok, mesh.error);
  CHECK(mesh.note.find("rings fitted") == std::string::npos);
  CHECK_MESSAGE(mesh.note.find("times smaller beside sharp inner corners") != std::string::npos, mesh.note);
  std::map<std::array<int, 3>, int> faces;
  for (std::size_t e = 0; e < mesh.tets.size(); e += 10)
    for (int skip = 0; skip < 4; ++skip) {
      std::array<int, 3> face{};
      for (int i = 0, j = 0; i < 4; ++i)
        if (i != skip) face[j++] = mesh.tets[e + i];
      std::sort(face.begin(), face.end());
      ++faces[face];
    }
  double off = 0.0;
  for (const auto& [face, count] : faces)
    for (const int n : face) {
      const double* p = &mesh.points[3 * n];
      const double r = std::hypot(p[0], p[1]);
      if (count == 1 && p[2] > thick + 1e-6 && p[2] < height - 1e-6) off = std::max(off, std::min(std::abs(r - bore), std::abs(r - bore - wall)));
    }
  MESSAGE("farthest node from the wall: " << off << " mm, " << mesh.tets.size() / 10 << " elements");
  CHECK(off < 1e-3);
}

TEST_CASE("a size given by hand makes the same mesh of a thin tube however much memory is free") {
  const auto elements = [](const char* gigabytes) {
#ifdef _WIN32
    _putenv_s("CHUDWARE_MEM_CAP_GB", gigabytes);
#else
    setenv("CHUDWARE_MEM_CAP_GB", gigabytes, 1);
#endif
    MeshOptions options;
    options.order = 2;
    options.target_size_mm = 1.8;
    const std::string step = write_tube_step(100.1, 0.2, 60.0);
    const MeshOut mesh = mesh_step(step, options);
    std::filesystem::remove(step);
    REQUIRE_MESSAGE(mesh.ok, mesh.error);
    return mesh.tets.size() / 10;
  };
  const std::size_t scarce = elements("6"), plenty = elements("0");  // 0: no cap
  CHECK(scarce == plenty);
}

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <IFSelect_ReturnStatus.hxx>
#include <STEPControl_Writer.hxx>
#include <gp_Ax2.hxx>
#include <gp_Dir.hxx>
#include <gp_Pnt.hxx>

#include <cmath>
#include <filesystem>
#include <new>
#include <string>
#include <optional>

#include <nlohmann/json.hpp>

#include "environment_test_support.h"
#include "sim/fea_adaptive.h"
#include "sim/fea_fatigue.h"
#include "sim/fea_run.h"
#include "sim/glued_sheets.h"
#include "sim/mesh_size_band.h"
#include "sim/mesher.h"

using namespace chudware::sim;
using nlohmann::json;

namespace {

constexpr double kLength = 100.0;
constexpr double kWidth = 10.0;
constexpr double kHeight = 10.0;

std::string write_step(const TopoDS_Shape &shape, const char *name) {
  const auto path = std::filesystem::temp_directory_path() / name;
  STEPControl_Writer writer;
  REQUIRE(writer.Transfer(shape, STEPControl_AsIs) == IFSelect_RetDone);
  REQUIRE(writer.Write(path.string().c_str()) == IFSelect_RetDone);
  return path.string();
}

std::string write_beam_step() {
  return write_step(
      BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), kLength, kWidth, kHeight).Shape(),
      "chudware_polyfea_beam.step");
}

json face_samples(double x) {
  json points = json::array();
  for (int y = 0; y <= 40; ++y)
    for (int z = 0; z <= 40; ++z)
      points.push_back({x, kWidth * y / 40.0, kHeight * z / 40.0});
  return points;
}

json beam_study(const std::string &step, double fineness, int order,
                double force) {
  return json{
      {"step_path", step},
      {"fineness", fineness},
      {"mesh_order", order},
      {"material",
       {{"E_mpa", 200000.0},
        {"nu", 0.29},
        {"yield_mpa", 250.0},
        {"density_g_cm3", 7.85}}},
      {"fixtures",
       json::array({json{{"points", face_samples(0.0)}, {"tol_mm", 0.2}}})},
      {"loads",
       json::array({json{
           {"faces", {{"points", face_samples(kLength)}, {"tol_mm", 0.2}}},
           {"type", "force"},
           {"vector", {0.0, 0.0, -force}}}})}};
}

} // namespace

TEST_CASE("Polyhedral-FEA emits valid tet4 and tet10 meshes") {
  const std::string step = write_beam_step();
  MeshOptions options;
  options.fineness = 0.4;
  options.order = 1;

  const MeshOut tet4 = mesh_step(step, options);
  REQUIRE_MESSAGE(tet4.ok, tet4.error);
  CHECK(tet4.nodes_per_elem == 4);
  CHECK(tet4.mesh_type_used == "tet4");
  CHECK(tet4.tets.size() == static_cast<size_t>(tet4.n_elems) * 4);
  CHECK(tet4.n_nodes > 0);
  CHECK(tet4.n_elems > 0);
  CHECK(tet4.jacobian_min > 0.0);
  CHECK(tet4.min_tet_volume_mm3 > 0.0);
  CHECK(tet4.aspect_hist.size() == 10);

  options.order = 2;
  const MeshOut tet10 = mesh_step(step, options);
  REQUIRE_MESSAGE(tet10.ok, tet10.error);
  CHECK(tet10.nodes_per_elem == 10);
  CHECK(tet10.mesh_type_used == "tet10");
  CHECK(tet10.tets.size() == static_cast<size_t>(tet10.n_elems) * 10);
  CHECK(tet10.jacobian_min > 0.0);

  options.order = 1;
  options.fineness = 0.85;
  const MeshOut fine = mesh_step(step, options);
  REQUIRE_MESSAGE(fine.ok, fine.error);
  CHECK(fine.n_elems > tet4.n_elems);
}

TEST_CASE("after a mesh a failed allocation is still an error that can be caught") {
  const auto box = write_step(BRepPrimAPI_MakeBox(20.0, 10.0, 10.0).Shape(), "chudware_mesh_handlers.step");
  MeshOptions options;
  options.target_size_mm = 5.0;
  REQUIRE(mesh_step(box, options).ok);
  // Geogram's own handler ended the process here, so no solver could refuse a study for lack of memory.
  const volatile std::size_t too_much = ~std::size_t{0} / 4;
  void *memory = nullptr;
  CHECK_THROWS_AS(memory = ::operator new(too_much), std::bad_alloc);
  CHECK(memory == nullptr);
}

TEST_CASE("Polyhedral-FEA tet10 solves a cantilever in the analytic band") {
  const std::string step = write_beam_step();
  constexpr double force = 100.0;
  const double inertia = kWidth * kHeight * kHeight * kHeight / 12.0;
  // Bending, and 0.8 % of shear.
  const double expected = force * kLength * kLength * kLength / (3.0 * 200000.0 * inertia) +
                          force * kLength / (5.0 / 6.0 * kWidth * kHeight * 200000.0 / 2.58);

  const json result = fea_run_static(beam_study(step, 0.6, 2, force));
  REQUIRE_MESSAGE(result.value("ok", false), result.dump());
  CHECK(result.at("solver_notes").dump().find("Linear tetrahedra") == std::string::npos);
  const double displacement = result["summary"]["max_disp_mm"].get<double>();
  CHECK(displacement > 0.0);
  CHECK(displacement == doctest::Approx(expected).epsilon(0.02));
}

TEST_CASE("adaptive refinement spends elements and lowers estimated error") {
  constexpr double length = 120.0;
  constexpr double width = 60.0;
  constexpr double thickness = 8.0;
  constexpr double hole_radius = 8.0;
  TopoDS_Shape plate =
      BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), length, width, thickness).Shape();
  TopoDS_Shape hole =
      BRepPrimAPI_MakeCylinder(
          gp_Ax2(gp_Pnt(length / 2, width / 2, -1.0), gp_Dir(0, 0, 1)),
          hole_radius, thickness + 2.0)
          .Shape();
  const std::string step = write_step(BRepAlgoAPI_Cut(plate, hole).Shape(),
                                      "chudware_polyfea_plate.step");

  auto end_samples = [&](double x) {
    json points = json::array();
    for (int y = 0; y <= 4; ++y)
      for (int z = 0; z <= 2; ++z)
        points.push_back({x, width * y / 4.0, thickness * z / 2.0});
    return points;
  };

  json study{
      {"step_path", step},
      {"fineness", 0.35},
      {"mesh_order", 1},
      {"material",
       {{"E_mpa", 200000.0},
        {"nu", 0.3},
        {"yield_mpa", 250.0},
        {"density_g_cm3", 7.85}}},
      {"fixtures",
       json::array({json{{"points", end_samples(0.0)}, {"tol_mm", 3.0}}})},
      {"loads",
       json::array(
           {json{{"faces", {{"points", end_samples(length)}, {"tol_mm", 3.0}}},
                 {"type", "force"},
                 {"vector", {20000.0, 0.0, 0.0}}}})},
      {"adapt", {{"max_passes", 3}, {"eta_target", 0.02}}}};

  const json result = fea_run_adaptive(study);
  REQUIRE_MESSAGE(result.value("ok", false), result.dump().substr(0, 900));
  const auto notes = result.at("solver_notes").dump();
  CHECK(notes.find("Linear tetrahedra (tet4)") != std::string::npos);
  CHECK(result.at("summary").contains("draft"));
  const json &passes = result.at("adapt").at("passes");
  REQUIRE(passes.is_array());
  REQUIRE(passes.size() >= 2);
  CHECK(passes.back().at("global_eta").get<double>() <
        passes.front().at("global_eta").get<double>());
  CHECK(passes.back().at("n_elems").get<int>() >
        passes.front().at("n_elems").get<int>());

  // The mesh facts are those of the last mesh that was solved.
  CHECK(result.at("mesh_quality").at("char_len_mm").get<double>() ==
        doctest::Approx(passes.back().at("element_size_mm").get<double>()));

  // A global estimator can meet its target while the peak at a hole is still low.
  // Repeat the first mesh with a target just above its measured indicator.
  study["adapt"]["eta_target"] = passes.front().at("global_eta").get<double>() + 1e-6;
  const auto met = fea_run_adaptive(study);
  REQUIRE(met.value("ok", false));
  REQUIRE(met.at("adapt").at("eta_target_met").get<bool>());
  CHECK(met.at("adapt").at("passes_run").get<int>() == 1);
  CHECK(met.at("solver_notes").dump().find("Local peak stress") != std::string::npos);
  CHECK(met.at("solver_notes").dump().find("Linear tetrahedra") != std::string::npos);
}

TEST_CASE("linear elements give a draft without a safety factor") {
  const std::string step = write_beam_step();
  json draft = beam_study(step, 0.4, 1, 100.0);
  draft["include_arrays"] = true;
  const json linear = fea_run_static(draft);
  REQUIRE_MESSAGE(linear.value("ok", false), linear.dump().substr(0, 900));
  CHECK(linear.at("mesh_type_used") == "tet4");
  CHECK(linear.at("summary").at("draft").get<std::string>().find("not for a safety factor") !=
        std::string::npos);
  CHECK(linear.at("warnings").at(0) == linear.at("summary").at("draft"));
  CHECK(linear.at("summary").at("max_von_mises_mpa").get<double>() > 0.0);
  // No safety factor anywhere in the reply, under any name.
  const std::string text = linear.dump();
  CHECK(text.find("min_fos") == std::string::npos);
  CHECK(text.find("factor_of_safety\"") == std::string::npos);
  CHECK(text.find("low_fos_regions") == std::string::npos);
}

TEST_CASE("a study that names no element order is solved with quadratic elements") {
  json study = beam_study(write_beam_step(), 0.2, 1, 100.0);
  study.erase("mesh_order");
  study["material"]["ultimate_mpa"] = 400.0;
  study["material"]["k_w_mk"] = 50.0;
  study["fixtures"][0]["temp_c"] = 20.0;
  study["loads"][0]["vector"] = {-1000.0, 0.0, 0.0};  // a push, so that it can buckle
  json adaptive = study;
  adaptive["adapt"] = {{"max_passes", 1}};
  json thermal = study;
  thermal["loads"] = json::array({{{"faces", study["loads"][0]["faces"]},
                                   {"type", "flux"}, {"magnitude", 1000.0}}});
  const std::pair<const char *, json> results[] = {
      {"static", fea_run_static(study)},
      {"adaptive", fea_run_adaptive(adaptive)},
      {"modal", chudware::sim::fea_run_modal(study, 1)},
      {"buckling", chudware::sim::fea_run_buckling(study, 1)},
      {"thermal", chudware::sim::fea_run_thermal(thermal)},
      {"fatigue", chudware::sim::fea_run_fatigue(study)}};
  for (const auto &[name, result] : results) {
    INFO(name);
    REQUIRE_MESSAGE(result.value("ok", false), result.dump().substr(0, 900));
    CHECK(result.at("mesh_quality").at("order") == 2);
  }
  CHECK(results[0].second.at("summary").contains("min_fos"));
  CHECK_FALSE(results[0].second.at("summary").contains("draft"));
}

TEST_CASE("fatigue and buckling refuse linear elements") {
  json study = beam_study(write_beam_step(), 0.4, 1, 100.0);
  study["material"]["ultimate_mpa"] = 400.0;
  for (const json &result : {chudware::sim::fea_run_fatigue(study),
                             chudware::sim::fea_run_buckling(study, 1, 1e4)}) {
    CHECK_FALSE(result.value("ok", true));
    CHECK_MESSAGE(result.at("error").get<std::string>().find("quadratic elements") != std::string::npos,
                  result.at("error"));
  }
}

TEST_CASE("learned advice never changes the fixed-stride mesh contract") {
  const std::string step = write_beam_step();
  MeshOptions options;
  options.fineness = 0.4;
  options.learned_advisor = true;
  options.order = 2;
  const MeshOut mesh = mesh_step(step, options);
  REQUIRE_MESSAGE(mesh.ok, mesh.error);
  REQUIRE(mesh.advisor.has_value());
  CHECK(mesh.nodes_per_elem == 10);  // advice never swaps quadratic elements for linear ones
  CHECK(mesh.tets.size() == static_cast<size_t>(mesh.n_elems) *
                                static_cast<size_t>(mesh.nodes_per_elem));
}

TEST_CASE("removed backend selectors are rejected before geometry access") {
  const json result =
      fea_run_static(json{{"step_path", "/path/that/must/not/be/read.step"},
                          {"mesher_backend", "netgen"},
                          {"material", {{"E_mpa", 200000.0}, {"nu", 0.3},
                                        {"yield_mpa", 250.0},
                                        {"density_g_cm3", 7.85}}},
                          {"fixtures", json::array({json{{"points", {{0, 0, 0}}},
                                                          {"tol_mm", 1.0}}})},
                          {"loads", json::array({json{{"faces", {{"points", {{1, 0, 0}}},
                                                                  {"tol_mm", 1.0}}},
                                                       {"type", "force"},
                                                       {"vector", {1, 0, 0}}}})}});
  CHECK_FALSE(result.value("ok", false));
  CHECK_MESSAGE(
      result.value("error", std::string())
              .find("removed with the Polyhedral-FEA cutover") != std::string::npos,
      result.dump());
}

// ── The element-count budget may never coarsen past the geometry's own floor. ──────
// resolve_size_band predicts an element count for the chosen size and raises the size
// when it blows the interactivity/memory budget. That prediction is fitted on a BULKY
// part; on a slab it over-estimates by 7.5-9.4x (measured 2026-09-05), and coarsening on
// it produced meshes that were not meshes: a 120x60x3 mm plate raised 3.01 -> 8.80 mm
// (0.3 elements across the thickness, 32.7% poor elements), a D12 rod 2.84 -> 5.15 mm
// (aspect_max 339), and the sensor-node demo board 2.60 -> 4.46 mm, which polymesh refused to
// fill at all. The invariant is four elements across the thinnest bbox direction, and it
// binds BOTH budget rungs — a recalibration of the element-count constants must not be
// able to walk past it again.
TEST_CASE("the element budget never coarsens past four elements across the thinnest side") {
  const double thickness = 8.0;
  const TopoDS_Shape plate =
      BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 200.0, 200.0, thickness).Shape();
  MeshOptions options;
  options.fineness = 0.25;
  const SizeBand slab = resolve_size_band(plate, options);
  REQUIRE_MESSAGE(slab.ok, slab.error);
  MESSAGE("slab band: base=" << slab.base << " note=" << slab.note);
  // The automatic size already sits at the thinnest side; the budget wants ~20.8 mm and
  // must not get it. Anything above the thickness cannot fit once across the plate.
  CHECK(slab.base <= thickness * 1.001);
  CHECK(slab.base > thickness * 0.5);

  // Control: on a bulky part the floor is far away and coarsening still happens, so this
  // is a cap on the budget, not a removal of it.
  const TopoDS_Shape cube =
      BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 100.0, 100.0, 100.0).Shape();
  const SizeBand bulky = resolve_size_band(cube, options);
  REQUIRE_MESSAGE(bulky.ok, bulky.error);
  MESSAGE("bulky band: base=" << bulky.base << " note=" << bulky.note);
  CHECK(bulky.base > 12.0);            // coarsened well past the 8.25 mm auto size
  CHECK(bulky.base <= 25.0 * 1.001);   // and never past its own floor (100/4)
}

TEST_CASE("a thin sheet glued to a thicker body is sized by the stack, a loose one by itself") {
  const auto slab = [](double x, double y, double z, double length, double width, double height) {
    return BRepPrimAPI_MakeBox(gp_Pnt(x, y, z), length, width, height).Shape();
  };
  const auto all = [](std::size_t, std::size_t) { return true; };
  const auto none = [](std::size_t, std::size_t) { return false; };
  const std::vector<TopoDS_Shape> panel{slab(0, 0, 0, 300, 200, 0.5), slab(0, 0, 0.5, 300, 200, 12), slab(0, 0, 12.5, 300, 200, 0.5)};

  const auto glued = glued_sheet_mm(panel, all);
  CHECK(glued[0] == doctest::Approx(13.0));
  CHECK(glued[1] == 0.0);  // the core is most of the stack
  CHECK(glued[2] == doctest::Approx(13.0));
  for (const double thickness : glued_sheet_mm(panel, none)) CHECK(thickness == 0.0);
  const auto lower = glued_sheet_mm(panel, [](std::size_t a, std::size_t b) { return a + b == 1; });
  CHECK(lower[0] == doctest::Approx(12.5));
  CHECK(lower[2] == 0.0);

  // Much thinner than its stack: 40 times its own thickness.
  CHECK(glued_sheet_mm({slab(0, 0, 0, 300, 200, 0.2), slab(0, 0, 0.2, 300, 200, 12)}, all)[0] == doctest::Approx(8.0).epsilon(0.01));
  // A patch that covers a part of a plate.
  CHECK(glued_sheet_mm({slab(0, 0, 0, 300, 200, 6), slab(37, 51, 6, 60, 40, 0.5)}, all)[1] == doctest::Approx(6.5));
  // A sheet over two bars bends between them, and one that lies apart touches nothing.
  CHECK(glued_sheet_mm({slab(0, 0, 0, 300, 20, 10), slab(0, 180, 0, 300, 20, 10), slab(0, 0, 10, 300, 200, 0.5)}, all)[2] == 0.0);
  CHECK(glued_sheet_mm({slab(0, 0, 0, 300, 200, 12), slab(0, 0, 12.1, 300, 200, 0.5)}, all)[1] == 0.0);
  // Three equal sheets are one plate, three times as thick.
  for (const double thickness : glued_sheet_mm({slab(0, 0, 0, 300, 200, 1), slab(0, 0, 1, 300, 200, 1), slab(0, 0, 2, 300, 200, 1)}, all))
    CHECK(thickness == doctest::Approx(3.0));
  // A liner in a tube.
  const gp_Ax2 up(gp_Pnt(0, 0, 0), gp_Dir(0, 0, 1));
  const auto pipe = [&](double inner, double outer) {
    return BRepAlgoAPI_Cut(BRepPrimAPI_MakeCylinder(up, outer, 100).Shape(), BRepPrimAPI_MakeCylinder(up, inner, 100).Shape()).Shape();
  };
  CHECK(glued_sheet_mm({pipe(40, 45), pipe(39.5, 40)}, all)[1] == doctest::Approx(5.5).epsilon(0.01));

  MeshOptions options;
  options.order = 2;
  const double alone = resolve_size_band(panel[0], options).base;
  options.sheet_mm = glued[0];
  const SizeBand stacked = resolve_size_band(panel[0], options);
  CHECK(alone < 4.001);  // 8 times its own thickness
  CHECK(stacked.base > 5.0);
  CHECK(stacked.base <= 13.0);
}

TEST_CASE("elements grow wider than a sheet is thick only where the sheet is large") {
  const auto sheet = [](double length, double width, double height, int order) {
    MeshOptions options;
    options.order = order;
    const SizeBand band = resolve_size_band(BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), length, width, height).Shape(), options);
    REQUIRE_MESSAGE(band.ok, band.error);
    return band;
  };
  CHECK(sheet(60, 40, 1, 2).base == doctest::Approx(1.0));  // few elements, so none is wider
  const SizeBand large = sheet(400, 300, 1, 2);
  CHECK(large.base > 4.0);
  CHECK(large.base <= 8.001);
  CHECK(large.note.find("auto-coarsened") != std::string::npos);
  CHECK(sheet(2000, 1500, 1, 2).base == doctest::Approx(8.0));  // never wider than this
  CHECK(sheet(400, 300, 1, 1).base == doctest::Approx(1.0));    // linear ones are too stiff for that
}

TEST_CASE("a plain plate gets two elements through its thickness where they fit the budget") {
  const auto auto_size = [](double side, double thick, std::size_t bodies) {
    MeshOptions options;
    options.order = 2;
    options.bodies = bodies;
    const auto band = resolve_size_band(BRepPrimAPI_MakeBox(side, side, thick).Shape(), options, 0.0);
    REQUIRE_MESSAGE(band.error.empty(), band.error);
    return band.base;
  };
  CHECK(auto_size(100.0, 4.0, 1) < 0.6 * 4.0);
  CHECK(auto_size(100.0, 4.0, 1) >= 2.0);
  CHECK(auto_size(100.0, 2.0, 1) == doctest::Approx(2.0));  // four times as many as fit
  CHECK(auto_size(100.0, 4.0, 6) == doctest::Approx(4.0));  // six bodies share the budget
}

TEST_CASE("a part gets the same mesh however much memory is free") {
  struct Cap {
    std::optional<std::string> saved;
    explicit Cap(const char *gb) {
      if (const char *old = std::getenv("CHUDWARE_MEM_CAP_GB")) saved = old;
      chudware::test::setEnvironment("CHUDWARE_MEM_CAP_GB", gb);
    }
    ~Cap() { chudware::test::setOrUnsetEnvironment("CHUDWARE_MEM_CAP_GB", saved ? saved->c_str() : nullptr); }
  };
  // A tray, whose grid over the whole box has a million elements.
  const TopoDS_Shape tray = BRepAlgoAPI_Cut(BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 300, 200, 120).Shape(),
                                            BRepPrimAPI_MakeBox(gp_Pnt(1.5, 1.5, 1.5), 297, 197, 120).Shape()).Shape();
  const std::string path = write_step(tray, "chudware_mesh_tray.step");
  MeshOptions options;
  options.order = 2;
  options.target_size_mm = 6.0;
  int nodes[2] = {};
  for (int i = 0; i < 2; ++i) {
    const Cap cap(i ? "2" : "8");
    const MeshOut mesh = mesh_step(path, options);
    REQUIRE_MESSAGE(mesh.ok, mesh.error);
    nodes[i] = mesh.n_nodes;
  }
  CHECK(nodes[0] == nodes[1]);
  CHECK(nodes[0] < 150000);
}

TEST_CASE("an expired probe budget does not coarsen an explicit size or skip its local band") {
  struct Environment {
    const char *name;
    std::optional<std::string> saved;
    Environment(const char *key, const char *value) : name(key) {
      if (const char *old = std::getenv(key)) saved = old;
      chudware::test::setEnvironment(key, value);
    }
    ~Environment() {
      chudware::test::setOrUnsetEnvironment(
          name, saved ? saved->c_str() : nullptr);
    }
  };
  // Zero exhausts optional probes, not the requested discretization or its
  // local contract. A bounding-box solve forecast must not replace either.
  const Environment enabled("CHUDWARE_GOVERNOR", "1");
  const Environment memory("CHUDWARE_MEM_CAP_GB", "3");
  const Environment probe_time("CHUDWARE_MESH_PROBE_BUDGET_S", "0");
  const TopoDS_Shape cube =
      BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 10.0, 10.0, 10.0).Shape();
  MeshOptions options;
  options.order = 2;
  options.target_size_mm = 0.5;
  const std::string step = write_step(cube, "chudware_governor_band.step");
  SUBCASE("background only") {}
  SUBCASE("local contact band") {
    options.local_refine.points = {5.0, 5.0, 0.0};
    options.local_refine.size_mm = 0.4;
    options.local_refine.band_mm = 1.2;
    options.local_refine.max_depth_mm = 1.2;
    options.local_refine.label = "contact regression";
  }
  const MeshOut mesh = mesh_step(step, options);
  std::filesystem::remove(step);
  REQUIRE_MESSAGE(mesh.ok, mesh.error);
  CHECK(mesh.char_len_mm == options.target_size_mm);
  CHECK(mesh.size_band_applied_floor_mm == 0.0);
  REQUIRE_FALSE(mesh.governor_probes.empty());
  // The final count, not a hypothetical background-only solve, is the
  // admission evidence even when the optional budget was already spent.
  CHECK(mesh.governor_probes.back().elems ==
        static_cast<uint64_t>(mesh.n_elems));
  if (options.local_refine.active()) {
    CHECK(mesh.local_refine_achieved_mm > 0.0);
    CHECK(mesh.local_refine_achieved_mm <=
          kLocalContractSlack * options.local_refine.size_mm);
  }
}

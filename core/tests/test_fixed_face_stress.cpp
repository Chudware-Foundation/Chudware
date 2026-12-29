// The stress at a rigidly fixed face against beam and plate theory. The reported peak leaves out the
// two rows of elements beside the face, which is where theory puts the maximum.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <IFSelect_ReturnStatus.hxx>
#include <STEPControl_Writer.hxx>
#include <TopoDS_Shape.hxx>
#include <gp_Ax2.hxx>

#include <array>
#include <cmath>
#include <filesystem>
#include <functional>
#include <map>
#include <string>

#include <nlohmann/json.hpp>

#include "sim/fea_fatigue.h"
#include "sim/fea_run.h"
#include "sim/fixed_face_stress.h"

using nlohmann::json;

namespace {

constexpr double kPi = 3.14159265358979323846;

// A face given by points on it, u and v from 0 to 1.
json face(const std::function<json(double, double)>& at) {
  json points = json::array();
  for (int i = 0; i <= 320; ++i)
    for (int j = 0; j <= 30; ++j) points.push_back(at(i / 320.0, j / 30.0));
  return json{{"points", points}, {"tol_mm", 0.5}};
}

const json kSteel = {{"E_mpa", 200000.0}, {"nu", 0.3}, {"yield_mpa", 250.0}, {"density_g_cm3", 7.85}};

json solve(const TopoDS_Shape& shape, const char* name, double size, const json& fixed, json load,
           const json& material = kSteel, const json& extra = json::object()) {
  const auto path = std::filesystem::temp_directory_path() / name;
  STEPControl_Writer writer;
  REQUIRE(writer.Transfer(shape, STEPControl_AsIs) == IFSelect_RetDone);
  REQUIRE(writer.Write(path.string().c_str()) == IFSelect_RetDone);
  json fixture = fixed;
  fixture["name"] = "Wall";
  json study{{"step_path", path.string()}, {"mesh_order", 2}, {"target_size_mm", size},
             {"material", material}, {"fixtures", json::array({fixture})}, {"loads", json::array({std::move(load)})}};
  study.update(extra);
  const json out = study.contains("fatigue") ? chudware::sim::fea_run_fatigue(study)
                                             : chudware::sim::fea_run_static(study);
  std::filesystem::remove(path);
  REQUIRE_MESSAGE(out.value("ok", false), out.value("error", std::string()));
  return out;
}

json bar(const char* name, double length, double size, std::array<double, 3> force,
         const json& material = kSteel, const json& extra = json::object()) {
  return solve(BRepPrimAPI_MakeBox(length, 10.0, 10.0).Shape(), name, size,
               face([](double u, double v) { return json{0.0, 10 * u, 10 * v}; }),
               json{{"faces", face([length](double u, double v) { return json{length, 10 * u, 10 * v}; })},
                    {"type", "force"}, {"vector", force}},
               material, extra);
}

bool warned(const json& out, const std::string& code) {
  for (const auto& w : out.value("warnings", json::array()))
    if (w.get<std::string>().rfind(code, 0) == 0) return true;
  return false;
}

}  // namespace

TEST_CASE("a short cantilever: the stress at the clamp is reported, with its safety factor") {
  const double exact = 500.0 * 30.0 * 6.0 / 1000.0;
  for (const double size : {2.5, 1.2}) {
    const json out = bar("chudware_fixed_face_bar.step", 30.0, size, {0.0, 0.0, -500.0});
    const json& s = out["summary"];
    const double peak = s["max_von_mises_mpa"].get<double>();
    MESSAGE("size " << size << ": peak " << peak << ", beside the clamp left out " << s["max_von_mises_masked_mpa"]
                    << ", raw " << s["max_von_mises_raw_mpa"] << ", exact " << exact);
    CHECK(s["max_von_mises_masked_mpa"].get<double>() < 0.95 * exact);
    CHECK(peak == doctest::Approx(exact).epsilon(0.05));
    // The stated error covers the real one.
    CHECK(100.0 * std::abs(peak / exact - 1.0) <= s["peak_stress_mesh_error_percent"].get<double>());
    CHECK(s["peak_stress_mesh_error_percent"].get<double>() < 10.0);
    CHECK_FALSE(warned(out, "peak_stress_coarse"));
    CHECK(s["min_fos"].get<double>() == doctest::Approx(250.0 / peak).epsilon(1e-3));
    CHECK(s["min_fos_masked"].get<double>() > s["min_fos"].get<double>());
    REQUIRE(s.contains("fixed_face_at_mm"));
    CHECK(s["fixed_face_at_mm"][0].get<double>() == doctest::Approx(0.0));
    CHECK(s["max_von_mises_reduction"] == "node_averaged_excluding_fixture_ring2_plus_fixed_face");
    CHECK_FALSE(warned(out, "peak excluded near fixtures"));
  }
}

TEST_CASE("on coarse elements the stress at the clamp is not cut down to what the nodes show") {
  // Three to two elements over the height: no node comes near the stress of the clamp.
  struct Case { double length, width, height; std::vector<double> sizes; };
  for (const Case& c : {Case{30, 10, 10, {5.0, 3.5}}, Case{100, 10, 10, {5.0, 3.5}}, Case{40, 20, 5, {5.0, 3.5, 2.5}}})
    for (const double size : c.sizes) {
      const double exact = 6.0 * 500.0 * c.length / (c.width * c.height * c.height);
      const auto end = [&](double x) { return face([&c, x](double u, double v) { return json{x, c.width * u, c.height * v}; }); };
      const json out = solve(BRepPrimAPI_MakeBox(c.length, c.width, c.height).Shape(), "chudware_fixed_face_coarse.step", size, end(0.0),
                             json{{"faces", end(c.length)}, {"type", "force"}, {"vector", {0.0, 0.0, -500.0}}});
      const json& s = out["summary"];
      const double peak = s["max_von_mises_mpa"].get<double>();
      MESSAGE(c.length, " x ", c.width, " x ", c.height, " mm, size ", size, ": peak ", peak, ", raw ", s["max_von_mises_raw_mpa"].get<double>(), ", exact ", exact);
      CHECK(peak == doctest::Approx(exact).epsilon(0.03));
      CHECK(s["min_fos"].get<double>() == doctest::Approx(std::min(15.0, 250.0 / peak)).epsilon(1e-3));
    }
  using chudware::sim::believed_at_face;
  CHECK(believed_at_face(115.0, 100.0, true, false) == 115.0);
  CHECK(believed_at_face(126.0, 100.0, true, true) == 100.0);  // a dip or a hole beside it
  CHECK(believed_at_face(104.0, 100.0, false, false) == 100.0);  // the highest stress is somewhere else
  CHECK(believed_at_face(104.0, 100.0, false, true) == 104.0);
  CHECK(believed_at_face(115.0, 100.0, false, true) == 100.0);
  CHECK(believed_at_face(80.0, 100.0, false, false) == 80.0);
  // The curve of a plate's bending raises the reading, but not past the limit, and never one that is too high already.
  CHECK(believed_at_face(100.0, 100.0, true, false, 1.1) == doctest::Approx(110.0));
  CHECK(believed_at_face(100.0, 100.0, true, false, 1.5) == doctest::Approx(120.0));
  CHECK(believed_at_face(80.0, 100.0, false, false, 1.5) == doctest::Approx(100.0));
  CHECK(believed_at_face(126.0, 100.0, true, false, 1.5) == 100.0);
}

TEST_CASE("a material without a yield strength gives its stress and no safety factor") {
  json unknown = kSteel;
  unknown.erase("yield_mpa");
  const char* const name = "chudware_no_yield.step";
  const std::array<double, 3> force{0.0, 0.0, -500.0};
  const json known = bar(name, 30.0, 2.5, force);
  REQUIRE(known["summary"]["min_fos"].is_number());
  for (const json& material : {unknown, json{{"per_body", {{"1", unknown}}}}}) {
    const json out = bar(name, 30.0, 2.5, force, material);
    const json& s = out["summary"];
    CHECK(s["max_von_mises_mpa"].get<double>() ==
          doctest::Approx(known["summary"]["max_von_mises_mpa"].get<double>()).epsilon(1e-6));
    for (const char* key : {"min_fos", "min_fos_masked", "min_fos_raw", "min_fos_tresca", "min_fos_rankine"})
      CHECK(s[key].is_null());
    CHECK(s["fos_note"].get<std::string>().find("no yield strength") != std::string::npos);
    CHECK_FALSE(out.contains("factor_of_safety"));
    CHECK(out.dump().find("\"yield_mpa\":250") == std::string::npos);
  }
  // A life needs the endurance limit, not the yield strength.
  const json life{{"fatigue", {{"ultimate_mpa", 400.0}, {"se_corrected_mpa", 100.0}, {"se_base_mpa", 200.0}}}};
  const json with = bar(name, 30.0, 2.5, force, kSteel, life), without = bar(name, 30.0, 2.5, force, unknown, life);
  CHECK(without["summary"]["crit_sigma_a"] == with["summary"]["crit_sigma_a"]);
  CHECK_FALSE(without["summary"].contains("fos_note"));
  CHECK(with["summary"]["yield_fos"].is_number());
  CHECK(without["summary"]["yield_fos"].is_null());
}

TEST_CASE("the life of a bar held at one end settles with finer meshes") {
  const TopoDS_Shape shape = BRepPrimAPI_MakeBox(30.0, 10.0, 10.0).Shape();
  const auto path = std::filesystem::temp_directory_path() / "chudware_fixed_face_life.step";
  STEPControl_Writer writer;
  REQUIRE(writer.Transfer(shape, STEPControl_AsIs) == IFSelect_RetDone);
  REQUIRE(writer.Write(path.string().c_str()) == IFSelect_RetDone);
  const double exact = 2000.0 * 30.0 * 6.0 / 1000.0;
  // Only the face is held. The 0.5 mm of face() would also hold the middles of small elements behind it.
  const auto end = [](double x) {
    json picked = face([x](double u, double v) { return json{x, 10 * u, 10 * v}; });
    picked["tol_mm"] = 0.2;
    return picked;
  };
  for (const double size : {5.0, 2.5, 1.2}) {
    json study{{"step_path", path.string()}, {"mesh_order", 2}, {"target_size_mm", size},
               {"material", {{"E_mpa", 200000.0}, {"nu", 0.3}, {"yield_mpa", 700.0}, {"ultimate_mpa", 900.0}, {"density_g_cm3", 7.85}}},
               {"fixtures", json::array({end(0.0)})},
               {"loads", json::array({json{{"faces", end(30.0)}, {"type", "force"}, {"vector", {0.0, 0.0, -2000.0}}}})}};
    const json fixed = chudware::sim::fea_run_static(study);
    study["fatigue"] = {{"se_corrected_mpa", 220.0}, {"ultimate_mpa", 900.0}, {"yield_mpa", 700.0}, {"lmin", -1.0}, {"lmax", 1.0}};
    const json life = chudware::sim::fea_run_fatigue(study);
    REQUIRE_MESSAGE(life.value("ok", false), life.value("error", std::string()));
    const json &s = life["summary"], &f = fixed["summary"];
    if (size < 2.0) CHECK(f["max_von_mises_raw_mpa"].get<double>() > 1.2 * f["max_von_mises_mpa"].get<double>());
    CHECK(s["crit_sigma_a"].get<double>() == doctest::Approx(exact).epsilon(0.05));
    CHECK(s["crit_sigma_a"].get<double>() == doctest::Approx(f["max_von_mises_mpa"].get<double>()).epsilon(1e-4));
    CHECK(s["max_cycle_stress_mpa"].get<double>() == doctest::Approx(s["crit_sigma_a"].get<double>()).epsilon(1e-6));
    CHECK(s["yield_fos"].get<double>() == doctest::Approx(f["min_fos"].get<double>()).epsilon(1e-3));
    CHECK(s["peak_stress_mesh_error_percent"] == f["peak_stress_mesh_error_percent"]);
  }
  std::filesystem::remove(path);
}

TEST_CASE("a hole beside a fixed face keeps its stress for the life") {
  const std::vector<int> tets{0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
  const std::vector<int> fixed{0, 1, 2};
  std::vector<double> stress(11, 50.0);
  stress[0] = stress[1] = stress[2] = 200.0;
  stress[3] = 125.0;
  stress[4] = 250.0;   // more than the face near it: no error of the clamp
  stress[10] = 180.0;  // far from the face
  std::vector<std::uint8_t> counted(11, 0);
  counted[10] = 1;
  chudware::sim::FixedFaceStress at;
  at.von_mises_mpa = 100.0;
  at.node = 0;
  at.read.assign(11, 1);
  const auto found = chudware::sim::clamp_shares(tets, stress, fixed, counted, at);
  CHECK(found.nodes == std::vector<int>{0, 1, 2, 3});
  CHECK(found.shares == std::vector<double>{0.5, 0.5, 0.5, 0.8});
  at.von_mises_mpa = 300.0;  // above every node: coarse elements
  const auto above = chudware::sim::clamp_shares(tets, stress, fixed, counted, at);
  CHECK(above.nodes == std::vector<int>{0});
  CHECK(above.shares == std::vector<double>{1.5});
  at.von_mises_mpa = 100.0;
  at.read[1] = 0;  // the face could not be read there, so nobody knows how much is real
  CHECK(chudware::sim::clamp_shares(tets, stress, fixed, counted, at).nodes.empty());
}

TEST_CASE("a dip close to the fixed face counts in the peak, at its own place") {
  // A round dip across the top of a pulled bar, 2 mm deep. On coarse elements all of it lies in the rows beside the
  // fixed face. The finest mesh is the truth.
  const double r = 5.0, middle = 0.5 + std::sqrt(r * r - (r - 2) * (r - 2));
  const TopoDS_Shape bar = BRepAlgoAPI_Cut(BRepPrimAPI_MakeBox(40.0, 10.0, 10.0).Shape(),
      BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(middle, -1, 8 + r), gp_Dir(0, 1, 0)), r, 12.0).Shape()).Shape();
  const auto peak = [&](double size) {
    const json out = solve(bar, "chudware_dip.step", size, face([](double u, double v) { return json{0.0, 10 * u, 10 * v}; }),
                           json{{"faces", face([](double u, double v) { return json{40.0, 10 * u, 10 * v}; })},
                                {"type", "force"}, {"vector", {10000.0, 0.0, 0.0}}});
    CHECK_FALSE(warned(out, "peak excluded near fixtures"));
    const json& s = out["summary"];
    CHECK(s["min_fos"].get<double>() == doctest::Approx(250.0 / s["max_von_mises_mpa"].get<double>()).epsilon(1e-3));
    double counted = 0.0;

    for (std::size_t i = 0; i < out["von_mises"].size(); ++i)
      if (out["summary_node"][i].get<int>() == 1 && out["von_mises"][i].get<double>() > counted)
        counted = out["von_mises"][i].get<double>();
    MESSAGE("size ", size, ": peak ", s["max_von_mises_mpa"].get<double>(), ", highest counted ", counted);
    CHECK(counted == doctest::Approx(s["max_von_mises_mpa"].get<double>()).epsilon(1e-3));  // not a reading at the face
    return counted;
  };
  const double exact = peak(1.0);
  for (const double size : {5.0, 3.5, 2.5}) CHECK(peak(size) == doctest::Approx(exact).epsilon(0.05));
}

TEST_CASE("only what is stressed more than the fixed face near it is no error of the clamp") {
  const std::vector<int> tets{0, 1, 2, 3, 4, 5, 6, 7, 8, 9}, fixed{0, 1, 2};
  std::vector<double> stress(10, 50.0);
  stress[1] = 200.0;
  std::vector<std::uint8_t> counted(10, 0);
  chudware::sim::FixedFaceStress at;
  at.von_mises_mpa = 100.0;
  at.node = 0;
  at.read.assign(10, 1);
  const auto found = [&] { return chudware::sim::stressed_beside_clamp(tets, stress, fixed, counted, at); };
  CHECK(found() == -1);
  stress[6] = 250.0;  // as beside the edge of a plain clamp
  CHECK(found() == -1);
  stress[7] = 270.0;
  stress[8] = 280.0;
  CHECK(found() == 8);
  counted[8] = 1;
  CHECK(found() == 7);
  at.read[1] = 0;  // the face could not be read there
  CHECK(found() == -1);
}

TEST_CASE("a safety factor above 1 by less than the mesh error is no pass") {
  const auto factor = [](double force) { return bar("chudware_fixed_face_margin.step", 30.0, 2.5, {0.0, 0.0, -force}); };
  const double at_1000 = factor(1000.0)["summary"]["min_fos"].get<double>();
  const json just = factor(1000.0 * at_1000 / 1.03), clear = factor(1000.0 * at_1000 / 1.2), over = factor(1000.0 * at_1000 / 0.97);
  CHECK(just["summary"]["min_fos"].get<double>() == doctest::Approx(1.03).epsilon(1e-3));
  CHECK(warned(just, "margin_within_mesh_error"));
  CHECK_FALSE(warned(clear, "margin_within_mesh_error"));
  CHECK_FALSE(warned(over, "margin_within_mesh_error"));  // it yields, and says so
}

TEST_CASE("a clamped round plate under pressure peaks at its rim") {
  const double radius = 25.0, pressure = 0.4;
  const double exact = 0.75 * pressure * radius * radius / 4.0 * std::sqrt(1.0 - 0.3 + 0.09);
  const json out = solve(
      BRepPrimAPI_MakeCylinder(radius, 2.0).Shape(), "chudware_fixed_face_plate.step", 1.5,
      face([&](double u, double v) {
        return json{radius * std::cos(2 * kPi * u), radius * std::sin(2 * kPi * u), 2.0 * v};
      }),
      json{{"faces", face([&](double u, double v) {
              return json{radius * v * std::cos(2 * kPi * u), radius * v * std::sin(2 * kPi * u), 2.0};
            })},
           {"type", "force"}, {"vector", {0.0, 0.0, -pressure * kPi * radius * radius}}});
  const json& s = out["summary"];
  MESSAGE("plate: peak " << s["max_von_mises_mpa"] << ", rim left out " << s["max_von_mises_masked_mpa"]
                         << ", exact " << exact);
  CHECK(s["max_von_mises_masked_mpa"].get<double>() < 0.85 * exact);
  CHECK(s["max_von_mises_mpa"].get<double>() == doctest::Approx(exact).epsilon(0.06));
}

TEST_CASE("metal that is squeezed near a clamp does not raise the stress at the clamp") {
  // A block of 3 mm cells, held at x = 0: 10 MPa along x near there, and 200 MPa of squeeze from 9 mm on, as between the head
  // and the nut of a bolt. A straight line from two depths carries that back to the face as more than 200 MPa.
  const int nx = 12, ny = 4, nz = 4;
  const double cell = 3.0;
  std::vector<double> points;
  std::vector<int> tets, fixed;
  const auto add = [&](double x, double y, double z) {
    points.insert(points.end(), {x, y, z});
    return static_cast<int>(points.size() / 3) - 1;
  };
  for (int i = 0; i <= nx; ++i)
    for (int j = 0; j <= ny; ++j)
      for (int k = 0; k <= nz; ++k) add(cell * i, cell * j, cell * k);
  std::map<std::pair<int, int>, int> middles;
  const auto middle = [&](int a, int b) {
    const auto [it, added] = middles.try_emplace(std::minmax(a, b), 0);
    if (added) {
      const auto at = [&](int n, int c) { return points[static_cast<std::size_t>(3 * n + c)]; };
      it->second = add(0.5 * (at(a, 0) + at(b, 0)), 0.5 * (at(a, 1) + at(b, 1)), 0.5 * (at(a, 2) + at(b, 2)));
    }
    return it->second;
  };
  const auto id = [&](int i, int j, int k) { return (i * (ny + 1) + j) * (nz + 1) + k; };
  static constexpr int kPaths[6][2][3] = {{{1, 0, 0}, {1, 1, 0}}, {{0, 1, 0}, {1, 1, 0}}, {{0, 1, 0}, {0, 1, 1}},
                                          {{0, 0, 1}, {0, 1, 1}}, {{0, 0, 1}, {1, 0, 1}}, {{1, 0, 0}, {1, 0, 1}}};
  for (int i = 0; i < nx; ++i)
    for (int j = 0; j < ny; ++j)
      for (int k = 0; k < nz; ++k)
        for (const auto& path : kPaths) {
          const int c[4] = {id(i, j, k), id(i + path[0][0], j + path[0][1], k + path[0][2]),
                            id(i + path[1][0], j + path[1][1], k + path[1][2]), id(i + 1, j + 1, k + 1)};
          tets.insert(tets.end(), c, c + 4);
          for (const auto& m : {std::pair{0, 1}, {1, 2}, {2, 0}, {3, 0}, {3, 2}, {3, 1}}) tets.push_back(middle(c[m.first], c[m.second]));
        }
  std::array<std::vector<double>, 6> stress;
  for (auto& part : stress) part.assign(points.size() / 3, 0.0);
  const auto read = [&](double squeeze) {
    fixed.clear();
    for (std::size_t n = 0; n < points.size() / 3; ++n) {
      const double x = points[3 * n];
      if (x < 1e-9) fixed.push_back(static_cast<int>(n));
      stress[0][n] = 10.0;
      stress[2][n] = x > 9.5 ? -squeeze : 0.0;
    }
    return chudware::sim::fixed_face_stress(points, tets, fixed, {&stress[0], &stress[1], &stress[2], &stress[3], &stress[4], &stress[5]},
                                            [](int) { return 250.0; });
  };
  const auto plain = read(0.0), beside = read(200.0);
  CHECK(plain.von_mises_mpa == doctest::Approx(10.0));
  CHECK_FALSE(plain.astray);
  CHECK(beside.von_mises_mpa == doctest::Approx(10.0));
  CHECK(beside.min_fos == doctest::Approx(15.0));
  CHECK(beside.astray);
}

TEST_CASE("the clamped end of a pulled tube") {
  // The clamp keeps the wall from getting narrower, which bends it, and the bending dies out within two wall thicknesses.
  // Shell theory, less what the wall has more of on its outside: 0.951, from axisymmetric elements of our own.
  double size = 0.0;
  SUBCASE("2 mm") { size = 2.0; }
  SUBCASE("3 mm") { size = 3.0; }
  const double outer = 15.0, inner = 13.0, length = 40.0, pull = 100.0;
  const double exact = 0.951 * pull * (1.0 + 0.3 * std::sqrt(3.0 / (1.0 - 0.09))) * std::sqrt(1.0 - 0.3 + 0.09);
  const auto ring = [&](double z) {
    return face([=](double u, double v) {
      const double r = inner + (outer - inner) * v;
      return json{r * std::cos(2 * kPi * u), r * std::sin(2 * kPi * u), z};
    });
  };
  const json out = solve(BRepAlgoAPI_Cut(BRepPrimAPI_MakeCylinder(outer, length).Shape(), BRepPrimAPI_MakeCylinder(inner, length).Shape()).Shape(),
                         "chudware_fixed_face_tube.step", size, ring(0.0),
                         json{{"faces", ring(length)}, {"type", "force"}, {"vector", {0.0, 0.0, pull * kPi * (outer * outer - inner * inner)}}});
  const json& s = out["summary"];
  MESSAGE("tube: peak " << s["max_von_mises_mpa"] << ", raw " << s["max_von_mises_raw_mpa"] << ", error " << s["peak_stress_mesh_error_percent"] << ", exact " << exact);
  CHECK(s["max_von_mises_mpa"].get<double>() > 0.98 * exact);
  CHECK(s["max_von_mises_mpa"].get<double>() < 1.06 * exact);
  CHECK(s["min_fos"].get<double>() == doctest::Approx(250.0 / s["max_von_mises_mpa"].get<double>()).epsilon(1e-3));
}

TEST_CASE("thicker clamped plates on coarse elements") {
  double thick = 0.0, size = 0.0;
  SUBCASE("6 mm") { thick = 6.0, size = 4.2; }
  SUBCASE("8 mm, elements as large") { thick = 8.0, size = 8.0; }
  const double radius = 50.0, pressure = 0.4;
  const double exact = 0.75 * pressure * radius * radius / (thick * thick) * std::sqrt(1.0 - 0.3 + 0.09);
  const json out = solve(
      BRepPrimAPI_MakeCylinder(radius, thick).Shape(), "chudware_fixed_face_plate6.step", size,
      face([&](double u, double v) { return json{radius * std::cos(2 * kPi * u), radius * std::sin(2 * kPi * u), thick * v}; }),
      json{{"faces", face([&](double u, double v) {
              return json{radius * v * std::cos(2 * kPi * u), radius * v * std::sin(2 * kPi * u), thick};
            })},
           {"type", "force"}, {"vector", {0.0, 0.0, -pressure * kPi * radius * radius}}});
  const json& s = out["summary"];
  MESSAGE("plate: peak " << s["max_von_mises_mpa"] << ", left out " << s["max_von_mises_masked_mpa"] << ", raw " << s["max_von_mises_raw_mpa"] << ", exact " << exact);
  // The bending falls off in a curve. A straight reading was 7 and 11 % too low.
  CHECK(s["max_von_mises_mpa"].get<double>() == doctest::Approx(exact).epsilon(size == 8.0 ? 0.05 : 0.03));
  if (size == 8.0) CHECK(warned(out, "peak_stress_coarse"));
  CHECK(s["max_von_mises_mpa"].get<double>() > 1.05 * s["max_von_mises_raw_mpa"].get<double>());
}

TEST_CASE("a pulled bar: the clamp's own error is not reported as stress") {
  const json out = bar("chudware_fixed_face_pull.step", 60.0, 2.5, {10000.0, 0.0, 0.0});
  const json& s = out["summary"];
  CHECK(s["max_von_mises_raw_mpa"].get<double>() > 1.25 * s["max_von_mises_mpa"].get<double>());
  CHECK(s["max_von_mises_mpa"].get<double>() == doctest::Approx(100.0).epsilon(0.07));
  CHECK_FALSE(warned(out, "peak excluded near fixtures"));
}

TEST_CASE("a plate too thin to read behind its fixed face says that its peak was left out") {
  const json out = solve(
      BRepPrimAPI_MakeBox(40.0, 40.0, 4.0).Shape(), "chudware_fixed_face_thin.step", 2.0,
      face([](double u, double v) { return json{20 * u, 40 * v, 0.0}; }),
      json{{"faces", face([](double u, double v) { return json{40.0, 40 * u, 4 * v}; })},
           {"type", "force"}, {"vector", {0.0, 0.0, -300.0}}});
  CHECK_FALSE(out["summary"].contains("fixed_face_at_mm"));
  CHECK(warned(out, "peak excluded near fixtures"));
}

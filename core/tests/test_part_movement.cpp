// A linear solve assumes small movements. A part that is not held, or a load far too large, gave
// ok with a safety factor of 2.5 to 5.5 beside a movement of 1e9 mm. Above ten times the part's
// own size the study is refused with the place that moves; above one time it has no safety factor.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "sim/fea_buckling.h"
#include "sim/fea_fatigue.h"
#include "sim/fea_run.h"
#include "quadratic_mesh.h"

using namespace chudware::sim;
using nlohmann::json;

namespace {

struct Mesh {
  json points = json::array(), tets = json::array();
  int nodes = 0;

  // A box of cubes with edge `h`, each cut into six tetrahedra.
  void box(std::array<double, 3> at, std::array<int, 3> n, double h) {
    const int first = nodes;
    for (int k = 0; k <= n[2]; ++k)
      for (int j = 0; j <= n[1]; ++j)
        for (int i = 0; i <= n[0]; ++i, ++nodes)
          for (const double c : {at[0] + h * i, at[1] + h * j, at[2] + h * k}) points.push_back(c);
    constexpr int paths[6][2] = {{1, 2}, {1, 4}, {2, 1}, {2, 4}, {4, 1}, {4, 2}};
    for (int k = 0; k < n[2]; ++k)
      for (int j = 0; j < n[1]; ++j)
        for (int i = 0; i < n[0]; ++i)
          for (const auto& p : paths) {
            const auto corner = [&](int bits) {
              return first + (i + (bits & 1)) +
                     (n[0] + 1) * ((j + (bits >> 1 & 1)) + (n[1] + 1) * (k + (bits >> 2 & 1)));
            };
            int t[4] = {corner(0), corner(p[0]), corner(p[0] | p[1]), corner(7)};
            // Paths with an odd order are left-handed.
            if (p[0] * 2 % 7 != p[1]) std::swap(t[1], t[2]);
            for (const int c : t) tets.push_back(c);
          }
  }
  // Every node with coordinate `axis` equal to `value`.
  json plane(int axis, double value) const {
    json out = json::array();
    for (int i = 0; i < nodes; ++i)
      if (std::abs(points[3 * i + axis].get<double>() - value) < 1e-9)
        out.push_back({points[3 * i], points[3 * i + 1], points[3 * i + 2]});
    return {{"points", out}, {"tol_mm", 0.01}};
  }
};

json study(const Mesh& mesh, const json& fixed, const json& loaded, std::array<double, 3> force) {
  return {{"points", mesh.points},
          {"tets", mesh.tets},
          {"material", {{"E_mpa", 200000.0}, {"nu", 0.3}, {"yield_mpa", 250.0},
                        {"ultimate_mpa", 400.0}, {"density_g_cm3", 7.85}, {"name", "steel"}}},
          {"fixtures", json::array({fixed})},
          {"loads", json::array({json{{"type", "force"}, {"vector", force}, {"faces", loaded}}})}};
}

// 100 x 10 x 10 mm, held at x = 0.
Mesh beam() {
  Mesh mesh;
  mesh.box({0, 0, 0}, {20, 2, 2}, 5.0);
  return mesh;
}

json cantilever(std::array<double, 3> force) {
  const Mesh mesh = beam();
  return quadratic(study(mesh, mesh.plane(0, 0), mesh.plane(0, 100), force));
}

double times(const json& result) {
  return result.at("plausibility").at("max_disp_over_bbox_diag").get<double>();
}

// The movement for 1 N, in sizes of the part.
double unit() {
  // The ratio is given to six decimals, so measure it at a load that moves the part visibly.
  static const double value = times(fea_run_static(cantilever({0, 0, -10000.0}))) / 10000.0;
  return value;
}

}  // namespace

TEST_CASE("a held cantilever with a small load is unchanged") {
  const json r = fea_run_static(cantilever({0, 0, -100.0}));
  REQUIRE_MESSAGE(r.value("ok", false), r.value("error", ""));
  CHECK(r["plausibility"]["flag"] == "ok");
  CHECK_FALSE(r["plausibility"].contains("max_disp_at_mm"));
  CHECK_FALSE(r["summary"].contains("fos_note"));
  for (const char* key : {"min_fos", "min_fos_raw", "min_fos_tresca", "min_fos_rankine"})
    CHECK(r["summary"][key].get<double>() > 1.0);
  CHECK(r.contains("factor_of_safety"));
  CHECK(r.contains("low_fos_regions"));
}

TEST_CASE("a movement past a tenth of the part's size says that the solve assumes small ones") {
  for (const auto& [size, said] : {std::pair{0.09, false}, {0.11, true}, {0.9, true}}) {
    const json r = fea_run_static(cantilever({0, 0, -size / unit()}));
    REQUIRE_MESSAGE(r.value("ok", false), r.value("error", ""));
    CHECK((r.value("warnings", json::array()).dump().find("large_movement") != std::string::npos) == said);
    CHECK(r["summary"]["min_fos"].is_number());
  }
}

TEST_CASE("a movement of twice the part's size keeps the plot and gives no safety factor") {
  const json r = fea_run_static(cantilever({0, 0, -2.0 / unit()}));
  REQUIRE_MESSAGE(r.value("ok", false), r.value("error", ""));
  CHECK(times(r) == doctest::Approx(2.0).epsilon(1e-4));
  CHECK(r["plausibility"]["flag"] == "implausible");
  CHECK(r["plausibility"]["max_disp_at_mm"][0] == 100.0);
  CHECK(r["summary"]["max_von_mises_mpa"].get<double>() > 0.0);
  CHECK(r["von_mises"].size() == r["n_nodes"].get<std::size_t>());
  for (const char* key : {"min_fos", "min_fos_raw", "min_fos_tresca", "min_fos_rankine"})
    CHECK(r["summary"][key].is_null());
  CHECK(r["summary"]["fos_note"] == "Not valid: the part moves more than its own size");
  // No factor of safety anywhere else in the reply either.
  for (const char* key : {"factor_of_safety", "element_factor_of_safety", "low_fos_regions"})
    CHECK_FALSE(r.contains(key));
  for (const auto& spot : r["hot_spots"]) CHECK_FALSE(spot.contains("factor_of_safety"));
  const std::string said = r["warnings"].dump() + r["solver_notes"].dump();
  CHECK(said.find("displacement_implausible") != std::string::npos);
  CHECK(said.find("min_fos_raw") == std::string::npos);
}

TEST_CASE("a movement of twelve times the part's size is refused with its place") {
  const json r = fea_run_static(cantilever({0, 0, -12.0 / unit()}));
  CHECK_FALSE(r.value("ok", true));
  CHECK(r["code"] == "part_not_held");
  const std::string error = r["error"];
  CHECK(error.find("The part is not held: it would move 12.0 times its own size.") !=
        std::string::npos);
  CHECK(r["plausibility"]["max_disp_at_mm"][0] == 100.0);
  CHECK_FALSE(r.contains("summary"));
  CHECK_FALSE(r.contains("von_mises"));
}

TEST_CASE("fatigue on such a result gives no life") {
  json held = cantilever({0, 0, -100.0});
  held["fatigue"] = {{"load_type", "reversed"}};
  CHECK(fea_run_fatigue(held).value("ok", false));
  for (const auto& [size, code] :
       {std::pair<double, const char*>{2.0, "movement_too_large"}, {12.0, "part_not_held"}}) {
    json large = cantilever({0, 0, -size / unit()});
    large["fatigue"] = held["fatigue"];
    const json r = fea_run_fatigue(large);
    CHECK_FALSE(r.value("ok", true));
    CHECK(r["code"] == code);
    CHECK_FALSE(r.contains("summary"));
  }
}

TEST_CASE("buckling judges the movement at the critical load") {
  // Whatever the size of the reference load. Lightly loaded from the side it stands.
  for (const double scale : {1.0, 1000.0}) {
    const json r = fea_run_buckling(cantilever({-scale, 0, 0}), 1, 1e9);
    REQUIRE_MESSAGE(r.value("ok", false), r.value("error", ""));
    CHECK(times(r) < 0.1);
    // The same number from a static solve of the same load.
    const json leaning = cantilever({-scale, 0, scale});
    const json leans = fea_run_buckling(leaning, 1, 1e9);
    REQUIRE_MESSAGE(leans.value("ok", false), leans.value("error", ""));
    CHECK(times(leans) == doctest::Approx(unit() * scale * leans["critical_load_factor"].get<double>())
                              .epsilon(0.02));
    // Under a side load alone a square cantilever tips over sideways at 4.01 sqrt(EI GJ) / L^2
    // (Timoshenko and Gere), where it has moved 1.337 sqrt(GJ / EI) = 1.08 of its length.
    const json side = fea_run_buckling(cantilever({0, 0, scale}), 1, 1e9);
    CHECK_FALSE(side.value("ok", true));
    CHECK(side["code"] == "movement_too_large");
    CHECK(times(side) == doctest::Approx(1.08 * 100.0 / 101.0).epsilon(0.15));
    CHECK_FALSE(side.contains("critical_load_factor"));
  }
}

TEST_CASE("a plank that tips off its block is refused") {
  // The block is fixed. The plank only rests on it and is pushed down beyond the block's edge.
  Mesh mesh;
  mesh.box({0, 0, 0}, {4, 4, 2}, 5.0);
  mesh.box({-20, 0, 10}, {12, 4, 1}, 5.0);
  const auto resting = [&](const json& where) {
    json s = study(mesh, mesh.plane(2, 0), where, {0, 0, -100.0});
    s["contact"] = {{"max_gap_mm", 0.1}};
    s["interfaces"] = {{"contact", {{1, 2}}}, {"default", "free"}};
    return fea_run_static(s);
  };
  const json tips = resting(mesh.plane(0, 40));
  CHECK_FALSE(tips.value("ok", true));
  MESSAGE(tips.value("error", ""));
  CHECK_FALSE(tips.contains("summary"));
  // Pushed down over the block it stays. Contact on linear elements gives no safety factor, for
  // its own reason and not because of the movement.
  json middle = json::array();
  for (const double y : {5.0, 10.0, 15.0}) middle.push_back({10.0, y, 15.0});
  const json stays = resting({{"points", middle}, {"tol_mm", 0.01}});
  REQUIRE_MESSAGE(stays.value("ok", false), stays.value("error", ""));
  CHECK(times(stays) < 1.0);
  CHECK(stays["summary"].contains("draft"));
  CHECK_FALSE(stays["summary"].contains("fos_note"));
}

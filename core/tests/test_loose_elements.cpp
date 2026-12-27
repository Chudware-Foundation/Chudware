// Loose elements hang on the part by their corners and share no face with it. A force on two of
// them on a turned L gave 7193 MPa and 0.615 mm, where an independent solve (CalculiX, second-
// order elements) gives 4.5 MPa and 0.0099 mm, and a force over the whole face showed 31 MPa
// where the part has 6.6 MPa at most. The result must say so at the number, and a real peak must
// never be marked.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <IFSelect_ReturnStatus.hxx>
#include <STEPControl_Writer.hxx>
#include <gp_Ax1.hxx>
#include <gp_Ax2.hxx>
#include <gp_Dir.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "sim/fea_fatigue.h"
#include "sim/fea_run.h"
#include "quadratic_mesh.h"
#include "sim/loose_elements.h"

using namespace chudware::sim;
using nlohmann::json;

namespace {

constexpr double kPi = 3.14159265358979323846;

json steel() {
  return {{"E_mpa", 200000.0}, {"nu", 0.3},          {"yield_mpa", 250.0},
          {"k_w_mk", 50.0},    {"density_g_cm3", 7.85}, {"name", "steel"}};
}

// ---- a 10 mm block of 2 mm cubes with one loose element on its top face ----
//
// The element stands on the block nodes (0,0), (4,0) and (0,4) of the top face, which no
// element face joins, with its tip 2 mm above. It shares three corners and no face.
struct Block {
  json points = json::array(), tets = json::array();
  bool loose;
  explicit Block(bool with_loose) : loose(with_loose) {
    for (int k = 0; k <= 5; ++k)
      for (int j = 0; j <= 5; ++j)
        for (int i = 0; i <= 5; ++i)
          for (const int c : {i, j, k}) points.push_back(2.0 * c);
    constexpr int paths[6][2] = {{1, 2}, {1, 4}, {2, 1}, {2, 4}, {4, 1}, {4, 2}};
    for (int k = 0; k < 5; ++k)
      for (int j = 0; j < 5; ++j)
        for (int i = 0; i < 5; ++i)
          for (const auto& p : paths) {
            const auto corner = [&](int bits) {
              return node(i + (bits & 1), j + (bits >> 1 & 1), k + (bits >> 2 & 1));
            };
            int t[4] = {corner(0), corner(p[0]), corner(p[0] | p[1]), corner(7)};
            // Paths with an odd order are left-handed.
            if (p[0] * 2 % 7 != p[1]) std::swap(t[1], t[2]);
            for (const int n : t) tets.push_back(n);
          }
    if (!loose) return;
    for (const double c : {1.0, 1.0, 12.0}) points.push_back(c);
    for (const int n : {node(0, 0, 5), node(2, 0, 5), node(0, 2, 5), 216}) tets.push_back(n);
  }
  static int node(int i, int j, int k) { return i + 6 * (j + 6 * k); }

  json study(json load, json fixture) const {
    json out = {{"points", points},     {"tets", tets},
                {"material", steel()},  {"fixtures", json::array({std::move(fixture)})}};
    out["loads"] = json::array({std::move(load)});
    return quadratic(std::move(out));
  }
};

json at(std::vector<std::array<double, 3>> points) {
  return {{"points", points}, {"tol_mm", 0.1}};
}
json bottom() {
  std::vector<std::array<double, 3>> points;
  for (int i = 0; i <= 5; ++i)
    for (int j = 0; j <= 5; ++j) points.push_back({2.0 * i, 2.0 * j, 0.0});
  return at(points);
}
json top() {
  std::vector<std::array<double, 3>> points;
  for (int i = 0; i <= 5; ++i)
    for (int j = 0; j <= 5; ++j) points.push_back({2.0 * i, 2.0 * j, 10.0});
  return at(points);
}
// One sloped side of the loose element, and the same with a facet of the block beside it.
json on_loose() { return at({{0, 0, 10}, {4, 0, 10}, {1, 1, 12}}); }
json on_both() { return at({{0, 0, 10}, {4, 0, 10}, {1, 1, 12}, {2, 0, 10}, {2, 2, 10}}); }

json force(const json& faces, double z = -100.0) {
  return {{"faces", faces}, {"type", "force"}, {"vector", {0.0, 0.0, z}}, {"label", "Push"}};
}
json pressure(const json& faces) {
  return {{"faces", faces}, {"type", "pressure"}, {"magnitude", 5.0}, {"label", "Oil"}};
}

bool has(const std::string& text, const char* part) {
  return text.find(part) != std::string::npos;
}

bool warned(const json& out, const char* part) {
  for (const auto& w : out.value("warnings", json::array()))
    if (w.is_string() && has(w.get<std::string>(), "loose_elements:") &&
        has(w.get<std::string>(), part))
      return true;
  return false;
}

// ---- real parts ----

gp_Trsf turned() {
  gp_Trsf t;
  for (const auto& [dir, deg] : {std::pair{gp_Dir(0, 0, 1), 50.0}, {gp_Dir(0, 1, 0), 35.0},
                                 {gp_Dir(1, 0, 0), 20.0}}) {
    gp_Trsf r;
    r.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), dir), deg * kPi / 180.0);
    t = r * t;
  }
  return t;
}

struct Part {
  std::filesystem::path path;
  gp_Trsf pose;
  Part(const TopoDS_Shape& shape, const char* name, const gp_Trsf& placed) : pose(placed) {
    path = std::filesystem::temp_directory_path() / name;
    STEPControl_Writer writer;
    REQUIRE(writer.Transfer(BRepBuilderAPI_Transform(shape, pose).Shape(), STEPControl_AsIs) ==
            IFSelect_RetDone);
    REQUIRE(writer.Write(path.string().c_str()) == IFSelect_RetDone);
  }
  ~Part() {
    std::error_code gone;
    std::filesystem::remove(path, gone);
  }
  json vec(const gp_Pnt& p) const {
    const gp_Pnt q = p.Transformed(pose);
    return {q.X(), q.Y(), q.Z()};
  }
  json dir(const gp_Dir& d, double length) const {
    const gp_Dir q = d.Transformed(pose);
    return {length * q.X(), length * q.Y(), length * q.Z()};
  }
  // The flat face of the rectangle from + [0, a] x [0, b], seen along `out`.
  json face(const gp_Pnt& from, const gp_Vec& a, const gp_Vec& b, const gp_Dir& out) const {
    json points = json::array();
    const int na = static_cast<int>(a.Magnitude() / 2.0), nb = static_cast<int>(b.Magnitude() / 2.0);
    for (int i = 0; i <= na; ++i)
      for (int j = 0; j <= nb; ++j)
        points.push_back(vec(from.Translated(a * (double(i) / na) + b * (double(j) / nb))));
    return {{"points", points}, {"tol_mm", 3.0}, {"face_normal", dir(out, 1.0)},
            {"perp_tol_mm", 0.05}};
  }
  gp_Pnt local(const json& p) const {
    return gp_Pnt(p[0], p[1], p[2]).Transformed(pose.Inverted());
  }
  json solve(double fineness, const json& fixture, const json& faces, const json& vector) const {
    return fea_run_static(
        {{"step_path", path.string()},
         {"fineness", fineness},
         {"mesh_order", 2},
         {"material", steel()},
         {"fixtures", json::array({fixture})},
         {"loads", json::array({{{"faces", faces}, {"type", "force"}, {"vector", vector}}})}});
  }
};

TopoDS_Shape l_section(double wall) {
  return BRepAlgoAPI_Fuse(BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 40, wall, 60).Shape(),
                          BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), wall, 40, 60).Shape())
      .Shape();
}

// Where the reported peak is, in the part's own axes: the first hot spot outside the clamp.
gp_Pnt peak_place(const Part& part, const json& out) {
  for (const auto& spot : out["hot_spots"])
    if (spot.value("included_in_summary", false)) return part.local(spot["location_mm"]);
  FAIL("no hot spot outside the fixture ring");
  return {};
}

}  // namespace

TEST_CASE("a load or fixture on loose elements only is refused, with the place") {
  const Block block(true);
  const auto refused = [](const json& out, const char* what) {
    const std::string error = out.value("error", "");
    CAPTURE(error);
    CHECK_FALSE(out.value("ok", true));
    CHECK(has(error, what));
    CHECK(has(error, "only on loose elements"));
    CHECK(has(error, "near [1.667, 0.3333, 10.67] mm"));
  };
  refused(fea_run_static(block.study(force(on_loose()), bottom())), "load 1 (Push)");
  refused(fea_run_static(block.study(pressure(on_loose()), bottom())), "load 1 (Oil)");
  refused(fea_run_static(block.study(force(bottom()), on_loose())), "fixture 1");
  json study = block.study(force(top()), on_loose());
  refused(fea_run_modal(study, 2), "fixture 1");
  refused(fea_run_buckling(study), "fixture 1");
  json hot = on_loose(), cold = bottom();
  hot["temp_c"] = 90.0;
  cold["temp_c"] = 20.0;
  study.erase("loads");
  study["fixtures"] = json::array({cold, hot});
  refused(fea_run_thermal(study), "fixture 2");

  study = block.study(force({{"facesets", {on_loose(), on_loose()}}}), bottom());
  refused(fea_run_static(study), "face 1 of load 1 (Push)");

  // One face query can arrive as several entries: only all of them together count.
  json split = on_loose(), rest = bottom();
  split["selector"] = rest["selector"] = "face:planar";
  study = block.study(force(top()), rest);
  study["fixtures"].push_back(split);
  CHECK(fea_run_static(study).value("ok", false));
}

TEST_CASE("one of several picked faces on loose elements only: numbers, but no verdict") {
  const Block block(true);
  json fixed = block.study(force(top()), bottom());
  fixed["fixtures"].push_back(on_loose());
  const std::pair<json, const char*> cases[] = {
      {fixed, "Not valid: fixture 2 rests only on loose elements of the mesh near "},
      {block.study(force({{"facesets", {top(), on_loose()}}}), bottom()),
       "Not valid: face 2 of load 1 (Push) acts only on loose elements of the mesh near "}};
  for (const auto& [study, why] : cases) {
    const json out = fea_run_static(study);
    REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
    const json& summary = out["summary"];
    const std::string note = summary.value("fos_note", "");
    CAPTURE(note);
    CHECK(has(note, why));
    CHECK(has(note, "near [1.667, 0.3333, 10.67] mm"));
    CHECK(warned(out, "no safety factor and no verdict"));
    CHECK(summary["max_von_mises_mpa"].get<double>() > 0.0);
    CHECK(summary["max_disp_mm"].get<double>() > 0.0);
    for (const char* key : {"min_fos", "min_fos_raw", "min_fos_tresca", "min_fos_rankine"})
      CHECK(summary[key].is_null());
    CHECK_FALSE(out.contains("factor_of_safety"));
    CHECK_FALSE(out.contains("low_fos_regions"));
  }
  json cycles = cases[1].first;
  cycles["fatigue"] = {{"ultimate_mpa", 400.0}, {"yield_mpa", 250.0}};
  const json life = fea_run_fatigue(cycles);
  REQUIRE_MESSAGE(life.value("ok", false), life.value("error", ""));
  CHECK(has(life["summary"].value("fos_note", ""), cases[1].second));
  const json buckles = fea_run_buckling(cases[1].first, 1, 1e9);
  REQUIRE_MESSAGE(buckles.value("ok", false), buckles.value("error", ""));
  CHECK(has(buckles.value("fos_note", ""), cases[1].second));
  CHECK(buckles["critical_load_factor"].get<double>() > 0.0);
}

TEST_CASE("a headline value on a loose element stays, marked, with the value elsewhere") {
  const Block block(true);
  const json solved = block.study(force(on_both()), bottom());
  const json out = fea_run_static(solved);
  REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
  CHECK(out["mesh_quality"]["loose_elements"]["elements"] == 1);
  const json& summary = out["summary"];
  CAPTURE(summary.dump());
  CHECK(warned(out, "load 1 (Push) acts partly on loose elements"));
  CHECK(warned(out, "a headline value"));
  // The tip carries part of the force: movement, stress and safety factor all come from there.
  for (const char* key : {"max_von_mises_mpa", "max_disp_mm", "min_fos", "max_von_mises_raw_mpa",
                          "min_fos_raw", "max_tresca_mpa", "min_fos_tresca", "min_fos_rankine"}) {
    CAPTURE(key);
    const json& affected = summary["loose_elements"]["affected"];
    REQUIRE(std::find(affected.begin(), affected.end(), key) != affected.end());
    CHECK(has(summary.value(std::string(key) + "_note", ""), "may be false"));
    const double here = summary[key], rest = summary["loose_elements"]["elsewhere"][key];
    if (std::string(key).rfind("min_fos", 0) == 0) CHECK(rest > here);
    else CHECK(rest < here);
    CHECK(rest > 0.0);
    CHECK(summary["loose_elements"]["elsewhere_at_mm"][key].size() == 3);
  }
  CHECK(out["hot_spots"][0]["on_loose_element"] == true);
  CHECK(out["low_fos_regions"][0]["on_loose_element"] == true);
  // Recompute the value elsewhere from the fields the result carries.
  // The loose corners are (0,0), (4,0), (0,4) on top; a cube reaches 2 mm.
  const auto beside = [&](int n) {
    const auto at = [&](int c) { return solved["points"][3 * n + c].get<double>(); };
    for (const auto& c : {std::array{0.0, 0.0}, {4.0, 0.0}, {0.0, 4.0}})
      if (std::fabs(at(0) - c[0]) < 2.5 && std::fabs(at(1) - c[1]) < 2.5 && at(2) > 7.5) return true;
    return false;
  };
  double rest = 0.0;
  for (int n = 0; n < 216; ++n)
    if (!beside(n)) rest = std::max(rest, out["von_mises"][n].get<double>());
  for (const auto& spot : out["hot_spots"])
    if (!beside(spot["node"])) CHECK_FALSE(spot.contains("on_loose_element"));
  CHECK(summary["loose_elements"]["elsewhere"]["max_von_mises_raw_mpa"].get<double>() >=
        doctest::Approx(rest).epsilon(1e-6));

  json study = block.study(force(on_both()), bottom());
  study["fatigue"] = {{"ultimate_mpa", 400.0}, {"yield_mpa", 250.0}};
  const json life = fea_run_fatigue(study);
  REQUIRE_MESSAGE(life.value("ok", false), life.value("error", ""));
  CHECK(life["summary"]["loose_elements"]["elsewhere"]["theories"]["goodman"]["sa_eq_mpa"] <
        life["summary"]["theories"]["goodman"]["sa_eq_mpa"]);
  CHECK(warned(life, "a headline value"));
}

TEST_CASE("the same block without the loose element carries no mark") {
  const Block block(false);
  const json out = fea_run_static(block.study(force(top()), bottom()));
  REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
  CHECK_FALSE(out["mesh_quality"].contains("loose_elements"));
  CHECK_FALSE(out["summary"].contains("loose_elements"));
  CHECK_FALSE(warned(out, ""));
}

TEST_CASE("the value elsewhere names every marked place that it leaves out") {
    // Five nodes in a row. The first two lie beside a contact edge, the third at an inner corner.
    const std::vector<double> points = {0, 0, 0, 1, 0, 0, 2, 0, 0, 3, 0, 0, 4, 0, 0};
    const std::vector<std::uint8_t> edge = {1, 1, 0, 0, 0}, marked = {4, 4, 2, 0, 0};
    const auto run = [&](const std::vector<double>& stress) {
        nlohmann::json summary = {{"max_von_mises_mpa", stress[0]}};
        chudware::sim::SummaryExtreme x{"max_von_mises_mpa", &stress};
        x.marked = &marked;
        chudware::sim::mark_extremes(summary, "contact_edges", edge, points, {x},
                                     [](const std::string&) { return std::string("Follows the mesh."); });
        return summary;
    };
    const auto both = run({500, 400, 300, 200, 100});
    CHECK(both["contact_edges"]["elsewhere"]["max_von_mises_mpa"] == 200.0);
    CHECK(both["contact_edges"]["also_left_out"] == nlohmann::json::array({"inner_corner"}));
    CHECK(both["max_von_mises_mpa_note"].get<std::string>().find("also leaves out the sharp inner corners") != std::string::npos);
    CHECK(chudware::sim::own_value(both, "max_von_mises_mpa") == 200.0);
    // A corner that holds less than the rest of the part takes nothing away.
    const auto one = run({500, 400, 150, 200, 100});
    CHECK(one["contact_edges"]["elsewhere"]["max_von_mises_mpa"] == 200.0);
    CHECK_FALSE(one["contact_edges"].contains("also_left_out"));
}

TEST_CASE("the lowest temperature over time on a loose element is marked") {
  // Cold air on the loose element and the face around it, over a block at 20 degrees.
  json study = Block(true).study(force(on_both()), bottom());
  study["fixtures"][0]["temp_c"] = 20.0;
  study["material"]["cp_j_kgk"] = 460.0;
  study["loads"] = json::array(
      {json{{"type", "convection"}, {"faces", on_both()}, {"h", 5000.0}, {"t_amb_c", -50.0}}});
  study["transient"] = {{"t_end_s", 5.0}, {"dt_s", 0.5}, {"t_init_c", 20.0}};
  const json out = fea_run_thermal(study);
  REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
  const json& summary = out["summary"];
  CAPTURE(summary.dump());
  REQUIRE(summary.contains("max_temp_time_s"));
  CHECK(has(summary.value("min_temp_c_note", ""), "may be false"));
  CHECK(summary["loose_elements"]["elsewhere"]["min_temp_c"].get<double>() >
        summary["min_temp_c"].get<double>());
}

// The mesher used to leave loose elements on tilted parts and rarely does now, so this mesh of an
// L with 5 mm legs is made here, with one loose element on the loaded leg. The force along the held
// leg bends that leg by the same moment over its whole length, and the loaded leg by less, so the
// real peak is in the held leg.
TEST_CASE("a real peak away from the loose element stays unmarked") {
  static constexpr int kLong = 17, kDeep = 5, kWall = 2;  // nodes; cells of 2.5 mm
  const auto node = [](int i, int j, int k) { return i + kLong * (j + kLong * k); };
  json points = json::array(), tets = json::array();
  for (int k = 0; k < kDeep; ++k)
    for (int j = 0; j < kLong; ++j)
      for (int i = 0; i < kLong; ++i)
        for (const int c : {i, j, k}) points.push_back(2.5 * c);
  constexpr int paths[6][2] = {{1, 2}, {1, 4}, {2, 1}, {2, 4}, {4, 1}, {4, 2}};
  for (int k = 0; k + 1 < kDeep; ++k)
    for (int j = 0; j + 1 < kLong; ++j)
      for (int i = 0; i + 1 < kLong; ++i) {
        if (i >= kWall && j >= kWall) continue;
        for (const auto& p : paths) {
          const auto corner = [&](int bits) {
            return node(i + (bits & 1), j + (bits >> 1 & 1), k + (bits >> 2 & 1));
          };
          int t[4] = {corner(0), corner(p[0]), corner(p[0] | p[1]), corner(7)};
          if (p[0] * 2 % 7 != p[1]) std::swap(t[1], t[2]);  // odd orders are left-handed
          for (const int n : t) tets.push_back(n);
        }
      }
  for (const double c : {1.0, 26.0, 12.0}) points.push_back(c);
  for (const int n : {node(0, 10, 4), node(2, 10, 4), node(0, 12, 4), kLong * kLong * kDeep})
    tets.push_back(n);
  const auto end = [&](int axis) {
    std::vector<std::array<double, 3>> out;
    for (int k = 0; k < kDeep; ++k)
      for (int across = 0; across <= kWall; ++across)
        out.push_back(axis == 0 ? std::array{40.0, 2.5 * across, 2.5 * k}
                                : std::array{2.5 * across, 40.0, 2.5 * k});
    return at(out);
  };
  json load = force(end(1));
  load["vector"] = {50.0, 0.0, 0.0};
  const json out = fea_run_static(quadratic(
      {{"points", points}, {"tets", tets}, {"material", steel()},
       {"fixtures", json::array({end(0)})}, {"loads", json::array({load})}}));
  REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
  CHECK(out["mesh_quality"]["loose_elements"]["elements"] == 1);
  CAPTURE(out["summary"].dump());
  CHECK_FALSE(out["summary"].contains("max_von_mises_mpa_note"));
  CHECK_FALSE(out["summary"].contains("min_fos_note"));
  for (const auto& spot : out["hot_spots"])
    if (spot.value("included_in_summary", false)) {
      CHECK(spot["location_mm"][1].get<double>() <= 5.0 + 1e-6);
      CHECK_FALSE(spot.contains("on_loose_element"));
      break;
    }
}

TEST_CASE("a real peak in a sharp inner corner or at a hole is not called a mesh fault") {
  // Opened by a force on one leg while the other is held: the peak is the inner corner.
  const auto corner = [](const Part& part, double fineness) {
    return part.solve(fineness, part.face({40, 0, 0}, {0, 5, 0}, {0, 0, 60}, gp_Dir(1, 0, 0)),
                      part.face({0, 40, 0}, {5, 0, 0}, {0, 0, 60}, gp_Dir(0, 1, 0)),
                      part.dir(gp_Dir(1, 0, 0), 500.0));
  };
  const auto unmarked = [](const json& out) {
    REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
    CAPTURE(out["summary"].dump());
    CAPTURE(out["mesh_quality"].value("loose_elements", json()).dump());
    CHECK_FALSE(out["summary"].contains("loose_elements"));
    CHECK_FALSE(has(out["summary"].value("max_von_mises_mpa_note", ""), "loose element"));
  };
  for (const bool turn : {false, true}) {
    CAPTURE(turn);
    const gp_Trsf pose = turn ? turned() : gp_Trsf();
    const Part l(l_section(5.0), "chudware_loose_corner.step", pose);
    // Bending alone gives 75 MPa on the outer face of the leg. The mesh must be fine enough for
    // the corner to read more.
    const json out = corner(l, 0.4);
    unmarked(out);
    const gp_Pnt at = peak_place(l, out);
    MESSAGE("corner peak at " << at.X() << ", " << at.Y() << ", " << at.Z() << ": "
                              << out["summary"]["max_von_mises_mpa"] << " MPa, loose "
                              << out["mesh_quality"].value("loose_elements", json()).dump());
    // Within one element of the inner edge.
    CHECK(std::hypot(at.X() - 5.0, at.Y() - 5.0) <
          out["mesh_quality"]["char_len_mm"].get<double>());

    // A 100 x 40 x 6 mm plate with a 6 mm hole, pulled at its ends.
    const Part plate(BRepAlgoAPI_Cut(BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 100, 40, 6).Shape(),
                                     BRepPrimAPI_MakeCylinder(
                                         gp_Ax2(gp_Pnt(50, 20, -1), gp_Dir(0, 0, 1)), 3.0, 8.0)
                                         .Shape())
                         .Shape(),
                     "chudware_loose_hole.step", pose);
    const json pulled = plate.solve(
        0.3, plate.face({0, 0, 0}, {0, 40, 0}, {0, 0, 6}, gp_Dir(-1, 0, 0)),
        plate.face({100, 0, 0}, {0, 40, 0}, {0, 0, 6}, gp_Dir(1, 0, 0)),
        plate.dir(gp_Dir(1, 0, 0), 2400.0));
    unmarked(pulled);
    const gp_Pnt hole = peak_place(plate, pulled);
    // 10 MPa in the plate; Kt on the full section is about 3.1 (Peterson, d/W = 0.15).
    const double peak = pulled["summary"]["max_von_mises_mpa"];
    MESSAGE("hole peak at " << hole.X() << ", " << hole.Y() << ": " << peak << " MPa, loose "
                            << pulled["mesh_quality"].value("loose_elements", json()).dump());
    CHECK(std::hypot(hole.X() - 50.0, hole.Y() - 20.0) < 4.0);
    CHECK(peak == doctest::Approx(31.0).epsilon(0.1));
  }
}

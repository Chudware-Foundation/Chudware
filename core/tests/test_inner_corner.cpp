// The stress at a sharp inner corner has no finite value: it rises with every finer mesh at a rate
// that the angle alone sets (Williams 1952, 37 % for every halving at a square corner). The result
// must say so at the number, give the value for the rest of the part, and never mark a peak that a
// finer mesh does settle.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <BRepAdaptor_Curve.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakePolygon.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepFilletAPI_MakeFillet.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakePrism.hxx>
#include <IFSelect_ReturnStatus.hxx>
#include <STEPControl_Writer.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <gp_Ax1.hxx>
#include <gp_Ax2.hxx>
#include <gp_Trsf.hxx>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <tuple>
#include <vector>

#include <nlohmann/json.hpp>

#include "sim/fea_adaptive.h"
#include "sim/fea_fatigue.h"
#include "sim/fea_run.h"
#include "sim/inner_corner.h"
#include "sim/mesher.h"

using namespace chudware::sim;
using nlohmann::json;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDepth = 10.0;

// Legs of 40 mm, walls of 10 mm, 10 mm deep. The inner edge runs along z at x = y = 10.
TopoDS_Shape bracket(double radius = 0.0) {
  TopoDS_Shape l =
      BRepAlgoAPI_Cut(BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 40, 40, kDepth).Shape(),
                      BRepPrimAPI_MakeBox(gp_Pnt(10, 10, -1), 40, 40, kDepth + 2).Shape())
          .Shape();
  if (radius <= 0.0) return l;
  BRepFilletAPI_MakeFillet round(l);
  for (TopExp_Explorer it(l, TopAbs_EDGE); it.More(); it.Next()) {
    const BRepAdaptor_Curve c(TopoDS::Edge(it.Current()));
    const gp_Pnt p = c.Value(0.5 * (c.FirstParameter() + c.LastParameter()));
    if (p.Distance(gp_Pnt(10, 10, kDepth / 2)) < 1e-6) {
      round.Add(radius, TopoDS::Edge(it.Current()));
      break;
    }
  }
  return round.Shape();
}

TopoDS_Shape prism(const std::vector<gp_Pnt>& outline, double depth) {
  BRepBuilderAPI_MakePolygon wire;
  for (const gp_Pnt& p : outline) wire.Add(p);
  wire.Close();
  return BRepPrimAPI_MakePrism(BRepBuilderAPI_MakeFace(wire.Wire()).Face(), gp_Vec(0, 0, depth)).Shape();
}

struct Part {
  std::filesystem::path path;
  gp_Trsf pose;
  Part(const TopoDS_Shape& shape, const char* name, const gp_Trsf& placed = {}) : pose(placed) {
    path = std::filesystem::temp_directory_path() / name;
    STEPControl_Writer writer;
    REQUIRE(writer.Transfer(BRepBuilderAPI_Transform(shape, pose, true).Shape(), STEPControl_AsIs) ==
            IFSelect_RetDone);
    REQUIRE(writer.Write(path.string().c_str()) == IFSelect_RetDone);
  }
  ~Part() {
    std::error_code gone;
    std::filesystem::remove(path, gone);
  }
  json vec(const gp_Vec& v) const {
    const gp_Vec q = v.Transformed(pose);
    return {q.X(), q.Y(), q.Z()};
  }
  // The flat face of the rectangle from + a, + b, seen along `out`.
  json face(const gp_Pnt& from, const gp_Vec& a, const gp_Vec& b, const gp_Vec& out) const {
    json points = json::array();
    for (int i = 0; i <= 10; ++i)
      for (int j = 0; j <= 10; ++j) {
        const gp_Pnt p = from.Translated(a * (i / 10.0) + b * (j / 10.0)).Transformed(pose);
        points.push_back({p.X(), p.Y(), p.Z()});
      }
    return {{"points", points}, {"tol_mm", 3.0}, {"face_normal", vec(out)}, {"perp_tol_mm", 0.05}};
  }
  gp_Pnt local(const json& p) const {
    return gp_Pnt(p[0], p[1], p[2]).Transformed(pose.Inverted());
  }
  json study(double size_mm, const json& fixed, const json& pushed, const gp_Vec& force) const {
    return {{"step_path", path.string()},
            {"target_size_mm", size_mm},
            {"mesh_order", 2},
            {"material", {{"E_mpa", 200000.0}, {"nu", 0.3}, {"yield_mpa", 250.0},
                          {"density_g_cm3", 7.85}, {"name", "steel"}}},
            {"fixtures", json::array({fixed})},
            {"loads", json::array({{{"faces", pushed}, {"type", "force"}, {"vector", vec(force)}}})}};
  }
  struct Edge {
    double size_mm;     // cube root of the mean volume of the elements that touch the inner edge
    double stress_mpa;  // mean von Mises over the middle of the edge: one node alone scatters with its elements
  };
  Edge along_edge(double size_mm, const json& solved) const {
    MeshOptions options;
    options.order = 2;
    options.target_size_mm = size_mm;
    options.inner_corner_ratio = 4.0;  // as every study does
    const MeshOut mesh = mesh_step(path.string(), options);
    REQUIRE_MESSAGE(mesh.ok, mesh.error);
    const auto stress = solved["von_mises"].get<std::vector<double>>();
    REQUIRE(3 * stress.size() == mesh.points.size());
    const auto on_edge = [](const gp_Pnt& q) { return std::hypot(q.X() - 10.0, q.Y() - 10.0) < 1e-6; };
    double volume = 0.0, sum = 0.0;
    int count = 0, nodes = 0;
    for (std::size_t i = 0; i < stress.size(); ++i) {
      const gp_Pnt q = local({mesh.points[3 * i], mesh.points[3 * i + 1], mesh.points[3 * i + 2]});
      if (!on_edge(q) || std::abs(q.Z() - kDepth / 2) > 0.3 * kDepth) continue;
      sum += stress[i];
      ++nodes;
    }
    for (std::size_t e = 0; e < mesh.tets.size(); e += 10) {
      gp_Pnt q[4];
      bool touches = false;
      for (std::size_t k = 0; k < 4; ++k) {
        const double* p = &mesh.points[static_cast<std::size_t>(mesh.tets[e + k]) * 3];
        q[k] = local({p[0], p[1], p[2]});
        touches = touches || on_edge(q[k]);
      }
      if (!touches) continue;
      volume += std::abs(gp_Vec(q[0], q[1]).DotCross(gp_Vec(q[0], q[2]), gp_Vec(q[0], q[3]))) / 6.0;
      ++count;
    }
    REQUIRE(count > 0);
    REQUIRE(nodes > 3);
    return {std::cbrt(volume / count), sum / nodes};
  }
  // Held at the end of one leg, pushed across the end of the other, so the corner bends open.
  json bent(double size_mm) const {
    return study(size_mm, face(gp_Pnt(0, 40, 0), gp_Vec(10, 0, 0), gp_Vec(0, 0, kDepth), gp_Vec(0, 1, 0)),
                 face(gp_Pnt(40, 0, 0), gp_Vec(0, 10, 0), gp_Vec(0, 0, kDepth), gp_Vec(1, 0, 0)),
                 gp_Vec(0, -500, 0));
  }
};

json solve(const json& study) {
  json out = fea_run_static(study);
  REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
  return out;
}

std::string warning(const json& out) {
  for (const auto& w : out.value("warnings", json::array()))
    if (w.is_string() && w.get<std::string>().rfind("inner_corner_peak:", 0) == 0) return w;
  return {};
}

void unmarked(const json& out) {
  CAPTURE(out["summary"].dump());
  CHECK_FALSE(out["summary"].contains("inner_corner"));
  CHECK_FALSE(out["summary"].contains("peak_stress_converges"));
  CHECK(warning(out).empty());
}

}  // namespace

TEST_CASE("the rise per halving follows the angle of the material") {
  CHECK(inner_corner_rise(180.0) == doctest::Approx(0.0).epsilon(1e-6));
  // Published exponents: 0.5445 at 270 degrees, 0.6736 at 225, 0.5122 at 300, 1/2 for a crack.
  CHECK(inner_corner_rise(225.0) == doctest::Approx(std::exp2(1.0 - 0.6736) - 1.0).epsilon(1e-3));
  CHECK(inner_corner_rise(270.0) == doctest::Approx(std::exp2(1.0 - 0.5445) - 1.0).epsilon(1e-3));
  CHECK(inner_corner_rise(300.0) == doctest::Approx(std::exp2(1.0 - 0.5122) - 1.0).epsilon(1e-3));
  CHECK(inner_corner_rise(360.0) == doctest::Approx(std::sqrt(2.0) - 1.0).epsilon(1e-6));
}

TEST_CASE("inner edges come from the drawing, with their angle") {
  const auto l = sharp_inner_edges(bracket(), 2.0);
  REQUIRE(l.size() == 1);
  CHECK(l[0].material_deg == doctest::Approx(270.0));
  // 2 V / A of the bracket: 7000 mm3 over 3000 mm2.
  CHECK(l[0].wall_mm == doctest::Approx(2.0 * 7000.0 / 3000.0).epsilon(1e-9));
  for (const auto& p : l[0].points) {
    CHECK(p[0] == doctest::Approx(10.0));
    CHECK(p[1] == doctest::Approx(10.0));
  }
  CHECK(sharp_inner_edges(bracket(3.0), 2.0).empty());
  CHECK(sharp_inner_edges(BRepPrimAPI_MakeBox(10, 10, 10).Shape(), 2.0).empty());

  // A flat-bottomed hole: the rim at the bottom is an inner corner, the rim at the top is not.
  const TopoDS_Shape drilled =
      BRepAlgoAPI_Cut(BRepPrimAPI_MakeBox(30, 30, 20).Shape(),
                      BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(15, 15, 8), gp_Dir(0, 0, 1)), 6, 20).Shape())
          .Shape();
  const auto rim = sharp_inner_edges(drilled, 2.0);
  REQUIRE(rim.size() == 1);
  CHECK(rim[0].material_deg == doctest::Approx(270.0));
  CHECK(rim[0].points.size() > 8);
  for (const auto& p : rim[0].points) CHECK(p[2] == doctest::Approx(8.0));

  // A shallow bend, 20 and 10 degrees off flat.
  const auto bend = [](double deg) {
    const double rise = 20.0 * std::tan(deg * kPi / 180.0);
    return prism({{0, 0, 0}, {40, 0, 0}, {40, 10 + rise, 0}, {20, 10, 0}, {0, 10, 0}}, 10);
  };
  const auto shallow = sharp_inner_edges(bend(20.0), 2.0);
  REQUIRE(shallow.size() == 1);
  CHECK(shallow[0].material_deg == doctest::Approx(200.0));
  CHECK(sharp_inner_edges(bend(10.0), 2.0).empty());
}

TEST_CASE("a peak at a sharp inner corner is marked, rises as the theory says, and the rest settles") {
  const Part part(bracket(), "chudware_inner_corner_l.step");
  std::vector<double> peak, rest, moved;
  std::vector<Part::Edge> edge;
  for (const double size : {4.0, 2.0, 1.0}) {
    CAPTURE(size);
    const json out = solve(part.bent(size));
    const json& summary = out["summary"];
    CAPTURE(summary.dump());
    REQUIRE(summary.contains("inner_corner"));
    const json& corner = summary["inner_corner"];
    CHECK(summary["peak_stress_converges"] == false);
    CHECK(corner["material_angle_deg"] == 270.0);
    CHECK(corner["rise_per_halving_pct"].get<double>() == doctest::Approx(37.1).epsilon(0.005));
    for (const char* key : {"max_von_mises_mpa", "min_fos", "max_principal_mpa"}) {
      CAPTURE(key);
      const json& affected = corner["affected"];
      CHECK(std::find(affected.begin(), affected.end(), key) != affected.end());
      CHECK(summary.value(std::string(key) + "_note", "").find("sharp inner corner") != std::string::npos);
    }
    const gp_Pnt at = part.local(corner["at_mm"]["max_von_mises_mpa"]);
    CHECK(std::hypot(at.X() - 10.0, at.Y() - 10.0) < size);
    CHECK(warning(out).find("37 %") != std::string::npos);
    CHECK(out["hot_spots"][0]["at_inner_corner"] == true);
    peak.push_back(summary["max_von_mises_mpa"]);
    rest.push_back(corner["elsewhere"]["max_von_mises_mpa"]);
    edge.push_back(part.along_edge(size, out));
    moved.push_back(summary["max_disp_mm"]);
    MESSAGE("h ", size, " mm: peak ", peak.back(), " MPa, elsewhere ", rest.back(), " MPa beyond ",
            corner["left_out_mm"].get<double>(), " mm, movement ", summary["max_disp_mm"].get<double>());
    CHECK(rest.back() < peak.back());
  }
  for (std::size_t i = 1; i < peak.size(); ++i) CHECK(peak[i] / peak[i - 1] > 1.15);
  // 37.1 % per halving of the elements at the edge.
  const double finer = edge.front().size_mm / edge.back().size_mm, higher = edge.back().stress_mpa / edge.front().stress_mpa;
  MESSAGE("elements at the edge ", finer, " times smaller, the stress along it ", higher, " times higher");
  CHECK(finer > 3.0);
  CHECK(higher == doctest::Approx(std::pow(finer, std::log2(1.371))).epsilon(0.08));
  // Coarse elements in the corner alone made this 1 % too stiff.
  CHECK(moved.front() == doctest::Approx(moved.back()).epsilon(0.006));
  // The elements at the edge lie inside 0.4 of the wall from the first mesh on.
  for (const double r : rest) CHECK(r == doctest::Approx(rest.back()).epsilon(0.05));
}

TEST_CASE("the same corner with a radius settles and is not marked") {
  const Part part(bracket(4.0), "chudware_inner_corner_round.step");
  const json coarse = solve(part.bent(2.0)), fine = solve(part.bent(1.0));
  unmarked(coarse);
  unmarked(fine);
  const double a = coarse["summary"]["max_von_mises_mpa"], b = fine["summary"]["max_von_mises_mpa"];
  MESSAGE("radius 4 mm: ", a, " then ", b, " MPa");
  CHECK(a == doctest::Approx(b).epsilon(0.05));
}

TEST_CASE("a turned part is marked at the same place") {
  gp_Trsf turn, move;
  turn.SetRotation(gp_Ax1(gp_Pnt(0, 0, 0), gp_Dir(1, 2, 3)), 0.7);
  move.SetTranslation(gp_Vec(120, -45, 60));
  const Part part(bracket(), "chudware_inner_corner_turned.step", move * turn);
  const json out = solve(part.bent(2.0));
  REQUIRE(out["summary"].contains("inner_corner"));
  const gp_Pnt at = part.local(out["summary"]["inner_corner"]["at_mm"]["max_von_mises_mpa"]);
  CHECK(std::hypot(at.X() - 10.0, at.Y() - 10.0) < 2.0);
}

TEST_CASE("stress that runs along an inner edge has a real value") {
  // The L pulled along its length: 1000 N over 700 mm2, the same everywhere. With no sideways shrinking, or the held
  // end would hinder it and put a real peak on the edge.
  const Part part(bracket(), "chudware_inner_corner_pull.step");
  const json end = part.face(gp_Pnt(0, 0, 0), gp_Vec(40, 0, 0), gp_Vec(0, 40, 0), gp_Vec(0, 0, -1));
  json other = part.face(gp_Pnt(0, 0, kDepth), gp_Vec(40, 0, 0), gp_Vec(0, 40, 0), gp_Vec(0, 0, 1));
  json pull = part.study(2.0, end, other, gp_Vec(0, 0, 1000));
  pull["material"]["nu"] = 0.0;
  const json out = solve(pull);
  unmarked(out);
  CHECK(out["summary"]["max_von_mises_mpa"].get<double>() == doctest::Approx(1000.0 / 700.0).epsilon(1e-3));
}

TEST_CASE("a peak away from the inner corner is the part's own") {
  // The free leg of the bracket is narrow and bends far from the corner.
  const TopoDS_Shape stepped =
      BRepAlgoAPI_Fuse(bracket(), BRepPrimAPI_MakeBox(gp_Pnt(30, 0, 0), 60, 3, kDepth).Shape()).Shape();
  const Part part(BRepAlgoAPI_Cut(stepped, BRepPrimAPI_MakeCylinder(
                                               gp_Ax2(gp_Pnt(70, -1, kDepth / 2), gp_Dir(0, 1, 0)), 2.5, 10)
                                               .Shape())
                      .Shape(),
                  "chudware_inner_corner_hole.step");
  // Pull the thin strip: the hole in it carries the peak.
  const json out = solve(part.study(
      1.5, part.face(gp_Pnt(0, 0, 0), gp_Vec(0, 40, 0), gp_Vec(0, 0, kDepth), gp_Vec(-1, 0, 0)),
      part.face(gp_Pnt(90, 0, 0), gp_Vec(0, 3, 0), gp_Vec(0, 0, kDepth), gp_Vec(1, 0, 0)),
      gp_Vec(500, 0, 0)));
  CAPTURE(out["summary"].dump());
  const json affected =
      out["summary"].value("inner_corner", json::object()).value("affected", json::array());
  CHECK(std::find(affected.begin(), affected.end(), "max_von_mises_mpa") == affected.end());
}

TEST_CASE("only the stress that falls away from the edge belongs to it") {
  // A bar of 1 mm cells along x with the inner edge at its end, and a wall thick enough for the
  // reach to be 8 mm. The stress falls from the edge with 2 % of noise.
  static constexpr int kLong = 13;
  std::vector<double> points, falling, risen;
  std::vector<int> tets;
  const auto node = [](int i, int j, int k) { return i + kLong * (j + 2 * k); };
  for (int k = 0; k < 2; ++k)
    for (int j = 0; j < 2; ++j)
      for (int i = 0; i < kLong; ++i) {
        points.insert(points.end(), {double(i), double(j), double(k)});
        const double own = 100.0 / std::sqrt(i + 0.5) * ((i + j + k) % 2 ? 1.02 : 0.98);
        falling.push_back(own);
        risen.push_back(i >= 4 && i <= 6 ? 90.0 : own);  // a hole there
      }
  constexpr int paths[6][2] = {{1, 2}, {1, 4}, {2, 1}, {2, 4}, {4, 1}, {4, 2}};
  for (int i = 0; i + 1 < kLong; ++i)
    for (const auto& p : paths)
      for (const int bits : {0, p[0], p[0] | p[1], 7})
        tets.push_back(node(i + (bits & 1), bits >> 1 & 1, bits >> 2 & 1));
  const std::vector<InnerEdge> edge = {{270.0, 20.0, 0.05, {{0, 0, 0}, {0, 0, 1}}}};
  const auto last = [&](const InnerCornerZone& zone) {
    int cell = -1;
    for (std::size_t n = 0; n < zone.edge.size(); ++n)
      if (zone.edge[n] >= 0) cell = std::max(cell, static_cast<int>(n) % kLong);
    return cell;
  };
  CHECK(last(inner_corner_zone(edge, points, tets, 4, falling)) == 8);
  CHECK(last(inner_corner_zone(edge, points, tets, 4, risen)) == 3);
}

TEST_CASE("fatigue life and adaptive refinement carry the mark on") {
  const Part part(bracket(), "chudware_inner_corner_life.step");
  json study = part.bent(2.0);
  study["fatigue"] = {{"ultimate_mpa", 400.0}, {"yield_mpa", 250.0}};
  const json life = fea_run_fatigue(study);
  REQUIRE_MESSAGE(life.value("ok", false), life.value("error", ""));
  CAPTURE(life["summary"].dump());
  REQUIRE(life["summary"].contains("inner_corner"));
  CHECK(life["summary"]["inner_corner"]["elsewhere"]["theories"]["goodman"]["sa_eq_mpa"] <
        life["summary"]["theories"]["goodman"]["sa_eq_mpa"]);
  CHECK_FALSE(warning(life).empty());

  json adapt = part.bent(3.0);
  adapt["adapt"] = {{"max_passes", 2}, {"eta_target", 0.001}};
  const json refined = fea_run_adaptive(adapt);
  REQUIRE_MESSAGE(refined.value("ok", false), refined.value("error", ""));
  CHECK(refined["summary"].contains("inner_corner"));
  CHECK_FALSE(warning(refined).empty());
}

TEST_CASE("an accelerometer anywhere on a part with an inner corner is taken, and reads at its own place") {
  const Part part(bracket(), "chudware_inner_corner_shaken.step");
  json shaken = part.bent(8.0);
  shaken.erase("loads");
  json places = json::array();
  for (int i = 0; i < 12; ++i) places.push_back({40.0 - 1.7 * i, 0.0, i % 2 ? 5.0 : kDepth});
  shaken["base_motion"] = {{"direction", {0, 1, 0}}, {"accel_g", 1.0}, {"sweep_hz", {20.0, 5000.0}}, {"response_at", places}};
  const json out = fea_run_modal(shaken, 3);
  REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
  const json& read = out["shaking"]["response_at"];
  REQUIRE(read.size() == places.size());
  for (std::size_t i = 0; i < places.size(); ++i)
    for (int k = 0; k < 3; ++k) CHECK(read[i]["at_mm"][k].get<double>() == doctest::Approx(places[i][k].get<double>()).epsilon(1e-6));
  // The size that stands for the whole mesh is that of its large elements, not of the many small ones at the corner.
  MeshOptions options;
  options.order = 2;
  options.target_size_mm = 3.0;
  const MeshOut plain = mesh_step(part.path.string(), options);
  options.inner_corner_ratio = 4.0;
  const MeshOut fine = mesh_step(part.path.string(), options);
  REQUIRE(plain.ok);
  REQUIRE(fine.ok);
  CAPTURE(plain.edge_typical_mm);
  CAPTURE(fine.edge_typical_mm);
  CHECK(fine.edge_median_mm < 0.85 * plain.edge_median_mm);
  CHECK(fine.edge_typical_mm > 0.95 * plain.edge_typical_mm);
}

TEST_CASE("the warning about an inner corner names a life and a safety factor in words") {
  const std::vector<InnerEdge> edges = {[] { InnerEdge e; e.material_deg = 270.0; return e; }()};
  const InnerCornerZone zone{{0, -1}, {0.0, 5.0}};
  for (const auto& [key, says, rest] : {std::tuple{"life_s", "the shortest life lies", "it is 90 s."}, {"life_sweeps", "the shortest life lies", "it is 90 sweeps."},
                                        {"endurance_fos", "the lowest endless-life factor lies", "it is 90."}}) {
    const std::vector<double> field = {10.0, 90.0};
    json summary = {{key, 10.0}};
    const std::string text = mark_inner_corner(summary, zone, edges, {0, 0, 0, 5, 0, 0}, {{key, &field, false}});
    CAPTURE(text);
    CHECK(text.find(says) != std::string::npos);
    CHECK(text.find("raises the stress by up to 37 %") != std::string::npos);
    CHECK(text.find(rest) != std::string::npos);
  }
}

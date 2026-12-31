// What a result keeps for playing it as an animation: the states of a transient run, whether a
// static result grows with the load, and the frequencies beside the mode shapes in the file.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <BRepPrimAPI_MakeBox.hxx>
#include <STEPControl_Writer.hxx>
#include <gp_Pnt.hxx>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <nlohmann/json.hpp>

#include "sim/fea_run.h"
#include "sim/load_path.h"
#include "sim/mesher.h"
#include "sim/part_place.h"

using namespace chudware::sim;
using nlohmann::json;

namespace {

const std::filesystem::path kStep =
    std::filesystem::temp_directory_path() / "chudware_animation_bar.step";
const std::filesystem::path kVtu =
    std::filesystem::temp_directory_path() / "chudware_animation_bar.vtu";

// A 60 x 10 x 10 mm bar held at x = 0.
json study() {
  STEPControl_Writer writer;
  REQUIRE(writer.Transfer(BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 60.0, 10.0, 10.0).Shape(),
                          STEPControl_AsIs) == IFSelect_RetDone);
  REQUIRE(writer.Write(kStep.string().c_str()) == IFSelect_RetDone);
  json held = {{"points", json::array()}, {"tol_mm", 0.01}};
  for (int j = 0; j <= 20; ++j)
    for (int k = 0; k <= 20; ++k) held["points"].push_back({0.0, 0.5 * j, 0.5 * k});
  return {{"step_path", kStep.string()}, {"vtu_path", kVtu.string()},
          {"target_size_mm", 5.0},       {"mesh_order", 2},
          {"material", {{"E_mpa", 200000.0}, {"nu", 0.3}, {"yield_mpa", 250.0}, {"k_w_mk", 50.0},
                        {"cp_j_kgk", 460.0}, {"density_g_cm3", 7.85}}},
          {"fixtures", json::array({held})}};
}

json push_at_end() {
  json end = {{"points", json::array()}, {"tol_mm", 0.01}};
  for (int j = 0; j <= 20; ++j)
    for (int k = 0; k <= 20; ++k) end["points"].push_back({60.0, 0.5 * j, 0.5 * k});
  return json::array({{{"type", "force"}, {"vector", {0.0, 0.0, -100.0}}, {"faces", end}}});
}

std::string file_text() {
  std::ifstream file(kVtu);
  return {std::istreambuf_iterator<char>(file), {}};
}
bool has(const std::string& text, const char* part) {
  return text.find(part) != std::string::npos;
}

}  // namespace

TEST_CASE("a transient run keeps evenly spaced states, and the file holds them") {
  json heat = study();
  heat["fixtures"][0]["temp_c"] = 80.0;
  heat["transient"] = {{"t_end_s", 5.0}, {"dt_s", 0.5}, {"t_init_c", 20.0}};
  const json plain = fea_run_thermal(heat);
  REQUIRE_MESSAGE(plain.value("ok", false), plain.value("error", ""));
  CHECK_FALSE(plain.contains("plot_frames"));

  heat["transient"]["plot_frames"] = 5;
  const json out = fea_run_thermal(heat);
  REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
  CHECK(out["frames"] == plain["frames"]);
  CHECK(out["temperature"] == plain["temperature"]);
  const json& states = out["plot_frames"];
  REQUIRE(states.size() == 6);
  for (int i = 0; i < 6; ++i) CHECK(states[i]["t_s"].get<double>() == doctest::Approx(i));
  double apart = 0.0;
  for (std::size_t n = 0; n < out["temperature"].size(); ++n)
    apart = std::max(apart, std::fabs(states[5]["temperature"][n].get<double>() -
                                      out["temperature"][n].get<double>()));
  CHECK(apart < 1e-3);
  CHECK(states[1]["max_temp_c"].get<double>() == doctest::Approx(80.0));
  // Away from the hot end the bar goes on warming up.
  CHECK(states[2]["min_temp_c"].get<double>() < states[5]["min_temp_c"].get<double>());
  const std::string text = file_text();
  CHECK(has(text, "Name=\"temperature@0\""));
  CHECK(has(text, "Name=\"temperature@5\""));

  heat["transient"]["plot_frames"] = 1000;
  CHECK(has(fea_run_thermal(heat).value("error", ""), "plot_frames"));
}

TEST_CASE("heat over few time steps says how far its temperatures can be off") {
  json heat = study();
  heat["fixtures"][0]["temp_c"] = 80.0;
  const auto run = [&](double dt) {
    heat["transient"] = {{"t_end_s", 5.0}, {"dt_s", dt}, {"t_init_c", 20.0}};
    return fea_run_thermal(heat);
  };
  const json fine = run(0.01);
  REQUIRE_MESSAGE(fine.value("ok", false), fine.value("error", ""));
  CHECK_FALSE(has(fine.value("warnings", json::array()).dump(), "few_time_steps"));
  for (const double dt : {5.0, 1.0}) {
    const json rough = run(dt);
    REQUIRE_MESSAGE(rough.value("ok", false), rough.value("error", ""));
    CHECK(has(rough.value("warnings", json::array()).dump(), "few_time_steps"));
    double apart = 0.0;
    for (std::size_t n = 0; n < fine["temperature"].size(); ++n)
      apart = std::max(apart, std::fabs(rough["temperature"][n].get<double>() - fine["temperature"][n].get<double>()));
    MESSAGE("steps of ", dt, " s: ", apart, " C off at most, said ", 60.0 * 0.27 * dt / 5.0);
    CHECK(apart > 0.02 * 60.0 * 0.27 * dt / 5.0);
    CHECK(apart < 1.3 * 60.0 * 0.27 * dt / 5.0);
  }
}

TEST_CASE("a static result says whether it grows in proportion to the load") {
  json push = study();
  push["loads"] = push_at_end();
  const json linear = fea_run_static(push);
  REQUIRE_MESSAGE(linear.value("ok", false), linear.value("error", ""));
  CHECK(proportional_to_load(linear));
  CHECK(has(file_text(), "Name=\"proportional_to_load\" NumberOfTuples=\"1\" format=\"ascii\"> 1<"));
  // Half of the load gives half of the result, which is what an animation of it draws.
  push["loads"][0]["vector"][2] = -50.0;
  const json half = fea_run_static(push);
  CHECK(half["summary"]["max_disp_mm"].get<double>() ==
        doctest::Approx(0.5 * linear["summary"]["max_disp_mm"].get<double>()).epsilon(1e-4));
  CHECK(half["summary"]["max_von_mises_mpa"].get<double>() ==
        doctest::Approx(0.5 * linear["summary"]["max_von_mises_mpa"].get<double>()).epsilon(1e-3));

  const auto with = [](const char* key, json value) { return json{{key, std::move(value)}}; };
  const json touching = json::parse(R"({"interfaces": {"contact": [{"a": 0}]}})");
  CHECK_FALSE(proportional_to_load(with("contact", touching)));
  CHECK(proportional_to_load(with("contact", json::parse(R"({"interfaces": {"contact": []}})"))));
  CHECK_FALSE(proportional_to_load(with("contact", json{{"enabled", true}})));
  CHECK_FALSE(proportional_to_load(with("plasticity", json{{"max_equivalent_plastic_strain", 0.01}})));
  CHECK(proportional_to_load(with("plasticity", json{{"max_equivalent_plastic_strain", 0.0}})));
}

TEST_CASE("a part shaken along three axes in one run gives what three runs give, and their wear adds up") {
  json shaken = study();
  shaken["material"]["endurance_mpa"] = 20.0;
  shaken["material"]["ultimate_mpa"] = 400.0;
  shaken["loads"] = push_at_end();
  const json motion = {{"accel_g", 2.0}, {"sweep_hz", {20.0, 5000.0}}, {"sweep_oct_min", 2.0}, {"psd", {{20.0, 0.01}, {2000.0, 0.01}}},
                       {"duration_s", 60.0}, {"shock_levels", {{100.0, 20.0}, {5000.0, 200.0}}}};
  const auto run = [&](const char* key, const json& along) {
    json s = shaken;
    s["base_motion"] = motion;
    s["base_motion"][key] = along;
    const json out = fea_run_modal(s, 6);
    REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
    return out["shaking"];
  };
  const std::vector<json> ways = {{1, 0, 0}, {0, 2, 0}, {0, 0.6, 0.8}};
  const json together = run("axes", ways);
  REQUIRE(together["axes"].size() == 3);
  CHECK(together["axes"][1]["name"] == "Y");
  CHECK(together["axes"][2]["name"] == "(0, 0.6, 0.8)");
  double sum = 0.0, most = 0.0;
  for (const char* kind : {"sine", "random", "shock"}) CHECK(together[kind]["von_mises"].size() == together[kind]["movement"].size() / 3);
  for (std::size_t i = 0; i < 3; ++i) {
    json alone = run("direction", ways[i]);
    for (const char* kind : {"sine", "random", "shock"}) {
      CAPTURE(i);
      CAPTURE(kind);
      CHECK(together[kind]["max_von_mises_mpa"].get<double>() >= together["axes"][i][kind]["max_von_mises_mpa"].get<double>());
      if (together[kind]["direction"] == together["axes"][i]["direction"]) CHECK(together[kind]["von_mises"] == alone[kind]["von_mises"]);
      for (const char* field : {"von_mises", "movement"}) alone[kind].erase(field);
      for (const auto& [key, value] : alone[kind].items()) {  // down to the last digit but the rounding of a sum in another order
        CAPTURE(key);
        if (value.is_number()) CHECK(together["axes"][i][kind][key].get<double>() == doctest::Approx(value.get<double>()).epsilon(1e-5));
      }
      CHECK(together["axes"][i][kind]["supports"].size() == alone[kind]["supports"].size());
      CHECK(together["axes"][i][kind]["supports"][0]["max_force_n"].get<double>() ==
            doctest::Approx(alone[kind]["supports"][0]["max_force_n"].get<double>()).epsilon(1e-5));
    }
    const double used = alone["life"]["used"];
    sum += used, most = std::max(most, used);
  }
  const json& life = together["life"];
  MESSAGE("life of all: ", life.dump(), ", each axis at its own worst place: ", sum);
  CHECK(life["used"].get<double>() <= 1.0001 * sum);
  CHECK(life["used"].get<double>() >= 0.9999 * most);
  double axes = 0.0, kinds = 0.0;
  for (const json& share : life["used_by_axis"]) axes += share.get<double>();
  for (const json& share : life["used_by"]) kinds += share.get<double>();
  CHECK(axes == doctest::Approx(life["used"].get<double>()).epsilon(1e-4));
  CHECK(kinds == doctest::Approx(axes).epsilon(1e-4));

  // Three times along one axis wears three times as much.
  const double thrice = run("axes", {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}})["life"]["used"], once = run("direction", {0, 0, 1})["life"]["used"];
  CHECK(thrice == doctest::Approx(3.0 * once).epsilon(1e-4));

  json wrong = shaken;
  wrong["base_motion"] = motion;
  wrong["base_motion"]["axes"] = {{1, 0, 0}, {0, 0, 0}};
  CHECK(has(fea_run_modal(wrong, 3).value("error", ""), "one of them has no length"));
  wrong["base_motion"]["axes"] = {{1, 0, 0}};
  wrong["base_motion"]["direction"] = {0, 0, 1};
  CHECK(has(fea_run_modal(wrong, 3).value("error", ""), "not both"));
}

TEST_CASE("a modal study with shaking supports reports stress, and refuses what it cannot read") {
  json shaken = study();
  shaken["base_motion"] = {{"direction", {0, 0, 3}}, {"accel_g", 2.0}, {"sweep_hz", {20.0, 5000.0}}};
  const json out = fea_run_modal(shaken, 3);
  REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
  const json& sine = out["shaking"]["sine"];
  CHECK(sine["von_mises"].size() == out["n_nodes"].get<std::size_t>());
  CHECK(sine["movement"].size() == 3 * sine["von_mises"].size());
  double highest = 0.0;
  for (const json& s : sine["von_mises"]) highest = std::max(highest, s.get<double>());
  CHECK(sine["max_von_mises_raw_mpa"].get<double>() == highest);
  CHECK(sine["max_von_mises_mpa"].get<double>() <= highest);
  CHECK(sine.contains("min_fos"));
  CHECK_FALSE(sine.contains("endurance_fos"));  // the material has no fatigue strength
  CHECK_FALSE(out["shaking"].contains("random"));
  CHECK_FALSE(sine.contains("peak_parts_mpa"));
  CHECK_FALSE(out["shaking"].contains("response_at"));

  // Accelerometers sit on the part, where they were asked for or nearest to it, and none beside it.
  json watched = shaken;
  watched["base_motion"]["response_at"] = json::array({{60.1, 10.0, 10.0}, {30.0, 5.0, 10.0}});
  const json seen = fea_run_modal(watched, 3);
  REQUIRE_MESSAGE(seen.value("ok", false), seen.value("error", ""));
  REQUIRE(seen["shaking"]["response_at"].size() == 2);
  const json& corner = seen["shaking"]["response_at"][0];
  CHECK(corner["node"].get<std::size_t>() < seen["n_nodes"].get<std::size_t>());
  for (const auto& [axis, mm] : {std::pair{0, 60.0}, {1, 10.0}, {2, 10.0}}) CHECK(corner["at_mm"][axis].get<double>() == doctest::Approx(mm));
  const json& between = seen["shaking"]["response_at"][1];
  double shares = 0.0;
  for (const json& w : between["weights"]) shares += w[1].get<double>();
  CHECK(shares == doctest::Approx(1.0));
  for (const auto& [axis, mm] : {std::pair{0, 30.0}, {1, 5.0}, {2, 10.0}}) CHECK(between["at_mm"][axis].get<double>() == doctest::Approx(mm));
  watched["base_motion"]["response_at"] = json::array({{100.0, 10.0, 10.0}, {30.0, 5.0, 10.0}});
  CHECK(has(fea_run_modal(watched, 3).value("error", ""), "away from the part"));

  // The same with a load that stays on the part.
  json loaded = shaken;
  loaded["loads"] = push_at_end();
  const json both = fea_run_modal(loaded, 3);
  REQUIRE_MESSAGE(both.value("ok", false), both.value("error", ""));
  const json& judged = both["shaking"]["sine"];
  const double steady = judged["peak_parts_mpa"]["steady"], shaking = judged["peak_parts_mpa"]["shaking"];
  CHECK(steady > 0.0);
  CHECK(shaking > 0.0);
  CHECK(judged["max_von_mises_mpa"].get<double>() > std::max(steady, shaking));
  CHECK(judged["max_von_mises_mpa"].get<double>() <= 1.02 * (steady + shaking));
  CHECK(judged["min_fos"].get<double>() < sine["min_fos"].get<double>());

  // The error of the rigid clamp in the elements beside it passes the ultimate strength here, the stress of the face
  // does not. It must not take the strength away.
  json still = loaded;
  still["base_motion"]["accel_g"] = 1e-3;
  const double raw = fea_run_modal(still, 3)["shaking"]["sine"]["max_von_mises_raw_mpa"], ultimate = 1.05 * steady;
  REQUIRE(raw > ultimate);
  loaded["material"]["ultimate_mpa"] = ultimate;
  loaded["material"]["endurance_mpa"] = 100.0;
  const json near_it = fea_run_modal(loaded, 3);
  const double left = near_it["shaking"]["sine"]["endurance_fos"];
  const double machined = 85.0 * std::min(1.0, 4.51 * std::pow(ultimate, -0.265));
  MESSAGE("steady ", steady, " MPa, raw ", raw, ", endless-life factor ", left);
  CHECK(left == doctest::Approx(machined * (1.0 - steady / ultimate) / shaking).epsilon(0.15));

  // A steady pull above the ultimate strength leaves nothing to swing against.
  loaded["material"]["ultimate_mpa"] = 0.2 * steady;
  loaded["material"]["endurance_mpa"] = 100.0;
  loaded["material"]["yield_mpa"] = 1e5;  // so that only cracking is told
  const json torn = fea_run_modal(loaded, 3);
  CHECK(torn["shaking"]["sine"]["endurance_fos"].get<double>() == 0.0);
  CHECK(torn["warnings"].dump().find("what stays on the part alone pulls harder") != std::string::npos);

  // A sine too strong to be stood for ever: how long at its worst frequency, and with a sweep rate how many sweeps.
  json tired = shaken;
  tired["material"]["endurance_mpa"] = 0.1 * shaking;
  tired["material"]["ultimate_mpa"] = shaking;
  tired["material"]["yield_mpa"] = 1e5;
  const json stays = fea_run_modal(tired, 3);
  REQUIRE_MESSAGE(stays.value("ok", false), stays.value("error", ""));
  CHECK(stays["shaking"]["sine"]["life_s"].get<double>() > 0.0);
  CHECK_FALSE(stays["shaking"]["sine"].contains("life_factor"));
  CHECK(has(stays["warnings"].dump(), "at the frequency that is worst for it"));
  tired["base_motion"]["sweep_oct_min"] = 2.0;
  const json once = fea_run_modal(tired, 3);
  REQUIRE_MESSAGE(once.value("ok", false), once.value("error", ""));
  const double sweeps = once["shaking"]["sine"]["life_sweeps"];
  CHECK(sweeps > 0.0);
  CHECK(once["shaking"]["sine"]["life_factor"].get<double>() == doctest::Approx(sweeps).epsilon(1e-4));
  tired["base_motion"]["sweeps"] = sweeps / 2;
  CHECK(has(fea_run_modal(tired, 3)["warnings"].dump(), "in the first sweep, 2 times as many as there are, and it should last 4 times as many"));
  tired["base_motion"]["sweeps"] = sweeps / 5;
  const json enough = fea_run_modal(tired, 3);
  CHECK(enough["shaking"]["sine"]["life_factor"].get<double>() == doctest::Approx(5.0).epsilon(1e-3));
  CHECK_FALSE(has(enough["warnings"].dump(), "cracks_while_shaking"));

  // Alone the sine leaves enough. With random shaking and with other tests its share counts, at one place.
  CHECK(enough["shaking"]["life"]["life_factor"].get<double>() == doctest::Approx(5.0).epsilon(1e-3));
  CHECK(enough["shaking"]["life"]["enough"].get<bool>());
  tired["base_motion"]["psd"] = {{20.0, 0.01}, {2000.0, 0.01}};
  CHECK_FALSE(fea_run_modal(tired, 3)["shaking"].contains("life"));  // nobody said how long it shakes
  tired["base_motion"]["duration_s"] = 1.0;
  const double second = fea_run_modal(tired, 3)["shaking"]["random"]["life_s"];
  tired["base_motion"]["duration_s"] = second / 5;
  const json summed = fea_run_modal(tired, 3);
  // One mode does nearly all, so both tire the same place.
  const json& life = summed["shaking"]["life"];
  CHECK(life["life_factor"].get<double>() == doctest::Approx(2.5).epsilon(0.02));
  CHECK(life["used"].get<double>() == doctest::Approx(life["used_by"]["sine"].get<double>() + life["used_by"]["random"].get<double>()).epsilon(1e-4));
  CHECK_FALSE(life["enough"].get<bool>());
  CHECK(has(summed["warnings"].dump(), "all the shaking together takes 0.4 times the life of the part"));
  tired["base_motion"].erase("psd");
  tired["base_motion"]["life_used"] = 0.1;
  const json before = fea_run_modal(tired, 3);
  CHECK(before["shaking"]["life"]["life_factor"].get<double>() == doctest::Approx(1.0 / 0.3).epsilon(1e-3));
  CHECK(has(before["warnings"].dump(), "with the tests before, takes 0.3 times"));

  for (const auto& [text, says] : {std::pair{R"({"direction": [0, 0, 0], "sweep_hz": [20]})", "direction"},
                                   {R"({"damping": 0, "sweep_hz": [20]})", "damping"},
                                   {R"({"damping_levels": [[20, 0.01], [90, 1]], "sweep_hz": [20]})", "damping_levels"},
                                   {R"({"damping_levels": [[20, 0.01], [20, 0.02], [90, 0.02]], "sweep_hz": [20]})", "damping_levels"},
                                   {R"({"accel_g": -1, "sweep_hz": [20]})", "accel_g"},
                                   {R"({"sweep_hz": [0, 20]})", "sweep_hz"},
                                   {R"({"psd": [[20, 0.01]]})", "psd"},
                                   {R"({"psd": [[20, 0.01], [20, 0.02]]})", "psd"},
                                   {R"({"level": 2, "sweep_hz": [20]})", "unknown key: level"},
                                   {R"({"duration_s": 0, "psd": [[20, 0.01], [90, 0.02]]})", "duration_s"},
                                   {R"({"sweep_oct_min": 0, "sweep_hz": [20, 90]})", "sweep_oct_min must be positive"},
                                   {R"({"sweep_oct_min": 2, "sweep_hz": [20]})", "runs through a band"},
                                   {R"({"sweep_oct_min": 2, "psd": [[20, 0.01], [90, 0.02]]})", "runs through a band"},
                                   {R"({"sweeps": 2, "sweep_hz": [20, 90]})", "needs the sweep rate"},
                                   {R"({"response_at": [[1, 2]], "sweep_hz": [20]})", "response_at"},
                                   {R"({"accel_g": 1})", "sweep_hz, sine_levels, psd or shock_levels"}}) {
    CAPTURE(text);
    shaken["base_motion"] = json::parse(text);
    const json refused = fea_run_modal(shaken, 3);
    CHECK_FALSE(refused.value("ok", true));
    CHECK(has(refused.value("error", ""), says));
  }
}

TEST_CASE("the file of a modal study names the frequency of each shape") {
  const json out = fea_run_modal(study(), 2);
  REQUIRE_MESSAGE(out.value("ok", false), out.value("error", ""));
  CHECK(has(file_text(), "Name=\"freqs_hz\" NumberOfTuples=\"2\""));
  std::filesystem::remove(kStep);
  std::filesystem::remove(kVtu);
}

TEST_CASE("a value between nodes is read at its own place") {
  study();
  for (const int order : {1, 2}) {
    chudware::sim::MeshOptions options;
    options.target_size_mm = 7.0;
    options.order = order;
    const auto mesh = chudware::sim::mesh_step(kStep.string(), options);
    REQUIRE_MESSAGE(mesh.error.empty(), mesh.error);
    // What the elements can follow exactly: a plane, and with ten nodes a parabola.
    const auto field = [&](const Eigen::Vector3d& p) { return 1.0 + p.x() - 2.0 * p.y() + (order == 2 ? 0.1 * p.x() * p.x() - 0.2 * p.y() * p.z() : 0.0); };
    const auto look = [&](const Eigen::Vector3d& p) { return chudware::sim::place_on_part(mesh.points, mesh.tets, mesh.nodes_per_elem, p); };
    for (int i = 0; i < 60; ++i) {
      const Eigen::Vector3d p(std::fmod(7.31 * i, 60.0), std::fmod(3.17 * i, 10.0), i % 3 ? std::fmod(1.93 * i, 10.0) : 10.0);
      const auto place = look(p);
      CHECK(place.away_mm < 1e-9);
      double sum = 0.0;
      for (const auto& [node, share] : place.weights) sum += share * field(Eigen::Vector3d::Map(&mesh.points[3 * static_cast<std::size_t>(node)]));
      CHECK(sum == doctest::Approx(field(p)).epsilon(1e-9));
    }
    // Beside the part: straight off a face, an edge and a corner.
    CHECK(look({31.0, 4.0, 13.0}).away_mm == doctest::Approx(3.0));
    CHECK(look({31.0, 13.0, 14.0}).away_mm == doctest::Approx(5.0));
    const auto corner = look({62.0, -1.0, 12.0});
    CHECK(corner.away_mm == doctest::Approx(3.0));
    REQUIRE(corner.weights.size() == 1);
    CHECK(corner.weights[0].first == corner.node);
  }
}

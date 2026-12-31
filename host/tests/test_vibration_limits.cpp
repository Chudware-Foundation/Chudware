// Words for the limits of a vibration study (ui/sim/vibration_limits.h).
#include "ui/sim/vibration_limits.h"

#include <cstdio>

static int failures = 0;
static void check(bool ok, const char *what, const std::string &got = "") {
  if (ok) return;
  ++failures;
  std::printf("FAILED: %s\n  got: %s\n", what, got.c_str());
}

int main() {
  using nlohmann::json;
  using ui::vibration::limits;
  const auto entry = [](const char *name, json limit, json actual, bool passed) {
    return json{{"check", name}, {"limit", limit}, {"actual", actual}, {"passed", passed}};
  };
  const auto verdict = [](json checks) { return limits(json{{"checks", checks}}); };

  check(limits(json()).text.empty(), "no limits, no words");

  auto r = verdict(json::array({entry("max_peak_accel_g", 50.0, 39.2, true), entry("max_grms", 9.0, 8.0, true)}));
  check(!r.over && !r.open, "both held");
  check(r.text == "Within the limits: peak response 39.2 g, limit 50 g, random response 8 g, limit 9 g.", "held", r.text);

  r = verdict(json::array({entry("max_peak_accel_g", 10.0, 39.2, false), entry("max_grms", 9.0, 8.0, true)}));
  check(r.over && r.peakOver && !r.randomOver && !r.open, "only the peak is over");
  check(r.text == "Outside the limits: peak response 39.2 g, limit 10 g.", "over", r.text);

  // Under the limit, but the solver says that resonances in the band are missing.
  r = verdict(json::array({entry("max_peak_accel_g", 50.0, 39.2, false)}));
  check(!r.over && r.open, "missing resonances are no pass");
  check(r.text == "Not confirmed: peak response 39.2 g is under 50 g, but resonances are missing.", "missing", r.text);

  r = verdict(json::array({entry("max_peak_accel_g", 10.0, 39.2, false), entry("max_grms", 9.0, json(), false)}));
  check(r.over && r.open, "over and not checked");
  check(r.text == "Outside the limits: peak response 39.2 g, limit 10 g. Not confirmed: the random response has a "
                  "limit but no random vibration was entered.", "both", r.text);

  // A safety factor is a lower limit.
  r = verdict(json::array({entry("min_safety_factor", 1.5, 1.2, false), entry("min_endurance_factor", 1.0, 2.0, true)}));
  check(r.over && !r.peakOver && !r.randomOver, "too low a factor");
  check(r.text == "Outside the limits: safety factor 1.2, limit 1.5.", "factor", r.text);
  r = verdict(json::array({entry("min_safety_factor", 1.5, 3.0, false)}));
  check(r.text == "Not confirmed: safety factor 3 is above 1.5, but resonances are missing.", "open factor", r.text);

  auto cracks = entry("min_endurance_factor", 1.0, 2.0, false);
  cracks["reason"] = "a changing load cracks the part at the sharp inner corner first";
  r = verdict(json::array({cracks}));
  check(r.open && r.text == "Not confirmed: endless-life factor 2 is above 1, but a sharp inner corner cracks before the rest.", "open corner", r.text);

  using ui::vibration::strength;
  {  // a core is judged by itself, and fails the part
    const nlohmann::json shaking = {{"sine", {{"min_fos", 3.0}, {"directional", {{"verdict", "fail"}, {"headline", "It breaks."}, {"fos", 0.8}}}}}};
    check(strength(shaking).text.find("Cores, plies and thin facings are judged by themselves") != std::string::npos, "the words for the metal say who judges the core");
    check(ui::vibration::joint(shaking).first == "fail", "a core that breaks is told");
    check(ui::vibration::directionalFactor(shaking) == 0.8, "its own factor");
    check(!ui::vibration::directionalFactor(shaking, "fos_raw"), "none beside a held face");
  }
  check(strength(json::object()).text.empty(), "no stress, no words");
  auto part = strength({{"sine", {{"min_fos", 3.0}, {"endurance_fos", 1.4}}}});
  check(!part.fails && part.text == "The part carries this vibration for as long as it lasts.", "holds", part.text);
  part = strength({{"sine", {{"min_fos", 3.0}, {"endurance_fos", 1.4}}}, {"random", {{"min_fos", 2.0}, {"endurance_fos", 0.8}}}});
  check(part.fails && *part.fos == 2.0 && part.text == "The part does not yield, but it cracks after some time at this level.",
        "cracks", part.text);
  part = strength({{"sine", {{"min_fos", 0.5}, {"endurance_fos", 0.2}}}});
  check(part.fails && part.text == "The part yields while it shakes.", "yields", part.text);
  // At a sharp inner corner the value follows the mesh: the rest of the part decides.
  part = strength({{"sine", {{"min_fos", 0.5}, {"inner_corner", {{"affected", {"min_fos"}}, {"elsewhere", {{"min_fos", 2.5}}}}}}}});
  check(!part.fails && *part.fos == 2.5 && part.text == "The part does not yield while it shakes.", "corner", part.text);

  // But nothing says that it stands a changing load for ever, unless the corner is as far from cracking as the rest.
  json corner = {{"random", {{"min_fos", 3.0}, {"endurance_fos", 0.9}, {"life_s", 4e4},
                             {"inner_corner", {{"affected", {"min_fos", "endurance_fos", "life_s"}},
                                               {"elsewhere", {{"min_fos", 6.0}, {"endurance_fos", 2.0}, {"life_s", 1e9}}}}}}}};
  part = strength(corner);
  check(!part.fails && part.open && *part.endures == 2.0 && part.text.find("no verdict on how long it lasts") != std::string::npos, "corner in vibration", part.text);
  corner["random"]["inner_corner"]["elsewhere"]["endurance_fos"] = 0.8;
  corner["random"]["inner_corner"]["elsewhere"]["life_s"] = 720.0;
  part = strength(corner);
  check(part.fails && !part.open && part.text.find("cracks after about 12 min") != std::string::npos, "the rest cracks too", part.text);
  corner["random"]["inner_corner"] = {{"affected", {"max_von_mises_mpa"}}, {"elsewhere", {{"max_von_mises_mpa", 1.0}}}};
  corner["random"]["endurance_fos"] = 15.0;
  part = strength(corner);
  check(!part.open && part.text == "The part carries this vibration for as long as it lasts.", "a corner that is far from cracking", part.text);

  // Random vibration has an end. A part that lasts four times as long passes, if the sine does not tire it.
  json tiring = {{"sine", {{"min_fos", 3.0}, {"endurance_fos", 1.4}}},
                 {"random", {{"min_fos", 2.0}, {"endurance_fos", 0.6}, {"life_s", 720.0}}}};
  part = strength(tiring);
  check(part.fails && part.text == "The part does not yield, but it cracks after about 12 min of random vibration.", "says when", part.text);
  tiring["random"]["life_factor"] = 3.0;
  check(strength(tiring).fails, "three times is too short", strength(tiring).text);
  tiring["random"]["life_factor"] = 6.0;
  part = strength(tiring);
  check(!part.fails && part.text == "The part does not yield, and it lasts 6 times as long as the random vibration.", "long enough", part.text);
  tiring["sine"]["endurance_fos"] = 0.9;
  check(strength(tiring).fails, "the sine has no end", strength(tiring).text);
  // A sine that sweeps has one: how many sweeps there are.
  json swept = tiring;
  swept["sine"]["life_sweeps"] = 4300.0;
  part = strength(swept);
  check(part.fails && part.text == "The part does not yield, but it cracks after about 4300 sweeps of the sine.", "says how many", part.text);
  swept["sine"]["life_sweeps"] = 0.2;
  check(strength(swept).text == "The part does not yield, but it cracks after less than one sweep of the sine.", "not even one", strength(swept).text);
  swept["sine"]["life_sweeps"] = 4300.0;
  swept["sine"]["life_factor"] = 5.0;
  part = strength(swept);
  check(!part.fails && part.text == "The part does not yield, and it lasts 5 times as many sweeps as there are.", "enough sweeps", part.text);
  swept["life"] = {{"life_factor", 4.5}, {"enough", true}, {"of", "the part"}, {"used_before", 0.02}};
  part = strength(swept);
  check(!part.fails && part.text == "The part does not yield, and it lasts 4.5 times as long as all its vibration tests.", "all tests", part.text);
  swept["life"] = {{"life_factor", 2.7}, {"enough", false}, {"of", "the part"}};
  part = strength(swept);
  check(part.fails && part.text == "The part does not yield, but all its vibration together tires the part too much: it lasts 2.7 times as long, "
                                   "and should last 4 times.", "both together", part.text);
  swept.erase("life");
  swept["random"]["life_factor"] = 2.0;
  check(strength(swept).fails, "the random part still tires it", strength(swept).text);
  tiring["random"]["endurance_fos"] = 1.2;
  check(!strength(tiring).life, "a part that stands it for ever has no time for it", strength(tiring).text);
  tiring["random"]["endurance_fos"] = 0.6;
  tiring["random"]["life_s"] = 1e9;
  check(!strength(tiring).life, "a part that never cracks has no time for it", strength(tiring).text);
  check(ui::vibration::timeText(40) == "40 s" && ui::vibration::timeText(1e4) == "2.8 h" && ui::vibration::timeText(1e6) == "12 days", "times in words", ui::vibration::timeText(1e6));

  // A shock comes once: it has no endless-life factor, but it can break what the vibration does not.
  part = strength({{"sine", {{"min_fos", 3.0}, {"endurance_fos", 1.4}}}, {"shock", {{"min_fos", 2.0}}}});
  check(part.text == "The part carries the shock, and the vibration for as long as it lasts.", "a shock is named", part.text);
  check(!part.fails && *part.fos == 2.0 && *part.endures == 1.4, "shock holds", part.text);
  part = strength({{"sine", {{"min_fos", 3.0}, {"endurance_fos", 1.4}}}, {"shock", {{"min_fos", 0.9}}}});
  check(part.fails && part.text == "The part yields while it shakes.", "shock breaks", part.text);

  using ui::vibration::loaded;
  check(!loaded(json()) && !loaded({{"sine", {{"min_fos", 2.0}}}}), "shaking alone");
  check(loaded({{"random", {{"peak_parts_mpa", {{"steady", 12.0}, {"shaking", 30.0}}}}}}), "with a steady load");

  using ui::vibration::joint;
  check(joint(json()).first.empty() && joint({{"sine", {{"min_fos", 2.0}}}}).first.empty(), "no bolts, no joint");
  json bolted = {{"sine", {{"bolts", {{"verdict", "pass"}, {"headline", "It holds."}}}}},
                 {"random", {{"bolts", {{"verdict", "fail"}, {"headline", "It slips."}}}}},
                 {"shock", {{"bolts", {{"verdict", "marginal"}, {"headline", "Little margin."}}}}}};
  check(joint(bolted).first == "fail" && joint(bolted).second == "In the random vibration: It slips.", "the worst joint", joint(bolted).second);
  json welded = {{"sine", {{"bolts", {{"verdict", "pass"}, {"headline", "It holds."}}}, {"welds", {{"verdict", "fail"}, {"headline", "The welds are not strong enough."}}}}}};
  check(joint(welded).first == "fail" && joint(welded).second == "In the steady vibration: The welds are not strong enough.", "a weld is a joint too", joint(welded).second);

  // Along three axes in one study: the picture's axis is the hardest for the stress, another one may be it for the rest.
  using ui::vibration::axes;
  using ui::vibration::axisNames;
  check(axisNames(axes(json(), 3)) == "X, Y and Z" && axisNames(axes(json(), 1)) == "Y" && axisNames(axes(json(), -1)) == "Z", "the axis picked");
  check(axisNames(axes("xyz", 2)) == "X, Y and Z" && axisNames(axes(json{0, 0.6, 0.8}, 2)) == "(0, 0.6, 0.8)", "an authored direction");
  check(axisNames(axes(json{{1, 0, 0}, {0, 0, -2}}, 2)) == "X and Z", "two of them");
  check(axes(json{1, 0}, 2).empty() && axes("down", 2).empty() && axes(json::array(), 2).empty(), "not a direction");
  const json x = {{"name", "X"}, {"direction", {1, 0, 0}},
                  {"sine", {{"min_fos", 3.0}, {"endurance_fos", 0.9}, {"life_sweeps", 40.0}, {"life_factor", 2.0},
                            {"bolts", {{"verdict", "fail"}, {"headline", "It slips."}}}}}};
  const json z = {{"name", "Z"}, {"direction", {0, 0, 1}},
                  {"sine", {{"min_fos", 2.0}, {"endurance_fos", 1.1}, {"life_sweeps", 900.0}, {"life_factor", 45.0},
                            {"bolts", {{"verdict", "pass"}, {"headline", "It holds."}}}}}};
  json both = {{"sine", z["sine"]}, {"axes", {x, z}}, {"life", {{"life_factor", 1.9}, {"enough", false}}}};
  both["sine"]["direction"] = z["direction"];
  part = strength(both);
  check(*part.fos == 2.0 && *part.endures == 0.9 && *part.sweeps == 40.0 && *part.sweepLives == 2.0 && part.fails, "the worst of all axes", part.text);
  check(joint(both).first == "fail" && joint(both).second == "In the steady vibration, along X: It slips.", "the axis that slips", joint(both).second);
  check(ui::vibration::along(both, both["sine"]) == ", along Z" && ui::vibration::along(z, z["sine"]).empty(), "the axis of the picture");
  const auto judged = limits({{"checks", {{{"check", "min_safety_factor"}, {"axis", "X"}, {"limit", 4.0}, {"actual", 3.0}, {"passed", false}}}}});
  check(judged.text == "Outside the limits: safety factor 3 along X, limit 4.", "a limit along one axis", judged.text);

  // Accelerometers: one line for each place and axis, and one curve for each place.
  using ui::vibration::readings;
  check(readings(json()).empty() && readings({{"harmonic", {{"peak_accel_g", 3.0}}}}).empty(), "nobody asked for a place");
  const auto place = [](double g, double hz) { return json{{"peak_accel_g", g}, {"peak_freq_hz", hz}}; };
  json shown = place(5.0, 80.0);
  shown["accel_g"] = {1.0, 5.0, 2.0};
  auto read = readings({{"harmonic", {{"at", json::array({shown, place(1.0, 90.0)})}}}, {"random", {{"ok", false}}}});
  check(read.size() == 2 && read[0].name == "1" && *read[0].peak == 5.0 && *read[1].hz == 90.0 && !read[0].rms, "two places");
  check(read[0].curve.size() == 3 && read[1].curve.empty(), "their curves");
  read = readings({{"harmonic", {{"at", json::array({shown})}, {"axes", {{{"name", "X"}, {"at", json::array({place(5.0, 80.0)})}},
                                                                             {{"name", "Z"}, {"at", json::array({place(2.0, 70.0)})}}}}}},
                   {"random", {{"axes", {{{"at", json::array({{{"grms", 6.0}}})}}, {{"at", json::array({{{"grms", 7.0}}})}}}}}}});
  check(read.size() == 2 && read[1].name == "1, along Z" && *read[1].peak == 2.0 && *read[1].rms == 7.0 && read[1].curve.empty(), "along each axis");

  if (failures == 0) std::printf("vibration limits: all checks passed\n");
  return failures == 0 ? 0 : 1;
}

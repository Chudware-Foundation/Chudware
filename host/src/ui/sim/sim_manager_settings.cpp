// Study settings that have no field of their own in the setup pages: the "Advanced parameters"
// card, the "Face matching" card and the values of a material entered for one study.
//
// studySettings() describes what a study kind's solver reads; everything else a stored study
// holds (keys an agent added) is listed by settings_model's otherSettings(). studyCovered() names
// what the setup pages already show, so no setting appears twice.
#include "sim_manager_internal.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "../settings_form.h"
#include "../sim_topology.h"

namespace ui {

using form::Setting;

void addHeatSchedule(const std::string &path, const nlohmann::json &schedule,
                     const std::string &group, std::vector<Setting> &out) {
  out.push_back(form::choice(path, "Pattern",
                             {{nlohmann::json(), "Constant", "On for the whole study."},
                              {{{"duty", 0.5}, {"period_s", 1.0}}, "On and off",
                               "Switches on and off in a repeating cycle.", "duty"},
                              {{{"points", {{0.0, 1.0}, {1.0, 0.0}}}}, "Steps",
                               "Changes at the times you list.", "points"}})
                    .in(group));
  if (!schedule.is_object())
    return;
  if (schedule.contains("duty")) {
    out.push_back(form::number(path + "/duty", "On for this share")
                      .in(group).range(0.0, 1.0).required()
                      .tip("Part of each cycle the heat is on: 0.25 is a quarter."));
    out.push_back(form::number(path + "/period_s", "Cycle length", "s")
                      .in(group).above(0.0).required());
  } else if (schedule.contains("points")) {
    out.push_back(form::table(path + "/points", "Steps", {"Time (s)", "Share of the heat"})
                      .in(group).required()
                      .tip("Each step starts at its time. The first one is at 0."));
    out.push_back(form::number(path + "/period_s", "Repeat every", "s")
                      .in(group).atLeast(0.0).empty("Does not repeat"));
  }
}

namespace {

using json = nlohmann::json;

constexpr const char *kBusy =
    "Wait for the current simulation or engine request before editing setup.";

// Which blocks of the typed record a study kind uses; the record carries every kind's block.
bool blockUsed(StudyType type, const std::string &key) {
  using T = StudyType;
  if (key == "flow")
    return isFlowFamily(type);
  if (key == "fatigue")
    return type == T::Fatigue;
  if (key == "motion")
    return type == T::Motion;
  return true;
}

// Every leaf of the typed record, as paths.
void typedPaths(const json &value, const std::string &path, std::vector<std::string> &out) {
  if (value.is_object() && !value.empty()) {
    for (auto it = value.begin(); it != value.end(); ++it)
      typedPaths(it.value(), path + "/" + it.key(), out);
  } else {
    out.push_back(path);
  }
}

bool onByDefault(const json &record, const std::string &block) {
  return form::valueAt(record, block).is_object();
}

bool isOn(const json &record, const std::string &block) {
  const json value = form::valueAt(record, block);
  return value.is_object() && value.value("enabled", json(true)) != json(false);
}

// The part's bodies under the names the feature tree gives them; the engine numbers them from 1.
std::vector<form::Choice> bodyChoices(const AppState &st) {
  std::vector<form::Choice> out;
  for (std::size_t i = 0; st.hasDocMesh && i < st.docBodyIds.size(); ++i)
    out.push_back({static_cast<int>(i) + 1, "Body" + std::to_string(st.docBodyIds[i])});
  return out;
}

std::string bodyName(const std::vector<form::Choice> &bodies, const std::string &number) {
  for (const auto &body : bodies)
    if (body.value.dump() == number)
      return body.label;
  return "Body " + number;
}

// In a Contact study contact is always on and its own page has the largest gap.
void addContact(const json &record, const std::vector<form::Choice> &bodies, StudyType type,
                std::vector<Setting> &out) {
  const bool study = type == StudyType::Contact;
  const char *group = "Contact between bodies";
  if (!study)
    out.push_back(form::toggle("/contact/enabled", "Let bodies press on each other",
                               onByDefault(record, "/contact"))
                      .in(group)
                      .tip("Bodies that touch push against each other but can separate."));
  if (study || isOn(record, "/contact")) {
    if (!study)
      out.push_back(form::number("/contact/max_gap_mm", "Largest gap", "mm")
                        .in(group).range(1e-6, 1e4).usually(0.5)
                        .tip("Faces further apart than this are not checked for contact."));
    if (type != StudyType::Fatigue) { // the solver takes friction for a load applied once
      out.push_back(form::number("/contact/friction", "Friction coefficient")
                        .in(group).range(0.0, 2.0).empty("No friction")
                        .tip("How strongly touching faces resist sliding: about 0.15 for dry "
                             "machined steel, 0.1 when oiled. Without it they slide freely."));
      Setting single = form::table("/contact/friction_pairs", "Friction of single pairs",
                                   {"First body", "Second body", "Friction"});
      single.wholeNumbers = single.valueLast = true;
      single.choices = bodies;
      out.push_back(single.in(group).range(0.0, 2.0).usually(0.15).empty("None")
                        .tip("Pairs of bodies with a friction coefficient of their own."));
    }
    out.push_back(form::number("/contact/interface_size_mm", "Element size at contact", "mm")
                      .in(group).range(1e-4, 1e4).empty("Same as the part")
                      .tip("Refines the mesh only where bodies meet."));
    out.push_back(form::number("/contact/penalty_scale", "Contact stiffness factor")
                      .in(group).above(0.0).usually(1.0)
                      .tip("Higher values allow less overlap but can slow or stop the solve."));
    out.push_back(form::integer("/contact/max_iterations", "Maximum contact passes")
                      .in(group).range(1, 500).usually(25)
                      .tip("How often the solver may update which faces touch."));
    out.push_back(form::toggle("/contact/closed_fit", "Ignore small gaps",
                               !form::valueAt(record, "/contact/closed_fit_gap_mm").is_null())
                      .in(group)
                      .tip("Starts faces with a small gap in contact. Leaves out the play between "
                           "them, so movement and stress can read far too low."));
    if (form::valueAt(record, "/contact/closed_fit") == json(true) ||
        !form::valueAt(record, "/contact/closed_fit_gap_mm").is_null())
      out.push_back(form::number("/contact/closed_fit_gap_mm", "Largest gap to ignore", "mm")
                        .in(group).range(0.0, 1e4).empty("Auto")
                        .tip("Gaps below this size count as touching. Automatic is a quarter of "
                             "the element size at the contact."));
  }
  out.push_back(form::choice("/interfaces/default", "Where bodies touch",
                             {{json(), "Automatic", "Contact when it is on, otherwise free."},
                              {"contact", "Contact", "Bodies push but can separate."},
                              {"bonded", "Bonded", "Bodies move together, as if glued."},
                              {"free", "Free", "Bodies do not affect each other."}})
                    .in(group).prune()
                    .tip("Applies to every pair of bodies not listed below."));
  const auto pairs = [&](const char *path, const char *label, const char *help) {
    Setting s = form::table(path, label, {"First body", "Second body"});
    s.wholeNumbers = true;
    s.choices = bodies;
    out.push_back(s.in(group).atLeast(1).prune().tip(help));
  };
  pairs("/interfaces/bonded", "Bonded pairs",
        "Bodies that move together as if glued.");
  pairs("/interfaces/contact", "Contact pairs",
        "Bodies that push on each other but can separate.");
  if (study)
    return;
  out.push_back(form::number("/bond_gap_mm", "Join bodies across gaps up to", "mm")
                    .in(group).atLeast(0.0).empty("Off")
                    .tip("Glues bodies that are this close. Use it for welded or glued joints, "
                         "not together with contact."));
}

void addThermal(const Study &s, const json &record, std::vector<Setting> &out) {
  if (!s.thermTransient)
    return;
  // A stored transient block replaces the page's times, so a new one starts from them.
  const json times = {{"t_end_s", s.thermTEndS}, {"dt_s", s.thermDtS}, {"t_init_c", s.thermTInitC}};
  out.push_back(form::numberList("/transient/frame_times_s", "Save results at", "s")
                    .in("Heating over time").atLeast(0.0).startingFrom(times).empty("Auto")
                    .tip("Times to keep a temperature field for."));
  out.push_back(form::choice("/transient/capacitance", "Heat storage model",
                             {{"consistent", "Consistent", "The more accurate one. The usual choice."},
                              {"lumped", "Lumped", "As in earlier versions of Chudware."}})
                    .in("Heating over time").usually("consistent").startingFrom(times));
  const json loads = record.value("loads", json::array());
  for (std::size_t i = 0; i < loads.size(); ++i) {
    const json &load = loads[i];
    if (!load.is_object() ||
        (load.value("type", std::string()) != "flux" && load.value("thermal_kind", 0) == 1) ||
        load.value("type", std::string()) == "convection")
      continue;
    addHeatSchedule("/loads/" + std::to_string(i) + "/schedule", load.value("schedule", json()),
                    "Heat flux " + std::to_string(i + 1) + " timing", out);
  }
}

void addVibration(const json &record, std::vector<Setting> &out, bool swings) {
  const char *level = swings ? "Times the load" : "Level (g)";
  if (!swings) out.push_back(form::vector3("/excitation_dir", "Shake direction")
                    .in("Vibration input").empty("Axis")
                    .tip("Any direction instead of the axis picked above, as X, Y and Z."));
  out.push_back(form::numberList("/sweep_hz", "Frequencies", "Hz")
                    .in("Vibration input").above(0.0).empty("10 to 2,000 Hz")
                    .tip("Frequencies to calculate the response at. The part's resonances between the "
                         "first and the last are always added."));
  out.push_back(form::table("/sine_levels", "Sine levels", {"Frequency (Hz)", level})
                    .in("Vibration input").atLeast(0.0)
                    .tip(swings ? "For a load that changes with the frequency: how many times the load it is there. The force of an "
                                  "unbalance grows with the square of the speed: enter 0.01 at a tenth of the top speed and 1 at "
                                  "the top speed."
                                : "For a sine whose level changes with the frequency, as in a launcher's user guide. It "
                         "takes the place of the base input. Enter a frequency twice for a step."));
  out.push_back(form::number("/sweep_oct_min", "Sweep rate", "octaves/min")
                    .in("Vibration input").above(0.0).empty("Not known").prune()
                    .tip("How fast the sine runs through its frequencies, usually 2 or 4 octaves a minute. Then the study "
                         "says after how many sweeps the part cracks."));
  out.push_back(form::number("/sweeps", "Number of sweeps", "")
                    .in("Vibration input").above(0.0).empty("1").prune()
                    .tip("How often the sine runs through its frequencies, up and down counted separately. The part "
                         "should last four times as many. Needs the sweep rate."));
  out.push_back(form::table("/psd_breakpoints", "Random vibration",
                            {"Frequency (Hz)", swings ? "Times the load, squared, per Hz" : "Level (g\xc2\xb2/Hz)"})
                    .in("Vibration input").atLeast(0.0)
                    .tip("The test spectrum. With it the study also reports the overall random "
                         "response."));
  out.push_back(form::number("/duration_s", "Time of the random vibration", "s")
                    .in("Vibration input").above(0.0).empty("Not known").prune()
                    .tip("How long it lasts along this axis, all tests and the launch together: 120 s for a usual "
                         "qualification test. The part should last four times as long."));
  out.push_back(form::number("/life_used", "Life used by other tests", "")
                    .in("Vibration input").atLeast(0.0).empty("0").prune()
                    .tip("The share of its life that the part loses in its other tests, 0.1 for a tenth. Every vibration study "
                         "shows its own share under All shaking together: add those of the other directions."));
  out.push_back(form::table("/damping_levels", "Damping by frequency", {"Frequency (Hz)", "Damping ratio"})
                    .in("Vibration input").atLeast(0.0)
                    .tip("For damping that was measured at several frequencies. Every mode takes the ratio at its own "
                         "frequency. It takes the place of the damping ratio."));
  if (!swings || !record.value("shock_levels", json()).empty()) out.push_back(form::table("/shock_levels", "Shock spectrum", {"Frequency (Hz)", "Level (g)"})
                    .in("Vibration input").atLeast(0.0)
                    .tip("The shock response spectrum of a separation or another shock, as in a launcher's user guide."));
  if (!swings) out.push_back(form::number("/shock_q", "Q of the shock spectrum", "")
                    .in("Vibration input").atLeast(0.5).empty("10").prune()
                    .tip("The Q the spectrum was made with, nearly always 10. The part's own damping ratio should then be 0.05."));
  out.push_back(form::table("/response_at", "Accelerometers", {"X (mm)", "Y (mm)", "Z (mm)"})
                    .in("Places to watch")
                    .tip("Points on the part, up to 12. The study shows what an accelerometer there would read, to compare with a "
                         "test or to see what something mounted there has to stand. On a light part, add the weight of the "
                         "accelerometer as a mass."));
  out.push_back(form::number("/vibration_spec/max_peak_accel_g", "Peak acceleration", "g")
                    .in("Pass or fail limits").atLeast(0.0).empty("No limit").prune());
  out.push_back(form::number("/vibration_spec/max_grms", "Random response", "g")
                    .in("Pass or fail limits").atLeast(0.0).empty("No limit").prune()
                    .tip("Overall (RMS) acceleration in the random vibration test."));
  out.push_back(form::number("/vibration_spec/min_safety_factor", "Safety factor", "")
                    .in("Pass or fail limits").atLeast(0.0).empty("No limit").prune()
                    .tip("Lowest safety factor against yielding while the part shakes."));
  out.push_back(form::number("/vibration_spec/min_endurance_factor", "Endless-life factor", "")
                    .in("Pass or fail limits").atLeast(0.0).empty("No limit").prune()
                    .tip("Lowest factor between the stress its material stands for ever and the stress "
                         "while it shakes. Below 1 the part cracks after some time."));
  out.push_back(form::number("/vibration_spec/min_life_factor", "Life factor", "")
                    .in("Pass or fail limits").atLeast(0.0).empty("No limit").prune()
                    .tip("How many times as long as all its vibration tests the part must last before it cracks. "
                         "NASA asks for 4."));
}

// How far each input may be off. The engine then solves the study at both ends of each (core/sim/input_scatter.h).
std::vector<Setting> scatterSettings(const Study &s, const json &record) {
  std::vector<Setting> out;
  if (!takesScatter(s.type)) return out;
  const auto has = [&](const char *key) { return record.contains(key) && !record[key].empty(); };
  const bool shakes = s.type == StudyType::FreqResponse, moves = vibrates(s.type), bolted = has("bolts");
  const auto add = [&](const char *key, const char *label, bool used, const char *tip) {
    const std::string path = std::string("/scatter/") + key;
    if (used || !form::valueAt(record, path).is_null())
      out.push_back(form::number(path, label, "%").above(0.0).atMost(99.0)
                        .empty("Not checked").prune().tip(tip));
  };
  add("stiffness", "Stiffness", true,
      "Of every material. Metals are often within 3 %.");
  add("density", "Density", moves || pullsItself(s), "Of every material.");
  add("strength", "Strength", s.type != StudyType::Modal && s.type != StudyType::Buckling, "Yield, ultimate and endurance strength.");
  add("expansion", "Thermal expansion", heated(s), "Of every material.");
  add("loads", "Loads", forceCount(s) > swingingCount(s) && s.type != StudyType::Modal, "Every force, pressure and moment, but not weight.");
  add("masses", "Attached masses", has("masses"), "The weight of what is mounted on the part.");
  add("shaking", "Shaking", shakes, swingingCount(s) ? "The loads that swing." : "The levels of the vibration and the shock.");
  add("damping", "Damping", shakes, "Rarely known well without a test: 30 % and more is usual.");
  bool gives = false;
  for (const json &fixture : record.value("fixtures", json::array())) gives |= fixture.is_object() && fixture.contains("stiffness_n_mm");
  add("supports", "Support stiffness", gives, "Of the supports that give way. Rarely known well without a test.");
  add("friction", "Friction", bolted || solvesFriction(record), "Between bolted and touching faces.");
  add("preload", "Bolt preload", bolted, "A torque wrench leaves about 25 to 30 %.");
  return out;
}

// How far each support gives way, on the Fixtures card.
std::vector<Setting> supportStiffness(const json &record) {
  std::vector<Setting> out;
  const json fixtures = record.value("fixtures", json::array());
  for (std::size_t i = 0; fixtures.is_array() && i < fixtures.size(); ++i) {
    if (!fixtures[i].is_object()) continue;
    const std::string at = "/fixtures/" + std::to_string(i) + "/stiffness_n_mm";
    const std::string name = "Stiffness" + (fixtures.size() > 1 ? ", face " + std::to_string(i + 1) : std::string());
    const auto add = [&](const std::string &path, const std::string &label) {
      out.push_back(form::number(path, label, "N/mm").above(0.0).empty("Rigid").prune()
                        .tip("Force that moves this face by 1 mm. The springs are spread evenly over it, so a wide face also "
                             "resists tilting. Empty: it does not give way."));
    };
    if (const json given = fixtures[i].value("stiffness_n_mm", json()); given.is_array() && given.size() == 3)
      for (int k = 0; k < 3; ++k) add(at + "/" + std::to_string(k), name + ", " + "XYZ"[k]);
    else add(at, name);
  }
  return out;
}

std::vector<Setting> studySettings(const Study &s, const json &record,
                                   const std::vector<form::Choice> &bodies) {
  using T = StudyType;
  std::vector<Setting> out;
  const bool solid = s.type != T::Motion && s.type != T::Topology && !isFlowFamily(s.type);
  if (s.type == T::Static || s.type == T::Fatigue || s.type == T::Contact)
    addContact(record, bodies, s.type, out);
  if (s.type == T::ThermalFea)
    addThermal(s, record, out);
  if (s.type == T::FreqResponse)
    addVibration(record, out, swingingCount(s) > 0);
  if (s.type == T::Buckling)
    out.push_back(form::number("/max_load_factor", "Highest load factor")
                      .in("Buckling").above(0.0).usually(10000.0)
                      .tip("Modes that need more than this many times the applied load are not "
                           "reported."));
  if (s.type == T::Fatigue) {
    out.push_back(form::number("/fatigue/se_corrected_mpa", "Corrected endurance limit", "MPa")
                      .in("Fatigue").above(0.0).empty("Calculated")
                      .tip("Use a measured value instead of the one calculated from surface, "
                           "size, loading and temperature."));
    out.push_back(form::number("/fatigue/yield_mpa", "Yield strength", "MPa")
                      .in("Fatigue").above(0.0).empty("From the material"));
  }
  if (solid)
    out.push_back(form::number("/max_size_mm", "Largest element", "mm")
                      .in("Mesh limits").atLeast(0.0).empty("Auto")
                      .tip("No element edge is longer than this."));
  // Supports that hold only some directions, as the Roller tool makes them.
  const json fixtures = record.value("fixtures", json::array());
  for (std::size_t i = 0; solid && fixtures.is_array() && i < fixtures.size(); ++i)
    if (fixtures[i].is_object() && fixtures[i].contains("dofs"))
      out.push_back(form::choice("/fixtures/" + std::to_string(i) + "/dofs",
                                 "Fixture " + std::to_string(i + 1) + " holds",
                                 {{json(), "Every direction"},
                                  {{0}, "X"}, {{1}, "Y"}, {{2}, "Z"},
                                  {{0, 1}, "X and Y"}, {{0, 2}, "X and Z"}, {{1, 2}, "Y and Z"},
                                  {{0, 1, 2}, "X, Y and Z"}})
                        .in("Supports"));
  return out;
}

// How far from the picked face a mesh node may be and still belong to it.
std::vector<Setting> matchingSettings(const Study &s, const json &record) {
  std::vector<Setting> out;
  if (s.type == StudyType::Motion || s.type == StudyType::Topology || isFlowFamily(s.type))
    return out;
  const auto add = [&](const json &face, const std::string &path, const std::string &name) {
    if (!face.is_object() || face.contains("facesets"))
      return;
    out.push_back(form::number(path + "/tol_mm", name, "mm").above(0.0).usually(1.0)
                      .tip("Mesh nodes this close to the face belong to it."));
    if (face.contains("perp_tol_mm"))
      out.push_back(form::number(path + "/perp_tol_mm", name + ", off the surface", "mm")
                        .above(0.0).usually(1.5));
  };
  const json fixtures = record.value("fixtures", json::array());
  for (std::size_t i = 0; fixtures.is_array() && i < fixtures.size(); ++i)
    add(fixtures[i], "/fixtures/" + std::to_string(i), "Fixture face " + std::to_string(i + 1));
  const json loads = record.value("loads", json::array());
  for (std::size_t i = 0; loads.is_array() && i < loads.size(); ++i) {
    const json faces = loads[i].is_object() ? loads[i].value("faces", json()) : json();
    const std::string path = "/loads/" + std::to_string(i) + "/faces";
    const std::string name = "Load " + std::to_string(i + 1);
    if (faces.is_object())
      add(faces, path, name);
    for (std::size_t f = 0; faces.is_array() && f < faces.size(); ++f)
      add(faces[f], path + "/" + std::to_string(f),
          faces.size() == 1 ? name : name + ", face " + std::to_string(f + 1));
  }
  return out;
}

std::string materialRoot(const json &record) {
  return form::valueAt(record, "/material/per_body").is_object() ? "/material/default" : "/material";
}

void addMaterial(const Study &s, const json &record, const std::string &root,
                 const std::string &group, std::vector<Setting> &out) {
  if (form::valueAt(record, root + "/E1_mpa").is_number()) { // stiffer in some directions
    for (const char *axis : {"1", "2", "3"})
      out.push_back(form::number(root + "/E" + axis + "_mpa", std::string("Stiffness along ") + axis, "MPa").in(group).above(0.0));
    for (const char *plane : {"12", "13", "23"})
      out.push_back(form::number(root + "/G" + plane + "_mpa", std::string("Shear stiffness ") + plane[0] + "-" + plane[1], "MPa")
                        .in(group).above(0.0));
    for (const char *plane : {"12", "13", "23"})
      out.push_back(form::number(root + "/nu" + plane, std::string("Poisson ratio ") + plane[0] + "-" + plane[1]).in(group));
    out.push_back(form::number(root + "/density_g_cm3", "Density", "g/cm3").in(group).above(0.0));
    if (s.type == StudyType::FreqResponse || s.type == StudyType::Static)
      for (const auto &[key, label] : {std::pair{"1", "Strength along 1"}, {"2", "Strength along 2"}, {"3", "Strength along 3"},
                                       {"12", "Shear strength 1-2"}, {"13", "Shear strength 1-3"}, {"23", "Shear strength 2-3"}})
        out.push_back(form::number(root + "/strength_mpa/" + key, label, "MPa").in(group).above(0.0).empty("Not judged"));
    out.push_back(form::vector3(root + "/axis1", "Direction 1").in(group).tip("Along the fibers, or along the ribbon of a honeycomb."));
    out.push_back(form::vector3(root + "/axis3", "Direction 3").in(group).tip("Through the layers, or along the cells of a honeycomb. At right angles to direction 1."));
    return;
  }
  const bool thermal = s.type == StudyType::ThermalFea;
  const auto shown = [&](const char *key, bool used) {
    return used || !form::valueAt(record, root + "/" + key).is_null();
  };
  const bool oldCarbon = !thermal &&
      !chudware::materials::isotropic_refusal(form::valueAt(record, root)).empty();
  const auto add = [&](const char *key, const char *label, const char *unit, bool used,
                       const char *help) {
    if (!shown(key, used))
      return;
    out.push_back(form::number(root + "/" + key, label, unit).in(group).above(0.0).tip(help));
    if (oldCarbon && (std::string(key) == "E_mpa" || std::string(key) == "yield_mpa"))
      out.back().warning = "Outdated: true only along the fibers.";
  };
  add("E_mpa", "Young's modulus", "MPa", !thermal, "Stiffness. Steel is about 200,000 MPa.");
  if (shown("nu", !thermal)) {
    Setting nu = form::number(root + "/nu", "Poisson ratio").in(group).range(-0.999, 0.4999);
    out.push_back(nu.tip("Sideways strain per lengthwise strain. Most metals are about 0.3."));
  }
  add("density_g_cm3", "Density", "g/cm3", true, "Needed for weight, rotation, modes, vibration and heating over time.");
  add("yield_mpa", "Yield strength", "MPa", !thermal, "Stress at which the material yields.");
  const bool repeated = s.type == StudyType::Fatigue || s.type == StudyType::FreqResponse;
  add("ultimate_mpa", "Ultimate strength", "MPa", repeated, "Stress at which it breaks.");
  add("endurance_mpa", "Endurance limit", "MPa", repeated,
      "Stress it survives for any number of cycles.");
  // Conductivity and specific heat of a thermal study are on its Conduction card.
  if (!thermal) {
    add("k_w_mk", "Thermal conductivity", "W/(m K)", false, "");
    add("cp_j_kgk", "Specific heat", "J/(kg K)", false, "");
  }
}

// The solver takes one yielding law for the whole study, also with a material per body.
void addYielding(const json &record, bool perBody, std::vector<Setting> &out) {
  const std::string block = "/material/plasticity", group = perBody ? "Every body" : "";
  out.push_back(form::toggle(block + "/enabled", "Yields permanently", onByDefault(record, block))
                    .in(group)
                    .tip("Past the yield strength the material deforms permanently instead of "
                         "staying elastic."));
  if (!isOn(record, block))
    return;
  if (!perBody || !form::valueAt(record, block + "/yield_mpa").is_null())
    out.push_back(form::number(block + "/yield_mpa", "Yields at", "MPa")
                      .in(group).above(0.0).empty("Yield strength"));
  out.push_back(form::number(block + "/hardening_mpa", "Hardening modulus", "MPa")
                    .in(group).atLeast(0.0).usually(0.0)
                    .tip("How much stiffness is left after yielding. 0 is perfectly plastic."));
  out.push_back(form::integer(block + "/max_increments", "Load steps")
                    .in(group).atLeast(1).usually(10));
  out.push_back(form::number(block + "/tol", "Convergence tolerance")
                    .in(group).above(0.0).usually(0.001));
}

std::vector<Setting> materialSettings(const Study &s, const json &record,
                                      const std::vector<form::Choice> &names) {
  std::vector<Setting> out;
  const json bodies = form::valueAt(record, "/material/per_body");
  addMaterial(s, record, materialRoot(record), bodies.is_object() ? "Every other body" : "", out);
  if (bodies.is_object())
    for (auto it = bodies.begin(); it != bodies.end(); ++it)
      addMaterial(s, record, "/material/per_body/" + it.key(), bodyName(names, it.key()), out);
  if (s.type == StudyType::Static)
    addYielding(record, bodies.is_object(), out);
  return out;
}

// The topology pages edit their keys at any depth, so what is left is whatever has a key they do
// not know somewhere on its path.
std::vector<Setting> otherTopologySettings(const json &record,
                                           const std::vector<std::string> &covered) {
  auto out = form::otherSettings(record, {}, covered);
  out.erase(std::remove_if(out.begin(), out.end(), [](const Setting &setting) {
              const json::json_pointer path(setting.path);
              for (auto at = path; !at.empty(); at = at.parent_pointer()) {
                const std::string key = at.back();
                if (key == "_pick" || key == "faces" || key == "face")
                  return true;
              }
              for (auto at = path; !at.empty(); at = at.parent_pointer()) {
                const std::string key = at.back();
                if (key.find_first_not_of("0123456789") != std::string::npos &&
                    !topology::nativeKeys().count(key))
                  return false;
              }
              return true;
            }),
            out.end());
  return out;
}

void useUnits(form::FormOptions &options, const SimManager::UnitSys &u) {
  options.units = [u](std::string &unit, double &scale, double &) {
    const auto to = [&](const char *text, double factor) { unit = text; scale = factor; };
    if (unit == "mm")
      to(u.len, u.lenFromMm);
    else if (unit == "MPa")
      to(u.stress, u.stressFromMpa);
    else if (unit == "g/cm3" && u.us)
      to("lb/in3", kLbIn3PerGcm3);
  };
}

} // namespace

// What the setup pages, the result views or the study itself own.
std::vector<std::string> SimManager::studyCovered(const Study &s) {
  std::vector<std::string> out = {
      "/id",           "/type",       "/name",      "/results", "/result",
      "/runs",         "/last_job",   "/last_run",  "/summary", "/result_summary", "/warnings",
      "/provenance",   "/advisor",    "/reactions", "/n_dof",   "/mesh_quality",
      "/n_nodes",      "/n_elems",    "/freqs_hz",  "/material", "/fixtures",
      "/loads/*/faces", "/loads/*/face"};
  if (takesWeight(s.type))
    for (const char *key : {"faces", "face", "mass_g", "at", "size_mm"})
      out.push_back(std::string("/masses/*/") + key);
  // Other names the setup pages read and keep in step with their own.
  for (const char *path :
       {"/fineness", "/target_size_mm", "/min_size_mm", "/order", "/adapt/max_passes",
        "/adapt/eta_target", "/pressure_mpa", "/zeta", "/base_accel_g", "/k_w_mk",
        "/conductivity_w_mk", "/cp_j_kgk", "/specific_heat_j_kgk", "/transient/t_end_s",
        "/transient/dt_s", "/transient/t_init_c", "/fatigue/load_ratio", "/flow/cells",
        "/flow/n_steps", "/loads/*/vector", "/loads/*/force", "/loads/*/pressure",
        "/loads/*/magnitude", "/loads/*/h", "/loads/*/ambient_c"})
    out.push_back(path);
  if (isFlowFamily(s.type))
    out.insert(out.end(), {"/cells", "/n_steps"});
  // The Bolts and welds page, and the block sizes of contact studies saved before they used the parts.
  if (s.type == StudyType::Contact)
    out.insert(out.end(), {"/contact/max_gap_mm", "/bolts", "/bolt_friction", "/welds", "/L_mm",
                           "/b_mm", "/h_mm"});
  if (s.type == StudyType::Fatigue)
    out.insert(out.end(), {"/bolts", "/bolt_friction", "/welds"});
  if (vibrates(s.type))
    out.insert(out.end(), {"/bolts", "/bolt_friction"});
  if (takesWeight(s.type)) // the Weight and rotation card
    out.insert(out.end(), {"/gravity_g", "/rotation/axis", "/rotation/at", "/rotation/rpm", "/rotation/alpha_rad_s2"});
  if (takesHeat(s.type)) // the Heat card
    out.push_back("/temperature");
  if (takesScatter(s.type)) // the card of its own below
    out.push_back("/scatter");
  if (s.type == StudyType::Topology)
    return {"/id", "/type", "/runs", "/last_job", "/results", "/result"};
  json typed = typedStudyJson(Study{});
  typed.erase("loads");
  typed["motion"].erase("drivers"); // each driver may carry keys of its own
  for (auto it = typed.begin(); it != typed.end(); ++it)
    if (!blockUsed(s.type, it.key()))
      out.push_back("/" + it.key());
    else
      typedPaths(it.value(), "/" + it.key(), out);
  for (const char *key : {"type", "vec", "thermal_kind", "flux_w_m2", "h_w_m2k", "t_amb_c"})
    out.push_back(std::string("/loads/*/") + key);
  if (s.type == StudyType::Motion)
    for (const char *path : {"/motion/drivers/*/mate_id", "/motion/drivers/*/start", "/motion/drivers/*/stop",
                             "/motion/mate_id", "/motion/start", "/motion/stop",
                             // The Joint forces card.
                             "/motion/dynamics/duration_s", "/motion/dynamics/gravity",
                             "/motion/dynamics/default_density_g_cm3", "/motion/dynamics/masses",
                             "/motion/dynamics/densities", "/motion/dynamics/damping/linear_ns_per_m",
                             "/motion/dynamics/damping/angular_nms_per_rad",
                             "/motion/dynamics/loads/*/component", "/motion/dynamics/loads/*/force_n",
                             "/motion/dynamics/loads/*/torque_nm"})
      out.push_back(path);
  return out;
}

bool SimManager::drawStudySettings(AppState &st, Study &s, const char *id,
                                   const std::vector<Setting> &settings) {
  const std::string key = st.docMirror.docId() + "/" + s.id;
  if (settingDraftsFor_ != key) {
    settingDraftsFor_ = key;
    settingDrafts_.clear();
  }
  const json record = studyToJson(s);
  const form::Save save = [&](const json &candidate, std::string &error) {
    return configureActiveStudy(st, candidate, error);
  };
  const bool running = runUi().running || motionRun_ || prepInFlight_ || meshPreviewPending_;
  // An edit made while the engine was answering something else saves as soon as it can.
  if (!running && !st.rpc.interactionBusy() &&
      form::retry(settingDrafts_, record, settings, kBusy, save))
    return true;
  form::FormOptions options;
  options.enabled = !running;
  options.disabledReason = "Settings can be changed when the simulation is finished.";
  useUnits(options, unitSys(st));
  return form::draw(id, record, settings, settingDrafts_, save, options);
}

void SimManager::drawParameterEditor(AppState &st, Study &s) {
  if (const json record = studyToJson(s); takesScatter(s.type)) {
    const bool some = record.contains("scatter");
    if (scatterFor_ != s.id || (some && !scatterSome_))
      scatterOpen_ = some;
    scatterFor_ = s.id;
    scatterSome_ = some;
    if (kit::cardBegin("sim_scatter", "How far inputs may be off", nullptr, &scatterOpen_)) {
      kit::dimText("Up and down, in percent. The study is solved again at both ends of each, and the results show how far every number "
                   "moves. Each input adds two solves. Take the figures from a data sheet or a test.");
      drawStudySettings(st, s, "scatter", scatterSettings(s, record));
    }
    kit::cardEnd();
  }
  if (takeFocus("sim_parameters")) {
    parameterEditorOpen_ = true;
    parameterScrollUntil_ = static_cast<int>(ImGui::GetTime() * 1000.0) + 600;
  }
  // The card is the last one: keep it at the top until it has unfolded.
  if (static_cast<int>(ImGui::GetTime() * 1000.0) < parameterScrollUntil_)
    ImGui::SetScrollHereY(0.0f);
  if (kit::cardBegin("sim_parameters", "Advanced parameters", nullptr, &parameterEditorOpen_)) {
    const json record = studyToJson(s);
    auto settings = studySettings(s, record, bodyChoices(st));
    auto others = s.type == StudyType::Topology
                            ? otherTopologySettings(record, studyCovered(s))
                            : form::otherSettings(record, settings, studyCovered(s));
    // A study without loads or drivers yet: their pages say so.
    others.erase(std::remove_if(others.begin(), others.end(), [](const Setting &setting) {
                   return setting.path == "/loads" || setting.path == "/motion/drivers";
                 }),
                 others.end());
    settings.insert(settings.end(), others.begin(), others.end());
    if (settings.empty())
      kit::dimText("Every setting of this study is on its setup pages.");
    else
      kit::dimText("Extra settings for this study. Most studies need none of them; empty fields "
                   "use the default. Changes are saved as you make them.");
    if (!settings.empty())
      drawStudySettings(st, s, "settings", settings);
  }
  kit::cardEnd();
  const auto matching = matchingSettings(s, studyToJson(s));
  if (matching.empty())
    return;
  if (kit::cardBegin("sim_matching", "Face matching", nullptr, &matchingOpen_))
    drawStudySettings(st, s, "matching", matching);
  kit::cardEnd();
}

void SimManager::drawSupportStiffness(AppState &st, Study &s) {
  if (s.type == StudyType::Motion || s.type == StudyType::Topology || s.type == StudyType::ThermalFea || isFlowFamily(s.type))
    return;
  if (const auto settings = supportStiffness(studyToJson(s)); !settings.empty()) {
    drawStudySettings(st, s, "support_stiffness", settings);
    kit::dimText("Leave empty for a rigid support. A real mount gives way, which lowers frequencies and buckling loads.");
  }
}

// The fields of a material entered for this study alone, on the Material card.
void SimManager::drawStudyMaterial(AppState &st, Study &s) {
  const json record = studyToJson(s);
  const auto names = bodyChoices(st);
  auto settings = materialSettings(s, record, names);
  std::vector<std::string> covered = {"/material/key", "/material/name", "/material/label"};
  if (s.type == StudyType::ThermalFea)
    covered.insert(covered.end(), {"/material/k_w_mk", "/material/cp_j_kgk",
                                   "/material/conductivity_w_mk"});
  for (const auto &other : form::otherSettings({{"material", record["material"]}}, settings, covered))
    settings.push_back(other);
  if (std::any_of(settings.begin(), settings.end(), [](const Setting &x) { return !x.warning.empty(); })) {
    const UnitSys u = unitSys(st);
    const auto stress = [&](double mpa) {
      return kit::fmtQuantityScaled(mpa * u.stressFromMpa, kit::unitText(u.stress));
    };
    kit::inlineStatus(("These are the old carbon fiber values. The stiffness of " + stress(135000.0) +
                       " and the yield strength of " + stress(1500.0) +
                       " are true only along the fibers. Choose a material again above, then run "
                       "the study again.").c_str(), kit::Tone::Warn);
  }
  if (drawStudySettings(st, s, "material_values", settings))
    return;
  if (!takesBodyMaterials(s.type))
    return;
  const json bodies = form::valueAt(record, "/material/per_body");
  std::string error;
  json candidate = record;
  const auto stored = [&](const std::string &body) {
    return bodies.is_object() && bodies.contains(body);
  };
  std::vector<form::Choice> free;
  for (const auto &body : names)
    if (!stored(body.value.dump()))
      free.push_back(body);
  if (names.size() > 1 && !free.empty()) {
    std::vector<const char *> labels;
    for (const auto &body : free)
      labels.push_back(body.label.c_str());
    int picked = -1;
    if (kit::fieldEnum("add_body", "Another material for", &picked, labels.data(),
                       static_cast<int>(labels.size()),
                       kit::FieldOpts().withPreview("Choose a body").withTip(
                           "Gives one body a material of its own. Bodies are named as in the "
                           "feature tree.")) &&
        picked >= 0)
      candidate["material"] = form::withBodyMaterial(
          record["material"], free[static_cast<std::size_t>(picked)].value.get<int>());
  }
  if (bodies.is_object())
    for (auto it = bodies.begin(); it != bodies.end(); ++it)
      if (kit::secondaryButton(("Remove the material of " + bodyName(names, it.key()) + "###remove_" +
                                it.key()).c_str()))
        candidate["material"] = form::withoutBodyMaterial(record["material"], it.key());
  if (candidate != record && !configureActiveStudy(st, candidate, error))
    st.toast(ui::ToastLevel::Error, form::plainMessage(error, settings));
}

// Copies a library material into the study, so its values can be changed for this study only.
void SimManager::customizeStudyMaterial(AppState &st, Study &s) {
  const int index = materialIndexByKey(s.materialKey);
  if (index < 0)
    return;
  const Material &m = materials()[index];
  json material = {{"name", m.name}, {"E_mpa", m.E_mpa}, {"nu", m.nu},
                   {"density_g_cm3", m.density_g_cm3}, {"yield_mpa", m.yield_mpa}};
  if (m.ultimate_mpa > 0.0)
    material["ultimate_mpa"] = m.ultimate_mpa;
  if (m.endurance_mpa > 0.0)
    material["endurance_mpa"] = m.endurance_mpa;
  if (s.type == StudyType::ThermalFea) {
    material["k_w_mk"] = s.thermK;
    material["cp_j_kgk"] = s.thermCp;
  }
  json candidate = studyToJson(s);
  candidate["material"] = std::move(material);
  std::string error;
  if (!configureActiveStudy(st, candidate, error))
    st.toast(ui::ToastLevel::Error, form::plainMessage(error, {}));
}

} // namespace ui

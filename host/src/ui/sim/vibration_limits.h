// What a vibration response says about the limits the user set, in words for the results card.
// `verdict` is the block of services/sim/vibration.py: checks of {check, limit, actual, passed,
// reason}. No GUI types: host/tests. `shaking` is the engine's block with the stress and the safety
// factors (contracts/worker_rpc.md, "Stress while the supports shake").
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "loose_note.h"

namespace ui::vibration {

// The directions the supports shake in, one after the other. `authored` is the study's own: one direction, a list of them
// or "xyz". Without it the axis picked, 3 for all three. Empty when it cannot be read.
inline std::vector<std::array<double, 3>> axes(const nlohmann::json &authored, int picked) {
  std::vector<std::array<double, 3>> out;
  if (authored.is_null() || authored == "xyz") {
    if (picked == 3 || !authored.is_null()) return {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    out.push_back({});
    out[0][(std::size_t)(picked < 0 || picked > 2 ? 2 : picked)] = 1.0;
    return out;
  }
  if (!authored.is_array() || authored.empty()) return {};
  const bool several = authored[0].is_array();
  for (std::size_t i = 0; i < (several ? authored.size() : 1); ++i) {
    const auto &one = several ? authored[i] : authored;
    if (!one.is_array() || one.size() != 3) return {};
    out.push_back({});
    for (std::size_t k = 0; k < 3; ++k) {
      if (!one[k].is_number()) return {};
      out.back()[k] = one[k].get<double>();
    }
  }
  return out;
}

// X, Y, Z, or the numbers of a slanted direction, as the engine names it.
inline std::string axisName(const std::array<double, 3> &d) {
  const double size = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
  for (std::size_t k = 0; k < 3; ++k)
    if (std::fabs(d[k]) > (1.0 - 1e-9) * size) return std::string(1, "XYZ"[k]);
  char text[64];
  std::snprintf(text, sizeof text, "(%.3g, %.3g, %.3g)", d[0] / size, d[1] / size, d[2] / size);
  return text;
}
inline std::string axisNames(const std::vector<std::array<double, 3>> &all) {
  std::string out;
  for (std::size_t i = 0; i < all.size(); ++i) out += (i == 0 ? "" : i + 1 == all.size() ? " and " : ", ") + axisName(all[i]);
  return out;
}

// The results of each axis: the whole block for a study along one, else its `axes`, which hold every axis and not only the
// hardest one.
inline std::vector<nlohmann::json> eachAxis(const nlohmann::json &shaking) {
  if (shaking.is_object() && shaking.contains("axes") && shaking["axes"].is_array())
    return shaking["axes"].get<std::vector<nlohmann::json>>();
  return {shaking};
}
// ", along X" for a block of a study along several axes.
inline std::string along(const nlohmann::json &shaking, const nlohmann::json &block) {
  if (shaking.is_object() && shaking.contains("axes") && shaking["axes"].is_array())
    for (const auto &axis : shaking["axes"])
      if (block.contains("name") ? axis["name"] == block["name"] : axis["direction"] == block.value("direction", nlohmann::json()))
        return ", along " + axis.value("name", std::string());
  return {};
}

struct Limits {
  std::string text;     // empty: no limit was set
  bool over = false;    // a response is above its limit
  bool open = false;    // a limit was not checked, or could not be
  bool peakOver = false, randomOver = false;
};

inline Limits limits(const nlohmann::json &verdict) {
  Limits out;
  if (!verdict.is_object() || !verdict.contains("checks") || !verdict["checks"].is_array())
    return out;
  std::string over, open, held;
  for (const auto &c : verdict["checks"]) {
    if (!c.is_object() || !c.contains("limit") || !c["limit"].is_number())
      continue;
    const std::string check = c.value("check", std::string());
    const bool random = check == "max_grms";
    const bool factor = check == "min_safety_factor" || check == "min_endurance_factor" || check == "min_life_factor";
    const std::string name = random                          ? "random response"
                             : check == "min_safety_factor" ? "safety factor"
                             : check == "min_life_factor"   ? "life factor"
                             : factor                       ? "endless-life factor"
                                                            : "peak response";
    const std::string where = c.contains("axis") ? " along " + c.value("axis", std::string()) : "";
    char limit[32], actual[32];
    std::snprintf(limit, sizeof limit, factor ? "%.4g" : "%.4g g", c["limit"].get<double>());
    const auto add = [](std::string &list, const std::string &item) { list += (list.empty() ? "" : ", ") + item; };
    if (!c.contains("actual") || !c["actual"].is_number()) {
      out.open = true;
      add(open, factor   ? "the " + name + " could not be calculated"
                : random ? "the random response has a limit but no random vibration was entered"
                         : "the peak response was not calculated");
      continue;
    }
    std::snprintf(actual, sizeof actual, factor ? "%.4g" : "%.4g g", c["actual"].get<double>());
    const double beyond = c["actual"].get<double>() - c["limit"].get<double>();
    if (factor ? beyond < 0.0 : beyond > 0.0) {
      out.over = true;
      if (!factor) (random ? out.randomOver : out.peakOver) = true;
      add(over, name + " " + actual + where + ", limit " + limit);
    } else if (!c.value("passed", false)) {
      out.open = true;
      const std::string why = c.contains("reason") && c["reason"].is_string() ? c["reason"].get<std::string>() : std::string();
      add(open, name + " " + actual + where + " is " + (factor ? "above " : "under ") + limit +
                    (why.find("sharp inner corner") != std::string::npos ? ", but a sharp inner corner cracks before the rest"
                     : why.find("material with directions") != std::string::npos || why.find("thin facing") != std::string::npos ? ", but a core, ply or facing does not allow a verdict" : ", but resonances are missing"));
    } else {
      add(held, name + " " + actual + where + ", limit " + limit);
    }
  }
  if (out.over)
    out.text = "Outside the limits: " + over + ".";
  if (out.open)
    out.text += (out.text.empty() ? "" : " ") + ("Not confirmed: " + open + ".");
  if (!out.over && !out.open && !held.empty())
    out.text = "Within the limits: " + held + ".";
  return out;
}

// The lowest value of `key` over the sine, the random shaking and the shock, each by the part's own places: a value at
// a sharp inner corner or a loose element follows the mesh.
inline std::optional<double> lowest(const nlohmann::json &shaking, const char *key) {
  std::optional<double> least;
  for (const auto &axis : eachAxis(shaking))
    for (const char *kind : {"sine", "random", "shock"}) {
      if (!axis.is_object() || !axis.contains(kind)) continue;
      if (std::string_view(kind) == "shock" && std::string_view(key) == "endurance_fos") continue; // one shock tires nothing
      const auto &block = axis[kind];
      auto value = loosenote::elsewhere(block, key);
      if (!value && block.contains(key) && block[key].is_number()) value = block[key].get<double>();
      if (!value) return std::nullopt;
      if (!least || *value < *least) least = value;
    }
  return least;
}

// Whether the stress of a load that stays on the part is counted.
inline bool loaded(const nlohmann::json &shaking) {
  if (!shaking.is_object()) return false;
  for (const char *kind : {"sine", "random", "shock"})
    if (shaking.contains(kind) && shaking[kind].contains("peak_parts_mpa")) return true;
  return false;
}

// A time in words: 40 s, 12 min, 3.5 h, 9 days.
inline std::string timeText(double s) {
  const auto [size, unit] = s < 120.0      ? std::pair{1.0, "s"}
                            : s < 7200.0   ? std::pair{60.0, "min"}
                            : s < 172800.0 ? std::pair{3600.0, "h"}
                                           : std::pair{86400.0, "days"};
  char text[40];
  std::snprintf(text, sizeof text, s / size < 99.5 ? "%.2g %s" : "%.0f %s", s / size, unit);
  return text;
}

// Whether the part survives, in words. Empty when the study has no safety factor.
constexpr double kLives = 4.0;       // how many times as long as the shaking it has to last (NASA GSFC-STD-7000, 2.4.2.1)
constexpr double kEndlessLife = 1e9; // s: the engine says no more
struct Strength {
  std::optional<double> fos, endures;
  std::optional<double> life;  // s, until random vibration cracks the part, when it does
  std::optional<double> lives; // and how many times as long as the vibration that is
  std::optional<double> sweeps, sweepLives; // the same for a sine that sweeps, in sweeps
  bool fails = false;
  bool open = false; // no verdict can be given
  std::string text;
};
// A number of sweeps, or how many times as many: under 1, 12, 4300.
inline std::string countText(double value) {
  if (value < 1.0) return "under 1";
  char text[32];
  std::snprintf(text, sizeof text, "%.2g", value);
  if (value >= 99.5) std::snprintf(text, sizeof text, "%.0f", std::strtod(text, nullptr));
  return text;
}

// A share of the life, 1 for all of it.
inline std::string shareText(double share) {
  char text[32];
  std::snprintf(text, sizeof text, share < 0.001 ? "under 0.001" : "%.2g", share);
  return text;
}

inline Strength strength(const nlohmann::json &shaking) {
  Strength out;
  out.fos = lowest(shaking, "min_fos");
  out.endures = lowest(shaking, "endurance_fos");
  // Whether the vibration of one kind cracks the part before it has gone on for long enough.
  const auto along = eachAxis(shaking);
  const auto tiredBy = [&](const char *kind, const char *key, std::optional<double> &life, std::optional<double> &lives) {
    bool tires = false;
    for (const auto &axis : along) {
      if (!axis.is_object() || !axis.contains(kind)) continue;
      const nlohmann::json own{{kind, axis[kind]}};
      auto lasts = lowest(own, key);
      // The engine counts small peaks too, so it has a life for a part that stands this for ever.
      const auto endures = lowest(own, "endurance_fos");
      if (lasts && (*lasts >= kEndlessLife || (endures && *endures >= 1.0))) lasts.reset();
      const auto times = lasts ? lowest(own, "life_factor") : std::nullopt;
      if (lasts && (!life || *lasts < *life)) life = lasts, lives = times;
      tires = tires || (endures && *endures < 1.0 && !(times && *times >= kLives));
    }
    return tires;
  };
  const bool randomTires = tiredBy("random", "life_s", out.life, out.lives);
  const bool sineTires = tiredBy("sine", "life_sweeps", out.sweeps, out.sweepLives);
  if (!out.fos) return out;
  const nlohmann::json all = shaking.value("life", nlohmann::json::object());
  const bool several = all.contains("used_before") || along.size() > 1 || all.value("used_by", nlohmann::json::object()).size() > 1;
  const bool tires = randomTires || sineTires;
  if (*out.fos < 1.0)
    out.text = "The part yields while it shakes.";
  else if (tires)
    out.text = "The part does not yield, but it cracks after " +
               (randomTires && out.life   ? "about " + timeText(*out.life) + " of random vibration."
                : sineTires && out.sweeps ? (*out.sweeps < 1.0 ? "less than one sweep of the sine."
                                                               : "about " + countText(*out.sweeps) + " sweeps of the sine.")
                                          : std::string("some time at this level."));
  else if (out.endures && *out.endures < 1.0) {
    const auto times = [](double lives) { return lives < 99.5 ? countText(lives) : std::string("over 99"); };
    const bool sweeps = out.sweepLives && (!out.lives || *out.sweepLives < *out.lives);
    out.text = "The part does not yield, and it lasts " +
               (several  ? times(all.value("life_factor", 0.0)) + " times as long as all its vibration tests."
                : sweeps ? times(*out.sweepLives) + " times as many sweeps as there are."
                       : times(*out.lives) + " times as long as the random vibration.");
  }
  else
    out.text = out.endures ? shaking.contains("shock") ? "The part carries the shock, and the vibration for as long as it lasts."
                                                       : "The part carries this vibration for as long as it lasts."
                           : "The part does not yield while it shakes.";
  // Each may leave enough alone and all of them together not.
  const bool wornOut = !all.value("enough", true);
  if (*out.fos >= 1.0 && !tires && wornOut) {
    const std::string of = all.value("of", std::string("the part"));
    const double times = all.value("life_factor", 0.0);
    out.text = "The part does not yield, but all its vibration together tires " + of + " too much: it lasts " +
               (times < 1.0 ? std::string("less than one time") : countText(times) + " times") + " as long, and should last 4 times.";
  }
  for (const char *kind : {"sine", "random", "shock"})
    if (shaking.contains(kind) && shaking[kind].is_object() && shaking[kind].contains("directional")) {
      out.text += " Cores, plies and thin facings are judged by themselves.";
      break;
    }
  out.fails = *out.fos < 1.0 || tires || wornOut;
  // As in a fatigue study: what the rest of the part stands for ever says nothing about a sharp inner corner.
  for (const auto &axis : along)
    for (const char *kind : {"sine", "random"}) {
      const char *place = axis.is_object() && axis.contains(kind) ? loosenote::blockName(axis[kind], "endurance_fos") : nullptr;
      if (!out.fails && place && std::string_view(place) == "inner_corner") out.open = true;
    }
  if (out.open)
    out.text = "The part does not yield, but there is no verdict on how long it lasts: vibration cracks it at the sharp inner "
               "corner first. Give the corner its real radius and run again.";
  return out;
}

// The lowest factor of a core or ply along its own directions, of every kind of shaking and axis. "fos_raw" is that with the
// elements beside held faces.
inline std::optional<double> directionalFactor(const nlohmann::json &shaking, const char *key = "fos") {
  std::optional<double> out;
  if (!shaking.is_object()) return out;
  for (const auto &axis : eachAxis(shaking))
    for (const char *kind : {"sine", "random", "shock"})
      if (axis.is_object() && axis.contains(kind) && axis[kind].is_object() && axis[kind].contains("directional"))
        if (const auto &fos = axis[kind]["directional"].value(key, nlohmann::json()); fos.is_number() && (!out || fos.get<double>() < *out))
          out = fos.get<double>();
  return out;
}

inline int rankOf(const nlohmann::json &report) {
  const std::string v = report.is_object() ? report.value("verdict", std::string()) : std::string();
  return v == "fail" ? 3 : v == "marginal" ? 2 : v.empty() ? 0 : 1;
}
// What one accelerometer reads: the peak of the steady vibration, its frequency and curve, and the random one's root mean square.
struct Reading {
  std::string name; // "1", or "1, along X" for a study along several axes
  std::optional<double> peak, hz, rms;
  std::vector<double> curve; // for each frequency of harmonic.sweep_hz, for the axis that the chart shows
};
inline std::vector<Reading> readings(const nlohmann::json &result) {
  std::vector<Reading> out;
  if (!result.is_object()) return out;
  const auto part = [&](const char *kind) { return result.contains(kind) && result[kind].is_object() ? result[kind] : nlohmann::json::object(); };
  const auto list = [](const nlohmann::json &of, const char *key) { return of.contains(key) && of[key].is_array() ? of[key] : nlohmann::json::array(); };
  const auto number = [](const nlohmann::json &of, const char *key) -> std::optional<double> {
    if (!of.is_object() || !of.contains(key) || !of[key].is_number()) return std::nullopt;
    return of[key].get<double>();
  };
  const auto sine = part("harmonic"), random = part("random");
  const auto each = list(sine, "axes"), noise = list(random, "axes"), shown = list(sine, "at");
  for (std::size_t i = 0; i < shown.size(); ++i)
    for (std::size_t axis = 0; axis < std::max<std::size_t>(each.size(), 1); ++axis) {
      const auto at = each.empty() ? shown : list(each[axis], "at");
      const auto rms = noise.empty() ? list(random, "at") : axis < noise.size() ? list(noise[axis], "at") : nlohmann::json::array();
      Reading one;
      one.name = std::to_string(i + 1) + (each.empty() ? "" : ", along " + each[axis].value("name", std::string()));
      if (i < at.size()) one.peak = number(at[i], "peak_accel_g"), one.hz = number(at[i], "peak_freq_hz");
      if (i < rms.size()) one.rms = number(rms[i], "grms");
      if (axis == 0)
        for (const auto &g : list(shown[i], "accel_g")) one.curve.push_back(g.is_number() ? g.get<double>() : 0.0);
      out.push_back(std::move(one));
    }
  return out;
}

// The report on the bolts or the welds of one kind of shaking: that of the axis where they come off worst, and ", along X"
// for a study along several. The picture's axis when they come off alike.
inline std::pair<nlohmann::json, std::string> worstAxis(const nlohmann::json &shaking, const char *kind, const char *joined) {
  if (!shaking.is_object() || !shaking.contains(kind) || !shaking[kind].contains(joined)) return {};
  std::pair<nlohmann::json, std::string> worst{shaking[kind][joined], along(shaking, shaking[kind])};
  if (shaking.contains("axes"))
    for (const auto &axis : shaking["axes"])
      if (axis.contains(kind) && axis[kind].contains(joined) && rankOf(axis[kind][joined]) > rankOf(worst.first))
        worst = {axis[kind][joined], along(shaking, axis)};
  return worst;
}

// The joint, core or ply that comes off worst in the sine, the random shaking and the shock: {verdict, headline} of the
// engine's `bolts`, `welds` and `directional` blocks. Empty without them.
inline std::pair<std::string, std::string> joint(const nlohmann::json &shaking) {
  std::pair<std::string, std::string> worst;
  int rank = 0;
  for (const auto &[kind, name] : {std::pair{"sine", "In the steady vibration"}, {"random", "In the random vibration"}, {"shock", "In the shock"}}) {
    for (const char *joined : {"bolts", "welds", "directional"}) {
      const auto [report, where] = worstAxis(shaking, kind, joined);
      if (rankOf(report) <= rank) continue;
      rank = rankOf(report);
      worst = {report.value("verdict", std::string()), name + where + ": " + report.value("headline", std::string())};
    }
  }
  return worst;
}

} // namespace ui::vibration

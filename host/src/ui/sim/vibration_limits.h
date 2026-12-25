// What a vibration response says about the limits the user set, in words for the results card.
// `verdict` is the block of services/sim/vibration.py: checks of {check, limit, actual, passed,
// reason}. No GUI types: host/tests.
#pragma once

#include <cstdio>
#include <string>

#include <nlohmann/json.hpp>

namespace ui::vibration {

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
    const bool random = c.value("check", std::string()) == "max_grms";
    const std::string name = random ? "random response" : "peak response";
    char limit[32], actual[32];
    std::snprintf(limit, sizeof limit, "%.4g g", c["limit"].get<double>());
    const auto add = [](std::string &list, const std::string &item) { list += (list.empty() ? "" : ", ") + item; };
    if (!c.contains("actual") || !c["actual"].is_number()) {
      out.open = true;
      add(open, random ? "the random response has a limit but no random vibration was entered"
                       : "the peak response was not calculated");
      continue;
    }
    std::snprintf(actual, sizeof actual, "%.4g g", c["actual"].get<double>());
    if (c["actual"].get<double>() > c["limit"].get<double>()) {
      out.over = (random ? out.randomOver : out.peakOver) = true;
      add(over, name + " " + actual + ", limit " + limit);
    } else if (!c.value("passed", false)) {
      out.open = true;
      add(open, name + " " + actual + " is under " + limit + ", but resonances are missing");
    } else {
      add(held, name + " " + actual + ", limit " + limit);
    }
  }
  if (out.over)
    out.text = "Over the limit: " + over + ".";
  if (out.open)
    out.text += (out.text.empty() ? "" : " ") + ("Not confirmed: " + open + ".");
  if (!out.over && !out.open && !held.empty())
    out.text = "Within the limits: " + held + ".";
  return out;
}

} // namespace ui::vibration

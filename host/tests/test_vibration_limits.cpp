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
  check(r.text == "Over the limit: peak response 39.2 g, limit 10 g.", "over", r.text);

  // Under the limit, but the solver says that resonances in the band are missing.
  r = verdict(json::array({entry("max_peak_accel_g", 50.0, 39.2, false)}));
  check(!r.over && r.open, "missing resonances are no pass");
  check(r.text == "Not confirmed: peak response 39.2 g is under 50 g, but resonances are missing.", "missing", r.text);

  r = verdict(json::array({entry("max_peak_accel_g", 10.0, 39.2, false), entry("max_grms", 9.0, json(), false)}));
  check(r.over && r.open, "over and not checked");
  check(r.text == "Over the limit: peak response 39.2 g, limit 10 g. Not confirmed: the random response has a "
                  "limit but no random vibration was entered.", "both", r.text);

  if (failures == 0) std::printf("vibration limits: all checks passed\n");
  return failures == 0 ? 0 : 1;
}

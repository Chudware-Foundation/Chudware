// A headline value on a loose mesh element is found again wherever the app shows it.
#include "ui/sim/loose_note.h"

#include <cstdio>

#define CHECK(test) do { if (!(test)) { std::fprintf(stderr, "Failed: %s\n", #test); return 1; } } while (0)

using nlohmann::json;
namespace ln = ui::loosenote;

int main() {
    const json summary = json::parse(R"({"max_von_mises_mpa": 30.59, "min_fos": 8.17, "max_disp_mm": 0.0064,
        "loose_elements": {"affected": ["max_von_mises_mpa", "min_fos", "max_temp_c"],
            "at_mm": {"max_von_mises_mpa": [33.95, 13.59, 23.93]},
            "elsewhere": {"max_von_mises_mpa": 9.572, "min_fos": null,
                          "theories": {"goodman": {"sa_eq_mpa": 50.0}}},
            "elsewhere_at_mm": {"max_von_mises_mpa": [20.73, 34.74, 3.553]}}})");
    CHECK(ln::affected(summary, "max_von_mises_mpa") && !ln::affected(summary, "max_disp_mm"));
    CHECK(*ln::elsewhere(summary, "max_von_mises_mpa") == 9.572);
    CHECK(!ln::elsewhere(summary, "min_fos") && !ln::elsewhere(summary, "max_temp_c"));
    CHECK(*ln::fatigueElsewhere(summary, "goodman") == 50.0 && !ln::fatigueElsewhere(summary, "gerber"));
    CHECK(ln::placeText(summary, "at_mm", "max_von_mises_mpa") == "X 33.95  Y 13.59  Z 23.93 mm");
    CHECK(ln::placeText(summary, "at_mm", "min_fos").empty());
    // Studies without the mark, and damaged ones, show nothing.
    for (const json& plain : {json{{"max_von_mises_mpa", 30.59}}, json(), json(3),
                              json{{"loose_elements", 1}}, json{{"loose_elements", {{"affected", "x"}}}}})
        CHECK(!ln::affected(plain, "max_von_mises_mpa") && !ln::elsewhere(plain, "max_von_mises_mpa") &&
              ln::placeText(plain, "at_mm", "max_von_mises_mpa").empty());
    // The legend compares each plotted field with its own summary value.
    CHECK(std::string(ln::fieldKey("von_mises").key) == "max_von_mises_raw_mpa");
    CHECK(ln::fieldKey("max_shear").factor == 0.5 && ln::fieldKey("disp_x").factor == 0.0);
    CHECK(!ln::affected(summary, ln::fieldKey("mode_1").key));
    // Legend and panel quote one number for the rest of the part, also when only the legend's own
    // peak, which includes the fixtures, is on a loose element.
    CHECK(*ln::legendElsewhere(summary, "von_mises") == 9.572 && !ln::legendElsewhere(summary, "fos"));
    CHECK(*ln::legendElsewhere(summary, "displacement_mag") == 0.0064);
    // A part that moves more than its own size has a reason instead of a safety factor.
    CHECK(ln::noSafetyFactor({{"min_fos", nullptr}, {"fos_note", "Not valid: x"}}) == "Not valid: x");
    CHECK(ln::noSafetyFactor(summary).empty() && ln::noSafetyFactor(json(3)).empty());
    CHECK(ln::noSafetyFactor({{"min_fos", 15.0}, {"fos_note", "15 or more"}}).empty());
    return 0;
}

// A headline value on a loose mesh element or at a sharp inner corner is found again wherever the
// app shows it.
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
    CHECK(std::string(ln::words(summary, "min_fos").where) == "on a loose element");
    // A sharp inner corner has its own block and its own words. A summary can carry both.
    json corner = summary;
    corner["loose_elements"]["affected"] = {"max_disp_mm"};
    corner["inner_corner"] = {{"affected", {"max_von_mises_mpa"}},
                              {"at_mm", {{"max_von_mises_mpa", {10, 10, 4}}}},
                              {"elsewhere", {{"max_von_mises_mpa", 7.5}}}};
    CHECK(*ln::elsewhere(corner, "max_von_mises_mpa") == 7.5 && ln::affected(corner, "max_disp_mm"));
    CHECK(std::string(ln::words(corner, "max_von_mises_mpa").where) == "at an inner corner");
    CHECK(std::string(ln::words(corner, "max_disp_mm").where) == "on a loose element");
    CHECK(ln::placeText(corner, "at_mm", "max_von_mises_mpa") == "X 10  Y 10  Z 4 mm");
    corner.erase("loose_elements");
    corner["inner_corner"]["elsewhere"]["theories"]["goodman"]["sa_eq_mpa"] = 20.0;
    CHECK(*ln::fatigueElsewhere(corner, "goodman") == 20.0);
    // So has a sharp edge that a part presses on.
    json edge = corner;
    edge["contact_edges"] = edge["inner_corner"];
    edge.erase("inner_corner");
    CHECK(*ln::elsewhere(edge, "max_von_mises_mpa") == 7.5 && *ln::fatigueElsewhere(edge, "goodman") == 20.0);
    CHECK(std::string(ln::words(edge, "max_von_mises_mpa").where) == "beside a contact edge");
    CHECK(ln::words(edge, "max_von_mises_mpa").without == "the sharp edges where parts touch");
    edge["contact_edges"]["also_left_out"] = {"inner_corner"};
    CHECK(ln::words(edge, "max_von_mises_mpa").without == "the sharp edges where parts touch and the sharp inner corners");
    // Only the squeeze of a bolt leaves a verdict, and only when no other marked place holds more.
    CHECK(!ln::settled(edge, "max_von_mises_mpa") && ln::settled(json{{"min_fos", 2.0}}, "min_fos"));
    json bolt = edge;
    bolt["bolt_squeeze"] = edge["contact_edges"];
    bolt.erase("contact_edges");
    CHECK(!ln::settled(bolt, "max_von_mises_mpa"));
    bolt["bolt_squeeze"].erase("also_left_out");
    CHECK(ln::settled(bolt, "max_von_mises_mpa") && *ln::elsewhere(bolt, "max_von_mises_mpa") == 7.5);
    CHECK(ln::words(bolt, "max_von_mises_mpa").without == "the squeeze of the bolts");
    // A fatigue study judges yielding by the rest of the part when its peak is marked.
    CHECK(*ln::yieldFos({{"yield_fos", 0.96}}) == 0.96 && !ln::yieldFos({{"yield_fos", nullptr}}));
    corner["yield_fos"] = 0.8;
    corner["inner_corner"]["affected"].push_back("yield_fos");
    corner["inner_corner"]["elsewhere"]["yield_fos"] = 1.4;
    CHECK(*ln::yieldFos(corner) == 1.4 && !ln::yieldFos(json()));
    // Studies without the mark, and damaged ones, show nothing.
    for (const json& plain : {json{{"max_von_mises_mpa", 30.59}}, json(), json(3),
                              json{{"loose_elements", 1}}, json{{"loose_elements", {{"affected", "x"}}}}})
        CHECK(!ln::affected(plain, "max_von_mises_mpa") && !ln::elsewhere(plain, "max_von_mises_mpa") &&
              ln::placeText(plain, "at_mm", "max_von_mises_mpa").empty());
    // The legend compares each plotted field with its own summary value.
    CHECK(std::string(ln::fieldKey("von_mises").key) == "max_von_mises_raw_mpa");
    CHECK(std::string(ln::fieldKey("shaking_random").key) == "max_von_mises_mpa");
    CHECK(ln::fieldKey("max_shear").factor == 0.5 && ln::fieldKey("disp_x").factor == 0.0);
    CHECK(!ln::affected(summary, ln::fieldKey("mode_1").key));
    // Legend and panel quote one number for the rest of the part, also when only the legend's own
    // peak, which includes the fixtures, is on a loose element.
    CHECK(*ln::legendElsewhere(summary, "von_mises") == 9.572 && !ln::legendElsewhere(summary, "fos"));
    CHECK(*ln::legendElsewhere(summary, "displacement_mag") == 0.0064);
    // A warning loses its code and the input names, and ends like a sentence.
    CHECK(ln::sentence("contact_pressure_coarse: the peak is low. Set Element size at contact (contact.interface_size_mm) to "
                       "about 1.7 mm (or less)") ==
          "The peak is low. Set Element size at contact to about 1.7 mm (or less).");
    CHECK(ln::sentence("closed_gap: solve again with mesh_size_mm below the gap (delivered here: 3 mm), or raise "
                       "contact.max_gap_mm") ==
          "Solve again with Element size below the gap (delivered here: 3 mm), or raise Largest gap.");
    CHECK(ln::sentence("held in. head_pressure_limit_mpa limits that pressure; the bolted_joint calculator checks the bolt.") ==
          "Held in. Its own limit applies to that pressure; the bolted joint calculator of the copilot checks the bolt.");
    CHECK(ln::sentence("Use a pin (dowel) at x: 3.") == "Use a pin (dowel) at x: 3." && ln::sentence("").empty());
    // A part that moves more than its own size has a reason instead of a safety factor.
    CHECK(ln::noSafetyFactor({{"min_fos", nullptr}, {"fos_note", "Not valid: x"}}) == "Not valid: x");
    CHECK(ln::noSafetyFactor(summary).empty() && ln::noSafetyFactor(json(3)).empty());
    CHECK(ln::noSafetyFactor({{"min_fos", 15.0}, {"fos_note", "15 or more"}}).empty());
    return 0;
}

#include "ui/command_match.h"
#include "ui/ribbon_def.h"

#include <iostream>
#include <string>
#include <string_view>

// Command search: names people type find the right ribbon command, best match first.
int main() {
    int failures = 0;
    auto check = [&failures](bool condition, const std::string& label) {
        if (!condition) {
            std::cerr << "FAIL: " << label << '\n';
            ++failures;
        }
    };
    int count = 0;
    const ui::RibbonCmd* rows = ui::getRibbonCmds(count);

    // The best-ranked command id over every active ribbon row, first in the table on a tie.
    auto best = [&](std::string_view query) {
        int bestRank = -1;
        std::string id;
        for (int i = 0; i < count; ++i) {
            if (!ui::ribbonRowActive(i)) continue;
            const auto& row = rows[i];
            const int rank = ui::commandMatchRank(query, row.label, ui::commandAliases(row.cmd_id),
                                                  std::string(row.tab) + " " + row.group);
            if (rank >= 0 && (bestRank < 0 || rank < bestRank)) { bestRank = rank; id = row.cmd_id; }
        }
        return id;
    };
    const struct { const char* query; const char* id; } wanted[] = {
        {"extruded boss", "extrude_boss"},      {"extruded boss/base", "extrude_boss"},
        {"extrude", "extrude_boss"},            {"cut extrude", "extrude_cut"},
        {"Extruded Cut", "extrude_cut"},        {"swept boss", "sweep_boss"},
        {"mass properties", "eval_mass_props"}, {"mass props", "eval_mass_props"},
        {"measure", "eval_measure"},            {"mate", "asm_mate"},
        {"reference plane", "ref_plane"},       {"ref. plane", "ref_plane"},
        {"coordinate system", "ref_csys"},      {"linear pattern", "linear_pattern"},
        {"bill of materials", "asm_bom"},       {"insert component", "asm_insert"},
        {"corner rectangle", "sk_rect_corner"}, {"trim entities", "sk_trim"},
        {"exit sketch", "sketch_exit"},         {"interference detection", "eval_interference"},
        {"flat pattern", "sm_flat_pattern"},    {"offset surface", "surf_offset"},
        {"bolt torque", "eval_calculators"},    {"calculator", "eval_calculators"},
    };
    for (const auto& w : wanted) {
        const std::string got = best(w.query);
        check(got == w.id, std::string(w.query) + " -> " + got + ", expected " + w.id);
    }
    check(best("no such command").empty(), "an unknown name matches nothing");

    // The rank tiers.
    auto rank = [](std::string_view q, std::string_view label, std::string_view aliases = {},
                   std::string_view place = {}) {
        return ui::commandMatchRank(q, label, aliases, place);
    };
    check(rank("", "Fillet") == 0, "nothing typed lists everything");
    check(rank("...", "Fillet") == -1, "punctuation alone matches nothing");
    check(rank("fillet", "Fillet") == 0, "whole name");
    check(rank("SAVE AS", "Save As...") == 0, "case and punctuation are ignored");
    check(rank("fil", "Fillet") == 1, "start of the name");
    check(rank("plane ref", "Ref. Plane") == 2, "words in any order");
    check(rank("features fillet", "Fillet", "", "Features Dress-up") == 3, "word from the place");
    check(rank("llet", "Fillet") == 4, "text inside the name");
    check(rank("ate", "Fillet", "", "Material") == -1, "text inside the place does not match");
    check(rank("mate", "Plastic", "", "Appearance Material") > rank("mate", "Mate"),
          "Mate ranks above the material commands");
    check(rank("pocket", "Extrude Cut", "Extruded Cut|Pocket") == 0, "last alias");
    check(rank("cut pocket", "Extrude", "Extruded Cut|Pocket") == -1, "aliases are not mixed");

    if (failures) return 1;
    std::cout << "command match: all checks passed\n";
    return 0;
}

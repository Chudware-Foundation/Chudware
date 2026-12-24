// The average output speed beside the composer's context ring (src/ui/copilot/output_speed.h).

#include "ui/copilot/output_speed.h"

#include <cmath>
#include <iostream>

static int failures = 0;
static void check(bool ok, const char* what) {
    if (ok) return;
    std::cerr << "FAIL: " << what << "\n";
    ++failures;
}

int main() {
    std::vector<ChatMsg> chat(3);
    check(ui::averageOutputSpeed(chat) == 0.0, "nothing measured gives no speed");
    check(ui::outputSpeedText(0.0).empty(), "no speed shows no text");

    ui::recordUsage(chat[1], "usage:1", 1200, 10000);
    ui::recordUsage(chat[1], "usage:1", 1200, 10000);
    check(chat[1].usage.size() == 1, "a replayed request counts once");
    ui::recordUsage(chat[1], "usage:2", 0, 4000);
    ui::recordUsage(chat[1], "usage:3", 50, 0);
    check(chat[1].usage.size() == 1, "a request with no output or no duration is ignored");

    // 1200 tokens in 10 s and 100 in 10 s: 65 tok/s over all the time, not the mean of 120 and 10.
    ui::recordUsage(chat[2], "usage:4", 100, 10000);
    check(std::fabs(ui::averageOutputSpeed(chat) - 65.0) < 1e-9, "average is weighted by time");

    ChatMsg loaded;
    ui::usageFromJson(loaded, ui::usageToJson(chat[1].usage));
    check(loaded.usage == chat[1].usage, "samples survive a save and load");
    ui::usageFromJson(loaded, nlohmann::json::parse(R"([1, ["x"], ["y", "a", 2], null])"));
    check(loaded.usage.size() == 1, "damaged samples are skipped");

    // A row an older build saved, then the same request replayed live.
    ChatMsg old;
    ui::usageFromLegacyRow(old, "usage:usage:7",
                           R"({"in":2900,"out":1200,"cache_read":188300,"duration_ms":10100})");
    check(old.usage.size() == 1 && old.usage[0].id == "usage:7" &&
              old.usage[0].outTokens == 1200 && old.usage[0].durationMs == 10100,
          "a saved usage line keeps its speed");
    ui::recordUsage(old, "usage:7", 1200, 10100);
    check(old.usage.size() == 1, "a saved usage line is not counted again when replayed");
    ui::usageFromLegacyRow(old, "usage:usage:8", "not json");
    check(old.usage.size() == 1, "a damaged usage line is skipped");

    check(ui::outputSpeedText(118.8) == "119 tok/s", "whole numbers from ten up");
    check(ui::outputSpeedText(9.96) == "10 tok/s", "no 10.0 at the boundary");
    check(ui::outputSpeedText(8.44) == "8.4 tok/s", "one decimal below ten");

    check(normalizeCopilotMode(1) == (int)CopilotMode::Plan, "plan stays plan");
    for (int retired : {0, 2, 3, 4, 5, -1})
        check(normalizeCopilotMode(retired) == (int)CopilotMode::Agent, "other modes are agent");

    if (!failures) std::cout << "output_speed: all checks passed\n";
    return failures ? 1 : 0;
}

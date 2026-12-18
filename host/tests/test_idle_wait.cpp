// How long the idle frame loop may sleep (ui::anim::idleWaitSeconds). GL-free.
#include <cstdio>

#include "ui/anim.h"

namespace {

// Frames an otherwise event-free minute costs, input having stopped at its start.
int framesPerMinute(bool background, bool active) {
    int frames = 0;
    for (double t = 0.0; t < 60.0; t += ui::anim::idleWaitSeconds(background, active, t)) ++frames;
    return frames;
}

int g_failures = 0;

void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAIL %s\n", what);
    ++g_failures;
}

}  // namespace

int main() {
    const int foreground = framesPerMinute(false, false);
    const int background = framesPerMinute(true, false);
    const int working = framesPerMinute(true, true);
    std::printf("idle frames per minute: focused %d, in the background %d, in the background with "
                "work running %d\n", foreground, background, working);

    check(foreground >= 1199, "the focused window keeps its 50 ms cadence");
    check(working >= 1199, "running work keeps the 50 ms cadence in the background");
    check(background < foreground / 4, "an idle background window draws far fewer frames");
    // Hovering an unfocused window still times tooltips and eases from the 50 ms cadence.
    check(ui::anim::idleWaitSeconds(true, false, 0.5) == 0.05, "recent input keeps the cadence");

    std::printf("%s\n", g_failures ? "test_idle_wait FAILED" : "test_idle_wait ok");
    return g_failures ? 1 : 0;
}

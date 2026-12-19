// How long the idle frame loop may sleep (ui::anim::idleWaitSeconds). GL-free.
#include <cstdio>

#include "ui/anim.h"

namespace {

// Frames an otherwise event-free minute costs, input having stopped at its start.
int framesPerMinute(bool background, bool active, bool engaged = false) {
    int frames = 0;
    for (double t = 0.0; t < 60.0; t += ui::anim::idleWaitSeconds(background, active, t, engaged))
        ++frames;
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
    const int typing = framesPerMinute(false, false, true);
    const int background = framesPerMinute(true, false);
    const int working = framesPerMinute(true, true);
    const int typing = framesPerMinute(false, false, true);
    const int engagedBehind = framesPerMinute(true, false, true);
    std::printf("idle frames per minute: focused %d, in the background %d, in the background with "
                "work running %d, focused with a caret or a held key %d\n",
                foreground, background, working, typing);

    check(working >= 1199, "running work keeps the 50 ms cadence in the background");
    check(typing >= 1199, "a caret or a held key keeps the focused window at 50 ms");
    check(foreground < typing / 4, "an idle focused window draws far fewer frames");
    check(background < typing / 4, "an idle background window draws far fewer frames");
    check(engagedBehind == background, "a caret left in a background window does not keep 50 ms");
    // Hovering still times tooltips and eases from the 50 ms cadence.
    check(ui::anim::idleWaitSeconds(true, false, 0.5, false) == 0.05,
          "recent input keeps the cadence in the background");
    check(ui::anim::idleWaitSeconds(false, false, 0.5, false) == 0.05,
          "recent input keeps the cadence in the focused window");

    std::printf("%s\n", g_failures ? "test_idle_wait FAILED" : "test_idle_wait ok");
    return g_failures ? 1 : 0;
}

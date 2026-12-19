// How long the idle frame loop may sleep (ui::anim::idleWaitSeconds). GL-free.
#include <cstdio>

#include "ui/anim.h"

namespace {

// Frames an otherwise event-free minute costs, input having stopped at its start.
int framesPerMinute(bool background, bool active, bool textInput = false) {
    int frames = 0;
    for (double t = 0.0; t < 60.0; t += ui::anim::idleWaitSeconds(background, active, t, textInput))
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
    const int workingFocused = framesPerMinute(false, true);
    std::printf("idle frames per minute: focused %d, focused text field %d, in the background %d, "
                "with work running %d (background) / %d (focused)\n",
                foreground, typing, background, working, workingFocused);

    check(working >= 1199 && workingFocused >= 1199, "running work keeps the 50 ms cadence");
    check(typing >= 1199, "a focused text field keeps the 50 ms cadence for its caret");
    check(background < 1200 / 4, "an idle background window draws far fewer frames");
    check(foreground < 1200 / 2, "an idle focused window draws far fewer frames");
    // The first seconds after input keep the cadence: tooltip delays, eases, key repeat.
    check(ui::anim::idleWaitSeconds(true, false, 0.5, false) == 0.05, "recent input keeps it unfocused");
    check(ui::anim::idleWaitSeconds(false, false, 4.0, false) == 0.05, "recent input keeps it focused");

    std::printf("%s\n", g_failures ? "test_idle_wait FAILED" : "test_idle_wait ok");
    return g_failures ? 1 : 0;
}

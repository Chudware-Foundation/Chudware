// Borderless window chrome for Windows: strips the OS title bar + frame while keeping
// native resize, Aero Snap, and maximize. The GUI draws its own title bar and publishes
// which horizontal spans of that bar are interactive (menus / window buttons) so the
// native hit-test can tell them apart from the draggable caption.
#pragma once

#include <array>

struct GLFWwindow;

namespace chrome {

// An individual interactive span (a single button / tab / menu) within the title bar row.
// x0..x1 are window-relative pixel coords (exclusive end). interactiveRanges are iterated
// in WM_NCHITTEST / Linux tick to give every chip a click-through region.
struct HitSpan { int x0 = 0, x1 = 0; };

static constexpr int kMaxHitSpans = 32;

struct HitLayout {
    int titleBarHeight = 40;  // px height of the custom title bar (the draggable strip)
    int resizeBorder = 6;     // px edge thickness used for resize hit-testing

    // Coarse menu/control spans used alongside per-button spans for native hit-testing.
    int menuLeft = 0, menuRight = 0;          // the menu / left-group items
    int controlsLeft = 0, controlsRight = 0;  // the minimize/maximize/close buttons

    // Fine-grained per-button interactive spans. Fill with addSpan(); clear each frame with
    // clearSpans(). The title bar code populates these; win_chrome iterates them.
    std::array<HitSpan, kMaxHitSpans> spans{};
    int spanCount = 0;

    void clearSpans() { spanCount = 0; }
    void addSpan(int x0, int x1) {
        if (spanCount < kMaxHitSpans) spans[spanCount++] = {x0, x1};
    }
    bool hitAny(int x) const {
        for (int i = 0; i < spanCount; ++i)
            if (x >= spans[i].x0 && x < spans[i].x1) return true;
        return false;
    }
};

// Install the custom frame. Call once, AFTER ImGui's GLFW backend is initialized so our
// WndProc sits on top of ImGui's. `layout` must outlive the window (read on the UI thread).
void install(GLFWwindow* win, HitLayout* layout);

// Callback-maintained window state; no platform/server query on the frame path.
bool maximized(GLFWwindow* win);
bool iconified(GLFWwindow* win);

// The frame loop's event step: glfwPollEvents() when waitSeconds <= 0, otherwise
// glfwWaitEventsTimeout(waitSeconds). On Windows it also keeps returning, after every size
// change and on a short timer, while the OS runs its modal move/size loop (a title-bar drag
// or an edge resize), so the loop keeps presenting frames and draining background work
// until the button is released. Native builds only; call it from the frame loop and nowhere
// else.
void pumpEvents(double waitSeconds);

// True while Windows is showing its own pointer for the window: over a resize edge or the
// caption, and through a native move or resize. A frame must leave the pointer alone then,
// or the resize arrows turn back into an arrow. Always false on other platforms.
bool ownsPointer();

// Per-frame chrome update. No-op on Windows (the WndProc drives drag/resize at the OS
// level); on Linux/X11 it delegates each grab to the window manager so native snap and
// maximized tear-off work. Other non-Windows backends retain the manual drag/resize fallback
// using the same `layout` spans. Call once per frame after glfwPollEvents().
void tick(GLFWwindow* win, HitLayout* layout);

}  // namespace chrome

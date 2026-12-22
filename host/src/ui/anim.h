#pragma once
// Chudware motion language — the SINGLE place UI timing, easing and continuous-redraw
// requests are defined.
//
// Why this exists
// ---------------
// Two problems this header solves, and neither is cosmetic:
//
// 1. THE APP DOES NOT RENDER CONTINUOUSLY. The frame loop sleeps for events when idle.
//    Interactive tweens requestFrames() while moving; decorative motion requests a bounded
//    cadence with requestFramesAt(). Background results wakeLoop() without forcing continuous
//    redraw. Requests last only as long as the painter keeps drawing.
//
// 2. EVERY SITE HAND-ROLLED ITS OWN CURVE. Durations and smoothsteps were scattered as bare
//    literals (0.35f here, 0.25f there, a raw t*t*(3-2t) inlined in four files), so nothing in
//    the product moved on the same curve. The k* tokens and ease* functions below are the
//    shared vocabulary; new motion MUST come from here rather than a fresh literal.
//
// Conventions
// -----------
// * All durations are SECONDS (wall clock), not frames — motion must look identical at 20 Hz
//   and 144 Hz.
// * All ease functions take and return normalized t in [0,1] and are clamped at both ends, so
//   passing an out-of-range t is safe and saturates rather than exploding.
// * toward()/stagger() request interactive frames until settled; pulse()/phase() request
//   ambient frames at 30 Hz. Nothing has to be un-registered when a painter stops drawing.
// * GUI thread only except wakeLoop(), which is safe from any thread.

#include "imgui.h"

namespace ui {
namespace anim {

// ---- duration tokens (seconds) ------------------------------------------------------------
// Pick the smallest token that reads as motion. Anything slower than kSlow on an interactive
// control feels broken, not premium.
inline constexpr float kInstant = 0.08f;  // press/release feedback, checkbox fill
inline constexpr float kFast    = 0.14f;  // hover wash, chip tint, row highlight
inline constexpr float kBase    = 0.22f;  // panel expand/collapse, tab switch, selection move
inline constexpr float kSlow    = 0.38f;  // card entrance, drawer slide, camera dolly
inline constexpr float kStagger = 0.02f;  // per-item delay when a list enters as a wave

// Ambient (never-ending) motion periods.
inline constexpr float kBreathe = 2.40f;  // slow pulse for "this is alive / recently changed"
inline constexpr float kMarch   = 1.10f;  // dashed-edge / flow-line phase wrap

// ---- easing --------------------------------------------------------------------------------
// easeOut     — decelerating cubic. The default for anything the user triggered: it starts fast
//               so the UI feels instantly responsive, then settles.
// easeInOut   — symmetric smoothstep. For motion the user did NOT trigger (auto-scroll, camera
//               drift) where an abrupt start would look like a glitch.
// easeOutBack — decelerating with a small overshoot. Entrances only; never on a value the user
//               is reading, because it briefly displays a wrong number.
// easeSpring  — critically-damped settle, no overshoot. For chasing a moving target.
float easeOut(float t);
float easeInOut(float t);
float easeOutBack(float t);
float easeSpring(float t);

// ---- frame pump ------------------------------------------------------------------------------
// requestFrames() asks the frame loop to poll instead of idling on the NEXT iteration. It is a
// per-frame declaration, not a subscription: call it EVERY frame you are moving, and simply stop
// calling it when you are done. There is no "release" and no leak — a panel that stops drawing
// (because its tab closed) automatically stops requesting.
void requestFrames();

// Ambient motion: guarantee a frame within 1/hz seconds without pinning the loop to vsync.
// Renew while visible, just like requestFrames(); the earliest requested deadline wins.
void requestFramesAt(float hz);

// Apply the saved brand preference on the GUI thread, including live system changes.
void setBrandMotion(int preference);
bool brandStill();

// Clock for the always-on brand marks (title bar, copilot header). It runs, and asks for 30 Hz
// frames, while `working` or for kBrandRest seconds after the last input; otherwise the marks
// hold their pose so an unattended window stops redrawing. Call once per mark per frame.
double brandTime(bool working);
// Frame loop only: input arrived this iteration.
void noteInput();

// Thread-safe result/event notification. Safe before GUI startup and during/after teardown.
void wakeLoop();

// GLFW cursor lifecycle enables waking only while the GUI window is alive. GUI thread only;
// disabling synchronizes with outstanding wakeLoop() calls before GLFW is torn down.
void setLoopWakeEnabled(bool enabled);

// Frame-loop hooks only. Consume redraw declarations before waiting, then beginFrame() after
// events have been processed. Early input wakes preserve an outstanding ambient deadline.
bool consumeFrameRequest();
double consumeAmbientWait(double maxWaitSeconds = 0.05);

// The longest an idle loop may sleep when nothing has requested a frame. Every wake rebuilds and
// presents the whole UI (a full core under a software renderer), so once input has stopped for a
// second and no work runs, the window uses the cadence of a hidden one. A focused window keeps
// 50 ms while the user is `engaged` (a caret blinking, a key or button held). Input, events and
// wakeLoop() still end the wait at once.
inline double idleWaitSeconds(bool background, bool active, double secondsSinceInput,
                              bool engaged) {
    return !active && (background || !engaged) && secondsSinceInput > 1.0 ? 0.25 : 0.05;
}
void beginFrame();

// Frame delta in seconds, clamped to [0, 0.05]. Use this instead of raw ImGui DeltaTime so a
// stall (debugger breakpoint, blocking RPC, window drag) cannot teleport an animation to its end
// state — a 4-second hitch would otherwise finish every tween on the resume frame.
float dt();

// ---- stateless per-id tweens -----------------------------------------------------------------
// toward() eases a stored scalar toward `target` and returns the current value. State is keyed by
// `id`, so callers stay stateless — no member to declare, no reset to remember. Typical use is a
// hover/expand factor:
//
//     const float t = ui::anim::toward(ImGui::GetID("##row_hover"), hovered ? 1.f : 0.f,
//                                      ui::anim::kFast);
//     dl->AddRectFilled(mn, mx, washColor(t));
//
// The easing is a frame-rate-independent exponential settle, so it is correct at any cadence and
// re-targeting mid-flight is continuous (no snap). Frames are requested automatically while the
// value is in motion and NOT requested once it has settled, so a static UI still idles at 20 Hz.
float toward(ImGuiID id, float target, float seconds = kBase);

// Current value without advancing or requesting frames — for read-only queries (e.g. deciding
// whether to draw an expanded body at all). Returns `fallback` for an id never passed to toward().
float peek(ImGuiID id, float fallback = 0.0f);

// Drop a tween's state early. Untouched entries are also retired after 600 frames, so closed
// document/message/row IDs do not accumulate for the lifetime of the process.
void forget(ImGuiID id);

// ---- ambient phases ---------------------------------------------------------------------------
// pulse() returns a smooth 0..1..0 ping-pong over `periodSec` — the "breathing" curve for
// recently-changed markers and live indicators. phase() returns a monotonic 0..1 sawtooth that
// wraps every `periodSec` — the driver for marching-ants dashes and flow lines.
//
// BOTH request ambient frames at 30 Hz. Call only while the animated thing is on screen;
// guarding on visibility is how the app returns to idle when nothing is moving.
float pulse(float periodSec = kBreathe);
float phase(float periodSec = kMarch);

// ---- staggered entrances -----------------------------------------------------------------------
// Progress of item `index` in a list that entered at `startTime` (an ImGui::GetTime() stamp),
// where each item is delayed by kStagger and runs for `seconds`. Returns 1.0 once complete;
// requests frames only while at least one item is still moving.
//
//     const float a = ui::anim::stagger(S.enterT0, i, ui::anim::kSlow);
//     if (a < 1.f) { /* offset / fade the item by (1 - a) */ }
float stagger(double startTime, int index, float seconds = kSlow);

}  // namespace anim
}  // namespace ui

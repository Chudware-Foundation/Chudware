// A damaged install explains itself on Linux (core/payload_gate.cpp, platform/message_window.cpp).
// Each case is a process of its own with an install that has no payload list, so the check
// fails. The parent looks for the window as any X11 client would, and closes it.
#include "core/payload_gate.h"
#include "security/integrity.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

namespace ui::anim { void wakeLoop() {} }  // no frame loop to wake here

// ImGui is compiled with the UI audit's hooks (host/CMakeLists.txt); nothing audits here.
void ImGuiTestEngineHook_ItemAdd(ImGuiContext*, ImGuiID, const ImRect&, const ImGuiLastItemData*) {}
void ImGuiTestEngineHook_ItemInfo(ImGuiContext*, ImGuiID, const char*, ImGuiItemStatusFlags) {}
void ImGuiTestEngineHook_Log(ImGuiContext*, const char*, ...) {}
const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext*, ImGuiID) { return nullptr; }

namespace {

using Clock = std::chrono::steady_clock;
constexpr char kTitle[] = "Chudware cannot start";

void require(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAILED: %s\n", what);
    std::exit(1);
}

// What a launch does with its main thread while the check runs.
enum class Main { FrameLoop, Waits, Busy };

pid_t launch(Main main, bool tellUser, bool display) {
    const pid_t pid = fork();
    if (pid != 0) return pid;
    if (!display) { unsetenv("DISPLAY"); unsetenv("WAYLAND_DISPLAY"); }
    unsetenv("PATH");  // the window needs no dialog program
    core::payload_gate::arm("/nonexistent/usr/bin/chudware", tellUser);
    core::payload_gate::start();
    if (main == Main::Waits) core::payload_gate::require();
    for (;;) {
        if (main == Main::FrameLoop) core::payload_gate::showRefusal();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

Window find(Display* x, Window at) {
    char* name = nullptr;
    const bool match = XFetchName(x, at, &name) && name && std::strcmp(name, kTitle) == 0;
    if (name) XFree(name);
    if (match) {
        XWindowAttributes a{};
        return XGetWindowAttributes(x, at, &a) && a.map_state == IsViewable ? at : None;
    }
    Window root = None, parent = None, *children = nullptr, found = None;
    unsigned count = 0;
    if (!XQueryTree(x, at, &root, &parent, &children, &count)) return None;
    for (unsigned i = 0; i < count && found == None; ++i) found = find(x, children[i]);
    if (children) XFree(children);
    return found;
}

// The exit code, or -1 when the process still runs after `seconds`. Closes the window if asked.
int finish(pid_t pid, Display* x, double seconds, bool* window) {
    const auto start = Clock::now();
    while (std::chrono::duration<double>(Clock::now() - start).count() < seconds) {
        int status = 0;
        if (waitpid(pid, &status, WNOHANG) == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : -2;
        if (x && !*window) {
            if (const Window w = find(x, DefaultRootWindow(x)); w != None) {
                *window = true;
                XEvent close{};
                close.xclient.type = ClientMessage;
                close.xclient.window = w;
                close.xclient.message_type = XInternAtom(x, "WM_PROTOCOLS", False);
                close.xclient.format = 32;
                close.xclient.data.l[0] = static_cast<long>(XInternAtom(x, "WM_DELETE_WINDOW", False));
                XSendEvent(x, w, False, NoEventMask, &close);
                XFlush(x);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
    return -1;
}

}  // namespace

int main(int argc, char** argv) {
    constexpr int kRefused = chudware::security::kIntegrityFailureExitCode;
    if (argc == 2 && std::strcmp(argv[1], "--show") == 0) {  // by hand, on X11 or Wayland
        core::payload_gate::arm("/nonexistent/usr/bin/chudware", true);
        core::payload_gate::require();
    }
    bool window = false;
    require(finish(launch(Main::Waits, true, false), nullptr, 8, &window) == kRefused,
            "without a window system the launch still ends with the refusal");
    require(finish(launch(Main::FrameLoop, false, true), nullptr, 8, &window) == kRefused,
            "a launch nobody watches ends without a window");
    require(finish(launch(Main::Busy, true, true), nullptr, 20, &window) == kRefused,
            "a main thread that never looks does not keep a refused launch alive");
    // A window left open by another program reports errors when it closes under us.
    XSetErrorHandler([](Display*, XErrorEvent*) { return 0; });
    Display* x = XOpenDisplay(nullptr);
    if (!x) {
        const char* named = std::getenv("DISPLAY");
        require(!named || !*named, "the X11 display named by DISPLAY opens");
        std::puts("payload refusal: no X11 display, the window cases did not run");
        return 0;
    }
    for (const Main main : {Main::FrameLoop, Main::Waits}) {
        window = false;
        const int code = finish(launch(main, true, true), x, 30, &window);
        require(window, "the reason is shown in a window");
        require(code == kRefused, "closing the window ends the launch with the refusal");
    }
    XCloseDisplay(x);
    std::puts("payload refusal: all cases passed");
    return 0;
}

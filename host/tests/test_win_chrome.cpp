// Hit-testing of the custom Windows title bar (win_chrome.cpp): the real WndProc runs on a
// real window, which is never shown.
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>

#include <windows.h>

#include <cstdio>

#include "win_chrome.h"

namespace {

int g_failures = 0;

void expectHit(HWND hwnd, const char* what, int clientX, int clientY, LRESULT want) {
    POINT pt{clientX, clientY};
    ClientToScreen(hwnd, &pt);
    const LRESULT got = SendMessageW(hwnd, WM_NCHITTEST, 0, MAKELPARAM(pt.x, pt.y));
    if (got == want) return;
    std::printf("FAIL %s: client (%d,%d) hit %lld, want %lld\n", what, clientX, clientY,
                static_cast<long long>(got), static_cast<long long>(want));
    ++g_failures;
}

}  // namespace

int main() {
    if (!glfwInit()) return 77;
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    GLFWwindow* win = glfwCreateWindow(900, 600, "test_win_chrome", nullptr, nullptr);
    if (!win) {
        glfwTerminate();
        return 77;
    }

    static chrome::HitLayout layout;
    layout.titleBarHeight = 40;
    layout.resizeBorder = 6;
    chrome::install(win, &layout);
    HWND hwnd = glfwGetWin32Window(win);

    const auto layOut = [&](int& width, int& height) {
        RECT rc{};
        GetClientRect(hwnd, &rc);
        width = rc.right;
        height = rc.bottom;
        layout.clearSpans();
        layout.addSpan(10, 60);                // a menu
        layout.addSpan(width - 120, width);    // the window buttons
    };

    int w = 0, h = 0;
    layOut(w, h);
    expectHit(hwnd, "restored corner resizes", 0, h - 1, HTBOTTOMLEFT);
    expectHit(hwnd, "restored right edge resizes", w - 1, h / 2, HTRIGHT);
    expectHit(hwnd, "restored menu", 30, 20, HTCLIENT);
    expectHit(hwnd, "restored caption", 200, 20, HTCAPTION);
    expectHit(hwnd, "restored content", 200, 200, HTCLIENT);

    // A native move/size loop runs inside the event pump and ends only when the user lets go.
    // pumpEvents() has to keep returning meanwhile, or the frame loop stops for the whole drag.
    const auto sizing = [] {
        GUITHREADINFO info{};
        info.cbSize = sizeof(info);
        return GetGUIThreadInfo(GetCurrentThreadId(), &info) && (info.flags & GUI_INMOVESIZE);
    };
    PostMessageW(hwnd, WM_SYSCOMMAND, SC_SIZE, 0);  // keyboard sizing: needs no mouse input
    int framesWhileSizing = 0;
    bool sized = false;
    for (const ULONGLONG giveUp = GetTickCount64() + 5000; GetTickCount64() < giveUp;) {
        chrome::pumpEvents(0.0);
        if (sizing()) {
            sized = true;
            if (++framesWhileSizing == 5) SendMessageW(hwnd, WM_CANCELMODE, 0, 0);  // "let go"
        } else if (sized) {
            break;
        }
    }
    if (!sized) {
        // Windows starts the loop only on an interactive desktop; a service session has none.
        std::printf("note: no size loop on this desktop, frames during it not checked\n");
    } else if (framesWhileSizing < 5 || sizing()) {
        std::printf("FAIL size loop: frames while sizing %d, still sizing %d\n",
                    framesWhileSizing, sizing());
        ++g_failures;
    }

    // Maximize without showing: the style makes the window report itself maximized, and the
    // rectangle overhangs the work area by the frame, as Windows places a maximized window.
    const UINT dpi = GetDpiForWindow(hwnd);
    const int frame = GetSystemMetricsForDpi(SM_CXFRAME, dpi) +
                      GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
    SetWindowLongPtrW(hwnd, GWL_STYLE, GetWindowLongPtrW(hwnd, GWL_STYLE) | WS_MAXIMIZE);
    SetWindowPos(hwnd, nullptr, mi.rcWork.left - frame, mi.rcWork.top - frame,
                 mi.rcWork.right - mi.rcWork.left + 2 * frame,
                 mi.rcWork.bottom - mi.rcWork.top + 2 * frame,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    layOut(w, h);

    POINT origin{0, 0};
    ClientToScreen(hwnd, &origin);
    if (origin.x != mi.rcWork.left || origin.y != mi.rcWork.top ||
        w != mi.rcWork.right - mi.rcWork.left || h != mi.rcWork.bottom - mi.rcWork.top) {
        std::printf("FAIL maximized client area (%ld,%ld) %dx%d does not fill the work area\n",
                    origin.x, origin.y, w, h);
        ++g_failures;
    }
    expectHit(hwnd, "maximized close button, screen corner", w - 1, 0, HTCLIENT);
    expectHit(hwnd, "maximized window buttons, first pixel", w - 120, 20, HTCLIENT);
    expectHit(hwnd, "maximized left of the window buttons", w - 121, 20, HTCAPTION);
    expectHit(hwnd, "maximized menu, last pixel", 59, 20, HTCLIENT);
    expectHit(hwnd, "maximized caption, last row", 200, 39, HTCAPTION);
    expectHit(hwnd, "maximized content, first row", 200, 40, HTCLIENT);

    glfwDestroyWindow(win);
    glfwTerminate();
    std::printf("%s\n", g_failures ? "test_win_chrome FAILED" : "test_win_chrome ok");
    return g_failures ? 1 : 0;
}

#include "windows_update_window.h"

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <utility>

namespace chudware::update {
namespace {

constexpr wchar_t kClass[] = L"ChudwareUpdateWindow";
constexpr COLORREF kBackground = RGB(24, 26, 31);
constexpr COLORREF kBorder = RGB(58, 62, 72);
constexpr COLORREF kTitle = RGB(236, 238, 242);
constexpr COLORREF kText = RGB(160, 166, 178);
constexpr COLORREF kTrack = RGB(44, 48, 57);
constexpr COLORREF kBar = RGB(76, 141, 255);
constexpr int kWidth = 420, kHeight = 128;  // at 96 dpi
constexpr UINT_PTR kTimer = 1;

struct Content {
    std::wstring detail;
    int dpi = 96;
    HICON icon = nullptr;
    HFONT title = nullptr, text = nullptr;
    int px(int value) const { return MulDiv(value, dpi, 96); }
};

void fill(HDC dc, const RECT& rect, COLORREF color) {
    SetDCBrushColor(dc, color);
    FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

void paint(HDC dc, const RECT& area, const Content& c) {
    fill(dc, area, kBorder);
    RECT inner = area;
    InflateRect(&inner, -1, -1);
    fill(dc, inner, kBackground);
    const int left = c.icon ? c.px(80) : c.px(24);
    if (c.icon) DrawIconEx(dc, c.px(24), c.px(24), c.icon, c.px(40), c.px(40), 0, nullptr, DI_NORMAL);
    SetBkMode(dc, TRANSPARENT);
    RECT line{left, c.px(22), area.right - c.px(24), c.px(46)};
    SelectObject(dc, c.title);
    SetTextColor(dc, kTitle);
    DrawTextW(dc, L"Updating Chudware", -1, &line, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    line.top = c.px(46);
    line.bottom = c.px(68);
    SelectObject(dc, c.text);
    SetTextColor(dc, kText);
    DrawTextW(dc, c.detail.c_str(), -1, &line,
              DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);

    const RECT track{c.px(24), c.px(94), area.right - c.px(24), c.px(98)};
    fill(dc, track, kTrack);
    const int width = track.right - track.left, bar = width / 4;
    const int offset = static_cast<int>(GetTickCount64() % 1800 * (width + bar) / 1800) - bar;
    const RECT moving{std::max<LONG>(track.left, track.left + offset), track.top,
                      std::min<LONG>(track.right, track.left + offset + bar), track.bottom};
    if (moving.right > moving.left) fill(dc, moving, kBar);
}

LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wide, LPARAM param) {
    switch (message) {
        case WM_CLOSE: return 0;  // closing it would not stop the update
        case WM_ERASEBKGND: return 1;
        case WM_TIMER: InvalidateRect(window, nullptr, FALSE); return 0;
        case WM_NCHITTEST: return HTCAPTION;  // draggable, it has no title bar
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC screen = BeginPaint(window, &ps);
            RECT area{};
            GetClientRect(window, &area);
            HDC dc = CreateCompatibleDC(screen);
            HBITMAP bitmap = CreateCompatibleBitmap(screen, area.right, area.bottom);
            const HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
            const HGDIOBJ oldFont = GetCurrentObject(dc, OBJ_FONT);
            if (const auto* c = reinterpret_cast<const Content*>(GetWindowLongPtrW(window, GWLP_USERDATA)))
                paint(dc, area, *c);
            BitBlt(screen, 0, 0, area.right, area.bottom, dc, 0, 0, SRCCOPY);
            SelectObject(dc, oldFont);
            SelectObject(dc, oldBitmap);
            DeleteObject(bitmap);
            DeleteDC(dc);
            EndPaint(window, &ps);
            return 0;
        }
        default: return DefWindowProcW(window, message, wide, param);
    }
}

void show(const std::wstring& version, HANDLE close, std::atomic<void*>& handle) {
    // The helper has no manifest, so without this Windows would scale a blurry bitmap.
    SetProcessDPIAware();
    Content c;
    c.detail = (version.empty() ? L"Installing the new version" : L"Installing version " + version) +
               L". It will reopen when done.";
    if (HDC screen = GetDC(nullptr)) {
        c.dpi = GetDeviceCaps(screen, LOGPIXELSX);
        ReleaseDC(nullptr, screen);
    }
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    c.icon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                           c.px(40), c.px(40), LR_DEFAULTCOLOR));
    const auto font = [&](int size, int weight) {
        return CreateFontW(-c.px(size), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    };
    c.title = font(17, FW_SEMIBOLD);
    c.text = font(13, FW_NORMAL);

    WNDCLASSEXW definition{};
    definition.cbSize = sizeof(definition);
    definition.style = CS_DROPSHADOW;
    definition.lpfnWndProc = windowProc;
    definition.hInstance = instance;
    definition.hIcon = c.icon;
    definition.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32514));  // IDC_WAIT
    definition.lpszClassName = kClass;
    RegisterClassExW(&definition);
    RECT work{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int width = c.px(kWidth), height = c.px(kHeight);
    HWND window = CreateWindowExW(WS_EX_APPWINDOW, kClass, L"Updating Chudware", WS_POPUP,
                                  work.left + (work.right - work.left - width) / 2,
                                  work.top + (work.bottom - work.top - height) / 2,
                                  width, height, nullptr, nullptr, instance, nullptr);
    if (window) {
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&c));
        SetTimer(window, kTimer, 33, nullptr);
        ShowWindow(window, SW_SHOWNORMAL);
        SetForegroundWindow(window);
        handle = window;
    }
    // Without a window (no desktop to draw on) this only waits; the update goes on.
    while (MsgWaitForMultipleObjects(1, &close, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
    }
    handle = nullptr;
    if (window) DestroyWindow(window);
    DeleteObject(c.title);
    DeleteObject(c.text);
    if (c.icon) DestroyIcon(c.icon);
}

}  // namespace

UpdateWindow::UpdateWindow(std::wstring version)
    : closeEvent_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {
    if (closeEvent_)
        thread_ = std::thread([this, version = std::move(version)] { show(version, closeEvent_, window_); });
}

UpdateWindow::~UpdateWindow() {
    if (!closeEvent_) return;
    SetEvent(closeEvent_);
    thread_.join();
    CloseHandle(closeEvent_);
}

}  // namespace chudware::update

#endif

// ui::webview2::Browser — one Microsoft Edge WebView2 browser inside a native window.
//
// Compiled only with CHUDWARE_ENABLE_WEBVIEW2 (design: docs/design/webview2.md). This layer
// is Win32 and COM only, without ImGui or AppState, so tests/test_webview2_browser.cpp can
// drive it directly; WebView2View (webview2_web_view.h) adapts it to IWebViewBackend.
//
// Single-threaded: every call and callback happens on the thread that created the parent
// window. WebView2 reports through that thread's message queue, which the GLFW loop already
// pumps, so nothing here ever waits.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "ui/widgets/cef/cef_rpc_bridge.h"  // SessionCookie (CEF-free)

namespace ui::webview2 {

// Why this PC cannot run WebView2, in words for the user; empty when it can. Re-checked
// every few seconds, so installing the runtime takes effect without a restart.
const std::string& runtimeProblem();

struct Rect { int left = 0, top = 0, right = 0, bottom = 0; };

class Browser {
public:
    enum class Key { Escape, Digit };  // keys the app acts on even while the page has focus

    struct Events {
        std::function<void(Key, int digit)> key;
        std::function<void()> focused;  // the user clicked into the page
        std::function<void(const std::string& path, bool ok)> downloaded;
    };

    // `parent` is the HWND the page is shown in. `profile` names a persistent cookie jar and
    // site storage that no other profile can see.
    Browser(void* parent, const std::string& profile, Events events);
    ~Browser();
    Browser(const Browser&) = delete;
    Browser& operator=(const Browser&) = delete;

    const std::string& profile() const;

    // http(s) only; a missing scheme means https. Drops any popup pages. An empty `url`
    // starts the browser without loading a page, which is enough for exportCookies().
    void navigate(const std::string& url);
    void reload();
    void back();     // leaves a popup page once it has no history of its own
    void forward();
    bool canBack() const;
    bool canForward() const;

    const std::string& url() const;
    const std::string& error() const;
    bool active() const;    // the page has content
    bool starting() const;  // waiting for its first content
    bool focused() const;

    // Show the page at `area` (client pixels of the parent), except inside `holes`, where the
    // parent's own drawing stays visible and clickable. `enabled` false blocks all input.
    void place(const Rect& area, const std::vector<Rect>& holes, bool enabled);
    void hide();
    void releaseFocus();  // hand the keyboard back to the parent window

    // Every cookie of this profile; ok is false when the browser could not deliver them.
    void exportCookies(std::function<void(bool ok, std::vector<cef::SessionCookie>)> done);
    // Erase this profile's cookies and site storage and close its pages. `done` always
    // runs, after at most about four seconds.
    void clear(std::function<void()> done);

    struct Impl;
    Impl& impl() { return *impl_; }  // tests only

private:
    std::shared_ptr<Impl> impl_;
};

// True when `profile` has been used on this PC.
bool profileExists(const std::string& profile);

}  // namespace ui::webview2

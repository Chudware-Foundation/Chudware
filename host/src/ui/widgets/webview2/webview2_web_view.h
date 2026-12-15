// ui::WebView2View — Microsoft Edge WebView2 backend of IWebViewBackend (Windows).
//
// Compiled only with CHUDWARE_ENABLE_WEBVIEW2, the Microsoft Store build's browser
// (design: docs/design/webview2.md). WebView2 paints into its own child window above the GL
// surface, so after all panels have drawn finishFrame() cuts holes in that window wherever a
// menu, popup, tooltip or toast overlaps the page.
//
// GL/UI thread only, like the rest of the interface.
#pragma once

#include <utility>
#include <vector>

#include "ui/widgets/web_view_backend.h"

namespace ui {

class WebView2View final : public IWebViewBackend {
public:
    // Once after everything has drawn: position the pages drawn this frame, hide the others.
    static void finishFrame();
    // Hand the sessions stored in signed-in vendors' profiles to the worker again.
    static void restoreVendorSessions(
        AppState& st,
        const std::vector<std::pair<std::string, std::vector<std::string>>>& sites);
    // Close every page while the main window still exists.
    static void shutdown();

    WebView2View();
    ~WebView2View() override;
    WebView2View(const WebView2View&) = delete;
    WebView2View& operator=(const WebView2View&) = delete;

    void open(AppState& st, const std::string& siteOrUrl, bool isUrl) override;
    void attach(AppState&, const std::string&) override {}  // no worker-side sessions
    void close(AppState& st) override;
    void update(AppState& st) override;
    bool draw(AppState& st, ImVec2 avail) override;

    const std::string& url() const override;
    const std::string& loginState() const override;
    bool active() const override;
    bool starting() const override;
    const std::string& lastError() const override;

    void navigate(AppState& st, const std::string& url) override;
    void reload(AppState& st) override;
    void goBack(AppState& st) override;
    void goForward(AppState& st) override;
    bool canGoBack() const override;
    bool canGoForward() const override;
    bool hasNavChrome() const override { return true; }
    bool usesWorkerEmbed() const override { return false; }
    bool available() const override;
    std::string unavailableReason() const override;

    void exportSession(AppState& st, const std::string& site, std::function<void(bool)> done) override;
    void clearSession(AppState& st, std::function<void()> done = nullptr) override;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace ui

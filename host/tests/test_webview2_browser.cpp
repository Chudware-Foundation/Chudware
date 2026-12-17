// test_webview2_browser.cpp — the WebView2 browser core against real pages on 127.0.0.1:
// navigation, popups, downloads, cookies and what pages are kept from doing.
// Exits with 77 (skipped) on a PC without the WebView2 Runtime.
#include <winsock2.h>
#include <cstddef>
#include <objbase.h>
#include <WebView2.h>

// Pass a fixed-version folder to both real loader calls in the missing-runtime
// child. The hosted Windows runner still found a runtime with only the
// environment override. All other cases use the installed runtime.
namespace ui::webview2 {
namespace {
PCWSTR testRuntimeFolder = nullptr;
HRESULT GetAvailableCoreWebView2BrowserVersionString(std::nullptr_t, LPWSTR* version) {
    return ::GetAvailableCoreWebView2BrowserVersionString(testRuntimeFolder, version);
}
HRESULT CreateCoreWebView2EnvironmentWithOptions(
    std::nullptr_t, PCWSTR data, ICoreWebView2EnvironmentOptions* options,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler* ready) {
    return ::CreateCoreWebView2EnvironmentWithOptions(testRuntimeFolder, data, options, ready);
}
}  // namespace
}  // namespace ui::webview2

// Compiled in, to reach the WebView behind a Browser and play the user in its page.
#include "ui/widgets/webview2/webview2_browser.cpp"

#include <atomic>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>

using namespace ui::webview2;
namespace fs = std::filesystem;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    std::fflush(stdout);
    if (!ok) ++failures;
}

// --- a tiny web site ---------------------------------------------------------------------
class Site {
public:
    unsigned short port = 0;
    Site() {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
        listener_ = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof address);
        int size = sizeof address;
        getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size);
        port = ntohs(address.sin_port);
        listen(listener_, 16);
        std::thread([this] {
            for (;;) {
                const SOCKET client = accept(listener_, nullptr, nullptr);
                if (client == INVALID_SOCKET) return;
                std::thread([this, client] { serve(client); }).detach();
            }
        }).detach();
    }
    std::string url(const std::string& path) const { return "http://127.0.0.1:" + std::to_string(port) + path; }
    // The request headers last sent for `path`.
    std::string request(const std::string& path) {
        std::lock_guard<std::mutex> lock(mutex_);
        return requests_[path];
    }

private:
    void serve(SOCKET client) {
        std::string in;
        char buffer[4096];
        while (in.find("\r\n\r\n") == std::string::npos) {
            const int n = recv(client, buffer, sizeof buffer, 0);
            if (n <= 0) { closesocket(client); return; }
            in.append(buffer, static_cast<size_t>(n));
        }
        const size_t start = in.find(' ') + 1;
        const std::string path = in.substr(start, in.find(' ', start) - start);
        { std::lock_guard<std::mutex> lock(mutex_); requests_[path] = in; }
        std::string status = "200 OK", headers = "Content-Type: text/html\r\n", body = "<title>" + path + "</title>" + path;
        if (path == "/cookies")
            headers += "Set-Cookie: kept=1; Max-Age=86400; HttpOnly; SameSite=Strict\r\n"
                       "Set-Cookie: session=2; Path=/; SameSite=Lax\r\n"
                       "Set-Cookie: plain=3; Max-Age=86400\r\n";
        if (path == "/popup")
            body += "<script>opener.postMessage('signed in', '*')</script>";
        if (path == "/opener")
            body += "<script>onmessage = e => { document.title = e.data }</script>";
        if (path == "/file") {
            headers = "Content-Type: application/octet-stream\r\nContent-Disposition: attachment; filename=part.step\r\n";
            body = "ISO-10303-21;";
        }
        if (path == "/missing") status = "404 Not Found";
        const std::string out = "HTTP/1.1 " + status + "\r\n" + headers + "Connection: close\r\nContent-Length: " +
                                std::to_string(body.size()) + "\r\n\r\n" + body;
        send(client, out.data(), static_cast<int>(out.size()), 0);
        shutdown(client, SD_SEND);
        while (recv(client, buffer, sizeof buffer, 0) > 0) {}
        closesocket(client);
    }
    SOCKET listener_ = INVALID_SOCKET;
    std::mutex mutex_;
    std::map<std::string, std::string> requests_;
};

// --- driving a browser -------------------------------------------------------------------
bool waitFor(const std::function<bool()>& done, int seconds = 20) {
    const ULONGLONG end = GetTickCount64() + static_cast<ULONGLONG>(seconds) * 1000;
    while (!done()) {
        if (GetTickCount64() > end) return false;
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_ALLINPUT);
    }
    return true;
}

void settle(int milliseconds) {
    const ULONGLONG end = GetTickCount64() + static_cast<ULONGLONG>(milliseconds);
    waitFor([end] { return GetTickCount64() >= end; });
}

// Evaluate script in the visible page; with `click`, as if the user had just clicked there.
std::string run(Browser& browser, const std::string& script, bool click = false) {
    std::string escaped;
    for (const char c : script) {
        if (c == '"' || c == '\\') escaped += '\\';
        escaped += c;
    }
    const std::string params = "{\"expression\":\"" + escaped + "\",\"awaitPromise\":true,\"returnByValue\":true," +
                               "\"userGesture\":" + (click ? "true" : "false") + "}";
    bool finished = false;
    std::string result;
    browser.impl().top()->web->CallDevToolsProtocolMethod(
        L"Runtime.evaluate", wide(params).c_str(),
        Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
            [&](HRESULT, LPCWSTR json) -> HRESULT {
                result = narrow(json);
                finished = true;
                return S_OK;
            }).Get());
    waitFor([&] { return finished; });
    return result;
}

bool loaded(Browser& browser, const std::string& url, int seconds = 20) {
    return waitFor([&] {
        return browser.active() && browser.url() == url && !browser.impl().top()->starting;
    }, seconds);
}

std::map<std::string, ui::cef::SessionCookie> cookies(Browser& browser, bool* ok = nullptr) {
    std::map<std::string, ui::cef::SessionCookie> jar;
    bool finished = false;
    browser.exportCookies([&](bool good, std::vector<ui::cef::SessionCookie> all) {
        for (auto& cookie : all) jar[cookie.name] = cookie;
        if (ok) *ok = good;
        finished = true;
    });
    check(waitFor([&] { return finished; }), "cookie export finishes");
    return jar;
}

bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

HWND testWindow() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ChudwareWebView2Test";
    RegisterClassW(&wc);
    // Off every screen and never activated: the test must not disturb the desktop it runs on.
    HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP | WS_CLIPCHILDREN,
                                  -30000, -30000, 1000, 800, nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(window, SW_SHOWNOACTIVATE);
    return window;
}

// Run this program again with `mode`; the browser starts anew there.
int child(const wchar_t* mode) {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring command = L"\"" + std::wstring(path) + L"\" " + mode;
    STARTUPINFOW startup{sizeof startup};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &process)) return -1;
    WaitForSingleObject(process.hProcess, 60000);
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return static_cast<int>(code);
}

void testNavigation(Browser& browser, Site& site) {
    browser.navigate(site.url("/one"));
    check(browser.starting(), "a first page reports starting at once");
    // The first page in a new data folder once took over 20 s on a fresh CI machine. A page
    // asked for before it loads replaces it, and the history below needs it.
    const ULONGLONG started = GetTickCount64();
    check(loaded(browser, site.url("/one"), 120), "first page loads");
    std::printf("      in %.1f s\n", (GetTickCount64() - started) / 1000.0);
    check(!browser.canBack() && !browser.canForward(), "no history yet");
    browser.navigate(site.url("/two"));
    check(loaded(browser, site.url("/two")) && browser.canBack(), "second page loads");
    browser.back();
    check(loaded(browser, site.url("/one")) && waitFor([&] { return browser.canForward(); }), "back");
    browser.forward();
    check(loaded(browser, site.url("/two")), "forward");
    browser.reload();
    settle(300);
    check(loaded(browser, site.url("/two")) && browser.error().empty(), "reload");
    browser.navigate(site.url("/missing"));
    check(loaded(browser, site.url("/missing")) && browser.error().empty(), "a 404 page is still a page");
    browser.navigate("http://127.0.0.1:9999/");
    check(waitFor([&] { return !browser.error().empty(); }), "a refused connection is an error");
    std::printf("      %s\n", browser.error().c_str());
    browser.navigate(site.url("/one"));
    check(loaded(browser, site.url("/one")) && browser.error().empty(), "and the next page clears it");
}

void testLimits(Browser& browser, Site& site) {
    browser.navigate(site.url("/limits"));
    loaded(browser, site.url("/limits"));
    for (const char* address : {"file:///C:/Windows/win.ini", "edge://settings", "chrome://version"}) {
        browser.navigate(address);
        check(!browser.error().empty() && browser.url() == site.url("/limits"), address);
        browser.reload();
        settle(200);
        loaded(browser, site.url("/limits"));
    }
    run(browser, "location.href = 'mailto:someone@example.com'", true);
    run(browser, "location.href = 'file:///C:/Windows/win.ini'", true);
    run(browser, "location.href = 'ms-settings:'", true);
    run(browser, "location.href = 'data:text/html,hello'", true);
    settle(500);
    check(browser.url() == site.url("/limits") && browser.error().empty(), "a page cannot leave http(s)");

    bool messaged = false;
    EventRegistrationToken token{};
    browser.impl().top()->web->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs*) -> HRESULT { messaged = true; return S_OK; }).Get(), &token);
    run(browser, "window.chrome && chrome.webview && chrome.webview.postMessage('hello')");
    settle(300);
    check(!messaged, "a page cannot message the app");
    browser.impl().top()->web->remove_WebMessageReceived(token);
    const std::string agent = run(browser, "navigator.userAgent");
    check(has(agent, "Edg/") && !has(agent, "Chudware"), "genuine user agent");
    check(has(run(browser, "String(navigator.webdriver)"), "false"), "not an automated browser");
    check(has(run(browser, "new Promise(r => navigator.geolocation.getCurrentPosition("
                           "() => r('granted'), e => r('code ' + e.code)))", true), "code 1"), "location is denied");
    for (const char* name : {"camera", "microphone", "notifications"}) {
        const std::string media = std::string(name) == "camera" ? "{video:true}" : "{audio:true}";
        const std::string script = std::string(name) == "notifications"
            ? "Notification.requestPermission()"
            : "navigator.mediaDevices.getUserMedia(" + media + ").then(() => 'granted', e => e.name)";
        const std::string answer = run(browser, script, true);
        check(has(answer, "denied") || has(answer, "NotAllowedError") || has(answer, "NotFoundError"), name);
    }
}

void testPopups(Browser& browser, Site& site) {
    browser.navigate(site.url("/opener"));
    loaded(browser, site.url("/opener"));
    run(browser, "window.open('/popup') && 0");
    settle(500);
    check(browser.impl().pages.size() == 1, "a popup nobody asked for is blocked");
    run(browser, "window.open('/popup') && 0", true);
    check(loaded(browser, site.url("/popup")), "a popup shows over its opener");
    check(browser.canBack(), "back leaves the popup");
    run(browser, "window.close()");
    check(waitFor([&] { return browser.url() == site.url("/opener"); }), "a popup that closes itself uncovers its opener");
    check(has(run(browser, "document.title"), "signed in"), "the opener got the popup's message");
    run(browser, "window.open('/popup') && 0", true);
    loaded(browser, site.url("/popup"));
    browser.back();
    check(browser.url() == site.url("/opener"), "back uncovers the opener");
    run(browser, "window.open('file:///C:/Windows/win.ini') && 0", true);
    settle(500);
    check(browser.impl().pages.size() == 1, "a popup outside http(s) is blocked");
}

void testCrash(Browser& browser, Site& site) {
    UINT32 pid = 0;
    browser.impl().top()->web->get_BrowserProcessId(&pid);
    const HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    TerminateProcess(process, 1);
    CloseHandle(process);
    check(waitFor([&] { return !browser.error().empty(); }) && !browser.active(), "a crashed browser is an error");
    browser.reload();
    check(loaded(browser, site.url("/opener")) && browser.error().empty(), "and reload starts it again");
}

void testDownload(Browser& browser, Site& site, const fs::path& folder, const std::string& path, const bool& ok) {
    fs::create_directories(folder);
    ComPtr<ICoreWebView2_13> web;
    ComPtr<ICoreWebView2Profile> profile;
    browser.impl().top()->web.As(&web);
    web->get_Profile(&profile);
    profile->put_DefaultDownloadFolderPath(folder.c_str());
    run(browser, "location.href = '/file'", true);
    check(waitFor([&] { return !path.empty(); }) && ok && has(path, "part.step"), "a download completes");
    check(fs::exists(folder / "part.step"), "and is where it says");
    check(browser.url() == site.url("/opener") && browser.error().empty(), "the page stays");
}

}  // namespace

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    const fs::path root = mode.empty() ? fs::temp_directory_path() / ("chudware-webview2-" + std::to_string(GetCurrentProcessId()))
                                       : fs::path(std::getenv("CHUDWARE_CEF_CACHE_ROOT"));
    _putenv_s("CHUDWARE_CEF_CACHE_ROOT", root.string().c_str());

    if (mode == "missing") {
        const fs::path missing = root / "empty-runtime";
        fs::create_directories(missing);
        check(fs::is_empty(missing), "the fixed runtime folder is empty");
        check(_wputenv_s(L"WEBVIEW2_BROWSER_EXECUTABLE_FOLDER", L"") == 0,
              "the child clears any inherited runtime override");
        testRuntimeFolder = missing.c_str();
        check(!runtimeProblem().empty(), "a missing runtime is reported");
        std::printf("      %s\n", runtimeProblem().c_str());
        Browser browser(testWindow(), "web", {});
        Site site;
        browser.navigate(site.url("/one"));
        check(waitFor([&] { return !browser.error().empty() || browser.active(); }) &&
              !browser.error().empty() && !browser.starting() && !browser.impl().top(),
              "and using it anyway fails before opening a page");
        bool ok = true;
        check(cookies(browser, &ok).empty() && !ok, "there is nothing to export");
        return failures;
    }
    if (!runtimeProblem().empty()) {
        std::printf("skipped: %s\n", runtimeProblem().c_str());
        return 77;
    }
    const HWND window = testWindow();
    if (mode == "restarted") {
        Browser browser(window, "vendor-one", {});
        bool ok = false;
        auto jar = cookies(browser, &ok);
        check(ok, "the restarted profile exports successfully");
        check(jar.count("kept") == 1 && jar.count("plain") == 1, "cookies survive a restart");
        check(jar.count("session") == 0, "session cookies do not");
        return failures;
    }

    Site site;
    {
        std::string path;
        bool ok = false;
        Browser::Events events;
        events.downloaded = [&](const std::string& file, bool good) { path = file; ok = good; };
        Browser browser(window, "web", events);
        browser.place({0, 0, 900, 700}, {}, true);
        testNavigation(browser, site);
        browser.place({0, 0, 900, 700}, {{100, 100, 200, 200}}, true);
        testLimits(browser, site);
        testPopups(browser, site);
        testDownload(browser, site, root / "downloads", path, ok);
        testCrash(browser, site);
    }
    HANDLE profileProcess = nullptr;
    {
        Browser one(window, "vendor-one", {}), two(window, "vendor-two", {});
        one.navigate(site.url("/cookies"));
        loaded(one, site.url("/cookies"));
        one.navigate(site.url("/as-one"));
        two.navigate(site.url("/as-two"));
        loaded(one, site.url("/as-one"));
        loaded(two, site.url("/as-two"));
        check(has(site.request("/as-one"), "kept=1"), "a vendor's page gets its cookies back");
        check(!has(site.request("/as-two"), "kept=1"), "another vendor's page does not");
        check(cookies(two).empty(), "and has none to export");
        auto jar = cookies(one);
        const auto& kept = jar["kept"];
        check(kept.value == "1" && kept.domain == "127.0.0.1" && kept.path == "/" && kept.httpOnly && !kept.secure &&
                  kept.sameSite == "strict" && kept.expires > 1e9, "a persistent cookie exports in full");
        check(jar["session"].value == "2" && jar["session"].expires <= 0 && jar["session"].sameSite == "lax",
              "a session cookie exports as one");
        check(jar["plain"].sameSite == "lax" && !jar["plain"].httpOnly, "an unset policy exports as the browser's default");
        check(profileExists("vendor-one") && !profileExists("vendor-three"), "used profiles are found on disk");
        // Both profiles share one runtime. Observe this instance while its
        // controller is still live, before the last page starts closing.
        UINT32 pid = 0;
        if (one.impl().top() && SUCCEEDED(one.impl().top()->web->get_BrowserProcessId(&pid)))
            profileProcess = OpenProcess(SYNCHRONIZE, FALSE, pid);
        check(profileProcess != nullptr, "the profile process can be observed");
    }
    // Closing the last controller is asynchronous. Starting another client
    // while the old process still owns the folder is not a cold restart.
    if (profileProcess) {
        check(waitFor([&] { return WaitForSingleObject(profileProcess, 0) == WAIT_OBJECT_0; }),
              "the previous browser process exits before restart");
        CloseHandle(profileProcess);
    }
    check(child(L"restarted") == 0, "restart");
    check(child(L"missing") == 0, "missing runtime");
    {
        Browser one(window, "vendor-one", {}), web(window, "web", {});
        web.navigate(site.url("/cookies"));
        loaded(web, site.url("/cookies"));
        bool finished = false;
        one.clear([&] { finished = true; });
        check(waitFor([&] { return finished; }, 6), "clearing finishes");
        check(!one.active() && one.url().empty(), "and closes the page");
        check(cookies(one).empty(), "a cleared profile has no cookies");
        check(cookies(web).count("kept") == 1, "other profiles keep theirs");
    }
    DestroyWindow(window);
    for (int i = 0; i < 50; ++i) {  // the browser process lets go of its folder shortly after
        std::error_code ec;
        fs::remove_all(root, ec);
        if (!fs::exists(root)) break;
        settle(200);
    }
    std::printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

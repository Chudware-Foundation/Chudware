// webview2/webview2_browser.cpp — see webview2_browser.h and docs/design/webview2.md.
//
// Callbacks hold weak references: a Browser may be destroyed while WebView2 still has work
// in flight, and late results are then dropped.
#include "webview2_browser.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <wrl.h>

#include <WebView2.h>
#include <WebView2EnvironmentOptions.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <utility>

namespace ui::webview2 {
namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

// Profiles, profile clearing and every other interface used here exist from this runtime on.
constexpr wchar_t kMinRuntime[] = L"114.0.1823.32";
// Only the browser test can point the loader at an empty fixed-version folder.
// The application always asks for the installed runtime.
#ifdef CHUDWARE_WEBVIEW2_BROWSER_TEST
PCWSTR runtimeFolder = nullptr;
#else
constexpr PCWSTR runtimeFolder = nullptr;
#endif
constexpr size_t kMaxPopups = 8;
constexpr UINT kSweepMessage = WM_APP + 1;
constexpr UINT_PTR kClearTimer = 1;
constexpr UINT kClearTimeoutMs = 4000;

std::wstring wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string narrow(const wchar_t* s) {
    if (!s || !*s) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
    out.pop_back();  // the terminator
    return out;
}

// A string the callee allocates with CoTaskMemAlloc.
struct TaskString {
    LPWSTR value = nullptr;
    TaskString() = default;
    TaskString(const TaskString&) = delete;
    TaskString& operator=(const TaskString&) = delete;
    ~TaskString() { CoTaskMemFree(value); }
    std::string utf8() const { return narrow(value); }
};

std::string hex(HRESULT hr) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%08lX", static_cast<unsigned long>(hr));
    return text;
}

bool startsWith(const std::string& url, const char* prefix) {
    return _strnicmp(url.c_str(), prefix, std::strlen(prefix)) == 0;
}

bool webUrl(const std::string& url) { return startsWith(url, "https://") || startsWith(url, "http://"); }

// Beside the CEF panel's profile, in the folder the app already treats as browser data.
std::filesystem::path userDataDir() {
    namespace fs = std::filesystem;
    fs::path root;
    if (const wchar_t* custom = _wgetenv(L"CHUDWARE_CEF_CACHE_ROOT"); custom && *custom) {
        root = custom;
    } else {
        wchar_t local[MAX_PATH];
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local)))
            root = fs::path(local) / L"chudware" / L"cef_cache_gui";
    }
    if (root.empty()) return {};
    root /= L"webview2";
    std::error_code ec;
    fs::create_directories(root, ec);
    // Windows redirects a packaged app's AppData into the package, and the browser process
    // runs outside the package. Give it the folder's real location, so both see the same one.
    const HANDLE dir = CreateFileW(root.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (dir == INVALID_HANDLE_VALUE) return {};
    std::wstring real(32768, L'\0');
    const DWORD n = GetFinalPathNameByHandleW(dir, real.data(), static_cast<DWORD>(real.size()), 0);
    CloseHandle(dir);
    if (n == 0 || n >= real.size()) return root;
    real.resize(n);
    if (real.rfind(L"\\\\?\\UNC\\", 0) == 0) return L"\\\\" + real.substr(8);
    if (real.rfind(L"\\\\?\\", 0) == 0) return real.substr(4);
    return real;
}

const char* describe(COREWEBVIEW2_WEB_ERROR_STATUS status) {
    switch (status) {
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_COMMON_NAME_IS_INCORRECT:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_EXPIRED:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_REVOKED:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_IS_INVALID:
        return "the site's security certificate is not valid";
    case COREWEBVIEW2_WEB_ERROR_STATUS_TIMEOUT: return "the site took too long to respond";
    case COREWEBVIEW2_WEB_ERROR_STATUS_DISCONNECTED: return "there is no internet connection";
    case COREWEBVIEW2_WEB_ERROR_STATUS_SERVER_UNREACHABLE:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CANNOT_CONNECT: return "could not connect to the site";
    case COREWEBVIEW2_WEB_ERROR_STATUS_HOST_NAME_NOT_RESOLVED: return "the site's address was not found";
    case COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_ABORTED:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_RESET: return "the connection was interrupted";
    default: return "page failed to load";
    }
}

// The one WebView2 environment (browser process and user data folder) of this process.
struct Environment {
    using Ready = std::function<void(ICoreWebView2Environment10*, HRESULT)>;
    ComPtr<ICoreWebView2Environment10> env;
    std::vector<Ready> waiting;

    static Environment& get() {
        // Never destroyed: releasing it during static destruction would call into COM late.
        static auto* const instance = new Environment;
        return *instance;
    }

    void request(Ready ready) {
        if (env) { ready(env.Get(), S_OK); return; }
        waiting.push_back(std::move(ready));
        if (waiting.size() > 1) return;
        const std::filesystem::path folder = userDataDir();
        auto options = Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
        options->put_TargetCompatibleBrowserVersion(kMinRuntime);
        const HRESULT hr = folder.empty() ? HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)
            : CreateCoreWebView2EnvironmentWithOptions(
                  runtimeFolder, folder.c_str(), options.Get(),
                  Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
                      [this](HRESULT result, ICoreWebView2Environment* created) -> HRESULT {
                          if (SUCCEEDED(result)) result = created->QueryInterface(IID_PPV_ARGS(&env));
                          finish(result);
                          return S_OK;
                      }).Get());
        if (FAILED(hr)) finish(hr);
    }

    void finish(HRESULT hr) {
        for (auto& callback : std::exchange(waiting, {})) callback(env.Get(), hr);
    }
};

// What the user may do from the page's right-click menu. Everything else (save as, print,
// inspect, open in a new window, share, ...) is dropped.
bool contextItemAllowed(const std::string& name) {
    for (const char* allowed : {"back", "forward", "reload", "undo", "redo", "cut", "copy", "paste",
                                "pasteAndMatchStyle", "selectAll", "copyLinkLocation", "copyImage"})
        if (name == allowed) return true;
    return false;
}

}  // namespace

const std::string& runtimeProblem() {
    static std::string problem;
    static ULONGLONG checkedAt = 0;
    const ULONGLONG now = GetTickCount64();
    if (checkedAt && now - checkedAt < 3000) return problem;
    checkedAt = now;
    // WebView2 needs a single-threaded apartment, kept for the life of the process.
    static const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(com)) return problem = "The in-app browser could not start (" + hex(com) + ").";
    TaskString version;
    const HRESULT hr = GetAvailableCoreWebView2BrowserVersionString(runtimeFolder, &version.value);
    int order = 0;
    if (FAILED(hr) || !version.value || !*version.value)
        problem = "The in-app browser uses the Microsoft Edge WebView2 Runtime, which is not "
                  "installed on this PC.";
    else if (SUCCEEDED(CompareBrowserVersions(version.value, kMinRuntime, &order)) && order < 0)
        problem = "The Microsoft Edge WebView2 Runtime on this PC is too old for the in-app browser.";
    else
        problem.clear();
    return problem;
}

bool profileExists(const std::string& profile) {
    std::error_code ec;
    return std::filesystem::is_directory(userDataDir() / L"EBWebView" / (L"WV2Profile_" + wide(profile)), ec);
}

// One WebView: the page itself, or a popup it opened, shown over its opener.
struct Page {
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2> web;
    std::string url, requested, error;
    UINT64 navigation = 0;  // the latest one; results of older ones are ignored
    bool active = false, starting = false;
    bool canBack = false, canForward = false;
    bool focused = false, fullscreen = false;
    bool download = false;  // the current navigation turned into a download
    bool closing = false;   // removed by the next sweep
    int downloads = 0;      // still running
};

struct Browser::Impl : std::enable_shared_from_this<Impl> {
    HWND parent = nullptr, host = nullptr;
    std::string profile;
    Events events;
    std::vector<std::shared_ptr<Page>> pages;  // [0] is the page, the rest are nested popups
    bool creating = false;
    std::string wanted;  // last requested address, for a page that does not exist yet
    std::string error;   // failure to get any page at all
    unsigned generation = 0;
    Rect area;
    std::vector<Rect> holes;
    POINT screenPos{};
    bool shown = false;
    std::function<void()> cleared;
    std::vector<std::function<void(ICoreWebView2*)>> whenReady;

    Page* top() const { return pages.empty() ? nullptr : pages.back().get(); }

    // --- host window ---------------------------------------------------------------------
    static LRESULT CALLBACK proc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_ERASEBKGND) return 1;
        if (self && message == WM_SETFOCUS) {
            if (self->top()) self->focusTop();
            return 0;
        }
        if (self && message == kSweepMessage) { self->sweep(); return 0; }
        if (self && message == WM_TIMER && wParam == kClearTimer) { self->finishClear(); return 0; }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    void createHost() {
        constexpr wchar_t kClass[] = L"ChudwareWebView2Host";
        static const ATOM registered = [&] {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof wc;
            wc.lpfnWndProc = proc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
            wc.lpszClassName = kClass;
            return RegisterClassExW(&wc);
        }();
        if (!registered) return;
        host = CreateWindowExW(0, kClass, L"", WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                               0, 0, 1280, 800, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (host) SetWindowLongPtrW(host, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    }

    // Pages are never closed inside their own event handlers.
    void requestSweep() { PostMessageW(host, kSweepMessage, 0, 0); }

    void sweep() {
        for (size_t i = 1; i < pages.size(); ++i)
            if (pages[i]->closing) {  // its own popups go with it
                closePages(i);
                return;
            }
    }

    void closePages(size_t from) {
        if (pages.size() <= from) return;
        const bool focused = top()->focused;
        if (focused) SetFocus(parent);
        while (pages.size() > from) {
            auto page = std::move(pages.back());
            pages.pop_back();
            page->controller->Close();
        }
        showTop();
        if (focused && from) focusTop();
    }

    void focusTop() { top()->controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC); }

    void showTop() {
        RECT client{};
        GetClientRect(host, &client);
        for (const auto& page : pages) {
            const bool visible = shown && page == pages.back();
            page->controller->put_Bounds(client);
            page->controller->put_IsVisible(visible);
        }
    }

    // --- pages ---------------------------------------------------------------------------
    using Created = std::function<void(std::shared_ptr<Page>, HRESULT)>;
    void createPage(Created created) {
        const std::weak_ptr<Impl> weak = weak_from_this();
        const unsigned expected = generation;
        Environment::get().request([weak, expected, created](ICoreWebView2Environment10* env, HRESULT hr) {
            auto self = weak.lock();
            if (!self || self->generation != expected) return;
            ComPtr<ICoreWebView2ControllerOptions> options;
            if (SUCCEEDED(hr)) hr = env->CreateCoreWebView2ControllerOptions(&options);
            if (SUCCEEDED(hr)) hr = options->put_ProfileName(wide(self->profile).c_str());
            if (SUCCEEDED(hr))
                hr = env->CreateCoreWebView2ControllerWithOptions(
                    self->host, options.Get(),
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [weak, expected, created](HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
                            auto self = weak.lock();
                            if (!self || self->generation != expected) {
                                if (controller) controller->Close();
                                return S_OK;
                            }
                            auto page = std::make_shared<Page>();
                            if (SUCCEEDED(result)) {
                                page->controller = controller;
                                result = controller->get_CoreWebView2(&page->web);
                            }
                            if (SUCCEEDED(result)) result = self->configure(page);
                            if (FAILED(result) && page->controller) page->controller->Close();
                            created(SUCCEEDED(result) ? page : nullptr, result);
                            return S_OK;
                        }).Get());
            if (FAILED(hr)) created(nullptr, hr);
        });
    }

    // Settings that keep pages away from the app, then the events that report back. Anything
    // that limits a page must succeed, or the page is not created.
    HRESULT configure(const std::shared_ptr<Page>& page) {
        HRESULT hr = S_OK;
        const auto need = [&hr](HRESULT result) { if (SUCCEEDED(hr) && FAILED(result)) hr = result; };
        ICoreWebView2* web = page->web.Get();
        ICoreWebView2Controller* controller = page->controller.Get();
        const std::weak_ptr<Impl> weak = weak_from_this();
        const std::weak_ptr<Page> weakPage = page;
        EventRegistrationToken token{};

        ComPtr<ICoreWebView2Settings> settings;
        ComPtr<ICoreWebView2Settings4> autofill;
        need(web->get_Settings(&settings));
        if (SUCCEEDED(hr)) need(settings.As(&autofill));
        if (FAILED(hr)) return hr;
        need(settings->put_IsWebMessageEnabled(FALSE));
        need(settings->put_AreHostObjectsAllowed(FALSE));
#ifdef NDEBUG
        need(settings->put_AreDevToolsEnabled(FALSE));
#endif
        need(settings->put_IsStatusBarEnabled(FALSE));
        need(autofill->put_IsPasswordAutosaveEnabled(FALSE));
        need(autofill->put_IsGeneralAutofillEnabled(FALSE));

        need(web->add_NavigationStarting(Callback<ICoreWebView2NavigationStartingEventHandler>(
            [weakPage](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                TaskString uri;
                args->get_Uri(&uri.value);
                const std::string url = uri.utf8();
                if (!webUrl(url) && url != "about:blank") return args->put_Cancel(TRUE);
                if (auto page = weakPage.lock()) {
                    args->get_NavigationId(&page->navigation);
                    page->requested = url;
                    page->error.clear();
                    page->download = false;
                    page->starting = true;
                }
                return S_OK;
            }).Get(), &token));
        need(web->add_FrameNavigationStarting(Callback<ICoreWebView2NavigationStartingEventHandler>(
            [](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                TaskString uri;
                args->get_Uri(&uri.value);
                const std::string url = uri.utf8();
                // Frames legitimately use generated documents; those cannot leave the page.
                const bool allowed = webUrl(url) || startsWith(url, "about:") ||
                                     startsWith(url, "blob:") || startsWith(url, "data:");
                return allowed ? S_OK : args->put_Cancel(TRUE);
            }).Get(), &token));
        need(web->add_ContentLoading(Callback<ICoreWebView2ContentLoadingEventHandler>(
            [weakPage](ICoreWebView2*, ICoreWebView2ContentLoadingEventArgs* args) -> HRESULT {
                BOOL errorPage = FALSE;
                args->get_IsErrorPage(&errorPage);
                // A new WebView first loads an empty about:blank; that is not content yet.
                if (auto page = weakPage.lock(); page && !errorPage && !page->requested.empty()) {
                    page->active = true;
                    page->starting = false;
                }
                return S_OK;
            }).Get(), &token));
        need(web->add_SourceChanged(Callback<ICoreWebView2SourceChangedEventHandler>(
            [weakPage](ICoreWebView2* sender, ICoreWebView2SourceChangedEventArgs*) -> HRESULT {
                TaskString uri;
                if (auto page = weakPage.lock(); page && SUCCEEDED(sender->get_Source(&uri.value)))
                    page->url = uri.utf8();
                return S_OK;
            }).Get(), &token));
        need(web->add_HistoryChanged(Callback<ICoreWebView2HistoryChangedEventHandler>(
            [weakPage](ICoreWebView2* sender, IUnknown*) -> HRESULT {
                if (auto page = weakPage.lock()) {
                    BOOL back = FALSE, forward = FALSE;
                    sender->get_CanGoBack(&back);
                    sender->get_CanGoForward(&forward);
                    page->canBack = back;
                    page->canForward = forward;
                }
                return S_OK;
            }).Get(), &token));
        need(web->add_NavigationCompleted(Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [weakPage](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                auto page = weakPage.lock();
                UINT64 id = 0;
                args->get_NavigationId(&id);
                if (!page || id != page->navigation) return S_OK;
                page->starting = false;
                BOOL ok = FALSE;
                args->get_IsSuccess(&ok);
                COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
                args->get_WebErrorStatus(&status);
                // A 4xx or 5xx reply counts as a failure here, but the site did answer and
                // its page is on screen.
                int http = 0;
                ComPtr<ICoreWebView2NavigationCompletedEventArgs2> args2;
                if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&args2)))) args2->get_HttpStatusCode(&http);
                if (ok || http > 0 || page->download ||
                    status == COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED)
                    return S_OK;
                page->error = std::string("load error: ") + describe(status);
                return S_OK;
            }).Get(), &token));
        need(web->add_NewWindowRequested(Callback<ICoreWebView2NewWindowRequestedEventHandler>(
            [weak, weakPage](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                args->put_Handled(TRUE);  // never a separate Edge window
                auto self = weak.lock();
                return self ? self->openPopup(weakPage, args) : S_OK;
            }).Get(), &token));
        need(web->add_WindowCloseRequested(Callback<ICoreWebView2WindowCloseRequestedEventHandler>(
            [weak, weakPage](ICoreWebView2*, IUnknown*) -> HRESULT {
                auto self = weak.lock();
                auto page = weakPage.lock();
                if (self && page) { page->closing = true; self->requestSweep(); }
                return S_OK;
            }).Get(), &token));
        need(web->add_PermissionRequested(Callback<ICoreWebView2PermissionRequestedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs* args) -> HRESULT {
                return args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
            }).Get(), &token));
        need(web->add_ContainsFullScreenElementChanged(
            Callback<ICoreWebView2ContainsFullScreenElementChangedEventHandler>(
                [weakPage](ICoreWebView2* sender, IUnknown*) -> HRESULT {
                    BOOL fullscreen = FALSE;
                    sender->get_ContainsFullScreenElement(&fullscreen);
                    if (auto page = weakPage.lock()) page->fullscreen = fullscreen;
                    return S_OK;
                }).Get(), &token));
        need(web->add_ProcessFailed(Callback<ICoreWebView2ProcessFailedEventHandler>(
            [weak, weakPage](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
                auto self = weak.lock();
                auto page = weakPage.lock();
                COREWEBVIEW2_PROCESS_FAILED_KIND kind{};
                args->get_ProcessFailedKind(&kind);
                if (!self || !page) return S_OK;
                if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED) {
                    self->browserExited();
                } else if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED) {
                    page->starting = false;
                    page->error = "load error: the page stopped working";
                }
                return S_OK;
            }).Get(), &token));

        ComPtr<ICoreWebView2_18> web18;  // in every runtime since kMinRuntime
        need(page->web.As(&web18));
        if (FAILED(hr)) return hr;
        need(web18->add_DownloadStarting(Callback<ICoreWebView2DownloadStartingEventHandler>(
            [weak, weakPage](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* args) -> HRESULT {
                auto self = weak.lock();
                auto page = weakPage.lock();
                ComPtr<ICoreWebView2DownloadOperation> operation;
                if (self && page && SUCCEEDED(args->get_DownloadOperation(&operation)))
                    self->trackDownload(page, operation.Get());
                return S_OK;
            }).Get(), &token));
        need(web18->add_ContextMenuRequested(Callback<ICoreWebView2ContextMenuRequestedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2ContextMenuRequestedEventArgs* args) -> HRESULT {
                ComPtr<ICoreWebView2ContextMenuItemCollection> items;
                UINT32 count = 0;
                if (FAILED(args->get_MenuItems(&items)) || FAILED(items->get_Count(&count)))
                    return args->put_Handled(TRUE);  // no menu rather than the full one
                bool separator = true;  // also drops leading and doubled separators
                for (UINT32 i = 0; i < count;) {
                    ComPtr<ICoreWebView2ContextMenuItem> item;
                    TaskString name;
                    COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND kind{};
                    if (FAILED(items->GetValueAtIndex(i, &item))) return args->put_Handled(TRUE);
                    item->get_Name(&name.value);
                    item->get_Kind(&kind);
                    const bool isSeparator = kind == COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_SEPARATOR;
                    if (isSeparator ? separator : !contextItemAllowed(name.utf8())) {
                        if (FAILED(items->RemoveValueAtIndex(i))) return args->put_Handled(TRUE);
                        --count;
                        continue;
                    }
                    separator = isSeparator;
                    ++i;
                }
                if (count && separator) items->RemoveValueAtIndex(--count);
                return count ? S_OK : args->put_Handled(TRUE);
            }).Get(), &token));
        need(web18->add_ServerCertificateErrorDetected(
            Callback<ICoreWebView2ServerCertificateErrorDetectedEventHandler>(
                [](ICoreWebView2*, ICoreWebView2ServerCertificateErrorDetectedEventArgs* args) -> HRESULT {
                    return args->put_Action(COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_CANCEL);
                }).Get(), &token));
        need(web18->add_LaunchingExternalUriScheme(
            Callback<ICoreWebView2LaunchingExternalUriSchemeEventHandler>(
                [](ICoreWebView2*, ICoreWebView2LaunchingExternalUriSchemeEventArgs* args) -> HRESULT {
                    return args->put_Cancel(TRUE);
                }).Get(), &token));
        ComPtr<ICoreWebView2_27> web27;  // older runtimes ask the user before any capture
        if (SUCCEEDED(page->web.As(&web27)))
            need(web27->add_ScreenCaptureStarting(Callback<ICoreWebView2ScreenCaptureStartingEventHandler>(
                [](ICoreWebView2*, ICoreWebView2ScreenCaptureStartingEventArgs* args) -> HRESULT {
                    return args->put_Cancel(TRUE);
                }).Get(), &token));

        need(controller->add_GotFocus(Callback<ICoreWebView2FocusChangedEventHandler>(
            [weak, weakPage](ICoreWebView2Controller*, IUnknown*) -> HRESULT {
                if (auto page = weakPage.lock()) page->focused = true;
                if (auto self = weak.lock(); self && self->events.focused) self->events.focused();
                return S_OK;
            }).Get(), &token));
        need(controller->add_LostFocus(Callback<ICoreWebView2FocusChangedEventHandler>(
            [weakPage](ICoreWebView2Controller*, IUnknown*) -> HRESULT {
                if (auto page = weakPage.lock()) page->focused = false;
                return S_OK;
            }).Get(), &token));
        need(controller->add_MoveFocusRequested(Callback<ICoreWebView2MoveFocusRequestedEventHandler>(
            [weak](ICoreWebView2Controller*, ICoreWebView2MoveFocusRequestedEventArgs* args) -> HRESULT {
                if (auto self = weak.lock()) SetFocus(self->parent);  // tabbed past the last field
                return args->put_Handled(TRUE);
            }).Get(), &token));
        need(controller->add_AcceleratorKeyPressed(Callback<ICoreWebView2AcceleratorKeyPressedEventHandler>(
            [weak, weakPage](ICoreWebView2Controller*, ICoreWebView2AcceleratorKeyPressedEventArgs* args) -> HRESULT {
                auto self = weak.lock();
                auto page = weakPage.lock();
                COREWEBVIEW2_KEY_EVENT_KIND kind{};
                COREWEBVIEW2_PHYSICAL_KEY_STATUS physical{};
                UINT key = 0;
                args->get_KeyEventKind(&kind);
                args->get_PhysicalKeyStatus(&physical);
                args->get_VirtualKey(&key);
                const bool down = kind == COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN ||
                                  kind == COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN;
                if (!self || !page || !down || physical.WasKeyDown) return S_OK;
                const bool ctrl = GetKeyState(VK_CONTROL) < 0, alt = GetKeyState(VK_MENU) < 0;
                const bool shift = GetKeyState(VK_SHIFT) < 0;
                if (key == VK_F4 && alt) {
                    PostMessageW(GetAncestor(self->host, GA_ROOT), WM_CLOSE, 0, 0);
                    return args->put_Handled(TRUE);
                }
                if (!self->events.key) return S_OK;
                // The page also gets Esc, as it did with CEF; in full screen it only leaves that.
                if (key == VK_ESCAPE && !page->fullscreen) self->events.key(Key::Escape, 0);
                if (key >= '1' && key <= '9' && ctrl && !alt && !shift) {
                    self->events.key(Key::Digit, static_cast<int>(key - '0'));
                    return args->put_Handled(TRUE);
                }
                return S_OK;
            }).Get(), &token));
        return hr;
    }

    // window.open() and target=_blank: a real second page, so that window.opener and
    // postMessage work and OAuth popups can finish. It covers its opener until it closes
    // itself or the user goes back.
    HRESULT openPopup(std::weak_ptr<Page> opener, ICoreWebView2NewWindowRequestedEventArgs* args) {
        TaskString uri;
        BOOL byUser = FALSE;
        args->get_Uri(&uri.value);
        args->get_IsUserInitiated(&byUser);
        const std::string url = uri.utf8();
        if (!byUser || pages.size() > kMaxPopups || (!url.empty() && url != "about:blank" && !webUrl(url)))
            return S_OK;
        ComPtr<ICoreWebView2Deferral> deferral;
        const HRESULT hr = args->GetDeferral(&deferral);
        if (FAILED(hr)) return hr;
        ComPtr<ICoreWebView2NewWindowRequestedEventArgs> request = args;
        createPage([this, opener, request, deferral](std::shared_ptr<Page> page, HRESULT) {
            const bool stillOpen = std::find(pages.begin(), pages.end(), opener.lock()) != pages.end();
            if (page && stillOpen && SUCCEEDED(request->put_NewWindow(page->web.Get()))) {
                page->starting = true;
                const bool focused = top()->focused;
                pages.push_back(std::move(page));
                showTop();
                if (focused) focusTop();
            } else if (page) {
                page->controller->Close();
            }
            deferral->Complete();
        });
        return S_OK;
    }

    void trackDownload(const std::shared_ptr<Page>& page, ICoreWebView2DownloadOperation* operation) {
        page->download = true;
        page->error.clear();  // its navigation may already have ended, as an aborted one
        ++page->downloads;
        const std::weak_ptr<Impl> weak = weak_from_this();
        const std::weak_ptr<Page> weakPage = page;
        // The handler keeps the operation alive until it ends, then lets go of it.
        auto held = std::make_shared<ComPtr<ICoreWebView2DownloadOperation>>(operation);
        EventRegistrationToken token{};
        operation->add_StateChanged(Callback<ICoreWebView2StateChangedEventHandler>(
            [weak, weakPage, held](ICoreWebView2DownloadOperation* sender, IUnknown*) -> HRESULT {
                COREWEBVIEW2_DOWNLOAD_STATE state{};
                sender->get_State(&state);
                if (state == COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS || !*held) return S_OK;
                TaskString path;
                sender->get_ResultFilePath(&path.value);
                held->Reset();
                auto self = weak.lock();
                if (!self) return S_OK;
                // A popup opened only for this file has nothing else to show.
                if (auto page = weakPage.lock(); page && --page->downloads == 0 && !page->active) {
                    page->closing = true;
                    self->requestSweep();
                }
                if (self->events.downloaded)
                    self->events.downloaded(path.utf8(), state == COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED);
                return S_OK;
            }).Get(), &token);
    }

    void browserExited() {
        // Every WebView of the process is gone. reload() starts over from the last address.
        Environment::get().env.Reset();
        if (!pages.empty() && webUrl(pages.front()->url)) wanted = pages.front()->url;
        ++generation;
        creating = false;
        pages.clear();
        error = "load error: the browser stopped working";
        ready(nullptr);
        finishClear();
    }

    void ready(ICoreWebView2* web) {
        for (auto& callback : std::exchange(whenReady, {})) callback(web);
    }

    // --- operations ----------------------------------------------------------------------
    void load(const std::string& url) {
        error.clear();
        wanted = url;
        if (pages.empty()) { start(); return; }
        closePages(1);
        Page& page = *pages.front();
        page.error.clear();
        page.starting = true;
        if (FAILED(page.web->Navigate(wide(url).c_str()))) {
            page.starting = false;
            page.error = "load error: this is not a valid web address";
        }
    }

    void start() {
        if (creating || !pages.empty()) return;
        if (!host) createHost();
        if (!host) { error = "The in-app browser could not start (no window)"; return; }
        creating = true;
        createPage([this](std::shared_ptr<Page> page, HRESULT hr) {
            creating = false;
            if (!page) {
                error = "The in-app browser could not start (" + hex(hr) + ")";
                ready(nullptr);
                return;
            }
            pages.push_back(page);
            showTop();
            if (!wanted.empty()) load(std::string(wanted));
            ready(page->web.Get());
        });
    }

    // Run `callback` with the first page, starting one if needed; null when there is none.
    void withPage(std::function<void(ICoreWebView2*)> callback) {
        if (pages.empty()) start();
        if (creating) whenReady.push_back(std::move(callback));
        else callback(pages.empty() ? nullptr : pages.front()->web.Get());
    }

    void finishClear() {
        if (host) KillTimer(host, kClearTimer);
        if (!cleared) return;
        auto done = std::exchange(cleared, nullptr);
        ++generation;  // a page still being created would come back with the old address
        creating = false;
        closePages(0);  // also ends the pages' session storage and history
        wanted.clear();
        done();
    }
};

Browser::Browser(void* parent, const std::string& profile, Events events) : impl_(std::make_shared<Impl>()) {
    impl_->parent = static_cast<HWND>(parent);
    impl_->profile = profile;
    impl_->events = std::move(events);
}

Browser::~Browser() {
    impl_->events = {};
    impl_->cleared = nullptr;
    ++impl_->generation;
    impl_->closePages(0);
    if (impl_->host) {
        SetWindowLongPtrW(impl_->host, GWLP_USERDATA, 0);
        DestroyWindow(impl_->host);
    }
}

const std::string& Browser::profile() const { return impl_->profile; }

void Browser::navigate(const std::string& address) {
    std::string url = address;
    while (!url.empty() && static_cast<unsigned char>(url.front()) <= ' ') url.erase(0, 1);
    while (!url.empty() && static_cast<unsigned char>(url.back()) <= ' ') url.pop_back();
    if (url.empty()) { impl_->start(); return; }
    if (url.find("://") == std::string::npos) url = "https://" + url;
    if (!webUrl(url)) {
        std::string& error = impl_->pages.empty() ? impl_->error : impl_->pages.back()->error;
        error = "only http and https addresses can be opened";
        return;
    }
    impl_->load(url);
}

void Browser::reload() {
    Page* page = impl_->top();
    if (!page) {
        if (!impl_->wanted.empty()) impl_->load(std::string(impl_->wanted));
        return;
    }
    const bool failed = !page->error.empty();
    page->error.clear();
    if (failed && webUrl(page->requested)) page->web->Navigate(wide(page->requested).c_str());
    else page->web->Reload();
}

void Browser::back() {
    Page* page = impl_->top();
    if (!page) return;
    page->error.clear();
    if (page->canBack) {
        page->web->GoBack();
    } else if (impl_->pages.size() > 1) {
        impl_->closePages(impl_->pages.size() - 1);
    }
}

void Browser::forward() {
    if (Page* page = impl_->top()) { page->error.clear(); page->web->GoForward(); }
}

bool Browser::canBack() const {
    const Page* page = impl_->top();
    return page && (page->canBack || impl_->pages.size() > 1);
}
bool Browser::canForward() const { const Page* page = impl_->top(); return page && page->canForward; }

const std::string& Browser::url() const {
    const Page* page = impl_->top();
    return page && page->active ? page->url : impl_->wanted;
}
const std::string& Browser::error() const {
    const Page* page = impl_->top();
    return page ? page->error : impl_->error;
}
bool Browser::active() const { const Page* page = impl_->top(); return page && page->active; }
bool Browser::starting() const {
    const Page* page = impl_->top();
    return page ? page->starting && !page->active : impl_->creating;
}
bool Browser::focused() const { const Page* page = impl_->top(); return page && page->focused; }

void Browser::place(const Rect& area, const std::vector<Rect>& holes, bool enabled) {
    Impl& b = *impl_;
    if (!b.host) return;
    const int w = area.right - area.left, h = area.bottom - area.top;
    HRGN region = nullptr;
    bool empty = w <= 0 || h <= 0;
    if (!empty && !holes.empty()) {
        region = CreateRectRgn(0, 0, w, h);
        for (const Rect& hole : holes) {
            HRGN cut = CreateRectRgn(hole.left - area.left, hole.top - area.top,
                                     hole.right - area.left, hole.bottom - area.top);
            empty = CombineRgn(region, region, cut, RGN_DIFF) == NULLREGION;
            DeleteObject(cut);
        }
    }
    if (empty) {
        if (region) DeleteObject(region);
        hide();
        return;
    }
    const auto same = [](const Rect& a, const Rect& c) {
        return a.left == c.left && a.top == c.top && a.right == c.right && a.bottom == c.bottom;
    };
    const bool moved = !same(area, b.area);
    const bool recut = !std::equal(holes.begin(), holes.end(), b.holes.begin(), b.holes.end(), same);
    if (recut || (moved && !holes.empty())) SetWindowRgn(b.host, region, TRUE);  // takes ownership
    else if (region) DeleteObject(region);
    b.area = area;
    b.holes = holes;
    if (!enabled) releaseFocus();
    EnableWindow(b.host, enabled);
    if (moved) SetWindowPos(b.host, nullptr, area.left, area.top, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    if (moved || !b.shown) {
        if (!b.shown) ShowWindow(b.host, SW_SHOWNA);
        b.shown = true;
        b.showTop();
    }
    // The page places its own popups (select lists, date pickers) in screen coordinates.
    POINT pos{0, 0};
    ClientToScreen(b.host, &pos);
    if (pos.x != b.screenPos.x || pos.y != b.screenPos.y) {
        b.screenPos = pos;
        for (const auto& page : b.pages) page->controller->NotifyParentWindowPositionChanged();
    }
}

void Browser::hide() {
    Impl& b = *impl_;
    if (!b.shown) return;
    releaseFocus();
    b.shown = false;
    ShowWindow(b.host, SW_HIDE);
    b.showTop();
}

void Browser::releaseFocus() {
    // Ask Windows: a page that focuses itself does not always report it. Its windows belong to
    // the browser process, but share this thread's focus because they are children of `host`.
    const HWND focus = GetFocus();
    if (focused() || (focus && IsChild(impl_->host, focus))) SetFocus(impl_->parent);
}

void Browser::exportCookies(std::function<void(bool, std::vector<cef::SessionCookie>)> done) {
    impl_->withPage([done](ICoreWebView2* web) {
        ComPtr<ICoreWebView2_2> web2;
        ComPtr<ICoreWebView2CookieManager> manager;
        HRESULT hr = web ? web->QueryInterface(IID_PPV_ARGS(&web2)) : E_FAIL;
        if (SUCCEEDED(hr)) hr = web2->get_CookieManager(&manager);
        if (SUCCEEDED(hr))
            hr = manager->GetCookies(L"", Callback<ICoreWebView2GetCookiesCompletedHandler>(
                [done](HRESULT result, ICoreWebView2CookieList* list) -> HRESULT {
                    std::vector<cef::SessionCookie> cookies;
                    UINT count = 0;
                    if (SUCCEEDED(result)) result = list->get_Count(&count);
                    for (UINT i = 0; SUCCEEDED(result) && i < count; ++i) {
                        ComPtr<ICoreWebView2Cookie> cookie;
                        if (FAILED(list->GetValueAtIndex(i, &cookie))) continue;
                        TaskString name, value, domain, path;
                        BOOL secure = FALSE, httpOnly = FALSE, session = TRUE;
                        COREWEBVIEW2_COOKIE_SAME_SITE_KIND sameSite{};
                        cookie->get_Name(&name.value);
                        cookie->get_Value(&value.value);
                        cookie->get_Domain(&domain.value);
                        cookie->get_Path(&path.value);
                        cookie->get_IsSecure(&secure);
                        cookie->get_IsHttpOnly(&httpOnly);
                        cookie->get_IsSession(&session);
                        cookie->get_SameSite(&sameSite);
                        cef::SessionCookie out;
                        out.name = name.utf8();
                        out.value = value.utf8();
                        out.domain = domain.utf8();
                        out.path = path.utf8();
                        out.secure = secure;
                        out.httpOnly = httpOnly;
                        if (!session) cookie->get_Expires(&out.expires);
                        if (sameSite == COREWEBVIEW2_COOKIE_SAME_SITE_KIND_STRICT) out.sameSite = "strict";
                        else if (sameSite == COREWEBVIEW2_COOKIE_SAME_SITE_KIND_LAX) out.sameSite = "lax";
                        else out.sameSite = "none";
                        cookies.push_back(std::move(out));
                    }
                    done(SUCCEEDED(result), std::move(cookies));
                    return S_OK;
                }).Get());
        if (FAILED(hr)) done(false, {});
    });
}

void Browser::clear(std::function<void()> done) {
    impl_->finishClear();  // an earlier request still waiting
    impl_->cleared = done ? std::move(done) : [] {};
    const std::weak_ptr<Impl> weak = impl_;
    impl_->withPage([weak](ICoreWebView2* web) {
        auto self = weak.lock();
        if (!self) return;
        ComPtr<ICoreWebView2_13> web13;
        ComPtr<ICoreWebView2Profile> profile;
        ComPtr<ICoreWebView2Profile2> profile2;
        HRESULT hr = web ? web->QueryInterface(IID_PPV_ARGS(&web13)) : E_FAIL;
        if (SUCCEEDED(hr)) hr = web13->get_Profile(&profile);
        if (SUCCEEDED(hr)) hr = profile.As(&profile2);
        if (SUCCEEDED(hr))
            hr = profile2->ClearBrowsingData(
                COREWEBVIEW2_BROWSING_DATA_KINDS_ALL_SITE | COREWEBVIEW2_BROWSING_DATA_KINDS_DISK_CACHE,
                Callback<ICoreWebView2ClearBrowsingDataCompletedHandler>([weak](HRESULT) -> HRESULT {
                    if (auto self = weak.lock()) self->finishClear();
                    return S_OK;
                }).Get());
        if (FAILED(hr)) self->finishClear();
    });
    if (impl_->cleared) SetTimer(impl_->host, kClearTimer, kClearTimeoutMs, nullptr);
}

}  // namespace ui::webview2

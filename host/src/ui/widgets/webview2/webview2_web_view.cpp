// webview2/webview2_web_view.cpp — see webview2_web_view.h and docs/design/webview2.md.
#include "webview2_web_view.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>

#include "imgui.h"
#include "imgui_internal.h"  // window order and popups, to keep them above the page

#include "core/app_state.h"
#include "ui_theme.h"
#include "ui/widgets/cef/cef_rpc_bridge.h"
#include "webview2_browser.h"

namespace ui {
namespace {

using webview2::Browser;

// Each vendor signs in with its own cookie jar; the Web tab has another.
constexpr char kWebProfile[] = "web";

std::string vendorProfile(const std::string& site) {
    std::string name = "vendor-";
    for (const unsigned char c : site)
        name += std::isalnum(c) ? static_cast<char>(std::tolower(c)) : '-';
    return name.substr(0, 64);  // WebView2's limit
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// Same rule as CEF: only says whether this looks like a sign-in page. Being signed in is the
// user's statement ("I'm signed in"), never a guess.
const char* classify(const std::string& url) {
    const std::string u = lower(url);
    for (const char* part : {"/sign-in", "/signin", "/sign-up", "/signup", "/register", "/login",
                             "/account/login", "/user/login", "/auth/", "/ap/signin"})
        if (u.find(part) != std::string::npos) return "login_page";
    return "browsing";
}

bool domainMatches(const std::string& cookieDomain, const std::vector<std::string>& domains) {
    std::string domain = lower(cookieDomain);
    if (!domain.empty() && domain.front() == '.') domain.erase(0, 1);
    for (const std::string& allowed : domains) {
        if (domain.empty() || allowed.empty()) continue;
        if (domain == allowed) return true;
        if (domain.size() > allowed.size() &&
            domain.compare(domain.size() - allowed.size(), allowed.size(), allowed) == 0 &&
            domain[domain.size() - allowed.size() - 1] == '.')
            return true;
    }
    return false;
}

// Add `box` to `rects`, joining everything it touches into one.
void addRect(std::vector<ImRect>& rects, ImRect box) {
    for (size_t i = 0; i < rects.size();) {
        if (!rects[i].Overlaps(box)) { ++i; continue; }
        box.Add(rects[i]);
        rects[i] = rects.back();
        rects.pop_back();
        i = 0;  // the larger box may reach others
    }
    rects.push_back(box);
}

// Where `list` really paints over `page`, for overlays that have no window background.
void addPainted(std::vector<ImRect>& rects, const ImDrawList& list, const ImRect& page) {
    constexpr float kJoin = 3.0f;  // joins the glyphs of a word
    for (const ImDrawCmd& cmd : list.CmdBuffer) {
        ImRect clip(cmd.ClipRect.x, cmd.ClipRect.y, cmd.ClipRect.z, cmd.ClipRect.w);
        clip.ClipWith(page);
        if (cmd.UserCallback || clip.IsInverted()) continue;
        for (unsigned i = 0; i + 2 < cmd.ElemCount; i += 3) {
            ImRect box(FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX);
            ImU32 alpha = 0;
            for (unsigned k = 0; k < 3; ++k) {
                const ImDrawVert& v =
                    list.VtxBuffer[cmd.VtxOffset + list.IdxBuffer[cmd.IdxOffset + i + k]];
                box.Add(v.pos);
                alpha |= v.col & IM_COL32_A_MASK;
            }
            box.Expand(kJoin);
            if (!alpha || !box.Overlaps(clip)) continue;
            box.ClipWith(clip);
            addRect(rects, box);
        }
    }
}

}  // namespace

struct WebView2View::Impl {
    AppState* st = nullptr;
    std::unique_ptr<Browser> browser;
    std::string state = "unknown", error;
    std::string pendingUrl;        // vendor lookup in flight for this site
    unsigned request = 0;          // latest open(); answers to older ones are ignored
    std::function<void(bool)> exporting;
    bool focusTaken = false;       // the page took the keyboard since the last frame
    ImGuiWindow* window = nullptr;
    ImRect page;
    int drawnFrame = -1;

    static std::vector<Impl*>& all() { static std::vector<Impl*> v; return v; }

    void finishExport(bool ok) {
        if (auto done = std::exchange(exporting, nullptr)) done(ok);
    }

    void drop() {
        ++request;
        browser.reset();
        state = "unknown";
        error.clear();
        pendingUrl.clear();
        finishExport(false);
    }

    void use(const std::string& profile) {
        if (browser && browser->profile() == profile) return;
        browser.reset();
        finishExport(false);
        Browser::Events events;
        events.key = [](Browser::Key key, int digit) {
            ImGuiIO& io = ImGui::GetIO();
            if (key == Browser::Key::Escape) {
                io.AddKeyEvent(ImGuiKey_Escape, true);
                io.AddKeyEvent(ImGuiKey_Escape, false);
                return;
            }
            const auto number = static_cast<ImGuiKey>(ImGuiKey_0 + digit);
            // Alt+digit switches the workspace whatever is showing.
            for (const bool down : {true, false}) {
                io.AddKeyEvent(ImGuiMod_Alt, down);
                io.AddKeyEvent(ImGuiKey_LeftAlt, down);
                io.AddKeyEvent(number, down);
            }
        };
        events.focused = [this] { focusTaken = true; };
        events.downloaded = [this](const std::string& path, bool ok) {
            const std::string name = path.substr(path.find_last_of("\\/") + 1);
            st->toast(ok ? ToastLevel::Success : ToastLevel::Warn,
                      ok ? "Downloaded " + name + " to " + path : "Download did not finish: " + name);
        };
        browser = std::make_unique<Browser>(ImGui::GetMainViewport()->PlatformHandleRaw, profile,
                                            std::move(events));
    }
};

WebView2View::WebView2View() : impl_(std::make_shared<Impl>()) { Impl::all().push_back(impl_.get()); }
WebView2View::~WebView2View() {
    auto& all = Impl::all();
    all.erase(std::remove(all.begin(), all.end(), impl_.get()), all.end());
}

bool WebView2View::available() const { return webview2::runtimeProblem().empty(); }
std::string WebView2View::unavailableReason() const { return webview2::runtimeProblem(); }

void WebView2View::open(AppState& st, const std::string& siteOrUrl, bool isUrl) {
    Impl& v = *impl_;
    v.st = &st;
    const unsigned request = ++v.request;
    v.state = "unknown";
    v.error.clear();
    if (!available()) { v.error = webview2::runtimeProblem(); return; }
    if (isUrl) {
        v.use(kWebProfile);
        v.browser->navigate(siteOrUrl);
        return;
    }
    v.browser.reset();  // the previous vendor's page must not stay up meanwhile
    v.finishExport(false);
    v.pendingUrl = siteOrUrl;
    cef::rpc_start_url(st, siteOrUrl,
        [weak = std::weak_ptr<Impl>(impl_), request, siteOrUrl](
            bool ok, const std::string& url, const std::string&, const std::vector<std::string>&,
            const std::string& err) {
            auto self = weak.lock();
            if (!self || self->request != request) return;
            self->pendingUrl.clear();
            if (!ok || url.empty()) {
                self->error = err.empty() ? "no sign-in URL for this vendor" : err;
                return;
            }
            self->use(vendorProfile(siteOrUrl));
            self->browser->navigate(url);
        });
}

void WebView2View::close(AppState&) { impl_->drop(); }

void WebView2View::update(AppState&) {
    Impl& v = *impl_;
    if (v.browser && v.browser->active()) v.state = classify(v.browser->url());
}

bool WebView2View::draw(AppState&, ImVec2 avail) {
    Impl& v = *impl_;
    const bool alive = active() || starting();
    if (avail.x < 16.0f || avail.y < 16.0f) return alive;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + avail.x, p0.y + avail.y);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, p1, Palette::toU32(palette.panelBg), 6.0f * ui::uiScale);
    const bool failed = !lastError().empty();
    if (!active() || failed) {
        const std::string text = failed ? lastError() : starting() ? "Loading page…" : "No page open";
        const ImVec2 size = ImGui::CalcTextSize(text.c_str());
        dl->AddText(ImVec2(p0.x + (avail.x - size.x) * 0.5f, p0.y + (avail.y - size.y) * 0.5f),
                    Palette::toU32(failed ? palette.statusErr : palette.textDisabled), text.c_str());
    } else {
        v.window = ImGui::GetCurrentWindow()->RootWindow;
        v.page = ImRect(p0, p1);
        v.page.ClipWith(ImGui::GetCurrentWindow()->ClipRect);
        v.drawnFrame = ImGui::GetFrameCount();
    }
    ImGui::Dummy(avail);
    return alive;
}

void WebView2View::finishFrame() {
    const ImGuiContext& g = *ImGui::GetCurrentContext();
    for (Impl* v : Impl::all()) {
        if (!v->browser) continue;
        if (v->drawnFrame != ImGui::GetFrameCount()) { v->browser->hide(); continue; }
        const bool modal = ImGui::GetTopMostAndVisiblePopupModal() != nullptr;
        if (std::exchange(v->focusTaken, false) && !modal) ImGui::ClosePopupsExceptModals();
        // Windows gives the keyboard to the page on a click into it, but not back on a click
        // beside it: the top-level window is already active.
        if (g.IO.MouseClicked[0] || g.IO.MouseClicked[1] || g.IO.MouseClicked[2]) v->browser->releaseFocus();

        std::vector<ImRect> covered;
        bool above = false;  // g.Windows runs from back to front
        for (const ImGuiWindow* window : g.Windows) {
            if (window == v->window) { above = true; continue; }
            if (!above || !window->Active || window->Hidden || window->RootWindow == v->window) continue;
            if (window->IsFallbackWindow && !window->WriteAccessed) continue;  // ImGui's own, not shown
            ImRect box = window->Rect();
            box.ClipWith(v->page);
            if (box.IsInverted()) continue;
            if (window->Flags & ImGuiWindowFlags_NoBackground) addPainted(covered, *window->DrawList, v->page);
            else if (window->RootWindow == window) addRect(covered, box);
        }
        addPainted(covered, *ImGui::GetForegroundDrawList(), v->page);

        const auto pixels = [](const ImRect& r) {
            return webview2::Rect{static_cast<int>(std::floor(r.Min.x)), static_cast<int>(std::floor(r.Min.y)),
                                  static_cast<int>(std::ceil(r.Max.x)), static_cast<int>(std::ceil(r.Max.y))};
        };
        std::vector<webview2::Rect> holes;
        for (const ImRect& r : covered) holes.push_back(pixels(r));
        v->browser->place(pixels(v->page), holes, !modal);
    }
}

void WebView2View::shutdown() {
    for (Impl* v : Impl::all()) v->drop();
}

const std::string& WebView2View::url() const {
    static const std::string none;
    return impl_->browser ? impl_->browser->url() : none;
}
const std::string& WebView2View::loginState() const { return impl_->state; }
bool WebView2View::active() const { return impl_->browser && impl_->browser->active(); }
bool WebView2View::starting() const {
    return !impl_->pendingUrl.empty() || (impl_->browser && impl_->browser->starting());
}
const std::string& WebView2View::lastError() const {
    return impl_->browser && impl_->error.empty() ? impl_->browser->error() : impl_->error;
}

// Stays in the current profile: typing an address during a vendor sign-in is part of it.
void WebView2View::navigate(AppState& st, const std::string& url) {
    if (!impl_->browser) { open(st, url, /*isUrl=*/true); return; }
    impl_->error.clear();
    impl_->browser->navigate(url);
}
void WebView2View::reload(AppState&) { if (impl_->browser) impl_->browser->reload(); }
void WebView2View::goBack(AppState&) { if (impl_->browser) impl_->browser->back(); }
void WebView2View::goForward(AppState&) { if (impl_->browser) impl_->browser->forward(); }
bool WebView2View::canGoBack() const { return impl_->browser && impl_->browser->canBack(); }
bool WebView2View::canGoForward() const { return impl_->browser && impl_->browser->canForward(); }

void WebView2View::exportSession(AppState& st, const std::string& site, std::function<void(bool)> done) {
    Impl& v = *impl_;
    v.finishExport(false);
    if (site.empty() || !v.browser || v.browser->profile() != vendorProfile(site)) {
        if (done) done(false);
        return;
    }
    v.exporting = done ? std::move(done) : [](bool) {};
    v.browser->exportCookies([weak = std::weak_ptr<Impl>(impl_), &st, site](
                                 bool ok, std::vector<cef::SessionCookie> cookies) {
        auto self = weak.lock();
        if (!self || !self->exporting) return;
        if (!ok || cookies.empty()) { self->finishExport(false); return; }
        cef::rpc_session_import(st, site, std::move(cookies), [weak](bool imported, const std::string&) {
            if (auto self = weak.lock()) self->finishExport(imported);
        });
    });
}

void WebView2View::clearSession(AppState&, std::function<void()> done) {
    if (impl_->browser) impl_->browser->clear(std::move(done));
    else if (done) done();
}

void WebView2View::restoreVendorSessions(
    AppState& st, const std::vector<std::pair<std::string, std::vector<std::string>>>& sites) {
    // One hidden browser at a time, and only for vendors signed in to on this PC.
    struct Queue {
        std::vector<std::pair<std::string, std::vector<std::string>>> sites;
        std::unique_ptr<Browser> browser;
        static void next(AppState& st, std::shared_ptr<Queue> queue) {
            queue->browser.reset();
            while (!queue->sites.empty() && !webview2::profileExists(vendorProfile(queue->sites.back().first)))
                queue->sites.pop_back();
            if (queue->sites.empty()) return;
            const auto [site, domains] = std::move(queue->sites.back());
            queue->sites.pop_back();
            queue->browser = std::make_unique<Browser>(ImGui::GetMainViewport()->PlatformHandleRaw,
                                                       vendorProfile(site), Browser::Events{});
            queue->browser->exportCookies([&st, queue, site = site, domains = domains](
                                              bool, std::vector<cef::SessionCookie> cookies) {
                cookies.erase(std::remove_if(cookies.begin(), cookies.end(),
                                             [&](const auto& c) { return !domainMatches(c.domain, domains); }),
                              cookies.end());
                const auto proceed = [&st, queue](bool, const std::string&) { next(st, queue); };
                // Continue from the RPC drain: this callback belongs to the browser being replaced.
                if (cookies.empty()) st.rpc.call("ping", {}, [proceed](const core::RpcResult&) { proceed(true, ""); });
                else cef::rpc_session_import(st, site, std::move(cookies), proceed);
            });
        }
    };
    if (sites.empty() || !webview2::runtimeProblem().empty()) return;
    auto queue = std::make_shared<Queue>();
    queue->sites = sites;
    Queue::next(st, queue);
}

}  // namespace ui

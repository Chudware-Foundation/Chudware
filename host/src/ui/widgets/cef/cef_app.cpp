// cef/cef_app.cpp — CEF process lifecycle + browser-process CefApp.
// Compiled only with CHUDWARE_ENABLE_CEF (design: docs/design/cef_webview.md).
#include "cef_app.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <mutex>

#include "include/cef_app.h"
#include "include/cef_command_line.h"
#include "include/cef_frame.h"
#include "include/cef_v8.h"
#include "include/wrapper/cef_helpers.h"

#include "cef_platform.h"
#include "cef_spool_reaper.h"
#include "cef_stealth.h"

namespace ui::cef {
namespace {

bool g_initialized = false;
bool g_headless_daemon = false;
bool g_sandboxed = false;
// Once CefInitialize has been attempted (success or fail), never call it again
// in this process. A second CefInitialize after FAILED is a hard crash under
// CEF 149 (SetSamplingProfiler SIGTRAP — vendor wizard coredumps 2026-07-10)
// when the first attempt lost the ProcessSingleton race to the headless daemon.
bool g_init_attempted = false;
int    g_argc = 0;       // cached by execute_subprocess for a later argless initialize()
char** g_argv = nullptr;

// External message-pump deadline (ms since steady epoch; -1 = nothing pending).
// CEF calls OnScheduleMessagePumpWork from any thread; the GL/UI loop drains it
// via pump_if_due(). Atomic so the two threads don't need a lock.
std::atomic<long long> g_pump_due{-1};
// Installed by the GUI backend. The subprocess helper shares this file but must
// not link ImGui/GLFW or the GUI animation implementation.
std::atomic<void (*)()> g_wake_loop{nullptr};
void (*g_start_gate)() = nullptr;   // set before any thread can call initialize()

// Live OSR browser count, maintained across asynchronous create/close callbacks.
std::atomic<int> g_live_browsers{0};

// Browsers whose CreateBrowser has been issued but whose OnAfterCreated has not
// yet fired. CreateBrowser is async and needs several message-loop pumps to reach
// OnAfterCreated; the deadline model can under-pump that window and wedge creation
// (no OnAfterCreated → g_live_browsers never rises → permanent "Loading"). While
// > 0 we pump every frame, independent of the next scheduled deadline.
std::atomic<int> g_creating{0};

// While a page is on screen the GUI thread pumps at least every kMaxPumpDelayMs,
// as cefclient's MainMessageLoopExternalPump does: CEF does not schedule all of
// its work through OnScheduleMessagePumpWork, so pumping only on its deadlines
// can leave a shown page blank and the process unable to exit. The pump rides on
// frames the loop renders anyway (it never waits more than 50 ms), so this adds
// no frames. GUI thread only.
long long g_view_drawn = -1;                       // when a CefWebView last drew
long long g_last_pump  = -1;
constexpr long long kMaxPumpDelayMs = 1000 / 30;   // cefclient's kMaxTimerDelay
constexpr long long kViewVisibleMs  = 250;         // a view counts as shown this long

// Chromium starts its graphics process again whenever it ends. Several starts within a few
// seconds mean that something, such as security software, ends or blocks it every time.
std::mutex g_graphics_mtx;
long long g_graphics_since = -1;   // first start of the current series
int g_graphics_starts = 0;
constexpr int kBlockedStarts = 4;
constexpr long long kBlockedWindowMs = 10000;

long long now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void schedule_pump(long long delay_ms) {
    const long long due = now_ms() + (delay_ms < 0 ? 0 : delay_ms);
    long long cur = g_pump_due.load(std::memory_order_relaxed);
    while (cur < 0 || due < cur) {            // keep the earliest deadline
        if (g_pump_due.compare_exchange_weak(cur, due, std::memory_order_relaxed)) break;
    }
}

// Browser-process CefApp: registers windowless rendering and forces the cookie
// crypto that makes CEF's saved sessions readable by the Playwright scraper.
class AiCadApp : public CefApp,
                public CefBrowserProcessHandler,
                public CefRenderProcessHandler {
public:
    CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }
    CefRefPtr<CefRenderProcessHandler>  GetRenderProcessHandler() override  { return this; }

    // ANTI-DETECTION: inject the document-start fingerprint hardening (window.chrome,
    // plugins, languages, webdriver, deviceMemory cap, WebGL vendor/renderer spoof)
    // at V8-context creation — BEFORE any page script runs, in EVERY frame, with no
    // CDP (so no Runtime.enable automation tell). This is the render-process path;
    // it runs in the subprocess helper. Mirrors stealth.INIT_SCRIPT.
    void OnContextCreated(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                          CefRefPtr<CefV8Context>) override {
        if (!frame) return;
        frame->ExecuteJavaScript(stealth_init_script(), frame->GetURL(), 0);
        // reCAPTCHA login fix (NOT anti-detection) — MAIN FRAME ONLY, so it never runs
        // in the reCAPTCHA challenge iframe. Attaches a fresh token to a reCAPTCHA-
        // protected login form whose token field is empty at submit; no-op otherwise.
        if (frame->IsMain()) {
            frame->ExecuteJavaScript(recaptcha_login_helper_script(), frame->GetURL(), 0);
            // Opt-in captcha-flow trace (CHUDWARE_CEF_NETLOG=1): logs the real reCAPTCHA
            // verdict of a live panel login to the trace file. Off by default.
            if (const char* nl = std::getenv("CHUDWARE_CEF_NETLOG"); nl && nl[0] && nl[0] != '0')
                frame->ExecuteJavaScript(recaptcha_trace_script(), frame->GetURL(), 0);
        }
    }

    void OnBeforeCommandLineProcessing(const CefString& /*process_type*/,
                                       CefRefPtr<CefCommandLine> cmd) override {
        // COOKIE INTEROP (docs/design/cef_webview.md): the scraper (Playwright) and this
        // browser must agree on cookie encryption or sessions won't cross. Pin
        // the Chromium OSCrypt backend to the fixed-key store on both.
        //   → services/browser/stealth.launch_args must add the same flag.
        // CEF uses the Chrome runtime, whose main delegate REQUIRES --lang on
        // subprocesses (Check failed: HasSwitch(kLang)). Set it for every process.
        if (!cmd->HasSwitch("lang"))
            cmd->AppendSwitchWithValue("lang", "en-US");
#if defined(__linux__)
        // The windowless daemon must not depend on the GUI session's Wayland/X11
        // socket. Leave the GUI's Ozone and clipboard behavior untouched.
        if (g_headless_daemon) cmd->AppendSwitchWithValue("ozone-platform", "headless");
#endif
        cmd->AppendSwitchWithValue("password-store", "basic");
        cmd->AppendSwitch("use-mock-keychain");
        // OSR renders off-screen, so keep the GPU off the native-window/Vulkan
        // path (silences the Wayland+Vulkan incompatibility warning and avoids a
        // GPU-process surface CEF can't present in windowless mode).
        cmd->AppendSwitch("disable-gpu-compositing");
        cmd->AppendSwitch("disable-vulkan");
        // Chromium ends the whole program, here Chudware with the user's open documents, when
        // its graphics process fails to start several times in a row, for example because
        // security software blocks it. Pages do not need that process: they paint without it.
        // The daemon holds no documents and is better off ending.
        if (!g_headless_daemon) cmd->AppendSwitch("disable-gpu-process-crash-limit");
        // CRASH FIX (coredump-confirmed, SIGTRAP in gl::init::CreateGLContext):
        // --disable-gpu-compositing does NOT stop the GPU service from trying a
        // REAL context for shared-image/canvas work (SharedImageStub::Initialize
        // still calls GpuChannelManager::GetSharedContextState on demand). On
        // this NVIDIA+Wayland box that real EGL context creation fails (ANGLE
        // "eglMakeCurrent failed with 0x00003000") and the failure isn't
        // recovered — the GPU thread hits a fatal CHECK and the whole process
        // dies with SIGTRAP the moment a real page (not a trivial test page)
        // triggers EstablishGpuChannel. Force the software (SwiftShader) GL
        // backend up front so CreateGLContext never probes the real NVIDIA
        // driver at all.
        //
        // BUT SwiftShader is the #1 residual bot-scan tell: a reCAPTCHA-grade scorer
        // fingerprints the canvas/WebGL *pixels*, and a software-GL signature reads as
        // a datacenter/headless browser — so invisible-reCAPTCHA login pages can reject
        // the submission even though the widget renders. The crash that forces
        // SwiftShader is specific to NVIDIA+Wayland EGL; an Intel/Mesa (or other
        // non-crashing) box can drive its REAL GL context for canvas/WebGL and present
        // an honest, consistent GPU fingerprint. Opt in with CHUDWARE_CEF_GPU=1 to use the
        // real GL backend (disable-gpu-compositing above keeps OSR presentation software,
        // so paint is unaffected). Default stays SwiftShader — safe on the NVIDIA box this
        // workaround targets. Validate in the HEADED GUI (a display-less daemon has no EGL
        // surface and hangs at CefInitialize under real GL).
        const char* real_gpu = std::getenv("CHUDWARE_CEF_GPU");
        if (!(real_gpu && real_gpu[0] && real_gpu[0] != '0')) {
            cmd->AppendSwitchWithValue("use-gl", "angle");
            cmd->AppendSwitchWithValue("use-angle", "swiftshader");
        }
        // ANTI-DETECTION (mirror services/browser/stealth.launch_args): vendor
        // login pages run bot-walls (Cloudflare/Turnstile) that reject anything
        // that looks automated. These flags remove the cheap automation tells:
        //   AutomationControlled → flips navigator.webdriver to false (the #1 tell)
        //   no-first-run / no-default-browser-check / disable-infobars → no
        //     "Chrome is being controlled by automated software" banner or
        //     first-run state that fingerprinters key on.
        // The document-start JS patches (window.chrome, plugins, languages,
        // webdriver, deviceMemory, WebGL spoof) are injected in the RENDER process at
        // OnContextCreated (this file, below) from the ONE source of truth
        // stealth_init_script()/kInitScript (cef_stealth.cpp) — it fires for every
        // frame incl. cross-origin reCAPTCHA iframes, which a browser-process CDP
        // addScript cannot reach. Do NOT re-add a per-browser CDP inject in
        // cef_web_view.cpp; only the Sec-CH-UA override there genuinely needs CDP.
        // NOTE: the software (SwiftShader) WebGL vendor is a residual tell removable
        // only via CHUDWARE_CEF_GPU=1 (see use-angle above) on non-NVIDIA boxes; strict
        // walls may still trip on the software canvas pixels.
        // CLIPBOARD: DO NOT pin --ozone-platform=x11. It was tried as an OS
        // clipboard bridge (the default headless Ozone clipboard is an in-memory
        // stub) and CRASHED: pasting corrupted the heap ("malloc(): corrupted
        // top size", coredump PID 56925) — the X11 Ozone clipboard path is not
        // safe in this windowless setup. External paste is
        // bridged at the app layer instead: cef_web_view.cpp intercepts Ctrl+V,
        // reads the host (GLFW/Wayland) clipboard, and injects the text via CDP
        // Input.insertText, bypassing Chromium's clipboard entirely.
        cmd->AppendSwitch("disable-blink-features=AutomationControlled");
        // Chromium's Cast/DIAL device discovery (Media Router) starts with the browser and
        // reads the Wi-Fi network list. Windows 11 treats that as a location request and
        // prompts the user to turn location services on. Chudware never casts.
        {
            std::string disabled = cmd->GetSwitchValue("disable-features").ToString();
            disabled += disabled.empty() ? "MediaRouter" : ",MediaRouter";
            cmd->AppendSwitchWithValue("disable-features", disabled);
        }
        cmd->AppendSwitch("no-first-run");
        cmd->AppendSwitch("no-default-browser-check");
        cmd->AppendSwitch("disable-infobars");
        // NB: NO explicit q-values — Chromium adds the ;q weight to the HTTP
        // Accept-Language header itself, and derives navigator.languages from this
        // list. Passing "en-US,en;q=0.9" leaks the malformed entry "en;q=0.9" into
        // navigator.languages (a fingerprint tell). "en-US,en" → languages
        // ["en-US","en"] + header "en-US,en;q=0.9". (Mirrors stealth._CDP_ACCEPT_LANGUAGE.)
        if (!cmd->HasSwitch("accept-lang"))
            cmd->AppendSwitchWithValue("accept-lang", "en-US,en");
        // EXPERIMENT HOOK: CHUDWARE_CEF_EXTRA_SWITCHES="a=1;b;c=2" appends extra
        // Chromium switches (';'-separated, 'key' or 'key=value') so flag
        // hypotheses can be tested against the --cef-shot repro without a rebuild.
        if (const char* extra = std::getenv("CHUDWARE_CEF_EXTRA_SWITCHES")) {
            std::string s(extra), tok;
            std::size_t i = 0;
            while (i <= s.size()) {
                if (i == s.size() || s[i] == ';') {
                    if (!tok.empty()) {
                        const auto eq = tok.find('=');
                        if (eq == std::string::npos) cmd->AppendSwitch(tok);
                        else cmd->AppendSwitchWithValue(tok.substr(0, eq), tok.substr(eq + 1));
                    }
                    tok.clear();
                } else tok += s[i];
                ++i;
            }
        }
    }

    void OnBeforeChildProcessLaunch(CefRefPtr<CefCommandLine> cmd) override {
        cef_platform::prepare_child(cmd);
        if (cmd->GetSwitchValue("type") != "gpu-process") return;
        {
            std::lock_guard<std::mutex> lk(g_graphics_mtx);
            const long long now = now_ms();
            if (g_graphics_starts < kBlockedStarts &&
                (g_graphics_since < 0 || now - g_graphics_since > kBlockedWindowMs)) {
                g_graphics_since = now;
                g_graphics_starts = 0;
            }
            if (++g_graphics_starts != kBlockedStarts) return;
        }
        if (auto wake = g_wake_loop.load(std::memory_order_acquire)) wake();
    }

    void OnScheduleMessagePumpWork(int64_t delay_ms) override {
        // The loop bounds its idle wait by this deadline; immediate work also
        // wakes a wait already in progress.
        schedule_pump(delay_ms);
        if (delay_ms <= 0)
            if (auto wake = g_wake_loop.load(std::memory_order_acquire)) wake();
    }

    // CRASH FIX (coredump-confirmed, SIGTRAP in RenderProcessHostImpl::
    // GetProcessHostForSiteInstance via ProcessSingletonNotificationCallbackImpl →
    // StartupBrowserCreator → WebContentsImpl::CreateWithOpener, PID 18704): CEF
    // runs on the Chrome runtime, which holds a process-singleton lock keyed on
    // root_cache_path. When something (an OAuth/external-protocol navigation during
    // a vendor login, or the user re-launching Chudware) rendezvouses a second launch
    // into this instance, CEF's DEFAULT relaunch behavior "creates a new default
    // styled Chrome window" — a brand-new top-level WebContents, i.e. a second
    // renderer process, for a window nobody asked for. Returning true here
    // suppresses that default entirely: we never want a second Chrome window in an
    // embedded OSR app. The forwarded command line is dropped (there is nowhere in
    // the embedded UI to honor a new-window request); the live login view keeps its
    // page. This is on the browser-process UI thread.
    bool OnAlreadyRunningAppRelaunch(CefRefPtr<CefCommandLine> /*command_line*/,
                                     const CefString& /*current_directory*/) override {
        return true;   // handled — do NOT open a new Chrome window
    }

    IMPLEMENT_REFCOUNTING(AiCadApp);
};

CefRefPtr<AiCadApp> g_app;

}  // namespace

void stash_args(int argc, char** argv) {
    g_argc = argc;
    g_argv = argv;
}

int execute_subprocess(int argc, char** argv) {
    stash_args(argc, argv);
    CefMainArgs args = cef_platform::main_args(argc, argv);
    if (!g_app) g_app = new AiCadApp();
    // >=0 in a helper process (caller returns it); -1 otherwise.
    return CefExecuteProcess(args, g_app.get(), cef_platform::sandbox_info());
}

bool initialize(bool persistent_global) {
    if (g_initialized) return true;
    if (g_init_attempted) return false;   // prior fail — do not re-enter CefInitialize
    if (g_start_gate) g_start_gate();
    g_init_attempted = true;
    g_headless_daemon = persistent_global;

    CefSettings settings;
    settings.windowless_rendering_enabled = 1;
    settings.external_message_pump = 1;               // pair with OnScheduleMessagePump
    settings.multi_threaded_message_loop = 0;
    const std::string dir = cef_platform::executable_dir();
    // initialize() is guarded by g_init_attempted, so this is the one startup
    // hook reached exactly once by both GUI and --cef-daemon, before Chromium
    // can map a new metrics file. cache_root() itself has other call sites and
    // is intentionally kept side-effect free.
    const std::string cache_root = cef_platform::cache_root();
    const CefSpoolReapResult spool_reap =
        reap_cef_metrics_spools(cache_root, kCefMetricsSpoolMaxAge,
                                kCefMetricsSpoolMaxFilesPerDirectory);
    if (spool_reap.matched || spool_reap.removal_failures) {
        std::fprintf(stderr,
                     "[cef] metrics spool: matched=%zu removed_age=%zu "
                     "removed_count=%zu retained=%zu failures=%zu\n",
                     spool_reap.matched, spool_reap.removed_by_age,
                     spool_reap.removed_by_count, spool_reap.retained,
                     spool_reap.removal_failures);
    }
    const std::string helper = cef_platform::helper_path();
    if (!helper.empty()) CefString(&settings.browser_subprocess_path) = helper;
    // Point CEF at the runtime staged next to the binary (icudtl.dat, *.pak,
    // v8 snapshot, locales/) — otherwise Chromium fails with "Invalid file
    // descriptor to ICU data received".
    CefString(&settings.resources_dir_path) = dir;
    CefString(&settings.locales_dir_path)   = dir + "/locales";
    // root_cache_path is the parent every per-site CefRequestContextSettings.
    // cache_path must live under (a CEF requirement). CefWebView opens each
    // vendor in its own per-site context = cache_root()/<slug> so cookie jars stay
    // separate. This tree is CEF's own (NOT the Playwright profiles) until the
    // cookie-interop pass — see cef_platform::cache_root().
    CefString(&settings.root_cache_path) = cache_root;
    // The daemon imports GUI cookies into its global context. Without a cache
    // path that context is incognito, so those cookies disappear at idle exit.
    // Its root is separate from the GUI's ProcessSingleton-protected root.
    if (persistent_global) {
        CefString(&settings.cache_path) = cache_root;
        settings.persist_session_cookies = 1;
    }
    // Keep CEF's DEFAULT user agent (a genuine "Chrome/<version> Safari/537.36" string
    // with no Headless/CEF token) — a hand-rolled UA that doesn't match the native
    // Sec-CH-UA client hints is a WORSE tell than the default. Only pin the
    // language list so Accept-Language + navigator.languages stay consistent.
    CefString(&settings.accept_language_list) = "en-US,en";  // no q-values (see accept-lang note)
    cef_platform::configure_settings(settings);

    if (!g_app) g_app = new AiCadApp();
    // Pass CEF a CLEAN command line (program name only). The app's own flags
    // (--ui-screenshot, a doc path, …) are not Chromium switches and can make
    // ContentMain misclassify the process (e.g. take the subprocess ICU-fd path,
    // aborting with "Invalid file descriptor to ICU data received").
    // Windows CefMainArgs is HINSTANCE-only (command line comes from the process);
    // Linux/POSIX takes argc/argv so we can strip app flags here.
#ifdef _WIN32
    CefMainArgs args = cef_platform::main_args(g_argc, g_argv);
#else
    static char  lang_sw[]     = "--lang=en-US";
    static char* clean_argv[2] = {g_argv ? g_argv[0] : const_cast<char*>("Chudware"),
                                  lang_sw};
    CefMainArgs args(2, clean_argv);
#endif
    std::fprintf(stderr, "[cef] calling CefInitialize (subproc=%s, sandbox=%s)\n",
                 helper.empty() ? "same program" : helper.c_str(),
                 settings.no_sandbox ? "off" : "on");
    g_sandboxed = !settings.no_sandbox;
    g_initialized = CefInitialize(args, settings, g_app.get(), cef_platform::sandbox_info());
    std::fprintf(stderr, "[cef] CefInitialize %s (cache=%s)\n",
                 g_initialized ? "OK" : "FAILED", cache_root.c_str());
    return g_initialized;
}

bool initialized() { return g_initialized; }

bool sandboxed() { return g_sandboxed; }

bool children_blocked() {
    std::lock_guard<std::mutex> lk(g_graphics_mtx);
    return g_graphics_starts >= kBlockedStarts;
}

void shutdown_when_closed() {
    if (g_live_browsers.load(std::memory_order_relaxed) > 0 ||
        g_creating.load(std::memory_order_relaxed) > 0)
        return;
    if (g_initialized) std::fprintf(stderr, "[cef] child processes are blocked; browser stopped\n");
    shutdown();
}

bool init_failed() { return g_init_attempted && !g_initialized; }

void setWakeCallback(void (*wake)()) {
    g_wake_loop.store(wake, std::memory_order_release);
}

void setStartGate(void (*gate)()) { g_start_gate = gate; }

void note_browser_creating() { g_creating.fetch_add(1, std::memory_order_relaxed); }

void note_browser_create_failed() {
    int prev = g_creating.fetch_sub(1, std::memory_order_relaxed);
    if (prev <= 0) g_creating.store(0, std::memory_order_relaxed);
}

void note_browser_opened() {
    g_live_browsers.fetch_add(1, std::memory_order_relaxed);
    note_browser_create_failed();   // creation settled: hand off from g_creating to g_live_browsers
}
void note_browser_closed() {
    int prev = g_live_browsers.fetch_sub(1, std::memory_order_relaxed);
    if (prev <= 0) g_live_browsers.store(0, std::memory_order_relaxed);  // never negative
}

int msUntilDue() {
    if (!g_initialized) return -1;
    // Keep creation pumping until OnAfterCreated, even if CEF misses a schedule.
    if (g_creating.load(std::memory_order_relaxed) > 0) return 0;
    const long long due = g_pump_due.load(std::memory_order_relaxed);
    if (due < 0) return -1;
    const long long remaining = due - now_ms();
    if (remaining <= 0) return 0;
    return static_cast<int>(std::min(remaining,
                                   static_cast<long long>(std::numeric_limits<int>::max())));
}

bool pump_if_due() {
    // Do not treat a future deadline (or a merely live browser) as work due now.
    // Creation is the exception: under-pumping it historically wedged the panel
    // on "Loading" before OnAfterCreated could settle the in-flight counter.
    // A page on screen is the other: see g_view_drawn.
    const long long now = now_ms();
    const bool shown_overdue = g_initialized && g_view_drawn >= 0 &&
                               now - g_view_drawn < kViewVisibleMs &&
                               now - g_last_pump >= kMaxPumpDelayMs;
    if (msUntilDue() != 0 && !shown_overdue) return false;
    g_pump_due.exchange(-1, std::memory_order_relaxed);  // CEF reschedules the next
    g_last_pump = now;
    CefDoMessageLoopWork();
    return true;
}

void note_view_drawn() { g_view_drawn = now_ms(); }

void shutdown() {
    if (!g_initialized) return;
    CefShutdown();
    g_initialized = false;
}

}  // namespace ui::cef

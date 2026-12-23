# In-Panel Browser: CEF Off-Screen Backend

Status: **implemented native backend, conditional on the CEF build.**
`host/src/ui/widgets/web_view_backend.cpp::makeWebView` selects `CefWebView` when
`CHUDWARE_ENABLE_CEF` is enabled, `WebView2View` in the Microsoft Store build
([webview2.md](webview2.md)), otherwise `NullWebView`. The host CMake option
defaults ON for native Linux/Windows and is forced OFF for macOS/Web/WASM.
These source facts are not a current Windows interactive-acceptance result.


## Why

The vendor sign-in panel embeds a browser so users can log into McMaster,
GrabCAD, TraceParts, SnapEDA, and other sources. The same session is handed to
the headless CEF daemon (`chudware --cef-daemon`) so source adapters can fetch
models and datasheets.

CEF off-screen rendering (OSR) paints into a pixel buffer uploaded as a GL
texture. It composites `<select>` and popup layers and bridges the OS clipboard
while remaining inside the ImGui panel. On Wayland this also avoids trying to
reparent a native browser window into the app.

## The shipping seam

All UI talks to the browser through one interface:

```
host/src/ui/widgets/
  web_view_backend.h    IWebViewBackend (open/attach/close/update/draw/url/loginState/…)
                        + makeWebView() factory  ← single backend-selection point
  web_view_backend.cpp  CefWebView, WebView2View or NullWebView, by build option
  cef/                  CefWebView : IWebViewBackend
  webview2/             WebView2View : IWebViewBackend (Microsoft Store build)
```

There is no runtime backend selector.

`CHUDWARE_ENABLE_CEF` defaults ON for native Linux and Windows builds and
requires the SDK under `extern/cef/`. macOS forces the option OFF because the
vendored distribution/build does not implement CEF's Darwin app-bundle and
helper-process layout; it ships the existing `NullWebView`. Web/WASM also forces
CEF OFF because the SDK is native-only.

`parts_browser_panel.cpp` holds a `std::unique_ptr<IWebViewBackend>` from
`makeWebView()` and never mentions a concrete backend. Backend selection is a
compile-time build decision, not an environment-variable toggle.

## Cross-platform strategy

CEF supplies the shared Linux/Windows implementation. Keep their OS-specific
surface tiny and isolated in `cef/cef_platform_{linux,windows}.cpp`:

| Concern | Linux | Windows |
| --- | --- | --- |
| `CefMainArgs` | `CefMainArgs(argc, argv)` | `CefMainArgs(GetModuleHandle(nullptr))` |
| Child processes run | `chudware_cef_helper` (ELF) | `chudware.exe` again, with `chudware_cef_helper.dll` |
| Sandbox | user namespaces, or the setuid `chrome-sandbox` | built into `chudware.exe` |
| Bundle layout | `libcef.so` + `*.pak`/`locales/` next to the binary | `libcef.dll` + `*.pak`/`locales/` |

Everything else — OSR paint, input translation, cookies, life-span — is
identical CEF C++ compiled for both. **Do not** build a per-OS rendering
abstraction; the valuable abstraction is `IWebViewBackend`, not re-homed OS code.

## Processes and the sandbox

Chromium runs in several processes: the browser process is Chudware (or its
`--cef-daemon`), and pages, graphics and services run in child processes. Pages are
handled by sandboxed children that cannot open files, the network or windows
themselves. `host/tests/test_cef_sandbox.cpp` starts the real browser and checks what the
operating system says about those children, not the setting.

When the system or security software does not let those children run, the Web tab says so
and offers to open the page in the user's normal browser. A blocked child is never retried
without the sandbox. Chromium would end the whole program after several failed starts of
its graphics process; `cef_app.cpp` turns that off for the application, not for the daemon.
Instead the Web view closes its page and stops the browser until Chudware is restarted.
`test_cef_blocked` ends the children right after their start and checks that the browser
process lives on.

The CEF release is pinned by SHA-256 in `scripts/fetch_cef_posix.sh` and
`scripts/fetch_cef_windows.ps1`. To update it, take the newest stable version from
<https://cef-builds.spotifycdn.com/index.json> (sort by `chromium_version`; the list is
not ordered), then update the notices in `contracts/licenses.md` and
`THIRD_PARTY_NOTICES.md`.

### Windows

CEF's sandbox lives in its own small program, `bootstrap.exe`, and every process of the
browser must run that same file. So a CEF build of Chudware is:

| File | What it is |
| --- | --- |
| `chudware.exe` | CEF's bootstrap program with Chudware's icons, version, manifest and 8 MB stack, made by `tools/cef_program.cpp` during the build |
| `chudware.dll` | the application; the program loads the DLL that has its own name and calls `RunWinMain` (`cef/cef_win_main.cpp`), which calls `chudwareMain` in `main.cpp` |
| `chudware_cef_helper.dll` | what a sandboxed child loads instead of `chudware.dll`; children that Chromium does not sandbox load `chudware.dll` and leave it at once for `CefExecuteProcess` |

Builds without CEF, the Microsoft Store's among them, keep one plain `chudware.exe`.
What follows from the layout:

- **Signing.** The program refuses to start unless it, `chudware.dll` and
  `chrome_elf.dll` are all unsigned or all signed with the same certificate.
- **Relative paths.** The bootstrap program changes the current folder to its own before
  it loads the application, so file arguments on the command line need full paths.
- **Process exit.** Static destructors of `chudware.dll` do not run when the process
  ends, as they did not run in the executable, which leaves through `_Exit`.

### Linux

Chromium uses user namespaces when the system lets an ordinary user create them, and
otherwise the helper `chrome-sandbox`, which must belong to root with mode 4755. The deb,
rpm and tar packages install it that way; an AppImage cannot. Chromium ends the whole
process when neither works, so `cef_platform_linux.cpp` tests both first and starts the
browser without the sandbox, with a line on stderr and in the Web tab, when the system
allows neither (an AppImage on a distribution that restricts user namespaces, or Chudware
run as root).

## Architecture (OSR)

- **`CefApp`** (browser + render process): registers the subprocess helper,
  sets `windowless_rendering_enabled`, forces the shared cookie/OSCrypt settings
  (see interop). `CefExecuteProcess()` must run at the very top of
  a child process and blocks there: the helper's `main()` on Linux, `RunWinMain` on
  Windows. This is a sensitive edit to app entry; it's mandatory.
- **`CefClient` + `CefRenderHandler`** (`CefWebView`'s guts):
  - `GetViewRect` → current panel size in DIP.
  - `OnPaint(type, dirtyRects, buffer, w, h)` → fires on a **CEF thread**, hands
    **BGRA** pixels. Copy into a double-buffer under a mutex; DO NOT touch GL
    here. `type == PET_VIEW` is the page, `PET_POPUP` is the `<select>`/dropdown
    layer — composite the popup over the view at the rect from `OnPopupSize`.
  - The GL upload + draw happens in `CefWebView::draw()` on the **GL thread**
    only (swizzle BGRA→RGBA or use `GL_BGRA`), mirroring `web_view.cpp`'s
    existing texture discipline (MEMORY `gl-thread-rpc-freeze`).
- **Message pump**: use CEF's external pump via `OnScheduleMessagePump` +
  `CefDoMessageLoopWork()` scheduled from the GLFW loop. Do **not** call
  `CefDoMessageLoopWork()` blindly every frame — it starves/lags OSR.
- **Input**: translate ImGui events to `CefMouseEvent`/`CefKeyEvent`
  (`SendMouseMoveEvent`/`SendMouseClickEvent`/`SendMouseWheelEvent`/
  `SendKeyEvent`) with correct `EVENTFLAG_*` modifiers. Coordinates are the same
  page-pixel mapping `collectInput()` already computes.

## Session interop with headless fetch

The interactive CefWebView and the headless CEF daemon are separate processes
with separate responsibilities:

- **CefWebView** renders the in-app page, forwards input, and exposes the live
  URL and login state.
- **`services/browser/cef_client.py`** drives `chudware --cef-daemon`, the
  production fetch/download implementation used by source adapters.
- **`exportSession()`** exports the interactive cookie jar and stages it through
  `browser_session_import`, allowing subsequent headless fetches to reuse the
  user's authenticated session.
- **`services/browser/embed.py`** retains login-wizard orchestration and login
  state classification.

The production proof is end to end: sign in through CefWebView, export the
session, then call `browser_fetch(site)` and observe authenticated content rather
than `login_required`. This boundary must remain asynchronous; neither CEF
callbacks nor browser RPC may block the GL thread.

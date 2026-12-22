# In-App Browser: WebView2 Backend

The Microsoft Store build shows its browser (the **Web** tab and the Parts Library vendor
sign-in) with the Microsoft Edge WebView2 Runtime instead of the [bundled CEF](cef_webview.md).
Store policy 10.2.1 requires an app that browses the web to use a Chromium within two major
versions of the newest. A bundled copy falls behind within weeks; Microsoft updates the
runtime on the user's PC.

`-DCHUDWARE_ENABLE_WEBVIEW2=ON -DCHUDWARE_ENABLE_CEF=OFF` selects it (64-bit Windows only).
A build has exactly one backend, and both sit behind `ui::IWebViewBackend`. The standalone
Windows and Linux builds stay on CEF.

| File (`host/src/ui/widgets/webview2/`) | Contents |
| --- | --- |
| `webview2_browser.{h,cpp}` | one browser in a native window: Win32 and COM, no ImGui or `AppState` |
| `webview2_web_view.{h,cpp}` | `WebView2View : IWebViewBackend`: sessions, placement between ImGui windows, keys |

`host/cmake/webview2.cmake` pins the SDK package by version and SHA-256 and links its static
loader. Nothing is staged beside the program.

## Hosting

WebView2 draws into a child window above the GL surface, unlike CEF, whose pixels become a
texture. After every panel has drawn, `WebView2View::finishFrame()` positions that window and
cuts a hole in it (`SetWindowRgn`) for each ImGui window above the page and for what the
foreground draw list paints, so menus, popups, tooltips and toasts stay visible and clickable.
An open modal also disables the page. A page that was not drawn in a frame is hidden.

Callbacks arrive through the message queue the GLFW loop already pumps. Nothing waits for
WebView2 on the UI thread.

While a page has the keyboard, Windows sends its keys to the browser process. WebView2 offers
accelerators to the app first: Esc reaches both the page and the app, Alt+1 to 9 and
Ctrl+1 to 9 only the app, Alt+F4 closes the window, and everything else belongs to the page. A click beside the page
takes the keyboard back.

## Sessions

User data lives in `%LOCALAPPDATA%\chudware\cef_cache_gui\webview2`, or under
`CHUDWARE_CEF_CACHE_ROOT`. In a packaged app the path is resolved to where Windows redirects
it, because the browser process runs outside the package.

Each vendor has its own WebView2 profile (`vendor-<site>`), and the Web tab has another
(`web`). `exportSession` reads the profile's cookies and hands them to the same
`browser_session_import` RPC as CEF. `clearSession` erases the current profile's cookies,
site storage and cache.

`window.open` gets a real second WebView in the same profile, shown over its opener, because
OAuth popups report back through `window.opener`. It goes away when it closes itself or when
the user goes back past its first page.

## What pages may do

- Pages navigate to `http` and `https` only. Other schemes, external programs and popups the
  user did not ask for are blocked. Certificate errors cannot be overridden.
- There are no host objects, web messages or injected scripts. Release builds have no
  developer tools, and the context menu keeps only navigation and clipboard items.
- Camera, microphone, location, notification, screen capture and other permission requests are
  denied.
- The user agent is WebView2's own. None of CEF's fingerprint code applies here.
- Passwords and form entries are not stored.

Downloads use WebView2's own interface, including its SmartScreen checks, and end in a toast.

## No runtime

Windows 11 includes the runtime, and most Windows 10 PCs have it. `available()` is false when
it is missing or older than the version in `webview2_browser.cpp`. The panels then say so and
offer to open the page in the normal browser or to open Microsoft's download page. Chudware
never installs the runtime. The check repeats every few seconds, so a restart is not needed.
To see this state, set `WEBVIEW2_BROWSER_EXECUTABLE_FOLDER` to a folder that does not exist.

## Tests

`test_webview2_browser` (host CTest) drives real pages on 127.0.0.1 and covers navigation,
popups, downloads, the limits above, cookie export, isolation, persistence, clearing and a
missing runtime. It is skipped where the runtime is absent.

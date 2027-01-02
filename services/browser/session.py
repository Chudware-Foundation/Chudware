"""services/browser/session.py — authenticated vendor browser operations.

``browser_login`` opens a headed Playwright profile for manual sign-in;
``browser_fetch`` and ``browser_download`` use the selected headless backend;
``browser_interact`` executes caller-supplied page scripts when supported.
Playwright profiles are per-site, while CEF uses a shared global context fed
by GUI cookie exports. Site metadata does not imply a separate CEF cookie jar.

Headless operations return structured failures, apply per-site pacing and
bounded transient retries, and never log cookie contents.

Captcha/2FA: this module DETECTS these states (see :mod:`.challenge`) but
never attempts to solve or bypass them. The rule is the same regardless — hand
control back to the user: ``browser_login`` (headed) surfaces a clear "complete it
yourself" message and keeps the window open; headless operations return the
detected challenge without retrying or mislabeling it as an expired login.
"""
from __future__ import annotations

import asyncio
import concurrent.futures
import errno
import math
import os
import re
import socket
import ssl
import tempfile
from datetime import datetime, timezone
from email.utils import parsedate_to_datetime
import time
from pathlib import Path
from typing import Any, Callable
from contextlib import contextmanager
from contextvars import ContextVar, copy_context

from services.outside_env import outside_env
from services.research.common import fail, now_ts

from . import challenge, profiles, ratelimit, stealth

#: browser_login re-checks the page for a captcha/2FA prompt this often (seconds)
#: while waiting for the user to finish and close the window.
_LOGIN_POLL_INTERVAL_S = 2.0

#: How long browser_login waits (seconds) for the user's login window to close
#: on its own before this module closes it for them.
DEFAULT_LOGIN_TIMEOUT_S = 300.0


def _env_float(name: str, default: float) -> float:
    """Env override for a timing knob (same shape as :mod:`.ratelimit`'s)."""
    try:
        return float(os.environ[name])
    except (KeyError, ValueError):
        return default


#: After navigation, how long (seconds) to let the network settle so XHR-driven
#: single-page-app catalogs (McMaster, Misumi, DigiKey, Amazon, Home Depot, …)
#: finish rendering their product cards before we snapshot the DOM. Bounded and
#: best-effort — a chatty page that never idles just gets snapshotted at the
#: deadline (still far better than the pre-render empty shell).
#:
#: This is NOT a Python sleep: it rides to the CEF daemon as ``settle_ms``. Since
#: the daemon gained an adaptive dwell (cef_headless.cpp), it is a CEILING rather
#: than a fixed cost — the daemon probes the serialized DOM every 100 ms and ends
#: the dwell early once the content hash has been byte-identical for
#: ``CHUDWARE_CEF_QUIET_MS`` (2000) AND CEF reported main-frame load-end AND
#: ``CHUDWARE_CEF_MIN_SETTLE_MS`` (400) elapsed. A quiet page therefore costs far
#: less than 8 s while a chatty SPA still gets the whole window, so the default
#: stays at 8.0s: lowering it can only truncate the adapters that need it, and no
#: longer buys anything on the pages that do not. ``CHUDWARE_CEF_ADAPTIVE_SETTLE=0``
#: restores the old flat pump.
DEFAULT_RENDER_SETTLE_S = _env_float("CHUDWARE_BROWSER_SETTLE_S", 8.0)

#: Opt-in per-fetch timing breakdown (``CHUDWARE_BROWSER_TIMING=1``). Resolved
#: once at import, so leaving it unset costs one already-false bool test per
#: fetch and allocates nothing.
_TIMING = os.environ.get("CHUDWARE_BROWSER_TIMING") == "1"


def _log_timing(site: str, url: str, t: dict, started: float, outcome: str) -> None:
    """One stdout line per fetch, matching this module's ``[browser_*]`` prints.

    ``cef`` folds in the CEF daemon's queue wait: the daemon serves one request at
    a time (single accept loop in cef_daemon.cpp), so the parts fan-out's per-site
    threads line up behind each other there and each pays its own settle dwell.
    That is why ``cef`` dominates a fan-out while ``lock`` and ``rate`` stay ~0.
    """
    print(f"[browser_timing] {site} {outcome}"
          f" cache={t.get('cache_ms', 0.0):.1f}ms"
          f" lock={t.get('lock_ms', 0.0):.1f}ms"
          f" rate={t.get('rate_ms', 0.0):.1f}ms"
          f" cef={t.get('cef_ms', 0.0):.1f}ms"
          f" parse={t.get('parse_ms', 0.0):.1f}ms"
          f" total={(time.perf_counter() - started) * 1000.0:.1f}ms"
          f" {url}", flush=True)


def _busy(site: str) -> dict:
    """§6 degradation for Chromium ProcessSingleton contention on a site profile."""
    return fail("profile_busy",
                f"site profile '{site}' is open in the embedded browser — close that "
                f"session (or finish the login wizard) and retry")


#: The most a single agent-facing fetch/download is allowed to SLEEP inside the
#: rate limiter before it gives up and answers instead (seconds).
#:
#: THE LINE THIS DRAWS: politeness spacing is waited out, punishment cooldowns are
#: reported. ``ratelimit.BACKOFF_BASE_S`` is 30 s, so the *smallest* cooldown the
#: 429/403 backoff ladder can ever arm (30 s) already exceeds this budget and every
#: rung above it (60, 120, … up to ``BACKOFF_MAX_S`` = 900 s) does too — an armed
#: cooldown therefore ALWAYS short-circuits. Meanwhile the ordinary inter-request
#: window (``DEFAULT_MIN_INTERVAL_S`` = 3 s, stretched by a published robots.txt
#: ``Crawl-delay``, which tops out at 10 s across the vendors we honour) stays well
#: under it and is still slept normally, so nothing about normal pacing changes.
#:
#: WHY IT MUST EXIST: 900 s is longer than the LONGEST harness tool timeout in the
#: repo (600 s) and 5x the tightest path that reaches here
#: (``research_datasheet_fetch``, 180 s; ``reverse_engineer_product``, 300 s). An
#: unbounded wait meant the tool was abandoned by the harness while still politely
#: sleeping, and the model was told "timed out, may still be running" — the exact
#: opposite of the truth, which is "this site cannot be fetched inside any call".
#: 20 s is also ~11% of that tightest 180 s ceiling, so the pacing we do still
#: honour cannot eat a meaningful share of a caller's budget.
COOLDOWN_WAIT_BUDGET_S = _env_float("CHUDWARE_BROWSER_COOLDOWN_BUDGET_S", 20.0)


def _browser_fail(site: str, op: str, reason: str, hint: str, *, url: str,
                  status: int | None = None, retry_after_s: float | None = None) -> dict:
    """C1 failure envelope without importing the adapter registry."""
    # Playwright adds the browser's whole command line and log to its message.
    hint = re.split(r"\n(?:Browser logs|Call log):", hint, maxsplit=1)[0].strip()
    return {"ok": False, "site": site, "op": op, "reason": reason, "hint": hint,
            "url": url, "status": status, "retry_after_s": retry_after_s,
            "ask_user": None}


def _cooldown_refusal(site: str, url: str, remaining_s: float, op: str) -> dict:
    """Report a cooldown that exceeds this call's waiting budget."""
    mins = remaining_s / 60.0
    span = f"{remaining_s:.0f}s" if remaining_s < 90.0 else f"~{mins:.0f} min"
    out = _browser_fail(
        site, op, "rate_limited",
        f"{site} has a backoff cooldown with {span} remaining. "
        f"WAITING INSIDE THIS CALL IS IMPOSSIBLE; use other sources and retry "
        f"{url} after the cooldown.", url=url, retry_after_s=round(remaining_s, 1))
    out["policy_refusal"] = True
    out["executed"] = False
    return out


def _retry_after(result: dict) -> float | None:
    value = result.get("retry_after_s")
    if value is None:
        value = result.get("retry_after")
    if value is None:
        headers = result.get("headers")
        if isinstance(headers, dict):
            value = next((v for k, v in headers.items() if str(k).lower() == "retry-after"), None)
    if value is None:
        return None
    try:
        seconds = float(value)
        return max(0.0, seconds) if math.isfinite(seconds) else None
    except (ValueError, TypeError):
        try:
            instant = parsedate_to_datetime(str(value))
            if instant.tzinfo is None:
                instant = instant.replace(tzinfo=timezone.utc)
            return max(0.0, (instant - datetime.now(timezone.utc)).total_seconds())
        except (ValueError, TypeError, OverflowError):
            return None


def _response_failure(site: str, op: str, url: str, result: dict) -> dict | None:
    raw_status = result.get("status")
    status = raw_status if type(raw_status) is int and 100 <= raw_status <= 599 else None
    final_url = result.get("final_url") or result.get("url") or url
    retry_after = _retry_after(result)
    kind = result.get("challenge_kind") or challenge.classify_challenge(result.get("html"), final_url)
    reason = str(result.get("reason") or "")
    if kind:
        reason = "captcha" if kind == "captcha" else "blocked"
        hint = f"{site} presented a {kind} challenge; complete it in the browser."
    elif reason == "captcha":
        hint = result.get("hint") or f"{site} presented a captcha challenge."
    elif status == 429:
        reason, hint = "rate_limited", f"{site} returned HTTP 429 for {url}."
    elif reason == "blocked":
        reason, hint = "blocked", result.get("hint") or f"{site} blocked access to {url}."
    elif not result.get("ok") and reason in {
            "login_required", "rate_limited", "policy_refused", "unsupported",
            "parse_failed", "terms_required", "credentials_required", "internal_error"}:
        hint = result.get("hint") or result.get("detail") or f"{site}: {op} of {url} was refused."
    elif status == 403:
        reason, hint = "blocked", f"{site} returned HTTP 403 for {url}."
    elif status == 401:
        reason, hint = "login_required", f"{site} requires authentication for {url}."
    elif status in (404, 410):
        reason, hint = "not_found", f"{site} returned HTTP {status} for {url}."
    elif status is not None and status >= 400:
        reason, hint = "transport_failed", f"{site} returned HTTP {status} for {url}."
    elif not result.get("ok"):
        if reason == "cell_refused":
            reason = "policy_refused"
        if reason not in {"blocked", "captcha", "login_required", "timeout", "transport_failed",
                          "rate_limited", "not_found", "policy_refused", "unsupported",
                          "parse_failed", "terms_required", "credentials_required", "internal_error"}:
            reason = "transport_failed"
        hint = result.get("hint") or result.get("detail") or f"{site}: {op} of {url} did not complete."
    else:
        return None
    output = _browser_fail(site, op, reason, hint, url=final_url, status=status,
                           retry_after_s=retry_after)
    for key in ("ask_user", "detail", "candidates", "original_reason", "policy_refusal", "executed"):
        if key in result:
            output[key] = result[key]
    return output


def _exception_reason(exc: Exception) -> tuple[str, bool]:
    """Distinguish transport outages from unexpected internal errors."""
    from .cef_client import CefDaemonError
    from services.net.safe_http import OutboundPolicyError, ResponseTooLarge

    if isinstance(exc, (OutboundPolicyError, ResponseTooLarge)):
        return "policy_refused", False

    name = type(exc).__name__.lower()
    message = str(exc)
    timeout = (isinstance(exc, TimeoutError) or "timeout" in name
               or "timeout" in str(getattr(exc, "reason", "")).lower()
               or "timed out" in message.lower() or "net::ERR_TIMED_OUT" in message)
    transient = (timeout or isinstance(exc, ConnectionError)
                 or (isinstance(exc, OSError) and exc.errno in {
                     errno.ENETDOWN, errno.ENETUNREACH, errno.EHOSTUNREACH, socket.EAI_AGAIN})
                 or "net::ERR_CONNECTION_" in message)
    if getattr(exc, "reason", "") in ("browser_helper_missing", "browser_helper_exited", "spawn_timeout"):
        return "browser_unavailable", False  # our browser did not start: not the vendor's fault
    if timeout:
        return "timeout", True
    if (transient or isinstance(exc, (CefDaemonError, ImportError, socket.gaierror, ssl.SSLError))
            or type(exc).__module__.split(".", 1)[0] in ("playwright", "patchright")
            or "not installed" in message.lower()):
        return "transport_failed", transient
    return "internal_error", False


def _request(site: str, url: str, op: str, call: Callable[[], dict], *,
             min_interval: float, retry: bool = True,
             timing: dict[str, float] | None = None) -> tuple[dict | None, dict | None]:
    """Bounded retries for idempotent, transient failures; never retry challenges."""
    previous = None
    for attempt in range(3 if retry else 1):
        ceiling = ratelimit.reserve_request(site)
        if ceiling is not None:
            return None, _browser_fail(site, op, "policy_refused",
                                       f"{site}: hourly request ceiling reached.",
                                       url=url)
        started = time.perf_counter()
        waited = ratelimit.wait(site, min_interval=min_interval, url=url,
                                max_wait_s=COOLDOWN_WAIT_BUDGET_S)
        if timing is not None:
            timing["rate_ms"] = timing.get("rate_ms", 0.0) + (time.perf_counter() - started) * 1000
        if waited > COOLDOWN_WAIT_BUDGET_S:
            if previous is not None:
                previous["cooldown_remaining_s"] = waited
                if previous.get("retry_after_s") is None:
                    previous["retry_after_s"] = waited
                return None, previous
            return None, _cooldown_refusal(site, url, waited, op)
        started = time.perf_counter()
        transient_exception = False
        try:
            result = call()
            if not isinstance(result, dict):
                raise RuntimeError("browser backend returned an invalid response")
            error = _response_failure(site, op, url, result)
        except Exception as exc:  # noqa: BLE001 — backend launch/connect/protocol
            reason, transient_exception = _exception_reason(exc)
            error = _browser_fail(site, op, reason, str(exc) or f"{site}: {op} failed.", url=url)
            result = {}
        finally:
            if timing is not None:
                timing["backend_ms"] = timing.get("backend_ms", 0.0) + (time.perf_counter() - started) * 1000
        status = result.get("status")
        status = status if type(status) is int and 100 <= status <= 599 else None
        if error and status is not None and 200 <= status < 400:
            status = None
        if not error and challenge.is_login_page(result.get("html"), result.get("final_url") or url):
            status = None
        ratelimit.note_result(site, status, retry_after_s=_retry_after(result))
        if error is None:
            return result, None
        previous = error
        transient = (transient_exception or error["reason"] == "timeout"
                     or (error["reason"] == "transport_failed" and result.get("retryable") is True)
                     or (status is not None and 500 <= status < 600
                         and error["reason"] == "transport_failed"))
        if not retry or not transient or attempt == 2:
            return None, error
        time.sleep(0.25 * (2 ** attempt))
    return None, previous


def _session_profile(site: str, cef: Any | None, *, public_only: bool = False) -> str:
    """Describe the actual backend context, not the metadata-sidecar name."""
    from . import driver
    if not public_only and (cef is not None or driver.headless_backend() == "cef"):
        return "cef_global"
    return profiles.slug(site)


def _apply_staged_cookies(context: Any, site: str) -> None:
    """Inject a GUI-exported cookie jar staged by the login wizard (CEF →
    Playwright hand-off, see embed.import_session_cookies). One-shot: the
    sidecar is consumed and the cookies persist in the profile afterwards."""
    try:
        from .embed import apply_pending_cookies_sync  # lazy: avoid import cycle
        apply_pending_cookies_sync(context, site)
    except Exception:  # noqa: BLE001 — hand-off is best-effort, never fatal
        pass


def _import_sync_playwright() -> Callable[[], Any]:
    """Resolve residual sync Playwright factory via :mod:`.driver`.

    Default ``CHUDWARE_PW_BACKEND=cef`` keeps stock ``playwright`` (byte-identical
    to the pre-factory import). ``patchright`` / ``camoufox`` selected via env.
    """
    from . import driver as _driver
    return _driver.resolve_sync()


def _off_loop(fn: Callable[..., dict], *args: Any, **kwargs: Any) -> dict:
    """Run a Playwright-Sync-API body without a running asyncio loop.

    Playwright's Sync API refuses to start inside a live asyncio event loop
    ("Please use the Async API instead"), which is exactly the context the MCP
    servers (parts_hub / vendors_health) run in — every ``browser_fetch`` from
    there used to blow up and degrade to ``browser_fetch_failed``. When a loop
    IS running on this thread we hand the sync body to a fresh worker thread
    (which has no loop of its own) and block on its result; when no loop is
    running (CLI, tests, plain sync callers) we just call it inline.
    """
    try:
        asyncio.get_running_loop()
    except RuntimeError:
        return fn(*args, **kwargs)  # no loop on this thread — safe to run inline
    with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
        context = copy_context()
        return pool.submit(context.run, fn, *args, **kwargs).result()


def browser_login(site: str, *, timeout: float = DEFAULT_LOGIN_TIMEOUT_S,
                  _sync_playwright: Callable[[], Any] | None = None) -> dict:
    """Open a HEADED browser window for the user to sign into ``site``.

    Blocks up to ``timeout`` seconds while the window stays open; returns as
    soon as the user closes it (closing the window is how the user signals
    "I'm done logging in"). Only bookkeeping is returned — never credentials.

    Hard reCAPTCHA vendors (Anaheim Magento et al., see
    :func:`_site_wants_native_chrome`) open **system Google Chrome as a plain
    subprocess** with zero Playwright/CDP control during the sign-in — any
    automation protocol attachment makes Google return "reCAPTCHA verification
    failed" even with valid credentials (proven live 2026-07-10). Cookies are
    exported after success/close and pushed into the CEF warm profile.
    """
    from services.agent.request_context import in_cell
    if in_cell():
        return fail("cell_refused", "Headed browsing is unavailable in tenant cells.")
    lock = profiles.profile_lock(site)
    if not lock.acquire(blocking=False):
        return _busy(site)
    try:
        # Test injection of ``_sync_playwright`` always takes the Playwright path
        # so unit fakes keep working. Production hard-sites prefer native Chrome.
        if _sync_playwright is None and _site_wants_native_chrome(site) \
                and _chrome_bin() is not None:
            return _off_loop(_browser_login_native_chrome, site, timeout=timeout)
        try:
            sync_playwright = _sync_playwright or _import_sync_playwright()
        except RuntimeError as exc:
            # Hard-site fallback only — ordinary sites still need Playwright.
            if _site_wants_native_chrome(site) and _chrome_bin() is not None:
                return _off_loop(_browser_login_native_chrome, site, timeout=timeout)
            return fail("playwright_not_installed", str(exc))
        return _off_loop(_browser_login_locked, site, timeout=timeout,
                         sync_playwright=sync_playwright)
    finally:
        lock.release()


def _push_cookies_to_cef_warm(cookies: list) -> None:
    """Best-effort: inject a headed-login jar into the CEF daemon warm profile so
    headless ``browser_fetch`` / download reuse the session (same carry path as
    the in-panel CEF export). Never raises — a cold/unavailable daemon must not
    fail the user's login."""
    if not cookies:
        return
    try:
        from . import cef_client
        cef_client.client().import_session(list(cookies))
    except Exception:  # noqa: BLE001
        pass


def _chrome_bin() -> str | None:
    """Absolute path to system Google Chrome, or None."""
    import shutil
    return (shutil.which("google-chrome")
            or shutil.which("google-chrome-stable")
            or shutil.which("chrome")
            or shutil.which("chromium")
            or shutil.which("chromium-browser"))


def _chrome_channel_available() -> bool:
    """True when a system Google Chrome install is on PATH."""
    return _chrome_bin() is not None


def _site_wants_native_chrome(site: str) -> bool:
    """True when Playwright-driven login cannot pass the vendor's bot score.

    Adapters set ``NATIVE_CHROME_LOGIN = True`` (or the attr on the instance).
    Live-proven: Anaheim Magento MSP invisible reCAPTCHA rejects any session
    where Playwright/CDP controlled the page, even headed real Chrome + valid
    credentials ("reCAPTCHA verification failed").
    """
    slug = profiles.slug(site)
    try:
        from . import adapters
        ad = adapters.get_adapter(slug)
    except Exception:  # noqa: BLE001
        ad = None
    if ad is not None:
        for name in ("NATIVE_CHROME_LOGIN", "prefer_native_chrome_login"):
            val = getattr(ad, name, None)
            if val is not None:
                return bool(val)
            mod = getattr(type(ad), "__module__", "")
            try:
                import sys
                m = sys.modules.get(mod)
                val = getattr(m, name, None) if m is not None else None
                if val is not None:
                    return bool(val)
            except Exception:  # noqa: BLE001
                pass
    return slug in _NATIVE_CHROME_SITES


#: Hard-coded fallback when an adapter has not grown the flag yet.
_NATIVE_CHROME_SITES = frozenset({"anaheimautomation"})


def _free_port() -> int:
    import socket
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = int(s.getsockname()[1])
    s.close()
    return port


def _devtools_tabs(port: int) -> list[dict]:
    """Read Chrome's ``/json`` endpoint (no page injection — safe during login)."""
    import json
    import urllib.request
    with urllib.request.urlopen(f"http://127.0.0.1:{port}/json", timeout=1.5) as r:
        data = json.loads(r.read().decode("utf-8", "replace"))
    return data if isinstance(data, list) else []


def _url_looks_post_login(site: str, url: str) -> bool:
    """Heuristic: tab left the auth surface for a logged-in destination."""
    u = (url or "").lower()
    if not u.startswith("http"):
        return False
    auth_bits = ("/login", "/signin", "/sign-in", "/sign_in", "/register",
                 "/create", "/forgot", "/ap/signin", "/customer/account/login")
    if any(b in u for b in auth_bits):
        return False
    slug = profiles.slug(site)
    if slug == "anaheimautomation" or "anaheimautomation.com" in u:
        return "/customer/account" in u
    # Generic: non-auth URL on a real host is a weak positive — final stamp still
    # goes through classify_login_state when we can read content.
    return True


def _export_cookies_cdp(port: int) -> list:
    """One-shot cookie dump via connect_over_cdp (call only AFTER login succeeded
    or the user is closing — never during captcha interaction)."""
    try:
        sync_playwright = _import_sync_playwright()
    except RuntimeError:
        return []
    try:
        with sync_playwright() as pw:
            browser = pw.chromium.connect_over_cdp(f"http://127.0.0.1:{port}")
            if not browser.contexts:
                return []
            return list(browser.contexts[0].cookies() or [])
            # Leave the CDP session to fall out of scope — do not browser.close()
            # (on some Playwright builds that tears down the real Chrome).
    except Exception:  # noqa: BLE001
        return []

def _export_cookies_relaunch(profile_path: Path) -> list:
    """Open the on-disk profile headless (Chrome already exited) and dump cookies."""
    try:
        sync_playwright = _import_sync_playwright()
    except RuntimeError:
        return []
    try:
        with sync_playwright() as pw:
            kwargs: dict[str, Any] = {
                "user_data_dir": str(profile_path),
                "headless": True,
                "args": ["--password-store=basic", "--no-first-run"],
            }
            if _chrome_channel_available():
                kwargs["channel"] = "chrome"
            try:
                ctx = pw.chromium.launch_persistent_context(**kwargs)
            except Exception:
                kwargs.pop("channel", None)
                ctx = pw.chromium.launch_persistent_context(**kwargs)
            try:
                return list(ctx.cookies() or [])
            finally:
                ctx.close()
    except Exception:  # noqa: BLE001
        return []


def _finalize_login_cookies(site: str, profile_path: Path, *,
                            exported_cookies: list,
                            last_url: str,
                            last_content: str | None,
                            channel: str) -> dict:
    """Stage cookies, stamp verification, push CEF warm — shared by both login paths."""
    profiles.touch_created(site)
    now = time.time()
    fields: dict[str, Any] = {"last_login_ts": now, "login_channel": channel}
    login_verified = False
    try:
        from .embed import classify_login_state, import_session_cookies
        if last_content is not None and \
                classify_login_state(site, last_content, last_url) == "logged_in":
            login_verified = True
        elif last_url and _url_looks_post_login(site, last_url):
            login_verified = True
        if login_verified:
            fields["login_verified_ts"] = now
        if exported_cookies:
            try:
                import_session_cookies(site, exported_cookies, verified=login_verified)
            except Exception:  # noqa: BLE001
                pass
            from services.worker_activity import start_background_thread

            start_background_thread(_push_cookies_to_cef_warm, args=(exported_cookies,),
                                    name="browser-cookie-forward")
    except Exception:  # noqa: BLE001
        pass
    profiles.invalidate_cache(site)
    meta = profiles.save_meta(site, **fields)
    return {"ok": True, "site": meta["site"], "profile_dir": str(profile_path),
            "last_login_ts": meta["last_login_ts"],
            "login_verified": bool(meta.get("login_verified_ts")),
            "challenge_detected": None,
            "cookies_exported": len(exported_cookies),
            "channel": channel,
            "last_url": last_url or ""}


def _browser_login_native_chrome(site: str, *, timeout: float) -> dict:
    """System Chrome subprocess — zero automation during the user's sign-in.

    Polls Chrome's ``/json`` tab list (HTTP, no Runtime.enable) for a post-login
    URL, then exports cookies. Falls back to profile relaunch dump when the
    user closes the window first. Cookies are staged for Playwright headless
    reuse and pushed into the CEF daemon warm profile (headless fetch path).

    Requires a real display — reCAPTCHA sites cannot complete under pure
    headless automation. Callers without DISPLAY get a structured failure
    pointing at the headed path.
    """
    import os
    import subprocess

    chrome = _chrome_bin()
    if not chrome:
        return fail("browser_login_failed", "no system Chrome/Chromium on PATH")
    # Wayland/X11: need a real session. Pure headless (no DISPLAY/WAYLAND) cannot
    # complete Magento MSP reCAPTCHA — fail clearly instead of hanging Chrome.
    if not (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")):
        return fail(
            "browser_login_needs_display",
            f"{profiles.slug(site)} requires headed system Chrome (reCAPTCHA); "
            "no DISPLAY/WAYLAND_DISPLAY — run vendor_login from the desktop GUI "
            "once, then headless browser_fetch reuses the saved session",
        )

    profile_path = profiles.ensure_profile(site)
    try:
        from .embed import start_url_for_site
        start = start_url_for_site(site) or "about:blank"
    except Exception:  # noqa: BLE001
        start = "about:blank"

    port = _free_port()
    cmd = [
        chrome,
        f"--user-data-dir={str(profile_path)}",
        f"--remote-debugging-port={port}",
        "--no-first-run",
        "--no-default-browser-check",
        "--disable-sync",
        "--password-store=basic",
        # Do NOT pass --enable-automation / headless / app mode — reCAPTCHA
        # scores those. Remote debugging port alone is fine while nothing
        # attaches CDP domains during the challenge.
        start,
    ]
    print(
        f"[browser_login] {site}: opened system Chrome (no automation).\n"
        f"  1) Click Allow Cookies if the banner appears\n"
        f"  2) Sign in with your email/password (complete any captcha yourself)\n"
        f"  3) Wait until you see your account page, then close the window",
        flush=True,
    )
    try:
        proc = subprocess.Popen(
            cmd,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
            env=outside_env(),
        )
    except Exception as exc:  # noqa: BLE001
        return fail("browser_login_failed", f"failed to launch Chrome: {exc}")

    last_url = ""
    last_content: str | None = None
    exported: list = []
    saw_success = False
    deadline = time.monotonic() + timeout
    try:
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                break  # user closed the browser
            try:
                for t in _devtools_tabs(port):
                    if t.get("type") != "page":
                        continue
                    u = t.get("url") or ""
                    if u:
                        last_url = u
                    if u and _url_looks_post_login(site, u):
                        saw_success = True
                        # One CDP attach AFTER success only — dump cookies + HTML.
                        try:
                            sync_playwright = _import_sync_playwright()
                            with sync_playwright() as pw:
                                b = pw.chromium.connect_over_cdp(
                                    f"http://127.0.0.1:{port}")
                                if b.contexts:
                                    ctx = b.contexts[0]
                                    exported = list(ctx.cookies() or [])
                                    page = next(
                                        (p for p in ctx.pages
                                         if "login" not in (p.url or "").lower()),
                                        ctx.pages[0] if ctx.pages else None,
                                    )
                                    if page is not None:
                                        try:
                                            last_content = page.content()
                                            last_url = page.url or last_url
                                        except Exception:  # noqa: BLE001
                                            pass
                        except Exception:  # noqa: BLE001
                            if not exported:
                                exported = _export_cookies_cdp(port)
                        break
            except Exception:  # noqa: BLE001 — devtools not up yet / mid-nav
                pass
            if saw_success:
                break
            time.sleep(_LOGIN_POLL_INTERVAL_S)
    finally:
        if proc.poll() is None:
            try:
                if not exported:
                    exported = _export_cookies_cdp(port)
            except Exception:  # noqa: BLE001
                pass
            try:
                proc.terminate()
                proc.wait(timeout=8)
            except Exception:  # noqa: BLE001
                try:
                    proc.kill()
                except Exception:  # noqa: BLE001
                    pass
        # Always try profile relaunch dump if CDP export was empty (user closed
        # the window before we could connect).
        if not exported:
            time.sleep(0.4)  # let ProcessSingleton release the profile
            exported = _export_cookies_relaunch(profile_path)

    return _finalize_login_cookies(
        site, profile_path,
        exported_cookies=exported,
        last_url=last_url,
        last_content=last_content,
        channel="native-chrome",
    )


# Magento (Anaheim et al.) often leaves the user on ``/login/referer/<base64>/``
# after a failed captcha/form_key OR via a self-referential header Sign-In link
# that encodes the login page as its own post-login destination. Two helpers:
#
# 1) On the login form, seed Magento's ``login_redirect`` cookie + strip broken
#    self-referer from header "Sign In" links so a successful POST lands on the
#    account dashboard instead of bouncing back onto /login/referer/….
# 2) If the session actually took (customer-welcome / logout link) while the URL
#    is still on /login…, hop once to /customer/account/ so classify_login_state
#    can stamp verified and cookie export captures a post-login jar.
#
# Observation + cookie/link fix + one navigation. Never fills credentials.
_MAGENTO_LOGIN_FIXUP_JS = r"""
(() => {
  try {
    const path = (location.pathname || '').toLowerCase();
    if (!path.includes('/customer/account/login')) return 'skip';
    // Prefer account dashboard after a good login (Magento AccountRedirect).
    try {
      const dest = location.origin + '/customer/account/';
      document.cookie = 'login_redirect=' + encodeURIComponent(dest)
        + '; path=/; SameSite=Lax; max-age=600'
        + (location.protocol === 'https:' ? '; Secure' : '');
    } catch (e) {}
    // Rewrite header "Sign In" links that point at /login/referer/<login-itself>/
    // (Anaheim's storefront ships this self-loop; base64 of the login URL ends
    // with the login path and keeps users on a login/referer page forever).
    try {
      for (const a of document.querySelectorAll('a[href*="/customer/account/login/referer/"]')) {
        const href = a.getAttribute('href') || '';
        // Magento encode of …/customer/account/login/ contains "L2xvZ2lu" ( /login )
        // and of …/customer/account/ does not end the payload with "login".
        if (/login\/referer\/[^/]*bG9naW4/i.test(href) || /login\/referer\/[^/]*sb2dpbi/i.test(href)) {
          a.setAttribute('href', location.origin + '/customer/account/login/');
        }
      }
    } catch (e) {}
    const signed = !!(
      document.querySelector('.customer-welcome') ||
      document.querySelector('a[href*="customer/account/logout"]') ||
      /log\s*out|sign\s*out/i.test(document.body ? document.body.innerText.slice(0, 4000) : '')
    );
    if (signed) {
      location.replace(location.origin + '/customer/account/');
      return 'hop';
    }
    return 'fixed';
  } catch (e) { return 'err'; }
})();
"""


def _browser_login_locked(site: str, *, timeout: float, sync_playwright: Callable[[], Any]) -> dict:
    profile_path = profiles.profile_dir(site)
    challenge_detected: str | None = None
    last_content: str | None = None
    last_url: str = ""
    exported_cookies: list = []
    launch_channel: str | None = None
    try:
        with sync_playwright() as pw:
            from .driver import system_channel
            installed_channel = system_channel()
            launch_channel = installed_channel
            if installed_channel:
                context = pw.chromium.launch_persistent_context(
                    user_data_dir=str(profile_path), headless=False, channel=launch_channel)
            else:
                ver = stealth.chromium_version_sync(pw)
                ua  = stealth.user_agent(ver)
                # Prefer real Google Chrome for headed login when installed: Playwright's
                # bundled Chromium + any WebGL hook is a reCAPTCHA bot tell (Anaheim
                # Magento MSP invisible). channel="chrome" uses the system browser
                # with a real GPU fingerprint while still writing our site profile.
                launch_kwargs: dict[str, Any] = {
                    "user_data_dir": str(profile_path),
                    "headless": False,
                    "args": stealth.launch_args(headless=False),
                    **stealth.context_options(ua),
                }
                if _chrome_channel_available():
                    launch_kwargs["channel"] = "chrome"
                    launch_channel = "chrome"
                try:
                    context = pw.chromium.launch_persistent_context(**launch_kwargs)
                except Exception:
                    # Channel missing / broken install → plain Chromium still usable.
                    launch_kwargs.pop("channel", None)
                    launch_channel = None
                    context = pw.chromium.launch_persistent_context(**launch_kwargs)
                # headed=True: NO WebGL getParameter hook (reCAPTCHA tell on real GPU).
                stealth.harden_context_sync(context, headed=True)
            _apply_staged_cookies(context, site)
            try:
                page = context.pages[0] if context.pages else context.new_page()
                if not installed_channel:
                    stealth.harden_page_sync(context, page, ua, ver)
                # Land on the vendor sign-in page (was blank about:blank before —
                # users had to type the URL by hand).
                try:
                    from .embed import start_url_for_site
                    start = start_url_for_site(site)
                    if start:
                        page.goto(start, wait_until="domcontentloaded", timeout=60_000)
                except Exception:  # noqa: BLE001 — blank window is still usable
                    pass
                # Poll for the user closing the window. Between polls, if the page shows
                # a captcha/2FA we surface a clear "do it yourself" message ONCE per kind
                # and record it — we never click, solve, or bypass it. The user completes
                # it in this headed window (real GPU / real Chrome) and closes it when done.
                announced: set[str] = set()
                magento_hop_done = False
                deadline = time.monotonic() + timeout
                while time.monotonic() < deadline:
                    try:
                        last_content, last_url = page.content(), page.url
                        kind = challenge.classify_challenge(last_content, last_url)
                    except Exception:  # noqa: BLE001 — page mid-navigation / closing
                        kind, last_content = None, None
                    if kind:
                        challenge_detected = kind
                        if kind not in announced:
                            announced.add(kind)
                            print(f"[browser_login] {site}: {kind.upper()} detected — "
                                  f"please complete it in the browser window. This tool "
                                  f"will not attempt to solve or bypass it.", flush=True)
                    # Magento: seed login_redirect + unbreak self-referer links;
                    # if the session already took on a /login/referer/… URL, hop
                    # once to the account dashboard (window still open).
                    if (last_url and "/customer/account/login" in last_url.lower()):
                        try:
                            result = page.evaluate(_MAGENTO_LOGIN_FIXUP_JS)
                            if result == "hop" and not magento_hop_done:
                                magento_hop_done = True
                                page.wait_for_load_state("domcontentloaded", timeout=15_000)
                                last_content, last_url = page.content(), page.url
                        except Exception:  # noqa: BLE001
                            pass
                    try:
                        page.wait_for_event("close", timeout=_LOGIN_POLL_INTERVAL_S * 1000)
                        break  # window closed → the user signalled "done"
                    except Exception:  # noqa: BLE001 — poll interval elapsed, still open
                        continue
                # Snapshot cookies BEFORE context.close() wipes the live jar from
                # memory (disk profile still has them, but CEF warm needs an explicit
                # import — Playwright and CEF do not share OSCrypt/cookie stores).
                try:
                    if not installed_channel:
                        exported_cookies = list(context.cookies() or [])
                except Exception:  # noqa: BLE001
                    exported_cookies = []
            finally:
                context.close()
    except Exception as exc:  # noqa: BLE001 — never crash the caller on a browser-launch error
        if "Executable doesn't exist" in str(exc):
            return fail("browser_login_failed",
                        "This computer has no Google Chrome for the sign-in window. The user can sign in inside "
                        f"Chudware instead: Parts Library, Connect accounts, {site}.")
        return fail("browser_login_failed", str(exc))

    profiles.touch_created(site)
    # Only stamp login_verified_ts (the signal has_login trusts) when the last
    # page we saw before the user closed the window actually classified as
    # logged_in — best-effort; if we couldn't read it, degrade to not-verified.
    now = time.time()
    fields: dict[str, Any] = {"last_login_ts": now}
    if launch_channel:
        fields["login_channel"] = launch_channel
    login_verified = False
    try:
        from .embed import classify_login_state, import_session_cookies  # lazy
        if last_content is not None and \
                classify_login_state(site, last_content, last_url) == "logged_in":
            fields["login_verified_ts"] = now
            login_verified = True
        # Stage + push to CEF warm so the headless daemon (browser_fetch) sees the
        # same session the user just completed in real Chrome — critical for
        # reCAPTCHA-hard vendors (e.g. Anaheim Magento) where in-panel OSR CEF
        # fails Google's bot score under software GL.
        if exported_cookies:
            try:
                import_session_cookies(site, exported_cookies, verified=login_verified)
            except Exception:  # noqa: BLE001
                pass
            from services.worker_activity import start_background_thread

            start_background_thread(_push_cookies_to_cef_warm, args=(exported_cookies,),
                                    name="browser-cookie-forward")
    except Exception:  # noqa: BLE001 — verification / carry is best-effort, never fatal
        pass
    profiles.invalidate_cache(site)
    meta = profiles.save_meta(site, **fields)
    return {"ok": True, "site": meta["site"], "profile_dir": str(profile_path),
            "last_login_ts": meta["last_login_ts"],
            "login_verified": bool(meta.get("login_verified_ts")),
            "challenge_detected": challenge_detected,
            "cookies_exported": len(exported_cookies),
            "channel": launch_channel or "chromium"}


_fetch_times: ContextVar[list[str] | None] = ContextVar("browser_fetch_times", default=None)


@contextmanager
def fetch_times():
    """Collect the ``fetched_ts`` of every page :func:`browser_fetch` serves in this
    context, cached or live, so a price read from those pages can carry its real age."""
    times: list[str] = []
    token = _fetch_times.set(times)
    try:
        yield times
    finally:
        _fetch_times.reset(token)


def _dated(payload: dict) -> dict:
    times = _fetch_times.get()
    if times is not None and payload.get("ok") and payload.get("fetched_ts"):
        times.append(payload["fetched_ts"])
    return payload


def browser_fetch(url: str, site: str, *,
                  render_settle: float = DEFAULT_RENDER_SETTLE_S,
                  min_interval: float = ratelimit.DEFAULT_MIN_INTERVAL_S,
                  no_cache: bool = False,
                  _cef: Any | None = None) -> dict:
    """Fetch ``url`` HEADLESS under ``site``'s saved session.

    The selected backend is CEF on Linux and Playwright on Windows and Darwin unless
    ``CHUDWARE_PW_BACKEND`` explicitly overrides it. Served from the bounded
    on-disk page cache (:mod:`.page_cache`) when a fresh entry exists: the lookup
    happens BEFORE the profile lock and rate limiter, so a repeat search neither
    contends with a live fetch nor spends its per-site request budget. A hit is
    the original success payload plus ``cached: True`` and ``age_s``. Only
    successes are cached. Pass ``no_cache=True`` to skip lookup and store;
    ``CHUDWARE_PAGE_CACHE=0`` disables the cache process-wide.

    Returns a structured failure when the selected backend is unavailable or
    navigation fails. A missing profile is created for anonymous public access.
    """
    from services.agent.request_context import in_cell
    if in_cell():
        return _browser_fail(site, "fetch", "policy_refused",
                             "Rendered browsing is unavailable in tenant cells.", url=url)
    started = time.perf_counter() if _TIMING else 0.0
    timing: dict[str, float] | None = {} if _TIMING else None
    if not no_cache:
        from . import page_cache  # lazy: keep import cheap for non-browser callers
        t0 = time.perf_counter() if _TIMING else 0.0
        hit = page_cache.get(url, site)
        if timing is not None:
            timing["cache_ms"] = (time.perf_counter() - t0) * 1000.0
        if hit is not None:
            if timing is not None:
                _log_timing(site, url, timing, started, "cache-hit")
            return _dated(hit)
    profiles.ensure_profile(site)
    lock = profiles.profile_lock(site)
    t0 = time.perf_counter() if _TIMING else 0.0
    acquired = lock.acquire(blocking=False)
    if timing is not None:
        timing["lock_ms"] = (time.perf_counter() - t0) * 1000.0
    if not acquired:
        if timing is not None:
            _log_timing(site, url, timing, started, "busy")
        return _browser_fail(site, "fetch", "policy_refused", _busy(site)["hint"], url=url)
    try:
        return _dated(_browser_fetch_locked(url, site, render_settle=render_settle,
                                            min_interval=min_interval, cef=_cef,
                                            no_cache=no_cache, timing=timing))
    finally:
        lock.release()
        if timing is not None:
            _log_timing(site, url, timing, started, "fetch")


def _browser_fetch_locked(url: str, site: str, *, render_settle: float,
                          min_interval: float, cef: Any | None = None,
                          no_cache: bool = False,
                          timing: dict[str, float] | None = None) -> dict:
    from . import driver
    if not no_cache:
        from . import page_cache
        cache_generation = page_cache.generation()

    def fetch() -> dict:
        backend = cef or driver.headless_client(profile=site)
        return backend.fetch(url, settle_ms=int(render_settle * 1000))

    result, error = _request(site, url, "fetch", fetch, min_interval=min_interval, timing=timing)
    if error is not None:
        return error
    profiles.save_meta(site, last_used_ts=time.time())
    payload = {"ok": True, "url": url, "final_url": result.get("final_url") or url,
               "status": result.get("status") or None, "content": result.get("html", ""),
               "fetched_ts": now_ts(), "session_profile_used": _session_profile(site, cef)}
    if result.get("partial_load"):
        payload["partial_load"] = True
    if not no_cache:
        page_cache.put(url, site, payload, expected_generation=cache_generation)
    return payload


def browser_interact(url: str, site: str, script: str, *,
                     sentinel: str = "__aicad_capture",
                     settle: float = DEFAULT_RENDER_SETTLE_S,
                     timeout: float = 12.0,
                     min_interval: float = ratelimit.DEFAULT_MIN_INTERVAL_S,
                     cache_key: str = "", cacheable: Callable[[str], bool] | None = None,
                     _cef: Any | None = None) -> dict:
    """Load ``url`` HEADLESS under ``site``'s session, run ``script`` in the page,
    and return the latest HTML after ``script`` publishes a result into a sentinel
    DOM element (id ``sentinel``), or after the bounded wait. Same posture as
    :func:`browser_fetch` (rate limit and profile lock); this primitive supports
    SPA configurators whose download URL is generated client-side.

    ``cache_key`` (an address naming this request, such as the search it runs) reuses
    the page cache of :func:`browser_fetch`; ``cacheable(html)`` says which pages to keep.
    """
    from services.agent.request_context import in_cell
    if in_cell():
        return _browser_fail(site, "interact", "policy_refused",
                             "Rendered browsing is unavailable in tenant cells.", url=url)
    from . import page_cache
    if cache_key and (hit := page_cache.get(cache_key, site)) is not None:
        return _dated(hit)
    generation = page_cache.generation()
    profiles.ensure_profile(site)
    lock = profiles.profile_lock(site)
    if not lock.acquire(blocking=False):
        return _browser_fail(site, "interact", "policy_refused", _busy(site)["hint"], url=url)
    try:
        from . import driver
        try:
            backend = _cef or driver.headless_client(profile=site)
        except Exception as exc:  # noqa: BLE001 — backend selection may fail
            reason, _transient = _exception_reason(exc)
            return _browser_fail(site, "interact", reason, str(exc), url=url)
        interact = getattr(backend, "interact", None)
        if not callable(interact):
            return _browser_fail(site, "interact", "unsupported",
                                 "The selected browser backend does not support interaction.", url=url)
        result, error = _request(
            site, url, "interact",
            lambda: interact(url, script, sentinel=sentinel, settle_ms=int(settle * 1000),
                             timeout_ms=int(timeout * 1000)),
            min_interval=min_interval, retry=False)
        if error is not None:
            return error
        profiles.save_meta(site, last_used_ts=time.time())
        output = {"ok": True, "url": url, "status": result.get("status") or None,
                  "content": result.get("html", ""), "final_url": result.get("final_url") or url,
                  "fetched_ts": now_ts(), "session_profile_used": _session_profile(site, _cef)}
        if result.get("script_error"):
            output["script_error"] = result["script_error"]
        elif cache_key and (cacheable is None or cacheable(output["content"])):
            page_cache.put(cache_key, site, output, expected_generation=generation)
        return _dated(output)
    finally:
        lock.release()


def browser_download(url: str, site: str, dest: Path, *,
                     min_interval: float = ratelimit.DEFAULT_MIN_INTERVAL_S,
                     _cef: Any | None = None, public_only: bool = False) -> dict:
    """Download raw bytes under ``site``'s saved session into ``dest``.

    Desktop Linux and Windows retain CEF's bounded authenticated URLRequest path;
    Darwin and ``public_only`` use cookie-authenticated, connection-pinned streaming
    HTTP. Tenant cells refuse profile-backed downloads and use public acquisition.
    A missing desktop profile is auto-created; gated files surface login_required.

    An excessive cooldown returns ``rate_limited`` and ``retry_after_s`` instead
    of sleeping past the caller's deadline.
    """
    from services.agent.request_context import in_cell
    if in_cell():
        return _browser_fail(site, "download", "policy_refused",
                             "Authenticated browser downloads are unavailable in tenant cells; "
                             "use public acquisition.", url=url)
    from services.net.safe_http import safe_download_path
    try:
        safe_download_path(Path(dest).parent, url)
    except ValueError as exc:
        return _browser_fail(site, "download", "policy_refused", str(exc), url=url)
    profiles.ensure_profile(site)
    lock = profiles.profile_lock(site)
    if not lock.acquire(blocking=False):
        return _browser_fail(site, "download", "policy_refused", _busy(site)["hint"], url=url)
    try:
        return _browser_download_locked(url, site, dest, min_interval=min_interval, cef=_cef,
                                        public_only=public_only)
    finally:
        lock.release()


def _browser_download_locked(url: str, site: str, dest: Path, *,
                             min_interval: float, cef: Any | None = None,
                             public_only: bool = False) -> dict:
    try:
        dest.parent.mkdir(parents=True, exist_ok=True)
        fd, name = tempfile.mkstemp(prefix=".browser-download-", dir=dest.parent)
        os.close(fd)
    except OSError as exc:
        return _browser_fail(site, "download", "transport_failed", str(exc), url=url)
    staged = Path(name)
    try:
        def download() -> dict:
            staged.unlink(missing_ok=True)
            from . import driver
            if public_only:
                from .pw_client import PlaywrightClient
                backend = PlaywrightClient(profile=site, max_download_bytes=32 * 1024 * 1024)
            else:
                backend = cef or driver.headless_client(profile=site)
            result = backend.download(url, str(staged))
            if isinstance(result, dict) and result.get("ok"):
                if not staged.is_file() or staged.stat().st_size == 0:
                    return {**result, "ok": False, "reason": "transport_failed",
                            "hint": "The browser returned no download artifact."}
                with staged.open("rb") as f:
                    prefix = f.read(65536).lstrip()
                if prefix.lower().startswith((b"<!doctype html", b"<html")):
                    html = prefix.decode("utf-8", "replace")
                    final_url = result.get("final_url") or url
                    kind = challenge.classify_challenge(html, final_url)
                    if kind:
                        return {**result, "ok": False, "challenge_kind": kind}
                    if challenge.is_login_page(html, final_url):
                        return {**result, "ok": False, "reason": "login_required",
                                "hint": "The download returned a sign-in page."}
                    if challenge.is_error_page(html):
                        return {**result, "ok": False, "reason": "transport_failed",
                                "hint": "The download returned an error page."}
            return result

        result, error = _request(site, url, "download", download, min_interval=min_interval)
        if error is not None:
            return error
        try:
            nbytes = staged.stat().st_size
            os.replace(staged, dest)
        except OSError as exc:
            return _browser_fail(site, "download", "transport_failed", str(exc), url=url,
                                 status=result.get("status") or None)
        profiles.save_meta(site, last_used_ts=time.time())
        return {"ok": True, "url": url, "final_url": result.get("final_url") or url,
                "status": result.get("status") or None, "dest": str(dest), "bytes": nbytes,
                "fetched_ts": now_ts(),
                "session_profile_used": _session_profile(site, cef, public_only=public_only)}
    finally:
        staged.unlink(missing_ok=True)

"""Chudware public demo front door (Starlette, loopback listener behind cloudflared).

Own routes:  GET /   GET /demo/status   POST /demo/join   POST /demo/end   GET /demo/health
Proxied, for an admitted visitor only:  /app/*  /engine (WebSocket)  /workspace/*
/files/*  /reveng/*  /healthz

Run:  python -m uvicorn demo.app:create_app --factory --host 127.0.0.1 --port 8300
"""

from __future__ import annotations

import contextlib
import hashlib
import ipaddress
import json
import logging
import os
import shutil
import time
from collections.abc import Callable
from contextlib import asynccontextmanager
from pathlib import Path
from types import SimpleNamespace
from typing import Any

import httpx
from starlette.applications import Starlette
from starlette.datastructures import MutableHeaders
from starlette.middleware import Middleware
from starlette.middleware.trustedhost import TrustedHostMiddleware
from starlette.requests import HTTPConnection, Request
from starlette.responses import JSONResponse, RedirectResponse, Response
from starlette.routing import Route, WebSocketRoute
from starlette.types import ASGIApp, Message, Receive, Scope, Send

from . import cookies
from .access import AccessAuth
from .broker import ProviderBroker
from .config import DemoConfig
from .manager import DemoManager, JoinRefused
from .metrics import Metrics
from .site_metrics import SiteMetrics
from .podman import PodmanRuntime
from .proxy import Proxy, allow_cf_beacon, same_origin

log = logging.getLogger("chudware-demo")

STATIC_DIR = Path(__file__).resolve().parent / "static"
STATIC_TYPES = {
    "waiting.js": "application/javascript; charset=utf-8",
    "waiting.css": "text/css; charset=utf-8",
    "admin.js": "application/javascript; charset=utf-8",
    "admin.css": "text/css; charset=utf-8",
    "fonts.js": "application/javascript; charset=utf-8",
    "logo.svg": "image/svg+xml",
    "Rubik-VF.woff2": "font/woff2",
    "JetBrainsMono-Regular.woff2": "font/woff2",
}
# The front door's own pages carry no inline script/style and load nothing off-origin
# except Cloudflare's Web Analytics beacon, which the edge injects into every HTML page.
PAGE_CSP = allow_cf_beacon(
    "default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self'; font-src 'self'; "
    "connect-src 'self'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'")
REFUSAL_STATUS_TEXT = {
    "queue_full": "The queue is full.",
    "ip_limit": "Another session from this network is active or queued; POST /demo/join?takeover=1 ends it.",
    "rate_limited": "Too many join attempts.", "session_ending": "Your previous session is still closing.",
}
# How long a "open this workspace in another browser" link stays valid.
TRANSFER_SECONDS = 24 * 3600
PROXY_METHODS = ["GET", "HEAD", "POST", "PUT", "PATCH", "DELETE"]
_LOOPBACK = (ipaddress.ip_network("127.0.0.0/8"), ipaddress.ip_network("::1/128"))


class _SecurityHeaders:
    """Defaults only: headers the inner gateway already set on proxied responses win."""

    def __init__(self, app: ASGIApp) -> None:
        self.app = app

    async def __call__(self, scope: Scope, receive: Receive, send: Send) -> None:
        if scope["type"] != "http":
            await self.app(scope, receive, send)
            return

        async def with_headers(message: Message) -> None:
            if message["type"] == "http.response.start":
                headers = MutableHeaders(scope=message)
                headers.setdefault("X-Content-Type-Options", "nosniff")
                headers.setdefault("Referrer-Policy", "same-origin")
                headers.setdefault("X-Frame-Options", "DENY")
                headers.setdefault("Content-Security-Policy", PAGE_CSP)
                headers.setdefault("Permissions-Policy", "geolocation=(), microphone=(), camera=()")
            await send(message)

        await self.app(scope, receive, with_headers)


class _MetricsMiddleware:
    """Counts every HTTP request once, by route class and status (see metrics.py
    for what counts as a pageview). WebSockets are counted as events by the proxy
    path itself, not here."""

    def __init__(self, app: ASGIApp, metrics: Metrics) -> None:
        self.app, self.metrics = app, metrics

    async def __call__(self, scope: Scope, receive: Receive, send: Send) -> None:
        if scope["type"] == "websocket":
            self.metrics.event("websocket_connection")
            await self.app(scope, receive, send)
            return
        if scope["type"] != "http":
            await self.app(scope, receive, send)
            return
        status = {"code": 0}

        async def capture(message: Message) -> None:
            if message["type"] == "http.response.start":
                status["code"] = int(message["status"])
            await send(message)

        try:
            await self.app(scope, receive, capture)
        finally:
            request = Request(scope)
            self.metrics.record(str(scope.get("method", "GET")), request.url.path,
                                status["code"] or 500, ip_tag(client_address(request)))


def client_address(conn: HTTPConnection) -> str:
    """The visitor's address: CF-Connecting-IP, trusted only from a loopback peer.

    The listener is bound to 127.0.0.1 behind cloudflared, so a loopback peer is the
    tunnel and the header is Cloudflare's. A direct (non-loopback) peer gets no such trust.
    """
    peer = conn.client.host if conn.client else ""
    try:
        peer_ip = ipaddress.ip_address(peer)
    except ValueError:
        peer_ip = None
    claimed = conn.headers.get("cf-connecting-ip", "").strip()
    if claimed and peer_ip is not None and any(peer_ip in net for net in _LOOPBACK):
        with contextlib.suppress(ValueError):
            return str(ipaddress.ip_address(claimed))
    return peer or "0.0.0.0"


def ip_tag(address: str) -> str:
    """Stable, non-reversible key for per-client limits; IPv6 clients share their /64."""
    key = address
    with contextlib.suppress(ValueError):
        ip = ipaddress.ip_address(address)
        if isinstance(ip, ipaddress.IPv6Address):
            if ip.ipv4_mapped is not None:
                ip = ip.ipv4_mapped
            else:
                ip = ipaddress.ip_network(f"{ip}/64", strict=False).network_address
        key = str(ip)
    return hashlib.sha256(b"chudware-demo-ip\0" + key.encode("utf-8", "replace")).hexdigest()[:24]


class FrontDoor:
    def __init__(self, cfg: DemoConfig, manager: DemoManager, metrics: Metrics | None = None,
                 access: AccessAuth | None = None, site: SiteMetrics | None = None):
        self.cfg, self.manager = cfg, manager
        self.metrics = metrics or Metrics()
        self.access = access or AccessAuth(cfg.access_team_domain, cfg.access_aud, cfg.admin_email)
        self.site = site or SiteMetrics(cfg.site_cf_account_id, cfg.site_cf_token)
        # The session count is in the markup itself, so it is right before (and without)
        # any script; waiting.js only refreshes it from /demo/status.
        self.index_html = (STATIC_DIR / "index.html").read_bytes().replace(
            b'<span id="max-sessions">3</span>', b'<span id="max-sessions">%d</span>' % cfg.max_active)
        admin_path = STATIC_DIR / "admin.html"
        self.admin_html = admin_path.read_bytes() if admin_path.exists() else b""
        self.static = {name: (STATIC_DIR / name).read_bytes() for name in STATIC_TYPES
                       if (STATIC_DIR / name).exists()}

    def session_of(self, conn: HTTPConnection) -> str | None:
        return cookies.verify(self.cfg.cookie_key, conn.cookies.get(cookies.COOKIE_NAME))

    @staticmethod
    def _json(body: dict[str, Any], status: int = 200, headers: dict[str, str] | None = None) -> JSONResponse:
        out = {"Cache-Control": "no-store", **(headers or {})}
        return JSONResponse(body, status_code=status, headers=out)

    @staticmethod
    def _origin_ok(request: Request) -> bool:
        origin = request.headers.get("origin")
        return origin is None or same_origin(origin, request.headers.get("host", ""))

    # -- pages ---------------------------------------------------------------------------
    async def index(self, request: Request) -> Response:
        if self.manager.admitted(self.session_of(request)) is not None:
            return RedirectResponse("/app/", status_code=307, headers={"Cache-Control": "no-store"})
        return Response(self.index_html, media_type="text/html; charset=utf-8",
                        headers={"Cache-Control": "no-store"})

    async def static_file(self, request: Request) -> Response:
        name = request.path_params["name"]
        if name not in self.static:
            return Response("not found", status_code=404)
        return Response(self.static[name], media_type=STATIC_TYPES[name],
                        headers={"Cache-Control": "no-cache"})

    # -- JSON API ------------------------------------------------------------------------
    async def status(self, request: Request) -> Response:
        sid = self.session_of(request)
        try:
            wait = min(max(int(request.query_params.get("wait", "0")), 0), self.cfg.status_wait_max)
        except ValueError:
            wait = 0
        if sid is not None and wait:
            await self.manager.wait_for_change(sid, wait)
        return self._json(self.manager.status(sid))

    async def join(self, request: Request) -> Response:
        if not self._origin_ok(request):
            return self._json({"error": {"code": "cross_origin"}}, 403)
        sid = self.session_of(request)
        fresh = sid is None
        if fresh:
            sid = cookies.new_sid()
        address = client_address(request)
        try:
            if request.query_params.get("takeover") == "1":
                await self.manager.take_over(sid, ip_tag(address), address)
            else:
                self.manager.join(sid, ip_tag(address), address)
        except JoinRefused as refused:
            self.metrics.event(f"join_refused:{refused.code}")
            headers = {"Retry-After": str(refused.retry_after)} if refused.retry_after else None
            return self._json({"error": {"code": refused.code,
                                         "message": REFUSAL_STATUS_TEXT.get(refused.code, refused.code)}},
                              refused.status, headers)
        self.metrics.event("join")
        response = self._json(self.manager.status(sid))
        if fresh:
            response.set_cookie(cookies.COOKIE_NAME, cookies.sign(self.cfg.cookie_key, sid),
                                max_age=self.cfg.cookie_max_age, path="/", secure=True,
                                httponly=True, samesite="lax")
        return response

    async def end(self, request: Request) -> Response:
        if not self._origin_ok(request):
            return self._json({"error": {"code": "cross_origin"}}, 403)
        sid = self.session_of(request)
        if sid is not None:
            await self.manager.end(sid)
        return self._json(self.manager.status(sid))

    async def touch(self, request: Request) -> Response:
        """The app reports visitor input that made no request of its own (orbiting the
        view, reading, typing a prompt): it counts as activity like a proxied request."""
        if not self._origin_ok(request):
            return self._json({"error": {"code": "cross_origin"}}, 403)
        sid = self.session_of(request)
        if self.manager.admitted(sid) is None:
            return self._json({"error": {"code": "no_session"}}, 401)
        self.manager.touch(sid)
        return self._json(self.manager.status(sid))

    async def health(self, request: Request) -> Response:
        status = self.manager.status(None)
        return self._json({"ok": True, "active": status["active_sessions"],
                           "queued": status["queue_length"], "max": status["max_sessions"]})

    def _has_workspace(self, sid: str | None) -> bool:
        return bool(sid) and (sid in self.manager.entries or sid in self.manager.dormant
                              or self.manager.workspace_dir(sid).is_dir())

    def _transfer(self, sid: str) -> Response:
        expires = int(self.manager.clock()) + TRANSFER_SECONDS
        return self._json({"token": cookies.sign_transfer(self.cfg.cookie_key, sid, expires),
                           "expires_at": expires})

    async def workspace_link(self, request: Request) -> Response:
        """A link that opens this browser's workspace in another browser (24 h, bearer).

        The workspace is identified only by this browser's cookie; the link is how a
        visitor carries it to another browser or device. The client puts the token in
        the URL fragment, so it never reaches a server log."""
        if not self._origin_ok(request):
            return self._json({"error": {"code": "cross_origin"}}, 403)
        sid = self.session_of(request)
        if not self._has_workspace(sid):
            return self._json({"error": {"code": "no_workspace"}}, 409)
        self.metrics.event("workspace_link")
        return self._transfer(sid)

    async def workspace_claim(self, request: Request) -> Response:
        """Adopt the workspace a transfer link names: this browser's cookie becomes its."""
        if not self._origin_ok(request):
            return self._json({"error": {"code": "cross_origin"}}, 403)
        try:
            body = await request.json()
        except (ValueError, json.JSONDecodeError):
            body = None
        token = body.get("token") if isinstance(body, dict) else None
        sid = cookies.verify_transfer(self.cfg.cookie_key, token, self.manager.clock())
        if sid is None or not self._has_workspace(sid):
            return self._json({"error": {"code": "invalid_link"}}, 410)
        self.metrics.event("workspace_claimed")
        response = self._json(self.manager.status(sid))
        response.set_cookie(cookies.COOKIE_NAME, cookies.sign(self.cfg.cookie_key, sid),
                            max_age=self.cfg.cookie_max_age, path="/", secure=True,
                            httponly=True, samesite="lax")
        return response

    async def delete_workspace(self, request: Request) -> Response:
        """The visitor erases their own saved workspace (cookie-named, sleeping only)."""
        if not self._origin_ok(request):
            return self._json({"error": {"code": "cross_origin"}}, 403)
        sid = self.session_of(request)
        if sid is None or not await self.manager.delete_workspace(sid):
            return self._json({"error": {"code": "no_sleeping_workspace"}}, 409)
        self.metrics.event("workspace_deleted_by_visitor")
        return self._json(self.manager.status(sid))

    # -- admin -------------------------------------------------------------------
    # /admin sits behind Cloudflare Access on chudware.com (one-time email code,
    # allowlisted to the operator's address). Access signs a JWT; _admin_email
    # verifies it cryptographically and checks the email claim (see access.py).
    # There is no key/password login. Break-glass: a direct loopback request with
    # no Cloudflare headers at all (an SSH tunnel to the host) is the operator.
    def _admin_on(self) -> bool:
        return bool(self.access.configured and self.admin_html)

    async def _admin_email(self, request: Request) -> str | None:
        if not self._admin_on():
            return None
        peer = request.client.host if request.client else ""
        if (peer in ("127.0.0.1", "::1") and "cf-ray" not in request.headers
                and "cf-connecting-ip" not in request.headers
                and "cf-access-jwt-assertion" not in request.headers):
            return "loopback-break-glass"
        return await self.access.verify(request.headers.get("cf-access-jwt-assertion"))

    async def admin_page(self, request: Request) -> Response:
        if not self._admin_on():
            return Response("not found", status_code=404)
        return Response(self.admin_html, media_type="text/html; charset=utf-8",
                        headers={"Cache-Control": "no-store"})

    def _host_snapshot(self) -> dict[str, Any]:
        from .manager import host_capacity
        mem, _ = host_capacity(self.manager._disk_path)
        path = self.cfg.workspace_root
        while not path.exists() and path.parent != path:
            path = path.parent
        disk = shutil.disk_usage(path)
        load = os.getloadavg()
        return {"mem_available_bytes": mem, "disk_free_bytes": disk.free,
                "disk_total_bytes": disk.total, "load": [round(v, 2) for v in load],
                "cpu_count": os.cpu_count()}

    async def admin_metrics(self, request: Request) -> Response:
        email = await self._admin_email(request)
        if email is None:
            return self._json({"error": {"code": "admin_auth_required"}}, 401)
        snap = self.manager.snapshot()
        broker = getattr(self.manager, "broker", None)
        claude = getattr(broker, "claude", None)
        ai = {"free_available": self.broker_free(), "claude_available": self.broker_claude(),
              "claude_today_usd": round(claude.day_micros / 1_000_000, 4) if claude else None,
              "claude_month_usd": round(claude.month_micros / 1_000_000, 4) if claude else None}
        return self._json({"now": time.time(), "admin_email": email,
                           "site": await self.site.snapshot(),
                           "traffic": self.metrics.snapshot(),
                           "host": self._host_snapshot(), "ai": ai, **snap,
                           "limits": {"max_sessions": self.cfg.max_active,
                                      "max_queue": self.cfg.max_queue,
                                      "idle_seconds": self.cfg.idle_seconds,
                                      "workspace_quota_bytes": self.cfg.workspace_quota_bytes,
                                      "workspaces_total_bytes": self.cfg.workspaces_total_bytes}})

    def broker_free(self) -> bool:
        try:
            return bool(self.manager.broker.free_ai_available())
        except Exception:  # noqa: BLE001
            return False

    def broker_claude(self) -> bool:
        try:
            return bool(self.manager.broker.claude_available())
        except Exception:  # noqa: BLE001
            return False

    async def _admin_body_sid(self, request: Request) -> str | None:
        try:
            body = await request.json()
        except (ValueError, json.JSONDecodeError):
            return None
        sid = body.get("sid") if isinstance(body, dict) else None
        return sid if isinstance(sid, str) and sid else None

    async def admin_session_end(self, request: Request) -> Response:
        if await self._admin_email(request) is None:
            return self._json({"error": {"code": "admin_auth_required"}}, 401)
        if not self._origin_ok(request):
            return self._json({"error": {"code": "cross_origin"}}, 403)
        sid = await self._admin_body_sid(request)
        # Accept the truncated id shown in the table as well as a full one.
        full = next((s for s in list(self.manager.entries) + list(self.manager.dormant)
                     if s == sid or s.startswith(str(sid))), None) if sid else None
        if full is None or not await self.manager.end(full, "admin_ended"):
            return self._json({"error": {"code": "no_such_session"}}, 404)
        self.metrics.event("admin_session_ended")
        return self._json({"ok": True})

    async def admin_workspace_link(self, request: Request) -> Response:
        """A transfer link for any live or sleeping workspace (the operator recovering a
        visitor's files, or handing a workspace to another browser)."""
        if await self._admin_email(request) is None:
            return self._json({"error": {"code": "admin_auth_required"}}, 401)
        if not self._origin_ok(request):
            return self._json({"error": {"code": "cross_origin"}}, 403)
        sid = await self._admin_body_sid(request)
        full = next((s for s in list(self.manager.entries) + list(self.manager.dormant)
                     if s == sid or s.startswith(str(sid))), None) if sid else None
        if full is None:
            return self._json({"error": {"code": "no_such_workspace"}}, 404)
        self.metrics.event("admin_workspace_link")
        return self._transfer(full)

    async def admin_workspace_delete(self, request: Request) -> Response:
        if await self._admin_email(request) is None:
            return self._json({"error": {"code": "admin_auth_required"}}, 401)
        if not self._origin_ok(request):
            return self._json({"error": {"code": "cross_origin"}}, 403)
        sid = await self._admin_body_sid(request)
        full = next((s for s in list(self.manager.dormant) if s == sid or s.startswith(str(sid))),
                    None) if sid else None
        if full is None or not await self.manager.delete_workspace(full):
            return self._json({"error": {"code": "no_such_workspace"}}, 404)
        self.metrics.event("admin_workspace_deleted")
        return self._json({"ok": True})


def create_app(config: DemoConfig | None = None, *, runtime: Any = None, broker: Any = None,
               clock: Callable[[], float] = time.time, capacity_probe: Any = None,
               port_free: Callable[[int], bool] | None = None,
               http_client: httpx.AsyncClient | None = None, run_background: bool = True) -> Starlette:
    """Build the app. With no arguments it reads CHUDWARE_DEMO_* from the environment."""
    if not logging.getLogger().handlers:
        logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(name)s: %(message)s")
    if config is None:
        config = DemoConfig.from_env()
        # The keys stay in this process only: scrub them from the environment that child
        # processes (podman, conmon) would otherwise inherit.
        for name in ("OPENROUTER_KEY", "NVIDIA_KEY", "ANTHROPIC_KEY", "COOKIE_KEY", "SITE_CF_TOKEN"):
            os.environ.pop("CHUDWARE_DEMO_" + name, None)
    cfg = config
    if not cfg.ai_enabled:
        log.warning("neither CHUDWARE_DEMO_OPENROUTER_KEY nor CHUDWARE_DEMO_NVIDIA_KEY is set: "
                    "the free-model lane answers 503, the rest works")
    if not cfg.cookie_key_persistent:
        log.warning("CHUDWARE_DEMO_COOKIE_KEY is not set: sessions cannot survive a front-door restart")
    if broker is None:
        cfg.state_dir.mkdir(parents=True, exist_ok=True)
        cfg.state_dir.chmod(0o700)
        broker = ProviderBroker(cfg, budget_path=cfg.state_dir / "ai-budget.json",
                                claude_path=cfg.state_dir / "claude-spend.json", clock=clock)
    runtime = runtime or PodmanRuntime(cfg)
    kwargs: dict[str, Any] = {"clock": clock, "capacity_probe": capacity_probe}
    if port_free is not None:
        kwargs["port_free"] = port_free
    manager = DemoManager(cfg, runtime, broker, **kwargs)
    metrics = Metrics(cfg.state_dir / "metrics.json", clock=clock)
    manager.event_hook = metrics.event
    broker.activity_hook = manager.agent_touch
    broker.storage_hook = manager.session_storage
    door = FrontDoor(cfg, manager, metrics)
    proxy = Proxy(cfg, manager, door.session_of, client=http_client)
    manager.add_end_hook(proxy.close_session)

    @asynccontextmanager
    async def lifespan(_app: Starlette):
        await manager.startup(run_loop=run_background)
        try:
            yield
        finally:
            await manager.shutdown()
            metrics.flush()
            await broker.aclose()
            await proxy.aclose()

    routes = [
        Route("/", door.index, methods=["GET", "HEAD"]),
        Route("/demo/static/{name}", door.static_file, methods=["GET", "HEAD"]),
        # The same files for the admin page, which is served on chudware.com through a
        # Pages proxy of /admin*: there only /admin/... paths reach this front door.
        Route("/admin/static/{name}", door.static_file, methods=["GET", "HEAD"]),
        Route("/demo/status", door.status, methods=["GET"]),
        Route("/demo/join", door.join, methods=["POST"]),
        Route("/demo/end", door.end, methods=["POST"]),
        Route("/demo/touch", door.touch, methods=["POST"]),
        Route("/demo/workspace/delete", door.delete_workspace, methods=["POST"]),
        Route("/demo/workspace/link", door.workspace_link, methods=["POST"]),
        Route("/demo/workspace/claim", door.workspace_claim, methods=["POST"]),
        Route("/demo/health", door.health, methods=["GET"]),
        Route("/admin", door.admin_page, methods=["GET", "HEAD"]),
        Route("/admin/api/metrics", door.admin_metrics, methods=["GET"]),
        Route("/admin/api/session/end", door.admin_session_end, methods=["POST"]),
        Route("/admin/api/workspace/delete", door.admin_workspace_delete, methods=["POST"]),
        Route("/admin/api/workspace/link", door.admin_workspace_link, methods=["POST"]),
        Route("/app", proxy.http, methods=PROXY_METHODS),
        Route("/app/{path:path}", proxy.http, methods=PROXY_METHODS),
        Route("/workspace/{path:path}", proxy.http, methods=PROXY_METHODS),
        Route("/files/{path:path}", proxy.http, methods=PROXY_METHODS),
        Route("/reveng/{path:path}", proxy.http, methods=PROXY_METHODS),
        Route("/healthz", proxy.http, methods=["GET", "HEAD"]),
        WebSocketRoute("/engine", proxy.websocket),
    ]
    app = Starlette(routes=routes, lifespan=lifespan, middleware=[
        Middleware(_MetricsMiddleware, metrics=metrics),
        Middleware(TrustedHostMiddleware, allowed_hosts=list(cfg.public_hosts)),
        Middleware(_SecurityHeaders),
    ])
    app.state.demo = SimpleNamespace(cfg=cfg, manager=manager, broker=broker, runtime=runtime,
                                     proxy=proxy, door=door, metrics=metrics)
    return app

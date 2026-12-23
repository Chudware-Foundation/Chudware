"""bugreport_github.py — file agent bug reports on the project's GitHub issue tracker.

``bugreport_context.file_report`` writes the local markdown record first, then
calls :func:`publish` with the same report. Publishing is best effort and never
raises: every outcome is a ``{"ok": bool, ...}`` dict the tool result carries
under ``github``.

Credentials, in order: ``CHUDWARE_GITHUB_TOKEN``, the token of an existing
``gh`` CLI login, ``GITHUB_TOKEN``; requests go to the GitHub REST API.
Chudware never asks for or stores a token; without one the report stays local
(``reason: "no_credentials"``).

Consent (``agent.bug_reports_github``, see ``config.bug_reports_github_mode``):
``true`` files, ``false`` keeps reports local, unset asks the user once. In an
interactive in-app turn the tool shows a question card naming the public repo
and the GitHub account (Always / Not now / Never); Always and Never are saved
to config.json, Not now keeps reports local for the rest of the session.
Without a question card (MCP clients, headless runs) nothing is posted: the
result is ``reason: "needs_consent"`` and the agent asks the user, then calls
again with ``github="always" | "once" | "never"``.

Skipped (local only) as well in offline / compliance modes (no technical data
leaves the machine there) and in the hosted web demo (``CHUDWARE_WEB_DEMO=1`` or
a tenancy cell), which has no credentials by design.

Dedupe: the body carries a stable fingerprint (last failing tool + its error
class, or the normalized title when nothing failed). An open issue with the
same fingerprint or title gets a comment instead of a new issue. At most
``MAX_PER_SESSION`` GitHub writes per agent session (process when unbound) so
a looping agent cannot spam the tracker.
"""
from __future__ import annotations

import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import threading
import uuid
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Any, Callable, Protocol

from services.outside_env import outside_env

REPO = "Chudware-Foundation/Chudware"
LABEL = "agent-report"
MAX_PER_SESSION = 5
TIMEOUT_S = 10.0     # per GitHub API request
GH_TIMEOUT_S = 30.0  # one-time `gh auth token` lookup (gh starts slowly on busy PCs)
_MAX_BODY_CHARS = 60000  # GitHub caps issue/comment bodies at 65536

_LOCK = threading.Lock()
_WRITES: dict[str, int] = {}             # session key -> GitHub writes made
_KNOWN: dict[str, tuple[int, str]] = {}  # fingerprint -> (issue number, url)
_NOT_NOW: set[str] = set()               # sessions whose user answered "Not now"
_LOGINS: dict[str, str] = {}             # backend token -> GitHub login ("" = unknown)

#: Answers of the consent question, and the ``github`` argument of the tool.
CONSENT_CHOICES = ("always", "once", "never")


def clear() -> None:
    """Drop rate-limit and fingerprint state (tests)."""
    with _LOCK:
        _WRITES.clear()
        _KNOWN.clear()
        _NOT_NOW.clear()
        _LOGINS.clear()
        _GH_TOKEN.clear()


# --------------------------------------------------------------------------- scrubbing

_SECRET_PATTERNS = (
    re.compile(r"\b(?:gh[pousr]_[A-Za-z0-9]{20,}|github_pat_[A-Za-z0-9_]{20,})"),
    re.compile(r"\bsk-(?:ant-)?[A-Za-z0-9_\-]{16,}"),
    re.compile(r"\bAIza[0-9A-Za-z_\-]{30,}"),
    re.compile(r"\b(?:AKIA|ASIA)[0-9A-Z]{16}\b"),
    re.compile(r"\bxox[abprs]-[A-Za-z0-9\-]{10,}"),
    re.compile(r"\beyJ[A-Za-z0-9_\-]{10,}\.[A-Za-z0-9_\-]{10,}\.[A-Za-z0-9_\-]{10,}"),
    re.compile(r"(?i)\b(bearer|basic)\s+[A-Za-z0-9._~+/=\-]{12,}"),
)
_SECRET_FIELD = re.compile(
    r"(?i)([\"']?[\w\-]*(?:api[_\-]?key|token|secret|password|passwd|authorization|"
    r"cookie|credential)[\"']?\s*[:=]\s*)([\"']?)[^\s\"',}]+")
_EMAIL = re.compile(r"[A-Za-z0-9._%+\-]+@[A-Za-z0-9.\-]+\.[A-Za-z]{2,}")


def scrub(text: str) -> str:
    """Strip credentials, e-mail addresses, the home directory and user name."""
    out = text
    for pattern in _SECRET_PATTERNS:
        out = pattern.sub("[redacted]", out)
    out = _SECRET_FIELD.sub(lambda m: f"{m.group(1)}{m.group(2)}[redacted]", out)
    out = _EMAIL.sub("[email]", out)
    home = str(Path.home())
    for variant in {home, home.replace("\\", "/"), home.replace("\\", "\\\\")}:
        if len(variant) > 3:
            out = re.sub(re.escape(variant), "~", out, flags=re.IGNORECASE)
    user = os.environ.get("USERNAME") or os.environ.get("USER") or ""
    if len(user) >= 3:
        out = re.sub(rf"(?i)(?<![A-Za-z0-9]){re.escape(user)}(?![A-Za-z0-9])", "[user]", out)
    return out


# --------------------------------------------------------------------------- report body

def fingerprint(title: str, failures: list[dict]) -> str:
    """Stable id for 'the same bug': last failing tool + error class, else the title."""
    if failures:
        last = failures[-1]
        error = str(last.get("error") or "").strip().splitlines()[0:1]
        error_class = error[0] if error else ""
        error_class = re.split(r"[:(]", error_class, maxsplit=1)[0]
        error_class = re.sub(r"[0-9a-f]{6,}|\d+", "#", error_class.lower()).strip()[:80]
        seed = f"{last.get('tool', '')}|{error_class}"
    else:
        seed = "title|" + re.sub(r"\s+", " ", title.strip().lower())
    return "cwfp" + hashlib.sha1(seed.encode("utf-8")).hexdigest()[:12]


def _version() -> str:
    """Chudware version/commit: CHUDWARE_VERSION, else this checkout's git describe."""
    env = os.environ.get("CHUDWARE_VERSION", "").strip()
    if env:
        return env
    repo = Path(__file__).resolve().parents[2]
    git = shutil.which("git")
    if git and (repo / ".git").exists():
        try:
            res = subprocess.run([git, "-C", str(repo), "describe", "--always", "--tags", "--dirty"],
                                 capture_output=True,
                                 encoding="utf-8", errors="replace", timeout=3, env=outside_env(), **_no_window())
            if res.returncode == 0 and res.stdout.strip():
                return res.stdout.strip()
        except (OSError, subprocess.SubprocessError):
            pass
    return "unknown"


def _model_id() -> str:
    """Model of the agent session making this host call, when one is bound."""
    try:
        from services.agent.online_turn import current_helper_runtime  # noqa: PLC0415
        return str(getattr(current_helper_runtime(), "model_id", "") or "")
    except Exception:  # noqa: BLE001
        return ""


def build_body(report_md: str, fp: str) -> str:
    model = _model_id()
    meta = [
        f"- **Chudware:** {_version()}",
        f"- **OS:** {platform.system()} {platform.release()} ({platform.machine()})",
    ]
    if model:
        meta.append(f"- **Model:** {model}")
    meta.append(f"- **Fingerprint:** `{fp}`")
    report = scrub(report_md)
    if len(report) > _MAX_BODY_CHARS:
        report = report[:_MAX_BODY_CHARS] + "\n\n… [report truncated]"
    return ("Filed automatically by the Chudware in-app agent (`submit_bug_report`).\n\n"
            + "\n".join(meta) + "\n\n" + report)


# --------------------------------------------------------------------------- backends

class Backend(Protocol):
    name: str

    def search(self, query: str) -> list[dict]: ...
    def create(self, title: str, body: str, labels: list[str]) -> dict: ...
    def comment(self, number: int, body: str) -> str: ...
    def ensure_label(self) -> None: ...
    def login(self) -> str: ...


def _no_window() -> dict[str, Any]:
    return {"creationflags": subprocess.CREATE_NO_WINDOW} if os.name == "nt" else {}


class RestBackend:
    """GitHub REST API. ``name`` says where the token came from (gh / token)."""

    api = "https://api.github.com"

    def __init__(self, token: str, name: str = "token"):
        self._token = token
        self.name = name

    def _req(self, method: str, path: str, payload: dict | None = None) -> Any:
        data = json.dumps(payload).encode("utf-8") if payload is not None else None
        req = urllib.request.Request(self.api + path, data=data, method=method, headers={
            "Authorization": f"Bearer {self._token}",
            "Accept": "application/vnd.github+json",
            "X-GitHub-Api-Version": "2022-11-28",
            "User-Agent": "chudware-bug-reporter",
            **({"Content-Type": "application/json"} if data is not None else {}),
        })
        try:
            with urllib.request.urlopen(req, timeout=TIMEOUT_S) as resp:  # noqa: S310
                raw = resp.read()
        except urllib.error.HTTPError as exc:
            raise RuntimeError(f"HTTP {exc.code} {exc.reason}") from None
        return json.loads(raw) if raw else {}

    def search(self, query: str) -> list[dict]:
        q = urllib.parse.quote(f"repo:{REPO} is:issue is:open {query}")
        items = self._req("GET", f"/search/issues?q={q}&per_page=10").get("items", [])
        return [{"number": i["number"], "title": i["title"], "url": i["html_url"]} for i in items]

    def create(self, title: str, body: str, labels: list[str]) -> dict:
        out = self._req("POST", f"/repos/{REPO}/issues",
                        {"title": title, "body": body, "labels": labels})
        return {"number": out["number"], "url": out["html_url"]}

    def comment(self, number: int, body: str) -> str:
        return self._req("POST", f"/repos/{REPO}/issues/{number}/comments",
                         {"body": body}).get("html_url", "")

    def ensure_label(self) -> None:
        self._req("POST", f"/repos/{REPO}/labels",
                  {"name": LABEL, "color": "5319E7",
                   "description": "Filed automatically by the Chudware in-app agent"})

    def login(self) -> str:
        """GitHub login the token belongs to (cached per process, "" if unknown)."""
        with _LOCK:
            if self._token in _LOGINS:
                return _LOGINS[self._token]
        try:
            login = str(self._req("GET", "/user").get("login") or "")
        except Exception:  # noqa: BLE001 - the question then names no account
            login = ""
        with _LOCK:
            _LOGINS[self._token] = login
        return login


_GH_TOKEN: list[str] = []  # [] = not looked up yet; [""] = no gh login (per process)


def _gh_login_token() -> str:
    """Token of the user's existing ``gh`` login, looked up once per process.

    ``gh auth token`` reads the local keyring (no network). gh can take many
    seconds to start on a busy machine, so the token is fetched once and every
    request then goes straight to the REST API; it is kept in memory only.
    """
    with _LOCK:
        if _GH_TOKEN:
            return _GH_TOKEN[0]
    token = ""
    gh = shutil.which("gh")
    if gh:
        try:
            res = subprocess.run([gh, "auth", "token", "--hostname", "github.com"],
                                 capture_output=True,
                                 encoding="utf-8", errors="replace", stdin=subprocess.DEVNULL,
                                 timeout=GH_TIMEOUT_S, env=outside_env(), **_no_window())
            if res.returncode == 0:
                token = res.stdout.strip()
        except (OSError, subprocess.SubprocessError):
            pass
    with _LOCK:
        _GH_TOKEN[:] = [token]
    return token


def resolve_backend() -> Backend | None:
    """First available credential, or None (local-only).

    Order: ``CHUDWARE_GITHUB_TOKEN``, the user's ``gh`` login, ``GITHUB_TOKEN``.
    """
    token = os.environ.get("CHUDWARE_GITHUB_TOKEN", "").strip()
    if token:
        return RestBackend(token, "token")
    token = _gh_login_token()
    if token:
        return RestBackend(token, "gh")
    token = os.environ.get("GITHUB_TOKEN", "").strip()
    return RestBackend(token, "token") if token else None


# --------------------------------------------------------------------------- publish

def _skip_reason() -> str | None:
    from services.agent import config as cfg_mod  # noqa: PLC0415
    from services.agent.request_context import in_cell  # noqa: PLC0415

    if os.environ.get("CHUDWARE_WEB_DEMO") == "1" or in_cell():
        return "web_demo"
    cfg = cfg_mod.load_config()
    if cfg_mod.bug_reports_github_mode(cfg) == "never":
        return "disabled"
    if cfg_mod.local_only_enabled(cfg):
        return "local_only"
    return None


def _session_key() -> str:
    try:
        from services.agent.online_turn import current_tool_session_id  # noqa: PLC0415
        return current_tool_session_id() or "process"
    except Exception:  # noqa: BLE001
        return "process"


def _find_open(backend: Backend, fp: str, title: str) -> tuple[int, str] | None:
    for hit in backend.search(f"{fp} in:body"):  # one search token, no hyphens
        return int(hit["number"]), str(hit["url"])
    wanted = title.strip().lower()
    quoted = title.replace('"', " ")
    for hit in backend.search(f'"{quoted}" in:title'):
        if str(hit.get("title", "")).strip().lower() == wanted:
            return int(hit["number"]), str(hit["url"])
    return None


def _consent_question(login: str) -> dict:
    """The one-time question card (contracts/interaction.md batch envelope)."""
    account = f" as @{login}" if login else " under your GitHub account"
    return {
        "schema": "aicad.interaction/1",
        "batch_id": "bugreport-github-" + uuid.uuid4().hex[:12],
        "scope": "run",
        "blocking": True,
        "questions": [{
            "id": "bug_report_github",
            "kind": "choice",
            "prompt": f"File this bug report publicly on github.com/{REPO}{account}?",
            "why": ("The issue shows the report's title, summary and recent tool errors; "
                    "tokens, e-mail addresses and your home folder are removed. The report "
                    "is saved in Documents/Chudware/Bug-Reports/ either way. Change this "
                    "later in Settings > AI > Tools > Bug reports."),
            "options": [
                {"value": "always", "label": "Always - file this and future reports"},
                {"value": "not_now", "label": "Not now - keep this one local"},
                {"value": "never", "label": "Never - keep bug reports local"},
            ],
            "suggested": "not_now",
            "required": True,
        }],
    }


def _ask_consent(ask: Callable[[dict], Any], login: str) -> tuple[str, str | None]:
    """Show the consent card; ``(choice, user_reply)``, choice in always/never/not_now."""
    resolution = ask(_consent_question(login))
    source = getattr(resolution, "source", "")
    if source == "user":
        value = (getattr(resolution, "answers", None) or {}).get("bug_report_github")
        if isinstance(value, dict):
            value = value.get("value")
        value = str(value or "").strip().lower()
        return (value if value in ("always", "never") else "not_now"), None
    if source == "reply":
        # A typed chat reply answers the card; only an explicit word changes the setting.
        reply = str(getattr(resolution, "reply", "") or "")
        words = set(re.findall(r"[a-z]+", reply.lower()))
        choice = ("never" if "never" in words else
                  "always" if "always" in words else "not_now")
        return choice, reply
    return "not_now", None  # dismissed, or the run was stopped


def _consent(consent: str, ask: Callable[[dict], Any] | None, backend: Backend,
             session: str) -> dict | None:
    """Resolve an unset setting; None = go ahead and file, else the local-only result."""
    login = ""
    try:
        login = backend.login()
    except Exception:  # noqa: BLE001
        pass
    account = {"account": login} if login else {}
    if callable(ask):
        with _LOCK:
            if session in _NOT_NOW:
                return {"ok": False, "reason": "not_now"}
        choice, reply = _ask_consent(ask, login)
        extra = {"user_reply": reply} if reply else {}
        if choice == "never":
            _persist(False)
            return {"ok": False, "reason": "declined", "saved": "never", **extra}
        if choice == "not_now":
            with _LOCK:
                _NOT_NOW.add(session)
            return {"ok": False, "reason": "not_now", **extra}
        _persist(True)
        return None
    consent = (consent or "").strip().lower()
    if consent == "always":
        _persist(True)
        return None
    if consent == "once":
        return None
    if consent == "never":
        _persist(False)
        return {"ok": False, "reason": "declined", "saved": "never"}
    return {"ok": False, "reason": "needs_consent", "repo": REPO, **account,
            "ask_user": (f"Ask the user whether to file bug reports publicly on "
                         f"github.com/{REPO}" + (f" as @{login}" if login else "")
                         + " (always / just this one / never), then call "
                         "submit_bug_report again with the same title and "
                         "github=\"always\", \"once\" or \"never\". Do not choose "
                         "for them.")}


def _persist(always: bool) -> None:
    from services.agent import config as cfg_mod  # noqa: PLC0415
    cfg_mod.set_bug_reports_github(always)


def publish(title: str, report_md: str, failures: list[dict], *, consent: str = "",
            ask: Callable[[dict], Any] | None = None) -> dict:
    """File (or comment on) the GitHub issue for one report. Never raises.

    With ``agent.bug_reports_github`` unset, *ask* (the in-app question card,
    ``ask_human``) asks the user; without it *consent* (``always`` / ``once`` /
    ``never``, the tool's ``github`` argument) decides, and with neither nothing
    is posted (``needs_consent``).
    """
    try:
        reason = _skip_reason()
        if reason:
            return {"ok": False, "reason": reason}
        session = _session_key()
        with _LOCK:
            if _WRITES.get(session, 0) >= MAX_PER_SESSION:
                return {"ok": False, "reason": "rate_limited",
                        "limit": MAX_PER_SESSION}
        backend = resolve_backend()
        if backend is None:
            return {"ok": False, "reason": "no_credentials"}
        from services.agent import config as cfg_mod  # noqa: PLC0415
        if cfg_mod.bug_reports_github_mode(cfg_mod.load_config()) == "ask":
            refused = _consent(consent, ask, backend, session)
            if refused is not None:
                return refused
        with _LOCK:
            if _WRITES.get(session, 0) >= MAX_PER_SESSION:
                return {"ok": False, "reason": "rate_limited",
                        "limit": MAX_PER_SESSION}
            # Reserve the slot before the network call so parallel calls cannot overshoot.
            _WRITES[session] = _WRITES.get(session, 0) + 1
        return _publish_with(backend, scrub(title.strip())[:200], report_md, failures, session)
    except Exception as exc:  # noqa: BLE001 — GitHub never fails the tool
        return {"ok": False, "reason": f"error: {scrub(str(exc))[:300]}"}


def _create_labelled(backend: Backend, title: str, body: str) -> dict:
    """Create with the label; add a missing label once, else file it unlabelled."""
    try:
        return backend.create(title, body, [LABEL])
    except Exception:  # noqa: BLE001 — label missing, or no triage rights on the repo
        pass
    try:
        backend.ensure_label()
        return backend.create(title, body, [LABEL])
    except Exception:  # noqa: BLE001
        return backend.create(title, body, [])


def _publish_with(backend: Backend, title: str, report_md: str, failures: list[dict],
                  session: str) -> dict:
    fp = fingerprint(title, failures)
    body = build_body(report_md, fp)
    try:
        with _LOCK:
            known = _KNOWN.get(fp)
        existing = known or _find_open(backend, fp, title)
        if existing:
            number, url = existing
            comment_url = backend.comment(number, "Seen again.\n\n" + body)
            with _LOCK:
                _KNOWN[fp] = (number, url)
            return {"ok": True, "action": "commented", "issue": number, "url": url,
                    "comment_url": comment_url, "via": backend.name}
        created = _create_labelled(backend, title, body)
        with _LOCK:
            _KNOWN[fp] = (int(created["number"]), str(created["url"]))
        return {"ok": True, "action": "created", "issue": int(created["number"]),
                "url": str(created["url"]), "via": backend.name}
    except Exception as exc:  # noqa: BLE001
        with _LOCK:
            _WRITES[session] = max(0, _WRITES.get(session, 0) - 1)
        return {"ok": False, "reason": f"github_error: {scrub(str(exc))[:300]}",
                "via": backend.name}

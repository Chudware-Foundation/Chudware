"""test_bugreport_tools.py — submit_bug_report (Settings → AI → Tools).

Offline discipline: no live model, no real config.json — config comes from a
monkeypatched ``services.paths.CONFIG`` and reports land in tmp_path via
``CHUDWARE_BUG_REPORTS_DIR``.
"""
from __future__ import annotations

import json

import pytest

from services import paths
from services.agent import bugreport_context as brc
from services.mcp import tool_registry as reg
from services.mcp.bugreport_tools import register_bugreport_tools


class _FakeMcp:
    def __init__(self):
        self.tools = {}

    def tool(self, *a, **k):
        def deco(fn):
            self.tools[fn.__name__] = fn
            return fn
        return deco


@pytest.fixture()
def env(tmp_path, monkeypatch):
    """Isolated config + report dir; yields (config_path, report_dir)."""
    brc.clear()
    report_dir = tmp_path / "Bug-Reports"
    monkeypatch.setenv("CHUDWARE_BUG_REPORTS_DIR", str(report_dir))
    cfg = tmp_path / "config.json"
    monkeypatch.setattr(paths, "CONFIG", cfg)
    yield cfg, report_dir
    brc.clear()


def _write_cfg(cfg_path, enabled):
    cfg_path.write_text(json.dumps({"agent": {"bug_reports": enabled}}),
                        encoding="utf-8")


def _tool():
    m = _FakeMcp()
    register_bugreport_tools(reg.view(m, "workspace"))
    return m.tools["submit_bug_report"]


def test_risk_is_write_not_external():
    """The submit_ prefix auto-classifies EXTERNAL (network egress) — the
    report is a LOCAL file, so the registry override must hold, else
    offline/local-only policies refuse the tool."""
    assert reg.classify_risk("submit_bug_report") == reg.RISK_WRITE


def test_files_report_with_context_when_enabled(env):
    cfg, report_dir = env
    _write_cfg(cfg, True)
    brc.record_failure(
        "add_features", {"ops": [{"op": "add_feature", "feature": {"type": "sketch"}}]},
        {"ok": False, "error": "features[0]{f1}.params.entities[0].type: "
                               "not a sketch entity type"},
        run_id="r_test", actor="general_agent")

    out = _tool()(title="add_features rejects sketch entities",
                  summary="First-call validation failure on a documented shape.")
    assert out["ok"] is True, out
    path = report_dir / (out["path"].rsplit("/", 1)[-1])
    assert path.exists()
    text = path.read_text(encoding="utf-8")
    assert "# Bug report: add_features rejects sketch entities" in text
    assert "First-call validation failure" in text
    # auto-captured failure context embedded
    assert "add_features" in text
    assert "not a sketch entity type" in text
    assert "r_test" in text
    assert out["failures_included"] == 1


def test_refuses_when_disabled_and_writes_nothing(env):
    cfg, report_dir = env
    _write_cfg(cfg, False)
    out = _tool()(title="x", summary="y")
    assert out["ok"] is False and out["reason"] == "disabled"
    assert not report_dir.exists()


def test_default_is_enabled_without_config(env):
    _cfg, report_dir = env  # no config.json written at all
    out = _tool()(title="default on", summary="no config file present")
    assert out["ok"] is True, out
    assert list(report_dir.glob("*.md"))


def test_duplicate_title_dedupes_within_session(env):
    cfg, _report_dir = env
    _write_cfg(cfg, True)
    tool = _tool()
    first = tool(title="same bug", summary="first")
    second = tool(title="same bug", summary="again")
    assert first["ok"] is True and second["ok"] is True
    assert second.get("duplicate") is True
    assert second["path"] == first["path"]


def test_missing_title_or_summary_is_a_teaching_error(env):
    cfg, report_dir = env
    _write_cfg(cfg, True)
    tool = _tool()
    out = tool(title="", summary="y")
    assert out["ok"] is False and out["reason"] == "missing_title"
    out = tool(title="x", summary="  ")
    assert out["ok"] is False and out["reason"] == "missing_summary"
    assert not report_dir.exists()


def test_turn_failure_lands_in_the_report_context(tmp_path, monkeypatch):
    """A failing tool call inside run_turn is captured into the ring
    submit_bug_report embeds — this is the wiring that makes reports useful
    without the model pasting payloads."""
    from services.agent import agent_turn as at

    brc.clear()
    monkeypatch.setenv("CHUDWARE_BUG_REPORTS_DIR", str(tmp_path / "Bug-Reports"))
    monkeypatch.setattr(paths, "CONFIG", tmp_path / "config.json")

    class _ScriptedProvider:
        name = "scripted"

        def __init__(self, replies):
            self._replies = list(replies)

        def complete(self, system, messages, max_tokens=8000):
            return self._replies.pop(0) if self._replies else "no more"

    def _dispatch(tool, args):
        return {"ok": False, "error": "boom: document failed validation"}

    p = _ScriptedProvider([
        '```json\n{"tool":"flaky_tool","args":{"a":1}}\n```',
        '```json\n{"status":"done","summary":"gave up","outputs":{}}\n```',
    ])
    at.run_turn(
        "do the thing",
        p,
        allowed_tools=["flaky_tool"],
        max_tool_calls=4,
        tool_dispatch=_dispatch,
        actor="general_agent",
        run_id="r_brc",
    )
    failures = [f for f in brc.recent_failures() if f["tool"] == "flaky_tool"]
    assert failures, "failed call was not captured for the bug-report context"
    assert "boom" in failures[0]["error"]
    assert failures[0].get("run_id") == "r_brc"
    assert failures[0].get("actor") == "general_agent"
    brc.clear()


@pytest.mark.parametrize("lane", ["offline", "omp"])
def test_linear_turn_advertises_the_tool_only_when_enabled(tmp_path, monkeypatch, lane):
    """Both role paths honor the report toggle without relying on tool defaults."""
    from services.agent import agent_turn as at
    from services.agent import mission_dispatch as md

    cfg = tmp_path / "config.json"
    monkeypatch.setattr(paths, "CONFIG", cfg)
    captured = {}

    class _Res:
        success = True
        stop_reason = "confirmed"
        result = {"calls": []}

    def _fake_run_turn(*a, **k):
        captured.update(k)
        return _Res()

    monkeypatch.setattr(at, "run_turn", _fake_run_turn)

    def advertised_tools():
        if lane == "offline":
            md.run_linear_role_turn("build me a bracket", "general_agent", provider=object())
            return captured["allowed_tools"]
        from services.agent.omp_roles import _assemble_role_runtime
        from services.agent.roles import load_role

        _, allowed, _, _, _ = _assemble_role_runtime(
            load_role("general_agent"), "general_agent", "bug-report-turn", "",
            {}, None, None, None,
        )
        return allowed

    _write_cfg(cfg, True)
    allowed = advertised_tools()
    assert "submit_bug_report" in allowed

    _write_cfg(cfg, False)
    allowed = advertised_tools()
    assert "submit_bug_report" not in allowed


# --------------------------------------------------------------------------- GitHub filing
# A fake backend stands in for gh / the REST API: no test ever reaches GitHub.

from services.agent import bugreport_github as bgh  # noqa: E402


class _FakeBackend:
    name = "fake"

    def __init__(self):
        self.existing = []  # [{number,title,url,body}]
        self.created, self.comments, self.queries = [], [], []
        self.label_made = False
        self.fail_label = False
        self.fail_all = False

    def search(self, query):
        self.queries.append(query)
        if self.fail_all:
            raise RuntimeError("HTTP 503 Service Unavailable")
        term = query.split(" in:")[0].strip('"').lower()
        field = "body" if query.endswith("in:body") else "title"
        return [i for i in self.existing if term in i[field].lower()]

    def create(self, title, body, labels):
        if labels and self.fail_label and not self.label_made:
            raise RuntimeError("could not add label: 'agent-report' not found")
        n = 100 + len(self.created)
        issue = {"number": n, "title": title, "body": body, "labels": labels,
                 "url": f"https://github.com/{bgh.REPO}/issues/{n}"}
        self.created.append(issue)
        return {"number": n, "url": issue["url"]}

    def comment(self, number, body):
        self.comments.append((number, body))
        return f"https://github.com/{bgh.REPO}/issues/{number}#issuecomment-1"

    def ensure_label(self):
        self.label_made = True


@pytest.fixture()
def gh(env, monkeypatch):
    """GitHub filing switched on with a fake backend; yields it."""
    monkeypatch.setenv("CHUDWARE_BUG_REPORTS_GITHUB", "1")
    monkeypatch.delenv("CHUDWARE_WEB_DEMO", raising=False)
    fake = _FakeBackend()
    monkeypatch.setattr(bgh, "resolve_backend", lambda: fake)
    yield fake


def _fail(tool="add_features", error="engine error: revolve 17 failed (a1b2c3d4)"):
    brc.record_failure(tool, {"doc_id": "d1"}, {"ok": False, "error": error})


def test_github_creates_labelled_issue_and_returns_url(gh):
    _fail()
    out = _tool()(title="revolve fails on valid sketch", summary="valid call, kernel error")
    assert out["ok"] is True and out["path"]
    g = out["github"]
    assert g["ok"] is True and g["action"] == "created", g
    assert g["url"] == f"https://github.com/{bgh.REPO}/issues/100"
    assert g["url"] in out["note"]
    issue = gh.created[0]
    assert issue["labels"] == ["agent-report"]
    assert issue["title"] == "revolve fails on valid sketch"
    body = issue["body"]
    assert "**Chudware:**" in body and "**OS:**" in body
    assert "# Bug report: revolve fails on valid sketch" in body
    assert "revolve 17 failed" in body
    assert f"`{bgh.fingerprint('x', brc.recent_failures())}`" in body


def test_github_dedupes_open_issue_to_a_comment(gh):
    _fail()
    fp = bgh.fingerprint("anything", brc.recent_failures())
    gh.existing.append({"number": 7, "title": "older report",
                        "url": f"https://github.com/{bgh.REPO}/issues/7",
                        "body": f"... `{fp}` ..."})
    out = _tool()(title="revolve broken again", summary="same failure")
    g = out["github"]
    assert g["ok"] is True and g["action"] == "commented" and g["issue"] == 7, g
    assert not gh.created and gh.comments[0][0] == 7
    assert gh.queries[0] == f"{fp} in:body"


def test_github_dedupes_same_title_and_same_fingerprint_in_session(gh):
    tool = _tool()
    first = tool(title="Loft Twists Profiles", summary="a")
    assert first["github"]["action"] == "created"
    # Same title on the tracker (case-insensitive) → comment, not a second issue.
    brc._FILED.clear()  # bypass the local same-title short-circuit
    bgh._KNOWN.clear()  # force the tracker search path
    gh.existing.append({**gh.created[0], "body": ""})
    again = tool(title="loft twists profiles", summary="b")
    assert again["github"]["action"] == "commented", again
    # Same failure fingerprint under a new title → the in-process map comments.
    _fail()
    a = tool(title="title one", summary="x")
    b = tool(title="title two", summary="y")
    assert a["github"]["action"] == "created"
    assert b["github"]["action"] == "commented"
    assert b["github"]["issue"] == a["github"]["issue"]
    assert len(gh.created) == 2


def test_github_rate_limit_per_session(gh):
    tool = _tool()
    n = bgh.MAX_PER_SESSION
    results = [tool(title=f"distinct bug {i}", summary="s") for i in range(n + 2)]
    assert [r["github"]["ok"] for r in results] == [True] * n + [False, False]
    assert results[-1]["github"]["reason"] == "rate_limited"
    assert all(r["ok"] for r in results)  # local records are always written
    assert len(gh.created) == n


def test_github_no_credentials_falls_back_to_local(env, monkeypatch):
    monkeypatch.setenv("CHUDWARE_BUG_REPORTS_GITHUB", "1")
    monkeypatch.delenv("CHUDWARE_WEB_DEMO", raising=False)
    for var in ("CHUDWARE_GITHUB_TOKEN", "GITHUB_TOKEN"):
        monkeypatch.delenv(var, raising=False)
    monkeypatch.setattr(bgh.shutil, "which", lambda *_a, **_k: None)
    out = _tool()(title="no creds", summary="s")
    assert out["ok"] is True and out["path"]
    assert out["github"] == {"ok": False, "reason": "no_credentials"}
    assert "not sent to GitHub: no_credentials" in out["note"]


def test_github_token_env_selects_rest_backend(monkeypatch):
    monkeypatch.setenv("CHUDWARE_GITHUB_TOKEN", "t0ken")
    assert isinstance(bgh.resolve_backend(), bgh.RestBackend)


def _cfg(cfg, data):
    cfg.write_text(json.dumps(data), encoding="utf-8")


def test_github_filing_is_off_unless_turned_on(env, monkeypatch):
    """Filing posts a public issue under the user's GitHub login: never by default."""
    monkeypatch.delenv("CHUDWARE_BUG_REPORTS_GITHUB", raising=False)
    monkeypatch.delenv("CHUDWARE_WEB_DEMO", raising=False)
    fake = _FakeBackend()
    monkeypatch.setattr(bgh, "resolve_backend", lambda: fake)
    out = _tool()(title="default", summary="s")
    assert out["ok"] is True and out["path"]
    assert out["github"] == {"ok": False, "reason": "disabled"}
    assert not fake.created and not fake.queries
    cfg, _ = env
    _cfg(cfg, {"agent": {"bug_reports_github": True}})
    monkeypatch.setenv("CHUDWARE_BUG_REPORTS_GITHUB", "0")
    assert _tool()(title="env wins", summary="s")["github"] == {"ok": False, "reason": "disabled"}


@pytest.mark.parametrize("setup,reason", [
    (lambda mp, cfg: mp.setenv("CHUDWARE_WEB_DEMO", "1"), "web_demo"),
    (lambda mp, cfg: mp.setenv("CHUDWARE_BUG_REPORTS_GITHUB", "0"), "disabled"),
    (lambda mp, cfg: (mp.delenv("CHUDWARE_BUG_REPORTS_GITHUB"),
                      _cfg(cfg, {"agent": {"bug_reports_github": False}})), "disabled"),
    (lambda mp, cfg: _cfg(cfg, {"offline_mode": True}), "offline_mode"),
    (lambda mp, cfg: _cfg(cfg, {"compliance_mode": "redact"}), "offline_mode"),
])
def test_github_skipped_stays_local(gh, env, monkeypatch, setup, reason):
    cfg, _ = env
    setup(monkeypatch, cfg)
    out = _tool()(title="skip me", summary="s")
    assert out["ok"] is True and out["path"]
    assert out["github"] == {"ok": False, "reason": reason}
    assert not gh.created and not gh.queries


def test_github_failure_never_fails_the_tool(gh):
    gh.fail_all = True
    out = _tool()(title="network down", summary="s")
    assert out["ok"] is True and out["path"]
    assert out["github"]["ok"] is False
    assert out["github"]["reason"].startswith("github_error: HTTP 503")
    # A failed attempt does not use up the session's rate limit.
    assert bgh._WRITES.get("process", 0) == 0


def test_github_adds_missing_label_once(gh):
    gh.fail_label = True
    out = _tool()(title="label missing", summary="s")
    assert out["github"]["ok"] is True
    assert gh.label_made and gh.created[0]["labels"] == ["agent-report"]


def test_github_body_is_scrubbed(gh):
    home = str(bgh.Path.home())
    secrets = ["ghp_" + "A" * 36, "sk-ant-api03-" + "b" * 30, "someone@example.com",
               "AKIA" + "Q" * 16]
    _fail(tool="import_part",
          error=f"cannot read {home}/Desktop/x.step; Authorization: Bearer {'z' * 40}")
    out = _tool()(title="import fails", summary=f"key {secrets[0]} and {secrets[1]}",
                  context=f'mail {secrets[2]} aws {secrets[3]} {{"api_key": "plainsecret123"}}')
    body = gh.created[0]["body"]
    for s in secrets + ["z" * 40, "plainsecret123", home]:
        assert s not in body, s
    assert "~/Desktop/x.step" in body
    assert "[redacted]" in body and "[email]" in body
    # The local record keeps the report as written (it never leaves the machine).
    local = bgh.Path(out["path"]).read_text(encoding="utf-8")
    assert secrets[0] in local


def test_gh_login_token_is_looked_up_once(monkeypatch):
    calls = []

    class _Res:
        returncode, stdout, stderr = 0, "gho_fromkeyring\n", ""

    def fake_run(argv, **kw):
        calls.append((argv, kw.get("timeout")))
        return _Res()

    for var in ("CHUDWARE_GITHUB_TOKEN", "GITHUB_TOKEN"):
        monkeypatch.delenv(var, raising=False)
    bgh.clear()
    monkeypatch.setattr(bgh.shutil, "which", lambda *_a, **_k: "gh")
    monkeypatch.setattr(bgh.subprocess, "run", fake_run)
    first, second = bgh.resolve_backend(), bgh.resolve_backend()
    assert first.name == second.name == "gh"
    assert first._token == "gho_fromkeyring"
    assert calls == [(["gh", "auth", "token", "--hostname", "github.com"], bgh.GH_TIMEOUT_S)]
    bgh.clear()


def test_rest_backend_requests(monkeypatch):
    sent = []

    class _Resp:
        def __init__(self, payload):
            self.payload = payload

        def __enter__(self):
            return self

        def __exit__(self, *a):
            return False

        def read(self):
            return json.dumps(self.payload).encode()

    def fake_urlopen(req, timeout=None):
        sent.append((req.get_method(), req.full_url, req.data, timeout,
                     req.get_header("Authorization")))
        if req.full_url.endswith("/comments"):
            return _Resp({"html_url": "https://github.com/x/issues/3#issuecomment-9"})
        if "/search/issues" in req.full_url:
            return _Resp({"items": [{"number": 3, "title": "t", "html_url": "u"}]})
        return _Resp({"number": 42, "html_url": f"https://github.com/{bgh.REPO}/issues/42"})

    monkeypatch.setattr(bgh.urllib.request, "urlopen", fake_urlopen)
    be = bgh.RestBackend("tok", "gh")
    assert be.create("T", "BODY", ["agent-report"]) == {
        "number": 42, "url": f"https://github.com/{bgh.REPO}/issues/42"}
    method, url, data, timeout, auth = sent[-1]
    assert method == "POST" and url.endswith(f"/repos/{bgh.REPO}/issues")
    assert json.loads(data) == {"title": "T", "body": "BODY", "labels": ["agent-report"]}
    assert timeout == bgh.TIMEOUT_S and auth == "Bearer tok"
    assert be.search("cwfpabc in:body") == [{"number": 3, "title": "t", "url": "u"}]
    assert "is%3Aopen" in sent[-1][1] and "repo%3AHunter-124/Chudware" in sent[-1][1]
    assert be.comment(3, "again").endswith("#issuecomment-9")

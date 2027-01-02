"""Deterministic tests for the GrabCAD adapter: search cards, file list and download.

The search fixture below is a VERBATIM slice of a real GrabCAD library-results page
fetched live 2026-07-07 from https://grabcad.com/library?query=gear. It is a
byte-for-byte contiguous span through a real card boundary: the first card's
`modelLink` anchor + wrapped `previewImage` img, its real `</a>` close, and the
start of the *second* card's `modelLink` anchor + img. The tab/newline
whitespace GrabCAD emits (AngularJS-rendered) is preserved exactly. Only the
tail of the second card is truncated (mid-card) — everything present is
verbatim. This locks the parser to the real live DOM, not a speculative fixture.

Like the rest of the adapter suite, no Playwright / no network: we monkeypatch
`services.browser.session.browser_fetch` (which the adapter calls positionally
as `browser_fetch(url, site)`). The web API replies follow real ones read on 2027-01-01.
"""
from __future__ import annotations

import importlib
import zipfile
from pathlib import Path

import pytest


# --- VERBATIM contiguous real slice from the 2026-07-07 grabcad.html capture ------
GRABCAD_REAL_CARDS = (
    '<a href="/library/gear-fidget-assembly-2" class="modelLink">\n'
    '\t\t\t\t\t\t\t<img class="previewImage" '
    'ng-src="https://grabcad.com/screenshots/pics/5d30fa0808ec8d8a6c668fc53e070956/card.jpg" '
    'err-src="https://grabcad.com/screenshots/pics/missing_small.png" '
    'alt="Gear Fidget assembly" '
    'src="https://grabcad.com/screenshots/pics/5d30fa0808ec8d8a6c668fc53e070956/card.jpg" '
    'style="display: block;">\n'
    '\t\t\t\t\t\t</a>\n'
    '\t\t\t\t\t\t<div class="actions">\n'
    '\t\t\t\t\t\t\t<a href="/library/gear-fidget-assembly-2" class="modelCreated">\n'
    '\t\t\t\t\t\t\t\t<span class="ng-binding">July 7th, 2026</span>\n'
    '\t\t\t\t\t\t\t</a>\n'
    '\t\t\t\t\t\t</div>\n'
    '\t\t\t\t\t\t<div class="modelName text-bold">'
    '<a href="/library/gear-fidget-assembly-2">'
    '<span class="name ng-binding">Gear Fidget assembly</span></a></div>\n'
    '\t\t\t\t\t\t<a href="/library/gear-wheel-30" class="modelLink">\n'
    '\t\t\t\t\t\t\t<img class="previewImage" '
    'ng-src="https://grabcad.com/screenshots/pics/4e345b393baa7f201655845a8fb33145/card.jpg" '
    'err-src="https://grabcad.com/screenshots/pics/missing_small.png" '
    'alt="Gear wheel" '
    'src="https://grabcad.com/screenshots/pics/4e345b393baa7f201655845a8fb33145/card.jpg" '
    'style="display: block;">\n'
    '\t\t\t\t\t\t</a>\n'
)


@pytest.fixture()
def grabcad_mod(tmp_path, monkeypatch):
    monkeypatch.setenv("APPDATA", str(tmp_path))
    from services import paths as engine_paths
    importlib.reload(engine_paths)
    from services.browser import profiles, session
    importlib.reload(profiles)
    importlib.reload(session)
    from services.browser import adapters as adapters_pkg
    importlib.reload(adapters_pkg)
    from services.browser.adapters import grabcad
    importlib.reload(grabcad)
    yield grabcad, session
    monkeypatch.delenv("APPDATA", raising=False)
    importlib.reload(engine_paths)


def test_search_parses_real_modellink_cards(grabcad_mod, monkeypatch):
    grabcad, session = grabcad_mod
    monkeypatch.setattr(
        session, "browser_fetch",
        lambda url, site: {"ok": True, "content": GRABCAD_REAL_CARDS})

    hits = grabcad.ADAPTER.search("gear")

    assert len(hits) == 2
    assert hits[0]["title"] == "Gear Fidget assembly"
    assert hits[0]["url"] == "https://grabcad.com/library/gear-fidget-assembly-2"
    assert hits[0]["site"] == "grabcad"
    assert hits[0]["kind"] == "model"
    assert hits[0]["thumbnail"] == (
        "https://grabcad.com/screenshots/pics/5d30fa0808ec8d8a6c668fc53e070956/card.jpg")
    assert hits[0]["model"]["available"] is True and hits[0]["price"] is None
    assert hits[1]["title"] == "Gear wheel"
    assert hits[1]["url"] == "https://grabcad.com/library/gear-wheel-30"


def test_search_dedupes_and_skips_upload_link(grabcad_mod, monkeypatch):
    # Duplicate href + the /library/new upload utility link must be dropped.
    # /library/new given a modelLink class on purpose so it passes the regex's
    # class gate and must be dropped by the explicit href == "/library/new" guard
    # (not merely by lacking the class).
    html = (
        GRABCAD_REAL_CARDS
        + '<a href="/library/new" class="modelLink">'
        '<img class="previewImage" alt="Upload your model"></a>'
        + '<a href="/library/gear-wheel-30" class="modelLink">'
        '<img class="previewImage" alt="Gear wheel"></a>'
    )
    grabcad, session = grabcad_mod
    monkeypatch.setattr(
        session, "browser_fetch", lambda url, site: {"ok": True, "content": html})

    hits = grabcad.ADAPTER.search("gear")

    urls = [h["url"] for h in hits]
    assert len(hits) == 2  # dupe collapsed, /library/new excluded
    assert "https://grabcad.com/library/new" not in urls
    assert urls.count("https://grabcad.com/library/gear-wheel-30") == 1


def test_search_propagates_fetch_failure(grabcad_mod, monkeypatch):
    grabcad, session = grabcad_mod
    monkeypatch.setattr(
        session, "browser_fetch",
        lambda url, site: {"ok": False, "reason": "no_profile", "hint": "x"})

    hits = grabcad.ADAPTER.search("gear")
    assert hits[0]["reason"] == "no_profile" and hits[0]["hint"] == "x"
    assert hits[0]["site"] == "grabcad" and hits[0]["op"] == "search"


STEP = b"ISO-10303-21;\nHEADER;\nENDSEC;\nEND-ISO-10303-21;\n"
IGES = b" " * 72 + b"S0000001\n"
MODEL = "https://grabcad.com/library/widget-1"


def _search_page(monkeypatch, session, html):
    monkeypatch.setattr(session, "browser_fetch", lambda *_: {"ok": True, "content": html})


def _downloads_at(monkeypatch, tmp_path):
    from services.browser import adapters
    # Reload removes dynamic path overrides before monkeypatch teardown.
    monkeypatch.setitem(vars(adapters.paths), "BROWSER_DOWNLOADS", tmp_path / "downloads")


def test_search_encodes_query_and_rejects_placeholder(grabcad_mod, monkeypatch):
    grabcad, session = grabcad_mod
    seen = []
    monkeypatch.setattr(session, "browser_fetch", lambda url, site: (
        seen.append(url) or {"ok": True, "content": (
            '<a class="modelLink" href="/library/part-1"><img alt="Part" '
            'src="/screenshots/pics/missing_small.png" class="previewImage"></a>')}))
    hit = grabcad.ADAPTER.search("gear A&B #1/2")[0]
    assert "A%26B+%231%2F2" in seen[0]
    assert hit["kind"] == "model" and hit["thumbnail"] is None


@pytest.mark.parametrize("page, reason", [
    ("<html>unrecognized layout</html>", "parse_failed"),
    ('<form class="login-form">Log in to GrabCAD</form>', "login_required"),
    ('<div class="g-recaptcha"></div>', "captcha"),
])
def test_search_reports_page_failures(grabcad_mod, monkeypatch, page, reason):
    grabcad, session = grabcad_mod
    _search_page(monkeypatch, session, page)
    failure = grabcad.ADAPTER.search("part")[0]
    assert failure["ok"] is False and failure["reason"] == reason
    assert failure["site"] == "grabcad" and failure["op"] == "search"


EMPTY = '<div ng-show="!loading &amp;&amp; hasNoModels()" class="">No CAD models found :(</div>'


def test_search_asks_for_solid_models_first(grabcad_mod, monkeypatch):
    grabcad, session = grabcad_mod
    seen = []
    monkeypatch.setattr(session, "browser_fetch", lambda url, site: (
        seen.append(url) or {"ok": True, "content": GRABCAD_REAL_CARDS}))
    hits = grabcad.ADAPTER.search("gear")
    assert len(seen) == 1 and "softwares=step-slash-iges" in seen[0] and "sort=most_downloaded" in seen[0]
    assert all(hit["model"] == {"available": True, "formats": ["STEP or IGES"]} for hit in hits)


def test_search_without_a_solid_shows_other_formats(grabcad_mod, monkeypatch):
    grabcad, session = grabcad_mod
    monkeypatch.setattr(session, "browser_fetch", lambda url, site: {
        "ok": True, "content": EMPTY if "softwares=" in url else GRABCAD_REAL_CARDS})
    hits = grabcad.ADAPTER.search("gear")
    assert len(hits) == 2 and hits[0]["model"] == {"available": None, "formats": []}


def test_search_explicit_no_results(grabcad_mod, monkeypatch):
    grabcad, session = grabcad_mod
    _search_page(monkeypatch, session, EMPTY)
    assert grabcad.ADAPTER.search("unknown") == []


def test_search_hidden_empty_message_is_not_an_answer(grabcad_mod, monkeypatch):
    grabcad, session = grabcad_mod
    _search_page(monkeypatch, session, EMPTY.replace('class=""', 'class="ng-hide"'))
    assert grabcad.ADAPTER.search("gear")[0]["reason"] == "parse_failed"


def test_search_accepts_apostrophes_in_model_title(grabcad_mod, monkeypatch):
    grabcad, session = grabcad_mod
    _search_page(monkeypatch, session, (
        '<a class="modelLink" href="/library/test"><img class="previewImage" '
        'alt="Designer\'s bracket" src="/images/bracket.jpg"></a>'))
    hit = grabcad.ADAPTER.search("bracket")[0]
    assert hit["title"] == "Designer's bracket"
    assert hit["thumbnail"] == "https://grabcad.com/images/bracket.jpg"


API = "https://grabcad.com/community/api/v1/models/widget-1/files"
SIGNED = "https://files.fixture/"


def _model(monkeypatch, session, tmp_path, names, *, signed_in=True, folders=None, contents=None):
    """A model holding ``names``, as the web API lists it; returns the downloaded links."""
    import html
    import json
    _downloads_at(monkeypatch, tmp_path)
    folders = folders or {}
    downloads = []

    def listing(folder, entries):
        return {"folder_path": [{"id": 1, "name": "Widget"}], "cached_slug": "widget-1",
                "folders": [{"id": key, "name": key} for key in folders] if not folder else [],
                "files": [{"id": n, "name": name, "download_url": f"{API}/download?cadid={folder}{n}"}
                          for n, name in enumerate(entries)]}

    def fetch(url, site, no_cache=False):
        assert site == "grabcad"
        if "/download?cadid=" in url:
            assert no_cache
            if not signed_in:
                return {"ok": False, "reason": "login_required", "status": 401, "url": url,
                        "hint": "grabcad requires authentication"}
            reply = {"url": SIGNED + url.rsplit("=", 1)[1] + "?signature=a/b"}
        elif "?folder_id=" in url:
            folder = url.rsplit("=", 1)[1]
            reply = listing(folder, folders[folder])
        else:
            assert url == API
            reply = listing("", names)
        return {"ok": True, "content": f"<html><body><pre>{html.escape(json.dumps(reply))}</pre></body></html>"}

    def download(url, site, dest):
        downloads.append(url)
        data = contents or (IGES if dest.suffix in (".igs", ".iges") else STEP)
        if isinstance(data, dict):
            with zipfile.ZipFile(dest, "w") as archive:
                for name, body in data.items():
                    archive.writestr(name, body)
        else:
            dest.write_bytes(data)
        return {"ok": True, "dest": str(dest), "session_profile_used": "grabcad-user"}

    monkeypatch.setattr(session, "browser_fetch", fetch)
    monkeypatch.setattr(session, "browser_download", download)
    return downloads


def test_acquire_takes_the_step_file_through_its_signed_link(grabcad_mod, monkeypatch, tmp_path):
    grabcad, session = grabcad_mod
    downloads = _model(monkeypatch, session, tmp_path, ["cover.jpg", "widget.stl", "widget.igs", "widget.STEP"])
    out = grabcad.ADAPTER.acquire({"url": MODEL})
    assert downloads == [SIGNED + "3?signature=a/b"]
    assert out["ok"] and out["format"] == "step" and out["artifact_kind"] == "cad" and out["title"] == "Widget"
    path = Path(out["artifact_path"])
    assert path.read_bytes() == STEP and path.parent == tmp_path / "downloads" / "grabcad"
    assert path.name.startswith("widget-") and path.suffix.lower() == ".step"
    assert out["source_url"] == MODEL and out["session_profile_used"] == "grabcad-user"
    assert out["license_note"] and out["fetched_ts"]
    assert {"name": "widget.stl", "format": "stl"} in out["files"]
    assert "signature" not in str(out)


def test_acquire_takes_the_requested_format(grabcad_mod, monkeypatch, tmp_path):
    grabcad, session = grabcad_mod
    downloads = _model(monkeypatch, session, tmp_path, ["widget.step", "widget.igs", "all.zip"])
    out = grabcad.ADAPTER.acquire({"url": MODEL, "title": "Mine", "format": "IGS"})
    assert downloads == [SIGNED + "1?signature=a/b"] and out["format"] == "iges" and out["title"] == "Mine"


def test_acquire_signed_out_names_the_file_and_asks_for_a_sign_in(grabcad_mod, monkeypatch, tmp_path):
    grabcad, session = grabcad_mod
    downloads = _model(monkeypatch, session, tmp_path, ["widget.step", "cover.png"], signed_in=False)
    out = grabcad.ADAPTER.acquire({"url": MODEL})
    assert not out["ok"] and out["reason"] == "login_required" and not downloads
    assert "widget.step" in out["hint"] and "vendor_login" not in out["hint"]
    assert "vendor_login(site='grabcad')" in out["next_step"]
    assert out["ask_user"]["kind"] == "approval" and out["url"] == MODEL
    assert out["files"] == [{"name": "widget.step", "format": "step"}, {"name": "cover.png", "format": "png"}]


def test_acquire_looks_into_folders(grabcad_mod, monkeypatch, tmp_path):
    grabcad, session = grabcad_mod
    downloads = _model(monkeypatch, session, tmp_path, ["readme.txt"], folders={"77": ["widget.step"]})
    out = grabcad.ADAPTER.acquire({"url": MODEL})
    assert out["ok"] and downloads == [SIGNED + "770?signature=a/b"]
    assert {"name": "77/widget.step", "format": "step"} in out["files"]


@pytest.mark.parametrize("names, folders", [
    (["a.step", "b.stp"], None), (["first.step", "second.igs"], None),
    (["a.step"], {"two": ["a.step"]}),
])
def test_acquire_lets_the_user_choose_between_models(grabcad_mod, monkeypatch, tmp_path, names, folders):
    grabcad, session = grabcad_mod
    downloads = _model(monkeypatch, session, tmp_path, names, folders=folders)
    out = grabcad.ADAPTER.acquire({"url": MODEL})
    expected = names + [f"{key}/{name}" for key, entries in (folders or {}).items() for name in entries]
    assert out["reason"] == "unsupported" and not downloads
    assert out["candidates"] == expected and out["selection_field"] == "filename"
    assert out["ask_user"]["kind"] == "choice" and out["ask_user"]["suggested"] == "cancel"
    assert [option["value"] for option in out["ask_user"]["options"]] == ["cancel", *expected]
    for name in expected:
        chosen = grabcad.ADAPTER.acquire({"url": MODEL, "filename": name})
        assert chosen["ok"] and chosen["format"] == ("iges" if name.endswith(".igs") else "step")
    assert len(set(downloads)) == len(expected)


def test_acquire_says_what_a_model_without_usable_files_holds(grabcad_mod, monkeypatch, tmp_path):
    grabcad, session = grabcad_mod
    downloads = _model(monkeypatch, session, tmp_path, ["widget.SLDPRT", "cover.jpg"])
    native = grabcad.ADAPTER.acquire({"url": MODEL})
    assert native["reason"] == "unsupported" and "jpg, sldprt" in native["hint"]
    _model(monkeypatch, session, tmp_path, ["widget.step"])
    missing = grabcad.ADAPTER.acquire({"url": MODEL, "format": "iges"})
    assert missing["reason"] == "unsupported" and "IGES" in missing["hint"] and not downloads


@pytest.mark.parametrize("url", [
    "https://grabcad.com/library/new", "https://grabcad.com/library", "http://grabcad.com/library/widget-1",
    "https://grabcad.com.evil.fixture/library/widget-1", "https://user@grabcad.com/library/widget-1",
    "https://grabcad.com/library/widget-1/files",
])
def test_acquire_takes_only_model_pages(grabcad_mod, monkeypatch, url):
    grabcad, session = grabcad_mod
    monkeypatch.setattr(session, "browser_fetch", lambda *_, **__: pytest.fail("unexpected request"))
    assert grabcad.ADAPTER.acquire({"url": url})["reason"] == "unsupported"


@pytest.mark.parametrize("link", ["", "http://files.fixture/a.step", "https://user:pw@files.fixture/a.step", "file:///etc/passwd"])
def test_acquire_refuses_a_link_that_is_not_plain_https(grabcad_mod, monkeypatch, tmp_path, link):
    grabcad, session = grabcad_mod
    import json
    _model(monkeypatch, session, tmp_path, ["widget.step"])
    listing = session.browser_fetch
    monkeypatch.setattr(session, "browser_fetch", lambda url, site, no_cache=False: (
        {"ok": True, "content": json.dumps({"url": link})} if "cadid=" in url else listing(url, site, no_cache)))
    monkeypatch.setattr(session, "browser_download", lambda *_: pytest.fail("unsafe download"))
    assert grabcad.ADAPTER.acquire({"url": MODEL})["reason"] == "parse_failed"


@pytest.mark.parametrize("page, reason", [
    ("<html>changed</html>", "parse_failed"), ('<div class="g-recaptcha"></div>', "captcha"),
    ('<form class="login-form">Log in to GrabCAD</form>', "login_required"), ('{"error": "gone"}', "parse_failed"),
])
def test_acquire_reports_replies_without_a_file_list(grabcad_mod, monkeypatch, page, reason):
    grabcad, session = grabcad_mod
    monkeypatch.setattr(session, "browser_fetch", lambda *_, **__: {"ok": True, "content": page})
    out = grabcad.ADAPTER.acquire({"url": MODEL})
    assert out["ok"] is False and out["reason"] == reason and out["op"] == "acquire"


def test_acquire_rejects_html_and_preserves_prior_file(grabcad_mod, monkeypatch, tmp_path):
    grabcad, session = grabcad_mod
    _model(monkeypatch, session, tmp_path, ["widget.step"], contents=b"<html>sign in</html>")
    root = tmp_path / "downloads" / "grabcad"
    root.mkdir(parents=True)
    old = root / "widget.step"
    old.write_bytes(STEP)
    out = grabcad.ADAPTER.acquire({"url": MODEL, "format": "step"})
    assert out["ok"] is False and out["reason"] == "parse_failed"
    assert old.read_bytes() == STEP and sorted(root.iterdir()) == [old]


@pytest.mark.parametrize("reason", ["timeout", "rate_limited", "blocked"])
def test_acquire_preserves_download_failures(grabcad_mod, monkeypatch, tmp_path, reason):
    grabcad, session = grabcad_mod
    _model(monkeypatch, session, tmp_path, ["widget.step"])
    monkeypatch.setattr(session, "browser_download", lambda *_: {
        "ok": False, "reason": reason, "status": 429, "retry_after_s": 23, "hint": "failed"})
    out = grabcad.ADAPTER.acquire({"url": MODEL})
    assert out["reason"] == reason and out["op"] == "acquire"
    assert out["status"] == 429 and out["retry_after_s"] == 23


@pytest.mark.parametrize("stem", [r"..\..\outside", "C:outside", "part:stream", "CON", "nul", "COM\u00b9"])
def test_acquire_refuses_unsafe_filename(grabcad_mod, monkeypatch, tmp_path, stem):
    grabcad, session = grabcad_mod
    _model(monkeypatch, session, tmp_path, [f"{stem}.step"])
    monkeypatch.setattr(session, "browser_download", lambda *_: pytest.fail("unsafe download"))
    out = grabcad.ADAPTER.acquire({"url": MODEL})
    assert out["reason"] == "policy_refused" and out["original_reason"] == "unsafe_filename"


@pytest.mark.parametrize("name", ["../../outside.step", "%2e%2e%2foutside.step", "\u8f74 bracket.step"])
def test_acquire_stores_every_file_in_its_own_folder(grabcad_mod, monkeypatch, tmp_path, name):
    grabcad, session = grabcad_mod
    _model(monkeypatch, session, tmp_path, [name])
    out = grabcad.ADAPTER.acquire({"url": MODEL})
    if out["ok"]:
        assert Path(out["artifact_path"]).parent == tmp_path / "downloads" / "grabcad"
    else:
        assert out["original_reason"] == "unsafe_filename"


def test_acquire_refuses_existing_symlink_escape(grabcad_mod, monkeypatch, tmp_path):
    grabcad, session = grabcad_mod
    _model(monkeypatch, session, tmp_path, ["widget.step"])
    root = tmp_path / "downloads" / "grabcad"
    root.mkdir(parents=True)
    outside = tmp_path / "outside" / "model.step"
    outside.parent.mkdir()
    outside.write_bytes(b"preserve")
    link = root / "widget.step"
    try:
        link.symlink_to(outside)
    except OSError as exc:
        if getattr(exc, "winerror", None) != 1314:
            raise
        # A directory junction exercises real redirection without Developer Mode.
        import _winapi
        _winapi.CreateJunction(str(outside.parent), str(link))
    monkeypatch.setattr(session, "browser_download", lambda *_: pytest.fail("escaped download"))
    out = grabcad.ADAPTER.acquire({"url": MODEL})
    assert out["reason"] == "policy_refused" and out["original_reason"] == "unsafe_filename"
    assert outside.read_bytes() == b"preserve"


def test_archive_gives_only_the_requested_format(grabcad_mod, monkeypatch, tmp_path):
    grabcad, session = grabcad_mod
    _model(monkeypatch, session, tmp_path, ["widget.zip"], contents={"model.step": STEP, "model.igs": IGES})
    out = grabcad.ADAPTER.acquire({"url": MODEL, "format": "iges"})
    assert out["ok"] and out["format"] == "iges" and out["member"] == "model.igs"
    assert Path(out["archive_path"]).suffix == ".zip" and Path(out["artifact_path"]).read_bytes() == IGES
    assert grabcad.ADAPTER.acquire({"url": MODEL, "format": "stl"})["reason"] == "unsupported"


def test_archive_member_selection_is_explicit(grabcad_mod, monkeypatch, tmp_path):
    grabcad, session = grabcad_mod
    _model(monkeypatch, session, tmp_path, ["widget.zip"], contents={"one.step": STEP, "two.step": STEP})
    ambiguous = grabcad.ADAPTER.acquire({"url": MODEL})
    assert ambiguous["reason"] == "unsupported" and ambiguous["selection_field"] == "archive_member"
    assert ambiguous["ask_user"]["kind"] == "choice" and ambiguous["ask_user"]["suggested"] == "cancel"
    assert not list((tmp_path / "downloads" / "grabcad").iterdir())
    assert {option["value"] for option in ambiguous["ask_user"]["options"]} == {"cancel", "one.step", "two.step"}
    for name in ambiguous["candidates"]:
        out = grabcad.ADAPTER.acquire({"url": MODEL, "archive_member": name})
        assert out["ok"] and out["member"] == name and out["format"] == "step"


def test_archive_refuses_unsafe_members(grabcad_mod, monkeypatch, tmp_path):
    grabcad, session = grabcad_mod
    _model(monkeypatch, session, tmp_path, ["widget.zip"], contents={"../escape.step": STEP})
    out = grabcad.ADAPTER.acquire({"url": MODEL})
    assert out["reason"] == "parse_failed" and out["ask_user"] is None
    assert not list((tmp_path / "downloads" / "grabcad").iterdir())


def test_archive_member_selects_the_archive_beside_a_loose_file(grabcad_mod, monkeypatch, tmp_path):
    grabcad, session = grabcad_mod
    _model(monkeypatch, session, tmp_path, ["a.step", "all.zip"], contents={"one.step": STEP, "two.step": STEP})
    out = grabcad.ADAPTER.acquire({"url": MODEL, "archive_member": "two.step"})
    assert out["ok"] and out["member"] == "two.step"

"""Tests for services/browser/adapters/parts_provider.py.

No real Playwright/network: a fake SourceAdapter stands in for GrabCAD/TraceParts.
"""
from __future__ import annotations

import importlib

import pytest


@pytest.fixture()
def provider_mods(tmp_path, monkeypatch):
    monkeypatch.setenv("APPDATA", str(tmp_path))
    from services import paths as engine_paths
    importlib.reload(engine_paths)
    from services.browser import profiles
    importlib.reload(profiles)
    from services.browser.adapters import parts_provider
    importlib.reload(parts_provider)
    yield profiles, parts_provider
    monkeypatch.delenv("APPDATA", raising=False)
    importlib.reload(engine_paths)


class _FakeSourceAdapter:
    key = "fakesite"

    def __init__(self):
        self.search_calls = []
        self.acquire_calls = []
        self.search_return = [{"title": "Widget", "url": "https://fakesite.example/widget", "site": "fakesite"}]
        self.acquire_return = {
            "ok": True,
            "source_url": "https://fakesite.example/widget",
            "fetched_ts": "2026-07-04T00:00:00Z",
            "session_profile_used": "fakesite",
            "license_note": "test license note",
            "artifact_path": "/tmp/widget.step",
        }

    def search(self, query):
        self.search_calls.append(query)
        return self.search_return

    def acquire(self, result):
        self.acquire_calls.append(result)
        return self.acquire_return


def test_search_without_profile_reaches_adapter(provider_mods):
    # Anonymous browsing is allowed (2026-07-07): no profile no longer gates
    # search — session.browser_fetch auto-creates one; gated sites degrade to
    # login_required stubs from the adapter itself.
    profiles, parts_provider = provider_mods
    src = _FakeSourceAdapter()
    provider = parts_provider.BrowserCatalogAdapter(src)

    provider.search("widget")

    assert src.search_calls == ["widget"]


def test_hit_cache_keeps_only_the_newest_hits(provider_mods, monkeypatch):
    _profiles, parts_provider = provider_mods
    monkeypatch.setattr(parts_provider, "_HIT_CACHE_MAX", 2)
    provider = parts_provider.BrowserCatalogAdapter(_FakeSourceAdapter())
    ids = {}
    for name in ("a", "b", "a", "c"):  # a is seen again, so b is the oldest
        hit = {"title": name, "url": f"https://fakesite.example/{name}", "site": "fakesite"}
        ids[name] = provider.record_from_hit(hit)["part_id"]
    assert list(provider._cache) == [ids["a"], ids["c"]]


def test_search_filters_by_domain(provider_mods):
    profiles, parts_provider = provider_mods
    profiles.profile_dir("fakesite").mkdir(parents=True)
    src = _FakeSourceAdapter()
    provider = parts_provider.BrowserCatalogAdapter(src)

    assert provider.search("widget", domain="ecad") == []
    assert src.search_calls == []


def test_search_maps_hits_to_partrecords(provider_mods):
    profiles, parts_provider = provider_mods
    profiles.profile_dir("fakesite").mkdir(parents=True)
    src = _FakeSourceAdapter()
    provider = parts_provider.BrowserCatalogAdapter(src)

    hits = provider.search("widget")

    assert len(hits) == 1
    rec = hits[0]
    assert rec["domain"] == "catalog"
    assert rec["title"] == "Widget"
    assert rec["geometry_ref"] is None
    assert rec["source"] == "live"
    assert rec["part_id"] == "catalog:fakesite::https://fakesite.example/widget"


def test_search_passes_through_ask_user_errors(provider_mods):
    profiles, parts_provider = provider_mods
    profiles.profile_dir("fakesite").mkdir(parents=True)
    src = _FakeSourceAdapter()
    src.search_return = [{"ok": False, "reason": "login_required", "ask_user": {"kind": "approval"}}]
    provider = parts_provider.BrowserCatalogAdapter(src)

    hits = provider.search("widget")

    assert hits[0]["ok"] is False
    assert hits[0]["site"] == "fakesite"
    assert hits[0]["reason"] == "login_required"
    assert hits[0]["ask_user"] == {"kind": "approval"}


def test_get_without_profile_reaches_adapter(provider_mods):
    # Anonymous acquire allowed (2026-07-07) — the adapter itself reports
    # login_required when the site actually gates the download.
    _profiles, parts_provider = provider_mods
    src = _FakeSourceAdapter()
    provider = parts_provider.BrowserCatalogAdapter(src)

    provider.get("catalog:fakesite::https://fakesite.example/widget")

    assert len(src.acquire_calls) == 1


def test_get_returns_none_for_other_site_part_id(provider_mods):
    profiles, parts_provider = provider_mods
    profiles.profile_dir("fakesite").mkdir(parents=True)
    src = _FakeSourceAdapter()
    provider = parts_provider.BrowserCatalogAdapter(src)

    assert provider.get("catalog:othersite::https://x") is None


def test_get_acquires_and_builds_full_record(provider_mods, tmp_path):
    profiles, parts_provider = provider_mods
    profiles.profile_dir("fakesite").mkdir(parents=True)
    src = _FakeSourceAdapter()
    artifact = tmp_path / "widget.step"
    artifact.write_bytes(b"ISO-10303-21;\nHEADER;\nENDSEC;\n")
    src.acquire_return["artifact_path"] = str(artifact)
    provider = parts_provider.BrowserCatalogAdapter(src)
    provider.search("widget")  # populate the cache with title

    part_id = "catalog:fakesite::https://fakesite.example/widget"
    rec = provider.get(part_id)

    assert rec["ok"] if "ok" in rec else True
    assert rec["part_id"] == part_id
    assert rec["title"] == "Widget"
    assert rec["geometry_ref"] == {"kind": "import_file", "path": str(artifact)}
    assert rec["license_note"] == "test license note"
    assert src.acquire_calls == [{"title": "Widget", "url": "https://fakesite.example/widget", "site": "fakesite"}]


def test_get_without_prior_search_still_recovers_url(provider_mods):
    profiles, parts_provider = provider_mods
    profiles.profile_dir("fakesite").mkdir(parents=True)
    src = _FakeSourceAdapter()
    provider = parts_provider.BrowserCatalogAdapter(src)

    part_id = "catalog:fakesite::https://fakesite.example/widget"
    provider.get(part_id)

    assert src.acquire_calls == [{"title": "", "url": "https://fakesite.example/widget", "site": "fakesite"}]


def test_get_propagates_and_enriches_acquire_failure(provider_mods):
    """An acquire failure (login_required/terms/…) is propagated, and additively
    enriched with part_id/site/link-out so the downstream place() seam can surface an
    actionable next step. The adapter's own reason/ask_user must survive unchanged."""
    profiles, parts_provider = provider_mods
    profiles.profile_dir("fakesite").mkdir(parents=True)
    src = _FakeSourceAdapter()
    src.acquire_return = {"ok": False, "reason": "login_required", "ask_user": {"kind": "approval"}}
    provider = parts_provider.BrowserCatalogAdapter(src)

    part_id = "catalog:fakesite::https://fakesite.example/widget"
    rec = provider.get(part_id)

    # original fields untouched
    assert rec["ok"] is False
    assert rec["reason"] == "login_required"
    assert rec["ask_user"] == {"kind": "approval"}
    # additive identity + link-out
    assert rec["part_id"] == part_id
    assert rec["site"] == "fakesite"
    assert rec["url"] == "https://fakesite.example/widget"
    assert rec["source_url"] == "https://fakesite.example/widget"


def test_get_folds_vendor_extras_into_params(provider_mods, tmp_path):
    """Acquire-envelope extras (e.g. McMaster sku + price) land in params
    alongside site/url/fetched_ts, so vendor/SKU/URL/fetched-at ride on the part record."""
    profiles, parts_provider = provider_mods
    profiles.profile_dir("fakesite").mkdir(parents=True)
    src = _FakeSourceAdapter()
    artifact = tmp_path / "widget.step"
    artifact.write_bytes(b"ISO-10303-21;\nHEADER;\nENDSEC;\n")
    src.acquire_return = {
        "ok": True, "source_url": "https://fakesite.example/widget",
        "fetched_ts": "2026-07-04T00:00:00Z", "session_profile_used": "fakesite",
        "license_note": "n", "artifact_path": str(artifact),
        "sku": "91290A115", "price": "$12.34",
    }
    provider = parts_provider.BrowserCatalogAdapter(src)
    rec = provider.get("catalog:fakesite::https://fakesite.example/widget")
    assert rec["params"]["site"] == "fakesite"
    assert rec["params"]["url"] == "https://fakesite.example/widget"
    assert rec["params"]["fetched_ts"] == "2026-07-04T00:00:00Z"
    assert rec["params"]["sku"] == "91290A115"
    assert rec["params"]["price"] == "$12.34"
    assert rec["geometry_ref"] == {"kind": "import_file", "path": str(artifact)}


def test_get_no_cad_vendor_has_null_geometry_and_price_in_params(provider_mods):
    """Commerce/parts vendors (Amazon/JLCPCB/PCBWay) return artifact_path=None: the record
    must carry geometry_ref=None (no importable file) and the price/availability in params,
    and must NOT crash on the missing artifact_path (provenance_envelope omits it when None)."""
    profiles, parts_provider = provider_mods
    profiles.profile_dir("fakesite").mkdir(parents=True)
    src = _FakeSourceAdapter()
    src.acquire_return = {
        "ok": True, "source_url": "https://fakesite.example/widget",
        "fetched_ts": "2026-07-04T00:00:00Z", "session_profile_used": "fakesite",
        "license_note": "n",  # no artifact_path key at all (no CAD file)
        "price": "$9.99", "availability": "In Stock", "asin": "B00ABCDE12",
    }
    provider = parts_provider.BrowserCatalogAdapter(src)
    rec = provider.get("catalog:fakesite::https://fakesite.example/widget")
    assert rec["geometry_ref"] is None
    assert rec["params"]["price"] == "$9.99"
    assert rec["params"]["availability"] == "In Stock"
    assert rec["params"]["asin"] == "B00ABCDE12"


def _serve_cached_page(monkeypatch):
    from services.browser import page_cache
    monkeypatch.setattr(page_cache, "get", lambda url, site, **kw: {
        "ok": True, "url": url, "final_url": url, "content": "<html></html>",
        "fetched_ts": "2026-01-01T00:00:00Z", "cached": True, "age_s": 1.0})


def test_cached_pages_date_pack_prices(provider_mods, monkeypatch):
    """A price read from a cached page carries that page's time, and a pack price is
    totalled in whole packs, never multiplied as a unit price."""
    from services.browser import session
    from services.parts.pricing import catalog_price
    _profiles, parts_provider = provider_mods
    _serve_cached_page(monkeypatch)
    src = _FakeSourceAdapter()
    pack = {"title": "Washer", "url": "https://fakesite.example/w", "currency": "USD", "price": 0.1983,
            "price_basis": "pack", "pack_qty": 100, "pack_price": 19.83, "listed_price": 19.83}
    unknown = {"title": "Nut", "url": "https://fakesite.example/n", "currency": "USD", "price": None,
               "price_basis": "unknown", "listed_price": 4.10}

    def search(query):
        session.browser_fetch("https://fakesite.example/search", "fakesite")
        return [pack, unknown]

    src.search = search
    provider = parts_provider.BrowserCatalogAdapter(src)
    washer, nut = provider.search("washer")
    assert washer["sourcing"][0]["fetched_ts"] == "2026-01-01T00:00:00Z"
    offer = catalog_price(washer, 150)
    assert (offer["price"], offer["pack_qty"], offer["packs"], offer["ext_price"]) == (0.1983, 100, 2, 39.66)
    assert offer["price_stale"] is True and offer["price_age_s"] > 86400
    offer = catalog_price(nut, 10)
    assert (offer["price"], offer["ext_price"], offer["listed_price"]) == (None, None, 4.10)
    assert offer["price_basis"] == "unknown"

    def acquire(result):
        session.browser_fetch(result["url"], "fakesite")
        return {"ok": True, "source_url": result["url"], "fetched_ts": "2026-12-01T00:00:00Z",
                "session_profile_used": "fakesite", "license_note": "n", "price": 2.5,
                "price_basis": "unit", "listed_price": 2.5}

    src.acquire = acquire
    rec = provider.get(washer["part_id"])
    row = rec["sourcing"][0]
    assert (row["price"], row["price_basis"], row["fetched_ts"]) == (2.5, "unit", "2026-01-01T00:00:00Z")
    assert catalog_price(rec, 3)["ext_price"] == 7.5

def test_count_and_iter_records_raise_not_implemented(provider_mods):
    _profiles, parts_provider = provider_mods
    provider = parts_provider.BrowserCatalogAdapter(_FakeSourceAdapter())

    with pytest.raises(NotImplementedError):
        provider.count()
    with pytest.raises(NotImplementedError):
        next(iter(provider.iter_records()))


def test_health_wizard_active_is_deferred_not_all_clear(monkeypatch):
    """Active login wizard must yield deferred/needs_human_login rows — never []."""
    from services.browser import health as h

    class _Mgr:
        def wizard_active(self):
            return True

    monkeypatch.setattr("services.browser.embed.get_manager", lambda: _Mgr())
    rows = h.run_health_check(["mcmaster", "grabcad"])
    assert rows, "wizard-active health returned empty all-clear"
    assert len(rows) == 2
    for r in rows:
        assert r["ok"] is False
        assert r.get("deferred") is True
        assert r["error"] == "needs_human_login"
        assert r.get("expected") is True


def test_health_default_sites_are_login_wizard_sites(monkeypatch):
    """Default run_health_check (sites=None) covers every login-wall adapter."""
    from services.browser import adapters, health as h

    class _Mgr:
        def wizard_active(self):
            return True

    monkeypatch.setattr("services.browser.embed.get_manager", lambda: _Mgr())
    rows = h.run_health_check(None)
    wizard = set(adapters.login_wizard_sites())
    assert wizard, "login_wizard_sites() must be non-empty"
    row_sites = {r["site"] for r in rows}
    # Every login-wall adapter must appear; health may also include canary leftovers.
    assert wizard.issubset(row_sites), f"missing login-wall sites: {wizard - row_sites}"
    for r in rows:
        assert set(r) >= {"site", "ok", "latency_ms", "logged_in", "hit_count", "error"}
        if r["site"] in wizard:
            assert r["ok"] is False
            assert r["error"] == "needs_human_login"
            assert r.get("deferred") is True
            assert r.get("expected") is True


def test_health_caps_concurrency_for_cef_reliability(monkeypatch):
    """The health sweep must not overload CEF and turn slow pages into false failures."""
    import threading
    import time

    from services.browser import health as h

    class _Mgr:
        def wizard_active(self):
            return False

    lock = threading.Lock()
    active = 0
    max_active = 0

    def fake_check(site):
        nonlocal active, max_active
        with lock:
            active += 1
            max_active = max(max_active, active)
        time.sleep(0.03)
        with lock:
            active -= 1
        return {"site": site, "ok": True, "latency_ms": 30.0, "logged_in": False,
                "hit_count": 1, "error": None}

    monkeypatch.setattr("services.browser.embed.get_manager", lambda: _Mgr())
    monkeypatch.setattr(h, "_check_site", fake_check)

    rows = h.run_health_check([f"site-{i}" for i in range(9)])

    assert len(rows) == 9
    assert max_active == h._MAX_CONCURRENT_CANARIES == 3


def test_health_row_shape_on_login_required(monkeypatch):
    """login_required canary failures keep the required status-board fields."""
    from services.browser import health as h
    from services.browser import session

    class _Mgr:
        def wizard_active(self):
            return False

    monkeypatch.setattr("services.browser.embed.get_manager", lambda: _Mgr())
    monkeypatch.setattr(
        session, "browser_fetch",
        lambda url, site: {
            "ok": True,
            "content": '<html><body><form class="login-form"><h1>Sign In</h1>'
                       '<input id="signInName"/></form></body></html>',
        })
    # digikey is registered and has a canary; login wall → expected failure.
    rows = h.run_health_check(["digikey"])
    assert len(rows) == 1
    r = rows[0]
    assert set(r) >= {"site", "ok", "latency_ms", "logged_in", "hit_count", "error"}
    assert r["site"] == "digikey"
    assert r["ok"] is False
    assert r["error"] in ("login_required", "needs_human_login")
    assert r.get("expected") is True
    assert r["logged_in"] is False


def test_search_preserves_source_fields_and_mixed_domains(provider_mods):
    _, parts_provider = provider_mods
    src = _FakeSourceAdapter()
    src.search_return = [{
        "title": "Bearing", "url": "https://fakesite.example/bearing", "sku": "SKU1",
        "mpn": "MPN1", "manufacturer": "Maker", "material": "Steel", "kind": "product",
        "price": 2.5, "currency": "EUR", "stock": 0, "thumbnail": "/bearing.jpg",
        "model": {"available": False, "formats": ["step"]}, "license": "CC0",
        "datasheet_url": "/spec.pdf",
    }]
    provider = parts_provider.BrowserCatalogAdapter(src)
    rec = provider.search("bearing", domain=["catalog", "ecad"])[0]
    for key, value in {"sku": "SKU1", "mpn": "MPN1", "manufacturer": "Maker",
                       "material": "Steel", "kind": "product", "stock": 0,
                       "model_available": False, "model_formats": ["step"], "license": "CC0",
                       "thumbnail": "https://fakesite.example/bearing.jpg",
                       "datasheet_url": "https://fakesite.example/spec.pdf"}.items():
        assert rec["params"][key] == value
    assert rec["sourcing"] == [{"vendor": "Fakesite", "price": 2.5, "currency": "EUR",
                                "stock": 0, "url": "https://fakesite.example/bearing"}]


def test_document_and_invalid_cad_never_become_geometry(provider_mods, tmp_path):
    _, parts_provider = provider_mods
    src = _FakeSourceAdapter()
    provider = parts_provider.BrowserCatalogAdapter(src)
    part_id = "catalog:fakesite::https://fakesite.example/widget"
    pdf = tmp_path / "spec.pdf"
    pdf.write_bytes(b"%PDF-1.7\ntest")
    src.acquire_return.update(artifact_path=str(pdf), artifact_kind="document", format="pdf")
    record = provider.get(part_id)
    assert record["geometry_ref"] is None
    assert record["params"]["datasheet_path"] == str(pdf)
    bogus = tmp_path / "model.step"
    bogus.write_bytes(b"<html>login</html>")
    src.acquire_return.update(artifact_path=str(bogus), artifact_kind="cad", format="step")
    failure = provider.get(part_id)
    assert failure["ok"] is False and failure["site"] == "fakesite"


def test_stock_is_preserved_without_a_price(provider_mods):
    _, parts_provider = provider_mods
    src = _FakeSourceAdapter()
    src.search_return[0]["stock"] = 4
    rec = parts_provider.BrowserCatalogAdapter(src).search("widget")[0]
    assert rec["params"]["stock"] == 4
    assert rec["sourcing"] == []


def test_ambiguous_zip_requires_member_selection(provider_mods, tmp_path):
    import zipfile
    from pathlib import Path
    _, parts_provider = provider_mods
    src = _FakeSourceAdapter()
    provider = parts_provider.BrowserCatalogAdapter(src)
    part_id = "catalog:fakesite::https://fakesite.example/widget"
    archive = tmp_path / "models.zip"
    step = b"ISO-10303-21;\nHEADER;\nENDSEC;\n"
    with zipfile.ZipFile(archive, "w") as bundle:
        bundle.writestr("a.step", step)
        bundle.writestr("b.step", step)
    src.acquire_return["artifact_path"] = str(archive)
    record = provider.get(part_id)
    assert record["ok"] is False and record["reason"] == "unsupported"
    assert record["candidates"] == ["a.step", "b.step"]
    assert record["ask_user"]["kind"] == "choice"
    src.acquire_return.update(artifact_kind="cad", format="step", member="b.step")
    selected = provider.get(part_id)
    assert Path(selected["geometry_ref"]["path"]).read_bytes() == step
    assert selected["params"]["archive_path"] == str(archive)


def test_freecad_document_is_downloaded_but_not_offered_as_native_geometry(provider_mods, tmp_path):
    import zipfile
    _, parts_provider = provider_mods
    src = _FakeSourceAdapter()
    path = tmp_path / "part.FCStd"
    with zipfile.ZipFile(path, "w") as bundle:
        bundle.writestr("Document.xml", '<Document><Objects Count="0"/></Document>')
    src.acquire_return.update(artifact_path=str(path), artifact_kind="cad", format="fcstd")
    record = parts_provider.BrowserCatalogAdapter(src).get("catalog:fakesite::https://fakesite.example/widget")
    assert record["geometry_ref"] is None
    assert record["params"]["artifact_path"] == str(path)
    assert record["params"]["import_supported"] is False

"""maxon's shop list search and its downloads, offline."""
from __future__ import annotations

import io
import json
import zipfile

import pytest


def _list_page(*rows, filters=""):
    """A shop list as rendered on 2027-01-02, with the classes the parser uses."""
    body = "".join(
        f'<tr><th scope="row"><a class="Table-module__x__productLink" href="/en-us/shop/product/{sku}">'
        f'<img src="https://assets.maxongroup.com/{sku}.webp"><div class="Info-module__x__productOverview">'
        f'<div class="Info-module__x__productInfo"><h3>{name}</h3><div>{note}</div></div></div></a>{price}</th>'
        f'<td><span>Diameter</span><div>{size} mm</div></td><td><span>Max. feed velocity</span><div>-</div></td></tr>'
        for sku, name, note, size, price in rows)
    return f"{filters}<table>{body}</table>"


def _boxes(name, *values):
    return "".join(f'<input type="checkbox" name="{name}" value="{value}">' for value in values)


PRICE = "<div>Price per item</div><div>$1,219.78</div>"
DCX = ("DCX22S01GBKL598", "DC motor DCX 22 S", "\u00d822 mm, graphite brushes", 22, PRICE)
DCMAX = ("DC-MAX16S01EBSL721", "DC motor DC-max 16 S", "\u00d816 mm", 16, "")
FILTERS = (_boxes("CC_ProductProgram__c", "DC-max range", "DCX range", "EC range", "ECX SPEED range")
           + _boxes("CC_OuterDiameterRanged__c", "14 - 19", "19 - 24", "&gt; 100")
           + _boxes("CC_NominalVoltageRanged__c", "10 - 13", "22 - 25"))


@pytest.fixture
def maxon_mod(monkeypatch, tmp_path):
    from services.browser.adapters import maxon, paths
    monkeypatch.setattr(paths, "BROWSER_DOWNLOADS", tmp_path)
    return maxon


def _fetch(monkeypatch, module, content, *, final_url=None):
    calls = []

    def fetch(url, site):
        calls.append((url, site))
        return {"ok": True, "content": content, "final_url": final_url or url}

    monkeypatch.setattr(module._session, "browser_fetch", fetch)
    return calls


def _download(monkeypatch, module, content):
    calls = []

    def download(url, site, dest):
        calls.append((url, site))
        dest.write_bytes(content)
        return {"ok": True, "dest": str(dest), "session_profile_used": "fixture"}

    monkeypatch.setattr(module._session, "browser_download", download)
    return calls


STEP = b"ISO-10303-21;\nHEADER;\nENDSEC;\nDATA;\nENDSEC;\nEND-ISO-10303-21;\n"
PRODUCT = "https://www.maxongroup.us/maxon/view/product/motor/108828"


def _zip(files):
    stream = io.BytesIO()
    with zipfile.ZipFile(stream, "w") as archive:
        for name, data in files.items():
            archive.writestr(name, data)
    return stream.getvalue()


def test_maxon_search_narrows_the_list_by_what_the_query_names(maxon_mod, monkeypatch):
    fetched = _fetch(monkeypatch, maxon_mod, _list_page(DCMAX, filters=FILTERS))
    opened = []
    monkeypatch.setattr(maxon_mod._session, "browser_interact", lambda url, site, script, **kw: (
        opened.append(url) or {"ok": True, "content": _list_page(DCMAX, DCX), "final_url": url}))
    best, other = maxon_mod.ADAPTER.search("DCX22 24 V")
    assert fetched == [("https://www.maxongroup.com/en-us/shop/products/motor", "maxon")]
    from urllib.parse import unquote
    assert json.loads(unquote(unquote(opened[0].split("?fields=")[1]))) == {
        "CC_ProductProgram__c": {"DCX range": True}, "CC_NominalVoltageRanged__c": {"22 - 25": True},
        "CC_OuterDiameterRanged__c": {"19 - 24": True}}
    assert (best["title"], best["sku"], best["price"], best["currency"]) == (
        "DC motor DCX 22 S (DCX22S01GBKL598)", "DCX22S01GBKL598", 1219.78, "USD")
    assert best["url"] == "https://www.maxongroup.com/en-us/shop/product/DCX22S01GBKL598"
    assert best["description"] == "\u00d822 mm, graphite brushes, Diameter 22 mm"
    assert (other["sku"], other["price"], other["currency"]) == ("DC-MAX16S01EBSL721", None, None)


@pytest.mark.parametrize(("query", "chosen"), [
    ("ECX SPEED motor", {"CC_ProductProgram__c": {"ECX SPEED range": True}}),
    ("DC-max 16 S 12V", {"CC_ProductProgram__c": {"DC-max range": True},
                         "CC_NominalVoltageRanged__c": {"10 - 13": True},
                         "CC_OuterDiameterRanged__c": {"14 - 19": True}}),
    ("20 mm motor", {"CC_OuterDiameterRanged__c": {"19 - 24": True}}),
    ("motor", {}),
])
def test_maxon_filters(maxon_mod, query, chosen):
    assert maxon_mod._filters(FILTERS, query) == chosen


@pytest.mark.parametrize(("query", "section"), [
    ("planetary gearhead", "gear"), ("GPX 22", "gear"), ("ENX 16 encoder", "sensor"), ("EPOS4 24 V", "controller"),
    ("IDX 56", "compactdrive"), ("motor cable", "accessories"), ("brushless motor", "motor")])
def test_maxon_section(maxon_mod, query, section):
    assert maxon_mod._list_url(query).endswith(f"/shop/products/{section}")


def test_maxon_keeps_the_whole_list_when_the_filtered_one_fails(maxon_mod, monkeypatch):
    _fetch(monkeypatch, maxon_mod, _list_page(DCX, filters=FILTERS))
    monkeypatch.setattr(maxon_mod._session, "browser_interact",
                        lambda *a, **kw: {"ok": False, "reason": "timeout", "hint": "slow"})
    assert maxon_mod.ADAPTER.search("DCX 22")[0]["sku"] == "DCX22S01GBKL598"


@pytest.mark.parametrize(("content", "reason"), [
    ("<html>a page without a list</html>", "parse_failed"),
    ('<form id="loginForm"></form>', "login_required"),
    ("<h1>Access Denied</h1>", "blocked"),
])
def test_maxon_page_without_a_list(maxon_mod, monkeypatch, content, reason):
    _fetch(monkeypatch, maxon_mod, content)
    failure, = maxon_mod.ADAPTER.search("motor")
    assert (failure["site"], failure["op"], failure["reason"]) == ("maxon", "search", reason)


def test_maxon_transport_failure_keeps_context(maxon_mod, monkeypatch):
    monkeypatch.setattr(maxon_mod._session, "browser_fetch",
                        lambda url, site: {"ok": False, "reason": "timeout", "hint": "slow"})
    failure, = maxon_mod.ADAPTER.search("motor")
    assert (failure["reason"], failure["hint"], failure["op"]) == ("timeout", "slow", "search")


def test_maxon_acquire_direct_cad_and_pdf(maxon_mod, monkeypatch):
    _fetch(monkeypatch, maxon_mod, '<a href="/files/108828.step">CAD model</a>')
    calls = _download(monkeypatch, maxon_mod, STEP)
    out = maxon_mod.ADAPTER.acquire({"url": PRODUCT, "sku": "108828", "manufacturer": "maxon"})
    assert out["ok"] and out["artifact_kind"] == "cad" and out["format"] == "step"
    assert out["sku"] == "108828" and out["session_profile_used"] == "fixture"
    assert calls == [("https://www.maxongroup.us/files/108828.step", "maxon")]
    _fetch(monkeypatch, maxon_mod, '<a href="/files/catalog-108828.pdf">Catalog page</a>')
    _download(monkeypatch, maxon_mod, b"%PDF-1.7\nfixture\n%%EOF")
    doc = maxon_mod.ADAPTER.acquire({"url": PRODUCT})
    assert doc["ok"] and doc["artifact_kind"] == "document" and doc["format"] == "pdf"


@pytest.mark.parametrize("extension,content", [
    ("step", b"<html>login form</html>"), ("step", b"%PDF-1.7\nnot CAD"),
    ("step", b""), ("pdf", b"<html>error</html>"),
    ("zip", _zip({"readme.txt": b"no geometry"})),
    ("zip", _zip({"../part.step": STEP})),
], ids=["step-html", "step-pdf", "step-empty", "pdf-html", "zip-no-geometry", "zip-path-escape"])
def test_maxon_rejects_invalid_artifacts(maxon_mod, monkeypatch, extension, content):
    _fetch(monkeypatch, maxon_mod, f'<a href="/file.{extension}">Datasheet CAD</a>')
    _download(monkeypatch, maxon_mod, content)
    out = maxon_mod.ADAPTER.acquire({"url": PRODUCT})
    assert out["ok"] is False and out["reason"] == "parse_failed"


def test_maxon_single_and_ambiguous_archives(maxon_mod, monkeypatch):
    _fetch(monkeypatch, maxon_mod, '<a href="/file.zip">CAD model (STEP)</a>')
    _download(monkeypatch, maxon_mod, _zip({"motor.step": STEP, "readme.txt": b"fixture"}))
    one = maxon_mod.ADAPTER.acquire({"url": PRODUCT})
    assert one["ok"] and one["artifact_kind"] == "cad" and one["format"] == "step"
    assert one["artifact_path"].endswith(".step") and one["archive_member"] == "motor.step"
    requested = maxon_mod.ADAPTER.acquire({"url": PRODUCT, "format": "zip"})
    assert requested["ok"] and requested["artifact_kind"] == "archive" and requested["format"] == "zip"
    _download(monkeypatch, maxon_mod, _zip({"A.step": STEP, "B.step": STEP}))
    many = maxon_mod.ADAPTER.acquire({"url": PRODUCT, "sku": "A"})
    assert many["ok"] and many["artifact_kind"] == "archive" and many["format"] == "zip"
    assert "configuration" in many["archive_note"] and many["artifact_path"].endswith(".zip")
    requested_model = maxon_mod.ADAPTER.acquire({"url": PRODUCT, "sku": "A", "format": "step"})
    assert not requested_model["ok"] and requested_model["reason"] == "unsupported"


def test_maxon_does_not_guess_configuration_or_requested_format(maxon_mod, monkeypatch):
    _fetch(monkeypatch, maxon_mod,
           '<a href="/files/108828.step">108828 STEP</a><a href="/files/other.step">other</a>')
    calls = _download(monkeypatch, maxon_mod, STEP)
    assert maxon_mod.ADAPTER.acquire({"url": PRODUCT})["reason"] == "unsupported"
    out = maxon_mod.ADAPTER.acquire({"url": PRODUCT, "sku": "108828"})
    assert out["ok"] and calls[-1][0].endswith("/108828.step")
    assert maxon_mod.ADAPTER.acquire({"url": PRODUCT, "format": "iges"})["reason"] == "not_found"
    assert maxon_mod.ADAPTER.acquire({"url": PRODUCT, "kind": "series"})["reason"] == "unsupported"


def test_maxon_sku_prefix_never_matches_another_variant(maxon_mod, monkeypatch):
    _fetch(monkeypatch, maxon_mod,
           '<a href="/files/108828-extra.step">108828-extra</a><a href="/files/other.step">other</a>')
    calls = _download(monkeypatch, maxon_mod, STEP)
    out = maxon_mod.ADAPTER.acquire({"url": PRODUCT, "sku": "108828"})
    assert not out["ok"] and out["reason"] == "unsupported" and not calls


def test_maxon_explicit_document_choice_is_respected(maxon_mod, monkeypatch):
    _fetch(monkeypatch, maxon_mod,
           '<a href="/files/catalog.pdf">Catalog</a><a href="/files/manual.pdf">Manual</a>')
    calls = _download(monkeypatch, maxon_mod, b"%PDF-1.7\nfixture\n%%EOF")
    out = maxon_mod.ADAPTER.acquire({"url": PRODUCT, "format": "pdf", "download_url": "/files/manual.pdf"})
    assert out["ok"] and out["artifact_kind"] == "document"
    assert calls[-1][0].endswith("/manual.pdf")

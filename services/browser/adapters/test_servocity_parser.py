"""Offline search contract fixtures for servocity."""
import json

from services.browser import session
from services.browser.adapters import servocity as adapter_module


def test_stencil_search_contract(monkeypatch):
    adapter = adapter_module.ADAPTER
    urls = []
    html = ('<li class="product"><a class="card" href="/part/123" title="Fixture part">'
            '<img data-src="/images/part.jpg"><span class="price price--withoutTax">$12.50</span>'
            '</a></li>')
    monkeypatch.setattr(session, "browser_fetch", lambda url, site: urls.append(url) or
                        {"ok": True, "content": html})
    hit = adapter.search("M3 & #1")[0]
    assert hit["kind"] == "product"
    assert hit["price"] == 12.50 and hit["currency"] == "USD"
    assert hit["thumbnail"].endswith("/images/part.jpg")
    assert "%26" in urls[0] and "%23" in urls[0]


def test_wall_and_unparseable(monkeypatch):
    adapter = adapter_module.ADAPTER
    monkeypatch.setattr(session, "browser_fetch", lambda url, site:
                        {"ok": True, "content": adapter.challenge_markers[0]})
    assert adapter.search("bolt")[0]["reason"] == "blocked"
    monkeypatch.setattr(session, "browser_fetch", lambda url, site:
                        {"ok": True, "content": "<html>unrecognized</html>"})
    assert adapter.search("bolt")[0]["reason"] == "parse_failed"


def _product(sku, name, url, price, **fields):
    return {"sku": sku, "name": name, "title": name, "url": "https://www.servocity.com/" + url,
            "brand": {"name": "goBILDA\u00ae"}, "price": {"without_tax": {"value": price, "currency": "USD"}},
            "image": {"data": "https://cdn11.bigcommerce.com/s/{:size}/products/1.jpg"},
            "custom_fields": [{"name": name.replace("__", " "), "value": value} for name, value in fields.items()]}


def _context(**data):
    return "<script>\nwindow.jsContext = JSON.parse(" + json.dumps(json.dumps(data)) + ");\n</script>"


BEARING = _product("1601-0014-0005", "5mm ID Flanged Ball Bearing - 2 Pack", "flanged-5mm/", 3.99, filter_bore="5mm",
                   spec_Material="Steel", download_STEP__File="/content/step_files/1601 0014.zip")


def test_a_series_card_opens_into_its_parts(monkeypatch):
    """The page data is trimmed from /flanged-ball-bearings/ (2027-01-02)."""
    pages = {"search.php": '<li class="product"><a class="card" href="/flanged-ball-bearings/?filter_bore=5mm" '
             'data-sku="rd-5mm-id" title="5mm ID &quot;Flanged&quot; Bearings"></a></li>',
             "flanged": _context(category={"products": [
                 BEARING, _product("1601-0025-0015", "15mm ID Bearing", "flanged-15mm/", 4.99, filter_bore="15mm")]})}
    monkeypatch.setattr(session, "browser_fetch", lambda url, site: {
        "ok": True, "content": next(page for name, page in pages.items() if name in url)})
    series, = adapter_module.ADAPTER.search("flanged bearing")
    assert (series["kind"], series["lists_parts"], series["sku"]) == ("series", True, None)
    assert series["title"] == '5mm ID "Flanged" Bearings'
    part, = adapter_module.ADAPTER.search(series["url"])
    assert (part["kind"], part["sku"], part["manufacturer"]) == ("product", "1601-0014-0005", "goBILDA")
    assert (part["price"], part["pack_qty"], part["pack_price"]) == (1.995, 2, 3.99)
    assert part["model"] == {"available": True, "formats": ["step"]} and part["description"] == "Material: Steel"


def test_the_step_model_of_a_product_is_downloaded(monkeypatch, tmp_path):
    from services.browser import adapters
    monkeypatch.setattr(adapters.paths, "BROWSER_DOWNLOADS", tmp_path)
    monkeypatch.setattr(session, "browser_fetch", lambda *_: {"ok": True, "content": _context(product=BEARING)})
    asked = []
    monkeypatch.setattr("services.browser.adapters._retail.download_public_cad",
                        lambda url, dest, **kw: asked.append(url) or {"ok": True, "dest": str(dest)})
    out = adapter_module.ADAPTER.acquire({"url": BEARING["url"]})
    assert asked == ["https://www.servocity.com/content/step_files/1601%200014.zip"]
    assert (out["ok"], out["artifact_kind"], out["format"], out["sku"]) == (True, "cad", "zip", "1601-0014-0005")


def test_a_page_of_several_parts_asks_which_one(monkeypatch):
    monkeypatch.setattr(session, "browser_fetch", lambda *_: {
        "ok": True, "content": _context(category={"products": [BEARING]})})
    out = adapter_module.ADAPTER.acquire({"url": "https://www.servocity.com/flanged-ball-bearings/"})
    assert (out["reason"], out["candidates"], out["selection_field"]) == ("unsupported", [BEARING["url"]], "url")

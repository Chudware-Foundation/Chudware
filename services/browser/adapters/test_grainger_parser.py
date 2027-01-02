"""Offline search contract fixtures for grainger."""
import json

from services.browser import session
from services.browser.adapters import grainger as adapter_module


def test_jsonld_search_contract(monkeypatch):
    adapter = adapter_module.ADAPTER
    urls = []
    product = {"@type": "Product", "name": "Fixture part", "url": "/part/123",
               "sku": "123", "image": "/images/part.jpg", "brand": {"name": "Maker"},
               "offers": {"price": "12.50", "priceCurrency": "USD"}}
    html = '<script type="application/ld+json">' + json.dumps(product) + '</script>'
    monkeypatch.setattr(session, "browser_fetch", lambda url, site: urls.append(url) or
                        {"ok": True, "content": html})
    hit = adapter.search("M3 & #1")[0]
    assert hit["kind"] == "product"
    assert hit["sku"] == "123"
    assert hit["manufacturer"] == "Maker"
    # JSON-LD does not say what the figure buys, so it is not a unit price.
    assert hit["price"] is None and hit["currency"] == "USD"
    assert (hit["listed_price"], hit["price_basis"]) == (12.50, "unknown")
    assert hit["thumbnail"].endswith("/images/part.jpg")
    assert "%26" in urls[0] and "%23" in urls[0]
    product["name"] = "Flat Washer: Steel, 1/4 in Screw Size, 100 PK"
    html = '<script type="application/ld+json">' + json.dumps(product) + '</script>'
    hit = adapter.search("washer")[0]
    assert (hit["price"], hit["pack_qty"], hit["pack_price"]) == (0.125, 100, 12.50)

def test_rendered_search_card(monkeypatch):
    html = '''<div data-testid="product-detail-wrapper">
      <a data-testid="product-detail-image-holder" href="/product/Aluminum-Flat-Bar-Stock-6061-2EYV4">
        <img alt="2EYV4" data-testid="scaled-image" src="https://static.grainger.com/rp/s/is/image/Grainger/2EZA3-R2030-1_v1"></a>
      <a data-testid="product-detail-title" href="/product/Aluminum-Flat-Bar-Stock-6061-2EYV4">Aluminum Flat Bar Stock: 6061</a>
      <span>Web Price</span><span>$9.99</span><span> / each</span></div>
      <div data-testid="product-detail-wrapper">
      <a data-testid="product-detail-title" href="/product/2EYV5">Hex Nut</a>
      <span>$12.34</span><span> / pkg of 50</span></div>
      <div data-testid="product-detail-wrapper">
      <a data-testid="product-detail-title" href="/product/2EYV6">Washer</a>
      <span>$4.10</span></div>'''
    monkeypatch.setattr(session, "browser_fetch", lambda url, site: {"ok": True, "content": html})
    hit, pack, unknown = adapter_module.ADAPTER.search("6061 aluminum bar")
    assert (hit["kind"], hit["title"], hit["url"]) == ("product", "Aluminum Flat Bar Stock: 6061",
        "https://www.grainger.com/product/Aluminum-Flat-Bar-Stock-6061-2EYV4")
    assert hit["thumbnail"] == "https://static.grainger.com/rp/s/is/image/Grainger/2EZA3-R2030-1_v1"
    assert (hit["sku"], pack["sku"]) == ("2EYV4", None)
    assert (hit["price"], hit["currency"], hit["price_basis"]) == (9.99, "USD", "unit")
    assert (pack["price"], pack["pack_qty"], pack["pack_price"]) == (0.2468, 50, 12.34)
    assert (unknown["price"], unknown["listed_price"]) == (None, 4.10)

def test_plain_word_opens_a_category_page(monkeypatch):
    """ "end mill" redirects from the search page to product tables, "drill bit" to tiles."""
    table = '''<div data-testid="collection-101"><h3 data-testid="collection-title-101">Square End Mill</h3>
      <img data-testid="scaled-image" src="https://static.grainger.com/em.jpg">
      <table><tr><td>Mill Dia.</td><td>Item</td><td>Price</td></tr>
      <tr><td>1/4 in</td><td>\u2014</td><td><a href="/product/2EYV4">2EYV4</a></td><td>2EYV4<span>$24.60</span> / each</td></tr>
      <tr><td>1/2 in</td><td>4 Flutes</td><td><a href="/product/2EYV5">2EYV5</a></td><td>2EYV5<span>$49.25</span> / pkg of 100</td></tr>
      </table></div>'''
    monkeypatch.setattr(session, "browser_fetch", lambda url, site: {"ok": True, "content": table})
    each, pack = adapter_module.ADAPTER.search("end mill")
    assert (each["title"], each["sku"]) == ("Square End Mill 2EYV4", "2EYV4")
    assert each["url"] == "https://www.grainger.com/product/2EYV4"
    assert each["price"] == 24.60 and each["description"].startswith("1/4 in")
    assert (pack["price"], pack["pack_qty"], pack["pack_price"]) == (0.4925, 100, 49.25)

    tiles = '''<a data-testid="branch-item-7" title="Jobber Drill Bits" href="/category/jobber">
      <img src="https://static.grainger.com/j.jpg"></a>'''
    monkeypatch.setattr(session, "browser_fetch", lambda url, site: {"ok": True, "content": tiles})
    tile, = adapter_module.ADAPTER.search("drill bit")
    assert (tile["kind"], tile["title"]) == ("category", "Jobber Drill Bits")
    assert tile["url"] == "https://www.grainger.com/category/jobber"


def test_a_column_per_brand_gives_each_item_its_own_price(monkeypatch):
    """A row kept from "ball bearing 6203": the same size from four brands (2027-01-02)."""
    def offer(price, item):
        return (f'<td title="${price} / each"><span>${price}</span><a href="/product/{item}">{item}</a></td>'
                '<td aria-hidden="true">&nbsp;</td>')
    spacer = '<th><span>Empty column</span></th>'
    table = ('<div data-testid="collection-3"><h3 data-testid="collection-title-3">Radial Ball Bearings</h3><table>'
             f'<tr><th>Bore Diameter</th><th>Ring Material</th><th>DAYTON</th>{spacer}<th>TRITAN</th>{spacer}<th>NTN</th>{spacer}</tr>'
             '<tr><td>17 mm</td><td>Multiple</td>'
             '<td><span>\u2014\u2014<span>No product is available in this cell</span></span></td><td>&nbsp;</td>'
             f'{offer("5.46", "35JA17")}{offer("19.99", "4ZXE9")}</tr></table></div>')
    monkeypatch.setattr(session, "browser_fetch", lambda url, site: {"ok": True, "content": table})
    hits = adapter_module.ADAPTER.search("ball bearing 6203")
    assert [(h["sku"], h["manufacturer"], h["price"]) for h in hits] == [
        ("35JA17", "TRITAN", 5.46), ("4ZXE9", "NTN", 19.99)]
    assert hits[0]["title"] == "TRITAN Radial Ball Bearings 35JA17"
    assert hits[0]["description"] == "Bore Diameter 17 mm"


def test_currency_fallback_is_explicit():
    from services.browser.adapters._retail import RetailAdapter

    hit = {"title": "Part", "url": "/part", "price": "$12.50"}
    adapter = RetailAdapter()
    adapter.base_url = "https://example.com"
    assert adapter._normalize_hit(hit)["currency"] is None
    adapter.currency = "USD"
    assert adapter._normalize_hit(hit)["currency"] == "USD"
    assert adapter._normalize_hit({**hit, "currency": "CAD"})["currency"] == "CAD"


def test_wall_and_unparseable(monkeypatch):
    adapter = adapter_module.ADAPTER
    monkeypatch.setattr(session, "browser_fetch", lambda url, site:
                        {"ok": True, "content": adapter.challenge_markers[0]})
    assert adapter.search("bolt")[0]["reason"] == "blocked"
    monkeypatch.setattr(session, "browser_fetch", lambda url, site:
                        {"ok": True, "content": "<html>unrecognized</html>"})
    assert adapter.search("bolt")[0]["reason"] == "parse_failed"


def test_datasheet_is_document(monkeypatch, tmp_path):
    from services.browser.adapters import _retail
    url = "https://www.grainger.com/product/123"
    monkeypatch.setattr(session, "browser_fetch", lambda url, site:
                        {"ok": True, "content": '<a href="/datasheet.pdf">Datasheet</a>'})
    dest = str(tmp_path / "datasheet.pdf")
    (tmp_path / "datasheet.pdf").write_bytes(b"%PDF-1.4\n%%EOF\n")
    monkeypatch.setattr(_retail, "download_path", lambda *args, **kwargs: (dest, None))
    monkeypatch.setattr(session, "browser_download", lambda *args: {"ok": True, "dest": dest})
    result = adapter_module.ADAPTER.acquire({"url": url, "sku": "123"})
    assert result["artifact_kind"] == "document" and result["format"] == "pdf"
    assert result["artifact_path"] == dest

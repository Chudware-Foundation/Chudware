"""Offline LCSC search and datasheet fixtures."""
import pytest

from services.browser.adapters import lcsc


# Two rows of the real result table (2027-01-02): prices by quantity sit in a table of their own.
def _row(sku, brand, mpn, stock, prices, image):
    lines = "".join(f'<tr><td class="text-right"> {qty}+ </td><td colspan="2"><span>${price}</span></td></tr>'
                    for qty, price in prices)
    return (f'<tr id="productId{sku}"><td><div class="v-image__image" style="background-image: url(&quot;{image}&quot;);">'
            f'</div><span aria-label="{brand} {mpn} detail page" title="{mpn}" class="font-Bold-600"><span>{mpn}</span></span>'
            f'<span aria-label="{brand} {mpn} detail page" title="{sku}" class="font-Bold-600 major--text">{sku}</span></td>'
            f'<td><a href="https://www.lcsc.com/brand-detail/1.html" title="{brand}"><span>{brand}</span></a></td>'
            f'<td><span class="warning--text font-Bold-600">Other Suppliers</span><span class="font-Bold-600">{stock}</span></td>'
            f'<td><table><tbody>{lines}</tbody></table></td><td>Ext. Price: <span class="price--text"> $10.87 </span></td>'
            f'<td><div title="x" class="ellipsis-6">Amplifier 2 Circuit SOP-8</div></td></tr>')


SEARCH_HTML = "<table>" + _row(
    "C8734", "ST", "STM32F103", "94,500", [("1", "1.1529"), ("1,000", "0.9932")],
    "https://assets.lcsc.com/images/C8734_front.jpg") + _row(
    "C123", "GR", "LM358", "15", [("380", "0.0286")],
    "https://static.lcsc.com/feassets/pc/images/product/no_goods_pic6.jpg") + "</table>"

# Trimmed from the 2026-11-04 public SSR response: product rows were not rendered.
LIVE_SSR_SHELL = '''<main class="v-main"><div class="v-main__wrap">
<div aria-busy="true" aria-live="polite" role="alert"
class="v-skeleton-loader px-5 py-8 v-skeleton-loader--is-loading theme--light">
<div class="v-skeleton-loader__table v-skeleton-loader__bone"></div></div></div></main>'''


def test_search_preserves_row_data_and_encodes_query(monkeypatch):
    requested = []
    monkeypatch.setattr(lcsc._session, "browser_fetch", lambda url, site: (
        requested.append((url, site)) or {"ok": True, "content": SEARCH_HTML}))
    first, second = lcsc.ADAPTER.search("C++ & /#")
    assert requested == [("https://www.lcsc.com/search?q=C%2B%2B+%26+%2F%23", "lcsc")]
    assert (first["kind"], first["sku"], first["mpn"], first["manufacturer"]) == (
        "product", "C8734", "STM32F103", "ST")
    assert (first["price"], first["currency"], first["stock"]) == (1.1529, "USD", 94500)
    assert [(t["quantity"], t["unit_price"]) for t in first["price_breaks"]] == [(1, 1.1529), (1000, 0.9932)]
    assert first["thumbnail"] == "https://assets.lcsc.com/images/C8734_front.jpg"
    assert first["description"] == "Amplifier 2 Circuit SOP-8"
    # Sold from 380 pieces; the "no picture" picture is none.
    assert (second["sku"], second["price"], second["moq"], second["stock"]) == ("C123", 0.0286, 380, 15)
    assert second["thumbnail"] is None


def test_login_widget_is_not_a_wall_when_results_exist(monkeypatch):
    monkeypatch.setattr(lcsc._session, "browser_fetch", lambda *_: {
        "ok": True, "content": SEARCH_HTML + '<div class="login-dialog"></div>'})
    assert lcsc.ADAPTER.search("chip")[0]["sku"] == "C8734"
    monkeypatch.setattr(lcsc._session, "browser_fetch", lambda *_: {
        "ok": True, "content": "<form></form>", "final_url": "https://www.lcsc.com/login"})
    assert lcsc.ADAPTER.search("chip")[0]["reason"] == "login_required"


@pytest.mark.parametrize(("content", "reason"), [
    ("<html>Access Denied</html>", "blocked"),
    ("<html>Verify you are human</html>", "captcha"),
    ('<div id="login-email"></div>', "login_required"),
    (LIVE_SSR_SHELL, "parse_failed"),
])
def test_search_failures_are_not_empty(monkeypatch, content, reason):
    monkeypatch.setattr(lcsc._session, "browser_fetch", lambda *_: {"ok": True, "content": content})
    failure = lcsc.ADAPTER.search("chip")[0]
    assert (failure["ok"], failure["site"], failure["op"], failure["reason"]) == (
        False, "lcsc", "search", reason)


def test_search_confirmed_no_results(monkeypatch):
    monkeypatch.setattr(lcsc._session, "browser_fetch", lambda *_: {"ok": True, "content": "No results found"})
    assert lcsc.ADAPTER.search("nothing") == []


def test_acquire_returns_pdf_document_not_geometry(monkeypatch, tmp_path):
    page = '<span class="lcsc-number">C8734</span><a href="../files/datasheet.pdf">Datasheet</a>'
    monkeypatch.setattr(lcsc._session, "browser_fetch", lambda *_: {
        "ok": True, "content": page, "final_url": "https://www.lcsc.com/products/C8734/page"})
    downloaded = []
    def download(url, site, dest):
        downloaded.append(url)
        dest.write_bytes(b"%PDF-1.7\n%%EOF")
        return {"ok": True, "dest": str(dest)}
    monkeypatch.setattr(lcsc, "download_path", lambda *args, **kwargs: (tmp_path / "datasheet.pdf", None))
    monkeypatch.setattr(lcsc._session, "browser_download", download)
    result = lcsc.ADAPTER.acquire({"url": "https://www.lcsc.com/product-detail/C8734.html", "sku": "C8734"})
    assert downloaded == ["https://www.lcsc.com/products/files/datasheet.pdf"]
    assert (result["ok"], result["artifact_kind"], result["format"], result["sku"]) == (True, "document", "pdf", "C8734")
    assert result["datasheet_path"] == result["artifact_path"]


def test_acquire_rejects_mismatched_sku_and_invalid_pdf(monkeypatch, tmp_path):
    page = '<span class="lcsc-number">C123</span><a href="/datasheet.pdf">Datasheet</a>'
    monkeypatch.setattr(lcsc._session, "browser_fetch", lambda *_: {"ok": True, "content": page})
    monkeypatch.setattr(lcsc._session, "browser_download", lambda *_: pytest.fail("wrong SKU download"))
    result = lcsc.ADAPTER.acquire({"url": "https://www.lcsc.com/product-detail/C8734.html", "sku": "C8734"})
    assert result["reason"] == "unsupported"
    monkeypatch.setattr(lcsc._session, "browser_fetch", lambda *_: {
        "ok": True, "content": '<a href="/datasheet.pdf">Datasheet</a>'})
    assert lcsc.ADAPTER.acquire({"url": "https://www.lcsc.com/product-detail/C123.html", "sku": "C8734"})["reason"] == "unsupported"
    monkeypatch.setattr(lcsc._session, "browser_fetch", lambda *_: {"ok": True, "content": page})
    monkeypatch.setattr(lcsc, "download_path", lambda *args, **kwargs: (tmp_path / "doc.pdf", None))
    def invalid_download(url, site, dest):
        dest.write_text("<html>blocked</html>")
        return {"ok": True, "dest": str(dest)}
    monkeypatch.setattr(lcsc._session, "browser_download", invalid_download)
    assert lcsc.ADAPTER.acquire({"url": "https://www.lcsc.com/product-detail/C123.html"})["reason"] == "parse_failed"


def test_missing_pdf_and_download_failure_are_not_success(monkeypatch):
    monkeypatch.setattr(lcsc._session, "browser_fetch", lambda *_: {
        "ok": True, "content": '<a href="/privacy.pdf">Privacy policy</a>'})
    monkeypatch.setattr(lcsc._session, "browser_download", lambda *_: pytest.fail("unrelated PDF selected"))
    assert lcsc.ADAPTER.acquire({"url": "https://www.lcsc.com/p"})["reason"] == "not_found"
    monkeypatch.setattr(lcsc._session, "browser_fetch", lambda *_: {
        "ok": True, "content": '<a href="/ds.pdf">Datasheet</a>'})
    monkeypatch.setattr(lcsc._session, "browser_download", lambda *_: {"ok": False, "reason": "blocked", "hint": "blocked"})
    assert lcsc.ADAPTER.acquire({"url": "https://www.lcsc.com/p"})["reason"] == "blocked"

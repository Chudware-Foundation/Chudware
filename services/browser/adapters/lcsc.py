"""LCSC electronic-component search and manufacturer datasheet acquisition.

The search results identify LCSC SKUs; this adapter downloads datasheets, not CAD.
"""
from __future__ import annotations

import html
import re

from .. import challenge, session as _session
from ..cad_validate import classify_artifact
from . import (download_path, fail, is_login_wall, login_required, make_hit,
               provenance_envelope, quote_query, register, source_failure)
from ._rendered_cards import first, parse
from ._retail import RetailAdapter, _challenge, _price, _stock, find_datasheet_url, visible_text

SITE = "lcsc"
BASE_URL = "https://www.lcsc.com"
SEARCH_URL_TMPL = BASE_URL + "/search?q={query}"
LICENSE_NOTE = (
    "LCSC parts data (price, stock) is copied with provenance (source URL + "
    "fetch timestamp) for the user's own BOM/sourcing decision, never "
    "redistributed in bulk and never LLM-generated. Datasheets remain the "
    "component manufacturer's documents, fetched for the user's own "
    "engineering reference. See contracts/license_debt.md."
)

_LOGIN_WALL_MARKERS = ('id="login-email"', 'class="login-dialog"')
_CHALLENGE_MARKERS = ("Access Denied", "Pardon Our Interruption", "Just a moment")
# The product cell of the rendered result table identifies the LCSC SKU.
_RESULT_RE = re.compile(
    r'''<\w+\b(?=[^>]*\baria-label=["'][^"']+?\s+detail page["'])(?=[^>]*\btitle=["']C\d+["'])''', re.IGNORECASE)
_LCSC_RE = re.compile(r'<span[^>]*class="[^"]*lcsc-number[^"]*"[^>]*>(?P<lcsc>C\d+)</span>',
                      re.IGNORECASE)
_PRICE_RE = re.compile(r'<span[^>]*class="[^"]*price[^"]*"[^>]*>\s*\$(?P<price>[0-9,.]+)\s*</span>',
                       re.IGNORECASE)
_STOCK_RE = re.compile(
    r'<span[^>]*class="[^"]*stock[^"]*"[^>]*>\s*(?P<stock>[0-9,]+)\s*(?:in stock)?\s*</span>',
    re.IGNORECASE)
_SKU_IN_URL_RE = re.compile(r'(?:^|[/_-])(C\d+)(?:\.html)?(?:[?#]|$)', re.IGNORECASE)
_NO_RESULTS_RE = re.compile(r'\b(?:no results(?: found)?|no products found|0 results)\b', re.IGNORECASE)


def _rows(content: str) -> list[dict]:
    """A hit per part in the result table. Each row holds a small table of prices by quantity."""
    hits, seen = [], set()
    root = parse(content)

    def names(node) -> bool:
        return (node.attrs.get("aria-label") or "").endswith(" detail page")

    # Without a table, the label alone still names the part.
    for row in list(root.find_all(lambda n: n.tag == "tr")) or root.find_all(names):
        labels = [row] if names(row) else list(row.find_all(names))
        part = next((n for n in labels if re.fullmatch(r"C\d+", n.attrs.get("title") or "", re.I)), None)
        if part is None or (sku := part.attrs["title"].upper()) in seen:
            continue
        seen.add(sku)
        tiers = []
        for line in row.find_all(lambda n: n.tag == "tr"):
            tier = re.fullmatch(r"\s*([\d,]+)\+\s*\$\s*([\d,.]+)\s*", line.text())
            if tier and (price := _price(tier.group(2))) is not None:
                tiers.append({"quantity": int(tier.group(1).replace(",", "")), "unit_price": price, "currency": "USD"})
        mpn = next((n.attrs["title"] for n in labels if n is not part and n.attrs.get("title")), None)
        brand = first(row, lambda n: n.tag == "a" and "/brand-detail/" in (n.attrs.get("href") or ""))
        about = first(row, lambda n: n.tag == "div" and n.has_class("ellipsis-6"))
        picture = first(row, lambda n: "background-image" in (n.attrs.get("style") or "")
                        and "no_goods" not in n.attrs["style"])
        image = re.search(r"url\([\"']?([^\"')]+)", picture.attrs["style"]) if picture else None
        stock = next((n.text() for n in row.find_all(lambda n: n.tag == "span" and n.has_class("font-Bold-600"))
                      if re.fullmatch(r"[\d,]+", n.text())), None)
        extra = {"description": about.text()} if about else {}
        if tiers:
            extra.update(price_breaks=tiers, moq=tiers[0]["quantity"])
        hits.append(make_hit(
            SITE, title=part.attrs["aria-label"].removesuffix(" detail page").strip(),
            url=f"{BASE_URL}/product-detail/{sku}.html", sku=sku, mpn=mpn,
            manufacturer=brand.attrs.get("title") or brand.text() if brand else None,
            price=tiers[0]["unit_price"] if tiers else None, currency="USD" if tiers else None,
            stock=_stock(stock), thumbnail=image.group(1) if image else None, extra=extra))
    return hits


class LcscAdapter:
    key = SITE
    hosts = ("lcsc.com",)
    result_kinds = ("product",)
    cad_acquisition = False
    login_required = False
    api = False

    def search(self, query: str) -> list[dict]:
        url = SEARCH_URL_TMPL.format(query=quote_query(query))
        result = _session.browser_fetch(url, SITE)
        if not result.get("ok"):
            return [source_failure(SITE, "search", result, url=url)]
        content = result.get("content", "")
        page_url = result.get("final_url") or url
        if challenge.classify_challenge(content, page_url) == "captcha" or is_login_wall(content, _CHALLENGE_MARKERS):
            return [_challenge(SITE, "search", page_url, content)]
        if RetailAdapter._redirected_to_login(url, page_url) or (
                is_login_wall(content, _LOGIN_WALL_MARKERS) and not _RESULT_RE.search(content)):
            return [source_failure(SITE, "search", login_required(SITE, page_url), url=page_url)]

        hits = _rows(content)
        if not hits and not _NO_RESULTS_RE.search(visible_text(content)):
            return [fail(SITE, "search", "parse_failed", "No recognizable LCSC results were rendered.", url=url)]
        return hits

    def acquire(self, result: dict) -> dict:
        url = result.get("url", "")
        if not url:
            return fail(SITE, "acquire", "not_found", "Result has no product URL.")
        page = _session.browser_fetch(url, SITE)
        if not page.get("ok"):
            return source_failure(SITE, "acquire", page, url=url)
        content = page.get("content", "")
        page_url = page.get("final_url") or url
        if challenge.classify_challenge(content, page_url) == "captcha" or is_login_wall(content, _CHALLENGE_MARKERS):
            return _challenge(SITE, "acquire", page_url, content)
        datasheet_url = find_datasheet_url(content, page_url)
        if RetailAdapter._redirected_to_login(url, page_url) or (
                is_login_wall(content, _LOGIN_WALL_MARKERS) and not _LCSC_RE.search(content)
                and not datasheet_url):
            return source_failure(SITE, "acquire", login_required(SITE, page_url), url=page_url)

        lcsc_match = _LCSC_RE.search(content)
        path_matches = [_SKU_IN_URL_RE.search(candidate) for candidate in
                        (url, page.get("final_url") or url)]
        identified = [str(result["sku"]).upper()] if result.get("sku") else []
        identified.extend(match.group(1).upper() for match in path_matches if match)
        if lcsc_match:
            identified.append(lcsc_match.group("lcsc").upper())
        expected = identified[0] if identified else None
        actual = lcsc_match.group("lcsc").upper() if lcsc_match else None
        if len(set(identified)) > 1:
            return fail(SITE, "acquire", "unsupported", "The detail page identifies a different LCSC SKU.",
                        url=url, ask_user="Select the desired LCSC SKU explicitly.")

        if not datasheet_url:
            return fail(SITE, "acquire", "not_found", "No datasheet PDF was found on this product page.", url=url)
        dest, refusal = download_path(SITE, datasheet_url, default="datasheet.pdf")
        if refusal is not None:
            return {**fail(SITE, "acquire", "policy_refused", refusal.get("hint", "Invalid destination."),
                           url=datasheet_url), "detail": refusal.get("reason")}
        outcome = _session.browser_download(datasheet_url, SITE, dest)
        if not outcome.get("ok"):
            return source_failure(SITE, "acquire", outcome, url=datasheet_url)
        artifact_path = outcome.get("dest")
        if not artifact_path:
            return fail(SITE, "acquire", "parse_failed", "Download returned no file.", url=datasheet_url)
        checked = classify_artifact(artifact_path, "document")
        if not checked["ok"] or checked["format"] != "pdf":
            return fail(SITE, "acquire", "parse_failed", checked["reason"] or "Invalid PDF.", url=datasheet_url)

        price, stock = _PRICE_RE.search(content), _STOCK_RE.search(content)
        return provenance_envelope(
            source_url=page.get("final_url") or url,
            session_profile_used=page.get("session_profile_used", SITE),
            license_note=LICENSE_NOTE, artifact_path=outcome["dest"], artifact_kind="document", format="pdf",
            title=result.get("title", ""), sku=actual or expected,
            price=_price(price.group("price")) if price else result.get("price"),
            currency="USD" if price else result.get("currency"),
            stock=_stock(stock.group("stock")) if stock else result.get("stock"),
            datasheet_url=datasheet_url, datasheet_path=outcome["dest"],
        )


ADAPTER = register(LcscAdapter())

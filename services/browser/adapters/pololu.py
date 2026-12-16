"""services/browser/adapters/pololu.py — Pololu source adapter (Parts Library V2).

Pololu (pololu.com) is a small-robotics electronics vendor — micro metal
gearmotors, motor controllers/drivers, wheels, encoders, and other student- and
hobby-robotics building blocks. An exact item number opens its resources
page for published quantity breaks and STEP links. Only an explicit acquisition
downloads the selected file. Other queries stay on the lightweight search page.

Unlike most retail sites, Pololu's search page ships NO JSON-LD Product blocks,
so the default :class:`~._retail.RetailAdapter` JSON-LD flow finds nothing here.
This adapter parses search-result rows, pairing the product image and named
anchor by product URL. The item number is lifted only when explicitly printed.
The catalog is public; challenges are reported and never solved.

Provenance-only: this adapter never redistributes or LLM-generates page content —
only a small price/spec record copied with provenance (source URL + fetch
timestamp) and the manufacturer's CAD or datasheet saved for the user's own engineering
reference. See contracts/license_debt.md.
"""
from __future__ import annotations

import re
from html import unescape

from .. import session
from . import (abs_url, download_path, download_public_cad, fail, make_hit,
               model_selection_question, provenance_envelope, register, source_failure)
from ._retail import RetailAdapter, _strip_tags, card_image

SITE = "pololu"
BASE_URL = "https://www.pololu.com"
SEARCH_URL_TMPL = BASE_URL + "/search?query={query}"
LICENSE_NOTE = (
    "Pololu product data is reference-only link-out commerce data, and any "
    "datasheet remains the manufacturer's own document, fetched here for the "
    "user's own engineering reference only. This adapter never redistributes or "
    "LLM-generates page content — only a small price/spec record copied with "
    "provenance (source URL + fetch timestamp) and the manufacturer's datasheet "
    "saved for the user. See contracts/license_debt.md."
)

# Pololu's global header carries a plain "Log In" nav link on EVERY page, so we
# can't use it as a wall marker (substring match ⇒ false positive on results).
# These phrases only appear when the page genuinely gates access.
_LOGIN_WALL_MARKERS = ("Please log in to continue", "You must be logged in")
_CHALLENGE_MARKERS = (
    "Access Denied", "Reference #", "Pardon Our Interruption",
    "Verify you are human", "verify you are human", "<h1>CAPTCHA</h1>", "Please complete the CAPTCHA",
)

# Search rows have an image link and a named link; the right-hand sidebar also
# contains product links but must not be mistaken for search matches.
_SEARCH_LIST_RE = re.compile(
    r'''<dl\b[^>]*\bid=["']search["'][^>]*>(.*?)</dl>''', re.IGNORECASE | re.DOTALL,
)
_SEARCH_ROW_RE = re.compile(r"<dt\b[^>]*>(.*?)</dt>", re.IGNORECASE | re.DOTALL)
_PRODUCT_ANCHOR_RE = re.compile(
    r'''<a\b[^>]*\bhref=["'](?P<href>/product/\d+)["'][^>]*>(?P<body>.*?)</a>''',
    re.IGNORECASE | re.DOTALL,
)
# "Pololu item 2590: Optical Encoder Pair Kit…" → item number + clean title.
_ITEM_PREFIX_RE = re.compile(r"^Pololu item (\d+):\s*(.*)$", re.IGNORECASE)


def _price_breaks(content: str) -> list[dict]:
    table = re.search(r"""<table\s+class=["']pricing["']\s*>(.*?)</table>""", content, re.S)
    if not table:
        return []
    rows = re.findall(r"<tr\b[^>]*>(.*?)</tr>", table[1], re.S)
    if not rows or " ".join(_strip_tags(rows[0]).split()) != "Price break Unit price (US$)":
        return []
    tiers = []
    for row in rows[1:]:
        cells = re.findall(r"<td\b[^>]*>\s*([^<]+?)\s*</td>", row, re.S)
        if (len(cells) != 2 or not re.fullmatch(r"[1-9]\d{0,8}", cells[0])
                or not re.fullmatch(r"\d{1,8}(?:\.\d+)?", cells[1])):
            return []
        qty, price = int(cells[0]), float(cells[1])
        if price <= 0 or (tiers and qty <= tiers[-1]["quantity"]):
            return []
        tiers.append({"quantity": qty, "unit_price": price, "currency": "USD"})
    return tiers


class PololuAdapter(RetailAdapter):
    key = SITE
    hosts = ("pololu.com",)
    result_kinds = ("product",)
    cad_acquisition = True
    login_required = False
    api = False
    base_url = BASE_URL
    search_url_tmpl = SEARCH_URL_TMPL
    license_note = LICENSE_NOTE
    login_wall_markers = _LOGIN_WALL_MARKERS
    challenge_markers = _CHALLENGE_MARKERS

    def search(self, query: str) -> list[dict]:
        exact = re.fullmatch(r"(?:pololu\s*)?#?(\d{1,8})", query.strip(), re.I)
        if exact:
            return [self._product(exact[1])]
        return super().search(query)

    def _product(self, sku: str) -> dict:
        url = f"{BASE_URL}/product/{sku}/resources"
        page = session.browser_fetch(url, SITE)
        if not page.get("ok"):
            return source_failure(SITE, "search", page, url=url)
        content = page.get("content", "")
        identity = re.search(r"Pololu item #:</span>\s*<span[^>]*>(\d+)</span>", content)
        if not identity or identity[1] != sku or (page.get("final_url") or url).rstrip("/") != url:
            return fail(SITE, "search", "parse_failed", "Could not verify the Pololu item number.", url=url)
        heading = re.search(r"<h1\b[^>]*>(.*?)</h1>", content, re.I | re.S)
        title = unescape(_strip_tags(heading[1])).strip() if heading else ""
        stock = re.search(r'order_form_stock["\'][^>]*>\s*<span[^>]*>([\d,]+)</span>\s*in stock', content)
        links = list(dict.fromkeys(BASE_URL + path for path in re.findall(
            r"""href=["'](/file/[\w./-]+\.(?:step|stp))["']""", content, re.I)
            if ".." not in path))
        tiers = _price_breaks(content)
        return make_hit(SITE, title=title or f"Pololu {sku}", url=f"{BASE_URL}/product/{sku}",
                        sku=sku, price=tiers[0]["unit_price"] if tiers else None,
                        currency="USD" if tiers else None,
                        stock=int(stock[1].replace(",", "")) if stock else None,
                        model_available=True if links else None, model_formats=["step"] if links else [],
                        extra={"price_breaks": tiers, "step_urls": links, "fetched_ts": page.get("fetched_ts")})

    def acquire(self, result: dict) -> dict:
        url = result.get("url", "")
        match = re.fullmatch(r"https://www\.pololu\.com/product/(\d{1,8})/?", url)
        if not match or (result.get("sku") and str(result["sku"]) != match[1]):
            return fail(SITE, "acquire", "unsupported", "Select one matching Pololu product.", url=url)
        product = self._product(match[1])
        if product.get("ok") is False:
            return source_failure(SITE, "acquire", product, url=url)
        links = product["step_urls"]
        selected = result.get("download_url")
        if not links and not selected:
            return super().acquire(result)
        if selected and selected not in links:
            return fail(SITE, "acquire", "unsupported", "Selected model is no longer listed.", url=url)
        if len(links) > 1 and not selected:
            return {**fail(SITE, "acquire", "unsupported", "Select a STEP file.", url=url,
                           ask_user=model_selection_question(SITE, url, links)),
                    "selection_field": "download_url", "candidates": links}
        link = selected or links[0]
        dest, refusal = download_path(SITE, link, filename=match[1] + "-" + link.rsplit("/", 1)[1])
        if refusal:
            return source_failure(SITE, "acquire", refusal, url=link)
        outcome = download_public_cad(link, dest, requested_format="step")
        if not outcome.get("ok"):
            return source_failure(SITE, "acquire", outcome, url=link)
        return provenance_envelope(
            source_url=url, session_profile_used="public", license_note=LICENSE_NOTE,
            artifact_path=str(dest), artifact_kind="cad", format="step", raw_url=link,
            **{k: product[k] for k in ("title", "sku", "price", "currency", "price_breaks", "stock")})

    def parse_search(self, content: str) -> list[dict]:
        """Parse only search rows and associate images by their linked product."""
        hits: list[dict] = []
        seen: set[str] = set()
        search_list = _SEARCH_LIST_RE.search(content or "")
        if not search_list:
            return []
        for row in _SEARCH_ROW_RE.finditer(search_list.group(1)):
            anchors = list(_PRODUCT_ANCHOR_RE.finditer(row.group(1)))
            images = {
                anchor.group("href"): image
                for anchor in anchors
                if (image := card_image(anchor.group(), self.base_url))
            }
            for anchor in anchors:
                href = anchor.group("href")
                title = unescape(_strip_tags(anchor.group("body"))).strip()
                if not title or href in seen:
                    continue
                url = abs_url(self.base_url, href)
                if not url:
                    continue
                seen.add(href)
                part_number = None
                prefix = _ITEM_PREFIX_RE.match(title)
                if prefix:
                    part_number = prefix.group(1)
                    title = prefix.group(2).strip() or title
                hits.append(make_hit(
                    self.key, title=title, url=url, sku=part_number,
                    thumbnail=images.get(href), extra={"ok": True},
                ))
        return hits


ADAPTER = register(PololuAdapter())
